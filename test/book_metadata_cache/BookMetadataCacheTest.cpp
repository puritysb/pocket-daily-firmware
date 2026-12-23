#include <HalStorage.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "Epub/BookMetadataCache.h"
#include "ZipFile.h"
#include "test/ScopedTempDir.h"

namespace {

std::string chapterHref(const int i) { return "OEBPS/Text/chapter" + std::to_string(i) + ".xhtml"; }
// Nonuniform sizes with some empty chapters, so a wrong index gives a wrong total.
uint32_t chapterBytes(const int i) { return i % 37 == 5 ? 0 : 1500 + static_cast<uint32_t>(i) * 7919 % 30000; }

// Writes book.bin through the cache's own writer; returns every chapter's cumulative size.
std::vector<uint32_t> buildBook(const std::string& dir, const int spineCount, const bool withToc) {
  zipEntrySizes.clear();
  std::vector<uint32_t> cumulative;
  for (int i = 0; i < spineCount; i++) {
    zipEntrySizes[chapterHref(i)] = chapterBytes(i);
    cumulative.push_back((i > 0 ? cumulative.back() : 0) + chapterBytes(i));
  }
  BookMetadataCache cache(dir);
  EXPECT_TRUE(cache.beginWrite() && cache.beginContentOpfPass());
  for (int i = 0; i < spineCount; i++) cache.createSpineEntry(chapterHref(i));
  EXPECT_TRUE(cache.endContentOpfPass() && cache.beginTocPass());
  for (int i = 0; withToc && i < spineCount; i++) {
    cache.createTocEntry("Chapter " + std::to_string(i), chapterHref(i), "", 1);
  }
  EXPECT_TRUE(cache.endTocPass() && cache.endWrite());
  BookMetadataCache::BookMetadata metadata;
  metadata.title = "Title";
  metadata.author = "Author";
  metadata.language = "ja";
  metadata.progression = PageProgression::Direction::Rtl;
  EXPECT_TRUE(cache.buildBookBin("book.epub", metadata));
  EXPECT_TRUE(cache.cleanupTmpFiles());
  return cumulative;
}

}  // namespace

TEST(BookMetadataCacheSizes, CachedProgressReadsOnlyRequiredSpines) {
  for (const bool withToc : {true, false}) {
    for (const int count : {1, 30, 5000}) {
      const ScopedTempDir tempDir;
      const auto dir = tempDir.path().string();
      const auto cumulative = buildBook(dir, count, withToc);
      BookMetadataCache loaded(dir);
      ASSERT_TRUE(loaded.load());
      uint32_t before = 0, through = 0, total = 0;
      for (const int spine : {0, std::min(5, count - 1), count - 1, count}) {
        ASSERT_TRUE(BookMetadataCache::readProgressSizes(dir, spine, before, through, total))
            << count << " chapters, spine " << spine;
        EXPECT_EQ(total, cumulative.back());
        EXPECT_EQ(total, loaded.getCumulativeSize(count - 1));
        EXPECT_EQ(before, spine ? cumulative[spine - 1] : 0);
        EXPECT_EQ(through, cumulative[std::min(spine, count - 1)]);
      }
      EXPECT_FALSE(BookMetadataCache::readProgressSizes(dir, count + 1, before, through, total));
      // A cut inside the last record and one inside the header are both refused.
      const auto path = tempDir.path() / "book.bin";
      if (!withToc) {
        std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
        EXPECT_FALSE(BookMetadataCache::readProgressSizes(dir, 0, before, through, total));
      }
      std::filesystem::resize_file(path, 8);
      EXPECT_FALSE(BookMetadataCache::readProgressSizes(dir, 0, before, through, total));
    }
  }
}
