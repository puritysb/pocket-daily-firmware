#include <EpdFontData.h>
#include <GfxRenderer.h>
#include <PocketUIHost.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "fontIds.h"
#include "host/HostHome.h"
#include "pocket_daily/ContentChecksum.h"
#include "pocket_daily/home/HomeRenderer.h"
#include "util/PowerWakeCue.h"

// Shared Home / Daily Brief painters through the host ABI (P1-3). These pin
// structure and determinism; pixel parity with the device is a hardware check.
namespace {
std::vector<uint8_t> tinyFont() {
  constexpr unsigned count = 95, glyphStart = 76, bitmapStart = glyphStart + count * 16;
  std::vector<uint8_t> bytes(bitmapStart + count, 0);
  const auto put = [&](size_t offset, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = value >> (i * 8);
  };
  std::memcpy(bytes.data(), "CPFONT", 6);
  bytes[8] = 4;
  bytes[12] = 1;
  put(36, 1);
  put(40, count);
  bytes[44] = 12;
  bytes[45] = 10;
  put(56, 64);
  put(64, 32);
  put(68, 126);
  for (unsigned i = 0; i < count; ++i) {
    EpdGlyph glyph{};
    glyph.width = 2;
    glyph.height = 2;
    glyph.advanceX = 48;
    glyph.dataLength = 1;
    glyph.dataOffset = i;
    std::memcpy(bytes.data() + glyphStart + i * 16, &glyph, sizeof(glyph));
    bytes[bitmapStart + i] = 0xC0;
  }
  return bytes;
}

// One PDCT card (docs/content-card-v1.md) as the companion encodes it.
std::vector<uint8_t> pdct(const char* id, const char* title, const char* text, const char* image = "") {
  std::vector<uint8_t> bytes(512, 0);
  std::memcpy(bytes.data(), "PDCT", 4);
  bytes[4] = 1;
  bytes[6] = 16;
  bytes[9] = 2;
  std::strcpy(reinterpret_cast<char*>(bytes.data() + 16), id);
  std::strcpy(reinterpret_cast<char*>(bytes.data() + 49), title);
  std::strcpy(reinterpret_cast<char*>(bytes.data() + 74), text);
  std::strcpy(reinterpret_cast<char*>(bytes.data() + 427), image);
  const uint32_t crc = PocketDaily::Content::contentCrcUpdate(UINT32_MAX, bytes.data(), 508) ^ UINT32_MAX;
  for (unsigned i = 0; i < 4; ++i) bytes[508 + i] = static_cast<uint8_t>(crc >> (8 * i));
  return bytes;
}

// A 64x64 checkerboard PBM, dark enough to count.
std::vector<uint8_t> checkerPbm() {
  const std::string header = "P4\n64 64\n";
  std::vector<uint8_t> bytes(header.begin(), header.end());
  for (int row = 0; row < 64; ++row)
    for (int column = 0; column < 8; ++column) bytes.push_back(((row / 8) + column) % 2 ? 0xFF : 0x00);
  return bytes;
}

pdui_profile defaults() {
  pdui_profile p{};
  p.home_items[0] = 1;
  p.home_items[1] = 2;
  p.home_items[2] = 3;
  p.home_count = 3;
  p.daily_word = 1;
  p.weather = 0;
  p.next_event = 1;
  p.sleep_mode = 0;
  p.sleep_sections[0] = 1;
  p.sleep_sections[1] = 2;
  p.sleep_sections[2] = 3;
  p.sleep_sections[3] = 4;
  p.sleep_count = 4;
  return p;
}

class HomePreview : public testing::TestWithParam<std::pair<uint32_t, uint32_t>> {
 protected:
  std::unique_ptr<pdui_context, decltype(&pdui_destroy)> context{nullptr, pdui_destroy};
  void SetUp() override {
    auto font = tinyFont();
    pdui_context* raw = nullptr;
    // Physical landscape framebuffer, portrait logical page, like the app.
    ASSERT_EQ(pdui_create(GetParam().first, GetParam().second, 0, font.data(), font.size(), &raw), PDUI_OK);
    context.reset(raw);
  }
  std::vector<uint8_t> frame() {
    pdui_frame_info info{};
    EXPECT_EQ(pdui_get_frame_info(context.get(), &info), PDUI_OK);
    std::vector<uint8_t> pixels(info.byte_count);
    EXPECT_EQ(pdui_copy_frame(context.get(), pixels.data(), pixels.size()), PDUI_OK);
    return pixels;
  }
  std::vector<uint8_t> home(const pdui_profile& p, uint32_t samples = PDUI_SAMPLE_ALL, uint32_t selected = 0) {
    EXPECT_EQ(pdui_render_home(context.get(), &p, samples, selected), PDUI_OK);
    return frame();
  }
  std::vector<uint8_t> brief(const pdui_profile& p, uint32_t samples = PDUI_SAMPLE_ALL) {
    EXPECT_EQ(pdui_render_brief(context.get(), &p, samples), PDUI_OK);
    return frame();
  }
  static size_t ink(const std::vector<uint8_t>& pixels) {
    size_t bits = 0;
    for (auto byte : pixels) bits += 8 - __builtin_popcount(byte);  // 0 is black
    return bits;
  }
};
}  // namespace

TEST_P(HomePreview, ClassicRockerPlacementResetsWhenSwitchingBackToX4) {
  const auto original = home(defaults());
  ASSERT_EQ(pdui_set_classic_keys(context.get(), 2), PDUI_INVALID_ARGUMENT);
  ASSERT_EQ(pdui_set_classic_keys(context.get(), 1), PDUI_OK);
  const auto classic = home(defaults());
  EXPECT_EQ(classic != original, GetParam().first == 800);
  ASSERT_EQ(pdui_set_classic_keys(context.get(), 0), PDUI_OK);
  EXPECT_EQ(home(defaults()), original);
}

TEST_P(HomePreview, DefaultHomeAndBriefDrawDeterministically) {
  const auto first = home(defaults());
  EXPECT_GT(ink(first), 2000u);
  EXPECT_EQ(home(defaults()), first);
  const auto sleep = brief(defaults());
  EXPECT_GT(ink(sleep), 2000u);
  EXPECT_NE(sleep, first);
  EXPECT_EQ(brief(defaults()), sleep);
}

TEST_P(HomePreview, SelectsAdaptiveHomeWithoutChangingEarlierPreviewRevisions) {
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 7), PDUI_OK);
  const auto buttons = home(defaults());
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 8), PDUI_OK);
  const auto earlierTouch = home(defaults());
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 9), PDUI_OK);
  const auto adaptiveTouch = home(defaults());
  EXPECT_NE(adaptiveTouch, earlierTouch);
  EXPECT_NE(adaptiveTouch, buttons);
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 10), PDUI_OK);
  const auto navigation = home(defaults());
  EXPECT_NE(navigation, adaptiveTouch);
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 9), PDUI_OK);
  EXPECT_EQ(home(defaults()), adaptiveTouch);
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 8), PDUI_OK);
  EXPECT_EQ(home(defaults()), earlierTouch);
  ASSERT_EQ(pdui_set_interface_revision(context.get(), 7), PDUI_OK);
  EXPECT_EQ(home(defaults()), buttons);
}

TEST_P(HomePreview, DailyMessageChangesHomeAndLeavesBriefAlone) {
  auto profile = defaults();
  profile.home_items[0] = 14;  // Reading dashboard
  profile.home_count = 1;
  const auto empty = home(profile);
  const auto sleep = brief(profile);
  profile.daily_word |= 2u << 1;
  const auto quote = home(profile);
  EXPECT_NE(quote, empty);
  EXPECT_EQ(home(profile), quote);
  EXPECT_EQ(brief(profile), sleep);
  profile.daily_word = 15u << 1;
  EXPECT_NE(home(profile), quote);

  for (const auto layout :
       {PocketDaily::DailyProfile::HomeItem::ClockLine, PocketDaily::DailyProfile::HomeItem::ClockLandscape}) {
    profile.home_items[0] = static_cast<uint8_t>(layout);
    profile.daily_word = 0;
    const auto clock = home(profile);
    profile.daily_word = 2u << 1;
    EXPECT_NE(home(profile), clock) << static_cast<int>(layout);
  }
}

