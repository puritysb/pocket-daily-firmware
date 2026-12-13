#pragma once

#include <cstdint>

namespace PocketDaily::Home {
inline constexpr uint8_t RECENT_CAP = 4;

// Bit zero of the silent restart payload belongs to the frontlight. The other
// bits identify a local path, never an instruction to open a different book.
inline uint32_t bookKey(const char* path) {
  if (!path || !*path) return 0;
  uint32_t hash = 2166136261u;
  while (*path) hash = (hash ^ static_cast<uint8_t>(*path++)) * 16777619u;
  return hash >> 1 ? hash >> 1 : 1u;
}

struct BookTouchMap {
  struct Area {
    int16_t x, y, width, height;
    uint32_t key;
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + width && py < y + height; }
  };
  Area areas[RECENT_CAP]{};
  bool reading = false;

  void set(int index, int x, int y, int width, int height, uint32_t key) {
    reading = true;
    if (index < 0 || index >= RECENT_CAP || width <= 0 || height <= 0) return;
    areas[index] = {static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<int16_t>(width),
                    static_cast<int16_t>(height), key};
  }
  int indexAt(int x, int y) const {
    for (int i = 0; i < RECENT_CAP; ++i)
      if (areas[i].contains(x, y)) return i;
    return -1;
  }
  uint32_t keyAt(int x, int y) const {
    const int i = indexAt(x, y);
    return i < 0 ? 0 : areas[i].key;
  }
};
}  // namespace PocketDaily::Home
