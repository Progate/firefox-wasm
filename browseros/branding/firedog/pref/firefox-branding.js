/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

// FireDog is built from the Firefox source but is not a Mozilla product, so it
// does not use the services Mozilla runs for Firefox: no updates, telemetry,
// studies, accounts and sync, remote settings, sponsored content or partner
// search codes (the bundled search configuration has none).

pref("startup.homepage_override_url", "");
pref("startup.homepage_welcome_url", "");
pref("startup.homepage_welcome_url.additional", "");
pref("app.update.enabled", false);
pref("app.update.auto", false);
pref("devtools.selfxss.count", 5);

// Telemetry, data reporting and studies
pref("toolkit.telemetry.enabled", false);
pref("toolkit.telemetry.unified", false);
pref("toolkit.telemetry.archive.enabled", false);
pref("toolkit.telemetry.server", "");
pref("toolkit.telemetry.coverage.opt-out", true);
pref("datareporting.healthreport.uploadEnabled", false);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("datareporting.usage.uploadEnabled", false);
pref("app.normandy.enabled", false);
pref("app.normandy.api_url", "");
pref("app.shield.optoutstudies.enabled", false);
pref("messaging-system.rsexperimentloader.enabled", false);
pref("nimbus.rollouts.enabled", false);
pref("browser.discovery.enabled", false);
pref("breakpad.reportURL", "");
pref("browser.tabs.crashReporting.sendReport", false);

// Remote settings: use the copies bundled with the build (blocklists, the
// search configuration) instead of Mozilla's server.
pref("services.settings.server", "data:,#remote-settings-disabled");

// Accounts and sync
pref("identity.fxaccounts.enabled", false);
pref("identity.fxaccounts.toolbar.enabled", false);
pref("identity.fxaccounts.pairing.enabled", false);

// Safe Browsing (Google's lists through Mozilla's proxy and keys)
pref("browser.safebrowsing.malware.enabled", false);
pref("browser.safebrowsing.phishing.enabled", false);
pref("browser.safebrowsing.downloads.enabled", false);
pref("browser.safebrowsing.downloads.remote.enabled", false);
pref("browser.safebrowsing.blockedURIs.enabled", false);
pref("browser.safebrowsing.provider.google.updateURL", "");
pref("browser.safebrowsing.provider.google.gethashURL", "");
pref("browser.safebrowsing.provider.google4.updateURL", "");
pref("browser.safebrowsing.provider.google4.gethashURL", "");
pref("browser.safebrowsing.provider.mozilla.updateURL", "");
pref("browser.safebrowsing.provider.mozilla.gethashURL", "");

// Pings to Mozilla's servers (portal detection, connectivity, region, location)
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);
pref("captivedetect.canonicalURL", "");
pref("browser.region.network.url", "");
pref("browser.region.update.enabled", false);
pref("geo.provider.network.url", "");
pref("network.trr.mode", 5);

// Sponsored and recommended content (new tab, the address bar, add-ons)
pref("browser.newtabpage.activity-stream.showSponsored", false);
pref("browser.newtabpage.activity-stream.showSponsoredTopSites", false);
pref("browser.newtabpage.activity-stream.feeds.section.topstories", false);
pref("browser.newtabpage.activity-stream.feeds.telemetry", false);
pref("browser.newtabpage.activity-stream.telemetry", false);
pref("browser.newtabpage.activity-stream.asrouter.userprefs.cfr.addons", false);
pref("browser.newtabpage.activity-stream.asrouter.userprefs.cfr.features", false);
pref("browser.topsites.contile.enabled", false);
pref("browser.urlbar.suggest.quicksuggest.sponsored", false);
pref("browser.urlbar.suggest.quicksuggest.nonsponsored", false);
pref("browser.urlbar.quicksuggest.enabled", false);
pref("extensions.pocket.enabled", false);
pref("extensions.getAddons.showPane", false);
pref("extensions.htmlaboutaddons.recommendations.enabled", false);
pref("browser.ml.enable", false);
pref("browser.ml.chat.enabled", false);

// https:// inside BrowserOS is real TLS. FireDog verifies the server's
// certificate with NSS like any Firefox. Connections that leave the BrowserOS
// world go to BrowserOS's egress proxy (the kernel redirects port 443 to it),
// which acts as a TLS inspection proxy: it issues a certificate for the name
// from a CA made for this OS, and FireDog trusts that CA through the
// Certificates.Install enterprise policy that the embedder ships in
// distribution/policies.json.
//
// BrowserOS sockets carry TCP only, and the egress proxy speaks HTTP/1.1, so
// these would move an https:// origin to QUIC or to another host or port
// that the proxy never sees (Alt-Svc, HTTPS DNS records).
pref("network.http.altsvc.enabled", false);
pref("network.http.http3.enable", false);
pref("network.dns.use_https_rr_as_altsvc", false);
pref("network.dns.native_https_query", false);

// Media runs in FireDog's one process: BrowserOS gives it no child processes,
// so the processes Firefox on Linux decodes and plays media in do not exist.
//
// Decoders: decode in this process (the RDD process is off). With RDD on, the
// agnostic module answers that it supports AV1 but creates its decoder only in
// the RDD process, so an AV1 video fails to start.
pref("media.rdd-process.enabled", false);
// Gecko Media Plugins (OpenH264) run in their own process, and no plugin is
// installed. With the GMP decoder module on, asking for a type no other module
// decodes (H.264) creates the GMP service from a media thread, which waits for
// the main thread, while the main thread waits in
// MediaSource.isTypeSupported for that same service: FireDog stops.
pref("media.gmp.decoder.enabled", false);
// Sound: open cubeb here. With the sandbox on, cubeb goes through audioipc to
// a sound server in another process and fails to open a stream.
pref("media.cubeb.sandbox", false);
