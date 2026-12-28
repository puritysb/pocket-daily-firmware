#include "HomeCover.h"

#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <RecentBooksStore.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "components/UITheme.h"
#include "pocket_daily/ContentChecksum.h"
#include "pocket_daily/home/FittedCover.h"
#include "pocket_daily/home/HomeInputs.h"
namespace PocketDaily::Home {
bool openBookCoverPath(char* path, size_t capacity) {
  OpenBook book{};
  const auto* recent = readOpenBook(book);
  return recent && resolveBookCoverPath(*recent, path, capacity);
}
uint32_t coverPathKey(const char* path) {
  return ~Content::contentCrcUpdate(UINT32_MAX, reinterpret_cast<const uint8_t*>(path), strlen(path));
}
bool coverMetadataForPath(const char* path, uint32_t& key, uint32_t& size, uint32_t& crc) {
  // Cold read-only query. Stream64B; no image-sized allocation or persistent scene.
  HalFile file = Storage.open(path);
  if (!file || !file.size() || file.size() > 131072) return false;
  const uint32_t length = file.size();
  uint32_t sum = UINT32_MAX;
  uint8_t bytes[64];
  for (uint32_t at = 0; at < length;) {
    const size_t n = std::min<size_t>(sizeof(bytes), length - at);
    if (file.read(bytes, n) != static_cast<int>(n)) return false;
    sum = Content::contentCrcUpdate(sum, bytes, n);
    at += n;
  }
  key = coverPathKey(path);
  size = length;
  crc = ~sum;
  return key != 0;
}
// The HTTP reader owns one shared staging buffer. Recheck the source key
// and length in the route and resolve the same local slot on every chunk.
size_t readFittedCover(char* path, size_t capacity, uint32_t width, uint32_t height, bool info, uint32_t offset,
                       uint8_t* out) {
  if (!FittedCover::validBox(width, height) || (info && offset)) return 0;
  FittedCover record{};
  if (info && !coverMetadataForPath(path, record.key, record.panelBytes, record.panelCrc)) return 0;
  out[0] = 0;
  if (!FittedCover::select(path, capacity, width, height)) return info ? 1 : 0;
  auto file = Storage.open(path);
  if (!file) return info ? 1 : 0;
  const uint32_t size = file.size();
  if (!size || size > 131072) return 0;
  if (info) {
    uint8_t header[34];
    if (file.read(header, sizeof(header)) != sizeof(header) || !FittedCover::complete(header, size, width, height))
      return 0;
    file.close();
    uint32_t unusedKey = 0;
    if (!coverMetadataForPath(path, unusedKey, record.bytes, record.crc) || record.bytes != size) return 0;
    record.width = width;
    record.height = height;
    memcpy(out, &record, sizeof(record));
    return sizeof(record);
  }
  if (offset >= size || !file.seek(offset)) return 0;
  const size_t count = std::min<size_t>(4096, size - offset);
  return file.read(out, count) == static_cast<int>(count) ? count : 0;
}
bool recentBookCoverPath(unsigned index, char* path, size_t capacity) {
  if (capacity) path[0] = 0;
  const RecentBook* entries[RECENT_CAP]{};
  if (index >= readRecentBookEntries(entries)) return false;
  return resolveBookCoverPath(*entries[index], path, capacity);
}
bool coverMetadata(uint32_t& key, uint32_t& size, uint32_t& crc) {
  char path[160];
  return openBookCoverPath(path, sizeof(path)) && coverMetadataForPath(path, key, size, crc);
}
bool recentCoverMetadata(unsigned index, uint32_t& key, uint32_t& size, uint32_t& crc) {
  char path[RECENT_PATH_BYTES];
  return recentBookCoverPath(index, path, sizeof(path)) && coverMetadataForPath(path, key, size, crc);
}
bool drawCachedCover(const GfxRenderer& r, const char* path, int x, int y, int width, int height, bool border) {
  if (!path || !path[0] || width <= 4 || height <= 4) return false;
  HalFile file = Storage.open(path, O_RDONLY);
  if (!file) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0 ||
      bitmap.getWidth() > 2048 || bitmap.getHeight() > 2048)
    return false;
  // Never enlarge the already quantized output to fill a rounding gap.
  const bool fitted = strstr(path, "/fit2_") && bitmap.getWidth() <= width - 4 && bitmap.getHeight() <= height - 4;
  const float scale =
      fitted ? 1.0f : std::min(float(width - 4) / bitmap.getWidth(), float(height - 4) / bitmap.getHeight());
  const int dw = std::max(1, int(bitmap.getWidth() * scale)), dh = std::max(1, int(bitmap.getHeight() * scale));
  const int left = x + (width - dw) / 2, top = y + (height - dh) / 2;
  if (!r.drawBitmap(bitmap, left, top, dw, dh, 0, 0, true)) return false;
  if (border) r.drawRect(left, top, dw, dh, 2, true);
  return true;
}
}  // namespace PocketDaily::Home
