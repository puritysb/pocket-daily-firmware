#include <gtest/gtest.h>

#include "pocket_daily/ReadingLog.h"
#include "pocket_daily/clippings/ClippingStore.h"

namespace {
TEST(ReadingTime, IgnoresUnsetClockAndLimitsIdlePage) {
  PocketDaily::ReadingLog::Interval interval;
  interval.page(10);
  EXPECT_EQ(interval.until(80), 0U);
  constexpr uint32_t start = 1800000000;
  interval.page(start);
  interval.page(start + 55);
  EXPECT_FALSE(interval.due(start + 174));
  EXPECT_TRUE(interval.due(start + 175));
  EXPECT_EQ(interval.until(start + 3000), start + 175);
  EXPECT_EQ(interval.until(start + 40), 0U);
  interval.page(start + 280);
  EXPECT_TRUE(interval.due(start + 301));
}

TEST(ClippingStoreTest, RoundTripsUtf8AndEscapedText) {
  ClippingEntry entry;
  entry.bookPath = "/Books/Alice.epub";
  entry.bookDigest = "0123456789abcdef0123456789abcdef";
  entry.bookTitle = "이상한 나라의 \"앨리스\"";
  entry.bookAuthor = "Lewis Carroll";
  entry.text = "She said,\n\"Curiouser\tand curiouser!\" — 정말 이상해\\테스트";
  entry.xpointer = "/body/DocFragment[3]/body/p[4]/text().0";
  entry.spineIndex = 2;
  entry.page = 11;
  entry.percent = 37;
  entry.createdAt = 1796000000U;
  entry.id = ClippingStore::makeId(entry.bookDigest, entry.bookPath, entry.spineIndex, entry.page, entry.text);

  const std::string line = ClippingStore::formatJsonLine(entry);
  EXPECT_EQ(line.find('\n'), std::string::npos);

  ClippingEntry parsed;
  ASSERT_TRUE(ClippingStore::parseJsonLine(line, parsed));
  EXPECT_EQ(parsed.id, entry.id);
  EXPECT_EQ(parsed.bookPath, entry.bookPath);
  EXPECT_EQ(parsed.bookDigest, entry.bookDigest);
  EXPECT_EQ(parsed.bookTitle, entry.bookTitle);
  EXPECT_EQ(parsed.bookAuthor, entry.bookAuthor);
  EXPECT_EQ(parsed.text, entry.text);
  EXPECT_EQ(parsed.xpointer, entry.xpointer);
  EXPECT_EQ(parsed.spineIndex, 2);
  EXPECT_EQ(parsed.page, 11);
  EXPECT_EQ(parsed.percent, 37);
  EXPECT_EQ(parsed.createdAt, 1796000000U);
}

TEST(ClippingStoreTest, JoinWordsHandlesPunctuationAndTruncation) {
  const std::vector<std::string_view> tokens = {"(", "Hello", ",", "world", "!", ")", "다음", "문장", "."};
  EXPECT_EQ(ClippingStore::joinWords(tokens), "(Hello, world!) 다음 문장.");

  // The reader splits "foo—bar" after the dash; a dash spaced in the book is its own token.
  EXPECT_EQ(ClippingStore::joinWords({"foo—", "bar", "1914–", "1918"}), "foo—bar 1914–1918");
  EXPECT_EQ(ClippingStore::joinWords({"foo", "—", "bar", "well-known", "pre-", "and"}),
            "foo — bar well-known pre- and");

  const std::vector<std::string_view> korean = {"가나다라", "마바사아"};
  const std::string truncated = ClippingStore::joinWords(korean, 14);
  EXPECT_LE(truncated.size(), 14u);
  // Must not leave a broken trailing UTF-8 continuation byte.
  EXPECT_EQ(truncated, "가나다라 ");
}

TEST(ClippingStoreTest, RejectsMalformedAndEmptyLines) {
  ClippingEntry parsed;
  EXPECT_FALSE(ClippingStore::parseJsonLine("", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine("not json", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine(R"({"text":"ok"}{})", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine(R"({"text":"ok",})", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine(R"({"text":"ok",)", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine("{\"id\":\"abc\",\"text\":\"\"}", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine("{\"text\":\"unterminated}", parsed));
  EXPECT_FALSE(ClippingStore::parseJsonLine("{\"text\":\"ok\",\"percent\":101}", parsed));
}

TEST(ClippingStoreTest, IgnoresUnknownFieldsAndSynthesizesMissingId) {
  ClippingEntry parsed;
  ASSERT_TRUE(ClippingStore::parseJsonLine(
      "{\"book\":\"/a.epub\",\"text\":\"Stay curious\",\"extra\":{\"nested\":[1,2]},\"spine\":1,\"page\":2}", parsed));
  EXPECT_EQ(parsed.bookPath, "/a.epub");
  EXPECT_EQ(parsed.text, "Stay curious");
  EXPECT_EQ(parsed.spineIndex, 1);
  EXPECT_EQ(parsed.page, 2);
  EXPECT_EQ(parsed.id.size(), 16u);
}

TEST(ClippingStoreTest, MakeIdIsDeterministicAndSensitiveToInput) {
  const std::string a = ClippingStore::makeId("digestA", "/a.epub", 1, 2, "Hello");
  const std::string b = ClippingStore::makeId("digestA", "/a.epub", 1, 2, "Hello");
  const std::string c = ClippingStore::makeId("digestA", "/a.epub", 1, 3, "Hello");
  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);
  EXPECT_EQ(a.size(), 16u);
}

}  // namespace
