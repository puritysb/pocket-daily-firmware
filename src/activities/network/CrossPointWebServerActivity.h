#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "NetworkModeSelectionActivity.h"
#include "activities/Activity.h"
#include "network/CrossPointWebServer.h"
#include "pocket_daily/ContentSessionInput.h"
#include "pocket_daily/PresentationSlot.h"
#include "pocket_daily/nearby_sync/NearbySyncService.h"
#include "pocket_daily/nearby_sync/ReadingSyncSession.h"
#include "pocket_daily/web/PrivateApPolicy.h"
#include "pocket_daily/web/StaRadioWatch.h"

// Web server activity states
enum class WebServerActivityState {
  MODE_SELECTION,   // Choosing between Join Network and Create Hotspot
  WIFI_SELECTION,   // WiFi selection subactivity is active (for Join Network mode)
  AP_STARTING,      // Starting Access Point mode
  SERVER_STARTING,  // Reclaiming heap and constructing the transfer server
  SERVER_RUNNING,   // Web server is running and handling requests
  NEARBY_STARTING,  // Initializing the BLE control plane
  NEARBY_READY,     // Advertising or paired with the Pocket app
  NEARBY_HANDOFF,   // BLE lease delivered; waiting before starting private AP
  SHUTTING_DOWN     // Shutting down server and radios
};

enum class WebServerLaunchMode { FILE_TRANSFER, POCKET_NEARBY_SYNC };

/**
 * CrossPointWebServerActivity is the entry point for file transfer functionality.
 * It:
 * - First presents a choice between "Join a Network" (STA), "Calibre Wireless", "Create Hotspot" (AP), and
 *   "OPDS Browser" (which hands off to the browser before Wi-Fi starts)
 * - For STA mode: Launches WifiSelectionActivity to connect to an existing network
 * - For AP mode: Creates an Access Point that clients can connect to
 * - Starts the CrossPointWebServer when connected
 * - Handles client requests in its loop() function
 * - Cleans up the server and shuts down WiFi on exit
 */
class CrossPointWebServerActivity final : public Activity {
  WebServerLaunchMode launchMode;
  bool autoJoinSavedNetwork;
  bool firstSetup;
  unsigned long firstSetupAt = 0;
  WebServerActivityState state = WebServerActivityState::MODE_SELECTION;

  // Network mode
  NetworkMode networkMode = NetworkMode::JOIN_NETWORK;
  bool isApMode = false;
  bool privateApMode = false;
  char privateApSsid[20] = {};
  char privateApPassword[16] = {};
  unsigned long nearbyHandoffAt = 0;
  unsigned long privateApLastActivityAt = 0;
  bool lastNearbyAuthenticated = false;
  // Only a handoff before radio startup can leave Pocket Sync without a restart.
  bool preRadioHandoff = false;

  Pocket::NearbySync::Service nearbySync;
  Pocket::NearbySync::ReadingSyncSession readingSync{nearbySync};
  enum class NearbyStartResult : uint8_t { IDLE, RUNNING, SUCCEEDED, FAILED };
  std::atomic<NearbyStartResult> nearbyStartResult{NearbyStartResult::IDLE};
  std::atomic<bool> nearbyCancelRequested{false};
  TaskHandle_t nearbyStartTask = nullptr;
  const char* nearbyModel = "X4";

  // Web server - owned by this activity
  std::unique_ptr<CrossPointWebServer> webServer;
  // One presentation slot: a card page or the saved Home / Daily Brief.
  PocketDaily::PresentationSlot presentation;
  PocketDaily::Content::ContentSessionInput contentInput;
  PocketDaily::Web::TransferFeedback transferDisplay{};  // copied under RenderLock
  unsigned long transferDisplayAt = 0;
  void renderTransfer() const;

  // Server status
  std::string connectedIP;
  std::string connectedSSID;  // For STA mode: network name, For AP mode: AP name

  // Performance monitoring
  unsigned long lastHandleClientTime = 0;

  // HN-1 radio self-healing ladder (docs/network-stability-analysis.md):
  // sustained-loss abandon plus the two-way gateway probe that catches the
  // zombie `WL_CONNECTED` state. The activity applies the returned action.
  PocketDaily::Web::StaRadioWatch staWatch;

  // Cached signal-strength bracket (0..4) for the WiFi indicator.
  int lastWifiBars = 0;

  void renderServerRunning() const;
  void renderWifiIndicator(int subHeaderTop) const;

  void onNetworkModeSelected(NetworkMode mode);
  void onWifiSelectionComplete(bool connected);
  void startAccessPoint();
  void startWebServer();
  void startNearbySync();
  void startUpdateCheck();
  void handleNearbyStartup();
  static void nearbyStartTaskTrampoline(void* context);
  void handleNearbySync();
  void renderNearbySync() const;
  void renderSessionExit(const char* label) const;
  void returnToLaunchOrigin();

 public:
  explicit CrossPointWebServerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       WebServerLaunchMode launchMode = WebServerLaunchMode::FILE_TRANSFER,
                                       bool autoJoinSavedNetwork = false, bool firstSetup = false)
      : Activity(launchMode == WebServerLaunchMode::POCKET_NEARBY_SYNC ? "PocketNearbySync" : "CrossPointWebServer",
                 renderer, mappedInput),
        launchMode(launchMode),
        autoJoinSavedNetwork(autoJoinSavedNetwork),
        firstSetup(firstSetup) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return webServer && webServer->isRunning(); }
  bool preventAutoSleep() override {
    return state == WebServerActivityState::NEARBY_STARTING || state == WebServerActivityState::NEARBY_HANDOFF ||
           (webServer && webServer->isRunning()) || nearbySync.isRunning();
  }
};
