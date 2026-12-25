// WebAssembly for pages, run by the engine of the browser that runs BrowserOS.
//
// SpiderMonkey runs inside wasm here and cannot generate machine code, so it
// has no WebAssembly of its own. @progate/browser-gecko answers the imports
// declared below (its src/webassembly/bridge.ts) on the thread that calls
// them: it compiles a page's module with the engine of the outer browser and
// runs it there. This file is the page's side: it creates the namespace object
// from the JavaScript the host hands over (src/webassembly/api.ts), converts
// arguments and results, and owns the linear memories.
//
// A page's linear memory is a region of this program's own memory. The host
// rewrites the page's loads and stores to stay inside the region, so an
// ArrayBuffer over it (memory.buffer) and the page's wasm see the same bytes.
//
// Each global that touches WebAssembly has a Store on both sides. A holder
// object, reachable from the namespace object only, ties it to the global: the
// collector finalizes the holder with the global, and that closes the store.
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "js/Array.h"
#include "js/ArrayBuffer.h"
#include "js/ArrayBufferMaybeShared.h"
#include "js/BigInt.h"
#include "js/CallAndConstruct.h"
#include "js/CharacterEncoding.h"
#include "js/CompilationAndEvaluation.h"
#include "js/Conversions.h"
#include "js/JSON.h"
#include "js/Object.h"
#include "js/PropertyAndElement.h"
#include "js/SourceText.h"
#include "js/experimental/TypedData.h"
#include "js/friend/StackLimits.h"
#include "jsapi.h"
#include "jsfriendapi.h"
#include "mozilla/UniquePtr.h"
#include "mozilla/Utf8.h"

