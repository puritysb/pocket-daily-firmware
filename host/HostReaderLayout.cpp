#include "HostReaderLayout.h"

#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>

#include <cstring>

#include "pocket_daily/ContentTextLayout.h"
#include "util/CjkScript.h"
#include "util/PowerWakeCue.h"

namespace PocketUIHost {
namespace {
using namespace PocketDaily;
struct DrawContext {
  const Preview::LayoutInputs& inputs;
  Home::Env imageEnv;
  bool failed = false;
  const uint8_t* cover = nullptr;
  size_t coverSize = 0;
  const RecentCovers* recent = nullptr;
  bool wholeCover = false;
};

// Sync quantizes after reducing the source to its final slot. A panel BMP
// cannot recover those pixels. Only reuse a mask for this asset and exact fit.
bool drawSyncCover(const DrawContext& context, GfxRenderer& r, const Preview::LayoutInputs::Cover& cover, int x, int y,
                   int w, int h) {
  if (!context.recent || !context.recent->sync || !cover.size) return false;
  for (const auto& image : *context.recent->sync) {
    const auto& mask = image.mask;
    if (cover.key != image.asset.key || cover.size != image.asset.size || cover.crc != image.asset.crc ||
        image.source.fittedSize(w, h) != mask.dimensions)
      continue;
    const int left = x + (w - mask.width()) / 2, top = y + (h - mask.height()) / 2;
    for (int dy = 0; dy < mask.height(); ++dy) {
      const auto* row = image.rows.data() + dy * mask.stride();
      for (int dx = 0; dx < mask.width(); ++dx)
        r.drawPixel(left + dx, top + dy, (row[dx / 8] & (128u >> (dx & 7))) != 0);
    }
    return true;
  }
  return false;
}

// The reader converts a source JPEG/PNG directly at the final Home size.
// Only that exact cached BMP can replace the already quantized panel image.
bool drawBitmapCover(DrawContext& d, GfxRenderer& r, unsigned slot, const Preview::LayoutInputs::Cover& asset,
                     const uint8_t* data, size_t size, int x, int y, int w, int h) {
  if (!size) return false;
  bool fitted = false;
  if (d.recent && d.recent->home) {
    auto& image = d.recent->home[slot];
    image.width = w - 4;
    image.height = h - 4;
    const auto& fit = image.record;
    if (!image.bmp.empty() && fit.key == asset.key && fit.panelBytes == asset.size && fit.panelCrc == asset.crc &&
        fit.width == image.width && fit.height == image.height) {
      data = image.bmp.data();
      size = image.bmp.size();
      fitted = true;
    }
  }
  HalFile file({data, size});
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0 ||
      bitmap.getWidth() > 2048 || bitmap.getHeight() > 2048) {
    d.failed = true;
    return false;
  }
  const float scale = fitted ? 1.0f : std::min(float(w - 4) / bitmap.getWidth(), float(h - 4) / bitmap.getHeight());
  const int dw = std::max(1, int(bitmap.getWidth() * scale)), dh = std::max(1, int(bitmap.getHeight() * scale));
  const int ax = x + (w - dw) / 2, ay = y + (h - dh) / 2;
  if (!r.drawBitmap(bitmap, ax, ay, dw, dh, 0, 0, true)) {
    d.failed = true;
    return false;
  }
  if (!slot) r.drawRect(ax, ay, dw, dh, 2, true);
  return true;
}

bool fitCover(void* value, GfxRenderer& r, int x, int y, int w, int h) {
  if (w <= 12 || h <= 18) return false;
  auto& d = *static_cast<DrawContext*>(value);
  const Preview::LayoutInputs::Cover asset{d.inputs.coverKey, d.inputs.coverSize, d.inputs.coverCrc};
  if (drawSyncCover(d, r, asset, x, y, w, h)) return true;
  return drawBitmapCover(d, r, 0, asset, d.cover, d.coverSize, x, y, w, h);
}
}  // namespace

