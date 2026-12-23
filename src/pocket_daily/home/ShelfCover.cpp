#include "ShelfCover.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <Logging.h>
#include <Memory.h>
#include <Xtc.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "GrayRows.h"
#include "RecentBooksStore.h"
#include "SyncCoverCache.h"
#include "pocket_daily/home/HomeInputs.h"

namespace PocketDaily::Home {
namespace {
// Stable while Home or Sync is active. No directory walks or EPUB parsing
// in rendering, layout reads, or HTTP cover chunk requests.
std::unique_ptr<RecentBook> suggestion;

bool firstBook(const char* directory, RecentBook& result) {
  auto root = Storage.open(directory, O_RDONLY);
  if (!root || !root.isDirectory()) return false;
  // Reuse the bounded path allocation for each filename, off the task stack.
  result.path.resize(RECENT_PATH_BYTES);
  const auto prefix = strlen(directory);
  memcpy(result.path.data(), directory, prefix);
  auto* name = result.path.data() + prefix;
  const auto capacity = RECENT_PATH_BYTES - prefix;
  for (int remaining = 64; remaining > 0; --remaining) {
    auto entry = root.openNextFile();
    if (!entry) break;
    if (entry.isDirectory() || !entry.size()) continue;
    const auto length = entry.getName(name, capacity);
    if (length <= 5 || length >= capacity - 1 || name[0] == '.' || strchr(name, '/') || strchr(name, '\\')) continue;
    if (strcasecmp(name + length - 5, ".epub") != 0) continue;
    result.path.resize(prefix + length);
    result.title.assign(result.path, prefix, length - 5);
    return true;
  }
  return false;
}

int panelWidth() { return std::min(display.getDisplayWidth(), display.getDisplayHeight()); }
int panelHeight() { return std::max(display.getDisplayWidth(), display.getDisplayHeight()); }

std::string fittedPath(const std::string& book, int width, int height) {
  const bool epub = FsHelpers::hasEpubExtension(book);
  if (!epub && !FsHelpers::hasXtcExtension(book)) return {};
  char name[96];
  snprintf(name, sizeof(name), "/.crosspoint/%s_%zu/fit2_%dx%d.bmp", epub ? "epub" : "xtc",
           std::hash<std::string>{}(book), width, height);
  return name;
}

// The device converters emit uncompressed, top-down, monochrome BMPs.
// Reject partial SD writes even if the decoder reported success.
bool complete(const std::string& path, int width, int height) {
  auto file = Storage.open(path.c_str());
  uint8_t header[34];
  if (!file || file.read(header, sizeof(header)) != sizeof(header)) return false;
  auto readLE32 = [&](int i) {
    return uint32_t(header[i]) | uint32_t(header[i + 1]) << 8 | uint32_t(header[i + 2]) << 16 |
           uint32_t(header[i + 3]) << 24;
  };
  const uint32_t w = readLE32(18), h = 0u - readLE32(22);
  if (!w || !h || w > uint32_t(width) || h > uint32_t(height)) return false;
  if (w + 1 < uint32_t(width) && h + 1 < uint32_t(height)) return false;
  const uint32_t bytes = 62 + ((w + 31) / 32) * 4 * h;
  return header[0] == 'B' && header[1] == 'M' && readLE32(10) == 62 && readLE32(26) == 0x10001 && readLE32(30) == 0 &&
         file.size() == bytes && readLE32(2) == bytes;
}

bool convert(const std::string& book, const std::string& output, int width, int height, Epub* loaded,
             Print* gray = nullptr) {
  if (loaded) return loaded->writeFittedCover(output, width, height);
  // One transient book parser, as in Library. Neither fits the loop task's stack budget.
  if (FsHelpers::hasEpubExtension(book)) {
    auto epub = makeUniqueNoThrow<Epub>(book, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: EPUB cover");
      return false;
    }
    return epub->writeFittedCover(output, width, height, gray);
  }
  auto xtc = makeUniqueNoThrow<Xtc>(book, "/.crosspoint");
  if (!xtc) {
    LOG_ERR("HOME", "OOM: XTC cover");
    return false;
  }
  return xtc->load() && xtc->generateThumbBmp(height, width, output.c_str(), gray);
}
}  // namespace

std::string prepareFittedCover(const std::string& book, int width, int height, Epub* loaded) {
  if (width <= 0 || height <= 0 || width > 2048 || height > 2048 || book.empty()) return {};
  auto path = fittedPath(book, width, height);
  if (path.empty() || complete(path, width, height)) return path;
  const auto part = path + ".part";
  HalSystem::feedWatchdogIfRegistered();
  const bool ok = convert(book, part, width, height, loaded);
  HalSystem::feedWatchdogIfRegistered();
  if (ok && complete(part, width, height)) {
    if (Storage.replaceFile(part.c_str(), path.c_str())) return path;
  }
  Storage.remove(part.c_str());
  return {};
}

std::string cachedFittedCover(const std::string& book, int width, int height) {
  if (width <= 0 || height <= 0 || book.empty()) return {};
  auto path = fittedPath(book, width, height);
  if (!path.empty() && !complete(path, width, height)) path.clear();
  return path;
}

std::string panelCoverPath(const std::string& book) { return cachedFittedCover(book, panelWidth(), panelHeight()); }

void preparePanelCover(const std::string& book, Epub* loaded) {
  prepareFittedCover(book, panelWidth(), panelHeight(), loaded);
}

namespace {
using SyncCover::Source;

// The decoder emits dimensions and then one complete grayscale row per write.
// Stream directly to SD, keeping only the previous row and a packing buffer.
class GrayWriter final : public Print {
  HalFile& file;
  Source header{};
  std::unique_ptr<uint8_t[]> above, packed;
  unsigned rows = 0;
  bool failed = false;

