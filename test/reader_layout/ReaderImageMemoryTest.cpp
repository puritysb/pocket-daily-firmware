// Real reader/page/image/font/cache pipeline. Only the codec is deterministic:
// it refuses a cold decode while actual SD-font mini bitmaps occupy the heap.
// Pixel oracles are independently seeded .pxc bytes, not the tested decoder.
#include <Epub.h>
#include <Epub/Page.h>
#include <Epub/Section.h>
#include <Epub/converters/DirectPixelWriter.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <PngToBmpConverter.h>
#include <SdCardFont.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <new>
#include <string>
#include <vector>

#include "activities/reader/ReaderLayoutAhead.h"
#include "activities/reader/ReaderPageRenderer.h"

// Track the real ImageBlock RAM slot allocation. The codec's bounded heap model
// rejects while this exact live payload or resident SD glyph data occupies it.
// Other allocations are unchanged; no production allocator or renderer hook.
constexpr size_t TEST_PXC_BYTES = 40 * 32 / 4;
std::atomic<unsigned> livePixelSlots{0};
struct alignas(std::max_align_t) ArrayAllocation {
  size_t size;
};
void* operator new[](size_t size) {
  auto* header = static_cast<ArrayAllocation*>(std::malloc(sizeof(ArrayAllocation) + (size ? size : 1)));
  if (!header) throw std::bad_alloc();
  header->size = size;
  if (size == TEST_PXC_BYTES) ++livePixelSlots;
  return header + 1;
}
void operator delete[](void* pointer) noexcept {
  if (!pointer) return;
  auto* header = static_cast<ArrayAllocation*>(pointer) - 1;
  if (header->size == TEST_PXC_BYTES) --livePixelSlots;
  std::free(header);
}
void operator delete[](void* pointer, size_t) noexcept { operator delete[](pointer); }

namespace {
constexpr int FONT_ID = 7;
constexpr int IMAGE_W = 40, IMAGE_H = 32;
SdCardFont* decodingFont = nullptr;
unsigned decodeCalls = 0, rejectedForGlyphs = 0, rejectedForPixelCache = 0;
bool failCodec = false, skipCache = false;

uint8_t imagePixel(int x, int y) { return static_cast<uint8_t>((x / 3 + y / 5 + x * y) % 4); }
void writeCache(const std::string& path, int width = IMAGE_W, int height = IMAGE_H) {
  std::ofstream out(TestFs::map(path.c_str()), std::ios::binary);
  const uint16_t w = width, h = height;
  out.write(reinterpret_cast<const char*>(&w), 2);
  out.write(reinterpret_cast<const char*>(&h), 2);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; x += 4) {
      uint8_t b = 0;
      for (int i = 0; i < 4 && x + i < width; ++i) b |= imagePixel(x + i, y) << (6 - i * 2);
      out.put(static_cast<char>(b));
    }
  }
}

class MemoryLimitedDecoder final : public ImageToFramebufferDecoder {
 public:
  bool decodeToFramebuffer(const std::string&, GfxRenderer& renderer, const RenderConfig& config) override {
    ++decodeCalls;
    if (decodingFont && decodingFont->getEpdFont()->data->bitmap) {
      ++rejectedForGlyphs;
      return false;
    }
    if (livePixelSlots.load() != 0) {
      ++rejectedForPixelCache;
      return false;
    }
    if (failCodec) return false;
    DirectPixelWriter pixels;
    pixels.init(renderer);
    for (int y = 0; y < config.maxHeight; ++y) {
      pixels.beginRow(config.y + y);
      for (int x = 0; x < config.maxWidth; ++x) pixels.writePixel(config.x + x, imagePixel(x, y));
    }
    if (!skipCache) writeCache(config.cachePath, config.maxWidth, config.maxHeight);
    return true;
  }
  bool getDimensions(const std::string&, ImageDimensions& size) const override {
    size = {IMAGE_W, IMAGE_H};
    return true;
  }
  const char* getFormatName() const override { return "memory-limited test image"; }
};
MemoryLimitedDecoder decoder;

