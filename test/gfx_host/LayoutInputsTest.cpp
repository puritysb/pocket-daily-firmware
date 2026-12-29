#include <EpdFontData.h>
#include <FreeInkUIGfxRenderer.h>
#include <FreeInkUIIcon.h>
#include <GfxRenderer.h>
#include <PocketUIHost.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <vector>

#include "components/icons/headerIcons.h"
#include "fontIds.h"
#include "host/HostHome.h"
#include "pocket_daily/ContentChecksum.h"
#include "pocket_daily/home/FittedCover.h"
#include "pocket_daily/home/GlanceFormat.h"
#include "pocket_daily/home/SyncCoverCache.h"
#include "pocket_daily/preview/LayoutInputs.h"

namespace {
using namespace PocketDaily;
Preview::LayoutInputs sample() {
  Preview::LayoutInputs in;
  strcpy(in.deviceId, "A1B2C3D4");
  in.profileGeneration = 7;
  in.physicalWidth = 800;
  in.physicalHeight = 480;
  in.fontPointSize = 12;
  strcpy(in.fontFamily, "PocketSansWorld");
  in.metrics = {5, 45, 10, 20, 30};
  auto& h = in.header;
  h.fonts[0] = SMALL_FONT_ID;
  h.fonts[1] = UI_12_FONT_ID;
  h.fonts[2] = UI_12_FONT_ID;
  h.fonts[3] = SMALL_FONT_ID;
  const auto tokens = freeink::ui::defaultThemeTokens();
  h.titleText = tokens.titleText;
  h.titleText.align = freeink::ui::TextAlign::Center;
  h.subtitleText = tokens.smallText;
  h.normalStyle = tokens.popup.normal;
  h.batteryPercent = 67;
  strcpy(h.batteryLabel, "67%");
  strcpy(h.clock, "10:28");
  in.book.valid = true;
  in.book.percent = 38;
  strcpy(in.book.title, "Ein langes Buch ueber das genaue Lesen und langsame Denken");
  strcpy(in.book.author, "Example Author");
  in.glance.clear();
  strcpy(in.word.cardId, "local:example:7");
  strcpy(in.word.module, "local");
  strcpy(in.word.title, "Actual daily word");
  strcpy(in.word.question, "observe");
  strcpy(in.word.context, "notice something carefully");
  EXPECT_TRUE(Preview::setLayoutStrings(in, Home::Strings{}, "Sleep preview"));
  return in;
}
std::vector<uint8_t> encode(const Preview::LayoutInputs& in) {
  std::vector<uint8_t> bytes(Preview::MAX_BYTES);
  const auto count = Preview::encodeLayoutInputs(in, bytes.data(), bytes.size());
  EXPECT_GT(count, 0u);
  bytes.resize(count);
  return bytes;
}
TEST(LayoutInputs, MidnightKeepsForecastWithoutInventingCurrentTemperature) {
  auto in = sample();
  in.schema = 5;
  auto& g = in.glance;
  g.savedEpoch = 1792288800;
  g.utcOffsetMinutes = 540;
  strcpy(g.syncedHm, "12:20");
  auto& w = g.glance.weather;
  g.glance.valid = w.valid = true;
  w.tempC = 16;
  w.todayMinC = 9;
  w.todayMaxC = 19;
  strcpy(w.summary, "Overcast");
  strcpy(w.rainStartHm, "12:00");
  strcpy(w.rainEndHm, "13:00");
  w.dayCount = 1;
  strcpy(w.days[0].date, "2026-10-19");
  strcpy(w.days[0].summary, "Sun");
  w.days[0].minC = 6;
  w.days[0].maxC = 17;
  ASSERT_TRUE(AppGlance::valid(g));
  GlanceFormat::rollToLocalDay(g.glance, "2026-10-18", "2026-10-19");
  EXPECT_FALSE(AppGlance::valid(g));
  ASSERT_TRUE(Preview::validLayoutInputs(in));
  auto bytes = encode(in);
  Preview::LayoutInputs decoded{};
  ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), decoded));
  EXPECT_EQ(decoded.glance.glance.weather.tempC, GLANCE_TEMP_NONE);
  EXPECT_STREQ(decoded.glance.glance.weather.summary, "Sun");
  w.tempC = -127;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  w.tempC = GLANCE_TEMP_NONE;
  w.dayCount = 0;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
}
void checksum(std::vector<uint8_t>& bytes) {
  const auto crc = ~Content::contentCrcUpdate(UINT32_MAX, bytes.data(), bytes.size() - 4);
  for (int i = 0; i < 4; ++i) bytes[bytes.size() - 4 + i] = crc >> (8 * i);
}
std::vector<uint8_t> tinyFont() {
  constexpr unsigned count = 95, glyphStart = 76, bitmapStart = glyphStart + count * 16;
  std::vector<uint8_t> bytes(bitmapStart + count, 0);
  const auto put = [&](size_t offset, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[offset + i] = value >> (i * 8);
  };
  memcpy(bytes.data(), "CPFONT", 6);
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
    memcpy(bytes.data() + glyphStart + i * 16, &glyph, sizeof(glyph));
    bytes[bitmapStart + i] = 0xC0;
  }
  return bytes;
}
pdui_profile profile() { return {{1, 2, 0, 0}, 2, 1, 0, 1, 0, {1, 2, 3, 4}, 4}; }
struct Context {
  pdui_context* value = nullptr;
  Context() {
    const auto bytes = tinyFont();
    EXPECT_EQ(pdui_create(800, 480, 0, bytes.data(), bytes.size(), &value), PDUI_OK);
  }
  ~Context() { pdui_destroy(value); }
  std::vector<uint8_t> pixels() {
    std::vector<uint8_t> p(48000);
    EXPECT_EQ(pdui_copy_frame(value, p.data(), p.size()), PDUI_OK);
    return p;
  }
};
std::vector<uint8_t> render(Context& c, const Preview::LayoutInputs& in, bool brief = false,
                            const pdui_profile* proposed = nullptr) {
  const auto bytes = encode(in);
  const auto p = profile();
  const int result = brief ? pdui_render_reader_brief(c.value, proposed ? proposed : &p, bytes.data(), bytes.size(),
                                                      in.contentRevision, 2)
                           : pdui_render_reader_home(c.value, proposed ? proposed : &p, bytes.data(), bytes.size(),
                                                     in.contentRevision);
  EXPECT_EQ(result, PDUI_OK);
  return c.pixels();
}
}  // namespace

