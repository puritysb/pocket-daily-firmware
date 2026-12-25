#pragma once

#include <cstddef>
#include <cstdint>

// Header of a text book's index.bin, shared by the reader that writes it and Home,
// which reads the page count: magic, version, file size, viewport width, lines per
// page, font key, margin, alignment, page count, then one u32 offset per page.
namespace TxtPageIndex {
constexpr uint32_t MAGIC = 0x54585449;  // "TXTI"
// v4: the font key is cachedFontId ^ GfxRenderer::glyphLayoutKey(); invisible codepoints
// and uncovered glyphs measure differently (glyph fallback, missing-glyph mark).
// v5: uncovered U+2588, U+25A0 and U+02BB take their substitute's width.
constexpr uint8_t VERSION = 5;
constexpr size_t VERSION_AT = 4;
constexpr size_t FILE_SIZE_AT = 5;
constexpr size_t PAGE_COUNT_AT = 26;
constexpr size_t HEADER_SIZE = 30;
}  // namespace TxtPageIndex
