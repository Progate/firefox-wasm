// Input injection (synthesized mouse/keyboard/wheel) + clipboard priming. Split
// from embed-xul.cpp. See embed-xul.h.
#include "embed-xul.h"
#include "mozilla/TextEvents.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsBaseClipboard.h"
#include "nsFocusManager.h"
#include "nsITextInputProcessor.h"
#include "nsITextInputProcessorCallback.h"
// Synthesize a mouse event (evType: 0 move, 1 down, 2 up) at CSS px (x,y) and
// dispatch it through the full event path (hit-testing, focus, click synthesis).
void do_mouse(int evType, int x, int y, int button, int clickCount,
                     int buttons, int modifiers) {
  using namespace mozilla;
  if (!g_docShell) return;
  PresShell* ps = g_docShell->GetPresShell();
  if (!ps) return;
  nsPresContext* pc = ps->GetPresContext();
  nsPoint offset;
  nsIWidget* widget = nsContentUtils::GetWidget(ps, &offset);
  if (!widget || !pc) return;

  // Outside-click rollup: native widgets roll popups up when you click off them
  // (the widget's rollup listener); the headless widget never delivers that, so do
  // it here. On a mousedown outside every open popup, roll them all up and consume
  // the click so it doesn't also fall through to content -- matching native menu
  // behavior. Clicks inside a popup fall through (menu item activation).
  // Popup bounds are device pixels; (x, y) is CSS pixels.
  LayoutDeviceIntPoint ref =
      nsContentUtils::ToWidgetPoint(CSSPoint(x, y), offset, pc);
  if (evType == 1) {
    if (nsXULPopupManager* pm = nsXULPopupManager::GetInstance()) {
      nsTArray<nsMenuPopupFrame*> popups;
      pm->GetVisiblePopups(popups);
      if (!popups.IsEmpty()) {
        bool inside = false;
        for (auto* pf : popups) {
          if (!pf) continue;
          LayoutDeviceIntRect b = pf->CalcWidgetBounds();
          if (ref.x >= b.x && ref.x < b.x + b.width && ref.y >= b.y &&
              ref.y < b.y + b.height) {
            inside = true;
            break;
          }
        }
        if (!inside) {
          nsIRollupListener::RollupOptions opts;
          opts.mCount = 0;  // close all open popups
          pm->Rollup(opts, nullptr);
          return;  // consume the dismissing click
        }
      }
    }
  }

  // evType: 0=mousemove 1=mousedown 2=mouseup 3=contextmenu. A synthesized right
  // mousedown/up doesn't generate eContextMenu in this headless build, so the JS
  // side sends an explicit contextmenu event (button 2) to open context menus.
  const char* typeStr =
      evType == 1 ? "mousedown"
                  : (evType == 2 ? "mouseup"
                                 : (evType == 3 ? "contextmenu" : "mousemove"));
  nsAutoString type;
  type.AssignASCII(typeStr);

  dom::SynthesizeMouseEventData data;
  data.mButton = button;
  data.mModifiers = modifiers;
  data.mInputSource = 1;  // MouseEvent.MOZ_SOURCE_MOUSE
  if (buttons >= 0) data.mButtons.Construct(buttons);
  if (clickCount > 0) data.mClickCount.Construct(clickCount);
  dom::SynthesizeMouseEventOptions options;  // defaults are fine
  dom::Optional<OwningNonNull<dom::VoidFunction>> noCallback;

  auto rv = nsContentUtils::SynthesizeMouseEvent(ps, widget, type, ref, data,
                                                 options, noCallback);
  (void)rv;

  // Capture the cursor the content specifies under the pointer so the host page
  // can mirror it (cursor: pointer over links, text over inputs, resize handles,
  // etc.). This is what EventStateManager::UpdateCursor feeds the widget; we read
  // it back from the frame since the windowless widget's SetCursor is a no-op.
  if (g_cmd) {
    int32_t a = AppUnitsPerCSSPixel();
    nsPoint rootPt(x * a, y * a);
    int kind = (int)StyleCursorKind::Auto;
    if (nsIFrame* root = ps->GetRootFrame()) {
      if (nsIFrame* target =
              nsLayoutUtils::GetFrameForPoint(RelativeTo{root}, rootPt)) {
        nsPoint framePt = rootPt - target->GetOffsetTo(root);
        kind = (int)target->GetCursor(framePt).mCursor;
      }
    }
    g_cmd->cursor = kind;
  }
}

