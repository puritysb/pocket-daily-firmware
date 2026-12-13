#pragma once

#include <cstdint>
#include <string>

namespace KoreanTypography {
constexpr uint8_t languageDefault = 5;
inline bool matches(const std::string& lang) {
  if (lang.size() < 2 || (lang[0] != 'k' && lang[0] != 'K') || (lang[1] != 'o' && lang[1] != 'O')) return false;
  const size_t end = lang.size() > 2 && (lang[2] == 'r' || lang[2] == 'R') ? 3 : 2;
  return lang.size() == end || lang[end] == '-' || lang[end] == '_';
}
}  // namespace KoreanTypography
