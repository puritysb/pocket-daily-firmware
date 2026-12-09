#include <gtest/gtest.h>

#include <cstring>

#include "pocket_daily/ai/AiExchange.h"

namespace {

using namespace PocketDaily::Ai;

TEST(StickyAiTest, RequestRoundTripBookModeWithUtf8) {
  AiRequest req;
  req.id = makeRequestId("book", "이 문장의 의미가 뭐야?", 1796000000U, 42);
  req.mode = "book";
  req.prompt = "이 문장의 의미가 뭐야?";
  req.hasAudio = true;
  req.audioBytes = 64044;
  req.bookPath = "/Books/Cat.epub";
  req.bookDigest = "0123456789abcdef0123456789abcdef";
  req.bookTitle = "나는 고양이로소이다";
  req.bookAuthor = "나쓰메 소세키";
  req.xpointer = "/body/DocFragment[2]/body/p[5]/text().0";
  req.selectedText = "이름은 아직 없다.";
  req.pageExcerpt = "나는 고양이로소이다. 이름은 아직 없다.";
  req.spineIndex = 1;
  req.page = 4;
  req.percent = 18;
  req.createdAt = 1796000000U;

  const std::string json = formatRequestJson(req);
  AiRequest parsed;
  ASSERT_TRUE(parseRequestJson(json, parsed));
  EXPECT_EQ(parsed.id, req.id);
  EXPECT_EQ(parsed.mode, "book");
  EXPECT_EQ(parsed.prompt, req.prompt);
  EXPECT_TRUE(parsed.hasAudio);
  EXPECT_EQ(parsed.audioBytes, 64044u);
  EXPECT_EQ(parsed.bookDigest, req.bookDigest);
  EXPECT_EQ(parsed.bookTitle, req.bookTitle);
  EXPECT_EQ(parsed.selectedText, req.selectedText);
  EXPECT_EQ(parsed.spineIndex, 1);
  EXPECT_EQ(parsed.page, 4);
  EXPECT_EQ(parsed.percent, 18);
  EXPECT_TRUE(parseRequestJson(json + "  ", parsed));
  EXPECT_FALSE(parseRequestJson(json + "{}", parsed));
  EXPECT_FALSE(parseRequestJson(json.substr(0, json.size() - 1) + ",", parsed));
}

TEST(StickyAiTest, AnswerRoundTripAndRejectMalformed) {
  AiAnswer ans;
  ans.id = "0123456789abcdef";
  ans.question = "Summarize so far";
  ans.answer = "Line 1.\n\"Quoted\" line 2.";
  ans.model = "gpt-4o-mini";
  ans.answeredAt = 1796000100U;

  const std::string json = formatAnswerJson(ans);
  AiAnswer parsed;
  ASSERT_TRUE(parseAnswerJson(json, parsed));
  EXPECT_EQ(parsed.id, ans.id);
  EXPECT_EQ(parsed.question, ans.question);
  EXPECT_EQ(parsed.answer, ans.answer);
  EXPECT_EQ(parsed.model, ans.model);
  EXPECT_EQ(parsed.answeredAt, 1796000100U);

  AiAnswer bad;
  EXPECT_FALSE(parseAnswerJson(json + "{}", bad));
  EXPECT_FALSE(parseAnswerJson(json.substr(0, json.size() - 1) + ",}", bad));
  EXPECT_FALSE(parseAnswerJson("{\"id\":\"abc\",\"answer\":\"\"}", bad));
  EXPECT_FALSE(parseAnswerJson("{\"answer\":\"no id\"}", bad));
  EXPECT_FALSE(parseAnswerJson("broken", bad));
}

TEST(StickyAiTest, WritesCanonical16kMonoWavHeader) {
  uint8_t hdr[44]{};
  writeWavHeader(hdr, 16000, 32000);
  EXPECT_EQ(std::memcmp(hdr, "RIFF", 4), 0);
  EXPECT_EQ(std::memcmp(hdr + 8, "WAVEfmt ", 8), 0);
  EXPECT_EQ(std::memcmp(hdr + 36, "data", 4), 0);
  const uint32_t riffSize = static_cast<uint32_t>(hdr[4]) | (static_cast<uint32_t>(hdr[5]) << 8) |
                            (static_cast<uint32_t>(hdr[6]) << 16) | (static_cast<uint32_t>(hdr[7]) << 24);
  const uint32_t dataSize = static_cast<uint32_t>(hdr[40]) | (static_cast<uint32_t>(hdr[41]) << 8) |
                            (static_cast<uint32_t>(hdr[42]) << 16) | (static_cast<uint32_t>(hdr[43]) << 24);
  EXPECT_EQ(riffSize, 32036u);
  EXPECT_EQ(dataSize, 32000u);
}

}  // namespace
