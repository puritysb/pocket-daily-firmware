#include <Arduino.h>
#include <BoardConfig.h>
#include <DevButtonTrace.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#include <builtinFonts/all.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <time.h>

#include <cstring>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "KOReaderCredentialStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "pocket_daily/StagedFirmwareStore.h"
#include "pocket_daily/boot/ProductBoot.h"
#include "pocket_daily/boot/StandbyReturn.h"
#include "pocket_daily/boot/TrialLease.h"
#include "pocket_daily/boot/TrialReader.h"
#include "pocket_daily/dev/ScreenCapture.h"
#include "pocket_daily/dev/WakeClockTrace.h"
#include "pocket_daily/home/HomeInputs.h"
#include "pocket_daily/nearby_sync/DevSleepCycle.h"
#include "pocket_daily/nearby_sync/ExchangeWindow.h"
#include "pocket_daily/nearby_sync/ExchangeWindowMemory.h"
#include "pocket_daily/nearby_sync/KeyboardRemote.h"
#include "pocket_daily/nearby_sync/WifiSetup.h"
#include "pocket_daily/staged_firmware.h"
#include "util/ButtonNavigator.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/Timezones.h"
#include "util/TrialSnapshot.h"

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#else
// Pocket Daily: 16 KB loop task stack (Arduino default: 8 KB). Sized when the
// removed AgentDeck dashboard ran WS/HTTP/JSON/OTA chains on this task (X4
// canary panic at the WS-connect edge, 23ccd9d1). The companion web routes,
// BLE sync and staged OTA still run here; lower it only after a measured
// uxTaskGetStackHighWaterMark() across those paths (fork-delta-register R-10).
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;
static unsigned long lastX4ProPowerClickAt = 0;
RTC_NOINIT_ATTR PocketDaily::Boot::StandbyTicket standbyTicket;

namespace {
constexpr unsigned long X4PRO_POWER_DOUBLE_CLICK_MS = 500;
constexpr unsigned long X4PRO_POWER_CLICK_MAX_HOLD_MS = 300;
}  // namespace

// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;
// Boot-only latch: keep short input observed during the panel waveform until
// routing runs. No task, allocation or second framebuffer is needed.
static bool wakeCueInputObserved = false;
static bool observeWakeCueInput(int8_t, uint8_t) {
  wakeCueInputObserved = wakeCueInputObserved || gpio.rawInputActive();
  return false;  // Retain the display driver's ordinary BUSY wait.
}

// Fonts
// Built-in families carry regular, bold and italic. Bold-italic falls back to
// the bold face (EpdFontFamily::getFont), which keeps the CrossPoint 2.0 base
// inside the 6,553,600-byte OTA slot; SD-card fonts still ship all four styles.
EpdFont notoserif14RegularFont(&notoserif_14_regular);
EpdFont notoserif14BoldFont(&notoserif_14_bold);
EpdFont notoserif14ItalicFont(&notoserif_14_italic);
EpdFontFamily notoserif14FontFamily(&notoserif14RegularFont, &notoserif14BoldFont, &notoserif14ItalicFont,
                                    /*boldItalic=*/nullptr);
#ifndef OMIT_FONTS
EpdFont notoserif12RegularFont(&notoserif_12_regular);
EpdFont notoserif12BoldFont(&notoserif_12_bold);
EpdFont notoserif12ItalicFont(&notoserif_12_italic);
EpdFontFamily notoserif12FontFamily(&notoserif12RegularFont, &notoserif12BoldFont, &notoserif12ItalicFont,
                                    /*boldItalic=*/nullptr);
EpdFont notoserif16RegularFont(&notoserif_16_regular);
EpdFont notoserif16BoldFont(&notoserif_16_bold);
EpdFont notoserif16ItalicFont(&notoserif_16_italic);
EpdFontFamily notoserif16FontFamily(&notoserif16RegularFont, &notoserif16BoldFont, &notoserif16ItalicFont,
                                    /*boldItalic=*/nullptr);
EpdFont notoserif18RegularFont(&notoserif_18_regular);
EpdFont notoserif18BoldFont(&notoserif_18_bold);
EpdFont notoserif18ItalicFont(&notoserif_18_italic);
EpdFontFamily notoserif18FontFamily(&notoserif18RegularFont, &notoserif18BoldFont, &notoserif18ItalicFont,
                                    /*boldItalic=*/nullptr);

EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFontFamily notosans12FontFamily(&notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   /*boldItalic=*/nullptr);
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFontFamily notosans14FontFamily(&notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   /*boldItalic=*/nullptr);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFontFamily notosans16FontFamily(&notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   /*boldItalic=*/nullptr);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFontFamily notosans18FontFamily(&notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   /*boldItalic=*/nullptr);

#endif  // OMIT_FONTS

EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(&smallFont);

EpdFont ui10RegularFont(&ubuntu_10_regular);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(&ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_12_regular);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

#if FREEINK_DEVICE_X3 || FREEINK_DEVICE_X4
// Compatibility shim for SD updaters built before the aligned-body checksum
// edge case was fixed. Keep twelve bytes in the app image so this build's final
// segment table does not end exactly on the checksum's 16-byte boundary. The
// value has no runtime role; `retain` prevents section GC from removing it.
__attribute__((used, retain))
const uint32_t sdUpdaterAlignmentCompat[3] = {0x58334431, 0x58334432, 0x58334433};  // X3D1/X3D2/X3D3
#endif

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 4;
constexpr uint32_t SILENT_REBOOT_TARGET_CLOCK_WIFI = 5;
constexpr uint32_t SILENT_REBOOT_TARGET_AFTER_HOME_WIFI = 6;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_AFTER_HOME_WIFI;
static bool resumedHomeWifiClock = false;
static uint32_t elapsedHomeIdleMs = 0;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;
#ifdef ENABLE_DEV_REMOTE_FLASH
static bool devHomeWakePending = false;
#endif

// The EEGO A4 panel must not stay powered under a static image: it fuzzes and
// earlier screens show through. Its driver sends the power-off 500 ms after the
// last refresh, as the stock firmware does; the next paint powers it on again.
static void idleDisplayWhileAwake() {
#if FREEINK_DEVICE_EEGO_A4
  if (!BoardConfig::isEegoA4()) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (lock.ownsLock()) display.controllerIdle();
#endif
}

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the live state across the reboot instead of re-deriving it from
// settings. Cleared with the magic in setup().
void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName, uint32_t bookKey = 0) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  if (target == SILENT_REBOOT_TARGET_READER) {
    APP_STATE.savedReaderNavigation = activityManager.readerNavigation();
    APP_STATE.saveToFile();
  }
  armSilentReboot(target);
  silentRebootPayload |= bookKey << 1;
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToPreviewBook(uint32_t key) {
  silentRestartTo(PocketDaily::Boot::kRebootTargetPocketDaily, "preview-book", key);
}

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToClockWifi() { silentRestartTo(SILENT_REBOOT_TARGET_CLOCK_WIFI, "clock-wifi"); }
void silentRestartToSettings() { silentRestartTo(SILENT_REBOOT_TARGET_SETTINGS, "settings"); }

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