// Synthesize a wheel (scroll) event at CSS px (x,y) with pixel deltas, mirroring
// the tested EventUtils.synthesizeWheel path.
void do_wheel(int x, int y, double dx, double dy, int modifiers) {
  using namespace mozilla;
  if (!g_docShell) return;
  PresShell* ps = g_docShell->GetPresShell();
  if (!ps) return;
  nsPresContext* pc = ps->GetPresContext();
  nsPoint offset;
  nsIWidget* widget = nsContentUtils::GetWidget(ps, &offset);
  if (!widget || !pc) return;

  ScrollContainerFrame* sf = ps->GetRootScrollContainerFrame();
  nsPoint before = sf ? sf->GetScrollPosition() : nsPoint();

  WidgetWheelEvent ev(true, eWheel, widget);
  ev.mModifiers = nsContentUtils::GetWidgetModifiers(modifiers);
  ev.mDeltaX = dx;
  ev.mDeltaY = dy;
  ev.mDeltaZ = 0.0;
  ev.mDeltaMode = 0;  // WheelEvent.DOM_DELTA_PIXEL
  ev.mLineOrPageDeltaX = dx > 0 ? (int32_t)std::floor(dx) : (int32_t)std::ceil(dx);
  ev.mLineOrPageDeltaY = dy > 0 ? (int32_t)std::floor(dy) : (int32_t)std::ceil(dy);
  ev.mRefPoint = nsContentUtils::ToWidgetPoint(CSSPoint(x, y), offset, pc);

  // With APZ enabled (GPU mode), route the wheel through the APZ input bridge so the
  // scroll is handled ASYNCHRONOUSLY on the compositor (async scroll transform sampled
  // per composite) instead of a synchronous main-thread display-list rebuild. APZ owns
  // applying the scroll, so do NOT also scroll the root frame ourselves.
  static bool s_apzLogged = false;
  if (!s_apzLogged) {
    s_apzLogged = true;
    printf("do_wheel: widget AsyncPanZoomEnabled=%d\n", widget->AsyncPanZoomEnabled());
    fflush(stdout);
  }
  // FireDog uses APZ for compositing, but routes wheels through layout. A
  // nested scroller may not yet have a displayport in the APZ hit-test tree.
  if (g_gpu && widget->AsyncPanZoomEnabled()) {
    nsIWidget::ContentAndAPZEventStatus st = widget->DispatchInputEvent(&ev);
    static int s_apzResN = 0;
    if (s_apzResN < 5) {
      s_apzResN++;
      printf("APZ-DIAG do_wheel result: apzStatus=%d contentStatus=%d\n",
             (int)st.mApzStatus, (int)st.mContentStatus);
      fflush(stdout);
    }
    return;
  }

  // Layout path: the dispatched wheel event can be "consumed" by the event
  // manager (eConsumeNoDefault) but the scroll isn't applied. If the position didn't
  // move and content didn't preventDefault (e.g. a custom scroller / map), apply the
  // scroll to the root scroll frame ourselves. Use Smooth mode so the GPU compositor
  // animates it over refresh-driver ticks.
  widget->DispatchEvent(&ev);
  if (sf && sf->GetScrollPosition() == before && !ev.DefaultPrevented()) {
    sf->ScrollToCSSPixels(
        CSSPoint::FromAppUnits(before) + CSSPoint((float)dx, (float)dy),
        ScrollMode::Smooth);
  }
}

