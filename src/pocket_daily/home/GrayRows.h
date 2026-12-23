#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace PocketDaily::Home::GrayRows {
// Eight pixels per group: a four-bit predictor/width code and 0..8
// payload bytes. 0..7 predict from the left, 8..14 from the row above
// (1..7 bits), 15 is raw. A row that would grow is stored verbatim.
inline unsigned residual(uint8_t value, uint8_t prediction) {
  const int delta = int(value) - prediction;
  return delta < 0 ? unsigned(-2 * delta - 1) : unsigned(2 * delta);
}

inline size_t encode(const uint8_t* row, const uint8_t* above, size_t width, uint8_t* out) {
  const size_t groups = width / 8;
  size_t pos = (groups + 1) / 2;
  memset(out, 0, pos);
  for (size_t g = 0; g < groups; ++g) {
    const size_t start = g * 8;
    unsigned left = 0, up = 0;
    for (size_t i = start; i < start + 8; ++i) {
      left |= residual(row[i], i ? row[i - 1] : 0);
      up |= residual(row[i], above[i]);
    }
    const bool vertical = up < left && left > 1;
    unsigned largest = vertical ? up : left;
    unsigned bits = 0;
    while (largest) {
      ++bits;
      largest >>= 1;
    }
    if (vertical && !bits) bits = 1;
    if (bits > 8) bits = 8;
    if (pos + bits > width) return width;
    const unsigned code = bits == 8 ? 15 : (vertical ? bits + 7 : bits);
    out[g / 2] |= uint8_t(code << ((g & 1) * 4));
    if (bits == 8) {
      memcpy(out + pos, row + start, 8);
      pos += 8;
      continue;
    }
    if (!bits) continue;
    unsigned pending = 0, used = 0;
    for (size_t i = start; i < start + 8; ++i) {
      pending |= residual(row[i], vertical ? above[i] : (i ? row[i - 1] : 0)) << used;
      used += bits;
      if (used >= 8) {
        out[pos++] = uint8_t(pending);
        pending >>= 8;
        used -= 8;
      }
    }
  }
  const size_t tail = width % 8;
  if (pos + tail >= width) return width;
  memcpy(out + pos, row + groups * 8, tail);
  return pos + tail;
}

// Fixed shifts let the C3 unpack an eight-pixel group without refilling
// a bit reservoir or branching on the predictor for each sample.
template <unsigned Bits, unsigned Index>
inline __attribute__((always_inline)) void unpack(const uint8_t* in, uint8_t* row, unsigned left, bool vertical) {
  constexpr unsigned offset = Index * Bits / 8, shift = Index * Bits % 8;
  unsigned v = in[offset];
  if constexpr (shift + Bits > 8) v |= unsigned(in[offset + 1]) << 8;
  v = (v >> shift) & ((1u << Bits) - 1);
  const int delta = int(v >> 1) ^ -int(v & 1);
  row[Index] = uint8_t((vertical ? row[Index] : left) + delta);
  if constexpr (Index < 7) unpack<Bits, Index + 1>(in, row, row[Index], vertical);
}

// The previous row is also the destination. No second decoder row.
inline bool decode(const uint8_t* in, size_t bytes, uint8_t* row, size_t width) {
  if (bytes == width) {
    memcpy(row, in, width);
    return true;
  }
  const size_t groups = width / 8;
  size_t pos = (groups + 1) / 2;
  if (bytes > width || pos > bytes) return false;
  for (size_t g = 0; g < groups; ++g) {
    const unsigned code = (in[g / 2] >> ((g & 1) * 4)) & 15;
    const unsigned bits = code < 8 ? code : code - 7;
    if (pos + bits > bytes) return false;
    const size_t start = g * 8;
    if (code == 15) {
      memcpy(row + start, in + pos, 8);
      pos += 8;
      continue;
    }
    if (!bits) {
      memset(row + start, start ? row[start - 1] : 0, 8);
      continue;
    }
    const auto left = start ? row[start - 1] : 0;
    switch (bits) {
      case 1:
        unpack<1, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 2:
        unpack<2, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 3:
        unpack<3, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 4:
        unpack<4, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 5:
        unpack<5, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 6:
        unpack<6, 0>(in + pos, row + start, left, code >= 8);
        break;
      case 7:
        unpack<7, 0>(in + pos, row + start, left, code >= 8);
        break;
      default:
        return false;
    }
    pos += bits;
  }
  const size_t tail = width % 8;
  if (pos + tail != bytes) return false;
  memcpy(row + groups * 8, in + pos, tail);
  return true;
}
}  // namespace PocketDaily::Home::GrayRows
