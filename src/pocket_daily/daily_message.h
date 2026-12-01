#pragma once

#include <cstdint>

namespace PocketDaily::DailyMessage {

constexpr int MAX_CODE = 26;
constexpr bool validCode(int code) { return code >= 0 && code <= MAX_CODE; }

struct Message {
  const char* title = nullptr;
  const char* text = nullptr;
  const char* fallbackTitle = nullptr;
  const char* fallbackText = nullptr;
};

int32_t calendarDay(uint32_t date);
Message forDay(int code, int32_t day);

}  // namespace PocketDaily::DailyMessage
