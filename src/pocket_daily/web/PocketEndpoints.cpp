#include <DevButtonTrace.h>

#include "EmptyArticles.h"
#include "pocket_daily/PocketAgendaStore.h"
#include "pocket_daily/PocketReadingShelf.h"
#include "pocket_daily/dev/WakeClockTrace.h"
#ifdef ENABLE_RTC_PROBE_ARENA
#include <esp_heap_caps.h>

#include "pocket_daily/boot/RTCProbePolicy.h"
extern uint8_t _rtc_probe_start[], _rtc_probe_end[], _rtc_force_slow_end[];
#endif
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <WebServer.h>
#include <esp_ota_ops.h>
#include <sys/time.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DevNetworkFault.h"
#include "RecentBooksStore.h"
#include "articles/ArticleStorage.h"
#include "components/UITheme.h"
#include "network/FirmwareFlasher.h"
#include "network/OtaBootSwitch.h"
#include "pocket_daily/ContentActiveStore.h"
#include "pocket_daily/ContentPathPolicy.h"
#include "pocket_daily/ContentRevisionStore.h"
#include "pocket_daily/ContentSealStore.h"
#include "pocket_daily/PocketGlanceStore.h"
#include "pocket_daily/PocketProfileStore.h"
#include "pocket_daily/PublicationReceipt.h"
#include "pocket_daily/ReadingExchange.h"
#include "pocket_daily/ReadingLog.h"
#include "pocket_daily/ReadingProgress.h"
#include "pocket_daily/StagedFirmwareStore.h"
#include "pocket_daily/ai/AiStore.h"
#include "pocket_daily/boot/DevBootReturn.h"
#include "pocket_daily/boot/ProductBoot.h"
#include "pocket_daily/boot/TrialLease.h"
#include "pocket_daily/boot/TrialReader.h"
#include "pocket_daily/clippings/ClippingFile.h"
#include "pocket_daily/home/FittedCover.h"
#include "pocket_daily/home/HomeCover.h"
#include "pocket_daily/home/SyncCoverCache.h"
#include "pocket_daily/live_studio/DevTrace.h"
#include "pocket_daily/live_studio/HeapMap.h"
#include "pocket_daily/live_studio/NetHealth.h"
#include "pocket_daily/live_studio/StackReport.h"
#include "pocket_daily/nearby_sync/WifiSetup.h"
#include "pocket_daily/preview/LayoutInputs.h"
#include "pocket_daily/staged_firmware.h"
#include "pocket_daily/web/DisplayState.h"
#include "pocket_daily/web/ExactRouteDispatch.h"
#include "pocket_daily/web/GenerationArgument.h"
#include "pocket_daily/web/LegacyFontSize.h"
#include "pocket_daily/web/PocketEndpoints.h"
#include "pocket_daily/web/PocketStatus.h"
#include "pocket_daily/web/PreferencesUpdate.h"
#include "pocket_daily/web/ReaderFileMove.h"
#include "pocket_daily/web/ReaderFilesPolicy.h"
#include "pocket_daily/web/TcpCensus.h"
#include "util/BookCacheUtils.h"
#include "util/BookmarkUtil.h"
#ifdef ENABLE_DEV_REMOTE_FLASH
#include <HalDisplay.h>
#include <nvs.h>

#include "activities/RenderLock.h"
#include "pocket_daily/dev/FreshStart.h"
#include "pocket_daily/dev/ScreenCapture.h"
#include "pocket_daily/nearby_sync/DevSleepCycle.h"
#include "pocket_daily/nearby_sync/ExchangeWindowPolicy.h"
#include "pocket_daily/product_identity.h"
#endif