void put32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = static_cast<uint8_t>(value >> (8 * i));
}
// Real CPFONT v4, two-bit nonuniform glyphs, nonzero AV kerning and fi ligature.
std::vector<uint8_t> fontBytes() {
  constexpr size_t count = 95, glyphs = 76, left = glyphs + count * 16;
  constexpr size_t right = left + 6, matrix = right + 6, ligatures = matrix + 4, bitmap = ligatures + 8;
  std::vector<uint8_t> bytes(bitmap, 0);
  memcpy(bytes.data(), "CPFONT", 6);
  bytes[8] = 4;
  bytes[10] = bytes[12] = 1;
  put32(bytes, 36, 1);
  put32(bytes, 40, count);
  bytes[44] = 14;
  bytes[45] = 12;
  bytes[49] = bytes[51] = bytes[53] = bytes[54] = 2;
  bytes[55] = 1;
  put32(bytes, 56, 64);
  put32(bytes, 64, 32);
  put32(bytes, 68, 126);
  for (size_t i = 0; i < count; ++i) {
    EpdGlyph glyph{};
    glyph.width = 6 + i % 3;
    glyph.height = 7 + i % 4;
    glyph.top = glyph.height;
    glyph.advanceX = (glyph.width + 1) * 16;
    glyph.dataLength = (glyph.width * glyph.height * 2 + 7) / 8;
    glyph.dataOffset = bytes.size() - bitmap;
    if (i == 0) glyph.width = glyph.height = glyph.dataLength = 0;
    memcpy(bytes.data() + glyphs + i * 16, &glyph, sizeof(glyph));
    for (unsigned n = 0; n < glyph.dataLength; ++n) bytes.push_back(static_cast<uint8_t>(i * 37 + n * 53));
  }
  bytes[left] = bytes[right] = 'A';
  bytes[left + 2] = bytes[right + 2] = 1;
  bytes[left + 3] = bytes[right + 3] = 'V';
  bytes[left + 5] = bytes[right + 5] = 2;
  bytes[matrix + 1] = static_cast<uint8_t>(-24);
  bytes[matrix + 2] = static_cast<uint8_t>(-16);
  put32(bytes, ligatures, ('f' << 16) | 'i');
  put32(bytes, ligatures + 4, 'F');
  return bytes;
}