TEST(LayoutInputs, GoldenMetadataAndCanonicalRoundTrip) {
  auto in = sample();
  auto bytes = encode(in);
  Preview::LayoutInputs decoded;
  ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), decoded));
  EXPECT_EQ(bytes, encode(decoded));
  pdui_layout_inputs_info info{};
  ASSERT_EQ(pdui_get_layout_inputs_info(bytes.data(), bytes.size(), &info), PDUI_OK);
  EXPECT_STREQ(info.device_id, "A1B2C3D4");
  EXPECT_STREQ(info.content_revision, "");
  EXPECT_EQ(info.card_count, 0u);
  EXPECT_EQ(info.profile_generation, 7u);
  EXPECT_EQ(info.physical_width, 800u);
  EXPECT_EQ(info.physical_height, 480u);
  EXPECT_EQ(info.font_point_size, 12u);
  EXPECT_STREQ(info.font_family, "PocketSansWorld");
  if (const char* path = std::getenv("PDUI_LAYOUT_FIXTURE")) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ASSERT_TRUE(out.good());
  }
}
TEST(LayoutInputs, EveryTruncationAndEverySingleByteFaultRejects) {
  const auto good = encode(sample());
  Preview::LayoutInputs out;
  for (size_t n = 0; n < good.size(); ++n) EXPECT_FALSE(Preview::decodeLayoutInputs(good.data(), n, out)) << n;
  for (size_t n = 0; n < good.size(); ++n) {
    auto bad = good;
    bad[n] ^= 1;
    EXPECT_FALSE(Preview::decodeLayoutInputs(bad.data(), bad.size(), out)) << n;
  }
}
TEST(LayoutInputs, ChecksummedInvalidVersionUtf8TrailingAndFieldRangesReject) {
  const auto good = encode(sample());
  Preview::LayoutInputs out;
  ASSERT_GT(good.size(), 10U + 4U);
  for (const size_t at : {size_t(4), size_t(6), size_t(10)}) {
    auto bad = good;
    bad[at] = 0xFF;
    checksum(bad);
    EXPECT_FALSE(Preview::decodeLayoutInputs(bad.data(), bad.size(), out));
  }
  auto bad = good;
  // Extend the payload by one byte and let checksum rewrite the four-byte trailer.
  bad.push_back(0);
  bad[good.size() - 4] = 0;
  checksum(bad);
  EXPECT_FALSE(Preview::decodeLayoutInputs(bad.data(), bad.size(), out));
  auto in = sample();
  in.header.batteryPercent = 101;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in = sample();
  in.header.titleText.font = 5;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in = sample();
  in.header.normalStyle.background.kind = freeink::ui::PaintKind::Bitmap;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in = sample();
  in.cardCount = 1;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in = sample();
  in.book.percent = 101;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in = sample();
  in.labels[0][0] = '\n';
  EXPECT_FALSE(Preview::validLayoutInputs(in));
}
TEST(LayoutInputs, RejectedDecodeKeepsInfoOutputUntouchedAndInvalidatesFrame) {
  Context c;
  auto in = sample();
  render(c, in);
  auto bytes = encode(in);
  bytes.back() ^= 1;
  pdui_layout_inputs_info info;
  memset(&info, 0x45, sizeof(info));
  const auto old = info;
  EXPECT_EQ(pdui_get_layout_inputs_info(bytes.data(), bytes.size(), &info), PDUI_INVALID_ARGUMENT);
  EXPECT_EQ(memcmp(&info, &old, sizeof(info)), 0);
  const auto p = profile();
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_ARGUMENT);
  pdui_frame_info frame{};
  EXPECT_EQ(pdui_get_frame_info(c.value, &frame), PDUI_NO_FRAME);
}
TEST(LayoutInputs, GeometryRevisionCountWakeAndFontMismatchReject) {
  Context c;
  auto in = sample();
  const auto p = profile();
  auto bytes = encode(in);
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), "bad"), PDUI_INVALID_ARGUMENT);
  EXPECT_EQ(pdui_render_reader_brief(c.value, &p, bytes.data(), bytes.size(), "", 3), PDUI_INVALID_ARGUMENT);
  in.physicalWidth = 792;
  bytes = encode(in);
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_ARGUMENT);
  in = sample();
  strcpy(in.contentRevision, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  in.contentGeneration = 9;
  in.cardCount = 1;
  bytes = encode(in);
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), in.contentRevision),
            PDUI_INVALID_ARGUMENT);
  in = sample();
  in.fontPointSize = 14;
  bytes = encode(in);
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_FONT);
}
TEST(LayoutInputs, ActualBookEmptyStateAndDailyWordAffectPixelsIndependently) {
  Context c;
  auto in = sample();
  const auto home = render(c, in);
  const auto brief = render(c, in, true);
  in.book.valid = false;
  EXPECT_NE(home, render(c, in));
  EXPECT_NE(brief, render(c, in, true));
  in = sample();
  in.book.percent = 81;
  EXPECT_NE(home, render(c, in));
  auto p = profile();
  p.home_items[0] = 5;
  p.home_count = 1;
  const auto word = render(c, in, false, &p);
  strcpy(in.word.question, "a different actual reader word");
  EXPECT_NE(word, render(c, in, false, &p));
  EXPECT_EQ(render(c, in, false, &p), render(c, in, false, &p));
}
TEST(LayoutInputs, ActualGlanceStalenessEventsAndResolvedLabelsHaveNegativeControls) {
  Context c;
  auto in = sample();
  auto p = profile();
  p.sleep_sections[0] = 3;
  p.sleep_sections[1] = 4;
  p.sleep_count = 2;
  const auto empty = render(c, in, true, &p);
  auto& g = in.glance;
  g.savedEpoch = 1792288800;
  g.utcOffsetMinutes = 540;
  strcpy(g.syncedHm, "12:20");
  g.glance.valid = true;
  g.glance.eventCount = 1;
  strcpy(g.glance.events[0].startHm, "18:00");
  strcpy(g.glance.events[0].title, "An actual appointment");
  auto& w = g.glance.weather;
  w.valid = true;
  strcpy(w.place, "Example Town");
  w.code = 2;
  w.tempC = 16;
  w.todayMinC = 9;
  w.todayMaxC = 19;
  w.rainProbability = 30;
  strcpy(w.summary, "Cloudy");
  w.dayCount = 2;
  strcpy(w.days[0].date, "2026-10-18");
  strcpy(w.days[1].date, "2026-10-19");
  for (int i = 0; i < 2; ++i) {
    w.days[i].code = i;
    w.days[i].minC = 8 + i;
    w.days[i].maxC = 18 + i;
    w.days[i].rainProbability = 20 + i * 30;
  }
  w.tomorrow = w.days[1];
  ASSERT_TRUE(Preview::validLayoutInputs(in));
  const auto weather = render(c, in, true, &p);
  EXPECT_NE(empty, weather);
  in.glanceStale = true;
  EXPECT_NE(weather, render(c, in, true, &p));
  in.glanceStale = false;
  memset(g.glance.events[0].title, 0, sizeof(g.glance.events[0].title));
  strcpy(g.glance.events[0].title, "Changed appointment");
  EXPECT_NE(weather, render(c, in, true, &p));
  strcpy(in.labels[19], "A different preview label");
  EXPECT_NE(weather, render(c, in, true, &p));
}
TEST(LayoutInputs, HeaderBatteryClockAndStyleAreActualInputs) {
  Context c;
  auto in = sample();
  const auto baseline = render(c, in);
  in.header.batteryPercent = 14;
  strcpy(in.header.batteryLabel, "14%");
  EXPECT_NE(baseline, render(c, in));
  in = sample();
  strcpy(in.header.clock, "11:59");
  EXPECT_NE(baseline, render(c, in));
  in = sample();
  in.header.batteryLeft = true;
  EXPECT_NE(baseline, render(c, in));
  in = sample();
  in.header.titleText.align = freeink::ui::TextAlign::Left;
  EXPECT_NE(baseline, render(c, in));
  in = sample();
  in.header.underline = 0;
  EXPECT_NE(baseline, render(c, in));
}

