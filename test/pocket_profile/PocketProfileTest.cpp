#include <gtest/gtest.h>

#include <string>

#include "HalStorage.h"
#include "src/pocket_daily/PocketProfile.h"
#include "src/pocket_daily/PocketProfileStore.h"
#include "src/pocket_daily/daily_message.h"

using namespace PocketDaily::DailyProfile;

namespace {
const std::string kValid =
    R"({"schema":1,"home":{"items":["monitor","reading","study"],"dailyWord":false,"weather":"top","nextEvent":false},)"
    R"("sleep":{"mode":"reader","sections":["weather","reading"]}})";

Profile parse(const std::string& json, bool& ok, std::string* reason = nullptr) {
  Profile profile;
  const char* error = nullptr;
  ok = parseJson(json.data(), json.size(), profile, error);
  if (reason && error) *reason = error;
  return profile;
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
  const auto at = text.find(from);
  EXPECT_NE(at, std::string::npos) << from;
  return text.replace(at, from.size(), to);
}
}  // namespace

TEST(PocketProfile, DefaultsKeepReadingFirstAndOptionalContentOff) {
  const auto p = defaults();
  ASSERT_TRUE(valid(p));
  ASSERT_EQ(p.homeCount, 1);
  EXPECT_EQ(p.homeItems[0], HomeItem::ReadingDashboard);
  EXPECT_FALSE(p.shows(HomeItem::Provider));
  EXPECT_FALSE(p.shows(HomeItem::Monitor));
  EXPECT_FALSE(p.dailyWord);
  EXPECT_EQ(p.weather, WeatherPanel::Off);
  EXPECT_FALSE(p.nextEvent);
  EXPECT_EQ(p.sleepMode, SleepMode::Brief);
  ASSERT_EQ(p.sleepCount, 1);
  EXPECT_EQ(p.sleepSections[0], SleepSection::Reading);
}

TEST(PocketProfile, ParsesAFullDocumentInOrder) {
  bool ok = false;
  const auto p = parse(kValid, ok);
  ASSERT_TRUE(ok);
  ASSERT_EQ(p.homeCount, 3);
  EXPECT_EQ(p.homeItems[0], HomeItem::Monitor);
  EXPECT_EQ(p.homeItems[1], HomeItem::Reading);
  EXPECT_FALSE(p.shows(HomeItem::Provider));
  EXPECT_FALSE(p.dailyWord);
  EXPECT_EQ(p.weather, WeatherPanel::Top);
  EXPECT_FALSE(p.nextEvent);
  EXPECT_EQ(p.sleepMode, SleepMode::Reader);
  ASSERT_EQ(p.sleepCount, 2);
  EXPECT_EQ(p.sleepSections[0], SleepSection::Weather);
}

TEST(PocketProfile, AcceptsTheDailyWordItemAndThePinnedCardSection) {
  bool ok = false;
  const auto p = parse(replaced(replaced(kValid, R"("monitor","reading","study")", R"("word","study")"),
                                R"(["weather","reading"])", R"(["card","reading"])"),
                       ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(p.homeItems[0], HomeItem::Word);
  EXPECT_EQ(p.sleepSections[0], SleepSection::Card);
  uint8_t bytes[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(p, 2, bytes));
  Profile decoded;
  uint32_t generation = 0;
  ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), decoded, generation));
  EXPECT_EQ(decoded, p);
  char out[1024];
  const std::string json(out, writeJson(p, 2, "5B09AF70", out, sizeof(out)));
  EXPECT_NE(json.find(R"("items":["word","study"])"), std::string::npos);
  EXPECT_NE(
      json.find(
          R"("homeItems":["reading","study","word","clockEvent","clockWeather","clockLine","clockCompact","clockLandscape","readingShelf","readingList","calendar","readingDashboard"])"),
      std::string::npos);
  EXPECT_NE(json.find(R"("sleepSections":["reading","study","weather","today","card",)"
                      R"("sleepWoodcut","sleepObservatory","sleepRail","sleepAlmanac"])"),
            std::string::npos);
  // Still at most four Home items and four sleep sections.
  EXPECT_FALSE(
      parse(replaced(kValid, R"("monitor","reading","study")", R"("monitor","reading","study","provider","word")"), ok)
          .homeCount);
}

