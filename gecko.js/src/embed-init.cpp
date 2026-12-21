// XPCOM bring-up: NS_InitXPCOM + the directory-service / app-shell providers the
// minimal embedding needs, plus all the runtime prefs/services XRE_main would set.
// Split from the monolithic embed-xul.cpp. See embed-xul.h.
#include "embed-xul.h"
#include "nsUserIdleService.h"
#include "nsXULAppAPI.h"
#include "nsCommandLine.h"
#include "nsAppRunner.h"
#include "nsIProfileUnlocker.h"
#include "nsIToolkitProfile.h"
#include "mozilla/GenericFactory.h"
#include "mozilla/ModuleUtils.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include "mozilla/UniquePtr.h"
#include "nsPrintfCString.h"
// mach's generated app descriptor (see xul_init); it names its object sAppData
#define sAppData kGeneratedAppData
#include "application.ini.h"
#undef sAppData
// For the chrome build, NS_InitXPCOM is given binDir = the APP dir (/gre/browser)
// so resource:/// (NS_XPCOM_CURRENT_PROCESS_DIR) resolves to the Firefox front-end
// (its modules/sessionstore/... live under /gre/browser), while NS_GRE_DIR stays at
// the GRE (/gre) -- the standard Firefox GRE/app directory split. This provider
// mimics the parts of nsXREDirProvider the front-end needs: NS_GRE_DIR, the
// distribution directory (XRE_APP_DISTRIBUTION_DIR, where the enterprise
// policies read policies.json) and the NS_APP_PREFS_DEFAULTS_DIR_LIST (so
// $app/defaults/preferences/firefox.js loads -- without an omnijar, the pref
// service only finds the browser default prefs via this dir list), and the
// Linux Mozilla directories (XRE_SYS/USER_NATIVE_MANIFESTS, which the enterprise
// policy Certificates.Install needs). Everything else falls through to the
// default provider.
//
// It also answers the profile directories from the start, as nsXREDirProvider
// does once XRE has selected a profile. The startup caches look their directory
// up while they initialize: StartupCache during NS_InitXPCOM and ScriptPreloader
// on the first module import, both through ProfLDS. If it is missing then, they
// stay disabled for the whole session and every launch compiles the front-end's
// scripts from source again.
class GreDirProvider final : public nsIDirectoryServiceProvider2 {
 public:
  NS_DECL_ISUPPORTS
  GreDirProvider(const char* aGreDir, const char* aAppDir,
                 const char* aProfileDir)
      : mGreDir(aGreDir), mAppDir(aAppDir), mProfileDir(aProfileDir) {}
  NS_IMETHOD GetFile(const char* aProp, bool* aPersistent,
                     nsIFile** aResult) override {
    if (!strcmp(aProp, NS_GRE_DIR) || !strcmp(aProp, NS_GRE_BIN_DIR)) {
      *aPersistent = true;
      return NS_NewNativeLocalFile(mGreDir, aResult);
    }
    if (!strcmp(aProp, NS_APP_USER_PROFILE_50_DIR) ||
        !strcmp(aProp, NS_APP_USER_PROFILE_LOCAL_50_DIR) ||
        !strcmp(aProp, NS_APP_PREFS_50_DIR) ||
        !strcmp(aProp, NS_APP_PROFILE_DIR_STARTUP) ||
        !strcmp(aProp, NS_APP_PROFILE_LOCAL_DIR_STARTUP)) {
      *aPersistent = true;
      return NS_NewNativeLocalFile(mProfileDir, aResult);
    }
    if (!strcmp(aProp, NS_APP_PREFS_50_FILE)) {
      *aPersistent = true;
      return NS_NewNativeLocalFile(
          nsPrintfCString("%s/prefs.js", mProfileDir.get()), aResult);
    }
    if (!strcmp(aProp, XRE_APP_DISTRIBUTION_DIR)) {
      // $GRE/distribution, as nsXREDirProvider::GetFile resolves it.
      *aPersistent = true;
      nsresult rv = NS_NewNativeLocalFile(mGreDir, aResult);
      NS_ENSURE_SUCCESS(rv, rv);
      return (*aResult)->AppendNative("distribution"_ns);
    }
    // The Mozilla directories of a Linux system, as nsXREDirProvider::GetFile
    // resolves them: /usr/lib/mozilla for the system and ~/.mozilla for the user.
    // The enterprise policy Certificates.Install looks both up before it installs
    // anything (Policies.sys.mjs), so without them every certificate in
    // policies.json was dropped -- the OS's local CA among them, and with it every
    // TLS server inside the OS (NET::ERR_CERT_AUTHORITY_INVALID).
    if (!strcmp(aProp, XRE_SYS_NATIVE_MANIFESTS)) {
      *aPersistent = true;
      return NS_NewNativeLocalFile("/usr/lib/mozilla"_ns, aResult);
    }
    if (!strcmp(aProp, XRE_USER_NATIVE_MANIFESTS)) {
      // Like GetUserDataDirectoryHome: the legacy $HOME/.mozilla, and a failure
      // when the process has no home
      const char* home = getenv("HOME");
      if (!home || !*home) return NS_ERROR_FAILURE;
      *aPersistent = true;
      nsresult rv = NS_NewNativeLocalFile(nsDependentCString(home), aResult);
      NS_ENSURE_SUCCESS(rv, rv);
      return (*aResult)->AppendNative(".mozilla"_ns);
    }
    return NS_ERROR_FAILURE;
  }
  NS_IMETHOD GetFiles(const char* aProp, nsISimpleEnumerator** aResult) override {
    if (!strcmp(aProp, NS_APP_PREFS_DEFAULTS_DIR_LIST)) {
      nsCOMPtr<nsIFile> prefDir;
      nsresult rv = NS_NewNativeLocalFile(mAppDir, getter_AddRefs(prefDir));
      NS_ENSURE_SUCCESS(rv, rv);
      prefDir->AppendNative("defaults"_ns);
      prefDir->AppendNative("preferences"_ns);
      nsCOMArray<nsIFile> dirs;
      dirs.AppendObject(prefDir);
      rv = NS_NewArrayEnumerator(aResult, dirs, NS_GET_IID(nsIFile));
      NS_ENSURE_SUCCESS(rv, rv);
      return NS_SUCCESS_AGGREGATE_RESULT;
    }
    return NS_ERROR_FAILURE;
  }

 private:
  ~GreDirProvider() = default;
  nsCString mGreDir;
  nsCString mAppDir;
  nsCString mProfileDir;
};
NS_IMPL_ISUPPORTS(GreDirProvider, nsIDirectoryServiceProvider,
                  nsIDirectoryServiceProvider2)

// Reads a small text file whole (the startup cache keys). Empty if it is missing.
static nsCString ReadKeyFile(const nsACString& aPath) {
  nsAutoCString text;
  if (FILE* file = fopen(PromiseFlatCString(aPath).get(), "r")) {
    char buffer[256];
    size_t length = fread(buffer, 1, sizeof(buffer), file);
    fclose(file);
    text.Assign(buffer, length);
  }
  return std::move(text);
}

// Identifies the build the startup caches in a profile were written by. XRE
// clears them when compatibility.ini records another build, but this embedding
// skips that check, so without this a profile kept across an update would run
// bytecode compiled from the previous build's scripts. The bytecode depends on
// the JS engine, which changes only with a `mach build` and so with its build
// ID (aEngineBuildID, from the generated application.ini.h), and on the
// front-end's scripts, whose hash repack.mjs writes as the GRE's own key.
static nsCString StartupCacheKey(const char* aEngineBuildID, const char* aGreDir) {
  nsAutoCString key(aEngineBuildID);
  key.Append('\n');
  key.Append(ReadKeyFile(nsPrintfCString("%s/firedog-cache-key", aGreDir)));
  return std::move(key);
}

