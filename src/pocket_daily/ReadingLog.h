#pragma once
#include <cstdint>

namespace PocketDaily::ReadingLog {
inline constexpr const char* path = "/.crosspoint/reading-time.tsv";
inline constexpr uint32_t maxSize = 512 * 1024;
struct Interval {
  uint32_t start = 0;
  uint32_t end = 0;
  void page(uint32_t now) {
    if (now < 1700000000U) return;
    if (start == 0) start = now;
    end = now;
  }
  uint32_t until(uint32_t now) const {
    if (!start || now < end || now < start) return 0;
    return now - end > 120 ? end + 120 : now;
  }
  bool due(uint32_t now) const { return start && (now < end || now - end >= 120 || now - start >= 300); }
};
struct Summary {
  uint32_t today = 0;
  uint32_t week = 0;
};
Summary summary();
void flush(Interval& interval, uint32_t now, const char* title);
}  // namespace PocketDaily::ReadingLog
