#include "BookCacheIdentity.h"

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>

namespace BookCacheIdentity {
namespace {
constexpr uint32_t MAGIC = 0x31494250;  // "PBI1"
// An EPUB ends with its ZIP directory, which holds a checksum of every file inside.
constexpr size_t HEAD_BYTES = 4 * 1024;
constexpr size_t TAIL_BYTES = 64 * 1024;

struct Record {
  uint32_t magic = 0;
  uint32_t size = 0;
  uint32_t modified = 0;
  uint32_t digest = 0;
};

enum class Match : uint8_t { Same, Copied, Replaced, Unrecorded, Unreadable };

std::string recordPath(const std::string& cachePath) { return cachePath + "/source.bin"; }

// FNV-1a over [offset, offset + count).
bool digestRange(HalFile& file, const size_t offset, size_t count, uint32_t& digest) {
  if (!file.seek(offset)) return false;
  uint8_t chunk[128];
  while (count > 0) {
    const size_t want = std::min(count, sizeof(chunk));
    if (file.read(chunk, want) != static_cast<int>(want)) return false;
    for (size_t i = 0; i < want; ++i) digest = (digest ^ chunk[i]) * 16777619u;
    count -= want;
  }
  return true;
}

bool digestBook(HalFile& file, uint32_t& digest) {
  const size_t size = file.size();
  const size_t head = std::min(size, HEAD_BYTES);
  const size_t tail = std::min(size - head, TAIL_BYTES);
  digest = 2166136261u;
  return digestRange(file, 0, head, digest) && digestRange(file, size - tail, tail, digest);
}

bool loadRecord(const char* path, Record& record) {
  if (!Storage.exists(path)) return false;
  HalFile file = Storage.open(path, O_RDONLY);
  return file && file.size() == sizeof(record) && file.read(&record, sizeof(record)) == sizeof(record) &&
         record.magic == MAGIC;
}

enum class Purpose : uint8_t { Inspect, Refresh };

// Home and Sync only inspect the cache. Avoid sampling an unrecorded book on every redraw.
Match compare(const std::string& path, const char* source, Record& current, const Purpose purpose) {
  Record saved;
  const bool recorded = loadRecord(source, saved);
  if (purpose == Purpose::Inspect && !recorded) return Match::Unrecorded;

  HalFile book = Storage.open(path.c_str(), O_RDONLY);
  if (!book || book.isDirectory()) return Match::Unreadable;
  current.magic = MAGIC;
  current.size = static_cast<uint32_t>(book.size());
  current.modified = book.modificationTime();

  if (purpose == Purpose::Inspect && saved.size != current.size) return Match::Replaced;
  if (recorded && saved.size == current.size && saved.modified == current.modified) return Match::Same;
  if (!digestBook(book, current.digest)) return Match::Unreadable;
  if (!recorded) return Match::Unrecorded;
  return saved.size == current.size && saved.digest == current.digest ? Match::Copied : Match::Replaced;
}

// Renaming first keeps an interrupted removal from leaving old files under the live
// name without their record. Clearing all book caches also finds the renamed folder.
bool removeCache(const std::string& cachePath) {
  const std::string old = cachePath + ".old";
  if (Storage.exists(old.c_str()) && !Storage.removeDir(old.c_str())) return false;
  if (!Storage.rename(cachePath.c_str(), old.c_str())) return false;
  if (!Storage.removeDir(old.c_str())) LOG_ERR("BKID", "Old cache left at %s", old.c_str());
  return true;
}
}  // namespace

bool isReplaced(const std::string& path, const std::string& cachePath) {
  Record current;
  return compare(path, recordPath(cachePath).c_str(), current, Purpose::Inspect) == Match::Replaced;
}

bool isEpubReplaced(const std::string& path) {
  if (!FsHelpers::hasEpubExtension(path)) return false;
  // Match Epub's device cache path without putting an Epub or a new string on the paint path.
  char source[64];
  snprintf(source, sizeof(source), "/.crosspoint/epub_%zu/source.bin", std::hash<std::string>{}(path));
  Record current;
  return compare(path, source, current, Purpose::Inspect) == Match::Replaced;
}

bool refresh(const std::string& path, const std::string& cachePath) {
  Record current;
  const auto source = recordPath(cachePath);
  const Match match = compare(path, source.c_str(), current, Purpose::Refresh);
  if (match == Match::Same || match == Match::Unreadable) return false;
  if (match == Match::Replaced) {
    if (!removeCache(cachePath)) {
      LOG_ERR("BKID", "Could not remove the cache of a replaced book: %s", cachePath.c_str());
      return false;  // The old record stays, so the next open tries again.
    }
    LOG_INF("BKID", "Book was replaced; rebuilding its cache");
  }
  if (!Storage.exists(cachePath.c_str())) Storage.mkdir(cachePath.c_str());
  HalFile file = Storage.open(source.c_str(), O_WRITE | O_CREAT | O_TRUNC);
  if (!file || file.write(&current, sizeof(current)) != sizeof(current))
    LOG_ERR("BKID", "Could not record the book for %s", cachePath.c_str());
  return match == Match::Replaced;
}

}  // namespace BookCacheIdentity
