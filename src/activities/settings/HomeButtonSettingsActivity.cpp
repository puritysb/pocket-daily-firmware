#include "HomeButtonSettingsActivity.h"

#include <HalFrontlight.h>

#include <utility>

#include "components/UITheme.h"

namespace fui = freeink::ui;

namespace {
constexpr int lightAction = static_cast<int>(HomeButtonAction::ToggleFrontlight);

// An A4 Lite has the Home key but no light, so the stored light action (the
// double-tap default) does nothing there and reads as Ignore.
int availableAction(const uint8_t stored) {
  if (stored >= static_cast<uint8_t>(HomeButtonAction::Count)) return 0;
  if (stored == lightAction && !Frontlight.present()) return static_cast<int>(HomeButtonAction::Ignore);
  return stored;
}
}  // namespace

bool HomeButtonSettingsActivity::handleCustomInput() {
  return optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void HomeButtonSettingsActivity::activateIndex(int index) {
  if (index < 0 || index >= listCount() || optionPopup.isActive()) return;
  mappedInput.resetHomeButtonInput();
  app.clearTapFlash();
  nav.selected = index;
  const auto field = home_button::FIELDS[index];
  const uint8_t value = SETTINGS.*field;
  const int current = availableAction(value);
  const bool hideLight = !Frontlight.present();
  StrId labels[static_cast<int>(HomeButtonAction::Count)];
  int count = 0;
  for (int action = 0; action < static_cast<int>(HomeButtonAction::Count); ++action)
    if (!hideLight || action != lightAction) labels[count++] = home_button::ACTION_LABELS[action];
  const int shown = hideLight && current > lightAction ? current - 1 : current;
  optionPopup.show(home_button::GESTURE_LABELS[index], labels, count, shown, [field, hideLight](int selected) {
    const int action = hideLight && selected >= lightAction ? selected + 1 : selected;
    SETTINGS.*field = static_cast<uint8_t>(action);
    SETTINGS.saveToFile();
  });
  requestUpdate();
}

void HomeButtonSettingsActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

void HomeButtonSettingsActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  for (int i = 0; i < listCount(); ++i) {
    rows[i].label = I18N.get(home_button::GESTURE_LABELS[i]);
    rows[i].actionValue = static_cast<int16_t>(i);
    rows[i].value = I18N.get(home_button::ACTION_LABELS[availableAction(SETTINGS.*home_button::FIELDS[i])]);
  }
  fui::ListProps props;
  props.items = rows;
  props.count = listCount();
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  // Keep the gesture name and its current action at the same visual weight.
  props.labelText = screen.theme().smallText;
  // A default smallText style is treated as inherited by screen.list().
  props.labelText.maxLines = 2;
  syncListViewport(screen, props);
  screen.list(props);
}