bool handleX4ProFrontlightDoubleClick() {
  if (!BoardConfig::isX4Pro() || !SETTINGS.doubleClickPwrLight || !gpio.wasReleased(HalGPIO::BTN_POWER)) {
    return false;
  }

  const unsigned long now = millis();
  if (gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS) {
    lastX4ProPowerClickAt = 0;
    return false;
  }

  if (lastX4ProPowerClickAt == 0 || now - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = now;
    return false;
  }

  lastX4ProPowerClickAt = 0;
  toggleFrontlight();
  return true;
}

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is bounded (join deadline + drain event budget), skipped on low battery,
// and sleep is never blocked on the network: a failed join or delivery just
// sleeps with the previous image and the queued events retry on the next
// drain (at-least-once). The caller's WiFi shutdown tears the radio down
// either way. Deferrable events already queued (reader.exit) ride along in
// the same drain.
static void deliverSleepPluginEvents(const bool allowNetwork) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  // Pocket Daily: deliver over an already-connected STA link only. Joining
  // Wi-Fi on the way into sleep would raise the radio beside the BLE standby
  // stack on a fragmented heap; queued events retry on the next online drain.
  if (allowNetwork && WiFi.status() == WL_CONNECTED) pluginevents::drain(&renderer);
}

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
#ifdef ENABLE_DEV_REMOTE_FLASH
  Pocket::NearbySync::DevSleepCycle::startedOnWifi(WiFi.status() == WL_CONNECTED);
  Pocket::NearbySync::DevSleepCycle::checkpoint(Pocket::NearbySync::DevSleepCycle::Checkpoint::WifiEntry,
                                                powerManager.getBatteryPercentage());
#endif
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (Pocket::NearbySync::DevSleepCycle::timerRequested()) {
    RenderLock lock;
    const auto run = Pocket::NearbySync::DevSleepCycle::runNumber();
    if (!PocketDaily::DevCapture::saveLayoutInputs(run, false) || !PocketDaily::DevCapture::saveHome(run))
      LOG_ERR("VISUAL", "Actual Home evidence failed");
  }
#endif
  // A wake/book-close window may still own the radio. Reclaim it before the
  // sleep paint can load fonts; after releasing the frame, start a fresh window.
  Pocket::NearbySync::Window::close(Pocket::NearbySync::Window::CloseReason::SLEEP_FRAME);
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();
  APP_STATE.lastSleepInPocketDaily = activityManager.inPocketDailyShell();
  APP_STATE.savedReaderNavigation = activityManager.readerNavigation();
  APP_STATE.sleptCleanly = true;

  // An information surface keeps informing while it sleeps: give the current
  // activity the chance to own the retained frame instead of the sleep screen.
  // Pocket Daily paints its Daily Brief here, so powering the device down
  // leaves reading, weather and today's schedule on the panel for as long as
  // it sits there. Runs BEFORE deepSleepInProgress so the render task is still normal.
  const bool ownSleepFrame = activityManager.paintSleepFrame();

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  deliverSleepPluginEvents(true);

  const bool isQuickResumeSleep =
      ownSleepFrame ||  // the frame we just painted is the one to resume onto
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  // Skip the sleep-screen swap entirely when the activity owns the frame —
  // replaceActivity() would paint SleepActivity straight over it.
  if (!ownSleepFrame) {
    activityManager.goToSleep(fromTimeout);
  }

#ifdef ENABLE_DEV_REMOTE_FLASH
  if (Pocket::NearbySync::DevSleepCycle::timerRequested()) {
    RenderLock lock;
    if (!PocketDaily::DevCapture::saveLayoutInputs(Pocket::NearbySync::DevSleepCycle::runNumber(), true) ||
        !PocketDaily::DevCapture::save(Pocket::NearbySync::DevSleepCycle::runNumber()))
      LOG_ERR("VISUAL", "Sleep capture failed");
  }
#endif
  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

#ifdef ENABLE_TERMINAL_BLE_STANDBY
  // The outgoing network activity has stopped its servers in onExit(). Return
  // the Wi-Fi driver heap before admitting BLE, including sleep from Sync.
  if (WiFi.getMode() != WIFI_MODE_NULL && Pocket::NearbySync::Window::standbyEligible()) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