// Independent transcription of the pre-extraction BaseTheme header: actual
// theme tokens/status values, original UI bindings and FreeInkUI component.
// Protects against manufacturing host parity by changing the reader's pixels.
TEST(LayoutInputs, SharedHeaderMatchesOriginalThemePathAcrossVariants) {
  namespace fui = freeink::ui;
  for (int variant = 0; variant < 8; ++variant) {
    HalDisplay a(800, 480), b(800, 480);
    GfxRenderer ra(a), rb(b);
    ra.begin();
    rb.begin();
    PocketUIHost::registerUiFonts(ra);
    PocketUIHost::registerUiFonts(rb);
    auto h = sample().header;
    h.titleText.align = static_cast<fui::TextAlign>(variant % 3);
    h.underline = variant % 4;
    h.batteryLeft = variant & 1;
    h.clockCentered = variant & 2;
    h.charging = variant & 4;
    h.showBack = variant == 7;
    if (variant == 3) h.batteryLabel[0] = 0;
    if (variant == 4) h.clock[0] = 0;
    const int height = variant == 5 ? 20 : 45;
    const char* title = variant == 6 ? "한국어 제목" : "Pocket Daily";
    fui::GfxRendererFrame<1> ui(ra, UI_10_FONT_ID, UI_12_FONT_ID, UI_12_FONT_ID);
    auto tokens = fui::themeTokensForLineHeight(ui.target.lineHeight(fui::GfxRendererTarget::FONT_BODY));
    tokens.headerTitleAlign = h.titleText.align;
    tokens.headerSidePadding = h.sidePadding;
    tokens.headerUnderline = h.underline;
    ui.target.setFont(fui::GfxRendererTarget::FONT_SMALL, SMALL_FONT_ID);
    ui.target.setFont(fui::GfxRendererTarget::FONT_LABEL, SMALL_FONT_ID);
    fui::HeaderProps props;
    props.title = title;
    props.rightLabel = "Meta";
    auto& status = props.status;
    status.battery.text.font = fui::GfxRendererTarget::FONT_LABEL;
    status.showBattery = true;
    status.battery.percent = h.batteryPercent;
    status.battery.charging = h.charging;
    status.battery.label = h.batteryLabel[0] ? h.batteryLabel : nullptr;
    status.battery.glyphWidth = h.batteryWidth;
    status.battery.glyphHeight = h.batteryHeight;
    status.battery.gap = 4;
    status.batteryLeft = h.batteryLeft;
    status.edgeInset = h.edgeInset;
    status.stripHeight = h.stripHeight;
    status.clockCentered = h.clockCentered;
    status.clockText = h.clock[0] ? h.clock : nullptr;
    props.leadingSize = 48;
    props.trailingSize = 48;
    props.actionOffsetY = h.actionOffsetY;
    props.titleOffsetY = height < h.height ? 0 : h.stripHeight / 2;
    if (h.showBack) {
      props.leadingIcon = fui::bitmapFromIcon(icon_header_back_32);
      props.leadingAction = 1;
    }
    props.borderEdges = fui::EdgeBottom;
    props.titleText = tokens.titleText;
    props.titleText.align = tokens.headerTitleAlign;
    props.subtitleText = tokens.smallText;
    props.styles = tokens.popup;
    props.sidePadding = tokens.headerSidePadding;
    if (props.styles.normal.border.kind == fui::PaintKind::None && tokens.headerUnderline > 0) {
      props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
      props.styles.normal.borderWidth = tokens.headerUnderline;
    }
    fui::header(ui.frame, {0, 5, 480, static_cast<int16_t>(height)}, props);
    HeaderPainter::paintHeader(rb, h, 0, 5, 480, height, title, "Meta");
    EXPECT_EQ(memcmp(a.getFrameBuffer(), b.getFrameBuffer(), 48000), 0) << variant;
  }
}
TEST(LayoutInputs, BrandedHeaderTimeSharesTheBatteryLineWithAClearGap) {
  for (const int batteryHeight : {12, 15}) {
    HalDisplay panel(800, 480);
    GfxRenderer renderer(panel);
    renderer.begin();
    renderer.setOrientation(GfxRenderer::LandscapeCounterClockwise);  // Logical pixels match the panel.
    PocketUIHost::registerUiFonts(renderer);
    auto h = sample().header;
    h.batteryHeight = batteryHeight;
    // The same digits in both labels make their ink directly comparable.
    strcpy(h.batteryLabel, "000");
    HeaderPainter::paintHeader(renderer, h, 0, 5, 800, 38, "Pocket Daily", "000", true);
    const auto* pixels = panel.getFrameBuffer();
    struct Run {
      int left, right, top, bottom;
    };
    std::vector<Run> runs;
    for (int x = 400; x < 800; ++x) {
      int top = -1, bottom = -1;
      for (int y = 5; y < 38; ++y) {
        if (pixels[y * 100 + x / 8] & (0x80 >> (x % 8))) continue;
        if (top < 0) top = y;
        bottom = y;
      }
      if (top < 0) continue;
      if (runs.empty() || runs.back().right + 1 != x) runs.push_back({x, x, top, bottom});
      auto& run = runs.back();
      run.right = x;
      run.top = std::min(run.top, top);
      run.bottom = std::max(run.bottom, bottom);
    }
    // Three time digits, three battery digits, then the battery glyph.
    ASSERT_EQ(runs.size(), 7u);
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ(runs[i].top, runs[i + 3].top);
      EXPECT_EQ(runs[i].bottom, runs[i + 3].bottom);
    }
    const int gap = runs[3].left - runs[2].right - 1;
    EXPECT_GE(gap, 12);
    EXPECT_GT(gap, 2 * (runs[6].left - runs[5].right - 1));
  }
}
TEST(LayoutInputs, ExactAndSampleModesCanAlternateWithoutDestructorAllocations) {
  Context c;
  const auto font = tinyFont();
  ASSERT_EQ(pdui_set_fallback_font(c.value, font.data(), font.size()), PDUI_OK);
  const auto p = profile();
  ASSERT_EQ(pdui_render_home(c.value, &p, PDUI_SAMPLE_ALL, 0), PDUI_OK);
  const auto old = c.pixels();
  const auto exact = render(c, sample());
  EXPECT_NE(old, exact);
  ASSERT_EQ(pdui_render_home(c.value, &p, PDUI_SAMPLE_ALL, 0), PDUI_OK);
  EXPECT_EQ(old, c.pixels());
  EXPECT_EQ(exact, render(c, sample()));
}