TEST(WeatherPanel, ConditionShapesRemainDistinctAtCompactSize) {
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  renderer.setOrientation(GfxRenderer::Portrait);
  PocketUIHost::registerUiFonts(renderer);
  PocketDaily::Weather weather{};
  weather.clear();
  weather.valid = true;
  weather.tempC = -12;
  std::vector<std::vector<uint8_t>> shapes;
  for (int code : {-1, 0, 2, 3, 45, 61, 73, 95}) {
    renderer.clearScreen();
    weather.code = code;
    ASSERT_EQ(PocketDaily::HomeDraw::drawWeatherPanel(renderer, weather, 12, 20, 230, 56, {}), 56);
    std::vector<uint8_t> pixels(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    EXPECT_EQ(std::find(shapes.begin(), shapes.end(), pixels), shapes.end()) << code;
    shapes.push_back(std::move(pixels));
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST_P(HomePreview, WeatherPlacementAndNextEventChangeTheFace) {
  auto p = defaults();
  const auto bottom = home(p);
  p.weather = 1;
  const auto top = home(p);
  p.weather = 2;
  const auto off = home(p);
  EXPECT_NE(bottom, top);
  EXPECT_NE(bottom, off);
  EXPECT_NE(top, off);
  EXPECT_LT(ink(off), ink(bottom));
  p = defaults();
  p.next_event = 0;
  EXPECT_NE(home(p), bottom);
}

TEST_P(HomePreview, ItemOrderDecidesThePrimaryPanel) {
  auto readingFirst = defaults();
  auto studyFirst = defaults();
  studyFirst.home_items[0] = 2;
  studyFirst.home_items[1] = 1;
  EXPECT_NE(home(readingFirst), home(studyFirst));
  // Selecting the second item pages the carousel.
  EXPECT_NE(home(readingFirst, PDUI_SAMPLE_ALL, 0), home(readingFirst, PDUI_SAMPLE_ALL, 1));
  // Out-of-range selection clamps instead of failing.
  EXPECT_EQ(pdui_render_home(context.get(), &readingFirst, PDUI_SAMPLE_ALL, 99), PDUI_OK);
}

TEST_P(HomePreview, RetiredProviderAndMonitorItemsAndSamplesDrawNothing) {
  // provider (3) and monitor (4) were fed only by the retired AgentDeck
  // daemon: a profile may still name them, and the retired sample bits stay
  // accepted, but neither changes a single pixel.
  auto readingOnly = defaults();
  readingOnly.home_items[0] = 1;
  readingOnly.home_count = 1;
  auto withRetired = defaults();
  withRetired.home_items[0] = 4;
  withRetired.home_items[1] = 1;
  withRetired.home_items[2] = 3;
  withRetired.home_count = 3;
  const auto expected = home(readingOnly, PDUI_SAMPLE_ALL);
  EXPECT_EQ(home(withRetired, PDUI_SAMPLE_ALL), expected);
  const uint32_t retired = PDUI_SAMPLE_PROVIDER | PDUI_SAMPLE_USAGE;
  EXPECT_EQ(home(readingOnly, PDUI_SAMPLE_ALL & ~retired), expected);
  EXPECT_EQ(brief(defaults(), PDUI_SAMPLE_ALL & ~retired), brief(defaults(), PDUI_SAMPLE_ALL));
}

TEST_P(HomePreview, BriefSectionOrderIsHonoured) {
  auto weatherFirst = defaults();
  weatherFirst.sleep_sections[0] = 3;
  weatherFirst.sleep_sections[1] = 1;
  weatherFirst.sleep_sections[2] = 2;
  weatherFirst.sleep_count = 3;
  EXPECT_NE(brief(weatherFirst), brief(defaults()));
}

TEST_P(HomePreview, EmptyStudyDoesNotInventVocabularyWithoutOptIn) {
  auto profile = defaults();
  profile.sleep_count = 1;
  profile.sleep_sections[0] = 2;
  profile.daily_word = 0;
  const auto empty = brief(profile, 0);
  profile.daily_word = 1;
  EXPECT_NE(brief(profile, 0), empty);
  profile.daily_word = 0;
  EXPECT_EQ(brief(profile, 0), empty);
}

TEST_P(HomePreview, EmptySamplesStillDrawTheShell) {
  EXPECT_GT(ink(home(defaults(), 0)), 500u);
  EXPECT_GT(ink(brief(defaults(), 0)), 100u);
}

TEST_P(HomePreview, InvalidProfilesAreRejectedAndLeaveNoFrame) {
  ASSERT_EQ(pdui_render_home(context.get(), nullptr, 0, 0), PDUI_INVALID_ARGUMENT);
  auto empty = defaults();
  empty.home_count = 0;
  auto duplicate = defaults();
  duplicate.home_items[1] = 1;
  auto unknown = defaults();
  unknown.home_items[0] = 9;
  auto weather = defaults();
  weather.weather = 3;
  auto sleep = defaults();
  sleep.sleep_count = 0;
  for (const auto& p : {empty, duplicate, unknown, weather, sleep}) {
    EXPECT_EQ(pdui_render_home(context.get(), &p, PDUI_SAMPLE_ALL, 0), PDUI_INVALID_ARGUMENT);
    pdui_frame_info info{};
    EXPECT_EQ(pdui_get_frame_info(context.get(), &info), PDUI_NO_FRAME);
    EXPECT_EQ(pdui_render_brief(context.get(), &p, PDUI_SAMPLE_ALL), PDUI_INVALID_ARGUMENT);
  }
  const auto p = defaults();
  EXPECT_EQ(pdui_render_home(context.get(), &p, 1u << 10, 0), PDUI_INVALID_ARGUMENT);
}

// X3 (528x792 portrait) and X4 (480x800 portrait) physical landscape panels.
// The order and fallback rules shared by the device overview and the preview.
TEST(HomeRowSources, EmptyLibraryKeepsReadingFirstWithoutInventedContent) {
  using PocketDaily::Home::RowSource;
  const auto profile = PocketDaily::DailyProfile::defaults();
  RowSource out[PocketDaily::DailyProfile::HOME_ITEM_CAP];
  PocketDaily::Home::RowAvailability available;
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, available, out), 1);
  EXPECT_EQ(out[0], RowSource::RecentBooks);
  available.appCards = true;
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, available, out), 1);
  EXPECT_EQ(out[0], RowSource::RecentBooks);
}

TEST(SleepWakeCue, BookOpensOnlyInsideTheExistingX3Tab) {
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  renderer.clearScreen();
  PowerWakeCue::draw(renderer, PowerWakeCue::Placement::TopBook, "");
  const std::vector<uint8_t> resting(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
  PowerWakeCue::draw(renderer, PowerWakeCue::Placement::TopBook, "", true);
  const std::vector<uint8_t> opening(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
  EXPECT_NE(resting, opening);
  EXPECT_TRUE(panel.guardsIntact());
  // The same tab is fully repainted, with no accumulating trails.
  PowerWakeCue::draw(renderer, PowerWakeCue::Placement::TopBook, "");
  EXPECT_EQ(std::vector<uint8_t>(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize()), resting);
}

TEST(HomeRowSources, FollowProfileOrderAndSkipItemsWithoutContent) {
  using PocketDaily::DailyProfile::HomeItem;
  using PocketDaily::Home::RowSource;
  auto profile = PocketDaily::DailyProfile::defaults();
  profile.homeItems[0] = HomeItem::Reading;
  profile.homeItems[1] = HomeItem::Study;
  profile.homeCount = 2;
  PocketDaily::Home::RowAvailability all;
  all.book = all.appCards = true;
  RowSource out[PocketDaily::DailyProfile::HOME_ITEM_CAP];
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, all, out), 2);
  EXPECT_EQ(out[0], RowSource::Reading);
  EXPECT_EQ(out[1], RowSource::AppCards);

  // Retired daemon items still parse but never produce a page.
  profile.homeItems[0] = HomeItem::Monitor;
  profile.homeItems[1] = HomeItem::Study;
  profile.homeItems[2] = HomeItem::Provider;
  profile.homeCount = 3;
  PocketDaily::Home::RowAvailability none;
  profile.dailyWord = true;
  // No cards: the daily word stands in while the profile keeps it...
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, none, out), 1);
  EXPECT_EQ(out[0], RowSource::DailyWord);
  // ...and Study adds nothing when it does not.
  profile.dailyWord = false;
  EXPECT_EQ(PocketDaily::Home::homeRowSources(profile, none, out), 0);
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, all, out), 1);
  EXPECT_EQ(out[0], RowSource::AppCards);
  // A Word item of its own: Study shows only the app cards, never the word twice.
  profile.dailyWord = true;
  profile.homeItems[0] = HomeItem::Word;
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, none, out), 1);
  EXPECT_EQ(out[0], RowSource::DailyWord);
  ASSERT_EQ(PocketDaily::Home::homeRowSources(profile, all, out), 2);
  EXPECT_EQ(out[1], RowSource::AppCards);
}

// Home row text and the Brief weather label, shared by PocketDailyActivity and
// the Sync screen presenter (docs/pocket-screen-present-v1.md).
TEST(HomeRowText, CardSummaryFollowsTheReaderRules) {
  PocketDaily::Card card{};
  std::strcpy(card.question, "Chapter three");
  std::strcpy(card.context, "before dinner");
  char activity[192];
  PocketDaily::Home::cardRowActivity(card, activity, sizeof(activity));
  EXPECT_STREQ(activity, "Chapter three - before dinner");
  EXPECT_STREQ(PocketDaily::Home::cardRowTitle(card), "POCKET");
  std::strcpy(card.title, "Goal");
  EXPECT_STREQ(PocketDaily::Home::cardRowTitle(card), "Goal");
  // The daily word shows only its prompt; a context equal to the question or
  // one that does not fit is left for the detail view.
  std::strcpy(card.module, "local");
  PocketDaily::Home::cardRowActivity(card, activity, sizeof(activity));
  EXPECT_STREQ(activity, "Chapter three");
  std::strcpy(card.module, "app");
  std::strcpy(card.context, "Chapter three");
  PocketDaily::Home::cardRowActivity(card, activity, sizeof(activity));
  EXPECT_STREQ(activity, "Chapter three");
  std::strcpy(card.context, "abcdefghijklmnop");
  char small[30];
  PocketDaily::Home::cardRowActivity(card, small, sizeof(small));
  EXPECT_STREQ(small, "Chapter three");
  card.question[0] = '\0';
  PocketDaily::Home::cardRowActivity(card, small, sizeof(small));
  EXPECT_STREQ(small, "abcdefghijklmnop");
}

TEST(HomeRowText, BriefWeatherLabelCarriesPlaceDateAndSavedMark) {
  PocketDaily::Weather weather{};
  std::strcpy(weather.days[0].date, "2026-09-26");
  weather.dayCount = 1;
  char label[PocketDaily::Home::BRIEF_WEATHER_LABEL_BYTES];
  PocketDaily::Home::briefWeatherLabel(label, sizeof(label), weather, "Weather", false);
  EXPECT_STREQ(label, "Weather \xC2\xB7 09.26");
  std::strcpy(weather.place, "서울");
  PocketDaily::Home::briefWeatherLabel(label, sizeof(label), weather, "Weather", true);
  EXPECT_STREQ(label, "서울 \xC2\xB7 09.26 SAVED");
  weather.dayCount = 0;
  weather.tomorrow.date[0] = '\0';
  PocketDaily::Home::briefWeatherLabel(label, sizeof(label), weather, "Weather", true);
  EXPECT_STREQ(label, "서울");
}

