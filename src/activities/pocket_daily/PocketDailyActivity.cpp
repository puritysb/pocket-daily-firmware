#include "PocketDailyActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <DevButtonTrace.h>
#include <EpdFontFamily.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HalGPIO.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "components/UITheme.h"  // GUI (theme) + ThemeMetrics + Rect
#include "fontIds.h"
#include "pocket_daily/ContentActiveStore.h"
#include "pocket_daily/PocketAgendaStore.h"
#include "pocket_daily/PocketGlanceStore.h"
#include "pocket_daily/PocketProfileStore.h"
#include "pocket_daily/clippings/ClippingFile.h"
#include "pocket_daily/dev/WakeClockTrace.h"
#include "pocket_daily/home/DailyWord.h"
#include "pocket_daily/home/HomeCover.h"
#include "pocket_daily/home/HomeDrawing.h"
#include "pocket_daily/home/HomeInputs.h"
#include "pocket_daily/home/HomeRenderer.h"
#include "pocket_daily/home/ShelfCover.h"
#include "pocket_daily/learning_pack.h"
#include "pocket_daily/nearby_sync/ExchangeWindow.h"
#include "util/CjkScript.h"
#include "util/PowerWakeCue.h"
#include "util/SleepRefresh.h"
#include "util/UiCjkFont.h"
#if defined(POCKET_READER_TOOLS) && FREEINK_DEVICE_STICKY
#include "activities/pocket_daily/StickyAiActivity.h"
#endif

// The host preview has no board profile, so the shared drawing code carries the
// A4's insets itself. Keep the two copies equal.
static_assert(BoardConfig::EEGO_A4.displayWidth == PocketDaily::HomeDraw::kRoundedPanelHeight &&
              BoardConfig::EEGO_A4.displayHeight == PocketDaily::HomeDraw::kRoundedPanelWidth &&
              BoardConfig::EEGO_A4.viewableInsets.top == PocketDaily::HomeDraw::kRoundedPanelInsets.top &&
              BoardConfig::EEGO_A4.viewableInsets.right == PocketDaily::HomeDraw::kRoundedPanelInsets.right &&
              BoardConfig::EEGO_A4.viewableInsets.bottom == PocketDaily::HomeDraw::kRoundedPanelInsets.bottom &&
              BoardConfig::EEGO_A4.viewableInsets.left == PocketDaily::HomeDraw::kRoundedPanelInsets.left);

namespace {
// Drawing helpers live in pocket_daily/home/HomeDrawing (shared with the host
// preview). Pull them into this translation unit's unqualified scope.
using PocketDaily::HomeDraw::formatWeatherSnapshotDate;

// Home/Brief chrome has a stable UI family/size, independent of whichever
// reading font was resident before entering Pocket Daily. Preserve the existing
// coverage/fallback behavior when that family is absent or lacks a glyph.
int pocketUiFont(const GfxRenderer& renderer, const char* text, int fallback, EpdFontFamily::Style style) {
#ifdef ENABLE_DEV_REMOTE_FLASH
  const uint32_t started = millis();
#endif
  if (CjkScript::needsCjkFont(text))
    sdFontSystem.ensureUiFamilyLoaded(const_cast<GfxRenderer&>(renderer), "PocketSansWorld");
  const int result = UiCjkFont::fontForText(renderer, text, fallback, style, UiCjkFont::CoveragePolicy::RequireFull);
#ifdef ENABLE_DEV_REMOTE_FLASH
  Pocket::NearbySync::Window::noteHomeDetail(Pocket::NearbySync::Stats::PaintDetail::Resolver, millis() - started);
#endif
  return result;
}
// The device picks an installed SD CJK font for text the built-in fonts lack.
PocketDaily::HomeDraw::FontResolver deviceFonts(const GfxRenderer& renderer) {
  return {const_cast<GfxRenderer*>(&renderer),
          // FontResolver::pick is a fixed `void*` callback type shared with the
          // host preview; a `const void*` parameter would not convert to it.
          // cppcheck-suppress constParameterPointer
          [](void* context, const char* text, int fallback, EpdFontFamily::Style style) {
            return pocketUiFont(*static_cast<const GfxRenderer*>(context), text, fallback, style);
          }};
}

// True when the text contains Hangul / CJK / Kana codepoints — i.e. glyphs the
// Latin-only built-in UI fonts can't render (they'd show □). Used to swap to an
// installed SD CJK font for that line.
bool hasCJK(const char* s) {
  if (!s) return false;
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
  while (*p) {
    const unsigned char c = *p;
    if (c < 0x80) {
      p++;
      continue;
    }
    uint32_t cp = 0;
    int n = 0;
    if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      n = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      n = 2;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      n = 3;
    } else {
      p++;
      continue;
    }
    p++;
    for (int i = 0; i < n && *p; i++, p++) cp = (cp << 6) | (*p & 0x3F);
    if ((cp >= 0xAC00 && cp <= 0xD7A3) ||  // Hangul syllables
        (cp >= 0x1100 && cp <= 0x11FF) ||  // Hangul Jamo
        (cp >= 0x3040 && cp <= 0x30FF) ||  // Hiragana + Katakana
        (cp >= 0x4E00 && cp <= 0x9FFF))    // CJK unified ideographs
      return true;
  }
  return false;
}

}  // namespace

void PocketDailyActivity::onEnter() {
  Activity::onEnter();
#if defined(POCKET_READER_TOOLS) && FREEINK_CAP_TEMP_HUMIDITY
  envSensor.begin();
#endif
#ifdef ENABLE_DEV_REMOTE_FLASH
  Pocket::NearbySync::Window::beginHomePaint();
#endif
  appContent.load(nullptr, HalSystem::feedWatchdogIfRegistered);

  // Pocket is a hardware-shaped shell. Normalize it to the chassis portrait
  // coordinate system so edge and front-button affordances remain true even
  // when the preceding reader page used a rotated orientation.
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  // Same book as stock Home's first recent entry when no book is open; a book
  // deleted from the card drops out instead of offering a title it cannot open.
  continuePath = PocketDaily::Home::continueReadingPath();
  openFit = {};
  PocketDaily::Home::preparePanelCover(continuePath);

  exitToNearbySync = false;
  viewMode = ViewMode::Overview;
  choosingView = false;
  customizingHome = false;
  sleepFrame = SleepFrame::Awake;

  // Local books, cards and the daily word are the product. Pocket Daily never
  // holds the radio; the companion reaches the reader through Sync.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  // The app-provided weather/events glance is read from SD once, before the
  // first paint (no network). A missing or invalid record is the
  // normal "no weather yet" state.
  {
    RenderLock glanceLock(*this);
    if (!PocketDaily::AppGlance::load(glanceSnapshot)) glanceSnapshot.clear();
  }
  localStudyOffset = 0;
  const auto& profile = PocketDaily::DailyProfile::current();
  if (profile.showsWidget(PocketDaily::DailyProfile::HomeWidget::Quote)) latestQuote = ClippingFile::latestText();
  if (profile.shows(PocketDaily::DailyProfile::HomeItem::Calendar) ||
      profile.showsWidget(PocketDaily::DailyProfile::HomeWidget::Calendar)) {
    // A bounded ~1.4 KB snapshot belongs to the calendar activity, not its stack.
    agendaSnapshot = makeUniqueNoThrow<PocketDaily::Agenda::Snapshot>();
    if (agendaSnapshot)
      PocketDaily::Agenda::load(*agendaSnapshot);
    else
      LOG_ERR("POCKET", "Agenda allocation failed");
  }

  if (profile.usesRecentBooks()) {
    PocketDaily::Home::prepareLibrarySuggestion();
    // Larger than a task frame; allocate once before rendering, and release on exit.
    recentShelf = makeUniqueNoThrow<RecentShelf>();
    if (recentShelf)
      recentShelf->count =
          PocketDaily::Home::readRecentBooks(recentShelf->books, recentShelf->paths, recentShelf->covers);
    else
      LOG_ERR("POCKET", "Recent shelf allocation failed; Library remains available");
  }
  if (profile.dailyWord || profile.shows(PocketDaily::DailyProfile::HomeItem::Word)) buildLocalStudyCard();

  // Restore the open book's position in a manually ordered shelf without writing SD.
  overviewCursor = 0;
  const int initialCount = collectOverview(inputRows, kOverviewCap);
  for (int i = 0; recentShelf && i < initialCount; ++i) {
    const auto& row = inputRows[i];
    if (row.shelfPage && row.shelfIndex < recentShelf->count && continuePath == recentShelf->paths[row.shelfIndex]) {
      overviewCursor = i;
      break;
    }
  }
  readingCursor = overviewCursor;
  LOG_INF("POCKET", "Pocket reader onEnter (glance %s)", glanceSnapshot.savedEpoch ? "saved" : "none");
  // Paint Pocket immediately — local reading and carried cards need nothing.
  requestUpdate();
}

namespace {
constexpr time_t kDashboardClockInterval = 2;
#ifdef ENABLE_DEV_REMOTE_FLASH
constexpr time_t kDeskClockInterval = 1;
#else
constexpr time_t kDeskClockInterval = 2;
#endif
}  // namespace

