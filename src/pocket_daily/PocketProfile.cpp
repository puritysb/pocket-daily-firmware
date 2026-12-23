#include "PocketProfile.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "ContentChecksum.h"
#include "daily_message.h"

namespace PocketDaily::DailyProfile {
namespace {
template <typename T>
bool distinctKnown(const T* values, uint8_t count, uint8_t cap, uint8_t maxValue) {
  if (count == 0 || count > cap) return false;
  for (uint8_t i = 0; i < count; ++i) {
    const auto v = static_cast<uint8_t>(values[i]);
    if (v < 1 || v > maxValue) return false;
    for (uint8_t j = 0; j < i; ++j)
      if (values[j] == values[i]) return false;
  }
  return true;
}

uint32_t u32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
void put32(uint8_t* p, uint32_t n) {
  for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(n >> (8 * i));
}
uint32_t crc32(const uint8_t* bytes, size_t size) { return ~Content::contentCrcUpdate(0xFFFFFFFFu, bytes, size); }
}  // namespace

bool SleepArtworkSelection::contains(const uint8_t id) const {
  return id < SLEEP_ARTWORK_COUNT && (bits[id / 8] & (1u << (id % 8)));
}

bool SleepArtworkSelection::insert(const uint8_t id) {
  if (id >= SLEEP_ARTWORK_COUNT || contains(id)) return false;
  bits[id / 8] |= static_cast<uint8_t>(1u << (id % 8));
  return true;
}

uint8_t SleepArtworkSelection::count() const {
  uint8_t total = 0;
  for (auto byte : bits) total += std::popcount(byte);
  return total;
}

uint8_t SleepArtworkSelection::at(uint8_t rank) const {
  for (uint8_t id = 0; id < SLEEP_ARTWORK_COUNT; ++id) {
    if (!contains(id)) continue;
    if (rank == 0) return id;
    --rank;
  }
  return NO_SLEEP_ARTWORK;
}

namespace {
SleepArtworkSelection visibleArtwork(const Profile& profile) {
  if (profile.sleepMode != SleepMode::Brief) return {};

  const bool legacy = profile.sleepCount && isSleepArtwork(profile.sleepSections[0]);
  auto stored = profile.sleepArtwork;
  if (legacy) {
    for (uint8_t i = 0; i < profile.sleepCount && i < SLEEP_SECTION_CAP; ++i) {
      stored.insert(static_cast<uint8_t>(profile.sleepSections[i]) - static_cast<uint8_t>(SleepSection::Woodcut));
    }
  }

  // Keep the original IDs readable in saved profiles. Skip artwork printed
  // with a sample date or time, and show Woodcut for a fully retired selection.
  constexpr uint8_t retired[] = {1, 2, 3, 19, 44};
  const bool hasArtwork = stored.count() > 0;
  for (auto id : retired) stored.bits[id / 8] &= static_cast<uint8_t>(~(1u << (id % 8)));
  if (hasArtwork && !stored.count()) stored.insert(0);
  return stored;
}
}  // namespace

uint8_t Profile::sleepArtworkCount() const { return visibleArtwork(*this).count(); }

uint8_t Profile::sleepArtworkAt(const uint8_t rank) const { return visibleArtwork(*this).at(rank); }

bool Profile::shows(const HomeItem item) const {
  for (uint8_t i = 0; i < homeCount; ++i)
    if (homeItems[i] == item) return true;
  return false;
}

bool Profile::showsWidget(const HomeWidget widget) const {
  for (uint8_t i = 0; i < homeWidgetCount && i < HOME_WIDGET_CAP; ++i)
    if (homeWidgets[i] == widget) return true;
  return false;
}

HomeWidget Profile::widgetAtRow(int row) const {
  if (row < 0 || row >= HOME_WIDGET_MAX_ID) return {};
  if (row < homeWidgetCount) return homeWidgets[row];
  row -= homeWidgetCount;
  for (uint8_t i = 1; i <= HOME_WIDGET_MAX_ID; ++i) {
    const auto widget = static_cast<HomeWidget>(i);
    if (!showsWidget(widget) && row-- == 0) return widget;
  }
  return {};
}

bool Profile::editWidget(int row, int direction) {
  const auto widget = widgetAtRow(row);
  if (widget == HomeWidget{}) return false;
  if (direction) {
    if ((direction != 1 && direction != -1) || row >= homeWidgetCount || row + direction < 0 ||
        row + direction >= homeWidgetCount)
      return false;
    homeWidgets[row] = homeWidgets[row + direction];
    homeWidgets[row + direction] = widget;
  } else if (row < homeWidgetCount) {
    if (homeWidgetCount == 1) return false;
    for (int i = row; i + 1 < homeWidgetCount; ++i) homeWidgets[i] = homeWidgets[i + 1];
    homeWidgets[--homeWidgetCount] = {};
  } else {
    if (homeWidgetCount >= HOME_WIDGET_CAP) return false;
    homeWidgets[homeWidgetCount++] = widget;
  }
  return true;
}

bool Profile::showsLargeClock() const {
  if (usesCustomWidgets()) return showsWidget(HomeWidget::Clock);
  return shows(HomeItem::ReadingDashboard) || shows(HomeItem::ClockCompact) || deskClock();
}

bool Profile::usesRecentBooks() const {
  if (usesCustomWidgets() && showsWidget(HomeWidget::Book)) return true;
  for (uint8_t i = 0; i < homeCount; ++i)
    if (DailyProfile::usesRecentBooks(homeItems[i])) return true;
  return false;
}

bool Profile::sleeps(const SleepSection section) const {
  for (uint8_t i = 0; i < sleepCount; ++i)
    if (sleepSections[i] == section) return true;
  return false;
}

Profile defaults() {
  Profile p;
  p.homeItems[0] = HomeItem::ReadingDashboard;
  p.homeCount = 1;
  p.sleepSections[0] = SleepSection::Reading;
  p.sleepCount = 1;
  return p;
}

bool operator==(const Profile& a, const Profile& b) {
  if (a.homeCount != b.homeCount || a.homeWidgetCount != b.homeWidgetCount || a.sleepCount != b.sleepCount ||
      a.dailyWord != b.dailyWord || a.dailyMessage != b.dailyMessage || a.weather != b.weather ||
      a.nextEvent != b.nextEvent || a.sleepMode != b.sleepMode || a.sleepArtwork != b.sleepArtwork)
    return false;
  for (uint8_t i = 0; i < a.homeCount && i < HOME_ITEM_CAP; ++i)
    if (a.homeItems[i] != b.homeItems[i]) return false;
  for (uint8_t i = 0; i < a.homeWidgetCount && i < HOME_WIDGET_CAP; ++i)
    if (a.homeWidgets[i] != b.homeWidgets[i]) return false;
  for (uint8_t i = 0; i < a.sleepCount && i < SLEEP_SECTION_CAP; ++i)
    if (a.sleepSections[i] != b.sleepSections[i]) return false;
  return true;
}

bool valid(const Profile& p) {
  if (!DailyMessage::validCode(p.dailyMessage)) return false;
  if (!distinctKnown(p.homeItems, p.homeCount, HOME_ITEM_CAP, HOME_ITEM_MAX_ID)) return false;
  if (p.homeWidgetCount > 0 && !distinctKnown(p.homeWidgets, p.homeWidgetCount, HOME_WIDGET_CAP, HOME_WIDGET_MAX_ID))
    return false;
  if (!distinctKnown(p.sleepSections, p.sleepCount, SLEEP_SECTION_CAP, SLEEP_SECTION_MAX_ID)) return false;
  const bool legacyArtwork = p.sleepMode == SleepMode::Brief && isSleepArtwork(p.sleepSections[0]);
  for (uint8_t i = 0; i < p.sleepCount; ++i)
    if (isSleepArtwork(p.sleepSections[i]) != legacyArtwork) return false;
  if (p.sleepArtwork.count() &&
      (p.sleepMode != SleepMode::Brief || p.sleepCount != 1 || p.sleepSections[0] != SleepSection::Reading))
    return false;
  unsigned clockPages = 0;
  unsigned readingPages = 0;
  for (uint8_t i = 0; i < p.homeCount; ++i)
    if (isReading(p.homeItems[i])) ++readingPages;
  for (uint8_t i = 0; i < p.homeCount; ++i)
    if (isDeskClock(p.homeItems[i])) ++clockPages;
  const bool validCompactClock =
      !p.shows(HomeItem::ClockCompact) || (readingPages == 1 && !p.shows(HomeItem::ReadingDashboard));
  return clockPages <= 1 && readingPages <= 1 && validCompactClock && static_cast<uint8_t>(p.weather) <= 2 &&
         static_cast<uint8_t>(p.sleepMode) <= 1;
}

bool encodeRecord(const Profile& p, const uint32_t generation, uint8_t (&bytes)[RECORD_BYTES]) {
  if (generation == 0 || !valid(p)) return false;
  memset(bytes, 0, RECORD_BYTES);
  memcpy(bytes, "PDP1", 4);
  put32(bytes + 4, generation);
  const bool catalogArtwork = p.sleepArtwork.count() > 0;
  // PDP1 version 2 reuses bytes 18..27 for the catalog selection.
  // Version 3 stores the message in flags bits 2–6. A zero sleep count
  // identifies artwork, as normal profiles always have at least one section.
  bytes[8] = p.dailyMessage ? 3 : (catalogArtwork ? 2 : 1);
  bytes[9] = p.homeCount;
  for (uint8_t i = 0; i < p.homeCount; ++i) bytes[10 + i] = static_cast<uint8_t>(p.homeItems[i]);
  bytes[14] = static_cast<uint8_t>((p.dailyWord ? 1 : 0) | (p.nextEvent ? 2 : 0) | (p.dailyMessage << 2));
  bytes[15] = static_cast<uint8_t>(p.weather);
  bytes[16] = static_cast<uint8_t>(p.sleepMode);
  if (catalogArtwork) {
    std::copy(p.sleepArtwork.bits.begin(), p.sleepArtwork.bits.end(), bytes + 18);
  } else {
    bytes[17] = p.sleepCount;
    for (uint8_t i = 0; i < p.sleepCount; ++i) bytes[18 + i] = static_cast<uint8_t>(p.sleepSections[i]);
  }
  put32(bytes + 28, crc32(bytes, 28));
  return true;
}

bool decodeRecord(const uint8_t* bytes, const size_t size, Profile& profile, uint32_t& generation) {
  if (!bytes || size != RECORD_BYTES || memcmp(bytes, "PDP1", 4) != 0 || (bytes[8] < 1 || bytes[8] > 3) ||
      u32(bytes + 28) != crc32(bytes, 28))
    return false;
  Profile p;
  p.homeCount = bytes[9];
  p.sleepCount = bytes[17];
  const bool hasMessage = bytes[8] == 3;
  if (p.homeCount > HOME_ITEM_CAP || p.sleepCount > SLEEP_SECTION_CAP) return false;
  p.dailyMessage = hasMessage ? bytes[14] >> 2 : 0;
  for (uint8_t i = 0; i < p.homeCount; ++i) p.homeItems[i] = static_cast<HomeItem>(bytes[10 + i]);
  p.dailyWord = (bytes[14] & 1) != 0;
  p.nextEvent = (bytes[14] & 2) != 0;
  p.weather = static_cast<WeatherPanel>(bytes[15]);
  p.sleepMode = static_cast<SleepMode>(bytes[16]);
  if (bytes[8] == 2 || (hasMessage && p.sleepCount == 0)) {
    p.sleepCount = 1;
    p.sleepSections[0] = SleepSection::Reading;
    std::copy_n(bytes + 18, p.sleepArtwork.bits.size(), p.sleepArtwork.bits.begin());
  } else {
    for (uint8_t i = 0; i < p.sleepCount; ++i) p.sleepSections[i] = static_cast<SleepSection>(bytes[18 + i]);
  }
  // Canonical form: unused bytes stay zero, so a record has one encoding.
  uint8_t canonical[RECORD_BYTES];
  const uint32_t gen = u32(bytes + 4);
  if (!valid(p) || !encodeRecord(p, gen, canonical) || memcmp(canonical, bytes, RECORD_BYTES) != 0) return false;
  profile = p;
  generation = gen;
  return true;
}

bool encodeWidgetRecord(const Profile& p, const uint32_t generation, uint8_t (&bytes)[WIDGET_RECORD_BYTES]) {
  if (generation == 0 || !valid(p)) return false;
  memset(bytes, 0, WIDGET_RECORD_BYTES);
  memcpy(bytes, "PDPW", 4);
  put32(bytes + 4, generation);
  bytes[8] = p.homeWidgetCount;
  for (uint8_t i = 0; i < p.homeWidgetCount && i < HOME_WIDGET_CAP; ++i)
    bytes[9 + i] = static_cast<uint8_t>(p.homeWidgets[i]);
  put32(bytes + 16, crc32(bytes, 16));
  return true;
}

bool decodeWidgetRecord(const uint8_t* bytes, const size_t size, HomeWidget (&widgets)[HOME_WIDGET_CAP], uint8_t& count,
                        uint32_t& generation) {
  if (!bytes || size != WIDGET_RECORD_BYTES || memcmp(bytes, "PDPW", 4) != 0 || u32(bytes + 16) != crc32(bytes, 16))
    return false;
  const uint32_t gen = u32(bytes + 4);
  const uint8_t n = bytes[8];
  if (gen == 0 || n > HOME_WIDGET_CAP) return false;
  HomeWidget parsed[HOME_WIDGET_CAP]{};
  for (uint8_t i = 0; i < n; ++i) parsed[i] = static_cast<HomeWidget>(bytes[9 + i]);
  for (uint8_t i = n; i < HOME_WIDGET_CAP; ++i)
    if (bytes[9 + i] != 0) return false;
  if (bytes[13] != 0 || bytes[14] != 0 || bytes[15] != 0) return false;
  if (n > 0 && !distinctKnown(parsed, n, HOME_WIDGET_CAP, HOME_WIDGET_MAX_ID)) return false;
  for (uint8_t i = 0; i < HOME_WIDGET_CAP; ++i) widgets[i] = parsed[i];
  count = n;
  generation = gen;
  return true;
}
}  // namespace PocketDaily::DailyProfile
