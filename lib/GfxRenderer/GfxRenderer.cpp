#include "GfxRenderer.h"

#include <BidiUtils.h>
#include <BoardConfig.h>
#include <BuildScratch.h>
#include <FontDecompressor.h>
#include <HalGPIO.h>
#include <Logging.h>
#include <MemoryManager.h>
#include <SdCardFont.h>
#include <ShapingTokens.h>
#include <TtfEpdFont.h>
#include <Utf8.h>

#include <algorithm>
#include <cmath>
#include <memory>

#include "../Memory/Memory.h"
#include "FontCacheManager.h"
#include "GlyphBitmap.h"

namespace {
constexpr int trackingBetween(const uint32_t leftCp, const uint32_t rightCp, const int8_t tracking) {
  const auto isSpace = [](const uint32_t cp) { return cp == ' ' || cp == 0xA0 || cp == 0x3000; };
  return leftCp == 0 || isSpace(leftCp) || isSpace(rightCp) ? 0 : tracking;
}

/**
 * Resolves the requested style to the best available style in the given SD card font.
 * Falls back gracefully when the font lacks the requested variant.
 */
uint8_t resolveSdCardStyle(const SdCardFont& font, const EpdFontFamily::Style style) {
  return font.resolveStyle(static_cast<uint8_t>(style));
}

}  // namespace

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, BidiUtils::BidiBaseDir baseDir);

// Keep Unicode in page caches and selections. Only replace it for measurement,
// prewarming and drawing, using the same face and the same visual order.
const char* shapeVisual(const EpdFontData* data, const char* visual, std::string& storage) {
  if (data && data->shapeHandler && data->shapeHandler(data->glyphMissCtx, visual, &storage)) return storage.c_str();
  return visual;
}

// Appends the shaped visual form of every RTL token in `text` to `shapedOut`.
// getTextAdvanceX() measures the bidi-reordered, Arabic-shaped codepoint stream,
// so the SD advance table must be warmed with the presentation forms as well as
// the logical codepoints — otherwise every RTL word measurement misses the fast
// path and falls through to onGlyphMiss(), which opens the .cpfont and reads
// glyph metadata + bitmap into the 8-slot overflow ring, once per glyph.
// Tokens without RTL lead bytes (0xD6-0xDB) are skipped with a byte scan, so
// pure-LTR text pays almost nothing.
void appendShapedRtlTokens(const char* text, std::string& shapedOut) {
  const auto isBreak = [](const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; };
  std::string token;
  std::string visual;
  const char* p = text;
  while (*p) {
    while (*p && isBreak(*p)) ++p;
    const char* start = p;
    bool hasRtlBytes = false;
    while (*p && !isBreak(*p)) {
      const auto b = static_cast<unsigned char>(*p);
      hasRtlBytes = hasRtlBytes || (b >= 0xD6 && b <= 0xDB);
      ++p;
    }
    if (!hasRtlBytes) continue;
    token.assign(start, p - start);
    if (BidiUtils::applyBidiVisual(token.c_str(), visual, static_cast<int>(BidiUtils::BidiBaseDir::AUTO))) {
      shapedOut += visual;
    }
  }
}
}  // namespace

const uint8_t* GfxRenderer::getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph,
                                           uint32_t glyphIndex) const {
  // Vector (TTF) fonts: the glyph bitmap lives in the font's own cache, keyed by
  // the EpdGlyph the miss handler returned. Checked first so it never reaches the
  // SdCardFont overflow cast below. nullptr = zero-width glyph (e.g. space).
  if (fontData->vectorBitmapHandler != nullptr) {
    return fontData->vectorBitmapHandler(fontData->glyphMissCtx, glyph);
  }
  if (fontData->groups != nullptr) {
    auto* fd = fontCacheManager_ ? fontCacheManager_->getDecompressor() : nullptr;
    if (!fd) {
      LOG_ERR("GFX", "Compressed font but no FontDecompressor set");
      return nullptr;
    }
    if (glyphIndex == UINT32_MAX) glyphIndex = static_cast<uint32_t>(glyph - fontData->glyph);
    // For page-buffer hits the pointer is stable for the page lifetime.
    // For hot-group hits it is valid only until the next getBitmap() call — callers
    // must consume it (draw the glyph) before requesting another bitmap.
    return fd->getBitmap(fontData, glyph, glyphIndex);
  }
  // For SD card fonts, check if the glyph was loaded on demand into the overflow
  // buffer.  getOverflowBitmap() returns:
  //   - bitmap pointer for overflow glyphs with bitmap data
  //   - nullptr for overflow glyphs without bitmap data (e.g. space: width=0, height=0)
  //   - nullptr for non-overflow glyphs (normal prewarmed path)
  // We distinguish overflow-with-no-bitmap from non-overflow by checking isOverflowGlyph().
  if (fontData->glyphMissCtx) {
    auto* sdFont = SdCardFont::fromMissCtx(fontData->glyphMissCtx);
    if (sdFont->isOverflowGlyph(glyph)) {
      return sdFont->getOverflowBitmap(glyph);  // may be nullptr for zero-width glyphs
    }
  }
  return &fontData->bitmap[glyph->dataOffset];
}

int GfxRenderer::ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask) const {
  int missed = 0;
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    std::string shaped;
    appendShapedRtlTokens(utf8Text, shaped);
    missed = it->second->buildAdvanceTable(utf8Text, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
  if (it == sdCardFonts_.end()) {
    prepareFallbackAdvances(fontId, nullptr, utf8Text, nullptr);
  } else if (missed > 0 && fallbackAllowed(fontId)) {
    missed = prepareFallbackAdvances(fontId, nullptr, utf8Text, nullptr);
  }
  return missed;
}

int GfxRenderer::ensureSdCardFontReady(int fontId, const std::vector<std::string>& words, bool includeHyphen,
                                       uint8_t styleMask, const std::vector<EpdFontFamily::Style>* wordStyles) const {
  int missed = 0;
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // Make the paragraph's advances resident in the bounded, persistent
    // advance cache (batched SD reads, least recently requested evicted).
    missed = it->second->buildAdvanceTable(words, includeHyphen, styleMask, wordStyles);
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
  if (it == sdCardFonts_.end()) {
    prepareFallbackAdvances(fontId, &words, nullptr, wordStyles);
  } else if (missed > 0 && fallbackAllowed(fontId)) {
    missed = prepareFallbackAdvances(fontId, &words, nullptr, wordStyles);
  }
  return missed;
}

void GfxRenderer::setFontCacheManager(FontCacheManager* m) {
  fontCacheManager_ = m;
  if (m) m->attachRenderer(this);
}

bool GfxRenderer::fallbackAllowed(const int fontId) const {
  if (!fallbackProvider_) return false;
  // BoundedUI fonts serve live network-mode views: no second font there.
  const auto it = sdCardFonts_.find(fontId);
  return it == sdCardFonts_.end() || it->second->loadMode() != SdCardFont::LoadMode::BoundedUI;
}

bool GfxRenderer::fontCovers(const int fontId, const EpdFontFamily& font, const uint32_t cp,
                             const EpdFontFamily::Style style) const {
  const auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) return it->second->hasGlyph(cp, static_cast<uint8_t>(style) & 0x03);
  return font.hasCodepoint(cp, style);  // flash font: interval lookup, no I/O
}

SdCardFont* GfxRenderer::fallbackForCodepoint(const uint32_t cp, const uint8_t style) const {
  const auto covers = [cp, style](SdCardFont* face) { return face && face->hasGlyph(cp, style); };
  if (utf8IsCjkBreakable(cp) || utf8IsHangul(cp)) {
    if (auto* world = worldFallbackFont(true); covers(world)) return world;
  }
  if (auto* symbols = fallbackFont(true); covers(symbols)) return symbols;
  auto* world = worldFallbackFont(true);
  return covers(world) ? world : nullptr;
}

namespace {
constexpr uint32_t FULL_BLOCK = 0x2588;
constexpr uint32_t BLACK_SQUARE = 0x25A0;
constexpr uint32_t TURNED_COMMA = 0x02BB;  // Hawaiian okina
constexpr uint32_t LEFT_SINGLE_QUOTE = 0x2018;

constexpr bool hasSubstitute(const uint32_t cp) { return cp == FULL_BLOCK || cp == BLACK_SQUARE || cp == TURNED_COMMA; }

// Box for a solid symbol, from the font's ascender alone so that measuring and
// drawing agree without loading a glyph. A full block fills its whole advance:
// a run of them, such as a redacted passage, has no gaps.
EpdGlyph solidGlyph(const uint32_t cp, const EpdFontData& data) {
  const int ascender = std::clamp(data.ascender > 0 ? data.ascender : 8, 1, 255);
  const int advance = std::max(1, (ascender * 3 + 3) / 4);
  const int side = cp == BLACK_SQUARE ? std::max(1, (ascender * 2 + 2) / 3) : advance;
  const int height = cp == BLACK_SQUARE ? side : ascender;
  EpdGlyph glyph{};
  glyph.width = static_cast<uint8_t>(side);
  glyph.height = static_cast<uint8_t>(height);
  glyph.advanceX = static_cast<uint16_t>(fp4::fromPixel(advance));
  glyph.left = static_cast<int16_t>((advance - side) / 2);
  glyph.top = static_cast<int16_t>(height + (ascender - height) / 2);
  return glyph;
}
}  // namespace

GfxRenderer::GlyphRef GfxRenderer::resolveGlyph(const EpdFontFamily& font, const uint32_t cp,
                                                const EpdFontFamily::Style style, const bool allowFallback,
                                                EpdGlyph& scratch) const {
  uint32_t idx = 0;
  if (const EpdGlyph* glyph = font.findGlyph(cp, scratch, style, &idx)) return {glyph, font.getData(style), idx, true};
  if (SdCardFont* fallback = allowFallback ? fallbackForCodepoint(cp, static_cast<uint8_t>(style)) : nullptr) {
    const uint8_t fallbackStyle = fallback->resolveStyle(static_cast<uint8_t>(style) & 0x03);
    const EpdFont* fallbackFace = fallback->getEpdFont(fallbackStyle);
    // hasGlyph() is a resident-interval check, so a codepoint the fallback lacks
    // costs no SD access however often it repeats.
    if (fallbackFace && fallback->hasGlyph(cp, fallbackStyle)) {
      if (const EpdGlyph* glyph = fallbackFace->findGlyph(cp, scratch, &idx))
        return {glyph, fallbackFace->data, idx, false};
    }
  }
  if (cp == TURNED_COMMA) return resolveGlyph(font, LEFT_SINGLE_QUOTE, style, allowFallback, scratch);
  const EpdFontData* data = font.getData(style);
  if (!hasSubstitute(cp) || !data) return {};
  scratch = solidGlyph(cp, *data);
  return {&scratch, data, 0, true, true};
}

int32_t GfxRenderer::missingGlyphAdvanceFP(const EpdFontData* data) {
  const int lineHeight = data ? data->advanceY : 0;
  return fp4::fromPixel(std::max(4, lineHeight * 5 / 12));
}

int32_t GfxRenderer::fallbackAdvanceFP(const EpdFontFamily& font, const uint32_t cp, const EpdFontFamily::Style style,
                                       const bool allowFallback, const EpdFontData* primaryData) const {
  if (allowFallback) {
    if (SdCardFont* fallback = fallbackForCodepoint(cp, static_cast<uint8_t>(style))) {
      const uint8_t fallbackStyle = fallback->resolveStyle(static_cast<uint8_t>(style) & 0x03);
      uint16_t advance = 0;
      if (fallback->lookupAdvance(cp, fallbackStyle, &advance)) return advance;
      if (fallback->hasGlyph(cp, fallbackStyle)) {
        const EpdFont* face = fallback->getEpdFont(fallbackStyle);
        const EpdGlyph* glyph = face ? face->findGlyph(cp) : nullptr;
        if (glyph) return glyph->advanceX;
      }
    }
  }
  if (hasSubstitute(cp)) {
    EpdGlyph scratch;
    const GlyphRef ref = resolveGlyph(font, cp, style, allowFallback, scratch);
    if (ref.glyph) return ref.glyph->advanceX;
  }
  return missingGlyphAdvanceFP(primaryData);
}

namespace {
// Collects unique visible cluster-base codepoints (the ones a renderer asks a
// font for) that `covers` rejects. Bounded: a paragraph with more distinct
// uncovered symbols than this falls back to on-demand loads for the rest.
constexpr uint32_t MAX_FALLBACK_REQUEST = 256;

template <typename Covers>
void collectUncovered(const char* text, Covers&& covers, std::unique_ptr<uint32_t[]>& out, uint32_t& count) {
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  while (*p && count < MAX_FALLBACK_REQUEST) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (utf8IsInvisible(cp)) continue;
    if (!utf8IsCombiningMark(cp)) utf8SkipEmojiClusterTail(&p, cp);
    if (covers(cp)) continue;
    if (!out) {
      out.reset(new (std::nothrow) uint32_t[MAX_FALLBACK_REQUEST]);
      if (!out) return;
    }
    bool seen = false;
    for (uint32_t i = 0; i < count && !seen; i++) seen = out[i] == cp;
    if (!seen) out[count++] = cp;
  }
}
}  // namespace

int GfxRenderer::prepareFallbackAdvances(const int fontId, const std::vector<std::string>* words, const char* text,
                                         const std::vector<EpdFontFamily::Style>* wordStyles) const {
  if (!fallbackAllowed(fontId)) return 0;
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const auto& font = fontIt->second;
  if (wordStyles && words && wordStyles->size() != words->size()) wordStyles = nullptr;

  std::unique_ptr<uint32_t[]> missing;  // allocated only when something is uncovered
  uint32_t count = 0;
  if (words) {
    for (size_t i = 0; i < words->size(); i++) {
      const auto style = wordStyles ? (*wordStyles)[i] : EpdFontFamily::REGULAR;
      collectUncovered((*words)[i].c_str(), [&](uint32_t cp) { return fontCovers(fontId, font, cp, style); }, missing,
                       count);
    }
  } else if (text) {
    collectUncovered(
        text, [&](uint32_t cp) { return fontCovers(fontId, font, cp, EpdFontFamily::REGULAR); }, missing, count);
  }
  if (count == 0) return 0;
  int missed = 0;
  auto* remaining = missing.get();
  if (worldFallbackProvider_) {
    auto* const other = std::partition(remaining, remaining + count, [&](uint32_t cp) {
      auto* chosen = fallbackForCodepoint(cp);
      return chosen && chosen == worldFallbackFont(false);
    });
    const auto worldCount = static_cast<uint32_t>(other - remaining);
    if (worldCount) {
      missed = worldFallbackFont(false)->buildAdvanceTable(remaining, worldCount, 0x03);
      if (missed < 0) return missed;
      count -= worldCount;
      remaining = other;
    }
  }
  if (count == 0) return missed;
  auto* fallback = fallbackFont(true);
  const int otherMissed = fallback ? fallback->buildAdvanceTable(remaining, count, 0x01) : static_cast<int>(count);
  return otherMissed < 0 ? otherMissed : missed + otherMissed;
}

void GfxRenderer::appendFallbackCodepoints(const int fontId, const char* text, std::string& out) const {
  if (!text || !fallbackAllowed(fontId)) return;
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return;
  const auto& font = fontIt->second;
  std::unique_ptr<uint32_t[]> missing;
  uint32_t count = 0;
  collectUncovered(
      text, [&](uint32_t cp) { return fontCovers(fontId, font, cp, EpdFontFamily::REGULAR); }, missing, count);
  for (uint32_t i = 0; i < count; i++) {
    std::string encoded;
    utf8AppendCodepoint(missing[i], encoded);
    if (out.find(encoded) == std::string::npos) out += encoded;
  }
}