// Copies with read(2)/write(2) in large pieces. Every system call is a round trip
// to the kernel worker, so stdio's small buffered writes made copying the
// shipped caches (about 17 MB) take a second of the start. The copy is written
// beside the target and renamed over it at the end, so a copy cut short (the
// tab closed, a failed read) never leaves a truncated file under the real name.
static bool CopyWholeFile(const nsACString& aFrom, const nsACString& aTo) {
  int from = open(PromiseFlatCString(aFrom).get(), O_RDONLY);
  if (from < 0) return false;
  const nsPrintfCString part("%s.part", PromiseFlatCString(aTo).get());
  int to = open(part.get(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  bool ok = to >= 0;
  constexpr size_t kChunk = 4 << 20;
  mozilla::UniquePtr<char[]> buffer = mozilla::MakeUnique<char[]>(kChunk);
  for (ssize_t length; ok && (length = read(from, buffer.get(), kChunk)) != 0;) {
    if (length < 0) {
      ok = false;
      break;
    }
    for (ssize_t written = 0; ok && written < length;) {
      ssize_t n = write(to, buffer.get() + written, length - written);
      ok = n > 0;
      written += n;
    }
  }
  close(from);
  if (to >= 0 && close(to) != 0) ok = false;
  if (ok) ok = rename(part.get(), PromiseFlatCString(aTo).get()) == 0;
  if (!ok) unlink(part.get());
  return ok;
}

// Copies the files under aFrom that aTo does not have, keeping the directory
// tree. Existing files are left alone. Returns false if a copy failed.
static bool CopyMissingFiles(const nsACString& aFrom, const nsACString& aTo) {
  DIR* entries = opendir(PromiseFlatCString(aFrom).get());
  if (!entries) return false;
  mkdir(PromiseFlatCString(aTo).get(), 0755);
  bool ok = true;
  while (struct dirent* entry = readdir(entries)) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
        !strcmp(entry->d_name, "firedog-cache-key")) {
      continue;
    }
    const nsPrintfCString from("%s/%s", PromiseFlatCString(aFrom).get(), entry->d_name);
    const nsPrintfCString to("%s/%s", PromiseFlatCString(aTo).get(), entry->d_name);
    struct stat found;
    if (stat(from.get(), &found) != 0) {
      ok = false;
    } else if (S_ISDIR(found.st_mode)) {
      ok &= CopyMissingFiles(from, to);
    } else if (access(to.get(), F_OK) != 0) {
      ok &= CopyWholeFile(from, to);
    }
  }
  closedir(entries);
  return ok;
}

// Marks a profile whose copy from $GRE/profile has not finished (PrepareProfile)
static constexpr char kTemplateMarker[] = ".firedog-from-template";

// Starts a new profile from $GRE/profile when that was written by this very
// build (aKey, see StartupCacheKey). The packaging runs FireDog once in an empty
// profile and ships what Firefox created in it: the empty databases (NSS's
// cert9.db and key4.db, cookies, permissions, IndexedDB), the add-on manager's
// list of the built-in add-ons and the search engine settings. Creating these
// takes a new profile's first launch most of a second more than later ones.
// Nothing in them belongs to a learner: the databases hold no records and NSS
// no private keys, and the per-profile keys NSS and Firefox make are made when
// first needed. Only a profile that has nothing yet (besides its lock and the
// startup cache) gets them, so a learner's own profile is never touched;
// times.json, the creation date, is not shipped.
//
// A marker file is written before the copy and removed after it. A launch cut
// short in between (the learner closed the tab) leaves the marker, and the next
// launch copies the files still missing before Firefox has used the profile.
// If a copy fails, Firefox creates what is missing itself, as in any new
// profile, so the marker is removed then too.
static void PrepareProfile(const char* aProfileDir, const char* aGreDir,
                           const nsCString& aKey) {
  const nsPrintfCString marker("%s/%s", aProfileDir, kTemplateMarker);
  if (access(marker.get(), F_OK) != 0) {
    DIR* entries = opendir(aProfileDir);
    if (!entries) return;
    bool empty = true;
    while (struct dirent* entry = readdir(entries)) {
      if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..") &&
          strcmp(entry->d_name, "startupCache") && strcmp(entry->d_name, "lock") &&
          strcmp(entry->d_name, ".parentlock")) {
        empty = false;
      }
    }
    closedir(entries);
    if (!empty) return;
  }
  const nsPrintfCString seed("%s/profile", aGreDir);
  if (!ReadKeyFile(nsPrintfCString("%s/firedog-cache-key", seed.get())).Equals(aKey)) {
    unlink(marker.get());
    return;
  }
  if (FILE* file = fopen(marker.get(), "w")) fclose(file);
  bool ok = CopyMissingFiles(seed, nsDependentCString(aProfileDir));
  unlink(marker.get());
  printf("xul_init: new profile %s from the GRE\n", ok ? "started" : "partly started");
}

// Readies <profile>/startupCache for this build before NS_InitXPCOM (StartupCache
// reads its file during XPCOM init). A cache written by another build (aKey, see
// StartupCacheKey) is removed. A new or emptied one is filled from
// $GRE/startupCache when that was written by this very build: the packaging
// runs FireDog once and ships the caches it wrote, so that the first launch
// in a new profile loads the front-end's scripts as compiled bytecode instead
// of compiling them from source, which is most of a cold start's work.
static void PrepareStartupCache(const char* aProfileDir, const char* aGreDir,
                                const nsCString& aKey) {
  nsAutoCString dir(aProfileDir);
  dir.AppendLiteral("/startupCache");
  const nsPrintfCString keyPath("%s/firedog-cache-key", dir.get());
  if (ReadKeyFile(keyPath).Equals(aKey)) return;
  auto empty = [&dir]() {
    DIR* entries = opendir(dir.get());
    if (!entries) return false;
    while (struct dirent* entry = readdir(entries)) {
      if (entry->d_name[0] == '.') continue;
      unlink(nsPrintfCString("%s/%s", dir.get(), entry->d_name).get());
    }
    closedir(entries);
    return true;
  };
  if (!empty()) mkdir(dir.get(), 0755);
  const nsPrintfCString seed("%s/startupCache", aGreDir);
  const char* outcome = "empty";
  if (ReadKeyFile(nsPrintfCString("%s/firedog-cache-key", seed.get())).Equals(aKey)) {
    bool seeded = false;
    if (DIR* entries = opendir(seed.get())) {
      seeded = true;
      while (struct dirent* entry = readdir(entries)) {
        if (entry->d_name[0] == '.' || !strcmp(entry->d_name, "firedog-cache-key")) continue;
        seeded &= CopyWholeFile(nsPrintfCString("%s/%s", seed.get(), entry->d_name),
                                nsPrintfCString("%s/%s", dir.get(), entry->d_name));
      }
      closedir(entries);
    }
    if (!seeded) {
      // A copy that failed part way (the disk is full) leaves no half of a
      // cache, and no key either, so that the next launch seeds it again
      empty();
      printf("xul_init: startup cache could not be seeded from the GRE\n");
      return;
    }
    outcome = "seeded from the GRE";
  }
  // The key goes last, so that a launch cut short during the copy redoes it
  if (FILE* file = fopen(keyPath.get(), "w")) {
    fwrite(aKey.get(), 1, aKey.Length(), file);
    fclose(file);
  }
  printf("xul_init: startup cache reset for this build (%s)\n", outcome);
}

