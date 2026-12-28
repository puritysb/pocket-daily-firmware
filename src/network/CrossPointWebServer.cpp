#include "CrossPointWebServer.h"

#include <ArduinoJson.h>
#include <BoardConfig.h>
#include <FsHelpers.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cctype>
#include <cerrno>

#include "BoundedFileDownload.h"
#include "BoundedJsonWriter.h"
#include "CrossPointSettings.h"
#include "FirmwareFlasher.h"
#include "FontInstaller.h"
#include "OpdsServerStore.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"
#include "WebDAVHandler.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"
#include "html/FilesPageHtml.generated.h"
#include "html/FontsPageHtml.generated.h"
#include "html/HomePageHtml.generated.h"
#include "html/SettingsPageHtml.generated.h"
#include "html/js/jszip_minJs.generated.h"
#include "pocket_daily/ContentPathPolicy.h"
#include "pocket_daily/boot/TrialLease.h"
#include "pocket_daily/direct_session.h"
#include "pocket_daily/live_studio/DevTrace.h"
#include "pocket_daily/upload_stream_protocol.h"
#include "pocket_daily/web/PreferencesUpdate.h"
#include "util/BookCacheUtils.h"
#include "util/FirmwareIdentity.h"
#include "util/TaskWatchdog.h"

namespace {
// Folders/files to hide from the web interface file browser
// Note: Items starting with "." are automatically hidden
// pocket-daily holds the firmware's Home cards, their staging area and the learning pack.
constexpr const char* HIDDEN_ITEMS[] = {"System Volume Information", "XTCache", "pocket-daily"};

// Separate the per-entry formatting frame from the request's file/client owners.
__attribute__((noinline)) bool writeListingEntry(bounded_http::JsonWriter& writer, HalFile& entry,
                                                 std::string_view name, bool first) {
  const bool directory = entry.isDirectory();
  return (first || writer.append(",")) && writer.append("{\"name\":") && writer.quoted(name) &&
         writer.append(",\"size\":") && writer.number(directory ? 0 : entry.fileSize64()) &&
         writer.append(",\"isDirectory\":") && writer.append(directory ? "true" : "false") &&
         writer.append(",\"isEpub\":") &&
         writer.append(!directory && FsHelpers::hasEpubExtension(name) ? "true" : "false") && writer.append("}");
}

#ifdef ENABLE_DEV_REMOTE_FLASH
// User-requested diagnostic counters only: no file names, IDs or payloads.
struct DownloadTrace {
  uint32_t phase = 0, readCalls = 0, sendCalls = 0, zeros = 0, lastRead = 0;
  uint32_t started = 0, elapsed = 0, result = 0;
  uint64_t body = 0;
} downloadTrace;
#endif

// Both file names and HTTP headers use the existing 4KiB main-task staging
// buffer. No new heap allocation or persistent buffer is added for downloads.
__attribute__((noinline)) size_t fileDownloadHeader(HalFile& file, uint8_t* buffer, bool epub, uint64_t bytes,
                                                    const char* version) {
  char name[128]{};
  file.getName(name, sizeof(name));
  return bounded_http::downloadHeader(buffer, firmware_flash::STAGING_BUFFER_BYTES, name, epub, bytes, version);
}
__attribute__((noinline)) bool sendFileDownload(HalFile& file, NetworkClient& client, bool epub, const char* version) {
  struct Context {
    HalFile* file;
    int descriptor;
  } context{&file, client.fd()};
#ifdef ENABLE_DEV_REMOTE_FLASH
  downloadTrace = {};
  downloadTrace.started = millis();
  downloadTrace.phase = 1;
#endif
  const bounded_http::DownloadIO io{
      &context,
      [](void* raw, const uint8_t* bytes, size_t count) -> int {
#ifdef ENABLE_DEV_REMOTE_FLASH
        downloadTrace.phase = 2;
        ++downloadTrace.sendCalls;
#endif
        // lwIP writability includes its send low-water mark. Do not
        // saturate the packet queue by repeatedly calling send(EAGAIN).
        auto* context = static_cast<Context*>(raw);
        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(context->descriptor, &writable);
        timeval wait{0, 20000};
        const int ready = ::select(context->descriptor + 1, nullptr, &writable, nullptr, &wait);
        if (ready == 0 || (ready < 0 && errno == EINTR)) {
#ifdef ENABLE_DEV_REMOTE_FLASH
          ++downloadTrace.zeros;
#endif
          return 0;
        }
        if (ready < 0) return -1;
        const int sent = ::send(static_cast<Context*>(raw)->descriptor, bytes, count, MSG_DONTWAIT);
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) ++downloadTrace.zeros;
#endif
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        return sent > 0 ? sent : -1;
      },
      [](void* raw, uint8_t* bytes, size_t count) -> int {
#ifdef ENABLE_DEV_REMOTE_FLASH
        downloadTrace.phase = 3;
        ++downloadTrace.readCalls;
#endif
        const int got = static_cast<Context*>(raw)->file->read(bytes, count);
#ifdef ENABLE_DEV_REMOTE_FLASH
        downloadTrace.phase = 4;
        downloadTrace.lastRead = got > 0 ? static_cast<uint32_t>(got) : 0;
#endif
        return got;
      },
      []() -> uint32_t { return millis(); },
      []() {
        resetTaskWatchdogIfSubscribed();
        delay(2);
      }};
  static_assert(CONFIG_LWIP_TCP_MSS <= firmware_flash::STAGING_BUFFER_BYTES);
  // The SDK otherwise permits a long close wait when no FIN segment can be
  // allocated. This per-socket timeout also bounds that low-memory close path.
  timeval closeBudget{1, 0};
  if (::setsockopt(context.descriptor, SOL_SOCKET, SO_SNDTIMEO, &closeBudget, sizeof(closeBudget)) != 0) {
    LOG_ERR("WEB", "Could not configure download close budget");
    client.stop();
    return false;
  }
  const uint64_t bytes = file.fileSize64();
  bounded_http::FileDownload writer(io, bounded_http::downloadBudgetMs(bytes), 5000, CONFIG_LWIP_TCP_MSS);
  auto* buffer = firmware_flash::sharedStagingBuffer();
  const size_t header = fileDownloadHeader(file, buffer, epub, bytes, version);
  client.setNoDelay(true);
  const bool ok = header && writer.write(buffer, header) && writer.copy(bytes, buffer, CONFIG_LWIP_TCP_MSS);
#ifdef ENABLE_DEV_REMOTE_FLASH
  downloadTrace.phase = 5;
  downloadTrace.result = static_cast<uint32_t>(writer.status());
  downloadTrace.body = writer.bodyBytes();
  downloadTrace.elapsed = millis() - downloadTrace.started;
#endif
  // A partial response is explicitly closed, so Content-Length cannot become
  // a valid truncated download. clear()/flush() do not drain TX in this SDK.
  client.stop();
#ifdef ENABLE_DEV_REMOTE_FLASH
  downloadTrace.phase = 6;
  downloadTrace.elapsed = millis() - downloadTrace.started;
#endif
  if (!ok)
    LOG_ERR("WEB", "Download aborted result=%u bytes=%llu/%llu", static_cast<unsigned>(writer.status()),
            static_cast<unsigned long long>(writer.bodyBytes()), static_cast<unsigned long long>(bytes));
  return ok;
}

// Formats the library index tracks (LibraryIndex isBookName): an upload of any
// of these must mark the index dirty so the next Library entry rebuilds it.
bool isLibraryBookFile(const String& filename) {
  return FsHelpers::checkFileExtension(filename, ".epub") || FsHelpers::checkFileExtension(filename, ".txt") ||
         FsHelpers::checkFileExtension(filename, ".md") || FsHelpers::checkFileExtension(filename, ".xtc");
}
constexpr uint16_t UDP_PORTS[] = {54982, 48123, 39001, 44044, 59678};
constexpr uint16_t LOCAL_UDP_PORT = 8134;
constexpr unsigned long UPLOAD_SOCKET_TIMEOUT_MS = 30 * 1000;

// Static pointer for WebSocket callback (WebSocketsServer requires C-style callback)
CrossPointWebServer* wsInstance = nullptr;

// WebSocket upload state
HalFile wsUploadFile;
String wsUploadFileName;
String wsUploadPath;
size_t wsUploadSize = 0;
size_t wsUploadReceived = 0;
unsigned long wsUploadStartTime = 0;
bool wsUploadInProgress = false;
uint8_t wsUploadClientNum = 255;  // 255 = no active upload client
size_t wsLastProgressSent = 0;
String wsLastCompleteName;
size_t wsLastCompleteSize = 0;
unsigned long wsLastCompleteAt = 0;

String normalizeWebPath(const String& inputPath) {
  if (inputPath.isEmpty() || inputPath == "/") {
    return "/";
  }
  std::string normalized = FsHelpers::normalisePath(inputPath.c_str());
  String result = normalized.c_str();
  if (result.isEmpty()) {
    return "/";
  }
  if (!result.startsWith("/")) {
    result = "/" + result;
  }
  if (result.length() > 1 && result.endsWith("/")) {
    result = result.substring(0, result.length() - 1);
  }
  return result;
}

bool isProtectedItemName(const String& name) {
  if (name.startsWith(".")) {
    return true;
  }
  for (const auto* item : HIDDEN_ITEMS) {
    if (name.equals(item)) {
      return true;
    }
  }
  return false;
}

uint32_t updateCrc32(uint32_t crc, const uint8_t* data, size_t length) {
  return PocketDaily::UploadStream::updateCrc32(crc, data, length);
}

bool parseUnsignedDecimal(const String& text, size_t& value) {
  if (text.isEmpty()) return false;
  size_t parsed = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    const size_t digit = static_cast<size_t>(c - '0');
    if (parsed > (SIZE_MAX - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }
  value = parsed;
  return true;
}

}  // namespace

// File listing page template - now using generated headers:
// - HomePageHtml (from html/HomePage.html)
// - FilesPageHeaderHtml (from html/FilesPageHeader.html)
// - FilesPageFooterHtml (from html/FilesPageFooter.html)
CrossPointWebServer::CrossPointWebServer(const CrossPointWebServerProfile profile) : profile(profile) {}

CrossPointWebServer::~CrossPointWebServer() { stop(); }