 public:
  explicit GrayWriter(HalFile& out) : file(out) {}
  size_t write(uint8_t) override {
    failed = true;
    return 0;
  }
  size_t write(const uint8_t* bytes, size_t n) override {
    if (failed) return 0;
    failed = true;
    if (!header.width) {
      if (n != 4) return 0;
      header.width = uint16_t(bytes[0] | bytes[1] << 8);
      header.height = uint16_t(bytes[2] | bytes[3] << 8);
      if (!header.validDimensions()) return 0;
      above = makeUniqueNoThrow<uint8_t[]>(header.width);
      packed = makeUniqueNoThrow<uint8_t[]>(header.width);
      if (!above || !packed) {
        LOG_ERR("SYNC", "Gray packing allocation failed");
        return 0;
      }
      if (file.write(&header, sizeof(header)) != sizeof(header)) return 0;
    } else {
      if (n != header.width || rows >= header.height) return 0;
      const uint16_t length = GrayRows::encode(bytes, above.get(), n, packed.get());
      auto* payload = length == n ? bytes : packed.get();
      if (file.write(&length, sizeof(length)) != sizeof(length) || file.write(payload, length) != length) return 0;
      header.signature = SyncCover::update(header.signature, bytes, n);
      header.bytes += 2 + length;
      memcpy(above.get(), bytes, n);
      ++rows;
      if ((rows & 31) == 0) HalSystem::feedWatchdogIfRegistered();
    }
    failed = false;
    return n;
  }
  bool finish() {
    return !failed && rows && rows == header.height && file.size() == header.bytes && file.seek(0) &&
           file.write(&header, sizeof(header)) == sizeof(header) && file.close();
  }
};

bool migrateGray(HalFile& old, GrayWriter& out) {
  uint16_t dims[2];
  if (!old || old.read(dims, 4) != 4 || !dims[0] || !dims[1] || dims[0] > 2048 || dims[1] > 3072 ||
      old.size() != 4 + size_t(dims[0]) * dims[1])
    return false;
  auto row = makeUniqueNoThrow<uint8_t[]>(dims[0]);
  if (!row) {
    LOG_ERR("SYNC", "Gray migration allocation failed");
    return false;
  }
  if (out.write(reinterpret_cast<uint8_t*>(dims), 4) != 4) return false;
  for (int i = 0; i < dims[1]; ++i) {
    if (old.read(row.get(), dims[0]) != dims[0] || out.write(row.get(), dims[0]) != dims[0]) return false;
  }
  return true;
}

void prepareSyncSource(const std::string& book) {
  const int w = panelWidth(), h = panelHeight();
  const auto panel = fittedPath(book, w, h);
  if (panel.empty()) return;
  const auto gray = panel + ".g1", legacy = panel + ".y8";
  {
    auto existing = Storage.open(gray.c_str());
    Source header;
    if (header.read(existing)) {
      if (Storage.exists(legacy.c_str())) Storage.remove(legacy.c_str());
      preparePanelCover(book);
      return;
    }
  }
  const auto tmp = gray + ".part", bmp = panel + ".part";
  bool saved = false;
  {
    auto buffer = makeUniqueNoThrow<uint8_t[]>(2048);
    HalFile file;
    if (!Storage.openFileForWrite("SYNC", tmp, file)) {
      preparePanelCover(book);
      return;
    }
    if (buffer) file.setWriteBuffer(buffer.get(), 2048);
    GrayWriter writer(file);
    bool copied = false;
    {
      auto old = Storage.open(legacy.c_str());
      copied = migrateGray(old, writer);
    }
    bool converted = false;
    if (!copied) {
      HalSystem::feedWatchdogIfRegistered();
      converted = convert(book, bmp, w, h, nullptr, &writer);
      if (converted && complete(bmp, w, h) && !complete(panel, w, h)) Storage.replaceFile(bmp.c_str(), panel.c_str());
      Storage.remove(bmp.c_str());
    }
    saved = (copied || converted) && writer.finish();
  }
  if (saved && Storage.replaceFile(tmp.c_str(), gray.c_str())) {
    if (Storage.exists(legacy.c_str())) Storage.remove(legacy.c_str());
  } else
    Storage.remove(tmp.c_str());
  if (!complete(panel, w, h)) preparePanelCover(book);
  HalSystem::feedWatchdogIfRegistered();
}
}  // namespace

uint32_t drawSyncCover(const GfxRenderer& r, uint32_t key, int x, int y, int width, int height,
                       SyncCover::Stats& stats) {
  const auto* book = resolvePreviewBook(key);
  if (!book || width <= 4 || height <= 4) return 0;
  const auto panel = fittedPath(*book, panelWidth(), panelHeight());
  if (panel.empty()) return 0;
  return SyncCover::draw(r, panel, x, y, width, height, stats);
}

void prepareLibrarySuggestion(bool sync) {
  suggestion.reset();
  if (!RECENT_BOOKS.getBooks().empty()) {
    // Upgrade the bounded visible shelf before Wi-Fi starts. The reader's progress,
    // text caches and old thumbnails remain available if any conversion fails.
    const RecentBook* entries[RECENT_CAP]{};
    const auto count = readRecentBookEntries(entries);
    const auto open = sync ? continueReadingPath() : std::string{};
    bool included = false;
    for (uint8_t i = 0; i < count; ++i) {
      if (sync)
        prepareSyncSource(entries[i]->path);
      else
        preparePanelCover(entries[i]->path);
      included |= entries[i]->path == open;
    }
    if (!included && !open.empty()) prepareSyncSource(open);
    return;
  }
  // A single bounded book record (path/title <=255 bytes each) must outlive
  // the activity's onEnter and be available to the preview/cover endpoints.
  auto book = makeUniqueNoThrow<RecentBook>();
  if (!book) {
    LOG_ERR("HOME", "No memory for library suggestion");
    return;
  }
  if (!firstBook("/", *book) && !firstBook("/Books/", *book)) return;
  if (sync)
    prepareSyncSource(book->path);
  else
    preparePanelCover(book->path);
  suggestion = std::move(book);
}

const RecentBook* librarySuggestion() { return suggestion.get(); }
}  // namespace PocketDaily::Home
