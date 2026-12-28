#include "SyncCoverCache.h"

#include <BitmapHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

#include "GrayRows.h"

namespace PocketDaily::Home::SyncCover {
bool Source::read(HalFile& file) {
  return file && file.read(this, sizeof(*this)) == sizeof(*this) && validHeader() && bytes == file.size();
}

size_t readPiece(char* panel, size_t capacity, unsigned slot, uint32_t offset, uint8_t* bytes) {
  const bool index = slot == slotCount;
  if (slot > slotCount || (index && offset)) return 0;
  const size_t end = strlen(panel);
  if (end + 4 > capacity) return 0;
  bytes[0] = 0;
  if (!strstr(panel, "/fit2_")) return index ? 1 : 0;
  Directory info{};
  memcpy(panel + end, ".g1", 4);
  {
    auto file = Storage.open(panel);
    if (!info.source.read(file)) return index ? 1 : 0;
  }
  panel[end + 1] = 'm';
  for (unsigned i = 0; i < slotCount; ++i) {
    if (!index && slot != i) continue;
    panel[end + 2] = char('0' + i);
    auto file = Storage.open(panel);
    Mask mask{};
    if (!file || file.read(&mask, sizeof(mask)) != sizeof(mask) || !mask.matches(info.source) ||
        mask.bytes() != file.size())
      continue;
    if (index) {
      info.masks[i] = mask;
      continue;
    }
    if (offset >= mask.bytes() || !file.seek(offset)) return 0;
    const size_t count = std::min<size_t>(4096, mask.bytes() - offset);
    return file.read(bytes, count) == int(count) ? count : 0;
  }
  if (!index) return 0;
  memcpy(bytes, &info, sizeof(info));
  return sizeof(info);
}

namespace {
// Transfer several sectors together. The decoder needs no seek or row index.
class Input {
  HalFile& file;
  std::unique_ptr<uint8_t[]> buffer;
  size_t left = 0, offset = 0;
  // Consume the rest of the header sector once. Subsequent reads start
  // on a sector boundary, so SdFat can use a multi-sector transfer.
  size_t request = 2048 - sizeof(Source);
  static_assert(sizeof(Mask) == sizeof(Source));

