#include <EpdFont.h>
#include <EpdFontFamily.h>
#include <FontDecompressor.h>
#include <gtest/gtest.h>
#include <zlib.h>

#include <cstdlib>
#include <vector>

// Vendored uzlib lacks checksum sources; font groups are raw DEFLATE and never call them.
extern "C" uint32_t uzlib_adler32(const void*, unsigned int, uint32_t) { std::abort(); }
extern "C" uint32_t uzlib_crc32(const void*, unsigned int, uint32_t) { std::abort(); }

namespace {

// Byte-aligned 2-bit rows, as fontconvert stores them before DEFLATE. Each glyph
// is 5x1, so a row spans two bytes and getBitmap must repack it.
constexpr uint8_t kAligned[] = {0x11, 0x40, 0x22, 0x80, 0x33, 0xC0};

std::vector<uint8_t> rawDeflate(const uint8_t* data, size_t size) {
  z_stream zs{};
  EXPECT_EQ(deflateInit2(&zs, 9, Z_DEFLATED, -15, 9, Z_DEFAULT_STRATEGY), Z_OK);
  std::vector<uint8_t> out(deflateBound(&zs, size));
  zs.next_in = const_cast<uint8_t*>(data);
  zs.avail_in = size;
  zs.next_out = out.data();
  zs.avail_out = out.size();
  EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

}  // namespace

// Compact records decode into caller scratch, so getBitmap cannot recover the glyph
// index from the pointer. The index must come from the lookup that found the glyph,
// including when the glyph is served by a family's fallback font.
TEST(FontDecompressor, CompactCompressedGlyphsUseTheLookupIndex) {
  const auto compressed = rawDeflate(kAligned, sizeof(kAligned));
  const EpdBuiltinGlyph glyphs[] = {{5, 1, 80, 0, 1, 0}, {5, 1, 80, 0, 1, 2}, {5, 1, 80, 0, 1, 4}};
  const EpdUnicodeInterval intervals[] = {{'A', 'C', 0}};
  const EpdFontGroup groups[] = {{0, static_cast<uint32_t>(compressed.size()), sizeof(kAligned), 3, 0}};
  EpdFontData builtinData{};
  builtinData.bitmap = compressed.data();
  builtinData.builtinGlyphs = glyphs;
  builtinData.intervals = intervals;
  builtinData.intervalCount = 1;
  builtinData.is2Bit = true;
  builtinData.groups = groups;
  builtinData.groupCount = 1;
  const EpdFont builtinFont(&builtinData);
  const EpdFontFamily builtin(&builtinFont);

  FontDecompressor fd;
  ASSERT_TRUE(fd.init());
  const uint8_t expected[][2] = {{0x22, 0x80}, {0x33, 0xC0}};
  for (int pass = 0; pass < 2; pass++) {
    // Pass 0 decompresses through the hot group; pass 1 reads the page buffer.
    if (pass == 1) {
      ASSERT_EQ(fd.prewarmCache(&builtinData, "BC"), 0);
    }
    for (uint32_t i = 0; i < 2; i++) {
      EpdGlyph scratch;
      uint32_t idx = 0;
      const EpdGlyph* glyph = builtin.getGlyph('B' + i, scratch, EpdFontFamily::REGULAR, &idx);
      ASSERT_EQ(glyph, &scratch);
      EXPECT_EQ(idx, i + 1);
      EXPECT_EQ(glyph->dataLength, 2);
      const uint8_t* bitmap = fd.getBitmap(&builtinData, glyph, idx);
      ASSERT_NE(bitmap, nullptr);
      EXPECT_EQ(bitmap[0], expected[i][0]) << "pass " << pass << " glyph " << i;
      EXPECT_EQ(bitmap[1], expected[i][1]) << "pass " << pass << " glyph " << i;
    }
  }
}

// FreeInkUI measures label ink through the family without a scratch glyph. Packed
// faces returned nothing there, so readers drew the header digits one pixel low.
TEST(EpdFontFamily, LookupWithoutScratchReadsPackedGlyphs) {
  const EpdBuiltinGlyph glyphs[] = {{5, 9, 80, 1, 9, 0}, {6, 11, 96, 0, 10, 12}};
  const EpdUnicodeInterval intervals[] = {{'0', '1', 0}};
  EpdFontData data{};
  data.builtinGlyphs = glyphs;
  data.intervals = intervals;
  data.intervalCount = 1;
  data.is2Bit = true;
  const EpdFont font(&data);
  const EpdFontFamily family(&font);

  const auto glyph = family.getGlyph('1');
  ASSERT_TRUE(glyph);
  EXPECT_EQ(glyph->width, 6);
  EXPECT_EQ(glyph->height, 11);
  EXPECT_EQ(glyph->top, 10);
  EXPECT_EQ(glyph->dataOffset, 12u);
  EXPECT_FALSE(family.getGlyph('A'));
}
