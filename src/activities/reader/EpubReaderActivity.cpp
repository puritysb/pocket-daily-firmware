#include "EpubReaderActivity.h"

#include <ComplexShaper.h>
#include <DevButtonTrace.h>
#include <Epub/KoreanTypography.h>
#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <ScriptFamily.h>
#include <SdCardFont.h>
#include <ZipFile.h>
#include <esp_system.h>

#include <algorithm>
#include <ctime>
#include <functional>
#include <iterator>
#include <limits>

#include "../../util/BookmarkFile.h"
#include "BookmarkEntry.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderBookmarksActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderClippingListActivity.h"
#include "EpubReaderFootnoteSelectActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderUtils.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderDocumentId.h"
#include "KOReaderSyncActivity.h"
#include "MappedInputManager.h"
#include "ProgressMapper.h"
#include "QrDisplayActivity.h"
#include "ReaderActivity.h"
#include "ReaderFontSizes.h"
#include "ReaderPageRenderer.h"
#include "ReaderToolbarUi.h"
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "activities/settings/TextSettingsActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "articles/ArticleStorage.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "pocket_daily/BuildFailureLog.h"
#include "pocket_daily/ReaderPerf.h"
#include "pocket_daily/ReadingProgressReader.h"
#include "pocket_daily/boot/TrialReader.h"
#include "pocket_daily/dev/ScreenCapture.h"
#include "pocket_daily/home/ShelfCover.h"
#include "pocket_daily/nearby_sync/KeyboardRemote.h"
#if defined(POCKET_READER_TOOLS)
#include "activities/pocket_daily/StickyAiActivity.h"
#endif
#include "pocket_daily/clippings/ClippingFile.h"
#include "util/BookCacheIdentity.h"
#include "util/BookmarkUtil.h"
#include "util/ButtonNavigator.h"
#include "util/CjkScript.h"
#include "util/ScreenshotUtil.h"

namespace {
// The X4 Pro and X4 Classic carry the X4's panel but sit outside isXteinkDevice()
// (that helper also gates power management). Overlay refresh choices are per-panel:
// this family runs the grayscale anti-aliasing pass, so chrome painted over a
// fresh page needs the HALF ghost-cleanup and closing re-renders the page.
bool xteinkClassPanel() { return gpio.isXteinkDevice() || BoardConfig::isX4Pro() || BoardConfig::isX4Classic(); }

constexpr int PAGE_TURN_RATES[] = {1, 1, 3, 6, 12};
constexpr size_t initialBookmarkCacheCapacity = 16;
constexpr float bookmarkProgressEpsilon = 0.0001f;

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

constexpr char READ_FOLDER[] = "/read";

bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

struct ProgressRange {
  float start;
  float end;
};

ProgressRange getPageProgressRange(const std::shared_ptr<Epub>& epub, const int spineIndex, const int page,
                                   const int pageCount) {
  if (pageCount <= 1) {
    return {epub->calculateProgress(spineIndex, 0.0f), epub->calculateProgress(spineIndex, 1.0f)};
  }

  const float step = 1.0f / static_cast<float>(pageCount - 1);
  const float anchor = std::clamp(static_cast<float>(page) * step, 0.0f, 1.0f);
  const float start = std::max(0.0f, anchor - (step * 0.5f));
  const float end = std::min(1.0f, anchor + (step * 0.5f));
  return {epub->calculateProgress(spineIndex, start), epub->calculateProgress(spineIndex, end)};
}

bool bookmarkMatchesProgress(const BookmarkEntry& bookmark, const int spineIndex, const int page, const int pageCount,
                             const ProgressRange& pageRange) {
  if (bookmark.computedSpineIndex == spineIndex && bookmark.computedChapterPageCount == pageCount &&
      bookmark.computedChapterProgress == page) {
    return true;
  }

  const float bookmarkProgress = std::clamp(bookmark.percentage, 0.0f, 1.0f);
  return bookmarkProgress + bookmarkProgressEpsilon >= pageRange.start &&
         bookmarkProgress - bookmarkProgressEpsilon <= pageRange.end;
}

std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(READ_FOLDER);
  std::string dstPath = std::string(READ_FOLDER) + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = std::string(READ_FOLDER) + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath,
                                  const std::string& oldCachePath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  const std::string newCachePath = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(dstPath));
  if (!oldCachePath.empty() && Storage.exists(oldCachePath.c_str())) {
    if (!Storage.rename(oldCachePath.c_str(), newCachePath.c_str())) {
      LOG_ERR("ERS", "Failed to rename cache dir %s -> %s (non-fatal)", oldCachePath.c_str(), newCachePath.c_str());
    }
  }

  RECENT_BOOKS.updatePath(srcPath, dstPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == srcPath) {
    APP_STATE.openEpubPath = dstPath;
    APP_STATE.saveToFile();
  }
}

}  // namespace

EpubReaderActivity::~EpubReaderActivity() {
  Pocket::KeyboardRemote::stop();
  flushPendingProgress(/*fromLoop=*/false);
  if (epub) PocketDaily::ReadingLog::flush(readingInterval, std::time(nullptr), epub->getTitle().c_str());
  layoutAhead.reset();
  PocketDaily::ReaderPerf::close();
  ImageBlock::setExtractor(nullptr, nullptr);
  // ActivityManager destroys activities with its RenderLock already held;
  // taking another here self-deadlocks (renderingMutex is non-recursive).
  settleOverlayRefresh();
  discardOverlayPage();  // free the overlay's page snapshot if one is held
#ifdef ENABLE_DEV_REMOTE_FLASH
  if ((PocketDaily::DevCapture::readerWalkActive() || PocketDaily::DevCapture::keyboardRemoteTrialActive())) return;
#endif

  if (footnoteDepth > 0 && epub) {
    const SavedPosition& origin = savedPositions[0];
    saveProgress(origin.spineIndex, origin.pageNumber, 0);
  }

  // Pocket Daily reading-progress v1: capture the page's paragraph while the section is
  // loaded, release it, then record the position (and XPointer) for the companion app.
  const auto readingPosition =
      footnoteDepth > 0 ? PocketDaily::ReadingProgress::capturePosition(nullptr, savedPositions[0].spineIndex,
                                                                        savedPositions[0].pageNumber, 0)
                        : PocketDaily::ReadingProgress::capturePosition(
                              section.get(), currentSpineIndex, section ? section->currentPage : nextPageNumber,
                              section ? section->estimatedTotalPages() : cachedChapterTotalPageCount);
  section.reset();
  if (epub) PocketDaily::ReadingProgress::recordPosition(epub, readingPosition);
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string oldCachePath = epub->getCachePath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();
    moveFinishedBookToReadFolder(srcPath, dstPath, oldCachePath);
  } else {
    epub.reset();
  }
}

bool EpubReaderActivity::loadBook() {
  auto loadedEpub = makeUniqueNoThrow<Epub>(bookPath, "/.crosspoint");
  if (!loadedEpub) {
    LOG_ERR("ERS", "Failed to allocate EPUB object");
    return false;
  }

  // Opening directly from Home can consume the replacement record before Library sees it.
  if (BookCacheIdentity::refresh(bookPath, loadedEpub->getCachePath())) library::markLibraryIndexDirty();
  const bool uncached = !Storage.exists((loadedEpub->getCachePath() + "/book.bin").c_str());
  if (uncached) {
    disableFastInitialRefresh();
    GUI.drawPopup(renderer, tr(STR_INDEXING));
  }

  bool loaded;
  {
    std::optional<GfxRenderer::FrameBufferLoan> loan;
    if (uncached) loan.emplace(renderer);
    loaded = loadedEpub->load(true, SETTINGS.embeddedStyle == 0);
  }
  if (!loaded) {
    LOG_ERR("ERS", "Failed to load EPUB");
    return false;
  }
  epub = std::move(loadedEpub);

  ImageBlock::clearRenderFailures();
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest) {
    return static_cast<Epub*>(ctx)->extractItemToFile(src, dest);
  });

  epub->setupCacheDir();
  // Direct opens can bypass the library grid. Use loaded OPF metadata once,
  // outside rendering. Missing artwork must never prevent reading.
  PocketDaily::Home::preparePanelCover(epub->getPath(), epub.get());

  bool progressLoaded = false;
  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[ReaderProgressCodec::EXTENDED_SIZE + 1]{};
    const size_t size = f.read(data, sizeof(data));
    ReaderProgressCodec::Position position;
    if (ReaderProgressCodec::decode(data, size, position)) {
      progressLoaded = true;
      currentSpineIndex = position.spine;
      nextPageNumber = position.page;
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = position.pageCount;
      cachedVisibleTextOffset = position.visibleOffset;
    }
  }

  // Only a book with no saved position starts at the text reference; a reader
  // who paged back into spine 0 stays there.
  if (!progressLoaded && currentSpineIndex == 0) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
      cachedVisibleTextOffset.reset();
      LOG_DBG("ERS", "Opened for first time, navigating to text reference at index %d", textSpineIndex);
    }
  }

  readingOfferPending = PocketDaily::ReadingProgress::hasPendingOffer(*epub);
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::readerWalkActive() || PocketDaily::DevCapture::keyboardRemoteTrialActive()) {
    // An owned path with unchanged bytes may share the user's document digest.
    // Never consume an offer or resume/publish that document's reading state.
    currentSpineIndex = nextPageNumber = cachedSpineIndex = cachedChapterTotalPageCount = 0;
    cachedVisibleTextOffset.reset();
    readingOfferPending = false;
  }
#endif
  layoutAhead = makeUniqueNoThrow<ReaderLayoutAhead>(epub, renderer);
  PocketDaily::ReaderPerf::open();
  queuePerfTurn(PocketDaily::ReaderPerf::FLAG_OPEN, 0);
  loadCachedBookmarks();
  return true;
}

ChapterPosition EpubReaderActivity::chapterPosition() const {
  if (section) return {section->currentPage, section->estimatedTotalPages()};
  return {nextPageNumber, cachedChapterTotalPageCount};
}

int EpubReaderActivity::bookPercentFor(const ChapterPosition& position) const {
  if (!epub || epub->getBookSize() == 0 || !position.hasTotal()) return 0;
  // The page index can run past the chapter's estimated total while it is still
  // building, so the fraction is clamped before the cast.
  const float fraction = epub->calculateProgress(currentSpineIndex, position.chapterFraction());
  return static_cast<int>(std::clamp(fraction, 0.0f, 1.0f) * 100.0f + 0.5f);
}

void EpubReaderActivity::openReaderMenu() {
  Pocket::KeyboardRemote::stop();
  manualTurns.clear();
  if (usesToolbarMenu()) {
    // Reached from a child activity's result handler (footnotes, bookmarks,
    // go-to-percent... cancelled back to the menu), so the framebuffer holds
    // that screen, not the page: re-render the page and let renderBook() put
    // the toolbar on top. The in-reader fast path is openOverlay().
    overlay = Overlay::Toolbar;
    focusedTool = 0;
    panelHoldJumped = false;
    panelCursorShown = !mappedInput.hasTouch();
    if (!toolbarUi) toolbarUi = std::make_unique<ReaderToolbarUi>(renderer);
    toolbarUi->begin();
    discardOverlayPage();
    requestUpdate();
    return;
  }

  // Child screens (chapter list, text settings) release the section to free its
  // pagination buffers; chapterPosition() covers that with the cached position.
  const ChapterPosition position = chapterPosition();
  const int bookProgressPercent = bookPercentFor(position);

  startActivityForResult(
      std::make_unique<EpubReaderMenuActivity>(renderer, mappedInput, epub->getTitle(), position.displayPage(),
                                               position.totalPages, bookProgressPercent, SETTINGS.orientation,
                                               !currentPageFootnotes.empty(), !cachedBookmarks.empty()),
      [this](const ActivityResult& result) {
        const auto& menu = std::get<MenuResult>(result.data);

        if (SETTINGS.orientation != menu.orientation) {
          applyOrientation(menu.orientation);
        }

        toggleAutoPageTurn(menu.pageTurnOption);

        if (!result.isCancelled) {
          onReaderMenuConfirm(static_cast<EpubReaderMenuActivity::MenuAction>(menu.action));
        }
      });
}

bool EpubReaderActivity::buildTickHeapGate() {
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxBlock = ESP.getMaxAllocHeap();
  buildHeapPaused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  return !buildHeapPaused;
}

void EpubReaderActivity::showBuildPopup(GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  GUI.drawPopup(renderer, tr(STR_INDEXING));
  pagesUntilFullRefresh = 1;
  buildPopupPending = false;
}

void EpubReaderActivity::openDictionaryWordSelect() {
#ifdef POCKET_READER_TOOLS
  openTextSelection(-1, -1, /*requireDictionary=*/!mappedInput.hasTouch());
#else
  openTextSelection(-1, -1, /*requireDictionary=*/true);
#endif
}

void EpubReaderActivity::openTextSelection(const int initialTouchX, const int initialTouchY,
                                           const bool requireDictionary) {
  if (requireDictionary && SETTINGS.dictionaryName[0] == '\0') {
    showDictionaryMessage = true;
    dictionaryMessageTime = millis();
    requestUpdate();
    return;
  }
  if (!section) return;
  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;

  DictionaryWordSelectActivity::SelectionContext ctx;
  ctx.initialTouchX = initialTouchX;
  ctx.initialTouchY = initialTouchY;
  ctx.allowClipping = !requireDictionary;
#if defined(POCKET_READER_TOOLS)
  ctx.allowAskAi = true;
#endif

  auto picker = makeUniqueNoThrow<DictionaryWordSelectActivity>(renderer, mappedInput, std::move(page),
                                                                orientedMarginLeft, orientedMarginTop, ctx);
  if (!picker) return;
  startActivityForResult(std::move(picker), [this](const ActivityResult& result) {
    if (!result.isCancelled && std::holds_alternative<ClippingResult>(result.data)) {
      const auto& clip = std::get<ClippingResult>(result.data);
      if (clip.action == ClippingResult::Action::Clip && !clip.text.empty()) {
        saveClipping(clip.text);
      }
#if defined(POCKET_READER_TOOLS)
      if (clip.action == ClippingResult::Action::AskAi && epub && section) {
        PocketDaily::StickyAiActivity::Context aiCtx;
        aiCtx.isBookMode = true;
        aiCtx.bookPath = epub->getPath();
        aiCtx.bookDigest = KOReaderDocumentId::calculate(aiCtx.bookPath);
        aiCtx.bookTitle = epub->getTitle();
        aiCtx.bookAuthor = epub->getAuthor();
        aiCtx.spineIndex = static_cast<uint16_t>(std::max(0, currentSpineIndex));
        aiCtx.page = static_cast<uint16_t>(std::max(0, section->currentPage));
        const int totalPages = section->estimatedTotalPages();
        const float frac =
            totalPages > 0 ? static_cast<float>(section->currentPage) / static_cast<float>(totalPages) : 0.0f;
        aiCtx.percent =
            static_cast<uint8_t>(clampPercent(static_cast<int>(currentSpineInfo().bookProgress(frac) * 100.0f + 0.5f)));
        aiCtx.xpointer = ProgressMapper::toSavedProgress(epub, getCurrentPosition()).xpath;
        aiCtx.selectedText = clip.text;
#if FREEINK_DEVICE_STICKY
        aiCtx.pageExcerpt = section->getTextFromSectionFile();
#endif
        auto ai = makeUniqueNoThrow<PocketDaily::StickyAiActivity>(renderer, mappedInput, std::move(aiCtx));
        if (ai) {
          startActivityForResult(std::move(ai), [this](const ActivityResult&) { requestUpdate(); });
          return;
        }
      }
#endif
    }
    requestUpdate();
  });
}

