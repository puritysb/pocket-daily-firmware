#pragma once
#include "HostHome.h"
#include "pocket_daily/home/FittedCover.h"
#include "pocket_daily/home/SyncCoverCache.h"
#include "pocket_daily/preview/LayoutInputs.h"
namespace PocketUIHost {
struct SyncCoverImage {
  PocketDaily::Preview::LayoutInputs::Cover asset;
  PocketDaily::Home::SyncCover::Source source;
  PocketDaily::Home::SyncCover::Mask mask;
  std::vector<uint8_t> rows;
};
struct HomeCoverImage {
  PocketDaily::Home::FittedCover record{};
  std::vector<uint8_t> bmp;
  uint32_t width = 0, height = 0;
};
struct RecentCovers {
  HomeCoverImage* home = nullptr;
  const uint8_t* bytes[4]{};
  size_t sizes[4]{};
  const std::vector<SyncCoverImage>* sync = nullptr;
};
bool renderReaderLayout(GfxRenderer& renderer, const PocketDaily::Preview::LayoutInputs& inputs,
                        const PocketDaily::DailyProfile::Profile& profile, const UserCards& cards, bool brief,
                        bool sleepCover, bool actual = false, bool wakeIndicator = false,
                        const uint8_t* cover = nullptr, size_t coverSize = 0, bool fullScreenCover = false,
                        bool coverFillAndBattery = false, bool wholeCover = false, const RecentCovers* recent = nullptr,
                        uint32_t selected = 0, uint32_t date = 0, uint32_t interfaceRevision = 0,
                        bool classicKeys = false, bool moreKey = false);
}  // namespace PocketUIHost