TEST_P(HomePreview, MyCardsReplaceTheSampleAndShowTheirImage) {
  auto p = defaults();
  p.home_items[0] = 2;  // My cards first, so the first page is the card
  p.home_items[1] = 1;
  const auto sample = home(p);
  const auto plain = pdct("note", "Reading goal", "Chapter three today");
  const auto withImage = pdct("note", "Reading goal", "Chapter three today", "qr.pbm");
  const auto qr = checkerPbm();
  pdui_card_input cards[1] = {{plain.data(), plain.size(), nullptr, 0}};
  ASSERT_EQ(pdui_set_cards(context.get(), cards, 1), PDUI_OK);
  const auto mine = home(p);
  EXPECT_NE(mine, sample);
  cards[0] = {withImage.data(), withImage.size(), qr.data(), qr.size()};
  ASSERT_EQ(pdui_set_cards(context.get(), cards, 1), PDUI_OK);
  const auto pictured = home(p);
  EXPECT_GT(ink(pictured), ink(mine) + 500) << "The card image is drawn on Home";

  // Invalid input leaves the previous set in place.
  auto broken = withImage;
  broken[60] ^= 1;
  cards[0] = {broken.data(), broken.size(), qr.data(), qr.size()};
  EXPECT_EQ(pdui_set_cards(context.get(), cards, 1), PDUI_INVALID_CARD);
  cards[0] = {withImage.data(), withImage.size(), nullptr, 0};
  EXPECT_EQ(pdui_set_cards(context.get(), cards, 1), PDUI_INVALID_IMAGE) << "Named image missing";
  EXPECT_EQ(pdui_set_cards(context.get(), nullptr, 4), PDUI_INVALID_ARGUMENT);
  EXPECT_EQ(home(p), pictured);
  ASSERT_EQ(pdui_set_cards(context.get(), nullptr, 0), PDUI_OK);
  EXPECT_EQ(home(p), sample);
}

TEST_P(HomePreview, DailyWordItemAndPinnedCardSection) {
  // Word as its own item: without app cards, Study adds nothing extra.
  auto p = defaults();
  p.home_items[0] = 5;
  p.home_count = 1;
  const auto word = home(p, PDUI_SAMPLE_ALL & ~PDUI_SAMPLE_STUDY);
  EXPECT_GT(ink(word), 2000u);
  p.home_items[1] = 2;
  p.home_count = 2;
  // Study with Word present does not repeat the daily word, so paging stays on one item.
  EXPECT_EQ(home(p, PDUI_SAMPLE_ALL & ~PDUI_SAMPLE_STUDY, 1), home(p, PDUI_SAMPLE_ALL & ~PDUI_SAMPLE_STUDY, 0));

  auto sleep = defaults();
  sleep.sleep_sections[0] = 5;
  sleep.sleep_count = 1;
  const auto none = brief(sleep, PDUI_SAMPLE_ALL & ~PDUI_SAMPLE_STUDY);
  const auto withCard = pdct("contact", "If found", "Please call 010-0000-0000", "qr.pbm");
  const auto qr = checkerPbm();
  pdui_card_input cards[1] = {{withCard.data(), withCard.size(), qr.data(), qr.size()}};
  ASSERT_EQ(pdui_set_cards(context.get(), cards, 1), PDUI_OK);
  const auto pinned = brief(sleep, PDUI_SAMPLE_ALL & ~PDUI_SAMPLE_STUDY);
  EXPECT_GT(ink(pinned), ink(none) + 500) << "The pinned card and its image are on the sleep frame";
  // It stays while a book is open, unlike the study section.
  sleep.sleep_sections[1] = 1;
  sleep.sleep_count = 2;
  EXPECT_GT(ink(brief(sleep)), ink(pinned));
}

INSTANTIATE_TEST_SUITE_P(Panels, HomePreview, testing::Values(std::make_pair(792u, 528u), std::make_pair(800u, 480u)));

// Capture the actual painter callback, not a duplicate of its layout formula.
TEST(HomeCoverLayout, PortraitFrameSurvivesDailyPanelChangesAndRotations) {
  for (const auto [width, height] : {std::pair{792, 528}, {800, 480}}) {
    HalDisplay panel(width, height);
    GfxRenderer renderer(panel);
    renderer.begin();
    for (int rotation = 0; rotation < 4; ++rotation) {
      renderer.setOrientation(static_cast<GfxRenderer::Orientation>(rotation));
      for (const auto placement :
           {PocketDaily::DailyProfile::WeatherPanel::Top, PocketDaily::DailyProfile::WeatherPanel::Bottom,
            PocketDaily::DailyProfile::WeatherPanel::Off}) {
        struct Cover {
          int x = 0, y = 0, w = 0, h = 0;
        } cover;
        PocketDaily::Glance glance{};
        PocketDaily::Home::Row row{};
        row.reading = true;
        PocketDaily::Home::HomeView view{};
        view.isX3 = width == 792;
        view.rows = &row;
        view.count = 1;
        view.reading = {true, "Sample book", "Author", 35};
        view.glance = &glance;
        view.profile.weather = placement;
        PocketDaily::Home::Env env{};
        env.metrics = {8, 48, 12, 16, 20};
        env.context = &cover;
        env.drawCover = [](void* target, GfxRenderer&, int x, int y, int w, int h) {
          *static_cast<Cover*>(target) = {x, y, w, h};
          return true;
        };
        PocketDaily::Home::renderHome(renderer, view, env);
        EXPECT_GT(cover.w, 12);
        EXPECT_GT(cover.h, cover.w);
        EXPECT_LE(std::abs(cover.w * 3 - cover.h * 2), 2);
        EXPECT_GE(cover.x, 0);
        EXPECT_GE(cover.y, 0);
        EXPECT_LE(cover.x + cover.w, renderer.getScreenWidth());
        EXPECT_LE(cover.y + cover.h, renderer.getScreenHeight());
        EXPECT_TRUE(panel.guardsIntact());
      }
    }
  }
}

TEST(HomeProgress, BoundsLabelsAndBarsBeforeNarrowing) {
  using namespace PocketDaily;
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.setOrientation(GfxRenderer::Portrait);
  Glance glance{};
  Home::Row row{};
  row.reading = true;
  Home::HomeView home{};
  home.rows = &row;
  home.count = 1;
  home.glance = &glance;
  home.profile.homeCount = 1;
  home.profile.homeItems[0] = DailyProfile::HomeItem::Reading;
  home.reading = {true, "Example", "Author", 0};
  Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  const auto pixels = [&] {
    EXPECT_TRUE(panel.guardsIntact());
    return Content::contentCrcUpdate(UINT32_MAX, panel.getFrameBuffer(), panel.getBufferSize());
  };
  const auto check = [](auto render, int overflow) {
    EXPECT_EQ(render(overflow), render(100));
    EXPECT_NE(render(99), render(100));
    EXPECT_NE(render(0), render(-1));
    EXPECT_EQ(render(-2), render(-1));
  };
  check(
      [&](int percent) {
        home.reading.percent = percent;
        Home::renderHome(renderer, home, env);
        return pixels();
      },
      256);

  Home::BookSummary book{};
  book.valid = true;
  strcpy(book.title, "Example");
  row.reading = false;
  row.shelfIndex = 0;
  home.recentBooks = &book;
  home.recentCount = 1;
  home.profile.homeItems[0] = DailyProfile::HomeItem::ReadingList;
  check(
      [&](int percent) {
        book.percent = static_cast<int8_t>(percent);
        Home::renderHome(renderer, home, env);
        return pixels();
      },
      127);

  Card card{};
  Home::BriefView brief{};
  brief.glance = &glance;
  brief.pocketCard = &card;
  brief.reading = home.reading;
  brief.profile.sleepCount = 1;
  brief.profile.sleepSections[0] = DailyProfile::SleepSection::Reading;
  check(
      [&](int percent) {
        brief.reading.percent = percent;
        Home::renderBrief(renderer, brief, env);
        return pixels();
      },
      256);
}

TEST(HomeCoverLayout, PortraitCoverUsesSpaceReleasedByShortMetadataAndCompactHeader) {
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.setOrientation(GfxRenderer::Portrait);
  struct Layout {
    int header = 0, x = 0, y = 0, w = 0, h = 0;
  } layout;
  PocketDaily::Glance glance{};
  PocketDaily::Home::Row row{};
  row.reading = true;
  PocketDaily::Home::HomeView view{};
  view.rows = &row;
  view.count = 1;
  view.glance = &glance;
  view.profile.weather = PocketDaily::DailyProfile::WeatherPanel::Off;
  PocketDaily::Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  env.context = &layout;
  env.drawHeader = [](void* context, const GfxRenderer&, int, int, int, int height, const char*, const char*, bool) {
    static_cast<Layout*>(context)->header = height;
  };
  env.drawCover = [](void* context, GfxRenderer&, int x, int y, int width, int height) {
    auto& out = *static_cast<Layout*>(context);
    out.x = x;
    out.y = y;
    out.w = width;
    out.h = height;
    return true;
  };
  view.reading = {true, "Quiet", "An author with a longer name", 35};
  PocketDaily::Home::renderHome(renderer, view, env);
  const auto shortTitle = layout;
  EXPECT_LT(layout.header, env.metrics.headerHeight);
  EXPECT_GT(layout.w, 300);
  view.reading = {true, "A thoughtful journey through distant cities, quiet libraries and the stories we carry home",
                  "An author with a longer name", 35};
  PocketDaily::Home::renderHome(renderer, view, env);
  EXPECT_LT(layout.h, shortTitle.h);
  EXPECT_LT(layout.w, shortTitle.w);
  EXPECT_EQ(layout.y, shortTitle.y);
  EXPECT_LT(layout.y + layout.h, renderer.getScreenHeight() - 100);
  EXPECT_TRUE(panel.guardsIntact());
}