namespace PocketDaily::Web {
namespace {

// Keep diagnostic responses below the Pocket private AP's scarce contiguous
// heap and return to the global loop between every piece. The previous 512 B
// write loop could block inside lwIP long enough to trip the task watchdog.
// Each diagnostic request reads one chunk into the shared static staging
// buffer and answers with one bounded socket write.
constexpr size_t CRASH_REPORT_CHUNK_BYTES = 1024;
// A diagnostic chunk send blocks the loop task. Unlike an SD write it can
// hang forever if the peer vanishes, so the loop watchdog must stay armed;
// bounding the socket below the 5 s task-WDT window guarantees the send
// returns (completed or aborted) before the watchdog could fire.
constexpr unsigned long DIAGNOSTIC_SEND_TIMEOUT_MS = 3000;

void note(const RouteDeps& d) {
  if (d.host.noteClientActivity) d.host.noteClientActivity(d.host.self);
}

void repaint(const RouteDeps& d) {
  if (d.host.requestRepaint) d.host.requestRepaint(d.host.self);
}

String norm(const RouteDeps& d, const String& path) {
  return d.host.normalizeWebPath ? d.host.normalizeWebPath(d.host.self, path) : path;
}

bool protectedName(const RouteDeps& d, const String& name) {
  return d.host.isProtectedItemName && d.host.isProtectedItemName(d.host.self, name);
}

bool renameStorageFile(const String& from, const String& to) {
  HalFile file = Storage.open(from.c_str());
  if (!file || file.isDirectory()) {
    if (file) file.close();
    return false;
  }
  const bool renamed = file.rename(to.c_str());
  file.close();
  return renamed;
}

void handleSessionEnd(WebServer& server, const RouteDeps& d) {
  if ((d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) || (d.stream && d.stream->receiving())) {
    server.send(409, "application/json", "{\"error\":\"transfer active\"}");
    return;
  }
  server.send(200, "application/json", "{\"ended\":true}");
  d.host.endDirectSession(d.host.self);
}

void sendPreparation(WebServer& server, const char* deviceId, const char* revision,
                     const Content::PreparedRevision& prepared) {
  char body[192];
  const int count = snprintf(
      body, sizeof(body), "{\"schema\":1,\"deviceID\":\"%s\",\"revision\":\"%s\",\"fileCount\":%u,\"verifiedMask\":%u}",
      deviceId, revision, prepared.manifest.fileCount, prepared.verifiedMask);
  if (count < 0 || static_cast<size_t>(count) >= sizeof(body)) {
    server.send(500, "text/plain", "Preparation response overflow");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

// `claimedId` is the reader identity the request names (query or body).
bool admitOperationFor(WebServer& server, const RouteDeps& d, char (&deviceId)[9], const char* claimedId) {
  if ((d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) || (d.stream && d.stream->receiving())) {
    server.send(409, "text/plain", "Another file transfer is active");
    return false;
  }
  snprintf(deviceId, sizeof(deviceId), "%08lX", static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFFUL));
  if (!claimedId || strcmp(claimedId, deviceId) != 0) {
    server.send(409, "text/plain", "Reader identity mismatch");
    return false;
  }
  // Cold-path validation only; leave headroom for two HAL handles and HTTP.
  // This is an admission guard, not a measured minimum for all hardware.
  if (ESP.getFreeHeap() < 8192 || ESP.getMaxAllocHeap() < 2048) {
    server.send(503, "text/plain", "Reader memory is too low for content verification");
    return false;
  }
  return true;
}

bool admitContentOperation(WebServer& server, const RouteDeps& d, char (&deviceId)[9]) {
  const String claimed = server.arg("deviceID");
  return admitOperationFor(server, d, deviceId, claimed.c_str());
}

#ifdef POCKET_READER_TOOLS
void handleGetClippings(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  server.sendHeader("Cache-Control", "no-store");
  if (!Storage.exists(ClippingFile::kFilePath)) {
    server.send(200, "application/x-ndjson; charset=utf-8", "");
    return;
  }
  HalFile file;
  if (!Storage.openFileForRead("CLIP", ClippingFile::kFilePath, file)) {
    server.send(503, "text/plain", "Could not read clippings");
    return;
  }
  const size_t total = file.size();
  server.setContentLength(total);
  server.send(200, "application/x-ndjson; charset=utf-8", "");
  char chunk[256];
  while (true) {
    const int n = file.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    server.sendContent(chunk, static_cast<size_t>(n));
    HalSystem::feedWatchdogIfRegistered();
  }
}

void handleDeleteClipping(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String id = server.arg("id");
  if (id.isEmpty() || id.length() > 32) {
    server.send(400, "text/plain", "Invalid clipping id");
    return;
  }
  const bool removed = ClippingFile::removeById(id.c_str());
  server.sendHeader("Cache-Control", "no-store");
  server.send(removed ? 200 : 404, "application/json", removed ? "{\"deleted\":true}" : "{\"deleted\":false}");
}

void handleReadingLog(WebServer& server, const RouteDeps& d) {
  char id[9];
  if (!admitContentOperation(server, d, id)) return;
  server.sendHeader("Cache-Control", "no-store");
  if (!Storage.exists(ReadingLog::path)) {
    server.send(204);
    return;
  }
  auto file = Storage.open(ReadingLog::path);
  if (!file || file.size() > ReadingLog::maxSize) {
    server.send(503);
    return;
  }
  server.setContentLength(file.size());
  server.send(200, "text/tab-separated-values", "");
  char chunk[160];
  while (true) {
    const int n = file.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    server.sendContent(chunk, static_cast<size_t>(n));
    HalSystem::feedWatchdogIfRegistered();
  }
}

void handleDictionary(WebServer& server, const RouteDeps& d) {
  char id[9];
  if (!admitContentOperation(server, d, id)) return;
  const String name = server.arg("name");
  if (name.length() < 4 || name.length() >= sizeof(SETTINGS.dictionaryName) || !name.startsWith("PD-") ||
      strspn(name.c_str(), "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") != name.length()) {
    server.send(400);
    return;
  }
  char path[80];
  snprintf(path, sizeof(path), "/dictionaries/%s", name.c_str());
  if (server.arg("action") == "prepare") {
    if ((!Storage.exists("/dictionaries") && !Storage.mkdir("/dictionaries")) || Storage.exists(path) ||
        !Storage.mkdir(path)) {
      server.send(409);
      return;
    }
  } else if (server.arg("action") == "select") {
    for (const auto ext : {"dict", "idx", "ifo"}) {
      snprintf(path, sizeof(path), "/dictionaries/%s/book.%s", name.c_str(), ext);
      auto f = Storage.open(path);
      if (!f || f.isDirectory() || !f.size()) {
        server.send(409);
        return;
      }
    }
    char previous[sizeof(SETTINGS.dictionaryName)];
    memcpy(previous, SETTINGS.dictionaryName, sizeof(previous));
    snprintf(SETTINGS.dictionaryName, sizeof(SETTINGS.dictionaryName), "%s", name.c_str());
    if (!SETTINGS.saveToFile()) {
      memcpy(SETTINGS.dictionaryName, previous, sizeof(previous));
      server.send(503);
      return;
    }
  } else {
    server.send(400);
    return;
  }
  server.send(200, "application/json", "{}");
}

void handleGetAiPending(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  server.sendHeader("Cache-Control", "no-store");
  Ai::AiRequest req;
  if (!AiStore::loadPending(req)) {
    server.send(204, "text/plain", "");
    return;
  }
  const std::string body = Ai::formatRequestJson(req);
  server.send(200, "application/json; charset=utf-8", body.c_str());
}

#if FREEINK_DEVICE_STICKY
void handleGetAiAudio(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  server.sendHeader("Cache-Control", "no-store");
  if (!AiStore::hasVoiceWav()) {
    server.send(404, "text/plain", "No pending voice recording");
    return;
  }
  HalFile file;
  if (!Storage.openFileForRead("AI", AiStore::kAudioPath, file)) {
    server.send(503, "text/plain", "Could not read voice recording");
    return;
  }
  server.setContentLength(file.size());
  server.send(200, "audio/wav", "");
  char chunk[256];
  while (true) {
    const int n = file.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    server.sendContent(chunk, static_cast<size_t>(n));
    HalSystem::feedWatchdogIfRegistered();
  }
}

#endif
void handlePostAiAnswer(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String body = server.arg("plain");
  if (body.isEmpty() || body.length() > 6144) {
    server.send(400, "text/plain", "Invalid AI answer payload");
    return;
  }
  Ai::AiAnswer ans;
  if (!Ai::parseAnswerJson({body.c_str(), body.length()}, ans)) {
    server.send(400, "text/plain", "Malformed AI answer JSON");
    return;
  }
  Ai::AiRequest pending;
  if (!AiStore::loadPending(pending) || pending.id != ans.id) {
    server.send(409, "text/plain", "Question changed");
    return;
  }
  if (!AiStore::saveAnswer(ans)) {
    server.send(503, "text/plain", "Could not persist AI answer");
    return;
  }
  repaint(d);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", "{\"saved\":true}");
}

#endif

bool contentRevisionArgument(WebServer& server, const String& revision) {
  if (revision.length() == 64 && Content::validRevision(revision.c_str())) return true;
  server.send(400, "text/plain", "Invalid content revision");
  return false;
}

void handlePrepareContent(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String revision = server.arg("revision");
  if (!contentRevisionArgument(server, revision)) return;
  Content::PreparedRevision prepared;
  Content::ActiveRevision active;
  const auto recovered =
      Content::recoverActiveRevision(Content::SUPPORTED_CAPABILITIES, active, HalSystem::feedWatchdogIfRegistered);
  const auto result = Content::prepareStagedRevision(
      revision.c_str(), recovered == Content::ActiveResult::Ok ? active.revision : nullptr,
      Content::SUPPORTED_CAPABILITIES, prepared, HalSystem::feedWatchdogIfRegistered);
  if (result == Content::RevisionResult::CopyFailed) {
    server.send(503, "text/plain", "Reader could not copy or verify staged content. Check the SD card and free space.");
    return;
  }
  if (result != Content::RevisionResult::Ok) {
    server.send(422, "text/plain", "Staged content manifest could not be verified");
    return;
  }
  sendPreparation(server, deviceId, revision.c_str(), prepared);
}

void sendContentState(WebServer& server, const char* deviceId, const Content::ActiveRevision& active) {
  char body[224];
  const int count = active.generation
                        ? snprintf(body, sizeof(body),
                                   "{\"schema\":1,\"deviceID\":\"%s\",\"capabilities\":7,\"active\":{\"revision\":\"%"
                                   "s\",\"generation\":%lu}}",
                                   deviceId, active.revision, static_cast<unsigned long>(active.generation))
                        : snprintf(body, sizeof(body),
                                   "{\"schema\":1,\"deviceID\":\"%s\",\"capabilities\":7,\"active\":null}", deviceId);
  if (count < 0 || static_cast<size_t>(count) >= sizeof(body)) {
    server.send(500, "text/plain", "Content response overflow");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

void handleContentState(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  Content::ActiveRevision active;
  const auto result =
      Content::recoverActiveRevision(Content::SUPPORTED_CAPABILITIES, active, HalSystem::feedWatchdogIfRegistered);
  if (result != Content::ActiveResult::Ok && result != Content::ActiveResult::NoActive) {
    server.send(503, "text/plain", "Active content could not be verified");
    return;
  }
  sendContentState(server, deviceId, active);
}

// Resolved render inputs for the companion preview (docs/pocket-profile-v1.md).
// Same identity/heap admission as content state; configuration reads only.
void handleDisplay(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  Content::PageDescription page;
  if (!d.presentation.describe || !d.presentation.describe(d.presentation.self, page)) {
    server.send(503, "text/plain", "Display state is unavailable");
    return;
  }
  DisplayInputs in;
  in.deviceId = deviceId;
  in.theme = themeName(SETTINGS.uiTheme);
  in.orientation = page.orientation;
  in.fontFamily = page.fontFamily;
  in.fontPointSize = page.fontPointSize;
  in.sidePadding = page.style.sidePadding;
  in.topPadding = page.style.topPadding;
  in.spacing = page.style.spacing;
  in.title = page.style.title;
  in.empty = page.style.empty;
  for (int i = 0; i < 4; ++i) in.labels[i] = page.labels[i];
  static constexpr size_t kCap = 1024;  // request-scoped; admission reserved heap
  auto json = makeUniqueNoThrow<char[]>(kCap);
  if (!json) {
    server.send(503, "text/plain", "Reader memory is too low for display state");
    return;
  }
  if (!writeDisplayJson(in, json.get(), kCap)) {
    server.send(500, "text/plain", "Display state could not be encoded");
    return;
  }
  server.send(200, "application/json", json.get());
}

// The current book's existing immutable cover only; never a client-supplied path.
void handleLayoutCover(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  if ((d.screen.busy && d.screen.busy(d.screen.self)) ||
      (d.presentation.busy && d.presentation.busy(d.presentation.self))) {
    server.send(409, "text/plain", "Reader is drawing");
    return;
  }
  uint32_t key = 0, offset = 0, size = 0;
  const String k = server.arg("key"), o = server.arg("offset"), n = server.arg("size");
  if (!parseGeneration({k.c_str(), k.length()}, key) || !key || !parseGeneration({o.c_str(), o.length()}, offset) ||
      !parseGeneration({n.c_str(), n.length()}, size) || !size || size > 131072) {
    server.send(400, "text/plain", "Invalid cover request");
    return;
  }
  char path[Home::RECENT_PATH_BYTES];
  bool found = false;
  if (server.hasArg("book")) {
    uint32_t index = 0;
    const String book = server.arg("book");
    if (!parseGeneration({book.c_str(), book.length()}, index) || index >= Home::RECENT_CAP) {
      server.send(400, "text/plain", "Invalid book index");
      return;
    }
    found = Home::recentBookCoverPath(index, path, sizeof(path));
  } else
    found = Home::openBookCoverPath(path, sizeof(path));
  if (!found || Home::coverPathKey(path) != key) {
    server.send(409, "text/plain", "Book cover changed");
    return;
  }
  HalFile file = Storage.open(path);
  if (!file || file.size() != size) {
    server.send(409, "text/plain", "Book cover changed");
    return;
  }
  size_t count = 0;
  uint8_t* bytes = firmware_flash::sharedStagingBuffer();
  if (server.hasArg("home") || server.hasArg("fitWidth") || server.hasArg("fitHeight")) {
    file.close();
    const String mode = server.arg("home"), w = server.arg("fitWidth"), h = server.arg("fitHeight");
    uint32_t width = 0, height = 0;
    if (server.hasArg("mask") || (mode != "info" && mode != "bmp") || (mode == "info" && offset) ||
        !parseGeneration({w.c_str(), w.length()}, width) || !parseGeneration({h.c_str(), h.length()}, height) ||
        !Home::FittedCover::validBox(width, height)) {
      server.send(400, "text/plain", "Invalid Home cover request");
      return;
    }
    count = Home::readFittedCover(path, sizeof(path), width, height, mode == "info", offset, bytes);
    if (!count) {
      server.send(409, "text/plain", "Home cover changed");
      return;
    }
  } else if (server.hasArg("mask")) {
    file.close();
    const String mask = server.arg("mask");
    constexpr unsigned slots = Home::SyncCover::slotCount;
    if (mask != "info" && (mask.length() != 1 || mask[0] < '0' || mask[0] >= '0' + int(slots))) {
      server.send(400, "text/plain", "Invalid mask slot");
      return;
    }
    const unsigned slot = mask == "info" ? slots : unsigned(mask[0] - '0');
    count = Home::SyncCover::readPiece(path, sizeof(path), slot, offset, bytes);
    if (!count) {
      server.send(409, "text/plain", "Book cover changed");
      return;
    }
  } else {
    if (offset >= size || !file.seek(offset)) {
      server.send(409, "text/plain", "Book cover changed");
      return;
    }
    count = std::min<size_t>(4096, size - offset);
    if (file.read(bytes, count) != static_cast<int>(count)) {
      server.send(500, "text/plain", "Cover read failed");
      return;
    }
  }
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(count);
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(bytes), count);
}

// One explicit, read-only capture; never paint, allocate a framebuffer or poll.
void handleLayoutInputs(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  if (!d.screen.layoutInputs || (d.screen.busy && d.screen.busy(d.screen.self)) ||
      (d.presentation.busy && d.presentation.busy(d.presentation.self))) {
    server.send(409, "text/plain", "Reader display is busy");
    return;
  }
  // Request scoped ~6 KB snapshot + existing <=5 KB frame/cards while capturing,
  // then <=8 KB encoded bytes. Leave room for HAL handles and HTTP. These are
  // admission gates, not measured claims of a universally safe heap minimum.
  if (ESP.getFreeHeap() < 24576 || ESP.getMaxAllocHeap() < 8192) {
    server.send(503, "text/plain", "Reader memory is too low for layout preview");
    return;
  }
  auto inputs = makeUniqueNoThrow<Preview::LayoutInputs>();
  if (!inputs) {
    LOG_ERR("PREVIEW", "OOM allocating layout inputs");
    server.send(503, "text/plain", "Reader memory is too low for layout preview");
    return;
  }
  if (!d.screen.layoutInputs(d.screen.self, *inputs) || strcmp(inputs->deviceId, deviceId) != 0) {
    server.send(503, "text/plain", "Reader layout inputs are unavailable");
    return;
  }
  // Keep the default response readable by older companions.
  if (server.arg("schema") == "3") inputs->schema = 3;
  if (server.arg("schema") == "4") inputs->schema = 4;
  // Readers before schema 6 ignore maxSchema and answer with schema 5.
  if (server.arg("schema") == "5") inputs->schema = server.arg("maxSchema") == "6" ? 6 : 5;
  const size_t count = Preview::encodeLayoutInputs(*inputs, nullptr, Preview::MAX_BYTES);
  if (!count) {
    server.send(503, "text/plain", "Reader layout inputs cannot be encoded");
    return;
  }
  // Exact bounded response size, not a permanent 8 KB reserve. Too large for
  // the HTTP task stack; freed immediately after the bounded socket write.
  auto bytes = makeUniqueNoThrow<uint8_t[]>(count);
  if (!bytes) {
    LOG_ERR("PREVIEW", "OOM allocating %u B layout response", static_cast<unsigned>(count));
    server.send(503, "text/plain", "Reader memory is too low for layout response");
    return;
  }
  if (Preview::encodeLayoutInputs(*inputs, bytes.get(), count) != count) {
    server.send(500, "text/plain", "Reader layout response failed validation");
    return;
  }
  inputs.reset();
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  feedLoopWDT();
  server.setContentLength(count);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(bytes.get()), count);
  feedLoopWDT();
}

// Pocket Daily profile (docs/pocket-profile-v1.md). Identity/heap gated like
// content operations; POST validates the whole document before persisting.
bool sendProfile(WebServer& server, const char* deviceId) {
  static constexpr size_t kCap = 1536;  // Widget capabilities plus all 80 sleep artwork IDs.
  auto json = makeUniqueNoThrow<char[]>(kCap);
  if (!json) {
    server.send(503, "text/plain", "Reader memory is too low for the profile");
    return false;
  }
  if (!DailyProfile::writeJson(DailyProfile::current(), DailyProfile::generation(), deviceId, json.get(), kCap)) {
    server.send(500, "text/plain", "Profile could not be encoded");
    return false;
  }
  server.send(200, "application/json", json.get());
  return true;
}

void handleGetProfile(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  sendProfile(server, deviceId);
}

void handlePostProfile(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String expected = server.arg("generation");
  uint32_t generation = 0;
  if (!parseGeneration({expected.c_str(), expected.length()}, generation)) {
    server.send(400, "text/plain", "Missing or invalid profile generation");
    return;
  }
  const String& body = server.arg("plain");
  DailyProfile::Profile profile;
  const char* error = nullptr;
  bool hasDailyMessage = false;
  bool hasHomeWidgets = false;
  if (!DailyProfile::parseJson(body.c_str(), body.length(), profile, error, &hasDailyMessage, &hasHomeWidgets)) {
    server.send(400, "text/plain", error ? error : "Invalid profile");
    return;
  }
  if (!hasDailyMessage) profile.dailyMessage = DailyProfile::current().dailyMessage;
  if (!hasHomeWidgets) {
    profile.homeWidgetCount = DailyProfile::current().homeWidgetCount;
    for (uint8_t i = 0; i < DailyProfile::HOME_WIDGET_CAP; ++i)
      profile.homeWidgets[i] = DailyProfile::current().homeWidgets[i];
  }
  switch (DailyProfile::save(profile, static_cast<uint32_t>(generation))) {
    case DailyProfile::SaveResult::Ok:
      sendProfile(server, deviceId);
      return;
    case DailyProfile::SaveResult::Conflict:
      server.send(409, "text/plain", "The reader's profile changed; reload it before saving");
      return;
    case DailyProfile::SaveResult::Invalid:
      server.send(400, "text/plain", "Invalid profile");
      return;
    case DailyProfile::SaveResult::StorageError:
      break;
  }
  server.send(500, "text/plain", "Profile could not be stored; the previous profile is still in use");
}

void handleDeskClockSync(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String& body = server.arg("plain");
  JsonDocument doc;
  if (body.length() > 96 || deserializeJson(doc, body) || !doc.is<JsonObject>() || doc.size() != 2 ||
      !doc["utcEpoch"].is<uint32_t>() || !doc["utcOffsetMinutes"].is<int16_t>()) {
    server.send(400, "text/plain", "Invalid clock time");
    return;
  }
  const uint32_t epoch = doc["utcEpoch"].as<uint32_t>();
  const int16_t offset = doc["utcOffsetMinutes"].as<int16_t>();
  if (epoch < HalClock::COMPANION_MIN_EPOCH || epoch >= HalClock::COMPANION_MAX_EPOCH ||
      offset < AppGlance::MIN_UTC_OFFSET_MINUTES || offset > AppGlance::MAX_UTC_OFFSET_MINUTES) {
    server.send(400, "text/plain", "Clock time or offset out of range");
    return;
  }
  if (!halClock.setCompanionTime(epoch, offset)) {
    server.send(503, "text/plain", "Reader clock could not be synchronized");
    return;
  }
  server.send(204, "text/plain", "");
}

// Date-indexed, bounded agenda; the stored record is atomically replaced.
void handleReadingShelf(WebServer& server, const RouteDeps& d, const bool write) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  // 1026-byte selection cannot fit a small task frame. One cold request allocation.
  auto selection = makeUniqueNoThrow<ReadingShelf::Selection>();
  if (!selection) {
    LOG_ERR("SHELF", "Selection allocation failed");
    server.send(503, "text/plain", "Reader memory is too low for shelf settings");
    return;
  }
  if (write) {
    const String& body = server.arg("plain");
    if (!body.length() || body.length() > 8192) {
      server.send(400, "text/plain", "Shelf settings exceed the size limit");
      return;
    }
    bool outOfMemory = false;
    if (!ReadingShelf::parseJson(body.c_str(), body.length(), *selection, outOfMemory)) {
      server.send(outOfMemory ? 503 : 400, "text/plain",
                  "Choose automatic with no paths or one to four distinct books");
      return;
    }
    for (uint8_t i = 0; i < selection->count; ++i) {
      const char* path = selection->paths[i];
      bool known = false;
      for (const auto& book : RECENT_BOOKS.getBooks())
        if (book.path == path) {
          known = true;
          break;
        }
      if (!known || !Storage.exists(path)) {
        server.send(409, "text/plain", "A selected recent book is unavailable; refresh the book list");
        return;
      }
    }
    const auto saved = ReadingShelf::save(*selection);
    if (saved != ReadingShelf::SaveResult::Ok) {
      server.send(saved == ReadingShelf::SaveResult::OutOfMemory ? 503 : 500, "text/plain",
                  "Shelf settings could not be saved");
      return;
    }
    server.send(204, "text/plain", "");
    return;
  }
  ReadingShelf::load(*selection);
  JsonDocument doc;
  doc["schema"] = 1;
  doc["automatic"] = selection->automatic;
  auto paths = doc["paths"].to<JsonArray>();
  for (uint8_t i = 0; i < selection->count; ++i) paths.add(selection->paths[i]);
  if (doc.overflowed()) {
    server.send(503, "text/plain", "Reader memory is too low for shelf settings");
    return;
  }
  String body;
  serializeJson(doc, body);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

void handleAgenda(WebServer& server, const RouteDeps& d, bool write) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  // 1.4 KB snapshot is request-scoped; too large for the network task stack.
  auto snapshot = makeUniqueNoThrow<Agenda::Snapshot>();
  if (!snapshot) {
    server.send(503, "text/plain", "Reader memory is too low for agenda");
    return;
  }
  if (write) {
    const String& body = server.arg("plain");
    const char* error = nullptr;
    bool oom = false;
    if (!Agenda::parseJson(body.c_str(), body.length(), *snapshot, error, oom)) {
      server.send(oom ? 503 : 400, "text/plain", error ? error : "Invalid agenda");
      return;
    }
    const auto saved = Agenda::save(*snapshot);
    if (saved != Agenda::SaveResult::Ok) {
      server.send(saved == Agenda::SaveResult::OutOfMemory ? 503 : 500, "text/plain",
                  "Agenda could not be stored; previous agenda retained");
      return;
    }
    server.send(204, "text/plain", "");
    return;
  }
  Agenda::load(*snapshot);
  // JSON serialization owns one bounded response buffer, never a framebuffer.
  auto response = makeUniqueNoThrow<char[]>(Agenda::MAX_BODY_BYTES + 1);
  size_t size = 0;
  if (!response || !Agenda::writeJson(*snapshot, response.get(), Agenda::MAX_BODY_BYTES + 1, size)) {
    server.send(503, "text/plain", "Agenda could not be read");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", response.get());
}

// App-provided weather and today's events (docs/pocket-glance-v1.md). Same
// identity and heap admission as the profile; the whole document is validated
// before anything is stored, and the previous glance survives any failure.
void handlePostGlance(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String& body = server.arg("plain");
  // ~800 B, request-scoped; parse and save allocate only after admission.
  auto snapshot = makeUniqueNoThrow<AppGlance::Snapshot>();
  if (!snapshot) {
    server.send(503, "text/plain", "Reader memory is too low for the glance");
    return;
  }
  const char* error = nullptr;
  bool outOfMemory = false;
  if (!AppGlance::parseJson(body.c_str(), body.length(), *snapshot, error, outOfMemory)) {
    server.send(outOfMemory ? 503 : 400, "text/plain", error ? error : "Invalid glance");
    return;
  }
  switch (AppGlance::save(*snapshot)) {
    case AppGlance::SaveResult::Ok:
      break;
    case AppGlance::SaveResult::Invalid:
      server.send(400, "text/plain", "Invalid glance");
      return;
    case AppGlance::SaveResult::OutOfMemory:
      server.send(503, "text/plain", "Reader memory is too low for the glance");
      return;
    case AppGlance::SaveResult::StorageError:
      server.send(500, "text/plain", "Glance could not be stored; the previous glance is still in use");
      return;
  }
  // The reader has no network clock of its own. An unset clock (cold boot)
  // takes the app's compose time, a lower bound that keeps the daily word and
  // saved-age labels honest; a set clock is never moved.
  if (time(nullptr) < static_cast<time_t>(AppGlance::MIN_EPOCH)) {
    const timeval now{static_cast<time_t>(snapshot->savedEpoch), 0};
    if (settimeofday(&now, nullptr) == 0) LOG_INF("GLANCE", "Clock set from the companion glance");
  }
  char response[96];
  snprintf(response, sizeof(response), "{\"schema\":1,\"deviceID\":\"%s\",\"savedEpoch\":%lu}", deviceId,
           static_cast<unsigned long>(snapshot->savedEpoch));
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", response);
}

void retireContent(const Content::RetiredRevision& retired, const RouteDeps& d) {
  if (!retired.revision[0] || !d.presentation.state) return;
  const auto displayed = d.presentation.state(d.presentation.self);
  const auto cleanup = Content::retireRevision(
      retired.revision, displayed.phase == Content::PresentationPhase::Idle ? "" : displayed.revision,
      Content::SUPPORTED_CAPABILITIES, HalSystem::feedWatchdogIfRegistered);
  if (cleanup != Content::RetirementResult::Ok && cleanup != Content::RetirementResult::Protected)
    LOG_ERR("CONTENT", "Retired content cleanup incomplete: %u", static_cast<unsigned>(cleanup));
}

void handleActivateContent(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  const String revision = server.arg("revision");
  if (!contentRevisionArgument(server, revision)) return;
  Content::RevisionInfo sealed;
  if (Content::sealRevision(revision.c_str(), Content::SUPPORTED_CAPABILITIES, sealed,
                            HalSystem::feedWatchdogIfRegistered) != Content::SealResult::Ok) {
    server.send(422, "text/plain", "Content could not be sealed");
    return;
  }
  Content::ActiveRevision active;
  Content::RetiredRevision retired;
  if (Content::activateRevision(revision.c_str(), Content::SUPPORTED_CAPABILITIES, active,
                                HalSystem::feedWatchdogIfRegistered, &retired) != Content::ActiveResult::Ok) {
    server.send(503, "text/plain", "Activation outcome requires a state check");
    return;
  }
  retireContent(retired, d);
  // Stored selection only. No reboot, flash or claim that the screen rendered it.
  sendContentState(server, deviceId, active);
}

// Receipt vocabulary shared by content and screen presentation.
const char* phaseName(const Content::PresentationPhase phase) {
  switch (phase) {
    case Content::PresentationPhase::Idle:
      return "idle";
    case Content::PresentationPhase::Queued:
      return "queued";
    case Content::PresentationPhase::Rendered:
      return "rendered";
    case Content::PresentationPhase::Failed:
      return "failed";
  }
  return "idle";
}

const char* failureName(const Content::PresentationFailure failure) {
  switch (failure) {
    case Content::PresentationFailure::None:
      return "none";
    case Content::PresentationFailure::Memory:
      return "memory";
    case Content::PresentationFailure::Preparation:
      return "preparation";
    case Content::PresentationFailure::Display:
      return "display";
  }
  return "none";
}

void sendPresentation(WebServer& server, const char* deviceId, const Content::PresentationReceipt& receipt) {
  const char* phase = phaseName(receipt.phase);
  const char* failure = failureName(receipt.failure);
  char body[224];
  const int written =
      snprintf(body, sizeof(body),
               "{\"schema\":1,\"deviceID\":\"%s\",\"revision\":\"%s\",\"generation\":%lu,\"phase\":\"%s\",\"failure\":"
               "\"%s\",\"heap\":%lu,\"block\":%lu}",
               deviceId, receipt.revision, static_cast<unsigned long>(receipt.generation), phase, failure,
               static_cast<unsigned long>(receipt.heap), static_cast<unsigned long>(receipt.block));
  if (written <= 0 || static_cast<size_t>(written) >= sizeof(body)) {
    server.send(500, "text/plain", "Presentation response overflow");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

void handlePresentation(WebServer& server, const RouteDeps& d, bool requestPaint) {
  char deviceId[9];
  snprintf(deviceId, sizeof(deviceId), "%08lX", static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFFUL));
  if (server.arg("deviceID") != deviceId) {
    server.send(409, "text/plain", "Reader identity mismatch");
    return;
  }
  const String revision = server.arg("revision");
  if (!contentRevisionArgument(server, revision)) return;
  if (requestPaint) {
    if (!admitContentOperation(server, d, deviceId)) return;
    Content::ActiveRevision active;
    const auto result =
        Content::recoverActiveRevision(Content::SUPPORTED_CAPABILITIES, active, HalSystem::feedWatchdogIfRegistered);
    if (result != Content::ActiveResult::Ok || strcmp(active.revision, revision.c_str()) != 0) {
      server.send(409, "text/plain", "Requested content is not the verified active revision");
      return;
    }
    // Queue metadata only. The unchanged cold rendering admission runs after
    // WebServer releases this request's client/RX buffer and temporary strings.
    if (!d.presentation.prepare(d.presentation.self, revision.c_str(), active.generation)) {
      server.send(503, "text/plain", "Content view could not be queued; stored activation is unchanged");
      return;
    }
  }
  // This is metadata only: never rehash SD or wait for a rendering lock on GET.
  const auto receipt = d.presentation.state(d.presentation.self);
  if (!receipt.generation || strcmp(receipt.revision, revision.c_str()) != 0) {
    server.send(409, "text/plain", "This content revision is not being presented");
    return;
  }
  sendPresentation(server, deviceId, receipt);
}

// Home / Daily Brief presentation (docs/pocket-screen-present-v1.md).
const char* surfaceName(const Screen::Surface surface) {
  switch (surface) {
    case Screen::Surface::Home:
      return "home";
    case Screen::Surface::Brief:
      return "brief";
    case Screen::Surface::None:
      break;
  }
  return "";
}

void sendScreenPresentation(WebServer& server, const char* deviceId, const Screen::Receipt& receipt) {
  char body[352];
  const int written = snprintf(
      body, sizeof(body),
      "{\"schema\":1,\"deviceID\":\"%s\",\"surface\":\"%s\",\"generation\":%lu,\"phase\":\"%s\",\"failure\":"
      "\"%s\",\"heap\":%lu,\"block\":%lu,\"coverWidth\":%u,\"coverHeight\":%u,\"coverSourceBytes\":%u,"
      "\"coverMaskBytes\":%u,\"coverCacheHit\":%s"
#ifdef POCKET_READER_LAB
      ",\"sampledMinute\":%d"
#endif
      "}",
      deviceId, surfaceName(receipt.surface), static_cast<unsigned long>(receipt.generation), phaseName(receipt.phase),
      failureName(receipt.failure), static_cast<unsigned long>(receipt.heap), static_cast<unsigned long>(receipt.block),
      unsigned(receipt.coverSize >> 16), unsigned(receipt.coverSize & 65535), unsigned(receipt.coverStats.sourceBytes),
      unsigned(receipt.coverStats.maskBytes), receipt.coverStats.hit ? "true" : "false"
#ifdef POCKET_READER_LAB
      ,
      static_cast<int>(receipt.sampledMinute)
#endif
  );
  if (written <= 0 || static_cast<size_t>(written) >= sizeof(body)) {
    server.send(500, "text/plain", "Presentation response overflow");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

void handleScreenPresentation(WebServer& server, const RouteDeps& d, bool requestPaint) {
  char deviceId[9];
  snprintf(deviceId, sizeof(deviceId), "%08lX", static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFFUL));
  if (server.arg("deviceID") != deviceId) {
    server.send(409, "text/plain", "Reader identity mismatch");
    return;
  }
  const String surfaceArg = server.arg("surface");
  Screen::Surface surface = Screen::Surface::None;
  if (surfaceArg == "home") {
    surface = Screen::Surface::Home;
  } else if (surfaceArg == "brief") {
    surface = Screen::Surface::Brief;
  } else {
    server.send(400, "text/plain", "Invalid screen surface");
    return;
  }
  const String generationArg = server.arg("generation");
  uint32_t generation = 0;
  if (!parseGeneration({generationArg.c_str(), generationArg.length()}, generation)) {
    server.send(400, "text/plain", "Missing or invalid profile generation");
    return;
  }
  if (requestPaint) {
    // Admission as for content: 409 while an upload owns the reader, 503 when
    // memory is below the request floor.
    if (!admitContentOperation(server, d, deviceId)) return;
    if (DailyProfile::generation() != generation) {
      server.send(409, "text/plain", "The reader's profile changed; reload it before presenting");
      return;
    }
    if (surface == Screen::Surface::Brief && DailyProfile::current().sleepMode == DailyProfile::SleepMode::Reader) {
      server.send(409, "text/plain", "Sleep mode is the reader's own screen; there is no Daily Brief to draw");
      return;
    }
    // Queue surface and generation only. Inputs, fonts and the cold rendering
    // admission run after WebServer releases this request's client buffers.
    if (!d.screen.enqueue(d.screen.self, surface, static_cast<uint32_t>(generation))) {
      server.send(503, "text/plain", "Screen could not be queued; another presentation is in progress");
      return;
    }
  }
  // Metadata only: never read SD or wait for the rendering lock on GET.
  const auto receipt = d.screen.state(d.screen.self);
  if (receipt.surface != surface || receipt.generation != generation) {
    server.send(409, "text/plain", "This screen is not being presented");
    return;
  }
  sendScreenPresentation(server, deviceId, receipt);
}

void handleCrashReport(WebServer& server) {
  HalSystem::setCrashBreadcrumb("nearby:crash-chunk");
  if (!diagnosticsAffordable()) {
    server.send(503, "text/plain", "Reader memory is too low for diagnostics right now");
    return;
  }
  HalFile report = Storage.open("/crash_report.txt");
  if (!report || report.isDirectory()) {
    if (report) report.close();
    server.send(404, "text/plain", "No crash report recorded");
    return;
  }

  if (!server.hasArg("offset")) {
    report.close();
    server.send(400, "text/plain", "Missing crash report offset");
    return;
  }

  const String offsetText = server.arg("offset");
  if (offsetText.isEmpty()) {
    report.close();
    server.send(400, "text/plain", "Invalid crash report offset");
    return;
  }
  for (size_t i = 0; i < offsetText.length(); i++) {
    if (offsetText[i] < '0' || offsetText[i] > '9') {
      report.close();
      server.send(400, "text/plain", "Invalid crash report offset");
      return;
    }
  }

  const size_t reportSize = report.size();
  const size_t offset = static_cast<size_t>(offsetText.toInt());
  if (offset >= reportSize || !report.seek(offset)) {
    report.close();
    server.send(416, "text/plain", "Crash report offset out of range");
    return;
  }

  uint8_t* body = firmware_flash::sharedStagingBuffer();
  const size_t remaining = reportSize - offset;
  const size_t requested = std::min(remaining, CRASH_REPORT_CHUNK_BYTES);
  const int count = report.read(body, requested);
  report.close();
  if (count <= 0) {
    server.send(500, "text/plain", "Could not read crash report chunk");
    return;
  }

  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  feedLoopWDT();
  server.setContentLength(static_cast<size_t>(count));
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", "");
  server.sendContent(reinterpret_cast<const char*>(body), static_cast<size_t>(count));
  feedLoopWDT();
  LOG_DBG("WEB", "Crash report chunk offset=%u bytes=%u total=%u", static_cast<unsigned>(offset),
          static_cast<unsigned>(count), static_cast<unsigned>(reportSize));
}

#ifdef ENABLE_DEV_REMOTE_FLASH
// One developer-owned SD image, never a second framebuffer. Only a completed
// Home/Brief presentation can be captured, under the same lock as the painter.
// Bounded download pieces reuse the existing firmware staging buffer.
constexpr const char* kScreenCapturePath = DevCapture::PATH;

// Keep the 88-byte card receipt out of the HTTP/chunk handler's stack frame.
__attribute__((noinline)) bool matchesCapture(WebServer& server, const RouteDeps& d, uint32_t generation) {
  if (server.arg("surface") == "card" && d.presentation.state) {
    const auto receipt = d.presentation.state(d.presentation.self);
    return receipt.phase == Content::PresentationPhase::Rendered && receipt.generation == generation &&
           server.arg("revision") == receipt.revision;
  }
  const auto receipt = d.screen.state(d.screen.self);
  return receipt.phase == Content::PresentationPhase::Rendered && receipt.generation == generation &&
         DailyProfile::generation() == generation && server.arg("surface") == surfaceName(receipt.surface);
}

void handleDevScreenCapture(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  uint32_t run = 0;
  const String runArg = server.arg("run");
  if (!parseGeneration({runArg.c_str(), runArg.length()}, run) || !run) {
    server.send(400, "text/plain", "Invalid capture run");
    return;
  }
  if (server.method() == HTTP_POST) {
    uint32_t generation = 0;
    const String generationArg = server.arg("generation");
    if (!parseGeneration({generationArg.c_str(), generationArg.length()}, generation) || !d.screen.state) {
      server.send(400, "text/plain", "Invalid capture generation");
      return;
    }
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      server.send(409, "text/plain", "Reader is drawing");
      return;
    }
    if (!matchesCapture(server, d, generation) || display.isInverted()) {
      lock.unlock();
      server.send(409, "text/plain", "No matching completed normal-polarity screen");
      return;
    }
    const bool saved = DevCapture::save(run);
    lock.unlock();
    if (!saved) {
      server.send(500, "text/plain", "Screen capture could not be saved");
      return;
    }
    server.send(204, "text/plain", "");
    return;
  }
  const String frameArg = server.arg("frame");
  const bool returned = frameArg == "returned-home" || frameArg == "returned-home-inputs";
  const bool home = returned || frameArg == "home" || frameArg == "home-inputs";
  const bool inputs =
      returned ? frameArg == "returned-home-inputs" : frameArg == "home-inputs" || frameArg == "sleep-inputs";
  const bool wake = frameArg == "wake";
  const bool libraryOriginal = frameArg == "library-original";
  const bool libraryOwned = frameArg == "library-owned";
  const bool library = libraryOriginal || libraryOwned;
  if (!frameArg.isEmpty() && !wake && !home && !inputs && !library) {
    server.send(400, "text/plain", "Invalid capture frame");
    return;
  }
  if ((library ? DevCapture::libraryFrameRun(libraryOriginal)
       : wake  ? DevCapture::wakeEvidence().run
       : home  ? DevCapture::homeRun(returned)
               : DevCapture::savedRun()) != run) {
    server.send(409, "text/plain", "Capture run mismatch");
    return;
  }
  if (server.method() == HTTP_DELETE) {
    if (library) {
      server.send(409, "text/plain", "Library frames require completed trial acknowledgement");
      return;
    }
    if (!(wake   ? DevCapture::removeWake(run)
          : home ? DevCapture::removeHome(run, returned)
                 : DevCapture::remove(run))) {
      server.send(500, "text/plain", "Capture cleanup failed");
      return;
    }
    server.send(204, "text/plain", "");
    return;
  }
  uint32_t offset = 0;
  const String offsetArg = server.arg("offset");
  if (!parseGeneration({offsetArg.c_str(), offsetArg.length()}, offset)) {
    server.send(400, "text/plain", "Invalid capture offset");
    return;
  }
  HalFile file =
      Storage.open(library  ? (libraryOriginal ? DevCapture::LIBRARY_ORIGINAL_PATH : DevCapture::LIBRARY_OWNED_PATH)
                   : inputs ? (returned ? DevCapture::RETURNED_HOME_INPUTS
                               : home   ? DevCapture::HOME_INPUTS
                                        : DevCapture::SLEEP_INPUTS)
                   : wake   ? DevCapture::WAKE_PATH
                   : home   ? (returned ? DevCapture::RETURNED_HOME_PATH : DevCapture::HOME_PATH)
                            : kScreenCapturePath);
  if (!file || offset >= file.size() || !file.seek(offset)) {
    server.send(416, "text/plain", "Capture offset unavailable");
    return;
  }
  const size_t total = file.size();
  const size_t count = std::min(total - static_cast<size_t>(offset), CRASH_REPORT_CHUNK_BYTES);
  uint8_t* body = firmware_flash::sharedStagingBuffer();
  const int read = file.read(body, count);
  file.close();
  if (read != static_cast<int>(count)) {
    server.send(500, "text/plain", "Capture read failed");
    return;
  }
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Capture-Run", String(run));
  server.sendHeader("X-Capture-Size", String(static_cast<unsigned>(total)));
  server.setContentLength(count);
  feedLoopWDT();
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(body), count);
  feedLoopWDT();
}
#endif

// docs/reader-files.md "Reader file download": one bounded piece per request.
static_assert(kDownloadPieceSameWifi <= firmware_flash::STAGING_BUFFER_BYTES, "piece must fit the staging buffer");
void handleReaderFileContent(WebServer& server, const RouteDeps& d) {
  HalSystem::setCrashBreadcrumb("nearby:file-piece");
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  if (d.presentation.busy && d.presentation.busy(d.presentation.self)) {
    server.send(409, "text/plain", "Reader is drawing; retry the download");
    return;
  }
  if (!diagnosticsAffordable()) {
    server.send(503, "text/plain", "Reader memory is too low for the download right now");
    return;
  }
  const String path = server.arg("path");
  const std::string_view pathView{path.c_str(), path.length()};
  if (!downloadableReaderFile(pathView)) {
    server.send(403, "text/plain", "This file type cannot be previewed");
    return;
  }
  uint64_t expectedSize = 0;
  uint64_t offset = 0;
  const String sizeArg = server.arg("size");
  const String offsetArg = server.arg("offset");
  if (!parseByteCount({sizeArg.c_str(), sizeArg.length()}, expectedSize) ||
      !parseByteCount({offsetArg.c_str(), offsetArg.length()}, offset)) {
    server.send(400, "text/plain", "Invalid size or offset");
    return;
  }
  HalFile file = Storage.open(path.c_str());
  if (!file || file.isDirectory()) {
    server.send(404, "text/plain", "File not found");
    return;
  }
  const size_t maxPiece = downloadPieceLimit(d.profile == Profile::POCKET_SYNC);
  const auto piece = planDownloadPiece(file.fileSize64(), expectedSize, offset, maxPiece);
  switch (piece.result) {
    case PieceResult::SizeChanged:
      server.send(409, "text/plain", "File changed; restart the download");
      return;
    case PieceResult::OutOfRange:
      server.send(416, "text/plain", "Offset out of range");
      return;
    case PieceResult::Ok:
      break;
  }
  // Shared static staging buffer (4 KiB): no allocation per piece.
  uint8_t* body = firmware_flash::sharedStagingBuffer();
  if (!readDownloadPiece(file, offset, body, piece.length)) {
    server.send(500, "text/plain", "Could not read the file; retry");
    return;
  }
  file.close();
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  feedLoopWDT();
  server.setContentLength(piece.length);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(body), piece.length);
  feedLoopWDT();
}

// Cold explicit file management only. Reuse the existing path-hash cache and
// bookmark conventions so moving a book preserves its reading place.
std::string readerMoveCache(const std::string& path) {
  if (!bookReaderFile(path)) return "";
  const auto ext = std::string_view(path).substr(path.rfind('.'));
  const char* prefix = sameAscii(ext, ".epub") ? "epub_" : sameAscii(ext, ".xtc") ? "xtc_" : "txt_";
  return std::string("/.crosspoint/") + prefix + std::to_string(std::hash<std::string>{}(path));
}

void handleReaderFileMove(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  if (ESP.getFreeHeap() < 16384 || ESP.getMaxAllocHeap() < 4096) {
    server.send(503, "text/plain", "Reader is busy; retry moving shortly");
    return;
  }
  const String source = server.arg("path"), target = server.arg("destination"), size = server.arg("size");
  uint64_t expected = 0;
  if (!readerFileMovePath({source.c_str(), source.length()}, {target.c_str(), target.length()}) ||
      !parseByteCount({size.c_str(), size.length()}, expected)) {
    server.send(400, "text/plain", "Invalid or protected move path");
    return;
  }
  {
    auto file = Storage.open(source.c_str());
    if (!file || file.isDirectory()) {
      server.send(404, "text/plain", "File not found");
      return;
    }
    if (file.fileSize64() != expected) {
      server.send(409, "text/plain", "File changed; refresh before moving");
      return;
    }
    const String folder = target.substring(0, target.lastIndexOf('/'));
    auto directory = Storage.open(folder.isEmpty() ? "/" : folder.c_str());
    if (!directory || !directory.isDirectory()) {
      server.send(404, "text/plain", "Destination folder not found");
      return;
    }
  }
  // Bounded cold-path strings (<1.5 KiB payload total) plus their owners are
  // request-local. A fallible owner keeps the function's stack under 256 B.
  struct MoveWork {
    std::string source, target, oldCache, newCache, oldBookmark, newBookmark;
    MoveStatePath paths[2];
  };
  auto work = makeUniqueNoThrow<MoveWork>();
  if (!work) {
    LOG_ERR("Files", "Move workspace unavailable");
    server.send(503, "text/plain", "Reader is busy");
    return;
  }
  work->source = source.c_str();
  work->target = target.c_str();
  work->oldCache = readerMoveCache(work->source);
  work->newCache = readerMoveCache(work->target);
  const auto dot = work->source.rfind('.');
  if (dot != std::string::npos && sameAscii(std::string_view(work->source).substr(dot), ".epub")) {
    work->oldBookmark = BookmarkUtil::getBookmarkPath(work->source);
    work->newBookmark = BookmarkUtil::getBookmarkPath(work->target);
  }
  work->paths[0] = {work->oldCache.c_str(), work->newCache.c_str()};
  work->paths[1] = {work->oldBookmark.c_str(), work->newBookmark.c_str()};
  const auto result = moveFileWithState(Storage, source.c_str(), target.c_str(), work->paths, 2);
  switch (result) {
    case MoveResult::Conflict:
      server.send(409, "text/plain", "Destination file or reading state already exists");
      return;
    case MoveResult::Failed:
      server.send(500, "text/plain", "Move failed; original file was kept");
      return;
    case MoveResult::RollbackFailed:
      LOG_ERR("Files", "Move state rollback failed");
      server.send(500, "text/plain", "Move interrupted; check the card before retrying");
      return;
    case MoveResult::Moved:
      break;
  }
  if (bookReaderFile(work->source)) {
    RECENT_BOOKS.updatePath(work->source, work->target, work->oldCache, work->newCache);
    if (APP_STATE.openEpubPath == work->source) {
      APP_STATE.openEpubPath = work->target;
      if (!APP_STATE.saveToFile()) LOG_ERR("Files", "Could not save moved open-book path");
    }
    library::markLibraryIndexDirty();
  }
  JsonDocument doc;
  doc["deviceID"] = deviceId;
  doc["moved"] = true;
  doc["path"] = source;
  doc["destination"] = target;
  doc["size"] = expected;
  String response;
  serializeJson(doc, response);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", response);
}

enum class ReaderFileAction { List, Remove, Space };
void handleReaderFiles(WebServer& server, const RouteDeps& d, ReaderFileAction action) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  if (ESP.getFreeHeap() < 16384 || ESP.getMaxAllocHeap() < 4096) {
    server.send(503, "text/plain", "Reader is busy; retry file management shortly");
    return;
  }
  const String path = server.arg("path");
  if (action != ReaderFileAction::Space && !readerFilePath({path.c_str(), path.length()})) {
    server.send(400, "text/plain", "Invalid or protected file path");
    return;
  }
  uint32_t cursor = 0;
  const String cursorArg = server.arg("cursor");
  if (!parseGeneration({cursorArg.c_str(), cursorArg.length()}, cursor)) {
    server.send(400, "text/plain", "Invalid cursor");
    return;
  }
  JsonDocument doc;
  doc["deviceID"] = deviceId;
  if (action == ReaderFileAction::Space) {
    HalStorage::SpaceChunk chunk;
    if (!Storage.spaceChunk(cursor, chunk, [] {
          HalSystem::feedWatchdogIfRegistered();
          delay(1);
        })) {
      server.send(503, "text/plain", "SD usage unavailable; check the card and retry");
      return;
    }
    doc["totalBytes"] = chunk.totalBytes;
    doc["freeBytes"] = chunk.freeBytes;
    doc["nextCursor"] = chunk.nextCluster;
    doc["supported"] = chunk.supported;
  } else {
    auto file = Storage.open(path.c_str());
    if (!file) {
      server.send(404, "text/plain", "File or folder not found");
      return;
    }
    if (action == ReaderFileAction::Remove) {
      if (file.isDirectory() || !deletableReaderFile({path.c_str(), path.length()})) {
        server.send(403, "text/plain", "This file is protected; use its dedicated management flow");
        return;
      }
      const String size = server.arg("size");
      char expected[24];
      snprintf(expected, sizeof(expected), "%llu", static_cast<unsigned long long>(file.fileSize64()));
      if (size != expected) {
        server.send(409, "text/plain", "File changed; refresh before deleting");
        return;
      }
      file.close();
      if (!Storage.remove(path.c_str())) {
        server.send(500, "text/plain", "Could not delete file; retry");
        return;
      }
      if (bookReaderFile({path.c_str(), path.length()})) {
        clearBookCache(path.c_str());
        RECENT_BOOKS.removeByPath(path.c_str());
        if (Articles::isPath(path.c_str())) Storage.remove(Articles::donePath(path.c_str()).c_str());
      }
      doc["deleted"] = true;
    } else {
      if (!file.isDirectory() || cursor % 32 != 0 || cursor > 8U * 1024U * 1024U || !file.seekSet(cursor)) {
        server.send(400, "text/plain", "Invalid folder cursor");
        return;
      }
      doc["path"] = path;
      auto entries = doc["entries"].to<JsonArray>();
      bool more = true;
      // At most 12 rows/48 inspected entries; no recursive tree or retained catalog.
      HalFile entry;
      for (unsigned scanned = 0; scanned < 48 && entries.size() < 12; ++scanned) {
        HalSystem::feedWatchdogIfRegistered();
        delay(1);
        const auto read = file.openNextEntry(entry);
        if (read == HalFile::DirectoryRead::Error) {
          server.send(503, "text/plain", "Could not read folder; retry");
          return;
        }
        if (read == HalFile::DirectoryRead::End) {
          more = false;
          break;
        }
        char name[128];
        const auto length = entry.getName(name, sizeof(name));
        if (!length || length >= sizeof(name) - 1) continue;
        String full = path == "/" ? path + name : path + "/" + name;
        if (!readerFilePath({full.c_str(), full.length()})) continue;
        auto row = entries.add<JsonObject>();
        row["name"] = name;
        row["directory"] = entry.isDirectory();
        row["size"] = entry.isDirectory() ? 0 : entry.fileSize64();
        row["deletable"] = !entry.isDirectory() && deletableReaderFile({full.c_str(), full.length()});
        HalSystem::feedWatchdogIfRegistered();
        delay(1);
      }
      doc["nextCursor"] = more ? file.position() : 0;
    }
  }
  if (doc.overflowed()) {
    server.send(503, "text/plain", "Reader is busy; retry shortly");
    return;
  }
  String response;
  serializeJson(doc, response);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", response);
}

// Reading-progress v1 (docs/reading-progress-v1.md). Handlers only read and
// write the small per-book records; XPointers are computed by the reader when a
// book is left, never while serving a request.
namespace Reading = PocketDaily::ReadingProgress;

void handleReadingList(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  auto work = makeUniqueNoThrow<Reading::ExchangeWork>();
  if (!work || ESP.getFreeHeap() < 12288 || ESP.getMaxAllocHeap() < 4096) {
    server.send(503, "text/plain", "Reader is busy; retry reading positions shortly");
    return;
  }
  // Streamed in chunks from one ~1.7 KB request buffer; the whole reply stays
  // within MAX_LIST_BYTES, dropping the oldest books first. The BLE READ_LIST
  // stream produces the same bytes without the paths (ReadingExchange).
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  Reading::ListStream stream(deviceId, true, *work);
  for (size_t length; (length = stream.next(work->entry, sizeof(work->entry))) != 0;) {
    server.sendContent(work->entry, length);
  }
  server.sendContent("");
  LOG_DBG("WEB", "Reading list: %u books, %u bytes", static_cast<unsigned>(stream.listed()),
          static_cast<unsigned>(stream.total()));
}

void handleReadingOffer(WebServer& server, const RouteDeps& d) {
  struct OfferWork {
    Reading::OfferRequest request;
    Reading::ExchangeWork reading;
  };
  auto work = makeUniqueNoThrow<OfferWork>();
  if (!work) {
    server.send(503, "text/plain", "Reader memory is too low for the reading position");
    return;
  }
  const String& body = server.arg("plain");
  const char* error = nullptr;
  bool outOfMemory = false;
  if (!Reading::parseOfferJson(body.c_str(), body.length(), work->request, error, outOfMemory)) {
    server.send(outOfMemory ? 503 : 400, "text/plain", error ? error : "Invalid reading position");
    return;
  }
  char deviceId[9];
  if (!admitOperationFor(server, d, deviceId, work->request.deviceID)) return;
  switch (Reading::storeOffer(work->request, work->reading)) {
    case Reading::OfferStoreResult::STORED:
      server.sendHeader("Cache-Control", "no-store");
      server.send(200, "application/json", "{\"ok\":true,\"state\":\"pending\"}");
      return;
    case Reading::OfferStoreResult::STALE_POSITION:
      server.send(409, "text/plain", "Reader position changed; exchange again");
      return;
    case Reading::OfferStoreResult::FAILED:
      server.send(500, "text/plain", "Reading position could not be stored; retry");
      return;
    case Reading::OfferStoreResult::UNKNOWN_DOCUMENT:
      break;
  }
  server.send(404, "text/plain", "That book is not among the reader's recent books");
}

// Idempotent cleanup owns only the supplied hidden UUID file. A completed
// publication is deliberately untouched, including a staged firmware update.
void handleTransferControl(WebServer& server, const RouteDeps& d) {
  if (!d.stream || (d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) || d.stream->receiving()) {
    server.send(409, "text/plain", "A transfer is still active; pause it before cleanup");
    return;
  }
  if (!server.hasArg("plain") || server.arg("plain").length() > 512) {
    server.send(400, "text/plain", "Invalid transfer request");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) || !doc["staging"].is<const char*>() ||
      !doc["action"].is<const char*>() || !doc["kind"].is<const char*>()) {
    server.send(400, "text/plain", "Invalid transfer request");
    return;
  }
  const String path = doc["staging"].as<const char*>();
  const int slash = path.lastIndexOf('/');
  const std::string_view view(path.c_str(), path.length());
  if (path.length() > 256 || path != norm(d, path) || slash < 0 || !isTransferStagingName(view.substr(slash + 1)) ||
      !Content::genericContentWriteAllowed(view)) {
    server.send(400, "text/plain", "Only UUID staging files can be controlled");
    return;
  }
  const std::string_view action = doc["action"].as<const char*>();
  const std::string_view kind = doc["kind"].as<const char*>();
  if (kind != "content" && kind != "firmware") {
    server.send(400, "text/plain", "Invalid transfer kind");
    return;
  }
  if (action == "prepare") {
    d.stream->prepareFeedback(path, kind == "firmware" ? TransferKind::Firmware : TransferKind::Content);
  } else if (action == "discard") {
    if (!d.stream->discardStaging(path, kind == "firmware" ? TransferKind::Firmware : TransferKind::Content)) {
      server.send(500, "text/plain", "Temporary file cleanup failed; retry after checking SD card");
      return;
    }
  } else {
    server.send(400, "text/plain", "Invalid transfer action");
    return;
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

// Pocket clients upload to a unique hidden .part file, then ask the reader
// to verify size + CRC and atomically publish it. A dropped phone or Wi-Fi
// link therefore never turns a valid book or update.bin into a partial file.
void handleCommitUpload(WebServer& server, const RouteDeps& d, const bool queryOnly = false) {
  if ((d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) || (d.stream && d.stream->receiving())) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(409, "text/plain", "Another file transfer is active");
    return;
  }
  if (!server.hasArg("plain") || server.arg("plain").length() > 1536) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(400, "text/plain", "Missing JSON body");
    return;
  }

  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, server.arg("plain"));
  if (error || !doc["staging"].is<const char*>() || !doc["target"].is<const char*>() || !doc["size"].is<size_t>() ||
      !doc["crc32"].is<const char*>()) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(400, "text/plain", "Invalid commit request");
    return;
  }

  const String staging = norm(d, doc["staging"].as<const char*>());
  const String target = norm(d, doc["target"].as<const char*>());
  if (!Content::genericContentWriteAllowed({staging.c_str(), staging.length()}) ||
      !Content::genericContentWriteAllowed({target.c_str(), target.length()})) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(403, "text/plain", "Protected or unsafe content path");
    return;
  }
  const size_t expectedSize = doc["size"].as<size_t>();
  if (!Content::contentWriteWithinBudget({target.c_str(), target.length()}, 0, expectedSize)) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(413, "text/plain", "Content staging file exceeds 256 KiB");
    return;
  }
  const String expectedCrcText = doc["crc32"].as<const char*>();
  char* crcEnd = nullptr;
  const uint32_t expectedCrc = strtoul(expectedCrcText.c_str(), &crcEnd, 16);

  const int stagingSlash = staging.lastIndexOf('/');
  const int targetSlash = target.lastIndexOf('/');
  const String stagingName = staging.substring(stagingSlash + 1);
  const String targetName = target.substring(targetSlash + 1);
  const String stagingParent = staging.substring(0, stagingSlash + 1);
  const String targetParent = target.substring(0, targetSlash + 1);
  if (!stagingName.startsWith(".pocket-") || !stagingName.endsWith(".part") || stagingParent != targetParent ||
      targetName.isEmpty() || protectedName(d, targetName) || !crcEnd || *crcEnd != '\0' ||
      expectedCrcText.length() != 8) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(400, "text/plain", "Unsafe commit path or checksum");
    return;
  }

  const Publication::Request publication{staging.c_str(), target.c_str(), static_cast<uint32_t>(expectedSize),
                                         expectedCrc};
  if (!Publication::valid(publication)) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(400, "text/plain", "Publication path exceeds receipt limit");
    return;
  }
  const bool published = Publication::matches(publication);
  if (queryOnly || published) {
    if (!published) {
      server.send(404, "application/json", "{\"state\":\"unknown\"}");
      return;
    }
    char response[80];
    snprintf(response, sizeof(response), "{\"size\":%u,\"crc32\":\"%08lX\"}", static_cast<unsigned>(expectedSize),
             static_cast<unsigned long>(expectedCrc));
    server.send(200, "application/json", response);
    return;
  }
  if (!d.stream) {
    server.send(409, "text/plain", "Upload stream unavailable");
    return;
  }
  const StagedUpload& staged = d.stream->staged();
  String uploadedPath = norm(d, staged.path + "/" + staged.fileName);
  const uint32_t uploadedCrc = staged.crc32 ^ 0xFFFFFFFFU;
  if (!staged.success || uploadedPath != staging || staged.size != expectedSize || uploadedCrc != expectedCrc ||
      !Storage.exists(staging.c_str())) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(409, "text/plain", "Staged upload verification failed");
    return;
  }

  HalFile stagedFile = Storage.open(staging.c_str());
  const bool stagedSizeMatches = stagedFile && !stagedFile.isDirectory() && stagedFile.size() == expectedSize;
  if (stagedFile) stagedFile.close();
  if (!stagedSizeMatches) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(409, "text/plain", "Staged file size mismatch");
    return;
  }

  const String backup = stagingParent + ".pocket-backup.part";
  Storage.remove(backup.c_str());
  const bool hadTarget = Storage.exists(target.c_str());
  if (hadTarget && !renameStorageFile(target, backup)) {
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(500, "text/plain", "Could not preserve existing target");
    return;
  }
  if (!renameStorageFile(staging, target)) {
    if (hadTarget) renameStorageFile(backup, target);
    if (d.stream && !queryOnly) d.stream->noteCommitFailed();
    server.send(500, "text/plain", "Could not publish staged upload");
    return;
  }
  if (hadTarget) Storage.remove(backup.c_str());
  // Transport never flashes. Record the publication so the restart that ends
  // this session offers the on-device confirmation once (staged_firmware.h).
  if (StagedFirmware::isPublishTarget(target.c_str()))
    StagedFirmware::notePublished(static_cast<uint32_t>(expectedSize), uploadedCrc);

  d.stream->noteCommitted(StagedFirmware::isPublishTarget(target.c_str()));
  clearBookCache(target.c_str());
  // The recent list lives outside the cache. Keep the slot and its path, but
  // never label a newly published book with the previous book's metadata.
  if (hadTarget && bookReaderFile({target.c_str(), target.length()}))
    RECENT_BOOKS.updateBook(target.c_str(), "", "", "");
  if (Articles::isPath(target.c_str())) {
    const auto marker = Articles::donePath(target.c_str());
    if (Storage.exists(marker.c_str()) && !Storage.remove(marker.c_str())) {
      LOG_ERR("ARTICLE", "Could not reset read marker after replacement");
    }
  }
  // A lost receipt write leaves an explicitly unknown outcome; it never causes republication.
  if (!Publication::save(publication)) {
    server.send(500, "text/plain", "File published but receipt could not be saved");
    return;
  }
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (DevNetworkFault::trigger(DevNetworkFault::Point::Published, expectedSize, expectedSize)) {
    server.client().stop();
    return;
  }