TEST(LayoutInputs, DeviceSchemaAndAsleepWakeAreDistinctFromSync) {
  Context c;
  auto in = sample();
  in.schema = 2;
  strcpy(in.labels[20], "Sleeping");
  strcpy(in.labels[21], "WAKE");
  auto bytes = encode(in);
  pdui_layout_asset_info info{};
  ASSERT_EQ(pdui_get_layout_asset_info(bytes.data(), bytes.size(), &info), PDUI_OK);
  EXPECT_EQ(info.schema, 2u);
  EXPECT_EQ(info.size, 0u);
  const auto p = profile();
  const auto sync = render(c, in, true);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 1, 2, nullptr, 0), PDUI_OK);
  const auto sleep = c.pixels();
  EXPECT_NE(sync, sleep);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 1, 3, nullptr, 0), PDUI_OK);
  EXPECT_NE(sleep, c.pixels());
  in.coverSize = 64;
  in.coverKey = 45;
  in.coverCrc = 123;
  bytes = encode(in);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 0, 2, nullptr, 0),
            PDUI_INVALID_IMAGE);
  pdui_frame_info frame{};
  EXPECT_EQ(pdui_get_frame_info(c.value, &frame), PDUI_NO_FRAME);
  in.coverSize = 131073;
  EXPECT_EQ(Preview::encodeLayoutInputs(in, nullptr, Preview::MAX_BYTES), 0u);
}

