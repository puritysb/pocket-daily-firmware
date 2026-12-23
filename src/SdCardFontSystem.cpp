#include "SdCardFontSystem.h"

#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SfntPrefix.h>
#include <TtfEpdFont.h>
#include <esp_heap_caps.h>

#include <cstring>
#include <iterator>

#include "CrossPointSettings.h"
#include "FontScale.h"
#include "ReaderFontSizes.h"
#include "fontIds.h"

namespace {

#if CROSSPOINT_VECTOR_FONTS
// Stable, non-zero renderer font id for a vector family at a size (FNV-1a of
// name + size). 0 is the "not found" sentinel, so bump collisions to 1.
int computeTtfFontId(const char* familyName, uint8_t pointSize) {
  uint32_t hash = 2166136261u;
  for (const char* p = familyName; p && *p; ++p) {
    hash ^= static_cast<uint8_t>(*p);
    hash *= 16777619u;
  }
  hash ^= pointSize;
  hash *= 16777619u;
  hash ^= 0x54544600u;  // "TTF\0" salt to avoid colliding with cpfont ids
  const int id = static_cast<int>(hash);
  return id != 0 ? id : 1;
}
#endif  // CROSSPOINT_VECTOR_FONTS

}  // namespace

// Out-of-line ctor/dtor: TtfEpdFont is complete here, so unique_ptr<TtfEpdFont>
// can be constructed/destroyed. (Declared in the header where it is only
// forward-declared.)
SdCardFontSystem::SdCardFontSystem() = default;
SdCardFontSystem::~SdCardFontSystem() = default;

namespace {

// Point the reader font size at a size the given family actually ships, and
// persist the change so the settings UI and the loaded font never disagree.
// Guarded by the value-change check: a no-op snap must not write SPIFFS.
void snapFontPointSizeTo(const uint8_t availablePointSize) {
  if (availablePointSize == 0 || availablePointSize == SETTINGS.fontPointSize) return;
  LOG_DBG("SDFS", "Font size %u unavailable, snapping to %u", SETTINGS.fontPointSize, availablePointSize);
  SETTINGS.fontPointSize = availablePointSize;
  SETTINGS.saveToFile();
}

// Built-in UI fonts and their physical point sizes (at 150 DPI, matching the
// SD-font converter). Each is paired with a same-size SD fallback so UI text
// in scripts the built-ins lack (CJK, Greek, Cyrillic, ...) matches the
// surrounding Latin. See SdCardFontSystem::setupUiFallbacks.
struct UiFontSize {
  int fontId;
  uint8_t pointSize;
};
constexpr UiFontSize kUiFontSizes[] = {
    {SMALL_FONT_ID, 8},
    {UI_10_FONT_ID, 10},
    {UI_12_FONT_ID, 12},
};

}  // namespace

void SdCardFontSystem::begin(GfxRenderer& renderer) {
  registry_.discover();
  renderer_ = &renderer;
  renderer.setFallbackFontProvider(&SdCardFontSystem::provideFallback, this, &SdCardFontSystem::provideWorldFallback);
  publishFallbackLayoutKey();

  // Register this system as the SD font ID resolver in settings.
  // Uses a static trampoline since CrossPointSettings stores a plain function pointer.
  SETTINGS.sdFontIdResolver = [](void* ctx, const char* familyName, uint8_t pointSize) -> int {
    return static_cast<SdCardFontSystem*>(ctx)->resolveFontId(familyName, pointSize);
  };
  SETTINGS.sdFontResolverCtx = this;

  // If user has a saved SD font selection, load it
  if (SETTINGS.sdFontFamilyName[0] != '\0') {
    const auto* family = registry_.findFamily(SETTINGS.sdFontFamilyName);
    if (family) {
#if CROSSPOINT_VECTOR_FONTS
      if (family->vector) {
        // Vector (.ttf/.otf) families load through the FreeInkFont path; the
        // .cpfont manager below rejects them ("Invalid magic bytes") and would
        // wipe the user's selection on every boot. loadTtfFamily keeps the
        // selection on transient failures and registers UI fallbacks itself.
        loadTtfFamily(*family, renderer, /*registryWasDirty=*/false);
      } else
#endif
          if (manager_.loadFamily(*family, renderer, SETTINGS.fontPointSize)) {
        snapFontPointSizeTo(manager_.currentPointSize());
        setupUiFallbacks(renderer);
        LOG_DBG("SDFS", "Loaded SD card font family: %s", SETTINGS.sdFontFamilyName);
      } else {
        LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", SETTINGS.sdFontFamilyName);
        SETTINGS.clearSdFontFamily();
      }
    } else {
      LOG_DBG("SDFS", "SD font family not found on card: %s (clearing)", SETTINGS.sdFontFamilyName);
      SETTINGS.clearSdFontFamily();
    }
  }

  LOG_DBG("SDFS", "SD font system ready (%d families discovered)", registry_.getFamilyCount());
}