class ReaderImageMemory : public testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "/tmp/reader-image-XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    TestFs::root = dir;
    std::filesystem::create_directory(TestFs::root + "/.crosspoint");
    auto bytes = fontBytes();
    std::ofstream out(TestFs::root + "/test.cpfont", std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    out.close();
    ASSERT_TRUE(font.load("/test.cpfont"));
    renderer.begin();
    renderer.setOrientation(GfxRenderer::LandscapeClockwise);
    renderer.setFontCacheManager(&cache);
    renderer.insertFont(FONT_ID, EpdFontFamily(font.getEpdFont()));
    renderer.registerSdCardFont(FONT_ID, &font);
    decodingFont = &font;
    decodeCalls = rejectedForGlyphs = rejectedForPixelCache = 0;
    failCodec = skipCache = false;
    ImageBlock::clearRenderFailures();
    ImageBlock::releaseRenderCache();
    std::ofstream(TestFs::root + "/one.png").put('1');
    std::ofstream(TestFs::root + "/two.png").put('2');
    std::ofstream(TestFs::root + "/three.png").put('3');
  }
  void TearDown() override {
    ImageBlock::releaseRenderCache();
    ImageBlock::clearRenderFailures();
    decodingFont = nullptr;
    std::filesystem::remove_all(TestFs::root);
  }
  void addText(Page& page, int y) {
    auto block = std::make_unique<TextBlock>(
        std::vector<std::string>{"AVATAR", "office", "VAV"}, std::vector<int16_t>{0, 80, 150},
        std::vector<EpdFontFamily::Style>(3, EpdFontFamily::REGULAR), std::vector<uint8_t>{}, std::vector<uint16_t>{});
    page.elements.push_back(std::make_unique<PageLine>(std::move(block), 10, y));
  }
  Page makePage(bool images = true, bool multiple = false) {
    Page page;
    page.elements.reserve(6);
    addText(page, 10);
    if (images)
      page.elements.push_back(
          std::make_unique<PageImage>(std::make_unique<ImageBlock>("/one.png", "", IMAGE_W, IMAGE_H), 30, 45));
    addText(page, 95);
    if (multiple) {
      page.elements.push_back(
          std::make_unique<PageImage>(std::make_unique<ImageBlock>("/two.png", "", IMAGE_W, IMAGE_H), 120, 135));
      page.elements.push_back(
          std::make_unique<PageImage>(std::make_unique<ImageBlock>("/three.png", "", IMAGE_W, IMAGE_H), 220, 180));
    }
    return page;
  }
  using Pixels = std::array<std::vector<uint8_t>, 3>;
  Pixels render(const Page& page, bool aa = true, bool queued = false, bool dither = false) {
    ReaderPageRenderer::Options options;
    options.fontId = FONT_ID;
    options.textAntiAliasing = aa;
    options.ditherImages = dither;
    options.marginLeft = options.marginTop = 4;
    options.nextTurnQueued = [](void* context) { return *static_cast<bool*>(context); };
    options.context = &queued;
    renderer.clearScreen();
    std::fill(panel.lsb_.begin(), panel.lsb_.end(), 0);
    std::fill(panel.msb_.begin(), panel.msb_.end(), 0);
    int untilFull = 3;
    ReaderPageRenderer::render(renderer, page, options, untilFull);
    return {panel.fb_, panel.lsb_, panel.msb_};
  }
  void removeImageCaches() {
    ImageBlock::releaseRenderCache();
    for (const auto* name : {"one", "two", "three"}) std::filesystem::remove(TestFs::root + "/" + name + ".pxc");
  }
  HalDisplay panel;
  GfxRenderer renderer{panel};
  FontCacheManager cache{renderer.getFontMap(), renderer.getSdCardFonts()};
  SdCardFont font;
};

TEST_F(ReaderImageMemory, MonochromeImagesLeaveTextAndSubsequentGrayscalePagesIntact) {
  auto page = makePage();
  auto text = makePage(false);
  for (bool aa : {false, true}) {
    const auto textPixels = render(text, aa);
    removeImageCaches();
    const auto mono = render(page, aa, false, true);
    EXPECT_FALSE(renderer.imagesDitheredInBw());
    EXPECT_NE(mono[0], textPixels[0]);
    EXPECT_EQ(mono[1], textPixels[1]);
    EXPECT_EQ(mono[2], textPixels[2]);
    removeImageCaches();
    writeCache("/one.pxc");
    EXPECT_EQ(mono, render(page, aa, false, true));
    EXPECT_NE(mono, render(page, aa));
  }
}

TEST_F(ReaderImageMemory, ColdImageMatchesCachedPixelsWithTextAndAllGrayscaleOrientations) {
  auto page = makePage();
  for (const auto orientation : {GfxRenderer::Portrait, GfxRenderer::LandscapeClockwise, GfxRenderer::PortraitInverted,
                                 GfxRenderer::LandscapeCounterClockwise}) {
    renderer.setOrientation(orientation);
    for (bool inverted : {false, true}) {
      panel.setInverted(inverted);
      for (bool aa : {false, true}) {
        removeImageCaches();
        writeCache("/one.pxc");
        const auto expected = render(page, aa);
        removeImageCaches();
        // Prior UI/text residue must also be shed before the first decoder.
        ASSERT_EQ(font.prewarm("AVATAR office VAV", 1), 1);  // Fixture omits U+FFFD.
        ASSERT_NE(font.getEpdFont()->data->bitmap, nullptr);
        const auto before = decodeCalls;
        EXPECT_EQ(render(page, aa), expected);
        EXPECT_EQ(decodeCalls - before, 1U);
        EXPECT_EQ(rejectedForGlyphs, 0U);
      }
    }
  }
}

