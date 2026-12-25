#include "CrossPointWebServerActivity.h"

#include <DNSServer.h>
#include <ESPmDNS.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <I18n.h>
#include <Memory.h>
#include <TrustedTime.h>
#include <WiFi.h>

#include <cstddef>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "NetworkModeSelectionActivity.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "WifiSelectionActivity.h"
#include "activities/network/CalibreConnectActivity.h"
#include "activities/settings/OtaUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/boot/LabSession.h"
#include "pocket_daily/home/HomeDrawing.h"
#include "pocket_daily/home/ShelfCover.h"
#include "pocket_daily/live_studio/NetHealth.h"
#include "pocket_daily/nearby_sync/WifiSetup.h"
#include "pocket_daily/preview/LayoutInputsDevice.h"
#include "util/PluginEvents.h"
#include "util/QrUtils.h"
#include "util/TaskWatchdog.h"
#include "util/UiCjkFont.h"

namespace {
// AP Mode configuration
constexpr const char* AP_SSID = "CrossPoint-Reader";
constexpr const char* AP_PASSWORD = nullptr;  // Open network for ease of use
constexpr const char* AP_HOSTNAME = "crosspoint";
constexpr uint8_t AP_CHANNEL = 1;
constexpr uint8_t AP_MAX_CONNECTIONS = 4;
constexpr uint16_t PRIVATE_AP_LEASE_SECONDS = 300;
constexpr unsigned long BLE_HANDOFF_DELAY_MS = 900;
constexpr int QR_CODE_WIDTH = 198;
constexpr int QR_CODE_HEIGHT = 198;

// DNS server for captive portal (redirects all DNS queries to our IP)
DNSServer* dnsServer = nullptr;
constexpr uint16_t DNS_PORT = 53;

void stopDnsServer() {
  if (!dnsServer) return;

  dnsServer->stop();
  delete dnsServer;
  dnsServer = nullptr;
}

void restartMdns(const char* hostname, const char* tag) {
  MDNS.end();
  if (MDNS.begin(hostname)) {
    MDNS.addService("crosspoint", "tcp", 80);
    LOG_DBG(tag, "mDNS started: http://%s.local/", hostname);
  } else {
    LOG_DBG(tag, "WARNING: mDNS failed to start");
  }
}

// 0..4 bars from RSSI (dBm), with 3 dBm hysteresis on currentBars to suppress flicker.
int barsForRssi(int rssi, int currentBars) {
  static constexpr int RISE_DBM[] = {-85, -75, -65, -55};
  static constexpr int FALL_DBM[] = {-88, -78, -68, -58};
  int bars = std::clamp(currentBars, 0, 4);
  while (bars < 4 && rssi >= RISE_DBM[bars]) bars++;
  while (bars > 0 && rssi < FALL_DBM[bars - 1]) bars--;
  return bars;
}
}  // namespace

void CrossPointWebServerActivity::onEnter() {
  Activity::onEnter();

  LOG_DBG("WEBACT", "Free heap at onEnter: %d bytes", ESP.getFreeHeap());

  // Heap-critical transition: WiFi (~45KB) plus the web server have to fit in
  // what's left of the ~380KB parts. SD-font caches retained for the CJK UI
  // fallback (mini glyph/kern arenas, kern class tables) are rebuildable on
  // demand — release them up front instead of aborting in startWebServer()
  // when the heap comes up short (observed on X3 with a Korean SD font).
  if (auto* fcm = renderer.getFontCacheManager()) {
    RenderLock lock;
    fcm->releaseSdFontCaches();
    LOG_DBG("WEBACT", "Free heap after SD font cache release: %d bytes", ESP.getFreeHeap());
  }

  PocketDaily::Home::prepareLibrarySuggestion(true);
  // Reset state
  state = WebServerActivityState::MODE_SELECTION;
  networkMode = NetworkMode::JOIN_NETWORK;
  isApMode = false;
  privateApMode = false;
  privateApSsid[0] = '\0';
  privateApPassword[0] = '\0';
  nearbyHandoffAt = 0;
  privateApLastActivityAt = 0;
  lastNearbyAuthenticated = false;
  preRadioHandoff = false;
  nearbyStartResult.store(NearbyStartResult::IDLE, std::memory_order_release);
  nearbyCancelRequested.store(false, std::memory_order_release);
  nearbyStartTask = nullptr;
  connectedIP.clear();
  connectedSSID.clear();
  lastHandleClientTime = 0;
  requestUpdate();

  if (firstSetup) firstSetupAt = millis();
  // A first-use offer with a saved network (first boot after stock CrossPoint)
  // joins it below; without one it advertises for Bluetooth setup.
  if ((firstSetup && !autoJoinSavedNetwork) || Pocket::NearbySync::WifiSetup::wantsBluetooth()) {
    startNearbySync();
    return;
  }

  // Consume once before either profile's chooser. Failed saved association
  // falls back to the existing Wi-Fi UI, never another reboot/auto-retry loop.
  if (autoJoinSavedNetwork) {
    autoJoinSavedNetwork = false;
    onNetworkModeSelected(NetworkMode::JOIN_NETWORK);
    return;
  }

  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC) {
    LOG_DBG("WEBACT", "Launching Pocket Nearby Sync directly...");
    // One transient menu replaces the normal File Transfer chooser; it is
    // released before either radio starts. No persistent radio-time allocation.
    auto menu = makeUniqueNoThrow<NetworkModeSelectionActivity>(renderer, mappedInput, true);
    if (!menu) {
      LOG_ERR("WEBACT", "Could not allocate sync mode menu");
      returnToLaunchOrigin();
      return;
    }
    startActivityForResult(std::move(menu), [this](const ActivityResult& result) {
      if (result.isCancelled)
        returnToLaunchOrigin();
      else
        onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
    });
    return;
  }

  // Launch network mode selection subactivity
  LOG_DBG("WEBACT", "Launching NetworkModeSelectionActivity...");
  startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             returnToLaunchOrigin();
                           } else {
                             onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                           }
                         });
}

void CrossPointWebServerActivity::returnToLaunchOrigin() {
  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC) {
    // goToPocketDaily() constructs the comparatively large PocketDailyActivity
    // before ActivityManager can destroy this activity. On the no-PSRAM X3,
    // the live Wi-Fi server leaves too little contiguous heap for that overlap;
    // make_unique then terminates the no-exceptions build with abort(). Reboot
    // directly while retaining the e-ink frame, as Nearby onExit already does.
    state = WebServerActivityState::SHUTTING_DOWN;
    HalSystem::setCrashBreadcrumb("nearby:return-restart");
    silentRestartToPocketDaily();
    return;  // ESP.restart() does not return.
  }
  onGoHome();
}