void EpubReaderActivity::saveClipping(const std::string& text) {
  if (!epub || !section || text.empty()) return;
  ClippingEntry entry;
  entry.bookPath = epub->getPath();
  entry.bookDigest = KOReaderDocumentId::calculate(entry.bookPath);
  entry.bookTitle = epub->getTitle();
  entry.bookAuthor = epub->getAuthor();
  entry.text = text;
  entry.spineIndex = static_cast<uint16_t>(std::max(0, currentSpineIndex));
  entry.page = static_cast<uint16_t>(std::max(0, section->currentPage));
  const int totalPages = section->estimatedTotalPages();
  const float frac = totalPages > 0 ? static_cast<float>(section->currentPage) / static_cast<float>(totalPages) : 0.0f;
  const int pct = clampPercent(static_cast<int>(currentSpineInfo().bookProgress(frac) * 100.0f + 0.5f));
  entry.percent = static_cast<uint8_t>(pct);
  const SavedProgressPosition savedPos = ProgressMapper::toSavedProgress(epub, getCurrentPosition());
  entry.xpointer = savedPos.xpath;
  const std::time_t now = std::time(nullptr);
  entry.createdAt = (now > 1700000000) ? static_cast<uint32_t>(now) : 0;

  fontDamaged = false;
  clippingSaved = ClippingFile::append(entry);
  showClippingMessage = true;
  clippingMessageTime = millis();
}

bool EpubReaderActivity::handleFrontlightEdgeSwipe() {
  if (!Frontlight.present() || !SETTINGS.touchReaderControls || !mappedInput.hasTouch()) return false;
  int sx = 0;
  int sy = 0;
  const auto dir = mappedInput.wasSwipe(&sx, &sy);
  if (dir != MappedInputManager::SwipeDir::Up && dir != MappedInputManager::SwipeDir::Down) return false;

  RenderLock lock(*this);
  const int screenW = renderer.getScreenWidth();
  const int edgeW = std::max(48, (screenW * 18) / 100);
  const bool leftEdge = sx < edgeW;
  const bool rightEdge = sx >= screenW - edgeW && Frontlight.hasColorTemperature();
  if (!leftEdge && !rightEdge) return false;

  constexpr int kStep = 15;
  const int delta = (dir == MappedInputManager::SwipeDir::Up) ? kStep : -kStep;
  if (leftEdge) {
    const int current = Frontlight.isOn() ? static_cast<int>(Frontlight.brightness()) : 0;
    const int next = std::clamp(current + delta, 0, 100);
    if (next == 0) {
      Frontlight.setOn(false);
      SETTINGS.frontlightOn = 0;
      snprintf(frontlightMessageText, sizeof(frontlightMessageText), "Light Off");
    } else {
      Frontlight.setBrightness(static_cast<uint8_t>(next));
      if (!Frontlight.isOn()) Frontlight.setOn(true);
      SETTINGS.frontlightBrightness = static_cast<uint8_t>(next);
      SETTINGS.frontlightOn = 1;
      snprintf(frontlightMessageText, sizeof(frontlightMessageText), "Light %d%%", next);
    }
    SETTINGS.saveToFile();
  } else {
    const int next = std::clamp(static_cast<int>(Frontlight.warmth()) + delta, 0, 100);
    Frontlight.setWarmth(static_cast<uint8_t>(next));
    SETTINGS.frontlightWarmth = static_cast<uint8_t>(next);
    SETTINGS.saveToFile();
    snprintf(frontlightMessageText, sizeof(frontlightMessageText), "Warmth %d%%", next);
  }
  showFrontlightMessage = true;
  frontlightMessageTime = millis();
  requestUpdate();
  return true;
}

void EpubReaderActivity::openFootnoteSelect(const bool reopenMenuOnCancel) {
  if (!section || currentPageFootnotes.empty()) return;
  if (currentPageFootnotes.size() == 1) {
    navigateToHref(currentPageFootnotes[0].href, LinkSource::Footnote);
    return;
  }

  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  auto selector = makeUniqueNoThrow<EpubReaderFootnoteSelectActivity>(renderer, mappedInput, std::move(page),
                                                                      orientedMarginLeft, orientedMarginTop);
  if (!selector) {
    LOG_ERR("ERA", "OOM: EpubReaderFootnoteSelectActivity");
    return;
  }
  startActivityForResult(std::move(selector), [this, reopenMenuOnCancel](const ActivityResult& result) {
    if (result.isCancelled) {
      if (reopenMenuOnCancel) {
        openReaderMenu();
      } else {
        requestUpdate();
      }
      return;
    }
    const auto& footnoteResult = std::get<FootnoteResult>(result.data);
    navigateToHref(footnoteResult.href, LinkSource::Footnote);
    requestUpdate();
  });
}

void EpubReaderActivity::loop() {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (tracePagePainted.exchange(false)) DevButtonTrace::action(DevButtonTrace::PagePainted);
#endif
  if (!epub) {
    finish();
    return;
  }

  if (millis() - lastReadingCheck >= 1000 && !RenderLock::peek()) {
    lastReadingCheck = millis();
    const auto now = static_cast<uint32_t>(std::time(nullptr));
    const bool pageChanged = lastRenderDoneMs && observedPage != lastRenderDoneMs;
    const bool idle = readingInterval.end && now >= readingInterval.end && now - readingInterval.end >= 120;
    if (readingInterval.due(now)) {
      const auto lastPage = readingInterval.end;
      PocketDaily::ReadingLog::flush(readingInterval, now, epub->getTitle().c_str());
      if (!idle && now >= lastPage) readingInterval = {now, lastPage};
    }
    if (pageChanged && overlay == Overlay::None) {
      observedPage = lastRenderDoneMs;
      readingInterval.page(now);
    }
  }

  if (Pocket::KeyboardRemote::active() && (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased())) {
    Pocket::KeyboardRemote::stop();  // physical controls reclaim the renderer
  }
  if (Pocket::KeyboardRemote::active() || Pocket::KeyboardRemote::preparing()) automaticPageTurnActive = false;
  const bool preparingRemote = Pocket::KeyboardRemote::preparing();
  if (preparingRemote && section && !RenderLock::peek()) {
    RenderLock lock;
    // Finish this chapter without a radio: the incremental parser and its LUT
    // consume the headroom NimBLE needs. Only rebuildable neighbour work is
    // dropped; current content/progress and completed SD pages are preserved.
    if (layoutAhead) layoutAhead->clear();
    if (section->isPartial() && !section->isBuilding() && shownLayoutValid && !shownLayout.startBuild(*section)) {
      Pocket::KeyboardRemote::stop();
      recordBuildFailure();
    }
  }
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock())
      Pocket::KeyboardRemote::loop(renderer, section && !section->isBuilding() && !section->isPartial() &&
                                                 pageRendered.load(std::memory_order_acquire) &&
                                                 overlay == Overlay::None);
  }
  if (Pocket::KeyboardRemote::takeRepaint()) requestUpdate();

  const auto remoteProblem = Pocket::KeyboardRemote::takeFailure();
  if (remoteProblem != Pocket::KeyboardRemote::Failure::None) {
    remoteFailure = remoteProblem;
    remoteMessageAt = millis();
    requestUpdate();
  } else if (remoteFailure != Pocket::KeyboardRemote::Failure::None && millis() - remoteMessageAt >= 4000) {
    remoteFailure = Pocket::KeyboardRemote::Failure::None;
    requestUpdate();
  }

  // Any button makes layout running on the render task after a page (layOutAhead) yield.
  const bool inputHasPriority = !manualTurns.empty() || mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased() ||
                                mappedInput.isPressed(MappedInputManager::Button::Back);
  if (inputHasPriority) inputQueued.store(true);

  // Drive any in-progress incremental section build forward, off the page-turn critical path,
  // but only within a small window ahead of the reader: an unbounded build monopolized the
  // RenderLock and locked out page turns. The build follows the reader instead, and instant
  // reopen comes from suspendBuild() persisting the laid-out pages as a partial on exit.
  // Skip while the render mutex is busy so we never delay a pending render; re-check
  // isBuilding() under the lock since render() may have just finished it.
  // A rebuild over a loaded partial re-parses from the top while pageCount stays pinned at the
  // partial's watermark, so the window test alone would not start it until the reader was
  // within BUILD_WINDOW_AHEAD of the watermark and would then have to lay out the whole prefix
  // synchronously on the next turn (several seconds of no response on a 60-page prefix). Keep
  // ticking until the rebuild has passed the watermark, then fall back to the window.
  if (!inputHasPriority && section && section->isBuilding() && !RenderLock::peek() && !turnQueued.load() &&
      (Pocket::KeyboardRemote::preparing() || section->isCatchingUp() ||
       static_cast<int>(section->pageCount) < section->currentPage + BUILD_WINDOW_AHEAD)) {
    RenderLock lock;
    // Re-check under the lock: render() (which also holds the RenderLock) may have finalized the
    // build between the outer isBuilding() check and acquiring the lock here, in which case
    // buildSomeMore() would fail and wrongly reset the section. cppcheck can't see the cross-task
    // mutation, so it flags this as always true.
    // cppcheck-suppress knownConditionTrueFalse
    if (section->isBuilding() && buildTickHeapGate()) {
      if (!section->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK)) {
        LOG_ERR("ERS", "Background section build failed");
        recordBuildFailure();
        // Keep the reader where it is: render() reloads at nextPageNumber, which still holds
        // the page the section was opened on, not the page being read.
        nextPageNumber = section->currentPage;
        section.reset();
        requestUpdate();
      } else if (section->isBuildComplete() && applyDeferredReposition()) {
        // The chapter re-paginated since the saved progress (settings changed): we now know the
        // real page count, so re-render at the remapped page. No-op for an unchanged resume.
        requestUpdate();
      } else if (section->isBuilding() && section->pageCount > 0 && ESP.getMaxAllocHeap() < BUILD_MIN_FREE_BLOCK) {
        // Heap floor: persist what is built and free the parser before a render can abort.
        // Guarded on pageCount > 0 so a suspend can never drop the section below the page
        // being read (suspendBuild keeps the larger of this build and any loaded partial).
        LOG_INF("ERS", "Suspending section build: largest free block %u B", (unsigned)ESP.getMaxAllocHeap());
        section->suspendBuild();
      }
    }
  }
  rememberBookOnceRendered();

  // Someone else turned the screen while this reader was stacked (the control
  // center's orientation tile). Reflow before the next render, or the page
  // would be drawn with a layout built for the previous frame size.
  if (appliedOrientation != SETTINGS.orientation) {
    applyOrientation(SETTINGS.orientation);
    requestUpdate();
    return;
  }

  constexpr unsigned long IDLE_PREWARM_DEBOUNCE_MS = 400;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!inputHasPriority && lock.ownsLock() && section && !section->isBuilding() && renderer.hasFrameBuffer() &&
        lastRenderCompleteMs != 0 && millis() - lastRenderCompleteMs > IDLE_PREWARM_DEBOUNCE_MS &&
        ESP.getFreeHeap() > RENDER_MIN_FREE_HEAP && ESP.getMaxAllocHeap() > BACKGROUND_BUILD_MIN_MAX_ALLOC &&
        (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage)) {
      // Look ahead in the direction the reader last moved; page 0 (a chapter jump) reads forward.
      const bool backward = section->currentPage > 0 &&
                            (currentSpineIndex < idlePrewarmSpine ||
                             (currentSpineIndex == idlePrewarmSpine && section->currentPage < idlePrewarmPage));
      idlePrewarmSpine = currentSpineIndex;
      idlePrewarmPage = section->currentPage;
      const int nextPage = backward ? section->currentPage - 1 : section->currentPage + 1;
      if (nextPage >= 0 && nextPage < static_cast<int>(section->pageCount)) {
        if (const auto p = section->loadPage(nextPage)) {
          if (auto* fcm = renderer.getFontCacheManager()) {
            const auto t0 = millis();
            auto scope = fcm->createPrewarmScope();
            p->render(renderer, SETTINGS.getReaderFontId(), 0, 0);
            scope.endScanAndPrewarm();
            LOG_DBG("ERS", "Idle prewarm: page %d in %lums", nextPage, millis() - t0);
          }
        }
      }
    }
  }

  // Idle work, in order of importance: the reading position, then the next chapter. Never
  // in a frame that carries button input, so it cannot delay the turn that input triggers.
  if (!inputHasPriority) {
    if (progressSavePending && millis() - lastRenderDoneMs >= PROGRESS_SAVE_IDLE_MS && !RenderLock::peek()) {
      flushPendingProgress(/*fromLoop=*/true);
    }
    // Page-turn timings now and then, not on every turn (onExit saves the rest).
    if (PocketDaily::ReaderPerf::unsavedTurns() >= PocketDaily::ReaderPerf::SAVE_EVERY_TURNS &&
        millis() - lastRenderDoneMs >= PROGRESS_SAVE_IDLE_MS && !RenderLock::peek()) {
      RenderLock lock;
      PocketDaily::ReaderPerf::save();
    }
  }

  PocketDaily::TrialReader::observe(*this, bookPath);

#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::readerWalkActive()) {
    // Reuse the real turn path after ordinary background layout work. Keep all
    // user menus, end-of-book side effects and offer handling out of this trial.
    if (section && !RenderLock::peek() && PocketDaily::DevCapture::turnPage()) {
      const bool moved = pageTurn(true) && currentSpineIndex < epub->getSpineItemsCount();
      PocketDaily::DevCapture::readerTurnResult(moved);
      if (moved) requestUpdate();
    }
    return;
  }
#endif

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();
  if (atEndOfBook) manualTurns.clear();
  clearEndOfBookOptionsIfNeeded();

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved) — no per-frame writes.
  if (!atEndOfBook) articleEndHandled = false;
  if (atEndOfBook && !articleEndHandled && Articles::isPath(epub->getPath())) {
    articleEndHandled = true;
    articleReadSaveFailed = !Articles::markRead(epub->getPath());
    if (articleReadSaveFailed) {
      LOG_ERR("ARTICLE", "Read status was not saved");
      requestUpdate();
    }
  }

  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  if (atEndOfBook) {
    pendingReadFolderMove =
        SETTINGS.moveFinishedToReadFolder && !Articles::isPath(epub->getPath()) && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  if (!atEndOfBook && overlay == Overlay::None && handleFrontlightEdgeSwipe()) {
    return;
  }

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, epub->pagesRightToLeft());

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    requestUpdate();
  }

  if (showDictionaryMessage && (millis() - dictionaryMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showDictionaryMessage = false;
    requestUpdate();
  }

  if (showClippingMessage && (millis() - clippingMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showClippingMessage = false;
    fontDamaged = false;
    requestUpdate();
  }

  if (showFrontlightMessage && (millis() - frontlightMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    RenderLock lock(*this);
    showFrontlightMessage = false;
    requestUpdate();
  }

  // The toolbar reader menu owns all input while shown, ahead of the automatic page turn
  // below: the More panel's rate popup switches automatic turning on and leaves the panel
  // open, so the timer must neither flip the page under it nor eat the panel's next
  // Confirm/Back release.
  if (overlay != Overlay::None) {
    if (usesToolbarMenu()) {
      // Hold the interval at zero elapsed so closing the panel starts a fresh one.
      lastPageTurnTime = millis();
      handleOverlayInput();
      return;
    }
    // The style was switched off while an overlay was up (Settings reached via
    // the More panel); fall back to the clean page.
    overlay = Overlay::None;
    discardOverlayPage();
    requestUpdate();
    return;
  }

  switch (mappedInput.homeButtonAction()) {
    case HomeButtonAction::ReaderMenu:
    case HomeButtonAction::Bookmark:
    case HomeButtonAction::Sync:
    case HomeButtonAction::Dictionary:
    case HomeButtonAction::Footnotes:
      automaticPageTurnActive = false;
      break;
    default:
      break;
  }

  if (automaticPageTurnActive) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        ReaderUtils::isTouchMenuGesture(renderer, mappedInput)) {
      automaticPageTurnActive = false;
      requestUpdate();
      return;
    }

    if (!section) {
      requestUpdate();
      return;
    }

    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      pageTurn(true);
      requestUpdate();
      return;
    }
  }

  // While the end-of-book suggestion menu is up it owns Confirm/Back/navigation, so it
  // gets this tick's input first and the long-press shortcuts below stay inert behind it
  // -- a hold there must not drop a bookmark onto the suggestion screen or paint the
  // dictionary word picker over it. Anything the menu does not handle (long-press Back to
  // the file browser, say) still falls through to the regular handlers.
  if (handleEndOfBookMenu()) {
    return;
  }
  const bool endOfBookMenuOpen = endOfBookMenuActive();

  // Pocket Daily reading-progress v1: once the page is laid out, ask about a further
  // position another device offered for this book.
  if (readingOfferPending && section && !RenderLock::peek()) {
    readingOfferPending = false;
    askReadingOffer();
    return;
  }