void PocketDailyActivity::loop() {
  const bool needsTime = halClock.needsTimeCheck();
  if (needsTime != lastNeedsTime) {
    lastNeedsTime = needsTime;
    requestUpdate();
  }
  const auto refresh = clockRefresh.load();
  if (refresh == ClockRefresh::Day) {
    const auto clock = halClock.companionTime(time(nullptr));
    if (lastClockRefresh != refresh || clock.epoch / 60 != dailyMessageMinute) {
      dailyMessageMinute = clock.epoch / 60;
      const int16_t offset = clock.offsetMinutes != INT16_MIN ? clock.offsetMinutes : dailyMessageOffset.load();
      const uint32_t date = PocketDaily::Home::localDate(clock.epoch, offset);
      if (date != dailyMessageDate) {
        dailyMessageDate = date;
        requestUpdate();
      }
    }
  } else if (refresh != ClockRefresh::Off) {
    const time_t interval = refresh == ClockRefresh::Minute      ? 60
                            : refresh == ClockRefresh::Dashboard ? kDashboardClockInterval
                                                                 : kDeskClockInterval;
    const time_t now = halClock.companionTime(time(nullptr)).epoch;
    const time_t tick = now >= PocketDaily::AppGlance::MIN_EPOCH ? now / interval : 0;
    if (refresh != lastClockRefresh || tick != deskClockTick) {
      deskClockTick = tick;
      requestUpdate();
    }
  }
  lastClockRefresh = refresh;
  if (!mappedInput.wasAnyPressed() && !mappedInput.wasAnyReleased()) prepareVisibleCover();
  handleButtons();
}

void PocketDailyActivity::resumeReading() {
  // Leaving the book returns here (ActivityManager::leaveReader).
  if (!continuePath.empty()) activityManager.goToReaderFrom(ReaderReturn::PocketDaily, continuePath);
}

void PocketDailyActivity::onExit() {
  Activity::onExit();
  appContent.reset();
  recentShelf.reset();
  agendaSnapshot.reset();

  // Pocket Daily's reader/font lifetime fragments the X3's internal heap even
  // after every reloadable owner is released. Starting NimBLE in the same
  // process can therefore fail its contiguous-allocation preflight and appear
  // to bounce straight back to Pocket. Reboot directly into the Nearby
  // activity: the retained e-ink popup hides the short reset, while the clean
  // heap makes BLE startup deterministic.
  // onEnter turned the radio off and nothing here turns it on, so the other
  // exits are plain activity switches.
  if (exitToNearbySync) {
    silentRestartToPocketNearbySync();
    return;  // ESP.restart() does not return; keeps static analysis honest.
  }
}

bool PocketDailyActivity::findPocketCard(const char* cardId, PocketDaily::Card& out) const {
  if (!cardId || !cardId[0]) return false;
  if (const auto* appCards = appContent.cards()) {
    for (uint8_t i = 0; i < appCards->count; ++i) {
      if (strcmp(appCards->cards[i].card.cardId, cardId) == 0) {
        out = appCards->cards[i].card;
        return true;
      }
    }
  }
  if (localStudyCard.cardId[0] && strcmp(localStudyCard.cardId, cardId) == 0) {
    out = localStudyCard;
    return true;
  }
  return false;
}

int PocketDailyActivity::collectOverview(OverviewRow* out, int cap) const {
  auto cp = [](char* d, size_t n, const char* s) {
    strncpy(d, s, n - 1);
    d[n - 1] = '\0';
  };
  int n = 0;
  auto appendPocket = [&](const PocketDaily::Card& card) {
    if (n >= cap || !card.cardId[0]) return;
    OverviewRow& o = out[n++];
    memset(&o, 0, sizeof(o));
    cp(o.sid, sizeof(o.sid), card.cardId);
    // Shared with the Sync screen presenter (pocket_daily/home/HomeRenderer).
    cp(o.project, sizeof(o.project), PocketDaily::Home::cardRowTitle(card));
    PocketDaily::Home::cardRowActivity(card, o.activity, sizeof(o.activity));
    o.pocket = true;
  };

  // The local book, when one exists. This data lives entirely on SD.
  auto appendReading = [&]() {
    if (n >= cap) return;
    OverviewRow& o = out[n++];
    memset(&o, 0, sizeof(o));
    cp(o.sid, sizeof(o.sid), "local:reading");
    cp(o.project, sizeof(o.project), tr(STR_POCKET_CONTINUE_READING));
    const char* title = nullptr;
    const char* author = nullptr;
    for (const auto& book : RECENT_BOOKS.getBooks()) {
      if (book.path == continuePath) {
        title = book.title.c_str();
        author = book.author.c_str();
        break;
      }
    }
    if (!title || !title[0]) {
      const char* path = continuePath.c_str();
      const char* slash = strrchr(path, '/');
      title = slash ? slash + 1 : path;
    }
    snprintf(o.activity, sizeof(o.activity), "%s%s%s", title, author && author[0] ? " - " : "",
             author && author[0] ? author : "");
    o.reading = true;
  };

  // Study: active app cards, otherwise the firmware-authored daily word
  // (homeRowSources decides which, from the profile).
  const auto* appCards = appContent.cards();
  auto appendAppCards = [&]() {
    for (uint8_t i = 0; appCards && i < appCards->count && n < cap; ++i) {
      const int before = n;
      appendPocket(appCards->cards[i].card);
      if (n > before) {
        out[before].mine = true;
        out[before].hasImage = appCards->cards[i].imagePath[0] != '\0';
      }
    }
  };
  auto appendDailyWord = [&]() {
    const int before = n;
    appendPocket(localStudyCard);
    if (n > before) out[before].word = true;
  };

  // Pocket Daily profile (docs/pocket-profile-v1.md). Retired provider and
  // monitoring items still parse but never produce a row.
  PocketDaily::Home::RowAvailability available;
  available.book = !continuePath.empty();
  available.appCards = appCards && appCards->count;
  PocketDaily::Home::RowSource sources[PocketDaily::DailyProfile::HOME_ITEM_CAP];
  const int count = PocketDaily::Home::homeRowSources(PocketDaily::DailyProfile::current(), available, sources);
  for (int k = 0; k < count && n < cap; ++k) {
    switch (sources[k]) {
      case PocketDaily::Home::RowSource::Reading:
        appendReading();
        break;
      case PocketDaily::Home::RowSource::RecentBooks:
        for (uint8_t index = 0; index < std::max<int>(1, recentShelf ? recentShelf->count : 0) && n < cap; ++index) {
          out[n] = {};
          out[n].shelfPage = true;
          out[n++].shelfIndex = index;
        }
        break;
      case PocketDaily::Home::RowSource::Calendar:
        out[n] = {};
        out[n++].calendarPage = true;
        break;
      case PocketDaily::Home::RowSource::AppCards:
        appendAppCards();
        break;
      case PocketDaily::Home::RowSource::DailyWord:
        appendDailyWord();
        break;
      case PocketDaily::Home::RowSource::DeskClock:
        out[n] = {};
        out[n++].clockPage = true;
        break;
    }
  }
  return n;
}

uint32_t PocketDailyActivity::studyEpoch() const {
  return PocketDaily::Home::dailyWordEpoch(time(nullptr), glanceSnapshot.savedEpoch);
}

void PocketDailyActivity::buildLocalStudyCard() {
  // The daily word turns over at the companion's local midnight when a glance
  // carried its UTC offset, else at UTC midnight (shared with the Sync screen
  // presenter: pocket_daily/home/DailyWord).
  const uint32_t day = PocketDaily::Home::dailyWordDay(studyEpoch(), glanceSnapshot.utcOffsetMinutes);
  PocketDaily::Card card{};
  size_t index = 0;
  bool fromPack = false;
  PocketDaily::LearningPack::Record lesson{};
  if (localStudyPackRecordCount == 0) {
    PocketDaily::LearningPack::Metadata metadata{};
    if (PocketDaily::LearningPack::ensureAvailable(&metadata)) {
      localStudyPackVersion = metadata.contentVersion;
      localStudyPackRecordCount = metadata.recordCount;
    }
  }
  if (localStudyPackRecordCount) {
    index = (static_cast<size_t>(day) + localStudyOffset) % localStudyPackRecordCount;
    if (PocketDaily::LearningPack::readRecord(static_cast<uint32_t>(index), lesson)) {
      fromPack = true;
      PocketDaily::Home::packDailyWord(lesson, localStudyPackVersion, card);
    }
  }
  if (!fromPack) index = PocketDaily::Home::builtInDailyWord(day, localStudyOffset, card);
  PocketDaily::Home::finishDailyWord(card);

  {
    RenderLock studyLock(*this);
    localStudyCard = card;
  }
  LOG_INF("POCKET", "offline JP lesson ready: source=%s day=%lu index=%u", fromPack ? "sd-pack" : "firmware",
          (unsigned long)day, (unsigned)index);
}

