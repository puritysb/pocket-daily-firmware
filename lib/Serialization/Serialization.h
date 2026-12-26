#pragma once
#include <HalStorage.h>

#include <iostream>
#include <limits>
#include <utility>

namespace serialization {
template <typename T>
void writePod(std::ostream& os, const T& value) {
  os.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

template <typename T>
void writePod(HalFile& file, const T& value) {
  file.write(reinterpret_cast<const uint8_t*>(&value), sizeof(T));
}

template <typename T>
bool tryWritePod(HalFile& file, const T& value) {
  return file.write(reinterpret_cast<const uint8_t*>(&value), sizeof(T)) == sizeof(T);
}

template <typename T>
void readPod(std::istream& is, T& value) {
  is.read(reinterpret_cast<char*>(&value), sizeof(T));
}

template <typename T>
void readPod(HalFile& file, T& value) {
  file.read(reinterpret_cast<uint8_t*>(&value), sizeof(T));
}

template <typename T>
bool tryReadPod(HalFile& file, T& value) {
  return file.read(reinterpret_cast<uint8_t*>(&value), sizeof(T)) == sizeof(T);
}

// Keep the wire order explicit and stop at the first short transfer.
template <typename... T>
bool tryReadPods(HalFile& file, T&... fields) {
  return (tryReadPod(file, fields) && ...);
}

template <typename... T>
bool tryWritePods(HalFile& file, const T&... fields) {
  return (tryWritePod(file, fields) && ...);
}

inline void writeString(std::ostream& os, const std::string& s) {
  const uint32_t len = s.size();
  writePod(os, len);
  os.write(s.data(), len);
}

inline void writeString(HalFile& file, const std::string& s) {
  const uint32_t len = s.size();
  writePod(file, len);
  file.write(reinterpret_cast<const uint8_t*>(s.data()), len);
}

inline bool tryWriteString(HalFile& file, const std::string& s) {
  const uint32_t len = s.size();
  return tryWritePod(file, len) && (len == 0 || file.write(reinterpret_cast<const uint8_t*>(s.data()), len) == len);
}

inline void readString(std::istream& is, std::string& s) {
  uint32_t len = 0;
  readPod(is, len);
  if (!is || len > s.max_size() || !std::in_range<std::streamsize>(len)) {
    s.clear();
    is.setstate(std::ios::failbit);
    return;
  }
  s.resize(len);
  if (len && !is.read(s.data(), len)) s.clear();
}

inline bool tryReadString(HalFile& file, std::string& s, const size_t maxLength) {
  uint32_t len = 0;
  if (!tryReadPod(file, len)) return false;
  if (len == 0) {
    s.clear();
    return true;
  }
  const int remaining = file.available();
  if (static_cast<size_t>(len) > maxLength || static_cast<size_t>(len) > s.max_size() ||
      len > static_cast<uint32_t>(std::numeric_limits<int>::max()) || remaining < 0 ||
      len > static_cast<uint32_t>(remaining)) {
    return false;
  }
  s.resize(len);
  if (static_cast<size_t>(file.read(s.data(), len)) == len) return true;
  s.clear();
  return false;
}

inline void readString(HalFile& file, std::string& s) {
  if (!tryReadString(file, s, s.max_size())) s.clear();
}
}  // namespace serialization