void CrossPointWebServerActivity::startUpdateCheck() {
  // Only the Pocket Sync menu offers this, before either radio has started.
  // This activity was entered through a clean-heap restart, so replacing it
  // (instead of stacking the OTA check on top) hands the TLS client the most
  // contiguous heap the reader can offer. OtaUpdateActivity raises STA itself
  // and returns to Pocket Daily through the same silent restart.
  if (launchMode != WebServerLaunchMode::POCKET_NEARBY_SYNC || WiFi.getMode() != WIFI_MODE_NULL) {
    LOG_ERR("WEBACT", "Update check requested outside the idle Pocket Sync menu");
    returnToLaunchOrigin();
    return;
  }
  auto updateCheck =
      makeUniqueNoThrow<OtaUpdateActivity>(renderer, mappedInput, OtaUpdateActivity::Origin::PocketDaily);
  if (!updateCheck) {
    LOG_ERR("WEBACT", "OOM: OtaUpdateActivity");
    returnToLaunchOrigin();
    return;
  }
  preRadioHandoff = true;
  activityManager.replaceActivity(std::move(updateCheck));
}

void CrossPointWebServerActivity::onExit() {
  Activity::onExit();
  presentation.hide(renderer);  // ActivityManager owns RenderLock here

  LOG_DBG("WEBACT", "Free heap at onExit start: %d bytes", ESP.getFreeHeap());

  state = WebServerActivityState::SHUTTING_DOWN;

  // Nearby Sync always leaves through a chip restart. Do not synchronously
  // dismantle NimBLE, the HTTP server, DNS and the AP first: on X3 the AP can
  // disappear while WiFi.softAPdisconnect(true) remains wedged, leaving the
  // retained Hotspot Mode frame on screen and every button unresponsive.
  // ESP.restart() tears all radio tasks down as part of reset, and doing it
  // before any driver shutdown keeps this user action bounded.
  // The update checker and the enrolled reading trial can take over from
  // the idle menu before any radio starts. Restarting here would discard
  // the queued activity and consume the one-shot trial without opening a book.
  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC && !preRadioHandoff) {
    HalSystem::setCrashBreadcrumb("nearby:exit-restart");
    silentRestartToPocketDaily();
#ifndef ENABLE_TERMINAL_BLE_STANDBY
    return;  // ESP.restart() does not return.
#endif
    // The call returns only when sleep supersedes the restart. Standby needs
    // the normal server/BLE/DNS teardown before switching from Wi-Fi to BLE.
  }

  // Stop accepting work before tearing down either radio.  Wi-Fi activities
  // normally reboot on exit, but explicitly closing the synchronous server
  // keeps a pending client from delaying that hand-off and makes this cleanup
  // correct if the reboot policy changes later.
  if (webServer) {
    webServer->stop();
    webServer.reset();
  }
  // Normal Back handling waits for the worker before leaving. This bounded
  // fallback also protects unusual global transitions from destroying the
  // activity while NimBLE still holds a pointer to its Service.
  nearbyCancelRequested.store(true, std::memory_order_release);
  for (int i = 0; nearbyStartResult.load(std::memory_order_acquire) == NearbyStartResult::RUNNING && i < 1500; ++i) {
    delay(10);
  }
  nearbySync.end();
  stopDnsServer();
  MDNS.end();

  // Web uploads may have installed or removed plugins. Non-touch devices
  // reboot below (setup() re-reads everything), but touch devices end the
  // session in place, so re-read event subscriptions here.
  pluginevents::refreshSubscriptions();

  // Skip reboot if WiFi was never activated (e.g. user backed out of mode selection).
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    if (isApMode) {
      WiFi.softAPdisconnect(true);
    } else {
      WiFi.disconnect(false);
    }
    delay(30);
    silentRestart();
  }

  LOG_DBG("WEBACT", "Free heap at onExit end: %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServerActivity::onNetworkModeSelected(const NetworkMode mode) {
  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC && mode == NetworkMode::CREATE_HOTSPOT) {
    startNearbySync();
    return;
  }
  if (mode == NetworkMode::POCKET_APP) {
    activityManager.goToPocketNearbySync();
    return;
  }
  if (mode == NetworkMode::CHECK_FOR_UPDATES) {
    startUpdateCheck();
    return;
  }
  const char* modeName = "Join Network";
  if (mode == NetworkMode::CONNECT_CALIBRE) {
    modeName = "Connect to Calibre";
  } else if (mode == NetworkMode::CREATE_HOTSPOT) {
    modeName = "Create Hotspot";
  } else if (mode == NetworkMode::OPDS_BROWSER) {
    modeName = "OPDS Browser";
#if FREEINK_CAP_USB_MSC
  } else if (mode == NetworkMode::USB_DRIVE) {
    modeName = "USB Drive";
#endif
  }
  LOG_DBG("WEBACT", "Network mode selected: %s", modeName);

  // The OPDS browser joins Wi-Fi itself. Wi-Fi is still on if the user backed
  // out of Join Network; turn it off so onExit does not restart to Home.
  if (mode == NetworkMode::OPDS_BROWSER) {
    if (WiFi.getMode() != WIFI_MODE_NULL) {
      WiFi.disconnect(false);
      WiFi.mode(WIFI_OFF);
    }
    activityManager.goToBrowser();
    return;
  }

#if FREEINK_CAP_USB_MSC
  if (mode == NetworkMode::USB_DRIVE) {
    activityManager.goToUsbDrive();
    return;
  }
#endif

  networkMode = mode;
  isApMode = (mode == NetworkMode::CREATE_HOTSPOT);
  privateApMode = false;

  // Release rebuildable reader state BEFORE WiFi.mode/scan allocates the
  // driver. Waiting until startWebServer protects HTTP, but not radio startup.
  // The mode chooser has finished; transfer UI uses built-in fonts and the
  // next reader activity reloads the saved family on demand.
  {
    RenderLock fontRenderLock(*this);
    sdFontSystem.releaseLoaded(renderer);
  }

  if (mode == NetworkMode::CONNECT_CALIBRE) {
    startActivityForResult(
        std::make_unique<CalibreConnectActivity>(renderer, mappedInput), [this](const ActivityResult& result) {
          state = WebServerActivityState::MODE_SELECTION;

          startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                                 [this](const ActivityResult& result) {
                                   if (result.isCancelled) {
                                     returnToLaunchOrigin();
                                   } else {
                                     onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                                   }
                                 });
        });
    return;
  }

  if (mode == NetworkMode::JOIN_NETWORK) {
#ifdef POCKET_READER_LAB
    if (!firstSetup && WiFi.getMode() == WIFI_MODE_NULL && PocketDaily::LabSession::start()) {
      preRadioHandoff = true;
      return;
    }
#endif
    // STA mode - launch WiFi selection
    LOG_DBG("WEBACT", "Turning on WiFi (STA mode)...");
    WiFi.mode(WIFI_STA);

    state = WebServerActivityState::WIFI_SELECTION;
    LOG_DBG("WEBACT", "Launching WifiSelectionActivity...");
    startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult& result) {
                             if (!result.isCancelled) {
                               const auto& wifi = std::get<WifiResult>(result.data);
                               connectedIP = wifi.ip;
                               connectedSSID = wifi.ssid;
                             }
                             onWifiSelectionComplete(!result.isCancelled);
                           });
  } else {
    // AP mode - start access point
    state = WebServerActivityState::AP_STARTING;
    requestUpdate();
    startAccessPoint();
  }
}

