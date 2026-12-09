#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "pocket_daily/ai/AiExchange.h"

namespace PocketDaily::AiStore {

inline constexpr const char* kDirPath = "/ai";
inline constexpr const char* kPendingPath = "/ai/pending.json";
inline constexpr const char* kAudioPath = "/ai/voice.wav";
inline constexpr const char* kLatestAnswerPath = "/ai/latest.json";
inline constexpr const char* kHistoryPath = "/ai/history.jsonl";

bool savePending(const Ai::AiRequest& request);
bool loadPending(Ai::AiRequest& out);
bool hasPending();
void clearPending();

// Writes a 16-bit mono PCM buffer as a canonical WAV file at `/ai/voice.wav`.
bool saveVoiceWav(const int16_t* samples, size_t sampleCount, uint32_t sampleRate);
bool hasVoiceWav();

// Persists an answer from Pocket Daily App as `/ai/latest.json`, appends to
// `/ai/history.jsonl`, and clears matching pending request/audio.
bool saveAnswer(const Ai::AiAnswer& answer);
bool loadLatestAnswer(Ai::AiAnswer& out);

}  // namespace PocketDaily::AiStore