int GfxRenderer::prewarmFallbackFont(const char* utf8Text) const {
  if (!utf8Text || !*utf8Text) return 0;
  std::string worldText;
  std::string symbolText;
  const auto* p = reinterpret_cast<const unsigned char*>(utf8Text);
  while (*p) {
    const auto cp = utf8NextCodepoint(&p);
    if (auto* chosen = fallbackForCodepoint(cp)) {
      utf8AppendCodepoint(cp, chosen == worldFallbackFont(false) ? worldText : symbolText);
    }
  }
  if (!worldText.empty())
    worldFallbackFont(false)->prewarm(worldText.c_str(), 0x03, /*metadataOnly=*/false, /*loadKernLig=*/false);
  return symbolText.empty() ? 0 : fallbackFont(false)->prewarm(symbolText.c_str(), 0x01, /*metadataOnly=*/false);
}

void GfxRenderer::clearFallbackCache() const {
  if (SdCardFont* fallback = fallbackFont(false)) fallback->clearCache();
  if (SdCardFont* hangul = worldFallbackFont(false)) hangul->clearCache();
}

int GfxRenderer::prewarmSdCardFont(int fontId, const char* utf8Text, uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // SdCardFont::prewarm() replaces the resident glyph set. While a page render still has
    // passes to draw (grayscale strips after the BW frame), replacing it with a short UI string
    // such as the status-bar chapter title forces every page glyph through the 8-slot overflow
    // ring: one SD open/seek/read and a bitmap allocation per glyph per pass. Keep the page set
    // and let the few UI glyphs load on demand instead.
    if (fontCacheManager_ && fontCacheManager_->isPageGlyphSetPinned()) {
      LOG_DBG("GFX", "prewarmSdCardFont: page glyph set pinned, loading UI glyphs on demand");
      return 0;
    }
    int missed = it->second->prewarm(utf8Text, styleMask, /*metadataOnly=*/false);
    if (missed > 0) {
      LOG_DBG("GFX", "prewarmSdCardFont: %d glyph(s) not found", missed);
    }
    return missed;
  }
  return 0;
}

void GfxRenderer::prepareUiText(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (!text || !text[0] ||
      (fontCacheManager_ && (fontCacheManager_->isScanning() || fontCacheManager_->isPageGlyphSetPinned())))
    return;
  const int resolved = resolveTextFontId(fontId, text, style);
  const auto it = sdCardFonts_.find(resolved);
  if (it == sdCardFonts_.end() || it->second->loadMode() == SdCardFont::LoadMode::BoundedUI) return;
  const auto face = fontMap.find(resolved);
  if (face == fontMap.end()) return;
  const auto* data = face->second.getData(style);
  // Do not replace an existing shaping/kerning view with an unkerned UI set.
  // Cold bold UI faces have no such tables; their ink metrics stay identical.
  if (!data || data->kernMatrix || data->kernRowOffsets || data->ligaturePairs || data->kernLookup ||
      data->ligatureLookup || data->kernHandler)
    return;
  const auto mask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  // Width uses ink extents, so metrics-only loading still faults bitmap glyphs
  // through the eight-entry overflow ring. Batch this bounded prefix instead.
  // No new kern/lig tables or accumulated screen-long union are needed for UI.
  it->second->prewarm(text, mask, false, false, false);
}

void GfxRenderer::ensureSdCardFontReady(const int fontId, const char* const* segments, const size_t* segmentLens,
                                        const size_t segmentCount, const bool includeSpace, const bool includeHyphen,
                                        const uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // Augment the persistent advance-only table for layout measurement.
    // The table survives across paragraphs/sections (capped per font), so
    // repeated indexing of the same SD font amortizes glyph-metric SD reads.
    std::string shaped;
    for (size_t seg = 0; seg < segmentCount; seg++) {
      const char* p = segments[seg];
      const char* const end = p + segmentLens[seg];
      while (p < end) {
        appendShapedRtlTokens(p, shaped);
        p += strlen(p) + 1;
      }
    }
    int missed = it->second->buildAdvanceTablePacked(segments, segmentLens, segmentCount, includeSpace, includeHyphen,
                                                     styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
  // TTF (vector) fonts: nothing to do — glyphs fault in on demand at getGlyph
  // and the page is batch-warmed by the render scan (see the other overload).
  if (fallbackAllowed(fontId)) {
    for (size_t seg = 0; seg < segmentCount; ++seg) {
      const char* end = segments[seg] + segmentLens[seg];
      for (const char* text = segments[seg]; text < end; text += strlen(text) + 1)
        prepareFallbackAdvances(fontId, nullptr, text, nullptr);
    }
  }
}

void GfxRenderer::begin() {
  frameBuffer = display.getFrameBuffer();
  if (!frameBuffer) {
    LOG_ERR("GFX", "!! No framebuffer");
    assert(false);
  }
  panelWidth = display.getDisplayWidth();
  panelHeight = display.getDisplayHeight();
  panelWidthBytes = display.getDisplayWidthBytes();
  frameBufferSize = display.getBufferSize();
  bwBufferChunks.assign((frameBufferSize + BW_BUFFER_CHUNK_SIZE - 1) / BW_BUFFER_CHUNK_SIZE, nullptr);

  // Evictable-cache sinks for the SDK memory manager: layout's OOM choke
  // points (WordStore/TextBlock) call ensureFree() to flush these and retry
  // before failing a section build. Both caches rebuild transparently from SD
  // or flash on the next glyph access. The SD-font persistent advance table is
  // deliberately NOT a sink: evicting it mid-paragraph would make later
  // measurements in the same layout pass return 0-width advances.
  auto& memoryManager = freeink::MemoryManager::instance();
  memoryManager.registerSink({"gfx.renderGlyphCache", 50, [this](size_t) -> size_t {
                                if (!fontCacheManager_ || fontCacheManager_->isScanning()) return 0;
                                const size_t before = freeink::MemoryManager::instance().freeBytes();
                                fontCacheManager_->clearCache();
                                const size_t after = freeink::MemoryManager::instance().freeBytes();
                                return after > before ? after - before : 0;
                              }});
  memoryManager.registerSink({"gfx.sdFontMini", 60, [this](size_t) -> size_t {
                                const size_t before = freeink::MemoryManager::instance().freeBytes();
                                for (auto& entry : sdCardFonts_) {
                                  if (entry.second) entry.second->clearCache();
                                }
                                const size_t after = freeink::MemoryManager::instance().freeBytes();
                                return after > before ? after - before : 0;
                              }});
#if CROSSPOINT_VECTOR_FONTS
  // TTF glyph arenas are safe to shed mid-layout, unlike the SD-font advance
  // table: metrics re-fault through FreeType with identical values, so layout
  // cannot silently corrupt — the cost is re-rasterizing on the next draw.
  memoryManager.registerSink({"gfx.ttfGlyphArenas", 70, [this](size_t) -> size_t {
                                const size_t before = freeink::MemoryManager::instance().freeBytes();
                                for (auto& entry : ttfFonts_) {
                                  if (entry.second) entry.second->releaseResidentCaches();
                                }
                                const size_t after = freeink::MemoryManager::instance().freeBytes();
                                return after > before ? after - before : 0;
                              }});
#endif
}

void GfxRenderer::releaseFrameBufferForBuild() {
  // Lend the framebuffer's bytes IN PLACE: the allocation is never freed, so
  // it cannot move and repeated loans cannot fragment the heap (the previous
  // free+realloc model measurably decayed the max contiguous block over a
  // session). The bytes are deposited in the build-scratch registry so
  // memory-hungry build phases (e.g. InflateStream's tinfl state + window)
  // can claim them instead of allocating.
  uint32_t size = 0;
  uint8_t* scratch = display.lendFrameBufferStorage(&size);
  frameBuffer = nullptr;
  if (scratch) {
    buildscratch::lend(scratch, size);
  }
}

bool GfxRenderer::releaseFrameBufferForSleep() {
  if (!frameBuffer || _stripActive ||
      std::any_of(bwBufferChunks.begin(), bwBufferChunks.end(), [](const uint8_t* chunk) { return chunk != nullptr; }))
    return false;
  if (!display.releaseFrameBufferForSleep()) return false;
  frameBuffer = nullptr;
  return true;
}

bool GfxRenderer::releaseFrameBufferForRemote() {
  if (!frameBuffer || _stripActive ||
      std::any_of(bwBufferChunks.begin(), bwBufferChunks.end(), [](const uint8_t* chunk) { return chunk != nullptr; }))
    return false;
  if (!display.releaseFrameBufferForRemote()) return false;
  frameBuffer = nullptr;
  return true;
}

bool GfxRenderer::restoreFrameBufferAfterRemote() {
  if (frameBuffer) return true;
  if (!display.restoreFrameBufferAfterRemote()) return false;
  frameBuffer = display.getFrameBuffer();
  return frameBuffer != nullptr;
}

bool GfxRenderer::restoreFrameBufferAfterBuild() {
  buildscratch::reclaim();
  display.returnFrameBufferStorage();  // cannot fail: the allocation was never freed
  frameBuffer = display.getFrameBuffer();
  return frameBuffer != nullptr;
}

GfxRenderer::FrameBufferLoan::FrameBufferLoan(GfxRenderer& renderer) : renderer_(renderer) {
  // Nesting guard: if the framebuffer is already lent out (an outer loan),
  // stay inert so this end() cannot return storage the outer loan still owns.
  if (!renderer_.hasFrameBuffer()) return;
  renderer_.releaseFrameBufferForBuild();
  active_ = true;
}

void GfxRenderer::FrameBufferLoan::end() {
  if (!active_) return;
  active_ = false;
  if (!renderer_.restoreFrameBufferAfterBuild()) {
    // Only reachable if the framebuffer never existed, which begin() already
    // asserts against; kept as a backstop since running blind helps nobody.
    LOG_ERR("GFX", "Framebuffer restore failed - restarting");
    ESP.restart();
  }
}

bool GfxRenderer::isFontCacheScanning() const { return fontCacheManager_ && fontCacheManager_->isScanning(); }

void GfxRenderer::insertFont(const int fontId, EpdFontFamily font) {
  auto result = fontMap.insert({fontId, font});
  if (!result.second) {
    LOG_ERR("GFX", "Font ID %d already registered, ignoring duplicate", fontId);
  }
}

// A bounded alias keeps normal UI text on the unscaled family. It shares the
// existing SdCardFont, glyph cache and bitmap bytes. Only the existing font
// registries gain one node each on a size change (under 256 B host/C3 metadata);
// every page at the same size reuses them. No raster buffer is allocated.
int GfxRenderer::readerFontAtScale(int fontId, uint16_t scale) {
  if (scale < 128 || scale > 768) {
    LOG_ERR("GFX", "Reader font scale out of range");
    return 0;
  }
  if (scale == 256) {
    clearSdCardFontScales();
    return fontId;
  }
  const int alias = static_cast<int>(static_cast<uint32_t>(fontId) ^ (0x40000000u | (uint32_t(scale) << 16)));
  if (scaledSdBaseFontId_ == fontId && scaledSdFontId_ == alias && sdFontScale_ == scale) return alias;
  clearSdCardFontScales();
  const auto found = fontMap.find(fontId);
  if (found == fontMap.end() || fontMap.count(alias) || alias == 0) {
    LOG_ERR("GFX", "Cannot register scaled reader font");
    return 0;
  }
  insertFont(alias, found->second);
  if (const auto source = sdCardFonts_.find(fontId); source != sdCardFonts_.end())
    registerSdCardFont(alias, source->second);
  scaledSdBaseFontId_ = fontId;
  registerSdCardFontScale(alias, scale);
  return alias;
}

int GfxRenderer::resolveTextFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (fallbackFontMap_.empty() || text == nullptr || *text == '\0') {
    return fontId;
  }
  const auto fbIt = fallbackFontMap_.find(fontId);
  if (fbIt == fallbackFontMap_.end()) {
    return fontId;  // no fallback registered for this font
  }
  const int fallbackFontId = fbIt->second;
  const auto fontIt = fontMap.find(fontId);
  const auto fallbackIt = fontMap.find(fallbackFontId);
  if (fontIt == fontMap.end() || fallbackIt == fontMap.end()) {
    return fontId;  // unknown primary or fallback not loaded — let the caller handle it
  }
  const EpdFontFamily& primary = fontIt->second;
  const EpdFontFamily& fallback = fallbackIt->second;
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    // Redirect whenever the primary font cannot draw a codepoint the fallback
    // can — otherwise the string renders with holes. Not just CJK: Greek,
    // Cyrillic, or any script the built-in UI fonts lack qualifies. ASCII is
    // skipped outright (every registered font covers it), keeping Latin
    // strings on the fast path, and a partial-coverage fallback is not worth
    // dragging the whole string into for glyphs it would also miss.
    if (cp >= 0x80 && !primary.hasCodepoint(cp, style) && fallback.hasCodepoint(cp, style)) {
      return fallbackFontId;
    }
  }
  return fontId;
}

void GfxRenderer::prewarmFallbackText(const int fontId, const TextGetter getter, const void* ctx,
                                      const uint32_t textCount, const EpdFontFamily::Style style) const {
  if (getter == nullptr || textCount == 0) {
    return;
  }
  // Resolve the fallback id from the first string that actually redirects; a
  // screen with no CJK strings resolves nothing and this is a no-op.
  int fallbackFontId = fontId;
  for (uint32_t i = 0; i < textCount && fallbackFontId == fontId; i++) {
    const char* text = getter(ctx, i);
    if (text == nullptr || *text == '\0') continue;
    fallbackFontId = resolveTextFontId(fontId, text, style);
  }
  if (fallbackFontId == fontId) {
    return;
  }
  const auto sdIt = sdCardFonts_.find(fallbackFontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  // Append one virtual index for U+2026: truncation measures every long row
  // as "label…", so an ellipsis missing from the batch forces a union rebuild
  // on the first repaint.
  struct WrapCtx {
    TextGetter getter;
    const void* ctx;
    uint32_t count;
  } wrap{getter, ctx, textCount};
  const auto withEllipsis = [](const void* wc, uint32_t i) -> const char* {
    const auto* w = static_cast<const WrapCtx*>(wc);
    return i < w->count ? w->getter(w->ctx, i) : "\xe2\x80\xa6";
  };
  // loadKernLig=false: see ensureSdGlyphsResident below.
  sdIt->second->prewarm(withEllipsis, &wrap, textCount + 1, styleMask, /*metadataOnly=*/false,
                        /*loadKernLig=*/false);
}

void GfxRenderer::prewarmFallbackText(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') {
    return;
  }
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
}

void GfxRenderer::ensureSdGlyphsResident(const int fontId, const char* text, const EpdFontFamily::Style style,
                                         const bool metadataOnly) const {
  const auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  // SUP/SUB bits don't select a distinct .cpfont style bitstream — mask to the
  // base style. resolveStyleMask() inside prewarm folds absent styles.
  // loadKernLig=false: redirected fallback strings (CJK titles, filenames)
  // have no useful kern pairs, and the ~3KB class-table load plus per-rebuild
  // mini-matrix build cost heap and SD time exactly where these strings live
  // (heap-tight UI screens). The reader's PrewarmScope path keeps kern; a
  // kern-wanting request that subset-hits a kern-free mini tops the matrix up
  // in prewarmStyle without re-reading glyphs.
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  sdIt->second->prewarm(text, styleMask, metadataOnly, /*loadKernLig=*/false);
}

// Translate logical (x,y) coordinates to physical panel coordinates based on current orientation
// This should always be inlined for better performance
static inline void rotateCoordinates(const GfxRenderer::Orientation orientation, const int x, const int y, int* phyX,
                                     int* phyY, const uint16_t panelWidth, const uint16_t panelHeight) {
  switch (orientation) {
    default:  // Match the portrait fallback in getScreenWidth() and getScreenHeight().
    case GfxRenderer::Portrait: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees clockwise
      *phyX = y;
      *phyY = panelHeight - 1 - x;
      break;
    }
    case GfxRenderer::LandscapeClockwise: {
      // Logical landscape (800x480) rotated 180 degrees (swap top/bottom and left/right)
      *phyX = panelWidth - 1 - x;
      *phyY = panelHeight - 1 - y;
      break;
    }
    case GfxRenderer::PortraitInverted: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees counter-clockwise
      *phyX = panelWidth - 1 - y;
      *phyY = x;
      break;
    }
    case GfxRenderer::LandscapeCounterClockwise: {
      // Logical landscape (800x480) aligned with panel orientation
      *phyX = x;
      *phyY = y;
      break;
    }
  }
}

