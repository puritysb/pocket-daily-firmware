#pragma once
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
  bool read(HalFile& file);
};
static_assert(sizeof(Source) == 16);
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
