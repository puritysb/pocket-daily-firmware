#include "DictionaryWordSelectActivity.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Memory.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/clippings/ClippingStore.h"

namespace {

constexpr unsigned long POPUP_DURATION_MS = 1500;
constexpr unsigned long WORD_REPEAT_START_MS = 500;
constexpr unsigned long WORD_REPEAT_INTERVAL_MS = 500;
constexpr int ACTION_BAR_HEIGHT = 52;

// A token is selectable when it has an ASCII alphanumeric or a non-ASCII
// codepoint outside U+2000-U+206F (dashes, bullets and other General
// Punctuation that appear as standalone tokens are not words).
bool isSelectableToken(const char* text) {
  for (const uint8_t* p = reinterpret_cast<const uint8_t*>(text); *p != 0; p++) {
    if (*p < 0x80) {
      if (std::isalnum(*p)) return true;
    } else if (*p == 0xE2 && (p[1] == 0x80 || p[1] == 0x81)) {
      if (p[2] == 0) break;  // truncated sequence: skipping would step past the NUL
      p += 2;                // skip the 3-byte General Punctuation codepoint
    } else {
      return true;
    }
  }
  return false;
}

void indexBuildYield(void*) { vTaskDelay(1); }

}  // namespace

void DictionaryWordSelectActivity::onEnter() {
  Activity::onEnter();
  fontId = SETTINGS.getReaderFontId();
  lineHeight = renderer.getLineHeight(fontId);
  // No null check: a failed allocation just disables the differential
  // fast path (drawHighlightWithSnapshot skips the read), keeping the
  // full-repaint path as the fallback.
  snapshot = makeUniqueNoThrow<uint8_t[]>(SNAPSHOT_CAPACITY);
  extractWords();
  // When opened via touch long-press, focus the word under the finger; otherwise
  // start on the middle row's word nearest mid-screen.
  if (!words.empty()) {
    int initial = -1;
    if (selectionContext.initialTouchX >= 0 && selectionContext.initialTouchY >= 0) {
      initial = wordAt(selectionContext.initialTouchX, selectionContext.initialTouchY);
      if (initial < 0) {
        initial = closestWordTo(selectionContext.initialTouchX, selectionContext.initialTouchY);
      }
    }
    if (initial < 0) {
      initial = closestInRow(rowCount / 2, renderer.getScreenWidth() / 2);
    }
    if (initial >= 0) selected = initial;
  }
  requestUpdate();
}

void DictionaryWordSelectActivity::extractWords() {
  words.clear();
  words.reserve(128);
  rowCount = 0;

  // Single walk: collect the selectable words while accumulating their text
  // and styles (~2KB transient string, freed on return). Widths are measured
  // afterwards: merging the page's codepoints into the SD font's persistent
  // advance table first keeps getTextAdvanceX on the in-RAM path instead of
  // loading glyphs from SD one overflow slot at a time.
  std::string pageText;
  pageText.reserve(2048);
  uint8_t styleMask = 0;

  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* line = static_cast<const PageLine*>(element.get());
    const auto* block = line->getBlock();
    if (!block || !block->valid()) continue;

    bool rowHasWords = false;
    const int ascender = renderer.getFontAscenderSize(fontId);
    const int rubyShift = block->getRubyShift(ascender);
    for (uint16_t i = 0; i < block->wordCount(); i++) {
      const char* text = block->wordText(i);
      if (!isSelectableToken(text)) continue;

      WordBox box;
      box.x = static_cast<int16_t>(line->xPos + block->wordXpos(i) + marginLeft);
      box.y = static_cast<int16_t>(line->yPos + marginTop + rubyShift);
      box.style = block->wordStyle(i);
      box.width = 0;  // measured below, once the advance table is ready
      box.row = rowCount;
      box.text = text;
      words.push_back(box);
      rowHasWords = true;

      pageText.append(text);
      pageText.push_back(' ');
      styleMask |= static_cast<uint8_t>(1u << (static_cast<uint8_t>(box.style) & 0x03));
    }
    if (rowHasWords) rowCount++;
  }

  if (styleMask == 0) styleMask = 0x01;  // REGULAR
  renderer.ensureSdCardFontReady(fontId, pageText.c_str(), styleMask);
  for (auto& word : words) {
    word.width = static_cast<int16_t>(renderer.getTextAdvanceX(fontId, word.text, word.style));
  }
}

