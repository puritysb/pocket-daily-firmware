#pragma once

#include <cstdint>

#include "DevBootReturn.h"

class GfxRenderer;

namespace PocketDaily::Boot {

// Pocket-owned silent-reboot targets appended after upstream's HOME(0) and
// READER(1); main.cpp's routing reads these alongside its own. The RTC_NOINIT
// words stay defined in main.cpp next to upstream's silent-reboot state.
inline constexpr uint32_t kRebootTargetPocketDaily = 2;
inline constexpr uint32_t kRebootTargetPocketNearbySync = 3;
// Widest legal target for setup()'s read-and-clear bound check.
inline constexpr uint32_t kRebootTargetMax = kRebootTargetPocketNearbySync;

// Wire the host-owned globals the boot hooks need: the renderer the restart
// popup and the preview capture draw through, and upstream's deep-sleep latch
// (a committed sleep supersedes any heap-defrag reboot). Call once in setup().
void begin(GfxRenderer& renderer, const bool& deepSleepInProgress);

// Embedded PocketSansJP subset to the SD font store, revision-gated.
void installKoreanFont();
void installJapaneseFont();

// Boot-time init split in two to preserve ordering: the net-health ring
// starts before settings load; persisted Pocket state loads after them.
void beginNetHealth();
void loadPersistedState(bool isX3);

// Quick-resume wake: over the restored sleep frame, replace the bottom status
// line with one full-width band (power glyph, progress dots, "Waking up") so
// the user sees the reader starting and no half-covered text remains.
void paintWakeCue(GfxRenderer& renderer, bool isX3);

// Dev builds only: read and remove the one-shot mode marker before any radio
// attempt. Invalid/unremovable markers never trigger automatic connection.
DevBootReturn consumeDevBootReturn();

#ifdef ENABLE_DEV_REMOTE_FLASH
// USB bootstrap after an explicitly authorized developer install. Reuses the
// one-shot saved-network return; never carries or changes Wi-Fi credentials.
bool requestDevSyncSta();
// Explicit developer maintenance; only saved-network Sync or File Transfer.
bool requestDevStaReturn(DevBootReturn target);
#endif

}  // namespace PocketDaily::Boot

// silentRestartToPocketDaily() / silentRestartToPocketNearbySync() stay
// declared by upstream's SilentRestart.h; ProductBoot.cpp defines them so
// main.cpp keeps only upstream code and existing call sites are unchanged.
