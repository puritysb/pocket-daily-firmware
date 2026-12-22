#include "ClippingFile.h"

#include <HalStorage.h>
#include <Logging.h>

namespace ClippingFile {
namespace {

constexpr const char* backup = "/clippings/highlights.jsonl.bak";

// Recover the original after a reset between the two renames.
bool recover() {
  if (!Storage.exists(backup)) return true;
  if (Storage.exists(kFilePath)) return Storage.remove(backup);
  return Storage.rename(backup, kFilePath);
}

bool readNextLine(HalFile& file, std::string& line) {
  line.clear();
  char ch = 0;
  bool any = false;
  while (file.read(&ch, 1) == 1) {
    any = true;
    if (ch == '\n') break;
    if (ch == '\r') continue;
    if (line.size() <= kMaxLineBytes) {
      line.push_back(ch);
    }
  }
  return any;
}

bool containsId(const std::string& id) {
  if (id.empty() || !Storage.exists(kFilePath)) return false;
  HalFile f;
  if (!Storage.openFileForRead("CLIP", kFilePath, f)) return false;
  std::string line;
  line.reserve(256);
  ClippingEntry parsed;
  while (readNextLine(f, line)) {
    if (line.empty()) continue;
    if (ClippingStore::parseJsonLine(line, parsed) && parsed.id == id) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::string latestText() {
  if (!recover() || !Storage.exists(kFilePath)) return {};
  auto file = Storage.open(kFilePath);
  if (!file) return {};
  std::string line;
  const auto bytes = file.size();
  if (bytes > kMaxLineBytes + 2) {
    if (!file.seek(bytes - kMaxLineBytes - 2)) return {};
    readNextLine(file, line);
  }
  ClippingEntry entry;
  std::string result;
  while (readNextLine(file, line)) {
    if (line.size() <= kMaxLineBytes && ClippingStore::parseJsonLine(line, entry)) result.swap(entry.text);
  }
  return result;
}

bool append(const ClippingEntry& entry) {
  if (!recover() || entry.text.empty() || entry.bookPath.size() > ClippingEntry::MAX_FIELD_BYTES ||
      entry.xpointer.size() > ClippingEntry::MAX_FIELD_BYTES)
    return false;

  ClippingEntry normalized = entry;
  if (normalized.id.empty()) {
    normalized.id = ClippingStore::makeId(normalized.bookDigest, normalized.bookPath, normalized.spineIndex,
                                          normalized.page, normalized.text);
  }
  if (containsId(normalized.id)) {
    LOG_DBG("CLIP", "Skipping duplicate clipping id=%s", normalized.id.c_str());
    return true;
  }

  Storage.mkdir(kDirPath);
  const std::string line = ClippingStore::formatJsonLine(normalized) + "\n";

  if (line.size() > kMaxLineBytes + 1) return false;
  HalFile f = Storage.open(kFilePath, O_RDWR | O_CREAT | O_AT_END);
  if (!f) {
    LOG_ERR("CLIP", "Failed to open %s for append", kFilePath);
    return false;
  }
  const size_t written = f.write(reinterpret_cast<const uint8_t*>(line.data()), line.size());
  f.flush();
  f.close();
  if (written != line.size()) {
    LOG_ERR("CLIP", "Short write to %s (%zu/%zu)", kFilePath, written, line.size());
    return false;
  }
  LOG_INF("CLIP", "Saved clipping id=%s (%zu bytes)", normalized.id.c_str(), normalized.text.size());
  return true;
}

bool loadAll(std::vector<ClippingEntry>& out, size_t maxEntries) {
  out.clear();
  if (!recover()) return false;
  if (!Storage.exists(kFilePath)) return true;

  HalFile f;
  if (!Storage.openFileForRead("CLIP", kFilePath, f)) return false;

  std::string line;
  line.reserve(256);
  while (out.size() < maxEntries && readNextLine(f, line)) {
    if (line.empty()) continue;
    ClippingEntry entry;
    if (ClippingStore::parseJsonLine(line, entry)) {
      out.push_back(std::move(entry));
    }
  }
  return true;
}

bool loadBook(const std::string& path, size_t skip, size_t limit, std::vector<ClippingEntry>& entries, bool& more) {
  entries.clear();
  more = false;
  if (!recover()) return false;
  if (!Storage.exists(kFilePath)) return true;
  HalFile f;
  if (!Storage.openFileForRead("CLIP", kFilePath, f)) return false;
  std::string line;
  while (readNextLine(f, line)) {
    ClippingEntry entry;
    if (!ClippingStore::parseJsonLine(line, entry) || entry.bookPath != path) continue;
    if (skip) {
      --skip;
      continue;
    }
    if (entries.size() == limit) {
      more = true;
      break;
    }
    entries.push_back(std::move(entry));
  }
  return true;
}

bool removeById(const std::string& id) {
  if (!recover()) return false;
  if (id.empty() || !Storage.exists(kFilePath)) return false;

  static constexpr const char* kTempPath = "/clippings/highlights.jsonl.tmp";
  bool removed = false;
  {
    HalFile src;
    if (!Storage.openFileForRead("CLIP", kFilePath, src)) return false;
    HalFile dst;
    if (!Storage.openFileForWrite("CLIP", kTempPath, dst)) return false;

    std::string line;
    line.reserve(256);
    ClippingEntry entry;
    const auto originalSize = src.size();
    while (readNextLine(src, line)) {
      if (line.size() > kMaxLineBytes) return false;
      if (line.empty()) continue;
      if (ClippingStore::parseJsonLine(line, entry) && entry.id == id) {
        removed = true;
        continue;
      }
      const std::string outLine = line + "\n";
      if (dst.write(reinterpret_cast<const uint8_t*>(outLine.data()), outLine.size()) != outLine.size()) {
        dst.close();
        Storage.remove(kTempPath);
        return false;
      }
    }
    if (src.position() != originalSize) return false;
    dst.flush();
  }

  if (!removed) {
    Storage.remove(kTempPath);
    return false;
  }
  if (Storage.exists(backup) || !Storage.rename(kFilePath, backup)) return false;
  if (!Storage.rename(kTempPath, kFilePath)) {
    Storage.rename(backup, kFilePath);
    LOG_ERR("CLIP", "Failed to replace %s after delete", kFilePath);
    return false;
  }
  Storage.remove(backup);
  return true;
}

}  // namespace ClippingFile
