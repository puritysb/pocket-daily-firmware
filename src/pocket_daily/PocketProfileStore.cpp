#include "PocketProfileStore.h"

#include <HalStorage.h>

#include <cstring>

namespace PocketDaily::DailyProfile {
namespace {
constexpr const char* MESSAGE_PATHS[] = {"/.crosspoint/pocket-profile-message.0.bin",
                                         "/.crosspoint/pocket-profile-message.1.bin"};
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
  return profile;
}

// Index of the newest valid slot, or -1.
int newest(Profile (&profiles)[2], uint32_t (&generations)[2]) {
  const bool valid0 = readRecord(SLOT_PATHS[0], profiles[0], generations[0]);
  const bool valid1 = readRecord(SLOT_PATHS[1], profiles[1], generations[1]);
  if (valid0 && valid1) return generations[1] > generations[0] ? 1 : 0;
  return valid0 ? 0 : (valid1 ? 1 : -1);
}
}  // namespace

void loadAtBoot() {
  Profile profiles[2];
  uint32_t generations[2]{};
  const int slot = newest(profiles, generations);
  gCurrent = slot < 0 ? defaults() : profiles[slot];
  gGeneration = slot < 0 ? 0 : generations[slot];
  if (slot < 0 || gCurrent.dailyMessage) return;
  Profile message;
  uint32_t messageGeneration = 0;
  // The original slot commits the save. An incomplete write or a save made
  // by older firmware must not attach a message from another profile.
  if (readRecord(MESSAGE_PATHS[slot], message, messageGeneration) && messageGeneration == gGeneration &&
      withoutMessage(message) == gCurrent) {
    gCurrent.dailyMessage = message.dailyMessage;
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
  // Stage the optional message before publishing the rollback-compatible slot.
  // An explicit Off also replaces any previously staged message for this slot.
  if ((profile.dailyMessage || Storage.exists(messagePath)) && !writeRecord(messagePath, profile, next))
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
