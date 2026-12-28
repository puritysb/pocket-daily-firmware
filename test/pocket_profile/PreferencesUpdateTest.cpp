#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "src/pocket_daily/web/PreferencesUpdate.h"

using namespace PocketDaily::Web;

namespace {
constexpr PreferenceLimits kLimits{2, 1, 31, 4, 3};

bool parse(const std::string& json, PreferencesUpdate& out, std::string* reason = nullptr) {
  const char* error = nullptr;
  const bool ok = parsePreferences(json.data(), json.size(), kLimits, out, error);
  if (reason && error) *reason = error;
  return ok;
}
}  // namespace

TEST(PreferencesUpdate, LibraryViewIsOptionalAndBinary) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"fontSize":1})", u));
  EXPECT_FALSE(u.hasLibraryView);
  ASSERT_TRUE(parse(R"({"libraryView":1})", u));
  EXPECT_TRUE(u.hasLibraryView);
  EXPECT_EQ(u.libraryView, 1);
  ASSERT_TRUE(parse(R"({"libraryView":0})", u));
  EXPECT_TRUE(u.hasLibraryView);
  EXPECT_EQ(u.libraryView, 0);
  EXPECT_FALSE(parse(R"({"libraryView":2,"fontSize":2})", u));
  EXPECT_FALSE(parse(R"({"libraryView":"1"})", u));
  EXPECT_FALSE(parse(R"({"libraryView":-1})", u));
}

TEST(PreferencesUpdate, AcceptsTheCompanionsFullDocument) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"startupApp":1,"pocketDailySleepCover":1,"sleepTimeoutMinutes":10,"fontSize":1})", u));
  EXPECT_TRUE(u.hasStartupApp && u.hasSleepCover && u.hasSleepTimeout && u.hasFontSize);
  EXPECT_EQ(u.startupApp, 1);
  EXPECT_EQ(u.sleepCover, 1);
  EXPECT_EQ(u.sleepTimeoutMinutes, 10);
  EXPECT_EQ(u.fontSize, 1);
}

TEST(PreferencesUpdate, PartialDocumentsChangeOnlyPresentFieldsAndUnknownKeysAreIgnored) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"fontSize":3,"futureSetting":true})", u));
  EXPECT_FALSE(u.hasStartupApp);
  EXPECT_FALSE(u.hasSleepCover);
  EXPECT_FALSE(u.hasSleepTimeout);
  EXPECT_TRUE(u.hasFontSize);
  EXPECT_EQ(u.fontSize, 3);
}

TEST(PreferencesUpdate, SleepCoverKeepsBooleanAndIntegerCompatibility) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"pocketDailySleepCover":false})", u));
  EXPECT_EQ(u.sleepCover, 0);
  ASSERT_TRUE(parse(R"({"pocketDailySleepCover":2})", u));
  EXPECT_EQ(u.sleepCover, 1);
  EXPECT_FALSE(parse(R"({"pocketDailySleepCover":"on"})", u));
}

TEST(PreferencesUpdate, AnyInvalidFieldRejectsTheWholeDocument) {
  // The first field is valid; the document must still apply nothing.
  const std::string cases[] = {
      R"({"startupApp":1,"sleepTimeoutMinutes":0})",
      R"({"startupApp":1,"sleepTimeoutMinutes":32})",
      R"({"startupApp":2})",
      R"({"startupApp":"1"})",
      R"({"startupApp":1.5})",
      R"({"fontSize":4})",
      R"({"fontSize":-1})",
      R"({"startupApp":1,"sideButtonLayout":3})",
      R"({"startupApp":1,"sideButtonLayout":-1})",
      R"({"startupApp":1,"sideButtonLayout":"1"})",
      R"({"startupApp":1,"frontButtonFollowOrientation":"on"})",
      R"([])",
      R"({)",
      "",
  };
  for (const auto& json : cases) {
    PreferencesUpdate u;
    u.hasStartupApp = true;  // sentinel: untouched on failure
    std::string reason;
    EXPECT_FALSE(parse(json, u, &reason)) << json;
    EXPECT_TRUE(u.hasStartupApp) << json;
    EXPECT_EQ(u.startupApp, 0) << json;
    EXPECT_FALSE(reason.empty()) << json;
  }
}