#endif
  char response[80];
  snprintf(response, sizeof(response), "{\"size\":%u,\"crc32\":\"%08lX\"}", static_cast<unsigned>(expectedSize),
           static_cast<unsigned long>(uploadedCrc));
  server.send(200, "application/json", response);
  LOG_INF("WEB", "Committed Pocket upload %s (%u bytes, crc32=%08lX)", target.c_str(),
          static_cast<unsigned>(expectedSize), static_cast<unsigned long>(uploadedCrc));
}

// One chunk of one file of a published revision, so the companion can load
// the reader's cards back into its editor. Published revisions are immutable
// and content-addressed; this reads only <content>/<revision>/<leaf> and never
// writes. The companion verifies every file against the manifest and the
// manifest against the revision, so nothing here is an integrity claim.
constexpr size_t CONTENT_FILE_CHUNK_BYTES = firmware_flash::STAGING_BUFFER_BYTES;

void handleContentFile(WebServer& server, const RouteDeps& d) {
  char deviceId[9];
  if (!admitContentOperation(server, d, deviceId)) return;
  // The shared staging buffer below also batches stream uploads.
  if (d.stream && d.stream->transferActive()) {
    server.send(409, "text/plain", "Another file transfer is active");
    return;
  }
  const String revision = server.arg("revision");
  if (!contentRevisionArgument(server, revision)) return;
  char path[Content::PUBLISHED_PATH_BYTES];
  if (!Content::publishedFilePath(revision.c_str(), server.arg("name").c_str(), path, sizeof(path))) {
    server.send(400, "text/plain", "Invalid content file name");
    return;
  }
  const String offsetText = server.arg("offset");
  if (offsetText.isEmpty() || offsetText.length() > 7) {
    server.send(400, "text/plain", "Invalid content file offset");
    return;
  }
  for (size_t i = 0; i < offsetText.length(); i++) {
    if (offsetText[i] < '0' || offsetText[i] > '9') {
      server.send(400, "text/plain", "Invalid content file offset");
      return;
    }
  }
  HalFile file = Storage.open(path);
  if (!file || file.isDirectory()) {
    if (file) file.close();
    server.send(404, "text/plain", "Content file not found");
    return;
  }
  const size_t size = file.size();
  const size_t offset = static_cast<size_t>(offsetText.toInt());
  if (offset >= size || !file.seek(offset)) {
    file.close();
    server.send(416, "text/plain", "Content file offset out of range");
    return;
  }
  uint8_t* body = firmware_flash::sharedStagingBuffer();
  const int count = file.read(body, std::min(size - offset, CONTENT_FILE_CHUNK_BYTES));
  file.close();
  if (count <= 0) {
    server.send(500, "text/plain", "Could not read content file");
    return;
  }
  // Same bounded send as the screen preview: the socket timeout, not a
  // watchdog suspension, keeps a vanished peer from stalling the loop.
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  feedLoopWDT();
  server.setContentLength(static_cast<size_t>(count));
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(body), static_cast<size_t>(count));
  feedLoopWDT();
}