TEST(LayoutInputs, SyncBriefUsesTheAdvertisedReadingProgressLayoutAndKeepsItsOwnStatus) {
  Context c;
  auto in = sample();
  in.schema = 2;
  strcpy(in.labels[20], "Sleeping");
  strcpy(in.labels[21], "WAKE");
  const auto bytes = encode(in);
  ASSERT_EQ(pdui_set_interface_revision(c.value, 7), PDUI_OK);
  auto p = profile();
  p.sleep_count = 1;
  const auto sync = [&](uint32_t options) {
    return pdui_render_reader_brief(c.value, &p, bytes.data(), bytes.size(), "", options);
  };
  ASSERT_EQ(sync(0), PDUI_OK);
  const auto compact = c.pixels();
  ASSERT_EQ(sync(PDUI_SLEEP_BOOK_COVER), PDUI_OK);
  const auto progress = c.pixels();
  EXPECT_NE(compact, progress);
  ASSERT_EQ(sync(PDUI_SLEEP_FULL_SCREEN_COVER), PDUI_OK);
  EXPECT_EQ(c.pixels(), progress);
  ASSERT_EQ(sync(PDUI_SLEEP_FULL_SCREEN_COVER | PDUI_SLEEP_BOOK_COVER), PDUI_OK);
  EXPECT_EQ(c.pixels(), progress);  // No matching full-size Sync mask.
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 1, PDUI_SLEEP_FULL_SCREEN_COVER,
                                      nullptr, 0),
            PDUI_OK);
  EXPECT_NE(c.pixels(), progress);
  p.sleep_count = 2;
  ASSERT_EQ(sync(0), PDUI_OK);
  const auto multiple = c.pixels();
  ASSERT_EQ(sync(PDUI_SLEEP_FULL_SCREEN_COVER), PDUI_OK);
  EXPECT_EQ(c.pixels(), multiple);
  for (uint32_t bit : {PDUI_SLEEP_WAKE_INDICATOR, PDUI_COVER_FILL_AND_BATTERY, PDUI_COVER_WHOLE}) {
    EXPECT_EQ(sync(PDUI_SLEEP_FULL_SCREEN_COVER | bit), PDUI_INVALID_ARGUMENT);
    pdui_frame_info frame{};
    EXPECT_EQ(pdui_get_frame_info(c.value, &frame), PDUI_NO_FRAME);
  }
}

TEST(LayoutInputs, FittedCoverSelectionUsesOnlyTheExistingPanelDirectory) {
  char panel[96] = "/.crosspoint/epub_123/fit2_528x792.bmp";
  EXPECT_FALSE(Home::FittedCover::select(panel, sizeof(panel), 0, 528));
  EXPECT_FALSE(Home::FittedCover::select(panel, sizeof(panel), 352, 2049));
  // A runtime value: GCC reports the unreachable snprintf for a constant this short.
  volatile size_t shortCapacity = 8;
  EXPECT_FALSE(Home::FittedCover::select(panel, shortCapacity, 352, 528));
  EXPECT_STREQ(panel, "/.crosspoint/epub_123/fit2_528x792.bmp");
  ASSERT_TRUE(Home::FittedCover::select(panel, sizeof(panel), 352, 528));
  EXPECT_STREQ(panel, "/.crosspoint/epub_123/fit2_352x528.bmp");
  char thumbnail[96] = "/.crosspoint/epub_123/thumb_576.bmp";
  EXPECT_FALSE(Home::FittedCover::select(thumbnail, sizeof(thumbnail), 352, 528));
  EXPECT_STREQ(thumbnail, "/.crosspoint/epub_123/thumb_576.bmp");
}

std::vector<uint8_t> homeRecord(const Preview::LayoutInputs::Cover& panel, uint32_t width, uint32_t height) {
  Home::FittedCover fit{panel.key, panel.size, panel.crc, width, height, 62 + ((width + 31) / 32) * 4 * height, 0};
  std::vector<uint8_t> record(sizeof(fit) + fit.bytes);
  auto* bmp = record.data() + sizeof(fit);
  const auto put = [&](size_t at, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bmp[at + i] = value >> (i * 8);
  };
  bmp[0] = 'B';
  bmp[1] = 'M';
  put(2, fit.bytes);
  put(10, 62);
  put(14, 40);
  put(18, width);
  put(22, 0u - height);
  bmp[26] = 1;
  bmp[28] = 1;
  put(34, fit.bytes - 62);
  put(46, 2);
  bmp[58] = bmp[59] = bmp[60] = 255;
  fit.crc = ~Content::contentCrcUpdate(UINT32_MAX, bmp, fit.bytes);
  memcpy(record.data(), &fit, sizeof(fit));
  return record;
}

TEST(LayoutInputs, HomeFitRequiresMatchingBookAndBoxAndCannotLeakIntoSyncOrSleep) {
  Context c;
  auto in = sample();
  in.schema = 2;
  const auto p = profile();
  auto source = homeRecord({1, 1, 1}, 32, 32);
  const auto* bmp = source.data() + sizeof(Home::FittedCover);
  in.coverSize = source.size() - sizeof(Home::FittedCover);
  std::fill(source.begin() + sizeof(Home::FittedCover) + 62, source.end(), 255);
  in.coverKey = 42;
  in.coverCrc = ~Content::contentCrcUpdate(UINT32_MAX, bmp, in.coverSize);
  const auto bytes = encode(in);
  auto actual = [&](unsigned surface) {
    EXPECT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", surface, PDUI_SLEEP_BOOK_COVER,
                                        bmp, in.coverSize),
              PDUI_OK);
    return c.pixels();
  };
  const auto sync = render(c, in);
  const auto sleep = actual(1);
  const auto panel = actual(0);
  uint32_t width = 0, height = 0;
  ASSERT_EQ(pdui_get_home_cover_box(c.value, 0, &width, &height), PDUI_OK);
  ASSERT_GT(width, 0u);
  ASSERT_GT(height, 0u);
  const Preview::LayoutInputs::Cover asset{in.coverKey, in.coverSize, in.coverCrc};
  auto record = homeRecord(asset, width, height);
  ASSERT_EQ(pdui_set_home_cover(c.value, 0, record.data(), record.size()), PDUI_OK);
  EXPECT_NE(actual(0), panel);
  EXPECT_EQ(actual(1), sleep);
  EXPECT_EQ(render(c, in), sync);
  uint32_t w = 1, h = 1;
  EXPECT_EQ(pdui_get_home_cover_box(c.value, 0, &w, &h), PDUI_OK);
  EXPECT_EQ(w | h, 0u);
  EXPECT_EQ(pdui_get_home_cover_box(c.value, 5, &w, &h), PDUI_INVALID_ARGUMENT);
  for (const auto offset : {0, 4, 8, 12, 16}) {
    auto stale = record;
    stale[offset] += 1;
    ASSERT_EQ(pdui_set_home_cover(c.value, 0, stale.data(), stale.size()), PDUI_OK);
    EXPECT_EQ(actual(0), panel);
  }
  EXPECT_EQ(pdui_set_home_cover(c.value, 5, record.data(), record.size()), PDUI_INVALID_ARGUMENT);
  EXPECT_EQ(pdui_set_home_cover(c.value, 0, record.data(), record.size() - 1), PDUI_INVALID_IMAGE);
  EXPECT_EQ(pdui_set_home_cover(c.value, 0, record.data(), sizeof(Home::FittedCover)), PDUI_INVALID_IMAGE);
  record.back() ^= 1;
  EXPECT_EQ(pdui_set_home_cover(c.value, 0, record.data(), record.size()), PDUI_INVALID_IMAGE);
  EXPECT_EQ(pdui_get_home_cover_box(c.value, 0, &w, &h), PDUI_NO_FRAME);
  EXPECT_EQ(pdui_set_home_cover(c.value, 0, nullptr, 0), PDUI_OK);
  EXPECT_EQ(actual(0), panel);
}