// Index of the word whose box (with finger-sized slop) contains the touch
// point; -1 when the touch lands on no word. Boxes never overlap after the
// slop grows them, at worst they touch, so first hit wins.
int DictionaryWordSelectActivity::wordAt(const int x, const int y) const {
  constexpr int SLOP = 4;  // matches the highlight box (+2) plus finger error
  for (int i = 0; i < static_cast<int>(words.size()); i++) {
    const WordBox& word = words[i];
    if (x >= word.x - SLOP && x < word.x + word.width + SLOP && y >= word.y - SLOP && y < word.y + lineHeight + SLOP) {
      return i;
    }
  }
  return -1;
}

// Index of the word in `row` whose horizontal center is closest to centerX;
// -1 when the row has no words.
int DictionaryWordSelectActivity::closestInRow(const uint16_t row, const int centerX) const {
  int best = -1;
  int bestDistance = INT_MAX;
  for (int i = 0; i < static_cast<int>(words.size()); i++) {
    if (words[i].row != row) continue;
    const int distance = std::abs(words[i].x + words[i].width / 2 - centerX);
    if (distance < bestDistance) {
      bestDistance = distance;
      best = i;
    }
  }
  return best;
}

int DictionaryWordSelectActivity::closestWordTo(const int x, const int y) const {
  int best = -1;
  int bestScore = INT_MAX;
  for (int i = 0; i < static_cast<int>(words.size()); i++) {
    const WordBox& w = words[i];
    const int cx = w.x + w.width / 2;
    const int cy = w.y + lineHeight / 2;
    // Weight vertical distance higher so the word on the touched line wins.
    const int score = std::abs(cx - x) + std::abs(cy - y) * 3;
    if (score < bestScore) {
      bestScore = score;
      best = i;
    }
  }
  return best;
}

void DictionaryWordSelectActivity::moveVertical(const int direction) {
  const WordBox& current = words[selected];
  const int targetRow = static_cast<int>(current.row) + direction;
  if (targetRow < 0 || targetRow >= static_cast<int>(rowCount)) return;

  const int best = closestInRow(static_cast<uint16_t>(targetRow), current.x + current.width / 2);
  if (best >= 0 && best != selected) {
    selected = best;
    requestUpdate();
  }
}