void CrossPointWebServer::begin() {
  if (running) {
    LOG_DBG("WEB", "Web server already running");
    return;
  }

  // Check if we have a valid network connection (either STA connected or AP mode)
  const wifi_mode_t wifiMode = WiFi.getMode();
  const bool isStaConnected = (wifiMode & WIFI_MODE_STA) && (WiFi.status() == WL_CONNECTED);
  const bool isInApMode = (wifiMode & WIFI_MODE_AP) && (WiFi.softAPgetStationNum() >= 0);  // AP is running

  if (!isStaConnected && !isInApMode) {
    LOG_DBG("WEB", "Cannot start webserver - no valid network (mode=%d, status=%d)", wifiMode, WiFi.status());
    return;
  }

  sessionEndRequested = false;

  // Store AP mode flag for later use (e.g., in handleStatus)
  apMode = isInApMode;

  const auto preHttpHeap = HalMemory::getInternalHeap();
  PocketDaily::TrialLease::recordHttpMemory(false, preHttpHeap.freeBytes, preHttpHeap.largestBlockBytes);
  LOG_DBG("WEB", "[MEM] Free heap before begin: %d bytes", ESP.getFreeHeap());
  LOG_DBG("WEB", "Network mode: %s", apMode ? "AP" : "STA");

  LOG_DBG("WEB", "Creating web server on port %d...", port);
  server = makeUniqueNoThrow<WebServer>(port);

  if (!server) {
    LOG_ERR("WEB", "Failed to create WebServer!");
    return;
  }

  // Disable WiFi sleep to improve responsiveness and prevent 'unreachable' errors.
  // This is critical for reliable web server operation on ESP32.
  WiFi.setSleep(false);
  // Default varies by ESP32 core version. The activity's loss-recovery loop
  // relies on driver retries during transient disconnects.
  WiFi.setAutoReconnect(true);

  // Note: WebServer class doesn't have setNoDelay() in the standard ESP32 library.
  // We rely on disabling WiFi sleep for responsiveness.

  LOG_DBG("WEB", "[MEM] Free heap after WebServer allocation: %d bytes", ESP.getFreeHeap());

  if (PocketDaily::Web::hasBrowserRoutes(profile)) server->enableCORS(true);
  // Setup routes
  LOG_DBG("WEB", "Setting up routes...");
  if (!PocketDaily::Web::isSyncProfile(profile)) {
    server->on("/", HTTP_GET, [this] {
      noteClientActivity();
      if (PocketDaily::Web::hasBrowserRoutes(profile))
        handleRoot();
      else
        handleStatus();
    });
    // A phone heartbeat must not hold an otherwise idle direct session forever.
    server->on("/api/status", HTTP_GET, [this] { handleStatus(); });
  }

  // Upload endpoint with special handling for multipart form data
  server->on(
      "/upload", HTTP_POST,
      [this] {
        noteClientActivity();
        handleUploadPost(upload);
      },
      [this] {
        noteClientActivity();
        handleUpload(upload);
      });

  // Pocket Sync deliberately exposes only the routes used by the companion
  // app. The full browser/File Transfer surface remains available as a
  // separate profile without imposing WebDAV/WebSocket/discovery allocations
  // on the X3 private-AP path.
  if (PocketDaily::Web::hasBrowserRoutes(profile)) {
    server->on("/settings", HTTP_GET, [this] { handleSettingsPage(); });
    server->on("/api/settings", HTTP_GET, [this] { handleGetSettings(); });
    server->on("/api/settings", HTTP_POST, [this] { handlePostSettings(); });

    server->on("/files", HTTP_GET, [this] { handleFileList(); });
    server->on("/js/jszip.min.js", HTTP_GET, [this] { handleJszip(); });
    server->on("/api/files", HTTP_GET, [this] { handleFileListData(); });
    server->on("/download", HTTP_GET, [this] { handleDownload(); });
    server->on("/mkdir", HTTP_POST, [this] { handleCreateFolder(); });
    server->on("/rename", HTTP_POST, [this] { handleRename(); });
    server->on("/move", HTTP_POST, [this] { handleMove(); });
    server->on("/delete", HTTP_POST, [this] { handleDelete(); });

    // Font management endpoints
    server->on("/fonts", HTTP_GET, [this] { handleFontsPage(); });
    server->on("/api/fonts", HTTP_GET, [this] { handleFontList(); });
    server->on("/api/fonts/upload", HTTP_POST, [this] { handleFontUpload(); }, [this] { handleFontUploadData(); });
    server->on("/api/fonts/delete", HTTP_POST, [this] { handleFontDelete(); });

    // OPDS server endpoints
    server->on("/api/opds", HTTP_GET, [this] { handleGetOpdsServers(); });
    server->on("/api/opds", HTTP_POST, [this] { handlePostOpdsServer(); });
    server->on("/api/opds/delete", HTTP_POST, [this] { handleDeleteOpdsServer(); });

    // Wi-Fi credential endpoints
    server->on("/api/wifi", HTTP_GET, [this] { handleGetWifiNetworks(); });
    server->on("/api/wifi", HTTP_POST, [this] { handlePostWifiNetwork(); });
    server->on("/api/wifi/delete", HTTP_POST, [this] { handleDeleteWifiNetwork(); });
  }

  // The companion app manages reader fonts through the stock handlers. The
  // private AP keeps its minimal route set.
  if (profile == CrossPointWebServerProfile::COMPANION) {
    server->on("/api/fonts", HTTP_GET, [this] { handleCompanionFontList(); });
    server->on("/api/fonts/delete", HTTP_POST, [this] { handleCompanionFontDelete(); });
    server->on("/api/settings", HTTP_GET, [this] { handleGetSettings(); });
    server->on("/api/settings", HTTP_POST, [this] { handleCompanionFontSettings(); });
  }

  // Every Pocket-owned route (session/end, diagnostics, verified commit,
  // private-AP preferences, Live Studio fetch/pack, dev evidence endpoints)
  // registers through the endpoints module (SEAM.md).
  wirePocketRoutes();
  PocketDaily::Web::registerPocketRoutes(*server, pocketRoutes);

  server->onNotFound([this] { handleNotFound(); });
  LOG_DBG("WEB", "[MEM] Free heap after route setup: %d bytes", ESP.getFreeHeap());

  if (profile == CrossPointWebServerProfile::FULL) {
    // Collect WebDAV headers and register handler
    const char* davHeaders[] = {"Depth", "Destination", "Overwrite", "If", "Lock-Token", "Timeout", "If-None-Match"};
    server->collectHeaders(davHeaders, 7);
    auto* webDav = new (std::nothrow)
        WebDAVHandler(this, [](void* self) { return static_cast<CrossPointWebServer*>(self)->fileMutationBusy(); });
    if (webDav) {
      server->addHandler(webDav);  // Deleted by WebServer when the server is stopped.
      LOG_DBG("WEB", "WebDAV handler initialized");
    } else {
      LOG_ERR("WEB", "Could not allocate WebDAV handler");
    }
  } else if (PocketDaily::Web::hasBrowserRoutes(profile)) {
    const char* headers[] = {"If-None-Match"};
    server->collectHeaders(headers, 1);
  }

  server->begin();

  // X3/X4 Pocket uploads use one persistent, allocation-light connection.
  // Keep the legacy HTTP upload route for browser clients and old companions.
  wirePocketHost();
  pocketStream.begin(
      PocketDaily::Web::UploadStreamServer::Config{82, profile == CrossPointWebServerProfile::POCKET_SYNC},
      &pocketHost);

  // The generic browser/File Transfer surface keeps its legacy WebSocket
  // upload surface. On STA the same listener additionally serves Live Studio
  // v1 event push when heap allows (`docs/live-studio-v1.md`); the private
  // AP stays poll-only to preserve contiguous heap on X3.
  wireLiveStudioHost();
  liveStudio.begin(PocketDaily::Web::LiveStudioService::Config{apMode, profile, wsPort, &pocketStream},
                   &liveStudioHost);

  if (profile == CrossPointWebServerProfile::FULL) {
    udpActive = udp.begin(LOCAL_UDP_PORT);
    LOG_DBG("WEB", "Discovery UDP %s on port %d", udpActive ? "enabled" : "failed", LOCAL_UDP_PORT);
  }

  // Do not subscribe the serving task to the task watchdog. Arduino WebServer
  // permits five-second client and ACK waits, which can consume the entire
  // default watchdog window on a weak connection. The interrupt watchdog still
  // catches hard CPU lockups, matching the rest of the application lifecycle.

  running = true;
  clientActivityAt = 0;

  LOG_DBG("WEB", "Web server started on port %d", port);
  // Show the correct IP based on network mode
  const String ipAddr = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  LOG_DBG("WEB", "Access at http://%s/", ipAddr.c_str());
  if (profile == CrossPointWebServerProfile::FULL || liveStudio.pushActive()) {
    LOG_DBG("WEB", "WebSocket at ws://%s:%d/ (liveStudioPush=%d)", ipAddr.c_str(), wsPort, liveStudio.pushActive());
  }
  const auto readyHeap = HalMemory::getInternalHeap();
  PocketDaily::TrialLease::recordHttpMemory(true, readyHeap.freeBytes, readyHeap.largestBlockBytes);
  LOG_DBG("WEB", "[MEM] Free heap after server.begin(): %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServer::abortWsUpload(const char* tag) {
  // Explicit close() required: file-scope global persists beyond function scope
  wsUploadFile.close();
  String filePath = wsUploadPath;
  if (!filePath.endsWith("/")) filePath += "/";
  filePath += wsUploadFileName;
  if (!PocketDaily::Content::genericContentWriteAllowed({filePath.c_str(), filePath.length()})) {
    LOG_ERR(tag, "Refused incomplete-upload cleanup of protected or unsafe path");
  } else if (Storage.remove(filePath.c_str())) {
    LOG_DBG(tag, "Deleted incomplete upload: %s", filePath.c_str());
  } else {
    LOG_DBG(tag, "Failed to delete incomplete upload: %s", filePath.c_str());
  }
  wsUploadInProgress = false;
  wsUploadClientNum = 255;
  wsLastProgressSent = 0;
}

void CrossPointWebServer::stop() {
  if (!running || !server) {
    LOG_DBG("WEB", "stop() called but already stopped (running=%d, server=%p)", running, server.get());
    return;
  }

  LOG_DBG("WEB", "STOP INITIATED - setting running=false first");
  running = false;  // Set this FIRST to prevent handleClient from using server

  LOG_DBG("WEB", "[MEM] Free heap before stop: %d bytes", ESP.getFreeHeap());

  pocketStream.stop();

  // Close any in-progress WebSocket upload and remove partial file
  if (wsUploadInProgress && wsUploadFile) {
    abortWsUpload("WEB");
  }

  // Stop WebSocket server
  if (wsServer) {
    LOG_DBG("WEB", "Stopping WebSocket server...");
    liveStudio.onServerStopping();
  }

  if (udpActive) {
    udp.stop();
    udpActive = false;
  }

  // Brief delay to allow any in-flight handleClient() calls to complete
  delay(20);

  server->stop();
  LOG_DBG("WEB", "[MEM] Free heap after server->stop(): %d bytes", ESP.getFreeHeap());

  // Brief delay before deletion
  delay(10);

  server.reset();
  LOG_DBG("WEB", "Web server stopped and deleted");
  LOG_DBG("WEB", "[MEM] Free heap after delete server: %d bytes", ESP.getFreeHeap());

  // Note: Static upload variables (uploadFileName, uploadPath, uploadError) are declared
  // later in the file and will be cleared when they go out of scope or on next upload
  LOG_DBG("WEB", "[MEM] Free heap final: %d bytes", ESP.getFreeHeap());
}

void CrossPointWebServer::handleClient() {
  static unsigned long lastDebugPrint = 0;
#ifdef ENABLE_DEV_NETWORK_DIAGNOSTICS
  static unsigned long lastTraceHeartbeat = 0;
  // Dev trace heartbeat: a missing heartbeat in the dump is the stall window.
  if (millis() - lastTraceHeartbeat >= 1000) {
    lastTraceHeartbeat = millis();
    DEV_TRACE(PocketDaily::DevTrace::HEARTBEAT);
  }
#endif

  // Check running flag FIRST before accessing server
  if (!running) {
    return;
  }

  // Double-check server pointer is valid
  if (!server) {
    LOG_DBG("WEB", "WARNING: handleClient called with null server!");
    return;
  }

  // Print debug every 10 seconds to confirm handleClient is being called
  if (millis() - lastDebugPrint > 10000) {
    LOG_DBG("WEB", "handleClient active, server running on port %d", port);
    lastDebugPrint = millis();
  }

  // Pocket seam (SEAM.md): Sync drops this server's own TIME_WAIT PCBs, on
  // every pass while a presentation awaits admission (sync-route-memory.md).
  if (PocketDaily::Web::isSyncProfile(profile)) {
    const bool admission = presentationBusy();
    pocketTimeWait.service(millis(), port, pocketStream.port(), admission);
  }

  // The existing render task owns the transient font budget until display
  // completion. Do not overlap another request/upload allocation with it.
  // Pending preparation is serviced by the activity after this call returns.
  if (presentationBusy()) {
    // A completed upload may still own its reply-grace socket. Drain only
    // that existing lifecycle, never accept a new stream during preparation.
    if (pocketStream.transferActive()) pocketStream.service();
    return;
  }
  pocketStream.service();
  // WebServer may block waiting for an HTTP request body. Never let an
  // optional request starve the upload socket (and its Wi-Fi RX buffers).
  // The REPLIED phase still services HTTP so the client can commit promptly.
  if (pocketStream.receiving()) return;
  server->handleClient();
  if (presentationBusy()) return;

  // Handle WebSocket events
  if (wsServer) {
    wsServer->loop();
  }
  liveStudio.tick();

  // Respond to discovery broadcasts
  if (udpActive) {
    int packetSize = udp.parsePacket();
    if (packetSize > 0) {
      char buffer[16];
      int len = udp.read(buffer, sizeof(buffer) - 1);
      if (len > 0) {
        buffer[len] = '\0';
        if (strcmp(buffer, "hello") == 0) {
          String hostname = WiFi.getHostname();
          if (hostname.isEmpty()) {
            hostname = "crosspoint";
          }
          String message = "crosspoint (on " + hostname + ");" + String(wsPort);
          udp.beginPacket(udp.remoteIP(), udp.remotePort());
          udp.write(reinterpret_cast<const uint8_t*>(message.c_str()), message.length());
          udp.endPacket();
        }
      }
    }
  }
}

void CrossPointWebServer::noteClientActivity() const { clientActivityAt = millis(); }

bool CrossPointWebServer::presentationBusy() const {
  return (pocketRoutes.presentation.busy && pocketRoutes.presentation.busy(pocketRoutes.presentation.self)) ||
         (pocketRoutes.screen.busy && pocketRoutes.screen.busy(pocketRoutes.screen.self));
}

bool CrossPointWebServer::fileMutationBusy() const {
  if (presentationBusy()) return true;
  return PocketDaily::Web::TransferWriters{static_cast<bool>(upload.file), wsUploadInProgress, pocketStream.receiving()}
      .any();
}

bool CrossPointWebServer::shouldEndSession() const {
  return PocketDaily::DirectSession::shouldEnd(sessionEndRequested, sessionEndRequestedAt, millis());
}

void CrossPointWebServer::beginTransferFocus() { liveStudio.beginTransferFocus(); }
void CrossPointWebServer::endTransferFocus() { liveStudio.endTransferFocus(); }

// Pocket seam (SEAM.md): captureless lambdas so the pocket web modules can
// reach this server without including or linking back into it.
void CrossPointWebServer::wirePocketHost() {
  pocketHost.self = this;
  pocketHost.noteClientActivity = [](void* self) { static_cast<CrossPointWebServer*>(self)->noteClientActivity(); };
  pocketHost.httpUploadBusy = [](void* self) {
    auto* host = static_cast<CrossPointWebServer*>(self);
    return static_cast<bool>(host->upload.file) || wsUploadInProgress || host->presentationBusy();
  };
  pocketHost.releaseHttpUploadBuffer = [](void* self) {
    static_cast<CrossPointWebServer*>(self)->upload.buffer.reset();
  };
  pocketHost.beginTransferFocus = [](void* self) { static_cast<CrossPointWebServer*>(self)->beginTransferFocus(); };
  pocketHost.endTransferFocus = [](void* self) { static_cast<CrossPointWebServer*>(self)->endTransferFocus(); };
  pocketHost.requestRepaint = [](void* self) { static_cast<CrossPointWebServer*>(self)->requestRepaint(); };
  pocketHost.normalizeWebPath = [](void*, const String& path) { return normalizeWebPath(path); };
  pocketHost.isProtectedItemName = [](void*, const String& name) { return isProtectedItemName(name); };
}

// Pocket seam (SEAM.md): the Live Studio service drives the host-owned
// WebSocketsServer slot; wire/unwire keep the file-static wsInstance
// trampoline and the legacy upload grammar's event callback in this file.
void CrossPointWebServer::wireLiveStudioHost() {
  liveStudioHost.self = this;
  liveStudioHost.wsSlot = &wsServer;
  liveStudioHost.wireListener = [](void* self, WebSocketsServer& server) {
    wsInstance = static_cast<CrossPointWebServer*>(self);
    server.begin();
    server.onEvent(CrossPointWebServer::wsEventCallback);
  };
  liveStudioHost.unwireListener = [](void*) {
    if (wsInstance) wsInstance = nullptr;
  };
  liveStudioHost.statusInputs = [](void* self) { return static_cast<CrossPointWebServer*>(self)->statusInputs(); };
  liveStudioHost.legacyUploadBusy = [](void*) { return wsUploadInProgress; };
}

// Pocket seam (SEAM.md): wire the route-table host hooks (session state,
// upload activity, repaint, shared path/name validation) the endpoints module
// calls back through.
void CrossPointWebServer::wirePocketRoutes() {
  pocketRoutes.profile = profile;
  pocketRoutes.apMode = apMode;
  pocketRoutes.stream = &pocketStream;
  pocketRoutes.liveStudio = &liveStudio;
  pocketRoutes.host.self = this;
  pocketRoutes.timeWaitPurged = [](void* self) {
    return static_cast<CrossPointWebServer*>(self)->pocketTimeWait.purged();
  };
  pocketRoutes.host.noteClientActivity = [](void* self) {
    static_cast<CrossPointWebServer*>(self)->noteClientActivity();
  };
  pocketRoutes.host.httpUploadBusy = [](void* self) {
    return static_cast<CrossPointWebServer*>(self)->fileMutationBusy();
  };
  pocketRoutes.host.endDirectSession = [](void* self) {
    auto* host = static_cast<CrossPointWebServer*>(self);
    host->sessionEndRequestedAt = millis();
    host->sessionEndRequested = true;
  };
  pocketRoutes.host.requestRepaint = [](void* self) { static_cast<CrossPointWebServer*>(self)->requestRepaint(); };
  pocketRoutes.host.normalizeWebPath = [](void*, const String& path) { return normalizeWebPath(path); };
  pocketRoutes.host.isProtectedItemName = [](void*, const String& name) { return isProtectedItemName(name); };
}

CrossPointWebServer::WsUploadStatus CrossPointWebServer::getWsUploadStatus() const {
  WsUploadStatus status;
  status.inProgress = wsUploadInProgress;
  status.received = wsUploadReceived;
  status.total = wsUploadSize;
  status.filename = wsUploadFileName.c_str();
  status.lastCompleteName = wsLastCompleteName.c_str();
  status.lastCompleteSize = wsLastCompleteSize;
  status.lastCompleteAt = wsLastCompleteAt;
  return status;
}

static void sendStaticContent(WebServer* server, const char* data, size_t len, const char* etag,
                              const char* contentType) {
  // Content is baked into flash at build time, so the ETag is stable for the
  // lifetime of a firmware image. Honor If-None-Match with a 304 so browsers
  // reuse their cache instead of re-downloading on every navigation.
  if (server->header("If-None-Match") == etag) {
    server->sendHeader("ETag", etag);
    server->sendHeader("Cache-Control", "no-cache");
    server->send(304);
    return;
  }
  server->sendHeader("Content-Encoding", "gzip");
  server->sendHeader("ETag", etag);
  // no-cache: the browser may cache, but must revalidate (conditional GET)
  // before reuse — this is what unlocks 304 responses.
  server->sendHeader("Cache-Control", "no-cache");
  server->send_P(200, contentType, data, len);
}

void CrossPointWebServer::handleRoot() const {
  sendStaticContent(server.get(), HomePageHtml, sizeof(HomePageHtml), HomePageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served root page");
}

void CrossPointWebServer::handleJszip() const {
  sendStaticContent(server.get(), jszip_minJs, jszip_minJsCompressedSize, jszip_minJsETag, "application/javascript");
  LOG_DBG("WEB", "Served jszip.min.js");
}

void CrossPointWebServer::handleNotFound() const {
  if (PocketDaily::Web::isSyncProfile(profile) && server->method() == HTTP_GET) {
    const String path = server->uri();
    if (path == "/" || path == "/api/status") {
      if (path == "/") noteClientActivity();
      handleStatus();
      return;
    }
  }
  if (PocketDaily::Web::dispatchPocketRoute(*server, pocketRoutes)) return;
  // CORS preflight: routes are registered per-method, so OPTIONS requests land
  // here. The Access-Control-Allow-* headers are added by enableCORS().
  if (PocketDaily::Web::hasBrowserRoutes(profile) && server->method() == HTTP_OPTIONS) {
    server->send(204, "text/plain", "");
    return;
  }

  // in AP mode, redirect unmatched browser/captive-portal requests to "/" so the OS auto-opens the browser
  // API requests (/api/*) still return 404 so XHR errors surface correctly
  // see https://en.wikipedia.org/wiki/Captive_portal#Detection
  if (PocketDaily::Web::hasBrowserRoutes(profile) && apMode && !server->uri().startsWith("/api/")) {
    server->sendHeader("Location", "/", true);
    server->send(302, "text/plain", "");
    return;
  }

  String message = "404 Not Found\n\n";
  message += "URI: " + server->uri() + "\n";
  server->send(404, "text/plain", message);
}

// Pocket seam (SEAM.md): marshal host state into the value snapshot the
// pocket status module builds /api/status from.
PocketDaily::Web::StatusInputs CrossPointWebServer::statusInputs() const {
  PocketDaily::Web::StatusInputs in;
  in.apMode = apMode;
  in.profile = profile;
  in.stream = &pocketStream;
  in.contentPresentation = pocketRoutes.presentation.prepare && pocketRoutes.presentation.state;
  in.layoutInputs = PocketDaily::Web::isSyncProfile(profile) && pocketRoutes.screen.layoutInputs;
  in.screenPresentation = PocketDaily::Web::isSyncProfile(profile) && pocketRoutes.screen.enqueue &&
                          pocketRoutes.screen.state && pocketRoutes.screen.busy;
  in.live.push = liveStudio.pushActive();
  in.live.suspended = liveStudio.listenerSuspended();
  in.live.wsPort = wsPort;
  in.firmwareFamily = firmwareidentity::FAMILY;
  in.pluginApi = firmwareidentity::PLUGIN_API_VERSION;
  return in;
}

void CrossPointWebServer::handleStatus() const {
#ifdef ENABLE_DEV_REMOTE_FLASH
  String body = PocketDaily::Web::buildStatusJson(statusInputs());
  char* trace = reinterpret_cast<char*>(firmware_flash::sharedStagingBuffer());
  constexpr size_t traceCapacity = 192;
  const int count =
      snprintf(trace, traceCapacity,
               ",\"devDownload\":{\"phase\":%lu,\"reads\":%lu,\"sends\":%lu,\"zeros\":%lu,"
               "\"lastRead\":%lu,\"body\":%llu,\"elapsedMs\":%lu,\"result\":%lu}}",
               static_cast<unsigned long>(downloadTrace.phase), static_cast<unsigned long>(downloadTrace.readCalls),
               static_cast<unsigned long>(downloadTrace.sendCalls), static_cast<unsigned long>(downloadTrace.zeros),
               static_cast<unsigned long>(downloadTrace.lastRead), static_cast<unsigned long long>(downloadTrace.body),
               static_cast<unsigned long>(downloadTrace.elapsed), static_cast<unsigned long>(downloadTrace.result));
  // One bounded cold diagnostic String growth; no new buffer in a download loop.
  if (count > 0 && static_cast<size_t>(count) < traceCapacity && body.endsWith("}") &&
      body.reserve(body.length() + static_cast<size_t>(count))) {
    body.remove(body.length() - 1);
    body += trace;
  }
  server->send(200, "application/json", body);
#else
  server->send(200, "application/json", PocketDaily::Web::buildStatusJson(statusInputs()));
#endif
}

void CrossPointWebServer::requestRepaint() { repaintRequested.store(true); }

bool CrossPointWebServer::consumeRepaintRequest() { return repaintRequested.exchange(false); }

bool CrossPointWebServer::isEpubFile(const String& filename) const { return FsHelpers::hasEpubExtension(filename); }

void CrossPointWebServer::handleFileList() const {
  sendStaticContent(server.get(), FilesPageHtml, sizeof(FilesPageHtml), FilesPageHtmlETag, "text/html");
}

void CrossPointWebServer::handleFileListData() const {
  // Get current path from query string (default to root)
  String currentPath = "/";
  if (server->hasArg("path")) {
    currentPath = normalizeWebPath(server->arg("path"));
  }

  HalFile directory = Storage.open(currentPath.c_str());
  if (!directory || !directory.isDirectory()) {
    server->send(404, "text/plain", "Directory not found");
    return;
  }
  auto& client = server->client();
  // Small bounded batches must drain even before a full TCP MSS is queued.
  client.setNoDelay(true);
  int descriptor = client.fd();
  // One ~2 KiB request workspace: the filename alone exceeds the stack
  // budget. Reused for every entry, released on every exit; no retained catalog.
  struct Workspace {
    char name[500]{};
    bounded_http::JsonWriter writer;
    explicit Workspace(int* descriptor)
        : writer(
              descriptor,
              [](void* context, const uint8_t* bytes, size_t count) -> int {
                const int sent = ::send(*static_cast<int*>(context), bytes, count, MSG_DONTWAIT);
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
                return sent > 0 ? sent : -1;
              },
              []() -> uint32_t { return millis(); },
              []() {
                resetTaskWatchdogIfSubscribed();
                delay(1);
              },
              8000, 1024 * 1024) {}
  };
  auto workspace = makeUniqueNoThrow<Workspace>(&descriptor);
  if (!workspace) {
    LOG_ERR("WEB", "File list workspace allocation failed");
    server->send(503, "text/plain", "Reader memory is too low to list files");
    return;
  }
  auto& writer = workspace->writer;
  // Close-delimited HTTP avoids WebServer's void, retrying per-chunk writes.
  // Each socket operation is nonblocking and shares one request deadline.
  bool ok = writer.append(
      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
      "Access-Control-Allow-Origin: *\r\nAccess-Control-Allow-Methods: *\r\n"
      "Access-Control-Allow-Headers: *\r\nConnection: close\r\n\r\n[");
  bool first = true;
  HalFile entry;
  while (ok && writer.healthy()) {
    const auto result = directory.openNextEntry(entry);
    if (result == HalFile::DirectoryRead::End) break;
    if (result == HalFile::DirectoryRead::Error) {
      ok = false;
      break;
    }
    const size_t length = entry.getName(workspace->name, sizeof(workspace->name));
    if (!length || length >= sizeof(workspace->name) - 1) {
      ok = false;
      break;
    }
    const std::string_view name(workspace->name, length);
    bool hidden = !SETTINGS.showHiddenFiles && name.front() == '.';
    for (const auto* item : HIDDEN_ITEMS) hidden |= name == item;
    if (!hidden) {
      ok = writeListingEntry(writer, entry, name, first);
      first = false;
    }
    resetTaskWatchdogIfSubscribed();
    delay(1);
  }
  ok = ok && writer.healthy() && writer.append("]") && writer.flush();
  // A failed scan is deliberately incomplete JSON, never a valid partial list.
  // The SDK's shared client owns the descriptor; do not close the fd directly.
  client.stop();
#ifdef ENABLE_DEV_REMOTE_FLASH
  downloadTrace.phase = 6;
#endif
  if (!ok) LOG_ERR("WEB", "File listing aborted: read, transport or request budget failure");
}

void CrossPointWebServer::handleDownload() const {
  if (!server->hasArg("path")) {
    server->send(400, "text/plain", "Missing path");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (itemName.startsWith(".")) {
    server->send(403, "text/plain", "Cannot access system files");
    return;
  }
  for (const auto* item : HIDDEN_ITEMS) {
    if (itemName.equals(item)) {
      server->send(403, "text/plain", "Cannot access protected items");
      return;
    }
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Path is a directory");
    return;
  }

  auto& client = server->client();
  sendFileDownload(file, client, isEpubFile(itemPath), server->version().c_str());
}

// Diagnostic counters for upload performance analysis
static unsigned long uploadStartTime = 0;
static unsigned long totalWriteTime = 0;
static size_t writeCount = 0;

static bool flushUploadBuffer(CrossPointWebServer::UploadState& state) {
  if (state.bufferPos > 0 && state.file) {
    resetTaskWatchdogIfSubscribed();  // Reset watchdog before potentially slow SD write
    const unsigned long writeStart = millis();
    const size_t written = state.file.write(state.buffer.get(), state.bufferPos);
    totalWriteTime += millis() - writeStart;
    writeCount++;
    resetTaskWatchdogIfSubscribed();  // Reset watchdog after SD write

    if (written != state.bufferPos) {
      LOG_DBG("WEB", "[UPLOAD] Buffer flush failed: expected %d, wrote %d", state.bufferPos, written);
      state.bufferPos = 0;
      return false;
    }
    state.bufferPos = 0;
  }
  return true;
}

void CrossPointWebServer::handleUpload(UploadState& state) const {
  static size_t lastLoggedSize = 0;

  // Reset watchdog at start of every upload callback - HTTP parsing can be slow
  resetTaskWatchdogIfSubscribed();

  // Safety check: ensure server is still valid
  if (!running || !server) {
    LOG_DBG("WEB", "[UPLOAD] ERROR: handleUpload called but server not running!");
    return;
  }

  const HTTPUpload& upload = server->upload();

  if (upload.status == UPLOAD_FILE_START) state.admission.begin(fileMutationBusy());
  if (state.admission.rejected()) return;

  if (upload.status == UPLOAD_FILE_START) {
    // Reset watchdog - this is the critical 1% crash point
    resetTaskWatchdogIfSubscribed();
    server->client().setTimeout(UPLOAD_SOCKET_TIMEOUT_MS);

    String requestedPath = server->hasArg("path") ? normalizeWebPath(server->arg("path")) : "/";
    const String requestedName = upload.filename;
    const bool chunked = server->hasArg("offset");
    size_t requestedOffset = 0;
    if (chunked && !parseUnsignedDecimal(server->arg("offset"), requestedOffset)) {
      state.success = false;
      state.error = "Invalid upload offset";
      pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                     state.chunked, state.chunkStart);
      return;
    }

    if (chunked && requestedOffset > 0) {
      // A continuation is accepted only for the exact in-memory upload that
      // completed the preceding chunk. A process restart or mismatched client
      // starts again at offset zero instead of appending to unknown bytes.
      if (!state.chunked || !state.success || state.fileName != requestedName || state.path != requestedPath ||
          state.size != requestedOffset) {
        state.success = false;
        state.error = "Upload offset does not match staged data";
        pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                       state.chunked, state.chunkStart);
        return;
      }
    } else {
      state.fileName = requestedName;
      state.path = requestedPath;
      state.size = 0;
      state.crc32 = 0xFFFFFFFFU;
    }

    state.chunked = chunked;
    state.chunkStart = requestedOffset;
    state.success = false;
    state.error = "";
    uploadStartTime = millis();
    lastLoggedSize = state.size;
    state.bufferPos = 0;
    totalWriteTime = 0;
    writeCount = 0;

    if (!FsHelpers::isSafePathComponent(state.fileName)) {
      state.error = "Invalid file name";
      LOG_DBG("WEB", "[UPLOAD] Rejected unsafe filename: %s", state.fileName.c_str());
      return;
    }

    // Keep transfer buffers out of the idle server footprint. On X3 the Wi-Fi
    // driver dominates internal RAM; allocating only the active upload buffer
    // lets the Pocket profile and the legacy File Transfer profile coexist.
    // Chunked Pocket requests already arrive in framework-owned 1,436-byte
    // pieces and deliberately use direct writes, avoiding allocator churn
    // between every short request.
    state.buffer.reset();
    if (!chunked) state.buffer = makeUniqueNoThrow<uint8_t[]>(UploadState::UPLOAD_BUFFER_SIZE);
    if (!chunked && !state.buffer) {
      // The framework-owned upload buffer remains valid for this callback, so
      // a fragmented X3 can still stream each incoming piece straight to SD.
      // Batching is an optimization, never a requirement for accepting data.
      LOG_INF("WEB", "[UPLOAD] No %u-byte SD buffer; using direct writes", (unsigned)UploadState::UPLOAD_BUFFER_SIZE);
    }

    LOG_DBG("WEB", "[UPLOAD] START: %s path=%s offset=%u", state.fileName.c_str(), state.path.c_str(),
            static_cast<unsigned>(requestedOffset));
    LOG_DBG("WEB", "[UPLOAD] Free heap: %d bytes", ESP.getFreeHeap());

    String filePath = state.path;
    if (!filePath.endsWith("/")) filePath += "/";
    filePath += state.fileName;

    state.contentStaging = PocketDaily::Content::isContentStagingPath({filePath.c_str(), filePath.length()});
    if (!PocketDaily::Content::genericContentWriteAllowed({filePath.c_str(), filePath.length()}) ||
        (state.contentStaging && !PocketDaily::Content::contentStagingRangeAllowed(requestedOffset, 0))) {
      if (state.file) state.file.close();
      state.buffer.reset();
      state.bufferPos = 0;
      state.error = "Protected or unsafe content path";
      pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, false, state.error,
                                     state.chunked, state.chunkStart);
      return;
    }

    resetTaskWatchdogIfSubscribed();
    if (chunked && requestedOffset > 0) {
      state.file = Storage.open(filePath.c_str(), O_RDWR);
      if (!state.file || state.file.size() != requestedOffset || !state.file.seekSet(requestedOffset)) {
        if (state.file) state.file.close();
        state.error = "Staged upload size changed";
        state.size = 0;
        state.crc32 = 0xFFFFFFFFU;
        Storage.remove(filePath.c_str());
        pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                       state.chunked, state.chunkStart);
        return;
      }
    } else {
      // Offset zero and legacy uploads both intentionally replace stale staging
      // data. Final user-visible files are still protected by verified commit.
      if (Storage.exists(filePath.c_str())) Storage.remove(filePath.c_str());
      if (!Storage.openFileForWrite("WEB", filePath, state.file)) {
        state.error = "Failed to create file on SD card";
        state.buffer.reset();
        pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                       state.chunked, state.chunkStart);
        LOG_DBG("WEB", "[UPLOAD] FAILED to create file: %s", filePath.c_str());
        return;
      }
    }
    resetTaskWatchdogIfSubscribed();

    pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                   state.chunked, state.chunkStart);
    LOG_DBG("WEB", "[UPLOAD] File created successfully: %s", filePath.c_str());
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (state.file && state.error.isEmpty()) {
      if (state.contentStaging && !PocketDaily::Content::contentStagingRangeAllowed(state.size, upload.currentSize)) {
        state.error = "Content staging file exceeds 256 KiB";
        state.file.close();
        state.buffer.reset();
        state.bufferPos = 0;
        return;
      }
      state.crc32 = updateCrc32(state.crc32, upload.buf, upload.currentSize);
      const uint8_t* data = upload.buf;
      size_t remaining = upload.currentSize;

      if (state.buffer) {
        // Batch small incoming pieces when contiguous heap is available.
        while (remaining > 0) {
          const size_t space = UploadState::UPLOAD_BUFFER_SIZE - state.bufferPos;
          const size_t toCopy = (remaining < space) ? remaining : space;

          memcpy(state.buffer.get() + state.bufferPos, data, toCopy);
          state.bufferPos += toCopy;
          data += toCopy;
          remaining -= toCopy;

          if (state.bufferPos >= UploadState::UPLOAD_BUFFER_SIZE) {
            if (!flushUploadBuffer(state)) {
              state.error = "Failed to write to SD card - disk may be full";
              state.file.close();
              state.buffer.reset();
              return;
            }
          }
        }
      } else {
        // Allocation-free fallback. WebServer owns `upload.buf` until this
        // callback returns, so it is safe to write it synchronously.
        esp_task_wdt_reset();
        const unsigned long writeStart = millis();
        const size_t written = state.file.write(data, remaining);
        totalWriteTime += millis() - writeStart;
        writeCount++;
        esp_task_wdt_reset();
        if (written != remaining) {
          state.error = "Failed to write to SD card - disk may be full";
          state.file.close();
          return;
        }
      }

      state.size += upload.currentSize;

      // Log progress every 100KB
      if (state.size - lastLoggedSize >= 102400) {
        const unsigned long elapsed = millis() - uploadStartTime;
        const float kbps = (elapsed > 0) ? (state.size / 1024.0) / (elapsed / 1000.0) : 0;
        LOG_DBG("WEB", "[UPLOAD] %d bytes (%.1f KB), %.1f KB/s, %d writes", state.size, state.size / 1024.0, kbps,
                writeCount);
        lastLoggedSize = state.size;
      }
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (state.file) {
      // Flush any remaining buffered data
      if (!flushUploadBuffer(state)) {
        state.error = "Failed to write final data to SD card";
      }
      state.file.close();

      if (state.error.isEmpty()) {
        state.success = true;
        const unsigned long elapsed = millis() - uploadStartTime;
        const size_t requestBytes = state.size - state.chunkStart;
        const float avgKbps = (elapsed > 0) ? (requestBytes / 1024.0) / (elapsed / 1000.0) : 0;
        const float writePercent = (elapsed > 0) ? (totalWriteTime * 100.0 / elapsed) : 0;
        LOG_DBG("WEB", "[UPLOAD] Complete: %s chunk=%u total=%u in %lu ms, avg %.1f KB/s", state.fileName.c_str(),
                static_cast<unsigned>(requestBytes), static_cast<unsigned>(state.size), elapsed, avgKbps);
        LOG_DBG("WEB", "[UPLOAD] Diagnostics: %d writes, total write time: %lu ms (%.1f%%)", writeCount, totalWriteTime,
                writePercent);

        // Clear epub cache after uploading the file
        String filePath = state.path;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += state.fileName;
        if (!state.chunked) {
          clearBookCache(filePath.c_str());
          sleepImageChanged(filePath.c_str());
        }
      }
    }
    state.buffer.reset();
    pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                   state.chunked, state.chunkStart);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    state.bufferPos = 0;  // Discard buffered data
    if (state.file) {
      state.file.close();
      // Try to delete the incomplete file
      String filePath = state.path;
      if (!filePath.endsWith("/")) filePath += "/";
      filePath += state.fileName;
      Storage.remove(filePath.c_str());
    }
    if (state.chunked) {
      state.size = 0;
      state.crc32 = 0xFFFFFFFFU;
    }
    state.error = "Upload aborted";
    state.buffer.reset();
    pocketStream.publishHttpStaged(state.fileName, state.path, state.size, state.crc32, state.success, state.error,
                                   state.chunked, state.chunkStart);
    LOG_DBG("WEB", "Upload aborted");
  }
}

