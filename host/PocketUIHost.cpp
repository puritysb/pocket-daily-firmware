#include "PocketUIHost.h"

#include <Bitmap.h>
#include <GfxRenderer.h>
#include <SdCardFont.h>

#include <ctime>
#include <memory>
#include <mutex>
#include <new>
#include <span>

#include "HostHome.h"
#include "HostReaderLayout.h"
#include "pocket_daily/ContentCard.h"
#include "pocket_daily/ContentChecksum.h"
#include "pocket_daily/ContentImageRenderer.h"
#include "pocket_daily/ContentPageRenderer.h"
#include "pocket_daily/ContentTextLayout.h"
#include "util/PowerWakeCue.h"

using namespace PocketDaily::Content;
namespace {
constexpr size_t maxFontBytes = 64 * 1024 * 1024;
constexpr size_t maxImageBytes = 32784;
constexpr const char* fontPath = "/preview.cpfont";
constexpr const char* fallbackPath = "/fallback.cpfont";
// CrossPoint MiniBidi owns static line scratch. Keep its algorithm unchanged
// and serialize host rasterization even across independent C ABI contexts.
std::mutex renderMutex;
struct Bytes {
  const uint8_t* data;
  size_t size;
  ManifestSource source() {
    return {this, size, [](void* context, size_t offset, uint8_t* output, size_t count) {
              const auto& bytes = *static_cast<Bytes*>(context);
              if (offset > bytes.size || count > bytes.size - offset) return false;
              if (count) std::memcpy(output, bytes.data + offset, count);
              return true;
            }};
  }
};
// Validate bounded caller-owned chrome strings before firmware UTF-8 layout.
// Card text is validated by decodeContentCard instead.
bool chromeText(const char* text, size_t capacity) {
  const size_t length = strnlen(text, capacity);
  if (length == capacity) return false;
  for (size_t i = 0; i < length;) {
    uint32_t point = static_cast<uint8_t>(text[i++]);
    unsigned remaining = 0;
    uint32_t minimum = 0;
    if (point >= 0xC2 && point <= 0xDF) {
      point &= 0x1F;
      remaining = 1;
      minimum = 0x80;
    } else if (point >= 0xE0 && point <= 0xEF) {
      point &= 0x0F;
      remaining = 2;
      minimum = 0x800;
    } else if (point >= 0xF0 && point <= 0xF4) {
      point &= 7;
      remaining = 3;
      minimum = 0x10000;
    } else if (point >= 0x80) {
      return false;
    }
    if (remaining > length - i) return false;
    for (unsigned j = 0; j < remaining; ++j) {
      const uint8_t next = static_cast<uint8_t>(text[i++]);
      if ((next & 0xC0) != 0x80) return false;
      point = (point << 6) | (next & 0x3F);
    }
    if (point < minimum || point > 0x10FFFF || (point >= 0xD800 && point <= 0xDFFF) || point < 0x20 ||
        (point >= 0x7F && point <= 0x9F))
      return false;
  }
  return true;
}
}  // namespace

// Host heap only: owns bounded font bytes and one framebuffer. Neither these
// allocations nor the C ABI are compiled into firmware. Renderer is destroyed
// before its font, and the font before its backing bytes.
struct pdui_context {
  std::vector<uint8_t> fontBytes;
  std::vector<uint8_t> fallbackBytes;
  PocketUIHost::Asset assets[2];
  // BoundedUI, as live network-mode views load UI fonts. With a glyph-fallback
  // font the preview instead follows the reader's normal Home/Sleep screens:
  // the same font in Cached mode, which the fallback requires.
  SdCardFont font;
  std::unique_ptr<SdCardFont> cachedFont;
  std::unique_ptr<SdCardFont> fallback;
  HalDisplay panel;
  GfxRenderer renderer;
  PocketUIHost::UserCards cards;
  std::vector<uint8_t> recentCovers[4];
  std::vector<PocketUIHost::SyncCoverImage> syncCovers;
  PocketUIHost::HomeCoverImage homeCovers[5];
  void clearCoverBoxes() {
    for (auto& image : homeCovers) image.width = image.height = 0;
  }
  uint32_t interfaceRevision = 0;
  bool classicKeys = false;
  bool moreKey = false;
  uint32_t selectedHomeRow = 0, selectedCalendarDate = 0;
  uint8_t homeWidgets[PocketDaily::DailyProfile::HOME_WIDGET_CAP]{};
  uint8_t homeWidgetCount = 0;
  bool frameValid = false;
  SdCardFont* boundFont = nullptr;
  pdui_context(uint32_t width, uint32_t height, const uint8_t* bytes, size_t size)
      : fontBytes(bytes, bytes + size),
        assets{{fontPath, fontBytes}, {fallbackPath, {}}},
        panel(width, height),
        renderer(panel) {}
  std::span<const PocketUIHost::Asset> assetSpan() const { return {assets, fallback ? 2u : 1u}; }
  const SdCardFont& activeFont() const { return boundFont ? *boundFont : font; }
  void registerFont(SdCardFont& chosen) {
    boundFont = nullptr;  // map allocation failure must force a complete retry
    renderer.removeFont(1);
    renderer.insertFont(1, EpdFontFamily(chosen.getEpdFont(0), chosen.getEpdFont(1)));
    renderer.registerSdCardFont(1, &chosen);
    boundFont = &chosen;
  }
};

