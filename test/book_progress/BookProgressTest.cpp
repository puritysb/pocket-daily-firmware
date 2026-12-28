#include <HalStorage.h>
#include <gtest/gtest.h>

#include <vector>

#include "activities/reader/ReaderProgressCodec.h"
#include "activities/reader/TxtPageIndex.h"
#include "util/BookCacheIdentity.h"
#include "util/BookProgress.h"

namespace {
constexpr char EPUB[] = "/Books/a.epub";
constexpr char TEXT[] = "/Books/a.txt";

void put32(std::vector<uint8_t>& bytes, const size_t at, const uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) bytes[at + i] = static_cast<uint8_t>(value >> (8 * i));
}

void saveEpub(const ReaderProgressCodec::Position& position) {
  uint8_t data[ReaderProgressCodec::EXTENDED_SIZE];
  const size_t size = ReaderProgressCodec::encode(position, data);
  FakeSD::files["/.crosspoint/epub_1/progress.bin"].assign(data, data + size);
}

void saveText(const uint8_t version, const uint8_t page, const uint32_t pages) {
  FakeSD::files[TEXT] = std::vector<uint8_t>(500, 'x');
  FakeSD::files["/.crosspoint/txt_1/progress.bin"] = {page, 0, 0, 0};
  std::vector<uint8_t> index(TxtPageIndex::HEADER_SIZE + pages * 4);
  put32(index, 0, TxtPageIndex::MAGIC);
  index[TxtPageIndex::VERSION_AT] = version;
  put32(index, TxtPageIndex::FILE_SIZE_AT, 500);
  put32(index, TxtPageIndex::PAGE_COUNT_AT, pages);
  FakeSD::files["/.crosspoint/txt_1/index.bin"] = index;
}

class BookProgress : public testing::Test {
 protected:
  void SetUp() override { FakeSD::reset(); }
};

TEST_F(BookProgress, ReadsBothEpubSizesTheReaderWrites) {
  ReaderProgressCodec::Position position;
  position.spine = 2;
  position.page = 5;
  position.pageCount = 10;
  position.bookPercent = 37;
  saveEpub(position);
  EXPECT_EQ(loadBookProgress(EPUB), 37);
  position.visibleOffset = 1234;
  position.bookPercent = 38;
  saveEpub(position);
  EXPECT_EQ(loadBookProgress(EPUB), 38);
}

TEST_F(BookProgress, ReplacingAnEpubHidesTheOldGridProgressWithoutWriting) {
  ReaderProgressCodec::Position position;
  position.bookPercent = 73;
  saveEpub(position);
  FakeSD::files[EPUB] = {'P', 'K'};
  BookCacheIdentity::refresh(EPUB, "/.crosspoint/epub_1");
  ASSERT_EQ(loadBookProgress(EPUB), 73);
  FakeSD::files[EPUB].resize(100000, 'x');
  const auto before = FakeSD::files;
  FakeSD::bytesRead = 0;
  EXPECT_EQ(loadBookProgress(EPUB), -1);
  EXPECT_LT(FakeSD::bytesRead, 128u);
  EXPECT_EQ(FakeSD::files, before);
}

TEST_F(BookProgress, EstimatesAnEpubWithoutASavedPercentage) {
  ReaderProgressCodec::Position position;
  position.spine = 2;
  position.page = 5;
  position.pageCount = 10;
  saveEpub(position);  // the percentage byte is 0xFF
  EXPECT_EQ(loadBookProgress(EPUB), 25);
  FakeSD::files["/.crosspoint/epub_1/progress.bin"] = {2, 0, 5, 0, 10, 0};
  EXPECT_EQ(loadBookProgress(EPUB), 25);
  FakeSD::files["/.crosspoint/epub_1/progress.bin"] = {2, 0, 5, 0, 10};
  EXPECT_EQ(loadBookProgress(EPUB), -1);
  FakeSD::files.clear();
  EXPECT_EQ(loadBookProgress(EPUB), -1);
}

TEST_F(BookProgress, ReadsTheTextIndexVersionTheReaderWrites) {
  saveText(TxtPageIndex::VERSION, 4, 20);
  EXPECT_EQ(loadBookProgress(TEXT), 25);
  saveText(TxtPageIndex::VERSION - 1, 4, 20);
  EXPECT_EQ(loadBookProgress(TEXT), -1);
}
}  // namespace
