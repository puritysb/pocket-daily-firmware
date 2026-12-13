#include "pocket_daily/nearby_sync/NearbySyncService.h"
// The simulator has no Bluetooth radio.
namespace Pocket::NearbySync {
bool Service::begin(const char*, const char*, Mode, uint32_t, bool, uint32_t) { return false; }
void Service::end() {}
bool Service::notifyRecord(const char*) { return false; }
void Service::disconnect() {}
}  // namespace Pocket::NearbySync