void PocketDailyActivity::handleButtons() {
  using Btn = MappedInputManager::Button;

  const bool touchControls = gpio.hasTouchPanel();
  int tapX = 0;
  int tapY = 0;
  int footer = -1;
  bool tapContent = false;
  int tappedShelf = -1;
  float touchX = 0;
  float touchY = 0;
  if (touchControls && gpio.wasTouchTap(touchX, touchY)) {
    RenderLock lock(*this);
    if (mappedInput.wasScreenTapped(tapX, tapY)) {
      using Layout = PocketDaily::HomeDraw::TouchActionLayout;
      const auto layout = customizingHome                     ? Layout::FourSlots
                          : viewMode == ViewMode::Card        ? Layout::Adaptive
                          : choosingView || dashboardCalendar ? Layout::FullWidth
                                                              : Layout::Navigation;
      const auto orientation = renderer.getOrientation();
      if (touchFooterLandscape) {
        // The activity owns portrait coordinates even while its desk clock is painted sideways.
        const int rotatedX = renderer.getScreenHeight() - 1 - tapY;
        tapY = tapX;
        tapX = rotatedX;
        renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      }
      footer = PocketDaily::HomeDraw::touchActionAt(renderer, tapX, tapY, layout);
#if defined(POCKET_READER_TOOLS) && FREEINK_DEVICE_STICKY
      if (!customizingHome && !choosingView && viewMode == ViewMode::Overview && tapY < 48 &&
          tapX >= renderer.getScreenWidth() - 104) {
        renderer.setOrientation(orientation);
        openStickyAi();
        return;
      }
#endif
      tapContent = tapY < PocketDaily::HomeDraw::touchActionsTop(renderer, layout) &&
                   tapY >= UITheme::getInstance().getMetrics().topPadding;
      if (layout == Layout::Navigation) {
        // Keep card choices and the full-width Back key independent of Home.
        if (footer == 0)
          footer = 1;
        else if (footer == 1)
          footer = 3;
      }
      if (viewMode == ViewMode::Overview && !choosingView && !customizingHome && tapContent) {
        const auto day = touchTargets.dayAt(tapX, tapY);
        if (day) {
          dashboardCalendar = PocketDaily::DailyProfile::current().usesCustomWidgets() || touchTargets.bookTop >= 0 ||
                              dashboardCalendar;
          browsingCalendar = true;
          calendarSelection = day;
          renderer.setOrientation(orientation);
          requestUpdate();
          return;
        }
        if (touchTargets.books.reading) {
          tappedShelf = touchTargets.books.indexAt(tapX, tapY);
          tapContent = tappedShelf >= 0;
        } else if (PocketDaily::DailyProfile::current().usesCustomWidgets() || touchTargets.cellW > 0 ||
                   dashboardCalendar)
          tapContent = false;
      }
      renderer.setOrientation(orientation);
    }
  }

  // On button-only readers the Home labels follow the physical front positions.
  if (gpio.wasPressed(HalGPIO::BTN_BACK)) backPressMs = millis();

  // Cards are local: a press answers the daily word or closes the card.
  if (viewMode == ViewMode::Card) {
    PocketDaily::Card pocket{};
    if (!findPocketCard(cardSid, pocket)) {
      // The card changed underneath (for example the daily word turned over).
      cardSid[0] = '\0';
      viewMode = ViewMode::Overview;
      requestUpdate();
      return;
    }
    if (touchControls) {
      if (footer == 0 || mappedInput.wasReleased(Btn::Back) || mappedInput.wasHomeGesture())
        closePocketCard(pocket);
      else if (footer > 0 && footer <= pocket.choiceCount)
        applyPocketChoice(pocket, footer - 1);
      return;
    }
    const int raw = mappedInput.getPressedFrontButton();
    if (raw == HalGPIO::BTN_BACK) {
      closePocketCard(pocket);
    } else {
      int pos = -1;
      if (raw == HalGPIO::BTN_CONFIRM)
        pos = 0;
      else if (raw == HalGPIO::BTN_LEFT)
        pos = 1;
      else if (raw == HalGPIO::BTN_RIGHT)
        pos = 2;
      if (pos >= 0 && pos < pocket.choiceCount) applyPocketChoice(pocket, pos);
    }
    return;
  }

  // A reader with interrupted touch still has a way out using its page keys.
  constexpr unsigned long homeShortcutHoldMs = 800;
  if (customizingHome) {
    using namespace PocketDaily::DailyProfile;
    RenderLock lock(*this);
    if (footer == 0 || gpio.wasReleased(HalGPIO::BTN_BACK) || mappedInput.wasReleased(Btn::Back) ||
        mappedInput.wasHomeGesture()) {
      customizingHome = false;
      requestUpdate();
      return;
    }
    const int total = HOME_WIDGET_MAX_ID + (touchControls ? 0 : 2);
    const bool quickSave = !touchControls && mappedInput.wasLongPressed(Btn::Confirm, homeShortcutHoldMs);
    const bool confirm = !touchControls && mappedInput.wasReleased(Btn::Confirm);
    const bool reset = footer == 1 || (confirm && customCursor == HOME_WIDGET_MAX_ID + 1);
    if (quickSave || reset || footer == 2 || (confirm && customCursor == HOME_WIDGET_MAX_ID)) {
      auto candidate = customDraft;
      if (reset) candidate.homeWidgetCount = 0;
      const auto result = save(candidate, customGeneration);
      if (result == SaveResult::Ok) {
        customizingHome = false;
        overviewCursor = readingCursor = 0;
        latestQuote = candidate.showsWidget(HomeWidget::Quote) ? ClippingFile::latestText() : std::string{};
        if (candidate.showsWidget(HomeWidget::Calendar) && !agendaSnapshot) {
          agendaSnapshot = makeUniqueNoThrow<PocketDaily::Agenda::Snapshot>();
          if (agendaSnapshot) PocketDaily::Agenda::load(*agendaSnapshot);
        }
      } else
        customError = result == SaveResult::Conflict ? tr(STR_WIDGET_STALE) : tr(STR_WIDGET_ERROR);
      requestUpdate();
      return;
    }
    const bool previous = mappedInput.wasReleased(Btn::Up);
    const bool next = mappedInput.wasReleased(Btn::Down);
    if (footer == 3 || previous || next) {
      if (footer == 3) {
        customCursor = (customCursor / customPageSize + 1) * customPageSize;
        if (customCursor >= total) customCursor = 0;
      } else
        customCursor = (customCursor + (previous ? total - 1 : 1)) % total;
      customError = nullptr;
      requestUpdate();
      return;
    }
    int direction = 0;
    bool edit = confirm;
    if (!touchControls && (gpio.wasReleased(HalGPIO::BTN_LEFT) || gpio.wasReleased(HalGPIO::BTN_RIGHT))) {
      direction = gpio.wasReleased(HalGPIO::BTN_LEFT) ? -1 : 1;
      edit = true;
    }
    if (tapContent) {
      const auto insets = PocketDaily::HomeDraw::panelInsets(renderer);
      const int right = renderer.getScreenWidth() -
                        std::max({UITheme::getInstance().getMetrics().contentSidePadding, insets.left, insets.right});
      for (int i = 0; i < customRowCount; ++i) {
        const auto& row = customRows[i];
        if (tapY < row.top || tapY >= row.bottom) continue;
        customCursor = row.index;
        if (customCursor < customDraft.homeWidgetCount && tapX >= right - 120) direction = tapX >= right - 60 ? 1 : -1;
        edit = true;
        break;
      }
    }
    if (edit) {
      customError = nullptr;
      if (customDraft.editWidget(customCursor, direction)) {
        if (direction) customCursor += direction;
      } else if (!direction)
        customError = tr(STR_WIDGET_LIMIT);
      requestUpdate();
    }
    return;
  }
  if (touchControls) {
    // Up/Down identify the wired keys (left/right on X4 Pro). PageBack and
    // PageForward are reading actions that can change with settings and rotation.
    constexpr auto crossPointKey = Btn::Up;
    constexpr auto syncKey = Btn::Down;
    const bool crossPointPressed = mappedInput.isPressed(crossPointKey);
    const bool syncPressed = mappedInput.isPressed(syncKey);
    const bool back = footer == 0 || mappedInput.wasReleased(Btn::Back) || mappedInput.wasHomeGesture();
    const bool crossPointHold =
        !back && crossPointPressed && !syncPressed && mappedInput.wasLongPressed(crossPointKey, homeShortcutHoldMs);
    if (back || crossPointHold) {
      if (crossPointHold) LOG_DBG("POCKET", "Home shortcut: BTN_UP");
      if (choosingView) {
        choosingView = false;
        customizingHome = false;
        requestUpdate();
      } else if (browsingCalendar) {
        RenderLock lock(*this);
        browsingCalendar = false;
        dashboardCalendar = false;
        calendarOffset = 0;
        calendarSelection = 0;
        requestUpdate();
      } else if (crossPointHold) {
        activityManager.goHome();
      }
      return;
    }
    const bool syncHold =
        footer != 3 && syncPressed && !crossPointPressed && mappedInput.wasLongPressed(syncKey, homeShortcutHoldMs);
    if (footer == 3 || syncHold) {
      if (syncHold) LOG_DBG("POCKET", "Home shortcut: BTN_DOWN opens Sync");
      exitToNearbySync = true;
      activityManager.goToPocketNearbySync();
      return;
    }
    if (footer == 1 && !choosingView) {
      activityManager.goToLibrary();
      return;
    }
  }

  // ── OVERVIEW: one Reading/Study carousel + explicit Library/Sync ──
  if (!touchControls && halClock.needsTimeCheck() && !choosingView && gpio.wasReleased(HalGPIO::BTN_RIGHT)) {
    silentRestartToClockWifi();
    return;
  }
  OverviewRow* const rows = inputRows;
  const int n = collectOverview(rows, kOverviewCap);
  const int selected = overviewCursor >= 0 && overviewCursor < n ? overviewCursor : 0;

  uint8_t groups[kOverviewCap]{};
  for (int i = 0; i < n; ++i)
    groups[i] = static_cast<uint8_t>(
        PocketDaily::Home::homeSection(rows[i].reading, rows[i].shelfPage, rows[i].clockPage, rows[i].calendarPage));
  uint8_t starts[4]{};
  const int sections = PocketDaily::Home::homeSectionStarts(groups, n, starts, 4);
  if (n > 0 && groups[selected] == static_cast<uint8_t>(PocketDaily::Home::Section::Reading)) readingCursor = selected;
  constexpr int baseActions = 4;
  const int choices = baseActions + (sections > 1 ? sections : 0);
  const auto swipe = touchControls ? mappedInput.wasSwipe() : MappedInputManager::SwipeDir::None;
  const bool previous = mappedInput.wasReleased(Btn::Up) || swipe == MappedInputManager::SwipeDir::Right;
  const bool next = mappedInput.wasReleased(Btn::Down) || swipe == MappedInputManager::SwipeDir::Left;
  const bool confirm = touchControls ? mappedInput.wasReleased(Btn::Confirm) : gpio.wasReleased(HalGPIO::BTN_CONFIRM);
  if (choosingView) {
    if (previous || next) {
      viewChoice = (viewChoice + (previous ? choices - 1 : 1)) % choices;
      requestUpdate();
      return;
    }
    int tappedView = -1;
    if (tapContent) {
      RenderLock lock(*this);
      for (int i = 0; i < choices; ++i) {
        if (tapY >= touchViewTargets[i][0] && tapY < touchViewTargets[i][1]) tappedView = i;
      }
    }
    if (confirm || tappedView >= 0) {
      if (tappedView >= 0) viewChoice = tappedView;
      choosingView = false;
      customizingHome = false;
      browsingCalendar = false;
      calendarSelection = 0;
      if (viewChoice == 0) {
        activityManager.goToSettings();
        return;
      }
      if (viewChoice == 1) {
        activityManager.goToFileBrowser();
        return;
      }
      if (viewChoice == 2) {
        activityManager.goHome();
        return;
      }
      if (viewChoice == 3) {
        beginHomeCustomizer();
        requestUpdate();
        return;
      }
      if (viewChoice >= choices) {
        requestUpdate();
        return;
      }
      overviewCursor = starts[viewChoice - baseActions];
      if (groups[overviewCursor] == static_cast<uint8_t>(PocketDaily::Home::Section::Reading) && readingCursor >= 0 &&
          readingCursor < n && groups[readingCursor] == groups[overviewCursor])
        overviewCursor = readingCursor;
      requestUpdate();
      return;
    }
    if (gpio.wasReleased(HalGPIO::BTN_BACK) || gpio.wasReleased(HalGPIO::BTN_LEFT)) {
      choosingView = false;
      customizingHome = false;
      requestUpdate();
      return;
    }
  }
  if (footer == 2 || (!touchControls && !browsingCalendar && backPressMs && gpio.wasReleased(HalGPIO::BTN_BACK))) {
    choosingView = true;
    viewChoice = 0;
    requestUpdate();
    return;
  }
  if (!touchControls && gpio.wasReleased(HalGPIO::BTN_LEFT)) {
    if (sections < 2) {
      activityManager.goToLibrary();
      return;
    }
    choosingView = true;
    viewChoice = 0;
    for (int i = 0; i < sections; ++i)
      if (groups[starts[i]] == groups[selected]) viewChoice = i + baseActions;
    requestUpdate();
    return;
  }
  if (n > 0 && (rows[selected].calendarPage || dashboardCalendar) && browsingCalendar) {
    if (previous || next) {
      RenderLock lock(*this);
      calendarSelection = PocketDaily::Agenda::shiftDate(calendarSelection, next ? 1 : -1);
      requestUpdate();
      return;
    }
    if ((gpio.wasReleased(HalGPIO::BTN_BACK) && backPressMs != 0) || confirm || tapContent) {
      RenderLock lock(*this);
      browsingCalendar = false;
      dashboardCalendar = false;
      calendarOffset = 0;
      calendarSelection = 0;
      requestUpdate();
      return;
    }
  }
  // Reading and Study are one content carousel. The side keys move through
  // it; Confirm always opens exactly what the panel currently shows.
  if (previous && n > 1) {
#ifdef ENABLE_DEV_REMOTE_FLASH
    DevButtonTrace::action(DevButtonTrace::HomePrev);
#endif
    overviewCursor = PocketDaily::Home::stepHomeSection(groups, n, selected, -1);
    requestUpdate();
    return;
  }
  if (next && n > 1) {
#ifdef ENABLE_DEV_REMOTE_FLASH
    DevButtonTrace::action(DevButtonTrace::HomeNext);
#endif
    overviewCursor = PocketDaily::Home::stepHomeSection(groups, n, selected, 1);
    requestUpdate();
    return;
  }
  if ((confirm || tapContent) && n > 0) {
#ifdef ENABLE_DEV_REMOTE_FLASH
    DevButtonTrace::action(DevButtonTrace::HomeSelect);
#endif
    if (rows[selected].shelfPage) {
      const auto index = tappedShelf >= 0 ? tappedShelf : rows[selected].shelfIndex;
      if (recentShelf && index < recentShelf->count && Storage.exists(recentShelf->paths[index]))
        activityManager.goToReaderFrom(ReaderReturn::PocketDaily, recentShelf->paths[index]);
      else
        activityManager.goToLibrary();
      return;
    }
    if (rows[selected].calendarPage) {
      RenderLock lock(*this);
      browsingCalendar = true;
      const auto clock = halClock.companionTime(time(nullptr));
      calendarSelection = PocketDaily::Home::readDeskClock(glanceSnapshot, clock.epoch, clock.offsetMinutes).date;
      if (!calendarSelection && agendaSnapshot && agendaSnapshot->dayCount)
        calendarSelection = agendaSnapshot->days[0].date;
      requestUpdate();
      return;
    }
    if (rows[selected].reading || rows[selected].clockPage) {
      if (continuePath.empty())
        activityManager.goToLibrary();
      else
        resumeReading();
    } else if (rows[selected].pocket) {
      strncpy(cardSid, rows[selected].sid, sizeof(cardSid) - 1);
      cardSid[sizeof(cardSid) - 1] = '\0';
      viewMode = ViewMode::Card;
      requestUpdate();
    }
    return;
  }
  // Sync opens Pocket Nearby Sync, where the companion sends cards, the
  // profile and the weather/events glance.
  if ((!touchControls && gpio.wasReleased(HalGPIO::BTN_RIGHT)) || (confirm && n == 0)) {
    exitToNearbySync = true;
    activityManager.goToPocketNearbySync();
    return;
  }
  // With neither a book nor a card row the ambient Daily Brief is the face;
  // Confirm there resumes the open book.
  if (ambientGlanceShown && (confirm || tapContent) && !continuePath.empty()) {
    resumeReading();
    return;
  }
}