TEST(PreferencesUpdate, AcceptsTheHardwareButtonSettings) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"sideButtonLayout":0,"frontButtonFollowOrientation":true})", u));
  EXPECT_TRUE(u.hasSideButtonLayout && u.hasFrontButtonFollowOrientation);
  EXPECT_FALSE(u.hasStartupApp || u.hasSleepCover || u.hasSleepTimeout || u.hasFontSize);
  EXPECT_EQ(u.sideButtonLayout, 0);
  EXPECT_EQ(u.frontButtonFollowOrientation, 1);

  ASSERT_TRUE(parse(R"({"sideButtonLayout":1})", u));
  EXPECT_EQ(u.sideButtonLayout, 1);
  EXPECT_FALSE(u.hasFrontButtonFollowOrientation);

  // Upper bound: SIDE_BUTTONS_DISABLED (2) is the last valid layout.
  ASSERT_TRUE(parse(R"({"sideButtonLayout":2})", u));
  EXPECT_EQ(u.sideButtonLayout, 2);
}

TEST(PreferencesUpdate, SideButtonLayoutRejectsOutOfRangeAndNonIntegers) {
  PreferencesUpdate u;
  std::string reason;
  EXPECT_FALSE(parse(R"({"sideButtonLayout":3})", u, &reason));
  EXPECT_EQ(reason, "Invalid sideButtonLayout");
  EXPECT_FALSE(parse(R"({"sideButtonLayout":-1})", u));
  EXPECT_FALSE(parse(R"({"sideButtonLayout":"1"})", u));
  EXPECT_FALSE(parse(R"({"sideButtonLayout":true})", u));
  EXPECT_FALSE(parse(R"({"sideButtonLayout":1.5})", u));
  EXPECT_FALSE(u.hasSideButtonLayout);
}

TEST(PreferencesUpdate, FollowOrientationAcceptsBooleanAndInteger) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"frontButtonFollowOrientation":false})", u));
  EXPECT_TRUE(u.hasFrontButtonFollowOrientation);
  EXPECT_EQ(u.frontButtonFollowOrientation, 0);
  ASSERT_TRUE(parse(R"({"frontButtonFollowOrientation":1})", u));
  EXPECT_EQ(u.frontButtonFollowOrientation, 1);
  ASSERT_TRUE(parse(R"({"frontButtonFollowOrientation":7})", u));
  EXPECT_EQ(u.frontButtonFollowOrientation, 1);
  ASSERT_TRUE(parse(R"({"frontButtonFollowOrientation":0})", u));
  EXPECT_EQ(u.frontButtonFollowOrientation, 0);
  std::string reason;
  EXPECT_FALSE(parse(R"({"frontButtonFollowOrientation":"on"})", u, &reason));
  EXPECT_EQ(reason, "Invalid frontButtonFollowOrientation");
}

TEST(PreferencesUpdate, InvalidButtonFieldDoesNotReportEarlierValidFields) {
  // Every earlier field is valid; the invalid new field must leave `out`
  // exactly as it was, so nothing is reported present or applied.
  const std::string cases[] = {
      R"({"startupApp":1,"pocketDailySleepCover":true,"sleepTimeoutMinutes":10,"fontSize":1,"sideButtonLayout":3})",
      R"({"startupApp":1,"fontSize":2,"sideButtonLayout":1,"frontButtonFollowOrientation":"yes"})",
  };
  for (const auto& json : cases) {
    PreferencesUpdate u;
    EXPECT_FALSE(parse(json, u)) << json;
    EXPECT_FALSE(u.hasStartupApp || u.hasSleepCover || u.hasSleepTimeout || u.hasFontSize) << json;
    EXPECT_FALSE(u.hasSideButtonLayout || u.hasFrontButtonFollowOrientation) << json;
  }
}

