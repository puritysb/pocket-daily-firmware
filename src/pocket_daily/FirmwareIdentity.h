#pragma once

#include <cstring>

#include "TextBuffer.h"

namespace PocketDaily::FirmwareIdentity {

// Product releases use pocket-v tags. The lineage lets the companion tell
// version series apart, because the numbers alone do not order them:
//   none: the old 1.6.6 / 1.7.0 public test images,
//   1:    1.0.0-beta.* and 1.0.0-dev-* built before the series was reset,
//   2:    the 0.x development series (docs/product-versioning.md); a later
//         real 1.0.0 stays in lineage 2 and is newer than everything above.
inline constexpr int LINEAGE = 2;
inline constexpr char CROSSPOINT_BASE[] = "2.1.0";
inline constexpr char CROSSPOINT_COMMIT[] = "67cd59b8ee37008f0d766fd36ee4be4cebf0fb50";

// What screens show (docs/product-versioning.md "Display"): only a release and
// a developer image are told apart, both marked as Pocket Daily so they never
// read as a stock CrossPoint version. The embedded version (updater comparison,
// /api/status, tag checks) is unchanged:
//   release   1.0.0                                          -> "Pocket 1.0.0"
//   developer 1.0.0-dev-<branch>-<commit>[-w<worktree>]       -> "Pocket 1.0.0 dev <commit>"
inline void displayVersion(const char* full, char* out, size_t cap) {
  if (!out || cap == 0) return;
  Text::Buffer label(out, cap);
  if (!full) return;
  label.append("Pocket ");
  const char* dev = strstr(full, "-dev-");
  if (!dev) {
    label.append(full);
    return;
  }
  label.append({full, static_cast<size_t>(dev - full)});
  label.append(" dev");
  const char* end = full + strlen(full);
  const char* last = strrchr(full, '-');
  // Drop the worktree fingerprint ("-w" + 8 hex) when present.
  if (last && last > dev + 4 && last[1] == 'w' && end - last == 10) end = last;
  const char* commit = end;
  while (commit > dev + 5 && commit[-1] != '-') --commit;
  if (commit <= dev + 5 || end - commit < 7) return;
  label.append(" ");
  label.append({commit, static_cast<size_t>(end - commit)});
}

}  // namespace PocketDaily::FirmwareIdentity
