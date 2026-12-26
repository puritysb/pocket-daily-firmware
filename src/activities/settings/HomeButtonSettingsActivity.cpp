#include "HomeButtonSettingsActivity.h"

#include <HalFrontlight.h>

#include <utility>

#include "components/UITheme.h"
#include "util/HomeButtonOptions.h"

namespace fui = freeink::ui;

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
  const HomeButtonOptions options(Frontlight.present());
  StrId labels[static_cast<int>(HomeButtonAction::Count)];
  for (int row = 0; row < options.count(); ++row) {
    labels[row] = home_button::ACTION_LABELS[options.actionAt(row)];
  }
  optionPopup.show(home_button::GESTURE_LABELS[index], labels, options.count(), options.rowFor(value),
                   [field, options](int selected) {
                     const auto action = options.actionAt(selected);
                     if (SETTINGS.*field == action) return;
                     SETTINGS.*field = action;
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
  const HomeButtonOptions options(Frontlight.present());
  for (int i = 0; i < listCount(); ++i) {
    rows[i].label = I18N.get(home_button::GESTURE_LABELS[i]);
    rows[i].actionValue = static_cast<int16_t>(i);
    rows[i].value = I18N.get(home_button::ACTION_LABELS[options.availableAction(SETTINGS.*home_button::FIELDS[i])]);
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
