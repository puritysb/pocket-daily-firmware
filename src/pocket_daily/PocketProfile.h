#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// Pocket Daily profile v1 (docs/pocket-profile-v1.md): which Home items appear
// and in what order, the weather panel and next-event line, and the sleep frame.
// Pure model and codecs; storage lives in PocketProfileStore.
namespace PocketDaily::DailyProfile {
// Study is the companion's own cards ("My cards"); Word is the firmware's daily
// word from the built-in list or an SD learning pack. Without Word in the
// profile, Study falls back to the daily word when `dailyWord` is set (v1).
// Provider and Monitor were fed only by the retired AgentDeck daemon: they
// still parse, validate and encode, are not advertised, and are never shown.
enum class HomeItem : uint8_t {
  Reading = 1,
  Study = 2,
  Provider = 3,
  Monitor = 4,
  Word = 5,
  ClockEvent = 6,
  ClockWeather = 7,
  ClockLine = 8,
  ClockCompact = 9,
  ClockLandscape = 10,
  ReadingShelf = 11,
  ReadingList = 12,
  Calendar = 13,
  ReadingDashboard = 14
};
constexpr bool usesRecentBooks(const HomeItem item) {
  return item == HomeItem::ReadingShelf || item == HomeItem::ReadingList || item == HomeItem::ReadingDashboard;
}
constexpr bool isReading(const HomeItem item) { return item == HomeItem::Reading || usesRecentBooks(item); }
constexpr bool isDeskClock(const HomeItem item) {
  return item == HomeItem::ClockEvent || item == HomeItem::ClockWeather || item == HomeItem::ClockLine ||
         item == HomeItem::ClockLandscape;
}
enum class WeatherPanel : uint8_t { Bottom = 0, Top = 1, Off = 2 };
enum class SleepMode : uint8_t { Brief = 0, Reader = 1 };
// Card is the first of the companion's cards, shown whether or not a book is
// open (for example contact details for a lost reader, with its image).
enum class SleepSection : uint8_t {
  Reading = 1,
  Study = 2,
  Weather = 3,
  Today = 4,
  Card = 5,
  Woodcut = 6,
  Observatory = 7,
  Rail = 8,
  Almanac = 9
};
constexpr bool isSleepArtwork(SleepSection section) {
  return section >= SleepSection::Woodcut && section <= SleepSection::Almanac;
}
enum class HomeWidget : uint8_t {
  Clock = 1,
  Calendar = 2,
  Book = 3,
  Weather = 4,
  NextEvent = 5,
  DailyMessage = 6,
  Photo = 7,
  ReadingTime = 8,
  Quote = 9,
  Progress = 10,
  Cover = 11,
  Photo2 = 12
};
inline constexpr uint8_t HOME_WIDGET_MAX_ID = static_cast<uint8_t>(HomeWidget::Photo2);
inline constexpr uint8_t HOME_WIDGET_CAP = 4;

inline constexpr uint8_t HOME_ITEM_MAX_ID = static_cast<uint8_t>(HomeItem::ReadingDashboard);
inline constexpr uint8_t SLEEP_SECTION_MAX_ID = static_cast<uint8_t>(SleepSection::Almanac);

inline constexpr uint8_t HOME_ITEM_CAP = 4;
inline constexpr uint8_t SLEEP_SECTION_CAP = 4;
inline constexpr uint8_t SLEEP_ARTWORK_COUNT = 80;
inline constexpr uint8_t NO_SLEEP_ARTWORK = SLEEP_ARTWORK_COUNT;

struct SleepArtworkSelection {
  std::array<uint8_t, SLEEP_ARTWORK_COUNT / 8> bits{};
  bool insert(uint8_t id);
  bool contains(uint8_t id) const;
  uint8_t count() const;
  uint8_t at(uint8_t rank) const;
  bool operator==(const SleepArtworkSelection&) const = default;
};

struct Profile {
  HomeItem homeItems[HOME_ITEM_CAP]{};
  uint8_t homeCount = 0;
  HomeWidget homeWidgets[HOME_WIDGET_CAP]{};
  uint8_t homeWidgetCount = 0;
  bool dailyWord = false;
  uint8_t dailyMessage = 0;
  WeatherPanel weather = WeatherPanel::Off;
  bool nextEvent = false;
  SleepMode sleepMode = SleepMode::Brief;
  SleepSection sleepSections[SLEEP_SECTION_CAP]{};
  uint8_t sleepCount = 0;
  SleepArtworkSelection sleepArtwork;

  HomeItem clockPage() const {
    for (uint8_t i = 0; i < homeCount && i < HOME_ITEM_CAP; ++i)
      if (isDeskClock(homeItems[i])) return homeItems[i];
    return HomeItem::Reading;
  }
  bool deskClock() const { return !usesCustomWidgets() && homeCount == 1 && isDeskClock(homeItems[0]); }
  bool shows(HomeItem item) const;
  bool usesCustomWidgets() const { return homeWidgetCount > 0; }
  bool showsWidget(HomeWidget widget) const;
  // Home already draws the time large, so the automatic header time stays off.
  bool showsLargeClock() const;
  HomeWidget widgetAtRow(int row) const;
  bool editWidget(int row, int direction);
  bool usesRecentBooks() const;
  bool sleeps(SleepSection section) const;
  uint8_t sleepArtworkCount() const;
  uint8_t sleepArtworkAt(uint8_t rank) const;
  bool usesSleepArtwork() const { return sleepArtworkCount() > 0; }
};

// Reading first, then user-authored cards. Learning, weather and schedule are
// opt-in; the retained sleep face reserves the current-book area.
Profile defaults();
bool operator==(const Profile& a, const Profile& b);
inline bool operator!=(const Profile& a, const Profile& b) { return !(a == b); }

// Ordered, distinct, known IDs; at least one Home item and one sleep section.
bool valid(const Profile& profile);

// Strict document parser: any unknown key, unknown ID, duplicate, wrong type or
// missing field rejects the whole document (no partial application). `error`
// receives a short static reason on failure.
bool parseJson(const char* json, size_t length, Profile& out, const char*& error, bool* hasDailyMessage = nullptr,
               bool* hasHomeWidgets = nullptr);

// Response document with the stored generation and the accepted IDs, so the
// companion never guesses capabilities. Returns bytes written, 0 on overflow.
size_t writeJson(const Profile& profile, uint32_t generation, const char* deviceId, char* out, size_t cap);

// Persisted slot record ("PDP1", generation, payload, CRC32).
inline constexpr size_t RECORD_BYTES = 32;
bool encodeRecord(const Profile& profile, uint32_t generation, uint8_t (&bytes)[RECORD_BYTES]);
bool decodeRecord(const uint8_t* bytes, size_t size, Profile& profile, uint32_t& generation);

// Sidecar widget record ("PDPW", generation, count, 4 widgets, pad, CRC32).
inline constexpr size_t WIDGET_RECORD_BYTES = 20;
bool encodeWidgetRecord(const Profile& profile, uint32_t generation, uint8_t (&bytes)[WIDGET_RECORD_BYTES]);
bool decodeWidgetRecord(const uint8_t* bytes, size_t size, HomeWidget (&widgets)[HOME_WIDGET_CAP], uint8_t& count,
                        uint32_t& generation);
}  // namespace PocketDaily::DailyProfile