#ifdef ENABLE_DEV_REMOTE_FLASH
  if (section && !RenderLock::peek() && PocketDaily::DevCapture::turnPage()) {
    pageTurn(true);
    requestUpdate();
    return;
  }
#endif
  const unsigned long confirmHoldMs = confirmLongPressThreshold();
  // wasLongPressed() suppresses the release that follows it, so leave it unpolled while
  // the end-of-book menu owns Confirm -- otherwise the menu never sees that release.
  const bool confirmLongPressed = !endOfBookMenuOpen && confirmHoldMs != 0 &&
                                  mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, confirmHoldMs);
  const bool confirmReleased = mappedInput.wasReleased(MappedInputManager::Button::Confirm);
  if (confirmLongPressed) {
    switch (SETTINGS.longPressMenuFunction) {
      case CrossPointSettings::LP_MENU_BOOKMARK:
        addBookmark();
        showBookmarkMessage = true;
        bookmarkMessageTime = millis();
        requestUpdate();
        break;
      case CrossPointSettings::LP_MENU_KOSYNC:
        if (launchKOReaderSync()) {
          return;
        }
        break;
      case CrossPointSettings::LP_MENU_DICTIONARY:
        openDictionaryWordSelect();
        return;
      case CrossPointSettings::LP_MENU_CREATE_CLIPPING:
        openTextSelection(-1, -1, false);
        return;
      case CrossPointSettings::LP_MENU_FOOTNOTES:
        if (footnoteDepth > 0)
          restoreSavedPosition();
        else
          openFootnoteSelect(false);
        return;
      case CrossPointSettings::LP_MENU_READER_MENU:
        openReaderMenu();
        return;
      case CrossPointSettings::LP_MENU_DISABLED:
      default:
        break;
    }
  }

  if (!endOfBookMenuOpen) {
    switch (mappedInput.homeButtonAction()) {
      case HomeButtonAction::Bookmark:
        if (!showBookmarkMessage) {
          addBookmark();
          showBookmarkMessage = true;
          bookmarkMessageTime = millis();
          requestUpdate();
        }
        return;
      case HomeButtonAction::Sync:
        launchKOReaderSync();
        return;
      case HomeButtonAction::Dictionary:
        if (!showDictionaryMessage) openDictionaryWordSelect();
        return;
      case HomeButtonAction::ReaderMenu:
        if (usesToolbarMenu() && section)
          openOverlay(Overlay::Toolbar);
        else
          openReaderMenu();
        return;
      default:
        break;
    }
  }

  // Touch long-press on a word opens text selection (lookup / range highlight / save quote)
  // without interfering with normal page taps, links, or menu gestures.
  if (!atEndOfBook && section && SETTINGS.touchReaderControls && mappedInput.hasTouch()) {
    int longX = 0;
    int longY = 0;
    if (mappedInput.wasScreenLongPress(longX, longY)) {
      manualTurns.clear();
      openTextSelection(longX, longY, /*requireDictionary=*/false);
      return;
    }
  }

  // Link taps take priority over the reader-menu and page-turn zones.
  if (!atEndOfBook && !currentPageLinks.empty() && SETTINGS.touchReaderControls && mappedInput.hasTouch()) {
    int touchX = 0;
    int touchY = 0;
    if (mappedInput.wasScreenTapped(touchX, touchY)) {
      const auto* link = EpubReaderUtils::linkAtPoint(currentPageLinks, touchX, touchY, currentPageLinkMarginLeft,
                                                      currentPageLinkMarginTop);
      if (link) {
        navigateToHref(link->href, LinkSource::PageTap);
        return;
      }
    }
  }

  if (confirmReleased || ReaderUtils::isTouchMenuGesture(renderer, mappedInput)) {
    // Toolbar style: the page is on screen and in the framebuffer, so paint the
    // toolbar over it (one refresh) instead of pushing a full-screen menu.
    manualTurns.clear();
    if (usesToolbarMenu() && section) {
      openOverlay(Overlay::Toolbar);
    } else {
      openReaderMenu();
    }
    return;
  }

  if (footnoteDepth > 0 && mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS) {
    restoreSavedPosition();
    return;
  }

  if (handleBackNavigation()) {
    return;
  }

  if (!endOfBookMenuOpen && (mappedInput.homeButtonAction() == HomeButtonAction::CreateClipping ||
                             (SETTINGS.shortPwrBtn == CrossPointSettings::CREATE_CLIPPING &&
                              mappedInput.wasReleased(MappedInputManager::Button::Power) &&
                              mappedInput.getHeldTime() <= SETTINGS.getPowerButtonDuration()))) {
    openTextSelection(-1, -1, false);
    return;
  }
  if ((!endOfBookMenuOpen && mappedInput.homeButtonAction() == HomeButtonAction::Footnotes) ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES &&
       mappedInput.wasReleased(MappedInputManager::Button::Power) &&
       !mappedInput.wasReleased(MappedInputManager::Button::Down))) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
    } else {
      openFootnoteSelect(false);
    }
    return;
  }

  constexpr unsigned long kMinManualTurnGapMs = 200;
  const bool turnGuardActive = RenderLock::peek() || (millis() - lastPageTurnTime) < kMinManualTurnGapMs;
  if (manualTurns.empty() && !turnGuardActive) {
    const int8_t remote = Pocket::KeyboardRemote::takeTurn();
    if (remote != 0) {
      const bool atFirstPage = remote < 0 && section && section->currentPage == 0 && currentSpineIndex == 0;
      const bool atLastPage = remote > 0 && section && !section->mayHaveMorePages() &&
                              section->currentPage >= section->pageCount - 1 &&
                              currentSpineIndex + 1 >= epub->getSpineItemsCount();
      if (atLastPage || atFirstPage) {
        Pocket::KeyboardRemote::turnAccepted(false);
        return;
      }
      bool stream = false;
      {
        RenderLock lock;
        const int next = section->currentPage + remote;
        if (next >= 0 && next < static_cast<int>(section->pageCount) && !section->isPartial() &&
            !section->isBuilding()) {
          const auto caps = renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Direct);
          if (caps.supported() && caps.stripUploads && caps.base == HalDisplay::GrayscaleBase::Combined) {
            const auto preview = section->loadPage(next);
            stream = preview && !preview->hasImages();
          }
        }
      }
      if (!stream) Pocket::KeyboardRemote::pauseForLayout();
      Pocket::KeyboardRemote::turnAccepted(turnForReading(remote > 0));
      requestUpdate();
      return;
    }
  }

  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    if (!manualTurns.empty() && !turnGuardActive && section) {
      turnForReading(manualTurns.pop());
      requestUpdate();
    }
    return;
  }

  if (handleEndOfBookPageTurn(prevTriggered, nextTriggered)) {
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Power) &&
      mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool longPress = !fromTilt && heldMs >= ReaderUtils::SKIP_HOLD_MS;
  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP) {
    skipPages(nextTriggered ? 1 : -1);
    requestUpdate();
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t newOrientation =
        nextTriggered ? (SETTINGS.orientation - 1 + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT
                      : (SETTINGS.orientation + 1) % SETTINGS.ORIENTATION_COUNT;
    applyOrientation(newOrientation);
    requestUpdate();
    return;
  }

  if (turnGuardActive || !section || !manualTurns.empty()) {
    const bool queued = manualTurns.push(!prevTriggered);
#ifdef ENABLE_DEV_REMOTE_FLASH
    if (queued) DevButtonTrace::action(prevTriggered ? DevButtonTrace::QueuedPrev : DevButtonTrace::QueuedNext);
#else
    (void)queued;
#endif
    if (!turnGuardActive && section) {
      turnForReading(manualTurns.pop());
      requestUpdate();
    }
    return;
  }

#ifdef ENABLE_DEV_REMOTE_FLASH
  DevButtonTrace::action(prevTriggered ? DevButtonTrace::ReaderPrev : DevButtonTrace::ReaderNext);
#endif
  if (prevTriggered) {
    turnForReading(false);
  } else {
    turnForReading(true);
  }
  requestUpdate();
}