#endif

  // Pocket Reading Sync: the sleep frame is on the panel; give a paired phone
  // 20 s to exchange places (docs/reading-sync-ble-v1.md), then sleep. Never
  // while Wi-Fi is up: BLE and Wi-Fi stay mutually exclusive.
  if (WiFi.getMode() == WIFI_MODE_NULL) {
    // The saved image is retained by the panel. Give its actual RAM back to
    // NimBLE; this path never reallocates it before the terminal sleep/reset.
#ifdef ENABLE_DEV_REMOTE_FLASH
    const uint32_t beforeFree = ESP.getFreeHeap(), beforeBlock = ESP.getMaxAllocHeap();
#endif
    const bool released = Pocket::NearbySync::Window::releaseSleepFrame(renderer);
#ifdef ENABLE_DEV_REMOTE_FLASH
    Pocket::NearbySync::DevSleepCycle::frameReleased(beforeFree, beforeBlock, ESP.getFreeHeap(), ESP.getMaxAllocHeap(),
                                                     renderer.getBufferSize(), released);
    Pocket::NearbySync::DevSleepCycle::checkpoint(Pocket::NearbySync::DevSleepCycle::Checkpoint::FrameReleased,
                                                  powerManager.getBatteryPercentage());
#else
    (void)released;
#endif
    bool allowStandby = true;
#ifdef ENABLE_DEV_REMOTE_FLASH
    const bool devCycleActive = Pocket::NearbySync::DevSleepCycle::active();
    allowStandby = !devCycleActive || Pocket::NearbySync::DevSleepCycle::standbyRequested();
#endif
    if (released && allowStandby && Pocket::NearbySync::Window::standbyEligible()) {
      halTiltSensor.deepSleep();
      display.deepSleep();
      powerLock.release();
#ifdef ENABLE_DEV_REMOTE_FLASH
      Pocket::NearbySync::DevSleepCycle::checkpoint(Pocket::NearbySync::DevSleepCycle::Checkpoint::BeforeLightSleep,
                                                    powerManager.getBatteryPercentage());
#endif
      if (powerManager.beginBleStandby()) {
        uint32_t deadline = 0;
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (devCycleActive)
          deadline = Pocket::NearbySync::DevSleepCycle::standbyLimitMs();  // recover remotely if the app never arrives
#endif
        const uint32_t standbyStarted = millis();
        const auto outcome = Pocket::NearbySync::Window::runStandby(renderer, deadline);
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (devCycleActive) {
          Pocket::NearbySync::DevSleepCycle::standbyEvidence(
              powerManager.bleStandbySleepCount(), powerManager.bleStandbySleepMillis(), millis() - standbyStarted);
          Pocket::NearbySync::DevSleepCycle::complete(Pocket::NearbySync::Window::statistics());
        }
#else
        (void)standbyStarted;
#endif
        if (outcome != Pocket::NearbySync::Window::StandbyExit::DeepSleep) {
#ifdef ENABLE_DEV_REMOTE_FLASH
          DevButtonTrace::checkpoint(DevButtonTrace::SleepStandbyRestart);
#endif
          using PocketDaily::Boot::StandbyReturn;
          PocketDaily::Boot::armStandbyReturn(
              standbyTicket, outcome == Pocket::NearbySync::Window::StandbyExit::SameWifi ? StandbyReturn::SameWifi
                                                                                          : StandbyReturn::Reader);
          Storage.prepareForDeepSleep();
          ESP.restart();
          for (;;) delay(1000);
        }
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (devCycleActive) {
          Storage.prepareForDeepSleep();
          ESP.restart();  // the pre-armed LAN route exposes the failed trial
          for (;;) delay(1000);
        }
#endif
        Storage.prepareForDeepSleep();
        PocketDaily::TrialLease::beforeSleep();
        powerManager.startDeepSleep(gpio);
      }
    }
    Pocket::NearbySync::Window::runBeforeDeepSleep(activityManager.renderCount(), renderer);
  } else {
    Pocket::NearbySync::Window::close(Pocket::NearbySync::Window::CloseReason::RADIO_OWNER);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  halTiltSensor.deepSleep();
  display.deepSleep();
#ifdef ENABLE_DEV_REMOTE_FLASH
  const bool devCycle = Pocket::NearbySync::DevSleepCycle::active();
  const bool devTimer =
      devCycle && Pocket::NearbySync::DevSleepCycle::timerRequested() && powerManager.armDevSleepTimer();
  if (devCycle) {
    Pocket::NearbySync::DevSleepCycle::timerArmed(devTimer);
    Pocket::NearbySync::DevSleepCycle::complete(Pocket::NearbySync::Window::statistics());
  }
#endif
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

#ifdef ENABLE_DEV_REMOTE_FLASH
  // Software return is the default experiment; an explicit X3 timer trial
  // continues through real deep sleep and rejoins Wi-Fi after the timer wake.
  if (devCycle && !devTimer) {
    ESP.restart();
    for (;;) delay(1000);
  }
#endif
  PocketDaily::TrialLease::beforeSleep();
  powerManager.startDeepSleep(gpio);
}

void setupDisplayAndFonts(bool seamless = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(NOTOSERIF_14_FONT_ID, notoserif14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSERIF_12_FONT_ID, notoserif12FontFamily);
  renderer.insertFont(NOTOSERIF_16_FONT_ID, notoserif16FontFamily);
  renderer.insertFont(NOTOSERIF_18_FONT_ID, notoserif18FontFamily);

  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
  BoardConfig::holdPowerRails();
#ifdef ENABLE_DEV_REMOTE_FLASH
  DevButtonTrace::bootStarted(static_cast<uint8_t>(esp_reset_reason()));
#endif

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  // Explicit trial recovery must precede GPIO/SD/display initialization.
#ifdef ENABLE_RTC_PROBE_ARENA
  LOG_INF("TRIAL", "RTC_PROBE_RESERVED_V1: explicit non-shipping diagnostic image");
#endif
  PocketDaily::TrialLease::onBoot();
  HalSystem::begin();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const uint32_t previewBookKey =
      snapshotTarget == PocketDaily::Boot::kRebootTargetPocketDaily && HalSystem::isSoftwareRestart()
          ? silentRebootPayload >> 1
          : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  resumedHomeWifiClock = snapshotTarget == SILENT_REBOOT_TARGET_AFTER_HOME_WIFI && HalSystem::isSoftwareRestart();
  if (resumedHomeWifiClock) {
    elapsedHomeIdleMs = silentRebootPayload >> 1;
    Pocket::NearbySync::Window::finishHomeClockAttempt();
  }
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  gpio.begin();
  powerManager.begin();
  Pocket::NearbySync::WifiSetup::beginBoot(HalSystem::isSoftwareRestart());
  const auto standbyReturn = PocketDaily::Boot::consumeStandbyReturn(standbyTicket, HalSystem::isSoftwareRestart());

  // Board TX-power ceiling. It can only be set once WiFi has started, so it is
  // applied on every STA/AP start rather than at each place that brings WiFi up.
  if (BoardConfig::ACTIVE.wifiMaxTxPower != 0) {
    const auto applyTxCap = [](arduino_event_id_t, arduino_event_info_t) {
      const esp_err_t err = esp_wifi_set_max_tx_power(static_cast<int8_t>(BoardConfig::ACTIVE.wifiMaxTxPower));
      if (err != ESP_OK) LOG_ERR("WIFI", "TX power cap failed: %d", err);
    };
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_AP_START);
  }

  const auto wakeupReason = gpio.getWakeupReason();
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  // The Metalio boots after the button is released, so it skips the check.
  const bool wakeHoldVerified = wakeupReason != HalGPIO::WakeupReason::PowerButton || BoardConfig::isMetalioEInk4() ||
                                gpio.verifyPowerButtonWakeup();

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  // The Picco has no second app slot to flash into (partitions_picco.csv).
  const bool recoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                                    !BoardConfig::isPicco() && mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif
  if (const esp_partition_t* runningPartition = esp_ota_get_running_partition()) {
    LOG_INF("MAIN", "Running partition: %s @ 0x%06x", runningPartition->label, runningPartition->address);
  }

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  // Pocket boot seam (SEAM.md): wire the product boot hooks, then run them in
  // the same order the inline code used to run.
  PocketDaily::Boot::begin(renderer, deepSleepInProgress);
  PocketDaily::Boot::installJapaneseFont();
  PocketDaily::Boot::installKoreanFont();

  HalSystem::checkPanic();

  PocketDaily::Boot::beginNetHealth();
  APP_STATE.loadFromFile();