TEST_F(ReaderImageMemory, MixedCachedAndTwoColdImagesMatchWarmReference) {
  auto page = makePage(true, true);
  for (const auto* name : {"one", "two", "three"}) writeCache(std::string("/") + name + ".pxc");
  const auto expected = render(page);
  // Keep both the first image's disk cache and the previous render's RAM slot.
  ASSERT_EQ(livePixelSlots.load(), 1U);
  std::filesystem::remove(TestFs::root + "/two.pxc");
  std::filesystem::remove(TestFs::root + "/three.pxc");
  EXPECT_EQ(render(page), expected);
  EXPECT_EQ(decodeCalls, 2U);
  EXPECT_EQ(rejectedForGlyphs, 0U);
  EXPECT_EQ(rejectedForPixelCache, 0U);
  EXPECT_EQ(render(page), expected);
  EXPECT_EQ(decodeCalls, 2U);
}

TEST_F(ReaderImageMemory, CodecFailureIsAttemptedOnceAcrossBwAndGrayAndRerender) {
  auto page = makePage();
  failCodec = true;
  const auto pixels = render(page);
  EXPECT_EQ(decodeCalls, 1U);
  EXPECT_EQ(rejectedForGlyphs, 0U);
  EXPECT_FALSE(std::filesystem::exists(TestFs::root + "/one.pxc"));
  EXPECT_EQ(render(page), pixels);
  EXPECT_EQ(decodeCalls, 1U);
}

TEST_F(ReaderImageMemory, MissingCacheAfterSuccessfulDecodeRemainsBoundedAndDoesNotClaimCachedSuccess) {
  auto page = makePage();
  skipCache = true;
  render(page);
  // Successful prepass without a persisted cache still follows the existing BW
  // failure/suppression path. It must not loop or report the image cached.
  EXPECT_EQ(decodeCalls, 2U);
  EXPECT_EQ(rejectedForGlyphs, 1U);
  EXPECT_FALSE(std::filesystem::exists(TestFs::root + "/one.pxc"));
  render(page);
  EXPECT_EQ(decodeCalls, 2U);
}

TEST_F(ReaderImageMemory, WarmAndTextOnlyPathsAndQueuedTurnRetainNormalPixels) {
  auto text = makePage(false);
  const auto expected = render(text);
  EXPECT_EQ(render(text), expected);
  EXPECT_EQ(decodeCalls, 0U);
  auto page = makePage();
  writeCache("/one.pxc");
  const auto queued = render(page, true, true);
  removeImageCaches();
  EXPECT_EQ(render(page, true, true), queued);
  EXPECT_EQ(decodeCalls, 1U);
  EXPECT_EQ(rejectedForGlyphs, 0U);
}

