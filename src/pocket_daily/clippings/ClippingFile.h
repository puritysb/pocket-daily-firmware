#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "ClippingStore.h"

namespace ClippingFile {

inline constexpr const char* kDirPath = "/clippings";
inline constexpr const char* kFilePath = "/clippings/highlights.jsonl";
inline constexpr size_t kMaxLineBytes = 2048;

// Appends a clipping to `/clippings/highlights.jsonl`. If an entry with the same
// ID already exists, returns true without duplicating it.
bool append(const ClippingEntry& entry);
std::string latestText();

// Loads up to `maxEntries` valid clippings from disk.
bool loadAll(std::vector<ClippingEntry>& out, size_t maxEntries = 256);

// Stream a bounded window for the reader without retaining other books.
bool loadBook(const std::string& path, size_t skip, size_t limit, std::vector<ClippingEntry>& entries, bool& more);

// Removes the clipping with `id` (rewrites atomically via a temp file).
// Returns true if the entry was found and removed.
bool removeById(const std::string& id);

}  // namespace ClippingFile