#ifdef ENABLE_DEV_REMOTE_FLASH
  const bool devTimerWake = powerManager.devWokeFromTimer();
#else
  constexpr bool devTimerWake = false;
#endif
  const bool isSleepWake = PocketDaily::TrialReader::resuming() || devTimerWake ||
                           wakeupReason == HalGPIO::WakeupReason::PowerButton ||
                           standbyReturn != PocketDaily::Boot::StandbyReturn::None;
  const bool wokeFromSavedSleep = hasSleepNavigation(APP_STATE.sleptCleanly, isSleepWake, APP_STATE.showBootScreen);
  const bool isPersistedSleepWake = wokeFromSavedSleep && !APP_STATE.showBootScreen;

  if (recoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  const bool firstPocketSetup = gpio.deviceIsX3() && !isSilentReboot && !isSleepWake &&
                                !Storage.exists(CrossPointSettings::getFilePath()) && APP_STATE.openEpubPath.empty();
  SETTINGS.loadFromFile();
  const bool firstBootAfterCrossPoint = SETTINGS.loadedStockCrossPointFile && !isSilentReboot && !isSleepWake;
  // Waking returns to the shell the device slept in (stock returns to its only
  // shell, Home, or the open book); a boot without a clean sleep (reset, update,
  // power loss) follows the startupApp setting, read only now that it is loaded.
  const bool restoringReader = isSilentReboot && snapshotTarget == SILENT_REBOOT_TARGET_READER;
  const ReaderNavigation restoredNavigation =
      (wokeFromSavedSleep || restoringReader)
          ? APP_STATE.savedReaderNavigation.value_or(legacyReaderNavigation(APP_STATE.lastSleepInPocketDaily))
          : legacyReaderNavigation(SETTINGS.startupApp == CrossPointSettings::STARTUP_POCKET_DAILY);
  activityManager.restoreReaderNavigation(restoredNavigation);
  const bool startInPocketDaily = restoredNavigation.shell == ReaderReturn::PocketDaily;
  if (APP_STATE.sleptCleanly) {
    APP_STATE.sleptCleanly = false;
    APP_STATE.saveToFile();
  }
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  OPDS_TOKENS.loadFromFile();
  UITheme::getInstance().reload();
  PocketDaily::Boot::loadPersistedState(gpio.deviceIsX3());
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Seed the system clock from the battery-backed RTC: on RTC boards it is the
  // only real clock across power-off, and time() is what plugin event
  // timestamps, TLS and file dates read. Placed before trustedtime::init(),
  // whose floor restore vetoes a lagging RTC and restores the floor instead.
#ifdef ENABLE_DEV_REMOTE_FLASH
  PocketDaily::WakeClockTrace::beforeClockRestore(resumedHomeWifiClock);
#endif
  struct tm rtcLocal;
  if (halClock.localTime(rtcLocal)) {
    // localTime() renders the RTC's UTC epoch under the TZ rule applied above,
    // so mktime() inverts it exactly (tm_isdst included).
    if (trustedtime::adopt(static_cast<int64_t>(mktime(&rtcLocal)))) halClock.confirmSystemTime();
    LOG_INF("CLK", "RTC clock read: %04d-%02d-%02d %02d:%02d", rtcLocal.tm_year + 1900, rtcLocal.tm_mon + 1,
            rtcLocal.tm_mday, rtcLocal.tm_hour, rtcLocal.tm_min);
  }
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init([] { halClock.confirmSystemTime(); });
#ifdef ENABLE_DEV_REMOTE_FLASH
  PocketDaily::WakeClockTrace::afterClockRestore();
#endif

  // Prewarm the static settings metadata before the web server/File Transfer
  // path starts. The first construction allocates many small vectors; doing it
  // lazily inside GET /api/settings can collide with upload buffers on X4/C3.
  const auto& baseSettings = getBaseSettingsList();
  LOG_DBG("MAIN", "Prewarmed %u base settings (free heap: %u)", (unsigned)baseSettings.size(),
          (unsigned)ESP.getFreeHeap());

  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference.
  const bool restoreLightOn =
      isSilentReboot ? silentRebootLightOn : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);

  if (standbyReturn == PocketDaily::Boot::StandbyReturn::Reader) wakePowerReleasePending = true;

  // A checked one-shot maintenance return must rejoin Wi-Fi even after a
  // cold USB boot; ordinary charge-sleep and wake-hold policy are unchanged.
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must still be held (ghost-wake debounce).
      if (PocketDaily::TrialLease::requestedSurface() == PocketDaily::TrialLease::Surface::None && !wakeHoldVerified &&
          SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP) {
        LOG_DBG("MAIN", "Power-button wake not held through verification, sleeping");
        Storage.prepareForDeepSleep();
        PocketDaily::TrialLease::beforeSleep();
        powerManager.startDeepSleep(gpio);
      }
      wakePowerReleasePending = true;
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      if (PocketDaily::TrialLease::requestedSurface() != PocketDaily::TrialLease::Surface::None) break;
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_PICCO
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono has no armable GPIO wake
      // (its button is behind the PMIC). Metalio also needs native USB available
      // after a USB-powered boot, as does the Picco. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. Sleeping any of these here would strand
      // the device in a USB-replug boot loop (or sleep right after a flash).
      break;
#else
      Storage.prepareForDeepSleep();
      PocketDaily::TrialLease::beforeSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

#ifdef ENABLE_RTC_PROBE_ARENA
  // Follows the unchanged native GPIO wake/hold policy. Release only a verified
  // run-owned electrical actuator before normal input dispatch.
  PocketDaily::TrialReader::releaseGPIOProbe(wakeupReason == HalGPIO::WakeupReason::PowerButton, wakeHoldVerified);