#define HOST(name) \
  __attribute__((import_module("firedog_webassembly"), import_name(#name)))
#define EXPORT(name) __attribute__((used, export_name(#name)))

extern "C" {
// 1 on a thread that answers the imports: the main thread and DOM workers.
HOST(available) int firedog_wasm_host_available();
HOST(open) int firedog_wasm_host_open();
HOST(close) void firedog_wasm_host_close(int store);
// JSON in, the length of the JSON out; firedog_wasm_host_response copies it.
HOST(request)
int firedog_wasm_host_request(int store, const char* text, size_t length,
                              const void* data, size_t dataLength);
HOST(response) void firedog_wasm_host_response(int store, void* out);
// Runs a wasm function. Arguments and results take eight bytes each. Returns 0,
// or the length of the JSON that describes what was thrown.
HOST(call) int firedog_wasm_host_call(int store, int function, void* args);
// Around the creation of a DOM worker's thread: the thread gets a host thread
// of its own instead of sharing one.
HOST(thread_starting) void firedog_wasm_host_thread_starting(int starting);
}

// Set by gecko.patch's code (js/src/wasm/WasmJS.cpp, dom/workers/
// WorkerThread.cpp).
namespace js::wasm {
extern bool (*gHostWebAssemblyAvailable)();
extern bool (*gInstallHostWebAssembly)(JSContext*, JS::Handle<JSObject*>);
bool HostWebAssemblyAllowsCompilation(JSContext* cx, bool* allowed);
}  // namespace js::wasm
extern void (*gFireDogWorkerThreadStarting)(bool);

namespace {

constexpr size_t kPage = 65536;

// The bytes of a linear memory: owned by the store and by the ArrayBuffers
// over them, which another global may keep after the store is gone.
struct Region {
  uint8_t* base;
  size_t capacity;
  std::atomic<int> references{1};

  static Region* create(size_t capacity) {
    auto* base = static_cast<uint8_t*>(aligned_alloc(kPage, capacity));
    if (!base) return nullptr;
    memset(base, 0, capacity);
    return new Region{base, capacity};
  }
  void release() {
    if (--references == 0) {
      free(base);
      delete this;
    }
  }
};

struct Memory {
  Region* region = nullptr;
  size_t bytes = 0;
};

struct Function {
  int id;
  std::string parameters;
  std::string results;
};

struct Callback {
  std::string parameters;
  std::string results;
};

struct Store {
  int id;
  std::map<int, Memory> memories;
  std::map<int, Callback> callbacks;
  std::vector<mozilla::UniquePtr<Function>> functions;
  // A page function called from wasm was terminated (a script the user
  // stopped): unwind without an exception, as SpiderMonkey does.
  bool terminated = false;

  ~Store() {
    for (auto& [id, memory] : memories) {
      if (memory.region) memory.region->release();
    }
    firedog_wasm_host_close(id);
  }
};

enum HolderSlot { kStore, kHooks, kCallbacks, kBuffers, kSlots };
enum Hook { kToReference, kFromReference, kRaise, kToResults, kToThrown };

const JSClassOps kHolderOps = {
    .finalize =
        [](JS::GCContext*, JSObject* object) {
          const JS::Value& value = JS::GetReservedSlot(object, kStore);
          if (!value.isUndefined()) delete static_cast<Store*>(value.toPrivate());
        },
};
// The store is closed on the thread that opened it.
const JSClass kHolderClass = {
    "WebAssemblyStore",
    JSCLASS_HAS_RESERVED_SLOTS(kSlots) | JSCLASS_FOREGROUND_FINALIZE,
    &kHolderOps};

Store* storeOf(JSObject* holder) {
  return static_cast<Store*>(JS::GetReservedSlot(holder, kStore).toPrivate());
}

// The call into the host that is running on this thread. The host calls back
// (page functions, memory growth) only on behalf of the innermost one.
struct Active {
  JSContext* cx;
  JS::RootedObject holder;
  Active* previous;
  static thread_local Active* top;

  Active(JSContext* cx, JSObject* holder)
      : cx(cx), holder(cx, holder), previous(top) {
    top = this;
  }
  ~Active() { top = previous; }
};
thread_local Active* Active::top = nullptr;

bool callHook(JSContext* cx, JS::HandleObject holder, Hook hook,
              const JS::HandleValueArray& args, JS::MutableHandleValue result) {
  JS::RootedObject hooks(cx, &JS::GetReservedSlot(holder, kHooks).toObject());
  JS::RootedValue function(cx);
  return JS_GetElement(cx, hooks, hook, &function) &&
         JS::Call(cx, JS::UndefinedHandleValue, function, args, result);
}

bool typeString(JSContext* cx, char type, JS::MutableHandleValue out) {
  JSString* text = JS_NewStringCopyN(cx, &type, 1);
  if (!text) return false;
  out.setString(text);
  return true;
}

// ToWebAssemblyValue, into an eight-byte slot (see the host's bridge.ts).
bool toSlot(JSContext* cx, JS::HandleObject holder, char type,
            JS::HandleValue value, uint64_t* slot) {
  switch (type) {
    case 'i': {
      int32_t number;
      if (!JS::ToInt32(cx, value, &number)) return false;
      memcpy(slot, &number, sizeof number);
      return true;
    }
    case 'I': {
      JS::BigInt* big = JS::ToBigInt(cx, value);
      if (!big) return false;
      const int64_t number = JS::ToBigInt64(big);
      memcpy(slot, &number, sizeof number);
      return true;
    }
    case 'f':
    case 'd': {
      double number;
      if (!JS::ToNumber(cx, value, &number)) return false;
      if (type == 'f') number = static_cast<float>(number);
      memcpy(slot, &number, sizeof number);
      return true;
    }
    default: {
      JS::RootedValueArray<2> args(cx);
      args[0].set(value);
      if (!typeString(cx, type, args[1])) return false;
      JS::RootedValue id(cx);
      if (!callHook(cx, holder, kToReference, args, &id)) return false;
      const int32_t number = static_cast<int32_t>(id.toNumber());
      memcpy(slot, &number, sizeof number);
      return true;
    }
  }
}

bool fromSlot(JSContext* cx, JS::HandleObject holder, char type,
              const uint64_t* slot, JS::MutableHandleValue value) {
  switch (type) {
    case 'i': {
      int32_t number;
      memcpy(&number, slot, sizeof number);
      value.setInt32(number);
      return true;
    }
    case 'I': {
      int64_t number;
      memcpy(&number, slot, sizeof number);
      JS::BigInt* big = JS::NumberToBigInt(cx, number);
      if (!big) return false;
      value.setBigInt(big);
      return true;
    }
    case 'f':
    case 'd': {
      double number;
      memcpy(&number, slot, sizeof number);
      value.set(JS::NumberValue(JS::CanonicalizeNaN(number)));
      return true;
    }
    default: {
      int32_t id;
      memcpy(&id, slot, sizeof id);
      JS::RootedValueArray<2> args(cx);
      args[0].setInt32(id);
      return typeString(cx, type, args[1]) &&
             callHook(cx, holder, kFromReference, args, value);
    }
  }
}

JSString* takeResponse(JSContext* cx, Store* store, int length) {
  std::string text(static_cast<size_t>(length), '\0');
  firedog_wasm_host_response(store->id, text.data());
  return JS_NewStringCopyUTF8N(cx, JS::UTF8Chars(text.data(), text.size()));
}

JSString* request(JSContext* cx, JS::HandleObject holder, const char* text,
                  const void* data, size_t dataLength) {
  Store* store = storeOf(holder);
  int length;
  {
    Active active(cx, holder);
    length = firedog_wasm_host_request(store->id, text, strlen(text), data,
                                       dataLength);
  }
  if (store->terminated) {
    if (!Active::top) store->terminated = false;
    return nullptr;
  }
  return takeResponse(cx, store, length);
}

JSObject* holderOf(const JS::CallArgs& args) {
  return &js::GetFunctionNativeReserved(&args.callee(), 0).toObject();
}

std::string asciiOf(JSContext* cx, JS::HandleValue value) {
  JS::UniqueChars chars = JS_EncodeStringToUTF8(
      cx, JS::RootedString(cx, value.toString()));
  return chars ? chars.get() : "";
}

// engine.request(text, data)
bool requestNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  js::AutoCheckRecursionLimit recursion(cx);
  if (!recursion.check(cx)) return false;
  JS::RootedObject holder(cx, holderOf(args));
  JS::RootedString query(cx, args[0].toString());
  JS::UniqueChars text = JS_EncodeStringToUTF8(cx, query);
  if (!text) return false;

  // Bytes that live in the nursery move when the collector runs, and what the
  // host calls back may run it: the host copies them before anything else.
  uint8_t* data = nullptr;
  size_t length = 0;
  bool shared = false;
  if (args.get(1).isObject()) {
    JSObject* source = js::CheckedUnwrapStatic(&args[1].toObject());
    if (source && JS_IsArrayBufferViewObject(source)) {
      js::GetArrayBufferViewLengthAndData(source, &length, &shared, &data);
    } else if (source && JS::IsArrayBufferObjectMaybeShared(source)) {
      JS::GetArrayBufferMaybeSharedLengthAndData(source, &length, &shared,
                                                 &data);
    }
  }
  JSString* answer = request(cx, holder, text.get(), data, length);
  if (!answer) return false;
  args.rval().setString(answer);
  return true;
}

// A wasm function as pages see it.
bool wasmFunctionNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  js::AutoCheckRecursionLimit recursion(cx);
  if (!recursion.check(cx)) return false;
  JS::RootedObject holder(cx, holderOf(args));
  auto* function = static_cast<Function*>(
      js::GetFunctionNativeReserved(&args.callee(), 1).toPrivate());
  const std::string& parameters = function->parameters;
  const std::string& results = function->results;

  uint64_t few[8];
  std::vector<uint64_t> many;
  uint64_t* slots = few;
  const size_t count = std::max(parameters.size(), results.size());
  if (count > std::size(few)) {
    many.resize(count);
    slots = many.data();
  }
  for (size_t i = 0; i < parameters.size(); i++) {
    if (!toSlot(cx, holder, parameters[i], args.get(i), &slots[i])) {
      return false;
    }
  }

  Store* store = storeOf(holder);
  int failure;
  {
    Active active(cx, holder);
    failure = firedog_wasm_host_call(store->id, function->id, slots);
  }
  if (store->terminated) {
    if (!Active::top) store->terminated = false;
    return false;
  }
  if (failure != 0) {
    JSString* text = takeResponse(cx, store, failure);
    if (!text) return false;
    JS::RootedValueArray<1> failures(cx);
    failures[0].setString(text);
    JS::RootedValue ignored(cx);
    callHook(cx, holder, kRaise, failures, &ignored);
    return false;
  }

  if (results.empty()) {
    args.rval().setUndefined();
    return true;
  }
  if (results.size() == 1) {
    return fromSlot(cx, holder, results[0], slots, args.rval());
  }
  JS::RootedValueVector values(cx);
  if (!values.resize(results.size())) return false;
  for (size_t i = 0; i < results.size(); i++) {
    if (!fromSlot(cx, holder, results[i], &slots[i], values[i])) return false;
  }
  JSObject* array = JS::NewArrayObject(cx, values);
  if (!array) return false;
  args.rval().setObject(*array);
  return true;
}

// engine.createFunction(id, parameters, results, name)
bool createFunctionNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  JS::RootedObject holder(cx, holderOf(args));
  auto description = mozilla::MakeUnique<Function>(
      Function{static_cast<int>(args[0].toNumber()), asciiOf(cx, args[1]),
               asciiOf(cx, args[2])});
  const std::string name = asciiOf(cx, args[3]);
  JSFunction* created = js::NewFunctionWithReserved(
      cx, wasmFunctionNative, description->parameters.size(), 0, name.c_str());
  if (!created) return false;
  JSObject* object = JS_GetFunctionObject(created);
  js::SetFunctionNativeReserved(object, 0, JS::ObjectValue(*holder));
  js::SetFunctionNativeReserved(object, 1,
                                JS::PrivateValue(description.get()));
  storeOf(holder)->functions.push_back(std::move(description));
  args.rval().setObject(*object);
  return true;
}

// engine.setCallback(id, function, parameters, results)
bool setCallbackNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  JS::RootedObject holder(cx, holderOf(args));
  const int id = static_cast<int>(args[0].toNumber());
  storeOf(holder)->callbacks[id] = {asciiOf(cx, args[2]), asciiOf(cx, args[3])};
  JS::RootedObject callbacks(
      cx, &JS::GetReservedSlot(holder, kCallbacks).toObject());
  args.rval().setUndefined();
  return JS_DefineElement(cx, callbacks, id, args[1], JSPROP_ENUMERATE);
}