TEST(LayoutInputs, DeviceCoverRasterChangesPixelsAndChangedBytesCannotPublish) {
  Context c;
  auto in = sample();
  in.schema = 2;
  const auto p = profile();
  auto bytes = encode(in);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 0, 2, nullptr, 0), PDUI_OK);
  const auto placeholder = c.pixels();
  std::vector<uint8_t> bmp(190, 0);
  const auto put = [&](size_t at, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bmp[at + i] = value >> (i * 8);
  };
  bmp[0] = 'B';
  bmp[1] = 'M';
  put(2, bmp.size());
  put(10, 62);
  put(14, 40);
  put(18, 32);
  put(22, 32);
  bmp[26] = 1;
  bmp[28] = 1;
  put(34, 128);
  put(46, 2);
  bmp[58] = bmp[59] = bmp[60] = 255;
  for (size_t i = 62; i < bmp.size(); ++i) bmp[i] = static_cast<uint8_t>(i * 37 + 11);
  in.coverSize = bmp.size();
  in.coverKey = 42;
  in.coverCrc = ~Content::contentCrcUpdate(UINT32_MAX, bmp.data(), bmp.size());
  bytes = encode(in);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 0, 2, bmp.data(), bmp.size()),
            PDUI_OK);
  EXPECT_NE(placeholder, c.pixels());
  bmp.back() ^= 1;
  EXPECT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 0, 2, bmp.data(), bmp.size()),
            PDUI_INVALID_IMAGE);
  pdui_frame_info info{};
  EXPECT_EQ(pdui_get_frame_info(c.value, &info), PDUI_NO_FRAME);
  Preview::LayoutInputs decoded;
  for (size_t n = 0; n < bytes.size(); ++n) EXPECT_FALSE(Preview::decodeLayoutInputs(bytes.data(), n, decoded));
}

TEST(LayoutInputs, CompactBoldBookTitleKeepsTheProgressGapClear) {
  Context c;
  auto in = sample();
  in.schema = 2;
  in.book.percent = 1;
  strcpy(in.book.title, "Menschliches, Allzumenschliches: Ein Buch Fuer Freie Geister (Erster Band)");
  auto p = profile();
  p.sleep_sections[0] = 1;
  p.sleep_sections[1] = 2;
  p.sleep_count = 2;
  auto bytes = encode(in);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 1, 0, nullptr, 0), PDUI_OK);
  const auto title = c.pixels();
  in.book.title[0] = 0;
  bytes = encode(in);
  ASSERT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 1, 0, nullptr, 0), PDUI_OK);
  const auto empty = c.pixels();
  HalDisplay display(800, 480);
  GfxRenderer renderer(display);
  renderer.begin();
  PocketUIHost::registerUiFonts(renderer);
  const int right = 480 - in.metrics.contentSidePadding - renderer.getTextWidth(UI_12_FONT_ID, "1%");
  int collisions = 0;
  for (int x = right - 8; x < 480 - in.metrics.contentSidePadding; ++x) {
    for (int y = 60; y < 200; ++y) {
      const size_t index = (479 - x) * 100 + y / 8;
      const auto mask = uint8_t(0x80 >> (y % 8));
      collisions += (title[index] & mask) != (empty[index] & mask);
    }
  }
  EXPECT_EQ(collisions, 0) << "Bold title spills into the progress clearance";
}

TEST(LayoutInputs, DeskClockSnapshotKeepsTheCapturedTimeAndChangesTheFrame) {
  auto input = sample();
  input.schema = 3;
  input.clock.date = 20261110;
  input.clock.minute = 9 * 60 + 41;
  strcpy(input.clock.line, "Make time for a few pages.");
  auto encoded = encode(input);
  PocketDaily::Preview::LayoutInputs decoded;
  ASSERT_TRUE(PocketDaily::Preview::decodeLayoutInputs(encoded.data(), encoded.size(), decoded));
  EXPECT_EQ(decoded.clock.date, 20261110u);
  EXPECT_EQ(decoded.clock.minute, 581);
  EXPECT_STREQ(decoded.clock.line, input.clock.line);
  Context context;
  auto desk = profile();
  desk.home_count = 1;
  desk.home_items[0] = 8;
  desk.home_items[1] = 0;
  ASSERT_EQ(pdui_render_reader_home(context.value, &desk, encoded.data(), encoded.size(), ""), PDUI_OK);
  const auto first = context.pixels();
  ++input.clock.minute;
  encoded = encode(input);
  ASSERT_EQ(pdui_render_reader_home(context.value, &desk, encoded.data(), encoded.size(), ""), PDUI_OK);
  EXPECT_NE(context.pixels(), first);
  input.clock.minute = 1441;
  EXPECT_FALSE(PocketDaily::Preview::validLayoutInputs(input));
}