// Pocket only needs a handful of preferences. Avoid constructing and streaming
// the full localized settings registry on the no-PSRAM private-AP path: that
// response can consume the last contiguous heap immediately after Wi-Fi
// starts and strand the X3 on its retained Hotspot Mode frame. The button keys
// (added 2026-09-26) tell the companion this reader accepts them on POST.
// A bounded, temporary response; no full settings registry or retained buffer.
void handleGetPreferences(WebServer& server) {
  const char* appConnection = "";
#ifdef ENABLE_BLE_STANDBY
  if (powerManager.bleStandbySupported()) {
    appConnection = SETTINGS.pocketAppConnection ? ",\"pocketAppConnection\":1" : ",\"pocketAppConnection\":0";
  }
#endif
  // Keys for hardware this unit does not have are left out: their presence is
  // the companion's capability signal.
  char light[112] = "";
  if (Frontlight.present()) {
    // The live state, not the saved one: they differ after a wake that left the light off.
    int used = snprintf(light, sizeof(light),
                        ",\"frontlightOn\":%u,\"frontlightBrightness\":%u,\"frontlightRestoreOnWake\":%u",
                        Frontlight.isOn() ? 1U : 0U, static_cast<unsigned>(SETTINGS.frontlightBrightness),
                        SETTINGS.frontlightRestoreOnWake ? 1U : 0U);
    if (Frontlight.hasColorTemperature()) {
      snprintf(light + used, sizeof(light) - used, ",\"frontlightWarmth\":%u",
               static_cast<unsigned>(SETTINGS.frontlightWarmth));
    }
  }
  char tilt[24] = "";
  if (halTiltSensor.isAvailable()) {
    snprintf(tilt, sizeof(tilt), ",\"tiltPageTurn\":%u", static_cast<unsigned>(SETTINGS.tiltPageTurn));
  }
  // Exceeds the stack budget; temporary ownership avoids retained RAM.
  constexpr size_t PREFERENCES_BYTES = 448;
  auto json = makeUniqueNoThrow<char[]>(PREFERENCES_BYTES);
  if (!json) {
    server.send(503, "text/plain", "Not enough memory for preferences; retry");
    return;
  }
  const int written = snprintf(
      json.get(), PREFERENCES_BYTES,
      "{\"startupApp\":%u,\"pocketDailySleepCover\":%u,\"sleepTimeoutMinutes\":%u,\"fontSize\":%u,"
      "\"sideButtonLayout\":%u,\"frontButtonFollowOrientation\":%u,\"sleepWakeIndicator\":%u,\"orientation\":%u,"
      "\"lineSpacing\":%u,\"screenMargin\":%u,\"sleepScreen\":%u,\"libraryView\":%u%s%s%s}",
      static_cast<unsigned>(SETTINGS.startupApp), static_cast<unsigned>(SETTINGS.pocketDailySleepCover),
      static_cast<unsigned>(SETTINGS.sleepTimeoutMinutes),
      static_cast<unsigned>(LegacyFontSize::fromPoints(SETTINGS.fontPointSize)),
      static_cast<unsigned>(SETTINGS.sideButtonLayout), static_cast<unsigned>(SETTINGS.frontButtonFollowOrientation),
      static_cast<unsigned>(SETTINGS.sleepWakeIndicator), static_cast<unsigned>(SETTINGS.orientation),
      static_cast<unsigned>(SETTINGS.lineSpacing), static_cast<unsigned>(SETTINGS.screenMargin),
      static_cast<unsigned>(SETTINGS.sleepScreen), static_cast<unsigned>(SETTINGS.libraryView), appConnection, light,
      tilt);
  if (written <= 0 || static_cast<size_t>(written) >= PREFERENCES_BYTES) {
    server.send(500, "text/plain", "Could not encode Pocket preferences");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", json.get());
}

// Every setting the companion can change, for the change check and rollback.
constexpr uint8_t CrossPointSettings::* COMPANION_SETTINGS[] = {
    &CrossPointSettings::startupApp,
    &CrossPointSettings::pocketDailySleepCover,
    &CrossPointSettings::sleepTimeoutMinutes,
    &CrossPointSettings::fontPointSize,
    &CrossPointSettings::sideButtonLayout,
    &CrossPointSettings::frontButtonFollowOrientation,
    &CrossPointSettings::sleepWakeIndicator,
    &CrossPointSettings::orientation,
    &CrossPointSettings::lineSpacing,
    &CrossPointSettings::screenMargin,
    &CrossPointSettings::pocketAppConnection,
    &CrossPointSettings::sleepScreen,
    &CrossPointSettings::libraryView,
    &CrossPointSettings::frontlightOn,
    &CrossPointSettings::frontlightBrightness,
    &CrossPointSettings::frontlightWarmth,
    &CrossPointSettings::frontlightRestoreOnWake,
    &CrossPointSettings::tiltPageTurn,
};

void handlePostPreferences(WebServer& server, const RouteDeps& d) {
  if (!server.hasArg("plain")) {
    server.send(400, "text/plain", "Missing JSON body");
    return;
  }
  // Validate the whole body first; settings change only when every field is
  // valid, and a failed save restores the previous values (PreferencesUpdate.h).
  const String& body = server.arg("plain");
  PreferenceLimits limits{CrossPointSettings::STARTUP_APP_COUNT,         CrossPointSettings::MIN_SLEEP_TIMEOUT_MINUTES,
                          CrossPointSettings::MAX_SLEEP_TIMEOUT_MINUTES, LegacyFontSize::COUNT,
                          CrossPointSettings::SIDE_BUTTON_LAYOUT_COUNT,  CrossPointSettings::ORIENTATION_COUNT,
                          CrossPointSettings::LINE_COMPRESSION_COUNT,    CrossPointSettings::SCREEN_MARGIN_MIN,
                          CrossPointSettings::SCREEN_MARGIN_MAX,         CrossPointSettings::SLEEP_SCREEN_MODE_COUNT};
  limits.frontlight = Frontlight.present();
  limits.frontlightWarmth = Frontlight.hasColorTemperature();
  limits.tilt = halTiltSensor.isAvailable();
  PreferencesUpdate update;
  const char* error = nullptr;
  if (!parsePreferences(body.c_str(), body.length(), limits, update, error)) {
    server.send(400, "text/plain", error ? error : "Invalid preferences");
    return;
  }
  bool appConnectionSupported = false;
#ifdef ENABLE_BLE_STANDBY
  appConnectionSupported = powerManager.bleStandbySupported();
#endif
  if (update.hasAppConnection && !appConnectionSupported) {
    server.send(400, "text/plain", "App connection is unavailable on this firmware or board");
    return;
  }
  uint8_t previous[std::size(COMPANION_SETTINGS)];
  for (size_t i = 0; i < std::size(previous); ++i) previous[i] = SETTINGS.*COMPANION_SETTINGS[i];
  if (update.hasLibraryView) SETTINGS.libraryView = update.libraryView;
  if (update.hasAppConnection) SETTINGS.pocketAppConnection = update.appConnection;
  if (update.hasStartupApp) SETTINGS.startupApp = update.startupApp;
  if (update.hasSleepWakeIndicator) SETTINGS.sleepWakeIndicator = update.sleepWakeIndicator;
  if (update.hasSleepCover) SETTINGS.pocketDailySleepCover = update.sleepCover;
  if (update.hasSleepTimeout) SETTINGS.sleepTimeoutMinutes = update.sleepTimeoutMinutes;
  // An unchanged legacy bucket must not quantize a precise size selected on-device.
  if (update.hasFontSize && update.fontSize != LegacyFontSize::fromPoints(SETTINGS.fontPointSize)) {
    SETTINGS.fontPointSize = LegacyFontSize::toPoints(update.fontSize);
  }
  if (update.hasOrientation) SETTINGS.orientation = update.orientation;
  if (update.hasLineSpacing) SETTINGS.lineSpacing = update.lineSpacing;
  if (update.hasScreenMargin) SETTINGS.screenMargin = update.screenMargin;
  if (update.hasSleepScreen) SETTINGS.sleepScreen = update.sleepScreen;
  if (update.hasSideButtonLayout) SETTINGS.sideButtonLayout = update.sideButtonLayout;
  if (update.hasFrontButtonFollowOrientation) {
    SETTINGS.frontButtonFollowOrientation = update.frontButtonFollowOrientation;
  }

  if (update.hasFrontlightOn) SETTINGS.frontlightOn = update.frontlightOn;
  if (update.hasFrontlightBrightness) SETTINGS.frontlightBrightness = update.frontlightBrightness;
  if (update.hasFrontlightWarmth) SETTINGS.frontlightWarmth = update.frontlightWarmth;
  if (update.hasFrontlightRestoreOnWake) SETTINGS.frontlightRestoreOnWake = update.frontlightRestoreOnWake;
  if (update.hasTiltPageTurn) SETTINGS.tiltPageTurn = update.tiltPageTurn;

  bool changed = false;
  for (size_t i = 0; i < std::size(previous); ++i) changed |= previous[i] != SETTINGS.*COMPANION_SETTINGS[i];
  if (changed && !SETTINGS.saveToFile()) {
    for (size_t i = 0; i < std::size(previous); ++i) SETTINGS.*COMPANION_SETTINGS[i] = previous[i];
    server.send(500, "text/plain", "Could not save Pocket preferences");
    return;
  }
  // The light follows only a saved change; setOn() ignores an unchanged state.
  if (update.hasFrontlightBrightness) Frontlight.setBrightness(update.frontlightBrightness);
  if (update.hasFrontlightWarmth) Frontlight.setWarmth(update.frontlightWarmth);
  if (update.hasFrontlightOn) Frontlight.setOn(update.frontlightOn != 0);
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", "{\"saved\":true}");
  if (changed) d.liveStudio->notifyPrefsChanged();
}

#ifdef ENABLE_DEV_REMOTE_FLASH
struct FreshStartOperations {
  bool exists(const char* path) { return Storage.exists(path); }
  bool rename(const char* from, const char* to) { return Storage.rename(from, to); }
  bool clearBonds() {
    nvs_handle_t handle = 0;
    const auto opened = nvs_open("nimble_bond", NVS_READWRITE, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) return true;
    if (opened != ESP_OK) return false;
    const bool saved = nvs_erase_all(handle) == ESP_OK && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return saved;
  }
};

void handleDevFreshStart(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  if (d.apMode || server.arg("confirm") != "archive-settings-and-clear-pairing") {
    server.send(400, "text/plain", "Requires Same Wi-Fi and explicit reset acknowledgement");
    return;
  }
  if (!Storage.ready()) {
    server.send(503, "text/plain", "SD card is unavailable; settings unchanged");
    return;
  }
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) {
    server.send(409, "text/plain", "Reader is drawing; settings unchanged");
    return;
  }
  uint32_t archiveRun = 0;
  const String archive = server.arg("archiveRun");
  if (!archive.isEmpty() && (!parseGeneration({archive.c_str(), archive.length()}, archiveRun) || !archiveRun)) {
    server.send(400, "text/plain", "archiveRun must be a nonzero uint32");
    return;
  }
  FreshStartOperations operations;
  const auto result = FreshStart::run(operations, archiveRun);
  if (result != FreshStart::Result::Completed) {
    LOG_ERR("RESET", "Fresh start failed at stage %u", static_cast<unsigned>(result));
    lock.unlock();
    server.send(409, "text/plain", "Reset incomplete; inspect backup/state before retrying");
    return;
  }
  // Keep the render lock until restart so no UI activity writes old state back.
  // No saved-network return marker: the next boot is the ordinary first boot.
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", "{\"archived\":true,\"bondsCleared\":true,\"rebooting\":true}");
  delay(750);
  ESP.restart();
}