void EpubReaderActivity::jumpToPercent(int percent) {
  if (!epub) return;
  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) return;

  percent = clampPercent(percent);

  size_t targetSize =
      (bookSize / 100) * static_cast<size_t>(percent) + (bookSize % 100) * static_cast<size_t>(percent) / 100;
  if (percent >= 100) targetSize = bookSize - 1;

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) return;

  int targetSpineIndex = spineCount - 1;
  size_t prevCumulative = 0;

  for (int i = 0; i < spineCount; i++) {
    const size_t cumulative = epub->getCumulativeSpineItemSize(i);
    if (targetSize <= cumulative) {
      targetSpineIndex = i;
      prevCumulative = (i > 0) ? epub->getCumulativeSpineItemSize(i - 1) : 0;
      break;
    }
  }

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  pendingSpineProgress = std::clamp(pendingSpineProgress, 0.0f, 1.0f);

  {
    RenderLock lock;
    clearDeferredReposition();
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    pendingPercentJump = true;
    section.reset();
  }
  requestUpdate();
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action) {
  auto progressChangeResultHandler = [this](const ActivityResult& result) {
    loadCachedBookmarks();
    if (result.isCancelled) {
      openReaderMenu();
    } else {
      const auto& sync = std::get<ProgressChangeResult>(result.data);

      if (sync.hasVisibleTextOffset && sync.spineIndex >= 0 && sync.spineIndex < epub->getSpineItemsCount()) {
        RenderLock lock;
        clearDeferredReposition();
        if (section && currentSpineIndex == sync.spineIndex) {
          const auto page = section->getPageForVisibleTextOffset(sync.visibleTextOffset);
          section->currentPage = page.value_or(std::max(0, sync.page));
        } else {
          currentSpineIndex = sync.spineIndex;
          pendingOffsetJump = sync.visibleTextOffset;
          nextPageNumber = std::max(0, sync.page);
          section.reset();
        }
        requestUpdate();
        return;
      }
      int targetSpineIndex = sync.spineIndex;
      int targetPage = sync.page;
      const int activeTotalPages = section ? section->estimatedTotalPages() : 0;
      const bool cachedPageMatchesActiveSection = section && sync.totalPages > 0 &&
                                                  currentSpineIndex == sync.spineIndex && sync.page >= 0 &&
                                                  sync.page < sync.totalPages && activeTotalPages == sync.totalPages;

      if (!cachedPageMatchesActiveSection && sync.hasSavedProgress) {
        const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
        CrossPointPosition fallback =
            ProgressMapper::toCrossPoint(epub, {sync.xpath, sync.percentage}, renderer, currentSpineIndex, totalPages);
        targetSpineIndex = fallback.spineIndex;
        targetPage = fallback.pageNumber;
        RenderLock lock(*this);
        setPendingTextOffset(fallback);
      }

      RenderLock lock;
      clearDeferredReposition();

      if (currentSpineIndex != targetSpineIndex) {
        currentSpineIndex = targetSpineIndex;
        nextPageNumber = targetPage;
        section.reset();
      } else if (section && section->currentPage != targetPage) {
        const int clampedTargetPage = std::max(0, targetPage);
        section->currentPage = clampedTargetPage;
      } else if (!section) {
        nextPageNumber = targetPage;
      }
      requestUpdate();
    }
  };

  switch (action) {
    case EpubReaderMenuActivity::MenuAction::AUTO_PAGE_TURN:
    case EpubReaderMenuActivity::MenuAction::ROTATE_SCREEN:
      // The menu handles these choices in its own popups.
      break;
    case EpubReaderMenuActivity::MenuAction::KEYBOARD_REMOTE:
      Pocket::KeyboardRemote::arm();
      requestUpdate();
      break;
    case EpubReaderMenuActivity::MenuAction::SELECT_CHAPTER: {
      const int spineIdx = currentSpineIndex;
      // Release the section while the chapter list is up (mirrors the
      // TEXT_SETTINGS path): picking a chapter resets it anyway, and its
      // tens-of-KB footprint is the difference between the chapter list
      // holding its CJK glyph arena (RAM-only repaints) and re-reading
      // glyphs from SD on every row step. Cancel restores via the same
      // cached-position rebuild TEXT_SETTINGS uses.
      {
        RenderLock lock;
        if (section) {
          rememberCurrentContentOffset();
          cachedSpineIndex = currentSpineIndex;
          cachedChapterTotalPageCount = section->pageCount;
          nextPageNumber = section->currentPage;
        }
        section.reset();
      }
      startActivityForResult(
          std::make_unique<EpubReaderChapterSelectionActivity>(renderer, mappedInput, epub, spineIdx),
          [this](const ActivityResult& result) {
            if (result.isCancelled) {
              openReaderMenu();
              return;
            }
            const auto& chapterResult = std::get<ChapterResult>(result.data);
            RenderLock lock;
            clearDeferredReposition();
            currentSpineIndex = chapterResult.spineIndex;
            pendingAnchor = chapterResult.anchor;
            nextPageNumber = 0;
            section.reset();
            requestUpdate();
          });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FOOTNOTES: {
      openFootnoteSelect(true);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TEXT_SETTINGS: {
      startActivityForResult(std::make_unique<TextSettingsActivity>(renderer, mappedInput, &sdFontSystem.registry(),
                                                                    TextSettingsActivity::Tab::Family),
                             [this](const ActivityResult&) {
                               {
                                 RenderLock lock;
                                 if (section) {
                                   rememberCurrentContentOffset();
                                   cachedSpineIndex = currentSpineIndex;
                                   cachedChapterTotalPageCount = section->pageCount;
                                   nextPageNumber = section->currentPage;
                                 }
                                 section.reset();
                               }
                               openReaderMenu();
                             });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::NIGHT_MODE:
      // Handled in-place by EpubReaderMenuActivity so its On/Off value updates
      // without closing the menu.
      break;
    case EpubReaderMenuActivity::MenuAction::FRONTLIGHT:
      // Handled in-place by EpubReaderMenuActivity using the live frontlight HAL.
      break;
    case EpubReaderMenuActivity::MenuAction::GO_TO_PERCENT: {
      const int initialPercent = bookPercentFor(chapterPosition());
      startActivityForResult(
          std::make_unique<EpubReaderPercentSelectionActivity>(renderer, mappedInput, initialPercent),
          [this](const ActivityResult& result) {
            if (result.isCancelled) {
              openReaderMenu();
            } else {
              jumpToPercent(std::get<PercentResult>(result.data).percent);
            }
          });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DICTIONARY: {
      openDictionaryWordSelect();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DISPLAY_QR: {
      if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
        std::string fullText = section->getTextFromSectionFile();
        if (!fullText.empty()) {
          startActivityForResult(std::make_unique<QrDisplayActivity>(renderer, mappedInput, fullText),
                                 [this](const ActivityResult&) { openReaderMenu(); });
          break;
        }
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_LIBRARY:
      activityManager.goToLibrary();
      return;
    case EpubReaderMenuActivity::MenuAction::GO_HOME: {
      activityManager.goToDefaultHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::DELETE_CACHE: {
      {
        RenderLock lock;
        if (epub && section) {
          uint16_t backupSpine = currentSpineIndex;
          uint16_t backupPage = section->currentPage;
          uint16_t backupPageCount = section->pageCount;
          section.reset();
          epub->clearCache();
          epub->setupCacheDir();
          if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
            LOG_ERR("ERS", "Failed to save progress before cache clear");
          }
        }
      }
      activityManager.leaveReader();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::SCREENSHOT: {
      {
        RenderLock lock;
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::SYNC: {
      launchKOReaderSync();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::SAVE_CLIPPING:
      openTextSelection(-1, -1, false);
      break;
    case EpubReaderMenuActivity::MenuAction::VIEW_CLIPPINGS: {
      auto list = makeUniqueNoThrow<EpubReaderClippingListActivity>(renderer, mappedInput, epub->getPath());
      if (list) startActivityForResult(std::move(list), progressChangeResultHandler);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::BOOKMARKS: {
      startActivityForResult(
          std::make_unique<EpubReaderBookmarksActivity>(renderer, mappedInput, epub, epub->getPath()),
          progressChangeResultHandler);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TOGGLE_BOOKMARK: {
      addBookmark();
      break;
    }
  }
}

void EpubReaderActivity::askReadingOffer() {
  const int totalPages = section->estimatedTotalPages();
  const float pageStart =
      totalPages > 0 ? static_cast<float>(section->currentPage) / static_cast<float>(totalPages) : 0;
  std::string question;
  std::string xpointer;
  float percentage = 0.0f;
  if (!PocketDaily::ReadingProgress::takeFurtherOffer(*epub, epub->calculateProgress(currentSpineIndex, pageStart),
                                                      question, xpointer, percentage)) {
    return;
  }
  auto confirm = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, question, "");
  if (!confirm) return;  // The offer stays pending; the next open asks again.
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::acceptOffer()) confirm->acceptAfterRenderForDeveloperTest();
#endif
  startActivityForResult(
      std::move(confirm), [this, xpointer = std::move(xpointer), percentage](const ActivityResult& r) {
        PocketDaily::ReadingProgress::discardOffer(*epub);
        if (r.isCancelled) return;
#ifdef ENABLE_DEV_REMOTE_FLASH
        if (PocketDaily::DevCapture::acceptOffer()) PocketDaily::DevCapture::offerAccepted();
#endif
        const int pages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
        const CrossPointPosition target =
            ProgressMapper::toCrossPoint(epub, {xpointer, percentage}, renderer, currentSpineIndex, pages);
        RenderLock lock(*this);
        setPendingTextOffset(target);
        if (!section || currentSpineIndex != target.spineIndex) {
          currentSpineIndex = target.spineIndex;
          nextPageNumber = target.pageNumber;
          section.reset();
        } else {
          section->currentPage = std::max(0, target.pageNumber);
        }
      });
}

void EpubReaderActivity::setPendingTextOffset(const CrossPointPosition& target) {
  if (target.hasTextOffset) {
    pendingTextOffset = PendingTextOffset{target.spineIndex, target.textOffset};
  } else {
    pendingTextOffset.reset();
  }
}

// Moves to the page holding the pending XPointer's character. A building section (or a
// partial) is laid out until a page starting past that character exists, so the landing is
// the exact page rather than the estimate toCrossPoint made without the layout.
bool EpubReaderActivity::resolvePendingTextOffset(const SectionLayout& layout) {
  const PendingTextOffset pending = *pendingTextOffset;
  pendingTextOffset.reset();
  if (!section || pending.spineIndex != currentSpineIndex) return true;  // navigated elsewhere meanwhile
  for (;;) {
    uint16_t page = 0;
    const auto lookup = section->findPageForTextOffset(pending.textOffset, page);
    if (lookup == Section::TextOffsetLookup::Found) {
      LOG_DBG("ERS", "Text offset %lu -> page %u (estimate %d)", static_cast<unsigned long>(pending.textOffset), page,
              section->currentPage);
      section->currentPage = page;
      return true;
    }
    if (lookup == Section::TextOffsetLookup::Unavailable) return true;  // keep the estimate
    if (!section->isBuilding() && !(section->isPartial() && layout.startBuild(*section))) {
      return true;
    }
    PocketDaily::ReaderPerf::addFlags(PocketDaily::ReaderPerf::FLAG_BUILT);
    if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
      LOG_ERR("ERS", "Failed during incremental section build");
      return false;
    }
  }
}

unsigned long EpubReaderActivity::confirmLongPressThreshold() const {
  switch (SETTINGS.longPressMenuFunction) {
    case CrossPointSettings::LP_MENU_BOOKMARK:
    case CrossPointSettings::LP_MENU_DICTIONARY:
    case CrossPointSettings::LP_MENU_CREATE_CLIPPING:
    case CrossPointSettings::LP_MENU_FOOTNOTES:
      return ReaderUtils::BOOKMARK_HOLD_MS;
    case CrossPointSettings::LP_MENU_KOSYNC:
      return KOREADER_STORE.hasCredentials() ? ReaderUtils::GO_HOME_MS : 0;
    case CrossPointSettings::LP_MENU_READER_MENU:
    case CrossPointSettings::LP_MENU_DISABLED:
    default:
      return 0;
  }
}

bool EpubReaderActivity::launchKOReaderSync() {
  if (!KOREADER_STORE.hasCredentials()) return false;

  RenderLock renderLock;

  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos;
  const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
  std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
  const std::string savedEpubPath = epub->getPath();

  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;
  }

  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    if (section) {
      nextPageNumber = section->currentPage;
    }
    discardOverlayPage();
    ImageBlock::releaseRenderCache();
    ImageBlock::setExtractor(nullptr, nullptr);
    section.reset();
    if (auto* fcm = renderer.getFontCacheManager()) {
      fcm->releaseSdFontCaches();
    }
    // No rendering may run while the chapter mapper borrows the framebuffer.
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
    }
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  activityManager.replaceActivity(std::make_unique<KOReaderSyncActivity>(
      renderer, mappedInput, savedEpubPath, localPos, std::move(localKoPos), std::move(localChapterName)));
  return true;
}

void EpubReaderActivity::applyInitialOrientation() {
  ReaderActivity::applyInitialOrientation();
  appliedOrientation = SETTINGS.orientation;
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  // Also runs when SETTINGS already holds the new value but this layout was
  // built for the old one — that is what an external change looks like here.
  if (SETTINGS.orientation == orientation && appliedOrientation == orientation) {
    return;
  }

  RenderLock lock(*this);
  if (section) {
    rememberCurrentContentOffset();
    cachedSpineIndex = currentSpineIndex;
    cachedChapterTotalPageCount = section->pageCount;
    nextPageNumber = section->currentPage;
  }

  if (SETTINGS.orientation != orientation) {
    SETTINGS.orientation = orientation;
    SETTINGS.saveToFile();
  }
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  appliedOrientation = orientation;
  section.reset();
}

void EpubReaderActivity::toggleAutoPageTurn(const uint8_t selectedPageTurnOption) {
  if (selectedPageTurnOption == 0 || selectedPageTurnOption >= std::size(PAGE_TURN_RATES)) {
    automaticPageTurnActive = false;
    return;
  }

  lastPageTurnTime = millis();
  pageTurnDuration = (1UL * 60 * 1000) / PAGE_TURN_RATES[selectedPageTurnOption];
  automaticPageTurnActive = true;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
    RenderLock lock;
    if (section) {
      rememberCurrentContentOffset();
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }
    section.reset();
  }
}

namespace {
namespace BuildLog = PocketDaily::BuildFailureLog;
static_assert(static_cast<uint8_t>(Section::BuildStep::HtmlStream) == BuildLog::STEP_HTML_STREAM &&
                  static_cast<uint8_t>(Section::BuildStep::SectionFile) == BuildLog::STEP_SECTION_FILE &&
                  static_cast<uint8_t>(Section::BuildStep::BuildContext) == BuildLog::STEP_BUILD_CONTEXT &&
                  static_cast<uint8_t>(Section::BuildStep::Parser) == BuildLog::STEP_PARSER &&
                  static_cast<uint8_t>(Section::BuildStep::BeginParse) == BuildLog::STEP_BEGIN_PARSE &&
                  static_cast<uint8_t>(Section::BuildStep::Layout) == BuildLog::STEP_LAYOUT &&
                  static_cast<uint8_t>(Section::BuildStep::Commit) == BuildLog::STEP_COMMIT,
              "BuildFailureLog step codes mirror Section::BuildStep");
static_assert(static_cast<uint8_t>(ZipFile::StreamError::Window) == 5 &&
                  static_cast<uint8_t>(ZipFile::StreamError::Method) == 9,
              "BuildFailureLog detail names mirror ZipFile::StreamError");
}  // namespace

// Keeps the failed step and the heap it met (read before the section is released) in
// /.crosspoint/last-build-error.bin for /api/status. Runs only on a build failure.
void EpubReaderActivity::recordBuildFailure() const {
  if (!epub) return;
  BuildLog::Entry entry;
  entry.book = static_cast<uint32_t>(std::hash<std::string>{}(epub->getPath()));
  entry.spine = static_cast<uint16_t>(std::max(0, currentSpineIndex));
  if (section) {
    entry.step = static_cast<uint8_t>(section->lastBuildFailure());
    entry.detail = section->lastBuildFailureDetail();
  }
  entry.freeHeap = ESP.getFreeHeap();
  entry.largestBlock = ESP.getMaxAllocHeap();
  entry.uptimeSec = millis() / 1000;
  snprintf(entry.version, sizeof(entry.version), "%s", CROSSPOINT_VERSION);
  LOG_ERR("ERS", "Section build failed: spine %d step %s (%u), free %u, largest block %u", currentSpineIndex,
          BuildLog::stepName(entry.step), static_cast<unsigned>(entry.detail), static_cast<unsigned>(entry.freeHeap),
          static_cast<unsigned>(entry.largestBlock));
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::readerWalkActive()) {
    entry.count = 1;
    PocketDaily::DevCapture::readerBuildFailed(entry);
    return;
  }
#endif
  if (!BuildLog::record(entry)) LOG_ERR("ERS", "Could not store the build failure record");
}

bool EpubReaderActivity::pageTurn(bool isForwardTurn) {
  RenderLock lock;
  if (!section) return false;
  clearDeferredReposition();
  pendingForwardBoundarySpine = -1;
  if (isForwardTurn) {
    if (section->currentPage < section->pageCount - 1 || section->mayHaveMorePages()) {
      if (section->currentPage + 1 >= section->pageCount) pendingForwardBoundarySpine = currentSpineIndex;
      section->currentPage++;
      lastPageTurnTime = millis();
      return true;
    } else if (currentSpineIndex + 1 < epub->getSpineItemsCount()) {
      if (Pocket::KeyboardRemote::active()) Pocket::KeyboardRemote::pauseForLayout();
      nextPageNumber = 0;
      currentSpineIndex++;
      section.reset();
      lastPageTurnTime = millis();
      return true;
    } else {
      Pocket::KeyboardRemote::stop();
      currentSpineIndex = epub->getSpineItemsCount();
      lastPageTurnTime = millis();
      return true;
    }
  } else {
    if (section->currentPage > 0) {
      section->currentPage--;
      lastPageTurnTime = millis();
      return true;
    } else if (currentSpineIndex > 0) {
      nextPageNumber = 0;
      pendingPageJump = LANDING_LAST_PAGE;
      currentSpineIndex--;
      section.reset();
      lastPageTurnTime = millis();
      // Changing chapter is an accepted turn, even though its page is built
      // asynchronously. REMOTE1 must retain this pending ID through reconnect.
      return true;
    }
  }
  return false;
}

bool EpubReaderActivity::skipPages(int amount) {
  if (!section) return false;
  if (amount > 0) {
    RenderLock lock;
    nextPageNumber = 0;
    currentSpineIndex++;
    section.reset();
    return true;
  } else {
    if (section->currentPage > 0) {
      section->currentPage = 0;
      return true;
    } else if (currentSpineIndex > 0) {
      Pocket::KeyboardRemote::stop();
      RenderLock lock;
      nextPageNumber = 0;
      currentSpineIndex--;
      section.reset();
      return true;
    }
  }
  return false;
}

bool EpubReaderActivity::isAtEndOfBook() const { return epub && currentSpineIndex >= epub->getSpineItemsCount(); }

void EpubReaderActivity::onReturnFromEndOfBook() {
  if (epub && epub->getSpineItemsCount() > 0) {
    currentSpineIndex = epub->getSpineItemsCount() - 1;
    nextPageNumber = 0;
    pendingPageJump = std::numeric_limits<uint16_t>::max();
  }
}

bool EpubReaderActivity::backgroundBuildWanted() const {
  return section && section->isBuilding() &&
         (section->isPartial() || static_cast<int>(section->pageCount) < section->currentPage + BUILD_WINDOW_AHEAD);
}

bool EpubReaderActivity::skipLoopDelay() {
  // The main loop holds the render lock while querying this hint.
  return !buildHeapPaused &&
         (backgroundBuildWanted() || (Pocket::KeyboardRemote::preparing() && section && section->isBuilding()));
}

void EpubReaderActivity::renderBook() {
  if (!renderer.hasFrameBuffer() &&
      (!section || section->isBuilding() || section->isPartial() || section->currentPage < 0 ||
       section->currentPage >= static_cast<int>(section->pageCount) || pendingSyncSaveError || pendingScreenshot ||
       showBookmarkMessage || showDictionaryMessage || overlay != Overlay::None)) {
    Pocket::KeyboardRemote::requestSlowRender();
    return;
  }
  currentPageLinks.clear();
  if (!epub) return;
  // Runs under the render task's RenderLock; catches every requestUpdate()
  // exit from the overlay while its deferred chrome refresh is still pending.
  settleOverlayRefresh();

  namespace Perf = PocketDaily::ReaderPerf;
  turnQueued.store(false);  // this render serves every turn queued so far
  inputQueued.store(false);
  if (perfTurnPending) {
    perfTurnPending = false;
    Perf::beginTurn(perfInputMs, perfTurnFlags);
  }
  // Renders that do not reach a page (end of book, errors) are not recorded; the page
  // path below calls endTurn() first, which makes this a no-op.
  struct PerfTurnGuard {
    PerfTurnGuard() = default;
    PerfTurnGuard(const PerfTurnGuard&) = delete;
    PerfTurnGuard& operator=(const PerfTurnGuard&) = delete;
    ~PerfTurnGuard() { PocketDaily::ReaderPerf::abortTurn(); }
  } perfTurnGuard;

  activeReaderFontId =
      sdFontSystem.ensureAutomaticReaderFontLoaded(renderer, epub && KoreanTypography::matches(epub->getLanguage()),
                                                   epub ? scriptFamily(epub->getLanguage()) : nullptr);
  ComplexShaper::setDocumentLanguage(epub ? epub->getLanguage().c_str() : "");
  // A page of the current chapter never renders next to a running pre-build (only the
  // forward turn into the pre-built chapter adopts it, below).
  if (section && layoutAhead) layoutAhead->dropBuilding();

  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  // Invalid EPUB markup, low memory, or an SD write failure used to leave the
  // persistent e-ink panel showing "Indexing" indefinitely. Replace it with a
  // terminal error state so exiting and reopening is never the only feedback.
  const auto showBuildError = [this]() {
    recordBuildFailure();
    section.reset();
    renderer.clearScreen();
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
    automaticPageTurnActive = false;
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_END_OF_BOOK), true, EpdFontFamily::BOLD);
    if (articleReadSaveFailed) GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
    renderer.displayBuffer();
    automaticPageTurnActive = false;
  };

  if (currentSpineIndex < 0) currentSpineIndex = 0;
  if (currentSpineIndex > epub->getSpineItemsCount()) currentSpineIndex = epub->getSpineItemsCount();

  if (currentSpineIndex == epub->getSpineItemsCount()) {
    return;
  }

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();

  if (automaticPageTurnActive &&
      (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight())) {
    orientedMarginBottom +=
        SETTINGS.screenMargin + statusBarHeight + UITheme::getInstance().getMetrics().statusBarVerticalMargin;
  } else {
    orientedMarginBottom += SETTINGS.screenMargin + statusBarHeight;
  }

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  const ReaderRenderSpec renderSpec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight);

  // Landing on the last page of a previous chapter (backward turn): see landingInProgress.
  const bool landing = !section && pendingPageJump.has_value() && *pendingPageJump == LANDING_LAST_PAGE;
  struct LandingGuard {
    std::atomic<bool>& flag;
    ~LandingGuard() { flag.store(false); }
  } landingGuard{landingInProgress};
  if (landing) {
    landingCancelled.store(false);
    landingExtraBack.store(0);
    landingInProgress.store(true);
  }
  // A forward press during that build: return to the first page of the chapter the reader
  // came from, keeping what was laid out (the section's destructor persists it as a partial).
  const auto cancelLanding = [&]() {
    LOG_DBG("ERS", "Back-turn build of section %d cancelled", currentSpineIndex);
    section.reset();
    currentSpineIndex++;
    nextPageNumber = 0;
    pendingPageJump.reset();
    landingCancelled.store(false);
    requestUpdate();
  };

  if (!section) {
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
    Perf::addFlags(Perf::FLAG_CHAPTER);

    const SectionLayout layout = layoutParams(viewportWidth, viewportHeight);
    shownLayout = layout;
    shownLayoutValid = true;
    // Adopt the idle pre-build of this chapter (finished or still laying out) when it was
    // made with the current layout. Jumps that need the whole chapter or an anchor map
    // (percent, footnote/TOC anchors) take the normal path.
    std::unique_ptr<Section> adopted;
    if (layoutAhead && !pendingPercentJump && pendingAnchor.empty()) {
      adopted = layoutAhead->adopt(currentSpineIndex, layout);
    } else if (layoutAhead) {
      layoutAhead->clear();
    }
    if (adopted) {
      section = std::move(adopted);
      Perf::addFlags(Perf::FLAG_PREBUILT);
      if (!section->isBuilding() && !section->isPartial()) cachedChapterTotalPageCount = 0;
      LOG_DBG("ERS", "Adopted pre-built section %d (%u pages%s)", currentSpineIndex, section->pageCount,
              section->isBuilding() ? ", still building" : "");
    } else {
      section = std::unique_ptr<Section>(new Section(epub, currentSpineIndex, renderer));
      // A finalized cache serves every page as-is. A partial cache (suspended build from a
      // previous session) serves its pages instantly too, but a build must still run to lay
      // out the rest -- it re-parses from the top in the background (HTML already cached,
      // pages are deterministic) and finalizes, so the partial machinery retires itself.
      const bool cacheLoaded = layout.load(*section);
      if (cacheLoaded) {
        // Matching render params means identical pagination, so the saved page number is valid
        // as-is: consume any pending settings-change reposition. Without this, a chapter total
        // saved while the section was still building (i.e. a watermark, not the real count)
        // would remap the resume page against the finalized count and teleport the reader.
        cachedChapterTotalPageCount = 0;
      }
      const bool cacheComplete = cacheLoaded && !section->isPartial();
      if (!cacheComplete) {
        if (section->isPartial()) {
          LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
        } else {
          LOG_DBG("ERS", "Cache not found, building...");
        }

        // Jumps that need the final pagination or the anchor map -- explicit page jumps,
        // fragment anchors, percent jumps, and cross-setting progress repositioning -- can't
        // resolve their landing page until the whole chapter is laid out, so they take the full
        // (blocking) build with the indexing popup. Everything else -- plain forward reads, resume,
        // and explicit page jumps -- only needs a specific page, so it builds incrementally to that
        // page and finishes the rest in loop(). The settings-change reposition (cachedChapterTotal*)
        // is NOT a full-build trigger: it's deferred to applyDeferredReposition() once the real page
        // count is known, so it never blocks the first page.
        // Only a percent jump truly needs the whole chapter up front (percent -> page needs the final
        // page count). Anchor jumps (TOC / chapter select / footnotes) resolve incrementally below --
        // the anchor is recorded as its page is laid out, so a chapter-top anchor lands on page 0
        // without indexing the whole chapter.
        const bool needsFullBuild = pendingPercentJump;
        Perf::addFlags(Perf::FLAG_BUILT);
        if (needsFullBuild) {
          GUI.drawPopup(renderer, tr(STR_INDEXING));
          // The popup's own refresh is a plain FAST, so force the page that replaces it onto the HALF
          // ghost-cleanup path -- otherwise the "INDEXING" text ghosts under the rendered page.
          pagesUntilFullRefresh = 1;
          const auto popupFn = [this]() { GUI.drawPopup(renderer, tr(STR_INDEXING)); };
          if (!section->createSectionFile(layout.renderSpec(), popupFn)) {
            LOG_ERR("ERS", "Failed to persist page data to SD");
            showBuildError();
            return;
          }
        } else {
          // Lay out just enough to show the landing page; loop() builds the rest behind it. Show the
          // indexing popup up front only when the build will actually be slow: a large spine (its
          // whole HTML must be inflated before page 1 can lay out -- the giant single-spine case), or
          // a deep resume/jump that must lay out many pages to reach the landing page. Tiny sections
          // build in a blink and stay popup-free.
          const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          // Popup only when the build will actually be slow: a big spine whose HTML still needs
          // inflating (the multi-second cost), or a deep page target. A reopen with cached HTML builds
          // fast, so no popup -- that's what made an already-indexed book look like it was reindexing.
          // A partial cache that already covers the target page shows it instantly: never popup.
          const bool willInflate = !section->hasHtmlCache();
          const bool anchorJump = !pendingAnchor.empty();
          bool showPopup;
          if (anchorJump) {
            // An anchor jump's cost is bounded by the anchor's page, not `target`. An anchor already
            // in the on-disk map (partial or finalized cache) lands instantly: no popup. Otherwise it
            // lies beyond the indexed watermark and the build may lay out the whole spine to find it,
            // so gate on spine size alone -- laying out a big spine takes seconds even with cached
            // HTML. Ordinary chapter-top TOC jumps resolve on page 0 and stay popup-free.
            showPopup = !section->findAnchor(pendingAnchor).has_value() && spineBytes > BUILD_POPUP_BYTE_THRESHOLD;
          } else {
            const bool targetAvailable = target < static_cast<int>(section->pageCount);
            showPopup = !targetAvailable && ((spineBytes > BUILD_POPUP_BYTE_THRESHOLD && willInflate) ||
                                             target > BUILD_POPUP_PAGE_THRESHOLD);
          }
          if (showPopup) {
            GUI.drawPopup(renderer, tr(STR_INDEXING));
            // HALF-clear the popup when the page replaces it, else "INDEXING" ghosts under the page.
            pagesUntilFullRefresh = 1;
          }
          if (!layout.startBuild(*section)) {
            LOG_ERR("ERS", "Failed to start section build");
            showBuildError();
            return;
          }
          // The on-disk map cannot change during the build, so read it once.
          const bool anchorOnDisk = anchorJump && section->findAnchor(pendingAnchor).has_value();
          while (!section->isBuildComplete() &&
                 (anchorJump ? !anchorOnDisk && !section->findAnchorDuringBuild(pendingAnchor)
                             : static_cast<int>(section->pageCount) <= target)) {
            // Anchor jump: build until the anchor's page is laid out (usually page 0). A partial's
            // on-disk anchor map was checked above, so an already-indexed anchor resolves immediately.
            // Otherwise: build until the target page exists. loop() builds the rest behind it.
            if (landing && landingCancelled.load()) {
              cancelLanding();
              return;
            }
            // The render lock is held for the whole build, so the main loop
            // cannot power the EEGO A4 panel down; left powered it fuzzes.
            if (BoardConfig::isEegoA4()) display.controllerIdle();
            if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
              LOG_ERR("ERS", "Failed during incremental section build");
              showBuildError();
              return;
            }
          }
        }
      } else {
        LOG_DBG("ERS", "Cache found, skipping build...");
      }
    }

    const bool explicitOffsetJump = pendingOffsetJump.has_value();
    const std::optional<uint32_t> offsetJump =
        explicitOffsetJump ? pendingOffsetJump
        : (pendingPageJump.has_value() || !pendingAnchor.empty() || currentSpineIndex != cachedSpineIndex)
            ? std::nullopt
            : cachedVisibleTextOffset;
    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) section->currentPage = 0;
    }

    if (offsetJump.has_value()) {
      if (const auto offsetPage = section->getPageForVisibleTextOffset(*offsetJump)) {
        section->currentPage = *offsetPage;
        clearDeferredReposition();
      }
    }
    if (explicitOffsetJump) {
      clearDeferredReposition();
    }
    pendingOffsetJump.reset();

    if (!pendingAnchor.empty()) {
      // Resolve from the pages laid out so far and/or the on-disk map (finalized or partial).
      const auto page = section->findAnchor(pendingAnchor);
      if (page) {
        section->currentPage = *page;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
      }
      pendingAnchor.clear();
    }

    if (pendingPercentJump && section->pageCount > 0) {
      int newPage = static_cast<int>(pendingSpineProgress * static_cast<float>(section->pageCount));
      if (newPage >= section->pageCount) newPage = section->pageCount - 1;
      section->currentPage = newPage;
      pendingPercentJump = false;
    }
  }

  // Extend the build to the requested page if needed (for partials and in-progress builds).
  // This runs every render, so it covers both the first page and any forward turn that gets
  // ahead of the background builder; pages already built do no work here.
  while (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    Perf::addFlags(Perf::FLAG_BUILT);
    // Start a build to extend a partial toward the requested page.
    if (!section->isBuilding() && !layoutParams(viewportWidth, viewportHeight).startBuild(*section)) {
      LOG_ERR("ERS", "Failed to start partial extension build");
      showBuildError();
      return;
    }
    // Extend until either the target page exists or the build completes.
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        showBuildError();
        return;
      }
    }
  }
  // For an in-progress incremental build, make sure the page we're about to show has been laid out.
  if (section->isBuilding()) {
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      Perf::addFlags(Perf::FLAG_BUILT);
      if (landing && landingCancelled.load()) {
        cancelLanding();
        return;
      }
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        showBuildError();
        return;
      }
    }
  }

  if (pendingTextOffset && !resolvePendingTextOffset(layoutParams(viewportWidth, viewportHeight))) {
    showBuildError();
    return;
  }

  // A forward turn can reach the build watermark before EOF is known.
  // If layout just proved there is no next page, carry that same turn across
  // the chapter boundary instead of repainting the page it started on.
  if (std::exchange(pendingForwardBoundarySpine, -1) == currentSpineIndex && section->isBuildComplete() &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    if (Pocket::KeyboardRemote::active()) Pocket::KeyboardRemote::pauseForLayout();
    nextPageNumber = 0;
    ++currentSpineIndex;
    section.reset();
    requestUpdate();
    return;
  }

  // The requested page is now as built as it will get. If it still lands past the end,
  // clamp to the last real page: the UINT16_MAX "last page" sentinel from backward chapter
  // navigation, an explicit jump beyond a finished chapter, or a stale saved position.
  // Guarded on !isBuilding() because a still-building section's pageCount is only the current
  // watermark (not the final count) and has already been driven far enough by the loops above.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    // A landing lands one page earlier per back press made while it was laid out.
    const int earlier = landing ? landingExtraBack.exchange(0) : 0;
    section->currentPage = std::max(0, static_cast<int>(section->pageCount) - 1 - earlier);
  }
  if (landing && landingCancelled.load()) {
    // Forward pressed after the layout finished but before the page was drawn.
    cancelLanding();
    return;
  }
  landingInProgress.store(false);

  // Apply a deferred settings-change reposition now that the real page count is known (a no-op for
  // a plain resume / unchanged pagination). If still building, this defers to loop() on completion.
  applyDeferredReposition();
  Perf::mark(Perf::STAGE_SECTION);

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  updateBookmarkFlag();

  {
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    auto p = section->loadPage(section->currentPage);
    if (!p) {
      // Cache recovery may parse or draw errors: first recover the normal
      // framebuffer/radio-off budget, preserving this one pending turn.
      if (!renderer.hasFrameBuffer()) {
        Pocket::KeyboardRemote::requestSlowRender();
        return;
      }
      // A load can fail on a corrupt/partial SD cache. Normally we clear the cache and
      // requestUpdate() to re-parse and retry, but bound the retries: if the page keeps
      // failing, requestUpdate() would re-enter render() forever and trip the watchdog.
      if (pageLoadRetryCount >= MAX_PAGE_LOAD_RETRIES) {
        LOG_ERR("ERS", "Page load failed %u times - giving up", pageLoadRetryCount);
        renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        renderStatusBar();
        renderer.displayBuffer();
        automaticPageTurnActive = false;
        showPendingSyncSaveError();
        return;
      }
      pageLoadRetryCount++;
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache (retry %u)", pageLoadRetryCount);
      // Abandon (not suspend) any active build BEFORE clearing: clearCache deletes the files,
      // and the destructor's suspend would otherwise commit tables into a deleted handle.
      section->abandonBuild();
      section->clearCache();
      section.reset();
      requestUpdate();  // Re-parse and try again after clearing cache
      automaticPageTurnActive = false;
      showPendingSyncSaveError();
      return;
    }
    // Page loaded successfully - reset the failure guard.
    pageLoadRetryCount = 0;
    Perf::mark(Perf::STAGE_PAGE);

    // Collect footnotes from the loaded page
    currentPageVisibleOffset = p->visibleTextOffset;
    currentPageFootnotes = std::move(p->footnotes);
    currentPageLinks = std::move(p->links);
    currentPageLinkMarginLeft = orientedMarginLeft;
    currentPageLinkMarginTop = orientedMarginTop;

    // The overlay and non-tiled grayscale renderer share the renderer's single
    // stored-BW slot. Release the old page snapshot before renderContents()
    // needs that slot, then snapshot the newly rendered page below.
    discardOverlayPage();

    const auto start = millis();
    if (!renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom,
                        orientedMarginLeft)) {
      Pocket::KeyboardRemote::requestSlowRender();
      return;
    }
    LOG_DBG("ERS", "Rendered page in %dms", millis() - start);
    lastRenderCompleteMs = millis();
    markPageRendered();