void CrossPointWebServerActivity::onWifiSelectionComplete(const bool connected) {
  LOG_DBG("WEBACT", "WifiSelectionActivity completed, connected=%d", connected);

  if (connected) {
    // Get connection info before exiting subactivity
    isApMode = false;

    // X3 exposes the IP and QR code directly. mDNS costs about 5.6 KB on this
    // no-PSRAM board and is not worth running beside browser file transfer.
    if (!gpio.deviceIsX3() && launchMode == WebServerLaunchMode::FILE_TRANSFER) restartMdns(AP_HOSTNAME, "WEBACT");

    // Start the web server
    startWebServer();
  } else {
    // User cancelled - go back to mode selection
    state = WebServerActivityState::MODE_SELECTION;

    startActivityForResult(std::make_unique<NetworkModeSelectionActivity>(renderer, mappedInput),
                           [this](const ActivityResult& result) {
                             if (result.isCancelled) {
                               returnToLaunchOrigin();
                             } else {
                               onNetworkModeSelected(std::get<NetworkModeResult>(result.data).mode);
                             }
                           });
  }
}

void CrossPointWebServerActivity::startNearbySync() {
  state = WebServerActivityState::NEARBY_STARTING;
  // Paint acknowledgement before entering the radio stack.  E-ink refresh is
  // slow and NimBLE initialization is synchronous, so a deferred paint made a
  // healthy transition look like an ignored button press and left no useful
  // feedback if the radio ran out of heap.
  requestUpdateAndWait();

  // Nearby Sync owns the radio in this activity. Do not let a previous station
  // session coexist with NimBLE on the no-PSRAM device.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  // The multilingual reader family keeps interval tables, decompression pages
  // and glyph caches in internal RAM.  It is reloadable from SD and must not be
  // resident while BLE is active (docs/nearby-sync-v1.md memory gate).  Hold the
  // render mutex while removing it so a queued paint cannot use the family
  // after it has been unloaded.
  if (privateApMode) {
    HalSystem::setCrashBreadcrumb("nearby:web-preflight");
    PocketDaily::Web::apBootLog("web-preflight");
  }
  const uint32_t heapBeforeFontRelease = ESP.getFreeHeap();
  {
    RenderLock fontRenderLock(*this);
    sdFontSystem.releaseLoaded(renderer);
  }
  const uint32_t heapAfterFontRelease = ESP.getFreeHeap();
  const uint32_t largestBlock = ESP.getMaxAllocHeap();
  LOG_INF("NEARBY", "preflight heap=%lu->%lu largest=%lu", static_cast<unsigned long>(heapBeforeFontRelease),
          static_cast<unsigned long>(heapAfterFontRelease), static_cast<unsigned long>(largestBlock));

  if (!PocketDaily::Web::nearbyStartAllowed(heapAfterFontRelease, largestBlock)) {
    LOG_ERR("NEARBY", "start refused: heap free=%lu largest=%lu", static_cast<unsigned long>(heapAfterFontRelease),
            static_cast<unsigned long>(largestBlock));
    returnToLaunchOrigin();
    return;
  }

  nearbyModel = gpio.deviceModel();
  nearbyCancelRequested.store(false, std::memory_order_release);
  nearbyStartResult.store(NearbyStartResult::RUNNING, std::memory_order_release);
  if (xTaskCreate(nearbyStartTaskTrampoline, "PocketBLEStart", 6144, this, 1, &nearbyStartTask) != pdPASS) {
    nearbyStartResult.store(NearbyStartResult::FAILED, std::memory_order_release);
    nearbyStartTask = nullptr;
    LOG_ERR("WEBACT", "Could not create Nearby Sync startup task");
  }
}

void CrossPointWebServerActivity::nearbyStartTaskTrampoline(void* context) {
  auto* activity = static_cast<CrossPointWebServerActivity*>(context);
  const bool started = activity->nearbySync.begin(activity->nearbyModel, CROSSPOINT_VERSION);
  activity->nearbyStartResult.store(started ? NearbyStartResult::SUCCEEDED : NearbyStartResult::FAILED,
                                    std::memory_order_release);
  vTaskDelete(nullptr);
}

void CrossPointWebServerActivity::handleNearbyStartup() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    nearbyCancelRequested.store(true, std::memory_order_release);
    requestUpdate();
  }

  const NearbyStartResult result = nearbyStartResult.load(std::memory_order_acquire);
  if (result == NearbyStartResult::RUNNING) return;
  nearbyStartTask = nullptr;

  if (result == NearbyStartResult::SUCCEEDED && !nearbyCancelRequested.load(std::memory_order_acquire)) {
    const uint32_t freeHeap = ESP.getFreeHeap();
    const uint32_t largestBlock = ESP.getMaxAllocHeap();
    LOG_INF("NEARBY", "ready heap=%lu largest=%lu", static_cast<unsigned long>(freeHeap),
            static_cast<unsigned long>(largestBlock));
    if (!PocketDaily::Web::nearbyReadyAllowed(freeHeap, largestBlock)) {
      LOG_ERR("NEARBY", "ready refused: heap free=%lu largest=%lu", static_cast<unsigned long>(freeHeap),
              static_cast<unsigned long>(largestBlock));
      HalSystem::setCrashBreadcrumb("nearby:ready-low-memory");
      nearbySync.end();
      returnToLaunchOrigin();
      return;
    }
    HalSystem::setCrashBreadcrumb("nearby:ready-for-pairing");
    state = WebServerActivityState::NEARBY_READY;
    lastNearbyAuthenticated = nearbySync.isAuthenticated();
    requestUpdate();
    return;
  }

  if (result == NearbyStartResult::SUCCEEDED) nearbySync.end();
  if (result == NearbyStartResult::FAILED) LOG_ERR("WEBACT", "Nearby Sync failed to start");
  returnToLaunchOrigin();
}