void handleDevBuildFailure(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  if (!Storage.ready()) {
    server.send(503, "text/plain", "SD card is unavailable");
    return;
  }
  if (d.apMode) {
    server.send(409, "text/plain", "Requires idle Same Wi-Fi");
    return;
  }
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) {
    server.send(409, "text/plain", "Reader is drawing");
    return;
  }
  uint32_t run = 0;
  const String arg = server.arg("run");
  if (!arg.isEmpty() && (!parseGeneration({arg.c_str(), arg.length()}, run) || !run)) {
    server.send(400, "text/plain", "run must be a nonzero uint32");
    return;
  }
  BuildFailureLog::Entry entry;
  if (run ? !DevCapture::loadWalkFailure(run, entry) : !BuildFailureLog::load(entry)) {
    server.send(!run && Storage.exists(BuildFailureLog::PATH) ? 422 : 404, "text/plain",
                "No valid matching build failure");
    return;
  }
  uint8_t* body = firmware_flash::sharedStagingBuffer();
  const size_t count = BuildFailureLog::encode(entry, body, BuildFailureLog::RECORD_BYTES);
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Build-Failure-Run", String(run));
  server.setContentLength(count);
  feedLoopWDT();
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(body), count);
  feedLoopWDT();
}

__attribute__((noinline)) void handleLibraryBackup(WebServer& server, uint32_t run, std::string_view selector) {
  char* body = reinterpret_cast<char*>(firmware_flash::sharedStagingBuffer());
  if (selector == "manifest") {
    const int count = DevCapture::formatLibraryBackup(run, body, firmware_flash::STAGING_BUFFER_BYTES);
    if (count < 0 || static_cast<size_t>(count) >= firmware_flash::STAGING_BUFFER_BYTES) {
      server.send(409, "text/plain", "Library backup unavailable");
      return;
    }
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(count);
    server.send(200, "application/json", "");
    server.sendContent(body, count);
    return;
  }
  const char* path = DevCapture::libraryBackupPath(selector);
  uint32_t offset = 0;
  const String arg = server.arg("offset");
  if (!path || !parseGeneration({arg.c_str(), arg.length()}, offset)) {
    server.send(400, "text/plain", "Invalid backup selector or offset");
    return;
  }
  HalFile file = Storage.open(path);
  const uint32_t cap = selector == "index" ? 8 * 1024 * 1024 : selector == "dirty" ? 1024 : 65536;
  if (!file || file.isDirectory() || file.size() > cap || offset > file.size() || !file.seekSet(offset)) {
    server.send(409, "text/plain", "Backup file changed or unavailable");
    return;
  }
  const size_t count = std::min<size_t>(CRASH_REPORT_CHUNK_BYTES, file.size() - offset);
  if (file.read(body, count) != static_cast<int>(count)) {
    server.send(409, "text/plain", "Backup read failed");
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Backup-Run", String(run));
  server.sendHeader("X-Backup-Total", String(file.size()));
  server.sendHeader("X-Backup-Offset", String(offset));
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  server.setContentLength(count);
  server.send(200, "application/octet-stream", "");
  if (count) server.sendContent(body, count);
}

// Keep the parser's existing internal frame separate from schema checks and
// response handling; the document owns all borrowed strings through admission.
__attribute__((noinline)) bool parseLibraryAdmission(JsonDocument& doc, const String& body) {
  return body.length() <= 1024 && !deserializeJson(doc, body);
}
__attribute__((noinline)) bool validLibraryAdmission(JsonObjectConst doc) {
  return doc["pages"].is<uint32_t>() && doc["bytes"].is<uint32_t>() && doc["referencePath"].is<const char*>() &&
         doc["sourceSHA256"].is<const char*>() && doc["titleSHA256"].is<const char*>() &&
         doc["backupDigest"].is<const char*>() && doc["backupAcknowledged"].is<bool>() &&
         doc["backupAcknowledged"].as<bool>();
}
__attribute__((noinline)) bool requestLibraryAdmission(uint32_t run, JsonObjectConst doc) {
  return DevCapture::requestLibrary(run, doc["pages"].as<uint32_t>(), doc["bytes"].as<uint32_t>(),
                                    doc["referencePath"].as<const char*>(), doc["sourceSHA256"].as<const char*>(),
                                    doc["titleSHA256"].as<const char*>(), doc["backupDigest"].as<const char*>());
}
__attribute__((noinline)) void handleLibraryAdmission(WebServer& server, uint32_t run) {
  const String body = server.arg("plain");
  JsonDocument doc;
  if (!parseLibraryAdmission(doc, body) || !validLibraryAdmission(doc.as<JsonObjectConst>())) {
    server.send(400, "text/plain", "Invalid Library trial or backup acknowledgement");
    return;
  }
  if (!requestLibraryAdmission(run, doc.as<JsonObjectConst>())) {
    server.send(409, "text/plain", "Library preflight or checked admission failed; preserve evidence");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(202, "text/plain", "Library trial scheduled; automatic Same Wi-Fi return");
  delay(750);
  ESP.restart();
}

void handleDevReaderCapture(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  uint32_t run = 0;
  const String arg = server.arg("run");
  if (d.apMode || !parseGeneration({arg.c_str(), arg.length()}, run) || !run) {
    server.send(400, "text/plain", "Requires Same Wi-Fi and a nonzero run");
    return;
  }
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) {
    server.send(409, "text/plain", "Reader is drawing");
    return;
  }
  if (server.method() == HTTP_DELETE) {
    const bool ack = server.arg("libraryAck") == "true";
    server.send((ack ? DevCapture::acknowledgeLibrary(run) : DevCapture::clearFixture(run)) ? 204 : 409, "text/plain",
                "");
    return;
  }
  if (server.method() == HTTP_GET) {
    if (server.hasArg("performance")) {
      if (server.arg("performance") != "1") {
        server.send(400, "text/plain", "Unknown reader performance format");
        return;
      }
      auto* buffer = firmware_flash::sharedStagingBuffer();
      const size_t size = DevCapture::readWalkPerformance(run, buffer, firmware_flash::STAGING_BUFFER_BYTES);
      if (!size) {
        server.send(404, "text/plain", "Complete reader performance trace unavailable");
        return;
      }
      server.sendHeader("X-Reader-Performance-Run", String(run));
      server.sendHeader("Cache-Control", "no-store");
      server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
      server.setContentLength(size);
      server.send(200, "application/octet-stream", "");
      server.sendContent(reinterpret_cast<const char*>(buffer), size);
      return;
    }
    const String backup = server.arg("libraryBackup");
    if (!backup.isEmpty()) {
      if ((d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) || (d.stream && d.stream->receiving()) ||
          DevCapture::readerActive()) {
        server.send(409, "text/plain", "Requires idle reader");
        return;
      }
      handleLibraryBackup(server, run, {backup.c_str(), backup.length()});
      return;
    }
    const auto state = DevCapture::readerReadiness(run);
    const auto walk = DevCapture::readerWalkEvidence(run);
    char* body = reinterpret_cast<char*>(firmware_flash::sharedStagingBuffer());
    constexpr size_t RESPONSE_BYTES = 3072;
    static_assert(RESPONSE_BYTES <= firmware_flash::STAGING_BUFFER_BYTES);
    // The v1 portion plus performance capabilities is at most 665 bytes; settings plus the image object fit
    // within the shared staging buffer without allocating another JSON buffer.
    static_assert(665 + 96 + epub_image_diagnostics::MAX_JSON_BYTES + 96 + epub_paint_diagnostics::MAX_JSON_BYTES <
                  RESPONSE_BYTES - 512);
    int count = snprintf(
        body, RESPONSE_BYTES,
        "{\"completed\":%s,\"activeRun\":%lu,\"pendingRun\":%lu,\"fixtureRun\":%lu,\"bookReady\":%s,"
        "\"walkReceiptPresent\":%s,\"walkReceiptRun\":%lu,"
        "\"walkVersion\":1,\"maxWalkPages\":128,\"walkPerformanceVersion\":1,\"maxPerformancePages\":16,"
        "\"walk\":{\"protocolVersion\":1,\"run\":%lu,\"state\":\"%s\","
        "\"requestedPages\":%lu,\"renderedPages\":%lu,\"turns\":%lu,\"lastSpine\":%lu,\"lastPage\":%lu,"
        "\"progressPercent\":%lu,\"failureStep\":%lu,\"failureDetail\":%lu,\"elapsedMs\":%lu,"
        "\"freeHeap\":%lu,\"largestBlock\":%lu,\"captureReady\":%s,\"historyIsolated\":true,\"progressMonotonic\":true}"
        ",\"currentImageRendering\":%u,\"imageDiagnosticsVersion\":1,\"imageDiagnostics\":",
        DevCapture::continuitySucceeded(run) ? "true" : "false", static_cast<unsigned long>(state.active),
        static_cast<unsigned long>(state.pending), static_cast<unsigned long>(state.fixture),
        state.bookReady ? "true" : "false", state.walkReceiptPresent ? "true" : "false",
        static_cast<unsigned long>(state.walkReceiptRun), static_cast<unsigned long>(walk.run),
        DevCapture::walkStateName(walk.state), static_cast<unsigned long>(walk.requested),
        static_cast<unsigned long>(walk.rendered), static_cast<unsigned long>(walk.turns),
        static_cast<unsigned long>(walk.spine), static_cast<unsigned long>(walk.page),
        static_cast<unsigned long>(walk.progress), static_cast<unsigned long>(walk.step),
        static_cast<unsigned long>(walk.detail), static_cast<unsigned long>(walk.elapsed),
        static_cast<unsigned long>(walk.freeHeap), static_cast<unsigned long>(walk.largestBlock),
        walk.captureReady ? "true" : "false", static_cast<unsigned>(SETTINGS.imageRendering));
    if (count <= 0 || static_cast<size_t>(count) >= RESPONSE_BYTES) {
      server.send(500, "text/plain", "Reader evidence exceeds response bound");
      return;
    }
    epub_image_diagnostics::Snapshot images;
    const bool validImages = DevCapture::loadImageDiagnostics(run, images);
    const int imageBytes =
        epub_image_diagnostics::formatJson(body + count, RESPONSE_BYTES - count, validImages ? &images : nullptr);
    if (imageBytes < 0 || static_cast<size_t>(count + imageBytes + 2) > RESPONSE_BYTES) {
      server.send(500, "text/plain", "Reader image evidence exceeds response bound");
      return;
    }
    count += imageBytes;
    const int paintPrefix =
        snprintf(body + count, RESPONSE_BYTES - count,
                 ",\"currentReaderFontPoints\":%u,\"paintDiagnosticsVersion\":1,\"paintDiagnostics\":",
                 static_cast<unsigned>(SETTINGS.fontPointSize));
    if (paintPrefix < 0 || static_cast<size_t>(count + paintPrefix) >= RESPONSE_BYTES) {
      server.send(500, "text/plain", "Reader paint evidence exceeds response bound");
      return;
    }
    count += paintPrefix;
    const int paintBytes = DevCapture::formatPaintDiagnostics(run, body + count, RESPONSE_BYTES - count);
    if (paintBytes < 0 || static_cast<size_t>(count + paintBytes + 2) > RESPONSE_BYTES) {
      server.send(500, "text/plain", "Reader paint evidence exceeds response bound");
      return;
    }
    count += paintBytes;
    const int libraryPrefix = snprintf(body + count, RESPONSE_BYTES - count, ",\"libraryTrialVersion\":1,\"library\":");
    if (libraryPrefix < 0 || static_cast<size_t>(count + libraryPrefix) >= RESPONSE_BYTES) {
      server.send(500, "text/plain", "Library evidence exceeds response bound");
      return;
    }
    count += libraryPrefix;
    const int libraryBytes = DevCapture::formatLibraryEvidence(run, body + count, RESPONSE_BYTES - count);
    if (libraryBytes < 0 || static_cast<size_t>(count + libraryBytes + 2) > RESPONSE_BYTES) {
      server.send(500, "text/plain", "Library evidence exceeds response bound");
      return;
    }
    count += libraryBytes;
    body[count++] = '}';
    body[count] = '\0';
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(static_cast<size_t>(count));
    server.send(200, "application/json", "");
    server.sendContent(body, static_cast<size_t>(count));
    return;
  }
  const String action = server.arg("action");
  if (action == "archive-failed-library") {
    const bool ready = server.method() == HTTP_POST && server.arg("backupConfirmed") == "true" &&
                       !(d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) &&
                       !(d.stream && d.stream->receiving());
    server.send(ready && DevCapture::archiveFailedLibrary(run) ? 204 : 409, "text/plain", "");
    return;
  }
  if (action == "library-walk") {
    handleLibraryAdmission(server, run);
    return;
  }
  DevCapture::ReaderAction selected = DevCapture::ReaderAction::Capture;
  if (action == "keyboard-remote")
    selected = DevCapture::ReaderAction::KeyboardRemote;
  else if (action == "seed")
    selected = DevCapture::ReaderAction::Seed;
  else if (action == "accept")
    selected = DevCapture::ReaderAction::Accept;
  else if (action == "advance")
    selected = DevCapture::ReaderAction::Advance;
  else if (action == "walk")
    selected = DevCapture::ReaderAction::Walk;
  else if (action.length()) {
    server.send(400, "text/plain", "Unknown reading action");
    return;
  }
  uint32_t pages = 0;
  const String pageArg = server.arg("pages");
  if (selected == DevCapture::ReaderAction::Walk) {
    if (!parseGeneration({pageArg.c_str(), pageArg.length()}, pages) || !DevCapture::validWalkPages(pages)) {
      server.send(400, "text/plain", "walk pages must be 1..128 including the first rendered page");
      return;
    }
  } else if (!pageArg.isEmpty()) {
    server.send(400, "text/plain", "pages is only supported for walk");
    return;
  }
  if (!DevCapture::requestReader(run, selected, pages)) {
    server.send(409, "text/plain", "Missing reader fixture or request could not be saved");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(202, "text/plain", "Reader capture scheduled; automatic Same Wi-Fi return");
  delay(750);
  ESP.restart();
}

void handleDevBleCycle(WebServer& server, const RouteDeps& d) {
  if (d.apMode || (d.host.httpUploadBusy && d.host.httpUploadBusy(d.host.self)) ||
      (d.stream && d.stream->receiving())) {
    server.send(409, "text/plain", "Requires idle Same Wi-Fi");
    return;
  }
  const String argument = server.arg("run");
  uint32_t run = 0;
  if (!parseGeneration(std::string_view(argument.c_str(), argument.length()), run) || !run) {
    server.send(400, "text/plain", "run must be a nonzero uint32");
    return;
  }
  using Pocket::NearbySync::DevSleepCycle::ReturnMode;
  const String sleep = server.arg("sleep");
  bool standbySupported = false;
#ifdef ENABLE_TERMINAL_BLE_STANDBY
  standbySupported = powerManager.bleStandbySupported();
#endif
  if ((sleep == "timer-home" && gpio.deviceIsX3()) ||
      (sleep != "" && sleep != "timer" && sleep != "timer-home" && sleep != "standby") ||
      ((sleep == "timer" || sleep == "timer-home") && !powerManager.devSleepTimerSupported()) ||
      (sleep == "standby" && !standbySupported)) {
    server.send(400, "text/plain", "Timer sleep requires X3 or an externally USB-powered X4");
    return;
  }
  const auto mode = sleep == "timer-home" ? ReturnMode::TimedHome
                    : sleep == "standby"  ? ReturnMode::AppStandby
                    : sleep == "timer"    ? ReturnMode::TimedDeepSleep
                                          : ReturnMode::Restart;
  uint32_t standbySeconds = 90;
  const String seconds = server.arg("standbySeconds");
  if ((!seconds.isEmpty() && !parseGeneration({seconds.c_str(), seconds.length()}, standbySeconds)) ||
      standbySeconds < 90 || standbySeconds > 1800 || (sleep != "standby" && !seconds.isEmpty())) {
    server.send(400, "text/plain", "standbySeconds requires standby and must be 90..1800");
    return;
  }
  const String delayed = server.arg("delayAdvertising");
  if (!delayed.isEmpty() && (delayed != "1" || sleep != "standby")) {
    server.send(400, "text/plain", "delayAdvertising requires standby and value 1");
    return;
  }
  const uint32_t advertisingDelayMs = delayed == "1" ? (standbySeconds + 16) * 1000 : 0;
  if (!Pocket::NearbySync::DevSleepCycle::request(run, mode, standbySeconds, advertisingDelayMs)) {
    server.send(503, "text/plain", "Could not verify the one-shot experiment request");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(202, "text/plain", "BLE sleep-path test scheduled; automatic Same Wi-Fi return");
  delay(750);
  ESP.restart();
}

void handleDevBleCycleResult(WebServer& server) {
  using namespace Pocket::NearbySync;
  // At most 224 B, request-local: alongside JSON encoding it would exceed the
  // stack-frame budget. No allocation is retained during BLE measurement.
  auto record = makeUniqueNoThrow<DevSleepCycle::Record>();
  if (!record) {
    server.send(503, "text/plain", "No result memory");
    return;
  }
  if (!DevSleepCycle::read(*record)) {
    server.send(404, "text/plain", "No verified cycle record");
    return;
  }
  JsonDocument doc;
  doc["run"] = record->run;
  doc["state"] = static_cast<uint32_t>(record->state);
  doc["returnMode"] = static_cast<uint32_t>(record->returnMode);
  doc["timerArmed"] = record->timerArmed != 0;
  doc["checkpoint"] = static_cast<uint32_t>(record->checkpoint);
  doc["batteryPercent"] = record->batteryPercent;
  doc["chargingAtCheckpoint"] = record->charging != 0;
  doc["standbyLimitMs"] = record->standbyLimitMs;
  doc["advertisingDelayMs"] = record->advertisingDelayMs;
  doc["advertisingStartedMs"] = record->advertisingStartedMs;
  doc["timerWake"] = powerManager.devWokeFromTimer();
  doc["usbPower"] = gpio.isUsbConnected();
  const auto& wake = DevCapture::wakeEvidence();
  doc["wakeCaptureRun"] = wake.run;
  doc["returnedHomeRun"] = DevCapture::homeRun(true);
  doc["wakeRefreshMs"] = wake.refreshMs;
  doc["wakeSkipped"] = wake.skipped;
  doc["lightSleeps"] = record->lightSleeps;
  doc["lightSleepMs"] = record->lightSleepMs;
  doc["standbyMs"] = record->standbyMs;
  doc["fromWifi"] = record->fromWifi != 0;
  doc["frameReleased"] = record->released != 0;
  doc["frameBytes"] = record->frameBytes;
  doc["beforeFree"] = record->beforeFree;
  doc["beforeBlock"] = record->beforeBlock;
  doc["afterFree"] = record->afterFree;
  doc["afterBlock"] = record->afterBlock;
  doc["statsValid"] = Stats::valid(record->result);
  const auto& result = record->result;
  doc["opened"] = result.opened - record->baseline.opened;
  doc["connections"] = result.connections - record->baseline.connections;
  doc["lists"] = result.lists - record->baseline.lists;
  doc["offers"] = result.offers - record->baseline.offers;
  doc["gate"] = Window::gateName(static_cast<Window::Gate>(result.lastGate));
  doc["close"] = Window::closeReasonName(static_cast<Window::CloseReason>(result.lastClose));
  doc["startFree"] = result.startFree;
  doc["startBlock"] = result.startBlock;
  doc["openFree"] = result.openFree;
  doc["openBlock"] = result.openBlock;
  doc["minFree"] = result.minFree;
  doc["minBlock"] = result.minBlock;
  doc["closedFree"] = result.closedFree;
  doc["closedBlock"] = result.closedBlock;
  String response;
  serializeJson(doc, response);
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", response);
}

// Keep JSON parsing and the checked lease record in separate C3 stack frames.
__attribute__((noinline)) PocketDaily::Boot::DevBootReturn readDevTransferMode(WebServer& server) {
  using PocketDaily::Boot::DevBootReturn;
  const String body = server.arg("plain");
  JsonDocument doc;
  if (body.length() > 128 || deserializeJson(doc, body) || !doc.is<JsonObject>() || doc.size() != 2 ||
      !doc["restartAcknowledged"].is<bool>() || !doc["restartAcknowledged"].as<bool>() ||
      !doc["mode"].is<const char*>()) {
    server.send(400, "text/plain", "Explicit saved-network maintenance restart required");
    return DevBootReturn::None;
  }
  const char* mode = doc["mode"].as<const char*>();
  if (strcmp(mode, "sync") == 0) return DevBootReturn::SyncSta;
  if (strcmp(mode, "file-transfer") == 0) return DevBootReturn::FileTransferSta;
  server.send(400, "text/plain", "Unsupported maintenance mode");
  return DevBootReturn::None;
}

__attribute__((noinline)) void handleDevTransferMode(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  using PocketDaily::Boot::DevBootReturn;
  if (d.apMode || (d.stream && d.stream->receiving())) {
    server.send(409, "text/plain", "Requires idle Same Wi-Fi");
    return;
  }
  const auto target = readDevTransferMode(server);
  if (target == DevBootReturn::None) return;
  PocketDaily::TrialLease::Record record;
  const auto* running = esp_ota_get_running_partition();
  if (!running ||
      (PocketDaily::TrialLease::read(record) &&
       !PocketDaily::TrialLease::allowsMaintenanceMode(record, running->address, target == DevBootReturn::SyncSta))) {
    server.send(409, "text/plain", "Pending trial permits only a preserved-slot Sync recovery restart");
    return;
  }
  if (!PocketDaily::Boot::requestDevStaReturn(target)) {
    server.send(422, "text/plain", "Failed maintenance return marker");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(202, "text/plain", "Maintenance return accepted; observe without replay");
  delay(750);
  ESP.restart();
}

__attribute__((noinline)) void appendTrialRecord(JsonDocument& doc, const PocketDaily::TrialLease::Record& record) {
  doc["surface"] = PocketDaily::TrialLease::surfaceName(record.surface);
  doc["surfaceFree"] = record.surfaceFree;
  doc["surfaceLargest"] = record.surfaceLargest;
  doc["preHttpFree"] = record.preHttpFree;
  doc["preHttpLargest"] = record.preHttpLargest;
  doc["readyFree"] = record.readyFree;
  doc["readyLargest"] = record.readyLargest;
  doc["run"] = record.run;
  doc["phase"] = static_cast<uint32_t>(record.phase);
  doc["seconds"] = record.seconds;
  doc["returnAddress"] = record.returnAddress;
  doc["trialAddress"] = record.trialAddress;
  doc["imageBytes"] = record.imageBytes;
  doc["returnAttempts"] = record.returnAttempts;
  doc["resetReason"] = record.resetReason;
  doc["wakeCause"] = record.wakeCause;
  doc["failure"] = static_cast<uint32_t>(record.failure);
  char hex[65];
  for (size_t i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", record.returnSHA256[i]);
  doc["returnSHA256"] = hex;
  for (size_t i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", record.trialSHA256[i]);
  doc["trialSHA256"] = hex;
}

__attribute__((noinline)) bool readTrialRecord(JsonDocument& doc) {
  PocketDaily::TrialLease::Record record;
  const bool present = PocketDaily::TrialLease::read(record);
  if (present) appendTrialRecord(doc, record);
  return present;
}

// Report actual device layout before deciding whether this trial contract fits.
// These are app-partition metadata only; no arbitrary flash or NVS export.
__attribute__((noinline)) void appendTrialLayout(JsonDocument& doc) {
  const auto* running = esp_ota_get_running_partition();
  const auto* next = esp_ota_get_next_update_partition(nullptr);
  if (running) {
    doc["runningAddress"] = running->address;
    doc["runningBytes"] = running->size;
  }
  if (next) {
    doc["nextAddress"] = next->address;
    doc["nextBytes"] = next->size;
  }
}

__attribute__((noinline)) void appendReaderWake(JsonObject result, uint32_t run) {
  PocketDaily::TrialWake::Record wake;
  if (PocketDaily::TrialReader::readWake(wake) && wake.run == run) {
    auto w = result["autoWake"].to<JsonObject>();
    w["schema"] = 1;
    w["stage"] = static_cast<uint32_t>(wake.stage);
    w["timeoutMs"] = wake.timeoutMs;
    w["idleMs"] = wake.idleMs;
    w["resetReason"] = wake.resetReason;
    w["wakeCause"] = wake.wakeCause;
    w["positionMatched"] = wake.positionMatched;
    w["pageAdvanced"] = wake.pageAdvanced;
  }
}

__attribute__((noinline)) void appendReaderTrial(JsonDocument& doc) {
  PocketDaily::TrialReader::Record reader;
  if (PocketDaily::TrialReader::read(reader)) {
    auto result = doc["reader"].to<JsonObject>();
    result["schema"] = 1;
    result["minFreeHeap"] = reader.minFreeHeap;
    result["minLargestBlock"] = reader.minLargestBlock;
    result["memorySamples"] = reader.memorySamples;
    result["renderMemorySamples"] = reader.renderMemorySamples;
    result["run"] = reader.run;
    result["stage"] = static_cast<uint32_t>(reader.stage);
    result["requested"] = reader.requested;
    result["rendered"] = reader.rendered;
    result["spine"] = reader.spine;
    result["page"] = reader.page;
    result["reopened"] = reader.reopened;
    result["missingObserved"] = reader.missingObserved;
    result["recovered"] = reader.recovered;
    appendReaderWake(result, reader.run);
  }
}

#ifdef ENABLE_RTC_PROBE_ARENA
__attribute__((noinline)) void appendRTCProbe(JsonDocument& doc) {
  auto arena = doc["rtcProbe"].to<JsonObject>();
  arena["version"] = 1;
  arena["start"] = reinterpret_cast<uintptr_t>(_rtc_probe_start);
  arena["end"] = reinterpret_cast<uintptr_t>(_rtc_probe_end);
  arena["heapReservationEnd"] = reinterpret_cast<uintptr_t>(_rtc_force_slow_end);
  arena["traceAddress"] = PocketDaily::RTCProbe::TRACE_ADDRESS;
  arena["heapIntegrity"] = heap_caps_check_integrity_all(false);
  arena["rtcHeapFree"] = heap_caps_get_free_size(MALLOC_CAP_RTCRAM);
  PocketDaily::TrialLease::Record lease;
  const auto* trace = reinterpret_cast<const volatile uint32_t*>(PocketDaily::RTCProbe::TRACE_ADDRESS);
  if (PocketDaily::TrialLease::read(lease) && trace[0] == 0x50445731 && trace[1] == lease.run) {
    auto values = arena["trace"].to<JsonArray>();
    for (size_t i = 0; i < 32; ++i) values.add(static_cast<uint32_t>(trace[i]));
  }
}
#endif

__attribute__((noinline)) void handleDevTrialStatus(WebServer& server) {
  JsonDocument doc;
  doc["schema"] = 4;
  doc["capability"] = PocketDaily::TrialLease::kCapability;
  doc["present"] = readTrialRecord(doc);
  appendTrialLayout(doc);
  appendReaderTrial(doc);
#ifdef ENABLE_RTC_PROBE_ARENA
  appendRTCProbe(doc);
#endif
  String body;
  serializeJson(doc, body);
  server.send(200, "application/json", body);
}

// Explicit developer transaction only. Production contains the inactive boot
// consumer, but this provision/install/status surface is compiled out there.
__attribute__((noinline)) void handleDevTrialImage(WebServer& server, const RouteDeps& d) {
  namespace Lease = PocketDaily::TrialLease;
  uint64_t offset = 0;
  const String text = server.arg("imageOffset");
  const auto* part = esp_ota_get_running_partition();
  if (d.apMode || (d.stream && d.stream->receiving()) || !part ||
      (part->size != Lease::kSlotSize && part->size != Lease::kX3SlotSize) ||
      !parseByteCount({text.c_str(), text.length()}, offset) || offset >= part->size) {
    server.send(400, "text/plain", "Expected one bounded current-image offset on idle Same Wi-Fi");
    return;
  }
  const size_t count = std::min(static_cast<size_t>(part->size - offset), firmware_flash::STAGING_BUFFER_BYTES);
  auto* bytes = firmware_flash::sharedStagingBuffer();
  if (esp_partition_read(part, offset, bytes, count) != ESP_OK) {
    server.send(500, "text/plain", "Could not read current firmware image");
    return;
  }
  server.client().setTimeout(DIAGNOSTIC_SEND_TIMEOUT_MS);
  feedLoopWDT();
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(count);
  server.send(200, "application/octet-stream", "");
  server.sendContent(reinterpret_cast<const char*>(bytes), count);
  feedLoopWDT();
  return;
}

__attribute__((noinline)) void installDevTrial(WebServer& server, const JsonDocument& doc) {
  namespace Lease = PocketDaily::TrialLease;
  const uint32_t run = doc["run"].as<uint32_t>();
  const auto* destination = esp_ota_get_next_update_partition(nullptr);
  const bool reader = !doc["readerPages"].isNull();
  if (reader &&
      !PocketDaily::TrialReader::prepare(run, doc["readerPages"].as<uint32_t>(), doc["readerBytes"].as<uint32_t>(),
                                         doc["readerSHA256"].as<const char*>(), doc["readerAutoWake"] | false)) {
    server.send(422, "text/plain", "Owned reader fixture preparation refused");
    return;
  }
  if (!destination ||
      firmware_flash::validateImageFile("/update.bin", destination->size) != firmware_flash::Result::OK ||
      !Lease::prepare(run, doc["seconds"].as<uint32_t>(), doc["imageSHA256"].as<const char*>(),
                      doc["returnSHA256"].as<const char*>(), Lease::surfaceFromName(doc["surface"] | "sync"))) {
    if (reader) PocketDaily::TrialReader::clear(run);
    server.send(422, "text/plain", "Trial preparation refused; preserve evidence before another request");
    return;
  }
  if (!PocketDaily::Boot::requestDevSyncSta()) {
    Lease::cancelPrepared(run);
    server.send(503, "text/plain", "Trial return marker failed; firmware was not installed");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(202, "text/plain", "Explicit firmware trial accepted; observe without replay");
  delay(750);
  const auto result = firmware_flash::flashFromSdPath("/update.bin", nullptr, nullptr, true);
  if (result != firmware_flash::Result::OK || !Lease::verifyDestination()) {
    // A failed image is never booted; restore the current selector if the
    // generic flasher had already selected its destination.
    ota_boot::switchTo(esp_ota_get_running_partition());
    Lease::cancelPrepared(run);
    return;
  }
  ESP.restart();
}

__attribute__((noinline)) void mutateDevTrial(WebServer& server) {
  namespace Lease = PocketDaily::TrialLease;
  const String body = server.arg("plain");
  JsonDocument doc;
  if (body.length() > 512 || deserializeJson(doc, body) || !doc.is<JsonObject>() || !doc["run"].is<uint32_t>() ||
      !doc["backupAcknowledged"].is<bool>() || !doc["backupAcknowledged"].as<bool>()) {
    server.send(400, "text/plain", "Explicit trial and backup acknowledgement required");
    return;
  }
  const uint32_t run = doc["run"].as<uint32_t>();
  if (server.method() == HTTP_DELETE) {
    PocketDaily::TrialReader::Record reader;
    if (doc.size() != 2 || (PocketDaily::TrialReader::read(reader) && !PocketDaily::TrialReader::clear(run)) ||
        !Lease::clear(run)) {
      server.send(409, "text/plain", "Only the matching terminal trial can be cleared");
      return;
    }
    server.send(200, "text/plain", "Trial record cleared");
    return;
  }
  const bool autoWake = doc.size() == 10 && doc["readerAutoWake"].is<bool>() && doc["readerAutoWake"].as<bool>();
  const bool reader = (doc.size() == 9 || autoWake) && doc["readerPages"].is<uint32_t>() &&
                      doc["readerBytes"].is<uint32_t>() && doc["readerSHA256"].is<const char*>();
  const bool surface = doc.size() == 7 && doc["surface"].is<const char*>() &&
                       Lease::surfaceFromName(doc["surface"].as<const char*>()) != Lease::Surface::None;
  const uint32_t limit = surface ? Lease::durationLimit(Lease::surfaceFromName(doc["surface"].as<const char*>())) : 180;
  if ((autoWake && doc["seconds"].as<uint32_t>() != 360) || (!autoWake && doc["seconds"].as<uint32_t>() > limit) ||
      (!reader && !surface && doc.size() != 6) || !doc["seconds"].is<uint32_t>() ||
      !doc["imageSHA256"].is<const char*>() || !doc["returnSHA256"].is<const char*>() ||
      !doc["installAcknowledged"].is<bool>() || !doc["installAcknowledged"].as<bool>()) {
    server.send(400, "text/plain", "Explicit bounded installation acknowledgement required");
    return;
  }
  installDevTrial(server, doc);
}

void handleDevTrial(WebServer& server, const RouteDeps& d) {
  char identity[9];
  if (!admitContentOperation(server, d, identity)) return;
  if (server.method() == HTTP_GET) {
    if (server.hasArg("imageOffset"))
      handleDevTrialImage(server, d);
    else
      handleDevTrialStatus(server);
    return;
  }
  if (d.apMode || (d.stream && d.stream->receiving())) {
    server.send(409, "text/plain", "Firmware trial requires idle Same Wi-Fi");
    return;
  }
  mutateDevTrial(server);
}

// Developer builds only. Validates and flashes the staged /update.bin, then
// reboots; a one-shot marker makes the next boot rejoin the saved STA network.
// Missing credentials fall back to the normal Wi-Fi chooser. The response is sent before
// flashing because the loop blocks for the erase/write and ends in a chip
// restart.
void handleDevFlash(WebServer& server, const RouteDeps& d) {
  PocketDaily::TrialLease::Record lease;
  if (PocketDaily::TrialLease::read(lease) && PocketDaily::TrialLease::pending(lease.phase)) {
    server.send(409, "text/plain", "A firmware trial is pending; preserve its evidence");
    return;
  }
  HalSystem::setCrashBreadcrumb("dev:remote-flash");
  // Allowed on the reader's own hotspot too: when the STA path is the thing
  // being repaired, the dedicated AP link is the delivery route (and it has
  // no router in the path). Still a dev-build-only endpoint.
  if (!Storage.exists("/update.bin")) {
    server.send(404, "text/plain", "No /update.bin staged on the reader");
    return;
  }
  const esp_partition_t* dest = esp_ota_get_next_update_partition(nullptr);
  if (!dest) {
    server.send(500, "text/plain", "No OTA partition available");
    return;
  }
  if (firmware_flash::validateImageFile("/update.bin", dest->size) != firmware_flash::Result::OK) {
    server.send(422, "text/plain", "Staged /update.bin failed image validation");
    return;
  }
  const char returnMode = PocketDaily::Boot::devBootMarker(d.profile, d.apMode);
  bool saved = false;
  {
    HalFile marker;
    if (Storage.openFileForWrite("DEV", PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER, marker) && marker) {
      saved = marker.write(reinterpret_cast<const uint8_t*>(&returnMode), 1) == 1;
    }
  }
  {
    HalFile marker = Storage.open(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER);
    char actual = 0;
    saved = saved && marker && marker.size() == 1 && marker.read(&actual, 1) == 1 && actual == returnMode;
  }
  if (!saved) {
    Storage.remove(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER);
    server.send(503, "text/plain", "Could not verify update return mode; firmware was not flashed");
    return;
  }
  server.sendHeader("Connection", "close");
  server.send(200, "text/plain", "Flashing /update.bin (dev build). Reader will return to its transfer mode.");
  delay(750);  // Put the response on the wire before the loop disappears.
  if (firmware_flash::flashFromSdPath("/update.bin", nullptr, nullptr, true) != firmware_flash::Result::OK) {
    LOG_ERR("WEB", "Dev remote flash failed; staying up");
    Storage.remove(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER);
    return;
  }
  ESP.restart();
}
#endif

}  // namespace

// One route definition shared by the legacy WebServer registry and the
// allocation-free Sync dispatcher. Captures are request-local on Sync; no
// std::function conversion or SDK Uri clone is constructed on that path.
template <typename Routes>
void configurePocketRoutes(Routes& routes, WebServer& server, const RouteDeps& d) {
  // Preparation verifies staged bytes and may reuse verified published assets.
  routes.on("/api/pocket/v1/content/prepare", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handlePrepareContent(*server, *deps);
  });
  routes.on("/api/pocket/v1/content/state", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    handleContentState(*server, *deps);
  });
  routes.on("/api/pocket/v1/content/file", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    handleContentFile(*server, *deps);
  });
  routes.on("/api/pocket/v1/content/activate", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleActivateContent(*server, *deps);
  });
  if (d.presentation.prepare && d.presentation.state) {
    routes.on("/api/pocket/v1/content/present", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handlePresentation(*server, *deps, true);
    });
    routes.on("/api/pocket/v1/content/presentation", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handlePresentation(*server, *deps, false);
    });
    routes.on("/api/pocket/v1/display", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleDisplay(*server, *deps);
    });
  }
  // Home / Daily Brief share the content slot; Sync profiles only.
  if (isSyncProfile(d.profile) && d.screen.enqueue && d.screen.state && d.screen.busy) {
    routes.on("/api/pocket/v1/reading-shelf", HTTP_GET,
              [server = &server, deps = &d] { handleReadingShelf(*server, *deps, false); });
    routes.on("/api/pocket/v1/reading-shelf", HTTP_POST,
              [server = &server, deps = &d] { handleReadingShelf(*server, *deps, true); });
    routes.on("/api/pocket/v1/agenda", HTTP_GET,
              [server = &server, deps = &d] { handleAgenda(*server, *deps, false); });
    routes.on("/api/pocket/v1/agenda", HTTP_POST,
              [server = &server, deps = &d] { handleAgenda(*server, *deps, true); });
    routes.on("/api/pocket/v1/layout-cover", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleLayoutCover(*server, *deps);
    });
    if (d.screen.layoutInputs)
      routes.on("/api/pocket/v1/layout-inputs", HTTP_GET, [server = &server, deps = &d] {
        note(*deps);
        handleLayoutInputs(*server, *deps);
      });
    routes.on("/api/pocket/v1/screen/present", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handleScreenPresentation(*server, *deps, true);
    });
    routes.on("/api/pocket/v1/screen/presentation", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleScreenPresentation(*server, *deps, false);
    });
  }
  if (isSyncProfile(d.profile)) {
    if (HalClock::supportsCompanionTime())
      routes.on("/api/pocket/v1/clock", HTTP_POST, [server = &server, deps = &d] {
        note(*deps);
        handleDeskClockSync(*server, *deps);
      });
    routes.on("/api/pocket/v1/wifi/setup", HTTP_POST, [server = &server, deps = &d] {
      char deviceId[9];
      const String claimed = server->arg("deviceID");
      if (!admitOperationFor(*server, *deps, deviceId, claimed.c_str())) return;
      if (server->hasArg("plain") && server->arg("plain").length()) {
        server->send(400, "text/plain", "No credentials accepted over HTTP");
        return;
      }
      Pocket::NearbySync::WifiSetup::prepareBluetooth();
      server->sendHeader("Cache-Control", "no-store");
      server->send(200, "application/json", "{\"bluetooth\":true}");
    });
    routes.on("/api/pocket/v1/session/end", HTTP_POST,
              [server = &server, deps = &d] { handleSessionEnd(*server, *deps); });
  }
  // Diagnostics is available in every profile so a phone can retrieve the
  // previous panic after the reader has recovered, without exposing arbitrary
  // hidden files or requiring the SD card to be removed.
  routes.on("/api/pocket/v1/crash-report", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    handleCrashReport(*server);
  });

  routes.on("/api/pocket/v1/transfer", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleTransferControl(*server, *deps);
  });
  routes.on("/api/pocket/v1/publication", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleCommitUpload(*server, *deps, true);
  });
  routes.on("/api/pocket/v1/commit", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleCommitUpload(*server, *deps);
  });

  if (isSyncProfile(d.profile)) {
    routes.on("/api/pocket/v1/files", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleReaderFiles(*server, *deps, ReaderFileAction::List);
    });
    routes.on("/api/pocket/v1/files", HTTP_DELETE, [server = &server, deps = &d] {
      note(*deps);
      handleReaderFiles(*server, *deps, ReaderFileAction::Remove);
    });
    routes.on("/api/pocket/v1/files/move", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handleReaderFileMove(*server, *deps);
    });
    routes.on("/api/pocket/v1/files/content", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleReaderFileContent(*server, *deps);
    });
    routes.on("/api/pocket/v1/storage", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleReaderFiles(*server, *deps, ReaderFileAction::Space);
    });
    routes.on("/api/pocket/v1/profile", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleGetProfile(*server, *deps);
    });
    routes.on("/api/pocket/v1/profile", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handlePostProfile(*server, *deps);
    });
    routes.on("/api/pocket/v1/glance", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handlePostGlance(*server, *deps);
    });
    routes.on("/api/pocket/v1/reading", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleReadingList(*server, *deps);
    });
    routes.on("/api/pocket/v1/reading", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handleReadingOffer(*server, *deps);
    });
