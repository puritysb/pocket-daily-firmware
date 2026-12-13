#pragma once
#ifdef ENABLE_DEV_REMOTE_FLASH
#include <cstdio>

#include "LibraryTrial.h"
#include "ReaderWalk.h"

namespace PocketDaily::DevCapture {
// Only archive a terminal, isolated index failure. Do not turn an interrupted
// admission, failed preservation check or successful cleanup into a fresh run.
inline bool archivableFailure(uint32_t run, const LibraryEvidence& library, const WalkEvidence& result, uint32_t pages,
                              uint32_t step, uint32_t detail) {
  return run && library.run == run && library.phase == LibraryPhase::Failed && library.error == LibraryError::None &&
         library.flags == LIBRARY_FRAMES && library.opened == 1 && validWalkPages(pages) && library.pages == pages &&
         result.run == run && result.state == WalkState::BuildFailed && result.requested == pages &&
         result.captureReady == 1 && step != 0 && result.step == step && result.detail == detail;
}

// All paths are fixed by the firmware. The last file is the Library run
// marker. Even a failed rollback leaves this marker blocking new admissions.
inline bool archiveFrameMatches(uint32_t run, uint32_t owner, bool frame, bool marker) {
  return run && ((owner == run && frame && marker) || (!owner && !frame && !marker));
}

template <typename Store, size_t N>
bool archiveRecords(Store& storage, uint32_t run, const char* const (&files)[N], size_t first = 0) {
  if (first >= N) return false;
  char target[96];
  const auto destination = [&](const char* source) {
    const int n = snprintf(target, sizeof(target), "%s.%08lx.bak", source, static_cast<unsigned long>(run));
    return n > 0 && static_cast<size_t>(n) < sizeof(target);
  };
  for (size_t i = first; i < N; ++i) {
    const auto* path = files[i];
    if (!destination(path) || !storage.exists(path) || storage.exists(target)) return false;
  }
  for (size_t i = first; i < N; ++i) {
    if (destination(files[i]) && storage.rename(files[i], target)) continue;
    while (i > first) {
      --i;
      if (!destination(files[i]) || storage.exists(files[i]) || !storage.rename(target, files[i])) return false;
    }
    return false;
  }
  return true;
}
}  // namespace PocketDaily::DevCapture
#endif
