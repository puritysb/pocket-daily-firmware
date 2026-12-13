#pragma once
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "pocket_daily/clippings/ClippingFile.h"

class EpubReaderClippingListActivity final : public UiListActivity {
 public:
  EpubReaderClippingListActivity(GfxRenderer& renderer, MappedInputManager& input, const std::string& path)
      : UiListActivity("EpubReaderClippings", renderer, input, true), book(path) {}
  void onEnter() override;
  void onExit() override;
  void render(RenderLock&&) override;

 private:
  static constexpr size_t window = 6;
  std::string book;
  size_t skip = 0;
  bool more = false;
  bool failed = false;
  uint32_t readerUiFontOwner = 0;
  std::vector<ClippingEntry> entries;
  std::vector<freeink::ui::ListItem> rows;
  OptionPopup confirmPopup;
  void reload();
  int listCount() const override { return static_cast<int>(rows.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
  bool handleCustomInput() override;
  bool handleButtons() override;
};