void CrossPointWebServer::handleUploadPost(UploadState& state) const {
  if (state.admission.rejected()) {
    server->send(409, "text/plain", "Another file transfer is active");
    return;
  }
  if (state.success) {
    server->send(200, "text/plain", "File uploaded successfully: " + state.fileName);
  } else {
    const String error = state.error.isEmpty() ? "Unknown error during upload" : state.error;
    server->send(400, "text/plain", error);
  }
}

void CrossPointWebServer::handleCreateFolder() const {
  if (fileMutationBusy()) {
    server->send(409, "text/plain", "Another file transfer is active");
    return;
  }
  // Get folder name from form data
  if (!server->hasArg("name")) {
    server->send(400, "text/plain", "Missing folder name");
    return;
  }

  const String folderName = server->arg("name");

  // Validate folder name
  if (folderName.isEmpty()) {
    server->send(400, "text/plain", "Folder name cannot be empty");
    return;
  }
  if (!FsHelpers::isSafePathComponent(folderName)) {
    LOG_DBG("WEB", "Rejected unsafe folder name: %s", folderName.c_str());
    server->send(400, "text/plain", "Invalid folder name");
    return;
  }
  if (isProtectedItemName(folderName)) {
    LOG_DBG("WEB", "Rejected protected folder name: %s", folderName.c_str());
    server->send(403, "text/plain", "Cannot create protected item");
    return;
  }

  // Get parent path
  String parentPath = "/";
  if (server->hasArg("path")) {
    parentPath = normalizeWebPath(server->arg("path"));
  }

  // Build full folder path
  String folderPath = parentPath;
  if (!folderPath.endsWith("/")) folderPath += "/";
  folderPath += folderName;

  if (!PocketDaily::Content::genericContentWriteAllowed({folderPath.c_str(), folderPath.length()})) {
    server->send(403, "text/plain", "Protected or unsafe content path");
    return;
  }

  LOG_DBG("WEB", "Creating folder: %s", folderPath.c_str());

  // Check if already exists
  if (Storage.exists(folderPath.c_str())) {
    server->send(400, "text/plain", "Folder already exists");
    return;
  }

  // Create the folder
  if (Storage.mkdir(folderPath.c_str())) {
    LOG_DBG("WEB", "Folder created successfully: %s", folderPath.c_str());
    server->send(200, "text/plain", "Folder created: " + folderName);
  } else {
    LOG_DBG("WEB", "Failed to create folder: %s", folderPath.c_str());
    server->send(500, "text/plain", "Failed to create folder");
  }
}

