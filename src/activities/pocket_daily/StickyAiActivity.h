#pragma once

#include <BoardConfig.h>
#if FREEINK_DEVICE_STICKY
#include <Microphone.h>
#endif

#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "pocket_daily/ai/AiExchange.h"

namespace PocketDaily {

// Sticky AI Agent activity: supports both general Q&A (from Pocket Daily Home)
// and book-context Q&A (from EpubReaderActivity text selection).
// Captures voice via the Sticky PDM microphone into PSRAM or lets the reader
// pick quick prompts, queues the request on SD for Pocket Daily App to process
// via OpenAI / BookAI, and renders the returned answer in paginated E-ink pages.
class StickyAiActivity final : public Activity {
 public:
  struct Context {
    bool isBookMode = false;
    std::string bookPath;
    std::string bookDigest;
    std::string bookTitle;
    std::string bookAuthor;
    std::string xpointer;
    std::string selectedText;
    std::string pageExcerpt;
    uint16_t spineIndex = 0;
    uint16_t page = 0;
    uint8_t percent = 0;
  };

  explicit StickyAiActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Context context)
      : Activity("StickyAi", renderer, mappedInput), context(std::move(context)) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class State : uint8_t { Idle, Recording, Pending, ShowingAnswer, Error };

  // 12 seconds at 16 kHz mono 16-bit PCM = 384 KB, allocated in PSRAM on S3.
  static constexpr uint32_t kSampleRate = 16000;
  static constexpr size_t kMaxRecordSamples = kSampleRate * 12;

  void startRecording();
  void stopRecordingAndSubmit();
  void submitPrompt(const char* promptText, bool hasAudio, uint32_t audioBytes);
  void refreshFromDisk();
  bool handleTouchAction(int x, int y);
  void drawHeader() const;
  void drawBody() const;
  void drawFooter() const;

  Context context;
  State state = State::Idle;
  Ai::AiRequest pendingRequest;
  Ai::AiAnswer latestAnswer;
  std::string statusNote;
  int answerOffset = 0;

  enum class Choice : uint8_t { Explain, Translate, Context, Latest };
  Choice choice = Choice::Explain;
#if FREEINK_DEVICE_STICKY
  Microphone mic;
  int16_t* pcmBuffer = nullptr;  // Allocated via heap_caps_malloc (PSRAM) only while recording.
  size_t pcmSamples = 0;
  unsigned long recordStartedMs = 0;
#endif
  unsigned long lastPollMs = 0;
};

}  // namespace PocketDaily
