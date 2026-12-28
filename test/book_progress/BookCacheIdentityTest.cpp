#include <HalStorage.h>
#include <gtest/gtest.h>

#include <vector>

#include "util/BookCacheIdentity.h"

namespace {
const std::string BOOK = "/Books/a.epub";
const std::string CACHE = "/.crosspoint/epub_1";

class CacheIdentity : public testing::Test {
 protected:
  void SetUp() override {
    FakeSD::reset();
    putBook(std::vector<uint8_t>(100000, 'a'), 10);
    FakeSD::files[CACHE + "/book.bin"] = {1};
    FakeSD::files[CACHE + "/progress.bin"] = {2};
    BookCacheIdentity::refresh(BOOK, CACHE);
  }
  static void putBook(const std::vector<uint8_t>& bytes, const uint32_t modified) {
    FakeSD::files[BOOK] = bytes;
    FakeSD::modified[BOOK] = modified;
  }
  static bool cached() {
    return FakeSD::files.count(CACHE + "/book.bin") && FakeSD::files.count(CACHE + "/progress.bin");
  }
};

TEST_F(CacheIdentity, AdoptsACacheFromOlderFirmwareAndKeepsItWhileTheBookIsUnchanged) {
  EXPECT_TRUE(cached());
  ASSERT_TRUE(FakeSD::files.count(CACHE + "/source.bin"));
  FakeSD::bytesRead = 0;
  EXPECT_FALSE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_TRUE(cached());
  EXPECT_LT(FakeSD::bytesRead, 64u);  // the book itself is not read again
}

TEST_F(CacheIdentity, RemovesTheCacheOfABookWithAnotherSize) {
  putBook(std::vector<uint8_t>(100001, 'a'), 10);
  EXPECT_TRUE(BookCacheIdentity::isReplaced(BOOK, CACHE));
  EXPECT_TRUE(cached());  // asking changes nothing
  EXPECT_TRUE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_FALSE(FakeSD::files.count(CACHE + "/book.bin"));
  EXPECT_FALSE(FakeSD::files.count(CACHE + "/progress.bin"));
  EXPECT_FALSE(Storage.exists((CACHE + ".old").c_str()));
  EXPECT_FALSE(BookCacheIdentity::isReplaced(BOOK, CACHE));
}

TEST_F(CacheIdentity, RemovesTheCacheOfASameSizeBookWithAnotherZipDirectory) {
  std::vector<uint8_t> other(100000, 'a');
  other[99000] = 'b';
  putBook(other, 11);
  EXPECT_TRUE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_FALSE(FakeSD::files.count(CACHE + "/progress.bin"));
}

TEST_F(CacheIdentity, KeepsThePositionWhenTheSameBookIsCopiedAgain) {
  putBook(std::vector<uint8_t>(100000, 'a'), 99);
  EXPECT_FALSE(BookCacheIdentity::isReplaced(BOOK, CACHE));
  EXPECT_FALSE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_TRUE(cached());
  FakeSD::bytesRead = 0;
  EXPECT_FALSE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_LT(FakeSD::bytesRead, 64u);  // the new date was recorded
}

TEST_F(CacheIdentity, KeepsTheOldRecordWhenTheCacheCannotBeRemoved) {
  putBook(std::vector<uint8_t>(5, 'b'), 11);
  FakeSD::failRename = true;
  EXPECT_FALSE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_TRUE(cached());
  EXPECT_TRUE(BookCacheIdentity::isReplaced(BOOK, CACHE));
  FakeSD::failRename = false;
  EXPECT_TRUE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_FALSE(cached());
}

TEST_F(CacheIdentity, TrustsTheCacheWhenTheBookOrRecordCannotBeRead) {
  FakeSD::files[CACHE + "/source.bin"].resize(7);
  EXPECT_FALSE(BookCacheIdentity::isReplaced(BOOK, CACHE));
  FakeSD::files.erase(BOOK);
  EXPECT_FALSE(BookCacheIdentity::refresh(BOOK, CACHE));
  EXPECT_TRUE(cached());
}
}  // namespace