void CrossPointWebServer::handleRename() const {
  if (fileMutationBusy()) {
    server->send(409, "text/plain", "Another file transfer is active");
    return;
  }
  if (!server->hasArg("path") || !server->hasArg("name")) {
    server->send(400, "text/plain", "Missing path or new name");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String newName = server->arg("name");
  newName.trim();

  if (!PocketDaily::Content::genericContentWriteAllowed({itemPath.c_str(), itemPath.length()})) {
    server->send(403, "text/plain", "Protected or unsafe content path");
    return;
  }

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (newName.isEmpty()) {
    server->send(400, "text/plain", "New name cannot be empty");
    return;
  }
  if (newName.indexOf('/') >= 0 || newName.indexOf('\\') >= 0) {
    server->send(400, "text/plain", "Invalid file name");
    return;
  }
  if (isProtectedItemName(newName)) {
    server->send(403, "text/plain", "Cannot rename to protected name");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedItemName(itemName)) {
    server->send(403, "text/plain", "Cannot rename protected item");
    return;
  }
  if (newName == itemName) {
    server->send(200, "text/plain", "Name unchanged");
    return;
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be renamed");
    return;
  }

  String parentPath = itemPath.substring(0, itemPath.lastIndexOf('/'));
  if (parentPath.isEmpty()) {
    parentPath = "/";
  }
  String newPath = parentPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += newName;

  if (!PocketDaily::Content::contentWriteWithinBudget({newPath.c_str(), newPath.length()}, 0, file.fileSize64())) {
    server->send(413, "text/plain", "Content staging file exceeds 256 KiB");
    return;
  }

  if (!PocketDaily::Content::genericContentWriteAllowed({newPath.c_str(), newPath.length()})) {
    file.close();
    server->send(403, "text/plain", "Protected or unsafe content path");
    return;
  }

  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    sleepImageChanged(itemPath.c_str());
    sleepImageChanged(newPath.c_str());
    LOG_DBG("WEB", "Renamed file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Renamed successfully");
  } else {
    LOG_ERR("WEB", "Failed to rename file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to rename file");
  }
}