void SdCardFontSystem::ensureLoaded(GfxRenderer& renderer) {
  // If the web server (or another task) installed/deleted fonts, re-discover.
  // Track whether we just re-discovered so we can force a reload below even
  // when the wanted family/size still maps to the same point size — the file
  // contents on disk may have changed (e.g. user re-uploaded a new build).
  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty — re-discovering fonts");
    rediscover();
  }
  setFallbackEnabled(true);

  const char* wantedFamily = SETTINGS.sdFontFamilyName;

#if CROSSPOINT_VECTOR_FONTS
  // Vector (.ttf/.otf) family selected: route through the FreeInkFont path and
  // drop any pre-rasterized (.cpfont) font that was loaded.
  if (wantedFamily[0] != '\0') {
    const auto* wantedFam = registry_.findFamily(wantedFamily);
    if (wantedFam && wantedFam->vector) {
      if (!manager_.currentFamilyName().empty()) manager_.unloadAll(renderer);
      loadTtfFamily(*wantedFam, renderer, registryWasDirty);
      return;
    }
  }
  // Not on a vector family — ensure any previously-loaded TTF font is released
  // before the pre-rasterized/built-in path below takes over.
  if (!ttfFamily_.empty()) unloadTtf(renderer);
#endif

  const std::string& currentFamily = manager_.currentFamilyName();

  if (wantedFamily[0] == '\0') {
    if (!currentFamily.empty()) {
      manager_.unloadAll(renderer);
    }
    // Back on a built-in family, which exists only at BUILTIN_READER_POINT_SIZES:
    // a size inherited from an SD family has to come back into that set.
    snapFontPointSizeTo(snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES),
                                               SETTINGS.fontPointSize));
    return;
  }

  // Reload if family changed OR if the user-selected size maps to a
  // different file than what's currently loaded OR if the registry was
  // just rediscovered (file may have been replaced on disk).
  bool familyMatches = (currentFamily == wantedFamily);
  if (familyMatches) {
    const auto* family = registry_.findFamily(wantedFamily);
    if (!family) {
      LOG_DBG("SDFS", "SD font family disappeared: %s (clearing)", wantedFamily);
      manager_.unloadAll(renderer);
      SETTINGS.clearSdFontFamily();
      return;
    }
    const auto* selected = family->findNearestSize(SETTINGS.fontPointSize);
    const uint8_t wantedPt = selected ? selected->pointSize : 0;
    // Snap before the early return: the wanted size can already be loaded while
    // the setting still names a size this family does not ship.
    snapFontPointSizeTo(wantedPt);
    if (!registryWasDirty && wantedPt == manager_.currentPointSize() &&
        manager_.loadMode() == SdCardFont::LoadMode::Cached)
      return;
    LOG_DBG("SDFS", "Reloading %s: size %u -> %u%s", wantedFamily, manager_.currentPointSize(), wantedPt,
            registryWasDirty ? " [registry dirty]" : "");
  }

  if (!currentFamily.empty()) {
    manager_.unloadAll(renderer);
  }

  const auto* family = registry_.findFamily(wantedFamily);
  if (family) {
    if (manager_.loadFamily(*family, renderer, SETTINGS.fontPointSize)) {
      snapFontPointSizeTo(manager_.currentPointSize());
      setupUiFallbacks(renderer);
      LOG_DBG("SDFS", "Loaded SD font family: %s", wantedFamily);
    } else {
      LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", wantedFamily);
      SETTINGS.clearSdFontFamily();
    }
  } else {
    LOG_DBG("SDFS", "SD font family not found: %s (clearing)", wantedFamily);
    SETTINGS.clearSdFontFamily();
  }
}

void SdCardFontSystem::setupUiFallbacks(GfxRenderer& renderer) {
  // C3 uses the product's single resident UI family; extra size caches would
  // compete with Wi-Fi. Keep upstream multi-size fallbacks on PSRAM boards.
  if (!HalMemory::getPsramHeap().totalBytes) return;
  const std::string& familyName = manager_.currentFamilyName();
  if (familyName.empty()) return;  // no SD family loaded — nothing to fall back to

  const auto* family = registry_.findFamily(familyName);
  if (!family) return;

  // Probe the already-loaded reader-size font before paying for the UI sizes:
  // resolveTextFontId only redirects on codepoints the built-in UI fonts lack,
  // so a family with no coverage beyond theirs can never act as a fallback and
  // its UI sizes would be dead weight in RAM.
  const auto readerIt = renderer.getFontMap().find(manager_.getFontId(familyName));
  if (readerIt == renderer.getFontMap().end()) return;
  // One representative codepoint per script the built-in fonts may lack:
  // Han, Hiragana, Katakana, Hangul, Greek, Cyrillic, Hebrew, Arabic, Thai,
  // Devanagari.
  static constexpr uint32_t kFallbackProbes[] = {0x4E00, 0x3042, 0x30A2, 0xAC00, 0x03B1,
                                                 0x0430, 0x05D0, 0x0627, 0x0E01, 0x0905};
  bool hasFallbackScript = false;
  for (const uint32_t cp : kFallbackProbes) {
    if (readerIt->second.hasCodepoint(cp)) {
      hasFallbackScript = true;
      break;
    }
  }
  if (!hasFallbackScript) {
    LOG_DBG("SDFS", "%s has no fallback-script coverage - skipping UI fallback sizes", familyName.c_str());
    return;
  }

  for (const auto& ui : kUiFontSizes) {
    const int sdFontId = manager_.loadFamilyExtraSize(*family, renderer, ui.pointSize);
    if (sdFontId != 0) {
      renderer.setFallbackFont(ui.fontId, sdFontId);
    } else {
      LOG_DBG("SDFS", "No %u pt SD glyphs for UI fallback in %s", ui.pointSize, familyName.c_str());
    }
  }
}

