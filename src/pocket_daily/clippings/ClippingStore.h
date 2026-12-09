#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct ClippingEntry {
  static constexpr size_t MAX_TEXT_BYTES = 1024;
  static constexpr size_t MAX_FIELD_BYTES = 256;

  std::string id;
  std::string bookPath;
  std::string bookDigest;
  std::string bookTitle;
  std::string bookAuthor;
  std::string text;
  std::string xpointer;
  uint16_t spineIndex = 0;
  uint16_t page = 0;
  uint8_t percent = 0;
  uint32_t createdAt = 0;
};

namespace ClippingStore {

// Deterministic 16-hex FNV-1a identifier for deduplication across saves/syncs.
std::string makeId(std::string_view bookDigest, std::string_view bookPath, uint16_t spineIndex, uint16_t page,
                   std::string_view text);

// Joins selected page tokens into a clean UTF-8 quotation string.
// Avoids spurious spaces before closing punctuation or after opening punctuation.
std::string joinWords(const std::vector<std::string_view>& words, size_t maxBytes = ClippingEntry::MAX_TEXT_BYTES);

// Formats one entry as a single-line JSON object (without trailing newline).
std::string formatJsonLine(const ClippingEntry& entry);

// Parses a single NDJSON line into `out`. Returns false on malformed or empty text.
bool parseJsonLine(std::string_view line, ClippingEntry& out);

}  // namespace ClippingStore