TEST_F(ReaderImageMemory, ColdImagePreservesAdvancesAndIncrementalSectionBytes) {
  std::filesystem::copy_file(LONG_PARAGRAPH_EPUB, TestFs::root + "/book.epub");
  auto epub = std::make_shared<Epub>("/book.epub", "/.crosspoint");
  ASSERT_TRUE(epub->load(true, false));
  SectionLayout layout;
  layout.fontId = FONT_ID;
  layout.lineCompression = 1;
  layout.viewportWidth = 180;
  layout.viewportHeight = 60;
  layout.embeddedStyle = true;
  Section reference(epub, 2, renderer);
  ASSERT_TRUE(layout.startBuild(reference));
  ASSERT_TRUE(reference.buildSomeMore(0));
  const auto bytesFor = [](Section& section) {
    std::vector<std::vector<uint8_t>> all;
    for (unsigned i = 0; i < section.pageCount; ++i) {
      auto p = section.loadPage(i);
      if (!p) return std::vector<std::vector<uint8_t>>{};
      HalFile out;
      if (!Storage.openFileForWrite("TEST", "/page.bin", out) || !p->serialize(out))
        return std::vector<std::vector<uint8_t>>{};
      out.close();
      std::ifstream in(TestFs::root + "/page.bin", std::ios::binary);
      all.emplace_back(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return all;
  };
  const auto expected = bytesFor(reference);
  ASSERT_GT(expected.size(), 1U);
  reference.clearCache();
  Section partial(epub, 2, renderer);
  ASSERT_TRUE(layout.startBuild(partial));
  ASSERT_TRUE(partial.buildSomeMore(1));
  ASSERT_TRUE(partial.isBuilding());
  ASSERT_EQ(font.buildAdvanceTable("AVATAR office VAV", 1), 0);
  const auto a = font.getAdvance('A', 0);
  ASSERT_GT(a, 0);
  render(makePage());
  EXPECT_TRUE(font.hasAdvanceTable());
  EXPECT_EQ(font.getAdvance('A', 0), a);
  ASSERT_TRUE(partial.buildSomeMore(0));
  EXPECT_EQ(bytesFor(partial), expected);
}
}  // namespace

// No production factory/PNG/JPEG codec is linked into this deterministic target.
class JpegToFramebufferConverter {};
class PngToFramebufferConverter {};
std::unique_ptr<JpegToFramebufferConverter> ImageDecoderFactory::jpegDecoder;
std::unique_ptr<PngToFramebufferConverter> ImageDecoderFactory::pngDecoder;
ImageToFramebufferDecoder* ImageDecoderFactory::getDecoder(const std::string&) { return &decoder; }
bool ImageDecoderFactory::isFormatSupported(const std::string&) { return true; }
bool PngToBmpConverter::pngFileToBmpStream(HalFile&, Print&, bool, bool) { return false; }
bool PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(HalFile&, Print&, int, int, bool, Print*) { return false; }
bool JpegToBmpConverter::jpegFileToBmpStream(HalFile&, Print&, bool, bool) { return false; }
bool JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(HalFile&, Print&, int, int, bool, Print*) { return false; }

TEST(KeyboardRemoteFramebuffer, RepeatedOwnershipTransfersReattachTheNewWhiteBuffer) {
  HalDisplay panel;
  GfxRenderer renderer{panel};
  renderer.begin();
  for (int cycle = 0; cycle < 100; ++cycle) {
    renderer.drawPixel(3, 4);
    ASSERT_TRUE(renderer.releaseFrameBufferForRemote());
    EXPECT_FALSE(renderer.hasFrameBuffer());
    EXPECT_TRUE(panel.fb_.empty());
    EXPECT_FALSE(renderer.releaseFrameBufferForRemote());
    // Occupy the freed allocation so a stale cached renderer pointer is exposed.
    std::vector<uint8_t> competing(HalDisplay::BUFFER_SIZE, static_cast<uint8_t>(cycle));
    ASSERT_TRUE(renderer.restoreFrameBufferAfterRemote());
    ASSERT_EQ(renderer.getFrameBuffer(), panel.getFrameBuffer());
    EXPECT_TRUE(std::all_of(panel.fb_.begin(), panel.fb_.end(), [](uint8_t b) { return b == 0xFF; }));
    EXPECT_EQ(competing[0], static_cast<uint8_t>(cycle));
  }
}

TEST(KeyboardRemoteFramebuffer, FailedRestoreNeverPublishesAnInvalidFramebuffer) {
  HalDisplay panel;
  GfxRenderer renderer{panel};
  renderer.begin();
  ASSERT_TRUE(renderer.releaseFrameBufferForRemote());
  panel.failRemoteRestore = true;
  EXPECT_FALSE(renderer.restoreFrameBufferAfterRemote());
  EXPECT_FALSE(renderer.hasFrameBuffer());
  panel.failRemoteRestore = false;
  EXPECT_TRUE(renderer.restoreFrameBufferAfterRemote());
  EXPECT_TRUE(renderer.hasFrameBuffer());
}

TEST(KeyboardRemoteFramebuffer, AStoredOverlayCannotBeFreedUnderItsOwner) {
  HalDisplay panel;
  GfxRenderer renderer{panel};
  renderer.begin();
  ASSERT_TRUE(renderer.storeBwBuffer());
  EXPECT_FALSE(renderer.releaseFrameBufferForRemote());
  EXPECT_TRUE(renderer.hasFrameBuffer());
  renderer.discardStoredBwBuffer();
  EXPECT_TRUE(renderer.releaseFrameBufferForRemote());
  EXPECT_TRUE(renderer.restoreFrameBufferAfterRemote());
}

TEST_F(ReaderImageMemory, StreamingTextPreservesEveryPixelAcrossAAOrientationsAndStripSizes) {
  auto page = makePage(false);
  panel.direct = true;
  ReaderPageRenderer::Options options;
  options.fontId = FONT_ID;
  options.marginLeft = options.marginTop = 4;
  std::array<uint8_t, 4096> scratch{};
  for (auto orientation : {GfxRenderer::Portrait, GfxRenderer::LandscapeClockwise, GfxRenderer::PortraitInverted,
                           GfxRenderer::LandscapeCounterClockwise}) {
    renderer.setOrientation(orientation);
    for (const bool aa : {false, true}) {
      const auto reference = render(page, aa);
      options.textAntiAliasing = aa;
      ASSERT_TRUE(renderer.releaseFrameBufferForRemote());
      for (const uint32_t capacity : {99U, 1287U, 4096U}) {
        ASSERT_TRUE(ReaderPageRenderer::renderStreaming(renderer, page, options, scratch.data(), capacity));
        ASSERT_FALSE(renderer.hasFrameBuffer());
        for (size_t i = 0; i < reference[0].size(); ++i) {
          uint8_t lsb = 0, msb = 0;
          for (int bit = 0; bit < 8; ++bit) {
            const uint8_t mask = 1U << bit;
            const int level = reference[0][i] & mask             ? 3
                              : !aa || !(reference[2][i] & mask) ? 0
                              : reference[1][i] & mask           ? 1
                                                                 : 2;
            if (level == 1 || level == 3) lsb |= mask;
            if (level >= 2) msb |= mask;
          }
          ASSERT_EQ(panel.lsb_[i], lsb) << "byte " << i;
          ASSERT_EQ(panel.msb_[i], msb) << "byte " << i;
        }
      }
      ASSERT_TRUE(renderer.restoreFrameBufferAfterRemote());
    }
  }
}

// Regression: showing the base first on a combined panel re-drove the whole
// page, white paper included, on every turn and left ghosts after a few pages.
TEST_F(ReaderImageMemory, CombinedPanelDefersTheBaseAndNeverDropsAPage) {
  panel.combined = true;
  auto page = makePage(false);
  ReaderPageRenderer::Options options;
  options.fontId = FONT_ID;
  options.textAntiAliasing = true;
  options.refreshFrequency = 3;
  options.nextTurnQueued = [](void*) { return true; };  // rapid turns must still show each stashed page
  int untilClean = 3;
  for (int turn = 1; turn <= 6; ++turn) {
    renderer.clearScreen();
    ReaderPageRenderer::render(renderer, page, options, untilClean);
    EXPECT_EQ(panel.c.gray, static_cast<unsigned>(turn));
  }
  EXPECT_EQ(panel.bwFrames, 0U);
  EXPECT_EQ(panel.fastBases, 4U);
  EXPECT_EQ(panel.cleanBases, 2U);

  // Without anti-aliasing there is no gray pass to carry the base.
  options.textAntiAliasing = false;
  ReaderPageRenderer::render(renderer, page, options, untilClean);
  EXPECT_EQ(panel.bwFrames, 1U);

  // Panels with a separate base keep the previous order and may yield.
  panel.combined = false;
  options.textAntiAliasing = true;
  ReaderPageRenderer::render(renderer, page, options, untilClean);
  EXPECT_EQ(panel.bwFrames, 2U);
  EXPECT_EQ(panel.c.gray, 6U);
}

TEST_F(ReaderImageMemory, StreamingRefusesImagesUnsupportedPanelsAndInvalidScratchBeforeDrawing) {
  auto text = makePage(false);
  auto image = makePage(true);
  ReaderPageRenderer::Options options;
  options.fontId = FONT_ID;
  std::array<uint8_t, 4096> scratch{};
  const unsigned before = panel.c.gray;
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, text, options, scratch.data(), scratch.size()));
  panel.direct = true;
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, image, options, scratch.data(), scratch.size()));
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, text, options, nullptr, scratch.size()));
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, text, options, scratch.data(), 98));
  panel.setInverted(true);
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, text, options, scratch.data(), scratch.size()));
  EXPECT_EQ(panel.c.gray, before);
  EXPECT_EQ(decodeCalls, 0U);
}

