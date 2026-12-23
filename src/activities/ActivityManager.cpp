#include "ActivityManager.h"

#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <Memory.h>
#include <VectorFontSupport.h>

#include <algorithm>
#include <utility>

#include "Activity.h"
#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "OpdsServerStore.h"
#include "SdCardFontSystem.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "home/ArticlesActivity.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "library/LibraryListActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "pocket_daily/PocketDailyActivity.h"
#include "pocket_daily/live_studio/DevTrace.h"
#include "pocket_daily/nearby_sync/ExchangeWindow.h"
#include "pocket_daily/nearby_sync/KeyboardRemote.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "util/BmpViewerActivity.h"
#include "util/FrontlightPanelActivity.h"
#include "util/FullScreenMessageActivity.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

ActivityManager::ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
  assert(renderingMutex != nullptr && "Failed to create rendering mutex");
  stackActivities.reserve(10);
}

ActivityManager::~ActivityManager() { assert(false); /* should never be called */ }

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS
  // FreeType rasterization runs on this task, and the deepest observed chain
  // is a glyph fault DURING LAYOUT: expat + parser + line-layout frames
  // (~3.5KB on Xtensa) with the scan converter's FT_RENDER_POOL_SIZE (4KB)
  // stack-resident band pool on top — a measured ~8KB peak that trips the
  // canary on an 8KB stack. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 16384;
#else
  constexpr uint32_t renderTaskStackBytes = 12288;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    // Only a render that starts after the request can satisfy a synchronous
    // waiter. A request made during render() belongs to the next notification.
    taskENTER_CRITICAL(&activityManagerSpinlock);
    const TaskHandle_t waiter = waitingTaskHandle;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    // A terminal sleep transition can return the framebuffer to the radio.
    // Test under the same lock as its release, including queued notifications.
    if (currentActivity && (renderer.hasFrameBuffer() || Pocket::KeyboardRemote::streaming())) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      DEV_TRACE(PocketDaily::DevTrace::RENDER_START);
      // Night mode is a global output polarity applied to every activity.
      // The sleep screen forces normal polarity itself (SleepActivity).
      display.setInverted(SETTINGS.screenInverted != 0);
      const uint32_t renderingVisit = screenVisit;
      currentActivity->render(std::move(lock));
#ifdef ENABLE_DEV_REMOTE_FLASH
      if (currentActivity->name == "PocketDaily") {
        Pocket::NearbySync::Window::noteHomeReturn(Pocket::NearbySync::Stats::ReturnStage::HomePainted);
      }