void CrossPointWebServerActivity::handleNearbySync() {
  const bool authenticated = nearbySync.isAuthenticated();
  if (authenticated != lastNearbyAuthenticated) {
    lastNearbyAuthenticated = authenticated;
    requestUpdate();
  }

  if (state == WebServerActivityState::NEARBY_HANDOFF) {
    if (millis() - nearbyHandoffAt < BLE_HANDOFF_DELAY_MS) return;

    nearbySync.end();
    isApMode = true;
    privateApMode = true;
    state = WebServerActivityState::AP_STARTING;
    requestUpdate();
    startAccessPoint();
    return;
  }

  // Reading Sync records (READ_LIST / OFFER / W) are served here too, so a
  // paired phone gets the same answers as in an exchange window
  // (docs/reading-sync-ble-v1.md); one notification per pass.
  readingSync.pump();
  Pocket::NearbySync::ParsedCommand command;
  if (!nearbySync.takeCommand(command)) return;

  switch (command.verb) {
    case Pocket::NearbySync::Verb::PING:
      nearbySync.notifyOk(command.requestId);
      break;
    case Pocket::NearbySync::Verb::CANCEL:
      nearbySync.notifyOk(command.requestId);
      break;
    case Pocket::NearbySync::Verb::WIFI_JOIN:
      if (!nearbySync.isAuthenticated()) {
        nearbySync.notifyError(command.requestId, "AUTH_REQUIRED");
      } else if (!Pocket::NearbySync::WifiSetup::receive(command)) {
        nearbySync.notifyError(command.requestId, "BAD_WIFI");
      } else if (!nearbySync.notifyOk(command.requestId)) {
        Pocket::NearbySync::WifiSetup::cancel();
      }
      break;
    case Pocket::NearbySync::Verb::START_WIFI:
      nearbySync.notifyError(command.requestId, "NOT_IN_SYNC");
      break;
    case Pocket::NearbySync::Verb::START_AP: {
      PocketDaily::Web::generatePrivateApCredentials(nearbySync.deviceId(), privateApSsid, sizeof(privateApSsid),
                                                     privateApPassword, sizeof(privateApPassword));

      if (!nearbySync.notifyHotspot(command.requestId, privateApSsid, privateApPassword, "192.168.4.1", 80, 0,
                                    PRIVATE_AP_LEASE_SECONDS)) {
        nearbySync.notifyError(command.requestId, "NOT_SUBSCRIBED");
        break;
      }
      nearbyHandoffAt = millis();
      state = WebServerActivityState::NEARBY_HANDOFF;
      requestUpdate();
      break;
    }
    case Pocket::NearbySync::Verb::READ_LIST:
    case Pocket::NearbySync::Verb::OFFER:
    case Pocket::NearbySync::Verb::WRITE:
      readingSync.handle(command);
      break;
    // Remote paging and clock sync have separate sessions.
    case Pocket::NearbySync::Verb::PAGE_NEXT:
    case Pocket::NearbySync::Verb::PAGE_PREV:
    case Pocket::NearbySync::Verb::REMOTE_READY:
    case Pocket::NearbySync::Verb::CLOCK:
    case Pocket::NearbySync::Verb::NONE:
      break;
  }
}

void CrossPointWebServerActivity::startAccessPoint() {
  if (privateApMode) {
    HalSystem::setCrashBreadcrumb("nearby:ap-begin");
    PocketDaily::Web::apBootLog("ap-begin", true);
  }
  LOG_DBG("WEBACT", "Starting Access Point mode...");
  LOG_DBG("WEBACT", "Free heap before AP start: %d bytes", ESP.getFreeHeap());

  // Configure and start the AP
  WiFi.mode(WIFI_AP);
  delay(100);

  // Start soft AP
  bool apStarted;
  const char* ssid = privateApMode ? privateApSsid : AP_SSID;
  const char* password = privateApMode ? privateApPassword : AP_PASSWORD;
  const uint8_t maxConnections = privateApMode ? PocketDaily::Web::kPrivateApMaxConnections : AP_MAX_CONNECTIONS;
  if (password && strlen(password) >= 8) {
    apStarted = WiFi.softAP(ssid, password, AP_CHANNEL, false, maxConnections);
  } else {
    // Open network (no password)
    apStarted = WiFi.softAP(ssid, nullptr, AP_CHANNEL, false, maxConnections);
  }

  if (!apStarted) {
    LOG_ERR("WEBACT", "ERROR: Failed to start Access Point!");
    returnToLaunchOrigin();
    return;
  }

  delay(100);  // Wait for AP to fully initialize

  // Get AP IP address
  const IPAddress apIP = WiFi.softAPIP();
  char ipStr[16];
  snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", apIP[0], apIP[1], apIP[2], apIP[3]);
  connectedIP = ipStr;
  connectedSSID = ssid;
  if (privateApMode) {
    privateApLastActivityAt = millis();
    HalSystem::setCrashBreadcrumb("nearby:ap-up");
    PocketDaily::Web::apBootLog("ap-up");
  }

  LOG_DBG("WEBACT", "Access Point started!");
  LOG_DBG("WEBACT", "SSID: %s", ssid);
  LOG_DBG("WEBACT", "IP: %s", connectedIP.c_str());

  if (!privateApMode && !gpio.deviceIsX3()) {
    // Generic File Transfer remains discoverable and captive-portal friendly.
    // Pocket already received 192.168.4.1 over authenticated BLE, so these
    // services would only consume scarce X3 heap on its private AP.
    restartMdns(AP_HOSTNAME, "WEBACT");
    stopDnsServer();
    dnsServer = new (std::nothrow) DNSServer();
    if (dnsServer) {
      dnsServer->setErrorReplyCode(DNSReplyCode::NoError);
      dnsServer->start(DNS_PORT, "*", apIP);
      LOG_DBG("WEBACT", "DNS server started for captive portal");
    } else {
      LOG_ERR("WEBACT", "Could not allocate captive-portal DNS server");
    }
  }

  LOG_DBG("WEBACT", "Free heap after AP start: %d bytes", ESP.getFreeHeap());

  // Start the web server
  startWebServer();
}