TEST_F(ReaderImageMemory, StreamingCancelsAnIncompleteRasterBeforeAnyRefresh) {
  panel.direct = true;
  auto page = makePage(false);
  ReaderPageRenderer::Options options;
  options.fontId = FONT_ID;
  options.textAntiAliasing = true;
  // Inject the same error signal an unreadable nonempty glyph raises during
  // rasterization; no partial absolute plane may reach panel activation.
  options.context = &renderer;
  options.drawStatusBar = [](void* context) { static_cast<GfxRenderer*>(context)->noteGlyphRasterFailure(); };
  std::array<uint8_t, 4096> scratch{};
  const unsigned before = panel.c.gray;
  EXPECT_FALSE(ReaderPageRenderer::renderStreaming(renderer, page, options, scratch.data(), scratch.size()));
  EXPECT_EQ(panel.c.gray, before);
  EXPECT_FALSE(renderer.grayPlanesAreAbsolute());
  EXPECT_FALSE(renderer.absoluteTextAntialiasing());
}

TEST_F(ReaderImageMemory, ReleasedFrameRefusesOrdinaryDrawingButKeepsStripWritesValid) {
  renderer.setOrientation(GfxRenderer::LandscapeCounterClockwise);
  ASSERT_TRUE(renderer.releaseFrameBufferForRemote());
  const auto before = panel.c;
  std::array<uint8_t, 99> band{};
  band.fill(0xff);
  renderer.clearScreen();
  renderer.fillRect(0, 0, 8, 8);
  renderer.invertScreen();
  EXPECT_EQ(renderer.readFramebufferRegion(0, 0, 8, 1, band.data(), band.size()), 0U);
  renderer.writeFramebufferRegion(0, 0, 8, 1, band.data());
  EXPECT_FALSE(renderer.storeBwBuffer());
  renderer.displayBuffer();
  renderer.displayBufferAsync();
  EXPECT_EQ(panel.c.fast, before.fast);
  EXPECT_EQ(panel.c.half, before.half);
  EXPECT_EQ(panel.c.full, before.full);
  renderer.beginStripTarget(band.data(), 0, 1);
  renderer.fillRect(0, 0, 8, 1);
  renderer.endStripTarget();
  EXPECT_EQ(band[0], 0);
  EXPECT_EQ(band[1], 0xff);
  ASSERT_TRUE(renderer.restoreFrameBufferAfterRemote());
}
