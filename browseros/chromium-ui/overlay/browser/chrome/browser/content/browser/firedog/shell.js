/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// Firefox's front-end inside FireDog's window.
//
// The firedog command (@progate/browser-gecko's shell/, in Rust) opens the
// window and draws the tabs and the toolbar itself, at once, while this
// program (Gecko) is still starting. Gecko then draws only below them, in a
// surface inside that window (FIREDOG_EMBED, see browseros/windowserver.cpp), so
// Firefox's own tab strip and toolbar are hidden (chromium.css,
// :root[firedog-shell]). The rest of the front-end stays: the tabs' pages, the
// context menus, the app menu's panel, dialogs, the find bar, DevTools.
//
// What the person does with the window's tabs and toolbar comes here as
// commands, and what they show (the tabs, their titles and addresses) goes
// back as events. Both are lines that browseros/main.cpp carries over the
// observer service: "firedog-shell-command" in, "firedog-shell-event" out.
// Arguments are percent-encoded so that a line splits on spaces.

"use strict";

var FireDogShell = {
  // The event has been asked for and will go out once the current task is done,
  // so a burst of tab changes (a page load sets the title, the icon, busy, ...)
  // costs one event.
  scheduled: false,
  // The last tabs event sent; an unchanged state is not sent again.
  lastTabs: "",

  init() {
    // A page's <input type=file> asks the window to choose (FilePicker.sys.mjs).
    ChromeUtils.importESModule(
      "resource:///modules/firedog/FilePicker.sys.mjs"
    ).FireDogFilePicker.register();
    Services.obs.addObserver(this, "firedog-shell-command");
    window.addEventListener(
      "unload",
      () => Services.obs.removeObserver(this, "firedog-shell-command"),
      { once: true }
    );
    for (const type of [
      "TabOpen",
      "TabClose",
      "TabSelect",
      "TabMove",
      "TabAttrModified",
      "TabPinned",
      "TabUnpinned",
    ]) {
      gBrowser.tabContainer.addEventListener(type, () => this.schedule());
    }
    gBrowser.addTabsProgressListener({
      onLocationChange: () => this.schedule(),
      onStateChange: () => this.schedule(),
      onSecurityChange: () => this.schedule(),
    });
    this.takeLocationFocus();
    window.addEventListener("mousemove", event => this.sendCursor(event), true);
    // chromium.js sends "ready" once startup can no longer replace a navigation
    // that the person requested while this window was loading.
    this.schedule();
  },

  // The address bar is the window's. Firefox focuses its own (hidden) one when
  // a new tab opens or on ⌘L; the window focuses its address bar instead.
  takeLocationFocus() {
    for (const name of ["select", "focus"]) {
      gURLBar[name] = () => this.send("focus-location");
    }
  },

  // The pointer's shape over the pages (and DevTools, a page too). Gecko's
  // widget here is the headless one, which keeps to itself the cursor that
  // EventStateManager chooses, so the window showed the arrow everywhere: over
  // links, text, and DevTools' split. The shape is read from the element under
  // the pointer instead and sent to the window, which shows it while the
  // pointer is over the page. Pages' mouse events reach this window because
  // FireDog's tabs are not remote.
  lastCursor: "",

  sendCursor(event) {
    const cursor = this.cursorAt(event);
    if (cursor === this.lastCursor) {
      return;
    }
    this.lastCursor = cursor;
    this.send("cursor-shape", cursor);
  },

  // The shape for the CSS cursor of the element under the pointer: a keyword
  // as written (an image's fallback keyword for url()), and for `auto` what
  // EventStateManager picks: the hand over links, the text beam over text and
  // editable fields, the arrow elsewhere. The window's names are CSS's
  // (wp_cursor_shape).
  cursorAt(event) {
    const target = event.originalTarget;
    const element =
      target?.nodeType === Node.ELEMENT_NODE ? target : target?.parentElement;
    const view = element?.ownerDocument?.defaultView;
    if (!element || !view) {
      return "default";
    }
    const style = view.getComputedStyle(element);
    const keyword = style.cursor.split(",").pop().trim();
    if (keyword !== "auto") {
      return /^[a-z-]+$/.test(keyword) ? keyword : "default";
    }
    if (element.closest(":any-link")) {
      return "pointer";
    }
    if (element.isContentEditable || this.isTextField(element)) {
      return "text";
    }
    if (style.userSelect !== "none" && this.isOverText(element, event)) {
      return "text";
    }
    return "default";
  },

  // Whether the pointer is on a line of the element's own text (not on its
  // padding or between its children), where a text frame would set the beam.
  isOverText(element, event) {
    const range = element.ownerDocument.createRange();
    for (const node of element.childNodes) {
      if (node.nodeType !== Node.TEXT_NODE || !node.data.trim()) {
        continue;
      }
      range.selectNodeContents(node);
      for (const rect of range.getClientRects()) {
        if (
          event.clientX >= rect.left &&
          event.clientX <= rect.right &&
          event.clientY >= rect.top &&
          event.clientY <= rect.bottom
        ) {
          return true;
        }
      }
    }
    return false;
  },

  isTextField(element) {
    if (element.localName === "textarea") {
      return true;
    }
    if (element.localName !== "input") {
      return false;
    }
    return !["button", "checkbox", "color", "file", "hidden", "image", "radio", "range", "reset", "submit"].includes(element.type);
  },

  send(event, ...args) {
    Services.obs.notifyObservers(
      null,
      "firedog-shell-event",
      [event, ...args.map(arg => encodeURIComponent(arg))].join(" ")
    );
  },

  schedule() {
    if (this.scheduled) {
      return;
    }
    this.scheduled = true;
    Services.tm.dispatchToMainThread(() => {
      this.scheduled = false;
      this.sendTabs();
    });
  },

  // The address the window's address bar shows for a page: none for a blank
  // page (the bar then shows its placeholder), Firefox's own readable form
  // otherwise, as its address bar would show it.
  displayAddress(browser) {
    const uri = browser.currentURI;
    if (!uri || isBlankPageURL(uri.spec)) {
      return "";
    }
    let spec = uri.displaySpec;
    try {
      spec = losslessDecodeURI(uri);
    } catch (error) {}
    return BrowserUIUtils.trimURL(spec);
  },

  // What the address bar's icon says about the selected page's connection.
  security(browser) {
    const uri = browser.currentURI;
    if (!uri || isBlankPageURL(uri.spec)) {
      return "none";
    }
    if (!["http", "https"].includes(uri.scheme)) {
      return "internal";
    }
    const state = browser.securityUI?.state ?? 0;
    if (state & Ci.nsIWebProgressListener.STATE_IS_SECURE) {
      return "secure";
    }
    return uri.scheme == "https" ? "warning" : "insecure";
  },

  sendTabs() {
    const tabs = gBrowser.visibleTabs;
    const selected = gBrowser.selectedTab;
    const browser = gBrowser.selectedBrowser;
    const state = {
      selected: tabs.indexOf(selected),
      tabs: tabs.map(tab => ({
        title: tab.label,
        url: this.displayAddress(tab.linkedBrowser),
        busy: tab.hasAttribute("busy"),
        pinned: tab.pinned,
      })),
      back: browser.canGoBack,
      forward: browser.canGoForward,
      security: this.security(browser),
    };
    const json = JSON.stringify(state);
    if (json == this.lastTabs) {
      return;
    }
    this.lastTabs = json;
    this.send("tabs", json);
  },

  observe(subject, topic, data) {
    const [command, ...args] = data.split(" ").map(word => decodeURIComponent(word));
    const tab = index => gBrowser.visibleTabs[Number(index)];
    switch (command) {
      case "navigate":
        // As Enter in Firefox's address bar does: fix the text up into an
        // address, or search for it with the default engine.
        gBrowser.selectedBrowser.fixupAndLoadURIString(args[0], {
          triggeringPrincipal: Services.scriptSecurityManager.getSystemPrincipal(),
          loadFlags:
            Ci.nsIWebNavigation.LOAD_FLAGS_ALLOW_THIRD_PARTY_FIXUP |
            Ci.nsIWebNavigation.LOAD_FLAGS_FIXUP_SCHEME_TYPOS,
        });
        gBrowser.selectedBrowser.focus();
        break;
      case "new-tab":
        BrowserCommands.openTab();
        break;
      case "select":
        if (tab(args[0])) {
          gBrowser.selectedTab = tab(args[0]);
        }
        break;
      case "close":
        if (tab(args[0])) {
          gBrowser.removeTab(tab(args[0]), { animate: false });
        }
        break;
      // Browser:Back and the others are <command> elements that browser-sets.js
      // runs from their "command" event; goDoCommand() only asks the focused
      // element's controllers, which know none of them, so it did nothing.
      // Call what those commands call instead.
      case "back":
        BrowserCommands.back();
        break;
      case "forward":
        BrowserCommands.forward();
        break;
      case "reload":
        BrowserCommands.reload();
        break;
      case "stop":
        BrowserCommands.stop();
        break;
      case "focus-page":
        gBrowser.selectedBrowser.focus();
        break;
      case "menu": {
        // The app menu, under the window's ⋮ button: its right edge at x and
        // its top at y, in this window's CSS pixels.
        const [x, y] = args.map(Number);
        PanelUI.ensureReady?.();
        PanelMultiView.openPopup(PanelUI.panel, null, {
          x: Math.max(0, x - 344),
          y,
          isContextMenu: false,
        }).catch(console.error);
        break;
      }
    }
  },
};

window.addEventListener("load", () => FireDogShell.init(), { once: true });