TEST(PocketProfile, RejectsAnyInvalidDocumentWithoutPartialResult) {
  const std::string cases[] = {
      replaced(kValid, R"("schema":1)", R"("schema":2)"),
      replaced(kValid, R"("schema":1,)", R"("schema":1,"extra":true,)"),
      replaced(kValid, R"(,"sleep":{"mode":"reader","sections":["weather","reading"]})", ""),
      replaced(kValid, R"("monitor")", R"("clock")"),
      replaced(kValid, R"("monitor","reading","study")", R"("reading","reading")"),
      replaced(kValid, R"("monitor","reading","study")", ""),
      replaced(kValid, R"("monitor","reading","study")", R"("monitor","reading","study","provider","monitor")"),
      replaced(kValid, R"("weather":"top")", R"("weather":1)"),
      replaced(kValid, R"("weather":"top")", R"("weather":"left")"),
      replaced(kValid, R"("nextEvent":false)", R"("nextEvent":"no")"),
      replaced(kValid, R"("dailyWord":false,)", ""),
      replaced(kValid, R"("nextEvent":false)", R"("nextEvent":false,"clock":true)"),
      replaced(kValid, R"("mode":"reader")", R"("mode":"blank")"),
      replaced(kValid, R"(["weather","reading"])", "[]"),
      replaced(kValid, R"(["weather","reading"])", R"(["weather","weather"])"),
      "[]",
      "{",
      "",
  };
  for (const auto& json : cases) {
    bool ok = true;
    std::string reason;
    parse(json, ok, &reason);
    EXPECT_FALSE(ok) << json;
    EXPECT_FALSE(reason.empty()) << json;
  }
}

TEST(PocketProfile, ResponseRoundTripsAndAdvertisesAcceptedIds) {
  bool ok = false;
  const auto p = parse(kValid, ok);
  ASSERT_TRUE(ok);
  char out[1024];
  const auto n = writeJson(p, 7, "5B09AF70", out, sizeof(out));
  ASSERT_GT(n, 0u);
  const std::string json(out, n);
  EXPECT_NE(json.find(R"("generation":7)"), std::string::npos);
  EXPECT_NE(json.find(R"("deviceID":"5B09AF70")"), std::string::npos);
  EXPECT_NE(
      json.find(
          R"("homeItems":["reading","study","word","clockEvent","clockWeather","clockLine","clockCompact","clockLandscape","readingShelf","readingList","calendar","readingDashboard"])"),
      std::string::npos);
  EXPECT_NE(json.find(R"("maxHomeItems":4)"), std::string::npos);
  // The profile part of the response is itself an accepted document.
  const auto home = json.find(R"("home":)");
  const auto caps = json.find(R"(,"capabilities")");
  const std::string document = R"({"schema":1,)" + json.substr(home, caps - home) + "}";
  bool again = false;
  EXPECT_EQ(parse(document, again), p);
  EXPECT_TRUE(again);
  char tiny[64];
  EXPECT_EQ(writeJson(p, 7, "5B09AF70", tiny, sizeof(tiny)), 0u);
}

TEST(PocketProfile, RetiredItemsStillParseAndRoundTripButAreNotAdvertised) {
  // provider/monitor were fed only by the AgentDeck daemon. Stored profiles and
  // documents naming them must keep loading; the reader simply shows nothing.
  bool ok = false;
  const auto p = parse(replaced(kValid, R"("monitor","reading","study")", R"("provider","monitor","reading")"), ok);
  ASSERT_TRUE(ok);
  ASSERT_EQ(p.homeCount, 3);
  EXPECT_EQ(p.homeItems[0], HomeItem::Provider);
  EXPECT_EQ(p.homeItems[1], HomeItem::Monitor);
  uint8_t bytes[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(p, 3, bytes));
  Profile decoded;
  uint32_t generation = 0;
  ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), decoded, generation));
  EXPECT_EQ(decoded, p);
  char out[1024];
  const std::string json(out, writeJson(p, 3, "5B09AF70", out, sizeof(out)));
  // The stored items are reported as stored; the capabilities omit them.
  EXPECT_NE(json.find(R"("items":["provider","monitor","reading"])"), std::string::npos) << json;
  const auto caps = json.find(R"("capabilities")");
  ASSERT_NE(caps, std::string::npos);
  EXPECT_EQ(json.find("provider", caps), std::string::npos) << json;
  EXPECT_EQ(json.find("monitor", caps), std::string::npos) << json;
}