void CrossPointWebServer::handleMove() const {
  if (fileMutationBusy()) {
    server->send(409, "text/plain", "Another file transfer is active");
    return;
  }
  if (!server->hasArg("path") || !server->hasArg("dest")) {
    server->send(400, "text/plain", "Missing path or destination");
    return;
  }

  String itemPath = normalizeWebPath(server->arg("path"));
  String destPath = normalizeWebPath(server->arg("dest"));

  if (!PocketDaily::Content::genericContentWriteAllowed({itemPath.c_str(), itemPath.length()})) {
    server->send(403, "text/plain", "Protected or unsafe content path");
    return;
  }

  if (itemPath.isEmpty() || itemPath == "/") {
    server->send(400, "text/plain", "Invalid path");
    return;
  }
  if (destPath.isEmpty()) {
    server->send(400, "text/plain", "Invalid destination");
    return;
  }

  const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);
  if (isProtectedItemName(itemName)) {
    server->send(403, "text/plain", "Cannot move protected item");
    return;
  }
  if (destPath != "/") {
    const String destName = destPath.substring(destPath.lastIndexOf('/') + 1);
    if (isProtectedItemName(destName)) {
      server->send(403, "text/plain", "Cannot move into protected folder");
      return;
    }
  }

  if (!Storage.exists(itemPath.c_str())) {
    server->send(404, "text/plain", "Item not found");
    return;
  }

  HalFile file = Storage.open(itemPath.c_str());
  if (!file) {
    server->send(500, "text/plain", "Failed to open file");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    server->send(400, "text/plain", "Only files can be moved");
    return;
  }

  if (!Storage.exists(destPath.c_str())) {
    file.close();
    server->send(404, "text/plain", "Destination not found");
    return;
  }
  HalFile destDir = Storage.open(destPath.c_str());
  if (!destDir || !destDir.isDirectory()) {
    if (destDir) {
      destDir.close();
    }
    file.close();
    server->send(400, "text/plain", "Destination is not a folder");
    return;
  }
  destDir.close();

  String newPath = destPath;
  if (!newPath.endsWith("/")) {
    newPath += "/";
  }
  newPath += itemName;

  if (!PocketDaily::Content::contentWriteWithinBudget({newPath.c_str(), newPath.length()}, 0, file.fileSize64())) {
    server->send(413, "text/plain", "Content staging file exceeds 256 KiB");
    return;
  }

  if (!PocketDaily::Content::genericContentWriteAllowed({newPath.c_str(), newPath.length()})) {
    file.close();
    server->send(403, "text/plain", "Protected or unsafe content path");
    return;
  }

  if (newPath == itemPath) {
    file.close();
    server->send(200, "text/plain", "Already in destination");
    return;
  }
  if (Storage.exists(newPath.c_str())) {
    file.close();
    server->send(409, "text/plain", "Target already exists");
    return;
  }

  clearBookCache(itemPath.c_str());
  const bool success = file.rename(newPath.c_str());
  file.close();

  if (success) {
    sleepImageChanged(itemPath.c_str());
    sleepImageChanged(newPath.c_str());
    LOG_DBG("WEB", "Moved file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(200, "text/plain", "Moved successfully");
  } else {
    LOG_ERR("WEB", "Failed to move file: %s -> %s", itemPath.c_str(), newPath.c_str());
    server->send(500, "text/plain", "Failed to move file");
  }
}

