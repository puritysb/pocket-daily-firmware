#pragma once
// Only what loadBookProgress asks of the firmware Epub and its metadata cache.
#include <cstdint>
#include <string>

class Epub {
 public:
  Epub(std::string, std::string root) : root(std::move(root)) {}
  std::string getCachePath() const { return root + "/epub_1"; }

 private:
  std::string root;
};

struct BookMetadataCache {
  static bool readProgressSizes(const std::string&, uint16_t spine, uint32_t& before, uint32_t& through,
                                uint32_t& total) {
    before = spine * 100u;
    through = before + 100;
    total = 1000;
    return spine < 10;
  }
};