TEST(LayoutInputs, DeskClockSelectsTheEarliestFutureTimedEvent) {
  auto profile = PocketDaily::DailyProfile::defaults();
  profile.homeCount = 1;
  profile.homeItems[0] = PocketDaily::DailyProfile::HomeItem::ClockEvent;
  PocketDaily::Glance glance{};
  glance.eventCount = 3;
  strcpy(glance.events[0].startHm, "10:30");
  strcpy(glance.events[0].title, "Later");
  strcpy(glance.events[1].startHm, "08:30");
  strcpy(glance.events[1].title, "Already started");
  strcpy(glance.events[2].startHm, "10:00");
  strcpy(glance.events[2].title, "Next");
  PocketDaily::Home::DeskClock clock;
  clock.minute = 9 * 60 + 41;
  EXPECT_STREQ(PocketDaily::Home::clockDetail(profile, clock, glance, {}).text, "10:00 Next  ·  19m");
}

TEST(LayoutInputs, SchemaFourPreservesEachRecentBookAndRejectsInvalidEntries) {
  auto in = sample();
  in.schema = 4;
  in.recentCount = 4;
  for (int i = 0; i < 4; ++i) {
    auto& b = in.recentBooks[i];
    b.valid = true;
    b.percent = static_cast<int8_t>(11 + i * 19);
    snprintf(b.title, sizeof(b.title), "Book %d", i);
    snprintf(b.author, sizeof(b.author), "Author %d", i);
  }
  auto bytes = encode(in);
  Preview::LayoutInputs out;
  ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), out));
  EXPECT_EQ(out.recentCount, 4);
  for (int i = 0; i < 4; ++i) {
    EXPECT_STREQ(out.recentBooks[i].title, in.recentBooks[i].title);
    EXPECT_EQ(out.recentBooks[i].percent, 11 + i * 19);
  }
  in.recentCount = 5;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in.recentCount = 4;
  in.recentBooks[2].percent = 101;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in.recentBooks[2].percent = 50;
  in.recentBooks[3].valid = false;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  for (const auto schema : {1, 2, 3}) {
    auto legacy = sample();
    legacy.schema = schema;
    bytes = encode(legacy);
    ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), out));
    EXPECT_EQ(out.recentCount, 0);
  }
}

TEST(LayoutInputs, SchemaSixDrawsTheReadersOwnClockStyleAndHeaderTime) {
  auto in = sample();
  in.schema = 5;
  in.clock.date = 20261223;
  in.clock.minute = 66;
  const auto draw = [](const Preview::LayoutInputs& value, const uint8_t item) {
    Context c;
    auto p = profile();
    p.home_count = 1;
    p.home_items[0] = item;
    return render(c, value, false, &p);
  };
  constexpr uint8_t reading = 1, dashboard = 14;
  const auto oldReading = draw(in, reading), oldDashboard = draw(in, dashboard);
  // A schema 5 reader never sends the settings, so they cannot change its preview.
  in.homeClockStyle = 1;
  in.homeHeaderTime = 1;
  EXPECT_EQ(draw(in, reading), oldReading);
  EXPECT_EQ(draw(in, dashboard), oldDashboard);

  in.schema = 6;
  in.homeHeaderTime = 0;
  in.homeClockStyle = 2;
  EXPECT_EQ(draw(in, dashboard), oldDashboard);
  EXPECT_NE(draw(in, reading), oldReading) << "Automatic time shows without a large clock";
  in.homeHeaderTime = 2;
  EXPECT_EQ(draw(in, reading), oldReading);
  in.homeHeaderTime = 1;
  EXPECT_NE(draw(in, dashboard), oldDashboard);
  in.homeHeaderTime = 0;
  in.homeClockStyle = 0;
  const auto numerals = draw(in, dashboard);
  in.homeClockStyle = 1;
  const auto dial = draw(in, dashboard);
  EXPECT_NE(numerals, oldDashboard);
  EXPECT_NE(dial, oldDashboard);
  EXPECT_NE(dial, numerals);

  const auto bytes = encode(in);
  Preview::LayoutInputs decoded;
  ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), decoded));
  EXPECT_EQ(decoded.homeClockStyle, 1);
  EXPECT_EQ(encode(decoded), bytes);
  in.homeClockStyle = 3;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
  in.homeClockStyle = 0;
  in.homeHeaderTime = 3;
  EXPECT_FALSE(Preview::validLayoutInputs(in));
}

TEST(LayoutInputs, SyncMasksValidateSourceGeometryAndAllRowsBeforeUse) {
  using namespace Home::SyncCover;
  Source source;
  source.width = 480;
  source.height = 800;
  source.bytes = 2500;
  ASSERT_EQ(source.fittedSize(337, 527), (313u << 16) | 523u);
  ASSERT_EQ(source.fittedSize(4, 527), 0u);
  Mask mask{source.maskKey(), source.fittedSize(337, 527), 1, 0};
  std::vector<uint8_t> record(sizeof(Source) + mask.bytes(), 0x82);
  mask.checksum = update(mask.signature ^ mask.dimensions, record.data() + 32, record.size() - 32);
  memcpy(record.data(), &source, sizeof(source));
  memcpy(record.data() + sizeof(source), &mask, sizeof(mask));
  EXPECT_EQ(pdui_sync_cover_size(record.data(), 32), record.size());
  EXPECT_EQ(pdui_sync_cover_size(record.data(), record.size()), record.size());
  EXPECT_EQ(pdui_sync_cover_size(record.data(), record.size() - 1), 0u);
  EXPECT_EQ(pdui_sync_cover_size(record.data(), 31), 0u);
  for (auto offset : {size_t(0), size_t(12), size_t(16), size_t(22), size_t(24), size_t(28), record.size() - 1}) {
    record[offset] ^= 1;
    EXPECT_EQ(pdui_sync_cover_size(record.data(), record.size()), 0u);
    record[offset] ^= 1;
  }
  mask.dimensions = 0xffffffff;
  memcpy(record.data() + sizeof(source), &mask, sizeof(mask));
  EXPECT_EQ(pdui_sync_cover_size(record.data(), 32), 0u);
  source.width = 0;
  EXPECT_FALSE(source.validHeader());
}