// Output of screenRectToAlignedMemRect: a rectangle in panel-memory
// coordinates whose x and width are guaranteed to be multiples of 8 (the
// SDK's EInkDisplay::displayWindow alignment requirement). `valid == false`
// means the input was empty or fully outside the panel.
struct AlignedMemRect {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  bool valid = false;
};

// Translate a screen-coordinate rectangle (the coordinate system used by
// fillRect / drawText / the rest of the renderer's public API) into a
// panel-memory rectangle suitable for direct framebuffer indexing. Rotates
// the rectangle's two opposite corners with rotateCoordinates(), takes the
// bounding box (which naturally swaps width/height in Portrait /
// PortraitInverted), then snaps the x extent outward to multiples of 8 and
// clamps to panel bounds. Precondition: panel dims are multiples of 8 (true
// for the 800x480 panel), so clamping cannot re-break alignment.
static AlignedMemRect screenRectToAlignedMemRect(GfxRenderer::Orientation orientation, int sx, int sy, int sw, int sh,
                                                 uint16_t panelWidth, uint16_t panelHeight) {
  AlignedMemRect out;
  if (sw <= 0 || sh <= 0) return out;

  int x0, y0, x1, y1;
  rotateCoordinates(orientation, sx, sy, &x0, &y0, panelWidth, panelHeight);
  rotateCoordinates(orientation, sx + sw - 1, sy + sh - 1, &x1, &y1, panelWidth, panelHeight);

  const int memXLo = std::min(x0, x1);
  const int memYLo = std::min(y0, y1);
  const int memXHi = std::max(x0, x1) + 1;  // exclusive upper bound
  const int memYHi = std::max(y0, y1) + 1;

  // Snap x outward to multiples of 8.
  int alignedXLo = memXLo & ~0x7;        // round down
  int alignedXHi = (memXHi + 7) & ~0x7;  // round up

  if (alignedXLo < 0) alignedXLo = 0;
  if (alignedXHi > panelWidth) alignedXHi = panelWidth;
  int clampedYLo = memYLo;
  int clampedYHi = memYHi;
  if (clampedYLo < 0) clampedYLo = 0;
  if (clampedYHi > panelHeight) clampedYHi = panelHeight;

  if (alignedXHi <= alignedXLo || clampedYHi <= clampedYLo) return out;

  out.x = static_cast<uint16_t>(alignedXLo);
  out.y = static_cast<uint16_t>(clampedYLo);
  out.w = static_cast<uint16_t>(alignedXHi - alignedXLo);
  out.h = static_cast<uint16_t>(clampedYHi - clampedYLo);
  out.valid = true;
  return out;
}

enum class TextRotation { None, Rotated90CW };

// Draws a solid symbol as a filled box in the BW pass only, like the missing-glyph mark:
// it has no antialiased edge for the gray planes.
static void renderSolidBox(const GfxRenderer& renderer, const GfxRenderer::RenderMode renderMode, const int x,
                           const int y, const int width, const int height, const bool pixelState) {
  if (renderMode != GfxRenderer::BW && !renderer.grayPlanesAreAbsolute()) return;
  renderer.noteInk(x, y, x + width - 1, y + height - 1);
  renderer.fillRect(x, y, width, height, pixelState);
}

// Shared glyph rendering logic for normal and rotated text.
// Coordinate mapping and cursor advance direction are selected at compile time via the template parameter.
// Render a glyph at 50% scale. Used for SUP/SUB style bits.
//
// Each destination pixel represents a 2x2 source block. Drawing when that block
// contains ink preserves thin strokes that nearest-neighbor sampling can skip.
//
// The advance width is also halved in drawText() so layout reserves exactly the right
// horizontal space for the scaled glyph.
static void renderCharScaled(const GfxRenderer& renderer, const GfxRenderer::RenderMode renderMode,
                             const GfxRenderer::GlyphRef& ref, int cursorX, int cursorY, const bool pixelState) {
  const EpdGlyph* glyph = ref.glyph;
  if (!glyph) return;
  if (ref.solid) {
    renderSolidBox(renderer, renderMode, cursorX + glyph->left / 2, cursorY - glyph->top / 2, (glyph->width + 1) / 2,
                   (glyph->height + 1) / 2, pixelState);
    return;
  }

  const EpdFontData* fontData = ref.data;
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, ref.glyphIndex);
  if (!bitmap) return;

  const int srcW = glyph->width;
  const int srcH = glyph->height;
  const int dstW = (srcW + 1) / 2;  // ceil so odd-width glyphs aren't clipped
  const int dstH = (srcH + 1) / 2;
  // Scale the glyph bearing by the same factor so the scaled glyph sits at the correct
  // pixel offset from the (already-shifted) cursor position.
  const int baseX = cursorX + glyph->left / 2;
  const int baseY = cursorY - glyph->top / 2;
  renderer.noteInk(baseX, baseY, baseX + dstW - 1, baseY + dstH - 1);

  if (fontData->is2Bit) {
    // 2-bit packed format: 4 pixels per byte, MSB first, 2 bits per pixel.
    // raw value: 0=white, 1=light-gray, 2=dark-gray, 3=black.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        uint8_t coverage = 0;
        uint8_t maxRaw = 0;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 2];
            const uint8_t raw = (byte >> ((3 - (pos & 3)) * 2)) & 0x3;
            coverage += raw;
            if (raw > maxRaw) maxRaw = raw;
          }
        }
        if (maxRaw >= 2 || coverage >= 2) {
          renderer.drawPixel(baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  } else {
    // 1-bit packed format: 8 pixels per byte, MSB first.
    for (int dstY = 0; dstY < dstH; dstY++) {
      const int srcY = dstY * 2;
      for (int dstX = 0; dstX < dstW; dstX++) {
        const int srcX = dstX * 2;
        bool hasInk = false;
        for (int sampleY = 0; sampleY < 2 && srcY + sampleY < srcH; sampleY++) {
          for (int sampleX = 0; sampleX < 2 && srcX + sampleX < srcW; sampleX++) {
            const int pos = (srcY + sampleY) * srcW + srcX + sampleX;
            const uint8_t byte = bitmap[pos >> 3];
            const uint8_t bit = 7 - (pos & 7);
            if ((byte >> bit) & 1) {
              hasInk = true;
            }
          }
        }
        if (hasInk) {
          renderer.drawPixel(baseX + dstX, baseY + dstY, pixelState);
        }
      }
    }
  }
}

template <TextRotation rotation = TextRotation::None>
static void renderCharImpl(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                           const GfxRenderer::GlyphRef& ref, int cursorX, int cursorY, const bool pixelState,
                           uint16_t scale = 256) {
  const EpdGlyph* glyph = ref.glyph;
  if (!glyph) return;
  if (renderer.grayPlanesAreAbsolute() && !renderer.absoluteTextAntialiasing()) renderMode = GfxRenderer::BW;

  const EpdFontData* fontData = ref.data;
  const bool is2Bit = fontData->is2Bit;
  const uint8_t width = glyph->width;
  const uint8_t height = glyph->height;
  const int left = fontScale::metric(glyph->left, scale);
  const int top = fontScale::metric(glyph->top, scale);
  const int scaledWidth = fontScale::extent(width, scale);
  const int scaledHeight = fontScale::extent(height, scale);

  // Tiled-grayscale band culling: if this glyph's physical y-extent is entirely
  // outside the active strip, skip it before the expensive bitmap decode. This
  // is what makes per-band re-rendering cheap. No-op outside strip mode.
  if constexpr (rotation == TextRotation::Rotated90CW) {
    const int ob = cursorX + fontScale::metric(fontData->ascender, scale) - top;
    const int ib = cursorY - left;
    if (!renderer.glyphIntersectsStrip(ob, ib - (scaledWidth - 1), ob + scaledHeight - 1, ib)) {
      return;
    }
  } else {
    const int gx0 = cursorX + left;
    const int gy0 = cursorY - top;
    if (!renderer.glyphIntersectsStrip(gx0, gy0, gx0 + scaledWidth - 1, gy0 + scaledHeight - 1)) {
      return;
    }
  }

  if (ref.solid) {
    if constexpr (rotation == TextRotation::Rotated90CW) {
      renderSolidBox(renderer, renderMode, cursorX + fontScale::metric(fontData->ascender, scale) - top,
                     cursorY - left - (scaledWidth - 1), scaledHeight, scaledWidth, pixelState);
    } else {
      renderSolidBox(renderer, renderMode, cursorX + left, cursorY - top, scaledWidth, scaledHeight, pixelState);
    }
    return;
  }

  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, ref.glyphIndex);
  if (bitmap == nullptr) {
    if (width && height) renderer.noteGlyphRasterFailure();
    return;
  }

  // Logical placement of glyph pixel (0, 0) and the logical step for one move
  // along each glyph axis. Rotated text runs glyph x up the screen and glyph
  // y to the right.
  glyphBitmap::Frame frame;
  if constexpr (rotation == TextRotation::Rotated90CW) {
    frame = {cursorX + fontScale::metric(fontData->ascender, scale) - top, cursorY - left, 0, -1, 1, 0};
  } else {
    frame = {cursorX + left, cursorY - top, 1, 0, 0, 1};
  }
  renderer.drawGlyphBitmap(bitmap, width, height, frame, is2Bit, renderMode, pixelState, scale);
}

