#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// POST /api/pocket/v1/preferences body, validated as a whole before any
// setting changes (no partial application). Pure; host tested.
namespace PocketDaily::Web {
// Companion POST /api/settings uses the current option indices, not point sizes.
// Negative means absent. Reject the whole request before changing either field.
struct ReaderFontOptions {
  int family = -1;
  int size = -1;
};
bool parseReaderFontOptions(const char* json, size_t length, ReaderFontOptions& out);

enum class FontResult { Invalid, Saved, Unchanged, SaveFailed };

// Keep only the previous three values alive while serializing settings on C3.
// The name is borrowed from the registry, which stays stable for this request.
template <typename Settings, typename Families>
FontResult applyReaderFontOptions(const ReaderFontOptions& options, Settings& settings, const Families& families,
                                  const std::vector<uint8_t>& sizes) {
  const char* name = nullptr;
  if (options.family >= Settings::BUILTIN_FONT_COUNT) {
    const size_t index = options.family - Settings::BUILTIN_FONT_COUNT;
    if (index >= families.size()) return FontResult::Invalid;
    const auto& family = families[index].name;
    if (family.empty() || family.size() >= sizeof(settings.sdFontFamilyName)) return FontResult::Invalid;
    name = family.c_str();
  }
  if (options.size >= 0 && static_cast<size_t>(options.size) >= sizes.size()) return FontResult::Invalid;

  const auto previousFamily = settings.fontFamily;
  const auto previousSize = settings.fontPointSize;
  char previousName[sizeof(settings.sdFontFamilyName)];
  memcpy(previousName, settings.sdFontFamilyName, sizeof(previousName));
  if (name) {
    memcpy(settings.sdFontFamilyName, name, strlen(name) + 1);
  } else if (options.family >= 0) {
    settings.sdFontFamilyName[0] = '\0';
    settings.fontFamily = static_cast<uint8_t>(options.family);
  }
  if (options.size >= 0) settings.fontPointSize = sizes[options.size];
  if (settings.fontFamily == previousFamily && settings.fontPointSize == previousSize &&
      strcmp(settings.sdFontFamilyName, previousName) == 0)
    return FontResult::Unchanged;
  if (settings.saveToFile()) return FontResult::Saved;

  settings.fontFamily = previousFamily;
  settings.fontPointSize = previousSize;
  memcpy(settings.sdFontFamilyName, previousName, sizeof(previousName));
  return FontResult::SaveFailed;
}

struct PreferenceLimits {
  uint8_t startupAppCount;
  uint8_t minSleepMinutes;
  uint8_t maxSleepMinutes;
  uint8_t fontSizeCount;
  uint8_t sideButtonLayoutCount;
  uint8_t orientationCount = 4;
  uint8_t lineSpacingCount = 4;
  uint8_t minScreenMargin = 5;
  uint8_t maxScreenMargin = 40;
  // Stock SLEEP_SCREEN_MODE count; 0 keeps the key unsupported (ignored).
  uint8_t sleepScreenCount = 0;
  // Hardware on this unit. A key for absent hardware stays unsupported (ignored).
  bool frontlight = false;
  bool frontlightWarmth = false;
  bool tilt = false;
};

struct PreferencesUpdate {
  bool hasAppConnection = false;
  uint8_t appConnection = 0;
  bool hasOrientation = false;
  uint8_t orientation = 0;
  bool hasLineSpacing = false;
  uint8_t lineSpacing = 0;
  bool hasScreenMargin = false;
  uint8_t screenMargin = 0;

  bool hasLibraryView = false;
  uint8_t libraryView = 0;
  bool hasStartupApp = false;
  uint8_t startupApp = 0;
  bool hasSleepWakeIndicator = false;
  uint8_t sleepWakeIndicator = 0;
  bool hasSleepCover = false;
  uint8_t sleepCover = 0;
  bool hasSleepTimeout = false;
  uint8_t sleepTimeoutMinutes = 0;
  bool hasFontSize = false;
  uint8_t fontSize = 0;
  bool hasSideButtonLayout = false;
  uint8_t sideButtonLayout = 0;
  bool hasFrontButtonFollowOrientation = false;
  uint8_t frontButtonFollowOrientation = 0;
  bool hasSleepScreen = false;
  uint8_t sleepScreen = 0;
  bool hasFrontlightOn = false;
  uint8_t frontlightOn = 0;
  bool hasFrontlightBrightness = false;
  uint8_t frontlightBrightness = 0;
  bool hasFrontlightWarmth = false;
  uint8_t frontlightWarmth = 0;
  bool hasFrontlightRestoreOnWake = false;
  uint8_t frontlightRestoreOnWake = 0;
  bool hasTiltPageTurn = false;
  uint8_t tiltPageTurn = 0;
};

// Integers must be JSON integers (a string is not 0). pocketDailySleepCover and
// sleepWakeIndicator and frontButtonFollowOrientation accept a boolean or an integer (non-zero means
// on). Unknown keys stay ignored for older/newer clients. `error` is a short static reason.
bool parsePreferences(const char* json, size_t length, const PreferenceLimits& limits, PreferencesUpdate& out,
                      const char*& error);
}  // namespace PocketDaily::Web