 public:
  explicit Input(HalFile& source) : file(source), buffer(makeUniqueNoThrow<uint8_t[]>(2048)) {}
  bool take(uint8_t* dst, size_t n) {
    if (!buffer) return file.read(dst, n) == int(n);
    while (n) {
      if (!left) {
        const int got = file.read(buffer.get(), request);
        request = 2048;
        if (got <= 0) return false;
        left = got;
        offset = 0;
      }
      const auto count = std::min(n, left);
      const uint8_t* const bytes = buffer.get();
      memcpy(dst, bytes + offset, count);
      offset += count;
      left -= count;
      dst += count;
      n -= count;
    }
    return true;
  }
};

struct Box {
  int x, y, w, h;
  int stride() const { return (w + 7) / 8; }
  uint32_t size() const { return uint32_t(w) << 16 | uint32_t(h); }
  uint32_t bytes() const { return sizeof(Mask) + stride() * h; }
};

std::string slotPath(const std::string& panel, unsigned slot) { return panel + ".m" + char('0' + slot); }

bool paintMask(const GfxRenderer& r, HalFile& file, const Box& box, const Mask& mask) {
  auto line = makeUniqueNoThrow<uint8_t[]>(box.stride());
  if (!line) {
    LOG_ERR("SYNC", "Cover mask allocation failed");
    return false;
  }
  Input input(file);
  uint32_t sum = mask.signature ^ mask.dimensions;
  for (int y = 0; y < box.h; ++y) {
    if (!input.take(line.get(), box.stride())) return false;
    sum = update(sum, line.get(), box.stride());
    for (int x = 0; x < box.w; ++x) r.drawPixel(box.x + x, box.y + y, (line[x / 8] & (128u >> (x & 7))) != 0);
  }
  return sum == mask.checksum;
}

// Evict in insertion order, with no SD writes on a hit.
bool lookup(const GfxRenderer& r, const std::string& panel, const Box& box, Mask& next, unsigned& target) {
  uint32_t oldest = UINT32_MAX;
  for (unsigned i = 0; i < slotCount; ++i) {
    auto file = Storage.open(slotPath(panel, i).c_str());
    Mask mask{};
    if (!file || file.read(&mask, sizeof(mask)) != sizeof(mask) || mask.signature != next.signature) {
      target = i;
      oldest = 0;
      continue;
    }
    if (mask.dimensions == next.dimensions) {
      if (file.size() == box.bytes() && paintMask(r, file, box, mask)) return true;
      target = i;
      oldest = 0;
    }
    if (mask.sequence < oldest) {
      target = i;
      oldest = mask.sequence;
    }
    next.sequence = std::max(next.sequence, mask.sequence + 1);
  }
  return false;
}

bool reduce(const GfxRenderer& r, HalFile& file, const Source& src, const Box& box, HalFile& output, Mask& mask,
            bool& corrupt) {
  const int sw = src.width, sh = src.height, w = box.w, h = box.h;
  auto row = makeUniqueNoThrow<uint8_t[]>(sw);
  auto packed = makeUniqueNoThrow<uint8_t[]>(std::max(sw, box.stride()));
  auto sums = makeUniqueNoThrow<uint32_t[]>(w);
  Atkinson1BitDitherer dither(w);
  if (!row || !packed || !sums || !dither.isValid()) {
    LOG_ERR("SYNC", "Cover row allocation failed");
    return false;
  }
  Input input(file);
  // Horizontal spans are identical on every row. Fall back to arithmetic
  // when there is insufficient heap for this optional table.
  auto edges = makeUniqueNoThrow<uint16_t[]>(w + 1);
  if (edges)
    for (int i = 0; i <= w; ++i) edges[i] = i * sw / w;
  auto edge = [&](int i) { return edges ? int(edges[i]) : i * sw / w; };
  int next = 0;
  uint32_t sum = 2166136261u;
  size_t consumed = sizeof(Source);
  for (int dy = 0; dy < h; ++dy) {
    const int sy = dy * sh / h, endY = std::max(sy + 1, (dy + 1) * sh / h);
    memset(sums.get(), 0, w * sizeof(uint32_t));
    for (int iy = sy; iy < endY; ++iy) {
      if (iy == next) {
        uint16_t length = 0;
        if (!input.take(reinterpret_cast<uint8_t*>(&length), 2)) return false;
        if (!length || length > sw) {
          corrupt = true;
          return false;
        }
        if (!input.take(packed.get(), length)) return false;
        if (!GrayRows::decode(packed.get(), length, row.get(), sw)) {
          corrupt = true;
          return false;
        }
        consumed += 2 + length;
        sum = update(sum, row.get(), sw);
        ++next;
      }
      if (edges && sw >= w) {
        const uint8_t* const pixels = row.get();
        const uint8_t* current = pixels;
        for (int dx = 0; dx < w; ++dx) {
          uint32_t value = 0;
          const auto* end = pixels + edges[dx + 1];
          do {
            value += *current++;
          } while (current < end);
          sums[dx] += value;
        }
        continue;
      }
      for (int dx = 0; dx < w; ++dx) {
        const int sx = edge(dx), endX = std::max(sx + 1, edge(dx + 1));
        uint32_t value = 0;
        for (int ix = sx; ix < endX; ++ix) value += row[ix];
        sums[dx] += value;
      }
    }
    memset(packed.get(), 0, box.stride());
    for (int dx = 0; dx < w; ++dx) {
      const int count = (endY - sy) * std::max(1, edge(dx + 1) - edge(dx));
      const bool black = !dither.processPixel(sums[dx] / count, dx);
      if (black) packed[dx / 8] |= 128u >> (dx & 7);
      r.drawPixel(box.x + dx, box.y + dy, black);
    }
    if (output) {
      mask.checksum = update(mask.checksum, packed.get(), box.stride());
      if (output.write(packed.get(), box.stride()) != size_t(box.stride())) output.close();
    }
    dither.nextRow();
    if ((dy & 31) == 31) HalSystem::feedWatchdogIfRegistered();
  }
  corrupt = consumed != src.bytes || sum != src.signature;
  return !corrupt;
}
}  // namespace

uint32_t draw(const GfxRenderer& r, const std::string& panel, int x, int y, int width, int height, Stats& stats) {
  const auto source = panel + ".g1";
  auto file = Storage.open(source.c_str());
  Source src;
  if (!src.read(file)) return 0;
  const uint32_t fitted = src.fittedSize(width, height);
  if (!fitted) return 0;
  const int w = int(fitted >> 16), h = int(fitted & 65535u);
  const Box box{x + (width - w) / 2, y + (height - h) / 2, w, h};
  // Version and bind the mask to both source geometry and decoded pixels.
  const uint32_t key = src.maskKey();
  Mask mask{key, box.size(), 1, key ^ box.size()};
  unsigned slot = 0;
  if (lookup(r, panel, box, mask, slot)) {
    stats = {src.bytes, box.bytes(), true};
    return box.size();
  }
  const auto path = slotPath(panel, slot), tmp = panel + ".mask.part";
  auto buffer = makeUniqueNoThrow<uint8_t[]>(1024);
  HalFile out;
  if (Storage.openFileForWrite("SYNC", tmp, out)) {
    if (buffer) out.setWriteBuffer(buffer.get(), 1024);
    if (out.write(&mask, sizeof(mask)) != sizeof(mask)) out.close();
  }
  bool corrupt = false;
  const bool ok = reduce(r, file, src, box, out, mask, corrupt);
  if (corrupt) {
    file.close();
    Storage.remove(source.c_str());
  }
  const bool saved = ok && out && out.size() == box.bytes() && out.seek(0) &&
                     out.write(&mask, sizeof(mask)) == sizeof(mask) && out.close() &&
                     Storage.replaceFile(tmp.c_str(), path.c_str());
  if (!saved) {
    out.close();
    Storage.remove(tmp.c_str());
  }
  if (!ok) return 0;
  stats = {src.bytes, saved ? box.bytes() : 0u, false};
  return box.size();
}
}  // namespace PocketDaily::Home::SyncCover
