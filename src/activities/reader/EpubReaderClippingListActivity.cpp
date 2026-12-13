#include "EpubReaderClippingListActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <SdCardFontSystem.h>

#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"

namespace fui = freeink::ui;
void EpubReaderClippingListActivity::onEnter() {
  RenderLock lock(*this);
  UiListActivity::onEnter();
  readerUiFontOwner = sdFontSystem.beginReaderOverlayUiFont(renderer);
  reload();
}
void EpubReaderClippingListActivity::reload() {
  rows.clear();
  failed = !ClippingFile::loadBook(book, skip, window, entries, more);
  if (failed) return;
  auto append = [this](const char* label) {
    fui::ListItem item{};
    item.label = label;
    item.actionValue = static_cast<int16_t>(rows.size());
    rows.push_back(item);
  };
  if (skip) append(tr(STR_PREV_PAGE));
  for (auto& e : entries) append(e.text.c_str());
  if (more) append(tr(STR_NEXT_PAGE));
  nav.selected = skip && !entries.empty() ? 1 : 0;
  if (listCount()) nav.follow(listCount());
}
void EpubReaderClippingListActivity::activateIndex(int index) {
  if (index < 0 || index >= listCount() || confirmPopup.isActive()) return;
  app.clearTapFlash();
  if (skip && index == 0)
    skip -= window;
  else if (more && index == listCount() - 1)
    skip += window;
  else {
    const auto& e = entries[index - (skip ? 1 : 0)];
    ProgressChangeResult result{};
    result.spineIndex = e.spineIndex;
    result.page = e.page;
    result.xpath = e.xpointer;
    result.percentage = e.percent / 100.0f;
    result.hasSavedProgress = !result.xpath.empty();
    setResult(std::move(result));
    finish();
    return;
  }
  reload();
  requestUpdate();
}
void EpubReaderClippingListActivity::onRowLongPress(int index) {
  index -= skip ? 1 : 0;
  if (failed || index < 0 || index >= static_cast<int>(entries.size()) || confirmPopup.isActive()) return;
  app.clearTapFlash();
  const char* options[] = {tr(STR_CANCEL), tr(STR_DELETE)};
  confirmPopup.show(tr(STR_DELETE_CLIPPING_CONFIRM), options, 2, 0, [this, index](int choice) {
    if (choice == 1) {
      if (ClippingFile::removeById(entries[index].id)) {
        if (skip && entries.size() == 1 && !more) skip -= window;
        reload();
      } else {
        rows.clear();
        failed = true;
      }
    }
    requestUpdate();
  });
  requestUpdate();
}
bool EpubReaderClippingListActivity::handleCustomInput() {
  return confirmPopup.handleInput(mappedInput, [this] { requestUpdate(); });
}
bool EpubReaderClippingListActivity::handleButtons() {
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, 700)) {
    onRowLongPress(nav.selected);
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }
  return false;
}
void EpubReaderClippingListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content: the safe area minus the title band render() paints.
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)), static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (rows.empty() || failed) {
    screen.centeredText(failed ? tr(STR_CLIPPING_DELETE_FAILED) : tr(STR_NO_CLIPPINGS), screen.theme().bodyText);
    return;
  }

  // This hint names a physical button, so omit it on touch boards.
  if (!mappedInput.hasTouch()) {
    const int helpLineHeight = renderer.getLineHeight(SMALL_FONT_ID);
    const fui::Rect band = screen.takeBottom(static_cast<int16_t>(helpLineHeight + metrics.verticalSpacing));
    GUI.drawHelpText(renderer, Rect{band.x, band.y + metrics.verticalSpacing, band.width, helpLineHeight},
                     tr(STR_HOLD_OPEN_FOR_ACTIONS));
  }

  fui::ListProps props;
  props.items = rows.data();
  props.count = static_cast<uint16_t>(rows.size());
  props.action = ACTION_ROW;
  // Tap opens; long-press shows bookmark actions (physical buttons stay in loop()).
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  syncListViewport(screen, props);
  screen.list(props);
}

void EpubReaderClippingListActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto orientation = renderer.getOrientation();
  // Landscape orientation: reserve a horizontal gutter for button hints.
  const bool isLandscapeCw = orientation == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orientation == GfxRenderer::Orientation::LandscapeCounterClockwise;
  // Inverted portrait: reserve vertical space for hints at the top.
  const bool isPortraitInverted = orientation == GfxRenderer::Orientation::PortraitInverted;
  const int hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? 40 : 0;
  // Landscape CW places hints on the left edge; CCW keeps them on the right.
  const int contentX = isLandscapeCw ? hintGutterWidth : 0;
  const int contentWidth = pageWidth - hintGutterWidth;
  const int contentY = isPortraitInverted ? 50 : 0;

  // Manual centering to honor content gutters.
  const int titleX =
      contentX + (contentWidth - renderer.getTextWidth(UI_12_FONT_ID, tr(STR_CLIPPINGS), EpdFontFamily::BOLD)) / 2;
  renderer.drawText(UI_12_FONT_ID, titleX, 15 + contentY, tr(STR_CLIPPINGS), true, EpdFontFamily::BOLD);

  renderUi();

  if (confirmPopup.processRender(renderer, mappedInput)) return;

  const auto confirmLabel = rows.size() > 0 ? tr(STR_SELECT) : "";
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}

void EpubReaderClippingListActivity::onExit() {
  if (readerUiFontOwner) {
    sdFontSystem.endReaderOverlayUiFont(readerUiFontOwner);
    readerUiFontOwner = 0;
  }
  UiListActivity::onExit();
}