int SdCardFontSystem::resolveFontId(const char* familyName, uint8_t /*pointSize*/) const {
#if CROSSPOINT_VECTOR_FONTS
  // A loaded vector (.ttf) family answers first — it isn't in the .cpfont manager.
  if (ttfFontId_ != 0 && familyName && ttfFamily_ == familyName) return ttfFontId_;
#endif
  // The manager holds exactly one reader-size font, already selected for
  // SETTINGS.fontPointSize, so the size argument is implicit — always return
  // that font's ID. ensureLoaded() must have run for the current settings first.
  return manager_.getFontId(familyName);
}

#if CROSSPOINT_VECTOR_FONTS

void SdCardFontSystem::freeTtfSources() {
  for (auto& s : ttfSources_) {
    s.bytes.clear();
    freeink::font::PsramVector<uint8_t>().swap(s.bytes);  // actually release
    if (s.file) s.file.close();
    s.streamed = false;
    s.size = 0;
    s.present = false;
  }
}

void SdCardFontSystem::unloadTtf(GfxRenderer& renderer) {
  if (ttfFamily_.empty() && ttfFontId_ == 0 && ttfUiIds_.empty()) return;
  // UI-size fallbacks first (they borrow ttfSources_).
  for (const int id : ttfUiIds_) {
    renderer.unregisterTtfFont(id);
    renderer.removeFont(id);
  }
  ttfUiIds_.clear();
  ttfUi_.clear();
  renderer.clearFallbackFonts();
  if (ttfFontId_ != 0) {
    renderer.unregisterTtfFont(ttfFontId_);
    renderer.removeFont(ttfFontId_);  // drop from the renderer's fontMap
  }
  ttf_.reset();  // frees the FT faces first (they read ttfSources_)
  freeTtfSources();
  ttfFamily_.clear();
  ttfFontId_ = 0;
  ttfPointSize_ = 0;
}

bool SdCardFontSystem::openTtfSource(const uint8_t style, const std::string& path) {
  if (style >= 4) return false;
  // Small fonts are read fully into RAM (fastest, fewest SD reads; PSRAM when
  // present). Large fonts (e.g. multi-MB variable/CJK) STREAM from SD so the
  // whole file never sits in RAM — the handle is kept open for the font's life.
  // PSRAM boards only (this whole path is vector-font gated), so size the
  // resident cap for the 8MB parts: a 4.5MB variable font held resident gets
  // GPOS kerning (streamed faces skip it, and GPOS-only fonts like
  // Merriweather VF lose ALL kerning when streamed) and skips per-glyph SD
  // reads. The heap gate below still falls back to streaming when PSRAM
  // can't fund the buffer.
  static constexpr size_t kResidentMax = 6 * 1024 * 1024;
  // Working headroom that must remain in internal DRAM after a resident load
  // (FreeType face setup, glyph caches, and the rest of the system).
  static constexpr size_t kInternalHeadroom = 96 * 1024;
  HalFile f = Storage.open(path.c_str());
  if (!f) {
    LOG_ERR("SDFS", "Failed to open TTF: %s", path.c_str());
    return false;
  }
  const size_t len = f.size();
  if (len == 0) {
    LOG_ERR("SDFS", "Empty TTF: %s", path.c_str());
    f.close();
    return false;
  }
  TtfSource& s = ttfSources_[style];
  // A resident buffer lands in PSRAM when fiFontMalloc can place it there;
  // otherwise it competes with everything else in internal DRAM. PsramAlloc
  // aborts on OOM, so this gate is load-bearing on no-PSRAM boards (X4/C3):
  // fall back to streaming instead of attempting an allocation that can fail.
  bool resident = len <= kResidentMax;
  if (resident && heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < len) {
    const size_t internalFree = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (internalFree < len + kInternalHeadroom) {
      LOG_DBG("SDFS", "TTF %s (%u KB) too large for DRAM (largest block %u KB), streaming", path.c_str(),
              static_cast<unsigned>(len / 1024), static_cast<unsigned>(internalFree / 1024));
      resident = false;
    }
  }
  if (resident) {
    s.bytes.resize(len);
    const int got = f.read(s.bytes.data(), len);
    f.close();
    if (static_cast<size_t>(got) != len) {
      LOG_ERR("SDFS", "Short read on TTF %s (%d/%u)", path.c_str(), got, static_cast<unsigned>(len));
      s.bytes.clear();
      return false;
    }
    s.streamed = false;
  } else {
    s.file = std::move(f);  // kept open; prefixRead() reads it on demand
    s.streamed = true;
    // Cache the font's lookup and metric tables (cmap, loca, hmtx) in PSRAM so a
    // glyph fault needs fewer scattered SD seeks. The table directory gives the
    // size to keep, capped at 1 MB; most fonts need far less.
    // Gated per source so a small-PSRAM board takes what fits.
    static constexpr size_t kStreamPrefix = 1024 * 1024;
    const size_t prefix = sfntPrefix::computeTtfPrefixBytes(s.file, len, kStreamPrefix);
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > prefix + 256 * 1024) {
      s.bytes.resize(prefix);
      if (s.file.seek(0) && static_cast<size_t>(s.file.read(s.bytes.data(), prefix)) == prefix) {
        LOG_DBG("SDFS", "Cached %u KB TTF prefix in PSRAM", static_cast<unsigned>(prefix / 1024));
      } else {
        s.bytes.clear();  // fall back to pure streaming
      }
    }
    LOG_DBG("SDFS", "Streaming TTF %s (%u KB) from SD", path.c_str(), static_cast<unsigned>(len / 1024));
  }
  s.size = static_cast<unsigned long>(len);
  s.present = true;
  return true;
}