TEST(LayoutInputs, SchemaFiveBindsFourDifferentCoversAndDatedAgenda) {
  Context c;
  auto in = sample();
  in.schema = 5;
  in.recentCount = 4;
  in.clock.date = 20261113;
  in.clock.minute = 608;
  in.agenda.dayCount = 2;
  in.agenda.days[0].date = 20261113;
  in.agenda.days[1].date = 20261114;
  in.agenda.days[1].eventCount = 1;
  strcpy(in.agenda.days[1].events[0].startHm, "14:20");
  strcpy(in.agenda.days[1].events[0].endHm, "15:10");
  strcpy(in.agenda.days[1].events[0].title, "Tomorrow only");
  std::vector<uint8_t> art[4];
  for (unsigned n = 0; n < 4; ++n) {
    in.recentBooks[n].valid = true;
    snprintf(in.recentBooks[n].title, sizeof(in.recentBooks[n].title), "Book %u", n);
    in.recentBooks[n].percent = 12 + 19 * n;
    auto& bmp = art[n];
    bmp.resize(190);
    const auto put = [&](size_t at, uint32_t value) {
      for (unsigned i = 0; i < 4; ++i) bmp[at + i] = value >> (8 * i);
    };
    bmp[0] = 'B';
    bmp[1] = 'M';
    put(2, bmp.size());
    put(10, 62);
    put(14, 40);
    put(18, 32);
    put(22, 32);
    bmp[26] = 1;
    bmp[28] = 1;
    put(34, 128);
    put(46, 2);
    bmp[58] = bmp[59] = bmp[60] = 255;
    for (size_t i = 62; i < bmp.size(); ++i) bmp[i] = static_cast<uint8_t>((i * (n + 3) + 17 * n) % 256);
    in.recentCovers[n] = {n + 1, static_cast<uint32_t>(bmp.size()),
                          ~Content::contentCrcUpdate(UINT32_MAX, bmp.data(), bmp.size())};
  }
  auto bytes = encode(in);
  ASSERT_FALSE(bytes.empty());
  Preview::LayoutInputs decoded;
  ASSERT_TRUE(Preview::decodeLayoutInputs(bytes.data(), bytes.size(), decoded));
  EXPECT_EQ(decoded.agenda.days[1].date, 20261114u);
  EXPECT_STREQ(decoded.agenda.days[1].events[0].title, "Tomorrow only");
  auto p = profile();
  p.home_count = 1;
  p.home_items[0] = 11;
  p.weather = 2;
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_IMAGE);
  for (unsigned n = 0; n < 4; ++n) {
    pdui_layout_asset_info asset{};
    ASSERT_EQ(pdui_get_recent_cover_info(bytes.data(), bytes.size(), n, &asset), PDUI_OK);
    EXPECT_EQ(asset.key, n + 1);
    EXPECT_EQ(asset.crc, in.recentCovers[n].crc);
    ASSERT_EQ(pdui_set_recent_cover(c.value, n, art[n].data(), art[n].size()), PDUI_OK);
  }
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_OK);
  const auto first = c.pixels();
  ASSERT_EQ(pdui_set_home_selection(c.value, 3, 0), PDUI_OK);
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_OK);
  EXPECT_NE(first, c.pixels());
  // The selected shelf has its own four indices. No open-book fit is implied.
  auto shelf = [&] {
    EXPECT_EQ(pdui_render_reader_device(c.value, &p, bytes.data(), bytes.size(), "", 0, 0, nullptr, 0), PDUI_OK);
    return c.pixels();
  };
  const auto ordinary = shelf();
  uint32_t width = 0, height = 0;
  ASSERT_EQ(pdui_get_home_cover_box(c.value, 0, &width, &height), PDUI_OK);
  EXPECT_EQ(width | height, 0u);
  unsigned used = 0;
  for (unsigned slot = 1; slot <= 4; ++slot) {
    ASSERT_EQ(pdui_get_home_cover_box(c.value, slot, &width, &height), PDUI_OK);
    if (!width) continue;
    const auto record = homeRecord(in.recentCovers[slot - 1], width, height);
    ASSERT_EQ(pdui_set_home_cover(c.value, slot, record.data(), record.size()), PDUI_OK);
    EXPECT_NE(ordinary, shelf());
    ASSERT_EQ(pdui_set_home_cover(c.value, slot, nullptr, 0), PDUI_OK);
    EXPECT_EQ(ordinary, shelf());
    ++used;
  }
  EXPECT_GT(used, 0u);
  // Reading List uses the same indexed artwork as the shelf, including in Sync.
  p.home_items[0] = 12;
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_OK);
  const auto list = c.pixels();
  ASSERT_EQ(pdui_set_recent_cover(c.value, 1, art[2].data(), art[2].size()), PDUI_OK);
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_IMAGE);
  p.home_items[0] = 11;
  EXPECT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_INVALID_IMAGE);
  auto swapped = in;
  swapped.recentCovers[1] = in.recentCovers[2];
  const auto newBytes = encode(swapped);
  p.home_items[0] = 12;
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, newBytes.data(), newBytes.size(), ""), PDUI_OK);
  EXPECT_NE(list, c.pixels());
  p.home_items[0] = 13;
  ASSERT_EQ(pdui_set_home_selection(c.value, 0, 20261113), PDUI_OK);
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_OK);
  const auto today = c.pixels();
  ASSERT_EQ(pdui_set_home_selection(c.value, 0, 20261114), PDUI_OK);
  ASSERT_EQ(pdui_render_reader_home(c.value, &p, bytes.data(), bytes.size(), ""), PDUI_OK);
  EXPECT_NE(today, c.pixels());
  EXPECT_EQ(pdui_set_home_selection(c.value, 0, 20260230), PDUI_INVALID_ARGUMENT);
}