bool renderReaderLayout(GfxRenderer& renderer, const PocketDaily::Preview::LayoutInputs& in,
                        const PocketDaily::DailyProfile::Profile& profile, const UserCards& cards, const bool brief,
                        const bool sleepCover, const bool actual, const bool wakeIndicator, const uint8_t* cover,
                        const size_t coverSize, const bool fullScreenCover, const bool coverFillAndBattery,
                        const bool wholeCover, const RecentCovers* recent, const uint32_t selected, const uint32_t date,
                        const uint32_t interfaceRevision, const bool classicKeys, const bool moreKey) {
  using namespace PocketDaily;
  const auto wakeCue =
      PowerWakeCue::previewPlacement(in.isX3, in.physicalWidth, in.physicalHeight, classicKeys, interfaceRevision >= 8);
  DrawContext context{in, hostEnv(renderer, cards), false, cover, coverSize, recent, wholeCover};
  Home::Env env;
  env.context = &context;
  env.metrics = in.metrics;
  env.templateHeaders = interfaceRevision >= 5;
  env.weatherPanelV2 = interfaceRevision >= 6;
  env.legacySleepHeader = interfaceRevision < 7;
  env.text = {&context, [](void* value, const char* text, int fallback, EpdFontFamily::Style) {
                auto& d = *static_cast<DrawContext*>(value);
                if (!CjkScript::needsCjkFont(text)) return fallback;
                // Device preflights both styles and refuses missing coverage. Never render
                // an approximate replacement glyph and call it a successful exact frame.
                auto& r = *static_cast<GfxRenderer*>(d.imageEnv.text.context);
                if (!Content::checkLayoutText(text, &r, [](void* data, const char* chunk) {
                      return static_cast<GfxRenderer*>(data)->ensureSdCardFontReady(1, chunk, 3) == 0;
                    }))
                  d.failed = true;
                return 1;
              }};
  env.labels = env.text;
  env.drawHeader = [](void* value, const GfxRenderer& r, int x, int y, int w, int h, const char* title,
                      const char* subtitle, bool branded) {
    const auto& d = *static_cast<const DrawContext*>(value);
    HeaderPainter::paintHeader(r, d.inputs.header, x, y, w, h, title, subtitle, branded);
  };
  env.drawCover = fitCover;
  if (coverFillAndBattery) {
    env.batteryPercent = in.header.batteryPercent;
    env.drawFullCover = [](void* value, GfxRenderer& r, int width, int height) {
      const auto& d = *static_cast<DrawContext*>(value);
      if (!d.coverSize) return false;
      HalFile file({d.cover, d.coverSize});
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
      return d.wholeCover ? Home::drawPanelCover(r, bitmap, width, height)
                          : Home::drawFullCover(r, bitmap, width, height);
    };
  }
  // Readers that fit the Sleep cover inside the panel still used all of it; only
  // the Sync preview keeps a status line below the cover.
  if (actual && fullScreenCover && !coverFillAndBattery && coverSize) {
    env.drawFullCover = [](void* value, GfxRenderer& r, int width, int height) {
      return fitCover(value, r, 0, 0, width, height);
    };
  }
  env.drawRecentCover = [](void* value, GfxRenderer& r, unsigned index, int x, int y, int w, int h) {
    auto& d = *static_cast<DrawContext*>(value);
    if (!d.recent || index >= 4 || !d.recent->sizes[index] || w <= 4 || h <= 4) return false;
    if (drawSyncCover(d, r, d.inputs.recentCovers[index], x, y, w, h)) return true;
    return drawBitmapCover(d, r, index + 1, d.inputs.recentCovers[index], d.recent->bytes[index],
                           d.recent->sizes[index], x, y, w, h);
  };
  env.drawCardImage = [](void* value, GfxRenderer& r, const char* id, int x, int y, int w, int h) {
    auto& d = *static_cast<DrawContext*>(value);
    const int drawn = d.imageEnv.drawCardImage(d.imageEnv.context, r, id, x, y, w, h);
    if (drawn <= 0) d.failed = true;
    return drawn;
  };
  const Home::Reading reading{in.book.valid, in.book.title, in.book.author, in.book.percent};
  if (brief) {
    Home::BriefView view;
    view.isSleep = true;
    if (actual && wakeIndicator) view.contentTopInset = PowerWakeCue::portraitContentTop(wakeCue);
    // Sync uses the same reading-progress layout, with its own status line and cached mask.
    view.fullScreenCover = fullScreenCover;
    view.sleepCover = sleepCover;
    view.glance = &in.glance.glance;
    view.reading = reading;
    Card hiddenWord{};
    strcpy(hiddenWord.cardId, "local:word");
    strcpy(hiddenWord.module, "local");
    // Match ScreenFrame's undrawn placeholder when dailyWord is disabled.
    const Card* first = cards.empty() ? nullptr : &cards.front().card;
    view.pocketCard = first ? first : profile.dailyWord ? &in.word : &hiddenWord;
    view.pinnedCard = first;
    view.pinnedHasImage = first && !cards.front().image.empty();
    view.snapshotStale = in.glanceStale;
    view.status = in.labels[actual ? 20 : 19];
    view.profile = profile;
    view.strings = Preview::layoutStrings(in);
    Home::renderBrief(renderer, view, env);
  } else {
    Home::Row rows[Home::ROW_CAP]{};
    Home::RowSource sources[DailyProfile::HOME_ITEM_CAP];
    const int count = Home::homeRowSources(profile, {in.book.valid, !cards.empty()}, sources);
    int n = 0;
    const Card* firstCard = nullptr;
    for (int i = 0; i < count && n < Home::ROW_CAP; ++i) {
      switch (sources[i]) {
        case Home::RowSource::Reading:
          rows[n++] = {true, false, false, false, false, "local:reading", "", ""};
          break;
        case Home::RowSource::RecentBooks:
          for (uint8_t index = 0; index < std::max<int>(1, in.recentCount) && n < Home::ROW_CAP; ++index)
            rows[n++] = {.shelfIndex = static_cast<int8_t>(index)};
          break;
        case Home::RowSource::Calendar:
          rows[n++] = {.calendarPage = true};
          break;
        case Home::RowSource::AppCards:
          for (const auto& card : cards) {
            if (n >= Home::ROW_CAP) break;
            if (!card.card.cardId[0]) continue;
            if (n == 0) firstCard = &card.card;
            rows[n++] = {false, true, true, false, !card.image.empty(), card.card.cardId, "", ""};
          }
          break;
        case Home::RowSource::DeskClock:
          rows[n++] = {.clockPage = true};
          break;
        case Home::RowSource::DailyWord:
          if (n == 0) firstCard = &in.word;
          rows[n++] = {false, true, false, true, false, in.word.cardId, "", ""};
          break;
      }
    }
    char project[40]{};
    char activity[HomeDraw::kWrapLineBytes]{};
    if (firstCard) {
      snprintf(project, sizeof(project), "%s", Home::cardRowTitle(*firstCard));
      Home::cardRowActivity(*firstCard, activity, sizeof(activity));
      rows[0].project = project;
      rows[0].activity = activity;
    }
    Home::HomeView view;
    view.isX3 = in.isX3;
    view.classicKeys = classicKeys;
    view.moreKey = moreKey;
    view.touchControls = interfaceRevision >= 8;
    view.adaptiveTouchControls = interfaceRevision >= 9;
    view.navigationBar = interfaceRevision >= 10;
    view.rows = rows;
    view.count = n;
    if (selected >= static_cast<uint32_t>(std::max(1, n))) return false;
    view.selected = selected;
    view.calendarSelection = date;
    view.reading = reading;
    view.recentBooks = in.recentBooks;
    view.recentCount = in.recentCount;
    view.agenda = in.schema >= 5 ? &in.agenda : nullptr;
    view.glance = &in.glance.glance;
    view.snapshotStale = in.glanceStale;
    view.profile = profile;
    view.strings = Preview::layoutStrings(in);
    view.clock = in.clock;
    // Older snapshots come from readers that only had flip tiles and no header time.
    if (in.schema >= 6) {
      view.face = static_cast<Home::HomeView::Face>(in.homeClockStyle);
      view.headerTime = in.homeHeaderTime == 1 || (in.homeHeaderTime == 0 && !profile.showsLargeClock());
    }
    Home::renderHome(renderer, view, env);
  }
  if (brief && actual && wakeIndicator)
    PowerWakeCue::draw(renderer, wakeCue, in.labels[21], false,
                       env.labels.resolve(in.labels[21], SMALL_FONT_ID, EpdFontFamily::BOLD));
  return !context.failed;
}
}  // namespace PocketUIHost
