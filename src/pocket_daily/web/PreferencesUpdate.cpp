#include "PreferencesUpdate.h"

#include <ArduinoJson.h>

namespace PocketDaily::Web {
namespace {
// Present (non-null) integer within [low, high]; absent is fine.
bool readRange(JsonVariantConst value, const int low, const int high, bool& has, uint8_t& out) {
  if (value.isNull()) return true;
  if (!value.is<int>()) return false;
  const int v = value.as<int>();
  if (v < low || v > high) return false;
  has = true;
  out = static_cast<uint8_t>(v);
  return true;
}

// Present (non-null) boolean, or integer where non-zero means on; absent is fine.
bool readToggle(JsonVariantConst value, bool& has, uint8_t& out) {
  if (value.isNull()) return true;
  if (value.is<bool>()) {
    out = value.as<bool>() ? 1 : 0;
  } else if (value.is<int>()) {
    out = value.as<int>() ? 1 : 0;
  } else {
    return false;
  }
  has = true;
  return true;
}
}  // namespace

bool parseReaderFontOptions(const char* json, const size_t length, ReaderFontOptions& out) {
  if (!json || length == 0 || length > 512) return false;
  JsonDocument doc;
  if (deserializeJson(doc, json, length) || !doc.is<JsonObjectConst>() || doc.size() == 0) return false;
  ReaderFontOptions parsed;
  for (const JsonPairConst entry : doc.as<JsonObjectConst>()) {
    if (!entry.value().is<uint8_t>()) return false;
    if (entry.key() == "fontFamily") {
      parsed.family = entry.value().as<int>();
    } else if (entry.key() == "fontSize") {
      parsed.size = entry.value().as<int>();
    } else {
      return false;
    }
  }
  out = parsed;
  return true;
}

bool parsePreferences(const char* json, const size_t length, const PreferenceLimits& limits, PreferencesUpdate& out,
                      const char*& error) {
  error = "Invalid preferences";
  if (!json || length == 0 || length > 512) {
    error = "Missing JSON body";
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, json, length) != DeserializationError::Ok || !doc.is<JsonObjectConst>()) {
    error = "Invalid JSON";
    return false;
  }
  PreferencesUpdate parsed;
  if (doc["pocketAppConnection"].is<bool>()) {
    parsed.hasAppConnection = true;
    parsed.appConnection = doc["pocketAppConnection"].as<bool>() ? 1 : 0;
  } else if (!readRange(doc["pocketAppConnection"], 0, 1, parsed.hasAppConnection, parsed.appConnection)) {
    error = "Invalid pocketAppConnection";
    return false;
  }
  if (!readRange(doc["libraryView"], 0, 1, parsed.hasLibraryView, parsed.libraryView)) {
    error = "Invalid libraryView";
    return false;
  }
  if (!readRange(doc["startupApp"], 0, limits.startupAppCount - 1, parsed.hasStartupApp, parsed.startupApp)) {
    error = "Invalid startupApp";
    return false;
  }
  if (!readToggle(doc["sleepWakeIndicator"], parsed.hasSleepWakeIndicator, parsed.sleepWakeIndicator)) {
    error = "Invalid sleepWakeIndicator";
    return false;
  }
  if (!readToggle(doc["pocketDailySleepCover"], parsed.hasSleepCover, parsed.sleepCover)) {
    error = "Invalid pocketDailySleepCover";
    return false;
  }
  if (!readRange(doc["sleepTimeoutMinutes"], limits.minSleepMinutes, limits.maxSleepMinutes, parsed.hasSleepTimeout,
                 parsed.sleepTimeoutMinutes)) {
    error = "Invalid sleepTimeoutMinutes";
    return false;
  }
  if (!readRange(doc["fontSize"], 0, limits.fontSizeCount - 1, parsed.hasFontSize, parsed.fontSize)) {
    error = "Invalid fontSize";
    return false;
  }
  if (!readRange(doc["sideButtonLayout"], 0, limits.sideButtonLayoutCount - 1, parsed.hasSideButtonLayout,
                 parsed.sideButtonLayout)) {
    error = "Invalid sideButtonLayout";
    return false;
  }
  if (!readToggle(doc["frontButtonFollowOrientation"], parsed.hasFrontButtonFollowOrientation,
                  parsed.frontButtonFollowOrientation)) {
    error = "Invalid frontButtonFollowOrientation";
    return false;
  }
  if (!readRange(doc["orientation"], 0, limits.orientationCount - 1, parsed.hasOrientation, parsed.orientation)) {
    error = "Invalid orientation";
    return false;
  }
  if (!readRange(doc["lineSpacing"], 0, limits.lineSpacingCount - 1, parsed.hasLineSpacing, parsed.lineSpacing)) {
    error = "Invalid lineSpacing";
    return false;
  }
  if (!readRange(doc["screenMargin"], limits.minScreenMargin, limits.maxScreenMargin, parsed.hasScreenMargin,
                 parsed.screenMargin)) {
    error = "Invalid screenMargin";
    return false;
  }
  // The reader's own Sleep Screen mode (stock SLEEP_SCREEN_MODE). Used when the
  // Pocket profile hands sleep to the reader (`sleep.mode = reader`).
  if (limits.sleepScreenCount > 0 &&
      !readRange(doc["sleepScreen"], 0, limits.sleepScreenCount - 1, parsed.hasSleepScreen, parsed.sleepScreen)) {
    error = "Invalid sleepScreen";
    return false;
  }
  if (limits.frontlight) {
    if (!readToggle(doc["frontlightOn"], parsed.hasFrontlightOn, parsed.frontlightOn)) {
      error = "Invalid frontlightOn";
      return false;
    }
    if (!readRange(doc["frontlightBrightness"], 0, 100, parsed.hasFrontlightBrightness, parsed.frontlightBrightness)) {
      error = "Invalid frontlightBrightness";
      return false;
    }
    if (!readToggle(doc["frontlightRestoreOnWake"], parsed.hasFrontlightRestoreOnWake,
                    parsed.frontlightRestoreOnWake)) {
      error = "Invalid frontlightRestoreOnWake";
      return false;
    }
  }
  if (limits.frontlight && limits.frontlightWarmth &&
      !readRange(doc["frontlightWarmth"], 0, 100, parsed.hasFrontlightWarmth, parsed.frontlightWarmth)) {
    error = "Invalid frontlightWarmth";
    return false;
  }
  // 0 off, 1 normal, 2 inverted (CrossPointTiltPageTurn).
  if (limits.tilt && !readRange(doc["tiltPageTurn"], 0, 2, parsed.hasTiltPageTurn, parsed.tiltPageTurn)) {
    error = "Invalid tiltPageTurn";
    return false;
  }
  out = parsed;
  return true;
}
}  // namespace PocketDaily::Web
