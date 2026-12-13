#pragma once

#include <cstdint>

// ESP.restart() with an RTC_NOINIT flag that survives the reboot, so setup()
// skips the boot splash and routes straight to a destination. Used to clear
// heap fragmentation accumulated during a wifi session. The live frontlight
// state rides along in the restart record, so setup restores it independently
// of the Restore Light on Wake preference.

// Records the target and live frontlight state before the caller restarts the device.
void armSilentReboot(uint32_t target);

void silentRestart();  // home screen
void silentRestartToPreviewBook(uint32_t key);
void silentRestartToReader();  // currently-open EPUB (APP_STATE.openEpubPath)
void silentRestartToClockWifi();
void silentRestartToSettings();  // settings screen

// Reboots immediately after an activity releases exclusive raw storage. The
// RTC target ensures setup() lands on Home instead of resuming a reader.
void restartToHomeAfterStorageHandoff();
void silentRestartToPocketDaily();
void silentRestartToPocketNearbySync();