// Build + dispatch one keyboard event of the given message through the widget.
// Returns whether the page canceled it (preventDefault).
static bool dispatch_key(nsIWidget* widget, mozilla::EventMessage msg,
                         const nsAString& key, int keyCode, int charCode,
                         int modifiers, const char* code) {
  using namespace mozilla;
  WidgetKeyboardEvent ev(true, msg, widget);
  KeyNameIndex kni = WidgetKeyboardEvent::GetKeyNameIndex(key);
  ev.mKeyNameIndex = kni;
  if (kni == KEY_NAME_INDEX_USE_STRING) ev.mKeyValue = key;
  // The physical key (KeyboardEvent.code), which shortcuts that hold Option
  // need: on macOS Option changes the key's text (Option+I is "ˆ").
  ev.mCodeNameIndex =
      code && *code
          ? WidgetKeyboardEvent::GetCodeNameIndex(NS_ConvertUTF8toUTF16(code))
          : CODE_NAME_INDEX_UNKNOWN;
  ev.mModifiers = nsContentUtils::GetWidgetModifiers(modifiers);
  if (msg == eKeyPress && charCode) {
    // Printable keypress: mCharCode gates text insertion (IsInputtingText),
    // mKeyValue carries the inserted string; DOM keyCode is 0 for printables.
    ev.mCharCode = charCode;
    ev.mKeyCode = 0;
  } else {
    ev.mKeyCode = keyCode ? keyCode
                          : (kni != KEY_NAME_INDEX_USE_STRING
                                 ? WidgetKeyboardEvent::
                                       ComputeKeyCodeFromKeyNameIndex(kni)
                                 : 0);
  }
  widget->DispatchEvent(&ev);
  return ev.DefaultPrevented();
}

// Synthesize a keyboard event (evType: 0 keydown, 1 keyup). On keydown, also
// dispatch a keypress for non-modifier keys (matching DOM ordering), which is
// what drives text insertion + editor commands.
//
// A keydown the page canceled gets no keypress, as in every browser (UI Events:
// canceling keydown suppresses keypress). Editors such as Monaco handle
// Backspace, Enter and Tab on keydown and cancel it; a keypress after that runs
// the default action again in their hidden textarea, which they read back as
// input, so one Backspace deleted two characters.
void do_key(int evType, const char* keyUtf8, int keyCode, int charCode,
                   int modifiers, const char* code) {
  using namespace mozilla;
  if (!g_docShell) return;
  PresShell* ps = g_docShell->GetPresShell();
  if (!ps) return;
  nsPoint offset;
  nsIWidget* widget = nsContentUtils::GetWidget(ps, &offset);
  if (!widget) return;

  NS_ConvertUTF8toUTF16 key(keyUtf8);
  KeyNameIndex kni = WidgetKeyboardEvent::GetKeyNameIndex(key);
  bool isModifierKey = WidgetKeyboardEvent::GetModifierForKeyName(kni) !=
                       MODIFIER_NONE;
  if (evType == 0) {
    const bool canceled = dispatch_key(widget, eKeyDown, key, keyCode, 0, modifiers, code);
    if (!isModifierKey && !canceled) {
      dispatch_key(widget, eKeyPress, key, keyCode, charCode, modifiers, code);
    }
  } else {
    dispatch_key(widget, eKeyUp, key, keyCode, 0, modifiers, code);
  }
}

// Store UTF-8 text on the global clipboard via the normal nsIClipboard path (the
// headless clipboard). Used to prime the clipboard from the system clipboard
// (navigator.clipboard) just before a native paste; see OP 9 / pasteThenKey in the
// JS loader. HeadlessClipboard::SetNativeClipboardData also mirrors back out to
// navigator.clipboard, which for a paste is the same text -- harmless.
bool set_clipboard_text(const char* utf8) {
  using namespace mozilla;
  if (!utf8) return false;
  nsCOMPtr<nsIClipboard> clipboard =
      do_GetService("@mozilla.org/widget/clipboard;1");
  if (!clipboard) return false;
  nsCOMPtr<nsITransferable> trans =
      do_CreateInstance("@mozilla.org/widget/transferable;1");
  if (!trans) return false;
  trans->Init(nullptr);
  trans->AddDataFlavor(kTextMime);
  nsCOMPtr<nsISupportsString> data =
      do_CreateInstance("@mozilla.org/supports-string;1");
  if (!data) return false;
  data->SetData(NS_ConvertUTF8toUTF16(utf8));
  trans->SetTransferData(kTextMime, ToSupports(data));
  return NS_SUCCEEDED(
      clipboard->SetData(trans, nullptr, nsIClipboard::kGlobalClipboard, nullptr));
}