TEST(PocketProfile, RecordRoundTripsAndRejectsCorruptionOrNonCanonicalBytes) {
  bool ok = false;
  const auto p = parse(kValid, ok);
  uint8_t bytes[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(p, 3, bytes));
  Profile decoded;
  uint32_t generation = 0;
  ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), decoded, generation));
  EXPECT_EQ(decoded, p);
  EXPECT_EQ(generation, 3u);
  EXPECT_FALSE(encodeRecord(p, 0, bytes));

  uint8_t flipped[RECORD_BYTES];
  memcpy(flipped, bytes, sizeof(bytes));
  flipped[10] ^= 1;  // item changed, CRC stale
  EXPECT_FALSE(decodeRecord(flipped, sizeof(flipped), decoded, generation));
  EXPECT_FALSE(decodeRecord(bytes, sizeof(bytes) - 1, decoded, generation));
  memcpy(flipped, bytes, sizeof(bytes));
  flipped[0] = 'X';
  EXPECT_FALSE(decodeRecord(flipped, sizeof(flipped), decoded, generation));
}

class PocketProfileStoreTest : public testing::Test {
 protected:
  void SetUp() override {
    FakeSD::reset();
    resetForTest();
  }
  Profile custom() {
    bool ok = false;
    return parse(kValid, ok);
  }
};

TEST_F(PocketProfileStoreTest, MissingSlotsBootToDefaults) {
  loadAtBoot();
  EXPECT_EQ(current(), defaults());
  EXPECT_EQ(generation(), 0u);
}

TEST_F(PocketProfileStoreTest, SavedProfileSurvivesRebootAndAlternatesSlots) {
  loadAtBoot();
  ASSERT_EQ(save(custom(), 0), SaveResult::Ok);
  EXPECT_EQ(generation(), 1u);
  EXPECT_TRUE(FakeSD::files.count(SLOT_PATHS[0]));
  auto second = custom();
  second.weather = WeatherPanel::Off;
  ASSERT_EQ(save(second, 1), SaveResult::Ok);
  EXPECT_TRUE(FakeSD::files.count(SLOT_PATHS[1]));
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), second);
  EXPECT_EQ(generation(), 2u);
}

TEST_F(PocketProfileStoreTest, DailyMessageKeepsBothOriginalSlotsCompatibleWithRollback) {
  auto profile = custom();
  ASSERT_EQ(save(profile, 0), SaveResult::Ok);
  profile.dailyMessage = 2;
  ASSERT_EQ(save(profile, 1), SaveResult::Ok);
  profile.nextEvent = true;
  ASSERT_EQ(save(profile, 2), SaveResult::Ok);

  auto compatible = profile;
  compatible.dailyMessage = 0;
  uint8_t expected[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(compatible, 3, expected));
  const auto& newest = FakeSD::files.at(SLOT_PATHS[0]);
  ASSERT_EQ(newest.size(), sizeof(expected));
  EXPECT_EQ(newest[8], 1);
  EXPECT_EQ(FakeSD::files.at(SLOT_PATHS[1])[8], 1);
  EXPECT_EQ(memcmp(newest.data(), expected, sizeof(expected)), 0);

  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), profile);
  EXPECT_EQ(generation(), 3u);

  // A save from 1.3.0 updates the original slot only.
  compatible.weather = WeatherPanel::Off;
  ASSERT_TRUE(encodeRecord(compatible, 4, expected));
  FakeSD::files[SLOT_PATHS[1]].assign(expected, expected + sizeof(expected));
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), compatible);
  EXPECT_EQ(generation(), 4u);
}

TEST_F(PocketProfileStoreTest, InterruptedMessageSaveCannotOverrideExplicitOffOnRetry) {
  auto profile = custom();
  profile.dailyMessage = 2;
  ASSERT_EQ(save(profile, 0), SaveResult::Ok);
  profile.dailyMessage = 15;
  FakeSD::writeBudget = RECORD_BYTES;  // Sidecar written, original slot interrupted.
  EXPECT_EQ(save(profile, 1), SaveResult::StorageError);

  FakeSD::writeBudget = std::numeric_limits<size_t>::max();
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current().dailyMessage, 2);
  EXPECT_EQ(generation(), 1u);
  profile.dailyMessage = 0;
  ASSERT_EQ(save(profile, 1), SaveResult::Ok);
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), profile);
  EXPECT_EQ(generation(), 2u);
}

