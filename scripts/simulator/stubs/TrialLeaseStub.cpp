#include <cstdlib>

#include "pocket_daily/boot/TrialLease.h"
namespace PocketDaily::TrialLease {
void onBoot() {}
void beforeSleep() {}
void returnNow() {}
bool wantsSync() { return false; }
Surface requestedSurface() { return std::getenv("SIM_SURFACE") ? Surface::None : Surface::Sync; }
bool recordSurfaceMemory(uint32_t, uint32_t) { return false; }
void recordHttpMemory(bool, uint32_t, uint32_t) {}
bool active() { return false; }
const Record* runningTrial() { return nullptr; }
bool read(Record&) { return false; }
}  // namespace PocketDaily::TrialLease