TEST(PreferencesUpdate, WakeIndicatorIsOptionalAndValidatedBeforeAnyChanges) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"fontSize":2})", u));
  EXPECT_FALSE(u.hasSleepWakeIndicator);
  for (const auto* value : {"false", "0", "true", "1"}) {
    ASSERT_TRUE(parse(std::string("{\"sleepWakeIndicator\":") + value + "}", u));
    EXPECT_TRUE(u.hasSleepWakeIndicator);
    EXPECT_EQ(u.sleepWakeIndicator, std::string(value) == "true" || std::string(value) == "1");
  }
  u.fontSize = 3;
  EXPECT_FALSE(parse(R"({"fontSize":1,"sleepWakeIndicator":"false"})", u));
  EXPECT_EQ(u.fontSize, 3);
  EXPECT_EQ(u.sleepWakeIndicator, 1);
}

TEST(PreferencesUpdate, ReadingLayoutBoundariesAndPartialUpdates) {
  for (int orientation = 0; orientation < 4; ++orientation) {
    PreferencesUpdate u;
    ASSERT_TRUE(
        parse("{\"orientation\":" + std::to_string(orientation) + ",\"lineSpacing\":3,\"screenMargin\":40}", u));
    EXPECT_EQ(u.orientation, orientation);
    EXPECT_TRUE(u.hasOrientation && u.hasLineSpacing && u.hasScreenMargin);
    EXPECT_EQ(u.lineSpacing, 3);
    EXPECT_EQ(u.screenMargin, 40);
    EXPECT_FALSE(u.hasFontSize);
  }
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"orientation":0,"lineSpacing":0,"screenMargin":5})", u));
  EXPECT_EQ(u.screenMargin, 5);
}

TEST(PreferencesUpdate, InvalidReadingLayoutRejectsTheWholeDocument) {
  for (const char* invalid :
       {R"({"orientation":4})", R"({"orientation":-1})", R"({"orientation":"1"})", R"({"lineSpacing":4})",
        R"({"screenMargin":4})", R"({"screenMargin":41})", R"({"fontSize":2,"screenMargin":true})"}) {
    PreferencesUpdate u;
    u.fontSize = 3;
    EXPECT_FALSE(parse(invalid, u));
    EXPECT_EQ(u.fontSize, 3);
    EXPECT_FALSE(u.hasFontSize);
  }
}

TEST(PreferencesUpdate, HomeAppConnectionRequiresExplicitBooleanOrZeroOrOne) {
  PreferencesUpdate u;
  ASSERT_TRUE(parse("{}", u));
  EXPECT_FALSE(u.hasAppConnection);
  for (const auto* value : {"true", "1", "false", "0"}) {
    ASSERT_TRUE(parse(std::string("{\"pocketAppConnection\":") + value + "}", u));
    EXPECT_TRUE(u.hasAppConnection);
    EXPECT_EQ(u.appConnection, value[0] == 't' || value[0] == '1' ? 1 : 0);
  }
  for (const auto* value : {"2", "-1", "\"true\"", "1.5", "[]", "{}"}) {
    u.hasAppConnection = true;
    u.appConnection = 0;
    EXPECT_FALSE(parse(std::string("{\"pocketAppConnection\":") + value + ",\"fontSize\":1}", u));
    EXPECT_EQ(u.appConnection, 0) << "Rejected document must not partially apply";
  }
}

