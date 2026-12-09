#include "pocket_daily/ai/AiStore.h"

#include <HalStorage.h>
#include <Logging.h>

namespace PocketDaily::AiStore {
namespace {

bool readWholeFile(const char* path, std::string& out, size_t maxBytes) {
  out.clear();
  if (!Storage.exists(path)) return false;
  HalFile f;
  if (!Storage.openFileForRead("AI", path, f)) return false;
  const size_t sz = f.size();
  if (sz == 0 || sz > maxBytes) return false;
  out.resize(sz);
  const int n = f.read(reinterpret_cast<uint8_t*>(out.data()), sz);
  if (n != static_cast<int>(sz)) {
    out.clear();
    return false;
  }
  return true;
}

bool writeWholeFileAtomic(const char* path, const std::string& data) {
  Storage.mkdir(kDirPath);
  const std::string tmp = std::string(path) + ".tmp";
  {
    HalFile f;
    if (!Storage.openFileForWrite("AI", tmp.c_str(), f)) return false;
    const size_t written = f.write(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    f.flush();
    if (written != data.size()) {
      f.close();
      Storage.remove(tmp.c_str());
      return false;
    }
  }
  if (Storage.exists(path)) Storage.remove(path);
  return Storage.rename(tmp.c_str(), path);
}

}  // namespace

bool savePending(const Ai::AiRequest& request) {
  const std::string json = Ai::formatRequestJson(request);
  return writeWholeFileAtomic(kPendingPath, json);
}

bool loadPending(Ai::AiRequest& out) {
  std::string raw;
  if (!readWholeFile(kPendingPath, raw, 8192)) return false;
  return Ai::parseRequestJson(raw, out);
}

bool hasPending() { return Storage.exists(kPendingPath); }

void clearPending() {
  if (Storage.exists(kPendingPath)) Storage.remove(kPendingPath);
  if (Storage.exists(kAudioPath)) Storage.remove(kAudioPath);
}

bool saveVoiceWav(const int16_t* samples, size_t sampleCount, uint32_t sampleRate) {
  if (!samples || sampleCount == 0) return false;
  Storage.mkdir(kDirPath);
  const uint32_t dataBytes = static_cast<uint32_t>(sampleCount * sizeof(int16_t));
  uint8_t header[44];
  Ai::writeWavHeader(header, sampleRate, dataBytes);

  static constexpr const char* kTmpAudio = "/ai/voice.wav.tmp";
  {
    HalFile f;
    if (!Storage.openFileForWrite("AI", kTmpAudio, f)) return false;
    if (f.write(header, sizeof(header)) != sizeof(header)) {
      f.close();
      Storage.remove(kTmpAudio);
      return false;
    }
    const auto* raw = reinterpret_cast<const uint8_t*>(samples);
    size_t offset = 0;
    while (offset < dataBytes) {
      const size_t chunk = (dataBytes - offset > 4096) ? 4096 : (dataBytes - offset);
      if (f.write(raw + offset, chunk) != chunk) {
        f.close();
        Storage.remove(kTmpAudio);
        return false;
      }
      offset += chunk;
    }
    f.flush();
  }
  if (Storage.exists(kAudioPath)) Storage.remove(kAudioPath);
  return Storage.rename(kTmpAudio, kAudioPath);
}

bool hasVoiceWav() { return Storage.exists(kAudioPath); }

bool saveAnswer(const Ai::AiAnswer& answer) {
  const std::string json = Ai::formatAnswerJson(answer);
  if (!writeWholeFileAtomic(kLatestAnswerPath, json)) return false;

  // Append to history log (best-effort).
  const std::string line = json + "\n";
  HalFile hist = Storage.open(kHistoryPath, O_RDWR | O_CREAT | O_AT_END);
  if (hist) {
    hist.write(reinterpret_cast<const uint8_t*>(line.data()), line.size());
    hist.flush();
    hist.close();
  }

  // Clear pending request if it matches (or always clear active pending).
  Ai::AiRequest pending;
  if (!loadPending(pending) || pending.id == answer.id) {
    clearPending();
  }
  LOG_INF("AI", "Saved answer for id=%s (%zu bytes)", answer.id.c_str(), answer.answer.size());
  return true;
}

bool loadLatestAnswer(Ai::AiAnswer& out) {
  std::string raw;
  if (!readWholeFile(kLatestAnswerPath, raw, 8192)) return false;
  return Ai::parseAnswerJson(raw, out);
}

}  // namespace PocketDaily::AiStore
