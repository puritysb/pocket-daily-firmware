#pragma once

namespace PocketDaily::Home {
// The library and Pocket Daily share the same on-disk EPUB thumbnail.
inline constexpr int SHELF_THUMB_HEIGHT = 192;
// Convert at display scale before monochrome dithering. The grid keeps its small thumbnail.
inline constexpr int HOME_THUMB_HEIGHT = 576;
}  // namespace PocketDaily::Home

struct RecentBook;
namespace PocketDaily::Home {
// One cold library suggestion, never part of the user's reading history.
void prepareLibrarySuggestion();
const RecentBook* librarySuggestion();
}  // namespace PocketDaily::Home