void CrossPointWebServerActivity::startWebServer() {
  LOG_DBG("WEBACT", "Starting web server...");

  if (!privateApMode && WiFi.status() == WL_CONNECTED && halClock.needsTimeCheck()) trustedtime::startSync();
  state = WebServerActivityState::SERVER_STARTING;
  requestUpdateAndWait();

  // Defensive second release after the Wi-Fi chooser: no resident reader
  // family should compete with server allocations. The primary release is
  // before radio startup in onNetworkModeSelected; preserve saved selection.
  [[maybe_unused]] const uint32_t heapBeforeFontRelease = ESP.getFreeHeap();
  {
    RenderLock fontRenderLock(*this);
    sdFontSystem.releaseLoaded(renderer);
  }
  LOG_DBG("WEBACT", "Released resident SD font: heap %u -> %u (largest %u)", (unsigned)heapBeforeFontRelease,
          (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  if (privateApMode) PocketDaily::Web::apBootLog("web-fontfreed");

  const auto profile = PocketDaily::Web::selectProfile(privateApMode, gpio.deviceIsX3(),
                                                       launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC);
  const bool lightweightProfile = profile != CrossPointWebServerProfile::FULL;
  if (!PocketDaily::Web::webStartAllowed(lightweightProfile, ESP.getFreeHeap(), ESP.getMaxAllocHeap())) {
    LOG_ERR("WEBACT", "Web server start refused: heap free=%u largest=%u", (unsigned)ESP.getFreeHeap(),
            (unsigned)ESP.getMaxAllocHeap());
    if (privateApMode) {
      HalSystem::setCrashBreadcrumb("nearby:web-refused-heap");
      PocketDaily::Web::apBootLog("web-refused-heap");
    }
    returnToLaunchOrigin();
    return;
  }

  // Create the web server instance
  if (privateApMode) {
    HalSystem::setCrashBreadcrumb("nearby:web-alloc");
    PocketDaily::Web::apBootLog("web-alloc");
  }
  webServer = makeUniqueNoThrow<CrossPointWebServer>(profile);
  if (!webServer) {
    LOG_ERR("WEBACT", "Could not allocate web server");
    returnToLaunchOrigin();
    return;
  }
  if (privateApMode) {
    HalSystem::setCrashBreadcrumb("nearby:web-begin");
    PocketDaily::Web::apBootLog("web-begin");
  }
  webServer->setContentPresentation(
      {this,
       [](void* self, const char* revision, uint32_t generation) {
         auto& activity = *static_cast<CrossPointWebServerActivity*>(self);
         RenderLock lock;
         return activity.presentation.enqueueContent(revision, generation, activity.renderer);
       },
       [](void* self) {
         // Metadata belongs to this same main-loop task; only phase is updated
         // by rendering, through an atomic. Never block HTTP on a slow panel.
         return static_cast<CrossPointWebServerActivity*>(self)->presentation.content.receipt();
       },
       [](void* self) { return static_cast<CrossPointWebServerActivity*>(self)->presentation.content.busy(); },
       [](void* self, PocketDaily::Content::PageDescription& page) {
         // Same helpers render() uses; configuration reads only, no RenderLock.
         auto& activity = *static_cast<CrossPointWebServerActivity*>(self);
         page = PocketDaily::Content::ContentPresentation::describe(activity.renderer, activity.mappedInput);
         return true;
       }});
  // Home / Daily Brief in the same slot (docs/pocket-screen-present-v1.md).
  // The server registers the routes and the status flag on Sync profiles only.
  webServer->setScreenPresentation(
      {this,
       [](void* self, PocketDaily::Screen::Surface surface, uint32_t generation) {
         auto& activity = *static_cast<CrossPointWebServerActivity*>(self);
         RenderLock lock;
         return activity.presentation.enqueueScreen(surface, generation, activity.renderer);
       },
       [](void* self) { return static_cast<CrossPointWebServerActivity*>(self)->presentation.screen.receipt(); },
       [](void* self) { return static_cast<CrossPointWebServerActivity*>(self)->presentation.screen.busy(); },
       [](void* self, PocketDaily::Preview::LayoutInputs& out) {
         auto& activity = *static_cast<CrossPointWebServerActivity*>(self);
         RenderLock lock(RenderLock::Mode::Try);
         if (!lock.ownsLock() || !PocketDaily::Preview::captureLayoutInputs(activity.renderer, out)) return false;
         // E-paper still shows the battery/clock from its last paint. A newer
         // sensor sample would disagree with that actual presented header.
         activity.presentation.screen.copyPresentedHeader(out.header, out.profileGeneration);
         return true;
       }});
  webServer->begin();

  if (webServer->isRunning()) {
    state = WebServerActivityState::SERVER_RUNNING;
    LOG_DBG("WEBACT", "Web server started successfully");
    if (privateApMode) {
      HalSystem::setCrashBreadcrumb("nearby:server-running");
      PocketDaily::Web::apBootLog("server-running");
      if (!PocketDaily::Web::armPrivateApWatchdog()) {
        LOG_ERR("WEBACT", "Could not widen task watchdog for private AP session");
      }
      PocketDaily::Web::apBootLog("wdt-armed");
    }
    lastWifiBars = isApMode ? 0 : barsForRssi(WiFi.RSSI(), 0);

    // The device is online: deliver queued plugin events through their
    // manifest handlers. STA only (AP mode has no internet route); bounded by
    // the drain's per-call event budget so serving is not noticeably delayed.
    if (!isApMode) {
      pluginevents::drain(&renderer);
    }

    // Force an immediate render since we're transitioning from a subactivity
    // that had its own rendering task. We need to make sure our display is shown.
    requestUpdate();
  } else {
    LOG_ERR("WEBACT", "ERROR: Failed to start web server!");
    webServer.reset();
    // Go back on error
    returnToLaunchOrigin();
  }
}

void CrossPointWebServerActivity::loop() {
  // Keep a full reconnect window after pairing: the companion deliberately
  // drops this link before opening its authenticated credential writer.
  if (firstSetup && nearbySync.isAuthenticated()) firstSetupAt = millis();
  // First-install advertising is optional and bounded. Skipping it or leaving
  // it idle returns to offline reading; it never becomes a boot requirement.
  if (firstSetup && millis() - firstSetupAt >= 300000 && state == WebServerActivityState::NEARBY_READY &&
      !nearbySync.isAuthenticated()) {
    returnToLaunchOrigin();
    return;
  }
  // The same bound on Same Wi-Fi: if no app request (status polls excluded)
  // arrives within five minutes, return to reading instead of holding the radio
  // (Sync prevents auto-sleep). Once the app has used the server it stays up.
  if (firstSetup && state == WebServerActivityState::SERVER_RUNNING && !isApMode && webServer &&
      webServer->lastClientActivityAt() == 0 && millis() - firstSetupAt >= 300000) {
    returnToLaunchOrigin();
    return;
  }
  if (Pocket::NearbySync::WifiSetup::restartDue()) {
    silentRestartToPocketNearbySync();
    return;
  }
  if (state == WebServerActivityState::NEARBY_STARTING) {
    handleNearbyStartup();
    return;
  }

  int tapX = 0;
  int tapY = 0;
  const bool syncExitTapped = launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC && gpio.hasTouchPanel() &&
                              !presentation.visible() && mappedInput.wasScreenTapped(tapX, tapY) &&
                              PocketDaily::HomeDraw::touchActionAt(
                                  renderer, tapX, tapY, PocketDaily::HomeDraw::TouchActionLayout::FullWidth) == 0;
  if (state == WebServerActivityState::NEARBY_READY || state == WebServerActivityState::NEARBY_HANDOFF) {
    if (syncExitTapped || mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      returnToLaunchOrigin();
      return;
    }
    handleNearbySync();
    return;
  }

  // Handle different states
  if (state == WebServerActivityState::SERVER_RUNNING) {
    // A retained Home is still owned by Sync. Only act on a completed
    // paint, never on a transfer overlay or while a client is publishing.
    float touchX = 0;
    float touchY = 0;
    if (gpio.hasTouchPanel() && gpio.wasTouchTap(touchX, touchY) && presentation.screen.isHomePreview() &&
        !presentation.busy() && transferDisplay.phase == PocketDaily::Web::TransferPhase::Idle && webServer &&
        webServer->contentPresentationAllowed() && !webServer->shouldEndSession()) {
      uint32_t book = 0;
      {
        RenderLock lock;
        const auto orientation = renderer.getOrientation();
        renderer.setOrientation(GfxRenderer::Orientation::Portrait);
        if (mappedInput.wasScreenTapped(tapX, tapY)) book = presentation.screen.bookAt(tapX, tapY);
        renderer.setOrientation(orientation);
      }
      if (book) {
        state = WebServerActivityState::SHUTTING_DOWN;
        silentRestartToPreviewBook(book);
        return;
      }
    }
    // Consume each GPIO edge once. A Home preview's Home button ends Sync;
    // Back from a card or Daily Brief dismisses only that presentation.
    // A queued action keeps serving clients until its paint has finished.
    using ContentAction = PocketDaily::Content::ContentSessionInput::Action;
    const auto contentAction =
        contentInput.update(presentation.visible(), presentation.busy(),
                            presentation.navigationAvailable() && webServer && webServer->contentPresentationAllowed(),
                            syncExitTapped || mappedInput.wasPressed(MappedInputManager::Button::Back),
                            mappedInput.wasPressed(MappedInputManager::Button::Right) ||
                                mappedInput.wasPressed(MappedInputManager::Button::PageForward),
                            mappedInput.wasPressed(MappedInputManager::Button::Left) ||
                                mappedInput.wasPressed(MappedInputManager::Button::PageBack),
                            presentation.screen.isHomePreview());
    switch (contentAction) {
      case ContentAction::None:
        break;
      case ContentAction::DismissView: {
        RenderLock lock;
        presentation.hide(renderer);
        requestUpdate();
        break;
      }
      case ContentAction::Next:
      case ContentAction::Previous: {
        RenderLock lock;
        if (presentation.content.navigate(contentAction == ContentAction::Next, renderer)) requestUpdate();
        break;
      }
      case ContentAction::ExitSession:
        LOG_INF("WEBACT", "Exit requested while web server is running");
        state = WebServerActivityState::SHUTTING_DOWN;
        returnToLaunchOrigin();
        return;
    }
    if (webServer && webServer->shouldEndSession()) {
      returnToLaunchOrigin();
      return;
    }

    if (privateApMode && webServer && webServer->lastClientActivityAt() != 0) {
      privateApLastActivityAt = webServer->lastClientActivityAt();
    }
    if (privateApMode && privateApLastActivityAt != 0 &&
        millis() - privateApLastActivityAt >= static_cast<unsigned long>(PRIVATE_AP_LEASE_SECONDS) * 1000UL) {
      LOG_INF("WEBACT", "Nearby Sync private AP idle lease expired");
      returnToLaunchOrigin();
      return;
    }

    // Handle DNS requests for captive portal (AP mode only)
    if (isApMode && dnsServer) {
      dnsServer->processNextRequest();
    }

    // STA mode: Monitor WiFi connection health
    if (!isApMode && webServer && webServer->isRunning()) {
      static unsigned long lastWifiCheck = 0;
      if (millis() - lastWifiCheck > 2000) {  // Check every 2 seconds
        lastWifiCheck = millis();
        PocketDaily::NetHealth::tick();
        const wl_status_t wifiStatus = WiFi.status();
        bool repaint = false;
        // Match upstream ownership: driver auto-reconnect handles association
        // loss; application-port timeouts never force a connected radio down.
        switch (staWatch.onCheck(wifiStatus, millis(), repaint)) {
          case PocketDaily::Web::StaAction::Abandon:
            state = WebServerActivityState::SHUTTING_DOWN;
            returnToLaunchOrigin();
            return;
          case PocketDaily::Web::StaAction::Repaint:
          case PocketDaily::Web::StaAction::None:
            break;
        }
        if (wifiStatus == WL_CONNECTED) {
          const int rssi = WiFi.RSSI();
          if (rssi < -75) {
            LOG_DBG("WEBACT", "Warning: Weak WiFi signal: %d dBm", rssi);
          }
          const int bars = barsForRssi(rssi, lastWifiBars);
          if (bars != lastWifiBars) {
            lastWifiBars = bars;
            repaint = true;
          }
        }
        if (repaint) requestUpdate();
      }
    }

    // Handle web server requests - maximize throughput with watchdog safety
    if (webServer && webServer->isRunning()) {
#ifdef ENABLE_DEV_REMOTE_FLASH
      // Dev loop: a remote repaint request forces one render pass so the
      // live frame stream can be exercised without touching the reader.
      if (webServer->consumeRepaintRequest()) requestUpdate();
#endif
      const unsigned long timeSinceLastHandleClient = millis() - lastHandleClientTime;

      // Log if there's a significant gap between handleClient calls (>100ms)
      if (lastHandleClientTime > 0 && timeSinceLastHandleClient > 100) {
        LOG_DBG("WEBACT", "WARNING: %lu ms gap since last handleClient", timeSinceLastHandleClient);
      }

      // Reset watchdog BEFORE processing - HTTP header parsing can be slow
      if (privateApMode) HalSystem::setCrashBreadcrumb("nearby:http-handle");
      resetTaskWatchdogIfSubscribed();

      // Service a small bounded batch, then return to the global loop so GPIO
      // is sampled again. Upload bodies are consumed by WebServer itself; 500
      // back-to-back calls only starved buttons while the server was idle.
      // A companion request already consumes its complete HTTP transaction in
      // one call. Return immediately afterward in private-AP mode so the next
      // global loop samples the physical buttons before accepting more work.
      // X3 also owns the incremental Pocket upload listener in Join Network
      // mode. Service one bounded network slice (at most one batched SD
      // flush), then let the global loop sample GPIO before the next slice.
      const int maxIterations = (privateApMode || gpio.deviceIsX3()) ? 1 : 8;
      for (int i = 0; i < maxIterations && webServer->isRunning(); i++) {
        webServer->handleClient();
        if ((i & 0x03) == 0x03) {
          resetTaskWatchdogIfSubscribed();
          yield();
        }
      }
      lastHandleClientTime = millis();
      // Navigation prepares its font synchronously, so it can be queued for
      // drawing without preparationPending(). A Saved transfer banner must
      // yield then too, or it consumes the paint and leaves HTTP gated forever.
      if (presentation.busy() && webServer->presentationTransportIdle()) webServer->hideTransferFeedback();
      const auto feedback = webServer->transferFeedback();
      if (feedback.phase != transferDisplay.phase || feedback.kind != transferDisplay.kind ||
          (feedback.percent() / 5 != transferDisplay.percent() / 5 && millis() - transferDisplayAt >= 2000)) {
        RenderLock lock;
        transferDisplay = feedback;
        transferDisplayAt = millis();
        requestUpdate();
      }
      if (presentation.screen.isHomePreview() && webServer->presentationTransportIdle() &&
          transferDisplay.phase == PocketDaily::Web::TransferPhase::Idle &&
          presentation.screen.clockRefreshDue(halClock.companionTime(time(nullptr)).epoch / 60,
                                              SETTINGS.homeHeaderTime != 2)) {
        RenderLock lock;
        presentation.enqueueScreen(PocketDaily::Screen::Surface::Home, presentation.screen.receipt().generation,
                                   renderer);
      }
      if (presentation.preparationPending() && webServer->presentationTransportIdle()) {
        if (presentation.screen.isHomePreview())
          presentation.screen.clockRefreshDue(halClock.companionTime(time(nullptr)).epoch / 60,
                                              SETTINGS.homeHeaderTime != 2);
        RenderLock lock;
        if (presentation.service(renderer, ESP.getFreeHeap(), ESP.getMaxAllocHeap())) requestUpdate();
      }
      if (privateApMode) HalSystem::setCrashBreadcrumb("nearby:server-idle");
    }
  }
}

void CrossPointWebServerActivity::render(RenderLock&&) {
  if (state == WebServerActivityState::SERVER_RUNNING &&
      transferDisplay.phase != PocketDaily::Web::TransferPhase::Idle) {
    renderTransfer();
    renderer.displayBuffer();
    return;
  }
  if (state == WebServerActivityState::SERVER_RUNNING && presentation.render(renderer, mappedInput)) {
    return;
  }
  if (state == WebServerActivityState::NEARBY_STARTING || state == WebServerActivityState::NEARBY_READY ||
      state == WebServerActivityState::NEARBY_HANDOFF) {
    renderNearbySync();
    renderer.displayBuffer();
    return;
  }

  // Only render our own UI when server is running
  // Subactivities handle their own rendering
  if (state == WebServerActivityState::SERVER_RUNNING || state == WebServerActivityState::AP_STARTING ||
      state == WebServerActivityState::SERVER_STARTING) {
    renderer.clearScreen();
    const auto& metrics = UITheme::getInstance().getMetrics();
    const auto pageWidth = renderer.getScreenWidth();
    const auto pageHeight = renderer.getScreenHeight();

    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                   launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC
                       ? tr(STR_POCKET_CONNECT_TITLE)
                       : (isApMode ? tr(STR_HOTSPOT_MODE) : tr(STR_FILE_TRANSFER)),
                   nullptr);

    if (state == WebServerActivityState::SERVER_RUNNING) {
      GUI.drawSubHeader(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight},
                        connectedSSID.c_str());
      renderServerRunning();
    } else {
      const auto height = renderer.getLineHeight(UI_10_FONT_ID);
      const auto top = (pageHeight - height) / 2;
      renderer.drawCenteredText(UI_10_FONT_ID, top,
                                launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC
                                    ? tr(STR_POCKET_CONNECT_STARTING)
                                    : (state == WebServerActivityState::AP_STARTING ? tr(STR_STARTING_HOTSPOT)
                                                                                    : tr(STR_STARTING_FILE_TRANSFER)));
    }
    renderer.displayBuffer();
  }
}