// Streamed-source read: serve from the PSRAM prefix cache when the range is
// there, hit SD only for the tail (glyf outlines). A read straddling the
// boundary splits across both.
unsigned long SdCardFontSystem::prefixRead(void* ctx, const unsigned long offset, unsigned char* buffer,
                                           const unsigned long count) {
  auto* s = static_cast<TtfSource*>(ctx);
  const unsigned long cached = s->bytes.size();
  if (offset < cached) {
    const unsigned long fromCache = (offset + count <= cached) ? count : cached - offset;
    if (count == 0) return 0;  // seek probe
    memcpy(buffer, s->bytes.data() + offset, fromCache);
    if (fromCache == count) return count;
    return fromCache +
           SdCardFontRegistry::halFileRead(&s->file, offset + fromCache, buffer + fromCache, count - fromCache);
  }
  return SdCardFontRegistry::halFileRead(&s->file, offset, buffer, count);
}

void SdCardFontSystem::addTtfSources(TtfEpdFont& font) {
  for (uint8_t st = 0; st < 4; ++st) {
    TtfSource& s = ttfSources_[st];
    if (!s.present) continue;
    if (s.streamed) {
      font.addStreamSource(st, &SdCardFontSystem::prefixRead, &s, s.size);
    } else {
      font.addResidentSource(st, s.bytes.data(), static_cast<uint32_t>(s.bytes.size()));
    }
  }
}

void SdCardFontSystem::setupTtfUiFallbacks(GfxRenderer& renderer) {
  if (ttfFamily_.empty()) return;
  // Small caches: UI strings (titles/rows) are short. Each UI family is 4-style
  // but LAZY, so only the regular face is ever built for UI text — the bold/
  // italic faces cost nothing. All faces share the reader's sources (streamed
  // handles or resident bytes), so no extra copy of any font file.
  // Each fallback instance carries its own FreeType face and lazy glyph
  // arena. Without PSRAM those compete with the reader's section build for
  // internal DRAM, and the build must win: below this floor, skip the
  // fallback (built-in bitmap UI fonts keep covering Latin UI text).
  static constexpr size_t kUiFallbackMinInternalHeap = 160 * 1024;
  for (const auto& ui : kUiFontSizes) {
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) == 0) {
      const size_t internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (internalFree < kUiFallbackMinInternalHeap) {
        LOG_DBG("SDFS", "Skipping TTF UI fallback @%upt (%u KB internal free)", ui.pointSize,
                static_cast<unsigned>(internalFree / 1024));
        continue;
      }
    }
    auto f = makeUniqueNoThrow<TtfEpdFont>();
    if (!f) {
      LOG_ERR("SDFS", "OOM: TtfEpdFont for UI fallback @%upt", ui.pointSize);
      continue;  // built-in bitmap UI fonts keep covering this size
    }
    addTtfSources(*f);
    const bool ok = f->load(ui.pointSize, /*twoBit=*/true, /*glyphCacheBytes=*/16 * 1024, /*maxGlyphs=*/384);
    if (!ok) continue;
    LOG_DBG("SDFS", "TTF UI fallback @%upt loaded (heap free %u)", ui.pointSize, (unsigned)ESP.getFreeHeap());
    // Distinct id from the reader-size font: a UI size can equal the reader size
    // (e.g. both 12pt), which would collide on computeTtfFontId and be dropped
    // as a duplicate. Salt the UI family name to separate the id spaces.
    const int id = computeTtfFontId((ttfFamily_ + "\x01ui").c_str(), ui.pointSize);
    renderer.insertFont(id, f->family());
    renderer.registerTtfFont(id, f.get());
    renderer.setFallbackFont(ui.fontId, id);
    ttfUiIds_.push_back(id);
    ttfUi_.push_back(std::move(f));
  }
}

