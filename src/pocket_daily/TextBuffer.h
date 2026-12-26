#pragma once

#include <cstdio>
#include <cstring>
#include <string_view>

namespace PocketDaily::Text {
// Build a prefix of UTF-8 display text in caller-owned storage. Once a part
// won't fit, later appends must not fill its place with unrelated suffixes.
class Buffer {
 public:
  Buffer(char* out, size_t capacity) : out(out), remaining(out && capacity ? capacity - 1 : 0) {
    if (out && capacity) out[0] = '\0';
  }

  void append(std::string_view part) {
    if (!remaining || part.empty()) return;
    size_t count = part.size();
    if (count > remaining) {
      count = remaining;
      while (count && (static_cast<unsigned char>(part[count]) & 0xC0) == 0x80) --count;
      remaining = 0;
    } else {
      remaining -= count;
    }
    memcpy(out + used, part.data(), count);
    used += count;
    out[used] = '\0';
  }

  void appendNumber(int value) {
    char number[12];  // signed 32-bit decimal including sign and terminator
    snprintf(number, sizeof(number), "%d", value);
    append(number);
  }

  int size() const { return static_cast<int>(used); }

 private:
  char* out;
  size_t remaining;
  size_t used = 0;
};
}  // namespace PocketDaily::Text