bool PocketDailyActivity::closePocketCard(const PocketDaily::Card& card) {
  if (millis() - lastDecisionMs < kDecisionCooldownMs || !card.cardId[0]) return false;
  // Back/Later on a card simply closes it; nothing is queued anywhere.
  lastDecisionMs = millis();
  cardSid[0] = '\0';
  viewMode = ViewMode::Overview;
  backPressMs = 0;
  requestUpdate();
  return true;
}

bool PocketDailyActivity::applyPocketChoice(const PocketDaily::Card& card, int selectedCursor) {
  if (millis() - lastDecisionMs < kDecisionCooldownMs || selectedCursor < 0 || selectedCursor >= card.choiceCount)
    return false;
  const auto& choice = card.choices[selectedCursor];
  if (!card.cardId[0] || !choice.id[0]) return false;
  // Only the local daily word carries choices. Again keeps today's word; Next
  // and Known move through the offline deck immediately.
  if (strcmp(card.module, "local") == 0 && (strcmp(choice.id, "next") == 0 || strcmp(choice.id, "known") == 0)) {
    ++localStudyOffset;
    buildLocalStudyCard();
  }
  lastDecisionMs = millis();
  cardSid[0] = '\0';
  viewMode = ViewMode::Overview;
  backPressMs = 0;
  requestUpdate();
  return true;
}

int PocketDailyActivity::fontForText(int uiFontId, const char* text) const {
  return pocketUiFont(renderer, text, uiFontId, EpdFontFamily::REGULAR);
}

void PocketDailyActivity::preparePersonalSnapshot() {
  // A glance saved on an earlier local day drops that day's schedule and past
  // forecast days (shared with the Sync screen presenter).
  PocketDaily::Home::rollGlanceToToday(glanceSnapshot, time(nullptr));

  memset(&renderPocketSnapshot, 0, sizeof(renderPocketSnapshot));
  if (const auto* appCards = appContent.cards(); appCards && appCards->count)
    renderPocketSnapshot = appCards->cards[0].card;
  else if (localStudyCard.cardId[0] && PocketDaily::DailyProfile::current().dailyWord)
    renderPocketSnapshot = localStudyCard;

  // Title, author and percent are shared with the Sync screen presenter
  // (pocket_daily/home/HomeInputs); only the cover path is Pocket's own.
  renderReadingSnapshot.clear();
  PocketDaily::Home::readOpenBook(renderReadingSnapshot);
  PocketDaily::Home::openBookCoverPath(renderReadingSnapshot.coverBmpPath, sizeof(renderReadingSnapshot.coverBmpPath));
}