TEST_F(PocketProfileStoreTest, StaleGenerationIsAConflictAndChangesNothing) {
  loadAtBoot();
  ASSERT_EQ(save(custom(), 0), SaveResult::Ok);
  EXPECT_EQ(save(defaults(), 0), SaveResult::Conflict);
  EXPECT_EQ(current(), custom());
  EXPECT_EQ(generation(), 1u);
}

TEST_F(PocketProfileStoreTest, FailedOrCorruptWriteKeepsTheProfileInUse) {
  loadAtBoot();
  ASSERT_EQ(save(custom(), 0), SaveResult::Ok);
  FakeSD::failWriteOpen = true;
  EXPECT_EQ(save(defaults(), 1), SaveResult::StorageError);
  FakeSD::failWriteOpen = false;
  FakeSD::corruptWrite = true;
  EXPECT_EQ(save(defaults(), 1), SaveResult::StorageError);
  FakeSD::corruptWrite = false;
  EXPECT_EQ(current(), custom());
  EXPECT_EQ(generation(), 1u);
  // The good slot was never the write target, so a reboot keeps it.
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), custom());
}

TEST_F(PocketProfileStoreTest, CorruptNewestSlotFallsBackToTheOlderOne) {
  loadAtBoot();
  ASSERT_EQ(save(custom(), 0), SaveResult::Ok);
  ASSERT_EQ(save(defaults(), 1), SaveResult::Ok);
  FakeSD::files[SLOT_PATHS[1]][12] ^= 0x40;
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), custom());
  EXPECT_EQ(generation(), 1u);
}

TEST_F(PocketProfileStoreTest, InvalidProfileIsRejectedBeforeStorage) {
  loadAtBoot();
  Profile empty = defaults();
  empty.homeCount = 0;
  EXPECT_EQ(save(empty, 0), SaveResult::Invalid);
  EXPECT_TRUE(FakeSD::files.empty());
}

TEST(PocketProfile, ClockVariantsRoundTripAlongsideReading) {
  for (const auto item :
       {HomeItem::ClockEvent, HomeItem::ClockWeather, HomeItem::ClockLine, HomeItem::ClockLandscape}) {
    auto original = defaults();
    original.homeCount = 1;
    original.homeItems[0] = item;
    ASSERT_TRUE(original.deskClock());
    uint8_t bytes[RECORD_BYTES];
    ASSERT_TRUE(encodeRecord(original, 42, bytes));
    Profile loaded;
    uint32_t generation = 0;
    ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), loaded, generation));
    EXPECT_EQ(loaded, original);
    EXPECT_EQ(generation, 42u);
    original.homeCount = 3;
    original.homeItems[0] = HomeItem::Reading;
    original.homeItems[1] = item;
    original.homeItems[2] = HomeItem::ClockCompact;
    ASSERT_TRUE(encodeRecord(original, 43, bytes));
    ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), loaded, generation));
    EXPECT_EQ(loaded, original);
    EXPECT_EQ(loaded.clockPage(), item);
    original.homeItems[0] = HomeItem::Study;
    EXPECT_FALSE(valid(original));
    original.homeItems[0] = HomeItem::Reading;
    original.homeItems[2] = HomeItem::ClockEvent;
    EXPECT_FALSE(valid(original));
  }
  bool ok = false;
  const auto parsed = parse(
      R"({"schema":1,"home":{"items":["clockWeather"],"dailyWord":false,"weather":"off","nextEvent":false},"sleep":{"mode":"brief","sections":["reading"]}})",
      ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(parsed.homeItems[0], HomeItem::ClockWeather);
}