void DictionaryWordSelectActivity::performLookup() {
  if (words.empty()) return;
  if (selectionContext.definitionPage) {
    finishWithSelection(ClippingResult::Action::Lookup);
    return;
  }
  if (SETTINGS.dictionaryName[0] == '\0') {
    popup = Popup::Error;
    popupMsg = StrId::STR_DICT_NO_DICT_SET;
    popupTime = millis();
    requestUpdate();
    return;
  }
  popup = Popup::Busy;
  if (!dictOpenAttempted) {
    dictOpenAttempted = true;
    dictOpenOk = dict.open(SETTINGS.dictionaryName);
    // needsIndex() opens and validates the .qidx sidecar, so ask it once per
    // open rather than once per word: the answer only changes when we build
    // the sidecar ourselves, which is handled below.
    dictNeedsIndex = dictOpenOk && dict.needsIndex();
  }
  popupMsg = dictNeedsIndex ? StrId::STR_DICT_INDEXING : StrId::STR_DICT_LOOKING_UP;
  requestUpdateAndWait();  // paint the page + busy popup before blocking on SD

  bool ok = dictOpenOk;
  Dictionary::IndexResult indexResult = Dictionary::IndexResult::Ok;
  if (ok && dictNeedsIndex) {
    ok = dict.buildIndex(&indexBuildYield, nullptr, &indexResult);
    dictNeedsIndex = !ok;  // a successful build leaves the sidecar fresh; a failed one retries
  }

  std::string definition;
  std::string headword;
  Dictionary::LookupResult result = Dictionary::LookupResult::NotFound;
  const bool found = ok && dict.lookup(words[selected].text, definition, headword, &result);

  if (found) {
    popup = Popup::None;
    startActivityForResult(
        std::make_unique<DictionaryDefinitionActivity>(renderer, mappedInput, std::move(headword),
                                                       std::move(definition), dict.definitionsAreHtml(), &dict),
        [this](const ActivityResult&) { requestUpdate(); });
    return;
  }
  // Name the failure: a genuine miss is "Not found"; a word that WAS found but
  // couldn't be read is a real error — and we distinguish decompression from a
  // low-memory allocation from a generic read error.
  if (!ok) {
    popup = Popup::Error;
    // An index build allocates a scan buffer, so it fails the same way lookups
    // do on a fragmented heap — name that rather than a generic error.
    switch (indexResult) {
      case Dictionary::IndexResult::LowMemory:
        popupMsg = StrId::STR_DICT_LOW_MEMORY;
        break;
      case Dictionary::IndexResult::ReadError:
        popupMsg = StrId::STR_DICT_READ_FAILED;
        break;
      case Dictionary::IndexResult::Ok:
      default:
        popupMsg = StrId::STR_DICT_ERROR;  // dict.open() failed, not the index
        break;
    }
  } else {
    switch (result) {
      case Dictionary::LookupResult::Decompress:
        popup = Popup::Error;
        popupMsg = StrId::STR_DICT_DECOMPRESS_ERROR;
        break;
      case Dictionary::LookupResult::LowMemory:
        popup = Popup::Error;
        popupMsg = StrId::STR_DICT_LOW_MEMORY;
        break;
      case Dictionary::LookupResult::ReadError:
        popup = Popup::Error;
        popupMsg = StrId::STR_DICT_READ_FAILED;
        break;
      case Dictionary::LookupResult::NotFound:
      default:
        popup = Popup::NotFound;
        popupMsg = StrId::STR_DICT_NOT_FOUND;
        break;
    }
  }
  popupTime = millis();
  requestUpdate();
}

bool DictionaryWordSelectActivity::hasActionBar() const {
  return mappedInput.hasTouch() && (selectionContext.allowClipping || selectionContext.allowAskAi) && !words.empty();
}

int DictionaryWordSelectActivity::actionBarHeight() const {
  if (!hasActionBar()) return 0;
  const Rect content = UITheme::getContentArea(renderer);
  return ACTION_BAR_HEIGHT + renderer.getScreenHeight() - content.y - content.height;
}

std::string DictionaryWordSelectActivity::buildSelectedText() const {
  if (words.empty()) return {};
  int startIdx = selected;
  int endIdx = selected;
  if (rangeMode && rangeAnchor >= 0 && rangeAnchor < static_cast<int>(words.size())) {
    startIdx = std::min(rangeAnchor, selected);
    endIdx = std::max(rangeAnchor, selected);
  }
  std::vector<std::string_view> tokens;
  tokens.reserve(static_cast<size_t>(endIdx - startIdx + 1));
  for (int i = startIdx; i <= endIdx; ++i) {
    tokens.emplace_back(words[i].text);
  }
  return ClippingStore::joinWords(tokens, ClippingEntry::MAX_TEXT_BYTES + 4);
}