// Draw an unscaled glyph placed by a logical frame. Equivalent to calling
// drawPixel() for each ink pixel, but the clip test, orientation rotation,
// strip-band check and address math are resolved once per glyph rather than
// once per pixel.
void GfxRenderer::drawGlyphBitmap(const uint8_t* bitmap, const int width, const int height,
                                  const glyphBitmap::Frame& frame, const bool twoBit, const RenderMode mode,
                                  const bool state, uint16_t scale) const {
  // Apply the logical clip rectangle before rotating, in glyph-local pixels.
  glyphBitmap::Clip clip{0, 0, fontScale::extent(width, scale), fontScale::extent(height, scale)};
  glyphBitmap::clipToRect(frame, clipLeft_, clipTop_, clipRight_, clipBottom_, clip);

  // Writes go to the framebuffer, or to the strip scratch in tiled grayscale
  // mode; getWriteOriginY()/getWriteRows() bound the rows that exist there.
  glyphBitmap::Target target{getWriteTarget(), panelWidth, panelWidthBytes, getWriteOriginY(), getWriteRows(), {}};
  // Rotate the glyph origin once, then derive the two physical axes by
  // rotating its neighbours along each logical axis. Together these encode
  // the text rotation and the panel orientation as one orthogonal transform.
  glyphBitmap::Frame& physical = target.frame;
  rotateCoordinates(orientation, frame.x, frame.y, &physical.x, &physical.y, panelWidth, panelHeight);
  int nextX, nextY;
  rotateCoordinates(orientation, frame.x + frame.dxX, frame.y + frame.dxY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dxX = nextX - physical.x;
  physical.dxY = nextY - physical.y;
  rotateCoordinates(orientation, frame.x + frame.dyX, frame.y + frame.dyY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dyX = nextX - physical.x;
  physical.dyY = nextY - physical.y;

  const glyphBitmap::Plane plane = mode == BW              ? glyphBitmap::Plane::BW
                                   : mode == GRAYSCALE_MSB ? glyphBitmap::Plane::GrayMSB
                                                           : glyphBitmap::Plane::GrayLSB;
  if (!target.buffer) return;
  const auto encoded = absoluteGrayPlanes && absoluteTextAA && mode != BW
                           ? (mode == GRAYSCALE_MSB ? glyphBitmap::Plane::AbsoluteMSB : glyphBitmap::Plane::AbsoluteLSB)
                           : plane;
  glyphBitmap::drawScaled(bitmap, width, height, twoBit, encoded, state, target, clip, scale);
}

// Mark for a grapheme cluster that neither the font nor the fallback font
// covers: a small dotted outline, lighter than the font's U+FFFD glyph, drawn
// in the BW pass only. Geometry derives from the primary font's metrics so
// measurement (missingGlyphAdvanceFP) and drawing agree.
template <TextRotation rotation = TextRotation::None>
static void renderMissingMark(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                              const EpdFontData* fontData, int cursorX, int cursorY, const bool pixelState,
                              const bool halfScale, uint16_t scale = 256) {
  if ((renderMode != GfxRenderer::BW && !renderer.grayPlanesAreAbsolute()) || !fontData) return;
  int advance = fp4::toPixel(fontScale::metric(GfxRenderer::missingGlyphAdvanceFP(fontData), scale));
  if (halfScale) advance = (advance + 1) / 2;
  const int pad = std::max(1, advance / 5);
  const int width = std::max(2, advance - 2 * pad);
  const int height = std::max(3, std::min(advance, fontScale::metric(fontData->ascender, scale) * 2 / 3));
  const int left = pad;
  const int top = height;  // the box sits on the baseline
  if constexpr (rotation == TextRotation::Rotated90CW) {
    renderer.noteInk(cursorX + fontScale::metric(fontData->ascender, scale) - top, cursorY - left - (width - 1),
                     cursorX + fontScale::metric(fontData->ascender, scale) - top + height - 1, cursorY - left);
  } else {
    renderer.noteInk(cursorX + left, cursorY - top, cursorX + left + width - 1, cursorY - top + height - 1);
  }
  for (int gy = 0; gy < height; gy++) {
    for (int gx = 0; gx < width; gx++) {
      const bool edge = gy == 0 || gy == height - 1 || gx == 0 || gx == width - 1;
      if (!edge || ((gx + gy) & 1) != 0) continue;
      int screenX, screenY;
      if constexpr (rotation == TextRotation::Rotated90CW) {
        screenX = cursorX + fontScale::metric(fontData->ascender, scale) - top + gy;
        screenY = cursorY - left - gx;
      } else {
        screenX = cursorX + left + gx;
        screenY = cursorY - top + gy;
      }
      renderer.drawPixel(screenX, screenY, pixelState);
    }
  }
}

// IMPORTANT: This function is in critical rendering path and is called for every pixel. Please keep it as simple and
// efficient as possible.
void GfxRenderer::drawPixel(const int x, const int y, const bool state) const {
  if (x < clipLeft_ || y < clipTop_ || x >= clipRight_ || y >= clipBottom_) return;
  int phyX = 0;
  int phyY = 0;

  // Note: this call should be inlined for better performance
  rotateCoordinates(orientation, x, y, &phyX, &phyY, panelWidth, panelHeight);

  // Bounds checking against runtime panel dimensions
  if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) {
    LOG_ERR("GFX", "!! Outside range (%d, %d) -> (%d, %d)", x, y, phyX, phyY);
    return;
  }

  // Tiled grayscale: redirect writes to the strip scratch and clip to the
  // current band. Single predictable branch on the hot per-pixel path.
  uint8_t* target = frameBuffer;
  uint32_t rowY = static_cast<uint32_t>(phyY);
  if (_stripActive) {
    if (phyY < _stripY0 || phyY >= _stripY0 + _stripRows) {
      return;  // pixel outside the band currently being rendered
    }
    target = _stripBuf;
    rowY = static_cast<uint32_t>(phyY - _stripY0);
  }

  if (!target) return;

  // Calculate byte position and bit position
  const uint32_t byteIndex = rowY * panelWidthBytes + (phyX / 8);
  const uint8_t bitPosition = 7 - (phyX % 8);  // MSB first

  if (state) {
    target[byteIndex] &= ~(1 << bitPosition);  // Clear bit
  } else {
    target[byteIndex] |= 1 << bitPosition;  // Set bit
  }
}

void GfxRenderer::blitGlyph(const uint8_t* bitmap, const bool is2Bit, const int width, const int height, const int x0,
                            const int y0, const RenderMode mode, const bool pixelState) const {
  // Physical position of the glyph's top-left pixel, and the physical steps for one
  // pixel right (+x) and one pixel down (+y) in logical space (see rotateCoordinates).
  int rowX = 0, rowY = 0;
  rotateCoordinates(orientation, x0, y0, &rowX, &rowY, panelWidth, panelHeight);
  int stepXx = 1, stepXy = 0, stepYx = 0, stepYy = 1;  // LandscapeCounterClockwise
  switch (orientation) {
    case Portrait:
      stepXx = 0, stepXy = -1, stepYx = 1, stepYy = 0;
      break;
    case LandscapeClockwise:
      stepXx = -1, stepXy = 0, stepYx = 0, stepYy = -1;
      break;
    case PortraitInverted:
      stepXx = 0, stepXy = 1, stepYx = -1, stepYy = 0;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // drawPixel()'s target and clip: the strip scratch band while one is active.
  uint8_t* const target = _stripActive ? _stripBuf : frameBuffer;
  const int firstRow = _stripActive ? _stripY0 : 0;
  const int endRow = _stripActive ? _stripY0 + _stripRows : static_cast<int>(panelHeight);
  const int panelW = panelWidth;
  const int panelH = panelHeight;
  bool outside = false;
  const auto plot = [&](const int px, const int py, const bool black) {
    if (px < 0 || px >= panelW || py < 0 || py >= panelH) {
      outside = true;
      return;
    }
    if (py < firstRow || py >= endRow) return;
    uint8_t& cell = target[static_cast<uint32_t>(py - firstRow) * panelWidthBytes + (px >> 3)];
    const uint8_t mask = static_cast<uint8_t>(1U << (7 - (px & 7)));
    if (black) {
      cell &= static_cast<uint8_t>(~mask);
    } else {
      cell |= mask;
    }
  };

  int pixelPosition = 0;
  for (int gy = 0; gy < height; ++gy, rowX += stepYx, rowY += stepYy) {
    int px = rowX, py = rowY;
    for (int gx = 0; gx < width; ++gx, ++pixelPosition, px += stepXx, py += stepXy) {
      if (!is2Bit) {
        if ((bitmap[pixelPosition >> 3] >> (7 - (pixelPosition & 7))) & 1) plot(px, py, pixelState);
        continue;
      }
      // Font value 0 white .. 3 black, flipped to 0 black, 1 dark gray, 2 light gray, 3 white
      // (renderCharImpl). BW paints every non-white pixel; the gray planes flag theirs with 1.
      const uint8_t bmpVal = 3 - ((bitmap[pixelPosition >> 2] >> ((3 - (pixelPosition & 3)) * 2)) & 0x3);
      if (mode == BW) {
        if (bmpVal < 3) plot(px, py, pixelState);
      } else if (mode == GRAYSCALE_MSB) {
        if (bmpVal == 1 || bmpVal == 2) plot(px, py, false);
      } else if (bmpVal == 1) {
        plot(px, py, false);
      }
    }
  }
  if (outside) LOG_ERR("GFX", "!! Glyph at (%d, %d) partly outside the panel", x0, y0);
}

int GfxRenderer::getTextWidth(const int fontId, const char* text, const EpdFontFamily::Style style,
                              const BidiUtils::BidiBaseDir baseDir) const {
  return measureTextInk(fontId, text, style, baseDir, 0, nullptr);
}

int GfxRenderer::getSimpleTextFitBytes(const int fontId, const char* text, const int maxWidth,
                                       const EpdFontFamily::Style style) const {
  if (!text || !*text) return 0;
  // A later codepoint may redirect the whole prefix to another font.
  if (fallbackFontMap_.find(fontId) != fallbackFontMap_.end()) return -1;
  const auto it = fontMap.find(fontId);
  if (it == fontMap.end()) return -1;
  const auto* data = it->second.getData(style);
  if (!data || data->ligaturePairs || data->ligatureLookup) return -1;
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    // No reordering, combining marks or emoji clusters. Extend only with
    // equivalence coverage; unsupported scripts retain the shaping path.
    if (!((cp >= 0x20 && cp <= 0x7e) || (cp >= 0x4e00 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7a3))) return -1;
  }
  size_t fitted = 0;
  measureTextInk(fontId, text, style, BidiUtils::BidiBaseDir::AUTO, maxWidth, &fitted);
  return static_cast<int>(fitted);
}

int GfxRenderer::measureTextInk(const int fontId, const char* text, const EpdFontFamily::Style style,
                                const BidiUtils::BidiBaseDir baseDir, const int maxWidth, size_t* fittedBytes) const {
  if (text == nullptr || *text == '\0') {
    return 0;
  }

  // Measure with the same font drawText would render with (see resolveTextFontId)
  // so wrapping, truncation and centering of CJK strings stay consistent.
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const uint16_t scale = getSdCardFontScale(resolvedFontId);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  // Ink extent of exactly what drawText() draws (same kerning, invisible
  // codepoints, emoji clusters, fallback glyphs and missing-glyph marks).
  const auto& font = fontIt->second;
  const bool allowFallback = fallbackAllowed(fontId);
  const EpdFontData* primaryData = font.getData(style);
  int minX = 0, maxX = 0;
  int lastBaseX = 0;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int32_t prevAdvanceFP = 0;
  bool hasPrev = false;
  uint32_t prevKernCp = 0;
  const char* cursor = renderedText;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    if (utf8IsInvisible(cp)) continue;
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      EpdGlyph scratch;
      const GlyphRef mark = resolveGlyph(font, cp, style, allowFallback, scratch);
      if (!mark.glyph) continue;
      const int markX = combiningMark::anchorOver(combiningMark::anchorFor(cp), lastBaseX, lastBaseLeft, lastBaseWidth,
                                                  fontScale::metric(mark.glyph->left, scale),
                                                  fontScale::extent(mark.glyph->width, scale));
      minX = std::min(minX, markX + fontScale::metric(mark.glyph->left, scale));
      maxX = std::max(maxX,
                      markX + fontScale::metric(mark.glyph->left, scale) + fontScale::extent(mark.glyph->width, scale));
      continue;
    }
    const uint32_t clusterBase = cp;
    cp = font.applyLigatures(cp, cursor, style);
    EpdGlyph scratch;
    const GlyphRef ref = resolveGlyph(font, cp, style, allowFallback, scratch);
    if (hasPrev) {
      const int32_t kernFP = (prevKernCp != 0 && ref.primary) ? font.getKerning(prevKernCp, cp, style) : 0;
      lastBaseX += fp4::toPixel(fontScale::metric(prevAdvanceFP + kernFP, scale));
    }
    if (ref.glyph) {
      lastBaseLeft = fontScale::metric(ref.glyph->left, scale);
      lastBaseWidth = fontScale::extent(ref.glyph->width, scale);
      prevAdvanceFP = ref.glyph->advanceX;
    } else {
      prevAdvanceFP = missingGlyphAdvanceFP(primaryData);
      const int advance = fp4::toPixel(fontScale::metric(prevAdvanceFP, scale));
      lastBaseLeft = std::max(1, advance / 5);
      lastBaseWidth = std::max(2, advance - 2 * lastBaseLeft);
    }
    minX = std::min(minX, lastBaseX + lastBaseLeft);
    maxX = std::max(maxX, lastBaseX + lastBaseLeft + lastBaseWidth);
    hasPrev = true;
    prevKernCp = ref.primary ? cp : 0;
    utf8SkipEmojiClusterTail(reinterpret_cast<const unsigned char**>(&cursor), clusterBase);
    if (fittedBytes) {
      if (maxX - minX > maxWidth) break;
      *fittedBytes = static_cast<size_t>(cursor - renderedText);
    }
  }
  return maxX - minX;
}

void GfxRenderer::drawCenteredText(const int fontId, const int y, const char* text, const bool black,
                                   const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir) const {
  const int x = (getScreenWidth() - getTextWidth(fontId, text, style, baseDir)) / 2;
  drawText(fontId, x, y, text, black, style, baseDir);
}

void GfxRenderer::drawText(const int fontId, const int x, const int y, const char* text, const bool black,
                           const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir,
                           const int8_t tracking) const {
  // cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font when the requested font
  // lacks the glyphs (e.g. Chinese book titles drawn with a Latin UI font).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const uint16_t scale = getSdCardFontScale(resolvedFontId);

  std::string visual;
  const auto face = fontMap.find(resolvedFontId);
  if (face == fontMap.end()) return;
  std::string tokens;
  const char* renderedText = shapeVisual(face->second.getData(style), resolveVisualText(text, visual, baseDir), tokens);

  // Baseline from the resolved font; when the string was redirected to the
  // fallback, the caller positioned this line with the REQUESTED font's
  // metrics (row bands, icon centering), so center the fallback's line box
  // inside the requested font's line box instead of letting a taller/shorter
  // fallback hang below or float above the row's visual center.
  int yPos = y + getFontAscenderSize(resolvedFontId);
  if (resolvedFontId != fontId) {
    yPos += (getLineHeight(fontId) - getLineHeight(resolvedFontId)) / 2;
  }
  int lastBaseX = x;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(renderedText, resolvedFontId, style);
    return;
  }

  // Redirected to the SD fallback: batch-load the string's glyphs so the draw
  // loop below doesn't fault them in one SD read at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, renderedText, style, false);
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }
  const auto& font = fontIt->second;

  const char* textCursor = renderedText;
  const bool allowFallback = fallbackAllowed(fontId);
  const EpdFontData* primaryData = font.getData(style);
  const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
  uint32_t cp;
  bool hasPrev = false;
  uint32_t prevKernCp = 0;  // previous base codepoint when it came from this font (kerning), else 0
  shaping::PendingGlyph position;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&textCursor)))) {
    if (renderedText == tokens.c_str() && position.consume(cp)) continue;
    if (utf8IsInvisible(cp)) {
      continue;
    }

    if (utf8IsThaiMark(cp)) {
      // Noto Thai marks are positioned relative to the pen after the base.
      EpdGlyph scratch;
      const GlyphRef mark = resolveGlyph(font, cp, style, allowFallback, scratch);
      if (!mark.glyph || !hasPrev) continue;
      const bool below = cp >= 0xe38 && cp <= 0xe3a;
      const int pen = lastBaseX + fp4::toPixel(fontScale::metric(prevAdvanceFP, scale));
      const int top = fontScale::metric(mark.glyph->top, scale);
      const int height = fontScale::extent(mark.glyph->height, scale);
      const int lift = below ? 0 : std::max(0, lastBaseTop + height + 1 - top);
      renderCharImpl<TextRotation::None>(*this, renderMode, mark, pen, yPos - lift, black, scale);
      if (!below) lastBaseTop = top + lift;
      continue;
    }
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      EpdGlyph scratch;
      const GlyphRef mark = resolveGlyph(font, cp, style, allowFallback, scratch);
      if (!mark.glyph) continue;  // an uncovered mark adds nothing to its cluster
      const EpdGlyph* combiningGlyph = mark.glyph;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy = combiningMark::raiseAboveBase(anchor, fontScale::metric(combiningGlyph->top, scale),
                                                        fontScale::extent(combiningGlyph->height, scale), lastBaseTop);
      const int combiningX = combiningMark::anchorOver(combiningMark::anchorFor(cp), lastBaseX, lastBaseLeft,
                                                       lastBaseWidth, fontScale::metric(combiningGlyph->left, scale),
                                                       fontScale::extent(combiningGlyph->width, scale));
      renderCharImpl<TextRotation::None>(*this, renderMode, mark, combiningX, yPos - raiseBy, black, scale);
      continue;
    }

    const uint32_t clusterBase = cp;
    cp = font.applyLigatures(cp, textCursor, style);
    EpdGlyph scratch;
    const GlyphRef ref = resolveGlyph(font, cp, style, allowFallback, scratch);

    // Differential rounding: snap (previous advance + current kern) as one unit so
    // identical character pairs always produce the same pixel step regardless of
    // where they fall on the line. Kerning applies only between this font's glyphs.
    if (hasPrev) {
      const int32_t kernFP = (prevKernCp != 0 && ref.primary) ? font.getKerning(prevKernCp, cp, style) : 0;
      lastBaseX += fp4::toPixel(fontScale::metric(prevAdvanceFP + kernFP, scale)) +
                   trackingBetween(prevKernCp, cp, tracking);  // snap 12.4 fixed-point to nearest pixel
    }

    const EpdGlyph* glyph = ref.glyph;
    lastBaseLeft = glyph ? fontScale::metric(glyph->left, scale) : 0;
    lastBaseWidth = glyph ? fontScale::extent(glyph->width, scale) : 0;
    lastBaseTop = glyph ? fontScale::metric(glyph->top, scale) : 0;
    prevAdvanceFP = position.advanceOr(glyph ? glyph->advanceX : missingGlyphAdvanceFP(primaryData));

    if (isSupSub) {
      // Halve the advance so the cursor advances by the same amount the scaled glyph
      // actually occupies, keeping spacing correct without needing a separate smaller font.
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }

    const int inkX = lastBaseX + fontScale::metric(position.dx, scale);
    const int inkY = yPos + fontScale::metric(position.dy, scale);
    position.reset();
    if (!glyph) {
      renderMissingMark<TextRotation::None>(*this, renderMode, primaryData, lastBaseX, yPos, black, isSupSub, scale);
    } else if (isSupSub) {
      // yPos already carries the vertical offset applied by TextBlock::render().
      if (scale == 256)
        renderCharScaled(*this, renderMode, ref, lastBaseX, yPos, black);
      else
        renderCharImpl<TextRotation::None>(*this, renderMode, ref, lastBaseX, yPos, black, scale / 2);
    } else {
      renderCharImpl<TextRotation::None>(*this, renderMode, ref, inkX, inkY, black, scale);
    }
    hasPrev = true;
    prevKernCp = ref.primary && !shaping::isGlyphToken(cp) ? cp : 0;
    // One glyph per emoji cluster: modifiers, joiners and joined pictographs are consumed here.
    utf8SkipEmojiClusterTail(reinterpret_cast<const unsigned char**>(&textCursor), clusterBase);
  }
}

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, const BidiUtils::BidiBaseDir baseDir) {
  if (!text || *text == '\0') return text;

  if (baseDir != BidiUtils::BidiBaseDir::RTL) {
    // Byte-level scan: skip BiDi when no RTL script lead bytes are present.
    // Hebrew UTF-8 lead bytes: 0xD6-0xD7; Arabic/Syriac: 0xD8-0xDB.
    // This covers all RTL content without false negatives and avoids triggering
    // the full UAX#9 algorithm for Latin-extended, em-dashes, accented text, etc.
    bool hasRtlBytes = false;
    for (const unsigned char* q = reinterpret_cast<const unsigned char*>(text); *q; ++q) {
      if (*q >= 0xD6 && *q <= 0xDB) {
        hasRtlBytes = true;
        break;
      }
    }
    if (!hasRtlBytes) return text;
  }

  if (BidiUtils::applyBidiVisual(text, visualBuffer, static_cast<int>(baseDir)) && !visualBuffer.empty()) {
    return visualBuffer.c_str();
  }
  return text;
}
}  // namespace

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const bool state) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  noteInk(std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2));
  if (x1 == x2) {
    if (y2 < y1) {
      std::swap(y1, y2);
    }
    for (int y = y1; y <= y2; y++) {
      drawPixel(x1, y, state);
    }
  } else if (y1 == y2) {
    if (x2 < x1) {
      std::swap(x1, x2);
    }
    for (int x = x1; x <= x2; x++) {
      drawPixel(x, y1, state);
    }
  } else {
    // Bresenham's line algorithm — integer arithmetic only
    int dx = x2 - x1;
    int dy = y2 - y1;
    int sx = (dx > 0) ? 1 : -1;
    int sy = (dy > 0) ? 1 : -1;
    dx = sx * dx;  // abs
    dy = sy * dy;  // abs

    int err = dx - dy;
    while (true) {
      drawPixel(x1, y1, state);
      if (x1 == x2 && y1 == y2) break;
      int e2 = 2 * err;
      if (e2 > -dy) {
        err -= dy;
        x1 += sx;
      }
      if (e2 < dx) {
        err += dx;
        y1 += sy;
      }
    }
  }
}

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const int lineWidth, const bool state) const {
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x1, y1 + i, x2, y2 + i, state);
  }
}