#ifdef ENABLE_DEV_REMOTE_FLASH
    tracePagePainted.store(true);
    const int total = section->estimatedTotalPages();
    const float fraction = total > 0 ? static_cast<float>(section->currentPage) / total : 0.0f;
    PocketDaily::DevCapture::readerPageRendered(
        currentSpineIndex, section->currentPage + 1,
        clampPercent(static_cast<int>(currentSpineInfo().bookProgress(fraction) * 100.0f + 0.5f)));
#endif
  }

  // Only persist when the position actually changed. render() also runs on menu,
  // bookmark and screenshot re-renders, and writeAtomic is several FAT ops for 6 bytes.
  // The write itself waits for PROGRESS_SAVE_IDLE_MS of idle time in loop()
  // (flushPendingProgress) or for onExit, so a turn never waits on it and rapid turns write
  // once; a crash inside that window resumes at most those last turns back.
  const int estimatedPageCount = section->estimatedTotalPages();
  if (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
      estimatedPageCount != lastSavedPageCount) {
    progressSavePending = true;
    pendingSaveSpine = currentSpineIndex;
    pendingSavePage = section->currentPage;
    pendingSavePageCount = estimatedPageCount;
    pendingSaveVisibleOffset = currentPageVisibleOffset;
    // Whole-book percent (7th byte), same math as saveProgress(), computed here on the render
    // task so the idle write touches nothing the next render may be changing.
    const float frac = estimatedPageCount > 0 ? static_cast<float>(section->currentPage) / estimatedPageCount : 0.0f;
    pendingSaveBookPercent = static_cast<int>(currentSpineInfo().bookProgress(frac) * 100.0f + 0.5f);
  } else {
    progressSavePending = false;
  }
  Perf::mark(Perf::STAGE_SAVE);
  Perf::endTurn();
  lastRenderDoneMs = millis();
  Pocket::KeyboardRemote::renderFinished();

  showPendingSyncSaveError();

  if (pendingScreenshot) {
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }

  if (showBookmarkMessage) {
    GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
  }

  if (remoteFailure != Pocket::KeyboardRemote::Failure::None) {
    using F = Pocket::KeyboardRemote::Failure;
    StrId label = StrId::STR_REMOTE_UNAVAILABLE;
    switch (remoteFailure) {
      case F::Memory:
        label = StrId::STR_REMOTE_LOW_MEMORY;
        break;
      case F::Battery:
        label = StrId::STR_REMOTE_LOW_BATTERY;
        break;
      case F::Pairing:
        label = StrId::STR_REMOTE_PAIR_FIRST;
        break;
      case F::None:
      case F::Busy:
      case F::Startup:
        break;
    }
    GUI.drawPopup(renderer, I18N.get(label));
  }
  if (showDictionaryMessage) {
    GUI.drawPopup(renderer, tr(STR_DICT_NO_DICT_SET));
  }
  if (SdCardFont::takeCorruptGlyphNotice()) {
    fontDamaged = true;
    showClippingMessage = true;
    clippingMessageTime = millis();
  }
  if (fontDamaged) {
    GUI.drawPopup(renderer, tr(STR_FONT_DAMAGED));
  } else if (showClippingMessage) {
    GUI.drawPopup(renderer, clippingSaved ? tr(STR_CLIPPING_SAVED) : tr(STR_CLIPPING_FAILED));
  }
  if (showFrontlightMessage && frontlightMessageText[0] != '\0') {
    GUI.drawPopup(renderer, frontlightMessageText);
  }

  // Toolbar menu: overlay the toolbar / panel on top of the freshly rendered page.
  if (overlay != Overlay::None && usesToolbarMenu()) {
    // The page just re-rendered under the overlay: refresh the snapshot that
    // backs panel->toolbar restores (any previous copy is stale).
    overlayPageStored = renderer.storeBwBuffer();
    ++overlayPaintsAfterRender;
    renderOverlay();
    // An open option picker rides on top of the freshly drawn panel.
    if (overlayPopup.isActive()) overlayPopup.render(renderer);
    // FAST, same as openOverlay: HALF's inverting pass flashes the sheet
    // (white, in night mode) on every repaint under an open panel. Any AA
    // residue a FAST differential leaves under the chrome has not shown in
    // practice; restore a HALF cleanup here if text ever visibly ghosts
    // through the sheet (see #2190 for the mechanism).
    pushOverlayRefresh();
  }
  layOutAhead();
}

