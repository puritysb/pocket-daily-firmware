#pragma once

#include <InflateReader.h>

#include <memory>
#include <new>

#include "StarterFont.generated.h"

namespace StarterFont {
// Only used on first install or revision changes. Keep the 4 KiB scratch
// off the loop stack and release it before the reader and radios start.
template <class Output>
bool unpack(Output& file, const uint8_t* packed, size_t remaining) {
  std::unique_ptr<uint8_t[]> scratch(new (std::nothrow) uint8_t[blockSize + 1]);
  if (!scratch) return false;
  uint32_t a = 1, b = 0;
  size_t written = 0;
  while (written < size) {
    if (remaining < 2) return false;
    const size_t length = packed[0] | (static_cast<size_t>(packed[1]) << 8);
    if (length == 0 || length > remaining - 2) return false;
    InflateReader reader;
    reader.init(false);
    reader.setSource(packed + 2, length);
    const size_t expected = size - written < blockSize ? size - written : blockSize;
    size_t produced = 0;
    if (reader.readAtMost(scratch.get(), expected + 1, &produced) != InflateStatus::Done || produced != expected)
      return false;
    for (size_t i = 0; i < produced; ++i) {
      a = (a + scratch[i]) % 65521;
      b = (b + a) % 65521;
    }
    if (file.write(scratch.get(), produced) != produced) return false;
    written += produced;
    packed += length + 2;
    remaining -= length + 2;
  }
  return remaining == 0 && ((b << 16) | a) == checksum;
}
}  // namespace StarterFont