void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const bool state) const {
  drawLine(x, y, x + width - 1, y, state);
  drawLine(x + width - 1, y, x + width - 1, y + height - 1, state);
  drawLine(x + width - 1, y + height - 1, x, y + height - 1, state);
  drawLine(x, y, x, y + height - 1, state);
}

// Border is inside the rectangle
void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const int lineWidth,
                           const bool state) const {
  // Keep the border inside [x, x+width) like the thin overload: the previous
  // right/bottom edges at x+width / y+height sat one pixel outside the rect,
  // so stroked boxes looked shifted against fills computed from the rect.
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x + i, y + i, x + width - 1 - i, y + i, state);
    drawLine(x + width - 1 - i, y + i, x + width - 1 - i, y + height - 1 - i, state);
    drawLine(x + width - 1 - i, y + height - 1 - i, x + i, y + height - 1 - i, state);
    drawLine(x + i, y + height - 1 - i, x + i, y + i, state);
  }
}

void GfxRenderer::drawArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir,
                          const int lineWidth, const bool state) const {
  const int stroke = std::min(lineWidth, maxRadius);
  const int innerRadius = std::max(maxRadius - stroke, 0);
  const int outerRadius = maxRadius;

  if (outerRadius <= 0) {
    return;
  }

  const int outerRadiusSq = outerRadius * outerRadius;
  const int innerRadiusSq = innerRadius * innerRadius;

  int xOuter = outerRadius;
  int xInner = innerRadius;

  for (int dy = 0; dy <= outerRadius; ++dy) {
    while (xOuter > 0 && (xOuter * xOuter + dy * dy) > outerRadiusSq) {
      --xOuter;
    }
    // Keep the smallest x that still lies outside/at the inner radius,
    // i.e. (x^2 + y^2) >= innerRadiusSq.
    while (xInner > 0 && ((xInner - 1) * (xInner - 1) + dy * dy) >= innerRadiusSq) {
      --xInner;
    }

    if (xOuter < xInner) {
      continue;
    }

    const int x0 = cx + xDir * xInner;
    const int x1 = cx + xDir * xOuter;
    const int left = std::min(x0, x1);
    const int width = std::abs(x1 - x0) + 1;
    const int py = cy + yDir * dy;

    if (width > 0) {
      fillRect(left, py, width, 1, state);
    }
  }
};

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool state) const {
  drawRoundedRect(x, y, width, height, lineWidth, cornerRadius, true, true, true, true, state);
}

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool roundTopLeft, bool roundTopRight, bool roundBottomLeft,
                                  bool roundBottomRight, bool state) const {
  if (lineWidth <= 0 || width <= 0 || height <= 0) {
    return;
  }

  const int maxRadius = std::min({cornerRadius, width / 2, height / 2});
  if (maxRadius <= 0) {
    drawRect(x, y, width, height, lineWidth, state);
    return;
  }

  const int stroke = std::min(lineWidth, maxRadius);
  const int right = x + width - 1;
  const int bottom = y + height - 1;

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    if (roundTopLeft || roundTopRight) {
      fillRect(x + maxRadius, y, horizontalWidth, stroke, state);
    }
    if (roundBottomLeft || roundBottomRight) {
      fillRect(x + maxRadius, bottom - stroke + 1, horizontalWidth, stroke, state);
    }
  }

  const int verticalHeight = height - 2 * maxRadius;
  if (verticalHeight > 0) {
    if (roundTopLeft || roundBottomLeft) {
      fillRect(x, y + maxRadius, stroke, verticalHeight, state);
    }
    if (roundTopRight || roundBottomRight) {
      fillRect(right - stroke + 1, y + maxRadius, stroke, verticalHeight, state);
    }
  }

  if (roundTopLeft) {
    drawArc(maxRadius, x + maxRadius, y + maxRadius, -1, -1, lineWidth, state);
  }
  if (roundTopRight) {
    drawArc(maxRadius, right - maxRadius, y + maxRadius, 1, -1, lineWidth, state);
  }
  if (roundBottomRight) {
    drawArc(maxRadius, right - maxRadius, bottom - maxRadius, 1, 1, lineWidth, state);
  }
  if (roundBottomLeft) {
    drawArc(maxRadius, x + maxRadius, bottom - maxRadius, -1, 1, lineWidth, state);
  }
}

void GfxRenderer::fillRect(const int x, const int y, const int width, const int height, const bool state) const {
  if (state) {
    fillRectImpl<Color::Black>(x, y, width, height);
  } else {
    fillRectImpl<Color::White>(x, y, width, height);
  }
}

// NOTE: Those are in critical path, and need to be templated to avoid runtime checks for every pixel.
// Any branching must be done outside the loops to avoid performance degradation.
template <>
void GfxRenderer::drawPixelDither<Color::Clear>(const int, const int) const {
  // Do nothing
}

template <>
void GfxRenderer::drawPixelDither<Color::Black>(const int x, const int y) const {
  drawPixel(x, y, true);
}

template <>
void GfxRenderer::drawPixelDither<Color::White>(const int x, const int y) const {
  drawPixel(x, y, false);
}

template <>
void GfxRenderer::drawPixelDither<Color::LightGray>(const int x, const int y) const {
  drawPixel(x, y, x % 2 == 0 && y % 2 == 0);
}

template <>
void GfxRenderer::drawPixelDither<Color::DarkGray>(const int x, const int y) const {
  drawPixel(x, y, (x + y) % 2 == 0);  // TODO: maybe find a better pattern?
}

void GfxRenderer::fillRectDither(const int x, const int y, const int width, const int height, Color color) const {
  switch (color) {
    case Color::Clear:
      break;
    case Color::Black:
      fillRectImpl<Color::Black>(x, y, width, height);
      break;
    case Color::White:
      fillRectImpl<Color::White>(x, y, width, height);
      break;
    case Color::LightGray:
      fillRectImpl<Color::LightGray>(x, y, width, height);
      break;
    case Color::DarkGray:
      fillRectImpl<Color::DarkGray>(x, y, width, height);
      break;
  }
}

template <Color C>
void GfxRenderer::fillRectImpl(const int x, const int y, const int width, const int height) const {
  if constexpr (C == Color::Clear) return;
  if (width <= 0 || height <= 0) return;
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;

  // Clip in logical space.
  const int screenW = getScreenWidth();
  const int screenH = getScreenHeight();
  const int lx0 = std::max({0, x, clipLeft_});
  const int ly0 = std::max({0, y, clipTop_});
  const int lx1 = std::min({screenW, x + width, clipRight_});
  const int ly1 = std::min({screenH, y + height, clipBottom_});
  if (lx0 >= lx1 || ly0 >= ly1) return;

  // Rotate the two opposing logical corners into physical-framebuffer space.
  // The bounding rect in physical space is the rect we need to fill — rotation
  // is rigid (no shear/stretch) so the bbox of the two corners IS the rect.
  int paX, paY, pbX, pbY;
  rotateCoordinates(orientation, lx0, ly0, &paX, &paY, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 - 1, ly1 - 1, &pbX, &pbY, panelWidth, panelHeight);

  const int phyX0 = std::min(paX, pbX);
  const int phyX1 = std::max(paX, pbX);  // inclusive
  int phyY0 = std::min(paY, pbY);
  int phyY1 = std::max(paY, pbY);

  // Strip mode: clip Y range to the active band and redirect writes.
  uint8_t* target = getWriteTarget();
  if (!target) return;
  const int originY = getWriteOriginY();
  const int writeRows = getWriteRows();
  phyY0 = std::max(phyY0, originY);
  phyY1 = std::min(phyY1, originY + writeRows - 1);
  if (phyY0 > phyY1) return;

  // Bit/byte layout: MSB-first within a byte, so phyX → bit (7 - (phyX & 7)).
  // Head and tail masks cover only the in-rect bits of the first/last byte.
  const int byteStart = phyX0 >> 3;
  const int byteEnd = phyX1 >> 3;  // inclusive
  const uint8_t headMask = static_cast<uint8_t>(0xFFu >> (phyX0 & 7));
  const uint8_t tailMask = static_cast<uint8_t>(0xFFu << (7 - (phyX1 & 7)));
  const int32_t panelStride = static_cast<int32_t>(panelWidthBytes);

  if constexpr (C == Color::Black || C == Color::White) {
    // Solid fill. Framebuffer: 0 = black, 1 = white.
    const uint8_t fillByte = (C == Color::Black) ? 0x00u : 0xFFu;
    for (int py = phyY0; py <= phyY1; ++py) {
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t mask = headMask & tailMask;
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~mask);
        } else {
          row[byteStart] |= mask;
        }
      } else {
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~headMask);
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] &= static_cast<uint8_t>(~tailMask);
        } else {
          row[byteStart] |= headMask;
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] |= tailMask;
        }
      }
    }
  } else {
    // Dither (LightGray / DarkGray). Both patterns have period 2 in logical
    // (x, y), so per physical row we precompute one byte that represents the
    // pattern across an 8-pixel stretch — every full byte in the row uses
    // that same value.
    //
    // dlxPerPhyX / dlyPerPhyX: how logical (x, y) change as phyX increments
    // along a physical row. Derived from inverting rotateCoordinates.
    int dlxPerPhyX = 0, dlyPerPhyX = 0;
    switch (orientation) {
      case Portrait:
        dlxPerPhyX = 0;
        dlyPerPhyX = 1;
        break;
      case PortraitInverted:
        dlxPerPhyX = 0;
        dlyPerPhyX = -1;
        break;
      case LandscapeClockwise:
        dlxPerPhyX = -1;
        dlyPerPhyX = 0;
        break;
      case LandscapeCounterClockwise:
        dlxPerPhyX = 1;
        dlyPerPhyX = 0;
        break;
    }

    // The dither pattern has period 2 in logical space, and each orientation
    // maps py to logical coords with a fixed parity relationship. The
    // blackMask byte therefore repeats with period 2 in py. Precompute both
    // variants outside the row loop to eliminate the per-row switch + 8-bit
    // construction loop.
    uint8_t blackMasks[2];
    for (int parityIdx = 0; parityIdx < 2; ++parityIdx) {
      const int samplePy = phyY0 + parityIdx;
      int lxBase = 0, lyBase = 0;
      switch (orientation) {
        case Portrait:
          lxBase = panelHeight - 1 - samplePy;
          lyBase = byteStart * 8;
          break;
        case PortraitInverted:
          lxBase = samplePy;
          lyBase = panelWidth - 1 - byteStart * 8;
          break;
        case LandscapeClockwise:
          lxBase = panelWidth - 1 - byteStart * 8;
          lyBase = panelHeight - 1 - samplePy;
          break;
        case LandscapeCounterClockwise:
          lxBase = byteStart * 8;
          lyBase = samplePy;
          break;
      }
      uint8_t mask = 0;
      for (int b = 0; b < 8; ++b) {
        const int lx = lxBase + b * dlxPerPhyX;
        const int ly = lyBase + b * dlyPerPhyX;
        bool isBlack;
        if constexpr (C == Color::LightGray) {
          isBlack = ((lx & 1) == 0) && ((ly & 1) == 0);
        } else {  // DarkGray
          isBlack = (((lx + ly) & 1) == 0);
        }
        if (isBlack) mask |= static_cast<uint8_t>(1u << (7 - b));
      }
      blackMasks[samplePy & 1] = mask;
    }

    for (int py = phyY0; py <= phyY1; ++py) {
      const uint8_t blackMask = blackMasks[py & 1];
      const uint8_t whiteMask = static_cast<uint8_t>(~blackMask);

      // Dither writes BOTH inks (the slow path called drawPixel for every
      // pixel — setting or clearing — so we must do the same). Inside the
      // rect mask: write whiteMask (1s where white, 0s where black). Outside
      // the rect mask: leave the framebuffer untouched.
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t rectMask = headMask & tailMask;
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~rectMask) | (rectMask & whiteMask));
      } else {
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~headMask) | (headMask & whiteMask));
        if (byteEnd > byteStart + 1) {
          // Period 2, so every full byte in this row is exactly whiteMask.
          memset(row + byteStart + 1, whiteMask, byteEnd - byteStart - 1);
        }
        row[byteEnd] = static_cast<uint8_t>((row[byteEnd] & ~tailMask) | (tailMask & whiteMask));
      }
    }
  }
}

template void GfxRenderer::fillRectImpl<Color::Black>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::White>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::LightGray>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::DarkGray>(int, int, int, int) const;

void GfxRenderer::maskRoundedRectOutsideCorners(const int x, const int y, const int width, const int height,
                                                const int radius, const Color color) const {
  if (radius <= 0 || color == Color::Clear) {
    return;
  }

  const int rr = radius - 1;
  const int rr2 = rr * rr;
  for (int dy = 0; dy < radius; dy++) {
    for (int dx = 0; dx < radius; dx++) {
      const int tx = rr - dx;
      const int ty = rr - dy;
      if (tx * tx + ty * ty > rr2) {
        if (color == Color::White || color == Color::Black) {
          bool state = color == Color::Black;
          drawPixel(x + dx, y + dy, state);                           // top-left
          drawPixel(x + width - 1 - dx, y + dy, state);               // top-right
          drawPixel(x + dx, y + height - 1 - dy, state);              // bottom-left
          drawPixel(x + width - 1 - dx, y + height - 1 - dy, state);  // bottom-right
        } else if (color == Color::LightGray) {
          drawPixelDither<Color::LightGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::LightGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        } else if (color == Color::DarkGray) {
          drawPixelDither<Color::DarkGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::DarkGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        }
      }
    }
  }
}

template <Color color>
void GfxRenderer::fillArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir) const {
  if (maxRadius <= 0) return;

  if constexpr (color == Color::Clear) {
    return;
  }

  const int radiusSq = maxRadius * maxRadius;

  // Avoid sqrt by scanning from outer radius inward while y grows.
  int x = maxRadius;
  for (int dy = 0; dy <= maxRadius; ++dy) {
    while (x > 0 && (x * x + dy * dy) > radiusSq) {
      --x;
    }
    if (x < 0) break;

    const int py = cy + yDir * dy;
    if (py < 0 || py >= getScreenHeight()) continue;

    int x0 = cx;
    int x1 = cx + xDir * x;
    if (x0 > x1) std::swap(x0, x1);
    const int width = x1 - x0 + 1;

    if (width <= 0) continue;

    if constexpr (color == Color::Black) {
      fillRect(x0, py, width, 1, true);
    } else if constexpr (color == Color::White) {
      fillRect(x0, py, width, 1, false);
    } else {
      // LightGray / DarkGray: use existing dithered fill path.
      fillRectDither(x0, py, width, 1, color);
    }
  }
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  const Color color) const {
  fillRoundedRect(x, y, width, height, cornerRadius, true, true, true, true, color);
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  bool roundTopLeft, bool roundTopRight, bool roundBottomLeft, bool roundBottomRight,
                                  const Color color) const {
  if (width <= 0 || height <= 0) {
    return;
  }

  // Assume if we're not rounding all corners then we are only rounding one side
  const int roundedSides = (!roundTopLeft || !roundTopRight || !roundBottomLeft || !roundBottomRight) ? 1 : 2;
  const int maxRadius = std::min({cornerRadius, width / roundedSides, height / roundedSides});
  if (maxRadius <= 0) {
    fillRectDither(x, y, width, height, color);
    return;
  }

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    fillRectDither(x + maxRadius + 1, y, horizontalWidth - 2, height, color);
  }

  const int leftFillTop = y + (roundTopLeft ? (maxRadius + 1) : 0);
  const int leftFillBottom = y + height - 1 - (roundBottomLeft ? (maxRadius + 1) : 0);
  if (leftFillBottom >= leftFillTop) {
    fillRectDither(x, leftFillTop, maxRadius + 1, leftFillBottom - leftFillTop + 1, color);
  }

  const int rightFillTop = y + (roundTopRight ? (maxRadius + 1) : 0);
  const int rightFillBottom = y + height - 1 - (roundBottomRight ? (maxRadius + 1) : 0);
  if (rightFillBottom >= rightFillTop) {
    fillRectDither(x + width - maxRadius - 1, rightFillTop, maxRadius + 1, rightFillBottom - rightFillTop + 1, color);
  }

  auto fillArcTemplated = [this](int maxRadius, int cx, int cy, int xDir, int yDir, Color color) {
    switch (color) {
      case Color::Clear:
        break;
      case Color::Black:
        fillArc<Color::Black>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::White:
        fillArc<Color::White>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::LightGray:
        fillArc<Color::LightGray>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::DarkGray:
        fillArc<Color::DarkGray>(maxRadius, cx, cy, xDir, yDir);
        break;
    }
  };

  if (roundTopLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + maxRadius, -1, -1, color);
  }

  if (roundTopRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + maxRadius, 1, -1, color);
  }

  if (roundBottomRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + height - maxRadius - 1, 1, 1, color);
  }

  if (roundBottomLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + height - maxRadius - 1, -1, 1, color);
  }
}