TEST(PreferencesUpdate, SleepScreenIsOptionalBoundedAndIgnoredWithoutALimit) {
  PreferenceLimits limits = kLimits;
  limits.sleepScreenCount = 8;
  const char* error = nullptr;
  for (const int mode : {0, 2, 7}) {
    const std::string json = "{\"sleepScreen\":" + std::to_string(mode) + "}";
    PreferencesUpdate u;
    ASSERT_TRUE(parsePreferences(json.data(), json.size(), limits, u, error));
    EXPECT_TRUE(u.hasSleepScreen);
    EXPECT_EQ(u.sleepScreen, mode);
    EXPECT_FALSE(u.hasSleepCover);
  }
  for (const char* invalid : {R"({"sleepScreen":8})", R"({"sleepScreen":-1})", R"({"sleepScreen":"2"})",
                              R"({"fontSize":1,"sleepScreen":true})"}) {
    PreferencesUpdate u;
    EXPECT_FALSE(parsePreferences(invalid, strlen(invalid), limits, u, error)) << invalid;
    EXPECT_STREQ(error, "Invalid sleepScreen");
    EXPECT_FALSE(u.hasFontSize);
  }
  // Without a declared mode count the key is unknown and stays ignored.
  PreferencesUpdate u;
  ASSERT_TRUE(parse(R"({"sleepScreen":2,"fontSize":1})", u));
  EXPECT_FALSE(u.hasSleepScreen);
  EXPECT_TRUE(u.hasFontSize);
}

TEST(PreferencesUpdate, LightAndTiltKeysNeedTheHardware) {
  const std::string json =
      R"({"frontlightOn":1,"frontlightBrightness":35,"frontlightWarmth":80,"frontlightRestoreOnWake":0,"tiltPageTurn":2})";
  const char* error = nullptr;
  PreferencesUpdate u;
  // X4 (no light, no gyro): the keys stay unknown, whatever they hold.
  ASSERT_TRUE(parse(json, u));
  EXPECT_FALSE(u.hasFrontlightOn || u.hasFrontlightBrightness || u.hasFrontlightWarmth ||
               u.hasFrontlightRestoreOnWake || u.hasTiltPageTurn);
  ASSERT_TRUE(parse(R"({"frontlightBrightness":999,"tiltPageTurn":9})", u));

  PreferenceLimits light = kLimits;
  light.frontlight = light.frontlightWarmth = true;
  ASSERT_TRUE(parsePreferences(json.data(), json.size(), light, u, error));
  EXPECT_TRUE(u.hasFrontlightOn && u.hasFrontlightBrightness && u.hasFrontlightWarmth && u.hasFrontlightRestoreOnWake);
  EXPECT_FALSE(u.hasTiltPageTurn);
  EXPECT_EQ(u.frontlightOn, 1);
  EXPECT_EQ(u.frontlightBrightness, 35);
  EXPECT_EQ(u.frontlightWarmth, 80);
  EXPECT_EQ(u.frontlightRestoreOnWake, 0);

  PreferenceLimits tilt = kLimits;
  tilt.tilt = true;
  ASSERT_TRUE(parsePreferences(json.data(), json.size(), tilt, u, error));
  EXPECT_FALSE(u.hasFrontlightOn);
  EXPECT_EQ(u.tiltPageTurn, 2);

  PreferenceLimits all = light;
  all.tilt = true;
  for (const std::string bad : {R"({"frontlightBrightness":101})", R"({"frontlightWarmth":-1})",
                                R"({"frontlightOn":"on"})", R"({"tiltPageTurn":3})"}) {
    EXPECT_FALSE(parsePreferences(bad.data(), bad.size(), all, u, error)) << bad;
  }
}

namespace {
struct FontSettings {
  static constexpr uint8_t BUILTIN_FONT_COUNT = 2;
  uint8_t fontFamily = 1;
  uint8_t fontPointSize = 16;
  char sdFontFamilyName[32] = "";
  unsigned saves = 0;
  bool writable = true;
  bool saveToFile() {
    ++saves;
    return writable;
  }
};
struct Family {
  std::string name;
};
const std::vector<Family> families{{"Alpha"}, {"Beta"}, {std::string(32, 'x')}, {""}, {std::string(31, 'z')}};
const std::vector<uint8_t> sizes{12, 14, 16, 18};
}  // namespace