#ifdef POCKET_READER_TOOLS
    if (d.profile == Profile::POCKET_SYNC) {
      routes.on("/api/pocket/v1/clippings", HTTP_GET, [server = &server, deps = &d] {
        note(*deps);
        handleGetClippings(*server, *deps);
      });
      routes.on("/api/pocket/v1/clippings/delete", HTTP_POST, [server = &server, deps = &d] {
        note(*deps);
        handleDeleteClipping(*server, *deps);
      });
      routes.on("/api/pocket/v1/reading-log", HTTP_GET, [server = &server, deps = &d] {
        note(*deps);
        handleReadingLog(*server, *deps);
      });
      routes.on("/api/pocket/v1/dictionary", HTTP_POST, [server = &server, deps = &d] {
        note(*deps);
        handleDictionary(*server, *deps);
      });
      routes.on("/api/pocket/v1/ai/pending", HTTP_GET, [server = &server, deps = &d] {
        note(*deps);
        handleGetAiPending(*server, *deps);
      });
#if FREEINK_DEVICE_STICKY
      routes.on("/api/pocket/v1/ai/audio", HTTP_GET, [server = &server, deps = &d] {
        note(*deps);
        handleGetAiAudio(*server, *deps);
      });
#endif
      routes.on("/api/pocket/v1/ai/answer", HTTP_POST, [server = &server, deps = &d] {
        note(*deps);
        handlePostAiAnswer(*server, *deps);
      });
    }