// The text on the global clipboard as UTF-8 (empty when there is none), so the
// host can hand what the page copied to the system clipboard.
std::string get_clipboard_text() {
  using namespace mozilla;
  nsCOMPtr<nsIClipboard> clipboard =
      do_GetService("@mozilla.org/widget/clipboard;1");
  if (!clipboard) return {};
  nsCOMPtr<nsITransferable> trans =
      do_CreateInstance("@mozilla.org/widget/transferable;1");
  if (!trans) return {};
  trans->Init(nullptr);
  trans->AddDataFlavor(kTextMime);
  if (NS_FAILED(clipboard->GetData(trans, nsIClipboard::kGlobalClipboard, nullptr))) {
    return {};
  }
  nsCOMPtr<nsISupports> data;
  if (NS_FAILED(trans->GetTransferData(kTextMime, getter_AddRefs(data)))) return {};
  nsCOMPtr<nsISupportsString> text = do_QueryInterface(data);
  if (!text) return {};
  nsAutoString value;
  text->GetData(value);
  return NS_ConvertUTF16toUTF8(value).get();
}

// IME composition (text being converted, before it is committed). The host's
// input method sends it; it goes through Gecko's text input processor like a
// native IME, so the field shows it underlined where the caret is.
namespace {
// The processor is chrome-only and checks that its caller is system script:
// run in the realm of Firefox's own window (browser.xhtml).
struct ChromeCaller {
  mozilla::dom::AutoJSAPI jsapi;
  bool ok = false;
  ChromeCaller() {
    nsCOMPtr<nsPIDOMWindowOuter> chrome = g_docShell ? g_docShell->GetWindow() : nullptr;
    nsPIDOMWindowInner* inner = chrome ? chrome->GetCurrentInnerWindow() : nullptr;
    ok = inner && jsapi.Init(inner->AsGlobal());
  }
};

class CompositionCallback final : public nsITextInputProcessorCallback {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD OnNotify(nsITextInputProcessor* aProcessor,
                      nsITextInputProcessorNotification* aNotification,
                      bool* aSucceeded) override {
    *aSucceeded = true;
    nsAutoCString type;
    aNotification->GetType(type);
    const bool cancel = type.EqualsLiteral("request-to-cancel");
    if (!cancel && !type.EqualsLiteral("request-to-commit")) return NS_OK;

    // A page can trigger this synchronously by setting input.value in an
    // input handler. Its realm is then current, even if the original preedit
    // came from chrome. Re-enter chrome for the processor's privileged API.
    ChromeCaller caller;
    *aSucceeded = caller.ok && NS_SUCCEEDED(
        cancel ? aProcessor->CancelComposition(nullptr, 0, 0)
               : aProcessor->CommitComposition(nullptr, 0, 0));
    return NS_OK;
  }