const char* PocketDailyActivity::CoverFit::select(const std::string& book, int w, int h, const char* fallback) {
  if (width != w || height != h) {
    width = w;
    height = h;
    // A cached cover goes straight into this paint. Showing the rescaled
    // fallback first leaves its pattern under the final cover.
    path = PocketDaily::Home::cachedFittedCover(book, w - 4, h - 4);
    pending = path.empty();
  }
  return pending || path.empty() ? fallback : path.c_str();
}

bool PocketDailyActivity::CoverFit::prepare(const std::string& book) {
  pending = false;
  path = PocketDaily::Home::prepareFittedCover(book, width - 4, height - 4);
  return !path.empty();
}

void PocketDailyActivity::prepareVisibleCover() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock() || customizingHome || choosingView) return;
  if (openFit.pending) {
    if (openFit.prepare(continuePath)) {
      firstOverviewPaint = true;  // replaces the rescaled fallback
      requestUpdate();
    }
    return;
  }
  if (!recentShelf) return;
  for (unsigned i = 0; i < recentShelf->count; ++i) {
    auto& fit = recentShelf->fits[i];
    if (!fit.pending) continue;
    if (fit.prepare(recentShelf->paths[i])) requestUpdate();
    return;
  }
}

bool PocketDailyActivity::drawReadingCover(int x, int y, int width, int height) const {
  if (width <= 12 || height <= 18) return false;
#ifdef ENABLE_DEV_REMOTE_FLASH
  const uint32_t coverStart = millis();
#endif
  const char* path = openFit.select(continuePath, width, height, renderReadingSnapshot.coverBmpPath);
  const bool coverDrawn = PocketDaily::Home::drawCachedCover(renderer, path, x, y, width, height, true);
  // Without art the shared renderer draws a title card instead.
#ifdef ENABLE_DEV_REMOTE_FLASH
  Pocket::NearbySync::Window::noteHomeCover(millis() - coverStart);
#endif
  return coverDrawn;
}

void PocketDailyActivity::drawBrandedHeader(const char* title, const char* subtitle) const {
  const auto& m = UITheme::getInstance().getMetrics();
  const int w = renderer.getScreenWidth();
  const Rect r{0, m.topPadding, w, m.headerHeight};
  // Product identity is Pocket itself; card titles are content.
  GUI.drawHeader(renderer, r, title, subtitle);
}

PocketDaily::Home::Strings PocketDailyActivity::homeStrings() { return PocketDaily::Home::deviceStrings(); }

PocketDaily::Home::Env PocketDailyActivity::homeEnv() const {
  PocketDaily::Home::Env env;
  env.metrics = PocketDaily::Home::deviceMetrics();
  env.text = {const_cast<PocketDailyActivity*>(this),
              [](void* self, const char* text, int fallback, EpdFontFamily::Style) {
                return static_cast<PocketDailyActivity*>(self)->fontForText(fallback, text);
              }};
  env.labels = deviceFonts(renderer);
  env.context = const_cast<PocketDailyActivity*>(this);
  env.drawHeader = [](void* self, const GfxRenderer& renderer, int x, int y, int width, int height, const char* title,
                      const char* subtitle, bool branded) {
    (void)self;
    // Product identity is Pocket itself.
#ifdef ENABLE_DEV_REMOTE_FLASH
    const uint32_t started = millis();
#endif
    const Rect rect{x, y, width, height};
    if (branded) {
      HeaderPainter::Inputs inputs;
      GUI.drawHeaderAndDescribe(renderer, rect, title, subtitle, false, inputs, true);
    } else {
      GUI.drawHeader(renderer, rect, title, subtitle);
    }
#ifdef ENABLE_DEV_REMOTE_FLASH
    Pocket::NearbySync::Window::noteHomeDetail(Pocket::NearbySync::Stats::PaintDetail::Header, millis() - started);
#endif
  };
  env.drawCover = [](void* self, GfxRenderer&, int x, int y, int width, int height) {
    return static_cast<PocketDailyActivity*>(self)->drawReadingCover(x, y, width, height);
  };
  env.drawFullCover = [](void* self, GfxRenderer& r, int width, int height) {
    const auto* activity = static_cast<PocketDailyActivity*>(self);
    const char* path = activity->renderReadingSnapshot.coverBmpPath;
    if (!path[0]) return false;
    HalFile file = Storage.open(path, O_RDONLY);
    if (!file) return false;
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
    // Panel-fit artwork has already been quantized at display resolution.
    if (strstr(path, "/fit2_") && bitmap.getWidth() <= width && bitmap.getHeight() <= height)
      return r.drawBitmap(bitmap, (width - bitmap.getWidth()) / 2, (height - bitmap.getHeight()) / 2, bitmap.getWidth(),
                          bitmap.getHeight());
    return PocketDaily::Home::drawFullCover(r, bitmap, width, height);
  };
  env.batteryPercent = std::min<int>(100, powerManager.getBatteryPercentage());
  env.drawRecentCover = [](void* self, GfxRenderer& r, unsigned index, int x, int y, int w, int h) {
    const auto* activity = static_cast<PocketDailyActivity*>(self);
    return activity->recentShelf && index < activity->recentShelf->count &&
           PocketDaily::Home::drawCachedCover(
               r,
               activity->recentShelf->fits[index].select(activity->recentShelf->paths[index], w, h,
                                                         activity->recentShelf->covers[index]),
               x, y, w, h);
  };
  env.drawCardImage = [](void* self, GfxRenderer&, const char* cardId, int x, int y, int width, int height) {
    return static_cast<PocketDailyActivity*>(self)->drawAppCardImage(cardId, x, y, width, height);
  };
  return env;
}

void PocketDailyActivity::beginHomeCustomizer() {
  using namespace PocketDaily::DailyProfile;
  RenderLock lock(*this);
  customGeneration = generation();
  customDraft = current();
  customCursor = 0;
  customError = nullptr;
  customRowCount = 0;
  touchFooterLandscape = false;
  dashboardCalendar = false;
  clockRefresh.store(ClockRefresh::Off);
  if (customDraft.homeWidgetCount == 0) {
    auto add = [&](HomeWidget w) {
      if (customDraft.homeWidgetCount < HOME_WIDGET_CAP && !customDraft.showsWidget(w))
        customDraft.homeWidgets[customDraft.homeWidgetCount++] = w;
    };
    if (customDraft.shows(HomeItem::ReadingDashboard)) {
      add(HomeWidget::Clock);
      add(HomeWidget::Calendar);
      add(HomeWidget::Book);
    } else {
      if (customDraft.shows(HomeItem::ClockCompact)) add(HomeWidget::Clock);
      if (customDraft.weather == WeatherPanel::Top) add(HomeWidget::Weather);
      add(HomeWidget::Book);
      if (customDraft.weather == WeatherPanel::Bottom) add(HomeWidget::Weather);
      if (customDraft.nextEvent) add(HomeWidget::NextEvent);
    }
    if (customDraft.dailyMessage) add(HomeWidget::DailyMessage);
    if (customDraft.homeWidgetCount == 0) add(HomeWidget::Book);
  }
  customizingHome = true;
}