void DictionaryWordSelectActivity::finishWithSelection(const ClippingResult::Action action) {
  if (words.empty()) {
    finish();
    return;
  }
  int startIdx = selected;
  int endIdx = selected;
  if (rangeMode && rangeAnchor >= 0 && rangeAnchor < static_cast<int>(words.size())) {
    startIdx = std::min(rangeAnchor, selected);
    endIdx = std::max(rangeAnchor, selected);
  }
  ClippingResult out;
  out.action = action;
  out.text = buildSelectedText();
  if (out.text.size() > ClippingEntry::MAX_TEXT_BYTES) {
    popup = Popup::Error;
    popupMsg = StrId::STR_CLIPPING_TOO_LONG;
    popupTime = millis();
    requestUpdate();
    return;
  }
  out.startWordIndex = static_cast<uint16_t>(startIdx);
  out.endWordIndex = static_cast<uint16_t>(endIdx);
  out.wordCount = static_cast<uint16_t>(endIdx - startIdx + 1);
  setResult(ActivityResult(std::move(out)));
  finish();
}

bool DictionaryWordSelectActivity::handleActionBarTap(const int x, const int y) {
  if (!hasActionBar()) return false;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int barH = actionBarHeight();
  const int barTop = screenH - barH;
  if (y < barTop || y >= screenH || x < 0 || x >= screenW) return false;

  const int buttonCount = selectionContext.allowAskAi ? 4 : 3;
  const int slot = std::clamp((x * buttonCount) / screenW, 0, buttonCount - 1);
  if (slot == 0) {
    performLookup();
    return true;
  }
  if (slot == 1) {
    if (rangeMode) {
      rangeMode = false;
      rangeAnchor = -1;
    } else {
      rangeMode = true;
      rangeAnchor = selected;
    }
    snapshotIdx = -1;
    requestUpdate();
    return true;
  }
  if (slot == 2) {
    finishWithSelection(ClippingResult::Action::Clip);
    return true;
  }
  if (slot == 3 && selectionContext.allowAskAi) {
    finishWithSelection(ClippingResult::Action::AskAi);
    return true;
  }
  return true;
}

void DictionaryWordSelectActivity::drawActionBar() const {
  if (!hasActionBar()) return;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int barH = actionBarHeight();
  const int barTop = screenH - barH;
  // Labels stay above the strip a rounded or recessed panel hides.
  constexpr int visibleH = ACTION_BAR_HEIGHT;

  renderer.fillRect(0, barTop, screenW, barH, false);
  renderer.fillRect(0, barTop, screenW, 2, true);

  const int buttonCount = selectionContext.allowAskAi ? 4 : 3;
  const char* labels[4] = {tr(STR_LOOKUP), rangeMode ? tr(STR_CANCEL) : tr(STR_SELECT), tr(STR_CLIP),
                           tr(STR_PASSAGE_ASK)};

  const int textH = renderer.getLineHeight(UI_12_FONT_ID);
  const int textY = barTop + (visibleH - textH) / 2;
  for (int i = 0; i < buttonCount; ++i) {
    const int x0 = (screenW * i) / buttonCount;
    const int x1 = (screenW * (i + 1)) / buttonCount;
    const int w = x1 - x0;
    if (i > 0) {
      renderer.fillRect(x0, barTop + 8, 1, visibleH - 16, true);
    }
    const bool activeRange = (i == 1 && rangeMode);
    if (activeRange) {
      renderer.fillRect(x0 + 4, barTop + 6, w - 8, visibleH - 12, true);
    }
    const int tw = renderer.getTextWidth(UI_12_FONT_ID, labels[i], EpdFontFamily::BOLD);
    const int tx = x0 + std::max(4, (w - tw) / 2);
    renderer.drawText(UI_12_FONT_ID, tx, textY, labels[i], !activeRange, EpdFontFamily::BOLD);
  }
}

void DictionaryWordSelectActivity::drawRangeHighlights() {
  if (words.empty()) return;
  const int startIdx = (rangeMode && rangeAnchor >= 0) ? std::min(rangeAnchor, selected) : selected;
  const int endIdx = (rangeMode && rangeAnchor >= 0) ? std::max(rangeAnchor, selected) : selected;
  for (int i = startIdx; i <= endIdx; ++i) {
    const WordBox& word = words[i];
    int hx = word.x - 2;
    int hy = word.y - 2;
    int hw = word.width + 4;
    int hh = lineHeight + 4;
    if (hx < 0) {
      hw += hx;
      hx = 0;
    }
    if (hy < 0) {
      hh += hy;
      hy = 0;
    }
    if (hw > 0 && hh > 0) {
      renderer.fillRect(hx, hy, hw, hh, true);
      renderer.drawText(fontId, word.x, word.y, word.text, false, word.style);
    }
  }
}