void CrossPointWebServer::handleDelete() const {
  if (fileMutationBusy()) {
    server->send(409, "text/plain", "Another file transfer is active");
    return;
  }
  // To ensure backwards compatibility, plain `path` is mapped
  // to a single element JSON array.
  bool hasPathArg = server->hasArg("path");
  bool hasPathsArg = server->hasArg("paths");
  // Check 'paths' or `path` argument is provided
  if (!(hasPathArg || hasPathsArg)) {
    server->send(400, "text/plain", "Missing `path` or `paths` argument");
    return;
  }
  if (hasPathArg && hasPathsArg) {
    server->send(400, "text/plain", "Provide either 'path' or 'paths', not both");
    return;
  }

  // Parse paths
  String pathsArg;
  JsonDocument doc;
  DeserializationError error = DeserializationError(DeserializationError::Code::Ok);
  if (hasPathsArg) {
    pathsArg = server->arg("paths");
    error = deserializeJson(doc, pathsArg);
  } else {
    pathsArg = server->arg("path");
    doc.add(pathsArg);
  }
  if (error) {
    server->send(400, "text/plain", "Invalid paths format");
    return;
  }

  auto paths = doc.as<JsonArray>();
  if (paths.isNull() || paths.size() == 0) {
    server->send(400, "text/plain", "No paths provided");
    return;
  }

  // Iterate over paths and delete each item
  bool allSuccess = true;
  String failedItems;

  for (const auto& p : paths) {
    auto itemPath = normalizeWebPath(p.as<String>());

    // Validate path
    if (itemPath.isEmpty() || itemPath == "/") {
      failedItems += itemPath + " (cannot delete root); ";
      allSuccess = false;
      continue;
    }

    // Ensure path starts with /
    if (!itemPath.startsWith("/")) {
      itemPath = "/" + itemPath;
    }

    if (!PocketDaily::Content::genericContentWriteAllowed({itemPath.c_str(), itemPath.length()})) {
      failedItems += itemPath + " (protected or unsafe content path); ";
      allSuccess = false;
      continue;
    }

    // Security check: prevent deletion of protected items
    const String itemName = itemPath.substring(itemPath.lastIndexOf('/') + 1);

    // Hidden/system files are protected
    if (itemName.startsWith(".")) {
      failedItems += itemPath + " (hidden/system file); ";
      allSuccess = false;
      continue;
    }

    // Check against explicitly protected items
    bool isProtected = false;
    for (const auto* item : HIDDEN_ITEMS) {
      if (itemName.equals(item)) {
        isProtected = true;
        break;
      }
    }
    if (isProtected) {
      failedItems += itemPath + " (protected file); ";
      allSuccess = false;
      continue;
    }

    // Check if item exists
    if (!Storage.exists(itemPath.c_str())) {
      failedItems += itemPath + " (not found); ";
      allSuccess = false;
      continue;
    }

    // Decide whether it's a directory or file by opening it
    bool success = false;
    HalFile f = Storage.open(itemPath.c_str());
    if (f && f.isDirectory()) {
      // For folders, ensure empty before removing
      HalFile entry = f.openNextFile();
      if (entry) {
        entry.close();
        f.close();
        failedItems += itemPath + " (folder not empty); ";
        allSuccess = false;
        continue;
      }
      f.close();
      success = Storage.rmdir(itemPath.c_str());
    } else {
      // It's a file (or couldn't open as dir) — remove file
      if (f) f.close();
      success = Storage.remove(itemPath.c_str());
      clearBookCache(itemPath.c_str());
      if (success) sleepImageChanged(itemPath.c_str());
    }

    if (!success) {
      failedItems += itemPath + " (deletion failed); ";
      allSuccess = false;
    }
  }

  if (allSuccess) {
    server->send(200, "text/plain", "All items deleted successfully");
  } else {
    server->send(500, "text/plain", "Failed to delete some items: " + failedItems);
  }
}

void CrossPointWebServer::handleSettingsPage() const {
  sendStaticContent(server.get(), SettingsPageHtml, sizeof(SettingsPageHtml), SettingsPageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served settings page");
}

void CrossPointWebServer::handleGetSettings() const {
  // Stream the static base settings list directly. Building the registry-aware
  // copy allocates a large vector, which can collide with File Transfer upload
  // buffers on no-PSRAM ESP32-C3 boards.
  const auto& settings = getBaseSettingsList();
  const auto& fontRegistry = sdFontSystem.registry();

  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[512];
  constexpr size_t outputSize = sizeof(output);
  bool seenFirst = false;
  JsonDocument doc;

  const auto sendSetting = [&](const SettingInfo& s) {
    if (!s.key) return;  // Skip ACTION-only entries

    doc.clear();
    doc["key"] = s.key;
    doc["name"] = I18N.get(s.nameId);
    if (s.category != StrId::STR_NONE_OPT) doc["category"] = I18N.get(s.category);

    switch (s.type) {
      case SettingType::TOGGLE: {
        doc["type"] = "toggle";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        }
        break;
      }
      case SettingType::ENUM: {
        doc["type"] = "enum";
        const bool isFontFamily = s.key && strcmp(s.key, "fontFamily") == 0;
        if (isFontFamily && fontRegistry.getFamilyCount() > 0) {
          uint8_t value = SETTINGS.fontFamily < CrossPointSettings::BUILTIN_FONT_COUNT ? SETTINGS.fontFamily : 0;
          if (SETTINGS.sdFontFamilyName[0] != '\0') {
            const auto& families = fontRegistry.getFamilies();
            for (int i = 0; i < static_cast<int>(families.size()); i++) {
              if (families[i].name == SETTINGS.sdFontFamilyName) {
                value = static_cast<uint8_t>(CrossPointSettings::BUILTIN_FONT_COUNT + i);
                break;
              }
            }
          }
          doc["value"] = static_cast<int>(value);
        } else if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        } else if (s.valueGetter) {
          doc["value"] = static_cast<int>(s.valueGetter());
        }
        JsonArray options = doc["options"].to<JsonArray>();
        if (isFontFamily && fontRegistry.getFamilyCount() > 0) {
          options.add(I18N.get(StrId::STR_NOTO_SERIF));
          options.add(I18N.get(StrId::STR_NOTO_SANS));
          for (const auto& family : fontRegistry.getFamilies()) {
            options.add(family.name);
          }
        } else if (!s.enumStringValues.empty()) {
          for (const auto& opt : s.enumStringValues) {
            options.add(opt);
          }
        } else {
          for (const auto& opt : s.enumLabels()) {
            options.add(I18N.get(opt));
          }
        }
        break;
      }
      case SettingType::VALUE: {
        doc["type"] = "value";
        if (s.valuePtr) {
          doc["value"] = static_cast<int>(SETTINGS.*(s.valuePtr));
        }
        doc["min"] = s.valueRange.min;
        doc["max"] = s.valueRange.max;
        doc["step"] = s.valueRange.step;
        break;
      }
      case SettingType::STRING: {
        doc["type"] = "string";
        if (s.stringGetter) {
          doc["value"] = s.stringGetter();
        } else if (s.stringMaxLen > 0) {
          doc["value"] = reinterpret_cast<const char*>(&SETTINGS) + s.stringOffset;
        }
        break;
      }
      default:
        return;
    }

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) {
      LOG_DBG("WEB", "Skipping oversized setting JSON for: %s", s.key);
      return;
    }

    if (seenFirst) {
      server->sendContent(",");
    } else {
      seenFirst = true;
    }
    server->sendContent(output);
    yield();                          // Yield to allow WiFi and other tasks to process during a slow send
    resetTaskWatchdogIfSubscribed();  // Reset watchdog: each sendContent() is a blocking network write
  };
  for (const auto& s : settings) sendSetting(s);
  if (CrossPointSettings::hasPowerDoubleClick()) sendSetting(buildDoublePowerButtonSetting());
  // Append the dynamic row alone, keeping the C3 streaming memory bound.
  std::vector<DictionaryEntry> dictionaries;
  DictionaryRegistry::discover(dictionaries);
  if (!dictionaries.empty()) sendSetting(buildDictionarySetting(dictionaries));

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served settings API");
}

void CrossPointWebServer::handlePostSettings() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  std::vector<DictionaryEntry> dictionaries;
  if (doc["dictionaryName"].is<int>()) DictionaryRegistry::discover(dictionaries);
  const auto& settings = getSettingsList(&sdFontSystem.registry(), &dictionaries);
  int applied = 0;

  for (const auto& s : settings) {
    if (!s.key) continue;
    if (!doc[s.key].is<JsonVariant>()) continue;

    switch (s.type) {
      case SettingType::TOGGLE: {
        const int val = doc[s.key].as<int>() ? 1 : 0;
        if (s.valuePtr) {
          SETTINGS.*(s.valuePtr) = val;
        }
        applied++;
        break;
      }
      case SettingType::ENUM: {
        const int val = doc[s.key].as<int>();
        const int maxVal = s.enumStringValues.empty() ? static_cast<int>(s.enumLabels().size())
                                                      : static_cast<int>(s.enumStringValues.size());
        if (val >= 0 && val < maxVal) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          } else if (s.valueSetter) {
            s.valueSetter(static_cast<uint8_t>(val));
          }
          applied++;
        }
        break;
      }
      case SettingType::VALUE: {
        const int val = doc[s.key].as<int>();
        if (val >= s.valueRange.min && val <= s.valueRange.max) {
          if (s.valuePtr) {
            SETTINGS.*(s.valuePtr) = static_cast<uint8_t>(val);
          }
          applied++;
        }
        break;
      }
      case SettingType::STRING: {
        const std::string val = doc[s.key].as<std::string>();
        if (s.stringSetter) {
          s.stringSetter(val);
        } else if (s.stringMaxLen > 0) {
          char* ptr = reinterpret_cast<char*>(&SETTINGS) + s.stringOffset;
          strncpy(ptr, val.c_str(), s.stringMaxLen - 1);
          ptr[s.stringMaxLen - 1] = '\0';
        }
        applied++;
        break;
      }
      default:
        break;
    }
  }

  SETTINGS.saveToFile();

  LOG_DBG("WEB", "Applied %d setting(s)", applied);
  server->send(200, "text/plain", String("Applied ") + String(applied) + " setting(s)");
}

// ---- OPDS Server API ----

void CrossPointWebServer::handleGetOpdsServers() const {
  const auto& servers = OPDS_STORE.getServers();

  // Stream JSON array incrementally to avoid allocating the full response in memory
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[512];
  constexpr size_t outputSize = sizeof(output);
  JsonDocument doc;
  bool seenFirst = false;

  for (size_t i = 0; i < servers.size(); i++) {
    doc.clear();
    doc["index"] = i;
    doc["name"] = servers[i].name;
    doc["url"] = servers[i].url;
    doc["username"] = servers[i].username;
    // Never expose passwords over the API — only indicate whether one is set
    doc["hasPassword"] = !servers[i].password.empty();

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) continue;

    // Oversized entries are skipped, so the index does not tell whether one was sent.
    if (seenFirst) server->sendContent(",");
    seenFirst = true;
    server->sendContent(output);
    yield();                          // Yield to allow WiFi and other tasks to process during a slow send
    resetTaskWatchdogIfSubscribed();  // Reset watchdog: each sendContent() is a blocking network write
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served OPDS servers API (%zu servers)", servers.size());
}