// The headless widget toolkit registers no nsIAppShell (NS_APPSHELL_CID): a pure
// headless build is unusual -- Firefox --headless piggybacks on the GTK appshell,
// which carries NS_APPSHELL_CID. nsAppStartup::Init() does do_GetService(that CID)
// and propagates the failure, so without an appshell @mozilla.org/toolkit/app-startup;1
// resolves to FACTORY_NOT_REGISTERED and the front-end's Services.startup throws,
// which aborts tabbrowser init (gBrowser stays undefined). We pump the event loop
// with SpinEventLoopUntil and have no native event source, so a no-op appshell that
// merely satisfies the service dependency is sufficient.
class EmbedAppShell final : public nsBaseAppShell {
 public:
  EmbedAppShell() = default;
  nsresult InitShell() { return Init(); }

  // Init() makes the appshell the main thread's observer. nsBaseAppShell then
  // looks for native events before each event the thread runs, and as there are
  // none, it queues a dummy event whenever the thread would sleep: the main
  // thread never slept and spent a core on dummy events while the page was still.
  NS_IMETHOD OnProcessNextEvent(nsIThreadInternal*, bool) override {
    return NS_OK;
  }
  NS_IMETHOD AfterProcessNextEvent(nsIThreadInternal*, bool) override {
    return NS_OK;
  }

 protected:
  ~EmbedAppShell() override = default;
  void ScheduleNativeEventCallback() override {}
  bool ProcessNextNativeEvent(bool) override { return false; }
};

class EmbedAppShellFactory final : public nsIFactory {
 public:
  NS_DECL_ISUPPORTS
  explicit EmbedAppShellFactory(nsIAppShell* aShell) : mShell(aShell) {}
  NS_IMETHOD CreateInstance(const nsIID& aIID, void** aResult) override {
    return mShell->QueryInterface(aIID, aResult);
  }

 private:
  ~EmbedAppShellFactory() = default;
  nsCOMPtr<nsIAppShell> mShell;
};
NS_IMPL_ISUPPORTS(EmbedAppShellFactory, nsIFactory)

// The cairo-headless toolkit registers no platform user-idle service
// (@mozilla.org/widget/useridleservice;1 lives in widget/{gtk,...}/components.conf,
// none built here). Front-end code does
// `Cc['@mozilla.org/widget/useridleservice;1'].getService(...)` -- e.g.
// SessionStore's SessionSaver.sys.mjs -- and throws "Cc[...] is undefined" when the
// contract is unregistered. Register the GENERIC nsUserIdleService: its base
// PollIdleTime() returns false (no OS idle polling, correct for headless; idle is
// still tracked via the internal timer / ResetIdleTimeOut machinery), so consumers
// get a working nsIUserIdleService. A trivial subclass exposes the protected base
// constructor for the generic factory.
class EmbedUserIdleService final : public nsUserIdleService {
 public:
  EmbedUserIdleService() = default;

 protected:
  ~EmbedUserIdleService() override = default;
};
NS_GENERIC_FACTORY_CONSTRUCTOR(EmbedUserIdleService)
// Fresh CID for our factory; consumers use the contract id, not this CID.
#define EMBED_USERIDLE_CID                           \
  {                                                  \
    0x6f3a1c84, 0x9b2d, 0x4e57, {                    \
      0xa1, 0x0c, 0x3d, 0x82, 0x6b, 0x4f, 0x91, 0xe3 \
    }                                                \
  }

// Defined in widget/nsTransferable.cpp (emscripten only): registers the widget
// components the cairo-headless toolkit omits (transferable / format converter /
// clipboard helper).
extern "C" void WasmRegisterWidgetComponents();