void DictionaryWordSelectActivity::loop() {
  if (popup == Popup::NotFound || popup == Popup::Error) {
    if (millis() - popupTime >= POPUP_DURATION_MS) {
      popup = Popup::None;
      requestUpdate();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  if (selectionContext.allowAskAi && !words.empty() &&
      mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, 650)) {
    finishWithSelection(ClippingResult::Action::AskAi);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && !words.empty()) {
    if (selectionContext.allowClipping && !rangeMode) {
      rangeAnchor = selected;
      rangeMode = true;
      snapshotIdx = -1;
      requestUpdate();
    } else if (rangeMode && selectionContext.allowClipping) {
      finishWithSelection(ClippingResult::Action::Clip);
    } else {
      performLookup();
    }
    return;
  }

  if (words.empty()) return;

  // Touch: when the action bar is active, tapping its buttons invokes Lookup /
  // Range / Save / Ask AI, while tapping words on the page moves selection (or
  // extends the range in Range mode). Legacy dictionary mode keeps single-tap
  // immediate lookup.
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTouchDown(tx, ty)) {
    if (hasActionBar() && ty >= renderer.getScreenHeight() - actionBarHeight()) {
      return;
    }
    const int hit = wordAt(tx, ty);
    if (hit >= 0 && hit != selected) {
      selected = hit;
      requestUpdate();
    }
    return;
  }
  if (mappedInput.wasScreenTapped(tx, ty)) {
    if (handleActionBarTap(tx, ty)) {
      return;
    }
    const int hit = wordAt(tx, ty);
    if (hit >= 0) {
      selected = hit;
      if (hasActionBar()) {
        requestUpdate();
      } else {
        performLookup();
      }
    }
    return;
  }

  const bool hasNextWord = selected + 1 < static_cast<int>(words.size());
  const unsigned long now = millis();
  const bool repeat =
      mappedInput.getHeldTime() >= WORD_REPEAT_START_MS && now - lastHorizontalMoveTime >= WORD_REPEAT_INTERVAL_MS;
  const bool moveLeft = mappedInput.wasPressed(MappedInputManager::Button::ScreenLeft) ||
                        (repeat && mappedInput.isPressed(MappedInputManager::Button::ScreenLeft));
  const bool moveRight = mappedInput.wasPressed(MappedInputManager::Button::ScreenRight) ||
                         (repeat && mappedInput.isPressed(MappedInputManager::Button::ScreenRight));
  if (moveLeft && selected > 0) {
    selected--;
    lastHorizontalMoveTime = now;
    requestUpdate();
  } else if (moveRight && hasNextWord) {
    selected++;
    lastHorizontalMoveTime = now;
    requestUpdate();
  } else if (mappedInput.wasPressed(MappedInputManager::Button::ScreenUp)) {
    moveVertical(-1);
  } else if (mappedInput.wasPressed(MappedInputManager::Button::ScreenDown)) {
    moveVertical(1);
  }
}