void SdCardFontSystem::loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                     const bool registryWasDirty) {
  // Keep sizes inherited from other families within the selectable vector range.
  snapFontPointSizeTo(
      snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), SETTINGS.fontPointSize));
  const uint8_t size = SETTINGS.fontPointSize;

  // Already loaded, same family + size, and disk unchanged → nothing to do.
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name && ttfPointSize_ == size) return;

  // Reader-face glyph-cache budget (used by both the resize fast path and the
  // full load below): the default 32 KB holds ~90 CJK glyphs, but a CJK page
  // uses 300+, so the cache flush-cycles mid-page and every page turn
  // re-rasterizes the whole page through streamed SD reads (multi-second
  // turns). The arenas are PSRAM-backed (FontPsram); 1 MB / 4096 glyphs holds
  // a whole Japanese novel's working set (~3000 unique kanji+kana at ~350 B
  // each), so the flush-everything ceiling is never hit and warm page turns
  // are pure cache hits. Without PSRAM keep the internal-DRAM-safe default.
  const bool havePsram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > 0;
  const size_t cacheBytes = havePsram ? 1024 * 1024 : 32 * 1024;
  const uint16_t maxGlyphs = havePsram ? 4096 : 768;

  // Same family, only the reader size changed (size preview): the open style
  // sources and the size-independent UI fallbacks don't need rebuilding — just
  // re-drive the reader face at the new size, reusing the already-open files
  // instead of reopening all four and rebuilding every UI fallback.
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name) {
    renderer.unregisterTtfFont(ttfFontId_);
    renderer.removeFont(ttfFontId_);
    if (ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs)) {
      ttf_->build(" ");
      ttfFontId_ = computeTtfFontId(family.name.c_str(), size);
      renderer.insertFont(ttfFontId_, ttf_->family());
      renderer.registerTtfFont(ttfFontId_, ttf_.get());
      ttfPointSize_ = size;
      return;
    }
    // Resize failed: fall through to a clean full reload.
  }

  unloadTtf(renderer);

  if (family.files.empty()) {
    LOG_ERR("SDFS", "Vector family %s has no file", family.name.c_str());
    SETTINGS.clearSdFontFamily();
    return;
  }

  // Open each style source the family ships (0=regular, 1=bold, 2=italic,
  // 3=bold-italic). A single-file family (loose .ttf, or a folder with one file)
  // supplies only regular; TtfEpdFont then derives bold/italic from the wght axis
  // or an oblique shear. Extra files upgrade those styles to the real designs.
  for (const auto& file : family.files) {
    const uint8_t role = file.style < 4 ? file.style : 0;
    if (ttfSources_[role].present) continue;  // registry already deduped by role
    openTtfSource(role, file.path);
  }
  if (!ttfSources_[0].present) {
    // Possibly a transient SD read failure: keep the user's selection so the
    // next ensureLoaded() retries; this session falls back to the built-in.
    LOG_ERR("SDFS", "Vector family %s: regular file failed to open (keeping selection)", family.name.c_str());
    freeTtfSources();
    return;
  }

  ttf_ = makeUniqueNoThrow<TtfEpdFont>();
  if (!ttf_) {
    // Transient OOM: keep the user's selection (unlike a parse failure) so the
    // next ensureLoaded() can retry once heap pressure passes.
    LOG_ERR("SDFS", "OOM: TtfEpdFont for %s", family.name.c_str());
    freeTtfSources();
    return;
  }
  addTtfSources(*ttf_);
  const bool ok = ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs);
  if (!ok) {
    // init failure is ambiguous (corrupt font vs. transient OOM inside
    // FreeType): keep the selection and retry next ensureLoaded() rather than
    // silently reverting the user to the built-in font. A genuinely broken
    // font costs one failed load per reader entry, visible in the log.
    LOG_ERR("SDFS", "FreeInkFont could not parse %s (keeping selection)", family.name.c_str());
    ttf_.reset();
    freeTtfSources();
    return;
  }
  // Seed the regular face's glyph cache; other styles + glyphs fault on demand.
  ttf_->build(" ");

  ttfFontId_ = computeTtfFontId(family.name.c_str(), size);
  renderer.insertFont(ttfFontId_, ttf_->family());
  renderer.registerTtfFont(ttfFontId_, ttf_.get());
  ttfFamily_ = family.name;
  ttfPointSize_ = size;
  LOG_DBG("SDFS", "Reader TTF face loaded (heap free %u, max block %u)", (unsigned)ESP.getFreeHeap(),
          (unsigned)ESP.getMaxAllocHeap());
  setupTtfUiFallbacks(renderer);  // CJK/script UI fallback at the built-in UI sizes
  LOG_DBG("SDFS", "Loaded TTF font: %s @ %upt (id %d)", family.name.c_str(), size, ttfFontId_);
}

