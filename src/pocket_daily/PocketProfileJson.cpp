#include <ArduinoJson.h>

#include <cstring>

#include "PocketProfile.h"
#include "daily_message.h"

// JSON codec for the profile endpoints (device and host tests). The renderer
// and the host preview need only PocketProfile.cpp, not ArduinoJson.
namespace PocketDaily::DailyProfile {
namespace {
struct Name {
  const char* text;
  uint8_t value;
};
constexpr Name kHomeItems[] = {
    {"reading", 1},       {"study", 2},        {"provider", 3},  {"monitor", 4},          {"word", 5},
    {"clockEvent", 6},    {"clockWeather", 7}, {"clockLine", 8}, {"clockCompact", 9},     {"clockLandscape", 10},
    {"readingShelf", 11}, {"readingList", 12}, {"calendar", 13}, {"readingDashboard", 14}};
constexpr Name kHomeWidgets[] = {{"clock", 1},     {"calendar", 2},     {"book", 3},   {"weather", 4},
                                 {"nextEvent", 5}, {"dailyMessage", 6}, {"photo", 7},  {"readingTime", 8},
                                 {"quote", 9},     {"progress", 10},    {"cover", 11}, {"photo2", 12}};
// `provider` and `monitor` were fed only by the retired AgentDeck daemon. Stored
// profiles and documents naming them stay valid (and round-trip), but the
// reader no longer advertises them and never shows them.
constexpr bool retiredHomeItem(const uint8_t id) {
  return id == static_cast<uint8_t>(HomeItem::Provider) || id == static_cast<uint8_t>(HomeItem::Monitor);
}
constexpr Name kWeather[] = {{"bottom", 0}, {"top", 1}, {"off", 2}};
constexpr Name kSleepModes[] = {{"brief", 0}, {"reader", 1}};
constexpr Name kSleepSections[] = {{"reading", 1},     {"study", 2},        {"weather", 3},          {"today", 4},
                                   {"card", 5},        {"sleepWoodcut", 6}, {"sleepObservatory", 7}, {"sleepRail", 8},
                                   {"sleepAlmanac", 9}};

template <size_t N>
bool lookup(const Name (&names)[N], const char* text, uint8_t& value) {
  if (!text) return false;
  for (const auto& name : names)
    if (strcmp(name.text, text) == 0) {
      value = name.value;
      return true;
    }
  return false;
}

template <size_t N>
const char* nameOf(const Name (&names)[N], uint8_t value) {
  for (const auto& name : names)
    if (name.value == value) return name.text;
  return "";
}

// Every key must be one of `allowed`, and every allowed key must be present.
template <size_t N>
bool exactKeys(JsonObjectConst object, const char* const (&allowed)[N]) {
  size_t seen = 0;
  for (JsonPairConst pair : object) {
    bool known = false;
    for (const char* key : allowed) known = known || strcmp(pair.key().c_str(), key) == 0;
    if (!known) return false;
    ++seen;
  }
  return seen == N;
}

template <typename T, size_t N>
bool readIds(JsonVariantConst value, const Name (&names)[N], T* out, uint8_t cap, uint8_t& count) {
  if (!value.is<JsonArrayConst>()) return false;
  const auto array = value.as<JsonArrayConst>();
  if (array.size() == 0 || array.size() > cap) return false;
  count = 0;
  for (JsonVariantConst item : array) {
    uint8_t id;
    if (!item.is<const char*>() || !lookup(names, item.as<const char*>(), id)) return false;
    out[count++] = static_cast<T>(id);
  }
  return true;
}

}  // namespace

bool parseJson(const char* json, const size_t length, Profile& out, const char*& error, bool* hasDailyMessage,
               bool* hasHomeWidgets) {
  error = "invalid profile";
  if (!json || length == 0 || length > 1024) {
    error = "profile must be 1..1024 bytes";
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, json, length) != DeserializationError::Ok || !doc.is<JsonObjectConst>()) {
    error = "profile is not a JSON object";
    return false;
  }
  static constexpr const char* rootKeys[] = {"schema", "home", "sleep"};
  static constexpr const char* sleepKeys[] = {"mode", "sections"};
  static constexpr const char* artKeys[] = {"mode", "sections", "artwork"};
  const auto root = doc.as<JsonObjectConst>();
  if (!exactKeys(root, rootKeys) || !root["schema"].is<int>() || root["schema"].as<int>() != 1) {
    error = "schema 1 with exactly home and sleep is required";
    return false;
  }
  const auto homeValue = root["home"];
  const auto sleepValue = root["sleep"];
  if (!homeValue.is<JsonObjectConst>() || !sleepValue.is<JsonObjectConst>()) return false;
  const auto home = homeValue.as<JsonObjectConst>();
  const auto sleep = sleepValue.as<JsonObjectConst>();
  const bool catalogArtwork = sleep.size() == std::size(artKeys);
  bool messagePresent = false;
  bool widgetsPresent = false;
  {
    static constexpr const char* requiredHome[] = {"items", "dailyWord", "weather", "nextEvent"};
    size_t requiredSeen = 0;
    for (JsonPairConst pair : home) {
      const char* key = pair.key().c_str();
      if (strcmp(key, "dailyMessage") == 0) {
        messagePresent = true;
      } else if (strcmp(key, "widgets") == 0) {
        widgetsPresent = true;
      } else {
        bool known = false;
        for (const char* req : requiredHome) known = known || strcmp(key, req) == 0;
        if (!known) {
          error = "unknown or missing home/sleep field";
          return false;
        }
        ++requiredSeen;
      }
    }
    if (requiredSeen != std::size(requiredHome) ||
        !(catalogArtwork ? exactKeys(sleep, artKeys) : exactKeys(sleep, sleepKeys))) {
      error = "unknown or missing home/sleep field";
      return false;
    }
  }
  Profile parsed;
  uint8_t id;
  if (!readIds(home["items"], kHomeItems, parsed.homeItems, HOME_ITEM_CAP, parsed.homeCount) ||
      !home["dailyWord"].is<bool>() || !home["nextEvent"].is<bool>() || !home["weather"].is<const char*>() ||
      !lookup(kWeather, home["weather"].as<const char*>(), id)) {
    error = "invalid home settings";
    return false;
  }
  if (messagePresent) {
    const auto message = home["dailyMessage"];
    if (!message.is<uint8_t>() || !DailyMessage::validCode(message.as<uint8_t>())) {
      error = "invalid daily message";
      return false;
    }
    parsed.dailyMessage = message.as<uint8_t>();
  }
  if (widgetsPresent) {
    const auto widgetsValue = home["widgets"];
    if (!widgetsValue.is<JsonArrayConst>()) {
      error = "invalid home widgets";
      return false;
    }
    const auto array = widgetsValue.as<JsonArrayConst>();
    if (array.size() > HOME_WIDGET_CAP) {
      error = "invalid home widgets";
      return false;
    }
    parsed.homeWidgetCount = 0;
    for (JsonVariantConst item : array) {
      uint8_t widgetId;
      if (!item.is<const char*>() || !lookup(kHomeWidgets, item.as<const char*>(), widgetId)) {
        error = "invalid home widgets";
        return false;
      }
      parsed.homeWidgets[parsed.homeWidgetCount++] = static_cast<HomeWidget>(widgetId);
    }
  }
  parsed.dailyWord = home["dailyWord"].as<bool>();
  parsed.nextEvent = home["nextEvent"].as<bool>();
  parsed.weather = static_cast<WeatherPanel>(id);
  if (!sleep["mode"].is<const char*>() || !lookup(kSleepModes, sleep["mode"].as<const char*>(), id) ||
      !readIds(sleep["sections"], kSleepSections, parsed.sleepSections, SLEEP_SECTION_CAP, parsed.sleepCount)) {
    error = "invalid sleep settings";
    return false;
  }
  parsed.sleepMode = static_cast<SleepMode>(id);
  if (catalogArtwork) {
    error = "invalid sleep artwork selection";
    const auto selection = sleep["artwork"].as<JsonArrayConst>();
    if (selection.size() == 0 || selection.size() > SLEEP_ARTWORK_COUNT) return false;
    for (const auto value : selection) {
      if (!value.is<uint8_t>() || !parsed.sleepArtwork.insert(value.as<uint8_t>())) return false;
    }
  }
  if (!valid(parsed)) {
    error = "items and sections must be distinct and non-empty";
    return false;
  }
  if (hasDailyMessage) *hasDailyMessage = messagePresent;
  if (hasHomeWidgets) *hasHomeWidgets = widgetsPresent;
  out = parsed;
  return true;
}

