#include "ShelfCover.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <Logging.h>
#include <Memory.h>

#include <cstring>

#include "RecentBooksStore.h"
#include "pocket_daily/home/HomeInputs.h"

namespace PocketDaily::Home {
namespace {
// Stable while Home or Sync is active. No directory walks or EPUB parsing
// in rendering, layout reads, or HTTP cover chunk requests.
std::unique_ptr<RecentBook> suggestion;

bool firstBook(const char* directory, RecentBook& result) {
  auto root = Storage.open(directory, O_RDONLY);
  if (!root || !root.isDirectory()) return false;
  // Reuse the bounded path allocation for each filename, off the task stack.
  result.path.resize(RECENT_PATH_BYTES);
  const auto prefix = strlen(directory);
  memcpy(result.path.data(), directory, prefix);
  auto* name = result.path.data() + prefix;
  const auto capacity = RECENT_PATH_BYTES - prefix;
  for (int remaining = 64; remaining > 0; --remaining) {
    auto entry = root.openNextFile();
    if (!entry) break;
    if (entry.isDirectory() || !entry.size()) continue;
    const auto length = entry.getName(name, capacity);
    if (length <= 5 || length >= capacity - 1 || name[0] == '.' || strchr(name, '/') || strchr(name, '\\')) continue;
    if (strcasecmp(name + length - 5, ".epub") != 0) continue;
    result.path.resize(prefix + length);
    result.title.assign(result.path, prefix, length - 5);
    return true;
  }
  return false;
}
}  // namespace

void prepareLibrarySuggestion() {
  suggestion.reset();
  if (!RECENT_BOOKS.getBooks().empty()) return;
  // A single bounded book record (path/title <=255 bytes each) must outlive
  // the activity's onEnter and be available to the preview/cover endpoints.
  auto book = makeUniqueNoThrow<RecentBook>();
  if (!book) {
    LOG_ERR("HOME", "No memory for library suggestion");
    return;
  }
  if (!firstBook("/", *book) && !firstBook("/Books/", *book)) return;
  // Same transient parser as Library, one file only, before Wi-Fi starts.
  auto epub = makeUniqueNoThrow<Epub>(book->path, "/.crosspoint");
  if (epub) {
    HalSystem::feedWatchdogIfRegistered();
    if (epub->generateThumbBmpFromSource(HOME_THUMB_HEIGHT) || epub->generateThumbBmpFromSource(SHELF_THUMB_HEIGHT))
      book->coverBmpPath = epub->getThumbBmpPath();
    HalSystem::feedWatchdogIfRegistered();
  } else {
    LOG_ERR("HOME", "No memory for suggestion cover");
  }
  suggestion = std::move(book);
}

const RecentBook* librarySuggestion() { return suggestion.get(); }
}  // namespace PocketDaily::Home