#endif  // CROSSPOINT_VECTOR_FONTS
void SdCardFontSystem::releaseLoaded(GfxRenderer& renderer) {
  setFallbackEnabled(false);
  if (!manager_.currentFamilyName().empty()) {
    LOG_DBG("SDFS", "Releasing loaded SD font family: %s", manager_.currentFamilyName().c_str());
    manager_.unloadAll(renderer);
  }
}

int SdCardFontSystem::ensureUiFamilyLoaded(GfxRenderer& renderer, const char* familyName, SdCardFont::LoadMode mode,
                                           void (*progress)()) {
  if (!familyName || !familyName[0]) return 0;

  refreshIfDirty();
  worldFallback_.reset();
  worldReaderFallbackEnabled_ = false;
  // Live network-mode views use BoundedUI and must not pull in a second font.
  setFallbackEnabled(mode == SdCardFont::LoadMode::Cached);

  static constexpr uint8_t uiFontSizeEnum = 12;
  const auto* family = registry_.findFamily(familyName);
  if (!family) return 0;

  const auto* selected = family->findNearestSize(uiFontSizeEnum);
  const uint8_t wantedPt = selected ? selected->pointSize : 0;
  if (manager_.currentFamilyName() == familyName && manager_.currentPointSize() == wantedPt &&
      manager_.loadMode() == mode && (mode != SdCardFont::LoadMode::BoundedUI || !manager_.boundedReadFailed())) {
    return manager_.getFontId(familyName);
  }

  if (!manager_.currentFamilyName().empty()) {
    manager_.unloadAll(renderer);
  }

  if (!manager_.loadFamily(*family, renderer, uiFontSizeEnum, mode, progress)) {
    LOG_ERR("SDFS", "Failed to load UI SD font family: %s", familyName);
    return 0;
  }
  return manager_.getFontId(familyName);
}

bool SdCardFontSystem::ensureLibraryUiFont(GfxRenderer& renderer) {
  // The existing manager owns one bounded family, not a second glyph cache.
  // Network BoundedUI callers remain disabled; only Library opts in to using
  // this family for glyphs missing from the built-in UI fonts.
  const int fontId = ensureUiFamilyLoaded(renderer, "PocketSansWorld", SdCardFont::LoadMode::BoundedUI);
  if (!boundedUiFontReady(fontId)) {
    releaseLoaded(renderer);
    LOG_ERR("SDFS", "Library UI font unavailable");
    return false;
  }
  fallbackMode_ = FallbackMode::UiFamily;
  return true;
}

uint32_t SdCardFontSystem::beginReaderOverlayUiFont(GfxRenderer& renderer) {
  if (renderer_ != &renderer) return 0;
  if (fallbackMode_ == FallbackMode::ReaderOverlay) {
    if (!fallback_ || fallback_->boundedReadFailed() || readerOverlayOwners_ == UINT8_MAX) return 0;
    ++readerOverlayOwners_;
    return readerOverlayGeneration_;
  }
  // Network/Library ownership is not a reader-child scope. Never override it.
  if (fallbackMode_ != FallbackMode::Symbols) return 0;
  const auto* family = registry_.findFamily("PocketSansWorld");
  const auto* selected = family ? family->findNearestSize(12) : nullptr;
  if (!selected || selected->pointSize != 12) return 0;

  // Reuse the existing owned fallback slot, not the reader manager. The
  // bounded face has no full interval/advance/page cache: its existing read
  // state is <=2816 B (HAL handles excluded), and 8 bitmap slots cap at 256 B.
  // Allocate once per overlay lifetime; Symbols and World never coexist here.
  dropFallback();
  worldFallback_.reset();
  fallbackUnavailable_ = false;
  auto font = makeUniqueNoThrow<SdCardFont>();
  if (!font || !font->load(selected->path.c_str(), SdCardFont::LoadMode::BoundedUI)) {
    LOG_ERR("SDFS", "Reader UI bounded font unavailable");
    return 0;  // still Symbols; its lazy load may retry after this scope
  }
  fallback_ = font.release();
  fallbackPointSize_ = 12;
  if (++readerOverlayGeneration_ == 0) ++readerOverlayGeneration_;
  readerOverlayOwners_ = 1;
  fallbackMode_ = FallbackMode::ReaderOverlay;
  return readerOverlayGeneration_;
}