TEST(HomeTouchControls, FooterHitAreasAndPickerRowsFitBothPortraitPanelSizes) {
  namespace Home = PocketDaily::Home;
  namespace Drawing = PocketDaily::HomeDraw;
  for (const auto width : {480, 552}) {
    HalDisplay panel(width == 480 ? 800 : 768, width);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    renderer.setOrientation(GfxRenderer::Portrait);
    const int top = Drawing::touchActionsTop(renderer);
    EXPECT_EQ(Drawing::touchActionAt(renderer, width / 8, top - 1), -1);
    EXPECT_EQ(Drawing::touchActionAt(renderer, width / 4, top + 20), -1);
    EXPECT_EQ(Drawing::touchActionAt(renderer, width - 1, top + 20), -1);
    for (int slot = 0; slot < 4; ++slot)
      EXPECT_EQ(Drawing::touchActionAt(renderer, (2 * slot + 1) * width / 8, top + 20), slot);

    PocketDaily::Glance glance{};
    Home::Row rows[2]{};
    rows[0].reading = true;
    rows[1].calendarPage = true;
    int targets[4][2]{};
    Home::HomeView view;
    view.isX3 = false;
    view.touchControls = true;
    view.choosingView = true;
    view.rows = rows;
    view.count = 2;
    view.glance = &glance;
    view.viewTargets = targets;
    Home::Env env;
    env.metrics = {5, 84, 10, 20, 30};
    Home::renderHome(renderer, view, env);
    EXPECT_GT(targets[0][1] - targets[0][0], 32);
    EXPECT_LT(targets[0][1], targets[1][0]);
    EXPECT_LT(targets[1][1], top);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST(HomeTouchControls, FullWidthSyncFooterAcceptsTapsAcrossSupportedPanels) {
  namespace Drawing = PocketDaily::HomeDraw;
  constexpr auto fullWidth = Drawing::TouchActionLayout::FullWidth;
  for (const auto width : {480, 552}) {
    HalDisplay panel(width == 480 ? 800 : 768, width);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    const int top = Drawing::touchActionsTop(renderer, fullWidth);
    const int height = renderer.getScreenHeight();
    const int bottom = height - Drawing::panelInsets(renderer).bottom;
    EXPECT_GE(bottom - top - 8, 44);
    for (const auto x : {width / 8, width / 2, width * 7 / 8}) {
      EXPECT_EQ(Drawing::touchActionAt(renderer, x, top + 3, fullWidth), -1);
      EXPECT_EQ(Drawing::touchActionAt(renderer, x, top + 4, fullWidth), 0);
      EXPECT_EQ(Drawing::touchActionAt(renderer, x, bottom - 5, fullWidth), 0);
      EXPECT_EQ(Drawing::touchActionAt(renderer, x, bottom - 4, fullWidth), -1);
    }
    const auto insets = Drawing::panelInsets(renderer);
    EXPECT_EQ(insets.left, width == 552 ? 8 : 0);
    EXPECT_EQ(Drawing::touchActionAt(renderer, insets.left + 5, top + 20, fullWidth), -1);
    EXPECT_EQ(Drawing::touchActionAt(renderer, insets.left + 6, top + 20, fullWidth), 0);
    EXPECT_EQ(Drawing::touchActionAt(renderer, width - insets.right - 7, top + 20, fullWidth), 0);
    EXPECT_EQ(Drawing::touchActionAt(renderer, width - insets.right - 6, top + 20, fullWidth), -1);
    renderer.clearScreen();
    Drawing::drawTouchActions(renderer, {}, "Exit", nullptr, nullptr, nullptr, fullWidth);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

// One logical portrait pixel. The panel buffer is landscape, 1 = white.
bool portraitInk(const GfxRenderer& renderer, const int x, const int y) {
  const int panelWidth = std::max(renderer.getScreenWidth(), renderer.getScreenHeight());
  const int panelHeight = std::min(renderer.getScreenWidth(), renderer.getScreenHeight());
  const int physicalY = panelHeight - 1 - x;
  return !(renderer.getFrameBuffer()[physicalY * panelWidth / 8 + y / 8] & (0x80 >> (y % 8)));
}

// The EEGO A4's case rounds the corners (24 px top, 40 px bottom). No footer or
// header ink may fall outside that curve in any layout.
TEST(HomeTouchControls, A4CornersHideNoInk) {
  using namespace PocketDaily;
  namespace Drawing = HomeDraw;
  HalDisplay panel(768, 552);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  auto expectVisible = [&](const char* what) {
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    SCOPED_TRACE(what);
    int hidden = 0;
    for (int y = 0; y < 768; ++y) {
      const bool top = y < 24;
      if (!top && y < 768 - 40) continue;
      const double radius = top ? 24 : 40;
      const double dy = top ? 24 - y - 0.5 : y - (768 - 40) + 0.5;
      const int clipped = static_cast<int>(std::ceil(radius - std::sqrt(radius * radius - dy * dy)));
      for (int x = 0; x < clipped; ++x) hidden += portraitInk(renderer, x, y) + portraitInk(renderer, 551 - x, y);
    }
    EXPECT_EQ(hidden, 0);
  };
  for (const auto layout : {Drawing::TouchActionLayout::Adaptive, Drawing::TouchActionLayout::FullWidth,
                            Drawing::TouchActionLayout::Navigation}) {
    for (int rotation = 0; rotation < 4; ++rotation) {
      renderer.setOrientation(static_cast<GfxRenderer::Orientation>(rotation));
      renderer.clearScreen();
      Drawing::drawTouchActions(renderer, {}, "CrossPoint", "Library", "Views", "Sync", layout);
      // Corner radii are portrait-referenced, so only the portrait mask is exact.
      if (rotation == 0) expectVisible("footer");
      EXPECT_TRUE(panel.guardsIntact());
    }
  }
  Glance glance{};
  const Home::Row rows[2]{{.shelfIndex = 0}, {.shelfIndex = 1}};
  Home::HomeView view{};
  view.isX3 = false;
  view.touchControls = view.adaptiveTouchControls = true;
  view.glance = &glance;
  view.rows = rows;
  view.count = 2;
  view.profile = DailyProfile::defaults();
  view.clock.date = 20261115;
  view.clock.minute = 581;
  Home::Env env{};
  env.metrics = {10, 84, 16, 20, 0};
  int headerY = -1;
  env.context = &headerY;
  env.drawHeader = [](void* out, const GfxRenderer&, int, int y, int, int, const char*, const char*, bool) {
    *static_cast<int*>(out) = y;
  };
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  Home::renderHome(renderer, view, env);
  EXPECT_EQ(headerY, 19);
  expectVisible("home");
  // The footer clears from its top edge down, so ink touching it is a cut line.
  const int footerTop = Drawing::touchActionsTop(renderer, Drawing::TouchActionLayout::Adaptive);
  for (int y = footerTop - 8; y < footerTop; ++y)
    for (int x = 0; x < 552; ++x) ASSERT_FALSE(portraitInk(renderer, x, y)) << x << "," << y;

  Home::BriefView brief{};
  brief.isSleep = true;
  brief.profile = view.profile;
  const Card card{};
  brief.glance = &glance;
  brief.pocketCard = &card;
  brief.status = "Synced today gjpqy";
  Home::renderBrief(renderer, brief, env);
  expectVisible("brief");
  int below = 0;
  for (int y = 752; y < 768; ++y)
    for (int x = 0; x < 552; ++x) below += portraitInk(renderer, x, y);
  EXPECT_EQ(below, 0);
}

TEST(HomeTouchControls, NavigationBarHasThreeTargetsAndNoDeadRow) {
  namespace Drawing = PocketDaily::HomeDraw;
  constexpr auto layout = Drawing::TouchActionLayout::Navigation;
  for (int width : {480, 552}) {
    HalDisplay panel(width == 480 ? 800 : 768, width);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    for (int rotation = 0; rotation < 4; ++rotation) {
      renderer.setOrientation(static_cast<GfxRenderer::Orientation>(rotation));
      const auto in = Drawing::panelInsets(renderer);
      const int w = renderer.getScreenWidth() - in.left - in.right;
      const int y = renderer.getScreenHeight() - in.bottom - 88;
      ASSERT_EQ(Drawing::touchActionsTop(renderer, layout), y);
      renderer.clearScreen();
      Drawing::drawTouchActions(renderer, {}, "Library", "Sync", "More", nullptr, layout);
      for (int slot = 0; slot < 3; ++slot) {
        const int x = in.left + w * slot / 3;
        EXPECT_EQ(Drawing::touchActionAt(renderer, x + 5, y + 42, layout), -1);
        EXPECT_EQ(Drawing::touchActionAt(renderer, x + 6, y + 4, layout), slot);
        EXPECT_EQ(Drawing::touchActionAt(renderer, x + w / 6, y + 83, layout), slot);
        EXPECT_EQ(Drawing::touchActionAt(renderer, x + w / 6, y + 84, layout), -1);
      }
      EXPECT_TRUE(panel.guardsIntact());
    }
  }
}

TEST(HomeTouchControls, CalendarRejectsClockPaddingAndUnusedDates) {
  PocketDaily::Home::TouchTargets targets;
  EXPECT_EQ(targets.dayAt(48, 200), 0u);
  targets.gridX = 20;
  targets.gridY = 200;
  targets.cellW = 60;
  targets.cellH = 36;
  targets.first = 1;
  targets.days = 31;
  targets.month = 20261200;
  EXPECT_EQ(targets.dayAt(200, 100), 0u);
  EXPECT_EQ(targets.dayAt(21, 201), 0u);
  EXPECT_EQ(targets.dayAt(80, 200), 20261201u);
  EXPECT_EQ(targets.dayAt(200, 344), 20261231u);
  EXPECT_EQ(targets.dayAt(260, 344), 0u);
  EXPECT_EQ(targets.dayAt(440, 255), 0u);
}

TEST(HomeTouchControls, AdaptiveFooterFitsTranslatedLabelsAndUsesTheSameGridForTaps) {
  namespace Drawing = PocketDaily::HomeDraw;
  constexpr auto layout = Drawing::TouchActionLayout::Adaptive;
  constexpr auto bold = EpdFontFamily::BOLD;
  for (const auto width : {480, 552}) {
    HalDisplay panel(width == 480 ? 800 : 768, width);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    for (const auto orientation :
         {GfxRenderer::Orientation::Portrait, GfxRenderer::Orientation::PortraitInverted,
          GfxRenderer::Orientation::LandscapeClockwise, GfxRenderer::Orientation::LandscapeCounterClockwise}) {
      renderer.setOrientation(orientation);
      const int screenWidth = renderer.getScreenWidth();
      const int height = renderer.getScreenHeight();
      const int top = Drawing::touchActionsTop(renderer, layout);
      const int columns = screenWidth < height ? 2 : 4;
      const auto insets = Drawing::panelInsets(renderer);
      const int rowHeight = (height - insets.bottom - top) / (4 / columns);
      ASSERT_GE(rowHeight - 8, 44);
      for (int slot = 0; slot < 4; ++slot) {
        const int x =
            insets.left + (screenWidth - insets.left - insets.right) * (2 * (slot % columns) + 1) / (2 * columns);
        const int y = top + slot / columns * rowHeight;
        EXPECT_EQ(Drawing::touchActionAt(renderer, x, y + 3, layout), -1);
        EXPECT_EQ(Drawing::touchActionAt(renderer, x, y + rowHeight / 2, layout), slot);
        EXPECT_EQ(Drawing::touchActionAt(renderer, x, y + rowHeight - 4, layout), -1);
      }
      const int textWidth = (screenWidth - insets.left - insets.right) / columns - 24;
      for (const char* label : {"CrossPoint", "Bibliothèque", "Библиотека", "Kiválasztás", "Read offline"}) {
        EXPECT_LE(Drawing::measureWrappedFixed(renderer, UI_12_FONT_ID, label, textWidth, 3, bold), 2) << label;
      }
      renderer.clearScreen();
      Drawing::drawTouchActions(renderer, {}, "CrossPoint", "Bibliothèque", "Kiválasztás", "Read offline", layout);
      EXPECT_EQ(renderer.getOrientation(), orientation);
      EXPECT_TRUE(panel.guardsIntact());
    }
  }
}

TEST(HomeCoverLayout, FixedWrapMeasurementMatchesDrawingWithoutPaintingTheMeasurement) {
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.clearScreen();
  for (const char* text :
       {"", "Short", "First line\nSecond line\nThird line", "Words with a long unbrokenabcdefghijklmnop suffix"}) {
    const int count =
        PocketDaily::HomeDraw::measureWrappedFixed(renderer, UI_12_FONT_ID, text, 160, 3, EpdFontFamily::BOLD);
    EXPECT_TRUE(std::all_of(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize(),
                            [](uint8_t byte) { return byte == 0xff; }));
    EXPECT_EQ(
        PocketDaily::HomeDraw::drawWrappedFixed(renderer, UI_12_FONT_ID, 20, 20, text, 160, 3, 32, EpdFontFamily::BOLD),
        count);
    renderer.clearScreen();
  }
}

TEST(HomeCoverLayout, WideLongMetadataKeepsTheProgressBandClear) {
  HalDisplay panel(800, 480);
  GfxRenderer renderer(panel);
  renderer.begin();
  renderer.setOrientation(GfxRenderer::LandscapeCounterClockwise);
  PocketUIHost::registerUiFonts(renderer);
  uint8_t bitmap[156];
  std::fill(std::begin(bitmap), std::end(bitmap), 0xff);
  EpdGlyph glyph{12, 52, fp4::fromPixel(16), 0, 44, sizeof(bitmap), 0};
  EpdUnicodeInterval interval{'M', 'M', 0};
  EpdFontData data{bitmap, &glyph, &interval, 1, 64, 48, -16, true};
  EpdFont font(&data);
  renderer.insertFont(1234, EpdFontFamily(&font));
  ASSERT_EQ(renderer.getLineHeight(1234), 64);
  ASSERT_GE(renderer.getTextWidth(1234, "MMMM"), 60);
  PocketDaily::Glance glance{};
  PocketDaily::Home::Row row{};
  row.reading = true;
  PocketDaily::Home::HomeView view{};
  view.isX3 = false;
  view.rows = &row;
  view.count = 1;
  view.glance = &glance;
  view.profile.weather = PocketDaily::DailyProfile::WeatherPanel::Off;
  PocketDaily::Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  env.text.pick = [](void*, const char* text, int fallback, EpdFontFamily::Style) {
    return text && text[0] == 'M' ? 1234 : fallback;
  };
  view.reading = {true, "", "", 35};
  PocketDaily::Home::renderHome(renderer, view, env);
  const int width = renderer.getScreenWidth();
  const int bottom = renderer.getScreenHeight() - renderer.getLineHeight(SMALL_FONT_ID) - 16;
  const int progressTop = bottom - renderer.getLineHeight(UI_12_FONT_ID) - 24;
  auto band = [&]() {
    std::vector<bool> pixels;
    pixels.reserve(width * (bottom - progressTop));
    for (int y = progressTop; y < bottom; ++y)
      for (int x = width / 2; x < width - 20; ++x)
        pixels.push_back((panel.getFrameBuffer()[y * panel.getDisplayWidthBytes() + x / 8] & (0x80 >> (x % 8))) == 0);
    return pixels;
  };
  const auto baseline = band();
  view.reading = {true,
                  "MMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMMM",
                  "MMMMMMMMMM", 35};
  PocketDaily::Home::renderHome(renderer, view, env);
  EXPECT_EQ(band(), baseline);
  EXPECT_TRUE(panel.guardsIntact());
}

TEST_P(HomePreview, SleepWakeAndCoverOptionsAreIndependentAndReversible) {
  const auto profile = defaults();
  const auto oldFrame = brief(profile);
  ASSERT_EQ(pdui_render_sleep_brief(context.get(), &profile, PDUI_SAMPLE_ALL, 2), PDUI_OK);
  EXPECT_EQ(frame(), oldFrame);
  ASSERT_EQ(pdui_render_sleep_brief(context.get(), &profile, PDUI_SAMPLE_ALL, 3), PDUI_OK);
  const auto withWake = frame();
  EXPECT_NE(withWake, oldFrame);
  ASSERT_EQ(pdui_render_sleep_brief(context.get(), &profile, PDUI_SAMPLE_ALL, 1), PDUI_OK);
  EXPECT_NE(frame(), withWake);
  ASSERT_EQ(pdui_render_sleep_brief(context.get(), &profile, PDUI_SAMPLE_ALL, 2), PDUI_OK);
  EXPECT_EQ(frame(), oldFrame);
  ASSERT_EQ(pdui_render_sleep_brief(context.get(), &profile, PDUI_SAMPLE_ALL, 4), PDUI_INVALID_ARGUMENT);
  pdui_frame_info info{};
  EXPECT_EQ(pdui_get_frame_info(context.get(), &info), PDUI_NO_FRAME);
}

TEST(SleepWakeCue, RemainsAtPhysicalPowerSwitchAndRestoresEveryOrientation) {
  using PowerWakeCue::Placement;
  for (const auto [width, height, placement] : {std::tuple{792, 528, Placement::TopBook},
                                                {800, 480, Placement::RightPower},
                                                {800, 480, Placement::X4RightPower},
                                                {768, 552, Placement::TopRightPower},
                                                {960, 540, Placement::CenteredPower}}) {
    HalDisplay panel(width, height);
    GfxRenderer renderer(panel);
    renderer.begin();
    const bool classic = placement == Placement::RightPower;
    EXPECT_EQ(PowerWakeCue::previewPlacement(width == 792, width, height, classic, false), placement);
    EXPECT_EQ(PowerWakeCue::previewPlacement(width == 792, height, width, false, classic), placement);
    std::vector<uint8_t> portrait;
    for (int rotation = 0; rotation < 4; ++rotation) {
      const auto orientation = static_cast<GfxRenderer::Orientation>(rotation);
      renderer.setOrientation(orientation);
      renderer.clearScreen();
      PowerWakeCue::draw(renderer, placement, "");
      EXPECT_EQ(renderer.getOrientation(), orientation);
      const std::vector<uint8_t> pixels(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
      if (rotation == 0) portrait = pixels;
      EXPECT_EQ(pixels, portrait);
      EXPECT_TRUE(panel.guardsIntact());
      EXPECT_NE(std::count(pixels.begin(), pixels.end(), 0xFF), pixels.size());
    }
    if (placement != Placement::CenteredPower) {
      // Scan actual ink along the physical edge. Portrait maps (x,y) to (y,height-1-x).
      const bool side = placement == Placement::RightPower || placement == Placement::X4RightPower;
      int first = width;
      int last = -1;
      for (int i = 0; i < (side ? width : height); ++i) {
        const int px = side ? i : 0;
        const int py = side ? 4 : height - 1 - i;
        if (!(portrait[py * (width / 8) + px / 8] & (0x80 >> (px % 8)))) {
          first = std::min(first, i);
          last = i;
        }
      }
      ASSERT_GT(last, first);
      const int center = (first + last) / 2;
      if (placement == Placement::TopBook) EXPECT_EQ(center, 458);
      if (placement == Placement::TopRightPower) EXPECT_EQ(center, 416);
      if (placement == Placement::X4RightPower) EXPECT_NEAR(center, 168, 1);
      if (placement == Placement::RightPower) EXPECT_NEAR(center, 74, 1);
      if (side) EXPECT_LT(last, PowerWakeCue::portraitContentTop(placement));
    } else if (placement == Placement::CenteredPower) {
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      constexpr int margin = 80;
      constexpr int heightToCheck = 124;
      std::vector<uint8_t> edge(renderer.getRegionByteSize(0, 0, margin, heightToCheck));
      for (const int x : {0, renderer.getScreenWidth() - margin}) {
        ASSERT_TRUE(renderer.copyRegionToBuffer(x, 0, margin, heightToCheck, edge.data(), edge.size()));
        EXPECT_TRUE(std::all_of(edge.begin(), edge.end(), [](const uint8_t value) { return value == 0xFF; }));
      }
    }
  }
}

TEST(SleepWakeCue, BriefSectionsStartBelowTheWakeTab) {
  using PowerWakeCue::Placement;
  for (const auto [width, height, placement] : {std::tuple{792, 528, Placement::TopBook},
                                                {800, 480, Placement::RightPower},
                                                {800, 480, Placement::X4RightPower},
                                                {768, 552, Placement::TopRightPower},
                                                {960, 540, Placement::CenteredPower}}) {
    HalDisplay panel(width, height);
    GfxRenderer renderer(panel);
    renderer.begin();
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    PocketDaily::Glance glance{};
    PocketDaily::Card card{};
    PocketDaily::Home::BriefView view{};
    view.glance = &glance;
    view.pocketCard = &card;
    view.reading = {true, "Book", "Author", 42};
    view.contentTopInset = PowerWakeCue::portraitContentTop(placement);
    int coverY = -1;
    PocketDaily::Home::Env env{};
    env.metrics = {8, 48, 12, 16, 20};
    env.context = &coverY;
    env.drawCover = [](void* context, GfxRenderer&, int, int y, int, int) {
      *static_cast<int*>(context) = y;
      return true;
    };
    PocketDaily::Home::renderBrief(renderer, view, env);
    EXPECT_GE(coverY, view.contentTopInset);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST_P(HomePreview, EmptyWeatherBriefExplainsHowToAddWeather) {
  auto profile = defaults();
  profile.sleep_count = 1;
  profile.sleep_sections[0] = 3;
  const auto weather = brief(profile, 0);
  // A header/footer alone must not pass as meaningful optional content.
  EXPECT_GT(ink(weather), 3000u);
  profile.sleep_sections[0] = 4;
  EXPECT_NE(weather, brief(profile, 0));
}

TEST_P(HomePreview, EmptyTodayOnlyBriefExplainsItsEmptyState) {
  auto today = defaults();
  today.sleep_count = 1;
  today.sleep_sections[0] = 4;
  auto reading = today;
  reading.sleep_sections[0] = 1;
  const auto absent = brief(reading, 0);
  const auto schedule = brief(today, 0);
  EXPECT_GT(ink(schedule), 1000u);
  EXPECT_GT(ink(absent), 1000u);
  EXPECT_NE(schedule, absent);
}

TEST(BriefHeader, ResolvedFontLineBoxSeparatesHeaderAndBody) {
  EpdFontData data{};
  data.advanceY = 42;
  data.ascender = 30;
  data.descender = -12;
  EpdFont font(&data);
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  renderer.insertFont(1234, EpdFontFamily(&font));
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  PocketDaily::Glance glance{};
  PocketDaily::Card card{};
  PocketDaily::Home::BriefView view{};
  view.glance = &glance;
  view.pocketCard = &card;
  view.reading = {true, "", "", 20};
  view.profile.sleepCount = 1;
  view.profile.sleepSections[0] = PocketDaily::DailyProfile::SleepSection::Reading;
  int coverY = -1;
  PocketDaily::Home::Env env{};
  env.metrics = {8, 48, 12, 16, 20};
  env.context = &coverY;
  env.text.pick = [](void*, const char*, int, EpdFontFamily::Style) { return 1234; };
  env.drawCover = [](void* context, GfxRenderer&, int, int y, int, int) {
    *static_cast<int*>(context) = y;
    return true;
  };
  env.legacySleepHeader = true;
  PocketDaily::Home::renderBrief(renderer, view, env);
  EXPECT_GE(coverY, 8 + 48 + 12 + 42 + 6);
  const auto legacyCoverY = coverY;
  env.legacySleepHeader = false;
  PocketDaily::Home::renderBrief(renderer, view, env);
  EXPECT_EQ(coverY, legacyCoverY - env.metrics.headerHeight);
  EXPECT_TRUE(panel.guardsIntact());
}

TEST(HomeDeskClock, NewFacesChangeWithTimeButIgnoreFlipAnimation) {
  using namespace PocketDaily;
  HalDisplay panel(800, 480);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.setOrientation(GfxRenderer::Portrait);
  Glance glance{};
  Home::HomeView view{};
  view.glance = &glance;
  view.profile.homeCount = 1;
  view.profile.homeItems[0] = DailyProfile::HomeItem::ClockEvent;
  view.clock.date = 20261215;
  Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  std::string label;
  env.context = &label;
  env.drawHeader = [](void* ctx, const GfxRenderer&, int, int, int, int, const char*, const char* time, bool) {
    *static_cast<std::string*>(ctx) = time ? time : "";
  };
  auto render = [&](Home::HomeView::Face face, int minute) {
    view.face = face;
    view.clock.minute = minute;
    Home::renderHome(renderer, view, env);
    return std::vector<uint8_t>(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
  };
  using Face = Home::HomeView::Face;
  const auto flip = render(Face::Flip, 581);
  EXPECT_TRUE(label.empty());
  view.headerTime = true;
  const auto numerals = render(Face::Numerals, 581);
  EXPECT_EQ(label, "09:41");
  const auto dial = render(Face::Dial, 581);
  EXPECT_NE(numerals, dial);
  EXPECT_NE(numerals, flip);
  EXPECT_NE(dial, flip);
  for (auto face : {Face::Numerals, Face::Dial}) {
    const auto first = render(face, 581);
    view.clock.hideColon = true;
    view.clock.foldingFromMinute = 580;
    EXPECT_EQ(first, render(face, 581));
    EXPECT_NE(first, render(face, 582));
    view.clock.hideColon = false;
    view.clock.foldingFromMinute = 1440;
  }
  render(Face::Dial, 1440);
  EXPECT_TRUE(label.empty());
}

TEST(HomeDeskClock, BlinkAndFoldOnlyChangeTheirOwnRegions) {
  for (bool x3 : {false, true}) {
    HalDisplay panel(x3 ? 792 : 800, x3 ? 528 : 480);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    renderer.setOrientation(GfxRenderer::Portrait);
    PocketDaily::Glance glance{};
    PocketDaily::Home::HomeView view{};
    view.isX3 = x3;
    view.glance = &glance;
    view.profile.homeCount = 1;
    view.profile.homeItems[0] = PocketDaily::DailyProfile::HomeItem::ClockEvent;
    view.clock.date = 20261110;
    view.clock.minute = 581;
    PocketDaily::Home::Env env{};
    env.metrics = {5, 84, 10, 20, 30};
    PocketDaily::Home::renderHome(renderer, view, env);
    const std::vector<uint8_t> visible(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    view.clock.hideColon = true;
    PocketDaily::Home::renderHome(renderer, view, env);
    int changed = 0;
    for (size_t i = 0; i < visible.size(); ++i)
      changed += __builtin_popcount(static_cast<unsigned>(visible[i] ^ panel.getFrameBuffer()[i]));
    const int unit = (renderer.getScreenWidth() - 2 * env.metrics.contentSidePadding) / 37;
    EXPECT_EQ(changed, 2 * unit * unit);

    view.clock.hideColon = false;
    view.clock.minute = 582;
    PocketDaily::Home::renderHome(renderer, view, env);
    const std::vector<uint8_t> settled(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    view.clock.foldingFromMinute = 581;
    PocketDaily::Home::renderHome(renderer, view, env);
    const int left = (renderer.getScreenWidth() - 37 * unit) / 2;
    const int stride = panel.getDisplayWidthBytes();
    bool folded = false;
    for (int row = 0; row < panel.getDisplayHeight(); ++row) {
      if (memcmp(settled.data() + row * stride, panel.getFrameBuffer() + row * stride, stride) == 0) continue;
      folded = true;
      const int logicalX = renderer.getScreenWidth() - 1 - row;
      EXPECT_GE(logicalX, left + 29 * unit);
      EXPECT_LT(logicalX, left + 37 * unit);
      const int cardTop = renderer.getScreenHeight() * 3 / 10;
      for (const int edge : {cardTop, cardTop + 11 * unit - 1}) {
        const auto index = row * stride + edge / 8;
        const int mask = 0x80 >> (edge % 8);
        EXPECT_EQ(settled[index] & mask, panel.getFrameBuffer()[index] & mask);
      }
    }
    EXPECT_TRUE(folded);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST(HomeDeskClock, CompactStaysOnReadingAndLandscapeRestoresOrientation) {
  using namespace PocketDaily;
  for (bool x3 : {false, true}) {
    HalDisplay panel(x3 ? 792 : 800, x3 ? 528 : 480);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    Glance glance{};
    Home::HomeView view{};
    view.isX3 = x3;
    view.glance = &glance;
    view.profile = DailyProfile::defaults();
    view.profile.homeItems[0] = DailyProfile::HomeItem::Reading;
    view.profile.homeItems[1] = DailyProfile::HomeItem::ClockCompact;
    view.profile.homeItems[2] = DailyProfile::HomeItem::ClockLandscape;
    view.profile.homeCount = 3;
    Home::RowSource sources[DailyProfile::HOME_ITEM_CAP];
    ASSERT_EQ(Home::homeRowSources(view.profile, {}, sources), 2);
    EXPECT_EQ(sources[0], Home::RowSource::Reading);
    EXPECT_EQ(sources[1], Home::RowSource::DeskClock);

    const Home::Row rows[] = {{.reading = true}, {.clockPage = true}};
    view.rows = rows;
    view.count = 2;
    view.reading = {true, "Example book", "Author", 25};
    view.clock.date = 20261110;
    view.clock.minute = 581;
    Home::Env env{};
    env.metrics = {5, 84, 10, 20, 30};
    int covers = 0;
    env.context = &covers;
    env.drawCover = [](void* context, GfxRenderer&, int, int, int, int) {
      ++*static_cast<int*>(context);
      return true;
    };
    auto capture = [&] {
      Home::renderHome(renderer, view, env);
      return std::vector<uint8_t>(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    };
    const auto compact = capture();
    ++view.clock.minute;
    EXPECT_NE(compact, capture());
    EXPECT_EQ(covers, 2);

    view.selected = 1;
    const auto landscape = capture();
    EXPECT_EQ(renderer.getOrientation(), GfxRenderer::Portrait);
    view.profile.homeItems[2] = DailyProfile::HomeItem::ClockEvent;
    EXPECT_NE(landscape, capture());
    EXPECT_EQ(covers, 2);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST(HomeDeskClock, SecondFoldOnlyChangesTheAdvancingDigit) {
  for (bool x3 : {false, true}) {
    HalDisplay panel(x3 ? 792 : 800, x3 ? 528 : 480);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    renderer.setOrientation(GfxRenderer::Portrait);
    PocketDaily::Glance glance{};
    PocketDaily::Home::HomeView view{};
    view.isX3 = x3;
    view.glance = &glance;
    view.profile.homeCount = 1;
    view.profile.homeItems[0] = PocketDaily::DailyProfile::HomeItem::ClockEvent;
    view.clock.date = 20261110;
    view.clock.minute = 582;
    view.clock.second = 42;
    PocketDaily::Home::Env env{};
    env.metrics = {5, 84, 10, 20, 30};
    PocketDaily::Home::renderHome(renderer, view, env);
    const std::vector<uint8_t> settled(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    view.clock.foldingFromSecond = 41;
    PocketDaily::Home::renderHome(renderer, view, env);
    const int width = renderer.getScreenWidth();
    const int unit = (width - 2 * env.metrics.contentSidePadding) / 57;
    const int left = (width - 57 * unit) / 2;
    const int stride = panel.getDisplayWidthBytes();
    bool folded = false;
    for (int row = 0; row < panel.getDisplayHeight(); ++row) {
      if (memcmp(settled.data() + row * stride, panel.getFrameBuffer() + row * stride, stride) == 0) continue;
      folded = true;
      const int logicalX = width - 1 - row;
      EXPECT_GE(logicalX, left + 49 * unit);
      EXPECT_LT(logicalX, left + 57 * unit);
    }
    EXPECT_TRUE(folded);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST_P(HomePreview, RecentBooksSelectDifferentRowsAndKeepOtherPagesReachable) {
  auto p = defaults();
  p.home_count = 2;
  p.home_items[0] = 11;
  p.home_items[1] = 13;
  p.weather = 2;
  const auto first = home(p, PDUI_SAMPLE_ALL, 0);
  const auto fourth = home(p, PDUI_SAMPLE_ALL, 3);
  EXPECT_NE(first, fourth);
  const auto calendar = home(p, PDUI_SAMPLE_ALL, 4);
  EXPECT_NE(fourth, calendar);
  p.home_items[0] = 12;
  EXPECT_NE(first, home(p, PDUI_SAMPLE_ALL, 0));
  EXPECT_NE(home(p, PDUI_SAMPLE_ALL, 0), home(p, 0, 0));
}

TEST_P(HomePreview, ReadingDashboardRendersSelectedBookInEveryOrientation) {
  auto p = defaults();
  p.home_count = 1;
  p.home_items[0] = static_cast<uint8_t>(PocketDaily::DailyProfile::HomeItem::ReadingDashboard);
  p.weather = 2;
  p.next_event = 0;
  const auto font = tinyFont();
  for (uint32_t orientation = 0; orientation < 4; ++orientation) {
    pdui_context* raw = nullptr;
    ASSERT_EQ(pdui_create(GetParam().first, GetParam().second, orientation, font.data(), font.size(), &raw), PDUI_OK);
    context.reset(raw);
    const auto empty = home(p, 0);
    const auto first = home(p, PDUI_SAMPLE_BOOK, 0);
    EXPECT_GT(ink(empty), 1000u);
    EXPECT_NE(first, empty);
    EXPECT_NE(first, home(p, PDUI_SAMPLE_BOOK, 3));
    EXPECT_EQ(first, home(p, PDUI_SAMPLE_BOOK, 0));
  }
}

TEST(SleepCover, X4ReplacesTheDashboardFrame) {
  using namespace PocketDaily;
  HalDisplay panel(800, 480);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.setOrientation(GfxRenderer::Portrait);
  Glance glance{};
  const Card card{};
  const Home::Row row{.shelfIndex = 0};
  Home::HomeView home{};
  home.isX3 = false;
  home.rows = &row;
  home.count = 1;
  home.glance = &glance;
  home.profile = DailyProfile::defaults();
  home.clock.date = 20261120;
  home.clock.minute = 581;

  Home::BriefView sleep{};
  sleep.glance = &glance;
  sleep.pocketCard = &card;
  sleep.profile = home.profile;
  sleep.isSleep = true;
  sleep.fullScreenCover = true;
  sleep.sleepCover = true;
  sleep.reading = {true, "A book", "An author", 25};
  Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  env.drawFullCover = [](void*, GfxRenderer& r, int w, int h) {
    // The BMP painter writes dark pixels and leaves the background alone.
    r.drawLine(0, h / 3, w - 1, h / 3, 8, true);
    return true;
  };
  env.drawHeader = [](void*, const GfxRenderer& r, int x, int y, int w, int h, const char*, const char*, bool) {
    r.fillRect(x, y, w, h, true);
  };
  auto snapshot = [&] {
    return std::vector<uint8_t>(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
  };

  renderer.clearScreen();
  Home::renderBrief(renderer, sleep, env);
  const auto cleanCover = snapshot();
  env.legacySleepHeader = true;
  Home::renderBrief(renderer, sleep, env);
  EXPECT_NE(snapshot(), cleanCover);
  env.legacySleepHeader = false;
  Home::renderHome(renderer, home, env);
  ASSERT_NE(snapshot(), cleanCover);
  Home::renderBrief(renderer, sleep, env);
  EXPECT_EQ(snapshot(), cleanCover);
  EXPECT_TRUE(panel.guardsIntact());
}

TEST(SleepCover, PanelFittedArtworkIsDrawnWholeAndOtherArtworkFillsThePanel) {
  using namespace PocketDaily;
  HalDisplay panel(800, 480);
  GfxRenderer renderer(panel);
  renderer.begin();
  renderer.setOrientation(GfxRenderer::Portrait);
  auto draw = [&](int width, int height, auto painter) {
    // Solid black, top-down, 1-bit, as the reader's cover converter writes it.
    const uint32_t stride = (width + 31) / 32 * 4, bytes = 62 + stride * height;
    std::vector<uint8_t> file(bytes);
    auto number = [&](size_t at, uint32_t value) {
      for (int i = 0; i < 4; ++i) file[at + i] = value >> (8 * i);
    };
    file[0] = 'B';
    file[1] = 'M';
    number(2, bytes);
    number(10, 62);
    number(14, 40);
    number(18, width);
    number(22, 0u - uint32_t(height));
    number(26, 0x10001);
    number(34, stride * height);
    number(46, 2);
    number(58, 0xffffff);
    HalFile source(std::span<const uint8_t>{file});
    Bitmap bitmap(source);
    EXPECT_EQ(bitmap.parseHeaders(), BmpReaderError::Ok);
    renderer.clearScreen();
    EXPECT_TRUE(painter(renderer, bitmap, 480, 800));
    int ink = 0;
    for (size_t i = 0; i < panel.getBufferSize(); ++i) ink += 8 - std::popcount(panel.getFrameBuffer()[i]);
    return ink;
  };
  EXPECT_EQ(draw(480, 720, Home::drawPanelCover), 480 * 720);  // margins above and below
  EXPECT_EQ(draw(479, 700, Home::drawPanelCover), 479 * 700);  // rounded one pixel short
  EXPECT_EQ(draw(480, 720, Home::drawFullCover), 480 * 800);   // readers before revision 3 crop
  EXPECT_EQ(draw(240, 360, Home::drawPanelCover), 480 * 800);  // a small thumbnail still fills
  EXPECT_TRUE(panel.guardsIntact());
}

TEST(HomeDashboard, UsesCompactBrandedHeaderWithoutASecondBatteryBadge) {
  using namespace PocketDaily;
  HalDisplay panel(792, 528);
  GfxRenderer renderer(panel);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  renderer.setOrientation(GfxRenderer::Portrait);
  Glance glance{};
  const Home::Row row{.shelfIndex = 0};
  Home::HomeView view{};
  view.rows = &row;
  view.count = 1;
  view.glance = &glance;
  view.profile = DailyProfile::defaults();
  view.clock.date = 20261120;
  view.clock.minute = 581;
  Home::Env env{};
  env.metrics = {5, 84, 10, 20, 30};
  int headerCalls = 0;
  env.context = &headerCalls;
  env.drawHeader = [](void* calls, const GfxRenderer&, int x, int y, int w, int h, const char* title, const char*,
                      bool branded) {
    ++*static_cast<int*>(calls);
    EXPECT_EQ(x, 0);
    EXPECT_EQ(y, 5);
    EXPECT_EQ(w, 528);
    EXPECT_GE(h, 38);
    EXPECT_LT(h, 84);
    EXPECT_TRUE(branded);
    EXPECT_STREQ(title, "Pocket Daily");
  };

  env.batteryPercent = 62;
  Home::renderHome(renderer, view, env);
  const std::vector<uint8_t> first(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
  env.batteryPercent = 17;
  Home::renderHome(renderer, view, env);
  EXPECT_EQ(headerCalls, 2);
  EXPECT_TRUE(std::equal(first.begin(), first.end(), panel.getFrameBuffer()));
  EXPECT_TRUE(panel.guardsIntact());
}

// The side-key marks must match the keys the reader has: X3 and X4 Classic on
// opposite edges, X4 stacked on the right, touch readers none.
TEST(HomeDashboard, SideKeyMarksMatchTheReadersKeys) {
  using namespace PocketDaily;
  struct Case {
    int width, height;
    bool isX3, classicKeys, touch, left, right;
  };
  for (const auto c :
       {Case{792, 528, true, false, false, true, false}, Case{800, 480, false, false, false, false, true},
        Case{800, 480, false, true, false, true, false}, Case{800, 480, false, true, true, false, false},
        Case{768, 552, false, false, true, false, false}}) {
    HalDisplay panel(c.width, c.height);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    renderer.setOrientation(GfxRenderer::Portrait);
    Glance glance{};
    const Home::Row rows[2]{{.shelfIndex = 0}, {.shelfIndex = 1}};
    Home::HomeView view{};
    view.isX3 = c.isX3;
    view.classicKeys = c.classicKeys;
    view.touchControls = view.adaptiveTouchControls = c.touch;
    view.glance = &glance;
    view.rows = rows;
    view.profile = DailyProfile::defaults();
    view.clock.date = 20261115;
    view.clock.minute = 581;
    const Home::Env env{};
    // One row has no side paging, so the second row's frame differs at the edges only by the marks.
    auto edges = [&](const int count) {
      view.count = count;
      Home::renderHome(renderer, view, env);
      std::vector<std::vector<uint8_t>> out;
      const int w = renderer.getScreenWidth();
      for (const auto [x, y] :
           {std::pair{0, c.classicKeys ? 204 : 184}, std::pair{w - 24, 184}, std::pair{w - 24, 375}}) {
        std::vector<uint8_t> area(renderer.getRegionByteSize(x, y, 24, 24));
        EXPECT_TRUE(renderer.copyRegionToBuffer(x, y, 24, 24, area.data(), area.size()));
        out.push_back(std::move(area));
      }
      return out;
    };
    const auto without = edges(1);
    const auto with = edges(2);
    SCOPED_TRACE(testing::Message() << c.width << " classic=" << c.classicKeys << " touch=" << c.touch);
    auto marked = [](const std::vector<uint8_t>& area) {
      return std::any_of(area.begin(), area.end(), [](const uint8_t v) { return v != 0xFF; });
    };
    if (c.touch) {
      EXPECT_EQ(with[2], without[2]);
      EXPECT_EQ(with[0], without[0]);
    } else {
      EXPECT_EQ(marked(with[0]), c.left);
      EXPECT_EQ(marked(with[2]), c.right);
      if (c.left) {
        // Both edge marks sit beside their keys, 20 px lower on the Classic.
        const int center = c.classicKeys ? 214 : 194;
        for (const int x : {0, renderer.getScreenWidth() - 16}) {
          int first = -1, last = -1;
          for (int y = 180; y < 235; ++y) {
            bool ink = false;
            for (int dx = 0; dx < 16; ++dx) ink |= portraitInk(renderer, x + dx, y);
            if (!ink) continue;
            if (first < 0) first = y;
            last = y;
          }
          EXPECT_NEAR((first + last) / 2, center, 2) << x;
        }
      }
    }
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST(HomeDashboard, BlinkOnlyChangesTheTwoSeparatorDots) {
  using namespace PocketDaily;
  for (const bool x3 : {false, true}) {
    HalDisplay panel(x3 ? 792 : 800, x3 ? 528 : 480);
    GfxRenderer renderer(panel);
    renderer.begin();
    PocketUIHost::registerUiFonts(renderer);
    Glance glance{};
    const Home::Row row{.shelfIndex = 0};
    Home::HomeView view{};
    view.isX3 = x3;
    view.glance = &glance;
    view.rows = &row;
    view.count = 1;
    view.profile = DailyProfile::defaults();
    view.clock.date = 20261115;
    view.clock.minute = 581;
    const Home::Env env{};
    Home::renderHome(renderer, view, env);
    const std::vector<uint8_t> visible(panel.getFrameBuffer(), panel.getFrameBuffer() + panel.getBufferSize());
    view.clock.hideColon = true;
    Home::renderHome(renderer, view, env);
    size_t changed = 0;
    for (size_t i = 0; i < visible.size(); ++i)
      changed += __builtin_popcount(static_cast<unsigned>(visible[i] ^ panel.getFrameBuffer()[i]));
    // Two solid squares change; the book, calendar and tile outlines stay put.
    const int unit = (renderer.getScreenWidth() - 2 * env.metrics.contentSidePadding) / 37;
    EXPECT_GE(unit, 9);
    EXPECT_EQ(changed, 2u * unit * unit);
    EXPECT_TRUE(panel.guardsIntact());
  }
}

TEST(HomeCalendar, LeapYearsWeekStartAndMonthRollover) {
  using namespace PocketDaily::Home;
  EXPECT_EQ(calendarDays(2028, 2), 29);
  EXPECT_EQ(calendarDays(2100, 2), 28);
  EXPECT_EQ(calendarDays(2000, 2), 29);
  EXPECT_EQ(calendarDays(2026, 0), 0);
  EXPECT_EQ(calendarWeekday(2026, 11), 6);
  EXPECT_EQ(calendarWeekday(2026, 6), 0);
  EXPECT_EQ(calendarMonth(20261231, 1), 20270101u);
  EXPECT_EQ(calendarMonth(20260131, -1), 20251201u);
  EXPECT_EQ(calendarMonth(20260230, 0), 0u);
  EXPECT_EQ(calendarMonth(0, 1), 0u);
}

TEST(HomeNavigation, LastBookWrapsWithoutEnteringCalendarOrStudy) {
  using namespace PocketDaily::Home;
  const uint8_t groups[] = {0, 0, 0, 0, 3, 1, 1, 2};
  EXPECT_EQ(stepHomeSection(groups, 8, 3, 1), 0);
  EXPECT_EQ(stepHomeSection(groups, 8, 0, -1), 3);
  EXPECT_EQ(stepHomeSection(groups, 8, 4, 1), 4);
  EXPECT_EQ(stepHomeSection(groups, 8, 6, 1), 5);
  EXPECT_EQ(stepHomeSection(groups, 8, 7, 1), 7);
  uint8_t starts[4]{};
  ASSERT_EQ(homeSectionStarts(groups, 8, starts, 4), 4);
  EXPECT_EQ(starts[0], 0);
  EXPECT_EQ(starts[1], 4);
  EXPECT_EQ(starts[2], 5);
  EXPECT_EQ(starts[3], 7);
}
TEST(HomeNavigation, SingleBookAndNoncontiguousRowsRemainWithinTheirSection) {
  using namespace PocketDaily::Home;
  const uint8_t groups[] = {0, 3, 1, 0};
  EXPECT_EQ(stepHomeSection(groups, 4, 0, 1), 3);
  EXPECT_EQ(stepHomeSection(groups, 4, 3, 1), 0);
  EXPECT_EQ(stepHomeSection(groups, 4, 1, -1), 1);
  EXPECT_EQ(stepHomeSection(groups, 1, 0, 1), 0);
  EXPECT_EQ(stepHomeSection(nullptr, 0, 0, 1), 0);
}

TEST(HomeDashboard, A4RoundedPanelWithTouchBarAndDailyMessageKeepsBookStripReadable) {
  using namespace PocketDaily;
  // Test all three panel geometries (X4 480x800, X3 528x792, EEGO A4 552x768)
  // across both 5-week (2026-12) and 6-week (2026-11) months with daily message on.
  struct PanelCase {
    int width;
    int height;
    bool touch;
  };
  const PanelCase panels[] = {{800, 480, true}, {792, 528, false}, {768, 552, true}};
  const uint32_t dates[] = {20261214u, 20261115u};
  for (const auto& cfg : panels) {
    HalDisplay panel(cfg.width, cfg.height);
    GfxRenderer renderer(panel);
    renderer.begin();
    renderer.setOrientation(GfxRenderer::Portrait);
    PocketUIHost::registerUiFonts(renderer);
    for (const uint32_t date : dates) {
      Glance glance{};
      Home::Row row{};
      row.shelfIndex = 0;
      Home::BookSummary book{};
      book.valid = true;
      snprintf(book.title, sizeof(book.title), "I Am a Cat");
      snprintf(book.author, sizeof(book.author), "Natsume Soseki");
      book.percent = 1;
      Home::TouchTargets targets{};
      Home::HomeView view{};
      view.glance = &glance;
      view.rows = &row;
      view.count = 1;
      view.recentBooks = &book;
      view.recentCount = 1;
      view.profile = DailyProfile::defaults();
      view.profile.dailyMessage = 13;  // Dog fortune
      view.clock.date = date;
      view.clock.minute = 68;
      view.touchControls = cfg.touch;
      view.navigationBar = cfg.touch;
      view.touchTargets = &targets;
      const Home::Env env{};
      Home::renderHome(renderer, view, env);
      EXPECT_GE(targets.bookBottom - targets.bookTop, 100) << cfg.width << "x" << cfg.height << " date=" << date;
      EXPECT_TRUE(panel.guardsIntact());
    }
  }
}

TEST(HomeDashboard, CustomWidgetStackRendersSafelyAcrossPanelsAndHostAbi) {
  using namespace PocketDaily;
  const uint8_t widgets[] = {
      static_cast<uint8_t>(DailyProfile::HomeWidget::Clock),
      static_cast<uint8_t>(DailyProfile::HomeWidget::Book),
      static_cast<uint8_t>(DailyProfile::HomeWidget::Weather),
      static_cast<uint8_t>(DailyProfile::HomeWidget::DailyMessage),
  };
  const auto font = tinyFont();
  for (const auto& [w, h] : std::vector<std::pair<int, int>>{{800, 480}, {792, 528}, {768, 552}}) {
    pdui_context* raw = nullptr;
    ASSERT_EQ(pdui_create(static_cast<uint32_t>(w), static_cast<uint32_t>(h), 0, font.data(), font.size(), &raw),
              PDUI_OK);
    std::unique_ptr<pdui_context, decltype(&pdui_destroy)> ctx(raw, &pdui_destroy);
    ASSERT_EQ(pdui_set_interface_revision(ctx.get(), 10), PDUI_OK);
    pdui_profile profile{};
    profile.home_items[0] = static_cast<uint8_t>(DailyProfile::HomeItem::ReadingDashboard);
    profile.home_count = 1;
    profile.daily_word = 13u << 1;
    profile.weather = 2;
    profile.sleep_sections[0] = 1;
    profile.sleep_count = 1;

    auto capture = [&]() {
      pdui_frame_info info{};
      EXPECT_EQ(pdui_get_frame_info(ctx.get(), &info), PDUI_OK);
      std::vector<uint8_t> bytes(info.byte_count);
      EXPECT_EQ(pdui_copy_frame(ctx.get(), bytes.data(), bytes.size()), PDUI_OK);
      return bytes;
    };

    ASSERT_EQ(pdui_render_home(ctx.get(), &profile, PDUI_SAMPLE_ALL, 0), PDUI_OK);
    const auto standardFrame = capture();

    // Invalid widget IDs / duplicates / overflow are rejected cleanly.
    const uint8_t dup[] = {1, 1};
    EXPECT_EQ(pdui_set_home_widgets(ctx.get(), dup, 2), PDUI_INVALID_ARGUMENT);
    EXPECT_EQ(pdui_set_home_widgets(ctx.get(), widgets, 5), PDUI_INVALID_ARGUMENT);

    ASSERT_EQ(pdui_set_home_widgets(ctx.get(), widgets, 4), PDUI_OK);
    ASSERT_EQ(pdui_render_home(ctx.get(), &profile, PDUI_SAMPLE_ALL, 0), PDUI_OK);
    const auto customFrame = capture();
    EXPECT_NE(customFrame, standardFrame);

    for (uint8_t id = 7; id <= DailyProfile::HOME_WIDGET_MAX_ID; ++id) {
      const uint8_t stack[] = {1, 2, 4, id};
      ASSERT_EQ(pdui_set_home_widgets(ctx.get(), stack, 4), PDUI_OK);
      ASSERT_EQ(pdui_render_home(ctx.get(), &profile, PDUI_SAMPLE_ALL, 0), PDUI_OK);
      EXPECT_NE(capture(), standardFrame);
      ASSERT_EQ(pdui_set_home_widgets(ctx.get(), &id, 1), PDUI_OK);
      ASSERT_EQ(pdui_render_home(ctx.get(), &profile, 0, 0), PDUI_OK);
      EXPECT_NE(capture(), standardFrame);
    }
    const uint8_t invalid[] = {13};
    EXPECT_EQ(pdui_set_home_widgets(ctx.get(), invalid, 1), PDUI_INVALID_ARGUMENT);

    // Clearing custom widgets restores the exact standard layout.
    ASSERT_EQ(pdui_set_home_widgets(ctx.get(), nullptr, 0), PDUI_OK);
    ASSERT_EQ(pdui_render_home(ctx.get(), &profile, PDUI_SAMPLE_ALL, 0), PDUI_OK);
    EXPECT_EQ(capture(), standardFrame);
  }
}
