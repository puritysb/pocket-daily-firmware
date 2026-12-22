#include "ReadingLog.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace PocketDaily::ReadingLog {
namespace {
struct Days {
  uint32_t day[7]{};
  uint32_t seconds[7]{};
};
constexpr const char* totalsPath = "/.crosspoint/reading-days.bin";
uint32_t localDay(time_t epoch) {
  struct tm local{};
  if (epoch < 1700000000 || !localtime_r(&epoch, &local)) return 0;
  const uint32_t year = 1899 + local.tm_year;
  return year * 365 + year / 4 - year / 100 + year / 400 + local.tm_yday;
}
Days loadDays() {
  Days days;
  auto file = Storage.open(totalsPath);
  if (!file || file.size() != sizeof(days) ||
      file.read(reinterpret_cast<uint8_t*>(&days), sizeof(days)) != sizeof(days))
    return {};
  return days;
}
void addSeconds(Days& days, uint32_t day, uint32_t seconds) {
  if (!day) return;
  const auto slot = day % 7;
  if (days.day[slot] != day) days.seconds[slot] = 0;
  days.day[slot] = day;
  days.seconds[slot] = std::min<uint32_t>(86400, days.seconds[slot] + seconds);
}
void updateDays(uint32_t start, uint32_t end) {
  auto days = loadDays();
  const auto first = localDay(start), last = localDay(end);
  time_t epoch = end;
  struct tm local{};
  if (!localtime_r(&epoch, &local)) return;
  const uint32_t split =
      first == last ? end : std::max<uint32_t>(start, end - local.tm_hour * 3600 - local.tm_min * 60 - local.tm_sec);
  addSeconds(days, first, split - start);
  addSeconds(days, last, end - split);
  HalFile f;
  if (!Storage.openFileForWrite("TIME", totalsPath, f) ||
      f.write(reinterpret_cast<const uint8_t*>(&days), sizeof(days)) != sizeof(days))
    LOG_ERR("TIME", "Cannot save daily totals");
}
}  // namespace
Summary summary() {
  const auto today = localDay(time(nullptr));
  const auto days = loadDays();
  Summary result;
  for (int i = 0; i < 7; ++i) {
    if (days.day[i] > today || today - days.day[i] >= 7 || days.seconds[i] > 86400) continue;
    if (days.day[i] == today) result.today = days.seconds[i];
    result.week += days.seconds[i];
  }
  return result;
}
void flush(Interval& interval, uint32_t now, const char* title) {
  const auto start = interval.start;
  const auto end = interval.until(now);
  interval = {};
  if (!start || end <= start || end - start < 3 || end - start > 420) return;
  char row[160];
  const int prefix =
      snprintf(row, sizeof(row), "%lu\t%lu\t", static_cast<unsigned long>(start), static_cast<unsigned long>(end));
  size_t n = 0;
  while (n < 120 && title[n]) ++n;
  while (n && (static_cast<unsigned char>(title[n]) & 0xc0) == 0x80) --n;
  for (size_t i = 0; i < n; ++i) row[prefix + i] = static_cast<unsigned char>(title[i]) < 32 ? ' ' : title[i];
  if (!n) row[prefix + n++] = '-';
  row[prefix + n++] = '\n';
  const size_t bytes = prefix + n;
  auto file = Storage.open(path, O_RDWR | O_CREAT | O_AT_END);
  if (!file) {
    LOG_ERR("TIME", "Cannot open reading log");
    return;
  }
  if (file.size() + bytes > maxSize) {
    file.close();
    constexpr const char* older = "/.crosspoint/reading-time.previous.tsv";
    if (Storage.exists(older) && !Storage.remove(older)) return;
    if (!Storage.rename(path, older)) return;
    file = Storage.open(path, O_RDWR | O_CREAT | O_AT_END);
  }
  if (!file || file.write(reinterpret_cast<const uint8_t*>(row), bytes) != bytes)
    LOG_ERR("TIME", "Cannot append reading time");
  else
    updateDays(start, end);
}
}  // namespace PocketDaily::ReadingLog