TEST(PocketProfile, ReadingInterfacesRoundTripAndRejectCompetingReadingModes) {
  for (const auto item : {HomeItem::ReadingShelf, HomeItem::ReadingList, HomeItem::ReadingDashboard}) {
    auto p = defaults();
    p.homeItems[0] = item;
    p.homeItems[1] = HomeItem::Calendar;
    p.homeItems[2] = HomeItem::ClockCompact;
    p.homeCount = 3;
    if (item == HomeItem::ReadingDashboard) {
      EXPECT_FALSE(valid(p));
      --p.homeCount;
    }
    ASSERT_TRUE(valid(p));
    EXPECT_TRUE(p.usesRecentBooks());
    uint8_t bytes[RECORD_BYTES];
    ASSERT_TRUE(encodeRecord(p, 31, bytes));
    Profile decoded;
    uint32_t generation = 0;
    ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), decoded, generation));
    EXPECT_EQ(decoded, p);
    EXPECT_EQ(generation, 31u);
    p.homeItems[1] = HomeItem::Reading;
    EXPECT_FALSE(valid(p));
  }
  bool ok = false;
  const auto p = parse(replaced(kValid, "\"monitor\",\"reading\",\"study\"", "\"readingList\",\"calendar\""), ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(p.homeItems[0], HomeItem::ReadingList);
  EXPECT_EQ(p.homeItems[1], HomeItem::Calendar);
}

TEST(PocketProfile, SleepArtworkListRoundTripsAndCannotMixWithOtherSections) {
  const auto artwork = replaced(replaced(kValid, R"("mode":"reader")", R"("mode":"brief")"), R"(["weather","reading"])",
                                R"(["sleepWoodcut","sleepRail","sleepAlmanac"])");
  bool ok = false;
  const auto profile = parse(artwork, ok);
  ASSERT_TRUE(ok);
  EXPECT_TRUE(profile.usesSleepArtwork());
  EXPECT_EQ(profile.sleepSections[1], SleepSection::Rail);

  uint8_t record[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(profile, 2, record));
  Profile restored;
  uint32_t generation = 0;
  ASSERT_TRUE(decodeRecord(record, sizeof(record), restored, generation));
  EXPECT_EQ(restored, profile);
  EXPECT_EQ(generation, 2u);

  parse(replaced(artwork, "sleepRail", "reading"), ok);
  EXPECT_FALSE(ok);
  parse(replaced(artwork, R"("mode":"brief")", R"("mode":"reader")"), ok);
  EXPECT_FALSE(ok);
}

TEST(PocketProfile, CatalogArtworkFitsExistingSlotsAndCanonicalizesSubmissionOrder) {
  auto document = replaced(replaced(kValid, R"("mode":"reader")", R"("mode":"brief")"),
                           R"("sections":["weather","reading"])", R"("sections":["reading"],"artwork":[79,0,5,19,62])");
  bool ok = false;
  const auto profile = parse(document, ok);
  ASSERT_TRUE(ok);
  EXPECT_EQ(profile.sleepArtworkCount(), 4);
  EXPECT_EQ(profile.sleepArtworkAt(0), 0);
  EXPECT_EQ(profile.sleepArtworkAt(1), 5);
  EXPECT_EQ(profile.sleepArtworkAt(3), 79);
  EXPECT_EQ(profile.sleepArtworkAt(4), NO_SLEEP_ARTWORK);

  uint8_t bytes[RECORD_BYTES];
  ASSERT_TRUE(encodeRecord(profile, 81, bytes));
  EXPECT_EQ(bytes[8], 2);
  Profile restored;
  uint32_t generation = 0;
  ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), restored, generation));
  EXPECT_EQ(restored, profile);
  EXPECT_EQ(generation, 81u);

  char out[1024];
  const std::string json(out, writeJson(restored, generation, "5B09AF70", out, sizeof(out)));
  EXPECT_NE(json.find(R"("artwork":[0,5,19,62,79])"), std::string::npos);
  EXPECT_NE(json.find(R"("sleepArtwork":80)"), std::string::npos);
  for (const auto* malformed : {"[]", "[79,79]", "[-1]", "[80]", "[256]", "[\"1\"]", "{}", "null"}) {
    parse(replaced(document, "[79,0,5,19,62]", malformed), ok);
    EXPECT_FALSE(ok) << malformed;
  }
  parse(replaced(document, R"("mode":"brief")", R"("mode":"reader")"), ok);
  EXPECT_FALSE(ok);
  parse(replaced(document, R"("sections":["reading"])", R"("sections":["reading","today"])"), ok);
  EXPECT_FALSE(ok);
}