void CrossPointWebServer::handlePostOpdsServer() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  OpdsServer opdsServer;
  opdsServer.name = doc["name"] | std::string("");
  opdsServer.url = doc["url"] | std::string("");
  opdsServer.username = doc["username"] | std::string("");

  // The password field is optional in the JSON payload. When absent (vs. present but empty),
  // we preserve the existing password — the web UI omits it when the user hasn't changed it.
  bool hasPasswordField = doc["password"].is<const char*>() || doc["password"].is<std::string>();
  std::string password = doc["password"] | std::string("");

  if (doc["index"].is<int>()) {
    int idx = doc["index"].as<int>();
    if (idx < 0 || idx >= static_cast<int>(OPDS_STORE.getCount())) {
      server->send(400, "text/plain", "Invalid server index");
      return;
    }
    // Preserve existing password if not explicitly provided
    if (!hasPasswordField) {
      const auto* existing = OPDS_STORE.getServer(static_cast<size_t>(idx));
      if (existing) password = existing->password;
    }
    opdsServer.password = password;
    OPDS_STORE.updateServer(static_cast<size_t>(idx), opdsServer);
    LOG_DBG("WEB", "Updated OPDS server at index %d", idx);
  } else {
    opdsServer.password = password;
    if (!OPDS_STORE.addServer(opdsServer)) {
      server->send(400, "text/plain", "Cannot add server (limit reached)");
      return;
    }
    LOG_DBG("WEB", "Added new OPDS server: %s", opdsServer.name.c_str());
  }

  server->send(200, "text/plain", "OK");
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
void CrossPointWebServer::handleDeleteOpdsServer() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  if (!doc["index"].is<int>()) {
    server->send(400, "text/plain", "Missing index");
    return;
  }

  int idx = doc["index"].as<int>();
  if (idx < 0 || idx >= static_cast<int>(OPDS_STORE.getCount())) {
    server->send(400, "text/plain", "Invalid server index");
    return;
  }

  OPDS_STORE.removeServer(static_cast<size_t>(idx));
  LOG_DBG("WEB", "Deleted OPDS server at index %d", idx);
  server->send(200, "text/plain", "OK");
}

// ---- Wi-Fi Credentials API ----

void CrossPointWebServer::handleGetWifiNetworks() const {
  const auto credentials = WIFI_STORE.getCredentialSummaries();

  // Stream JSON array incrementally to avoid allocating the full response in memory
  server->setContentLength(CONTENT_LENGTH_UNKNOWN);
  server->send(200, "application/json", "");
  server->sendContent("[");

  char output[320];
  constexpr size_t outputSize = sizeof(output);
  JsonDocument doc;

  for (size_t i = 0; i < credentials.size(); i++) {
    doc.clear();
    doc["index"] = i;
    doc["ssid"] = credentials[i].ssid;
    // Never expose Wi-Fi passwords over the API — only indicate whether one is set
    doc["hasPassword"] = credentials[i].hasPassword;
    doc["isLastConnected"] = credentials[i].isLastConnected;

    const size_t written = serializeJson(doc, output, outputSize);
    if (written >= outputSize) continue;

    if (i > 0) server->sendContent(",");
    server->sendContent(output);
    yield();                          // Yield to allow WiFi and other tasks to process during a slow send
    resetTaskWatchdogIfSubscribed();  // Reset watchdog: each sendContent() is a blocking network write
  }

  server->sendContent("]");
  server->sendContent("");
  LOG_DBG("WEB", "Served Wi-Fi credentials API (%zu network(s))", credentials.size());
}

void CrossPointWebServer::handlePostWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  std::string ssid = doc["ssid"] | std::string("");
  if (ssid.empty()) {
    server->send(400, "text/plain", "SSID is required");
    return;
  }

  // The password field is optional in the JSON payload. When absent (vs. present but empty),
  // preserve the existing password for updates. Empty passwords are valid for open networks.
  bool hasPasswordField = doc["password"].is<const char*>() || doc["password"].is<std::string>();
  std::string password = doc["password"] | std::string("");

  if (doc["index"].is<int>()) {
    int idx = doc["index"].as<int>();
    if (idx < 0) {
      server->send(400, "text/plain", "Invalid network index");
      return;
    }
    const auto credential = WIFI_STORE.getCredentialAt(static_cast<size_t>(idx));
    if (!credential) {
      server->send(400, "text/plain", "Invalid network index");
      return;
    }

    const std::string oldSsid = credential->ssid;
    if (!hasPasswordField) {
      password = credential->password;
    }

    bool ok = true;
    if (oldSsid != ssid) {
      ok = WIFI_STORE.removeCredential(oldSsid) && WIFI_STORE.addCredential(ssid, password);
    } else {
      ok = WIFI_STORE.addCredential(ssid, password);
    }

    if (!ok) {
      server->send(400, "text/plain", "Failed to update Wi-Fi network");
      return;
    }

    LOG_DBG("WEB", "Updated Wi-Fi network at index %d (SSID: %s)", idx, ssid.c_str());
  } else {
    if (!WIFI_STORE.addCredential(ssid, password)) {
      server->send(400, "text/plain", "Cannot add network (limit reached)");
      return;
    }
    LOG_DBG("WEB", "Added Wi-Fi network: %s", ssid.c_str());
  }

  server->send(200, "text/plain", "OK");
}

// Uses POST (not HTTP DELETE) because ESP32 WebServer doesn't support DELETE with body.
void CrossPointWebServer::handleDeleteWifiNetwork() {
  if (!server->hasArg("plain")) {
    server->send(400, "text/plain", "Missing JSON body");
    return;
  }

  const String body = server->arg("plain");
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, body);
  if (err) {
    server->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
    return;
  }

  if (!doc["index"].is<int>()) {
    server->send(400, "text/plain", "Missing index");
    return;
  }

  int idx = doc["index"].as<int>();
  if (idx < 0) {
    server->send(400, "text/plain", "Invalid network index");
    return;
  }
  const auto ssid = WIFI_STORE.getSsidAt(static_cast<size_t>(idx));
  if (!ssid) {
    server->send(400, "text/plain", "Invalid network index");
    return;
  }

  if (!WIFI_STORE.removeCredential(*ssid)) {
    server->send(400, "text/plain", "Failed to delete Wi-Fi network");
    return;
  }

  LOG_DBG("WEB", "Deleted Wi-Fi network at index %d (SSID: %s)", idx, ssid->c_str());
  server->send(200, "text/plain", "OK");
}

// WebSocket callback trampoline
void CrossPointWebServer::wsEventCallback(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (wsInstance) {
    wsInstance->onWebSocketEvent(num, type, payload, length);
  }
}

// WebSocket event handler for fast binary uploads
// Protocol:
//   1. Client sends TEXT message: "START:<filename>:<size>:<path>"
//   2. Client sends BINARY messages with file data chunks
//   3. Server sends TEXT "PROGRESS:<received>:<total>" after each chunk
//   4. Server sends TEXT "DONE" or "ERROR:<message>" when complete
void CrossPointWebServer::onWebSocketEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_DISCONNECTED:
      LOG_DBG("WS", "Client %u disconnected", num);
      liveStudio.onWsDisconnected(num);
      // Only clean up if this is the client that owns the active upload.
      // A new client may have already started a fresh upload before this
      // DISCONNECTED event fires (race condition on quick cancel + retry).
      if (num == wsUploadClientNum && wsUploadInProgress && wsUploadFile) {
        abortWsUpload("WS");
      }
      break;
    case WStype_CONNECTED: {
      liveStudio.onWsConnected(num);
      break;
    }

    case WStype_TEXT: {
      // Live Studio v1 JSON control messages win over the legacy upload
      // grammar on every profile; the service reports whether it consumed
      // the payload.
      if (liveStudio.onWsText(num, payload, length)) break;
      if (profile != CrossPointWebServerProfile::FULL) break;

      // Parse control messages
      String msg = String((char*)payload);
      LOG_DBG("WS", "Text from client %u: %s", num, msg.c_str());

      if (msg.startsWith("START:")) {
        // Reject any START while an upload is already active to prevent
        // leaking the open wsUploadFile handle (owning client re-START included)
        if (fileMutationBusy()) {
          wsServer->sendTXT(num, "ERROR:Upload already in progress");
          break;
        }

        // Parse: START:<filename>:<size>:<path>
        int firstColon = msg.indexOf(':', 6);
        int secondColon = msg.indexOf(':', firstColon + 1);

        if (firstColon > 0 && secondColon > 0) {
          wsUploadFileName = msg.substring(6, firstColon);
          if (!FsHelpers::isSafePathComponent(wsUploadFileName)) {
            LOG_DBG("WS", "START rejected: invalid filename '%s'", wsUploadFileName.c_str());
            wsServer->sendTXT(num, "ERROR:Invalid file name");
            return;
          }
          String sizeToken = msg.substring(firstColon + 1, secondColon);
          bool sizeValid = sizeToken.length() > 0;
          int digitStart = (sizeValid && sizeToken[0] == '+') ? 1 : 0;
          if (digitStart > 0 && sizeToken.length() < 2) sizeValid = false;
          for (int i = digitStart; i < (int)sizeToken.length() && sizeValid; i++) {
            if (!isdigit((unsigned char)sizeToken[i])) sizeValid = false;
          }
          if (!sizeValid) {
            LOG_DBG("WS", "START rejected: invalid size token '%s'", sizeToken.c_str());
            wsServer->sendTXT(num, "ERROR:Invalid START format");
            return;
          }
          wsUploadSize = sizeToken.toInt();
          wsUploadPath = normalizeWebPath(msg.substring(secondColon + 1));
          wsUploadReceived = 0;
          wsLastProgressSent = 0;
          wsUploadStartTime = millis();

          String filePath = wsUploadPath;
          if (!filePath.endsWith("/")) filePath += "/";
          filePath += wsUploadFileName;

          if (!PocketDaily::Content::genericContentWriteAllowed({filePath.c_str(), filePath.length()}) ||
              !PocketDaily::Content::contentWriteWithinBudget({filePath.c_str(), filePath.length()}, 0, wsUploadSize)) {
            wsServer->sendTXT(num, "ERROR:Protected or unsafe content path");
            wsUploadInProgress = false;
            wsUploadClientNum = 255;
            return;
          }
          resetTaskWatchdogIfSubscribed();
          if (Storage.exists(filePath.c_str())) {
            LOG_DBG("WS", "Upload collision: %s", filePath.c_str());
            wsServer->sendTXT(num, "ERROR:File already exists: " + wsUploadFileName);
            return;
          }

          LOG_DBG("WS", "Starting upload: %s (%d bytes) to %s", wsUploadFileName.c_str(), wsUploadSize,
                  filePath.c_str());

          // Open file for writing
          resetTaskWatchdogIfSubscribed();
          if (!Storage.openFileForWrite("WS", filePath, wsUploadFile)) {
            wsServer->sendTXT(num, "ERROR:Failed to create file");
            wsUploadInProgress = false;
            wsUploadClientNum = 255;
            return;
          }
          resetTaskWatchdogIfSubscribed();

          // Zero-byte upload: complete immediately without waiting for BIN frames
          if (wsUploadSize == 0) {
            // Explicit close() required: file-scope global persists beyond function scope
            wsUploadFile.close();
            wsLastCompleteName = wsUploadFileName;
            wsLastCompleteSize = 0;
            wsLastCompleteAt = millis();
            LOG_DBG("WS", "Zero-byte upload complete: %s", filePath.c_str());
            clearBookCache(filePath.c_str());
            sleepImageChanged(filePath.c_str());
            if (isLibraryBookFile(wsUploadFileName)) library::markLibraryIndexDirty();
            wsServer->sendTXT(num, "DONE");
            wsLastProgressSent = 0;
            break;
          }

          wsUploadClientNum = num;
          wsUploadInProgress = true;
          wsServer->sendTXT(num, "READY");
        } else {
          wsServer->sendTXT(num, "ERROR:Invalid START format");
        }
      }
      break;
    }

    case WStype_BIN: {
      // The binary upload path belongs to the legacy browser surface only.
      if (profile != CrossPointWebServerProfile::FULL) break;
      if (!wsUploadInProgress || !wsUploadFile || num != wsUploadClientNum) {
        wsServer->sendTXT(num, "ERROR:No upload in progress");
        return;
      }

      // Write binary data directly to file
      size_t remaining = wsUploadSize - wsUploadReceived;
      if (length > remaining) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Upload overflow");
        return;
      }
      resetTaskWatchdogIfSubscribed();
      size_t written = wsUploadFile.write(payload, length);
      resetTaskWatchdogIfSubscribed();

      if (written != length) {
        abortWsUpload("WS");
        wsServer->sendTXT(num, "ERROR:Write failed - disk full?");
        return;
      }

      wsUploadReceived += written;

      // Send progress update (every 64KB or at end)
      if (wsUploadReceived - wsLastProgressSent >= 65536 || wsUploadReceived >= wsUploadSize) {
        String progress = "PROGRESS:" + String(wsUploadReceived) + ":" + String(wsUploadSize);
        wsServer->sendTXT(num, progress);
        wsLastProgressSent = wsUploadReceived;
      }

      // Check if upload complete
      if (wsUploadReceived >= wsUploadSize) {
        // Explicit close() required: file-scope global persists beyond function scope
        wsUploadFile.close();
        wsUploadInProgress = false;
        wsUploadClientNum = 255;

        wsLastCompleteName = wsUploadFileName;
        wsLastCompleteSize = wsUploadSize;
        wsLastCompleteAt = millis();

        unsigned long elapsed = millis() - wsUploadStartTime;
        float kbps = (elapsed > 0) ? (wsUploadSize / 1024.0) / (elapsed / 1000.0) : 0;

        LOG_DBG("WS", "Upload complete: %s (%d bytes in %lu ms, %.1f KB/s)", wsUploadFileName.c_str(), wsUploadSize,
                elapsed, kbps);

        // Clear epub cache after uploading the file
        String filePath = wsUploadPath;
        if (!filePath.endsWith("/")) filePath += "/";
        filePath += wsUploadFileName;
        clearBookCache(filePath.c_str());
        sleepImageChanged(filePath.c_str());
        if (isLibraryBookFile(wsUploadFileName)) library::markLibraryIndexDirty();

        wsServer->sendTXT(num, "DONE");
        wsLastProgressSent = 0;
      }
      break;
    }

    default:
      break;
  }
}

