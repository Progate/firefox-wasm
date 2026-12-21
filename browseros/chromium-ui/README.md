# FireDog's Chromium-style window and Japanese locale

FireDog keeps Gecko and Firefox's front-end (tabs, address bar, menus,
shortcuts), and draws its window like Chromium's on macOS. It runs inside a
tab of a learning page, as the browser a learner checks their site in, so it
draws no window frame and keeps what Chrome's menus keep for browsing; the
rest of Firefox's features are left out (see below). It starts in Japanese. None of this needs a Gecko rebuild: `repack.mjs` adds it to the
`omni.ja` archives that `./mach package` wrote.

```sh
node browseros/chromium-ui/repack.mjs <dist/firefox or a gre/ directory> <out>
```

`repack.mjs` cannot run again on its own output (it prunes files of the Gecko
package and then finds them missing). When a change touches only
`overlay/browser/` (FireDog's modules, styles and prefs), put the overlay into
an already repacked `gre/` instead; it restamps `firedog-cache-key` and the
BuildID as `repack.mjs` does, so seed the startup cache again afterwards:

```sh
node browseros/chromium-ui/reoverlay.mjs <gre/> <out>
```

The published build's `gre/` (browser-gecko's `prebuilt/gre`) is made this way
from `./mach package`'s output.

## What is here

