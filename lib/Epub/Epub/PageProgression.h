#pragma once

#include <cstdint>
#include <string_view>

namespace PageProgression {
enum class Direction : uint8_t { Default, Ltr, Rtl };

constexpr bool letters(std::string_view value) {
  for (char c : value) {
    if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z')) return false;
  }
  return true;
}

constexpr bool matches(std::string_view value, std::string_view lower) {
  if (value.size() != lower.size()) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != lower[i]) return false;
  }
  return true;
}

// EPUB spine order takes precedence over the script and language. This
// controls reading gestures only, never paragraph bidi or glyph ordering.
constexpr bool rightToLeft(Direction order, std::string_view tag) {
  if (order != Direction::Default) return order == Direction::Rtl;
  const auto end = tag.find_first_of("-_");
  const auto language = tag.substr(0, end);
  if (language.size() < 2 || language.size() > 3 || !letters(language)) return false;
  if (end != std::string_view::npos) {
    tag.remove_prefix(end + 1);
    const auto script = tag.substr(0, tag.find_first_of("-_"));
    if (script.size() == 4 && letters(script)) {
      return matches(script, "arab") || matches(script, "hebr") || matches(script, "thaa") || matches(script, "syrc") ||
             matches(script, "nkoo") || matches(script, "adlm") || matches(script, "rohg");
    }
  }
  constexpr const char* codes[] = {"ar",  "ara", "he",  "iw", "heb", "fa", "fas", "per", "ur",  "urd", "yi",
                                   "yid", "ps",  "pus", "sd", "snd", "ug", "uig", "dv",  "div", "ckb"};
  for (const auto code : codes) {
    if (matches(language, code)) return true;
  }
  return false;
}
}  // namespace PageProgression