void SdCardFontSystem::endReaderOverlayUiFont(const uint32_t owner) {
  if (!owner || owner != readerOverlayGeneration_ || fallbackMode_ != FallbackMode::ReaderOverlay ||
      readerOverlayOwners_ == 0)
    return;
  if (--readerOverlayOwners_ != 0) return;
  setFallbackEnabled(true);  // drops the bounded face before Symbols resumes
}

int SdCardFontSystem::ensureAutomaticReaderFontLoaded(GfxRenderer& renderer, bool korean, const char* scriptFamily) {
  const char* automaticFamily = "PocketSansWorld";

  refreshIfDirty();
  setFallbackEnabled(true);
  // An SD family the user chose (an Arabic or Thai face, a Korean serif) wins,
  // as in stock. The world face only stands in for the Latin-only built-ins.
  const char* chosen = SETTINGS.sdFontFamilyName;
  if (!chosen[0] && scriptFamily && registry_.findFamily(scriptFamily)) automaticFamily = scriptFamily;
  if (!chosen[0] && korean) {
    if (registry_.findFamily("PocketGothic"))
      automaticFamily = "PocketGothic";
    else if (registry_.findFamily("PocketHangul"))
      automaticFamily = "PocketHangul";
  }
  const auto* family = registry_.findFamily(automaticFamily);
  if (!family || (chosen[0] != '\0' && std::strcmp(chosen, automaticFamily) != 0 && registry_.findFamily(chosen))) {
    ensureLoaded(renderer);
    // A temporary SD or allocation failure applies only to this render. Keep
    // per-glyph misses cheap, but let the next page reopen a healthy face.
    if (worldFallback_ && worldFallback_->boundedReadFailed()) worldFallback_.reset();
    worldFallbackUnavailable_ = false;
    worldReaderFallbackEnabled_ = family && SETTINGS.sdFontFamilyName[0];
    return SETTINGS.getReaderFontId();
  }

  worldReaderFallbackEnabled_ = std::strcmp(automaticFamily, "PocketSansWorld") != 0;
  if (!worldReaderFallbackEnabled_ || (worldFallback_ && worldFallback_->boundedReadFailed())) worldFallback_.reset();
  worldFallbackUnavailable_ = false;
  const uint8_t sizeEnum = SETTINGS.fontPointSize;
  const auto* selected = family->findNearestSize(sizeEnum);
  const uint8_t wantedPt = selected ? selected->pointSize : 0;
  const auto readerFontId = [&] {
    const int id = manager_.getFontId(automaticFamily);
    return renderer.readerFontAtScale(id, fontScale::ratio(sizeEnum, wantedPt));
  };
  if (manager_.currentFamilyName() == automaticFamily && manager_.currentPointSize() == wantedPt &&
      manager_.loadMode() == SdCardFont::LoadMode::Cached) {
    return readerFontId();
  }

  if (!manager_.currentFamilyName().empty()) {
    manager_.unloadAll(renderer);
  }
  if (!manager_.loadFamily(*family, renderer, sizeEnum)) {
    LOG_ERR("SDFS", "Failed to load automatic reader font: %s", automaticFamily);
    ensureLoaded(renderer);
    return SETTINGS.getReaderFontId();
  }

  LOG_DBG("SDFS", "Loaded automatic reader font: %s", automaticFamily);
  return readerFontId();
}

int SdCardFontSystem::currentLoadedFontId() const {
  const std::string& name = manager_.currentFamilyName();
  if (name.empty()) return 0;
  return manager_.getFontId(name);
}

// --- Glyph fallback font ---

SdCardFont* SdCardFontSystem::provideFallback(void* context, const bool load) {
  return static_cast<SdCardFontSystem*>(context)->fallbackFont(load);
}

SdCardFont* SdCardFontSystem::provideWorldFallback(void* context, const bool load) {
  return static_cast<SdCardFontSystem*>(context)->worldFallbackFont(load);
}

SdCardFont* SdCardFontSystem::worldFallbackFont(const bool load) {
  static constexpr char familyName[] = "PocketSansWorld";
  if (!load) return worldFallback_.get();
  if (fallbackMode_ != FallbackMode::Symbols || !worldReaderFallbackEnabled_) return nullptr;
  if (worldFallback_ || worldFallbackUnavailable_) return worldFallback_.get();

  const auto* family = registry_.findFamily(familyName);
  const auto* file = family ? family->findNearestSize(manager_.currentPointSize()) : nullptr;
  if (!file) {
    worldFallbackUnavailable_ = true;
    return nullptr;
  }
  auto font = makeUniqueNoThrow<SdCardFont>();
  // A busy chapter can leave too little contiguous RAM for the interval
  // tables. The bounded face reads those intervals from SD on demand.
  if (!font || (!font->load(file->path.c_str(), SdCardFont::LoadMode::Cached) &&
                !font->load(file->path.c_str(), SdCardFont::LoadMode::BoundedUI))) {
    worldFallbackUnavailable_ = true;
    LOG_ERR("SDFS", "World fallback unavailable for this render");
    return nullptr;
  }
  worldFallback_ = std::move(font);
  return worldFallback_.get();
}