void EpubReaderActivity::onEndOfBookRendered() {
  automaticPageTurnActive = false;
  if (pendingSyncSaveError) {
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  }
}

bool EpubReaderActivity::applyDeferredReposition() {
  if ((!cachedVisibleTextOffset.has_value() && cachedChapterTotalPageCount == 0) || !section || section->isBuilding()) {
    return false;
  }
  bool changed = false;
  if (currentSpineIndex == cachedSpineIndex) {
    int newPage = section->currentPage;
    bool mappedOffset = false;
    if (cachedVisibleTextOffset.has_value()) {
      if (const auto offsetPage = section->getPageForVisibleTextOffset(*cachedVisibleTextOffset)) {
        newPage = *offsetPage;
        mappedOffset = true;
      }
    }
    if (!mappedOffset && cachedChapterTotalPageCount > 0 && section->pageCount != cachedChapterTotalPageCount) {
      const float progress = static_cast<float>(section->currentPage) / static_cast<float>(cachedChapterTotalPageCount);
      newPage = static_cast<int>(progress * static_cast<float>(section->pageCount));
    }
    if (newPage < 0) newPage = 0;
    if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
      newPage = section->pageCount - 1;
    }
    if (newPage != section->currentPage) {
      section->currentPage = newPage;
      changed = true;
    }
  }
  clearDeferredReposition();
  return changed;
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if ((PocketDaily::DevCapture::readerWalkActive() || PocketDaily::DevCapture::keyboardRemoteTrialActive()))
    return true;
#endif
  // Whole-book percent for the AgentDeck glance strip (7th byte). Same math as
  // the status bar, from the chapter's cached spine sizes when it is the current one.
  const float frac = (pageCount > 0) ? (float)currentPage / (float)pageCount : 0.0f;
  const float progress = spineIndex == currentSpineIndex ? currentSpineInfo().bookProgress(frac)
                                                         : epub->calculateProgress(spineIndex, frac);
  const int bookPercent = (int)(progress * 100.0f + 0.5f);
  std::optional<uint32_t> offset;
  if (section && spineIndex == currentSpineIndex && currentPage >= 0 && currentPage < section->pageCount) {
    offset = currentPage == section->currentPage && currentPageVisibleOffset
                 ? currentPageVisibleOffset
                 : section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage));
  }
  return EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount, bookPercent, offset);
}

void EpubReaderActivity::flushPendingProgress(const bool fromLoop) {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if ((PocketDaily::DevCapture::readerWalkActive() || PocketDaily::DevCapture::keyboardRemoteTrialActive())) return;
#endif
  int spine = 0, page = 0, pageCount = 0, bookPercent = -1;
  std::optional<uint32_t> visibleOffset;
  {
    std::optional<RenderLock> lock;
    if (fromLoop) lock.emplace();  // onExit's caller already holds it
    if (!progressSavePending || !epub) return;
    progressSavePending = false;
    spine = pendingSaveSpine;
    page = pendingSavePage;
    pageCount = pendingSavePageCount;
    bookPercent = pendingSaveBookPercent;
    visibleOffset = pendingSaveVisibleOffset;
    lastSavedSpineIndex = spine;
    lastSavedPage = page;
    lastSavedPageCount = pageCount;
  }
  const unsigned long start = millis();
  // Only the SD write: the percent was computed by the render that queued the save.
  const bool saved = EpubReaderUtils::saveProgress(*epub, spine, page, pageCount, bookPercent, visibleOffset);
  const unsigned long elapsed = millis() - start;
  std::optional<RenderLock> lock;
  if (fromLoop) lock.emplace();
  if (!saved) {
    lastSavedSpineIndex = -1;  // retry at the next idle moment unless a newer position is queued
    if (!progressSavePending) {
      progressSavePending = true;
      pendingSaveSpine = spine;
      pendingSavePage = page;
      pendingSavePageCount = pageCount;
      pendingSaveBookPercent = bookPercent;
      pendingSaveVisibleOffset = visibleOffset;
    }
  }
  PocketDaily::ReaderPerf::addToLastTurn(PocketDaily::ReaderPerf::STAGE_SAVE, elapsed);
}

SectionLayout EpubReaderActivity::layoutParams(const uint16_t viewportWidth, const uint16_t viewportHeight) const {
  SectionLayout params;
  params.fontId = activeReaderFontId;
  params.lineCompression = SETTINGS.getReaderLineCompression();
  params.characterSpacing = SETTINGS.getCharacterSpacing();
  params.wordSpacingPercent = SETTINGS.wordSpacing;
  params.extraParagraphSpacing = SETTINGS.extraParagraphSpacing;
  params.paragraphAlignment = SETTINGS.paragraphAlignment;
  params.viewportWidth = viewportWidth;
  params.viewportHeight = viewportHeight;
  params.hyphenationEnabled = SETTINGS.hyphenationEnabled;
  params.embeddedStyle = SETTINGS.embeddedStyle;
  params.imageRendering = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW
                              ? static_cast<uint8_t>(CrossPointSettings::IMAGES_DISPLAY)
                              : SETTINGS.imageRendering;
  params.focusReadingEnabled = SETTINGS.focusReadingEnabled;
  return params;
}

void EpubReaderActivity::layOutAhead() {
  // Optional neighbour parsing must never compete with the bonded radio or
  // borrow the framebuffer while it is released for strip rendering. The
  // current chapter is prepared radio-off through the explicit LAYOUT path.
  if (Pocket::KeyboardRemote::active() || Pocket::KeyboardRemote::preparing()) return;
  if (!layoutAhead || !section || !shownLayoutValid || automaticPageTurnActive) return;
  // Runs on the render task after a complete page, holding the render lock; any button seen
  // by loop() (inputQueued) or a queued turn makes it stop after the page in progress.
  const auto yield = [](void* context) {
    const auto* self = static_cast<EpubReaderActivity*>(context);
    return self->inputQueued.load() || self->turnQueued.load();
  };
  const auto largestBlock = [](void*) { return static_cast<uint32_t>(ESP.getMaxAllocHeap()); };
  switch (layoutAhead->afterPage(section.get(), currentSpineIndex, shownLayout, yield, largestBlock, this)) {
    case ReaderLayoutAhead::Result::ShownFailed:
      recordBuildFailure();
      nextPageNumber = section->currentPage;
      section.reset();
      requestUpdate();
      break;
    case ReaderLayoutAhead::Result::ShownComplete:
      if (applyDeferredReposition()) requestUpdate();  // re-paginated since the saved position
      break;
    case ReaderLayoutAhead::Result::Done:
      break;
  }
}

float EpubReaderActivity::SpineInfo::bookProgress(const float spineRead) const {
  if (bookSize == 0) {
    return 0.0f;
  }
  const size_t curChapterSize = cumulative - previousCumulative;
  const float sectionProgSize = spineRead * static_cast<float>(curChapterSize);
  const float totalProgress = static_cast<float>(previousCumulative) + sectionProgSize;
  return totalProgress / static_cast<float>(bookSize);
}

const EpubReaderActivity::SpineInfo& EpubReaderActivity::currentSpineInfo() {
  if (spineInfo.spineIndex != currentSpineIndex) {
    spineInfo.spineIndex = currentSpineIndex;
    spineInfo.bookSize = epub->getBookSize();
    spineInfo.previousCumulative = currentSpineIndex >= 1 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
    spineInfo.cumulative = epub->getCumulativeSpineItemSize(currentSpineIndex);
    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    spineInfo.hasTocEntry = tocIndex != -1;
    spineInfo.tocTitle = spineInfo.hasTocEntry ? epub->getTocItem(tocIndex).title : std::string();
  }
  return spineInfo;
}

std::string EpubReaderActivity::statusBarTitle() {
  if (automaticPageTurnActive) {
    return tr(STR_AUTO_TURN_ENABLED) + std::to_string(60 * 1000 / pageTurnDuration);
  }
  if (SETTINGS.statusBarTitle == CrossPointSettings::STATUS_BAR_TITLE::CHAPTER_TITLE) {
    const SpineInfo& info = currentSpineInfo();
    return info.hasTocEntry ? info.tocTitle : std::string(tr(STR_UNNAMED));
  }
  if (SETTINGS.statusBarTitle == CrossPointSettings::STATUS_BAR_TITLE::BOOK_TITLE) {
    return epub->getTitle();
  }
  return {};
}

bool EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft) {
  (void)orientedMarginRight;
  (void)orientedMarginBottom;
  ReaderPageRenderer::Options options;
  options.fontId = activeReaderFontId;
  options.marginTop = orientedMarginTop;
  options.marginLeft = orientedMarginLeft;
  options.textAntiAliasing = SETTINGS.textAntiAliasing;
  // Night Mode dithers images on panels that skip the gray pass after an inverted page: an image
  // would keep only its B/W base, where both grays are black.
  const bool nightWithoutGray = display.isInverted() && !renderer.grayscaleCapabilities().supported();
  options.ditherImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW || nightWithoutGray;
  options.refreshFrequency = SETTINGS.getRefreshFrequency();
  options.drawStatusBar = [](void* context) { static_cast<EpubReaderActivity*>(context)->renderStatusBar(); };
  options.context = this;
  options.nextTurnQueued = [](void* context) { return static_cast<EpubReaderActivity*>(context)->turnQueued.load(); };
  // A CJK status-bar title is drawn with the loaded SD font (UiCjkFont reuses it when it
  // covers the text); load its glyphs with the page's instead of one SD open per glyph.
  const std::string title = statusBarTitle();
  const int loadedFontId = sdFontSystem.currentLoadedFontId();
  if (loadedFontId != 0 && !title.empty() && CjkScript::classify(title.c_str()) != CjkScript::Script::None) {
    options.statusText = title.c_str();
    options.statusFontId = loadedFontId;
  }
  if (Pocket::KeyboardRemote::streaming())
    return ReaderPageRenderer::renderStreaming(renderer, *page, options, Pocket::KeyboardRemote::streamBuffer(),
                                               Pocket::KeyboardRemote::STREAM_BYTES);
  display.setReaderRefresh(true);  // EEGO A4 uses a separate waveform for book pages
  // Images keep every gray level on panels that otherwise render the text
  // overlay with fewer.
  display.setOverlayFullTone(!options.ditherImages && page->hasImages());
  ReaderPageRenderer::render(renderer, *page, options, pagesUntilFullRefresh);
  display.setOverlayFullTone(false);
  display.setReaderRefresh(false);
  return true;
}

void EpubReaderActivity::renderStatusBar() {
  // Calculate progress in book. Use the estimated total while a giant spine is still building so
  // "page X of Y" and the progress bar don't read off the small build watermark.
  const int currentPage = section->currentPage + 1;
  const float pageCount = section->estimatedTotalPages();
  const float sectionChapterProg = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) : 0;
  const float bookProgress = currentSpineInfo().bookProgress(sectionChapterProg) * 100;

  // Chapter titles come from currentSpineInfo(), which reads the TOC once per spine item.
  const std::string title = statusBarTitle();

  int textYOffset = 0;

  if (automaticPageTurnActive) {
    const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
    if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
      textYOffset += UITheme::getInstance().getMetrics().statusBarVerticalMargin;
    }
  }

  // The parser can continue laying out pages after the footer is drawn. UI
  // font discovery may evict its SD face from the single reader-font slot.
  const int titleFont =
      CjkScript::classify(title.c_str()) == CjkScript::Script::None ? SMALL_FONT_ID : activeReaderFontId;
  GUI.drawStatusBar(renderer, bookProgress, currentPage, pageCount, title, 0, textYOffset, true, currentPageBookmarked,
                    section ? section->isBuilding() : false, titleFont);
}

// ---------------------------------------------------------------------------
// Toolbar reader menu
// ---------------------------------------------------------------------------

namespace {
constexpr StrId kTextRowNames[] = {StrId::STR_FONT, StrId::STR_FONT_SIZE, StrId::STR_LINE_SPACING,
                                   StrId::STR_PARA_ALIGNMENT, StrId::STR_FOCUS_READING};
constexpr StrId kSpacingIds[] = {StrId::STR_TIGHT, StrId::STR_NORMAL, StrId::STR_WIDE, StrId::STR_EXTRA_WIDE};
constexpr StrId kAlignIds[] = {StrId::STR_JUSTIFY,     StrId::STR_ALIGN_LEFT,   StrId::STR_CENTER,
                               StrId::STR_ALIGN_RIGHT, StrId::STR_BOOK_S_STYLE, StrId::STR_DEFAULT_VALUE};
constexpr int kTextRowCount = static_cast<int>(std::size(kTextRowNames));
static_assert(std::size(kSpacingIds) == CrossPointSettings::LINE_COMPRESSION_COUNT, "line spacing labels");
static_assert(std::size(kAlignIds) == CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT, "alignment labels");
}  // namespace

bool EpubReaderActivity::usesToolbarMenu() const {
  // Both board classes drive the same chrome: touch through the FreeInkUI tap
  // targets, buttons through the focused-tool pill and the panel cursor.
  return SETTINGS.readerMenuStyle == CrossPointSettings::READER_MENU_TOOLBAR;
}

std::string EpubReaderActivity::currentChapterTitle() const {
  if (!epub) return "";
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) {
    return epub->getTocItem(tocIndex).title;
  }
  return tr(STR_UNNAMED);
}

std::string EpubReaderActivity::textRowName(int row) const {
  return row >= 0 && row < kTextRowCount ? I18N.get(kTextRowNames[row]) : "";
}

std::string EpubReaderActivity::textRowValue(int row) const {
  static constexpr StrId kFamily[] = {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS};
  switch (row) {
    case 0:
      if (SETTINGS.sdFontFamilyName[0] != '\0') return SETTINGS.sdFontFamilyName;
      return I18N.get(kFamily[SETTINGS.fontFamily % CrossPointSettings::FONT_FAMILY_COUNT]);
    case 1:
      return std::to_string(SETTINGS.fontPointSize) + " pt";
    case 2:
      return I18N.get(kSpacingIds[SETTINGS.lineSpacing % CrossPointSettings::LINE_COMPRESSION_COUNT]);
    case 3:
      return I18N.get(kAlignIds[SETTINGS.paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT]);
    case 4:
      return SETTINGS.focusReadingEnabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    default:
      return "";
  }
}

// Live apply: persist, re-paginate, and let renderBook() redraw the page with
// the open panel back on top -- the book itself is the preview.
void EpubReaderActivity::applyTextSettingLive() {
  applyReaderTextSettings();
  discardOverlayPage();  // the stored page is laid out with the old settings
  requestUpdate();
}

