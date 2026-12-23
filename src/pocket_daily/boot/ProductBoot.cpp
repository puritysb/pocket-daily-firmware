#include "pocket_daily/boot/ProductBoot.h"

#include <Arduino.h>
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <cstring>

#include "SilentRestart.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/PocketProfileStore.h"
#include "pocket_daily/home/HomeDrawing.h"
#include "pocket_daily/live_studio/NetHealth.h"
#include "pocket_daily/nearby_sync/ExchangeWindow.h"
#include "util/PowerWakeCue.h"
#ifdef ENABLE_DEV_REMOTE_FLASH
#include "pocket_daily/product_identity.h"
#endif

#include "KoreanStarter.generated.h"
#include "StarterFont.h"

namespace {
GfxRenderer* bootRenderer = nullptr;
const bool* deepSleepLatch = nullptr;
}  // namespace

namespace PocketDaily::Boot {

void begin(GfxRenderer& renderer, const bool& deepSleepInProgress) {
  bootRenderer = &renderer;
  deepSleepLatch = &deepSleepInProgress;
}

void beginNetHealth() { PocketDaily::NetHealth::begin(); }

void loadPersistedState(bool isX3) {
  // Persisted Pocket Daily profile, loaded once into RAM so Home and sleep
  // never parse SD.
  using namespace DailyProfile;
  auto initial = defaults();
  if (isX3) {
    initial.homeItems[0] = HomeItem::ReadingShelf;
  } else if (BoardConfig::isX4Classic()) {
    initial.homeItems[0] = HomeItem::ReadingList;
  } else if (BoardConfig::isSticky()) {
    initial.homeItems[0] = HomeItem::Reading;
    initial.homeWidgets[0] = HomeWidget::Photo;
    initial.homeWidgets[1] = HomeWidget::Book;
    initial.homeWidgetCount = 2;
  } else if (BoardConfig::isEegoA4()) {
    initial.homeItems[0] = HomeItem::Reading;
  } else if (!BoardConfig::isX4Pro()) {
    initial.homeItems[0] = HomeItem::Reading;
    initial.homeItems[1] = HomeItem::ClockCompact;
    initial.homeCount = 2;
  }
  loadAtBoot(initial);
}

void paintWakeCue(GfxRenderer& renderer, const bool isX3) {
  if (isX3) PowerWakeCue::drawOnDevice(renderer, tr(STR_POCKET_WAKE_READ), true);
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const int lineS = renderer.getLineHeight(SMALL_FONT_ID);
  // Covers the Daily Brief status line (pageH - lineS - 12) with margin.
  // The lowest strip and the corners of a rounded panel (EEGO A4) are hidden:
  // grow the band and center its content in the visible part.
  const int hidden = PocketDaily::HomeDraw::panelInsets(renderer).bottom;
  const int visibleH = lineS + 22;
  const int bandH = visibleH + hidden;
  const int top = h - bandH;
  renderer.fillRect(0, top, w, bandH, true);
  renderer.drawLine(0, top, w - 1, top, 2, false);

  // Same power glyph as the sleep cue, in knockout white.
  const int cx = 26 + hidden;
  const int cy = top + visibleH / 2 + 1;
  renderer.drawLine(cx, cy - 9, cx, cy + 1, 2, false);
  renderer.drawLine(cx - 5, cy - 6, cx - 9, cy - 2, 2, false);
  renderer.drawLine(cx - 9, cy - 2, cx - 9, cy + 4, 2, false);
  renderer.drawLine(cx - 9, cy + 4, cx - 5, cy + 8, 2, false);
  renderer.drawLine(cx - 5, cy + 8, cx + 5, cy + 8, 2, false);
  renderer.drawLine(cx + 5, cy + 8, cx + 9, cy + 4, 2, false);
  renderer.drawLine(cx + 9, cy + 4, cx + 9, cy - 2, 2, false);
  renderer.drawLine(cx + 9, cy - 2, cx + 5, cy - 6, 2, false);

  // Built-in fonts cover ASCII only and no SD font may load on this path, so a
  // non-ASCII translation falls back to English rather than drawing blanks.
  const char* label = tr(STR_POCKET_WAKING);
  for (const char* p = label; *p; ++p)
    if (static_cast<unsigned char>(*p) >= 0x80) {
      label = "Waking up";
      break;
    }
  const int textX = cx + 22;
  renderer.drawText(SMALL_FONT_ID, textX, top + (visibleH - lineS) / 2, label, false, EpdFontFamily::BOLD);
  const int dotsX = textX + renderer.getTextWidth(SMALL_FONT_ID, label, EpdFontFamily::BOLD) + 8;
  for (int i = 0; i < 3; ++i) renderer.fillRect(dotsX + i * 9, cy + 2, 4, 4, false);
}

#ifdef ENABLE_DEV_REMOTE_FLASH
bool requestDevSyncSta() { return requestDevStaReturn(DevBootReturn::SyncSta); }
bool requestDevStaReturn(DevBootReturn target) {
  if (target != DevBootReturn::SyncSta && target != DevBootReturn::FileTransferSta) return false;
  const uint8_t expected = target == DevBootReturn::SyncSta ? 'S' : '1';
  {
    HalFile marker;
    const uint8_t mode = expected;
    if (!Storage.openFileForWrite("DEVUSB", PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER, marker) ||
        marker.write(&mode, 1) != 1)
      return false;
  }
  HalFile marker = Storage.open(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER);
  uint8_t mode = 0;
  return marker && marker.size() == 1 && marker.read(&mode, 1) == 1 && mode == expected;
}
#endif

DevBootReturn consumeDevBootReturn() {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (!Storage.exists(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER)) return DevBootReturn::None;
  DevBootReturn target = DevBootReturn::None;
  {
    HalFile marker = Storage.open(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER);
    char value = 0;
    if (marker && marker.size() == 1 && marker.read(&value, 1) == 1) target = decodeDevBootMarker(&value, 1);
  }
  if (!Storage.remove(PocketDaily::DEV_BOOT_FILE_TRANSFER_MARKER)) {
    LOG_ERR("MAIN", "Could not consume dev boot marker; skipping automatic return");
    return DevBootReturn::None;
  }
  return target;
#else
  return DevBootReturn::None;
#endif
}

static bool unpackHangul(HalFile& file) {
  using namespace KoreanStarter;
  InflateReader reader;
  constexpr size_t block = 4096;
  std::unique_ptr<uint8_t[]> buffer(new (std::nothrow) uint8_t[block]);
  if (!buffer || !reader.init(true)) return false;
  reader.setSource(compressed, sizeof(compressed));
  size_t written = 0;
  uint32_t a = 1, b = 0;
  while (true) {
    size_t count = 0;
    const auto status = reader.readAtMost(buffer.get(), block, &count);
    if (status == InflateStatus::Error || count > size - written || file.write(buffer.get(), count) != count)
      return false;
    for (size_t i = 0; i < count; ++i) {
      a = (a + buffer[i]) % 65521;
      b = (b + a) % 65521;
    }
    written += count;
    if (status == InflateStatus::Done) return written == size && ((b << 16) | a) == checksum;
    if (!count) return false;
  }
}

void installKoreanFont() {
  constexpr char path[] = "/.fonts/PocketHangul/PocketHangul_12.cpfont";
  constexpr char temp[] = "/.fonts/PocketHangul/.install.tmp";
  constexpr char notice[] = "/.fonts/PocketHangul/OFL.txt";
  if (Storage.exists(path) || Storage.exists("/fonts/PocketHangul")) return;
  for (const char* dir : {"/.fonts", "/.fonts/PocketHangul"}) {
    if (!Storage.exists(dir) && !Storage.mkdir(dir)) return;
  }
  HalFile file;
  if (!Storage.openFileForWrite("FONT", notice, file)) return;
  constexpr auto length = sizeof(KoreanStarter::notice) - 1;
  const bool licensed = file.write(KoreanStarter::notice, length) == length;
  file.close();
  if (!licensed || !Storage.openFileForWrite("FONT", temp, file)) return;
  const bool complete = unpackHangul(file);
  file.close();
  if (!complete || !Storage.rename(temp, path)) {
    Storage.remove(temp);
    LOG_ERR("FONT", "PocketHangul installation failed");
  }
}

void installJapaneseFont() {
  static constexpr char kHiddenRoot[] = "/.fonts";
  static constexpr char kVisibleRoot[] = "/fonts";
  static constexpr char kFamily[] = "PocketSansJP";
  static constexpr char kFilename[] = "PocketSansJP_12.cpfont";
  static constexpr char kRevision[] = "3\n";

  const char* root = Storage.exists("/fonts/PocketSansJP") ? kVisibleRoot : kHiddenRoot;
  char familyDir[64];
  char finalPath[96];
  char tempPath[96];
  char revisionPath[96];
  snprintf(familyDir, sizeof(familyDir), "%s/%s", root, kFamily);
  snprintf(finalPath, sizeof(finalPath), "%s/%s", familyDir, kFilename);
  snprintf(tempPath, sizeof(tempPath), "%s/%s.tmp", familyDir, kFilename);
  snprintf(revisionPath, sizeof(revisionPath), "%s/.pocket-revision", familyDir);

  // OTA replaces this embedded, content-derived subset whenever its revision
  // changes. Merely checking for file existence left the original 16-word font
  // installed forever even after the learning deck grew to 612 records.
  if (Storage.exists(finalPath)) {
    char installedRevision[sizeof(kRevision)] = {};
    HalFile revisionFile;
    if (Storage.openFileForRead("FONT", revisionPath, revisionFile) &&
        revisionFile.read(installedRevision, sizeof(kRevision) - 1) == sizeof(kRevision) - 1 &&
        memcmp(installedRevision, kRevision, sizeof(kRevision) - 1) == 0) {
      return;
    }
  }

  if (!Storage.exists(root) && !Storage.mkdir(root)) return;
  if (!Storage.exists(familyDir) && !Storage.mkdir(familyDir)) return;

  HalFile file;
  if (!Storage.openFileForWrite("FONT", tempPath, file)) return;
  const bool complete = StarterFont::unpack(file, StarterFont::compressed, sizeof(StarterFont::compressed));
  file.close();
  if (!complete) {
    Storage.remove(tempPath);
    LOG_ERR("FONT", "Pocket JP install incomplete");
    return;
  }
  Storage.remove(finalPath);
  if (!Storage.rename(tempPath, finalPath)) {
    Storage.remove(tempPath);
    return;
  }

  HalFile revisionFile;
  if (Storage.openFileForWrite("FONT", revisionPath, revisionFile)) {
    revisionFile.write(kRevision, sizeof(kRevision) - 1);
  }
  LOG_INF("FONT", "Installed Pocket Japanese subset (%u bytes)", StarterFont::size);
}

}  // namespace PocketDaily::Boot

// Pocket destinations use the shared restart record to preserve the live frontlight.
void silentRestartToPocketDaily() {
  if (deepSleepLatch && *deepSleepLatch) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(PocketDaily::Boot::kRebootTargetPocketDaily);
  LOG_DBG("MAIN", "Silent restart (target=Pocket Daily)");
  GUI.drawPopup(*bootRenderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToPocketNearbySync() {
  if (deepSleepLatch && *deepSleepLatch) return;  // sleeping supersedes the heap-defrag reboot
  // The Nearby Sync screen owns BLE: end any Reading Sync window first.
  Pocket::NearbySync::Window::close(Pocket::NearbySync::Window::CloseReason::RADIO_OWNER);
  armSilentReboot(PocketDaily::Boot::kRebootTargetPocketNearbySync);
  LOG_DBG("MAIN", "Silent restart (target=Pocket Nearby Sync)");
  GUI.drawPopup(*bootRenderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}