#endif
      DEV_TRACE(PocketDaily::DevTrace::RENDER_DONE);
      completedRenders.fetch_add(1, std::memory_order_acq_rel);
      const UBaseType_t stackHeadroom = uxTaskGetStackHighWaterMark(nullptr);
      if (stackHeadroom < 1024)
        LOG_ERR("ACT", "Render stack headroom low: %uB", (unsigned)stackHeadroom);
      else
        LOG_DBG("ACT", "Render stack min-free: %uB", (unsigned)stackHeadroom);
      paintedVisit.store(renderingVisit, std::memory_order_release);
    }
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    if (waiter) {
      taskENTER_CRITICAL(&activityManagerSpinlock);
      waitingTaskHandle = nullptr;
      taskEXIT_CRITICAL(&activityManagerSpinlock);
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  // goToSleep() uses this loop to install SleepActivity synchronously. Input
  // must not discard that transition or replace it with a navigation action.
  const bool enteringSleep = pendingAction == PendingAction::ReplaceForSleep;
  if (!enteringSleep && mappedInput.consumeSuppressedRelease()) return;

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    currentActivity->loop();
    // An exclusive-storage activity must restart rather than navigate away:
    // processing a pending action here could re-enable filesystem users while
    // the USB host still owns the raw SD card.
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  // Radio shutdown can defer a screen change after the outgoing activity has released its resources.
  if (!enteringSleep && currentActivity && pendingAction == PendingAction::None) {
    if (mappedInput.wasHomeGesture() &&
        (!currentActivity->isHomeActivity() || SETTINGS.startupApp == CrossPointSettings::STARTUP_POCKET_DAILY)) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goToDefaultHome();
      return;
    }

    // Tap-first control-center entry: a tap on the status-bar band of the
    // top-level tab screens opens it, mirroring the top-edge swipe (which some
    // panels' etched glass makes unreliable). The reader keeps its clean page
    // (no status bar there to tap). Touch boards only, like the swipe itself.
    bool statusBarTap = false;
    if (mappedInput.hasTouch() &&
        (currentActivity->name == "Home" || currentActivity->name == "FileBrowser" ||
         currentActivity->name == "Settings" || currentActivity->name == "NetworkModeSelection")) {
      int tx = 0;
      int ty = 0;
      // The header back button shares this band; its taps stay Back.
      statusBarTap = mappedInput.wasScreenTapped(tx, ty) && ty < 44 && !HeaderBackTapTarget::contains(tx, ty);
    }
    if (mappedInput.hasTouch() && currentActivity->name != "FrontlightPanel" &&
        (statusBarTap || mappedInput.wasLightPanelGesture())) {
      haptic_feedback::touchAction();
      pushActivity(std::make_unique<FrontlightPanelActivity>(renderer, mappedInput));
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  bool closedBook = false;
  while (pendingAction != PendingAction::None) {
    // The page turner's radio gives its heap back before the next screen allocates. Its teardown
    // can span loop passes and runs outside the render lock.
    if (pendingAction != PendingAction::ReplaceForSleep &&
        !bleturner::beforeScreenChange(0, pendingActivity && pendingActivity->isReaderActivity())) {
      return;
    }
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ++screenVisit;
      ActivityResult pendingResult = std::move(currentActivity->result);
      closedBook = closedBook || currentActivity->isReaderActivity();

      // A missing book can pop the reader before it paints over the A4 splash.
      const bool cleanHome = BoardConfig::isEegoA4() && stackActivities.empty() && currentActivity->isReaderActivity();
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goToDefaultHome(cleanHome);
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched.
      // Pocket Reading Sync: a screen that does not tolerate the radio (a book,
      // a Wi-Fi mode, the Nearby Sync screen, any dialog that may need the
      // heap) gets NimBLE released before it is constructed further.
      closeExchangeWindowFor(*pendingActivity);
      closedBook = closedBook || (pendingAction == PendingAction::Replace && isReaderActivity() &&
                                  !pendingActivity->isReaderActivity());
      RenderLock lock;

      if (pendingAction == PendingAction::Replace || pendingAction == PendingAction::ReplaceForSleep) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        // The parent's header back rect must not route taps on the pushed
        // screen (which may draw no header of its own).
        HeaderBackTapTarget::clear();
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      ++screenVisit;
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();
#ifdef ENABLE_DEV_REMOTE_FLASH
      if (currentActivity->name == "PocketDaily") {
        Pocket::NearbySync::Window::noteHomeReturn(Pocket::NearbySync::Stats::ReturnStage::HomeEntered);
      }
#endif

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  // Wait until all pending transitions settle, including Pop -> Home and result handlers.
  if (closedBook) armExchangeWindowAfterBook();

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
#ifdef ENABLE_DEV_REMOTE_FLASH
    const bool wasReader = currentActivity->isReaderActivity();
#endif
    currentActivity->onExit();
    currentActivity.reset();
#ifdef ENABLE_DEV_REMOTE_FLASH
    if (wasReader) Pocket::NearbySync::Window::noteHomeReturn(Pocket::NearbySync::Stats::ReturnStage::ReaderExited);
#endif
  }
  // The outgoing screen's header back button must not eat taps on the next
  // screen; the next header draw re-records it.
  HeaderBackTapTarget::clear();
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  mappedInput.resetHomeButtonInput();
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer(const bool autoJoinSavedNetwork) {
  auto transfer = makeUniqueNoThrow<CrossPointWebServerActivity>(
      renderer, mappedInput, WebServerLaunchMode::FILE_TRANSFER, autoJoinSavedNetwork);
  if (!transfer) {
    LOG_ERR("ACT", "OOM: CrossPointWebServerActivity");
    return;
  }
  replaceActivity(std::move(transfer));
}

bool ActivityManager::goToPocketDaily() {
  auto pocketDaily = makeUniqueNoThrow<PocketDailyActivity>(renderer, mappedInput);
  if (!pocketDaily) {
    LOG_ERR("ACT", "OOM: PocketDailyActivity");
    return false;
  }
  shell = ReaderReturn::PocketDaily;
  replaceActivity(std::move(pocketDaily));
  return true;
}

bool ActivityManager::inPocketDailyShell() const {
  return (isReaderActivity() ? readerReturn : shell) != ReaderReturn::Home;
}

void ActivityManager::goToShell() {
  if (shell == ReaderReturn::PocketDaily && goToPocketDaily()) return;
  goHome();
}

void ActivityManager::goToPocketNearbySync(const bool autoJoinSavedNetwork, const bool firstSetup) {
  auto nearbySync = makeUniqueNoThrow<CrossPointWebServerActivity>(
      renderer, mappedInput, WebServerLaunchMode::POCKET_NEARBY_SYNC, autoJoinSavedNetwork, firstSetup);
  if (!nearbySync) {
    LOG_ERR("ACT", "OOM: Pocket Nearby Sync activity");
    return;
  }
  replaceActivity(std::move(nearbySync));
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  auto activity = makeUniqueNoThrow<UsbDriveActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: USB Drive activity");
    return;
  }
  replaceActivity(std::move(activity));
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

void ActivityManager::goToSettings() { replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput)); }

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToLibrary() {
  auto activity = makeUniqueNoThrow<LibraryListActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: library activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    replaceActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToPlugins() {
  replaceActivity(std::make_unique<PluginCatalogActivity>(renderer, mappedInput, /*rootMode=*/true));
}

void ActivityManager::leaveReader() {
  // The shell is constructed while the book is still alive; if that allocation
  // fails, Home (smaller) is the fallback rather than staying in the book.
  switch (readerReturn.exchange(ReaderReturn::Home)) {
    case ReaderReturn::PocketDaily:
#ifdef ENABLE_DEV_REMOTE_FLASH
      Pocket::NearbySync::Window::noteHomeReturn(Pocket::NearbySync::Stats::ReturnStage::Requested);
#endif
      if (goToPocketDaily()) return;
      break;
    case ReaderReturn::Articles:
      if (goToArticles()) return;
      break;
    case ReaderReturn::Home:
      break;
  }
  goHome();
}

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout));
  if (pendingAction == PendingAction::Replace) pendingAction = PendingAction::ReplaceForSleep;
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivity(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style));
}