#endif
  }
  if (d.profile == Profile::POCKET_SYNC || d.profile == Profile::COMPANION) {
    routes.on("/api/pocket/v1/preferences", HTTP_GET, [server = &server, deps = &d] {
      note(*deps);
      handleGetPreferences(*server);
    });
    routes.on("/api/pocket/v1/preferences", HTTP_POST, [server = &server, deps = &d] {
      note(*deps);
      handlePostPreferences(*server, *deps);
    });
  }
#if POCKET_HEAP_MAP_ENABLED
  // HN-2 evidence part 2: per-task stack high-water marks. Safe API per task
  // (no scheduler suspension, unlike uxTaskGetSystemState which hung).
  routes.on("/api/pocket/v1/dev/stack-report", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    char report[640];
    const size_t n = PocketDaily::StackReport::render(report, sizeof(report));
    server->send(200, "text/plain; charset=utf-8", n ? String(report) : "unavailable");
  });
  // HN-2 evidence: caps-only, fixed small response. The fuller map hung the
  // request on the loaded X3 (uxTaskGetSystemState suspends every task; the
  // chunked variant never answered). Three numbers per capability survive
  // any fragmentation.
  routes.on("/api/pocket/v1/dev/heap-map", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    char map[256];
    const size_t n = PocketDaily::HeapMap::renderCaps(map, sizeof(map));
    server->send(200, "text/plain; charset=utf-8", n ? String(map) : "unavailable");
  });