#endif

  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool needsWakeRefresh = false;
  bool wakeSkipToReader = false;

  setupDisplayAndFonts(resume != BootResume::Splash);

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
        // A retained closed-book tab opens once, then yields to the real
        // page. Replace the existing wake refresh; never add an animation
        // loop or a minimum dwell. A held button bypasses even this refresh.
        uint32_t wakeRefreshMs = 0;
        wakeSkipToReader = gpio.deviceIsX3() && gpio.rawInputActive();
        if (!wakeSkipToReader && (!gpio.deviceIsX3() || SETTINGS.sleepWakeIndicator)) {
          PocketDaily::Boot::paintWakeCue(renderer, gpio.deviceIsX3());
          wakeSkipToReader = gpio.deviceIsX3() && gpio.rawInputActive();
          if (!wakeSkipToReader) {
            const auto started = millis();
            wakeCueInputObserved = false;
            if (gpio.deviceIsX3()) display.setBusyWaitSliceHook(observeWakeCueInput);
            renderer.displayBuffer(gpio.deviceIsX3() ? HalDisplay::FAST_REFRESH : HalDisplay::HALF_REFRESH);
            if (gpio.deviceIsX3()) display.setBusyWaitSliceHook(nullptr);
            wakeRefreshMs = millis() - started;
            LOG_INF("WAKE", "Cue refresh %lu ms", static_cast<unsigned long>(wakeRefreshMs));
            // Panel waveforms cannot be cancelled. Sample immediately after
            // the refresh and route to the book without another cue or hold.
            wakeSkipToReader = gpio.deviceIsX3() && (wakeCueInputObserved || gpio.rawInputActive());
          }
        }
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (devTimerWake &&
            !PocketDaily::DevCapture::saveWake(PocketDaily::DevCapture::savedRun(), wakeRefreshMs, wakeSkipToReader)) {
          LOG_ERR("WAKE", "Could not save developer wake evidence");
        }
#endif
      } else {
        // Clean the retained sleep image as part of the first Home paint.
        needsWakeRefresh = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      break;
  }

  // Consume even on recovery/crash boots: those routes take precedence, but
  // must not leave a stale automatic radio request for a later normal boot.
  const auto devBootReturn = PocketDaily::Boot::consumeDevBootReturn();
#ifdef ENABLE_DEV_REMOTE_FLASH
  // A failed explicit experiment returns to its pre-armed LAN route so its
  // crash report can be inspected remotely. Ordinary crash boots are unchanged.
  devHomeWakePending = devTimerWake && devBootReturn == PocketDaily::Boot::DevBootReturn::SyncSta &&
                       Pocket::NearbySync::DevSleepCycle::homeWakeRequested(PocketDaily::DevCapture::savedRun());
  const bool devCycleInterrupted =
      devBootReturn == PocketDaily::Boot::DevBootReturn::SyncSta &&
      (Pocket::NearbySync::DevSleepCycle::interruptIfRunning() || PocketDaily::DevCapture::recoverReader());
#else
  constexpr bool devCycleInterrupted = false;
#endif
  // Pocket seam: true when this boot is a transfer session's teardown restart
  // landing on the Pocket Daily or Library shell (staged-firmware offer).
  bool landsOnShell = false;
  bool offerBeforeReading = false;
  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (HalSystem::isRebootFromCrash() && !devCycleInterrupted) {
    // Panic, watchdog and power-fault resets all leave an SD report. Surface it
    // immediately instead of silently resuming into the failing interaction.
    activityManager.goToCrashReport();
  } else if (PocketDaily::TrialReader::begin()) {
    // Only a checked developer-provisioned lease can select its owned fixture.
  } else if (const auto surface = PocketDaily::TrialLease::requestedSurface();
             surface != PocketDaily::TrialLease::Surface::None) {
    using PocketDaily::TrialLease::Surface;
    switch (surface) {
      case Surface::Sync:
        activityManager.goToPocketNearbySync(true);
        break;
      case Surface::FileTransfer:
        activityManager.goToFileTransfer(true);
        break;
      case Surface::Home:
        activityManager.goHome();
        break;
      case Surface::Library:
        activityManager.goToLibrary();
        break;
      case Surface::Settings:
        activityManager.goToSettings();
        break;
      case Surface::None:
        break;
    }
  } else if (Pocket::NearbySync::WifiSetup::wantsJoin()) {
    activityManager.goToPocketNearbySync(true);
  } else if (Pocket::NearbySync::WifiSetup::wantsBluetooth()) {
    activityManager.goToPocketNearbySync();
  } else if (standbyReturn == PocketDaily::Boot::StandbyReturn::SameWifi) {
    activityManager.goToPocketNearbySync(true);
  } else if (devBootReturn != PocketDaily::Boot::DevBootReturn::None
#ifdef ENABLE_DEV_REMOTE_FLASH
             && !devHomeWakePending
#endif
  ) {
    // Dev loop only: consume the one-shot marker before reconnecting. Missing
    // credentials or association failure leaves the normal Wi-Fi chooser.
    using PocketDaily::Boot::DevBootReturn;
#ifdef ENABLE_DEV_REMOTE_FLASH
    if (devBootReturn == DevBootReturn::ReaderCapture) {
      if (!PocketDaily::DevCapture::beginReader()) activityManager.goToPocketNearbySync(true);
    } else if (devBootReturn == DevBootReturn::BleSleepCycle) {
      if (Pocket::NearbySync::DevSleepCycle::begin()) {
        if (Pocket::NearbySync::DevSleepCycle::standbyRequested())
          activityManager.goToPocketNearbySync(true);
        else
          activityManager.goToPocketDaily();
      } else
        activityManager.goToPocketNearbySync(true);
    } else
#endif
        if (devBootReturn == DevBootReturn::SyncSta || devBootReturn == DevBootReturn::SyncMenu)
      activityManager.goToPocketNearbySync(devBootReturn == DevBootReturn::SyncSta);
    else
      activityManager.goToFileTransfer(devBootReturn == DevBootReturn::FileTransferSta);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReaderFrom(restoredNavigation.reader, APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent &&
             (snapshotTarget == PocketDaily::Boot::kRebootTargetPocketDaily || resumedHomeWifiClock)) {
    // A staged update still gets the first confirmation after Sync. A deleted
    // or changed shelf must never redirect the tap to another book.
    if (previewBookKey) offerBeforeReading = PocketDaily::StagedFirmware::consumeOffer(true, true);
    const auto* book =
        previewBookKey && !offerBeforeReading ? PocketDaily::Home::resolvePreviewBook(previewBookKey) : nullptr;
    if (book) {
      activityManager.goToReaderFrom(ReaderReturn::PocketDaily, *book);
    } else {
      activityManager.goToPocketDaily();
      landsOnShell = true;
    }
  } else if (resume == BootResume::Silent && snapshotTarget == PocketDaily::Boot::kRebootTargetPocketNearbySync) {
    activityManager.goToPocketNearbySync();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_CLOCK_WIFI) {
    activityManager.goToPocketNearbySync(true);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
    landsOnShell = true;
  } else if (firstPocketSetup && !mappedInputManager.isPressed(MappedInputManager::Button::Back)) {
    // Persist before offering setup: skipping or timing out must not trap the
    // next boot in pairing. Never erase bonds, books or saved networks here.
    if (SETTINGS.saveToFile())
      activityManager.goToPocketNearbySync(false, true);
    else
      activityManager.goToPocketDaily();
  } else if (firstBootAfterCrossPoint && !mappedInputManager.isPressed(MappedInputManager::Button::Back)) {
    // First boot after an install from stock CrossPoint: open Sync once so the
    // companion that staged this image reconnects without menu steps. The
    // settings load already resaved the fork marker, so this never repeats.
    // Saved Wi-Fi joins directly; without it X3 offers Bluetooth setup and X4
    // shows the Sync chooser. Read offline / five idle minutes return to reading.
    // Stock CrossPoint's wifi.json shares this format and per-device key.
    const bool savedNetwork = WIFI_STORE.loadFromFile() && WIFI_STORE.getCredentialCount() > 0;
    if (savedNetwork || gpio.deviceIsX3())
      activityManager.goToPocketNearbySync(savedNetwork, true);
    else
      activityManager.goToPocketNearbySync();
  } else if (mappedInputManager.isPressed(MappedInputManager::Button::Back)) {
    // CrossPoint Home is always one deliberate held button away, but is no
    // longer the product's default boot identity.
    activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
  } else if (!APP_STATE.openEpubPath.empty() && APP_STATE.readerActivityLoadCount == 0 &&
             (wakeSkipToReader || mappedInputManager.isPressed(MappedInputManager::Button::Confirm) ||
              (resume == BootResume::SplashlessWake && APP_STATE.lastSleepFromReader))) {
    // OK held, or waking from the book's Quick Resume page, which promises the
    // same page. Stock's boot-loop guard: a book that crashes the reader is not
    // reopened on the next boot.
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReaderFrom(wakeReaderOrigin(restoredNavigation, APP_STATE.lastSleepFromReader), path,
                                   allowFastInitialReaderRefresh);
  } else if (!startInPocketDaily || !activityManager.goToPocketDaily()) {
    activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
  }

  // Consumed on every boot (one-shot). A firmware image the companion
  // published in the session that just restarted gets the SD updater's
  // confirmation on top of the shell; validation runs with the radio off.
  // Nothing is flashed without the reader's explicit Confirm.
  if (offerBeforeReading || PocketDaily::StagedFirmware::consumeOffer(resume == BootResume::Silent, landsOnShell)) {
    auto offer = makeUniqueNoThrow<SdFirmwareUpdateActivity>(renderer, mappedInputManager,
                                                             PocketDaily::StagedFirmware::kPublishPath);
    if (offer)
      activityManager.pushActivity(std::move(offer));
    else
      LOG_ERR("MAIN", "OOM: staged firmware offer");
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  // Pocket Reading Sync: waking from sleep onto the shell opens an exchange
  // window once the first frame is drawn (ExchangeWindow waits for it).
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton && resume != BootResume::Silent && !recoveryFirmwareMode &&
      !HalSystem::isRebootFromCrash() && devBootReturn == PocketDaily::Boot::DevBootReturn::None) {
    Pocket::NearbySync::Window::arm(Pocket::NearbySync::Window::Trigger::WAKE, activityManager.renderCount());
  }

  // The wake release is consumed separately. A new click after Home appears
  // should not wait for the long-press startup guard.
  allowSleepAt = millis() + (SETTINGS.shortPwrBtn == CrossPointSettings::SLEEP ? 120 : 2000);
  // Edge-latch the power button from here on: a busy activity can block a
  // loop iteration for seconds, and a press-and-release inside that window is
  // invisible to the polled check below (this is why the power button felt
  // dead on the AgentDeck dashboard). Attached after boot wake validation so
  // the boot press can't latch.
  gpio.attachPowerButtonLatch();
}

