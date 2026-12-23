#pragma once

#include <cstddef>

struct HalFile {
  explicit operator bool() const { return false; }
  bool isDirectory() const { return false; }
  HalFile openNextFile() { return {}; }
  void getName(char* out, size_t cap) {
    if (out && cap) out[0] = '\0';
  }
  void close() {}
};

// Host stub: removeBookFile() deletes through the HAL before clearing caches.
struct HalStorageStub {
  bool remove(const char*) { return true; }
  HalFile open(const char*) { return {}; }
};
inline HalStorageStub Storage;
