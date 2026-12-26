#pragma once
#include <string_view>

// BCP 47 script subtags override language defaults (for example pa-Arab).
inline const char* scriptFamily(std::string_view tag) {
  struct Entry {
    std::string_view script, languages;
    const char* family;
  };
  static constexpr Entry entries[] = {{"deva", "hi mr ne sa hin mar nep san", "PocketDevanagari"},
                                      {"beng", "bn as ben asm", "PocketBengali"},
                                      {"guru", "pa pan", "PocketGurmukhi"},
                                      {"gujr", "gu guj", "PocketGujarati"},
                                      {"orya", "or ori", "PocketOriya"},
                                      {"taml", "ta tam", "PocketTamil"},
                                      {"telu", "te tel", "PocketTelugu"},
                                      {"knda", "kn kan", "PocketKannada"},
                                      {"mlym", "ml mal", "PocketMalayalam"},
                                      {"sinh", "si sin", "PocketSinhala"},
                                      {"thai", "th tha", "PocketThai"},
                                      {"arab", "ar ara fa fas per ur urd ps pus", "PocketArabic"}};
  const auto first = tag.find_first_of("-_");
  auto key = tag.substr(0, first);
  if (first != tag.npos) {
    tag.remove_prefix(first + 1);
    auto script = tag.substr(0, tag.find_first_of("-_"));
    if (script.size() == 4) key = script;
  }
  char lower[4];
  if (key.size() < 2 || key.size() > sizeof(lower)) return nullptr;
  for (size_t i = 0; i < sizeof(lower); ++i) {
    if (i == key.size()) break;
    lower[i] = key[i] >= 'A' && key[i] <= 'Z' ? key[i] + 32 : key[i];
  }
  key = {lower, key.size()};
  for (auto& entry : entries) {
    if (key.size() == 4) {
      if (entry.script == key) return entry.family;
      continue;
    }
    auto list = entry.languages;
    while (!list.empty()) {
      auto end = list.find(' ');
      if (list.substr(0, end) == key) return entry.family;
      if (end == list.npos) break;
      list.remove_prefix(end + 1);
    }
  }
  return nullptr;
}
