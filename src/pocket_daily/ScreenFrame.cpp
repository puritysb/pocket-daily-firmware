#include "ScreenFrame.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalSystem.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"
#include "pocket_daily/PocketAgendaStore.h"
#include "pocket_daily/PocketGlanceStore.h"
#include "pocket_daily/home/DailyWord.h"
#include "pocket_daily/home/GlanceFormat.h"
#include "pocket_daily/home/HomeCover.h"
#include "pocket_daily/home/ShelfCover.h"
#include "util/CjkScript.h"

namespace PocketDaily::Screen {
namespace {
// Never drawn: stands in for the daily word when another row or section is
// the one on screen, so row counts match the reader's own Home.
constexpr char kWordPlaceholderId[] = "local:word";

const PocketDaily::Card* firstAppCard(const Frame& frame) {
  const auto* cards = frame.cards.cards();
  return cards && cards->count ? &cards->cards[0].card : nullptr;
}

// Same rule as renderBrief: study is a fallback while a book is shown.
bool briefStudyShown(const Frame& frame) {
  return frame.profile.sleeps(DailyProfile::SleepSection::Study) &&
         (!frame.book.valid || !frame.profile.sleeps(DailyProfile::SleepSection::Reading));
}

// The Brief's carried study card: the first companion card, else the word.
const PocketDaily::Card& briefStudyCard(const Frame& frame) {
  const auto* first = firstAppCard(frame);
  return first ? *first : frame.word;
}

// Mirrors PocketDailyActivity::collectOverview over the shared
// homeRowSources. Returns true when the first row is the daily word.
bool buildHomeRows(Frame& frame) {
  const auto* appCards = frame.cards.cards();
  Home::RowAvailability available;
  available.book = frame.book.valid;
  available.appCards = appCards && appCards->count;
  Home::RowSource sources[DailyProfile::HOME_ITEM_CAP];
  const int count = Home::homeRowSources(frame.profile, available, sources);
  int n = 0;
  bool firstIsWord = false;
  auto append = [&](const Home::Row& row) {
    if (n < Home::ROW_CAP) frame.rows[n++] = row;
  };
  for (int k = 0; k < count && n < Home::ROW_CAP; ++k) {
    switch (sources[k]) {
      case Home::RowSource::Reading:
        // renderHome draws the reading row from HomeView::reading.
        append({true, false, false, false, false, "local:reading", "", ""});
        break;
      case Home::RowSource::RecentBooks:
        for (uint8_t index = 0; index < std::max<int>(1, frame.recentCount); ++index)
          append({.shelfIndex = static_cast<int8_t>(index)});
        break;
      case Home::RowSource::Calendar:
        append({.calendarPage = true});
        break;
      case Home::RowSource::AppCards:
        for (uint8_t i = 0; appCards && i < appCards->count && n < Home::ROW_CAP; ++i) {
          const auto& card = appCards->cards[i];
          if (!card.card.cardId[0]) continue;
          append({false, true, true, false, card.imagePath[0] != '\0', card.card.cardId, "", ""});
        }
        break;
      case Home::RowSource::DeskClock:
        append({.clockPage = true});
        break;
      case Home::RowSource::DailyWord:
        if (n == 0) firstIsWord = true;
        append({false, true, false, true, false, kWordPlaceholderId, "", ""});
        break;
    }
  }
  frame.rowCount = n;
  return firstIsWord;
}

// Composes the first row's text exactly as the reader's Home row.
void composeFirstRow(Frame& frame) {
  if (frame.rowCount == 0 || !frame.rows[0].pocket) return;
  Home::Row& row = frame.rows[0];
  const PocketDaily::Card* card = &frame.word;
  if (row.mine) {
    const auto* appCards = frame.cards.cards();
    for (uint8_t i = 0; appCards && i < appCards->count; ++i)
      if (strcmp(appCards->cards[i].card.cardId, row.cardId) == 0) card = &appCards->cards[i].card;
  } else {
    row.cardId = frame.word.cardId;
  }
  snprintf(frame.firstProject, sizeof(frame.firstProject), "%s", Home::cardRowTitle(*card));
  Home::cardRowActivity(*card, frame.firstActivity, sizeof(frame.firstActivity));
  row.project = frame.firstProject;
  row.activity = frame.firstActivity;
}

struct DrawContext {
  const Frame* frame;
  const GfxRenderer& renderer;
  int font;
  bool refused;
  HeaderPainter::Inputs* header;
  bool* headerDrawn;
};

// FontResolver::pick is a fixed `void*` callback type shared with the host
// preview; a `const void*` parameter would not convert to it.
// cppcheck-suppress constParameterPointer
int pickFont(void* context, const char* text, const int fallback, EpdFontFamily::Style style) {
  const auto& draw = *static_cast<const DrawContext*>(context);
  if (!draw.font || !CjkScript::needsCjkFont(text)) return fallback;
  // The Home painter supplies the optional message as a single sample and
  // uses its English translation if the bounded font lacks any glyph.
  const uint8_t styles = 1u << (static_cast<uint8_t>(style) & 0x03);
  return draw.renderer.ensureSdCardFontReady(draw.font, text, styles) == 0 ? draw.font : fallback;
}

bool visitStrings(void* context, bool (*visit)(void*, const char*), std::initializer_list<const char*> texts) {
  for (const char* text : texts)
    if (text && text[0] && !visit(context, text)) return false;
  return true;
}
}  // namespace

static LoadResult loadFrameInputs(const Surface surface, const DailyProfile::Profile& profile,
                                  std::unique_ptr<Frame>& out, const bool includeHiddenWord) {
  out.reset();
  if (surface == Surface::None) return LoadResult::Unavailable;
  // ~2.2 KB of paint inputs: too large for the loop-task stack; one fallible
  // allocation per presentation, released after the paint.
  auto frame = makeUniqueNoThrow<Frame>();
  if (!frame) {
    LOG_ERR("SCREEN", "OOM allocating %u B frame inputs", (unsigned)sizeof(Frame));
    return LoadResult::OutOfMemory;
  }
  frame->surface = surface;
  frame->profile = profile;
  if (includeHiddenWord || profile.shows(DailyProfile::HomeItem::Calendar)) Agenda::load(frame->agenda);

  // The stored app glance (+404 B record while loading), rolled to today as
  // the Pocket activity does before every paint. Missing = no weather yet.
  if (!AppGlance::load(frame->glance)) frame->glance.clear();
  const time_t now = time(nullptr);
  Home::rollGlanceToToday(frame->glance, now);
  frame->glanceStale = HomeDraw::snapshotIsStale(frame->glance.savedEpoch, now);
  if (SETTINGS.homeHeaderTime != 2 || profile.usesCustomWidgets() || isDeskClock(profile.clockPage()) ||
      profile.shows(DailyProfile::HomeItem::ClockCompact) || profile.shows(DailyProfile::HomeItem::Calendar) ||
      profile.shows(DailyProfile::HomeItem::ReadingDashboard) || profile.dailyMessage || includeHiddenWord) {
    const auto clock = halClock.companionTime(now);
    frame->clock = Home::readDeskClock(frame->glance, clock.epoch, clock.offsetMinutes);
  }

  // Active My cards: the same verified snapshot the reader loads on entry.
  switch (frame->cards.load(nullptr, HalSystem::feedWatchdogIfRegistered)) {
    case Content::ContentViewState::LoadResult::Ready:
    case Content::ContentViewState::LoadResult::Empty:
    case Content::ContentViewState::LoadResult::NoActive:
      break;
    case Content::ContentViewState::LoadResult::OutOfMemory:
      return LoadResult::OutOfMemory;
    case Content::ContentViewState::LoadResult::InvalidTarget:
    case Content::ContentViewState::LoadResult::TargetChanged:
    case Content::ContentViewState::LoadResult::Unavailable:
      LOG_ERR("SCREEN", "Active cards unavailable for the screen frame");
      return LoadResult::Unavailable;
  }

  Home::readOpenBook(frame->book);
  if (includeHiddenWord || profile.usesRecentBooks())
    frame->recentCount = Home::readRecentBooks(frame->recentBooks, nullptr, frame->recentCovers);

  // The daily word only when it is the drawn page; otherwise a placeholder.
  bool wordDrawn = false;
  switch (surface) {
    case Surface::Home:
      wordDrawn = buildHomeRows(*frame);
      break;
    case Surface::Brief:
      wordDrawn = frame->profile.dailyWord && !firstAppCard(*frame) && briefStudyShown(*frame);
      break;
    case Surface::None:
      break;
  }
  if (wordDrawn || profile.shows(DailyProfile::HomeItem::Calendar) || includeHiddenWord) {
    const uint32_t day =
        Home::dailyWordDay(Home::dailyWordEpoch(now, frame->glance.savedEpoch), frame->glance.utcOffsetMinutes);
    if (Home::lightDailyWord(day, frame->word) == Home::WordSource::OutOfMemory) return LoadResult::OutOfMemory;
  } else {
    snprintf(frame->word.cardId, sizeof(frame->word.cardId), "%s", kWordPlaceholderId);
    snprintf(frame->word.module, sizeof(frame->word.module), "local");
  }
  if (surface == Surface::Home) composeFirstRow(*frame);

  out = std::move(frame);
  return LoadResult::Ready;
}

LoadResult loadFrame(const Surface surface, const DailyProfile::Profile& profile, std::unique_ptr<Frame>& out) {
  return loadFrameInputs(surface, profile, out, false);
}

LoadResult loadPreviewFrame(std::unique_ptr<Frame>& out) {
  return loadFrameInputs(Surface::Home, DailyProfile::defaults(), out, true);
}

bool visitFrameText(const Frame& frame, void* context, bool (*visit)(void* context, const char* text)) {
  const Home::Strings s = Home::deviceStrings();
  const auto& g = frame.glance.glance;
  const auto& profile = frame.profile;
  char line[96];
  // Header title (GUI.drawHeader resolves it through UiCjkFont; see drawFrame).
  if (!visitStrings(context, visit, {s.pocketDaily})) return false;
  switch (frame.surface) {
    case Surface::None:
      return false;
    case Surface::Home: {
      if (!visitStrings(context, visit, {s.home, s.select, s.library, s.views, s.sync})) return false;
      if (frame.rowCount > 0 && frame.rows[0].clockPage) {
        if (profile.clockPage() == DailyProfile::HomeItem::ClockWeather && g.weather.valid)
          return visitStrings(context, visit, {g.weather.place[0] ? g.weather.place : s.weather, g.weather.summary});
        const auto detail = Home::clockDetail(profile, frame.clock, g, s);
        return visitStrings(context, visit, {detail.label, detail.text});
      }
      const Home::Row* first = frame.rowCount ? &frame.rows[0] : nullptr;
      if (first && first->shelfIndex >= 0) {
        if (!visitStrings(context, visit, {s.recentBooks, s.continueReading, s.noOpenBook, s.startReading}))
          return false;
        for (uint8_t i = 0; i < frame.recentCount; ++i)
          if (!visitStrings(context, visit, {frame.recentBooks[i].title, frame.recentBooks[i].author})) return false;
      } else if (first && first->calendarPage) {
        if (!visitStrings(context, visit, {s.calendar, s.weekdays, s.today, s.noEvents})) return false;
        for (uint8_t i = 0; i < g.eventCount; ++i)
          if (!visitStrings(context, visit, {g.events[i].title})) return false;
        for (uint8_t i = 0; i < frame.agenda.dayCount; ++i)
          for (uint8_t j = 0; j < frame.agenda.days[i].eventCount; ++j)
            if (!visitStrings(context, visit, {frame.agenda.days[i].events[j].title})) return false;
      } else if (first && first->reading) {
        if (!visitStrings(context, visit, {s.continueReading, frame.book.title, frame.book.author})) return false;
      } else if (first && first->pocket) {
        const char* label = first->mine ? s.myCards : first->word ? s.word : s.study;
        if (!visitStrings(context, visit, {label, first->project, first->activity})) return false;
      } else if (!visitStrings(context, visit, {s.study, s.empty})) {
        return false;
      }
      // The book + agenda template draws its own event band without weather.
      if (profile.weather == DailyProfile::WeatherPanel::Off) {
        if (!profile.nextEvent || !first || (!first->reading && first->shelfIndex < 0)) return true;
        if (!g.eventCount) return visitStrings(context, visit, {s.noEvents});
        GlanceFormat::formatEventLine(line, sizeof(line), g.events[0]);
        return visitStrings(context, visit, {line});
      }
      if (g.weather.valid &&
          !visitStrings(context, visit, {g.weather.place[0] ? g.weather.place : s.weather, g.weather.summary}))
        return false;
      if (!g.weather.valid && !visitStrings(context, visit, {s.noWeather, s.weatherHint})) return false;
      if (profile.nextEvent && g.eventCount > 0) {
        if (!visitStrings(context, visit, {s.nextEvent})) return false;
        if (GlanceFormat::formatEventLine(line, sizeof(line), g.events[0]) > 0 && !visitStrings(context, visit, {line}))
          return false;
      }
      return true;
    }
    case Surface::Brief: {
      using DailyProfile::SleepSection;
      if (profile.usesSleepArtwork()) return true;
      if (!visitStrings(context, visit, {tr(STR_POCKET_SLEEP_PREVIEW)})) return false;
      if (profile.sleeps(SleepSection::Reading) && frame.book.valid &&
          !visitStrings(context, visit, {s.continueReading, frame.book.title, frame.book.author}))
        return false;
      const PocketDaily::Card& study = briefStudyCard(frame);
      if (briefStudyShown(frame) && study.cardId[0] &&
          !visitStrings(context, visit, {s.study, study.title[0] ? study.title : s.study, study.question}))
        return false;
      if (profile.sleeps(SleepSection::Weather) && g.weather.valid) {
        char label[Home::BRIEF_WEATHER_LABEL_BYTES];
        Home::briefWeatherLabel(label, sizeof(label), g.weather, s.weather, frame.glanceStale);
        if (!visitStrings(context, visit, {label, g.weather.summary})) return false;
      }
      if (profile.sleeps(SleepSection::Today) && (g.eventCount > 0 || profile.sleepCount == 1)) {
        if (g.eventCount == 0 && !visitStrings(context, visit, {s.noEvents})) return false;
        if (!visitStrings(context, visit, {s.today})) return false;
        for (uint8_t i = 0; i < g.eventCount; ++i)
          if (GlanceFormat::formatEventLine(line, sizeof(line), g.events[i]) > 0 &&
              !visitStrings(context, visit, {line}))
            return false;
      }
      const auto* pinned = firstAppCard(frame);
      if (profile.sleeps(SleepSection::Card) && pinned &&
          !visitStrings(context, visit, {s.myCards, pinned->title, pinned->question}))
        return false;
      return true;
    }
  }
  return false;
}

bool drawFrame(GfxRenderer& renderer, const Frame& frame, const int cjkFont, HeaderPainter::Inputs* header,
               bool* headerDrawn) {
  if (headerDrawn) *headerDrawn = false;
  DrawContext context{&frame, renderer, cjkFont, false, header, headerDrawn};
  Home::Env env;
  env.metrics = Home::deviceMetrics();
  // Latin text keeps the built-in fonts; CJK text uses the one preflighted
  // bounded font. Never UiCjkFont's Cached loads.
  env.text = {&context, pickFont};
  env.labels = env.text;
  env.context = &context;
  env.drawHeader = [](void* self, const GfxRenderer& r, int x, int y, int width, int height, const char* title,
                      const char* subtitle, bool branded) {
    auto& d = *static_cast<DrawContext*>(self);
    // GUI.drawHeader resolves CJK through UiCjkFont, whose first step reuses
    // the resident font when it covers the text. The presenter checked these
    // strings in regular and bold before clearing; confirm right here that the
    // resident font is still that bounded font and covers them, so the theme
    // can never fall through to a Cached family load. Otherwise refuse.
    for (const char* text : {title, subtitle}) {
      if (!text || !CjkScript::needsCjkFont(text)) continue;
      if (!d.font || sdFontSystem.currentLoadedFontId() != d.font || !sdFontSystem.boundedUiFontReady(d.font) ||
          r.ensureSdCardFontReady(d.font, text, 3) != 0) {
        d.refused = true;
        return;
      }
    }
    const Rect rect{x, y, width, height};
    if (d.header) {
      GUI.drawHeaderAndDescribe(r, rect, title, subtitle, !branded, *d.header, branded);
    } else if (branded) {
      HeaderPainter::Inputs inputs;
      GUI.drawHeaderAndDescribe(r, rect, title, subtitle, false, inputs, true);
    } else {
      GUI.drawHeader(r, rect, title, subtitle);
    }
    if (d.headerDrawn) *d.headerDrawn = true;
  };
  // Predecoded rows only. Never load EPUB metadata or run JPEGDEC under Wi-Fi.
  env.drawCover = [](void* self, GfxRenderer& r, int x, int y, int w, int h) {
    const auto& frame = *static_cast<DrawContext*>(self)->frame;
    frame.coverSize = Home::drawSyncCover(r, frame.book.pathKey, x, y, w, h, frame.coverStats);
    return frame.coverSize != 0;
  };
  env.batteryPercent = std::min<int>(100, powerManager.getBatteryPercentage());
  env.drawRecentCover = [](void* self, GfxRenderer& r, unsigned index, int x, int y, int w, int h) {
    auto& d = *static_cast<DrawContext*>(self);
    if (index >= d.frame->recentCount) return false;
    const auto size = Home::drawSyncCover(r, d.frame->recentBooks[index].pathKey, x, y, w, h, d.frame->coverStats);
    if (size) {
      d.frame->coverSize = size;
      return true;
    }
    if (!d.frame->recentCovers[index][0]) return false;
    const bool drawn = Home::drawCachedCover(r, d.frame->recentCovers[index], x, y, w, h);
    if (!drawn) d.refused = true;
    return drawn;
  };
  env.drawCardImage = [](void* self, GfxRenderer& r, const char* cardId, int x, int y, int width, int height) {
    auto& d = *static_cast<DrawContext*>(self);
    const int drawn = Home::drawContentCardImage(r, d.frame->cards, cardId, x, y, width, height);
    // The shared painter calls only when a named image fits. A failed SD read
    // must not certify a frame missing that image or change the last panel.
    if (drawn <= 0) d.refused = true;
    return drawn;
  };

  switch (frame.surface) {
    case Surface::None:
      return false;
    case Surface::Home: {
      Home::HomeView view;
      view.isX3 = gpio.deviceIsX3();
      view.classicKeys = BoardConfig::isX4Classic();
      view.touchControls = gpio.hasTouchPanel();
      view.adaptiveTouchControls = view.touchControls;
      view.navigationBar = view.touchControls;
      view.moreKey = !view.touchControls;
      if (view.touchControls) view.touchTargets = &frame.targets;
      view.openBookKey = frame.book.pathKey;
      view.rows = frame.rows;
      view.count = frame.rowCount;
      view.recentBooks = frame.recentBooks;
      view.recentCount = frame.recentCount;
      view.agenda = &frame.agenda;
      view.selected = 0;  // the reader enters Pocket Daily on the first row
      view.reading = {frame.book.valid, frame.book.title, frame.book.author, frame.book.percent};
      view.glance = &frame.glance.glance;
      view.snapshotStale = frame.glanceStale;
      view.profile = frame.profile;
      view.strings = Home::deviceStrings();
      view.clock = frame.clock;
      view.face = static_cast<Home::HomeView::Face>(SETTINGS.homeClockStyle);
      const bool large = frame.profile.usesCustomWidgets()
                             ? frame.profile.showsWidget(DailyProfile::HomeWidget::Clock)
                             : frame.profile.shows(DailyProfile::HomeItem::ReadingDashboard) ||
                                   frame.profile.shows(DailyProfile::HomeItem::ClockCompact) ||
                                   frame.profile.deskClock();
      view.headerTime = SETTINGS.homeHeaderTime == 1 || (SETTINGS.homeHeaderTime == 0 && !large);
      Home::renderHome(renderer, view, env);
      break;
    }
    case Surface::Brief: {
      Home::BriefView view;
      // A sleep frame without the wake cue; the status line says it is a
      // preview, never that the reader is powered off while its radio is on.
      view.isSleep = true;
      view.fullScreenCover = true;
      view.headerMeta = nullptr;
      view.glance = &frame.glance.glance;
      view.reading = {frame.book.valid, frame.book.title, frame.book.author, frame.book.percent};
      view.sleepCover = SETTINGS.pocketDailySleepCover;
      view.pocketCard = &briefStudyCard(frame);
      if (const auto* cards = frame.cards.cards(); cards && cards->count) {
        view.pinnedCard = &cards->cards[0].card;
        view.pinnedHasImage = cards->cards[0].imagePath[0] != '\0';
      }
      view.snapshotStale = frame.glanceStale;
      view.status = tr(STR_POCKET_SLEEP_PREVIEW);
      view.profile = frame.profile;
      view.strings = Home::deviceStrings();
      Home::renderBrief(renderer, view, env);
      break;
    }
  }
  return !context.refused;
}
}  // namespace PocketDaily::Screen