size_t writeJson(const Profile& p, const uint32_t generation, const char* deviceId, char* out, const size_t cap) {
  if (!out || !cap || !valid(p)) return 0;
  JsonDocument doc;
  doc["schema"] = 1;
  doc["deviceID"] = deviceId ? deviceId : "";
  doc["generation"] = generation;
  auto home = doc["home"].to<JsonObject>();
  auto items = home["items"].to<JsonArray>();
  for (uint8_t i = 0; i < p.homeCount; ++i) items.add(nameOf(kHomeItems, static_cast<uint8_t>(p.homeItems[i])));
  home["dailyWord"] = p.dailyWord;
  home["dailyMessage"] = p.dailyMessage;
  if (p.homeWidgetCount > 0) {
    auto widgets = home["widgets"].to<JsonArray>();
    for (uint8_t i = 0; i < p.homeWidgetCount; ++i)
      widgets.add(nameOf(kHomeWidgets, static_cast<uint8_t>(p.homeWidgets[i])));
  }
  home["weather"] = nameOf(kWeather, static_cast<uint8_t>(p.weather));
  home["nextEvent"] = p.nextEvent;
  auto sleep = doc["sleep"].to<JsonObject>();
  sleep["mode"] = nameOf(kSleepModes, static_cast<uint8_t>(p.sleepMode));
  auto sections = sleep["sections"].to<JsonArray>();
  for (uint8_t i = 0; i < p.sleepCount; ++i)
    sections.add(nameOf(kSleepSections, static_cast<uint8_t>(p.sleepSections[i])));
  if (p.sleepArtwork.count()) {
    auto artwork = sleep["artwork"].to<JsonArray>();
    for (uint8_t id = 0; id < SLEEP_ARTWORK_COUNT; ++id)
      if (p.sleepArtwork.contains(id)) artwork.add(id);
  }
  auto caps = doc["capabilities"].to<JsonObject>();
  caps["dailyMessage"] = true;
  auto widgetIds = caps["homeWidgets"].to<JsonArray>();
  for (const auto& name : kHomeWidgets) widgetIds.add(name.text);
  caps["maxHomeWidgets"] = HOME_WIDGET_CAP;
  caps["sleepArtwork"] = SLEEP_ARTWORK_COUNT;
  auto homeIds = caps["homeItems"].to<JsonArray>();
  for (const auto& name : kHomeItems)
    if (!retiredHomeItem(name.value)) homeIds.add(name.text);
  caps["maxHomeItems"] = HOME_ITEM_CAP;
  auto weather = caps["weather"].to<JsonArray>();
  for (const auto& name : kWeather) weather.add(name.text);
  auto modes = caps["sleepModes"].to<JsonArray>();
  for (const auto& name : kSleepModes) modes.add(name.text);
  auto sleepIds = caps["sleepSections"].to<JsonArray>();
  for (const auto& name : kSleepSections) sleepIds.add(name.text);
  const size_t needed = measureJson(doc);
  if (needed + 1 > cap) return 0;
  return serializeJson(doc, out, cap);
}

}  // namespace PocketDaily::DailyProfile
