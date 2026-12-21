/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// The parts of FireDog's window that Firefox's markup does not have or has
// too much of: Chrome DevTools on Chromium's keys, and none of the keyboard
// shortcuts of the features FireDog leaves out. chromium.css lays out and
// paints the window and hides the menu items of those features.
//
// FireDog runs inside a tab of a learning page, so it draws no window frame
// (no traffic lights) and no profile button: there is no window to close and
// no account to sign in to.

"use strict";

var FireDogChromium = {
  init() {
    this.removeUnusedKeys();
    this.openNewTabPageOnStart()
      .catch(console.error)
      .then(newTab => window.FireDogShell?.send("ready", newTab ? "new-tab" : "page"));
    this.replayFirstLocation();
    this.addDevTools();
    this.enterDomFullscreenInProcess();
    // The Chrome DevTools Protocol endpoint, when its pref sets a port.
    ChromeUtils.importESModule(
      "resource:///modules/firedog/devtools/RemoteDebugging.sys.mjs"
    ).RemoteDebugging.startFromPrefs();
    if (Services.prefs.getBoolPref("firedog.chromium.debug", false)) {
      // The parity tooling (browser-gecko's scripts/ui-parity.ts) compares
      // pixels; these rects tell which element a difference belongs to.
      setTimeout(() => this.dumpLayout(), 4000);
    }
  },

  // The keyboard shortcuts of what FireDog leaves out: downloads and saving
  // files, printing, private windows, Firefox's Library window and sidebars,
  // Reader View, Picture-in-Picture, screenshots, split view, page info,
  // about:processes, the clear-history dialog and quitting (FireDog's window
  // lives in the learning page's tab, so quitting only leaves it empty). The
  // menu items of the same features are hidden in chromium.css; a shortcut
  // left behind would still open Firefox's own UI.
  removeUnusedKeys() {
    for (const id of [
      "key_openDownloads",
      "openFileKb",
      "key_savePage",
      "printKb",
      "key_privatebrowsing",
      "showAllHistoryKb",
      "manBookmarkKb",
      "key_gotoHistory",
      "viewBookmarksSidebarKb",
      "viewBookmarksToolbarKb",
      "viewGenaiChatSidebarKb",
      "viewOpenTabsSidebarKb",
      "toggleSidebarKb",
      "key_toggleReaderMode",
      "key_togglePictureInPicture",
      "key_screenshot",
      "key_addTabSplitView",
      "key_separateTabSplitView",
      "key_viewInfo",
      "key_aboutProcesses",
      "key_sanitize",
      "key_quitApplication",
    ]) {
      document.getElementById(id)?.remove();
    }
  },

  // Chrome's --auto-open-devtools-for-tabs, for the first tab: when the pref
  // firedog.devtools.open-on-start names a panel ("console", "elements", ...),
  // DevTools opens on the selected tab once startup has finished and shows
  // that panel. A learner who checks every change in the Console otherwise has
  // to open it again from the context menu each time the exercise starts.
  // Empty (the default) leaves DevTools closed.
  openDevToolsOnStart(DevTools, frontendAction) {
    const panel = Services.prefs.getStringPref("firedog.devtools.open-on-start", "");
    if (!panel) {
      return;
    }
    // DevTools docks into the tab's browser stack, which is not in the
    // document until the first page has a location (delayed startup can
    // finish before that, and DevTools.open then finds no stack). So it opens
    // on the first location change of the selected tab, or right away when
    // the tab already shows a page.
    let opened = false;
    const open = () => {
      const browser = gBrowser.selectedBrowser;
      if (opened || !browser?.parentNode || browser.currentURI.spec == "about:blank") {
        return;
      }
      opened = true;
      gBrowser.removeTabsProgressListener(listener);
      // The front-end takes seconds to load, and the page has logged by then;
      // Chrome opens DevTools before the page runs, so its Console shows the
      // first page's messages. Reloading once the panel is up shows them the
      // same way (as if the learner pressed reload with DevTools open).
      frontendAction(DevTools.open(gBrowser.selectedTab), api => {
        api.showPanel(panel);
        setTimeout(() => browser.reload(), 300);
      });
    };
    const listener = {
      onLocationChange(browser) {
        if (browser == gBrowser.selectedBrowser) {
          // The stack is put in place after the location change is reported.
          Promise.resolve().then(open);
        }
      },
    };
    gBrowser.addTabsProgressListener(listener);
    if (gBrowserInit.delayedStartupFinished) {
      open();
      return;
    }
    const observer = subject => {
      if (subject != window) {
        return;
      }
      Services.obs.removeObserver(observer, "browser-delayed-startup-finished");
      open();
    };
    Services.obs.addObserver(observer, "browser-delayed-startup-finished");
  },

  // Chrome DevTools (devtools/DevToolsWindow.sys.mjs) on Chromium's keys:
  // F12 and ⌥⌘I open or close it, ⌥⌘J opens the Console, ⌥⌘C picks an
  // element, and "検証" (Inspect) at the end of the page's context menu opens
  // it on the clicked element. Where the shortcuts use Ctrl (ui.key.accelKey,
  // see browseros/main.cpp) the keys are Ctrl+Shift+I, J and C, as in Chrome on
  // Windows and Linux.
  //
  // App menu > More tools has a Developer Tools item too, as Chrome's menu
  // does. When FireDog runs in a page of a host browser, that browser takes
  // F12 and the DevTools shortcuts before the page sees them, so the menus are
  // the only way in.
  addDevTools() {
    const { DevTools } = ChromeUtils.importESModule(
      "resource:///modules/firedog/devtools/DevToolsWindow.sys.mjs"
    );
    const frontendAction = (devtools, action) =>
      devtools?.whenLoaded(api => action(Cu.waiveXrays(api)));
    this.openDevToolsOnStart(DevTools, frontendAction);
    const ctrlKeys =
      Services.prefs.getIntPref("ui.key.accelKey", KeyEvent.DOM_VK_META) ==
      KeyEvent.DOM_VK_CONTROL;
    window.addEventListener(
      "keydown",
      event => {
        const tab = gBrowser.selectedTab;
        const command = ctrlKeys
          ? event.ctrlKey && event.shiftKey && !event.altKey && !event.metaKey
          : event.metaKey && event.altKey && !event.ctrlKey;
        if (event.key === "F12" || (command && event.code === "KeyI")) {
          DevTools.toggle(tab);
        } else if (command && event.code === "KeyJ") {
          frontendAction(DevTools.open(tab), api => api.showPanel("console"));
        } else if (command && event.code === "KeyC") {
          frontendAction(DevTools.open(tab), api => api.enterInspectElementMode());
        } else {
          return;
        }
        event.preventDefault();
        event.stopPropagation();
      },
      true
    );
    // The More tools view is built from a template when it first opens, so
    // the item goes in then.
    window.addEventListener(
      "ViewShowing",
      event => {
        if (
          event.target.id != "appmenu-moreTools" ||
          document.getElementById("firedog-appmenu-devtools")
        ) {
          return;
        }
        const button = document.createXULElement("toolbarbutton");
        button.id = "firedog-appmenu-devtools";
        button.className = "subviewbutton";
        document.l10n.setAttributes(button, "firedog-appmenu-devtools");
        // FireDog's fonts (Liberation Sans, Noto Sans JP) have no ⌥, so the
        // Option key is spelled out, as Firefox's own labels spell out Shift.
        button.setAttribute("shortcut", ctrlKeys ? "Ctrl+Shift+I" : "Option+⌘I");
        button.addEventListener("command", () => {
          PanelUI.hide();
          DevTools.toggle(gBrowser.selectedTab);
        });
        document.getElementById("appmenu-developer-tools-view")?.append(button);
      },
      true
    );
    const menu = document.getElementById("contentAreaContextMenu");
    if (!menu || document.getElementById("firedog-context-inspect")) {
      return;
    }
    const separator = document.createXULElement("menuseparator");
    const item = document.createXULElement("menuitem");
    item.id = "firedog-context-inspect";
    document.l10n.setAttributes(item, "firedog-context-inspect");
    item.addEventListener("command", () => {
      // The menu's data comes from the ContextMenu actor as a structured
      // clone, so gContextMenu.target is not the node itself. Resolve it the
      // way Firefox's own Inspect does (nsContextMenu.inspectNode).
      const { ContentDOMReference } = ChromeUtils.importESModule(
        "resource://gre/modules/ContentDOMReference.sys.mjs"
      );
      const node =
        gContextMenu?.targetIdentifier &&
        ContentDOMReference.resolve(gContextMenu.targetIdentifier);
      DevTools.open(gBrowser.selectedTab).inspectNode(node);
    });
    menu.append(separator, item);
  },

  // FireDog's tabs are not remote: the page is a subdocument of browser.xhtml.
  // While it loads, its document has painting suppressed, hit testing stops at
  // the tab's <browser>, and a right-click arrives as a contextmenu event on
  // the <browser> itself. Its contextmenu="contentAreaContextMenu" attribute
  // then opens the menu through the XUL popup listener, without the data the
  // ContextMenu actor collects about the page: nsContextMenu throws in its
  // constructor before it hides anything, and the menu shows every item
  // (spelling, link, image and media items, undo/cut/paste, ...). In Firefox
  // tabs are remote; that listener ignores remote browsers
  // (nsXULPopupListener::HandleEvent, IsTopLevelRemoteTarget) and the page's
  // process targets the event in the page, where ContextMenuChild builds the
  // menu. Do the same: take the event off the <browser> and dispatch it at
  // the page's element under the pointer. elementFromPoint ignores painting
  // suppression, so it finds that element while the page is still loading.
  forwardContextMenuToPage() {
    window.addEventListener(
      "contextmenu",
      event => {
        const browser = event.originalTarget;
        if (
          browser.localName != "browser" ||
          browser.getAttribute("contextmenu") != "contentAreaContextMenu" ||
          browser.isRemoteBrowser
        ) {
          return;
        }
        event.stopPropagation();
        event.preventDefault();
        const page = browser.contentDocument;
        if (!page?.documentElement) {
          return;
        }
        const box = browser.getBoundingClientRect();
        const x = event.clientX - box.left;
        const y = event.clientY - box.top;
        const view = page.defaultView;
        const target = page.elementFromPoint(x, y) ?? page.documentElement;
        target.dispatchEvent(
          new view.MouseEvent("contextmenu", {
            bubbles: true,
            cancelable: true,
            composed: true,
            view,
            button: event.button,
            buttons: event.buttons,
            clientX: x,
            clientY: y,
            screenX: event.screenX,
            screenY: event.screenY,
            ctrlKey: event.ctrlKey,
            shiftKey: event.shiftKey,
            altKey: event.altKey,
            metaKey: event.metaKey,
          })
        );
      },
      true
    );
  },

  // FireDog's embedder opens the first page in a tab as soon as browser.xhtml
  // is parsed, before gBrowserInit registers XULBrowserWindow as a progress
  // listener. That page's location change then reaches nobody: the address
  // bar stays empty and reload stays disabled. Once startup has finished,
  // replay the selected browser's state the way a tab switch does.
  replayFirstLocation() {
    const replay = () => {
      if (gBrowser.selectedBrowser.currentURI.spec != "about:blank") {
        gBrowser.updateCurrentBrowser(true);
      }
    };
    if (gBrowserInit.delayedStartupFinished) {
      replay();
      return;
    }
    const observer = subject => {
      if (subject != window) {
        return;
      }
      Services.obs.removeObserver(observer, "browser-delayed-startup-finished");
      replay();
    };
    Services.obs.addObserver(observer, "browser-delayed-startup-finished");
  },

  // DOM fullscreen (element.requestFullscreen()) of a page in FireDog's
  // single process. Firefox hides its toolbars for DOM fullscreen from
  // DOMFullscreenParent, which starts listening when DOMFullscreenChild
  // forwards the content process's "MozDOMFullscreen:Request". A document in
  // the parent process never sends that request: Gecko applies its fullscreen
  // directly and only dispatches "MozDOMFullscreen:Entered" to the chrome, which
  // no actor is listening for yet. The toolbars then stay over the page, and the
  // fullscreen element is 87px shorter than the screen. Stand in for the
  // request here: make the requesting frame's actor the request origin, as
  // "DOMFullscreen:Request" does (without remoteFrameFullscreenChanged, which
  // is for a remote <browser>), and let it handle this "Entered" and the
  // "Exited" that follows.
  enterDomFullscreenInProcess() {
    window.addEventListener(
      "MozDOMFullscreen:Entered",
      event => {
        const content = event.target.documentGlobal;
        if (content == window) {
          // A remote <browser>: its DOMFullscreenChild sent the request.
          return;
        }
        const actor =
          content.browsingContext.currentWindowGlobal?.getActor("DOMFullscreen");
        if (!actor || actor.requestOrigin == actor) {
          // The actor already listens (an earlier fullscreen of this frame).
          return;
        }
        actor.manager.fullscreen = true;
        actor.waitingForChildExitFullscreen = false;
        actor.requestOrigin = actor;
        actor.addListeners(window);
        // A listener added while the event is dispatched misses that event.
        actor.handleEvent(event);
      },
      true
    );
  },

  // Chrome starts on its new tab page; FireDog's first tab would stay on the
  // empty about:blank that browser.xhtml starts with, since the homepage is a
  // blank page and browseros/main.cpp opens no page for one. Load the new tab
  // page into it when FireDog was started without an address. When it was
  // started with one (or the homepage is a page of its own), main.cpp opens
  // that in a tab after the window's load event and closes this first one, as
  // it closes the empty tab; main.cpp opens nothing for an explicit
  // about:blank, so the tab stays blank then.
  async openNewTabPageOnStart() {
    const browser = gBrowser.selectedBrowser;
    if (
      gBrowser.tabs.length != 1 ||
      browser.currentURI.spec != "about:blank" ||
      !isBlankPageURL(HomePage.get(window)) ||
      (await this.startedWithAddress())
    ) {
      return;
    }
    // Something may have opened in the tab while the arguments were read.
    if (gBrowser.tabs.length != 1 || browser.currentURI.spec != "about:blank") {
      return;
    }
    const loaded = window.FireDogShell && this.waitForNewTabDocument(browser);
    browser.loadURI(Services.io.newURI(BROWSER_NEW_TAB_URL), {
      triggeringPrincipal: Services.scriptSecurityManager.getSystemPrincipal(),
    });
    return loaded;
  },

  // A queued navigation must come after the initial load. The shell already
  // shows a working search box, so tell it to use the first frame after the
  // local document is built, skipping browser.xhtml's empty paints.
  waitForNewTabDocument(browser) {
    return new Promise(resolve => {
      const finish = loaded => {
        clearTimeout(timeout);
        browser.removeEventListener("DOMContentLoaded", onLoad, true);
        resolve(loaded);
      };
      const onLoad = event => {
        if (event.originalTarget == browser.contentDocument) {
          finish(true);
        }
      };
      browser.addEventListener("DOMContentLoaded", onLoad, true);
      // A failed or interrupted load must not strand the window's commands.
      const timeout = setTimeout(() => finish(false), 3000);
    });
  },

  // Whether firedog-bin's arguments name a page: an argument that is not a
  // switch (one starting with "--"), as FireDog's window (/usr/bin/firedog,
  // which passes its arguments on) finds the address. Embedders start FireDog
  // with switches only (--remote-debugging-pipe, --class=, --new-instance)
  // when they have no page to open.
  async startedWithAddress() {
    try {
      const bytes = await IOUtils.read("/proc/self/cmdline");
      return new TextDecoder()
        .decode(bytes)
        .split("\0")
        .slice(1, -1)
        .some(argument => !argument.startsWith("--"));
    } catch (e) {
      // Without the arguments, keep the first tab as main.cpp left it.
      console.error(e);
      return true;
    }
  },

  // FireDog's new tab page (newtab.html, shown in place of blanktab.html for
  // new tabs, Home and startup) has no script of its own. Its search box and
  // shortcuts are run from here, as Chrome's browser process serves its new
  // tab page: the box names the default search engine and runs what is typed
  // as the address bar does (an address, or a search with the default
  // engine); the shortcuts are the sites visited most. FireDog's tabs are not
  // remote, so the page's events reach this window.
  serveNewTabPage() {
    window.addEventListener(
      "DOMContentLoaded",
      event => {
        const doc = event.originalTarget;
        if (this.isNewTabPage(doc)) {
          this.fillNewTabPage(doc).catch(console.error);
        }
      },
      true
    );
    window.addEventListener(
      "submit",
      event => {
        const form = event.originalTarget;
        if (
          !event.isTrusted ||
          form.id != "firedog-search" ||
          !this.isNewTabPage(form.ownerDocument)
        ) {
          return;
        }
        event.preventDefault();
        const text = form.querySelector("#firedog-search-input")?.value.trim();
        const browser = this.tabBrowserOf(form.ownerDocument);
        if (!text || !browser) {
          return;
        }
        browser.fixupAndLoadURIString(text, {
          triggeringPrincipal: Services.scriptSecurityManager.getSystemPrincipal(),
          loadFlags:
            Ci.nsIWebNavigation.LOAD_FLAGS_ALLOW_THIRD_PARTY_FIXUP |
            Ci.nsIWebNavigation.LOAD_FLAGS_FIXUP_SCHEME_TYPOS,
        });
        browser.focus();
      },
      true
    );
  },

  // Whether a document is FireDog's new tab page itself, at the top of a tab.
  // New tabs and Home load it as about:newtab and about:home (whose
  // documents are not the browser's principal), a blank homepage as
  // blanktab.html. In FireDog those addresses are only ever this page: the
  // newtab add-on is not packaged (repack.mjs). The page runs no script, so
  // only the person submits its form.
  isNewTabPage(doc) {
    return (
      doc?.nodeType == Node.DOCUMENT_NODE &&
      ["about:newtab", "about:home", "chrome://browser/content/blanktab.html"].includes(
        doc.documentURI
      ) &&
      !!this.tabBrowserOf(doc)
    );
  },

  // The tab's <browser> whose page the document is, or null for a frame in a
  // page and for a document outside the tabs.
  tabBrowserOf(doc) {
    const browser = doc.defaultView?.browsingContext?.embedderElement;
    return browser && gBrowser.getTabForBrowser(browser) ? browser : null;
  },

  async fillNewTabPage(doc) {
    const input = doc.getElementById("firedog-search-input");
    const { SearchService } = ChromeUtils.importESModule(
      "moz-src:///toolkit/components/search/SearchService.sys.mjs"
    );
    const engine = await SearchService.getDefault().catch(() => null);
    const placeholder = await document.l10n.formatValue(
      engine ? "firedog-newtab-search" : "firedog-newtab-search-without-engine",
      { engine: engine?.name }
    );
    input.placeholder = placeholder;
    input.setAttribute("aria-label", placeholder);

    const { NewTabUtils } = ChromeUtils.importESModule(
      "resource://gre/modules/NewTabUtils.sys.mjs"
    );
    // Any visited site, as Chrome lists a site after one visit; Firefox's
    // own threshold waits for several.
    const sites = await NewTabUtils.activityStreamProvider.getTopFrecentSites({
      numItems: 8,
      topsiteFrecency: 1,
      includeFavicon: false,
    });
    const list = doc.getElementById("firedog-shortcuts");
    for (const site of sites) {
      let url;
      try {
        url = new URL(site.url);
      } catch (error) {
        continue;
      }
      if (!["http:", "https:"].includes(url.protocol)) {
        continue;
      }
      const item = doc.createElement("li");
      const link = doc.createElement("a");
      link.className = "shortcut";
      link.href = site.url;
      link.title = site.title || site.url;
      const icon = doc.createElement("span");
      icon.className = "shortcut-icon";
      const image = doc.createElement("img");
      image.alt = "";
      image.src = `page-icon:${site.url}`;
      icon.append(image);
      const title = doc.createElement("span");
      title.className = "shortcut-title";
      title.textContent = site.title || url.host;
      link.append(icon, title);
      item.append(link);
      list.append(item);
    }
    list.hidden = !list.childElementCount;
  },

  dumpLayout() {
    const selectors = [
      "#navigator-toolbox",
      "#TabsToolbar",
      "#alltabs-button",
      "#alltabs-button .toolbarbutton-badge-stack",
      "#tabbrowser-tabs",
      "#tabbrowser-arrowscrollbox",
      ".tabbrowser-tab[selected]",
      ".tabbrowser-tab[selected] .tab-background",
      ".tabbrowser-tab[selected] .tab-icon-image",
      ".tabbrowser-tab[selected] .tab-label",
      ".tabbrowser-tab[selected] .tab-close-button",
      "#tabs-newtab-button",
      "#nav-bar",
      "#back-button",
      "#forward-button",
      "#reload-button",
      "#urlbar-container",
      "#urlbar",
      ".urlbar-background",
      ".urlbar-input-container",
      "#trust-icon-container",
      "#trust-icon",
      "#identity-box",
      "#urlbar-input",
      "#star-button-box",
      "#PanelUI-menu-button",
      "#browser",
    ];
    const layout = {};
    for (const selector of selectors) {
      const element = document.querySelector(selector);
      if (!element) {
        layout[selector] = null;
        continue;
      }
      const rect = element.getBoundingClientRect();
      layout[selector] = [rect.x, rect.y, rect.width, rect.height].map(v => Math.round(v * 100) / 100);
    }
    dump(`firedog-chromium-layout ${JSON.stringify(layout)}\n`);
    const state = {
      urlbarValue: gURLBar.value,
      pageproxystate: gURLBar.getAttribute("pageproxystate"),
      currentURI: gBrowser.currentURI.spec,
      appLocales: Services.locale.appLocales,
      acceptLanguages: Services.prefs.getCharPref("intl.accept_languages"),
    };
    dump(`firedog-chromium-state ${JSON.stringify(state)}\n`);
  },
};

// Inside FireDog's window, which draws the tabs and the toolbar itself
// (browseros/main.cpp sets the pref under FIREDOG_EMBED). Marked before the first
// paint, so Firefox's own never show (chromium.css).
if (Services.prefs.getBoolPref("firedog.shell.embedded", false)) {
  document.documentElement.setAttribute("firedog-shell", "");
  Services.scriptloader.loadSubScript("chrome://browser/content/firedog/shell.js", window);
}

// A right-click can come before the window's load event (the first tab is
// there from the start), so this listens from the start too.
FireDogChromium.forwardContextMenuToPage();
// So does the first tab's page (the new tab page when FireDog starts without
// an address).
FireDogChromium.serveNewTabPage();
window.addEventListener("load", () => FireDogChromium.init(), { once: true });