// engine.memoryBuffer(memory)
bool memoryBufferNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  JS::RootedObject holder(cx, holderOf(args));
  const int id = static_cast<int>(args[0].toNumber());
  const Memory& memory = storeOf(holder)->memories[id];
  JS::RootedObject buffers(cx,
                           &JS::GetReservedSlot(holder, kBuffers).toObject());
  JS::RootedValue known(cx);
  if (!JS_GetElement(cx, buffers, id, &known)) return false;
  if (known.isObject() && !JS::IsDetachedArrayBufferObject(&known.toObject())) {
    args.rval().set(known);
    return true;
  }

  JS::RootedObject buffer(cx);
  if (memory.bytes == 0) {
    buffer = JS::NewArrayBuffer(cx, 0);
  } else {
    memory.region->references++;
    mozilla::UniquePtr<void, JS::BufferContentsDeleter> contents(
        memory.region->base,
        {[](void*, void* region) { static_cast<Region*>(region)->release(); },
         memory.region});
    buffer = JS::NewExternalArrayBuffer(cx, memory.bytes, std::move(contents));
  }
  if (!buffer) return false;
  JS::RootedValue value(cx, JS::ObjectValue(*buffer));
  if (!JS_DefineElement(cx, buffers, id, value, JSPROP_ENUMERATE)) return false;
  args.rval().set(value);
  return true;
}