void CrossPointWebServerActivity::renderTransfer() const {
  using PocketDaily::Web::TransferKind;
  using PocketDaily::Web::TransferPhase;
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true);
  const bool firmware = transferDisplay.kind == TransferKind::Firmware;
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight},
                 firmware ? tr(STR_TRANSFER_FIRMWARE) : tr(STR_TRANSFER_CONTENT), nullptr);
  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 2;
  const int step = renderer.getLineHeight(UI_10_FONT_ID) + metrics.verticalSpacing * 2;
  const char* stateText = tr(STR_TRANSFER_READY);
  switch (transferDisplay.phase) {
    case TransferPhase::Idle:
    case TransferPhase::Ready:
      stateText = tr(STR_TRANSFER_READY);
      break;
    case TransferPhase::Receiving:
      stateText = tr(STR_TRANSFER_RECEIVING);
      break;
    case TransferPhase::Verifying:
      stateText = tr(STR_TRANSFER_VERIFYING);
      break;
    case TransferPhase::Saved:
      stateText = firmware ? tr(STR_TRANSFER_STAGED) : tr(STR_TRANSFER_SAVED);
      break;
    case TransferPhase::Paused:
      stateText = tr(STR_TRANSFER_PAUSED);
      break;
    case TransferPhase::Removed:
      stateText = tr(STR_TRANSFER_REMOVED);
      break;
    case TransferPhase::Failed:
      stateText = tr(STR_TRANSFER_FAILED);
      break;
  }
  UITheme::drawCenteredText(renderer, safe, UiCjkFont::fontForText(renderer, stateText, UI_10_FONT_ID), y, stateText);
  y += step;
  if (transferDisplay.total > 0 && transferDisplay.phase != TransferPhase::Removed) {
    char percent[12];
    snprintf(percent, sizeof(percent), "%u%%", transferDisplay.percent());
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, y, percent);
    y += step;
    GUI.drawProgressBar(renderer,
                        Rect{metrics.contentSidePadding, y, renderer.getScreenWidth() - metrics.contentSidePadding * 2,
                             metrics.progressBarHeight},
                        transferDisplay.received, transferDisplay.total);
    y += metrics.progressBarHeight + step;
  }
  const char* storageText = firmware ? tr(STR_TRANSFER_INSTALL_LATER) : tr(STR_TRANSFER_SD_CARD);
  UITheme::drawCenteredText(renderer, safe, UiCjkFont::fontForText(renderer, storageText, SMALL_FONT_ID), y,
                            storageText);
  y += step;
  UITheme::drawCenteredText(renderer, safe,
                            UiCjkFont::fontForText(renderer, tr(STR_TRANSFER_APP_CONTROLS), SMALL_FONT_ID), y,
                            tr(STR_TRANSFER_APP_CONTROLS));
  renderSessionExit(tr(STR_BACK));
}