void GfxRenderer::drawImage(const uint8_t bitmap[], const int x, const int y, const int width, const int height) const {
  int rotatedX = 0;
  int rotatedY = 0;
  rotateCoordinates(orientation, x, y, &rotatedX, &rotatedY, panelWidth, panelHeight);
  // Rotate origin corner
  switch (orientation) {
    case Portrait:
      rotatedY -= height - 1;
      break;
    case PortraitInverted:
      rotatedX -= width - 1;
      break;
    case LandscapeClockwise:
      rotatedY -= height - 1;
      rotatedX -= width - 1;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // TODO: Rotate bits
  display.drawImage(bitmap, rotatedX, rotatedY, width, height);
}

void GfxRenderer::drawIcon(const uint8_t bitmap[], const int x, const int y, const int size) const {
  drawIcon(bitmap, x, y, size, size);
}

void GfxRenderer::drawIcon(const uint8_t bitmap[], const int x, const int y, const int width, const int height) const {
  if (!bitmap || width <= 0 || height <= 0) return;
  // Assets are pre-rotated 90 degrees: width rows of height MSB-first bits,
  // zero is ink. drawPixel retains exact placement and every orientation.
  const int rowBytes = (height + 7) / 8;
  for (int row = 0; row < width; ++row) {
    for (int col = 0; col < height; ++col) {
      const uint8_t byte = bitmap[row * rowBytes + (col >> 3)];
      if (((byte >> (7 - (col & 7))) & 1) == 0) drawPixel(x + width - 1 - row, y + col, true);
    }
  }
}

bool GfxRenderer::drawBitmap(const Bitmap& bitmap, const int x, const int y, const int maxWidth, const int maxHeight,
                             const float cropX, const float cropY, const bool allowUpscale1Bit,
                             const bool whiteAsTransparent, const bool upscaleColorInBW) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return false;
  // For 1-bit bitmaps, use optimized 1-bit rendering path (no crop support for 1-bit)
  if (bitmap.is1Bit() && cropX == 0.0f && cropY == 0.0f) {
    return drawBitmap1Bit(bitmap, x, y, maxWidth, maxHeight, allowUpscale1Bit);
  }

  float scale = 1.0f;
  bool isScaled = false;
  int cropPixX = std::floor(bitmap.getWidth() * cropX / 2.0f);
  int cropPixY = std::floor(bitmap.getHeight() * cropY / 2.0f);
  LOG_DBG("GFX", "Cropping %dx%d by %dx%d pix, is %s", bitmap.getWidth(), bitmap.getHeight(), cropPixX, cropPixY,
          bitmap.isTopDown() ? "top-down" : "bottom-up");

  const float croppedWidth = (1.0f - cropX) * static_cast<float>(bitmap.getWidth());
  const float croppedHeight = (1.0f - cropY) * static_cast<float>(bitmap.getHeight());
  bool hasTargetBounds = false;
  float fitScale = 1.0f;

  if (maxWidth > 0 && croppedWidth > 0.0f) {
    fitScale = static_cast<float>(maxWidth) / croppedWidth;
    hasTargetBounds = true;
  }

  if (maxHeight > 0 && croppedHeight > 0.0f) {
    const float heightScale = static_cast<float>(maxHeight) / croppedHeight;
    fitScale = hasTargetBounds ? std::min(fitScale, heightScale) : heightScale;
    hasTargetBounds = true;
  }

  if (hasTargetBounds && (fitScale < 1.0f || (upscaleColorInBW && renderMode == BW))) {
    scale = fitScale;
    isScaled = true;
  }
  LOG_DBG("GFX", "Scaling by %f - %s", scale, isScaled ? "scaled" : "not scaled");

  // Calculate output row size (2 bits per pixel, packed into bytes)
  // IMPORTANT: Use int, not uint8_t, to avoid overflow for images > 1020 pixels wide
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  auto rowScratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(outputRowSize) + rowBytesSize);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate BMP row buffers");

    return false;
  }

  auto* outputRow = rowScratch.get();
  auto* rowBytes = rowScratch.get() + outputRowSize;

  for (int bmpY = 0; bmpY < (bitmap.getHeight() - cropPixY); bmpY++) {
    // The BMP's (0, 0) is the bottom-left corner (if the height is positive, top-left if negative).
    // Screen's (0, 0) is the top-left corner.
    int screenY = -cropPixY + (bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY);
    if (isScaled) {
      screenY = std::floor(screenY * scale);
    }
    screenY += y;  // the offset should not be scaled
    if (screenY >= getScreenHeight()) {
      if (bitmap.isTopDown()) break;
      // Bottom-up rows start below the screen; consume them so the visible rows still draw.
      if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) return false;
      continue;
    }

    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from bitmap", bmpY);

      return false;
    }

    if (screenY < 0 && scale <= 1.0f) {
      continue;
    }

    if (bmpY < cropPixY) {
      // Skip the row if it's outside the crop area
      continue;
    }

    for (int bmpX = cropPixX; bmpX < bitmap.getWidth() - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      if (isScaled) {
        screenX = std::floor(screenX * scale);
      }
      screenX += x;  // the offset should not be scaled
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0 && scale <= 1.0f) {
        continue;
      }

      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;
      if (whiteAsTransparent && val == 3) continue;

      if (renderMode == BW && val < 3) {
        if (scale > 1.0f) {
          const int nextX = x + static_cast<int>(std::floor((bmpX - cropPixX + 1) * scale));
          const int nextY =
              y + static_cast<int>(std::floor(
                      (bitmap.isTopDown() ? bmpY + 1 - cropPixY : bitmap.getHeight() - bmpY - cropPixY) * scale));
          fillRect(screenX, screenY, std::max(1, nextX - screenX), std::max(1, nextY - screenY), true);
        } else {
          drawPixel(screenX, screenY);
        }
      } else if (renderMode == GRAYSCALE_LSB || renderMode == GRAYSCALE_MSB) {
        const auto pixel = grayPlanePixel(val, renderMode == GRAYSCALE_MSB, absoluteGrayPlanes);
        if (pixel.write) drawPixel(screenX, screenY, pixel.black);
      }
    }
  }

  const int sourceWidth = bitmap.getWidth() - cropPixX * 2;
  const int sourceHeight = bitmap.getHeight() - cropPixY * 2;
  const int renderedWidth = isScaled ? static_cast<int>(std::floor((sourceWidth - 1) * scale)) + 1 : sourceWidth;
  const int renderedHeight = isScaled ? static_cast<int>(std::floor((sourceHeight - 1) * scale)) + 1 : sourceHeight;
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
  return true;
}

bool GfxRenderer::drawBitmap1Bit(const Bitmap& bitmap, const int x, const int y, const int maxWidth,
                                 const int maxHeight, const bool allowUpscale) const {
  float scale = 1.0f;
  bool isScaled = false;
  if (maxWidth > 0 && maxHeight > 0) {
    const float fit = std::min(static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth()),
                               static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight()));
    if (fit < 1.0f || (allowUpscale && fit > 1.0f)) {
      scale = fit;
      isScaled = true;
    }
  } else if (maxWidth > 0) {
    const float fit = static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth());
    if (fit < 1.0f || (allowUpscale && fit > 1.0f)) {
      scale = fit;
      isScaled = true;
    }
  } else if (maxHeight > 0) {
    const float fit = static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight());
    if (fit < 1.0f || (allowUpscale && fit > 1.0f)) {
      scale = fit;
      isScaled = true;
    }
  }

  // For 1-bit BMP, output is still 2-bit packed (for consistency with readNextRow)
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  // The cover-fit path used to OR all black source dots into each
  // destination pixel. A dithered photograph then became a black rectangle.
  // One bounded destination scanline shares the existing heap allocation:
  // panel width varies, and a full scanline is too large for the render stack.
  const bool reduce = allowUpscale && scale < 1.0f && bitmap.getWidth() <= 2048 && bitmap.getHeight() <= 2048;
  const int dw = reduce ? std::max(1, static_cast<int>(bitmap.getWidth() * scale)) : 0;
  const int dh = reduce ? std::max(1, static_cast<int>(bitmap.getHeight() * scale)) : 0;
  auto rowScratch = makeUniqueNoThrow<uint32_t[]>(dw + (outputRowSize + rowBytesSize + 3) / 4);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate 1-bit BMP row buffers");

    return false;
  }

  auto* ink = rowScratch.get();
  auto* outputRow = reinterpret_cast<uint8_t*>(ink + dw);
  auto* rowBytes = outputRow + outputRowSize;
  if (reduce) {
    constexpr uint8_t order[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    const int width = bitmap.getWidth(), height = bitmap.getHeight();
    for (int line = 0; line < dh; ++line) {
      const int dy = bitmap.isTopDown() ? line : dh - 1 - line;
      const int rows = (dy + 1) * height / dh - dy * height / dh;
      std::fill_n(ink, dw, 0u);
      for (int n = 0; n < rows; ++n) {
        if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) return false;
        int src = 0;
        for (int dx = 0; dx < dw; ++dx) {
          const int end = (dx + 1) * width / dw;
          for (; src < end; ++src) {
            if (((outputRow[src / 4] >> (6 - (src % 4) * 2)) & 3) < 3) ++ink[dx];
          }
        }
      }
      for (int dx = 0; dx < dw; ++dx) {
        const auto area = static_cast<uint32_t>(rows * ((dx + 1) * width / dw - dx * width / dw));
        if (ink[dx] * 32 > area * (2u * order[dy % 4][dx % 4] + 1)) drawPixel(x + dx, y + dy, true);
      }
    }
    preserveImagePolarity(x, y, dw, dh);
    return true;
  }

  for (int bmpY = 0; bmpY < bitmap.getHeight(); bmpY++) {
    // Read rows sequentially using readNextRow
    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from 1-bit bitmap", bmpY);

      return false;
    }

    // Calculate screen Y based on whether BMP is top-down or bottom-up
    const int bmpYOffset = bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY;
    int screenY = y + (isScaled ? static_cast<int>(std::floor(bmpYOffset * scale)) : bmpYOffset);
    if (screenY >= getScreenHeight()) {
      continue;  // Continue reading to keep row counter in sync
    }
    if (screenY < 0 && scale <= 1.0f) {
      continue;
    }

    for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
      int screenX = x + (isScaled ? static_cast<int>(std::floor(bmpX * scale)) : bmpX);
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0 && scale <= 1.0f) {
        continue;
      }

      // Get 2-bit value (result of readNextRow quantization)
      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      // For 1-bit source: 0 or 1 -> map to black (0,1,2) or white (3)
      // val < 3 means black pixel (draw it)
      if (val < 3) {
        if (scale > 1.0f) {
          const int nextX = x + static_cast<int>(std::floor((bmpX + 1) * scale));
          const int nextY = y + static_cast<int>(std::floor((bmpYOffset + 1) * scale));
          fillRect(screenX, screenY, std::max(1, nextX - screenX), std::max(1, nextY - screenY), true);
        } else {
          drawPixel(screenX, screenY, true);
        }
      }
      // White pixels (val == 3) are not drawn (leave background)
    }
  }

  const int renderedWidth =
      isScaled ? static_cast<int>(std::floor((bitmap.getWidth() - 1) * scale)) + 1 : bitmap.getWidth();
  const int renderedHeight =
      isScaled ? static_cast<int>(std::floor((bitmap.getHeight() - 1) * scale)) + 1 : bitmap.getHeight();
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
  return true;
}

void GfxRenderer::preserveImagePolarity(const int x, const int y, const int width, const int height) const {
  if (renderMode != BW || !display.isInverted() || _stripActive || !frameBuffer || width <= 0 || height <= 0) {
    return;
  }

  const int lx0 = std::max(x, clipLeft_);
  const int ly0 = std::max(y, clipTop_);
  const int lx1 = std::min(x + width, clipRight_);
  const int ly1 = std::min(y + height, clipBottom_);
  if (lx0 >= lx1 || ly0 >= ly1) return;

  int ax, ay, bx, by;
  rotateCoordinates(orientation, lx0, ly0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 - 1, ly1 - 1, &bx, &by, panelWidth, panelHeight);

  int left = std::max(0, std::min(ax, bx));
  int right = std::min(static_cast<int>(panelWidth) - 1, std::max(ax, bx));
  int top = std::max(0, std::min(ay, by));
  int bottom = std::min(static_cast<int>(panelHeight) - 1, std::max(ay, by));
  if (left > right || top > bottom) return;

  for (int row = top; row <= bottom; row++) {
    uint8_t* rowData = frameBuffer + static_cast<uint32_t>(row) * panelWidthBytes;
    int col = left;
    while (col <= right && (col & 7) != 0) {
      rowData[col >> 3] ^= static_cast<uint8_t>(0x80U >> (col & 7));
      col++;
    }
    while (col + 7 <= right) {
      rowData[col >> 3] ^= 0xFF;
      col += 8;
    }
    while (col <= right) {
      rowData[col >> 3] ^= static_cast<uint8_t>(0x80U >> (col & 7));
      col++;
    }
  }
}

void GfxRenderer::fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state) const {
  if (numPoints < 3) return;

  // Find bounding box
  int minY = yPoints[0], maxY = yPoints[0];
  for (int i = 1; i < numPoints; i++) {
    if (yPoints[i] < minY) minY = yPoints[i];
    if (yPoints[i] > maxY) maxY = yPoints[i];
  }

  // Clip to screen
  if (minY < 0) minY = 0;
  if (maxY >= getScreenHeight()) maxY = getScreenHeight() - 1;

  // Allocate node buffer for scanline algorithm
  auto nodeX = makeUniqueNoThrow<int[]>(numPoints);
  if (!nodeX) {
    LOG_ERR("GFX", "!! Failed to allocate polygon node buffer");
    return;
  }

  // Scanline fill algorithm
  for (int scanY = minY; scanY <= maxY; scanY++) {
    int nodes = 0;

    // Find all intersection points with edges
    int j = numPoints - 1;
    for (int i = 0; i < numPoints; i++) {
      if ((yPoints[i] < scanY && yPoints[j] >= scanY) || (yPoints[j] < scanY && yPoints[i] >= scanY)) {
        // Calculate X intersection using fixed-point to avoid float
        int dy = yPoints[j] - yPoints[i];
        if (dy != 0) {
          nodeX[nodes++] = xPoints[i] + (scanY - yPoints[i]) * (xPoints[j] - xPoints[i]) / dy;
        }
      }
      j = i;
    }

    // Sort nodes by X
    std::sort(nodeX.get(), nodeX.get() + nodes);

    // Fill between pairs of nodes
    for (int i = 0; i < nodes - 1; i += 2) {
      int startX = nodeX[i];
      int endX = nodeX[i + 1];

      // Clip to screen
      if (startX < 0) startX = 0;
      if (endX >= getScreenWidth()) endX = getScreenWidth() - 1;

      // Draw horizontal line
      for (int x = startX; x <= endX; x++) {
        drawPixel(x, scanY, state);
      }
    }
  }
}