void PocketDailyActivity::renderHomeCustomizer() {
  using namespace PocketDaily::DailyProfile;
  const auto insets = PocketDaily::HomeDraw::panelInsets(renderer);
  const auto& m = UITheme::getInstance().getMetrics();
  const int w = renderer.getScreenWidth();
  const int pad = std::max({m.contentSidePadding, insets.left, insets.right});
  const int topY = std::max(m.topPadding, insets.top);
  const bool touch = gpio.hasTouchPanel();
  using Layout = PocketDaily::HomeDraw::TouchActionLayout;
  renderer.clearScreen();
  const auto env = homeEnv();
  int bottom = PocketDaily::HomeDraw::touchActionsTop(renderer, Layout::FourSlots);
  if (!touch) {
    // Reserve a separate line so paging and validation messages never hide Save.
    const char* saveHint = tr(STR_WIDGET_HOLD_SAVE);
    constexpr auto bold = EpdFontFamily::BOLD;
    const int font = env.labels.resolve(saveHint, SMALL_FONT_ID, bold);
    const int textWidth = renderer.getTextWidth(font, saveHint, bold);
    bottom = renderer.getScreenHeight() - insets.bottom - renderer.getLineHeight(font) - 20;
    renderer.drawLine(pad, bottom, w - pad, bottom);
    renderer.drawText(font, (w - textWidth) / 2, bottom + 8, saveHint, true, bold);
  }
  const int titleFont = env.labels.resolve(tr(STR_WIDGET_EDIT), UI_12_FONT_ID);
  renderer.drawText(titleFont, pad, topY + 6, tr(STR_WIDGET_EDIT), true, EpdFontFamily::BOLD);
  const int subY = topY + renderer.getLineHeight(titleFont) + 12;
  const char* hint = customError ? customError : (touch ? tr(STR_WIDGET_TAP) : tr(STR_WIDGET_KEYS));
  const int small = env.labels.resolve(hint, SMALL_FONT_ID);
  renderer.drawText(small, pad, subY, renderer.truncatedText(small, hint, w - 2 * pad).c_str(), true);
  int y = subY + renderer.getLineHeight(small) + 8;
  const int total = HOME_WIDGET_MAX_ID + (touch ? 0 : 2);
  customPageSize = std::clamp((bottom - y) / (touch ? 62 : 46), 1, total);
  const int start = customCursor / customPageSize * customPageSize;
  const int rowH = std::min(78, (bottom - y) / customPageSize);
  char counter[32];
  snprintf(counter, sizeof(counter), "%d/%d   %d/%d", int(customDraft.homeWidgetCount), int(HOME_WIDGET_CAP),
           start / customPageSize + 1, (total + customPageSize - 1) / customPageSize);
  renderer.drawText(SMALL_FONT_ID, w - pad - renderer.getTextWidth(SMALL_FONT_ID, counter), topY + 6, counter, true);
  customRowCount = 0;
  for (int i = start; i < std::min(start + customPageSize, total); ++i) {
    const bool active = i < customDraft.homeWidgetCount;
    const bool selected = !touch && i == customCursor;
    const char* name = i == HOME_WIDGET_MAX_ID ? tr(STR_WIDGET_SAVE) : tr(STR_WIDGET_RESET);
    if (i < HOME_WIDGET_MAX_ID) {
      switch (customDraft.widgetAtRow(i)) {
        case HomeWidget::Clock:
          name = tr(STR_CLOCK);
          break;
        case HomeWidget::Calendar:
          name = tr(STR_POCKET_CALENDAR);
          break;
        case HomeWidget::Book:
          name = tr(STR_BOOK);
          break;
        case HomeWidget::Weather:
          name = tr(STR_POCKET_WEATHER);
          break;
        case HomeWidget::NextEvent:
          name = tr(STR_WIDGET_EVENT);
          break;
        case HomeWidget::DailyMessage:
          name = tr(STR_WIDGET_MESSAGE);
          break;
        case HomeWidget::Photo:
          name = tr(STR_WIDGET_PHOTO);
          break;
        case HomeWidget::ReadingTime:
          name = tr(STR_WIDGET_TIME);
          break;
        case HomeWidget::Quote:
          name = tr(STR_WIDGET_QUOTE);
          break;
        case HomeWidget::Progress:
          name = tr(STR_WIDGET_PROGRESS);
          break;
        case HomeWidget::Cover:
          name = tr(STR_WIDGET_COVER);
          break;
        case HomeWidget::Photo2:
          name = tr(STR_WIDGET_SECOND);
          break;
      }
    }
    if (touch) customRows[customRowCount++] = {y, y + rowH, i};
    if (selected)
      renderer.fillRect(pad, y, w - 2 * pad, rowH, true);
    else
      renderer.drawLine(pad, y, w - pad, y);
    const int font = env.labels.resolve(name, UI_12_FONT_ID);
    const int ty = y + (rowH - renderer.getLineHeight(font)) / 2;
    if (i < HOME_WIDGET_MAX_ID) renderer.drawText(UI_12_FONT_ID, pad + 6, ty, active ? "-" : "+", !selected);
    renderer.drawText(font, pad + 36, ty,
                      renderer.truncatedText(font, name, w - 2 * pad - 40 - (active ? 120 : 0)).c_str(), !selected);
    if (active) {
      if (i > 0) renderer.drawText(UI_12_FONT_ID, w - pad - 98, ty, "<", !selected);
      if (i + 1 < customDraft.homeWidgetCount) renderer.drawText(UI_12_FONT_ID, w - pad - 38, ty, ">", !selected);
    }
    y += rowH;
  }
  if (touch)
    PocketDaily::HomeDraw::drawTouchActions(renderer, env.labels, tr(STR_CANCEL), tr(STR_WIDGET_RESET),
                                            tr(STR_WIDGET_SAVE), customPageSize < total ? tr(STR_TOOL_MORE) : nullptr,
                                            Layout::FourSlots);
  renderer.displayBuffer();
}

void PocketDailyActivity::renderOverview(const OverviewRow* rows, int n) {
  if (customizingHome) {
    renderHomeCustomizer();
    return;
  }
#ifdef ENABLE_DEV_REMOTE_FLASH
  const uint32_t composeStart = millis();
#endif
  const auto& profile = PocketDaily::DailyProfile::current();
  const time_t systemTime = time(nullptr);
  const int selected = overviewCursor >= 0 && overviewCursor < n ? overviewCursor : 0;
  const bool fullClock = n > 0 && rows[selected].clockPage;
  using PocketDaily::DailyProfile::HomeItem;
  const bool dashboard = n > 0 && rows[selected].shelfPage && profile.shows(HomeItem::ReadingDashboard);
  const bool compactClock =
      profile.usesCustomWidgets() || dashboard ||
      (n > 0 && (rows[selected].reading || rows[selected].shelfPage) && profile.shows(HomeItem::ClockCompact));
  const bool calendarPage = n > 0 && rows[selected].calendarPage;
  const bool largeClock = profile.usesCustomWidgets()
                              ? profile.showsWidget(PocketDaily::DailyProfile::HomeWidget::Clock)
                              : compactClock || fullClock;
  const bool headerTime = SETTINGS.homeHeaderTime == 1 || (SETTINGS.homeHeaderTime == 0 && !largeClock);
  const bool flip = SETTINGS.homeClockStyle == 2;
  const bool needsClock = headerTime || fullClock || compactClock || calendarPage || profile.dailyMessage;
  const auto clock = needsClock ? halClock.companionTime(systemTime)
                                : HalClock::CompanionTime{systemTime, HalClock::UNSPECIFIED_OFFSET};
  const time_t now = clock.epoch;
  if (fullClock || dashboard) {
    // Clock ticks use RAM inputs and the book route resolved on entry.
    PocketDaily::Home::rollGlanceToToday(glanceSnapshot, now);
  } else {
    preparePersonalSnapshot();
  }
  if (profile.dailyMessage)
    dailyMessageOffset.store(glanceSnapshot.savedEpoch ? glanceSnapshot.utcOffsetMinutes : INT16_MIN);
  using Widget = PocketDaily::DailyProfile::HomeWidget;
  const bool customMinute = headerTime || profile.showsWidget(Widget::Clock);
  const bool customDay = profile.showsWidget(Widget::Calendar) || profile.showsWidget(Widget::ReadingTime) ||
                         profile.showsWidget(Widget::DailyMessage);
  clockRefresh.store(profile.usesCustomWidgets()                                 ? (customMinute ? ClockRefresh::Minute
                                                                                    : customDay  ? ClockRefresh::Day
                                                                                                 : ClockRefresh::Off)
                     : fullClock && flip                                         ? ClockRefresh::Animated
                     : dashboard && flip                                         ? ClockRefresh::Dashboard
                     : (headerTime || fullClock || compactClock || calendarPage) ? ClockRefresh::Minute
                     : profile.dailyMessage                                      ? ClockRefresh::Day
                                                                                 : ClockRefresh::Off);
#ifdef ENABLE_DEV_REMOTE_FLASH
  Pocket::NearbySync::Window::noteHomeDetail(Pocket::NearbySync::Stats::PaintDetail::Snapshot, millis() - composeStart);
#endif
  // Drawing is shared with the host preview (pocket_daily/home/HomeRenderer).
  PocketDaily::Home::Row homeRows[kOverviewCap];
  for (int i = 0; i < n && i < kOverviewCap; ++i)
    homeRows[i] = {rows[i].reading,     rows[i].pocket,
                   rows[i].mine,        rows[i].word,
                   rows[i].hasImage,    rows[i].sid,
                   rows[i].project,     rows[i].activity,
                   rows[i].clockPage,   static_cast<int8_t>(rows[i].shelfPage ? rows[i].shelfIndex : -1),
                   rows[i].calendarPage};
  PocketDaily::Home::HomeView view;
  view.isX3 = gpio.deviceIsX3();
  view.classicKeys = BoardConfig::isX4Classic();
  view.touchControls = gpio.hasTouchPanel();
  view.adaptiveTouchControls = view.touchControls;
  view.navigationBar = view.touchControls;
  if (view.touchControls) view.touchTargets = &touchTargets;
  view.moreKey = !view.touchControls;
  view.launcherLabel = tr(STR_POCKET_HOME);
  view.settingsLabel = tr(STR_SETTINGS_TITLE);
  view.filesLabel = tr(STR_BROWSE_FILES);
  view.customizeLabel = tr(STR_WIDGET_EDIT);
  touchFooterLandscape = view.touchControls && !choosingView && (fullClock || profile.deskClock()) &&
                         profile.clockPage() == HomeItem::ClockLandscape;
  if (view.touchControls && choosingView) view.viewTargets = touchViewTargets;
  view.rows = homeRows;
  view.count = std::min(n, kOverviewCap);
  view.selected = overviewCursor;
  view.choosingView = choosingView;
  view.viewChoice = viewChoice;
  view.recentBooks = recentShelf ? recentShelf->books : nullptr;
  view.recentCount = recentShelf ? recentShelf->count : 0;
  view.calendarOffset = calendarOffset;
  view.calendarBrowsing = browsingCalendar;
  view.calendarSelection = calendarSelection;
  view.agenda = agendaSnapshot.get();
  view.reading = {renderReadingSnapshot.valid, renderReadingSnapshot.title, renderReadingSnapshot.author,
                  renderReadingSnapshot.percent};
  view.glance = &glanceSnapshot.glance;
  view.snapshotStale = PocketDaily::HomeDraw::snapshotIsStale(glanceSnapshot.savedEpoch, now);
  view.openBookKey = PocketDaily::Home::bookKey(continuePath.c_str());
  view.latestQuote = latestQuote.c_str();
  view.profile = profile;
  view.strings = homeStrings();
  const bool needsTime = halClock.needsTimeCheck();
  if (needsTime) {
    view.clockWarning = tr(STR_CLOCK_CHECK_REQUIRED);
    if (!choosingView && !view.touchControls) view.strings.sync = tr(STR_CLOCK_FIX_NOW);
  }
  view.face = static_cast<PocketDaily::Home::HomeView::Face>(SETTINGS.homeClockStyle);
  view.headerTime = headerTime;
  if (!needsTime && needsClock) view.clock = PocketDaily::Home::readDeskClock(glanceSnapshot, now, clock.offsetMinutes);
  if (dashboard && view.clock.minute < 1440) view.clock.hideColon = (now / kDashboardClockInterval) % 2 != 0;
  if (fullClock) {
    view.reading.valid = !continuePath.empty();
    const auto minute = view.clock.minute;
    const bool minuteAdvanced = lastDeskMinute < 1440 && minute == (lastDeskMinute + 1) % 1440;
#ifdef ENABLE_DEV_REMOTE_FLASH
    // Developer panel trial: show real seconds with a fixed separator.
    const bool clockValid = minute < 1440;
    view.clock.hideColon = false;
    if (clockValid) view.clock.second = now % 60;
    const bool secondAdvanced = clockValid && lastDeskSecondEpoch > 0 && now == lastDeskSecondEpoch + 1;
    lastDeskSecondEpoch = clockValid ? now : 0;
    if (secondAdvanced) view.clock.foldingFromSecond = (now - 1) % 60;
#else
    view.clock.hideColon = minute < 1440 && (now / kDeskClockInterval) % 2 != 0;
    constexpr bool secondAdvanced = false;
#endif
    if (flip && (minuteAdvanced || secondAdvanced)) {
      if (minuteAdvanced) view.clock.foldingFromMinute = lastDeskMinute;
      PocketDaily::Home::renderHome(renderer, view, homeEnv());
      renderer.displayBuffer();
      view.clock.foldingFromMinute = 1440;
      view.clock.foldingFromSecond = 60;
    }
    lastDeskMinute = minute;
  } else {
    lastDeskMinute = 1440;
#ifdef ENABLE_DEV_REMOTE_FLASH
    lastDeskSecondEpoch = 0;
#endif
  }
  PocketDaily::Home::renderHome(renderer, view, homeEnv());
#if defined(POCKET_READER_TOOLS) && FREEINK_DEVICE_STICKY
  if (!choosingView) drawStickyTopStrip();
#endif
#ifdef ENABLE_DEV_REMOTE_FLASH
  const uint32_t refreshStart = millis();
#endif
  displaySceneTransition(renderer, firstOverviewPaint);
  firstOverviewPaint = false;
#ifdef ENABLE_DEV_REMOTE_FLASH
  PocketDaily::WakeClockTrace::firstHome(view.clock.date, view.clock.minute);
  Pocket::NearbySync::Window::noteHomePaint(refreshStart - composeStart, millis() - refreshStart);
#endif
}