#ifdef ENABLE_BLE_STANDBY
// Home has lent its framebuffer and released BLE. Join only a saved network,
// and release STA before returning to the ordinary Home listener.
static bool tryHomeWifiClock(uint32_t budgetMs) {
  if (!WIFI_STORE.loadFromFile() || !WIFI_STORE.getCredentialCount()) return false;
  const uint32_t started = millis();
  const auto canContinue = [&]() {
    HalSystem::feedWatchdogIfRegistered();
    gpio.update();
    return !gpio.rawInputActive() && millis() - started < budgetMs && halClock.needsTimeCheck();
  };
  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) return false;
  auto credential = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  // A visible saved network takes precedence over an out-of-range last SSID.
  // Keep the last credential as a fallback for a hidden network.
  int count = WiFi.scanNetworks(true);
  while (count == WIFI_SCAN_RUNNING && canContinue()) {
    delay(20);
    count = WiFi.scanComplete();
  }
  for (int i = 0; i < count; ++i) {
    const auto visible = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (visible) {
      credential = visible;
      break;
    }
  }
  WiFi.scanDelete();
  if (credential && canContinue()) {
    WiFi.begin(credential->ssid.c_str(), credential->password.c_str());
    bool requestedTime = false;
    while (canContinue()) {
      if (!requestedTime && WiFi.status() == WL_CONNECTED) {
        trustedtime::startSync();
        requestedTime = true;
      }
      delay(20);
    }
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  return true;
}
#endif

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (DevButtonTrace::active()) {
    DevButtonTrace::setSurface(activityManager.isForegroundReader() ? DevButtonTrace::Reader
                               : (activityManager.isForegroundHome() || activityManager.allowsAppConnection())
                                   ? DevButtonTrace::Home
                                   : DevButtonTrace::Other);
  }
#endif
  mappedInputManager.update();
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (activityManager.isReaderActivity() && mappedInputManager.wasReleased(MappedInputManager::Button::Back)) {
    Pocket::NearbySync::Window::noteHomeReturn(Pocket::NearbySync::Stats::ReturnStage::InputDetected);
  }
#endif

#ifdef ENABLE_DEV_REMOTE_FLASH
  if (devHomeWakePending) {
    devHomeWakePending = false;
    activityManager.loop();
    activityManager.requestUpdateAndWait();
    {
      RenderLock lock;
      const auto run = PocketDaily::DevCapture::savedRun();
      if (!PocketDaily::DevCapture::saveLayoutInputs(run, false, true) || !PocketDaily::DevCapture::saveHome(run, true))
        LOG_ERR("VISUAL", "Returned Home capture failed");
    }
    activityManager.goToPocketNearbySync(true);
    return;
  }
  if (Pocket::NearbySync::DevSleepCycle::active() && millis() >= allowSleepAt &&
      (!Pocket::NearbySync::DevSleepCycle::standbyRequested() || WiFi.status() == WL_CONNECTED ||
       millis() - allowSleepAt >= 30000)) {
    activityManager.loop();
    activityManager.requestUpdateAndWait();
    enterDeepSleep();
    return;
  }
