#include <GfxRenderer.h>
#include <HalStorage.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "Epub/converters/JpegToFramebufferConverter.h"
#include "WideJpeg.h"

// Enlarging a JPEG must sample only the decoded block (CrossPoint #4822).
// At 1.5x, x=768 maps just below source column 512, the start of the last decoded
// block. Reading in front of it picks up the previous row's black pixel.
TEST(JpegScaling, EnlargingClampsAtTheDecodedBlockStart) {
  constexpr int WIDTH = 792, HEIGHT = 60, VISIBLE = 776;  // clipped before the black stripe
  constexpr int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  FileTest::files["wide.jpg"] = {std::begin(WIDE_JPEG), std::end(WIDE_JPEG)};
  GfxRenderer renderer;
  renderer.orientation = GfxRenderer::LandscapeCounterClockwise;
  renderer.mode = GfxRenderer::GRAYSCALE_LSB;  // the wrong sample moves level 1 to 0
  renderer.absolute = true;
  renderer.physicalWidth = VISIBLE;
  renderer.physicalHeight = renderer.rows = HEIGHT;
  std::vector<uint8_t> frame(renderer.getDisplayWidthBytes() * HEIGHT);
  renderer.target = frame.data();
  RenderConfig config{};
  config.maxWidth = WIDTH;
  config.maxHeight = HEIGHT;
  config.useExactDimensions = true;

  JpegToFramebufferConverter converter;
  ASSERT_TRUE(converter.decodeToFramebuffer("wide.jpg", renderer, config));
  int wrong = 0;
  for (int y = 0; y < HEIGHT; ++y) {
    for (int x = 0; x < VISIBLE; ++x) {
      const int level = std::clamp(104 + (BAYER[y % 4][x % 4] - 8) * 5, 0, 255) / 64;
      const bool white = frame[y * renderer.getDisplayWidthBytes() + x / 8] & (0x80 >> (x % 8));
      wrong += white != ((level & 1) != 0);
    }
  }
  EXPECT_EQ(wrong, 0);
  FileTest::files.clear();
}