void CrossPointWebServerActivity::renderServerRunning() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();

  if (!isApMode) {
    renderWifiIndicator(metrics.topPadding + metrics.headerHeight);
  }

  int startY = metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing * 2;
  int height10 = renderer.getLineHeight(UI_10_FONT_ID);
  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC) {
    // Pocket Sync serves the app, not the browser. In particular its root
    // responds with status JSON, so a browser QR is not a useful next step.
    // Keep this view allocation-free; no additional service or font cache.
    const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true);
    const int step = height10 + metrics.verticalSpacing * 2;
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, startY,
                              privateApMode ? tr(STR_POCKET_DIRECT) : tr(STR_POCKET_WIFI), true, EpdFontFamily::BOLD);
    startY += step;
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, startY, tr(STR_POCKET_CONNECT_APP));
    startY += step;
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, startY,
                              privateApMode ? tr(STR_POCKET_DIRECT_ACTION) : tr(STR_POCKET_WIFI_ACTION));
    startY += step;
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, startY, tr(STR_POCKET_CONNECT_READY));
    startY += step;
    UITheme::drawCenteredText(renderer, safe, SMALL_FONT_ID, startY,
                              privateApMode ? tr(STR_POCKET_DIRECT_INTERNET) : tr(STR_POCKET_CONNECT_KEEP_OPEN));
    startY += step;
    UITheme::drawCenteredText(renderer, safe, SMALL_FONT_ID, startY, connectedIP.c_str());
  } else if (isApMode) {
    // AP mode display
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, startY, tr(STR_CONNECT_WIFI_HINT), true,
                      EpdFontFamily::BOLD);
    startY += height10 + metrics.verticalSpacing * 2;

    // Show QR code for Wifi
    const std::string wifiConfig = privateApMode
                                       ? std::string("WIFI:T:WPA;S:") + connectedSSID + ";P:" + privateApPassword + ";;"
                                       : std::string("WIFI:S:") + connectedSSID + ";;";
    const Rect qrBoundsWifi(metrics.contentSidePadding, startY, QR_CODE_WIDTH, QR_CODE_HEIGHT);
    QrUtils::drawQrCode(renderer, qrBoundsWifi, wifiConfig);

    // Show network name
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing, startY + 80,
                      connectedSSID.c_str());

    startY += QR_CODE_HEIGHT + 2 * metrics.verticalSpacing;

    // Show primary URL (hostname)
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, startY, tr(STR_OPEN_URL_HINT), true,
                      EpdFontFamily::BOLD);
    startY += height10 + metrics.verticalSpacing * 2;

    std::string hostnameUrl = std::string("http://") + AP_HOSTNAME + ".local/";
    std::string ipUrl = "http://" + connectedIP + "/";
    const std::string& primaryUrl = gpio.deviceIsX3() ? ipUrl : hostnameUrl;

    // Show QR code for URL
    const Rect qrBoundsUrl(metrics.contentSidePadding, startY, QR_CODE_WIDTH, QR_CODE_HEIGHT);
    QrUtils::drawQrCode(renderer, qrBoundsUrl, primaryUrl);

    // Show IP address as fallback
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing, startY + 80,
                      primaryUrl.c_str());
    if (!gpio.deviceIsX3()) {
      const std::string fallbackUrl = std::string(tr(STR_OR_HTTP_PREFIX)) + connectedIP + "/";
      renderer.drawText(SMALL_FONT_ID, metrics.contentSidePadding + QR_CODE_WIDTH + metrics.verticalSpacing,
                        startY + 100, fallbackUrl.c_str());
    }
  } else {
    startY += metrics.verticalSpacing * 2;

    // STA mode display (original behavior)
    // std::string ipInfo = "IP Address: " + connectedIP;
    renderer.drawCenteredText(UI_10_FONT_ID, startY, tr(STR_OPEN_URL_HINT), true, EpdFontFamily::BOLD);
    startY += height10;
    renderer.drawCenteredText(UI_10_FONT_ID, startY, tr(STR_SCAN_QR_HINT), true, EpdFontFamily::BOLD);
    startY += height10 + metrics.verticalSpacing * 2;

    // Show QR code for URL
    std::string webInfo = "http://" + connectedIP + "/";
    const Rect qrBounds((pageWidth - QR_CODE_WIDTH) / 2, startY, QR_CODE_WIDTH, QR_CODE_HEIGHT);
    QrUtils::drawQrCode(renderer, qrBounds, webInfo);
    startY += QR_CODE_HEIGHT + metrics.verticalSpacing * 2;

    // Show web server URL prominently
    renderer.drawCenteredText(UI_10_FONT_ID, startY, webInfo.c_str(), true);
    startY += height10 + 5;

    // X4 retains mDNS; X3 intentionally spends that heap on the transfer.
    if (!gpio.deviceIsX3()) {
      std::string hostnameUrl = std::string(tr(STR_OR_HTTP_PREFIX)) + AP_HOSTNAME + ".local/";
      renderer.drawCenteredText(SMALL_FONT_ID, startY, hostnameUrl.c_str(), true);
    }
  }

  renderSessionExit(firstSetup ? tr(STR_POCKET_READ_OFFLINE) : tr(STR_EXIT));
}