// Settings-style option pickers for the Text panel's enum rows. Every
// selection applies immediately to the page under the sheet.
void EpubReaderActivity::showTextRowPopup(const int row) {
  switch (row) {
    case 1: {
      // The point sizes the active family actually ships.
      const auto sizes = readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.sdFontFamilyName);
      if (sizes.empty()) return;
      std::vector<std::string> labels;
      labels.reserve(sizes.size());
      for (const uint8_t size : sizes) labels.push_back(std::to_string(size) + " pt");
      const uint8_t cur = snapToNearestPointSize(sizes, SETTINGS.fontPointSize);
      int curIdx = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        if (sizes[i] == cur) curIdx = static_cast<int>(i);
      }
      overlayPopup.show(StrId::STR_FONT_SIZE, labels, curIdx, [this, sizes](int idx) {
        if (idx < 0 || idx >= static_cast<int>(sizes.size())) return;
        SETTINGS.fontPointSize = sizes[idx];
        applyTextSettingLive();
      });
      break;
    }
    case 2:
      overlayPopup.show(StrId::STR_LINE_SPACING, kSpacingIds, static_cast<int>(std::size(kSpacingIds)),
                        SETTINGS.lineSpacing % CrossPointSettings::LINE_COMPRESSION_COUNT, [this](int idx) {
                          SETTINGS.lineSpacing = static_cast<uint8_t>(idx);
                          applyTextSettingLive();
                        });
      break;
    case 3:
      overlayPopup.show(StrId::STR_PARA_ALIGNMENT, kAlignIds, static_cast<int>(std::size(kAlignIds)),
                        SETTINGS.paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT, [this](int idx) {
                          SETTINGS.paragraphAlignment = static_cast<uint8_t>(idx);
                          applyTextSettingLive();
                        });
      break;
    default:
      return;
  }
  paintOverlayPopup();
}

void EpubReaderActivity::discardOverlayPage() {
  if (!overlayPageStored) return;
  renderer.discardStoredBwBuffer();
  overlayPageStored = false;
}

// Push freshly painted overlay chrome. Where the panel supports it the refresh
// is fired deferred: the loop keeps polling input while the waveform runs, so
// the chrome answers taps and buttons the moment it is visible instead of only
// after a blocking displayBuffer() returns. Caller must hold the RenderLock.
void EpubReaderActivity::pushOverlayRefresh() {
  if (renderer.supportsAsyncRefresh()) {
    renderer.displayBufferAsync(HalDisplay::FAST_REFRESH);
    overlayRefreshPending = true;
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

// Wait out a pending deferred overlay refresh and reseed the panel's
// differential baseline from the framebuffer: the shadow-free async path skips
// the post-refresh resync, so without this the next FAST diff would run
// against the frame from before the chrome and leave stale pixels on the
// glass. Caller must hold the RenderLock.
void EpubReaderActivity::settleOverlayRefresh() {
  if (!overlayRefreshPending) return;
  overlayRefreshPending = false;
  renderer.cleanupGrayscaleWithFrameBuffer();  // waits, then reseeds the baseline
}

void EpubReaderActivity::openOverlay(Overlay target) {
  Pocket::KeyboardRemote::stop();
  mappedInput.resetHomeButtonInput();
  const Overlay previous = overlay;
  const uint32_t paintsBefore = overlayPaintsAfterRender.load();
  if (!toolbarUi) toolbarUi = std::make_unique<ReaderToolbarUi>(renderer);
  if (previous == Overlay::None) toolbarUi->begin();
  // Buttons show a cursor from the start; touch boards only once a button moves it.
  panelCursorShown = !mappedInput.hasTouch();
  switch (target) {
    case Overlay::Toolbar:
      focusedTool = 0;
      break;
    case Overlay::Contents:
      panelIndex = std::max(0, epub->getTocIndexForSpineIndex(currentSpineIndex));
      // Fresh viewport opening on the current chapter, cursor shown or not.
      toolbarUi->nav().reset(panelIndex);
      toolbarUi->nav().top = panelIndex;
      break;
    case Overlay::Text:
      panelIndex = 0;
      toolbarUi->nav().reset();
      break;
    case Overlay::More:
      panelIndex = 0;
      buildMoreActions();
      toolbarUi->nav().reset();
      break;
    default:
      break;
  }
  panelHoldJumped = false;
  // Publish last: a page render in flight may paint the overlay as soon as it sees this.
  overlay = target;

  // The page is already on screen and still in the framebuffer, so paint the
  // chrome straight onto it and push one refresh. requestUpdate() would
  // re-render the whole page first: slow, and visibly wrong, since that repaint
  // lands before the overlay does.
  //
  // Refresh mode: FAST for every overlay paint, first open included. The AA
  // pass only grays glyph edges, and residue a FAST differential leaves under
  // the sheet has not shown in practice; it also self-heals on the
  // Xteink-class panels, whose close path re-renders the page. If text or
  // images ever visibly ghost through the chrome, restore a HALF cleanup on
  // the first open (see #2190 for the mechanism).
  if (section) {
    // Serialize against the render task: renderBook may be mid-page (status
    // bar included) in the shared framebuffer, and painting the chrome from
    // the loop task at the same time interleaves the two frames.
    RenderLock lock;
    settleOverlayRefresh();
    if (previous == Overlay::None && overlayPaintsAfterRender.load() != paintsBefore) {
      // A page render was in flight: renderBook() finished it while this waited
      // for the lock, saw the overlay open, snapshotted the clean page and
      // painted the chrome. Doing it again here would snapshot the page with
      // the chrome on it and push a second refresh.
      return;
    }
    if (previous == Overlay::None) {
      // Snapshot the clean page so stepping back from a panel to the toolbar
      // (and closing, where supported) can restore it without a re-render.
      overlayPageStored = renderer.storeBwBuffer();
    } else if (overlayPageStored) {
      // Overlay -> overlay: wipe the previous chrome (toolbar header, sheet,
      // progress row) back to the clean page so none of it shows around or
      // through the new sheet; re-store for the next transition. No baseline
      // resync: the glass still shows the old chrome, and the differential
      // must keep diffing against it to erase it.
      renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
      overlayPageStored = renderer.storeBwBuffer();
    }
    renderOverlay();
    pushOverlayRefresh();
  } else {
    requestUpdate();  // no page yet: renderBook() draws the overlay once it is
  }
}

// Close the overlay back to the reading page. Boards without the Xteink
// grayscale-AA pass restore the page snapshot and push one FAST refresh -- no
// re-render, no flash; Xteink boards re-render to restore the AA planes.
void EpubReaderActivity::closeOverlayToPage() {
  mappedInput.resetHomeButtonInput();
  overlay = Overlay::None;
  overlayPopup.dismiss();  // an option picker cannot outlive its panel
  toolbarUi.reset();       // ~1 KB of interaction table + props, only needed while open
  if (!xteinkClassPanel() && overlayPageStored) {
    RenderLock lock;  // the render task shares the framebuffer
    settleOverlayRefresh();
    // No baseline resync: the glass shows the chrome, and erasing it needs
    // the differential to keep diffing against the last pushed frame.
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }
  discardOverlayPage();
  requestUpdate();  // redraw the clean page
}

void EpubReaderActivity::renderOverlay() {
  if (!epub || !section || !toolbarUi) return;

  ReaderToolbarUi::Model model;
  // Borrow the bounded UI face only while drawing. The reader keeps its own
  // font and the symbols fallback is restored before the next page render.
  const auto paint = [&] {
    const auto owner = sdFontSystem.beginReaderOverlayUiFont(renderer);
    toolbarUi->setModel(model);
    toolbarUi->render();
    sdFontSystem.endReaderOverlayUiFont(owner);
  };
  // The toolbar's tool pill is the button-navigation cursor: tap-first (same
  // convention as the panel lists), it only shows once a button has moved it.
  // Panels override below: there the pill marks the open panel on every board.
  model.activeTool = (overlay == Overlay::Toolbar && !panelCursorShown) ? -1 : focusedTool;
  // Strings the model points at live here until render() returns.
  std::string chapterTitle, pageInfo;

  if (overlay == Overlay::Toolbar) {
    model.showExitButtons = mappedInput.hasTouch();
    chapterTitle = currentChapterTitle();
    const int pageCount = section->estimatedTotalPages();
    const float chapterProgress =
        pageCount > 0 ? static_cast<float>(section->currentPage + 1) / static_cast<float>(pageCount) : 0.0f;
    const float bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress);
    pageInfo = std::to_string(section->currentPage + 1) + "/" + std::to_string(pageCount) + "   " +
               std::to_string(clampPercent(static_cast<int>(bookProgress * 100.0f + 0.5f))) + "%";
    model.chapterTitle = chapterTitle.c_str();
    model.pageInfo = pageInfo.c_str();
    model.progressPermille = static_cast<int>(bookProgress * 1000.0f + 0.5f);
    paint();
    return;
  }

  // Panels (Contents / Text / More): a bottom sheet over the page.
  model.panel = true;
  if (!mappedInput.hasTouch()) {
    model.denseRows = true;
  }
  // Tap-first: the cursor is only drawn once a button has moved it, so a
  // tapped row does not stay inverted after its action.
  model.selectedIndex = panelCursorShown ? panelIndex : -1;
  if (overlay == Overlay::Contents) {
    model.panelTitle = tr(STR_TOOL_CONTENTS);
    model.itemCount = epub->getTocItemsCount();
    model.rowText = [this](int i) {
      const auto item = epub->getTocItem(i);
      const int depth = item.level > 1 ? (item.level - 1) * 2 : 0;
      return std::string(depth, ' ') + item.title;
    };
  } else if (overlay == Overlay::Text) {
    model.panelTitle = tr(STR_TOOL_TEXT);
    model.itemCount = kTextRowCount;
    model.rowText = [this](int i) { return textRowName(i); };
    model.rowValue = [this](int i) { return textRowValue(i); };
  } else {
    model.panelTitle = tr(STR_TOOL_MORE);
    model.itemCount = static_cast<int>(moreItems.size());
    model.rowText = [this](int i) { return moreRowName(i); };
    model.rowValue = [this](int i) { return moreRowValue(i); };
  }
  paint();
}

void EpubReaderActivity::handleOverlayInput() {
  if (!toolbarUi) return;

  // A modal option picker over the panel owns all input while open.
  if (overlayPopup.isActive()) {
    overlayPopup.handleInput(mappedInput, [this] {
      if (overlayPopup.isActive()) {
        paintOverlayPopup();  // highlight moved
        return;
      }
      // Dismissed or selected: erase the dialog -- clean page back, then the
      // panel over it (the dialog can overhang the sheet onto the page).
      RenderLock lock;
      settleOverlayRefresh();
      if (overlayPageStored) {
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
        renderOverlay();
        pushOverlayRefresh();
      } else {
        requestUpdate();
      }
    });
    return;
  }
  const auto fastRedraw = [this] {
    RenderLock lock;  // the render task shares the framebuffer
    settleOverlayRefresh();
    renderOverlay();
    pushOverlayRefresh();
  };

  // Jump to another spine item (chapter scrub). The overlay stays up and is
  // re-drawn over the new page by renderBook().
  const auto gotoSpine = [this](int target) {
    const int spineCount = epub->getSpineItemsCount();
    target = std::clamp(target, 0, spineCount - 1);
    if (target != currentSpineIndex) {
      RenderLock lock;
      clearDeferredReposition();
      nextPageNumber = 0;
      currentSpineIndex = target;
      section.reset();
    }
    requestUpdate();
  };
  const auto toolOverlay = [](int tool) {
    return tool == 0 ? Overlay::Contents : (tool == 1 ? Overlay::Text : Overlay::More);
  };

  // Touch first: FreeInkUI routes the frame against the tap targets the last
  // render registered and hands back the action it mapped to.
  const auto routed = toolbarUi->route(mappedInput);

  // --- Toolbar ---
  if (overlay == Overlay::Toolbar) {
    switch (routed.event) {
      case ReaderToolbarUi::Event::Dismiss:
        closeOverlayToPage();
        return;
      case ReaderToolbarUi::Event::Tool:
        if (routed.value == ReaderToolbarUi::ExitHome || routed.value == ReaderToolbarUi::ExitLibrary) {
          using MA = EpubReaderMenuActivity::MenuAction;
          activateOverlayAction(routed.value == ReaderToolbarUi::ExitHome ? MA::GO_HOME : MA::GO_LIBRARY);
          return;
        }
        focusedTool = routed.value;
        openOverlay(toolOverlay(focusedTool));
        return;
      case ReaderToolbarUi::Event::PrevChapter:
        gotoSpine(currentSpineIndex - 1);
        return;
      case ReaderToolbarUi::Event::NextChapter:
        gotoSpine(currentSpineIndex + 1);
        return;
      case ReaderToolbarUi::Event::Scrub:
        gotoSpine(static_cast<int>((static_cast<float>(routed.permille) / 1000.0f) *
                                       static_cast<float>(epub->getSpineItemsCount() - 1) +
                                   0.5f));
        return;
      default:
        break;
    }
    if (routed.routed) return;  // a touch frame the chrome consumed (or dead space)

    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      closeOverlayToPage();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      focusedTool = (focusedTool + 2) % 3;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      focusedTool = (focusedTool + 1) % 3;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      openOverlay(toolOverlay(focusedTool));
      return;
    }
    const bool prev = mappedInput.wasReleased(MappedInputManager::Button::Up);
    const bool next = mappedInput.wasReleased(MappedInputManager::Button::Down);
    if (prev || next) {
      gotoSpine(currentSpineIndex + (next ? 1 : -1));
    }
    return;
  }

  // --- Panels (Contents / Text / More) ---
  const int count = overlay == Overlay::Contents ? epub->getTocItemsCount()
                    : overlay == Overlay::Text   ? kTextRowCount
                                                 : static_cast<int>(moreItems.size());
  const int pageRows = std::max(1, toolbarUi->visibleRows());

  // Activate the highlighted row: change a value / jump to a chapter / run an
  // action. Shared by the Confirm button and a row tap.
  const auto activateRow = [this, count, &fastRedraw] {
    if (panelIndex < 0 || panelIndex >= count) return;
    if (overlay == Overlay::Text) {
      if (panelIndex == 0) {
        // Full font picker (built-in + SD fonts, live preview) -- the same
        // screen Settings uses; a popup cannot scroll a long font list.
        overlay = Overlay::None;
        overlayPopup.dismiss();
        discardOverlayPage();
        {
          RenderLock lock;  // the picker paints the framebuffer next
          settleOverlayRefresh();
        }
        startActivityForResult(std::make_unique<TextSettingsActivity>(renderer, mappedInput, &sdFontSystem.registry(),
                                                                      TextSettingsActivity::Tab::Family),
                               [this](const ActivityResult&) {
                                 applyReaderTextSettings();
                                 overlay = Overlay::Text;  // back to the Text panel
                                 panelIndex = 0;
                                 if (toolbarUi) toolbarUi->begin();  // the picker drew its own FUI screen
                                 requestUpdate();                    // re-render page + Text panel
                               });
      } else if (panelIndex == 4) {
        // Focus Reading is a genuine on/off: a tap toggles and applies live.
        SETTINGS.focusReadingEnabled = SETTINGS.focusReadingEnabled ? 0 : 1;
        applyTextSettingLive();
      } else {
        // Enum rows open the Settings-style option picker.
        showTextRowPopup(panelIndex);
      }
    } else if (overlay == Overlay::Contents) {
      const auto item = epub->getTocItem(panelIndex);
      if (item.spineIndex != -1) {
        RenderLock lock;
        clearDeferredReposition();
        currentSpineIndex = item.spineIndex;
        pendingAnchor = item.anchor;
        nextPageNumber = 0;
        section.reset();
      }
      overlay = Overlay::None;
      discardOverlayPage();
      requestUpdate();
    } else if (overlay == Overlay::More) {
      activateMoreRow(panelIndex);
    }
  };

  // Steps up to the toolbar -- the Back button and a tap on the page above
  // the sheet.
  const auto dismissPanel = [this, &fastRedraw] {
    overlay = Overlay::Toolbar;
    // Restore the snapshotted page under the toolbar instead of re-rendering
    // it (2+ refreshes -> one FAST). Re-store right away so another panel
    // round-trip can restore again.
    if (overlayPageStored) {
      {
        RenderLock lock;  // the render task shares the framebuffer
        settleOverlayRefresh();
        // No baseline resync: the glass shows the panel, and erasing it needs
        // the differential to keep diffing against the last pushed frame.
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
      }
      fastRedraw();  // takes its own RenderLock
      return;
    }
    requestUpdate();
  };

  // Pages the list by one screen of rows through the nav (measured page size,
  // no-op at the ends). A shown cursor rides along so the buttons continue
  // from what is visible; on touch boards only the viewport moves.
  const auto pageList = [this, count, pageRows, &fastRedraw](int direction) {
    if (count <= 0) return;
    const bool moved = toolbarUi->nav().scrollBy(direction * pageRows, count);
    if (panelCursorShown) {
      panelIndex = std::clamp(panelIndex + direction * pageRows, 0, count - 1);
      fastRedraw();
      return;
    }
    if (moved) fastRedraw();
  };

  switch (routed.event) {
    case ReaderToolbarUi::Event::Dismiss:
      dismissPanel();
      return;
    case ReaderToolbarUi::Event::Tool: {
      // Sheet-bottom tool switcher: hop straight to another panel.
      const Overlay target = toolOverlay(routed.value);
      if (target != overlay) {
        focusedTool = routed.value;
        openOverlay(target);
      }
      return;
    }
    case ReaderToolbarUi::Event::Row:
      // A tap on the right-edge strip pages the sheet instead (upper half =
      // previous page, lower half = next): swipes are unreliable on etched
      // glass, and a long contents list needs a fast way through.
      if (routed.x >= renderer.getScreenWidth() - 44) {
        pageList(routed.y >= renderer.getScreenHeight() - (renderer.getScreenHeight() * 62) / 200 ? 1 : -1);
        return;
      }
      panelIndex = routed.value;
      panelCursorShown = false;
      activateRow();
      return;
    default:
      break;
  }
  // Swipe up/down pages the list. Checked before the routed-frame return:
  // FUI routes every touch frame over the sheet, so a swipe's frames count as
  // routed (without dispatching -- too much travel for a tap) and the gesture
  // would otherwise never be seen.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    pageList(swipe == MappedInputManager::SwipeDir::Up ? 1 : -1);
    return;
  }
  if (routed.routed) return;  // consumed by the chrome (title band, dead space)

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    dismissPanel();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateRow();
    return;
  }

  // Up/Down (side) and Left/Right (front) move the cursor: a tap steps one
  // row, holding past PANEL_HOLD_MS jumps PANEL_HOLD_STEP rows in one go, which
  // is how you cross a hundreds-of-chapters contents list without a press per
  // row. The jump fires once on the hold and swallows the release that ends it,
  // so it never doubles up with the tap step.
  if (count > 0) {
    const bool up = mappedInput.isPressed(MappedInputManager::Button::Up) ||
                    mappedInput.isPressed(MappedInputManager::Button::Left);
    const bool down = mappedInput.isPressed(MappedInputManager::Button::Down) ||
                      mappedInput.isPressed(MappedInputManager::Button::Right);
    if (!panelHoldJumped && (up || down) && mappedInput.getHeldTime() >= PANEL_HOLD_MS) {
      const int step = down ? PANEL_HOLD_STEP : -PANEL_HOLD_STEP;
      panelIndex = std::clamp(panelIndex + step, 0, count - 1);
      panelHoldJumped = true;
      panelCursorShown = true;
      fastRedraw();
      return;
    }

    const bool releasedUp = mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                            mappedInput.wasReleased(MappedInputManager::Button::Left);
    const bool releasedDown = mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                              mappedInput.wasReleased(MappedInputManager::Button::Right);
    if (releasedUp || releasedDown) {
      if (!panelHoldJumped) {
        panelIndex = releasedUp ? ButtonNavigator::previousIndex(panelIndex, count)
                                : ButtonNavigator::nextIndex(panelIndex, count);
        panelCursorShown = true;
        fastRedraw();
      }
      panelHoldJumped = false;
    }
  }
}

