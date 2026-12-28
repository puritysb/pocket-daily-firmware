#pragma once

#include <string>

// A book's cache folder is named after its path alone. The files here record which
// book the folder was made from, so a different book copied over the same name (for
// example with a card reader) does not inherit the old text layout and position.
namespace BookCacheIdentity {

// True when the cache was made from a different book than the one now at `path`.
// Reads only. A cache without a record is trusted: older firmware never wrote one.
bool isReplaced(const std::string& path, const std::string& cachePath);

// Read-only check for a device EPUB before the reader has opened it. Other formats return false.
bool isEpubReplaced(const std::string& path);

// Call before opening a book. Removes the cache of a replaced book, then records the
// current one. The same book copied again, with only a new date, keeps its cache.
// Returns true only when this call discarded a previous book's cache.
bool refresh(const std::string& path, const std::string& cachePath);

}  // namespace BookCacheIdentity