TEST(PocketProfile, StoredClockAndDateArtworkFallBackWithoutChangingTheRecord) {
  auto profile = defaults();
  for (const uint8_t id : {1, 2, 3, 19, 44}) {
    ASSERT_TRUE(profile.sleepArtwork.insert(id));
  }
  EXPECT_EQ(profile.sleepArtworkCount(), 1);
  EXPECT_EQ(profile.sleepArtworkAt(0), 0);
  ASSERT_TRUE(profile.sleepArtwork.contains(44));
  ASSERT_TRUE(profile.sleepArtwork.insert(79));
  EXPECT_EQ(profile.sleepArtworkCount(), 1);
  EXPECT_EQ(profile.sleepArtworkAt(0), 79);

  auto legacy = defaults();
  legacy.sleepSections[0] = SleepSection::Rail;
  EXPECT_EQ(legacy.sleepArtworkCount(), 1);
  EXPECT_EQ(legacy.sleepArtworkAt(0), 0);
}

TEST(DailyMessage, AdvancesAcrossMonthYearAndLeapDay) {
  using namespace PocketDaily::DailyMessage;
  EXPECT_EQ(calendarDay(20261231) + 1, calendarDay(20270101));
  EXPECT_EQ(calendarDay(20240228) + 1, calendarDay(20240229));
  EXPECT_EQ(calendarDay(20240229) + 1, calendarDay(20240301));
  EXPECT_EQ(calendarDay(20250229), -1);
  for (int code = 1; code <= MAX_CODE; ++code) {
    const auto today = forDay(code, calendarDay(20261130));
    const auto tomorrow = forDay(code, calendarDay(20261201));
    ASSERT_NE(today.text, nullptr);
    ASSERT_NE(tomorrow.text, nullptr);
    EXPECT_STRNE(today.text, tomorrow.text);
  }
}

TEST(DailyMessage, ProfileRecordRetainsPlainAndArtworkSelections) {
  for (bool artwork : {false, true}) {
    auto chosen = defaults();
    if (artwork) {
      ASSERT_TRUE(chosen.sleepArtwork.insert(79));
      ASSERT_TRUE(chosen.sleepArtwork.insert(2));
    }
    uint8_t bytes[RECORD_BYTES]{};
    uint32_t generation = 0;
    Profile restored;
    ASSERT_TRUE(encodeRecord(chosen, 9, bytes));
    EXPECT_EQ(bytes[8], artwork ? 2 : 1);
    ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), restored, generation));
    EXPECT_EQ(restored.dailyMessage, 0);
    chosen.dailyMessage = artwork ? 26 : 3;
    ASSERT_TRUE(encodeRecord(chosen, 10, bytes));
    EXPECT_EQ(bytes[8], 3);
    ASSERT_TRUE(decodeRecord(bytes, sizeof(bytes), restored, generation));
    EXPECT_EQ(generation, 10U);
    EXPECT_EQ(chosen, restored);
  }
}

TEST(DailyMessage, WireDistinguishesLegacyOmissionExplicitOffAndInvalidCode) {
  constexpr auto base =
      R"({"schema":1,"home":{"items":["reading"],"dailyWord":false,"weather":"off","nextEvent":false)";
  constexpr auto tail = R"(},"sleep":{"mode":"brief","sections":["reading"]}})";
  const char* error = nullptr;
  bool present = true;
  Profile profile;
  std::string body = std::string(base) + tail;
  ASSERT_TRUE(parseJson(body.data(), body.size(), profile, error, &present));
  EXPECT_FALSE(present);
  body = std::string(base) + R"(,"dailyMessage":0)" + tail;
  ASSERT_TRUE(parseJson(body.data(), body.size(), profile, error, &present));
  EXPECT_TRUE(present);
  EXPECT_EQ(profile.dailyMessage, 0);
  body = std::string(base) + R"(,"dailyMessage":27)" + tail;
  EXPECT_FALSE(parseJson(body.data(), body.size(), profile, error, &present));
}

