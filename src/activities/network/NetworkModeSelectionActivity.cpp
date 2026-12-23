#include "NetworkModeSelectionActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "pocket_daily/home/HomeDrawing.h"
#include "util/UiCjkFont.h"

namespace fui = freeink::ui;
namespace TouchFooter = PocketDaily::HomeDraw;

namespace {
struct ModeRow {
  NetworkMode mode;
  StrId label;
  StrId desc;
  UIIcon icon;
};

constexpr ModeRow POCKET_ROWS[] = {
    {NetworkMode::JOIN_NETWORK, StrId::STR_POCKET_WIFI, StrId::STR_POCKET_WIFI_DESC, UIIcon::Wifi},
    {NetworkMode::CREATE_HOTSPOT, StrId::STR_POCKET_DIRECT, StrId::STR_POCKET_DIRECT_DESC, UIIcon::Hotspot},
    {NetworkMode::CHECK_FOR_UPDATES, StrId::STR_CHECK_UPDATES, StrId::STR_POCKET_UPDATE_DESC, UIIcon::Settings},
};

constexpr ModeRow MODE_ROWS[] = {
    {NetworkMode::POCKET_APP, StrId::STR_POCKET_DAILY_APP, StrId::STR_SEND_APP, UIIcon::Recent},
    {NetworkMode::JOIN_NETWORK, StrId::STR_JOIN_NETWORK, StrId::STR_JOIN_DESC, UIIcon::Wifi},
    {NetworkMode::CONNECT_CALIBRE, StrId::STR_CALIBRE_WIRELESS, StrId::STR_CALIBRE_DESC, UIIcon::Library},
    {NetworkMode::CREATE_HOTSPOT, StrId::STR_CREATE_HOTSPOT, StrId::STR_HOTSPOT_DESC, UIIcon::Hotspot},
    {NetworkMode::OPDS_BROWSER, StrId::STR_OPDS_BROWSER, StrId::STR_OPDS_DESC, UIIcon::Book},
#if FREEINK_CAP_USB_MSC
    {NetworkMode::USB_DRIVE, StrId::STR_USB_DRIVE, StrId::STR_USB_DRIVE_DESC, UIIcon::Usb},
#endif
};
static_assert(sizeof(MODE_ROWS) / sizeof(MODE_ROWS[0]) == NetworkModeSelectionActivity::MAX_ITEM_COUNT);
static_assert(sizeof(POCKET_ROWS) / sizeof(POCKET_ROWS[0]) <= NetworkModeSelectionActivity::MAX_ITEM_COUNT);
}  // namespace

NetworkModeSelectionActivity::NetworkModeSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                           bool pocketSync)
    : UiListActivity("NetworkModeSelection", renderer, mappedInput), pocketSync(pocketSync) {
  const auto appendRow = [this](const ModeRow& row) {
    fui::ListItem item;
    item.label = I18N.get(row.label);
    item.subtitle = I18N.get(row.desc);
    item.icon = listIconFor(row.icon, 32);  // subtitle rows carry the larger icon
    item.actionValue = static_cast<int16_t>(rowCount_);
    rowModes_[rowCount_] = row.mode;
    rowItems_[rowCount_++] = item;
  };
  if (pocketSync) {
    for (const ModeRow& row : POCKET_ROWS) appendRow(row);
    return;
  }
  // Home shows OPDS in its Plugins slot while plugins are off and a server
  // exists, so the row is listed here only in the other cases.
  const bool opdsOnHome = !SETTINGS.pluginsEnabled && OPDS_STORE.hasServers();
  // Static for the screen's lifetime, so built once here rather than every
  // buildScreen() call.
  for (const ModeRow& row : MODE_ROWS) {
    if (row.mode == NetworkMode::OPDS_BROWSER && opdsOnHome) continue;
    appendRow(row);
  }
}

int NetworkModeSelectionActivity::listCount() const { return rowCount_; }

const char* NetworkModeSelectionActivity::headerTitle() const {
  return pocketSync ? tr(STR_POCKET_CONNECT_TITLE) : tr(STR_FILE_TRANSFER);
}

void NetworkModeSelectionActivity::activateIndex(const int index) {
  // Selection leaves this screen; a lingering flash would gray an unrelated
  // element on the next render.
  if (index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  nav.selected = index;

  onModeSelected(rowModes_[index]);
}

void NetworkModeSelectionActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int footerHeight = usesTouchFooter()
                               ? renderer.getScreenHeight() -
                                     TouchFooter::touchActionsTop(renderer, TouchFooter::TouchActionLayout::FullWidth)
                               : metrics.buttonHintsHeight;
  // Content below the GUI.drawHeader band, above the button hints.
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(footerHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // rowItems_ was built once in the constructor and is reused here on every
  // repaint.
  fui::ListProps props;
  props.items = rowItems_;
  props.count = static_cast<uint16_t>(rowCount_);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.subtitleText = screen.theme().smallText;
  props.subtitleText.maxLines = 2;
  if (usesTouchFooter()) {
    // Rows match the Exit button, without the strip a rounded panel hides.
    props.rowHeight = static_cast<int16_t>(footerHeight - TouchFooter::panelInsets(renderer).bottom);
    props.rowGap = static_cast<int16_t>(metrics.verticalSpacing);
  }
  syncListViewport(screen, props);
  screen.list(props);
}

bool NetworkModeSelectionActivity::usesTouchFooter() const { return pocketSync && mappedInput.hasTouch(); }

bool NetworkModeSelectionActivity::handleCustomInput() {
  int x = 0;
  int y = 0;
  if (!usesTouchFooter() || !mappedInput.wasScreenTapped(x, y) ||
      TouchFooter::touchActionAt(renderer, x, y, TouchFooter::TouchActionLayout::FullWidth) < 0)
    return false;
  app.clearTapFlash();
  onCancel();
  return true;
}

void NetworkModeSelectionActivity::drawFooter() {
  if (!usesTouchFooter()) {
    UiListActivity::drawFooter();
    return;
  }
  const TouchFooter::FontResolver fonts{
      &renderer, [](void* context, const char* text, int fallback, EpdFontFamily::Style style) {
        return UiCjkFont::fontForText(*static_cast<GfxRenderer*>(context), text, fallback, style);
      }};
  TouchFooter::drawTouchActions(renderer, fonts, tr(STR_BACK), nullptr, nullptr, nullptr,
                                TouchFooter::TouchActionLayout::FullWidth);
}

void NetworkModeSelectionActivity::onModeSelected(NetworkMode mode) {
  setResult(NetworkModeResult{mode});
  finish();
}

void NetworkModeSelectionActivity::onCancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}