TEST(ReaderFontOptionsTest, RequiresKnownKeysAndExactOptionIndices) {
  ReaderFontOptions options;
  const std::string json = R"({"fontFamily":0,"fontSize":3})";
  ASSERT_TRUE(parseReaderFontOptions(json.data(), json.size(), options));
  EXPECT_EQ(options.family, 0);
  EXPECT_EQ(options.size, 3);
  for (const std::string bad :
       {"", "{}", "[]", "{", R"({"fontFamily":true})", R"({"fontFamily":null})", R"({"fontFamily":"1"})",
        R"({"fontSize":1.1})", R"({"fontSize":256})", R"({"fontFamily":-1})", R"({"fontFamily":2,"libraryView":1})"}) {
    EXPECT_FALSE(parseReaderFontOptions(bad.data(), bad.size(), options)) << bad;
    EXPECT_EQ(options.family, 0);
    EXPECT_EQ(options.size, 3);
  }
  const auto padded = json + std::string(513 - json.size(), ' ');
  EXPECT_FALSE(parseReaderFontOptions(padded.data(), padded.size(), options));
  EXPECT_TRUE(parseReaderFontOptions(padded.data(), 512, options));
  const std::string sizeOnly = R"({"fontSize":1})";
  ASSERT_TRUE(parseReaderFontOptions(sizeOnly.data(), sizeOnly.size(), options));
  EXPECT_EQ(options.family, -1);
  EXPECT_EQ(options.size, 1);
}

TEST(ReaderFontOptionsTest, SelectsSDAndBuiltInWithNoRedundantWrites) {
  FontSettings settings;
  EXPECT_EQ(applyReaderFontOptions({3, 0}, settings, families, sizes), FontResult::Saved);
  EXPECT_STREQ(settings.sdFontFamilyName, "Beta");
  EXPECT_EQ(settings.fontFamily, 1);
  EXPECT_EQ(settings.fontPointSize, 12);
  EXPECT_EQ(applyReaderFontOptions({3, -1}, settings, families, {}), FontResult::Unchanged);
  EXPECT_EQ(settings.saves, 1u);
  EXPECT_EQ(applyReaderFontOptions({-1, 3}, settings, families, sizes), FontResult::Saved);
  EXPECT_STREQ(settings.sdFontFamilyName, "Beta");
  EXPECT_EQ(settings.fontPointSize, 18);
  EXPECT_EQ(applyReaderFontOptions({6, -1}, settings, families, {}), FontResult::Saved);
  EXPECT_EQ(strlen(settings.sdFontFamilyName), 31u);
  EXPECT_EQ(applyReaderFontOptions({0, -1}, settings, families, {}), FontResult::Saved);
  EXPECT_STREQ(settings.sdFontFamilyName, "");
  EXPECT_EQ(settings.fontFamily, 0);
  EXPECT_EQ(settings.saves, 4u);
}

TEST(ReaderFontOptionsTest, RejectsPartialUpdatesAndRestoresBothFieldsOnSaveFailure) {
  FontSettings settings;
  ASSERT_EQ(applyReaderFontOptions({2, -1}, settings, families, {}), FontResult::Saved);
  for (const ReaderFontOptions request : {ReaderFontOptions{0, 4}, {4, 0}, {5, 0}, {7, 0}}) {
    EXPECT_EQ(applyReaderFontOptions(request, settings, families, sizes), FontResult::Invalid);
  }
  EXPECT_EQ(settings.saves, 1u);
  settings.writable = false;
  EXPECT_EQ(applyReaderFontOptions({0, 3}, settings, families, sizes), FontResult::SaveFailed);
  EXPECT_EQ(settings.saves, 2u);
  EXPECT_STREQ(settings.sdFontFamilyName, "Alpha");
  EXPECT_EQ(settings.fontFamily, 1);
  EXPECT_EQ(settings.fontPointSize, 16);
}
