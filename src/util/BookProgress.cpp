#include "BookProgress.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Txt.h>
#include <Xtc.h>

#include <algorithm>

#include "activities/reader/ReaderProgressCodec.h"
#include "activities/reader/TxtPageIndex.h"
#include "util/BookCacheIdentity.h"

namespace {
uint32_t readLe32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
}  // namespace

int loadBookProgress(const std::string& path) {
  uint8_t data[ReaderProgressCodec::EXTENDED_SIZE + 1]{};
  if (FsHelpers::hasEpubExtension(path)) {
    // Only the cache path is needed: progress reads single records of book.bin instead of
    // loading the metadata. The object exceeds the stack budget.
    auto epub = makeUniqueNoThrow<Epub>(path, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: progress metadata");
      return -1;
    }
    HalFile file;
    if (BookCacheIdentity::isReplaced(path, epub->getCachePath())) return -1;
    if (!Storage.openFileForRead("HOME", epub->getCachePath() + "/progress.bin", file)) return -1;
    const int size = file.read(data, sizeof(data));
    file.close();
    ReaderProgressCodec::Position position;
    if (size <= 0 || !ReaderProgressCodec::decode(data, size, position)) return -1;
    if (position.bookPercent >= 0) return position.bookPercent;
    uint32_t before = 0, through = 0, bookSize = 0;
    if (!BookMetadataCache::readProgressSizes(epub->getCachePath(), position.spine, before, through, bookSize))
      return -1;
    const float fraction =
        position.pageCount > 0 ? std::clamp(float(position.page) / position.pageCount, 0.0f, 1.0f) : 0;
    const float progress = (float(before) + fraction * float(through - before)) / float(bookSize);
    return std::clamp(static_cast<int>(progress * 100 + 0.5f), 0, 100);
  }
  if (FsHelpers::hasXtcExtension(path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(path, "/.crosspoint");
    if (!xtc) {
      LOG_ERR("HOME", "OOM: XTC progress metadata");
      return -1;
    }
    HalFile file;
    if (!Storage.openFileForRead("HOME", xtc->getCachePath() + "/progress.bin", file) || file.read(data, 4) != 4)
      return -1;
    file.close();
    if (!xtc->load()) return -1;
    const uint32_t page = readLe32(data);
    if (xtc->getPageCount() == 0) return -1;
    if (page >= xtc->getPageCount()) return 100;
    return xtc->calculateProgress(page);
  }
  if (FsHelpers::hasTxtExtension(path) || FsHelpers::hasMarkdownExtension(path)) {
    Txt txt(path, "/.crosspoint");
    HalFile file;
    if (!Storage.openFileForRead("HOME", txt.getCachePath() + "/progress.bin", file) || file.read(data, 4) != 4)
      return -1;
    const uint32_t page = data[0] | (data[1] << 8);
    HalFile index;
    uint8_t header[TxtPageIndex::HEADER_SIZE];
    if (!Storage.openFileForRead("HOME", txt.getCachePath() + "/index.bin", index) ||
        index.read(header, sizeof(header)) != sizeof(header))
      return -1;
    if (readLe32(header) != TxtPageIndex::MAGIC || header[TxtPageIndex::VERSION_AT] != TxtPageIndex::VERSION) return -1;
    const uint32_t pages = readLe32(header + TxtPageIndex::PAGE_COUNT_AT);
    if (pages == 0 || pages > (index.size() - sizeof(header)) / 4) return -1;
    HalFile source;
    if (!Storage.openFileForRead("HOME", path, source) ||
        source.size() != readLe32(header + TxtPageIndex::FILE_SIZE_AT))
      return -1;
    return std::min<int>(100, static_cast<int>((page + 1) * 100ULL / pages));
  }
  return -1;
}
