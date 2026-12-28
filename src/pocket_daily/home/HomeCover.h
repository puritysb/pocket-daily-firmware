#pragma once
#include <cstddef>
#include <cstdint>
class GfxRenderer;
namespace PocketDaily::Home {
size_t readFittedCover(char* path, size_t capacity, uint32_t width, uint32_t height, bool info, uint32_t offset,
                       uint8_t* out);
bool recentBookCoverPath(unsigned index, char* path, size_t capacity);
bool coverMetadataForPath(const char* path, uint32_t& key, uint32_t& size, uint32_t& crc);
bool recentCoverMetadata(unsigned index, uint32_t& key, uint32_t& size, uint32_t& crc);
bool drawCachedCover(const GfxRenderer& renderer, const char* path, int x, int y, int width, int height,
                     bool border = false);
bool openBookCoverPath(char* path, size_t capacity);
uint32_t coverPathKey(const char* path);
bool coverMetadata(uint32_t& key, uint32_t& size, uint32_t& crc);
}  // namespace PocketDaily::Home
