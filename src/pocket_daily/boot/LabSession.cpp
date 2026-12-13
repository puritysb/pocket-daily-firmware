#include "LabSession.h"

#ifdef POCKET_READER_LAB
#include <Arduino.h>
#include <HalStorage.h>
#include <RecentBooksStore.h>
#include <mbedtls/sha256.h>
#include <nvs.h>

#include <algorithm>
#include <cstring>

#include "CrossPointState.h"
#include "activities/ActivityManager.h"
#include "activities/RenderLock.h"
#include "activities/reader/EpubReaderActivity.h"
#include "network/FirmwareFlasher.h"
#ifndef SIMULATOR
#include <LabEnrollment.h>
#endif

// Opt-in developer build only. No network command, supplied path, or synthetic history.
namespace PocketDaily::LabSession {
namespace {
constexpr char book[] = "/I Am a Cat (KO).epub";
const char* phase = "idle";
bool active = false;
uint32_t began, lastAt;
int spine = -1, page = -1;
unsigned rendered;

bool matches(const char* expected) {
  if (!expected || strlen(expected) != 64) return false;
  phase = "position";
  const auto cache = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(book));
  if (Storage.exists((cache + "/progress.bin").c_str())) return false;
  phase = "file";
  HalFile file = Storage.open(book);
  if (!file || file.isDirectory() || !file.size() || file.size() > 4 * 1024 * 1024) return false;
  phase = "digest";
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  bool ok = mbedtls_sha256_starts(&ctx, 0) == 0;
  size_t remaining = file.size();
  // Called before starting the radio, with no transfer client or flash job.
  auto* buf = firmware_flash::sharedStagingBuffer();
  while (ok && remaining) {
    const size_t n = std::min(remaining, firmware_flash::STAGING_BUFFER_BYTES);
    ok = file.read(buf, n) == static_cast<int>(n) && mbedtls_sha256_update(&ctx, buf, n) == 0;
    remaining -= n;
    feedLoopWDT();
    delay(1);
  }
  uint8_t digest[32];
  ok = ok && mbedtls_sha256_finish(&ctx, digest) == 0;
  mbedtls_sha256_free(&ctx);
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned i = 0; ok && i < 32; ++i)
    ok = expected[i * 2] == hex[digest[i] >> 4] && expected[i * 2 + 1] == hex[digest[i] & 15];
  return ok;
}
}  // namespace

const char* result() { return phase; }

bool start() {
  if (active || rendered) return false;
  phase = "enrollment";
#ifdef SIMULATOR
  const char* sha = getenv("POCKET_LAB_BOOK_SHA");
  if (!sha) return false;
#else
  if (!labEnrolled(static_cast<uint32_t>(ESP.getEfuseMac()))) return false;
  const char* sha = labBookSha;
#endif
  phase = "history";
  if (!RECENT_BOOKS.getBooks().empty()) return false;
  const bool stale = !APP_STATE.openEpubPath.empty();
  phase = "open";
  if (stale && Storage.exists(APP_STATE.openEpubPath.c_str())) return false;
  if (!matches(sha)) return false;
  phase = "storage";
  // read1 could be consumed by the old Sync exit restart before the first frame.
  // The corrected trial has a separate one-shot marker. All existing book,
  // history, saved-position and content checks above still apply.
  nvs_handle_t h;
  if (nvs_open("pdreadlab", NVS_READWRITE, &h) != ESP_OK) return false;
  uint8_t used = 0;
  const bool once = nvs_get_u8(h, "read2", &used) == ESP_ERR_NVS_NOT_FOUND && nvs_set_u8(h, "read2", 1) == ESP_OK &&
                    nvs_commit(h) == ESP_OK;
  nvs_close(h);
  if (!once) {
    phase = used ? "consumed" : "commit";
    return false;
  }
  phase = stale ? "stale-open" : "opening";
  began = lastAt = millis();
  active = true;
  activityManager.goToReader(book);
  return true;
}

void observe(EpubReaderActivity& reader, std::string_view path) {
  if (!active || path != book || millis() - lastAt < 500 || rendered >= 27) return;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) return;
    const auto info = reader.getScreenshotInfo();
    if (!info.pageRendered || (spine == info.spineIndex && page == info.currentPage)) return;
    spine = info.spineIndex;
    page = info.currentPage;
  }
  lastAt = millis();
  ++rendered;
  if (rendered < 27 && reader.pageTurn(true)) activityManager.requestUpdate();
}

void loop() {
  if (!active || (rendered < 27 && millis() - began < 60000)) return;
  active = false;
  phase = rendered == 0                      ? "no-frame"
          : rendered < 27                    ? "partial"
          : strcmp(phase, "stale-open") == 0 ? "recovered"
                                             : "complete";
  if (activityManager.isReaderActivity()) activityManager.goToPocketNearbySync(true);
}
}  // namespace PocketDaily::LabSession
#endif