SdCardFont* SdCardFontSystem::fallbackFont(const bool load) {
  switch (fallbackMode_) {
    case FallbackMode::Disabled:
      return nullptr;
    case FallbackMode::UiFamily: {
      // Borrow only while the manager owns this bounded font. Every normal
      // family switch disables this mode before unloading its registered face.
      const int fontId = currentLoadedFontId();
      if (!renderer_ || !boundedUiFontReady(fontId)) return nullptr;
      const auto it = renderer_->getSdCardFonts().find(fontId);
      return it == renderer_->getSdCardFonts().end() ? nullptr : it->second;
    }
    case FallbackMode::ReaderOverlay:
      return fallback_ && !fallback_->boundedReadFailed() ? fallback_ : nullptr;
    case FallbackMode::Symbols:
      break;
  }
  if (!load) return fallback_;
  if (fallbackUnavailable_) return fallback_;

  const auto* family = registry_.fallbackFamily();
  if (!family) {
    fallbackUnavailable_ = true;  // not installed: remember, no SD access per miss
    return nullptr;
  }
  // Match the resident reader font's pixel size when one is loaded (packs may
  // ship a single size); otherwise follow the reader size setting.
  const SdCardFontFileInfo* selected = nullptr;
  const uint8_t primaryPt = manager_.currentPointSize();
  if (primaryPt != 0) {
    uint8_t bestDelta = 255;
    for (const auto& file : family->files) {
      const uint8_t delta = file.pointSize > primaryPt ? file.pointSize - primaryPt : primaryPt - file.pointSize;
      if (!selected || delta < bestDelta) {
        selected = &file;
        bestDelta = delta;
      }
    }
  } else {
    selected = family->findNearestSize(SETTINGS.fontPointSize);
  }
  if (!selected) {
    fallbackUnavailable_ = true;
    return nullptr;
  }
  if (fallback_ && fallbackPointSize_ == selected->pointSize) return fallback_;
  dropFallback();

  auto* font = new (std::nothrow) SdCardFont();
  if (!font) {
    LOG_ERR("SDFS", "Glyph fallback: out of memory");
    fallbackUnavailable_ = true;  // retried on the next enable, not per glyph
    return nullptr;
  }
  // Cached mode keeps the (small) interval table resident, so coverage checks
  // and negative lookups never touch the SD card.
  if (!font->load(selected->path.c_str(), SdCardFont::LoadMode::Cached)) {
    LOG_ERR("SDFS", "Glyph fallback: failed to load %s", selected->path.c_str());
    delete font;
    fallbackUnavailable_ = true;
    return nullptr;
  }
  fallback_ = font;
  fallbackPointSize_ = selected->pointSize;
  LOG_DBG("SDFS", "Glyph fallback loaded: %s", selected->path.c_str());
  return fallback_;
}

void SdCardFontSystem::setFallbackEnabled(const bool enabled) {
  const auto wanted = enabled ? FallbackMode::Symbols : FallbackMode::Disabled;
  if (!enabled) worldReaderFallbackEnabled_ = false;
  if (wanted == fallbackMode_) return;
  const bool endingOverlay = fallbackMode_ == FallbackMode::ReaderOverlay;
  fallbackMode_ = wanted;
  fallbackUnavailable_ = false;
  readerOverlayOwners_ = 0;
  if (!enabled || endingOverlay) {
    dropFallback();
    worldFallback_.reset();
    worldFallbackUnavailable_ = false;
  }
}

void SdCardFontSystem::dropFallback() {
  delete fallback_;
  fallback_ = nullptr;
  fallbackPointSize_ = 0;
}

void SdCardFontSystem::rediscover() {
  dropFallback();
  worldFallback_.reset();
  worldFallbackUnavailable_ = false;
  fallbackUnavailable_ = false;
  registry_.discover();
  publishFallbackLayoutKey();
}

// Section and TXT page caches mix this key into their font field: glyphs the
// fallback supplies change measured widths, so installing, removing or
// replacing the fallback family re-lays out cached books. FNV-1a over the
// discovered files' paths and point sizes (a rebuilt file under the same name
// is not detected); 0 when no fallback family is installed.
void SdCardFontSystem::publishFallbackLayoutKey() {
  if (!renderer_) return;
  uint32_t key = 0;
  for (const auto* family : {registry_.fallbackFamily(), registry_.findFamily("PocketSansWorld")}) {
    if (!family) continue;
    if (key == 0) key = 2166136261u;
    for (const auto& file : family->files) {
      for (const char c : file.path) {
        key ^= static_cast<uint8_t>(c);
        key *= 16777619u;
      }
      key ^= file.pointSize;
      key *= 16777619u;
    }
    if (key == 0) key = 1;
  }
  // World coverage now participates in advances beyond Hangul. Reflow existing book caches.
  renderer_->setGlyphLayoutKey(key ? (key ^ 0x574c4432u) : 0);
}