int PocketDailyActivity::drawAppCardImage(const char* cardId, int x, int y, int width, int height) const {
  return PocketDaily::Home::drawContentCardImage(renderer, appContent, cardId, x, y, width, height);
}

#if defined(POCKET_READER_TOOLS) && FREEINK_DEVICE_STICKY
void PocketDailyActivity::openStickyAi() {
  PocketDaily::StickyAiActivity::Context ctx;
  ctx.isBookMode = false;
  auto ai = makeUniqueNoThrow<PocketDaily::StickyAiActivity>(renderer, mappedInput, std::move(ctx));
  if (ai) {
    startActivityForResult(std::move(ai), [this](const ActivityResult&) { requestUpdate(); });
  }
}

void PocketDailyActivity::drawStickyTopStrip() const {
  const int screenW = renderer.getScreenWidth();
  const int pillW = 86;
  const int pillH = 30;
  const int pillX = screenW - pillW - 12;
  const int pillY = 8;

  renderer.fillRect(pillX, pillY, pillW, pillH, true);
  const char* aiLabel = "Ask AI";
  const int tw = renderer.getTextWidth(UI_12_FONT_ID, aiLabel, EpdFontFamily::BOLD);
  const int th = renderer.getLineHeight(UI_12_FONT_ID);
  renderer.drawText(UI_12_FONT_ID, pillX + std::max(4, (pillW - tw) / 2), pillY + std::max(2, (pillH - th) / 2),
                    aiLabel, false, EpdFontFamily::BOLD);

#if defined(POCKET_READER_TOOLS) && FREEINK_CAP_TEMP_HUMIDITY
  float tempC = 0.0f;
  float humidityPct = 0.0f;
  if (envSensor.present() && const_cast<EnvironmentSensor&>(envSensor).read(tempC, humidityPct)) {
    char envText[32];
    snprintf(envText, sizeof(envText), "%.1fC %.0f%%", tempC, humidityPct);
    const int ew = renderer.getTextWidth(UI_12_FONT_ID, envText);
    const int ex = pillX - ew - 14;
    if (ex > 120) {
      renderer.fillRect(ex - 4, pillY, ew + 8, pillH, false);
      renderer.drawText(UI_12_FONT_ID, ex, pillY + std::max(2, (pillH - th) / 2), envText, true);
    }
  }
#endif
}
#endif

void PocketDailyActivity::renderPocketCard(const PocketDaily::Card& card) {
  const auto& m = UITheme::getInstance().getMetrics();
  const int w = renderer.getScreenWidth();
  const int pageH = renderer.getScreenHeight();
  const int pad = m.contentSidePadding;
  const int lineS = renderer.getLineHeight(SMALL_FONT_ID);

  renderer.clearScreen();
  // The item title is content; the shell remains visibly Pocket even though
  // the companion authored the payload.
  drawBrandedHeader(card.title[0] ? card.title : tr(STR_POCKET_TITLE), tr(STR_POCKET_SUBTITLE));
  int y = m.topPadding + m.headerHeight + m.verticalSpacing + 8;

  const int qFont = fontForText(UI_12_FONT_ID, card.question);
  const int qAdvance = renderer.getLineHeight(qFont) + 5;
  const int optionAdvance = renderer.getLineHeight(UI_10_FONT_ID) + 7;
  const bool touch = gpio.hasTouchPanel();
  constexpr auto touchLayout = PocketDaily::HomeDraw::TouchActionLayout::Adaptive;
  const int hintTop =
      touch ? PocketDaily::HomeDraw::touchActionsTop(renderer, touchLayout) : pageH - m.buttonHintsHeight - 6;
  int optionsHeight = card.choiceCount * optionAdvance;
  int choiceHeights[3]{};
  if (touch) {
    optionsHeight = 0;
    for (uint8_t i = 0; i < card.choiceCount; ++i) {
      const char* label = card.choices[i].label;
      const int font = fontForText(UI_10_FONT_ID, label);
      const int lines = PocketDaily::HomeDraw::measureWrappedFixed(renderer, font, label, w - pad * 2 - 30, 3);
      choiceHeights[i] = lines * renderer.getLineHeight(font) + 7;
      optionsHeight += choiceHeights[i];
    }
  }
  const int optionsTop = hintTop - optionsHeight - 6;
  auto qLines = renderer.wrappedText(qFont, card.question, w - pad * 2, 6);
  for (const auto& line : qLines) {
    if (y + qAdvance > optionsTop - lineS - 10) break;
    renderer.drawText(qFont, pad, y, line.c_str(), true, EpdFontFamily::BOLD);
    y += qAdvance;
  }
  if (card.context[0] && y + lineS < optionsTop - 4) {
    y += 5;
    const int contextFont = fontForText(SMALL_FONT_ID, card.context);
    auto lines = renderer.wrappedText(contextFont, card.context, w - pad * 2, 4);
    for (const auto& line : lines) {
      if (y + renderer.getLineHeight(contextFont) > optionsTop - 4) break;
      renderer.drawText(contextFont, pad, y, line.c_str(), true);
      y += renderer.getLineHeight(contextFont) + 2;
    }
  }

  // Keep the image below text and above the fixed action/hint area. The
  // theme clamps to the oriented framebuffer; no second framebuffer is used.
  if (y >= 0 && y < optionsTop && optionsTop <= pageH && pad >= 0 && pad < w / 2) {
    const int imageGap = std::clamp(m.verticalSpacing, 0, optionsTop - y);
    drawAppCardImage(card.cardId, pad, y + imageGap, w - pad * 2, optionsTop - y - imageGap);
  }

  y = optionsTop;
  char hints[3][24] = {{0}, {0}, {0}};
  const char* touchLabels[3]{};
  const auto fonts = homeEnv().labels;
  for (uint8_t i = 0; i < card.choiceCount; i++) {
    const char* label = card.choices[i].label;
    const int font = fontForText(UI_10_FONT_ID, label);
    char row[64];
    snprintf(row, sizeof(row), "[%u] %s", (unsigned)(i + 2), label);
    if (touch) {
      char number[8];
      snprintf(number, sizeof(number), "[%u]", (unsigned)(i + 2));
      renderer.drawText(UI_10_FONT_ID, pad, y, number, true);
      PocketDaily::HomeDraw::drawWrappedFixed(renderer, font, pad + 30, y, label, w - pad * 2 - 30, 3,
                                              renderer.getLineHeight(font));
      const int buttonFont = fonts.resolve(label, UI_12_FONT_ID, EpdFontFamily::BOLD);
      const int lines =
          PocketDaily::HomeDraw::measureWrappedFixed(renderer, buttonFont, label, w / 2 - 24, 3, EpdFontFamily::BOLD);
      snprintf(hints[i], sizeof(hints[i]), "%u", (unsigned)(i + 2));
      touchLabels[i] = lines <= 2 ? label : hints[i];
      y += choiceHeights[i];
      continue;
    }
    renderer.drawText(font, pad, y, renderer.truncatedText(font, row, w - pad * 2).c_str(), true);
    if (hasCJK(label) || strlen(label) >= sizeof(hints[i]))
      snprintf(hints[i], sizeof(hints[i]), "%u", (unsigned)(i + 2));
    else
      snprintf(hints[i], sizeof(hints[i]), "%s", renderer.truncatedText(UI_10_FONT_ID, label, 96).c_str());
    y += renderer.getLineHeight(font) + 7;
  }
  const auto* dismiss = card.choiceCount == 0 ? tr(STR_POCKET_DONE) : tr(STR_POCKET_LATER);
  if (touch)
    PocketDaily::HomeDraw::drawTouchActions(renderer, fonts, dismiss, touchLabels[0], touchLabels[1], touchLabels[2],
                                            touchLayout);
  else
    GUI.drawButtonHints(renderer, dismiss, hints[0], hints[1], hints[2]);
  renderer.displayBuffer();
}

