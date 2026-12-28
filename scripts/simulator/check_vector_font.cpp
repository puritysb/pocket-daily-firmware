#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_FONT_FORMATS_H

#include <cstring>

// Link the simulator's own FreeInkFont archive. A flag in the application
// alone cannot prove that FreeType registered a working CFF driver.
static bool rendersGlyph(FT_Face face) {
  const char* format = FT_Get_Font_Format(face);
  if (!format || std::strcmp(format, "CFF") != 0 || !FT_Get_Char_Index(face, 'A')) return false;
  if (FT_Set_Pixel_Sizes(face, 0, 28) || FT_Load_Char(face, 'A', FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) return false;

  const auto& bitmap = face->glyph->bitmap;
  if (!bitmap.buffer || bitmap.pixel_mode != FT_PIXEL_MODE_GRAY) return false;
  for (unsigned int y = 0; y < bitmap.rows; ++y) {
    const auto* row = bitmap.buffer + static_cast<int>(y) * bitmap.pitch;
    for (unsigned int x = 0; x < bitmap.width; ++x) {
      if (row[x]) return true;
    }
  }
  return false;
}

int main(int argc, char** argv) {
  if (argc != 2) return 1;
  FT_Library library = nullptr;
  if (FT_Init_FreeType(&library)) return 2;
  FT_Face face = nullptr;
  int result = 3;
  if (FT_New_Face(library, argv[1], 0, &face) == 0) {
    result = rendersGlyph(face) ? 0 : 4;
    FT_Done_Face(face);
  }
  FT_Done_FreeType(library);
  return result;
}