namespace {
SdCardFont* provideFallback(void* context, bool) { return static_cast<pdui_context*>(context)->fallback.get(); }
void selectFontMode(pdui_context& context, const bool exact) {
  auto& chosen = exact || !context.cachedFont ? context.font : *context.cachedFont;
  context.renderer.setFallbackFontProvider(nullptr, nullptr);
  context.renderer.clearFallbackCache();
  if (context.boundFont != &chosen) context.registerFont(chosen);
  if (!exact && context.fallback) context.renderer.setFallbackFontProvider(&provideFallback, &context);
}

}  // namespace

uint32_t pdui_abi_version() noexcept { return 1; }
int32_t pdui_create(uint32_t width, uint32_t height, uint32_t orientation, const uint8_t* font, size_t size,
                    pdui_context** output) noexcept {
  if (!output) return PDUI_INVALID_ARGUMENT;
  *output = nullptr;
  if (!width || width > 2048 || width % 8 || !height || height > 2048 || orientation > 3 || !font || !size ||
      size > maxFontBytes)
    return PDUI_INVALID_ARGUMENT;
  try {
    auto context = std::make_unique<pdui_context>(width, height, font, size);
    const PocketUIHost::AssetScope scope(context->assetSpan());
    if (!context->font.load(fontPath, SdCardFont::LoadMode::BoundedUI)) return PDUI_INVALID_FONT;
    context->renderer.begin();
    context->renderer.setOrientation(static_cast<GfxRenderer::Orientation>(orientation));
    context->registerFont(context->font);
    PocketUIHost::registerUiFonts(context->renderer);
    *output = context.release();
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}
void pdui_destroy(pdui_context* context) noexcept { delete context; }

int32_t pdui_set_fallback_font(pdui_context* context, const uint8_t* font, size_t size) noexcept {
  if (!context || (font == nullptr) != (size == 0) || size > maxFontBytes) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> renderLock(renderMutex);
    context->frameValid = false;
    if (!font) {
      context->renderer.setFallbackFontProvider(nullptr, nullptr);
      context->renderer.clearFallbackCache();
      context->registerFont(context->font);
      context->cachedFont.reset();
      context->fallback.reset();
      context->fallbackBytes.clear();
      context->assets[1] = {fallbackPath, {}};
      return PDUI_OK;
    }
    // Load both new fonts before touching the renderer, so a bad font keeps
    // the previous state intact.
    std::vector<uint8_t> bytes(font, font + size);
    const PocketUIHost::Asset staged[2]{{fontPath, context->fontBytes}, {fallbackPath, bytes}};
    const PocketUIHost::AssetScope scope({staged, 2});
    auto fallback = std::make_unique<SdCardFont>();
    if (!fallback->load(fallbackPath, SdCardFont::LoadMode::Cached)) return PDUI_INVALID_FONT;
    auto cached = context->cachedFont ? std::unique_ptr<SdCardFont>() : std::make_unique<SdCardFont>();
    if (cached && !cached->load(fontPath, SdCardFont::LoadMode::Cached)) return PDUI_INVALID_FONT;

    context->renderer.setFallbackFontProvider(nullptr, nullptr);
    context->renderer.clearFallbackCache();
    if (cached) {
      context->registerFont(*cached);
      context->cachedFont = std::move(cached);
    }
    // Moving the vector keeps its buffer, so the staged span stays valid.
    context->fallbackBytes = std::move(bytes);
    context->assets[1] = {fallbackPath, context->fallbackBytes};
    context->fallback = std::move(fallback);
    context->renderer.setFallbackFontProvider(&provideFallback, context);
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_render_content(pdui_context* context, const uint8_t* cardBytes, size_t cardSize, const uint8_t* imageBytes,
                            size_t imageSize, const pdui_content_options* options) noexcept {
  if (!context) return PDUI_INVALID_ARGUMENT;
  context->frameValid = false;
  if (!options || (cardBytes == nullptr) != (cardSize == 0) || (imageBytes == nullptr) != (imageSize == 0) ||
      imageSize > maxImageBytes || !chromeText(options->empty_title, sizeof(options->empty_title)) ||
      !chromeText(options->empty_message, sizeof(options->empty_message)))
    return PDUI_INVALID_ARGUMENT;
  for (const auto& label : options->labels)
    if (!chromeText(label, sizeof(label))) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> renderLock(renderMutex);
    const PocketUIHost::AssetScope scope(context->assetSpan());
    selectFontMode(*context, false);
    ContentCard card{};  // Host stack, not the device render-task stack.
    Bytes input{cardBytes, cardSize}, image{imageBytes, imageSize};
    if (cardBytes && decodeContentCard(input.source(), card) != CardResult::Ok) return PDUI_INVALID_CARD;
    if ((card.imagePath[0] != 0) != (imageSize != 0)) return PDUI_INVALID_IMAGE;
    ImageInfo imageInfo;
    if (imageSize && validateContentImage(image.source(), imageInfo) != ImageResult::Ok) return PDUI_INVALID_IMAGE;
    struct Text {
      const char* value;
      uint8_t styles;
    };
    const Text texts[]{{card.card.title, 2},        {card.card.question, 1},
                       {card.card.context, 1},      {options->empty_title, 3},
                       {options->empty_message, 3}, {options->labels[0], 3},
                       {options->labels[1], 3},     {options->labels[2], 3},
                       {options->labels[3], 3},     {"...", 3}};
    for (const auto& text : texts) {
      struct Check {
        GfxRenderer& renderer;
        uint8_t styles;
      } check{context->renderer, text.styles};
      if (!checkLayoutText(text.value, &check, [](void* value, const char* chunk) {
            auto& c = *static_cast<Check*>(value);
            // Coverage counts glyphs the fallback font supplies; without one,
            // every glyph must come from the preview font as before.
            if (c.renderer.ensureSdCardFontReady(1, chunk, c.styles) != 0) return false;
            const int missed = c.renderer.prewarmSdCardFont(1, chunk, c.styles);
            if (c.renderer.fallbackFont(false) == nullptr) return missed == 0;
            c.renderer.prewarmFallbackFont(chunk);
            return true;
          }))
        return PDUI_INVALID_FONT;
    }
    if (context->activeFont().boundedReadFailed()) return PDUI_INVALID_FONT;
    const ContentPageOptions page{1,
                                  options->side_padding,
                                  options->top_padding,
                                  options->spacing,
                                  options->empty_title,
                                  options->empty_message,
                                  {options->labels[0], options->labels[1], options->labels[2], options->labels[3]}};
    struct ImageContext {
      GfxRenderer& renderer;
      Bytes& image;
      bool failed = false;
    } imageContext{context->renderer, image};
    const ContentPageImagePainter painter{
        &imageContext, [](void* value, const char*, int x, int y, int width, int height) {
          auto& c = *static_cast<ImageContext*>(value);
          c.failed = renderContentImage(c.renderer, c.image.source(), x, y, width, height) != ImageResult::Ok;
          return !c.failed;
        }};
    if (!renderContentPage(context->renderer, cardBytes ? &card : nullptr, page, painter))
      return imageContext.failed ? PDUI_INVALID_IMAGE : PDUI_RENDER_FAILED;
    if (context->activeFont().boundedReadFailed() || !context->panel.guardsIntact()) return PDUI_RENDER_FAILED;
    context->clearCoverBoxes();
    context->frameValid = true;
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_set_cards(pdui_context* context, const pdui_card_input* cards, uint32_t count) noexcept {
  if (!context || count > 3 || (count && !cards)) return PDUI_INVALID_ARGUMENT;
  try {
    PocketUIHost::UserCards parsed;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& in = cards[i];
      if (!in.card || !in.card_size || (in.image == nullptr) != (in.image_size == 0) || in.image_size > maxImageBytes)
        return PDUI_INVALID_ARGUMENT;
      ContentCard card{};
      Bytes input{in.card, in.card_size}, image{in.image, in.image_size};
      if (decodeContentCard(input.source(), card) != CardResult::Ok) return PDUI_INVALID_CARD;
      if ((card.imagePath[0] != 0) != (in.image_size != 0)) return PDUI_INVALID_IMAGE;
      ImageInfo imageInfo;
      if (in.image_size && validateContentImage(image.source(), imageInfo) != ImageResult::Ok)
        return PDUI_INVALID_IMAGE;
      PocketUIHost::UserCard user;
      user.card = card.card;
      // Same Home summary as the reader: text, then context when it fits.
      user.summary = card.card.question;
      if (card.card.context[0]) user.summary += std::string(" - ") + card.card.context;
      if (in.image_size) user.image.assign(in.image, in.image + in.image_size);
      parsed.push_back(std::move(user));
    }
    context->cards = std::move(parsed);
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

namespace {
bool toProfile(const pdui_profile& in, PocketDaily::DailyProfile::Profile& out) {
  using namespace PocketDaily::DailyProfile;
  if (in.home_count > HOME_ITEM_CAP || in.sleep_count > SLEEP_SECTION_CAP || in.next_event > 1 || in.weather > 2 ||
      in.sleep_mode > 1)
    return false;
  Profile p;
  p.homeCount = in.home_count;
  for (uint8_t i = 0; i < in.home_count; ++i) p.homeItems[i] = static_cast<HomeItem>(in.home_items[i]);
  p.dailyWord = (in.daily_word & 1) != 0;
  p.dailyMessage = in.daily_word >> 1;
  p.weather = static_cast<WeatherPanel>(in.weather);
  p.nextEvent = in.next_event != 0;
  p.sleepMode = static_cast<SleepMode>(in.sleep_mode);
  p.sleepCount = in.sleep_count;
  for (uint8_t i = 0; i < in.sleep_count; ++i) p.sleepSections[i] = static_cast<SleepSection>(in.sleep_sections[i]);
  if (p.sleepCount == 1 && in.sleep_sections[0] >= PDUI_SLEEP_ARTWORK_BASE) {
    if (!p.sleepArtwork.insert(in.sleep_sections[0] - PDUI_SLEEP_ARTWORK_BASE)) return false;
    p.sleepSections[0] = SleepSection::Reading;
  }
  if (!valid(p)) return false;
  out = p;
  return true;
}

bool isX3Panel(const HalDisplay& panel) { return std::max(panel.getDisplayWidth(), panel.getDisplayHeight()) == 792; }

}  // namespace

int32_t pdui_render_home(pdui_context* context, const pdui_profile* profile, uint32_t samples,
                         uint32_t selected) noexcept {
  if (!context) return PDUI_INVALID_ARGUMENT;
  context->frameValid = false;
  PocketDaily::DailyProfile::Profile parsed;
  if (!profile || samples > PDUI_SAMPLE_ALL || !toProfile(*profile, parsed)) return PDUI_INVALID_ARGUMENT;
  for (uint8_t i = 0; i < context->homeWidgetCount; ++i)
    parsed.homeWidgets[i] = static_cast<PocketDaily::DailyProfile::HomeWidget>(context->homeWidgets[i]);
  parsed.homeWidgetCount = context->homeWidgetCount;
  if (!PocketDaily::DailyProfile::valid(parsed)) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> renderLock(renderMutex);
    const PocketUIHost::AssetScope scope(context->assetSpan());
    selectFontMode(*context, false);
    const auto sample = PocketUIHost::buildSample(samples);
    PocketDaily::Home::Row rows[PocketDaily::Home::RECENT_CAP + 2 + PocketDaily::CARD_CAP];
    PocketDaily::Home::HomeView view;
    view.isX3 = isX3Panel(context->panel);
    view.classicKeys = context->classicKeys;
    view.touchControls = context->interfaceRevision >= 8;
    view.adaptiveTouchControls = context->interfaceRevision >= 9;
    view.navigationBar = context->interfaceRevision >= 10;
    view.moreKey = context->moreKey;
    if (view.navigationBar || view.moreKey)
      view.strings.home = "More";
    else if (view.adaptiveTouchControls)
      view.strings.home = "CrossPoint";
    view.rows = rows;
    view.count =
        PocketUIHost::buildRows(parsed, sample, samples, context->cards, rows, static_cast<int>(std::size(rows)));
    view.selected = view.count ? static_cast<int>(std::min<uint32_t>(selected, view.count - 1)) : 0;
    view.reading = sample.reading;
    view.recentBooks = sample.recentBooks;
    view.recentCount = sample.recentCount;
    view.glance = &sample.glance;
    view.profile = parsed;
    view.clock.date = 20261110;
    if (parsed.dailyMessage) {
      const auto now = std::time(nullptr);
      std::tm local{};
      if (localtime_r(&now, &local))
        view.clock.date = (local.tm_year + 1900) * 10000u + (local.tm_mon + 1) * 100u + local.tm_mday;
    }
    view.clock.minute = 9 * 60 + 41;
    snprintf(view.clock.line, sizeof(view.clock.line), "Keep one small promise today.");
    auto sampleEnv = PocketUIHost::hostEnv(context->renderer, context->cards);
    if (samples & PDUI_SAMPLE_BOOK) PocketUIHost::attachSampleCovers(sampleEnv);
    sampleEnv.batteryPercent = 67;
    PocketDaily::Home::renderHome(context->renderer, view, sampleEnv);
    if (context->activeFont().boundedReadFailed() || !context->panel.guardsIntact()) return PDUI_RENDER_FAILED;
    context->clearCoverBoxes();
    context->frameValid = true;
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_render_brief(pdui_context* context, const pdui_profile* profile, uint32_t samples) noexcept {
  return pdui_render_sleep_brief(context, profile, samples, PDUI_SLEEP_BOOK_COVER);
}

int32_t pdui_render_sleep_brief(pdui_context* context, const pdui_profile* profile, uint32_t samples,
                                uint32_t options) noexcept {
  if (!context) return PDUI_INVALID_ARGUMENT;
  context->frameValid = false;
  PocketDaily::DailyProfile::Profile parsed;
  if (options > PDUI_SLEEP_ALL || !profile || samples > PDUI_SAMPLE_ALL || !toProfile(*profile, parsed))
    return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> renderLock(renderMutex);
    const PocketUIHost::AssetScope scope(context->assetSpan());
    selectFontMode(*context, false);
    const auto sample = PocketUIHost::buildSample(samples);
    PocketDaily::Home::BriefView view;
    view.isSleep = true;
    view.sleepCover = (options & PDUI_SLEEP_BOOK_COVER) != 0;
    const auto wakeCue = PowerWakeCue::previewPlacement(isX3Panel(context->panel), context->panel.getDisplayWidth(),
                                                        context->panel.getDisplayHeight(), context->classicKeys,
                                                        context->interfaceRevision >= 8);
    if ((options & PDUI_SLEEP_WAKE_INDICATOR) &&
        context->renderer.getOrientation() == GfxRenderer::Orientation::Portrait) {
      view.contentTopInset = PowerWakeCue::portraitContentTop(wakeCue);
    }
    view.glance = &sample.glance;
    view.reading = sample.reading;
    // As on the reader: the first own card, else the sample, else the daily word.
    const PocketDaily::Card* first = context->cards.empty() ? nullptr : &context->cards.front().card;
    const PocketDaily::Card* sampleCard = sample.card.cardId[0] ? &sample.card : nullptr;
    view.pocketCard = first ? first : sampleCard ? sampleCard : parsed.dailyWord ? &sample.word : &sample.card;
    view.pinnedCard = first ? first : sampleCard;
    view.pinnedHasImage = first && !context->cards.front().image.empty();
    view.status = "Sleeping";
    view.profile = parsed;
    auto env = PocketUIHost::hostEnv(context->renderer, context->cards);
    env.batteryPercent = 67;
    view.fullScreenCover = true;
    if (samples & PDUI_SAMPLE_BOOK) PocketUIHost::attachSampleCovers(env);
    PocketDaily::Home::renderBrief(context->renderer, view, env);
    if (options & PDUI_SLEEP_WAKE_INDICATOR) PowerWakeCue::draw(context->renderer, wakeCue, "WAKE");
    if (context->activeFont().boundedReadFailed() || !context->panel.guardsIntact()) return PDUI_RENDER_FAILED;
    context->clearCoverBoxes();
    context->frameValid = true;
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_get_frame_info(const pdui_context* context, pdui_frame_info* output) noexcept {
  if (!output) return PDUI_INVALID_ARGUMENT;
  *output = {};
  if (!context) return PDUI_INVALID_ARGUMENT;
  if (!context->frameValid) return PDUI_NO_FRAME;
  *output = {context->panel.getDisplayWidth(),
             context->panel.getDisplayHeight(),
             context->panel.getDisplayWidthBytes(),
             context->panel.getBufferSize(),
             static_cast<uint32_t>(context->renderer.getScreenWidth()),
             static_cast<uint32_t>(context->renderer.getScreenHeight()),
             static_cast<uint32_t>(context->renderer.getOrientation())};
  return PDUI_OK;
}
int32_t pdui_copy_frame(const pdui_context* context, uint8_t* output, size_t capacity) noexcept {
  if (!context || !output) return PDUI_INVALID_ARGUMENT;
  if (!context->frameValid) return PDUI_NO_FRAME;
  if (capacity < context->panel.getBufferSize()) return PDUI_BUFFER_TOO_SMALL;
  std::memcpy(output, context->panel.getFrameBuffer(), context->panel.getBufferSize());
  return PDUI_OK;
}

int32_t pdui_get_layout_inputs_info(const uint8_t* bytes, const size_t size, pdui_layout_inputs_info* output) noexcept {
  if (!output) return PDUI_INVALID_ARGUMENT;
  PocketDaily::Preview::LayoutInputs in;
  if (!PocketDaily::Preview::decodeLayoutInputs(bytes, size, in)) return PDUI_INVALID_ARGUMENT;
  pdui_layout_inputs_info info{};
  memcpy(info.device_id, in.deviceId, sizeof(info.device_id));
  memcpy(info.content_revision, in.contentRevision, sizeof(info.content_revision));
  info.physical_width = in.physicalWidth;
  info.physical_height = in.physicalHeight;
  info.card_count = in.cardCount;
  info.sleep_cover = in.sleepCover;
  info.profile_generation = in.profileGeneration;
  info.content_generation = in.contentGeneration;
  info.font_point_size = in.fontPointSize;
  memcpy(info.font_family, in.fontFamily, sizeof(info.font_family));
  *output = info;
  return PDUI_OK;
}

namespace {
int32_t renderReaderLayout(pdui_context* context, const pdui_profile* profile, const uint8_t* bytes, const size_t size,
                           const char* revision, const bool brief, const uint32_t options, const bool actual = false,
                           const uint8_t* cover = nullptr, const size_t coverSize = 0) {
  if (!context) return PDUI_INVALID_ARGUMENT;
  context->frameValid = false;
  PocketDaily::DailyProfile::Profile parsed;
  PocketDaily::Preview::LayoutInputs in;
  if (!profile || !toProfile(*profile, parsed) || !PocketDaily::Preview::decodeLayoutInputs(bytes, size, in) ||
      !revision || strnlen(revision, 65) > 64 || strcmp(revision, in.contentRevision) != 0 ||
      context->cards.size() != in.cardCount ||
      (options &
       ~(actual ? (PDUI_SLEEP_ALL | PDUI_SLEEP_FULL_SCREEN_COVER | PDUI_COVER_FILL_AND_BATTERY | PDUI_COVER_WHOLE)
                : (PDUI_SLEEP_BOOK_COVER | PDUI_SLEEP_FULL_SCREEN_COVER))) ||
      context->renderer.getOrientation() != GfxRenderer::Orientation::Portrait ||
      context->panel.getDisplayWidth() != in.physicalWidth || context->panel.getDisplayHeight() != in.physicalHeight ||
      (brief && parsed.sleepMode != PocketDaily::DailyProfile::SleepMode::Brief))
    return PDUI_INVALID_ARGUMENT;
  if (!in.fontPointSize || in.fontPointSize != 12) return PDUI_INVALID_FONT;
  const std::lock_guard<std::mutex> renderLock(renderMutex);
  const PocketUIHost::AssetScope scope(context->assetSpan());
  // Select before painting, under the normal exception boundary. Never restore
  // maps in a destructor: map insertion can throw and a noexcept destructor
  // would terminate. Every sample/content render selects its own mode too.
  if (actual &&
      (in.schema < 2 || coverSize != in.coverSize ||
       (coverSize && (!cover || ~PocketDaily::Content::contentCrcUpdate(UINT32_MAX, cover, coverSize) != in.coverCrc))))
    return PDUI_INVALID_IMAGE;
  if (!brief) {
    for (uint8_t i = 0; i < context->homeWidgetCount; ++i)
      parsed.homeWidgets[i] = static_cast<PocketDaily::DailyProfile::HomeWidget>(context->homeWidgets[i]);
    parsed.homeWidgetCount = context->homeWidgetCount;
    if (!PocketDaily::DailyProfile::valid(parsed)) return PDUI_INVALID_ARGUMENT;
  }
  PocketUIHost::RecentCovers recent;
  context->clearCoverBoxes();
  if (actual && !brief) recent.home = context->homeCovers;
  if (!actual) recent.sync = &context->syncCovers;
  if (!brief && in.schema >= 5 && parsed.usesRecentBooks()) {
    for (unsigned i = 0; i < 4; ++i) {
      const auto& bytes = context->recentCovers[i];
      const auto& expected = in.recentCovers[i];
      if (bytes.size() != expected.size ||
          (expected.size &&
           ~PocketDaily::Content::contentCrcUpdate(UINT32_MAX, bytes.data(), bytes.size()) != expected.crc))
        return PDUI_INVALID_IMAGE;
      recent.bytes[i] = bytes.data();
      recent.sizes[i] = bytes.size();
    }
  }
  selectFontMode(*context, !actual);
  if (!PocketUIHost::renderReaderLayout(
          context->renderer, in, parsed, context->cards, brief, (options & PDUI_SLEEP_BOOK_COVER) != 0, actual,
          (options & PDUI_SLEEP_WAKE_INDICATOR) != 0, cover, coverSize, (options & PDUI_SLEEP_FULL_SCREEN_COVER) != 0,
          (options & PDUI_COVER_FILL_AND_BATTERY) != 0, (options & PDUI_COVER_WHOLE) != 0, &recent,
          context->selectedHomeRow, context->selectedCalendarDate, context->interfaceRevision, context->classicKeys,
          context->moreKey) ||
      context->font.boundedReadFailed() || !context->panel.guardsIntact())
    return PDUI_RENDER_FAILED;
  context->frameValid = true;
  return PDUI_OK;
}
}  // namespace
int32_t pdui_render_reader_home(pdui_context* context, const pdui_profile* profile, const uint8_t* bytes,
                                const size_t size, const char* revision) noexcept {
  try {
    return renderReaderLayout(context, profile, bytes, size, revision, false, 0);
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}
int32_t pdui_render_reader_brief(pdui_context* context, const pdui_profile* profile, const uint8_t* bytes,
                                 const size_t size, const char* revision, const uint32_t options) noexcept {
  try {
    return renderReaderLayout(context, profile, bytes, size, revision, true, options);
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_get_layout_asset_info(const uint8_t* bytes, size_t size, pdui_layout_asset_info* output) noexcept {
  if (!output) return PDUI_INVALID_ARGUMENT;
  PocketDaily::Preview::LayoutInputs in;
  if (!PocketDaily::Preview::decodeLayoutInputs(bytes, size, in)) return PDUI_INVALID_ARGUMENT;
  *output = {in.schema, in.coverKey, in.coverSize, in.coverCrc};
  return PDUI_OK;
}
int32_t pdui_render_reader_device(pdui_context* context, const pdui_profile* profile, const uint8_t* bytes, size_t size,
                                  const char* revision, uint32_t surface, uint32_t options, const uint8_t* cover,
                                  size_t coverSize) noexcept {
  try {
    if (surface > 1) {
      if (context) context->frameValid = false;
      return PDUI_INVALID_ARGUMENT;
    }
    return renderReaderLayout(context, profile, bytes, size, revision, surface == 1, options, true, cover, coverSize);
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_get_recent_cover_info(const uint8_t* snapshot, size_t size, uint32_t index,
                                   pdui_layout_asset_info* output) noexcept {
  if (!output || index >= 4) return PDUI_INVALID_ARGUMENT;
  PocketDaily::Preview::LayoutInputs in;
  if (!PocketDaily::Preview::decodeLayoutInputs(snapshot, size, in) || in.schema < 5) return PDUI_INVALID_ARGUMENT;
  const auto& c = in.recentCovers[index];
  *output = {in.schema, c.key, c.size, c.crc};
  return PDUI_OK;
}
int32_t pdui_set_recent_cover(pdui_context* context, uint32_t index, const uint8_t* bytes, size_t size) noexcept {
  if (!context || index >= 4 || (bytes == nullptr) != (size == 0) || size > 131072) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> lock(renderMutex);
    context->frameValid = false;
    if (!size) {
      context->recentCovers[index].clear();
      return PDUI_OK;
    }
    HalFile file({bytes, size});
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0 ||
        bitmap.getWidth() > 2048 || bitmap.getHeight() > 2048)
      return PDUI_INVALID_IMAGE;
    context->recentCovers[index].assign(bytes, bytes + size);
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_get_home_cover_box(const pdui_context* context, uint32_t slot, uint32_t* width,
                                uint32_t* height) noexcept {
  if (!context || slot >= 5 || !width || !height) return PDUI_INVALID_ARGUMENT;
  *width = *height = 0;
  if (!context->frameValid) return PDUI_NO_FRAME;
  *width = context->homeCovers[slot].width;
  *height = context->homeCovers[slot].height;
  return PDUI_OK;
}

int32_t pdui_set_home_cover(pdui_context* context, uint32_t slot, const uint8_t* bytes, size_t size) noexcept {
  if (!context || slot >= 5 || (bytes == nullptr) != (size == 0)) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> lock(renderMutex);
    context->frameValid = false;
    auto& image = context->homeCovers[slot];
    image.bmp.clear();
    if (!size) return PDUI_OK;
    auto& fit = image.record;
    if (size <= sizeof(fit) || size > 131072 + sizeof(fit)) return PDUI_INVALID_IMAGE;
    memcpy(&fit, bytes, sizeof(fit));
    const auto* bmp = bytes + sizeof(fit);
    if (!fit.key || !fit.panelBytes || fit.panelBytes > 131072 || fit.bytes != size - sizeof(fit) ||
        !fit.complete(bmp, fit.bytes, fit.width, fit.height) ||
        ~PocketDaily::Content::contentCrcUpdate(UINT32_MAX, bmp, fit.bytes) != fit.crc)
      return PDUI_INVALID_IMAGE;
    image.bmp.assign(bmp, bmp + fit.bytes);
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

size_t pdui_sync_cover_size(const uint8_t* bytes, size_t size) noexcept {
  using namespace PocketDaily::Home::SyncCover;
  constexpr size_t header = sizeof(Source) + sizeof(Mask);
  if (!bytes || size < header) return 0;
  Source source;
  Mask mask;
  memcpy(&source, bytes, sizeof(source));
  memcpy(&mask, bytes + sizeof(source), sizeof(mask));
  if (!mask.matches(source)) return 0;
  const size_t total = sizeof(source) + mask.bytes();
  if (size == header) return total;
  if (size != total || update(mask.signature ^ mask.dimensions, bytes + header, size - header) != mask.checksum)
    return 0;
  return total;
}

int32_t pdui_add_sync_cover(pdui_context* context, const pdui_layout_asset_info* asset, const uint8_t* bytes,
                            size_t size) noexcept {
  if (!context) return PDUI_INVALID_ARGUMENT;
  try {
    const std::lock_guard<std::mutex> lock(renderMutex);
    context->frameValid = false;
    if (!asset && !bytes && !size) {
      context->syncCovers.clear();
      return PDUI_OK;
    }
    if (!asset || !asset->key || !asset->size || asset->size > 131072 ||
        context->syncCovers.size() >= 5 * PocketDaily::Home::SyncCover::slotCount)
      return PDUI_INVALID_ARGUMENT;
    if (!size || pdui_sync_cover_size(bytes, size) != size) return PDUI_INVALID_IMAGE;
    PocketUIHost::SyncCoverImage image;
    image.asset = {asset->key, asset->size, asset->crc};
    memcpy(&image.source, bytes, sizeof(image.source));
    memcpy(&image.mask, bytes + sizeof(image.source), sizeof(image.mask));
    image.rows.assign(bytes + sizeof(image.source) + sizeof(image.mask), bytes + size);
    context->syncCovers.push_back(std::move(image));
    return PDUI_OK;
  } catch (const std::bad_alloc&) {
    return PDUI_OUT_OF_MEMORY;
  } catch (...) {
    return PDUI_INTERNAL_ERROR;
  }
}

int32_t pdui_set_template_headers(pdui_context* context, uint32_t enabled) noexcept {
  if (enabled > 1) return PDUI_INVALID_ARGUMENT;
  return pdui_set_interface_revision(context, enabled ? 5u : 0u);
}

int32_t pdui_set_more_key(pdui_context* context, uint32_t enabled) noexcept {
  if (!context || enabled > 1) return PDUI_INVALID_ARGUMENT;
  const std::lock_guard<std::mutex> lock(renderMutex);
  context->frameValid = false;
  context->moreKey = enabled != 0;
  return PDUI_OK;
}

int32_t pdui_set_classic_keys(pdui_context* context, uint32_t enabled) noexcept {
  if (!context || enabled > 1) return PDUI_INVALID_ARGUMENT;
  const std::lock_guard<std::mutex> lock(renderMutex);
  context->frameValid = false;
  context->classicKeys = enabled != 0;
  return PDUI_OK;
}

int32_t pdui_set_interface_revision(pdui_context* context, uint32_t revision) noexcept {
  if (!context) return PDUI_INVALID_ARGUMENT;
  const std::lock_guard<std::mutex> lock(renderMutex);
  context->frameValid = false;
  context->interfaceRevision = revision;
  return PDUI_OK;
}

int32_t pdui_set_home_selection(pdui_context* context, uint32_t row, uint32_t date) noexcept {
  if (!context || row >= PocketDaily::Home::ROW_CAP || (date && PocketDaily::Agenda::shiftDate(date, 0) != date))
    return PDUI_INVALID_ARGUMENT;
  const std::lock_guard<std::mutex> lock(renderMutex);
  context->frameValid = false;
  context->selectedHomeRow = row;
  context->selectedCalendarDate = date;
  return PDUI_OK;
}

int32_t pdui_set_home_widgets(pdui_context* context, const uint8_t* widgets, uint32_t count) noexcept {
  if (!context || count > PocketDaily::DailyProfile::HOME_WIDGET_CAP || (count > 0 && !widgets))
    return PDUI_INVALID_ARGUMENT;
  bool seen[PocketDaily::DailyProfile::HOME_WIDGET_MAX_ID + 1]{};
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t id = widgets[i];
    if (id == 0 || id > PocketDaily::DailyProfile::HOME_WIDGET_MAX_ID || seen[id]) return PDUI_INVALID_ARGUMENT;
    seen[id] = true;
  }
  const std::lock_guard<std::mutex> lock(renderMutex);
  context->frameValid = false;
  context->homeWidgetCount = static_cast<uint8_t>(count);
  for (uint32_t i = 0; i < PocketDaily::DailyProfile::HOME_WIDGET_CAP; ++i)
    context->homeWidgets[i] = i < count ? widgets[i] : 0;
  return PDUI_OK;
}