void ActivityManager::goToDefaultHome(const bool cleanInitialRefresh) {
  if (SETTINGS.startupApp == CrossPointSettings::STARTUP_POCKET_DAILY && goToPocketDaily()) return;
  goHome(HomeMenuItem::NONE, cleanInitialRefresh);
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem, bool cleanInitialRefresh) {
  readerReturn = ReaderReturn::Home;
  shell = ReaderReturn::Home;
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "Library") {
      initialMenuItem = HomeMenuItem::LIBRARY;
    } else if (activityName == "PluginCatalog") {
      initialMenuItem = HomeMenuItem::PLUGINS;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "PocketDaily" || activityName == "PocketNearbySync") {
      initialMenuItem = HomeMenuItem::POCKET_DAILY;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  // EEGO A4: after a gray reader page, a fast refresh leaves the page ghosting
  // in Home's dithered areas.
  if (BoardConfig::isEegoA4() && isReaderActivity()) cleanInitialRefresh = true;
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem, cleanInitialRefresh));
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::paintSleepFrame() { return currentActivity && currentActivity->paintSleepFrame(); }
bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

bool ActivityManager::allowsExchangeWindow() const {
  return currentActivity && currentActivity->allowsExchangeWindow() && pendingAction == PendingAction::None &&
         !isReaderActivity();
}

bool ActivityManager::allowsAppConnection() const {
  return allowsExchangeWindow() && currentActivity->allowsAppConnection();
}

bool ActivityManager::hasLiveHomeClock() const { return currentActivity && currentActivity->hasLiveHomeClock(); }

void ActivityManager::closeExchangeWindowFor(const Activity& next) {
  if (next.allowsExchangeWindow()) return;
  using Pocket::NearbySync::Window::CloseReason;
  const CloseReason reason = next.isReaderActivity() ? CloseReason::BOOK_OPENED
                             : (next.name == "CrossPointWebServer" || next.name == "PocketNearbySync")
                                 ? CloseReason::RADIO_OWNER
                                 : CloseReason::LEFT_SHELL;
  Pocket::NearbySync::Window::close(reason);
}

void ActivityManager::armExchangeWindowAfterBook() {
  // A book was just closed onto the shell: the reader recorded its place in
  // onExit, so a paired phone can take it once Home is drawn.
  if (allowsExchangeWindow()) {
    Pocket::NearbySync::Window::arm(Pocket::NearbySync::Window::Trigger::BOOK_CLOSED, renderCount());
  }
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

#ifdef ENABLE_DEV_REMOTE_FLASH
bool ActivityManager::isForegroundHome() const { return currentActivity && currentActivity->isHomeActivity(); }
#endif

bool ActivityManager::isForegroundReader() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->isReaderActivity();
}

bool ActivityManager::handleForcedRefresh() { return currentActivity && currentActivity->handleForcedRefresh(); }

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// RenderLock

RenderLock::RenderLock(Mode mode) {
  isLocked = xSemaphoreTake(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock(Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };

bool ActivityManager::goToArticles() {
  // Screen-owned bounded index is released when entering the reader or network activities.
  auto activity = makeUniqueNoThrow<ArticlesActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ARTICLE", "Cannot allocate activity");
    return false;
  }
  replaceActivity(std::move(activity));
  return true;
}

bool RenderLock::heldByCurrentTask() {
  return xSemaphoreGetMutexHolder(activityManager.renderingMutex) == xTaskGetCurrentTaskHandle();
}