// engine.allowsCompilation()
bool allowsCompilationNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  bool allowed = false;
  if (!js::wasm::HostWebAssemblyAllowsCompilation(cx, &allowed)) return false;
  args.rval().setBoolean(allowed);
  return true;
}

// engine.setHooks(toReference, fromReference, raise, toResults, toThrown)
bool setHooksNative(JSContext* cx, unsigned argc, JS::Value* vp) {
  JS::CallArgs args = JS::CallArgsFromVp(argc, vp);
  JS::RootedObject holder(cx, holderOf(args));
  JSObject* hooks = JS::NewArrayObject(cx, JS::HandleValueArray(args));
  if (!hooks) return false;
  JS::SetReservedSlot(holder, kHooks, JS::ObjectValue(*hooks));
  args.rval().setUndefined();
  return true;
}

bool defineNative(JSContext* cx, JS::HandleObject target,
                  JS::HandleObject holder, const char* name, JSNative native,
                  unsigned arity) {
  JSFunction* function =
      js::NewFunctionWithReserved(cx, native, arity, 0, name);
  if (!function) return false;
  JS::RootedObject object(cx, JS_GetFunctionObject(function));
  js::SetFunctionNativeReserved(object, 0, JS::ObjectValue(*holder));
  return JS_DefineProperty(cx, target, name, object, JSPROP_ENUMERATE);
}