extern "C" EMSCRIPTEN_KEEPALIVE int xul_init(const char* greDir) {
  printf("xul_init: GRE dir = %s\n", greDir);
  fflush(stdout);
  // Note: /dev/shm (needed by Gecko's shm_open-based IPC shared memory) is created
  // by the WasmFS patch in patch-emsdk-wasmfs.mjs -- it can't be mkdir'd here
  // because WasmFS's /dev is mode 0555 (mkdir returns EACCES).

  // String `fs:`/`profile:` paths are served by WasmFS's NATIVE OPFS backend:
  // ranged sync-access-handle I/O on a dedicated worker, with NO round-trip to the
  // page main thread -- the fast path (the proxy-to-R ProviderBackend below is only
  // for custom JS providers). Mount it ONCE at /opfs, which maps to the OPFS root;
  // GRE_DIR / PROFILE_DIR then point at /opfs/<path> (index.ts). Safe to create
  // here: xul_init runs on the app pthread (PROXY_TO_PTHREAD), not the browser main
  // thread -- creating the backend on the main thread would deadlock waiting for the
  // OPFS worker to spawn (see emscripten/wasmfs.h).
  // GECKO_SKIP_OPFS: diagnostic for the nested (interpreter-in-interpreter)
  // case. Creating the OPFS backend proxies to spawn an OPFS worker and the app
  // pthread blocks for it; under the in-process interpreter the inner app pthread
  // runs synchronously and cannot yield, so this deadlocks. Skipping it falls the
  // profile back to the default in-memory WasmFS backend (mkdir creates /opfs/*).
#if defined(__EMSCRIPTEN__)
  if (getenv("GECKO_OPFS_MOUNT") && !getenv("GECKO_SKIP_OPFS")) {
    backend_t ob = wasmfs_create_opfs_backend();
    int orv = wasmfs_create_directory("/opfs", 0777, ob);
    printf("xul_init: mounted /opfs (native OPFS backend) rv=%d\n", orv);
    fflush(stdout);
  } else {
    printf("xul_init: OPFS mount skipped (GECKO_SKIP_OPFS or no mount)\n");
    fflush(stdout);
  }

  // Mount the GRE provider backend at greDir BEFORE NS_InitXPCOM reads any GRE
  // resource. When an `fs` provider OBJECT is registered (index.ts sets
  // GECKO_GRE_PROVIDER + GRE_DIR=/gre), greDir is the empty /gre and we mount a
  // pass-through ProviderBackend there: readdir/stat/read are served live from the
  // provider (Module.geckoProviders[0]). (String paths use /opfs above instead;
  // gecko.data stays baked at /gre-baked for the no-`fs` case.)
  // (emsdk-patches/provider_backend.h + build/provider-fs.js.)
  if (getenv("GECKO_GRE_PROVIDER")) {
    backend_t gb = wasmfs_create_provider_backend(/*mountId=*/0);
    int grv = wasmfs_create_directory(greDir, 0555, gb);
    printf("xul_init: mounted %s (GRE provider backend) rv=%d\n", greDir, grv);
    fflush(stdout);
  }

#endif

  // Content build: binDir = the GRE (/gre), no provider. Chrome build: binDir = the
  // APP dir (/gre/browser) so resource:/// points at the Firefox front-end, with a
  // provider supplying NS_GRE_DIR = /gre.
  bool chrome = getenv("GECKO_CHROME") != nullptr;
  // The full chrome runs in a real top-level XUL window. With the headless widget
  // toolkit, AppWindow only uses CreateHeadlessWidget() when gfxPlatform::IsHeadless()
  // is true (otherwise it calls the platform CreateTopLevelWindow(), which the
  // headless backend never defines -> abort stub). IsHeadless() is keyed off
  // MOZ_HEADLESS, so set it before any gfx init. Chrome-only to avoid touching the
  // content build's behavior.
  if (chrome) setenv("MOZ_HEADLESS", "1", 1);

  // Disable e10s/Fission DETERMINISTICALLY. mozilla::BrowserTabsRemoteAutostart()
  // defaults e10s ON and IGNORES the browser.tabs.remote.autostart pref -- its only
  // off-switch is the MOZ_FORCE_DISABLE_E10S env var (read once via PR_GetEnv and
  // cached). index.html sets it in Module.ENV, but that's fragile (harness drift /
  // env not yet visible to PR_GetEnv when e10s is first computed); if it's missed,
  // e10s turns on -> tabs + the extension background try to load REMOTE -> the child
  // process launch hits `socketpair` (unsupported here) -> "Failed to launch tab
  // subprocess" -> pages stick at about:blank AND the extension background MM is torn
  // down ("Message manager was disconnected before receiving
  // Extension:BackgroundViewLoaded"). Setting the env here in C++, on the main
  // thread before NS_InitXPCOM (and thus before any e10s/window/tab creation),
  // guarantees PR_GetEnv sees it. (Single process: no content/extension subprocess
  // can exist.) The prefs set later in xul_init are belt-and-suspenders.
  setenv("MOZ_FORCE_DISABLE_E10S", "1", 1);

  printf("xul_init: DBG post-mounts chrome=%d, making binDir\n", chrome);
  fflush(stdout);
  nsAutoCString binPath(greDir);
  if (chrome) binPath.AppendLiteral("/browser");
  nsCOMPtr<nsIFile> binDir;
  nsresult rv = NS_NewNativeLocalFile(binPath, getter_AddRefs(binDir));
  printf("xul_init: DBG NS_NewNativeLocalFile rv=0x%08x\n", (unsigned)rv);
  fflush(stdout);
  if (NS_FAILED(rv)) {
    printf("xul_init: NS_NewNativeLocalFile FAILED rv=0x%08x\n", (unsigned)rv);
    fflush(stdout);
    return (int)rv;
  }

  // Populate Services.appinfo (nsIXULAppInfo). XRE_main normally sets the global
  // gAppData from the app's nsXREAppData; this minimal embedding skips XRE, so
  // point gAppData at a static app descriptor. Values mirror a Firefox build (ID
  // is the Firefox application id, so add-ons targeting Firefox match, and
  // runtime.getBrowserInfo().version is defined). Set it before NS_InitXPCOM, as
  // XRE does: the component manager reads the chrome manifests during init and
  // drops every entry flagged application={id} that does not match the running
  // application. With gAppData still null, that dropped BrowserComponents'
  // "category app-startup nsBrowserGlue", so the Firefox front-end's startup
  // (BrowserGlue: SessionStore, the desktop actors, the first-window tasks)
  // never ran.
  // The descriptor is the one `mach build` generates from
  // browser/app/application.ini.in (application.ini.h, as nsBrowserApp.cpp
  // includes it), so the version and the build ID are this build's own. The
  // build ID is the time of that `mach build`. repack.mjs, which builds the
  // front-end FireDog ships, writes the time of the repack into
  // $GRE/application.ini, and the later of the two is used: the add-on manager
  // rescans the built-in add-ons only when the build ID changes
  // (XPIProvider's extensions.lastAppBuildId), and a repack alone can add or
  // remove them.
  static mozilla::XREAppData sAppData(kGeneratedAppData);
  {
    mozilla::XREAppData repacked(kGeneratedAppData);
    nsCOMPtr<nsIFile> ini;
    if (NS_SUCCEEDED(NS_NewNativeLocalFile(
            nsPrintfCString("%s/application.ini", greDir), getter_AddRefs(ini))) &&
        NS_SUCCEEDED(XRE_ParseAppData(ini, repacked)) &&
        strcmp(repacked.buildID, sAppData.buildID) > 0) {
      sAppData.buildID = repacked.buildID;
    }
  }
  gAppData = &sAppData;
  printf("xul_init: set gAppData (appinfo version=%s, build ID=%s)\n",
         (const char*)sAppData.version, (const char*)sAppData.buildID);
  fflush(stdout);

  const char* profPath = getenv("PROFILE_DIR");
  if (!profPath || !*profPath) profPath = "/profile";
  // Mount the persistent /profile provider backend (WasmFS) before anything
  // touches the profile, so cookies/IndexedDB/places persist via the consumer's
  // FsProvider. PrepareProfile and PrepareStartupCache below create directories
  // in it; mounted after them, the mount would find profPath taken (EEXIST) and
  // the profile would silently live in memory. Gated on the ENV flag index.ts
  // sets when a profile provider exists (the JS Module.geckoProviders the hooks
  // read isn't visible on this pthread, but ENV is). Backend + hooks:
  // emsdk-patches/provider_backend.h + build/provider-fs.js.
#if defined(__EMSCRIPTEN__)
  if (getenv("GECKO_PROFILE_PROVIDER")) {
    backend_t pb = wasmfs_create_provider_backend(/*mountId=*/1);
    int mrv = wasmfs_create_directory(profPath, 0777, pb);
    printf("xul_init: mounted persistent %s (provider backend) rv=%d\n", profPath, mrv);
    fflush(stdout);
  }
#endif
  // Lock the profile as XRE does when it selects one, before anything here
  // changes it, and hand the lock to XRE once XPCOM is up. Without the lock
  // nsIXULRuntime.replacedLockTime throws, which aborts BrowserGlue's
  // first-window startup (_maybeOfferProfileReset) before the
  // browser-first-window-ready tasks run. A profile another FireDog holds is
  // not opened, as Firefox refuses it: two of them writing its databases and
  // caches would corrupt them.
  for (uint32_t slash = 1; slash <= strlen(profPath); slash++) {
    if (profPath[slash] == '/' || profPath[slash] == '\0') {
      mkdir(nsAutoCString(Substring(nsDependentCString(profPath), 0, slash)).get(), 0755);
    }
  }
  static nsCOMPtr<nsIProfileLock> sProfileLock;
  {
    nsCOMPtr<nsIFile> profDir;
    rv = NS_NewNativeLocalFile(nsDependentCString(profPath), getter_AddRefs(profDir));
    if (NS_SUCCEEDED(rv)) {
      rv = NS_LockProfilePath(profDir, profDir, nullptr, getter_AddRefs(sProfileLock));
    }
    printf("xul_init: profile lock rv=0x%08x\n", (unsigned)rv);
    fflush(stdout);
    if (NS_FAILED(rv)) {
      printf("xul_init: the profile %s is in use by another FireDog\n", profPath);
      fflush(stdout);
      return (int)rv;
    }
  }

  const nsCString cacheKey = StartupCacheKey(kGeneratedAppData.buildID, greDir);
  PrepareProfile(profPath, greDir, cacheKey);
  PrepareStartupCache(profPath, greDir, cacheKey);

  printf("xul_init: calling NS_InitXPCOM (binDir=%s)...\n", binPath.get());
  fflush(stdout);
  nsCOMPtr<nsIServiceManager> servMan;
  nsCOMPtr<nsIDirectoryServiceProvider> provider;
  if (chrome) provider = new GreDirProvider(greDir, binPath.get(), profPath);
  rv = NS_InitXPCOM(getter_AddRefs(servMan), binDir, provider);
  printf("xul_init: NS_InitXPCOM returned rv=0x%08x (%s)\n", (unsigned)rv,
         NS_SUCCEEDED(rv) ? "SUCCESS" : "FAIL");
  fflush(stdout);

  if (NS_SUCCEEDED(rv)) {
    // The cairo-headless toolkit doesn't register the platform widget components
    // (transferable / html format converter / clipboard helper live in
    // widget/{gtk,...}/components.conf, none built here). Register them at runtime
    // so editor copy/cut/paste can build transferables. See widget/nsTransferable.cpp.
    WasmRegisterWidgetComponents();

    // Register the headless user-idle service (see EmbedUserIdleService above) so
    // @mozilla.org/widget/useridleservice;1 resolves -- otherwise SessionSaver and
    // other front-end consumers throw "Cc[...] is undefined".
    {
      nsCOMPtr<nsIComponentRegistrar> ireg;
      NS_GetComponentRegistrar(getter_AddRefs(ireg));
      bool idlePresent = false;
      if (ireg &&
          !(NS_SUCCEEDED(ireg->IsContractIDRegistered(
                "@mozilla.org/widget/useridleservice;1", &idlePresent)) &&
            idlePresent)) {
        static NS_DEFINE_CID(kIdleCID, EMBED_USERIDLE_CID);
        RefPtr<mozilla::GenericFactory> ifac =
            new mozilla::GenericFactory(EmbedUserIdleServiceConstructor);
        nsresult irv =
            ireg->RegisterFactory(kIdleCID, "UserIdleService",
                                  "@mozilla.org/widget/useridleservice;1", ifac);
        printf("xul_init: registered headless user-idle service rv=0x%08x\n",
               (unsigned)irv);
        fflush(stdout);
      }
    }

    // Initialize sqlite for mozStorage. XREMain normally constructs an
    // AutoSQLiteLifetime to call sqlite3_config()/sqlite3_initialize(); this
    // minimal embedding skips XRE, so AutoSQLiteLifetime::Init() never runs and
    // AutoSQLiteLifetime::sResult stays at its default SQLITE_MISUSE. The storage
    // service (mozStorage) then fails to construct -> do_GetService returns null ->
    // every DB open (cookies/IndexedDB/places) null-derefs. Construct it here
    // (leaked, process-lifetime) before anything touches storage.
    new mozilla::AutoSQLiteLifetime();
    printf("xul_init: AutoSQLiteLifetime initialized, getInitResult=%d\n",
           mozilla::AutoSQLiteLifetime::getInitResult());
    fflush(stdout);

    // Chrome build: register a no-op nsIAppShell under NS_APPSHELL_CID so
    // nsAppStartup (Services.startup) can construct -- see EmbedAppShell. Must
    // happen before the app-startup category / front-end run.
    if (chrome) {
      nsCOMPtr<nsIComponentRegistrar> reg;
      NS_GetComponentRegistrar(getter_AddRefs(reg));
      if (reg) {
        RefPtr<EmbedAppShell> shell = new EmbedAppShell();
        nsresult srv = shell->InitShell();
        static NS_DEFINE_CID(kAppShellCID, NS_APPSHELL_CID);
        RefPtr<EmbedAppShellFactory> fac = new EmbedAppShellFactory(shell);
        nsresult rrv = reg->RegisterFactory(
            kAppShellCID, "EmbedAppShell",
            "@mozilla.org/widget/appshell/headless;1", fac);
        printf("xul_init: registered headless appshell init=0x%08x reg=0x%08x\n",
               (unsigned)srv, (unsigned)rrv);
        fflush(stdout);
      }

      // XRE normally records these startup timestamps; this embedding skips XRE,
      // so nsAppStartup::GetStartupInfo() returns an object missing .start/.main
      // and the front-end (tabs.js) throws reading getStartupInfo().start. Record
      // them now (monotonic from Now()) so getStartupInfo() yields valid Dates.
      mozilla::TimeStamp now = mozilla::TimeStamp::Now();
      mozilla::StartupTimeline::Record(
          mozilla::StartupTimeline::PROCESS_CREATION, now);
      mozilla::StartupTimeline::Record(mozilla::StartupTimeline::START, now);
      mozilla::StartupTimeline::Record(mozilla::StartupTimeline::MAIN, now);
      printf("xul_init: recorded startup timeline\n");
      fflush(stdout);

#if !defined(__EMSCRIPTEN__)
      // BrowserOS skips XREMain. Read prefs.js and user.js before startUrl
      // chooses the homepage and before setting our single-process prefs
      // (InitializeUserPrefs resets any user values set so far). NS_InitXPCOM
      // has already initialized the JS context.
      mozilla::Preferences::InitializeUserPrefs();
      mozilla::Preferences::FinishInitializingUserPrefs();
#endif

      // Single process: no content process exists, so tabs must be non-remote
      // (a remote <browser> would have a null remoteTab and RemoteWebNavigation
      // throws). MOZ_FORCE_DISABLE_E10S + these prefs keep tab browsers in-process.
      mozilla::Preferences::SetBool("browser.tabs.remote.autostart", false);
      mozilla::Preferences::SetBool("fission.autostart", false);
      mozilla::Preferences::SetBool("browser.tabs.remote.force-enable", false);
      // WebExtensions also have no separate process here -> run them in-process.
      mozilla::Preferences::SetBool("extensions.webextensions.remote", false);
      // Don't reject add-ons whose strict_max_version is below our app version
      // (153.0a1). AddonManager defaults gCheckCompatibility=true and reads
      // extensions.checkCompatibility.nightly (our build is a1 -> NIGHTLY_BUILD);
      // real Nightly sets this false in its default prefs so add-ons aren't blocked
      // by maxVersion, but we don't ship those, so installs failed with
      // addon-install-error-incompatible. Must be set BEFORE addons-startup below.
      mozilla::Preferences::SetBool("extensions.checkCompatibility.nightly", false);
      // Don't require signed add-ons. We also skip the signature *verification* step
      // (XPIInstall shouldVerifySignedState) because the async NSS verifier
      // (openSignedAppFileAsync) never completes in this wasm build -> install hangs
      // forever at "Verifying". This pref keeps the requirement consistent with that.
      mozilla::Preferences::SetBool("xpinstall.signatures.required", false);
      // During install, XPIInstall.loadManifest fetches the add-on's AMO metadata
      // (AddonRepository.cacheAddons -> a network request to addons.mozilla.org). Over
      // WISP that request never returns, so the install hangs forever at "Verifying"
      // (right after loadManifest, before staging). Disable the AMO metadata cache so
      // cacheAddons/getCachedAddonByID short-circuit (no fetch); the add-on installs
      // without ratings/screenshots metadata, which we don't use.
      mozilla::Preferences::SetBool("extensions.getAddons.cache.enabled", false);
      printf("xul_init: forced non-remote tabs + extensions (single process)\n");
      fflush(stdout);
    }

    // No socket/network process: we have no subprocess support, and networking is
    // in-process over WISP. With network.process.enabled at its desktop default
    // (true), Gecko repeatedly tries (and fails) to launch the socket subprocess
    // ("Failed to launch socket subprocess"), leaving the IPC I/O thread's libevent
    // pump spinning on a perpetually-ready wakeup pipe (~113k select()/s at idle).
    // Force it off so the socket process is never attempted -> the IPC pump idles.
    mozilla::Preferences::SetBool("network.process.enabled", false);
    mozilla::Preferences::SetBool(
        "network.http.network_access_on_socket_process.enabled", false);
    printf("xul_init: disabled socket/network process (single process)\n");
    fflush(stdout);

    // Stylo thread count. Kept SEQUENTIAL (1) deliberately: build-std+atomics makes
    // parallel stylo *work* (no more "thread handle already set" abort, threads spawn
    // fine), but measured on a style-bound page (css-stress, 2400 elems, ~91% style
    // recalc) it REGRESSES monotonically with thread count (1->170ms, 4->174ms,
    // 8->188ms per restyle). The emscripten cross-thread sync tax (Atomics futex
    // wake/wait + spin contention in rayon's work-stealing join) exceeds the
    // parallelism benefit for fine-grained style traversal. So sequential is faster
    // here. Override with GECKO_STYLO_THREADS to re-measure (e.g. if the sync tax is
    // ever reduced). See bench/RESULTS.md.
    int styloThreads = 1;
    if (const char* st = getenv("GECKO_STYLO_THREADS")) { int v = atoi(st); if (v != 0) styloThreads = v; }
    mozilla::Preferences::SetInt("layout.css.stylo-threads", styloThreads);
    printf("xul_init: set layout.css.stylo-threads=%d\n", styloThreads);

    // Disable the shared-memory UA stylesheet cache. It exists only to share the
    // built-in UA sheets across CONTENT PROCESSES; this is a single-process build
    // (no e10s/Fission), so it's pure overhead -- and Stylo's to_shmem builder
    // (Servo_SharedMemoryBuilder_AddStylesheet) panics on the larger chrome UA
    // sheet set (RustMozCrash in to_shmem::SharedMemoryBuilder::alloc), which
    // blocks the chrome front-end from loading. Off => UA sheets load per-process.
    mozilla::Preferences::SetBool("layout.css.shared-memory-ua-sheets.enabled", false);
    printf("xul_init: disabled shared-memory UA sheets (single-process)\n");

    // ALWAYS-ACTIVE: a windowless browser is "inactive" by default. An inactive
    // top-level throttles its refresh driver to the background frame rate
    // (~1fps via layout.throttled_frame_rate), so content requestAnimationFrame,
    // CSS animations/transitions, smooth scroll and <video> run at ~0.5fps even
    // though setTimeout is unaffected. We are an embedder that is always presenting
    // the page, so force it active so the refresh driver ticks at the full frame
    // rate. (Measured: software-mode rAF 0.5fps -> 60fps. Previously this pref was
    // set only under GECKO_GPU, where it was also needed to avoid an early-return in
    // PaintAndRequestComposite.)
    mozilla::Preferences::SetBool("layout.testing.top-level-always-active", true);

    // MEDIA AUTOPLAY: a windowless browser is never a foreground/active *tab* in the
    // media sense, so HTMLMediaElement::Play parks autoplay as a pending promise and
    // only frame 1 is ever rendered:
    //   - MediaPlaybackDelayPolicy::ShouldDelayPlayback() delays Play() for an
    //     inactive tab; block-autoplay-until-in-foreground=false short-circuits it.
    //   - media.autoplay.default defaults to 1 (Blocked); 0 (Allowed) lets <video>
    //     autoplay outright.
    //   - suspend-background-video would suspend the decoder for a "hidden" tab.
    // These let host-WebCodecs-decoded <video> actually play (see the WebCodecsProxy
    // PlatformDecoderModule + lib/webcodecs-bridge.js).
    mozilla::Preferences::SetBool("media.block-autoplay-until-in-foreground", false);
    mozilla::Preferences::SetInt("media.autoplay.default", 0 /* Allowed */);
    mozilla::Preferences::SetBool("media.suspend-background-video.enabled", false);
    printf("xul_init: enabled media autoplay (no foreground-delay/suspend)\n");

    // Follow the HOST browser's prefers-color-scheme. The loader's preRun reads
    // window.matchMedia('(prefers-color-scheme: dark)') and passes it as GECKO_DARK;
    // setting ui.systemUsesDarkTheme overrides LookAndFeel::NativeGetInt
    // (nsXPLookAndFeel::GetIntValue checks this pref first), so BOTH the default
    // chrome theme and content prefers-color-scheme track the host. Unset => the
    // native headless default (light). (Initial detection only; a host scheme flip
    // mid-session would need the loader to re-push the pref.)
    if (const char* d = getenv("GECKO_DARK")) {
      mozilla::Preferences::SetInt("ui.systemUsesDarkTheme", atoi(d) ? 1 : 0);
      printf("xul_init: ui.systemUsesDarkTheme=%d (from host prefers-color-scheme)\n",
             atoi(d) ? 1 : 0);
    }

    // GPU compositing (GECKO_GPU=1 / index.html?gpu=1): force in-process hardware
    // WebRender presenting to the page <canvas> via WebGL2 (GLContextProviderEmscripten).
    // Set here so it is REPRODUCIBLE -- these were previously hand-added to the staged
    // greprefs.js, which stage-gre.sh regenerates from dist/bin from scratch, silently
    // dropping them (-> WebRender falls back to software/disabled -> white canvas).
    // Gated on the env so the default software RenderDocument+blit path is unchanged.
    if (getenv("GECKO_GPU")) {
      // hardware WebRender (not the software backend), single in-process compositor.
      mozilla::Preferences::SetBool("gfx.webrender.all", true);
      mozilla::Preferences::SetBool("gfx.webrender.software", false);
      mozilla::Preferences::SetBool("layers.acceleration.force-enabled", true);
      mozilla::Preferences::SetBool("layers.gpu-process.enabled", false);
      // WebGL2 can't losslessly emulate glMapBufferRange, so WebRender's PBO GPU-cache
      // uploads corrupt; force direct texSubImage uploads (this made primitives render).
      mozilla::Preferences::SetBool("gfx.webrender.pbo-uploads", false);
      // Nightly defaults to gleam's ErrorReactingGl (a synchronous glGetError after
      // EVERY GL call). With the compositor context now LOCAL on the Renderer thread
      // (OffscreenCanvas, no proxy), each glGetError is a real GPU sync that stalls the
      // pipeline (~0.2 cores of glGetError on a GL-heavy page). Disable it (release
      // behavior). [pref backs StaticPrefs::gfx_webrender_panic_on_gl_error]
      mozilla::Preferences::SetBool("gfx.webrender.panic-on-gl-error", false);
      // Async pan/zoom (APZ): handle scrolling on the compositor (async scroll
      // transform sampled per composite) instead of a synchronous main-thread
      // display-list rebuild per wheel tick. gfxPlatform::AsyncPanZoomEnabled is
      // patched to honor this pref on emscripten (the e10s gate is skipped).
      // Gated on GECKO_APZ so it can be A/B'd against the legacy main-thread scroll.
      if (getenv("GECKO_APZ")) {
        mozilla::Preferences::SetBool("layers.async-pan-zoom.enabled", true);
        printf("xul_init: GECKO_APZ -> async pan/zoom enabled\n");
      }
      printf("xul_init: GECKO_GPU -> forced hardware WebRender prefs\n");
      fflush(stdout);
    } else {
      // Software (non-GPU) mode paints via xul_paint (RenderDocument) and blits to
      // #screen through a 2D context. The compositor must therefore NOT create a
      // hardware GL context: CreateForCompositorWidget targets #screen and would call
      // transferControlToOffscreen(#screen), which throws InvalidStateError because
      // #screen already has a 2D rendering context. Our gfxPlatform patch enables
      // HW_COMPOSITING even headless (for GPU mode), so without this the compositor
      // goes hardware here too. Force software WebRender (SWGL) -> no GL context on
      // #screen. (SWGL never presents in this mode; RenderDocument is the paint path.)
      mozilla::Preferences::SetBool("gfx.webrender.software", true);
      printf("xul_init: no GECKO_GPU -> forced software WebRender (SWGL)\n");
      fflush(stdout);
    }

    // Smooth scrolling: animated over several refresh-driver ticks. With the GPU
    // compositor presenting continuously (the paint loop composites every frame),
    // the animation is visible, so keep it enabled (it was forced off under the
    // old one-snapshot-per-event software model).
    mozilla::Preferences::SetBool("general.smoothScroll", true);
    // Keep the text caret solid (no blink) so a single rendered snapshot always
    // shows it in focused inputs -- a blinking caret would be invisible ~half the
    // time. Paired with RenderDocumentFlags::DrawCaret in xul_paint.
    mozilla::Preferences::SetInt("ui.caretBlinkTime", 0);
    // Disable the slow-script watchdog ("a web page is slowing down your browser").
    // This is a JIT-less interpreter-only wasm build, so content scripts routinely
    // exceed the 10s/5s defaults and trip the notification. 0 == no limit (same as
    // the chrome default dom.max_chrome_script_run_time=0). Live StaticPrefs.
    mozilla::Preferences::SetInt("dom.max_script_run_time", 0);
    mozilla::Preferences::SetInt("dom.max_ext_content_script_run_time", 0);
    // Diagnostic (opt-in, ?contentconsole / GECKO_CONTENT_CONSOLE=1): route
    // content + extension-page console.* to stdout. Off by default (verbose).
    // Chrome console already goes to stdout; extension BACKGROUND pages are
    // "content" so their logs are otherwise invisible -- needed to see why an
    // extension (e.g. uBlock Origin) misbehaves.
    if (getenv("GECKO_CONTENT_CONSOLE")) {
      mozilla::Preferences::SetBool("devtools.console.stdout.content", true);
      printf("xul_init: devtools.console.stdout.content=true (diagnostic)\n");
      fflush(stdout);
    }
    // Top-level data: URL navigations are blocked by default (anti-phishing),
    // which silently aborts our LoadURI(data:...) -> the doc never leaves
    // about:blank. Allow them for this embedding.
    mozilla::Preferences::SetBool(
        "security.data_uri.block_toplevel_data_uri_navigations", false);
    printf("xul_init: allowed top-level data: navigations\n");

    // Force IPv4: emscripten SOCKFS builds its WebSocket URL as ws://addr:port and
    // parses it with a regex that can't handle the colons in an IPv6 literal, so an
    // AAAA/IPv6 connect attempt is unusable. WISP carries IPv4 fine.
    // BrowserOS's sockets carry IPv6, so the BrowserOS build keeps it: `localhost` is
    // then tried as 127.0.0.1 and ::1, and a server listening on ::1 only (Vite's
    // default) opens as in Firefox on Linux.
#if defined(__EMSCRIPTEN__)
    mozilla::Preferences::SetBool("network.dns.disableIPv6", true);
    printf("xul_init: disabled IPv6 (SOCKFS ws:// url can't encode IPv6 literals)\n");
#endif

    // Disable browser services not needed for rendering that stall/crash in this
    // minimal embedding. The big one: Safe Browsing / tracking protection run the
    // URL classifier, which SUSPENDS the channel pending an exception list loaded
    // via IndexedDB (NS_ERROR_FACTORY_NOT_REGISTERED here) -> the navigation hangs
    // at about:blank forever. Predictor/captive-portal are likewise unneeded.
    static const char* kDisableBool[] = {
        "browser.safebrowsing.malware.enabled",
        "browser.safebrowsing.phishing.enabled",
        "browser.safebrowsing.blockedURIs.enabled",
        "browser.safebrowsing.downloads.enabled",
        "privacy.trackingprotection.enabled",
        "privacy.trackingprotection.pbmode.enabled",
        "privacy.trackingprotection.annotate_channels",
        "privacy.trackingprotection.antifraud.annotate_channels",
        "privacy.trackingprotection.consentmanager.annotate_channels",
        "privacy.trackingprotection.emailtracking.enabled",
        "privacy.trackingprotection.cryptomining.enabled",
        "privacy.trackingprotection.fingerprinting.enabled",
        "network.predictor.enabled",
        "network.captive-portal-service.enabled",
    };
    for (auto* p : kDisableBool) mozilla::Preferences::SetBool(p, false);
    printf("xul_init: disabled safe-browsing / tracking-protection / predictor\n");

    // HTTP disk cache (Cache2) writes entries under ProfD/cache2. On the default
    // OPFS profile that makes every cache write()/flush() a proxied round-trip to
    // the OPFS worker (__wasmfs_opfs_write_access) -- the single biggest named
    // function on a cold page load, and pure overhead for a session-scoped browser.
    // Keep the in-memory cache; disable the disk cache unless the embedder opts into
    // cross-session persistence with GECKO_DISK_CACHE.
    if (!getenv("GECKO_DISK_CACHE")) {
      mozilla::Preferences::SetBool("browser.cache.disk.enable", false);
      printf("xul_init: disabled HTTP disk cache (set GECKO_DISK_CACHE=1 to persist)\n");
    }

    // User-Agent: the wasm/emscripten build computes a non-desktop platform token
    // (OSCPU), so sites like Google sniff it as an unknown/limited browser and
    // serve a stripped-down page. Override with a standard desktop Firefox UA for
    // this Gecko version so we get the normal modern content.
    {
      nsCOMPtr<nsIHttpProtocolHandler> http =
          do_GetService("@mozilla.org/network/protocol;1?name=http");
      if (http) {
        nsAutoCString ua;
        http->GetUserAgent(ua);
        printf("xul_init: default UA = %s\n", ua.get());
        fflush(stdout);
      }
      mozilla::Preferences::SetCString(
          "general.useragent.override",
          "Mozilla/5.0 (X11; Linux x86_64; rv:153.0) Gecko/20100101 "
          "Firefox/153.0");
      printf("xul_init: set general.useragent.override (desktop Firefox 153)\n");
      fflush(stdout);
    }

    // Real sites need storage: cookies, IndexedDB, cache, places history all
    // require a profile directory. Register ProfD/ProfLD at PROFILE_DIR (WasmFS:
    // a native-OPFS mount at /opfs/<path>, or the provider-backed /profile mounted
    // before NS_InitXPCOM).
    {
      nsCOMPtr<nsIFile> profDir;
      if (NS_SUCCEEDED(NS_NewNativeLocalFile(nsDependentCString(profPath),
                                             getter_AddRefs(profDir)))) {
        profDir->Create(nsIFile::DIRECTORY_TYPE, 0755);  // ok if it exists
        nsCOMPtr<nsIProperties> dirSvc =
            do_GetService("@mozilla.org/file/directory_service;1");
        if (dirSvc) {
          dirSvc->Set(NS_APP_USER_PROFILE_50_DIR, profDir);
          dirSvc->Set(NS_APP_USER_PROFILE_LOCAL_50_DIR, profDir);
          printf("xul_init: profile dir = %s\n", profPath);
        }
        // The lock taken before NS_InitXPCOM
        XRE_SetProfileLock(sProfileLock);
      }
    }

    // The JSONView devtools content-sniffer (net-content-sniffers category) tries
    // to load resource://devtools/.../Sniffer.sys.mjs, which is absent in our
    // minimal GRE; that failure aborts the data: load during content-sniffing.
    // Remove it from the category so it isn't invoked.
    nsCOMPtr<nsICategoryManager> catMan =
        do_GetService("@mozilla.org/categorymanager;1");
    if (catMan) {
      catMan->DeleteCategoryEntry("net-content-sniffers", "JSONView"_ns, false);
      printf("xul_init: removed JSONView content sniffer\n");
    }

    // Force-create the mozStorage service NOW, before profile-do-change triggers
    // NSS softoken (which initializes the SHARED sqlite). mozStorage's
    // AutoSQLiteLifetime must run sqlite3_config() BEFORE sqlite3_initialize(); if
    // NSS inits sqlite first, mozStorage's config returns SQLITE_MISUSE and the
    // storage service comes back null -> every DB open (cookies/IndexedDB/places)
    // null-derefs. Creating it first lets mozStorage configure+init sqlite, and
    // NSS's later sqlite3_initialize() is an idempotent no-op.
    {
      nsCOMPtr<nsISupports> storageSvc =
          do_GetService("@mozilla.org/storage/service;1");
      printf("xul_init: storage service = %p\n", (void*)storageSvc.get());
      fflush(stdout);
    }

    // GECKO_CHROME: register the Firefox front-end (browser) chrome package. A bare
    // NS_InitXPCOM only auto-processes the GRE chrome.manifest (toolkit packages);
    // the app's browser/chrome.manifest -- which registers chrome://browser/... and
    // the front-end components -- is normally registered by XRE, which this minimal
    // embedding skips. Register it manually so browser.xhtml resolves.
    if (getenv("GECKO_CHROME")) {
      nsCOMPtr<nsIComponentRegistrar> reg;
      NS_GetComponentRegistrar(getter_AddRefs(reg));
      nsAutoCString manifestPath(greDir);
      manifestPath.AppendLiteral("/browser/chrome.manifest");
      nsCOMPtr<nsIFile> manifest;
      if (reg && NS_SUCCEEDED(NS_NewNativeLocalFile(manifestPath,
                                                    getter_AddRefs(manifest)))) {
        nsresult mrv = reg->AutoRegister(manifest);
        printf("xul_init: registered browser chrome.manifest %s rv=0x%08x\n",
               manifestPath.get(), (unsigned)mrv);
        fflush(stdout);
      } else {
        printf("xul_init: could NOT register browser chrome.manifest at %s\n",
               manifestPath.get());
        fflush(stdout);
      }
      // Run the app-startup category exactly like XRE does. This instantiates the
      // main-process singleton (which imports CustomElementsListener -> defines
      // MozXULElement etc. in chrome documents via a document-element-inserted
      // observer) and BrowserGlue (the Firefox front-end's startup). Without it the
      // chrome custom elements (tabs, urlbar, toolbar buttons) never initialize.
      // XRE hands the category a command line in its initial-launch state, and
      // BrowserGlue reads flags from it (findFlag) on app-startup. With nullptr it
      // threw there. This embedding has no command-line flags to pass on.
      nsCOMPtr<nsIFile> workingDir;
      NS_GetSpecialDirectory(NS_OS_CURRENT_WORKING_DIR, getter_AddRefs(workingDir));
      nsCOMPtr<nsICommandLineRunner> cmdLine = new nsCommandLine();
      const char* const argv[] = {"firedog"};
      cmdLine->Init(1, argv, workingDir, nsICommandLine::STATE_INITIAL_LAUNCH);
      NS_CreateServicesFromCategory("app-startup", cmdLine, "app-startup",
                                    nullptr);
      printf("xul_init: ran app-startup category\n");
      fflush(stdout);
    }

    // Fire profile-do-change LAST (after all synchronous setup) so storage
    // services (QuotaManager/IndexedDB, cookies) initialize. Doing it here, right
    // before we return to the event loop, lets their background init proceed
    // without deadlocking the synchronous init steps.
    {
      nsCOMPtr<nsIObserverService> obs =
          do_GetService("@mozilla.org/observer-service;1");
      if (obs) {
        printf("xul_init: firing profile-do-change...\n");
        fflush(stdout);
        obs->NotifyObservers(nullptr, "profile-do-change", u"startup");
        printf("xul_init: profile-do-change done\n");
        fflush(stdout);
        // Start the enterprise policies right after profile-do-change, as
        // nsXREDirProvider::DoStartup does. Without it distribution/policies.json
        // is never read, so Certificates.Install never adds BrowserOS's local CA
        // and every https:// page through the egress proxy fails with
        // SEC_ERROR_UNKNOWN_ISSUER.
        nsCOMPtr<nsIObserver> policies =
            do_GetService("@mozilla.org/enterprisepolicies;1");
        if (policies) {
          policies->Observe(nullptr, "policies-startup", nullptr);
          printf("xul_init: started enterprise policies\n");
          fflush(stdout);
        }
        // Chrome build: start the Add-on Manager where nsXREDirProvider::DoStartup
        // does, between the policies and profile-after-change -- the amManager
        // integration service starts the AddonManager (XPIProvider, extensions
        // DB) on the "addons-startup" topic. Without this, AddonManager.isReady
        // stays false and installs throw NS_ERROR_NOT_INITIALIZED, so
        // WebExtensions can't load.
        if (chrome) {
          nsCOMPtr<nsIObserver> em =
              do_GetService("@mozilla.org/addons/integration;1");
          if (em) {
            em->Observe(nullptr, "addons-startup", nullptr);
            printf("xul_init: started Add-on Manager (addons-startup)\n");
          } else {
            printf("xul_init: addon integration service unavailable\n");
          }
          fflush(stdout);
        }
        // profile-after-change completes the profile startup, as in
        // nsXREDirProvider::DoStartup: the notification, then the components
        // registered in the profile-after-change category, which nothing else
        // creates. Without the notification RemoteWorkerService (registered by
        // nsLayoutStatics::Initialize) never starts the worker-launcher thread
        // or registers the parent-process RemoteWorker actor, so an in-parent
        // ServiceWorker falls back to launching a content process, which fails
        // here, and its registration rejects. Without the category,
        // CrashMonitor never starts, and SessionStartup throws on
        // CrashMonitor.previousCheckpoints whenever a previous session exists:
        // sessionstore-windows-restored never comes, so every launch after the
        // first left extensions' background pages unstarted and BrowserGlue's
        // _onWindowsRestored and idle startup tasks unrun. The category also
        // starts form history, query stripping, the cookie banner service and
        // the update timer manager.
        printf("xul_init: firing profile-after-change...\n");
        fflush(stdout);
        obs->NotifyObservers(nullptr, "profile-after-change", u"startup");
        (void)NS_CreateServicesFromCategory("profile-after-change", nullptr,
                                            "profile-after-change");
        obs->NotifyObservers(nullptr, "profile-initial-state", nullptr);
        printf("xul_init: profile-after-change done\n");
        fflush(stdout);
      }
    }

    if (chrome) {
      // final-ui-startup comes next, before the first window opens, as in
      // XRE_mainRun. BrowserGlue starts session restore on it (SessionStartup,
      // which reads the session file, and SessionStore). Without it the
      // window is never tracked by SessionStore: "reopen closed tab" stays
      // empty, and a tab's context menu throws in SessionStore
      // (getLastClosedTabCount) before it hides the items that do not apply.
      nsCOMPtr<nsIObserverService> obs =
          do_GetService("@mozilla.org/observer-service;1");
      if (obs) {
        obs->NotifyObservers(nullptr, "final-ui-startup", nullptr);
        printf("xul_init: final-ui-startup done\n");
        fflush(stdout);
      }
    }
    // Keep the runtime alive (no NS_ShutdownXPCOM): we proceed to render.
    printf("xul_init: *** XPCOM INITIALIZED *** (runtime kept alive)\n");
    fflush(stdout);
  }
  return (int)rv;
}