#endif

  idleDisplayWhileAwake();

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setFadingFix(SETTINGS.fadingFix);

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
#ifdef ENABLE_DEV_REMOTE_FLASH
      if (cmd == "DEV_SYNC_STA") {
        if (PocketDaily::Boot::requestDevSyncSta()) {
          LOG_INF("DEVUSB", "Same Wi-Fi return armed");
          logSerial.flush();
          ESP.restart();
        } else {
          LOG_ERR("DEVUSB", "Could not save Same Wi-Fi return; staying here");
        }
      }
#endif
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
      }
    }
  }

  // Check for any user activity (button press or release) or active background work
  static unsigned long lastActivityTime = resumedHomeWifiClock ? 0UL - elapsedHomeIdleMs : millis();
  const bool localActivity =
      gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || halTiltSensor.hadActivity();
  if (localActivity || activityManager.preventAutoSleep() || PocketDaily::TrialReader::preparingAutoWake()) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  // Let wake continue as soon as its hold has been verified. The release can
  // arrive after setup, so consume that one input frame rather than making it
  // a page turn, refresh, or other short power-button action.
  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    gpio.clearPowerHoldLatch();
    wakePowerReleasePending = false;
    return;
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    // The combo's power press must not later read as a sleep request.
    gpio.clearPowerHoldLatch();
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  // Consume the second X4 Pro power-button release so it does not also run a
  // configured short-power action after toggling the frontlight.
  if (handleX4ProFrontlightDoubleClick()) {
    return;
  }

  const bool x4ProDoubleClickPwrLight = BoardConfig::isX4Pro() && SETTINGS.doubleClickPwrLight;

#if FREEINK_CAP_TOUCH
  // A single X4 Pro power click becomes Confirm only after the frontlight
  // double-click window expires without a second click.
  mappedInputManager.setPowerConfirmClickFrame(false);
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM && x4ProDoubleClickPwrLight) {
    if (lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
      lastX4ProPowerClickAt = 0;
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
    // A release held too long to be a double-click candidate (but still within
    // the normal Confirm press duration) never reaches handleX4ProFrontlightDoubleClick's
    // click tracking above, so it needs its own Confirm check here.
    if (mappedInputManager.wasReleased(MappedInputManager::Button::Power) &&
        gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS &&
        gpio.getPowerButtonHeldTime() <= SETTINGS.getPowerButtonDuration()) {
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
  }
#endif

  // Same deferral for SLEEP: getPowerButtonDuration() drops to 10ms so a quick
  // tap sleeps the device, which otherwise fires on button-down and never lets
  // a second click land. Sleep only once the double-click window has passed.
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP && x4ProDoubleClickPwrLight &&
      lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = 0;
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    PocketDaily::TrialReader::observeAutoSleep(sleepTimeoutMs, millis() - lastActivityTime);
#ifdef ENABLE_DEV_REMOTE_FLASH
    PocketDaily::WakeClockTrace::autoSleep();
#endif
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // A hold that woke the device must be released before it can count as a new
  // in-app long press. Otherwise a user who keeps holding after wake would put
  // the device straight back to sleep once allowSleepAt expires.
  static bool powerReleasedSinceWake = false;
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  // On X4 Pro with SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  const bool x4ProAwaitingClickWindow = x4ProDoubleClickPwrLight &&
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                        gpio.getPowerButtonHeldTime() <= X4PRO_POWER_CLICK_MAX_HOLD_MS;

  if (!x4ProAwaitingClickWindow && powerReleasedSinceWake && millis() >= allowSleepAt &&
      gpio.consumePowerHold(SETTINGS.getPowerButtonDuration())) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      millis() >= allowSleepAt && mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasReleased(MappedInputManager::Button::Power))) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }

#ifdef ENABLE_BLE_STANDBY
  // Home lends its framebuffer to BLE and restores it before input dispatch
  // or a clock repaint. A repaint does not extend the user's idle deadline.
  namespace HomeBle = Pocket::NearbySync::Window;
  static bool homeConnectionAttempted = false;
  static bool homeRepaintAfterRelease = false;
  const uint32_t homeIdleMs = millis() - lastActivityTime;
  const bool allowsHomeConnection = SETTINGS.pocketAppConnection && activityManager.allowsAppConnection();
  if (localActivity || !allowsHomeConnection) homeConnectionAttempted = false;
  const uint32_t homeConnectionMs = HomeBle::homeConnectionRemainingMs(sleepTimeoutMs, homeIdleMs);
  const bool tryHomeConnection = homeConnectionMs && !homeConnectionAttempted &&
                                 HomeBle::homeIdleAllowed(allowsHomeConnection, gpio.rawInputActive(), homeIdleMs);
  // Latch an expired Home window until local input or a screen change. A
  // millis() wrap on a reader with Never sleep must not restart Bluetooth.
  if (tryHomeConnection || (allowsHomeConnection && !homeConnectionMs)) homeConnectionAttempted = true;
  const bool useHomeBle = tryHomeConnection && HomeBle::homeConnectionEligible();
  static bool wifiClockAttempted = resumedHomeWifiClock;
  const bool needsWifiClock =
      !wifiClockAttempted && BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4 && halClock.needsTimeCheck() &&
      HomeBle::homeIdleAllowed(activityManager.allowsAppConnection(), gpio.rawInputActive(), homeIdleMs) &&
      HomeBle::batteryAllowed(powerManager.getBatteryPercentage(), false);
  if (useHomeBle || needsWifiClock) {
    Pocket::NearbySync::Window::close(Pocket::NearbySync::Window::CloseReason::RADIO_OWNER);
    bool released = false;
    {
      // Wait for an existing paint, without starting another cover/AA pass.
      // The render task also checks hasFrameBuffer() under this lock, so queued
      // notifications cannot paint after the framebuffer is released.
      RenderLock lock;
      released = renderer.releaseFrameBufferForRemote();
    }
    if (released) {
      // Home is resumable within this boot. Keep the panel controller awake:
      // restoreFrameBufferAfterRemote() reallocates RAM, it does not reset a
      // controller put into terminal deep sleep. Use the same resumable panel
      // lifecycle as KeyboardRemote; terminal sleep owns display.deepSleep().
      auto outcome = HomeBle::StandbyExit::DeepSleep;
      bool refreshMinute = false;
      const uint32_t remaining = HomeBle::homeConnectionRemainingMs(sleepTimeoutMs, millis() - lastActivityTime);
      if (useHomeBle && remaining && powerManager.beginBleStandby()) {
        uint32_t slice = remaining;
        if (activityManager.hasLiveHomeClock()) {
          const auto clock = halClock.companionTime(time(nullptr));
          if (clock.epoch >= HalClock::COMPANION_MIN_EPOCH) {
            const uint32_t untilMinute = HomeBle::homeClockRefreshDelayMs(static_cast<uint32_t>(clock.epoch));
            refreshMinute = untilMinute < remaining;
            if (refreshMinute) slice = untilMinute;
          }
        }
        outcome = HomeBle::runStandby(renderer, slice, HomeBle::Trigger::HOME_CONNECT);
      }
      if (useHomeBle && !powerManager.endBleStandby()) {
#ifdef ENABLE_DEV_REMOTE_FLASH
        DevButtonTrace::checkpoint(DevButtonTrace::HomePowerRestoreFailed);
#endif
        LOG_ERR("MAIN", "Cannot restore UI power mode after BLE; restarting");
        Storage.prepareForDeepSleep();
        ESP.restart();
        for (;;) delay(1000);
      }
      if (outcome == Pocket::NearbySync::Window::StandbyExit::SameWifi) {
#ifdef ENABLE_DEV_REMOTE_FLASH
        DevButtonTrace::checkpoint(DevButtonTrace::HomeWifiRestart);
#endif
        PocketDaily::Boot::armStandbyReturn(standbyTicket, PocketDaily::Boot::StandbyReturn::SameWifi);
        Storage.prepareForDeepSleep();
        ESP.restart();
        for (;;) delay(1000);
      }
      if (needsWifiClock && halClock.needsTimeCheck() && outcome != HomeBle::StandbyExit::Reader) {
        wifiClockAttempted = true;
        const uint32_t budget = HomeBle::homeConnectionRemainingMs(sleepTimeoutMs, millis() - lastActivityTime);
        if (budget && tryHomeWifiClock(std::min<uint32_t>(budget, 20000))) {
#ifdef ENABLE_DEV_REMOTE_FLASH
          PocketDaily::WakeClockTrace::afterAutoWifi();
#endif
          // As on leaving Sync, start the display and Home BLE with a clean heap.
          // The panel holds Home through the silent return; no popup or launcher.
          armSilentReboot(SILENT_REBOOT_TARGET_AFTER_HOME_WIFI);
          silentRebootPayload |= (millis() - lastActivityTime) << 1;
          Storage.prepareForDeepSleep();
          ESP.restart();
          for (;;) delay(1000);
        }
      }
      bool restored = false;
      {
        RenderLock lock;
        restored = renderer.restoreFrameBufferAfterRemote();
      }
      if (!restored) {
#ifdef ENABLE_DEV_REMOTE_FLASH
        DevButtonTrace::checkpoint(DevButtonTrace::HomeFrameRestoreFailed);
#endif
        LOG_ERR("MAIN", "Cannot restore Home framebuffer after BLE; restarting");
        Storage.prepareForDeepSleep();
        ESP.restart();
        for (;;) delay(1000);
      }
      if (outcome == HomeBle::StandbyExit::Reader) {
        lastActivityTime = millis();
        homeConnectionAttempted = false;
        // Select acts on RELEASE. Do not block input polling with a redundant
        // Home repaint before that release can reach the activity. The e-paper
        // still shows Home; normal navigation will paint the selected screen.
        homeRepaintAfterRelease = true;
      } else if ((refreshMinute && outcome == HomeBle::StandbyExit::HomeTimeout) ||
                 outcome == HomeBle::StandbyExit::ClockWindowEnded) {
        activityManager.requestUpdateAndWait();
        homeConnectionAttempted = false;
      } else {
        activityManager.requestUpdate();
      }
      // gpio's press frame is still intact: handleButtons below and the next
      // normal input poll retain short/long/release behavior.
    }
  }
#endif

  const unsigned long activityStartTime = millis();
  activityManager.loop();
#ifdef ENABLE_BLE_STANDBY
  if (homeRepaintAfterRelease && gpio.wasAnyReleased()) {
    homeRepaintAfterRelease = false;
    activityManager.requestUpdate();  // AFTER the release/navigation was dispatched
  }
#endif
  PocketDaily::TrialReader::loop();
  // Existing screens only, under an explicitly provisioned image-bound lease.
  if (PocketDaily::TrialLease::active() &&
      PocketDaily::TrialLease::capturesUi(PocketDaily::TrialLease::requestedSurface()) && millis() > 5000) {
    activityManager.requestUpdateAndWait();
    bool captured = false;
    {
      RenderLock lock;
      captured = PocketDaily::TrialSnapshot::save(PocketDaily::TrialLease::runningTrial()->run, display);
    }
    const auto heap = HalMemory::getInternalHeap();
    if (!captured || !PocketDaily::TrialLease::recordSurfaceMemory(heap.freeBytes, heap.largestBlockBytes))
      LOG_ERR("TRIAL", "UI frame or memory checkpoint failed");
    PocketDaily::TrialLease::returnNow();
  }
#ifdef ENABLE_DEV_REMOTE_FLASH
  PocketDaily::DevCapture::readerLoop();
#endif
  [[maybe_unused]] const unsigned long activityDuration = millis() - activityStartTime;
  // Pocket Reading Sync exchange windows: opened on the shell, served and
  // closed from this loop (docs/reading-sync-ble-v1.md).
  Pocket::NearbySync::Window::loop(activityManager.allowsExchangeWindow() && WiFi.getMode() == WIFI_MODE_NULL,
                                   activityManager.renderCount(), renderer);

  if (Pocket::KeyboardRemote::takeActivity()) lastActivityTime = millis();

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else if (Pocket::KeyboardRemote::active()) {
    powerManager.setPowerSaving(Pocket::KeyboardRemote::idle());
    delay(10);
  } else if (Pocket::NearbySync::Window::active()) {
    // The BLE controller needs the normal CPU clock; keep the short delay so
    // notifications are paced one per pass without spinning.
    powerManager.setPowerSaving(false);
    delay(10);
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS) {
      // If we've been inactive for a while, increase the delay to save power
      powerManager.setPowerSaving(true);  // Lower CPU frequency after extended inactivity
      // Sleep in short slices and wake the poll as soon as a button contact closes.
      // InputManager commits a press only when two consecutive polls agree, so a
      // press shorter than one 50 ms sleep could land in a single sample and be lost.
      const unsigned long idleStart = millis();
      while (millis() - idleStart < 50) {
        delay(10);
        if (gpio.rawInputActive()) break;
      }
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