 private:
  ~CompositionCallback() = default;
};
NS_IMPL_ISUPPORTS(CompositionCallback, nsITextInputProcessorCallback)

nsCOMPtr<nsITextInputProcessor> sProcessor;

// The processor, bound to the window that has the focus (the chrome document
// for the address bar, the page's document for its fields).
nsITextInputProcessor* composition_processor() {
  nsFocusManager* fm = nsFocusManager::GetFocusManager();
  nsCOMPtr<nsPIDOMWindowOuter> outer = fm ? fm->GetFocusedWindow() : nullptr;
  if (!outer && g_docShell) outer = g_docShell->GetWindow();
  nsPIDOMWindowInner* inner = outer ? outer->GetCurrentInnerWindow() : nullptr;
  if (!inner) return nullptr;
  if (!sProcessor) {
    sProcessor = do_CreateInstance("@mozilla.org/text-input-processor;1");
    if (!sProcessor) return nullptr;
  }
  static nsCOMPtr<nsITextInputProcessorCallback> sCallback =
      new CompositionCallback();
  bool ok = false;
  if (NS_FAILED(sProcessor->BeginInputTransaction(inner, sCallback, &ok)) || !ok) {
    return nullptr;
  }
  return sProcessor;
}
}  // namespace

// Show utf8 as the text being composed; an empty string ends the composition
// without inserting anything.
void set_composition(const char* utf8) {
  ChromeCaller caller;
  if (!caller.ok) return;
  nsITextInputProcessor* processor = composition_processor();
  if (!processor) return;
  NS_ConvertUTF8toUTF16 text(utf8 ? utf8 : "");
  bool composing = false;
  processor->GetHasComposition(&composing);
  if (text.IsEmpty()) {
    if (composing) processor->CancelComposition(nullptr, 0, 0);
    return;
  }
  processor->SetPendingCompositionString(text);
  processor->AppendClauseToPendingComposition(text.Length(),
                                              nsITextInputProcessor::ATTR_RAW_CLAUSE);
  processor->SetCaretInPendingComposition(text.Length());
  bool flushed = false;
  processor->FlushPendingComposition(nullptr, 0, 0, &flushed);
}

// Insert committed text (replacing the composition, if there is one).
void commit_text(const char* utf8) {
  ChromeCaller caller;
  if (!caller.ok) return;
  nsITextInputProcessor* processor = composition_processor();
  if (!processor) return;
  bool committed = false;
  processor->CommitCompositionWith(NS_ConvertUTF8toUTF16(utf8 ? utf8 : ""), nullptr, 0,
                                   0, &committed);
}

// Where text is being typed, in device pixels of the window: the caret of the
// focused field. False when nothing editable has the focus.
bool caret_rect(int* x, int* y, int* width, int* height) {
  using namespace mozilla;
  if (!g_docShell) return false;
  PresShell* ps = g_docShell->GetPresShell();
  if (!ps) return false;
  nsPoint offset;
  nsIWidget* widget = nsContentUtils::GetWidget(ps, &offset);
  if (!widget) return false;
  WidgetQueryContentEvent selected(true, eQuerySelectedText, widget);
  widget->DispatchEvent(&selected);
  if (!selected.Succeeded() || !selected.mReply->mOffsetAndData) return false;
  WidgetQueryContentEvent caret(true, eQueryCaretRect, widget);
  caret.InitForQueryCaretRect(selected.mReply->EndOffset());
  widget->DispatchEvent(&caret);
  if (!caret.Succeeded()) return false;
  const LayoutDeviceIntRect rect = caret.mReply->mRect;
  *x = rect.x;
  *y = rect.y;
  *width = std::max(rect.width, 1);
  *height = rect.height;
  return true;
}

// A number that changes whenever something is put on the global clipboard,
// even the text it already held, so the host learns of every copy. The
// clipboard service here is always the headless clipboard (see
// nsContentProcessWidgetFactory.h in gecko.patch), an nsBaseClipboard. It is
// looked up once: the pump asks after every event it runs.
int32_t clipboard_sequence() {
  using namespace mozilla;
  static nsBaseClipboard* clipboard = [] {
    nsCOMPtr<nsIClipboard> service = do_GetService("@mozilla.org/widget/clipboard;1");
    return static_cast<nsBaseClipboard*>(service.forget().take());
  }();
  if (!clipboard) return -1;
  return clipboard->GetNativeClipboardSequenceNumber(nsIClipboard::kGlobalClipboard)
      .unwrapOr(-1);
}
