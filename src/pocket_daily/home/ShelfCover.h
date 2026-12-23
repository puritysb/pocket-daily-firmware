#pragma once
#include <cstdint>
#include <string>

#include "SyncCoverCache.h"
class Epub;
class GfxRenderer;
struct RecentBook;
namespace PocketDaily::Home {
// Fallbacks for books whose source is unavailable.
inline constexpr int SHELF_THUMB_HEIGHT = 192;
inline constexpr int HOME_THUMB_HEIGHT = 576;

// One cold library suggestion, never part of the user's reading history.
void prepareLibrarySuggestion(bool sync = false);
// Returns packed final dimensions, or zero for an unavailable source.
uint32_t drawSyncCover(const GfxRenderer& renderer, uint32_t key, int x, int y, int width, int height,
                       SyncCover::Stats& stats);
const RecentBook* librarySuggestion();

// Fresh covers are keyed by the final drawable box, excluding any frame.
std::string prepareFittedCover(const std::string& book, int width, int height, Epub* loaded = nullptr);
// Cached cover for this box, or empty. Never opens the book.
std::string cachedFittedCover(const std::string& book, int width, int height);
std::string panelCoverPath(const std::string& book);
void preparePanelCover(const std::string& book, Epub* loaded = nullptr);
}  // namespace PocketDaily::Home
