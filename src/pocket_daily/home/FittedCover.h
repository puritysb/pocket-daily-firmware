#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace PocketDaily::Home {
// Wire format: seven little-endian words, then the exact cached top-down BMP.
// The first three words identify the panel image in the immutable PDLI.
struct FittedCover {
  uint32_t key, panelBytes, panelCrc;
  uint32_t width, height;  // drawable box, inside the four-pixel allowance
  uint32_t bytes, crc;

  static bool validBox(uint32_t w, uint32_t h) { return w && h && w <= 2048 && h <= 2048; }

  // Replace only a resolved panel's basename. Never take a filename from the peer.
  static bool select(char* panel, size_t capacity, uint32_t w, uint32_t h) {
    if (!panel || !capacity || !memchr(panel, 0, capacity) || !validBox(w, h)) return false;
    auto* name = strrchr(panel, '/');
    if (!name || strncmp(name, "/fit2_", 6)) return false;
    const auto offset = static_cast<size_t>(name - panel);
    if (offset >= capacity) return false;
    const int n = snprintf(name, capacity - offset, "/fit2_%ux%u.bmp", unsigned(w), unsigned(h));
    return n > 0 && static_cast<size_t>(n) < capacity - offset;
  }

  // The converter fits one side to within a rounding pixel. Reject a partial
  // file, an oversized raster or an unrelated thumbnail before painting it.
  static bool complete(const uint8_t* header, size_t length, uint32_t width, uint32_t height) {
    if (!header || length < 62 || !validBox(width, height)) return false;
    const auto read = [&](int i) {
      return uint32_t(header[i]) | uint32_t(header[i + 1]) << 8 | uint32_t(header[i + 2]) << 16 |
             uint32_t(header[i + 3]) << 24;
    };
    const uint32_t w = read(18), h = 0u - read(22);
    if (!w || !h || w > width || h > height || (w + 1 < width && h + 1 < height)) return false;
    const uint32_t size = 62 + ((w + 31) / 32) * 4 * h;
    return header[0] == 'B' && header[1] == 'M' && read(10) == 62 && read(26) == 0x10001 && read(30) == 0 &&
           length == size && read(2) == size;
  }
};
static_assert(sizeof(FittedCover) == 28);
}  // namespace PocketDaily::Home