// Fills the WebAssembly namespace object of the current global.
bool install(JSContext* cx, JS::HandleObject webAssembly) {
  JS::RootedObject holder(cx, JS_NewObject(cx, &kHolderClass));
  if (!holder) return false;
  auto* store = new Store{firedog_wasm_host_open()};
  JS::SetReservedSlot(holder, kStore, JS::PrivateValue(store));
  for (const HolderSlot slot : {kCallbacks, kBuffers}) {
    JSObject* list = JS::NewArrayObject(cx, 0);
    if (!list) return false;
    JS::SetReservedSlot(holder, slot, JS::ObjectValue(*list));
  }

  JS::RootedObject engine(cx, JS_NewPlainObject(cx));
  JS::RootedObject errors(cx, JS_NewPlainObject(cx));
  if (!engine || !errors ||
      !defineNative(cx, engine, holder, "request", requestNative, 2) ||
      !defineNative(cx, engine, holder, "createFunction", createFunctionNative,
                    4) ||
      !defineNative(cx, engine, holder, "setCallback", setCallbackNative, 4) ||
      !defineNative(cx, engine, holder, "memoryBuffer", memoryBufferNative,
                    1) ||
      !defineNative(cx, engine, holder, "allowsCompilation",
                    allowsCompilationNative, 0) ||
      !defineNative(cx, engine, holder, "setHooks", setHooksNative, 5)) {
    return false;
  }
  const std::pair<const char*, JSProtoKey> kinds[] = {
      {"CompileError", JSProto_CompileError},
      {"LinkError", JSProto_LinkError},
      {"RuntimeError", JSProto_RuntimeError}};
  for (const auto& [name, key] : kinds) {
    JS::RootedObject constructor(cx);
    if (!JS_GetClassObject(cx, key, &constructor) ||
        !JS_DefineProperty(cx, errors, name, constructor, JSPROP_ENUMERATE)) {
      return false;
    }
  }

  // {"ok": "<the source of a function>"}
  JS::RootedString answer(cx, request(cx, holder, "{\"op\":\"api\"}", nullptr, 0));
  JS::RootedValue parsed(cx), source(cx);
  if (!answer || !JS_ParseJSON(cx, answer, &parsed)) return false;
  JS::RootedObject answered(cx, &parsed.toObject());
  if (!JS_GetProperty(cx, answered, "ok", &source)) return false;
  JS::RootedString text(cx, source.toString());
  JS::UniqueChars chars = JS_EncodeStringToUTF8(cx, text);
  if (!chars) return false;
  const std::string expression = "(" + std::string(chars.get()) + ")";

  // Like the engine's own functions: no source in toString(), and not a script
  // the developer tools list.
  JS::CompileOptions options(cx);
  options.setFileAndLine("WebAssembly", 1)
      .setHideScriptFromDebugger(true)
      .setSkipFilenameValidation(true);
  options.discardSource = true;
  JS::SourceText<mozilla::Utf8Unit> script;
  JS::RootedValue function(cx), ignored(cx);
  if (!script.init(cx, expression.data(), expression.size(),
                   JS::SourceOwnership::Borrowed) ||
      !JS::Evaluate(cx, options, script, &function)) {
    return false;
  }
  JS::RootedValueArray<3> args(cx);
  args[0].setObject(*engine);
  args[1].setObject(*webAssembly);
  args[2].setObject(*errors);
  return JS::Call(cx, JS::UndefinedHandleValue, function, args, &ignored);
}

