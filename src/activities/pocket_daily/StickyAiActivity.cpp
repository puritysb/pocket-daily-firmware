#include <BoardConfig.h>

#ifdef POCKET_READER_TOOLS
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "activities/pocket_daily/StickyAiActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/ai/AiStore.h"
#include "pocket_daily/home/HomeDrawing.h"
#include "util/UiCjkFont.h"

namespace PocketDaily {
namespace {

constexpr int kHeaderHeight = 44;
constexpr int kFooterHeight = 56;
constexpr int kBodyPadding = 20;
constexpr unsigned long kAnswerPollIntervalMs = 2000;

}  // namespace

void StickyAiActivity::onEnter() {
  Activity::onEnter();
#if FREEINK_DEVICE_STICKY
  refreshFromDisk();
#else
  if (AiStore::hasPending()) {
    state = State::Pending;
    statusNote = tr(STR_PASSAGE_SYNC);
  }
#endif
  requestUpdate();
}

void StickyAiActivity::onExit() {
#if FREEINK_DEVICE_STICKY
  if (state == State::Recording) {
    mic.end();
  }
  if (pcmBuffer) {
    heap_caps_free(pcmBuffer);
    pcmBuffer = nullptr;
  }
  pcmSamples = 0;
#endif
  Activity::onExit();
}

#if FREEINK_DEVICE_STICKY
void StickyAiActivity::refreshFromDisk() {
  if (AiStore::loadPending(pendingRequest)) {
    state = State::Pending;
    statusNote = "Waiting for an answer. Sync with Pocket Daily to receive it.";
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
  if (state == State::Recording || state == State::Pending) return;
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
  requestUpdate();
}

void StickyAiActivity::stopRecordingAndSubmit() {
  if (state != State::Recording) return;
  mic.end();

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

#endif
void StickyAiActivity::submitPrompt(const char* promptText, const bool hasAudio, const uint32_t audioBytes) {
  if (AiStore::hasPending()) {
    state = State::Pending;
    statusNote = tr(STR_PASSAGE_SYNC);
    requestUpdate();
    return;
  }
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
    statusNote = tr(STR_SAVE_PROGRESS_FAILED);
    requestUpdate();
    return;
  }

  pendingRequest = std::move(req);
  state = State::Pending;
  statusNote = tr(STR_PASSAGE_SYNC);
  lastPollMs = millis();
  requestUpdate();
}

#if FREEINK_DEVICE_STICKY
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

#else
void StickyAiActivity::loop() {
  using Button = MappedInputManager::Button;
  int x = 0, y = 0;
  const bool touch = mappedInput.wasScreenTapped(x, y) && y >= renderer.getScreenHeight() - kFooterHeight;
  const int slot = touch ? (x * 4 / renderer.getScreenWidth()) : -1;
  if (mappedInput.wasReleased(Button::Back) || slot == 0) {
    finish();
    return;
  }
  if (state == State::Pending) return;
  const bool next = mappedInput.wasReleased(Button::Down) || mappedInput.wasReleased(Button::PageForward) ||
                    mappedInput.wasReleased(Button::ScreenRight) || slot == 3;
  const bool prev = mappedInput.wasReleased(Button::Up) || mappedInput.wasReleased(Button::PageBack) ||
                    mappedInput.wasReleased(Button::ScreenLeft) || slot == 2;
  if (next || prev) {
    if (state == State::ShowingAnswer) {
      // Scroll in code points so a page never starts inside a UTF-8 character.
      const auto& text = latestAnswer.answer;
      const int size = static_cast<int>(text.size());
      for (int i = 0; i < 32; i++) {
        int offset = answerOffset + (next ? 1 : -1);
        while (offset > 0 && offset < size && (text[offset] & 0xc0) == 0x80) offset += next ? 1 : -1;
        if (offset < 0 || offset >= size) break;
        answerOffset = offset;
      }
    } else {
      choice = static_cast<Choice>((static_cast<int>(choice) + (next ? 1 : 3)) % 4);
      statusNote.clear();
    }
    requestUpdate();
    return;
  }
  if (!mappedInput.wasReleased(Button::Confirm) && slot != 1) return;
  if (state == State::ShowingAnswer) {
    state = State::Idle;
    requestUpdate();
    return;
  }
  switch (choice) {
    case Choice::Explain:
      submitPrompt(tr(STR_PASSAGE_EXPLAIN), false, 0);
      break;
    case Choice::Translate:
      submitPrompt(tr(STR_PASSAGE_TRANSLATE), false, 0);
      break;
    case Choice::Context:
      submitPrompt(tr(STR_PASSAGE_CONTEXT), false, 0);
      break;
    case Choice::Latest:
      if (AiStore::loadLatestAnswer(latestAnswer)) {
        state = State::ShowingAnswer;
        answerOffset = 0;
      } else
        statusNote = tr(STR_PASSAGE_EMPTY);
      requestUpdate();
      break;
  }
}
#endif

void StickyAiActivity::drawHeader() const {
  const int screenW = renderer.getScreenWidth();
  renderer.fillRect(0, 0, screenW, kHeaderHeight, false);
  renderer.fillRect(0, kHeaderHeight - 2, screenW, 2, true);
  const char* title = tr(STR_PASSAGE_ASK);
  const int titleFont = UiCjkFont::fontForText(renderer, title, UI_12_FONT_ID);
  renderer.drawText(titleFont, kBodyPadding, 12, title, true, EpdFontFamily::BOLD);
  if (context.isBookMode && !context.bookTitle.empty()) {
    const int titleW = renderer.getTextWidth(titleFont, title, EpdFontFamily::BOLD);
    const int maxW = screenW - kBodyPadding * 2 - titleW - 16;
    if (maxW > 40) {
      const int bookFont = UiCjkFont::fontForText(renderer, context.bookTitle.c_str(), UI_12_FONT_ID);
      const std::string clipped = renderer.truncatedText(bookFont, context.bookTitle.c_str(), maxW);
      renderer.drawText(bookFont, kBodyPadding + titleW + 16, 12, clipped.c_str(), true);
    }
  }
}

void StickyAiActivity::drawBody() const {
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int maxW = screenW - kBodyPadding * 2;
  const auto font = [this](const char* text) { return UiCjkFont::fontForText(renderer, text, UI_12_FONT_ID); };
  const int lineH =
      std::max(renderer.getLineHeight(UI_12_FONT_ID),
               renderer.getLineHeight(
                   font(state == State::ShowingAnswer ? latestAnswer.answer.c_str() : context.selectedText.c_str()))) +
      6;
  int y = kHeaderHeight + 16;
  const int maxY = screenH - kFooterHeight - 12;

  if (context.isBookMode && !context.selectedText.empty() && state != State::ShowingAnswer) {
    renderer.drawText(font(tr(STR_SELECT)), kBodyPadding, y, tr(STR_SELECT), true, EpdFontFamily::BOLD);
    y += lineH;
    const int lines = HomeDraw::drawWrappedFixed(renderer, font(context.selectedText.c_str()), kBodyPadding, y,
                                                 context.selectedText.c_str(), maxW, 4, lineH);
    y += lines * lineH + 12;
  }

  if (state == State::ShowingAnswer) {
    if (!latestAnswer.question.empty()) {
      const int qLines = HomeDraw::drawWrappedFixed(renderer, font(latestAnswer.question.c_str()), kBodyPadding, y,
                                                    latestAnswer.question.c_str(), maxW, 2, lineH, EpdFontFamily::BOLD);
      y += qLines * lineH + 8;
      renderer.fillRect(kBodyPadding, y, maxW, 1, true);
      y += 10;
    }
    const int remainingLines = std::max(1, (maxY - y) / lineH);
    const char* slice =
        latestAnswer.answer.c_str() + std::min<size_t>(static_cast<size_t>(answerOffset), latestAnswer.answer.size());
    HomeDraw::drawWrappedFixed(renderer, font(slice), kBodyPadding, y, slice, maxW, remainingLines, lineH);
    return;
  }

#if !FREEINK_DEVICE_STICKY
  if (statusNote.empty()) {
    static constexpr StrId labels[] = {StrId::STR_PASSAGE_EXPLAIN, StrId::STR_PASSAGE_TRANSLATE,
                                       StrId::STR_PASSAGE_CONTEXT, StrId::STR_PASSAGE_LATEST};
    HomeDraw::drawWrappedFixed(renderer, font(I18N.get(labels[static_cast<int>(choice)])), kBodyPadding, y,
                               I18N.get(labels[static_cast<int>(choice)]), maxW, 3, lineH, EpdFontFamily::BOLD);
  }
#endif
  if (!statusNote.empty()) {
    HomeDraw::drawWrappedFixed(renderer, font(statusNote.c_str()), kBodyPadding, y, statusNote.c_str(), maxW, 6, lineH);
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

#if !FREEINK_DEVICE_STICKY
  constexpr int count = 4;
  const char* labels[] = {tr(STR_BACK), state == State::Pending ? "" : tr(STR_SELECT),
                          state == State::Pending ? "" : tr(STR_DIR_LEFT),
                          state == State::Pending ? "" : tr(STR_DIR_RIGHT)};
#else
  const int count = context.isBookMode ? 4 : 3;
  const char* bookLabels[4] = {"Back", "Speak", "Explain", "Summary"};
  const char* generalLabels[3] = {"Back", "Speak", "Refresh"};
  const char** labels = context.isBookMode ? bookLabels : generalLabels;
#endif

  for (int i = 0; i < count; ++i) {
    const int x0 = (screenW * i) / count;
    const int x1 = (screenW * (i + 1)) / count;
    const int w = x1 - x0;
    if (i > 0) renderer.fillRect(x0, footerTop + 8, 1, kFooterHeight - 16, true);
    const int labelFont = UiCjkFont::fontForText(renderer, labels[i], UI_12_FONT_ID);
    const int tw = renderer.getTextWidth(labelFont, labels[i], EpdFontFamily::BOLD);
    renderer.drawText(labelFont, x0 + std::max(4, (w - tw) / 2), textY, labels[i], true, EpdFontFamily::BOLD);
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
#endif