void PocketDailyActivity::renderGlance(GlanceReason reason) {
  const bool isSleep = reason != GlanceReason::Ambient;

  // One bounded snapshot feeds the whole retained frame. This includes the
  // first carried Pocket item so a useful daily study prompt survives offline
  // and remains visible while the panel is asleep.
  preparePersonalSnapshot();
  const PocketDaily::Glance& g = glanceSnapshot.glance;
  const char* syncedHm = glanceSnapshot.syncedHm;
  const bool stale = PocketDaily::HomeDraw::snapshotIsStale(glanceSnapshot.savedEpoch, time(nullptr));

  // A powered-off frame may remain unchanged for days. Date and sync time add
  // little value there and eventually become misleading, so the ambient face
  // alone carries the snapshot's date and the app's compose time.
  char glanceHeaderMeta[40] = {0};
  if (reason == GlanceReason::Ambient) {
    char snapshotDate[8] = {0};
    int metaChars = 0;
    if (formatWeatherSnapshotDate(snapshotDate, sizeof(snapshotDate), g.weather))
      metaChars = snprintf(glanceHeaderMeta, sizeof(glanceHeaderMeta), "%s", snapshotDate);
    if (syncedHm[0] && metaChars < (int)sizeof(glanceHeaderMeta))
      snprintf(glanceHeaderMeta + metaChars, sizeof(glanceHeaderMeta) - metaChars, "%s%s %s",
               metaChars ? " \xC2\xB7 " : "", stale ? "SAVED" : "SYNC", syncedHm);
  }
  // ── Bottom status: absolute times only — a retained frame must stay true
  // without a repaint, so never a relative age here. ──
  char status[64];
  if (reason == GlanceReason::PoweredOff) {
    // The physical wake tab communicates the important state. Do not repeat
    // a stale date or the last Sync time beside the front-button area.
    snprintf(status, sizeof(status), "%s", tr(STR_POCKET_ASLEEP));
  } else if (syncedHm[0]) {
    snprintf(status, sizeof(status), "%s \xC2\xB7 %s", tr(STR_POCKET_OFFLINE), syncedHm);
  } else {
    snprintf(status, sizeof(status), "%s", tr(STR_POCKET_OFFLINE));
  }
  // Drawing is shared with the host preview (pocket_daily/home/HomeRenderer).
  PocketDaily::Home::BriefView view;
  view.isSleep = isSleep;
  if (isSleep && SETTINGS.sleepWakeIndicator)
    view.contentTopInset = PowerWakeCue::portraitContentTop(PowerWakeCue::devicePlacement());
  if (!isSleep && gpio.hasTouchPanel())
    view.contentBottomInset =
        renderer.getScreenHeight() -
        PocketDaily::HomeDraw::touchActionsTop(renderer, PocketDaily::HomeDraw::TouchActionLayout::Navigation);
  view.headerMeta = glanceHeaderMeta[0] ? glanceHeaderMeta : nullptr;
  view.glance = &g;
  view.reading = {renderReadingSnapshot.valid, renderReadingSnapshot.title, renderReadingSnapshot.author,
                  renderReadingSnapshot.percent};
  view.fullScreenCover = isSleep;
  view.sleepCover = SETTINGS.pocketDailySleepCover;
  view.pocketCard = &renderPocketSnapshot;
  // The companion's first card stays in appContent for the whole paint.
  if (const auto* appCards = appContent.cards(); appCards && appCards->count) {
    view.pinnedCard = &appCards->cards[0].card;
    view.pinnedHasImage = appCards->cards[0].imagePath[0] != '\0';
  }
  view.snapshotStale = stale;
  view.status = status;
  view.profile = PocketDaily::DailyProfile::current();
  view.strings = homeStrings();
  if (isSleep) {
    const auto artworkCount = view.profile.sleepArtworkCount();
    if (artworkCount > 1) view.sleepArtworkIndex = static_cast<uint8_t>(random(artworkCount));
  }
  PocketDaily::Home::renderBrief(renderer, view, homeEnv());
  if (isSleep) {
    if (SETTINGS.sleepWakeIndicator) PowerWakeCue::drawOnDevice(renderer, tr(STR_POCKET_WAKE_READ));
    // X4's HALF is its native absolute clean waveform, also used by the
    // stock Sleep Cover. X3 uses FULL to erase the prior image.
    displaySleepFrame(renderer, gpio.deviceIsX3() ? HalDisplay::FULL_REFRESH : HalDisplay::HALF_REFRESH);
  } else {
    // The empty carousel routes physical Confirm to Sync. These four actions
    // use physical buttons, so applying the logical reader remap mislabels them.
    if (gpio.hasTouchPanel())
      PocketDaily::HomeDraw::drawTouchActions(renderer, homeEnv().labels, tr(STR_LIBRARY), tr(STR_POCKET_SYNC),
                                              tr(STR_TOOL_MORE), nullptr,
                                              PocketDaily::HomeDraw::TouchActionLayout::Navigation);
    else
      GUI.drawButtonHints(renderer, tr(STR_TOOL_MORE), tr(STR_POCKET_SYNC), tr(STR_LIBRARY), tr(STR_POCKET_SYNC));
    renderer.displayBuffer();
  }
}

bool PocketDailyActivity::paintSleepFrame() {
  // Profile sleep mode "reader": hand the power-off frame to the reader's own
  // Sleep Screen setting (SleepActivity) instead of the Daily Brief.
  if (PocketDaily::DailyProfile::current().sleepMode == PocketDaily::DailyProfile::SleepMode::Reader) return false;
  // Finish any in-flight Home refresh before arming the retained picture.
  {
    RenderLock lock(*this);
    clockRefresh.store(ClockRefresh::Off);
    sleepFrame = SleepFrame::Pending;
  }
  requestUpdateAndWait();
  LOG_INF("POCKET", "retaining powered-off Daily Brief frame");
  return true;
}

void PocketDailyActivity::render(RenderLock&&) {
  touchFooterLandscape = false;
  // Assume a non-ambient face until the Ambient branch below proves otherwise;
  // every other path (sleep frame, Card, Overview) must not leave Confirm bound
  // to "resume reading".
  ambientGlanceShown = false;

  // Frozen sleep frame: a local Daily Brief painted once immediately before
  // power-off. It deliberately uses only persisted device state (book
  // position, carried card, the saved weather and schedule), so the retained
  // panel remains useful and truthful without a network.
  if (sleepFrame == SleepFrame::Painted) return;
  if (sleepFrame == SleepFrame::Pending) {
    // Retained covers and briefs are in normal polarity, like SleepActivity.
    display.setInverted(false);
    renderGlance(GlanceReason::PoweredOff);
    sleepFrame = SleepFrame::Painted;
    return;
  }

  // Cards are local and remain valid offline. The render-owned card buffer
  // keeps the ~700 B copy off the render stack.
  if (viewMode == ViewMode::Card && findPocketCard(cardSid, renderPocketSnapshot)) {
    clockRefresh.store(ClockRefresh::Off);
    renderPocketCard(renderPocketSnapshot);
    return;
  }

  // ── Face: content-first shell. The Face renders whatever is known (or an
  // honest empty state). ──
  OverviewRow* const rows = renderRows;
  const int n = collectOverview(rows, kOverviewCap);

  // With neither a book nor a card row, the personal glance remains useful as
  // an offline face (weather/today). It never outranks items that can be
  // opened.
  if (!choosingView && !customizingHome && !halClock.needsTimeCheck() && n == 0 &&
      (glanceSnapshot.glance.valid || !continuePath.empty())) {
    clockRefresh.store(ClockRefresh::Off);
    renderGlance(GlanceReason::Ambient);
    ambientGlanceShown = true;
    return;
  }
  renderOverview(rows, n);
}