// Runs a function of the page on behalf of its wasm.
bool invoke(JSContext* cx, JS::HandleObject holder, int id, uint64_t* slots) {
  const Callback callback = storeOf(holder)->callbacks[id];
  JS::RootedObject callbacks(
      cx, &JS::GetReservedSlot(holder, kCallbacks).toObject());
  JS::RootedValue function(cx), result(cx);
  if (!JS_GetElement(cx, callbacks, id, &function)) return false;
  JS::RootedValueVector args(cx);
  if (!args.resize(callback.parameters.size())) return false;
  for (size_t i = 0; i < args.length(); i++) {
    if (!fromSlot(cx, holder, callback.parameters[i], &slots[i], args[i])) {
      return false;
    }
  }
  if (!JS::Call(cx, JS::UndefinedHandleValue, function, args, &result)) {
    return false;
  }
  const std::string& results = callback.results;
  if (results.empty()) return true;
  if (results.size() == 1) {
    return toSlot(cx, holder, results[0], result, slots);
  }
  JS::RootedValueArray<2> spread(cx);
  spread[0].set(result);
  spread[1].setInt32(static_cast<int32_t>(results.size()));
  JS::RootedValue list(cx), item(cx);
  if (!callHook(cx, holder, kToResults, spread, &list)) return false;
  JS::RootedObject items(cx, &list.toObject());
  for (size_t i = 0; i < results.size(); i++) {
    if (!JS_GetElement(cx, items, i, &item) ||
        !toSlot(cx, holder, results[i], item, &slots[i])) {
      return false;
    }
  }
  return true;
}

}  // namespace

extern "C" {

EXPORT(firedog_wasm_allocate) void* firedog_wasm_allocate(size_t size) {
  return aligned_alloc(16, (size + 15) & ~size_t(15));
}

// Creates or grows a linear memory and returns its base, or null.
EXPORT(firedog_wasm_memory)
void* firedog_wasm_memory(int, int id, size_t bytes) {
  Active* active = Active::top;
  JSContext* cx = active->cx;
  JSAutoRealm realm(cx, active->holder);
  Memory& memory = storeOf(active->holder)->memories[id];
  if (!memory.region || bytes > memory.region->capacity) {
    // Room to grow into, so that growing page by page does not copy each time.
    size_t capacity = std::max(bytes, kPage);
    Region* region = nullptr;
    if (memory.region) {
      const size_t roomy = memory.region->capacity + memory.region->capacity / 2;
      if (roomy > capacity) region = Region::create((roomy + kPage - 1) & ~(kPage - 1));
    }
    if (!region) region = Region::create(capacity);
    if (!region) return nullptr;
    if (memory.region) {
      memcpy(region->base, memory.region->base, memory.bytes);
      memory.region->release();
    }
    memory.region = region;
  }
  memory.bytes = bytes;

  // Growing detaches the ArrayBuffer over the old size.
  JS::RootedObject buffers(
      cx, &JS::GetReservedSlot(active->holder, kBuffers).toObject());
  JS::RootedValue known(cx);
  if (JS_GetElement(cx, buffers, id, &known) && known.isObject()) {
    JS::RootedObject buffer(cx, &known.toObject());
    if (!JS::IsDetachedArrayBufferObject(buffer)) {
      JS::DetachArrayBuffer(cx, buffer);
    }
  }
  JS_ClearPendingException(cx);
  return memory.region->base;
}

// Calls a function of the page that wasm imported. Returns 1 when it threw,
// with the number of the thrown value in the first slot.
EXPORT(firedog_wasm_invoke)
int firedog_wasm_invoke(int, int id, uint64_t* slots) {
  Active* active = Active::top;
  JSContext* cx = active->cx;
  JS::RootedObject holder(cx, active->holder);
  JSAutoRealm realm(cx, holder);
  {
    js::AutoCheckRecursionLimit recursion(cx);
    if (recursion.check(cx) && invoke(cx, holder, id, slots)) return 0;
  }
  int32_t thrown = 0;
  JS::RootedValue exception(cx);
  if (!JS_GetPendingException(cx, &exception)) {
    storeOf(holder)->terminated = true;
  } else {
    JS_ClearPendingException(cx);
    JS::RootedValueArray<1> args(cx);
    args[0].set(exception);
    JS::RootedValue number(cx);
    if (callHook(cx, holder, kToThrown, args, &number)) {
      thrown = static_cast<int32_t>(number.toNumber());
    } else {
      JS_ClearPendingException(cx);
    }
  }
  memcpy(slots, &thrown, sizeof thrown);
  return 1;
}
}

// Called once, before Gecko creates its first global.
void InstallHostWebAssembly() {
  js::wasm::gHostWebAssemblyAvailable = [] {
    return firedog_wasm_host_available() != 0;
  };
  js::wasm::gInstallHostWebAssembly = install;
  gFireDogWorkerThreadStarting = [](bool starting) {
    firedog_wasm_host_thread_starting(starting);
  };
}