- `overlay/browser/` is copied into `browser/omni.ja`:
  - `chrome/browser/content/browser/firedog/chromium.css` lays out and paints
    the window. Sizes come from Chromium 158's
    `chrome/browser/ui/layout_constants.cc` and `chrome/browser/ui/tabs/tab_style.cc`;
    colors and the light inner border are measured from Chromium.app. It also
    hides the menu items and panel parts of the features FireDog leaves out.
    It drops Firefox's minimum window size (500x120): the windowserver sizes
    the window, and a narrower surface (a preview pane) would otherwise never
    show a frame from the compositor.
  - `chromium.js` adds what Firefox's markup does not have (Chrome DevTools on
    Chromium's keys, and on the first tab at startup when
    `firedog.devtools.open-on-start` names a panel, as Chrome's
    `--auto-open-devtools-for-tabs` does; `firedog.devtools.dock-side` sets the
    side it docks to until the learner moves it), removes the keyboard shortcuts of the features FireDog
    leaves out, and replays the first page's location change, which
    FireDog's embedder starts before the window listens for it. FireDog's tabs
    are not remote, so it also hands a right-click that lands on a tab's
    `<browser>` (while the page loads, hit testing stops there) to the page,
    as a remote tab's process would; otherwise the context menu opens without
    the ContextMenu actor's data and shows every item.
    For the same reason it stands in for the content process's DOM
    fullscreen request (`MozDOMFullscreen:Request`), so that
    `DOMFullscreenParent` hides the toolbars when a page's element goes
    fullscreen, as it does for a remote tab.
  - `shell.js` is loaded by `chromium.js` when FireDog runs inside its window
    (`firedog.shell.embedded`, see `browseros/README.md`), which draws the tabs
    and the toolbar itself. `chromium.css` then hides Firefox's own
    (`:root[firedog-shell]`). `shell.js` acts on the window's commands (open
    an address, select or close a tab, back, reload, the app menu), which
    `browseros/main.cpp` hands it on the observer topic `firedog-shell-command`,
    and reports the tabs (titles, addresses, loading, the connection's
    security) and a request for the address bar on `firedog-shell-event`.
    It also registers `modules/firedog/FilePicker.sys.mjs`.
    For a default launch, `chromium.js` sends `ready new-tab` when the local
    document reaches DOMContentLoaded. The window can then send queued commands
    and show the next frame. An explicit URL or a custom homepage gets
    `ready page` without waiting for that page to load.
  - `modules/firedog/FilePicker.sys.mjs` is the file picker of a page's
    `<input type=file>` (`@mozilla.org/parent/filepicker;1`, which the
    headless toolkit does not provide, so a file input did nothing). As
    Firefox on Linux hands the choice to the desktop, it asks FireDog's window
    with the event `pick-files` (the input's `accept` and `multiple`); the
    window asks the windowserver, whose host has the person choose, and
    answers with the command `picked-files` and the chosen files'
    `[{name, mime, path}]` under `/dev/shm/picker/`. The page gets Files of
    their bytes, read when they arrive, since the windowserver deletes them at
    the next choice. Folders (`webkitdirectory`) and save dialogs are not
    offered: the host's file input chooses files only.
  - `newtab.html` is the new tab page that new tabs, new windows, Home and
    startup show, laid out like Chrome's: Ninja Wanko, a search box and
    shortcuts to the sites visited most. `repack.mjs` puts it in place of
    Firefox's `blanktab.html` with a chrome.manifest `override`, and
    `firedog-chromium.js` turns the new tab page off and makes the homepage
    blank, which is what loads `blanktab.html`. The page runs no script:
    `chromium.js` fills in the search box's placeholder (the default search
    engine's name) and the shortcuts (`NewTabUtils`' top sites, from any
    visit), and runs what is typed in the box as the address bar does. It
    also loads the page into the first tab at startup when FireDog is started
    without an address; `browseros/main.cpp` opens no page for a blank
    homepage, and it replaces that first tab with the page it opens.
  - `settings.css` trims Settings to what a learner needs (search engine,
    privacy, appearance, tabs and browsing, accessibility, languages), down
    to the groups and settings of Firefox's own features inside those panes;
    `repack.mjs` adds it to `preferences.xhtml` and opens Settings on the
    search pane (`patchSettings`).
  - `icons/` are Chromium's vector icons as SVG, written by
    `tools/generate-icons.mjs` from a Chromium checkout
    (`git clone --depth 1 --filter=blob:none --sparse --branch 158.0.8109.0 https://github.com/chromium/chromium.git`,
    then `git sparse-checkout set --no-cone /LICENSE components/vector_icons/ chrome/app/vector_icons/`).
    Each SVG keeps its `.icon` file's copyright line, and Chromium's `LICENSE`
    (BSD-3-Clause) is copied next to them.
  - `neterror/` is Chromium's network error page and SSL interstitial, which
    `repack.mjs` puts in place of Firefox's `aboutNetError.html` (both
    about:neterror and about:certerror load it) with a chrome.manifest
    `override`. `neterror.mjs` ports `localized_error.cc` (macOS) and the
    interstitial's scripts and maps Gecko's failures to Chromium's net errors;
    `chromium/` (stylesheets, images, en and ja strings) is written by
    `tools/generate-neterror.mjs` from the same checkout, with
    `git sparse-checkout add` of the paths listed at the top of that script.
  - `defaults/preferences/firedog-chromium.js` sets the toolbar layout, the
    address bar's trimming and the Japanese locale. It also turns off
    Firefox's AI chatbot (`browser.ml.chat.enabled`, `.page`, `.menu`,
    `.shortcuts`, the prefs Firefox's AI controls use): Chrome's menus have
    no "Ask an AI chatbot" item, and the chatbot's sidebar is not part of
    FireDog's Chrome-like window. It turns off the other features FireDog
    leaves out with the prefs Firefox has for them (container tabs, accounts,
    tab groups, Reader View, Picture-in-Picture, Pocket, screenshots, Firefox
    Suggest, onboarding and recommendations).
  - `localization/{en-US,ja}/browser/firedogChromium.ftl` are FireDog's own strings.
- `repack.mjs` also packages Japanese next to en-US as a multi-locale build
  does: the Firefox Nightly language pack of the mozilla-central day the Gecko
  source branched from (pinned by URL and SHA-256), with FireDog's branding in
  place of Nightly's. Settings strings the language pack leaves in English or
  gets wrong are replaced (`nameSettingsCategories`, `SETTINGS_STRINGS`).

- `mozilla-marks.txt` lists the images in the archives that show Mozilla's
  and Firefox's trademarks (the Firefox logo, the fox and Kit illustrations,
  other Mozilla products' logos). `repack.mjs` replaces each with an empty
  image of the same format, so no page or panel that still refers to one shows
  it; it fails if a listed file is missing, so a Gecko update that moves one is
  noticed.