// First paint of the option picker over the panel (and highlight repaints).
// The dialog draws over the current framebuffer without clearing; erasing it
// on dismissal is the popup gate's restore in handleOverlayInput().
void EpubReaderActivity::paintOverlayPopup() {
  RenderLock lock;
  settleOverlayRefresh();
  overlayPopup.render(renderer);
  pushOverlayRefresh();
}

void EpubReaderActivity::applyReaderTextSettings() {
  SETTINGS.saveToFile();
  // (Re)load or unload the selected SD-card font for the current family/size.
  // The reader otherwise only loads SD fonts on book open, so without this an
  // in-reader font change wouldn't take effect until re-opening the book.
  sdFontSystem.ensureLoaded(renderer);
  RenderLock lock;
  if (section) {
    rememberCurrentContentOffset();
    cachedSpineIndex = currentSpineIndex;
    cachedChapterTotalPageCount = section->pageCount;
    nextPageNumber = section->currentPage;
  }
  section.reset();  // force re-pagination with the new settings
}

// The More panel carries everything the classic list menu offers except the
// two entries that have their own tool (chapters -> Contents, text -> Text).
void EpubReaderActivity::buildMoreActions() {
  using MA = EpubReaderMenuActivity::MenuAction;
  EpubReaderMenuActivity::buildMenuItems(moreItems, !currentPageFootnotes.empty(), !cachedBookmarks.empty());
  moreItems.erase(std::remove_if(moreItems.begin(), moreItems.end(),
                                 [](const auto& item) {
                                   return item.action == MA::SELECT_CHAPTER || item.action == MA::TEXT_SETTINGS;
                                 }),
                  moreItems.end());
}

std::string EpubReaderActivity::moreRowName(int row) const {
  return row >= 0 && row < static_cast<int>(moreItems.size()) ? I18N.get(moreItems[row].labelId) : "";
}

std::string EpubReaderActivity::moreRowValue(int row) const {
  using MA = EpubReaderMenuActivity::MenuAction;
  static constexpr StrId kOrient[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_ORIENTATION_INVERTED,
                                      StrId::STR_LANDSCAPE_CCW};
  static_assert(std::size(kOrient) == CrossPointSettings::ORIENTATION_COUNT, "orientation labels");
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return "";
  switch (moreItems[row].action) {
    case MA::ROTATE_SCREEN:
      return I18N.get(kOrient[SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT]);
    case MA::AUTO_PAGE_TURN:
      return (autoTurnOption == 0 || autoTurnOption >= static_cast<int>(std::size(PAGE_TURN_RATES)))
                 ? std::string(tr(STR_STATE_OFF))
                 : std::to_string(PAGE_TURN_RATES[autoTurnOption]);
    case MA::NIGHT_MODE:
      return SETTINGS.screenInverted ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    case MA::FRONTLIGHT:
      return Frontlight.isOn() ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    default:
      return "";
  }
}

void EpubReaderActivity::activateMoreRow(int row) {
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return;
  activateOverlayAction(moreItems[row].action);
}

void EpubReaderActivity::activateOverlayAction(const EpubReaderMenuActivity::MenuAction action) {
  using MA = EpubReaderMenuActivity::MenuAction;
  {
    RenderLock lock;  // several actions launch screens that paint the framebuffer
    settleOverlayRefresh();
  }
  // In-place toggles keep the panel open and re-render the page beneath it.
  switch (action) {
    case MA::ROTATE_SCREEN: {
      static constexpr StrId kOrientIds[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                             StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
      static_assert(std::size(kOrientIds) == CrossPointSettings::ORIENTATION_COUNT, "orientation options");
      overlayPopup.show(StrId::STR_ORIENTATION, kOrientIds, static_cast<int>(std::size(kOrientIds)),
                        SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT, [this](int idx) {
                          if (idx == SETTINGS.orientation) return;
                          applyOrientation(static_cast<uint8_t>(idx));
                          // The stored page is laid out for the old orientation.
                          discardOverlayPage();
                          requestUpdate();
                        });
      paintOverlayPopup();
      return;
    }
    case MA::AUTO_PAGE_TURN: {
      std::vector<std::string> labels;
      labels.reserve(std::size(PAGE_TURN_RATES));
      labels.emplace_back(tr(STR_STATE_OFF));
      for (size_t i = 1; i < std::size(PAGE_TURN_RATES); ++i) labels.push_back(std::to_string(PAGE_TURN_RATES[i]));
      overlayPopup.show(StrId::STR_AUTO_TURN_PAGES_PER_MIN, labels, autoTurnOption, [this](int idx) {
        autoTurnOption = idx;
        toggleAutoPageTurn(static_cast<uint8_t>(idx));
      });
      paintOverlayPopup();
      return;
    }
    case MA::NIGHT_MODE:
      SETTINGS.screenInverted = SETTINGS.screenInverted == 0 ? 1 : 0;
      SETTINGS.saveToFile();
      discardOverlayPage();
      requestUpdate();
      return;
    case MA::FRONTLIGHT: {
      const bool lightOn = !Frontlight.isOn();
      Frontlight.setOn(lightOn);
      SETTINGS.frontlightOn = lightOn ? 1 : 0;
      SETTINGS.saveToFile();
      {
        RenderLock lock;  // the render task shares the framebuffer
        renderOverlay();
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      return;
    }
    default:
      break;
  }
  // Leaf actions open their own screen / perform the action; close the overlay first.
  overlay = Overlay::None;
  if (action == MA::GO_TO_PERCENT && overlayPageStored) {
    // The percent dialog is a popup over the current frame: wipe the toolbar
    // chrome back to the clean page first so the dialog draws over the page,
    // not the sheet. No refresh push — the dialog's first frame carries it.
    RenderLock lock;
    settleOverlayRefresh();
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
  } else {
    discardOverlayPage();
  }
  if (action == MA::TOGGLE_BOOKMARK) {
    // No child activity here to trigger the re-render the list menu relies on:
    // show the same confirmation popup the long-press path does.
    addBookmark();
    showBookmarkMessage = true;
    bookmarkMessageTime = millis();
    requestUpdate();
    return;
  }
  onReaderMenuConfirm(action);
  // Actions that neither open a screen nor leave the reader (a sync with no
  // credentials, say) would otherwise leave the closed panel on screen.
  if (action != MA::GO_HOME && action != MA::GO_LIBRARY && action != MA::DELETE_CACHE) requestUpdate();
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const LinkSource source) {
  if (!epub) return;

  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';
  int targetSpineIndex = sameFile ? currentSpineIndex : epub->resolveHrefToSpineIndex(hrefStr);

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    return;
  }

  // A link from an inline contents page to a chapter starts a new reading
  // position. Only temporary detours should restore their origin on exit.
  bool chapterJump = false;
  if (source == LinkSource::PageTap && currentPageLinks.size() > 1 && targetSpineIndex != currentSpineIndex &&
      hashPos == std::string::npos) {
    const int tocIndex = epub->getTocIndexForSpineIndex(targetSpineIndex);
    if (tocIndex >= 0) {
      const auto item = epub->getTocItem(tocIndex);
      chapterJump = item.spineIndex == targetSpineIndex && item.anchor.empty();
    }
  }
  if (!chapterJump && section && footnoteDepth < MAX_FOOTNOTE_DEPTH) {
    savedPositions[footnoteDepth] = {currentSpineIndex, section->currentPage};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, section->currentPage);
  }

  {
    RenderLock lock;
    clearDeferredReposition();
    pendingAnchor = std::move(anchor);
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    section.reset();
  }
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefStr.c_str());
}

void EpubReaderActivity::restoreSavedPosition() {
  if (footnoteDepth <= 0) return;
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];
  LOG_DBG("ERS", "Restoring position [%d]: spine %d, page %d", footnoteDepth, pos.spineIndex, pos.pageNumber);

  {
    RenderLock lock;
    clearDeferredReposition();
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    section.reset();
  }
  requestUpdate();
}

void EpubReaderActivity::loadCachedBookmarks() {
  cachedBookmarks.clear();
  if (cachedBookmarks.capacity() < initialBookmarkCacheCapacity) {
    cachedBookmarks.reserve(initialBookmarkCacheCapacity);
  }
  if (!epub) {
    currentPageBookmarked = false;
    return;
  }

  BookmarkFile::load(epub->getPath(), cachedBookmarks);
  updateBookmarkFlag();
}

void EpubReaderActivity::addBookmark() {
  if (!section || !epub) return;
  LOG_DBG("ERS", "Toggle bookmark at spine %d, page %d", currentSpineIndex, section ? section->currentPage : -1);
  int currentPage;
  int pageCount;
  {
    RenderLock lock;
    pageCount = section->estimatedTotalPages();
    currentPage = section->currentPage;
  }

  SavedProgressPosition progress = ProgressMapper::toSavedProgress(epub, getCurrentPosition());
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, currentPage, pageCount);

  const size_t bookmarkCountBeforeToggle = cachedBookmarks.size();
  cachedBookmarks.erase(std::remove_if(cachedBookmarks.begin(), cachedBookmarks.end(),
                                       [&](const BookmarkEntry& b) {
                                         return bookmarkMatchesProgress(b, currentSpineIndex, currentPage, pageCount,
                                                                        pageRange);
                                       }),
                        cachedBookmarks.end());
  if (cachedBookmarks.size() != bookmarkCountBeforeToggle) {
    bookmarkRemoved = true;
    currentPageBookmarked = false;
  } else {
    std::string pageText;
    if (currentPage >= 0 && currentPage < pageCount) {
      pageText = section->getTextFromSectionFile();
    }
    BookmarkEntry entry;
    entry.percentage = progress.percentage;
    entry.xpath = progress.xpath;
    entry.summary = BookmarkUtil::sanitizeBookmarkSummary(pageText);
    entry.computedSpineIndex = currentSpineIndex;
    entry.computedChapterPageCount = pageCount;
    entry.computedChapterProgress = currentPage;
    const std::optional<uint32_t> offset =
        currentPageVisibleOffset.has_value() ? currentPageVisibleOffset
        : (currentPage >= 0 && currentPage < section->pageCount)
            ? section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))
            : std::nullopt;
    if (offset.has_value()) {
      entry.visibleTextOffset = *offset;
      entry.hasVisibleTextOffset = true;
    }
    cachedBookmarks.insert(cachedBookmarks.begin(), entry);
    bookmarkRemoved = false;
    currentPageBookmarked = true;
  }

  if (!BookmarkFile::save(epub->getPath(), cachedBookmarks)) {
    LOG_ERR("ERS", "Failed to save bookmarks");
  }
  requestUpdate();
}

void EpubReaderActivity::updateBookmarkFlag() {
  if (!section || !epub || cachedBookmarks.empty()) {
    currentPageBookmarked = false;
    return;
  }
  const int pageCount = section->estimatedTotalPages();
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, section->currentPage, pageCount);
  currentPageBookmarked = std::any_of(cachedBookmarks.begin(), cachedBookmarks.end(), [&](const BookmarkEntry& b) {
    return bookmarkMatchesProgress(b, currentSpineIndex, section->currentPage, pageCount, pageRange);
  });
}

int EpubReaderActivity::getProgressBasisPoints() const {
  if (isAtEndOfBook()) return 10000;
  if (!epub || !section || epub->getBookSize() == 0) return getScreenshotInfo().progressPercent * 100;
  const int totalPages = section->estimatedTotalPages();
  if (totalPages <= 0) return getScreenshotInfo().progressPercent * 100;
  const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
  const int basisPoints =
      static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 10000.0f + 0.5f);
  return std::clamp(basisPoints, 0, 10000);
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  info.pageRendered = pageRendered.load(std::memory_order_acquire);
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
  }
  if (section) {
    info.currentPage = section->currentPage + 1;
    info.totalPages = section->estimatedTotalPages();
    if (epub && epub->getBookSize() > 0 && info.totalPages > 0) {
      const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(info.totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
      const float bottom = static_cast<float>(info.currentPage) / info.totalPages;
      info.endProgressPercent =
          std::clamp(static_cast<int>(epub->calculateProgress(currentSpineIndex, bottom) * 100.0f + 0.5f), pct, 100);
    }
  }
  return info;
}

CrossPointPosition EpubReaderActivity::getCurrentPosition() const {
  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
  localPos.hasResolvedSpineIndex = true;
  localPos.hasMappedPage = true;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    if (const auto offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) {
      localPos.visibleTextOffset = *offset;
      localPos.hasVisibleTextOffset = true;
    }
  }
  if (paragraphIndex.has_value()) {
    localPos.paragraphIndex = *paragraphIndex;
    localPos.hasParagraphIndex = true;
  }
  return localPos;
}

void EpubReaderActivity::clearDeferredReposition() {
  cachedChapterTotalPageCount = 0;
  cachedVisibleTextOffset.reset();
}

void EpubReaderActivity::rememberCurrentContentOffset() {
  cachedVisibleTextOffset.reset();
  if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
    cachedVisibleTextOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(section->currentPage));
  }
}

void EpubReaderActivity::queuePerfTurn(const uint8_t flags, const uint32_t inputMs) {
  perfTurnPending = true;
  perfTurnFlags = flags;
  perfInputMs = inputMs;
}