// Saves the pixels under words[selected]'s highlight box, then draws the
// highlight over them. Returns false when the pixels could not be saved
// (no buffer / oversize box) — the highlight is drawn regardless, but the
// next cursor move must do a full repaint.
bool DictionaryWordSelectActivity::drawHighlightWithSnapshot() {
  const WordBox& word = words[selected];
  int hx = word.x - 2;
  int hy = word.y - 2;
  int hw = word.width + 4;
  int hh = lineHeight + 4;
  // Clamp to the panel so save, draw and restore all use the same box.
  if (hx < 0) {
    hw += hx;
    hx = 0;
  }
  if (hy < 0) {
    hh += hy;
    hy = 0;
  }

  bool saved = false;
  if (snapshot && hw > 0 && hh > 0) {
    saved = renderer.readFramebufferRegion(hx, hy, hw, hh, snapshot.get(), SNAPSHOT_CAPACITY) > 0;
  }
  snapshotX = static_cast<int16_t>(hx);
  snapshotY = static_cast<int16_t>(hy);
  snapshotW = static_cast<int16_t>(hw);
  snapshotH = static_cast<int16_t>(hh);
  snapshotIdx = saved ? selected : -1;

  renderer.fillRect(hx, hy, hw, hh, true);
  renderer.drawText(fontId, word.x, word.y, word.text, false, word.style);
  return saved;
}

// Front-button bar (Back/Confirm/Left/Right). Drawn last on every repaint
// path, including the differential highlight-only path, so it always ends
// up as the top layer even when a highlighted word's box falls under a
// hint's screen area. No side-button hints: the full-bleed reader page has no
// spare gutter for them, so a hint box there would hide text.
void DictionaryWordSelectActivity::drawHints() const {
  // No selectable word on this page: Confirm and navigation are all no-ops
  // (guarded by words.empty() in loop()/performLookup), so only Back does
  // anything and only Back is hinted.
  if (words.empty()) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }
  const auto labels = mappedInput.mapDirectionalLabels(
      tr(STR_BACK),
      selectionContext.allowClipping
          ? (rangeMode ? (selectionContext.allowAskAi ? tr(STR_CLIP_OR_ASK) : tr(STR_CLIP)) : tr(STR_SELECT))
          : tr(STR_LOOKUP),
      tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void DictionaryWordSelectActivity::render(RenderLock&&) {
  // Differential fast path: only the highlight moved and the framebuffer
  // still holds a clean page (no popup or sub-activity since the last full
  // repaint). Restore the pixels under the old highlight, draw the new one,
  // and push — skipping the two-pass page render entirely.
  if (popup == Popup::None && !rangeMode && snapshotIdx >= 0 && !words.empty() && selected != snapshotIdx) {
    renderer.writeFramebufferRegion(snapshotX, snapshotY, snapshotW, snapshotH, snapshot.get());
    // The full path's PrewarmScope cleared the glyph cache on exit; batch-load
    // just the highlighted word's glyphs before drawing them white-on-black.
    renderer.getFontCacheManager()->prewarmCache(
        fontId, words[selected].text, static_cast<uint8_t>(1u << (static_cast<uint8_t>(words[selected].style) & 0x03)));
    if (drawHighlightWithSnapshot()) {
      if (hasActionBar()) {
        drawActionBar();
      } else {
        drawHints();
      }
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      return;
    }
    // Snapshot failed (oversize box) — fall through to a full repaint.
  }

  renderer.clearScreen();

  // Same prewarm-scan-then-render pass the reader uses, so SD-card fonts hit
  // the in-RAM glyph cache during the real draw.
  auto* fcm = renderer.getFontCacheManager();
  auto scope = fcm->createPrewarmScope();
  page->render(renderer, fontId, marginLeft, marginTop);
  scope.endScanAndPrewarm();
  page->render(renderer, fontId, marginLeft, marginTop);

  if (!words.empty()) {
    if (rangeMode) {
      snapshotIdx = -1;
      drawRangeHighlights();
    } else {
      drawHighlightWithSnapshot();
    }
  }

  if (hasActionBar()) {
    drawActionBar();
  } else {
    drawHints();
  }

  if (popup != Popup::None) {
    // The popup overdraws the page, so the snapshot no longer matches the
    // framebuffer — force the next render onto the full-repaint path.
    snapshotIdx = -1;
    // drawPopup overlays the framebuffer and refreshes the display itself.
    // I18N.get directly: tr() only accepts literal key names.
    GUI.drawPopup(renderer, I18N.get(popupMsg));
    return;
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
