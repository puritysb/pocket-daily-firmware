#pragma once
#include <cstdint>
#include <string>

class Xtc {
 public:
  Xtc(std::string, std::string root) : root(std::move(root)) {}
  std::string getCachePath() const { return root + "/xtc_1"; }
  bool load() { return true; }
  uint32_t getPageCount() const { return 10; }
  int calculateProgress(uint32_t page) const { return static_cast<int>((page + 1) * 10); }

 private:
  std::string root;
};
