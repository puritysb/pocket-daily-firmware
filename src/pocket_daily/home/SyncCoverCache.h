#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
class HalFile;
class GfxRenderer;

namespace PocketDaily::Home::SyncCover {
struct Source {
  uint32_t magic = 0x31594450;
  uint16_t width = 0, height = 0;
  uint32_t bytes = sizeof(Source);
  uint32_t signature = 2166136261u;
  bool validDimensions() const { return width && height && width <= 2048 && height <= 3072; }
  bool validHeader() const {
    return magic == 0x31594450 && validDimensions() && bytes >= sizeof(Source) + 3u * height &&
           bytes <= sizeof(Source) + (width + 2u) * height;
  }
  uint32_t maskKey() const { return 0x314d4450u ^ signature ^ (uint32_t(width) << 16) ^ height; }
  uint32_t fittedSize(int w, int h) const {
    if (w <= 4 || h <= 4 || w > 4096 || h > 4096 || !validDimensions()) return 0;
    const auto dw = std::max(1, std::min(w - 4, (h - 4) * width / height));
    const auto dh = std::max(1, std::min(h - 4, (w - 4) * height / width));
    return (uint32_t(dw) << 16) | uint32_t(dh);
  }
  bool read(HalFile& file);
};
static_assert(sizeof(Source) == 16);
// The directory is exactly the existing little-endian source and mask headers.
// No filenames, image pixels or persistent per-request state.
inline constexpr unsigned slotCount = 4;
struct Mask {
  uint32_t signature, dimensions, sequence, checksum;
  int width() const { return int(dimensions >> 16); }
  int height() const { return int(dimensions & 65535u); }
  size_t stride() const { return (width() + 7u) / 8; }
  uint32_t bytes() const { return sizeof(Mask) + stride() * height(); }
  bool matches(const Source& source) const {
    return source.validHeader() && signature == source.maskKey() && sequence && width() > 0 && width() <= 2048 &&
           height() > 0 && height() <= 3072 && bytes() <= 131072;
  }
};
static_assert(sizeof(Mask) == 16);
struct Directory {
  Source source;
  Mask masks[slotCount]{};
};
static_assert(sizeof(Directory) == 80);

// Caller supplies a resolved, PDLI-checked panel path and a 4 KiB staging buffer.
// slotCount requests the directory. A single zero byte means no usable source.
// Zero bytes indicate a changed asset, invalid offset or read failure.
size_t readPiece(char* panel, size_t capacity, unsigned slot, uint32_t offset, uint8_t* bytes);
struct Stats {
  uint32_t sourceBytes = 0;
  uint32_t maskBytes = 0;
  bool hit = false;
};
inline uint32_t update(uint32_t hash, const uint8_t* bytes, size_t count) {
  for (size_t i = 0; i < count; ++i) hash = (hash ^ bytes[i]) * 16777619u;
  return hash;
}
uint32_t draw(const GfxRenderer& renderer, const std::string& panel, int x, int y, int width, int height, Stats& stats);
}  // namespace PocketDaily::Home::SyncCover
