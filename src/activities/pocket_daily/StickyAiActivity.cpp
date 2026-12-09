#include "activities/pocket_daily/StickyAiActivity.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/ai/AiStore.h"
#include "pocket_daily/home/HomeDrawing.h"

namespace PocketDaily {
namespace {

constexpr int kHeaderHeight = 44;
constexpr int kFooterHeight = 56;
constexpr int kBodyPadding = 20;
constexpr unsigned long kAnswerPollIntervalMs = 2000;

}  // namespace

void StickyAiActivity::onEnter() {
  Activity::onEnter();
  buzzer.begin();
  refreshFromDisk();
  requestUpdate();
}

void StickyAiActivity::onExit() {
  if (state == State::Recording) {
    mic.end();
  }
  if (pcmBuffer) {
    heap_caps_free(pcmBuffer);
    pcmBuffer = nullptr;
  }
  pcmSamples = 0;
  buzzer.end();
  Activity::onExit();
}

void StickyAiActivity::playTone(const uint32_t freqHz, const uint32_t ms) {
  if (buzzer.present()) {
    buzzer.tone(freqHz, ms);
  }
}

void StickyAiActivity::refreshFromDisk() {
  if (AiStore::loadPending(pendingRequest)) {
    state = State::Pending;
    statusNote = "Waiting for Pocket Daily App on Same Wi-Fi...";
    return;
  }
  if (AiStore::loadLatestAnswer(latestAnswer)) {
    state = State::ShowingAnswer;
    answerOffset = 0;
    statusNote.clear();
    return;
  }
  state = State::Idle;
  statusNote = context.isBookMode ? "Ask about this passage with voice or a quick prompt."
                                  : "Tap Speak to ask Pocket Daily AI via the app.";
}

void StickyAiActivity::startRecording() {
  if (state == State::Recording) return;
  if (!mic.begin(kSampleRate)) {
    state = State::Error;
    statusNote = "Microphone is not available on this device.";
    requestUpdate();
    return;
  }

  // Allocate PCM buffer in PSRAM on ESP32-S3 so internal DRAM stays untouched.
  pcmBuffer =
      static_cast<int16_t*>(heap_caps_malloc(kMaxRecordSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!pcmBuffer) {
    mic.end();
    state = State::Error;
    statusNote = "Not enough memory for voice recording.";
    requestUpdate();
    return;
  }

  pcmSamples = 0;
  recordStartedMs = millis();
  state = State::Recording;
  statusNote = "Listening... Tap Stop when done (max 12s).";
  playTone(2200, 60);
  requestUpdate();
}

void StickyAiActivity::stopRecordingAndSubmit() {
  if (state != State::Recording) return;
  mic.end();
  playTone(1600, 60);

  const bool savedWav =
      pcmBuffer && pcmSamples > (kSampleRate / 5) && AiStore::saveVoiceWav(pcmBuffer, pcmSamples, kSampleRate);
  const uint32_t audioBytes = savedWav ? static_cast<uint32_t>(pcmSamples * sizeof(int16_t) + 44) : 0;

  if (pcmBuffer) {
    heap_caps_free(pcmBuffer);
    pcmBuffer = nullptr;
  }
  pcmSamples = 0;

  if (!savedWav) {
    state = State::Error;
    statusNote = "Recording was too short or could not be saved.";
    requestUpdate();
    return;
  }

  submitPrompt("", /*hasAudio=*/true, audioBytes);
}

void StickyAiActivity::submitPrompt(const char* promptText, const bool hasAudio, const uint32_t audioBytes) {
  Ai::AiRequest req;
  req.mode = context.isBookMode ? "book" : "general";
  req.prompt = promptText ? promptText : "";
  req.hasAudio = hasAudio;
  req.audioBytes = audioBytes;
  if (context.isBookMode) {
    req.bookPath = context.bookPath;
    req.bookDigest = context.bookDigest;
    req.bookTitle = context.bookTitle;
    req.bookAuthor = context.bookAuthor;
    req.xpointer = context.xpointer;
    req.selectedText = context.selectedText;
    req.pageExcerpt = context.pageExcerpt;
    req.spineIndex = context.spineIndex;
    req.page = context.page;
    req.percent = context.percent;
  }
  const std::time_t now = std::time(nullptr);
  req.createdAt = (now > 1700000000) ? static_cast<uint32_t>(now) : 0;
  req.id = Ai::makeRequestId(req.mode, req.prompt, req.createdAt, static_cast<uint32_t>(millis()));

  if (!AiStore::savePending(req)) {
    state = State::Error;
    statusNote = "Could not save AI request to SD card.";
    requestUpdate();
    return;
  }

  pendingRequest = std::move(req);
  state = State::Pending;
  statusNote = "Queued for Pocket Daily App. Open Sync or stay on Same Wi-Fi.";
  lastPollMs = millis();
  requestUpdate();
}

bool StickyAiActivity::handleTouchAction(const int x, const int y) {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int footerTop = screenH - kFooterHeight;
  if (y < footerTop || y >= screenH || x < 0 || x >= screenW) {
    if (state == State::Recording) {
      stopRecordingAndSubmit();
      return true;
    }
    return false;
  }

  if (state == State::Recording) {
    stopRecordingAndSubmit();
    return true;
  }

  if (context.isBookMode) {
    const int slot = std::clamp((x * 4) / screenW, 0, 3);
    if (slot == 0) {
      finish();
    } else if (slot == 1) {
      startRecording();
    } else if (slot == 2) {
      submitPrompt("Explain this passage clearly and concisely.", false, 0);
    } else {
      submitPrompt("Summarize the story so far without spoilers.", false, 0);
    }
    return true;
  }

  const int slot = std::clamp((x * 3) / screenW, 0, 2);
  if (slot == 0) {
    finish();
  } else if (slot == 1) {
    startRecording();
  } else {
    refreshFromDisk();
    requestUpdate();
  }
  return true;
}

void StickyAiActivity::loop() {
  if (state == State::Recording && pcmBuffer) {
    const size_t remaining = kMaxRecordSamples - pcmSamples;
    if (remaining > 0) {
      const size_t want = remaining > 512 ? 512 : remaining;
      const int got = mic.read(pcmBuffer + pcmSamples, want, 20);
      if (got > 0) {
        pcmSamples += static_cast<size_t>(got);
      }
    }
    if (pcmSamples >= kMaxRecordSamples) {
      stopRecordingAndSubmit();
      return;
    }
  }

  if (state == State::Pending && millis() - lastPollMs >= kAnswerPollIntervalMs) {
    lastPollMs = millis();
    if (!AiStore::hasPending() && AiStore::loadLatestAnswer(latestAnswer)) {
      state = State::ShowingAnswer;
      answerOffset = 0;
      statusNote.clear();
      playTone(2400, 70);
      requestUpdate();
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (state == State::Recording) {
      stopRecordingAndSubmit();
    } else {
      finish();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (state == State::Recording) {
      stopRecordingAndSubmit();
    } else {
      startRecording();
    }
    return;
  }

  if (state == State::ShowingAnswer && !latestAnswer.answer.empty()) {
    constexpr int kPageStep = 360;
    if (mappedInput.wasReleased(MappedInputManager::Button::PageForward) ||
        mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      if (answerOffset + kPageStep < static_cast<int>(latestAnswer.answer.size())) {
        answerOffset += kPageStep;
        requestUpdate();
        return;
      }
    } else if (mappedInput.wasReleased(MappedInputManager::Button::PageBack) ||
               mappedInput.wasReleased(MappedInputManager::Button::Up)) {
      if (answerOffset > 0) {
        answerOffset = std::max(0, answerOffset - kPageStep);
        requestUpdate();
        return;
      }
    }
  }

  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    handleTouchAction(tx, ty);
  }
}

void StickyAiActivity::drawHeader() const {
  const int screenW = renderer.getScreenWidth();
  renderer.fillRect(0, 0, screenW, kHeaderHeight, false);
  renderer.fillRect(0, kHeaderHeight - 2, screenW, 2, true);
  const char* title = context.isBookMode ? "Ask AI · Book" : "Ask AI";
  renderer.drawText(UI_12_FONT_ID, kBodyPadding, 12, title, true, EpdFontFamily::BOLD);
  if (context.isBookMode && !context.bookTitle.empty()) {
    const int titleW = renderer.getTextWidth(UI_12_FONT_ID, title, EpdFontFamily::BOLD);
    const int maxW = screenW - kBodyPadding * 2 - titleW - 16;
    if (maxW > 40) {
      const std::string clipped = renderer.truncatedText(UI_12_FONT_ID, context.bookTitle.c_str(), maxW);
      renderer.drawText(UI_12_FONT_ID, kBodyPadding + titleW + 16, 12, clipped.c_str(), true);
    }
  }
}

void StickyAiActivity::drawBody() const {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int maxW = screenW - kBodyPadding * 2;
  const int lineH = renderer.getLineHeight(UI_12_FONT_ID) + 6;
  int y = kHeaderHeight + 16;
  const int maxY = screenH - kFooterHeight - 12;

  if (context.isBookMode && !context.selectedText.empty() && state != State::ShowingAnswer) {
    renderer.drawText(UI_12_FONT_ID, kBodyPadding, y, "Selected passage:", true, EpdFontFamily::BOLD);
    y += lineH;
    const int lines = HomeDraw::drawWrappedFixed(renderer, UI_12_FONT_ID, kBodyPadding, y, context.selectedText.c_str(),
                                                 maxW, 4, lineH);
    y += lines * lineH + 12;
  }

  if (state == State::ShowingAnswer) {
    if (!latestAnswer.question.empty()) {
      const int qLines = HomeDraw::drawWrappedFixed(renderer, UI_12_FONT_ID, kBodyPadding, y,
                                                    latestAnswer.question.c_str(), maxW, 2, lineH, EpdFontFamily::BOLD);
      y += qLines * lineH + 8;
      renderer.fillRect(kBodyPadding, y, maxW, 1, true);
      y += 10;
    }
    const int remainingLines = std::max(1, (maxY - y) / lineH);
    const char* slice =
        latestAnswer.answer.c_str() + std::min<size_t>(static_cast<size_t>(answerOffset), latestAnswer.answer.size());
    HomeDraw::drawWrappedFixed(renderer, UI_12_FONT_ID, kBodyPadding, y, slice, maxW, remainingLines, lineH);
    return;
  }

  if (!statusNote.empty()) {
    HomeDraw::drawWrappedFixed(renderer, UI_12_FONT_ID, kBodyPadding, y, statusNote.c_str(), maxW, 6, lineH);
  }
}

void StickyAiActivity::drawFooter() const {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int footerTop = screenH - kFooterHeight;
  renderer.fillRect(0, footerTop, screenW, kFooterHeight, false);
  renderer.fillRect(0, footerTop, screenW, 2, true);

  const int textH = renderer.getLineHeight(UI_12_FONT_ID);
  const int textY = footerTop + (kFooterHeight - textH) / 2;

  if (state == State::Recording) {
    const char* stopLabel = "Tap to Stop & Send";
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, stopLabel, EpdFontFamily::BOLD);
    renderer.fillRect(12, footerTop + 8, screenW - 24, kFooterHeight - 16, true);
    renderer.drawText(UI_12_FONT_ID, std::max(16, (screenW - tw) / 2), textY, stopLabel, false, EpdFontFamily::BOLD);
    return;
  }

  const int count = context.isBookMode ? 4 : 3;
  const char* bookLabels[4] = {"Back", "Speak", "Explain", "Summary"};
  const char* generalLabels[3] = {"Back", "Speak", "Refresh"};
  const char** labels = context.isBookMode ? bookLabels : generalLabels;

  for (int i = 0; i < count; ++i) {
    const int x0 = (screenW * i) / count;
    const int x1 = (screenW * (i + 1)) / count;
    const int w = x1 - x0;
    if (i > 0) renderer.fillRect(x0, footerTop + 8, 1, kFooterHeight - 16, true);
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, labels[i], EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, x0 + std::max(4, (w - tw) / 2), textY, labels[i], true, EpdFontFamily::BOLD);
  }
}

void StickyAiActivity::render(RenderLock&&) {
  renderer.clearScreen();
  drawHeader();
  drawBody();
  drawFooter();
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

}  // namespace PocketDaily