// --- Font management handlers ---

void CrossPointWebServer::handleFontsPage() const {
  sendStaticContent(server.get(), FontsPageHtml, sizeof(FontsPageHtml), FontsPageHtmlETag, "text/html");
  LOG_DBG("WEB", "Served fonts page");
}

void CrossPointWebServer::handleFontList() const {
  // Pick up any uploads/deletes that happened since the last reader load.
  const_cast<SdCardFontSystem&>(sdFontSystem).refreshIfDirty();
  const auto& families = sdFontSystem.registry().getFamilies();

  JsonDocument doc;
  JsonArray arr = doc["families"].to<JsonArray>();
  doc["maxFamilies"] = SdCardFontRegistry::MAX_SD_FAMILIES;

  for (const auto& family : families) {
    JsonObject fObj = arr.add<JsonObject>();
    fObj["name"] = family.name;

    JsonArray sizes = fObj["sizes"].to<JsonArray>();
    for (uint8_t s : family.availableSizes()) {
      sizes.add(s);
    }

    JsonArray files = fObj["files"].to<JsonArray>();
    for (const auto& file : family.files) {
      JsonObject fileObj = files.add<JsonObject>();
      // Extract filename from full path
      const char* name = strrchr(file.path.c_str(), '/');
      fileObj["name"] = name ? name + 1 : file.path.c_str();

      // Stat the file for size
      HalFile f;
      if (Storage.openFileForRead("WEB", file.path.c_str(), f)) {
        fileObj["size"] = static_cast<unsigned long>(f.size());
        f.close();
      } else {
        fileObj["size"] = 0;
      }
    }
  }

  String json;
  serializeJson(doc, json);
  server->send(200, "application/json", json);
}

void CrossPointWebServer::handleFontUploadData() {
  HTTPUpload& upload = server->upload();

  switch (upload.status) {
    case UPLOAD_FILE_START: {
      resetTaskWatchdogIfSubscribed();
      String family = server->arg("family");
      fontUpload.file = HalFile();
      fontUpload.familyName.clear();
      fontUpload.filePath.clear();
      fontUpload.valid = false;
      fontUpload.magicChecked = false;
      fontUpload.bytesWritten = 0;
      fontUpload.bufferPos = 0;
      fontUpload.buffer.reset();

      if (!FontInstaller::isValidFamilyName(family.c_str())) {
        LOG_ERR("WEB", "Invalid font family name: %s", family.c_str());
        break;
      }

      String filename = upload.filename;
      filename.replace(' ', '_');
      // Validate filename: rejects path traversal (../, /, \) and enforces
      // a .cpfont basename of alphanumeric + hyphen + underscore. Without
      // this an attacker could supply "../../.crosspoint/settings.json" as
      // a "filename" and have it written outside the fonts directory.
      if (!FontInstaller::isValidCpfontFilename(filename.c_str())) {
        LOG_ERR("WEB", "Invalid font filename: %s", filename.c_str());
        break;
      }

      fontUpload.familyName = family.c_str();

      // Create a temporary FontInstaller for directory creation
      FontInstaller installer(sdFontSystem.registry());
      if (!installer.ensureFamilyDir(family.c_str())) {
        LOG_ERR("WEB", "Failed to create font family dir");
        break;
      }

      char path[128];
      FontInstaller::buildFontPath(family.c_str(), filename.c_str(), path, sizeof(path));
      fontUpload.filePath = path;

      fontUpload.buffer = makeUniqueNoThrow<uint8_t[]>(FontUploadState::BUFFER_SIZE);
      if (!fontUpload.buffer) {
        LOG_ERR("WEB", "Not enough memory for font upload buffer");
        break;
      }

      if (!Storage.openFileForWrite("WEB", path, fontUpload.file)) {
        fontUpload.buffer.reset();
        LOG_ERR("WEB", "Failed to open font file for write: %s", path);
        break;
      }

      fontUpload.valid = true;
      LOG_DBG("WEB", "Font upload started: %s -> %s", filename.c_str(), path);
      break;
    }

    case UPLOAD_FILE_WRITE: {
      if (!fontUpload.valid) break;
      resetTaskWatchdogIfSubscribed();

      // Validate magic bytes on first chunk only
      if (!fontUpload.magicChecked && upload.currentSize >= 8) {
        if (memcmp(upload.buf, "CPFONT\0\0", 8) != 0) {
          LOG_ERR("WEB", "Invalid .cpfont magic bytes");
          fontUpload.valid = false;
          break;
        }
        fontUpload.magicChecked = true;
      }

      // Buffer writes for efficiency
      size_t remaining = upload.currentSize;
      const uint8_t* src = upload.buf;
      while (remaining > 0) {
        size_t space = FontUploadState::BUFFER_SIZE - fontUpload.bufferPos;
        size_t chunk = (remaining < space) ? remaining : space;
        memcpy(fontUpload.buffer.get() + fontUpload.bufferPos, src, chunk);
        fontUpload.bufferPos += chunk;
        src += chunk;
        remaining -= chunk;

        if (fontUpload.bufferPos >= FontUploadState::BUFFER_SIZE) {
          fontUpload.file.write(fontUpload.buffer.get(), fontUpload.bufferPos);
          fontUpload.bytesWritten += fontUpload.bufferPos;
          fontUpload.bufferPos = 0;
          resetTaskWatchdogIfSubscribed();
        }
      }
      break;
    }

    case UPLOAD_FILE_END: {
      // Flush remaining buffer
      if (fontUpload.valid && fontUpload.bufferPos > 0) {
        fontUpload.file.write(fontUpload.buffer.get(), fontUpload.bufferPos);
        fontUpload.bytesWritten += fontUpload.bufferPos;
        fontUpload.bufferPos = 0;
      }
      if (fontUpload.file.isOpen()) {
        fontUpload.file.close();
      }

      if (!fontUpload.valid && !fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }
      fontUpload.buffer.reset();

      LOG_DBG("WEB", "Font upload end: valid=%d, %zu bytes", fontUpload.valid, fontUpload.bytesWritten);
      break;
    }

    case UPLOAD_FILE_ABORTED: {
      if (fontUpload.file) {
        fontUpload.file.close();
      }
      if (!fontUpload.filePath.empty()) {
        Storage.remove(fontUpload.filePath.c_str());
      }
      fontUpload.buffer.reset();
      fontUpload.valid = false;
      LOG_DBG("WEB", "Font upload aborted");
      break;
    }
  }
}

void CrossPointWebServer::handleFontUpload() {
  if (fontUpload.valid) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Font upload complete: %s", fontUpload.filePath.c_str());
  } else {
    server->send(400, "application/json", "{\"error\":\"Invalid .cpfont file\"}");
  }
}

void CrossPointWebServer::handleCompanionFontList() {
  noteClientActivity();
  // Fonts the app sent through the Pocket upload stream are not announced to
  // the registry; rescan so the list matches the card.
  sdFontSystem.markRegistryDirty();
  handleFontList();
}

void CrossPointWebServer::handleCompanionFontDelete() {
  noteClientActivity();
  if (fileMutationBusy()) {
    server->send(409, "application/json", "{\"error\":\"Reader is busy\"}");
    return;
  }
  handleFontDelete();
}

void CrossPointWebServer::handleCompanionFontSettings() {
  noteClientActivity();
  if (fileMutationBusy()) {
    server->send(409, "text/plain", "Reader is busy");
    return;
  }
  using namespace PocketDaily::Web;
  ReaderFontOptions options;
  {
    const String body = server->arg("plain");
    if (!parseReaderFontOptions(body.c_str(), body.length(), options)) {
      server->send(400, "text/plain", "Only reader font settings");
      return;
    }
  }
  const auto& registry = sdFontSystem.registry();
  // Match the option labels the client saw before either setting changes.
  const auto sizes =
      options.size < 0 ? std::vector<uint8_t>{} : readerFontPointSizes(&registry, SETTINGS.sdFontFamilyName);
  const auto result = applyReaderFontOptions(options, SETTINGS, registry.getFamilies(), sizes);
  if (result == FontResult::Invalid) {
    server->send(400, "text/plain", "Invalid reader font option");
    return;
  }
  if (result == FontResult::SaveFailed) {
    server->send(503, "text/plain", "Could not save reader font settings");
    return;
  }
  const int applied = (options.family >= 0) + (options.size >= 0);
  server->send(200, "text/plain", String("Applied ") + String(applied) + " setting(s)");
}

void CrossPointWebServer::handleFontDelete() {
  String body = server->arg("plain");
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);

  if (err || !doc["family"].is<const char*>()) {
    server->send(400, "application/json", "{\"error\":\"Invalid request\"}");
    return;
  }

  const char* familyName = doc["family"];
  FontInstaller installer(sdFontSystem.registry());
  auto result = installer.deleteFamily(familyName);

  if (result == FontInstaller::Error::OK) {
    sdFontSystem.markRegistryDirty();
    server->send(200, "application/json", "{\"ok\":true}");
    LOG_DBG("WEB", "Deleted font family: %s", familyName);
  } else {
    server->send(500, "application/json", "{\"error\":\"Delete failed\"}");
    LOG_ERR("WEB", "Failed to delete font family: %s", familyName);
  }
}
