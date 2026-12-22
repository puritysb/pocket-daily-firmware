#include "PocketProfileStore.h"

#include <HalStorage.h>

#include <cstring>

namespace PocketDaily::DailyProfile {
namespace {
constexpr const char* MESSAGE_PATHS[] = {"/.crosspoint/pocket-profile-message.0.bin",
                                         "/.crosspoint/pocket-profile-message.1.bin"};
constexpr const char* WIDGET_PATHS[] = {"/.crosspoint/pocket-profile-widgets.0.bin",
                                        "/.crosspoint/pocket-profile-widgets.1.bin"};
Profile gCurrent = defaults();
uint32_t gGeneration = 0;

bool readRecord(const char* path, Profile& profile, uint32_t& generation) {
  HalFile file = Storage.open(path, O_RDONLY);
  uint8_t bytes[RECORD_BYTES];
  return file && file.size() == sizeof(bytes) && file.read(bytes, sizeof(bytes)) == static_cast<int>(sizeof(bytes)) &&
         decodeRecord(bytes, sizeof(bytes), profile, generation);
}

bool writeRecord(const char* path, const Profile& profile, const uint32_t generation) {
  uint8_t bytes[RECORD_BYTES];
  if (!encodeRecord(profile, generation, bytes)) return false;
  {
    HalFile file = Storage.open(path, O_WRITE | O_CREAT | O_TRUNC);
    if (!file || file.write(bytes, sizeof(bytes)) != sizeof(bytes)) return false;
  }
  Profile verified;
  uint32_t verifiedGeneration = 0;
  return readRecord(path, verified, verifiedGeneration) && verifiedGeneration == generation && verified == profile;
}

Profile withoutMessage(Profile profile) {
  profile.dailyMessage = 0;
  profile.homeWidgetCount = 0;
  for (uint8_t i = 0; i < HOME_WIDGET_CAP; ++i) profile.homeWidgets[i] = HomeWidget{};
  return profile;
}

bool readWidgetRecord(const char* path, HomeWidget (&widgets)[HOME_WIDGET_CAP], uint8_t& count, uint32_t& generation) {
  HalFile file = Storage.open(path, O_RDONLY);
  uint8_t bytes[WIDGET_RECORD_BYTES];
  return file && file.size() == sizeof(bytes) && file.read(bytes, sizeof(bytes)) == static_cast<int>(sizeof(bytes)) &&
         decodeWidgetRecord(bytes, sizeof(bytes), widgets, count, generation);
}

bool writeWidgetRecord(const char* path, const Profile& profile, const uint32_t generation) {
  uint8_t bytes[WIDGET_RECORD_BYTES];
  if (!encodeWidgetRecord(profile, generation, bytes)) return false;
  {
    HalFile file = Storage.open(path, O_WRITE | O_CREAT | O_TRUNC);
    if (!file || file.write(bytes, sizeof(bytes)) != sizeof(bytes)) return false;
  }
  HomeWidget verified[HOME_WIDGET_CAP]{};
  uint8_t verifiedCount = 0;
  uint32_t verifiedGeneration = 0;
  if (!readWidgetRecord(path, verified, verifiedCount, verifiedGeneration) || verifiedGeneration != generation ||
      verifiedCount != profile.homeWidgetCount)
    return false;
  for (uint8_t i = 0; i < verifiedCount; ++i)
    if (verified[i] != profile.homeWidgets[i]) return false;
  return true;
}

// Index of the newest valid slot, or -1.
int newest(Profile (&profiles)[2], uint32_t (&generations)[2]) {
  const bool valid0 = readRecord(SLOT_PATHS[0], profiles[0], generations[0]);
  const bool valid1 = readRecord(SLOT_PATHS[1], profiles[1], generations[1]);
  if (valid0 && valid1) return generations[1] > generations[0] ? 1 : 0;
  return valid0 ? 0 : (valid1 ? 1 : -1);
}
}  // namespace

void loadAtBoot(const Profile& initial) {
  Profile profiles[2];
  uint32_t generations[2]{};
  const int slot = newest(profiles, generations);
  gCurrent = slot < 0 ? initial : profiles[slot];
  gGeneration = slot < 0 ? 0 : generations[slot];
  if (slot < 0) return;
  if (!gCurrent.dailyMessage) {
    Profile message;
    uint32_t messageGeneration = 0;
    // The original slot commits the save. An incomplete write or a save made
    // by older firmware must not attach a message from another profile.
    if (readRecord(MESSAGE_PATHS[slot], message, messageGeneration) && messageGeneration == gGeneration &&
        withoutMessage(message) == gCurrent) {
      gCurrent.dailyMessage = message.dailyMessage;
    }
  }
  HomeWidget widgets[HOME_WIDGET_CAP]{};
  uint8_t widgetCount = 0;
  uint32_t widgetGeneration = 0;
  if (readWidgetRecord(WIDGET_PATHS[slot], widgets, widgetCount, widgetGeneration) && widgetGeneration == gGeneration) {
    for (uint8_t i = 0; i < widgetCount; ++i) gCurrent.homeWidgets[i] = widgets[i];
    gCurrent.homeWidgetCount = widgetCount;
  }
}

const Profile& current() { return gCurrent; }
uint32_t generation() { return gGeneration; }

SaveResult save(const Profile& profile, const uint32_t expectedGeneration) {
  if (!valid(profile)) return SaveResult::Invalid;
  if (expectedGeneration != gGeneration) return SaveResult::Conflict;
  if (gGeneration == UINT32_MAX) return SaveResult::StorageError;  // no ambiguous wraparound
  Profile profiles[2];
  uint32_t generations[2]{};
  const int latest = newest(profiles, generations);
  // Never overwrite the slot holding the profile in use.
  const int target = latest == 0 ? 1 : 0;
  const uint32_t next = gGeneration + 1;
  const char* messagePath = MESSAGE_PATHS[target];
  const char* widgetPath = WIDGET_PATHS[target];
  // Stage optional sidecars before publishing the rollback-compatible slot.
  // An explicit Off/empty also replaces any previously staged sidecar for this slot.
  Profile messageRecord = profile;
  messageRecord.homeWidgetCount = 0;
  for (uint8_t i = 0; i < HOME_WIDGET_CAP; ++i) messageRecord.homeWidgets[i] = HomeWidget{};
  if ((profile.dailyMessage || Storage.exists(messagePath)) && !writeRecord(messagePath, messageRecord, next))
    return SaveResult::StorageError;
  if ((profile.homeWidgetCount > 0 || Storage.exists(widgetPath)) && !writeWidgetRecord(widgetPath, profile, next))
    return SaveResult::StorageError;
  if (!writeRecord(SLOT_PATHS[target], withoutMessage(profile), next)) return SaveResult::StorageError;
  gCurrent = profile;
  gGeneration = next;
  return SaveResult::Ok;
}

void resetForTest() {
  gCurrent = defaults();
  gGeneration = 0;
}
}  // namespace PocketDaily::DailyProfile
