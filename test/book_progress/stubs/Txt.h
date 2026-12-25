#pragma once
#include <string>

class Txt {
 public:
  Txt(std::string, std::string root) : root(std::move(root)) {}
  std::string getCachePath() const { return root + "/txt_1"; }

 private:
  std::string root;
};