void CrossPointWebServerActivity::renderNearbySync() const {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                 firstSetup ? tr(STR_POCKET_SETUP) : tr(STR_POCKET_DIRECT), nullptr);

  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing * 4;
  if (state == WebServerActivityState::NEARBY_STARTING) {
    renderer.drawCenteredText(
        UI_10_FONT_ID, y,
        nearbyCancelRequested.load(std::memory_order_acquire) ? tr(STR_NEARBY_CANCELLING) : tr(STR_NEARBY_STARTING),
        true, EpdFontFamily::BOLD);
  } else if (state == WebServerActivityState::NEARBY_HANDOFF) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_NEARBY_PREPARING), true, EpdFontFamily::BOLD);
  } else {
    renderer.drawCenteredText(UI_10_FONT_ID, y, firstSetup ? tr(STR_POCKET_SETUP_APP) : tr(STR_POCKET_DIRECT_ACTION),
                              true, EpdFontFamily::BOLD);
    y += lineHeight + metrics.verticalSpacing * 3;
    renderer.drawCenteredText(UI_10_FONT_ID, y, nearbySync.advertisedName(), true);
    y += lineHeight + metrics.verticalSpacing * 4;

    if (!nearbySync.isAuthenticated()) {
      renderer.drawCenteredText(SMALL_FONT_ID, y, tr(STR_NEARBY_PAIR_CODE), true);
      y += renderer.getLineHeight(SMALL_FONT_ID) + metrics.verticalSpacing;
      char passkey[7];
      snprintf(passkey, sizeof(passkey), "%06lu", static_cast<unsigned long>(nearbySync.passkey()));
      renderer.drawCenteredText(UI_12_FONT_ID, y, passkey, true, EpdFontFamily::BOLD);
      y += renderer.getLineHeight(UI_12_FONT_ID) + metrics.verticalSpacing * 3;
      renderer.drawCenteredText(SMALL_FONT_ID, y, tr(STR_NEARBY_WAITING), true);
    } else {
      renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_NEARBY_CONNECTED), true, EpdFontFamily::BOLD);
    }
  }

  renderSessionExit(firstSetup ? tr(STR_POCKET_READ_OFFLINE) : tr(STR_EXIT));
}

void CrossPointWebServerActivity::renderSessionExit(const char* label) const {
  if (launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC && gpio.hasTouchPanel()) {
    const PocketDaily::HomeDraw::FontResolver fonts{
        &renderer, [](void* context, const char* text, int fallback, EpdFontFamily::Style style) {
          return UiCjkFont::fontForText(*static_cast<GfxRenderer*>(context), text, fallback, style);
        }};
    PocketDaily::HomeDraw::drawTouchActions(renderer, fonts, label, nullptr, nullptr, nullptr,
                                            PocketDaily::HomeDraw::TouchActionLayout::FullWidth);
    return;
  }
  const auto labels = mappedInput.mapLabels(label, "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void CrossPointWebServerActivity::renderWifiIndicator(int subHeaderTop) const {
  constexpr int BAR_COUNT = 4;
  constexpr int BAR_WIDTH = 4;
  constexpr int BAR_GAP = 2;
  constexpr int ICON_HEIGHT = 14;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int iconWidth = BAR_COUNT * BAR_WIDTH + (BAR_COUNT - 1) * BAR_GAP;
  const int iconRight = renderer.getScreenWidth() - metrics.contentSidePadding;
  const int iconLeft = iconRight - iconWidth;
  const int iconBottom = subHeaderTop + metrics.tabBarHeight - metrics.verticalSpacing;

  const bool wifiUp = (WiFi.status() == WL_CONNECTED) && staWatch.cleanAssociation();
  if (wifiUp) {
    for (int i = 0; i < BAR_COUNT; i++) {
      const int barHeight = (i + 1) * ICON_HEIGHT / BAR_COUNT;
      const int x = iconLeft + i * (BAR_WIDTH + BAR_GAP);
      const int y = iconBottom - barHeight;
      if (i < lastWifiBars) {
        renderer.fillRect(x, y, BAR_WIDTH, barHeight, true);
      } else {
        renderer.drawRect(x, y, BAR_WIDTH, barHeight, true);
      }
    }
  } else {
    const int xSize = ICON_HEIGHT;
    const int x0 = iconRight - xSize;
    const int y0 = iconBottom - xSize;
    renderer.drawLine(x0, y0, x0 + xSize, y0 + xSize, 2, true);
    renderer.drawLine(x0, y0 + xSize, x0 + xSize, y0, 2, true);
  }
}