// For performance measurement (using static to allow "const" methods)
static unsigned long start_ms = 0;

void GfxRenderer::clearScreen(const uint8_t color) const {
  start_ms = millis();
  if (_stripActive) {
    // Clear only the active band's scratch, not the shared framebuffer.
    memset(_stripBuf, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
    return;
  }
  if (frameBuffer) display.clearScreen(color);
}

void GfxRenderer::beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const {
  // Band is caller-guaranteed in-bounds (the reader's grayscale loop computes
  // it); assert catches future misuse in debug before it mis-renders or wraps
  // the downstream uint16_t cast in writeGrayscalePlaneStrip.
  assert(scratch != nullptr && stripRows > 0 && stripY0 >= 0 && stripY0 <= static_cast<int>(panelHeight) - stripRows);
  _stripBuf = scratch;
  _stripY0 = stripY0;
  _stripRows = stripRows;
  _stripActive = true;
}

void GfxRenderer::endStripTarget() const {
  _stripActive = false;
  _stripBuf = nullptr;
  _stripY0 = 0;
  _stripRows = 0;
}

void GfxRenderer::noteInk(const int x0, const int y0, const int x1, const int y1) const {
  if (!_inkTracking || _stripActive) return;
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x0, y0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x1, y1, &bx, &by, panelWidth, panelHeight);
  const int minY = std::max(0, std::min(ay, by));
  const int maxY = std::min(static_cast<int>(panelHeight) - 1, std::max(ay, by));
  if (minY < _inkMinRow) _inkMinRow = minY;
  if (maxY > _inkMaxRow) _inkMaxRow = maxY;
}

bool GfxRenderer::glyphIntersectsStrip(int x0, int y0, int x1, int y1) const {
  if (!_stripActive) {
    // Outside strip mode every glyph box is drawn: record it for ink-row tracking.
    noteInk(x0, y0, x1, y1);
    return true;
  }
  // Rotate the two opposite bbox corners to physical coords. For 90-degree
  // orientations the physical bbox stays axis-aligned, so min/max of the two
  // rotated corners' Y bounds the glyph's physical y-extent.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x0, y0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x1, y1, &bx, &by, panelWidth, panelHeight);
  const int minY = ay < by ? ay : by;
  const int maxY = ay > by ? ay : by;
  return !(maxY < _stripY0 || minY >= _stripY0 + _stripRows);
}

void GfxRenderer::invertScreen() const {
  if (!frameBuffer) return;
  for (uint32_t i = 0; i < frameBufferSize; i++) {
    frameBuffer[i] = ~frameBuffer[i];
  }
}

HalDisplay::RefreshMode GfxRenderer::applyPromotedRefresh(const HalDisplay::RefreshMode refreshMode) const {
  if (!promotedRefreshPending_) return refreshMode;
  promotedRefreshPending_ = false;
  return promotedRefresh_;
}

void GfxRenderer::displayBuffer(HalDisplay::RefreshMode refreshMode) const {
  if (!frameBuffer) return;
  auto elapsed = millis() - start_ms;
  LOG_DBG("GFX", "Time = %lu ms from clearScreen to displayBuffer", elapsed);
  refreshMode = applyPromotedRefresh(refreshMode);
  display.displayBuffer(refreshMode, fadingFix);
}

void GfxRenderer::displayWindow(int x, int y, int width, int height) const {
  if (!frameBuffer) return;
  if (promotedRefreshPending_) {
    displayBuffer();
    return;
  }
  const auto mem = screenRectToAlignedMemRect(orientation, x, y, width, height, panelWidth, panelHeight);
  if (mem.valid) display.displayWindow(mem.x, mem.y, mem.w, mem.h, fadingFix);
}

void GfxRenderer::displayBufferAsync(HalDisplay::RefreshMode refreshMode) const {
  if (!frameBuffer) return;
  refreshMode = applyPromotedRefresh(refreshMode);
  // The async path has no turn-off-screen hook, which the sunlight fading fix
  // relies on; keep those users on the blocking path.
  if (fadingFix) {
    display.displayBuffer(refreshMode, fadingFix);
    return;
  }
  display.displayBufferAsync(refreshMode);
}

void GfxRenderer::waitRefreshComplete() const { display.waitRefreshComplete(); }

bool GfxRenderer::supportsAsyncRefresh() const { return !fadingFix && display.supportsAsyncRefresh(); }

HalDisplay::GrayscaleCapabilities GfxRenderer::grayscaleCapabilities(HalDisplay::GrayscaleMode mode) const {
  auto caps = display.grayscaleCapabilities(mode);
  if (fadingFix) caps.asyncBase = false;
  return caps;
}

bool GfxRenderer::supportsAsyncGrayscaleBase() const { return grayscaleCapabilities().asyncBase; }

size_t GfxRenderer::readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const {
  if (!frameBuffer || dst == nullptr || w <= 0 || h <= 0) return 0;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return 0;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8
  const size_t needed = rowBytes * mem.h;
  if (needed > dstCapacity) return 0;

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    uint8_t* dstRow = dst + (static_cast<size_t>(row) * rowBytes);
    memcpy(dstRow, srcRow, rowBytes);
  }
  return needed;
}

void GfxRenderer::writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src) {
  if (!frameBuffer || src == nullptr || w <= 0 || h <= 0) return;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = src + (static_cast<size_t>(row) * rowBytes);
    uint8_t* dstRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    memcpy(dstRow, srcRow, rowBytes);
  }
}

std::string GfxRenderer::truncatedText(const int fontId, const char* text, const int maxWidth,
                                       const EpdFontFamily::Style style) const {
  if (!text || maxWidth <= 0) return "";

  std::string item = text;
  // U+2026 HORIZONTAL ELLIPSIS (UTF-8: 0xE2 0x80 0xA6)
  const char* ellipsis = "\xe2\x80\xa6";
  int textWidth = getTextWidth(fontId, item.c_str(), style);
  if (textWidth <= maxWidth) {
    // Text fits, return as is
    return item;
  }

  size_t charCount = 0;
  for (const unsigned char c : item) {
    if ((c & 0xC0) != 0x80) ++charCount;
  }

  std::string candidate;
  candidate.reserve(item.size() + 3);
  const auto setCandidate = [&](const size_t characterCount) {
    size_t end = 0;
    for (size_t count = 0; end < item.size() && count < characterCount; ++count) {
      ++end;
      while (end < item.size() && (static_cast<unsigned char>(item[end]) & 0xC0) == 0x80) ++end;
    }
    candidate.assign(item.data(), end);
    candidate += ellipsis;
  };

  // Binary search avoids repeatedly measuring nearly the entire long title.
  size_t low = 0;
  size_t high = charCount;
  while (low < high) {
    const size_t mid = low + (high - low + 1) / 2;
    setCandidate(mid);
    if (getTextWidth(fontId, candidate.c_str(), style) < maxWidth) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }

  setCandidate(low);
  return candidate;
}

std::vector<std::string> GfxRenderer::wrappedText(const int fontId, const char* text, const int maxWidth,
                                                  const int maxLines, const EpdFontFamily::Style style) const {
  std::vector<std::string> lines;

  if (!text || maxWidth <= 0 || maxLines <= 0) return lines;

  std::string remaining = text;
  std::string currentLine;

  while (!remaining.empty()) {
    if (static_cast<int>(lines.size()) == maxLines - 1) {
      // Last available line: combine any word already started on this line with
      // the rest of the text, then let truncatedText fit it with an ellipsis.
      std::string lastContent = currentLine.empty() ? remaining : currentLine + " " + remaining;
      lines.push_back(truncatedText(fontId, lastContent.c_str(), maxWidth, style));
      return lines;
    }

    // Find next word
    size_t spacePos = remaining.find(' ');
    std::string word;

    if (spacePos == std::string::npos) {
      word = remaining;
      remaining.clear();
    } else {
      word = remaining.substr(0, spacePos);
      remaining.erase(0, spacePos + 1);
    }

    std::string testLine = currentLine.empty() ? word : currentLine + " " + word;

    if (getTextWidth(fontId, testLine.c_str(), style) <= maxWidth) {
      currentLine = testLine;
    } else if (!currentLine.empty()) {
      lines.push_back(currentLine);
      currentLine.clear();
      // Requeue the word instead of deciding its fate here: the loop top then
      // applies the last-line ellipsis or the overlong split with the correct
      // remaining line budget.
      remaining = remaining.empty() ? word : word + " " + remaining;
    } else {
      // Single word wider than the line — a no-space filename or a CJK run,
      // which has no space boundaries at all. Hard-split at the widest UTF-8
      // prefix that fits (never below one codepoint, so the loop advances) and
      // requeue the rest to keep wrapping.
      size_t fit = 0;
      while (fit < word.size()) {
        size_t next = fit + 1;
        while (next < word.size() && (static_cast<unsigned char>(word[next]) & 0xC0) == 0x80) next++;
        if (fit > 0 && getTextWidth(fontId, word.substr(0, next).c_str(), style) > maxWidth) break;
        fit = next;
      }
      lines.push_back(word.substr(0, fit));
      const std::string rest = word.substr(fit);
      if (!rest.empty()) remaining = remaining.empty() ? rest : rest + " " + remaining;
    }
  }

  if (!currentLine.empty() && static_cast<int>(lines.size()) < maxLines) {
    lines.push_back(currentLine);
  }

  return lines;
}

// Note: Internal driver treats screen in command orientation; this library exposes a logical orientation
int GfxRenderer::getScreenWidth() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 480px wide in portrait logical coordinates
      return panelHeight;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 800px wide in landscape logical coordinates
      return panelWidth;
  }
  return panelHeight;
}

int GfxRenderer::getScreenHeight() const {
  switch (orientation) {
    case Portrait:
    case PortraitInverted:
      // 800px tall in portrait logical coordinates
      return panelWidth;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 480px tall in landscape logical coordinates
      return panelHeight;
  }
  return panelWidth;
}

void GfxRenderer::tapToLogical(float nx, float ny, int& outX, int& outY) const {
  int phyX = static_cast<int>(nx * panelWidth);
  int phyY = static_cast<int>(ny * panelHeight);
  if (phyX < 0) phyX = 0;
  if (phyX > panelWidth - 1) phyX = panelWidth - 1;
  if (phyY < 0) phyY = 0;
  if (phyY > panelHeight - 1) phyY = panelHeight - 1;

  switch (orientation) {
    case Portrait:
      outX = panelHeight - 1 - phyY;
      outY = phyX;
      break;
    case PortraitInverted:
      outX = phyY;
      outY = panelWidth - 1 - phyX;
      break;
    case LandscapeClockwise:
      outX = panelWidth - 1 - phyX;
      outY = panelHeight - 1 - phyY;
      break;
    case LandscapeCounterClockwise:
    default:
      outX = phyX;
      outY = phyY;
      break;
  }
}

// Translate a logical rect through rotateCoordinates and take the bounding
// box of its four corners on the physical panel. Output coords are inclusive
// and clamped. Returns false if the rect ends up fully off-panel.
static bool logicalRectToPhysicalBounds(GfxRenderer::Orientation orientation, int lx, int ly, int lw, int lh,
                                        uint16_t panelWidth, uint16_t panelHeight, int* outX0, int* outY0, int* outX1,
                                        int* outY1) {
  if (lw <= 0 || lh <= 0) return false;
  int minX = INT32_MAX;
  int minY = INT32_MAX;
  int maxX = INT32_MIN;
  int maxY = INT32_MIN;
  const int corners[4][2] = {{lx, ly}, {lx + lw - 1, ly}, {lx, ly + lh - 1}, {lx + lw - 1, ly + lh - 1}};
  for (auto& c : corners) {
    int phyX;
    int phyY;
    rotateCoordinates(orientation, c[0], c[1], &phyX, &phyY, panelWidth, panelHeight);
    if (phyX < minX) minX = phyX;
    if (phyY < minY) minY = phyY;
    if (phyX > maxX) maxX = phyX;
    if (phyY > maxY) maxY = phyY;
  }
  if (minX < 0) minX = 0;
  if (minY < 0) minY = 0;
  if (maxX >= panelWidth) maxX = panelWidth - 1;
  if (maxY >= panelHeight) maxY = panelHeight - 1;
  if (minX > maxX || minY > maxY) return false;
  *outX0 = minX;
  *outY0 = minY;
  *outX1 = maxX;
  *outY1 = maxY;
  return true;
}

size_t GfxRenderer::getRegionByteSize(int lx, int ly, int lw, int lh) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return 0;
  }
  // x bounds are in pixels; widen to byte boundaries on either side so per-row
  // memcpy stays byte-aligned even when the logical rect doesn't.
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  return static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
}

bool GfxRenderer::copyRegionToBuffer(int lx, int ly, int lw, int lh, uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    const uint8_t* src = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(buf + row * bytesPerRow, src, bytesPerRow);
  }
  return true;
}

bool GfxRenderer::copyBufferToRegion(int lx, int ly, int lw, int lh, const uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    uint8_t* dst = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(dst, buf + row * bytesPerRow, bytesPerRow);
  }
  return true;
}

int GfxRenderer::getSpaceWidth(const int fontId, const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    uint16_t advance = 0;
    if (sdIt->second->lookupAdvance(' ', resolvedStyle, &advance))
      return fp4::toPixel(fontScale::metric(advance, getSdCardFontScale(fontId)));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  EpdGlyph scratch;
  const EpdGlyph* spaceGlyph = fontIt->second.getGlyph(' ', scratch, style);
  return spaceGlyph ? fp4::toPixel(fontScale::metric(spaceGlyph->advanceX, getSdCardFontScale(fontId)))
                    : 0;  // snap 12.4 fixed-point to nearest pixel
}

int GfxRenderer::getSpaceAdvance(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                                 const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout.
  // Kern data is not loaded during layout (consistent with previous metadataOnly behavior),
  // so we return just the space advance without kerning.
  auto sdIt = sdCardFonts_.find(fontId);
  const bool sdLayout = sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable();
  if (sdLayout) {
    const uint8_t resolvedStyle = resolveSdCardStyle(*sdIt->second, style);
    uint16_t advance = 0;
    if (sdIt->second->lookupAdvance(' ', resolvedStyle, &advance))
      return fp4::toPixel(fontScale::metric(advance, getSdCardFontScale(fontId)));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const auto& font = fontIt->second;
  EpdGlyph scratch;
  const EpdGlyph* spaceGlyph = font.getGlyph(' ', scratch, style);
  const int32_t spaceAdvanceFP = spaceGlyph ? static_cast<int32_t>(spaceGlyph->advanceX) : 0;
  if (sdLayout)
    return fp4::toPixel(
        fontScale::metric(spaceAdvanceFP, getSdCardFontScale(fontId)));  // layout measures SD fonts without kerning
  // Combine space advance + flanking kern into one fixed-point sum before snapping.
  // Snapping the combined value avoids the +/-1 px error from snapping each component separately.
  const int32_t kernFP = static_cast<int32_t>(font.getKerning(leftCp, ' ', style)) +
                         static_cast<int32_t>(font.getKerning(' ', rightCp, style));
  return fp4::toPixel(fontScale::metric(spaceAdvanceFP + kernFP, getSdCardFontScale(fontId)));
}

int GfxRenderer::getKerning(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                            const EpdFontFamily::Style style, const int8_t tracking) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const int kernFP = fontIt->second.getKerning(leftCp, rightCp, style);  // 4.4 fixed-point
  return fp4::toPixel(fontScale::metric(kernFP, getSdCardFontScale(fontId))) +
         trackingBetween(leftCp, rightCp, tracking);  // snap 4.4 fixed-point to nearest pixel
}