- Firefox's DevTools front-end (`devtools/client`, about 15 MB) is left out:
  `repack.mjs` keeps only the client modules that the rest of the browser
  imports, and the pref `devtools.policy.disabled` keeps F12 and the menus from
  opening the missing toolbox.
- The features FireDog leaves out: accounts and sync, private windows,
  passwords, downloads and saving files, printing, toolbar customization, Firefox's Library window, sidebars and Firefox View, container
  tabs, tab groups and split view, Reader View, Picture-in-Picture,
  screenshots, translations, sending tabs to devices, help and feedback, and
  quitting. Each is turned off where Firefox has a switch for it (the prefs
  above, `@progate/browser-gecko`'s enterprise policies in
  `distribution/policies.json`, the `--disable-printing` build), and its menu
  items and shortcuts are removed (`chromium.css`, `chromium.js`). Extensions
  stay, and so does Settings, trimmed to what a learner needs (`settings.css`).
  `repack.mjs` makes the extensions page Chrome's (`patchAboutAddons`).
- Other parts of Firefox that FireDog turns off are left out too
  (`pruneUnusedFeatures`), each with the pref Firefox has for it set in
  `firedog-chromium.js`: Firefox Home (the newtab built-in add-on, about
  4.7 MB; new tabs show FireDog's blank page), the on-device machine learning
  libraries (about 4 MB; `browser.ml.enable`, Translations), the Remote
  Settings dumps only those features read, and the hyphenation patterns of
  languages other than English (about 4.2 MB).

## Chrome DevTools

FireDog's developer tools are Chromium's own DevTools front-end, docked in the
tab as Chrome docks it (F12, ⌥⌘I, ⌥⌘J, ⌥⌘C, and 検証 in the page's context
menu), speaking the Chrome DevTools Protocol to Gecko.

- `overlay/browser/modules/firedog/devtools/` is the protocol's back end:
  `Session.sys.mjs` dispatches a connection's messages to the domains in
  `domains/` (one module per CDP domain), `DevToolsWindow.sys.mjs` docks the
  front-end and is its embedder (Chrome's `DevToolsHost`), and
  `RemoteDebugging.sys.mjs` serves `/json/*` and WebSockets on 127.0.0.1 when
  the pref `firedog.devtools.remote-debugging-port` sets a port, as
  `--remote-debugging-port` does, for Puppeteer and other CDP clients.
- `devtools-frontend.json` pins the front-end: the build Chromium publishes
  for one revision, every file with its SHA-256. `repack.mjs` downloads the
  files (cached in `~/.cache/firedog`), checks them and writes
  `devtools-frontend.zip` next to `omni.ja`, read only when DevTools first
  opens. `tools/devtools-frontend-manifest.mjs` makes the manifest for another
  revision.
- `devtools-frontend-patches.mjs` fixes the front-end where Gecko lays its CSS
  out differently from Blink or lacks a DOM API it calls, and a panel shows it
  (now: DataGrid's filler row, which pushed the rows of Application > Storage
  and Network's list to the bottom, and `ShadowRoot.prototype.getSelection`,
  whose absence made clicks on a tree's disclosure triangle throw). Each fix is
  CSS or JS added after an anchor in a bundled file; a front-end
  whose file lacks the anchor fails the repack. `repack.mjs` applies them to
  the staged files and `reoverlay.mjs` to an existing `devtools-frontend.zip`.
  To see the front-end in Gecko without FireDog, serve the unzipped files and
  open `devtools_app.html?ws=<a Chromium target>&panel=resources` in Firefox.

## Checking it against Chromium

browser-gecko's `scripts/ui-parity.ts` runs FireDog at a reference's size and
scale and compares it with a capture of Chromium.app
(`test-fixtures/chromium-ui/`). Text is left out of the pixel count, since
Chromium.app draws it with macOS fonts that cannot ship with BrowserOS;
the position and size of each text's ink are reported instead. With the pref
`firedog.chromium.debug` set, `chromium.js` prints the rects of the window's
parts, to tell which part a difference belongs to.
