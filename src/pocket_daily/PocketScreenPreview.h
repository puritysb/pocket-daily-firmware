#pragma once

namespace PocketDaily {

// A transient, exact copy of the Pocket Daily framebuffer captured before the
// clean-heap Nearby Sync restart. The companion reads it over the local link;
// it is removed when the reader returns to Pocket Daily.
inline constexpr char SCREEN_PREVIEW_PATH[] = "/.crosspoint/pocket-screen-preview.bmp";

// Reading pages are kept separate from dashboard frames and are available only
// in the Nearby Sync session explicitly started from the EPUB menu.
inline constexpr char READING_SHARE_PATH[] = "/.crosspoint/.pocket-reading-share.bmp";
inline constexpr char READING_SHARE_KIND[] = "reading";

constexpr const char* screenPreviewPath(const bool readingShare) {
  return readingShare ? READING_SHARE_PATH : SCREEN_PREVIEW_PATH;
}

bool isReadingShareSession();

}  // namespace PocketDaily
