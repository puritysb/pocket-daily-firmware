#include "pocket_daily/web/PocketStatus.h"

#include <ArduinoJson.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <Memory.h>
#include <VectorFontSupport.h>
#include <WiFi.h>

#include "pocket_daily/BuildFailureLog.h"
#include "pocket_daily/FirmwareIdentity.h"
#include "pocket_daily/ReaderPerf.h"
#include "pocket_daily/boot/LabSession.h"
#include "pocket_daily/boot/TrialLease.h"
#include "pocket_daily/nearby_sync/ExchangeWindow.h"
#include "pocket_daily/nearby_sync/WifiSetup.h"
#include "pocket_daily/web/UploadStreamServer.h"

namespace PocketDaily::Web {
namespace {
// Measured X3 private AP: ~6-7 KB free heap. Serving a 53 KB diagnostic file
// there tripped the task watchdog inside lwIP (crash breadcrumb
// nearby:screen-preview, a route since removed). Below this free-heap floor the
// reader reports diagnostics as unavailable and answers 503 so the companion
// never queues dozens of requests at a starved reader; transfers remain.
constexpr uint32_t DIAGNOSTIC_MIN_FREE_HEAP = 10U * 1024U;

__attribute__((noinline)) void appendTrialStatus(JsonDocument& doc) {
  if (const auto* lease = PocketDaily::TrialLease::runningTrial()) {
    JsonObject trial = doc["trialLease"].to<JsonObject>();
    trial["version"] = 4;
    trial["surface"] = PocketDaily::TrialLease::surfaceName(lease->surface);
    trial["run"] = lease->run;
    trial["slot"] = lease->trialAddress;
    trial["seconds"] = lease->seconds;
    char hex[65];
    for (size_t i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", lease->trialSHA256[i]);
    trial["imageSHA256"] = hex;
  }
}
}  // namespace

bool diagnosticsAffordable() { return ESP.getFreeHeap() >= DIAGNOSTIC_MIN_FREE_HEAP; }

String buildStatusJson(const StatusInputs& in) {
  // Get correct IP based on AP vs STA mode
  const String ipAddr = in.apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();

  JsonDocument doc;
  char deviceId[9];
  snprintf(deviceId, sizeof(deviceId), "%08lX", static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFFUL));
  doc["deviceID"] = deviceId;
#ifdef POCKET_READER_LAB
  doc["readerLab"] = 1;
  doc["labReading"] = PocketDaily::LabSession::result();
#endif
  doc["sessionEnd"] = isSyncProfile(in.profile);
  doc["wifiSetup"] = isSyncProfile(in.profile) ? 1 : 0;
  if (Pocket::NearbySync::WifiSetup::current().requestId[0]) {
    JsonObject setup = doc["wifiSetupResult"].to<JsonObject>();
    setup["requestID"] = Pocket::NearbySync::WifiSetup::current().requestId;
    setup["state"] = Pocket::NearbySync::WifiSetup::resultName();
  }
  doc["publicationReceipt"] = 1;
  doc["contentPresentation"] = in.contentPresentation;
  // Home / Daily Brief in Sync (docs/pocket-screen-present-v1.md); older
  // firmware omits the key and the companion must not call the routes.
  doc["articleLibrary"] = 1;
  doc["transferControl"] = 1;
  if (isSyncProfile(in.profile) && in.stream) {
    const auto& feedback = in.stream->feedback();
    JsonObject transfer = doc["transferState"].to<JsonObject>();
    transfer["version"] = 1;
    transfer["phase"] = feedback.phaseName();
    transfer["kind"] = feedback.kind == TransferKind::Firmware ? "firmware" : "content";
    transfer["percent"] = feedback.percent();
  }
  if (in.screenPresentation) doc["screenPresentation"] = 1;
  if (in.layoutInputs && isSyncProfile(in.profile)) {
    doc["layoutInputs"] = 2;
    doc["syncCoverMasks"] = 1;
    doc["homeCoverFits"] = 1;
    doc["homeInterfaces"] = gpio.hasTouchPanel() ? 10 : 7;
    doc["homeNavigation"] = 1;
    doc["agenda"] = 1;
    doc["readingShelf"] = 1;
    doc["fullScreenSleepCover"] = 3;
  }
  // Pocket Daily profile endpoints (docs/pocket-profile-v1.md) exist on Sync.
  if (isSyncProfile(in.profile)) {
    doc["pocketProfile"] = 1;
    if (HalClock::supportsCompanionTime()) doc["deskClockSync"] = 1;
  }
  // POST /api/pocket/v1/glance (docs/pocket-glance-v1.md) sits beside it.
  if (isSyncProfile(in.profile)) doc["pocketGlance"] = 1;
  // GET /api/pocket/v1/content/file: read-only published revision files.
  doc["contentRead"] = 1;
  doc["version"] = CROSSPOINT_VERSION;
  appendTrialStatus(doc);
  doc["firmwareLineage"] = PocketDaily::FirmwareIdentity::LINEAGE;
  doc["crossPointBase"] = PocketDaily::FirmwareIdentity::CROSSPOINT_BASE;
  // CrossPoint 2.0 base fields (docs/SEAM.md mirror obligation 1). The long
  // pluginCapabilities list is left out: it describes the on-device catalog,
  // which no LAN client of this server needs, and would add ~330 B to every
  // heartbeat response on a private AP with a few KB of free heap.
  if (in.firmwareFamily) doc["firmwareFamily"] = in.firmwareFamily;
  doc["pluginApi"] = in.pluginApi;
  doc["ip"] = ipAddr;
  doc["mode"] = in.apMode ? "AP" : "STA";
  doc["rssi"] = in.apMode ? 0 : WiFi.RSSI();
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["totalHeap"] = ESP.getHeapSize();
  doc["largestFreeBlock"] = ESP.getMaxAllocHeap();
  doc["minimumFreeHeap"] = ESP.getMinFreeHeap();
  // 3: list/delete/storage plus book and image piece download (docs/reader-files.md).
  if (isSyncProfile(in.profile)) doc["readerFiles"] = 4;
  // GET/POST /api/pocket/v1/reading (docs/reading-progress-v1.md), Sync profiles only.
  if (isSyncProfile(in.profile)) doc["readingProgress"] = 1;
#ifdef POCKET_READER_TOOLS
  // GET /api/pocket/v1/clippings and POST /api/pocket/v1/clippings/delete, private AP only.
  if (in.profile == Profile::POCKET_SYNC) doc["clippings"] = 1;
  if (in.profile == Profile::POCKET_SYNC) {
    doc["stickyAi"] = 1;
    doc["readingTools"] = 1;
  }
#endif
  // GET /api/fonts, POST /api/fonts/delete and font-only /api/settings
  // (docs/reader-fonts-v1.md), Same Wi-Fi companion only.
  if (in.profile == Profile::COMPANION) {
    doc["readerFonts"] = 1;
    doc["scriptFonts"] = 1;
#if CROSSPOINT_VECTOR_FONTS
    static_assert(FREEINK_FONT_ENABLE_CFF == 1, "vectorFonts requires the FreeType CFF driver for OpenType files");
    doc["vectorFonts"] = 1;  // reads .ttf/.otf families from the card
#endif
  }
#if FREEINK_DEVICE_EEGO_A4
  // How the last panel refresh ended. `busy` false means this unit's BUSY line
  // never asserted and the driver waited out the full waveform time instead.
  uint8_t vcom = 0;
  uint16_t refreshMs = 0;
  bool busySeen = false, powered = false;
  if (display.a4RefreshInfo(vcom, refreshMs, busySeen, powered)) {
    auto panel = doc["panel"].to<JsonObject>();
    panel["vcom"] = vcom;
    panel["refreshMs"] = refreshMs;
    panel["busy"] = busySeen;
    panel["powered"] = powered;
  }
#endif
  // docs/reader-capabilities-v1.md: facts about this unit, not settings.
  if (isSyncProfile(in.profile)) {
    uint16_t battery = 0;
    // A gauge that does not answer omits the key instead of reporting 0%.
    if (powerManager.readBatteryPercentage(battery)) doc["batteryPercent"] = battery > 100 ? 100 : battery;
    doc["externalPower"] = gpio.isUsbConnected() ? 1 : 0;
#ifdef BOARD_HAS_PSRAM
    // The A4 Frontlight and A4 Lite share one image and device name; only the
    // probe at boot tells them apart. 0 none, 1 brightness, 2 brightness and warmth.
    doc["frontlight"] = !Frontlight.present() ? 0 : Frontlight.hasColorTemperature() ? 2 : 1;
#endif
  }
  doc["uptime"] = millis() / 1000;
  doc["device"] = gpio.deviceModel();
  // Diagnoses a silent reboot during private-AP startup: the last runtime
  // checkpoint from the boot that just ended, readable over the LAN even when
  // no crash report was written (clean returnToLaunchOrigin).
  doc["lastBootBreadcrumb"] = HalSystem::getPreviousBootBreadcrumb();
  doc["lastResetReason"] = HalSystem::getResetReasonName();
#ifdef ENABLE_DEV_REMOTE_FLASH
  const auto paint = Pocket::NearbySync::Window::homePaintStatistics();
  if (Pocket::NearbySync::Stats::valid(paint)) {
    auto timing = doc["homePaint"].to<JsonObject>();
    timing["sequence"] = paint.sequence;
    timing["composeMs"] = paint.composeMs;
    timing["refreshMs"] = paint.refreshMs;
    timing["coverMs"] = paint.coverMs;
    timing["minFreeHeap"] = paint.minFreeHeap;
    timing["fontResolveMs"] = paint.resolveMs;
    timing["headerMs"] = paint.headerMs;
    timing["snapshotMs"] = paint.snapshotMs;
    timing["cpuMhz"] = paint.cpuMhz;
  }
  const auto back = Pocket::NearbySync::Window::homeReturnStatistics();
  if (Pocket::NearbySync::Stats::valid(back)) {
    auto timing = doc["homeReturn"].to<JsonObject>();
    timing["sequence"] = back.sequence;
    timing["stage"] = static_cast<uint32_t>(back.stage);
    timing["navigationRequestedMs"] = back.requestedMs;
    timing["readerExitedMs"] = back.exitedMs;
    timing["homeEnteredMs"] = back.enteredMs;
    timing["homePaintedMs"] = back.paintedMs;
  }
#endif
  // Reading-sync exchange windows since power-on (docs/reading-sync-ble-v1.md, "Memory").
  if (const auto* sync = Pocket::NearbySync::Window::statistics()) {
    using namespace Pocket::NearbySync::Window;
    JsonObject w = doc["readSync"].to<JsonObject>();
    w["opened"] = sync->opened;
    w["skipped"] = sync->skipped;
    w["refused"] = sync->refused;
    w["connections"] = sync->connections;
    w["lists"] = sync->lists;
    w["offers"] = sync->offers;
    w["lastTrigger"] = triggerName(static_cast<Trigger>(sync->lastTrigger));
    w["lastGate"] = gateName(static_cast<Gate>(sync->lastGate));
    w["lastClose"] = closeReasonName(static_cast<CloseReason>(sync->lastClose));
    w["startFree"] = sync->startFree;
    w["startBlock"] = sync->startBlock;
    w["openFree"] = sync->openFree;
    w["openBlock"] = sync->openBlock;
    w["minFree"] = sync->minFree;
    w["minBlock"] = sync->minBlock;
    w["closedFree"] = sync->closedFree;
    w["closedBlock"] = sync->closedBlock;
  }
  if (in.stream && in.stream->listening()) {
    doc["uploadStreamPort"] = in.stream->port();
    // The stream keeps an interrupted staging file and accepts `Resume: 1`.
    doc["uploadStreamResume"] = true;
    doc["uploadStreamWindow"] = PocketDaily::UploadStream::FLOW_WINDOW_BYTES;
    if constexpr (PocketDaily::UploadStream::MAX_WINDOW_BYTES > PocketDaily::UploadStream::FLOW_WINDOW_BYTES) {
      doc["uploadStreamMaxWindow"] = PocketDaily::UploadStream::MAX_WINDOW_BYTES;
    }
  }
  // A sync heartbeat is not permission to start SD diagnostics or frame
  // downloads. Explicit diagnostic endpoints remain available outside this
  // automatic advertisement; content redraw uses its own verified receipt.
  const bool affordable = !isSyncProfile(in.profile) && diagnosticsAffordable();
  doc["diagnosticsAffordable"] = affordable;
  if (affordable && Storage.exists("/crash_report.txt")) {
    HalFile report = Storage.open("/crash_report.txt");
    doc["crashReportAvailable"] = static_cast<bool>(report);
    doc["crashReportBytes"] = report ? report.size() : 0;
    if (report) report.close();
  } else {
    doc["crashReportAvailable"] = false;
    doc["crashReportBytes"] = 0;
  }
  // The last EPUB chapter the reader failed to build (docs/build-failure-log.md):
  // one 96-byte SD read, under the same SD-diagnostics gate as the crash report.
  // Absent when nothing was recorded or diagnostics are not affordable.
  PocketDaily::BuildFailureLog::Entry buildFailure;
  if (affordable && PocketDaily::BuildFailureLog::load(buildFailure)) {
    namespace BuildLog = PocketDaily::BuildFailureLog;
    JsonObject failure = doc["lastBuildError"].to<JsonObject>();
    failure["book"] = buildFailure.book;
    failure["spine"] = buildFailure.spine;
    failure["step"] = BuildLog::stepName(buildFailure.step);
    const char* detail = BuildLog::detailName(buildFailure.step, buildFailure.detail);
    failure["detail"] = detail ? detail : nullptr;
    failure["count"] = buildFailure.count;
    failure["freeHeap"] = buildFailure.freeHeap;
    failure["largestBlock"] = buildFailure.largestBlock;
    failure["uptime"] = buildFailure.uptimeSec;
    failure["version"] = buildFailure.version;
  }
  // Reader page-turn timings (docs/reader-perf.md): one ~0.85 KB SD read under the
  // same gate. Stage values are milliseconds in `fields` order; `recent` is newest first.
  if (affordable) {
    namespace Perf = PocketDaily::ReaderPerf;
    // Heap, not stack: a snapshot is ~0.9 KB (handler stack budget).
    auto perf = makeUniqueNoThrow<Perf::Snapshot>();
    if (perf && Perf::load(*perf) && perf->totals.turns > 0) {
      JsonObject rp = doc["readerPerf"].to<JsonObject>();
      rp["format"] = Perf::FORMAT_VERSION;
      rp["version"] = perf->version;
      rp["turns"] = perf->totals.turns;
      rp["fields"] = Perf::fieldNames();
      char line[160];
      if (Perf::formatTotals(perf->totals, false, line, sizeof(line))) rp["avg"] = line;
      if (Perf::formatTotals(perf->totals, true, line, sizeof(line))) rp["max"] = line;
      rp["minFreeHeap"] = perf->totals.minFreeHeap;
      rp["minLargestBlock"] = perf->totals.minLargestBlock;
      JsonArray recent = rp["recent"].to<JsonArray>();
      for (size_t i = 0; const Perf::TurnRecord* record = perf->recent(i); ++i) {
        if (Perf::formatRecord(*record, line, sizeof(line))) recent.add(line);
      }
    }
  }
  // Live Studio v1 capability advertisement. Absent on older firmware; the
  // companion treats a missing object as a legacy poll-only reader.
  {
    JsonObject live = doc["liveStudio"].to<JsonObject>();
    live["mode"] = (in.live.push && !in.live.suspended) ? "push" : "poll";
    if (in.live.push && !in.live.suspended) live["wsPort"] = in.live.wsPort;
  }

  String json;
  serializeJson(doc, json);
  return json;
}

}  // namespace PocketDaily::Web