int GfxRenderer::getTextAdvanceX(const int fontId, const char* text, EpdFontFamily::Style style, const int8_t tracking,
                                 const BidiUtils::BidiBaseDir baseDir, const TextMeasureMode mode) const {
  // Match the font drawText would use for CJK-bearing strings (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const uint16_t scale = getSdCardFontScale(resolvedFontId);
  // Measure the exact codepoint stream drawText renders: bidi-reordered and
  // Arabic-shaped (contextual presentation forms, Lam-Alef collapse).
  // Measuring the raw logical text counts the Alef a ligature absorbs and
  // uses base-letter advances instead of presentation-form advances, so RTL
  // lines come out wider than they draw — uneven word gaps and a ragged
  // right margin.
  std::string visual;
  text = resolveVisualText(text, visual, baseDir);

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }
  const auto& font = fontIt->second;
  const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
  const bool allowFallback = fallbackAllowed(fontId);
  const EpdFontData* primaryData = font.getData(style);

  std::string tokens;
  text = shapeVisual(primaryData, text, tokens);
  const bool shaped = text == tokens.c_str();
  // Advance table fast-path for SD card fonts during layout.
  // No kerning/ligature lookup — consistent with previous metadataOnly behavior
  // where kern/lig data was not loaded.
  auto sdIt = sdCardFonts_.find(resolvedFontId);
  if (!shaped && mode == TextMeasureMode::Layout && sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    const SdCardFont& sdFont = *sdIt->second;
    int32_t widthFP = 0;
    int trackingPx = 0;
    uint32_t previous = 0;
    const uint8_t styleIdx = resolveSdCardStyle(sdFont, style);
    while (uint32_t cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text))) {
      if (utf8IsInvisible(cp) || BidiUtils::isTransparentMark(cp)) continue;
      const bool combining = utf8IsCombiningMark(cp);
      int32_t advFP = 0;
      uint16_t cached = 0;
      if (sdFont.lookupAdvance(cp, styleIdx, &cached)) {
        advFP = cached;
      } else if (combining) {
        advFP = 0;
      } else if (sdFont.hasGlyph(cp, styleIdx)) {
        // Present but not prepared (request limit exceeded): exact per-glyph load.
        EpdGlyph scratch;
        const EpdGlyph* glyph = font.findGlyph(cp, scratch, style);
        advFP = glyph ? glyph->advanceX : fallbackAdvanceFP(font, cp, style, allowFallback, primaryData);
      } else {
        advFP = fallbackAdvanceFP(font, cp, style, allowFallback, primaryData);
      }
      if (!combining) {
        trackingPx += trackingBetween(previous, cp, tracking);
        previous = cp;
      }
      widthFP += isSupSub ? (advFP + 1) / 2 : advFP;
      if (!combining) utf8SkipEmojiClusterTail(reinterpret_cast<const unsigned char**>(&text), cp);
    }
    return fp4::toPixel(fontScale::metric(widthFP, scale)) + trackingPx;
  }

  uint32_t cp;
  bool hasPrev = false;
  uint32_t prevKernCp = 0;
  int widthPx = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap
  shaping::PendingGlyph position;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    if (shaped && position.consume(cp)) continue;
    if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp) || utf8IsInvisible(cp)) {
      continue;
    }
    const uint32_t clusterBase = cp;
    // The shaper supplied the advance. Do not fetch an SD bitmap just to measure it.
    if (shaped && shaping::isGlyphToken(cp) && position.advanceFP >= 0) {
      if (hasPrev) widthPx += fp4::toPixel(fontScale::metric(prevAdvanceFP, scale));
      prevAdvanceFP = isSupSub ? (position.advanceFP + 1) / 2 : position.advanceFP;
      hasPrev = true;
      prevKernCp = 0;
      position.reset();
      continue;
    }
    cp = font.applyLigatures(cp, text, style);
    EpdGlyph scratch;
    const GlyphRef ref = resolveGlyph(font, cp, style, allowFallback, scratch);

    // Differential rounding: snap (previous advance + current kern) together,
    // matching drawText so measurement and rendering agree exactly.
    if (hasPrev) {
      const int32_t kernFP = (prevKernCp != 0 && ref.primary) ? font.getKerning(prevKernCp, cp, style) : 0;
      widthPx += fp4::toPixel(fontScale::metric(prevAdvanceFP + kernFP, scale)) +
                 trackingBetween(prevKernCp, cp, tracking);  // snap 12.4 fixed-point to nearest pixel
    }

    prevAdvanceFP = position.advanceOr(ref.glyph ? ref.glyph->advanceX : missingGlyphAdvanceFP(primaryData));
    position.reset();
    if (isSupSub) {
      prevAdvanceFP = (prevAdvanceFP + 1) / 2;
    }
    hasPrev = true;
    prevKernCp = ref.primary ? cp : 0;
    utf8SkipEmojiClusterTail(reinterpret_cast<const unsigned char**>(&text), clusterBase);
  }
  widthPx += fp4::toPixel(fontScale::metric(prevAdvanceFP, scale));  // final glyph's advance
  return widthPx;
}

int GfxRenderer::getFontAscenderSize(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontScale::metric(fontIt->second.getData(EpdFontFamily::REGULAR)->ascender, getSdCardFontScale(fontId));
}

int GfxRenderer::getLineHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontScale::metric(fontIt->second.getData(EpdFontFamily::REGULAR)->advanceY, getSdCardFontScale(fontId));
}

int GfxRenderer::getLineHeight(const int fontId, const float compression) const {
  return static_cast<int>(getLineHeight(fontId) * compression + 0.5f);
}

int GfxRenderer::getTextHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  return fontScale::metric(fontIt->second.getData(EpdFontFamily::REGULAR)->ascender, getSdCardFontScale(fontId));
}

void GfxRenderer::drawTextRotated90CW(const int fontId, const int x, const int y, const char* text, const bool black,
                                      const EpdFontFamily::Style style) const {
  // Cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const uint16_t scale = getSdCardFontScale(resolvedFontId);
  // Redirected to the SD fallback: batch-load the string's glyphs so the draw
  // loop below doesn't fault them in one SD read at a time (#2725).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }

  const auto& font = fontIt->second;
  const bool allowFallback = fallbackAllowed(fontId);
  const EpdFontData* primaryData = font.getData(style);

  int lastBaseY = y;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  uint32_t cp;
  bool hasPrev = false;
  uint32_t prevKernCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      EpdGlyph scratch;
      const GlyphRef mark = resolveGlyph(font, cp, style, allowFallback, scratch);
      const EpdGlyph* combiningGlyph = mark.glyph;
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy = combiningMark::raiseAboveBase(anchor, fontScale::metric(combiningGlyph->top, scale),
                                                        fontScale::extent(combiningGlyph->height, scale), lastBaseTop);
      const int combiningX = x - raiseBy;
      const int combiningY = combiningMark::anchorOverRotated90CW(anchor, lastBaseY, lastBaseLeft, lastBaseWidth,
                                                                  fontScale::metric(combiningGlyph->left, scale),
                                                                  fontScale::extent(combiningGlyph->width, scale));
      renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, mark, combiningX, combiningY, black, scale);
      continue;
    }

    const uint32_t clusterBase = cp;
    cp = font.applyLigatures(cp, text, style);
    EpdGlyph scratch;
    const GlyphRef ref = resolveGlyph(font, cp, style, allowFallback, scratch);

    // Differential rounding: snap (previous advance + current kern) as one unit,
    // subtracting for the rotated coordinate direction.
    if (hasPrev) {
      const int32_t kernFP = (prevKernCp != 0 && ref.primary) ? font.getKerning(prevKernCp, cp, style) : 0;
      lastBaseY -=
          fp4::toPixel(fontScale::metric(prevAdvanceFP + kernFP, scale));  // snap 12.4 fixed-point to nearest pixel
    }

    const EpdGlyph* glyph = ref.glyph;
    lastBaseLeft = glyph ? fontScale::metric(glyph->left, scale) : 0;
    lastBaseWidth = glyph ? fontScale::extent(glyph->width, scale) : 0;
    lastBaseTop = glyph ? fontScale::metric(glyph->top, scale) : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : missingGlyphAdvanceFP(primaryData);  // 12.4 fixed-point

    if (glyph) {
      // Rotated glyphs are placed from their font's ascender; keep a fallback
      // glyph on this font's baseline.
      const int baselineShift = ref.primary ? 0 : fontScale::metric(primaryData->ascender - ref.data->ascender, scale);
      renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, ref, x + baselineShift, lastBaseY, black, scale);
    } else {
      renderMissingMark<TextRotation::Rotated90CW>(*this, renderMode, primaryData, x, lastBaseY, black, false, scale);
    }
    hasPrev = true;
    prevKernCp = ref.primary ? cp : 0;
    utf8SkipEmojiClusterTail(reinterpret_cast<const unsigned char**>(&text), clusterBase);
  }
}

uint8_t* GfxRenderer::getFrameBuffer() const { return frameBuffer; }

size_t GfxRenderer::getBufferSize() const { return frameBufferSize; }

// unused
// void GfxRenderer::grayscaleRevert() const { display.grayscaleRevert(); }

void GfxRenderer::displayGrayscaleBase(HalDisplay::RefreshMode fallback) const {
  absoluteGrayPlanes = false;
  display.displayGrayscaleBase(fallback, fadingFix);
}

bool GfxRenderer::displayGrayscaleBase(HalDisplay::GrayscaleMode mode, HalDisplay::RefreshMode fallback) const {
  absoluteGrayPlanes = false;
  if (!display.displayGrayscaleBase(mode, fallback, fadingFix)) return false;
  absoluteGrayPlanes = mode != HalDisplay::GrayscaleMode::Overlay;
  return true;
}

void GfxRenderer::preconditionGrayscale() const { display.preconditionGrayscale(); }

void GfxRenderer::preconditionGrayscale(int x, int y, int w, int h) const {
  if (w <= 0 || h <= 0) return;
  // Rotate the logical rect's opposite corners to physical panel coords; the
  // physical bbox stays axis-aligned for all four orientations.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x, y, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x + w - 1, y + h - 1, &bx, &by, panelWidth, panelHeight);
  int x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
  int y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= panelWidth) x1 = panelWidth - 1;
  if (y1 >= panelHeight) y1 = panelHeight - 1;
  if (x1 < x0 || y1 < y0) return;
  display.preconditionGrayscale(static_cast<uint16_t>(x0), static_cast<uint16_t>(y0),
                                static_cast<uint16_t>(x1 - x0 + 1), static_cast<uint16_t>(y1 - y0 + 1));
}

void GfxRenderer::copyGrayscaleLsbBuffers() const { display.copyGrayscaleLsbBuffers(frameBuffer); }

void GfxRenderer::copyGrayscaleMsbBuffers() const { display.copyGrayscaleMsbBuffers(frameBuffer); }

void GfxRenderer::displayGrayBuffer() const { displayGrayBuffer(fadingFix); }

void GfxRenderer::displayGrayBuffer(bool turnOffScreen) const {
  display.displayGrayBuffer(turnOffScreen);
  absoluteGrayPlanes = false;
}

void GfxRenderer::setRenderMode(RenderMode mode) {
  if (mode == BW && absoluteGrayPlanes) {
    display.cleanupGrayscaleBuffers(nullptr);  // cancel an unfinished absolute pass
    absoluteGrayPlanes = false;
  }
  renderMode = mode;
}

void GfxRenderer::writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const {
  // Guard the uint16_t casts below: a negative would wrap to a huge length.
  assert(yStart >= 0 && numRows > 0 && yStart <= static_cast<int>(panelHeight) - numRows);
  display.writeGrayscalePlaneStrip(lsbPlane, scratch, static_cast<uint16_t>(yStart), static_cast<uint16_t>(numRows));
}

bool GfxRenderer::supportsStripGrayscale() const { return grayscaleCapabilities().stripUploads; }

bool GfxRenderer::combinesGrayscaleBase() const {
  return grayscaleCapabilities().base == HalDisplay::GrayscaleBase::Combined;
}

void GfxRenderer::freeBwBufferChunks() {
  for (auto& bwBufferChunk : bwBufferChunks) {
    if (bwBufferChunk) {
      free(bwBufferChunk);
      bwBufferChunk = nullptr;
    }
  }
}

/**
 * This should be called before grayscale buffers are populated.
 * A `restoreBwBuffer` call should always follow the grayscale render if this method was called.
 * Uses chunked allocation to avoid needing 48KB of contiguous memory.
 * Returns true if buffer was stored successfully, false if allocation failed.
 */
bool GfxRenderer::storeBwBuffer() {
  if (!frameBuffer) return false;
  // Allocate and copy each chunk
  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    // Check if any chunks are already allocated
    if (bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! BW buffer chunk %zu already stored - this is likely a bug, freeing chunk", i);
      free(bwBufferChunks[i]);
      bwBufferChunks[i] = nullptr;
    }

    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    bwBufferChunks[i] = static_cast<uint8_t*>(malloc(chunkSize));

    if (!bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! Failed to allocate BW buffer chunk %zu (%zu bytes)", i, chunkSize);
      // Free previously allocated chunks
      freeBwBufferChunks();
      return false;
    }

    memcpy(bwBufferChunks[i], frameBuffer + offset, chunkSize);
  }

  LOG_DBG("GFX", "Stored BW buffer in %zu chunks (%zu bytes each)", bwBufferChunks.size(), BW_BUFFER_CHUNK_SIZE);
  return true;
}

/**
 * This can only be called if `storeBwBuffer` was called prior to the grayscale render.
 * It should be called to restore the BW buffer state after grayscale rendering is complete.
 * Uses chunked restoration to match chunked storage.
 */
void GfxRenderer::restoreBwBuffer(const bool resyncPanelBaseline) {
  // Check if all chunks are allocated
  bool missingChunks = false;
  for (const auto& bwBufferChunk : bwBufferChunks) {
    if (!bwBufferChunk) {
      missingChunks = true;
      break;
    }
  }

  if (missingChunks) {
    freeBwBufferChunks();
    return;
  }

  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    memcpy(frameBuffer + offset, bwBufferChunks[i], chunkSize);
  }

  if (resyncPanelBaseline) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }

  freeBwBufferChunks();
  LOG_DBG("GFX", "Restored and freed BW buffer chunks");
}

/**
 * Cleanup grayscale buffers using the current frame buffer.
 * Use this when BW buffer was re-rendered instead of stored/restored.
 */
void GfxRenderer::cleanupGrayscaleWithFrameBuffer() const {
  if (frameBuffer) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }
}

void GfxRenderer::getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const {
  // Board truth: the bezel insets live in the active profile (panel-native
  // portrait frame); this only rotates them into the current orientation.
  const BoardConfig::ViewableInsets& vi = BoardConfig::ACTIVE.viewableInsets;
  switch (orientation) {
    case Portrait:
      *outTop = vi.top;
      *outRight = vi.right;
      *outBottom = vi.bottom;
      *outLeft = vi.left;
      break;
    case LandscapeClockwise:
      *outTop = vi.left;
      *outRight = vi.top;
      *outBottom = vi.right;
      *outLeft = vi.bottom;
      break;
    case PortraitInverted:
      *outTop = vi.bottom;
      *outRight = vi.left;
      *outBottom = vi.top;
      *outLeft = vi.right;
      break;
    case LandscapeCounterClockwise:
      *outTop = vi.right;
      *outRight = vi.bottom;
      *outBottom = vi.left;
      *outLeft = vi.top;
      break;
  }
}