TEST_F(PocketProfileStoreTest, HomeWidgetsRoundTripPersistAndStayRollbackCompatible) {
  constexpr auto doc =
      R"({"schema":1,"home":{"items":["readingDashboard"],"dailyWord":false,"weather":"off","nextEvent":false,"dailyMessage":13,"widgets":["clock","book","weather","dailyMessage"]},"sleep":{"mode":"brief","sections":["reading"]}})";
  const char* error = nullptr;
  bool hasMessage = false;
  bool hasWidgets = false;
  Profile parsed;
  ASSERT_TRUE(parseJson(doc, strlen(doc), parsed, error, &hasMessage, &hasWidgets)) << (error ? error : "");
  EXPECT_TRUE(hasMessage);
  EXPECT_TRUE(hasWidgets);
  EXPECT_EQ(parsed.homeWidgetCount, 4);
  EXPECT_EQ(parsed.homeWidgets[0], HomeWidget::Clock);
  EXPECT_EQ(parsed.homeWidgets[1], HomeWidget::Book);
  EXPECT_EQ(parsed.homeWidgets[2], HomeWidget::Weather);
  EXPECT_EQ(parsed.homeWidgets[3], HomeWidget::DailyMessage);

  ASSERT_EQ(save(parsed, 0), SaveResult::Ok);
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current(), parsed);

  char out[1024]{};
  const size_t n = writeJson(current(), generation(), "12345678", out, sizeof(out));
  ASSERT_GT(n, 0u);
  EXPECT_NE(std::string(out, n).find(R"("widgets":["clock","book","weather","dailyMessage"])"), std::string::npos);
  EXPECT_NE(std::string(out, n).find(R"("maxHomeWidgets":4)"), std::string::npos);

  // Explicit empty array clears custom widgets.
  constexpr auto clearDoc =
      R"({"schema":1,"home":{"items":["readingDashboard"],"dailyWord":false,"weather":"off","nextEvent":false,"widgets":[]},"sleep":{"mode":"brief","sections":["reading"]}})";
  Profile cleared;
  ASSERT_TRUE(parseJson(clearDoc, strlen(clearDoc), cleared, error, &hasMessage, &hasWidgets));
  EXPECT_TRUE(hasWidgets);
  EXPECT_EQ(cleared.homeWidgetCount, 0);
  ASSERT_EQ(save(cleared, generation()), SaveResult::Ok);
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current().homeWidgetCount, 0);
}

TEST_F(PocketProfileStoreTest, WidgetEditorProtectsBoundsAndPreservesReaderChanges) {
  auto draft = defaults();
  EXPECT_TRUE(draft.editWidget(6, 0));
  EXPECT_EQ(draft.homeWidgets[0], HomeWidget::Photo);
  EXPECT_FALSE(draft.editWidget(0, 0));
  for (auto target : {HomeWidget::Quote, HomeWidget::ReadingTime, HomeWidget::Photo2}) {
    int row = 0;
    while (row < HOME_WIDGET_MAX_ID && draft.widgetAtRow(row) != target) ++row;
    ASSERT_TRUE(draft.editWidget(row, 0));
  }
  EXPECT_FALSE(draft.editWidget(4, 0));
  EXPECT_FALSE(draft.editWidget(-1, 0));
  EXPECT_FALSE(draft.editWidget(0, -1));
  EXPECT_FALSE(draft.editWidget(3, 1));
  EXPECT_TRUE(draft.editWidget(1, -1));
  EXPECT_EQ(draft.homeWidgets[0], HomeWidget::Quote);
  ASSERT_EQ(save(draft, 0), SaveResult::Ok);
  EXPECT_TRUE(draft.editWidget(0, 0));
  EXPECT_EQ(save(draft, 0), SaveResult::Conflict);
  resetForTest();
  loadAtBoot();
  EXPECT_EQ(current().homeWidgetCount, 4);
  EXPECT_EQ(current().homeWidgets[0], HomeWidget::Quote);
  EXPECT_EQ(current().homeWidgets[3], HomeWidget::Photo2);
}

TEST(PocketProfile, CompleteWidgetCapabilitiesWithFullArtwork) {
  auto profile = defaults();
  profile.sleepMode = SleepMode::Brief;
  for (uint8_t i = 0; i < SLEEP_ARTWORK_COUNT; ++i) ASSERT_TRUE(profile.sleepArtwork.insert(i));
  profile.homeWidgetCount = 4;
  profile.homeWidgets[0] = HomeWidget::ReadingTime;
  profile.homeWidgets[1] = HomeWidget::DailyMessage;
  profile.homeWidgets[2] = HomeWidget::NextEvent;
  profile.homeWidgets[3] = HomeWidget::Progress;
  char out[1536]{};
  ASSERT_GT(writeJson(profile, UINT32_MAX, "0123456789abcdef0123456789abcdef", out, sizeof(out)), 0u);
  EXPECT_NE(std::string(out).find(R"("photo","readingTime","quote","progress","cover","photo2")"), std::string::npos);
}
