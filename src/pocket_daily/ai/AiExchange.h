#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace PocketDaily::Ai {

struct AiRequest {
  static constexpr size_t MAX_PROMPT_BYTES = 512;
  static constexpr size_t MAX_EXCERPT_BYTES = 1024;
  static constexpr size_t MAX_FIELD_BYTES = 256;

  std::string id;
  std::string mode;  // "general" or "book"
  std::string prompt;
  bool hasAudio = false;
  uint32_t audioBytes = 0;
  std::string bookPath;
  std::string bookDigest;
  std::string bookTitle;
  std::string bookAuthor;
  std::string xpointer;
  std::string selectedText;
  std::string pageExcerpt;
  uint16_t spineIndex = 0;
  uint16_t page = 0;
  uint8_t percent = 0;
  uint32_t createdAt = 0;
};

struct AiAnswer {
  static constexpr size_t MAX_ANSWER_BYTES = 4096;

  std::string id;
  std::string question;
  std::string answer;
  std::string model;
  uint32_t answeredAt = 0;
};

// Deterministic 16-hex request ID.
std::string makeRequestId(std::string_view mode, std::string_view prompt, uint32_t createdAt, uint32_t nonce);

// Writes a canonical 44-byte 16-bit mono PCM RIFF/WAVE header into `headerOut`.
void writeWavHeader(uint8_t headerOut[44], uint32_t sampleRate, uint32_t pcmDataBytes);

std::string formatRequestJson(const AiRequest& req);
bool parseRequestJson(std::string_view json, AiRequest& out);

std::string formatAnswerJson(const AiAnswer& ans);
bool parseAnswerJson(std::string_view json, AiAnswer& out);

}  // namespace PocketDaily::Ai