#endif
#ifdef ENABLE_DEV_REMOTE_FLASH
  // Developer builds only: flash the staged /update.bin over the LAN so
  // iteration does not walk the on-device Settings menus. Absent from
  // gh_release builds by build flag, not by request filtering.
  routes.on("/api/pocket/v1/dev/wake-clock", HTTP_POST, [server = &server, deps = &d] {
    char identity[9];
    if (!admitContentOperation(*server, *deps, identity)) return;
    server->send(PocketDaily::WakeClockTrace::arm() ? 204 : 500);
  });
  routes.on("/api/pocket/v1/dev/wake-clock", HTTP_GET, [server = &server, deps = &d] {
    char identity[9];
    if (!admitContentOperation(*server, *deps, identity)) return;
    if (server->hasArg("rtc")) {
      tm local{};
      const time_t epoch = halClock.localTime(local) ? mktime(&local) : 0;
      server->send(200, "text/plain", String(static_cast<unsigned long>(epoch)));
      return;
    }
    server->send(200, "text/plain", PocketDaily::WakeClockTrace::report(server->hasArg("autoWifi")));
  });
  routes.on("/api/pocket/v1/dev/button-trace", HTTP_POST, [server = &server, deps = &d] {
    char identity[9];
    if (!admitContentOperation(*server, *deps, identity)) return;
    if (!gpio.deviceIsX3()) {
      server->send(409, "text/plain", "Requires X3");
      return;
    }
    const auto op = server->arg("op");
    if (op == "start" || op == "start-boot")
      DevButtonTrace::start(op == "start-boot");
    else if (op == "stop")
      DevButtonTrace::stop();
    else if (op == "clear")
      DevButtonTrace::clear();
    else {
      server->send(400, "text/plain", "Unknown operation");
      return;
    }
    server->send(204);
  });
  routes.on("/api/pocket/v1/dev/button-trace", HTTP_GET, [server = &server, deps = &d] {
    char identity[9];
    if (!admitContentOperation(*server, *deps, identity)) return;
    char line[120];
    snprintf(line, sizeof(line),
             "active count full homeGapMs readerGapMs\n%u %u %u %lu %lu\nms surface action raw held\n",
             DevButtonTrace::active(), DevButtonTrace::count(), DevButtonTrace::full(),
             static_cast<unsigned long>(DevButtonTrace::maxGap(DevButtonTrace::Home)),
             static_cast<unsigned long>(DevButtonTrace::maxGap(DevButtonTrace::Reader)));
    server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    server->send(200, "text/plain", "");
    server->sendContent(line);
    for (unsigned i = 0; i < DevButtonTrace::count(); ++i) {
      const auto e = DevButtonTrace::event(i);
      snprintf(line, sizeof(line), "%lu %u %u %u %u\n", static_cast<unsigned long>(e.ms), e.surface, e.action, e.raw,
               e.held);
      server->sendContent(line);
    }
    server->sendContent("");
  });
  routes.on("/api/pocket/v1/dev/transfer-stats", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    if (!deps->stream || deps->stream->receiving()) {
      server->send(409, "text/plain", "Transfer statistics available after receiving ends");
      return;
    }
    // Same activity loop owns the stream and HTTP, so the completed record
    // cannot change while these small chunks are serialized.
    char chunk[224];
    server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    server->send(200, "application/json", "");
    for (unsigned section = 0; section < 3; ++section) {
      const size_t count = deps->stream->metrics().format(chunk, sizeof(chunk), section);
      if (!count) break;
      server->sendContent(chunk, count);
    }
    server->sendContent("");
  });
  // Developer evidence: TCP PCB states and Sync TIME_WAIT releases. Heap is
  // sampled first so this response's own buffers are not counted.
  routes.on("/api/pocket/v1/dev/tcp", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    const auto heap = ESP.getFreeHeap();
    const auto block = ESP.getMaxAllocHeap();
    char census[160];
    if (!renderTcpCensus(census, sizeof(census))) census[0] = '\0';
    const auto purged = deps->timeWaitPurged ? deps->timeWaitPurged(deps->host.self) : 0u;
    char line[240];
    snprintf(line, sizeof(line), "heap=%u block=%u timeWaitPurged=%u %s\n", static_cast<unsigned>(heap),
             static_cast<unsigned>(block), static_cast<unsigned>(purged), census);
    server->send(200, "text/plain", line);
  });
  routes.on("/api/pocket/v1/dev/empty-articles", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    char identity[9];
    if (!admitContentOperation(*server, *deps, identity)) return;
    uint32_t run = 0;
    const String runArg = server->arg("run");
    if (!parseGeneration({runArg.c_str(), runArg.length()}, run) || !run) {
      server->send(400, "text/plain", "run must be a nonzero uint32");
      return;
    }
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      server->send(409, "text/plain", "Reader is drawing; directory unchanged");
      return;
    }
    const int status = removeEmptyArticles(Storage);
    lock.unlock();
    server->send(status, "text/plain", status == 204 ? "" : "Empty Articles recovery was not performed");
  });
  routes.on("/api/pocket/v1/dev/fresh-start", HTTP_POST,
            [server = &server, deps = &d] { handleDevFreshStart(*server, *deps); });
  routes.on("/api/pocket/v1/dev/transfer-mode", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleDevTransferMode(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/trial-lease", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    handleDevTrial(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/trial-lease", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleDevTrial(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/trial-lease", HTTP_DELETE, [server = &server, deps = &d] {
    note(*deps);
    handleDevTrial(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/flash", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleDevFlash(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/build-failure", HTTP_GET,
            [server = &server, deps = &d] { handleDevBuildFailure(*server, *deps); });
  for (const auto method : {HTTP_POST, HTTP_GET, HTTP_DELETE}) {
    routes.on("/api/pocket/v1/dev/reader-capture", method,
              [server = &server, deps = &d] { handleDevReaderCapture(*server, *deps); });
  }
  for (const auto method : {HTTP_POST, HTTP_GET}) {
    routes.on("/api/pocket/v1/dev/network-fault", method, [server = &server, deps = &d] {
      char deviceId[9];
      if (!admitContentOperation(*server, *deps, deviceId)) return;
      if (deps->apMode) {
        server->send(409, "text/plain", "Same Wi-Fi required");
        return;
      }
      if (server->method() == HTTP_POST) {
        uint32_t run = 0, size = 0;
        const String runArg = server->arg("run"), sizeArg = server->arg("size"), point = server->arg("point");
        if (!parseGeneration({runArg.c_str(), runArg.length()}, run) ||
            !parseGeneration({sizeArg.c_str(), sizeArg.length()}, size) ||
            (point != "receiving" && point != "published")) {
          server->send(400, "text/plain", "Invalid network fault trial");
          return;
        }
        if (!deps->stream || deps->stream->transferActive() ||
            !DevNetworkFault::arm(
                run, size,
                point == "receiving" ? DevNetworkFault::Point::Receiving : DevNetworkFault::Point::Published)) {
          server->send(409, "text/plain", "Trial cannot be armed");
          return;
        }
      }
      const auto& trial = DevNetworkFault::evidence();
      JsonDocument doc;
      doc["run"] = trial.run;
      doc["state"] = static_cast<unsigned>(trial.state);
      doc["point"] = trial.point == DevNetworkFault::Point::Receiving ? "receiving" : "published";
      doc["size"] = trial.size;
      doc["bytes"] = trial.bytes;
      doc["sawOffline"] = trial.sawOffline;
      doc["publications"] = trial.publications;
      doc["resumed"] = deps->stream ? deps->stream->metrics().resumed : 0;
      doc["outageMs"] = trial.restoredAt ? trial.restoredAt - trial.droppedAt : 0;
      String response;
      serializeJson(doc, response);
      server->send(200, "application/json", response);
    });
  }
  routes.on("/api/pocket/v1/dev/ble-cycle", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    handleDevBleCycle(*server, *deps);
  });
  routes.on("/api/pocket/v1/dev/ble-cycle", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    handleDevBleCycleResult(*server);
  });
  for (const auto method : {HTTP_POST, HTTP_GET, HTTP_DELETE}) {
    routes.on("/api/pocket/v1/dev/screen-capture", method, [server = &server, deps = &d] {
      note(*deps);
      handleDevScreenCapture(*server, *deps);
    });
  }
  // Developer builds only: force one repaint (live-frame debugging).
  routes.on("/api/pocket/v1/dev/render", HTTP_POST, [server = &server, deps = &d] {
    note(*deps);
    DEV_TRACE(PocketDaily::DevTrace::RENDER_REQ);
    repaint(*deps);
    server->send(204, "text/plain", "");
  });

#endif
#ifdef ENABLE_DEV_NETWORK_DIAGNOSTICS
  // Explicit diagnostics builds only: network stability post-mortem log
  // (docs/network-stability-analysis.md). Readable after the radio died.
  routes.on("/api/pocket/v1/dev/net-health", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    static char tail[4096];
    const size_t n = PocketDaily::NetHealth::tail(tail, sizeof(tail));
    server->send(200, "text/plain; charset=utf-8", n ? String(tail) : "no net-health log yet");
  });
  // Developer builds only: dump the live-studio trace ring (text lines
  // "ms tag aux"), oldest first. A gap between heartbeats is the stall.
  routes.on("/api/pocket/v1/dev/live-debug", HTTP_GET, [server = &server, deps = &d] {
    note(*deps);
    server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    server->send(200, "text/plain", "");
    static const char* names[] = {"HEARTBEAT",    "RENDER_START", "RENDER_DONE", "CAPTURE_ENTER", "CAPTURE_WRITE",
                                  "CAPTURE_DONE", "SEND_START",   "SEND_DONE",   "RENDER_REQ",    "TICK"};
    const size_t next = PocketDaily::DevTrace::gNext.load();
    char line[48];
    for (size_t k = 0; k < PocketDaily::DevTrace::CAPACITY; k++) {
      const auto& e = PocketDaily::DevTrace::gEntries[(next + k) % PocketDaily::DevTrace::CAPACITY];
      if (e.tag == 0 && e.ms == 0) continue;
      snprintf(line, sizeof(line), "%lu %s %u", static_cast<unsigned long>(e.ms),
               e.tag < sizeof(names) / sizeof(names[0]) ? names[e.tag] : "?", e.aux);
      server->sendContent(line);
      server->sendContent("\n");
    }
    server->sendContent("");
  });
#endif
}

void registerPocketRoutes(WebServer& server, const RouteDeps& d) {
  if (!isSyncProfile(d.profile)) configurePocketRoutes(server, server, d);
}

bool dispatchPocketRoute(WebServer& server, const RouteDeps& d) {
  if (!isSyncProfile(d.profile)) return false;
  // SDK uri() returns a String by value. Keep this single request-scoped copy
  // alive while the dispatcher borrows it; never retain it across requests.
  const String path = server.uri();
  ExactRouteDispatch routes({path.c_str(), path.length()}, server.method());
  configurePocketRoutes(routes, server, d);
  return routes.handled();
}

}  // namespace PocketDaily::Web
