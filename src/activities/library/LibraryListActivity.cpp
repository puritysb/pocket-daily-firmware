#include "LibraryListActivity.h"

#include <BoardConfig.h>
#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryText.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/icons/headerIcons.h"
#include "components/icons/listIcons.h"
#include "components/icons/search32.h"
#include "fontIds.h"
#include "pocket_daily/home/HomeCover.h"
#include "pocket_daily/home/ShelfCover.h"
#include "util/BookCacheIdentity.h"
#include "util/BookCacheUtils.h"
#include "util/BookProgress.h"
#ifdef ENABLE_DEV_REMOTE_FLASH
#include "pocket_daily/dev/ScreenCapture.h"
#endif

namespace fui = freeink::ui;

namespace {
constexpr int SIDE_PADDING = 12;

// Side clearance for the footer text in the panel's bottom corners.
int bottomCornerClearance() {
  const auto& board = BoardConfig::ACTIVE;
  return board.bottomCornerRadius != 0 ? board.bottomCornerRadius : board.cornerRadius;
}

constexpr unsigned long LONG_PRESS_MS = 1000;

constexpr int RECENT_TAB = 0;
constexpr int TITLE_TAB = 1;
constexpr int AUTHOR_TAB = 2;
constexpr int TAB_SLOTS = AUTHOR_TAB + 1;

constexpr bool isDescending(const library::SortOrder order) {
  return order == library::SortOrder::RecentDesc || order == library::SortOrder::TitleDesc ||
         order == library::SortOrder::AuthorDesc;
}

constexpr bool isRecentSort(const library::SortOrder order) {
  return order == library::SortOrder::RecentAsc || order == library::SortOrder::RecentDesc;
}

constexpr bool isAuthorSort(const library::SortOrder order) {
  return order == library::SortOrder::AuthorAsc || order == library::SortOrder::AuthorDesc;
}

constexpr library::SortOrder orderForTab(const int tab, const uint8_t descendingTabs) {
  const bool descending = (descendingTabs & (1u << tab)) != 0;
  if (tab == TITLE_TAB) return descending ? library::SortOrder::TitleDesc : library::SortOrder::TitleAsc;
  if (tab == AUTHOR_TAB) return descending ? library::SortOrder::AuthorDesc : library::SortOrder::AuthorAsc;
  return descending ? library::SortOrder::RecentDesc : library::SortOrder::RecentAsc;
}

const char* tabLabelFor(const int tab) {
  if (tab == TITLE_TAB) return tr(STR_LIBRARY_TAB_TITLE);
  if (tab == AUTHOR_TAB) return tr(STR_LIBRARY_TAB_AUTHOR);
  return tr(STR_LIBRARY_TAB_RECENT);
}

}  // namespace

LibraryListActivity::LibraryListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiTabListActivity("Library", renderer, mappedInput, true) {
  // Three short tab labels: a full-slot pill would stretch across a third of
  // the screen, so cap it at the label plus padding (slots stay put).
  tabPillMaxPad = 16;
}

void LibraryListActivity::onEnter() {
  // One lock across the base lifecycle AND the data phase: the base onEnter
  // schedules a paint, and the render task must not read the index or the
  // filter before they are in place. The rebuild also needs the lock: the
  // render task's SD-loaded fonts read glyph data at draw time, and the walk
  // needs the card to itself.
  RenderLock lock(*this);
  UiTabListActivity::onEnter();
  app.on(ACTION_SEARCH, &LibraryListActivity::searchActionTrampoline, this);
  app.on(ACTION_BACK, &LibraryListActivity::backActionTrampoline, this);
  app.on(ACTION_OPTIONS, &LibraryListActivity::optionsActionTrampoline, this);
  layout = SETTINGS.libraryView == 1 ? Layout::List : Layout::Covers;
#ifdef ENABLE_DEV_REMOTE_FLASH
  // This existing diagnostic measures the text viewport and its drawn rows.
  if (PocketDaily::DevCapture::libraryTrialActive()) layout = Layout::List;
#endif
  if (layout == Layout::Covers) {
    // Visible slots and reusable widget props outlive the render stack.
    coverShelf = makeUniqueNoThrow<CoverShelf>();
    if (!coverShelf) LOG_ERR("LIB", "OOM: cover shelf (%u bytes)", unsigned(sizeof(CoverShelf)));
  }

  // Recent is backed by the resident store. Prune before opening the index so
  // its persistence write never overlaps the long-lived index reader.
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (!PocketDaily::DevCapture::libraryTrialActive())
#endif
    if (RECENT_BOOKS.pruneMissing()) RECENT_BOOKS.saveToFile();

  const bool readMetadata = SETTINGS.libraryUseMetadata != 0;
  bool rebuildNeeded = library::isLibraryIndexDirty() || !index.open(library::libraryIndexPath()) ||
                       index.header().metadataEnabled != readMetadata;
  if (!rebuildNeeded) {
    resolvePinned();
    rebuildNeeded = hasStalePinnedRecord();
  }
  if (rebuildNeeded) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    rebuildIndex();
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
    resolvePinned();
  }
  degraded = index.isOpen() && index.ranksDegraded();
  if (index.isOpen() && index.dedupDegraded()) {
    LOG_ERR("LIB", "index was built without duplicate detection");
  }
  if (showingCovers() && listCount() > 0) activeNav().selected = 1;
  // Metadata can contain scripts absent from the built-in UI faces. The
  // Library owns a single bounded glyph provider until exit; no reader font
  // selection or saved settings change, and no full-family prewarm is needed.
  sdFontSystem.ensureLibraryUiFont(renderer);
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::libraryTrialActive())
    PocketDaily::DevCapture::libraryEntered(index.isOpen() && !degraded && !index.dedupDegraded());
#endif

  // Entered while Confirm was still held (typical when launched from the home
  // menu): ignore its release, or we would open whatever sits at row 0.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  requestUpdate(true);
}

void LibraryListActivity::onExit() {
  coverShelf.reset();
  sdFontSystem.releaseLoaded(renderer);
  index.close();
  Activity::onExit();
}

bool LibraryListActivity::rebuildIndex() {
  library::BuildStats stats;
#ifdef ENABLE_DEV_REMOTE_FLASH
  const bool trial = PocketDaily::DevCapture::libraryTrialActive();
  if (trial && !library::beginDevBuildBudget(4096, 131072, 45000)) return false;
#endif
  const bool ok = library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0);
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (trial && library::endDevBuildBudget().exhausted) {
    PocketDaily::DevCapture::libraryFailed(PocketDaily::DevCapture::LibraryError::Budget);
    return false;
  }
#endif
  if (!ok) {
    LOG_ERR("LIB", "index build failed");
    return false;
  }
  LOG_INF("LIB", "reconciled: %u unchanged, %u added, %u renamed, %u removed, %u enriched (%u dup, %u unreadable)",
          static_cast<unsigned>(stats.unchanged), static_cast<unsigned>(stats.added),
          static_cast<unsigned>(stats.renamed), static_cast<unsigned>(stats.removed),
          static_cast<unsigned>(stats.enriched), static_cast<unsigned>(stats.duplicatesDropped),
          static_cast<unsigned>(stats.unreadableSkipped));
  if (stats.dedupDegraded) LOG_ERR("LIB", "rebuild completed without duplicate detection");
  return true;
}

void LibraryListActivity::swallowHeldReleases() {
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  lockNextBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);
}

int LibraryListActivity::selectedEntry() const {
  const int entry = ringPos() - 1;
  return entry < 0 ? 0 : entry;
}

// The pinned overlay applies only to the shelf that reads as "what am I up
// to": the unfiltered Recent sort, newest first. A search result is a flat
// list the reader narrowed down on purpose, and the ascending toggle asks for
// oldest-first, which pinned fresh reads would contradict.
int LibraryListActivity::pinnedCount() const {
  if (openedOnly()) return pinnedTotal;
  if (activeTabIndex != RECENT_TAB || !query.empty() || !isDescending(sortOrder)) return 0;
  return pinnedTotal;
}

// With the setting on, the unfiltered Recent tab is the store alone, in either
// direction. Search still covers the whole index.
bool LibraryListActivity::openedOnly() const {
  return SETTINGS.libraryRecentOpenedOnly != 0 && activeTabIndex == RECENT_TAB && query.empty();
}

// Store book behind a pinned entry; the ascending toggle reads the store backwards.
const RecentBook* LibraryListActivity::storeBook(const int entry, std::string* title, std::string* author) const {
  const auto& books = RECENT_BOOKS.getBooks();
  const int count = std::min(static_cast<int>(books.size()), static_cast<int>(pinnedTotal));
  if (entry < 0 || entry >= count) return nullptr;
  const auto slot = static_cast<size_t>(isDescending(sortOrder) ? entry : count - 1 - entry);
  const auto& book = books[slot];
  // Keep the order and path. The old book's label must not reach a delete prompt either.
  if (title) {
    if (replacedPins[slot])
      title->assign(book.path, book.path.find_last_of('/') + 1);
    else
      *title = book.title;
  }
  if (author) {
    if (replacedPins[slot])
      author->clear();
    else
      *author = book.author;
  }
  return &book;
}

void LibraryListActivity::resolvePinned() {
  const auto& books = RECENT_BOOKS.getBooks();
  pinnedTotal = static_cast<uint8_t>(std::min<size_t>(books.size(), RecentBooksStore::MAX_RECENT_BOOKS));
  for (int i = 0; i < pinnedTotal; i++) {
    pinnedAscRows[i] = 0xFFFF;
    replacedPins[i] = BookCacheIdentity::isEpubReplaced(books[static_cast<size_t>(i)].path);
  }
  if (pinnedTotal > 0 && index.isOpen()) {
    library::BookIdentity identities[RecentBooksStore::MAX_RECENT_BOOKS];
    for (int i = 0; i < pinnedTotal; i++) {
      const std::string& path = books[static_cast<size_t>(i)].path;
      identities[i].pathHash = library::clixPathHash(path.data(), path.size());
      // Size is only a lookup prefilter; 0 (stat failed, e.g. the index handle
      // is the card's one open reader) falls back to hash-only matching.
      identities[i].fileSize = 0;
      // A replaced book can have a different size under exactly the same path.
      if (replacedPins[i]) continue;
      HalFile file;
      if (Storage.openFileForRead("LIB", path.c_str(), file)) {
        identities[i].fileSize = static_cast<uint32_t>(file.fileSize());
      }
    }
    if (!index.recentRowsFor(identities, pinnedTotal, pinnedAscRows)) {
      // Without the match the overlay would duplicate every pinned book that is
      // also in the index; better to drop the pins than to show doubles.
      LOG_ERR("LIB", "recent-book lookup failed; overlay disabled");
      pinnedTotal = 0;
    }
  }
  refreshOverlap();
}

// Copying a replacement directly to the card bypasses the normal dirty flag.
// Once the index reflects this copy, leave it alone even if the EPUB hasn't opened yet.
bool LibraryListActivity::hasStalePinnedRecord() {
  const auto& books = RECENT_BOOKS.getBooks();
  for (int i = 0; i < pinnedTotal; ++i) {
    if (!replacedPins[i] || pinnedAscRows[i] == UINT16_MAX) continue;
    const uint16_t ordinal = index.ordinalForRow(library::SortOrder::RecentAsc, pinnedAscRows[i]);
    library::ClixRecord row{};
    if (ordinal == UINT16_MAX || !index.readRecord(ordinal, row)) continue;
    const auto& path = books[static_cast<size_t>(i)].path;
    HalFile file;
    if (!Storage.openFileForRead("LIB", path.c_str(), file)) continue;
    if (file.size() != row.fileSize || file.modificationTime() != row.modificationTime) return true;
  }
  return false;
}

void LibraryListActivity::refreshOverlap() {
  overlapCount = 0;
  const int total = static_cast<int>(index.bookCount());
  for (int i = 0; i < pinnedTotal; i++) {
    if (pinnedAscRows[i] == 0xFFFF || pinnedAscRows[i] >= total) continue;
    const uint16_t row =
        isDescending(sortOrder) ? static_cast<uint16_t>(total - 1 - pinnedAscRows[i]) : pinnedAscRows[i];
    overlapRows[overlapCount++] = row;
  }
  std::sort(overlapRows, overlapRows + overlapCount);
}

void LibraryListActivity::openSelectedBook() {
  std::string path;
  if (readBookPath(selectedEntry(), path)) openBookByPath(path);
}

bool LibraryListActivity::readBookPath(const int entry, std::string& path) {
  if (entry < 0 || entry >= bookRowCount()) return false;
  if (entry < pinnedCount()) {
    const RecentBook* book = storeBook(entry);
    if (!book) return false;
    path = book->path;
    return true;
  }
  if (!index.isOpen()) return false;
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  if (ordinal == UINT16_MAX) return false;
  library::ClixRecord record{};
  if (index.readRecord(ordinal, record) && index.readPath(record, path)) return true;
  LOG_ERR("LIB", "cannot resolve path for row %d", entry);
  return false;
}

// Shared by row activation and the options menu: the reader screen this opens
// has its own surfaces; a lingering tap flash would gray an unrelated element
// there. The index handle is released first — on hardware only one reader can
// hold a file open at a time, and the reader is about to open files of its own.
void LibraryListActivity::openBookByPath(const std::string& path) {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::libraryTrialActive() && !PocketDaily::DevCapture::libraryOpenOwned(path)) {
    PocketDaily::DevCapture::libraryFailed(PocketDaily::DevCapture::LibraryError::Open);
    return;
  }
#endif
  app.clearTapFlash();
  index.close();
  onSelectBook(path);
}

void LibraryListActivity::activateIndex(const int index) {
  if (groupsCollapsed) {
    expandGroup(index);
  } else {
    openSelectedBook();
  }
}

// Row long-press prompts delete wherever grouping does not own the gesture:
// an active search is already a flat list the reader narrowed down on purpose
// ("find it, hold it, delete it"). Unfiltered Title/Author lists keep
// collapse-to-groups. The Recent shelf always opens the row options menu.
bool LibraryListActivity::deleteEligible() const { return !groupsCollapsed && (!query.empty() || !groupable()); }

void LibraryListActivity::onRowLongPress(const int index) {
  if (showingCovers() || isRecentSort(sortOrder)) {
    showRecentBookOptions(index);
  } else if (deleteEligible()) {
    promptDeleteBook(index);
  } else if (!groupsCollapsed && groupable()) {
    collapseGroups(index);
  } else {
    activateIndex(index);
  }
}

// Recent-shelf long-press menu (button hold and touch long-press). The first
// rows may come from RecentBooksStore; the rest are index rows sorted by
// modification time. Only store rows can be removed from recents.
void LibraryListActivity::showRecentBookOptions(const int entry) {
  if (entry < 0 || entry >= listCount()) return;

  std::string path;
  std::string title;
  const bool isStoreRow = entry < pinnedCount();
  if (isStoreRow) {
    const RecentBook* book = storeBook(entry, &title);
    if (!book) return;
    path = book->path;
  } else {
    if (!index.isOpen()) return;
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
    library::ClixRecord record{};
    std::string author;
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record) || !index.readPath(record, path) ||
        !rowTextFor(entry, title, author)) {
      LOG_ERR("LIB", "cannot resolve Recent row %d", entry);
      return;
    }
  }

  const char* STORE_OPTIONS[] = {tr(STR_OPEN), tr(STR_REMOVE_FROM_RECENTS), tr(STR_DELETE), tr(STR_LIBRARY_REBUILD)};
  const char* INDEX_OPTIONS[] = {tr(STR_OPEN), tr(STR_DELETE), tr(STR_LIBRARY_REBUILD)};
  app.clearTapFlash();
  optionPopup.show(tr(STR_LIBRARY), title.c_str(), isStoreRow ? STORE_OPTIONS : INDEX_OPTIONS, isStoreRow ? 4 : 3, 0,
                   [this, path, title, isStoreRow](const int choice) {
                     swallowHeldReleases();
                     switch (choice) {
                       case 0:
                         openBookByPath(path);
                         break;
                       case 1:
                         if (isStoreRow) {
                           promptRemoveRecentBook(path, title);
                         } else {
                           promptDeleteBookByPath(path, title);
                         }
                         break;
                       case 2:
                         if (isStoreRow)
                           promptDeleteBookByPath(path, title);
                         else
                           promptRebuildIndex();
                         break;
                       case 3:
                         if (isStoreRow) promptRebuildIndex();
                         break;
                       default:
                         break;
                     }
                   });
  requestUpdate();
}

#if FREEINK_CAP_TOUCH
void LibraryListActivity::swipeDelete(const int entry) {
  activeNav().selected = entry + 1;
  if (isRecentSort(sortOrder) && entry < pinnedCount()) {
    std::string title;
    const RecentBook* book = storeBook(entry, &title);
    if (book) promptDeleteBookByPath(book->path, title);
  } else {
    promptDeleteBook(entry);
  }
}
#endif

// Manual index refresh, same card discipline as the onEnter rebuild: the walk
// wants the card to itself, and the render task must not read the index (or
// the filter) around it.
void LibraryListActivity::promptRebuildIndex() {
  RenderLock lock(*this);
  GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
  index.close();
  rebuildIndex();
  if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
  resetAfterRebuild();
  requestUpdate(true);
}

void LibraryListActivity::resetAfterRebuild() {
  invalidateCovers();
  // Sort positions, group starts, and pinned rows all point into the old order.
  applyFilter();
  resolvePinned();
  auto& nav = activeNav();
  const int count = listCount();
  if (count == 0) {
    nav.selected = 0;
  } else if (nav.selected > count) {
    nav.selected = count;
  }
  nav.followOnBuild = true;
}

void LibraryListActivity::promptRemoveRecentBook(const std::string& path, const std::string& title) {
  const bool reopenIndex = index.isOpen();
  index.close();
  auto confirmation =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_REMOVE_FROM_RECENTS), title);
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: recent removal confirmation");
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path, reopenIndex](const ActivityResult& result) {
    swallowHeldReleases();
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    if (!result.isCancelled && RECENT_BOOKS.removeByPath(path)) {
      invalidateCovers();
      resolvePinned();
      closeRouting();
      auto& nav = activeNav();
      const int count = listCount();
      if (count == 0) {
        nav.selected = 0;
      } else if (nav.selected > count) {
        nav.selected = count;
      }
      nav.followOnBuild = true;
    }
  });
}

void LibraryListActivity::promptDeleteBook(const int entry) {
  if (!index.isOpen() || entry < 0 || entry >= bookRowCount()) return;
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  if (ordinal == 0xFFFF) return;

  std::string path;
  library::ClixRecord record{};
  if (!index.readRecord(ordinal, record) || !index.readPath(record, path)) {
    LOG_ERR("LIB", "cannot resolve path for row %d", entry);
    return;
  }
  std::string title;
  std::string author;
  rowTextFor(entry, title, author);
  promptDeleteBookByPath(path, title);
}

void LibraryListActivity::promptDeleteBookByPath(const std::string& path, const std::string& title) {
  // The dialog and the delete both want the card; reopen when we resume.
  index.close();
  auto confirmation =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DELETE_ITEM_CONFIRM), title);
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: delete confirmation");
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path](const ActivityResult& result) {
    swallowHeldReleases();
    {
      // Same lock rationale as onEnter: the walk wants the card to itself, and
      // the render task must not read the index (or the filter) around the
      // rebuild.
      RenderLock lock(*this);
      if (!result.isCancelled) {
        LOG_DBG("LIB", "deleting %s", path.c_str());
        if (!removeBookFile(path)) LOG_ERR("LIB", "cannot delete %s", path.c_str());
        RECENT_BOOKS.removeByPath(path);  // saves on removal
        GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
        rebuildIndex();
      }
      if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
      if (!result.isCancelled) {
        resetAfterRebuild();
      }
    }
    if (!result.isCancelled) {
      closeRouting();
      requestUpdate(true);
    }
  });
}

void LibraryListActivity::openSearch() {
  app.clearTapFlash();
  // No key filtering here on purpose. Greying out the letters that lead nowhere
  // was built, tested on device and removed: a letter you can see but cannot
  // reach reads as a broken keyboard, and the eye keeps returning to it.
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_LIBRARY_SEARCH), query, 48,
                                                           InputType::Text);
  if (!keyboard) {
    LOG_ERR("LIB", "OOM: search keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    swallowHeldReleases();
    if (result.isCancelled) return;
    query = std::get<KeyboardResult>(result.data).text;
    applyFilter();
    auto& nav = activeNav();
    if (!query.empty() && filteredCount == 0 && !degraded) {
      // Up from the tab bar reopens Search even with no results.
      nav.selected = 0;
    } else {
      // A non-empty result belongs to the list: land on
      // its first surviving row, not on the strip.
      nav.selected = 1;
    }
    nav.top = 0;
    requestUpdate();
  });
}

void LibraryListActivity::showLibraryOptions() {
  const char* options[] = {
      layout == Layout::Covers && coverShelf ? tr(STR_LIBRARY_SHOW_LIST) : tr(STR_LIBRARY_SHOW_COVERS),
      tr(STR_LIBRARY_REBUILD), tr(STR_LIBRARY_REVERSE_SORT)};
  app.clearTapFlash();
  optionPopup.show(tr(STR_LIBRARY_OPTIONS), options, degraded ? 2 : 3, 0, [this](const int choice) {
    switch (choice) {
      case 0:
        toggleLayout();
        break;
      case 1:
        promptRebuildIndex();
        break;
      case 2:
        toggleSortDirection();
        break;
    }
  });
  requestUpdate();
}

void LibraryListActivity::toggleLayout() {
  RenderLock lock(*this);
  if (layout == Layout::Covers && coverShelf) {
    layout = Layout::List;
    coverShelf.reset();
  } else {
    coverShelf = makeUniqueNoThrow<CoverShelf>();
    if (!coverShelf) {
      LOG_ERR("LIB", "OOM: cover shelf (%u bytes)", unsigned(sizeof(CoverShelf)));
      return;
    }
    layout = Layout::Covers;
    restoreExpandedList();
  }
  const auto previous = SETTINGS.libraryView;
  SETTINGS.libraryView = layout == Layout::List ? 1 : 0;
  if (!SETTINGS.saveToFile()) {
    SETTINGS.libraryView = previous;
    LOG_ERR("LIB", "Cannot persist library view");
  }
  activeNav().requestSelection(ringPos());
  closeRouting();
  requestUpdate();
}

void LibraryListActivity::stepTab(const int direction) {
  const int next = (activeTab() + (direction > 0 ? 1 : TAB_SLOTS - 1)) % TAB_SLOTS;
  selectTab(next, false);
}

void LibraryListActivity::onTabAction(const int index) {
  app.clearTapFlash();
  selectTab(index, true);
}

void LibraryListActivity::selectTab(const int index, const bool toggleIfActive) {
#if FREEINK_CAP_TOUCH
  closeSwipeDelete();
#endif
  if (index < 0 || index >= TAB_SLOTS) return;
  if (toggleIfActive && index == activeTab()) descendingTabs ^= static_cast<uint8_t>(1u << index);
  sortOrder = orderForTab(index, descendingTabs);
  // The filter and the overlap rows hold positions in the old order, so they
  // must be rebuilt.
  applyFilter();
  activeTabIndex = index;
  refreshOverlap();
  // Tab changes happen only while the bar owns focus. A tab's remembered row
  // must not pull focus back into the list after the switch.
  auto& nav = activeNav();
  nav.selected = 0;
  nav.top = 0;
  requestUpdate();
}

void LibraryListActivity::toggleSortDirection() { selectTab(activeTab(), true); }

int LibraryListActivity::tabCount() const { return TAB_SLOTS; }

int LibraryListActivity::activeTab() const { return activeTabIndex; }

const char* LibraryListActivity::tabLabel(const int index) const { return tabLabelFor(index); }

fui::TabIndicator LibraryListActivity::tabIndicator(const int index) const {
  if (index != activeTab()) return fui::TabIndicator::None;
  return isDescending(sortOrder) ? fui::TabIndicator::Down : fui::TabIndicator::Up;
}

int LibraryListActivity::bookRowCount() const {
  if (!query.empty()) return static_cast<int>(filteredCount);
  if (openedOnly()) return pinnedTotal;
  // Pinned books already in the index are skipped below the pins, not doubled;
  // pinned books the index missed still show, so the difference stays split.
  const int pinned = pinnedCount();
  return static_cast<int>(index.bookCount()) + (pinned > 0 ? pinned - overlapCount : 0);
}

int LibraryListActivity::listCount() const { return groupsCollapsed ? static_cast<int>(groupCount) : bookRowCount(); }

// Entry position on screen to row position in the sort order. Identity while
// unfiltered and unpinned, so the shelf costs nothing when nothing is typed.
// With pins active, entries below pinnedCount() belong to the store and must
// not reach this; the rest walk past the pinned books' own sort rows.
int LibraryListActivity::rowFor(const int entry) const {
  if (!query.empty()) {
    if (entry < 0 || entry >= static_cast<int>(filteredCount) || !filtered) return 0;
    return filtered[entry];
  }
  const int pinned = pinnedCount();
  if (pinned == 0) return entry;
  int row = entry - pinned;
  for (int i = 0; i < overlapCount; i++) {
    if (overlapRows[i] <= row) row++;
  }
  return row;
}

bool LibraryListActivity::groupable() const { return !degraded && !isRecentSort(sortOrder) && bookRowCount() > 0; }

uint32_t LibraryListActivity::titleInitialFor(const int entry) {
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) return 0;
  return library::foldedGroupInitial(std::string_view(record.fold, record.foldLen));
}

bool LibraryListActivity::buildGroupStarts() {
  const int count = bookRowCount();
  if (count <= 0) return false;
  if (groupCapacity < count) {
    auto starts = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(count));
    if (!starts) {
      LOG_ERR("LIB", "cannot allocate %u-byte group map", static_cast<unsigned>(count * sizeof(uint16_t)));
      return false;
    }
    groupStarts = std::move(starts);
    groupCapacity = static_cast<uint16_t>(count);
  }

  groupCount = 0;
  uint32_t previousInitial = 0;
  std::string previousAuthor;
  std::string title;
  std::string author;
  previousAuthor.reserve(128);
  title.reserve(128);
  author.reserve(128);
  for (int entry = 0; entry < count; entry++) {
    bool startsGroup = entry == 0;
    if (isAuthorSort(sortOrder)) {
      rowTextFor(entry, title, author);
      startsGroup = startsGroup || author != previousAuthor;
      previousAuthor = author;
    } else {
      const uint32_t initial = titleInitialFor(entry);
      startsGroup = startsGroup || initial != previousInitial;
      previousInitial = initial;
    }
    if (startsGroup) groupStarts[groupCount++] = static_cast<uint16_t>(entry);
  }
  LOG_DBG("LIB", "group map: %u groups, %u bytes", static_cast<unsigned>(groupCount),
          static_cast<unsigned>(groupCapacity * sizeof(uint16_t)));
  return groupCount > 0;
}

int LibraryListActivity::groupForBook(const int bookEntry) const {
  int group = 0;
  while (group + 1 < groupCount && groupStarts[group + 1] <= bookEntry) group++;
  return group;
}

bool LibraryListActivity::collapseGroups(const int bookEntry) {
  if (!groupable() || !buildGroupStarts()) return false;
  expandedNav = activeNav();
  groupsCollapsed = true;
  auto& nav = activeNav();
  nav.reset(groupForBook(bookEntry) + 1);
  requestUpdate();
  return true;
}

void LibraryListActivity::expandGroup(const int groupEntry) {
  if (!groupsCollapsed || groupEntry < 0 || groupEntry >= groupCount) return;
  const int bookEntry = groupStarts[groupEntry];
  groupsCollapsed = false;
  activeNav() = expandedNav;
  auto& nav = activeNav();
  nav.selected = bookEntry + 1;
  nav.top = bookEntry;
  nav.followOnBuild = true;
  requestUpdate();
}

void LibraryListActivity::restoreExpandedList() {
  if (!groupsCollapsed) return;
  groupsCollapsed = false;
  activeNav() = expandedNav;
  requestUpdate();
}

// One pass over the sort order, keeping what matches. No index, no cache: at the
// 4096-book format cap this is 4096 comparisons of at most 96 bytes. The result
// array is allocated once with the exact upper bound and fails back to an
// explicit message rather than letting vector growth abort the firmware.
void LibraryListActivity::applyFilter() {
  groupsCollapsed = false;
  groupCount = 0;
  filtered.reset();
  filteredCount = 0;
  filterFailed = false;
  // The header shows the active query in place of the screen title, so the
  // reader can see what narrowed the list without reopening the keyboard.
  headerSearchTitle = query.empty() ? std::string() : "“" + query + "”";
  if (query.empty()) return;

  const std::string needle = library::fold(query);
  const int total = static_cast<int>(index.bookCount());
  if (total <= 0) return;

  auto matches = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(total));
  if (!matches) {
    LOG_ERR("LIB", "cannot allocate %u-byte search result buffer", static_cast<unsigned>(total * sizeof(uint16_t)));
    filterFailed = true;
    return;
  }

  uint16_t matchCount = 0;
  std::string author;
  for (int row = 0; row < total; row++) {
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(row));
    library::ClixRecord record{};
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) continue;
    if (library::matchesQuery(std::string_view(record.fold, record.foldLen), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
      continue;
    }
    // The stored fold covers the title only, so the author has to be read and
    // folded here. That is the search most worth having: the reader who knows
    // the author usually also knows where the book is, while "emily" finding
    // Alice Hunter is the case the shelf exists to answer.
    author.clear();
    if (index.readAuthor(record, author) && library::matchesQuery(library::fold(author), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
    }
  }
  filtered = std::move(matches);
  filteredCount = matchCount;
}

// Staged back-out, shared by the Back button and the header's back arrow:
// clear the search, expand collapsed groups, return focus to the tabs, then
// leave for home.
void LibraryListActivity::handleBackAction() {
  auto& nav = activeNav();
  if (!query.empty()) {
    query.clear();
    applyFilter();
    nav.selected = 0;
    nav.top = 0;
    requestUpdate();
  } else if (groupsCollapsed) {
    restoreExpandedList();
  } else if (!tabsFocused() && !degraded && !(showingCovers() && mappedInput.hasTouch())) {
    // Keep the current list and viewport while returning focus to the tabs.
    nav.selected = 0;
    requestUpdate();
  } else {
    activityManager.goToShell();
  }
}

void LibraryListActivity::searchActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->openSearch();
}

void LibraryListActivity::backActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->handleBackAction();
}

void LibraryListActivity::optionsActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->showLibraryOptions();
}

// Title and author for one entry, read straight from the index. Only ever
// called for rows about to be drawn, so at most a screenful of strings exists
// at once.
bool LibraryListActivity::rowTextFor(const int entry, std::string& title, std::string& author, std::string* fileName) {
  title.clear();
  author.clear();
  if (fileName) fileName->clear();
  if (entry < pinnedCount()) {
    const RecentBook* book = storeBook(entry, &title, &author);
    if (!book) return false;
    if (fileName) *fileName = book->path;
    return true;
  }
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal != 0xFFFF && index.readRecord(ordinal, record)) {
    // The build already decided both fields — from the book's own metadata when
    // it has any, and with one spelling chosen per author across the library.
    // Re-parsing the name here would throw that away, and only works while the
    // name still looks like "Title - Author".
    if (!index.readAuthor(record, author)) author.clear();
    // The stored title when the book gave one, the filename otherwise.
    if (!index.readTitle(record, title) || title.empty()) index.readName(record, title);
    if (fileName) index.readName(record, *fileName);
  }
  if (title.empty()) title = tr(STR_LIBRARY_UNKNOWN_TITLE);
  return true;
}

bool LibraryListActivity::handleCustomInput() {
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;

  if (lockNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lockNextConfirmRelease = false;
    return true;
  }
  if (lockNextBackRelease && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockNextBackRelease = false;
    return true;
  }

  if (showingCovers()) {
    const auto swipe = mappedInput.wasSwipe();
    const int count = listCount();
    if (count > 0 && (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Left)) {
      moveRingTo(ButtonNavigator::nextPageIndex(selectedEntry(), count, 1) + 1);
      return true;
    }
    if (count > 0 && (swipe == MappedInputManager::SwipeDir::Down || swipe == MappedInputManager::SwipeDir::Right)) {
      moveRingTo(ButtonNavigator::previousPageIndex(selectedEntry(), count, 1) + 1);
      return true;
    }
  }
  return false;
}

bool LibraryListActivity::handleButtons() {
  const int count = listCount();

  // Every hold action fires at the threshold, mid-hold, including the ones
  // that open a dialog (remove-recent, delete). The release that follows is
  // armed as suppressed by wasLongPressed() and consumed globally by
  // ActivityManager::loop() before any activity runs, so it cannot land in
  // the freshly opened confirmation and select its default.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, LONG_PRESS_MS)) {
    if (tabsFocused()) {
      showLibraryOptions();
    } else if (showingCovers() || isRecentSort(sortOrder)) {
      showRecentBookOptions(selectedEntry());
    } else if (deleteEligible()) {
      if (count > 0) promptDeleteBook(selectedEntry());
    } else if (!groupsCollapsed && groupable()) {
      collapseGroups(selectedEntry());
    } else {
      activateIndex(selectedEntry());
    }
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    handleBackAction();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (tabsFocused()) {
      stepTab(1);
      return true;
    }
    if (count > 0) activateIndex(selectedEntry());
    return true;
  }

  return false;
}

void LibraryListActivity::navigateButtons() {
  const int count = listCount();
  if (mappedInput.wasPressed(MappedInputManager::Button::NavNext) ||
      mappedInput.wasPressed(MappedInputManager::Button::NavPrevious)) {
    navigationStartedOnTabs = tabsFocused();
  }
  buttonNavigator.onNextPress([this, count] {
    if (count > 0) moveRingTo(ringPos() == count ? 1 : ringPos() + 1);
  });
  buttonNavigator.onPreviousPress([this, count] {
    if ((!navigationStartedOnTabs || degraded) && count > 0) {
      moveRingTo(ringPos() <= 1 && (degraded || showingCovers()) ? count : ringPos() - 1);
    }
  });
  // Search is an activation: defer it so holding Previous can still step tabs.
  buttonNavigator.onPreviousRelease([this] {
    if (navigationStartedOnTabs && tabsFocused() && !degraded) openSearch();
  });
  // A held button steps tabs while the strip has focus (the base behaviour
  // Settings keeps) and page-jumps once the selection is down in the rows,
  // where fast travel through a long shelf is what a hold means.
  buttonNavigator.onNextContinuous([this, count] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(1);
    } else if (count > 0) {
      moveRingTo(ButtonNavigator::nextPageIndex(selectedEntry(), count, showingCovers() ? 1 : activeNav().pageRows()) +
                 1);
    }
  });
  buttonNavigator.onPreviousContinuous([this, count] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(-1);
    } else if (count > 0) {
      moveRingTo(
          ButtonNavigator::previousPageIndex(selectedEntry(), count, showingCovers() ? 1 : activeNav().pageRows()) + 1);
    }
  });
}

void LibraryListActivity::buildRows(UiScreen& screen) {
  auto& nav = activeNav();
  const int count = listCount();
  const bool authorGrouped = isAuthorSort(sortOrder);
  const bool grouped = !isRecentSort(sortOrder);

  fui::ListProps props;
  props.count = static_cast<uint16_t>(count);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 2;
  // Breathing room between rows; the dense theme default packs the two-line
  // rows edge-to-edge.
  props.rowGap = std::max<int16_t>(screen.theme().listRowGap, 6);
  props.headerUnderline = false;
  syncTabListViewport(screen, props);

  // Keep one extra entry in the reusable window for a clipped trailing row.
  const size_t cap = static_cast<size_t>(nav.visibleRows > 0 ? nav.visibleRows : 1) + 1;
  if (winTitles.size() < cap) winTitles.resize(cap);
  if (winAuthors.size() < cap) winAuthors.resize(cap);
  if (!groupsCollapsed && winHeaders.size() < cap) winHeaders.resize(cap);
  winItems.clear();
  if (winItems.capacity() < cap) winItems.reserve(cap);

  int rows = 0;
  int headers = 0;
  uint32_t previousInitial = 0;
  std::string rowFile;
  rowFile.reserve(128);
  // Capture this after syncTabListViewport(), which may clamp nav.top.
  const int windowStart = static_cast<int>(props.topIndex);
  for (int entry = windowStart; entry < count && rows < static_cast<int>(cap); entry++) {
    std::string& title = winTitles[static_cast<size_t>(rows)];
    std::string& author = winAuthors[static_cast<size_t>(rows)];
    fui::ListItem item;
    if (groupsCollapsed) {
      const int bookEntry = groupStarts[entry];
      if (authorGrouped) {
        rowTextFor(bookEntry, title, author);
        formatAuthorHeading(author, title);
      } else {
        formatInitialHeading(titleInitialFor(bookEntry), title);
      }
    } else {
      if (!rowTextFor(entry, title, author, &rowFile)) continue;
      uint32_t initial = 0;
      bool startsGroup = false;
      if (authorGrouped) {
        startsGroup = rows == 0 || author != winAuthors[static_cast<size_t>(rows - 1)];
      } else if (grouped) {
        initial = titleInitialFor(entry);
        startsGroup = rows == 0 || initial != previousInitial;
        previousInitial = initial;
      }
      if (startsGroup) {
        std::string& heading = winHeaders[static_cast<size_t>(headers++)];
        if (authorGrouped)
          formatAuthorHeading(author, heading);
        else
          formatInitialHeading(initial, heading);
        item.sectionHeading = heading.c_str();
      }
      if (!authorGrouped && !author.empty()) item.subtitle = author.c_str();
    }

    item.label = title.c_str();
    // Group headings stay bare; every book row gets its file-type icon.
    if (!groupsCollapsed && !rowFile.empty()) item.icon = listIconFor(UITheme::getFileIcon(rowFile), 32);
    item.actionValue = static_cast<int16_t>(entry);
    winItems.push_back(item);
    rows++;
  }

  // Grouping and row identity above use the raw metadata. Compose only the
  // existing display copies, after every comparison, so NFD filenames render
  // as syllables without changing paths, index bytes or author groups.
  size_t heading = 0;
  for (size_t row = 0; row < winItems.size(); ++row) {
    auto& item = winItems[row];
    library::composeDisplayText(winTitles[row]);
    item.label = winTitles[row].c_str();
    if (item.subtitle) {
      library::composeDisplayText(winAuthors[row]);
      item.subtitle = winAuthors[row].c_str();
    }
    if (item.sectionHeading) {
      library::composeDisplayText(winHeaders[heading]);
      item.sectionHeading = winHeaders[heading++].c_str();
    }
  }

  props.items = winItems.data();
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
  props.itemsWindowCount = static_cast<uint16_t>(winItems.size());
#if FREEINK_CAP_TOUCH
  configureSwipeDelete(screen, props);
#endif
  screen.list(props);
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::libraryPreparing() && trialRowSelected) {
    trialWindow = windowStart;
    trialDrawn = nav.drawnRows;
    trialOffset = selectedEntry() - windowStart;
    trialItem =
        trialOffset >= 0 && trialOffset < static_cast<int>(winItems.size()) ? winItems[trialOffset].actionValue : -1;
  }
#endif
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const int next = nav.drawnRows;
  const auto body = screen.body();
  LOG_DBG("LIB", "page tab=%d top=%d full=%d loaded=%d body=%d..%d next=%d title=%s", activeTabIndex, windowStart,
          nav.drawnRows, rows, body.y, body.bottom(),
          next < rows ? winItems[static_cast<size_t>(next)].actionValue : -1,
          next < rows ? winItems[static_cast<size_t>(next)].label : "<none>");
  LOG_DBG("LIB", "page first=%d title=%s", rows > 0 ? winItems[0].actionValue : -1,
          rows > 0 ? winItems[0].label : "<none>");
#endif
}

void LibraryListActivity::formatInitialHeading(uint32_t initial, std::string& out) {
  out.clear();
  if (initial == 0) {
    out.push_back('#');
    return;
  }
  if (initial >= 'a' && initial <= 'z') initial -= 'a' - 'A';
  utf8AppendCodepoint(initial, out);
}

void LibraryListActivity::formatAuthorHeading(const std::string& author, std::string& out) const {
  out = author.empty() ? std::string(tr(STR_LIBRARY_UNKNOWN_AUTHOR)) : author;
  if (author.empty()) return;
  const size_t lastSpace = out.find_last_of(' ');
  if (lastSpace != std::string::npos && lastSpace + 1 < out.size()) {
    out = out.substr(lastSpace + 1) + ", " + out.substr(0, lastSpace);
  }
}

void LibraryListActivity::buildHeader(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto& theme = screen.theme();
  fui::HeaderProps header;
  header.title = headerTitle();
  header.titleText = theme.titleText;
  header.titleText.align = theme.headerTitleAlign;
  header.sidePadding = theme.headerSidePadding;
  header.minTouchSize = theme.minTouchSize;
  header.styles = theme.popup;
  if (header.styles.normal.border.kind == fui::PaintKind::None && theme.headerUnderline > 0) {
    header.styles.normal.border = fui::Paint::solid(fui::Color::Black);
    header.styles.normal.borderWidth = theme.headerUnderline;
  }
  header.trailingStyles = fui::plainStyles(fui::Paint::solid(fui::Color::Black));
  header.borderEdges = fui::EdgeBottom;
  // Same battery/clock band as every GUI.drawHeader screen; the header
  // heights are unified across themes, so the buttons derive from the band.
  GUI.applyHeaderStatus(renderer, header);
  if (mappedInput.hasTouch()) {
    header.leadingIcon = fui::bitmapFromIcon(icon_header_back_32);
    header.leadingAction = ACTION_BACK;
  }
  if (!degraded) {
    header.trailingIcon = fui::bitmapFromIcon(icon_search_32);
    header.trailingAction = ACTION_SEARCH;
    // Vertical placement comes from applyHeaderStatus: buttons center on the
    // unified band.
  }
  if (mappedInput.hasTouch()) {
    header.trailingAdjacentIcon = fui::bitmapFromIcon(icon_settings_32);
    header.trailingAdjacentAction = ACTION_OPTIONS;
  }
  const auto frameRect = screen.frame().screen();
  // Header and tabs share a screen-relative boundary, independent of bezel insets.
  const fui::Rect band = BaseTheme::headerBand(renderer,
                                               fui::Rect{frameRect.x, static_cast<int16_t>(metrics.topPadding),
                                                         frameRect.width, static_cast<int16_t>(metrics.headerHeight)},
                                               header);
  const bool compactSort = showingCovers() && mappedInput.hasTouch() && !degraded && bookRowCount() > 0;
  if (compactSort) header.titleText.align = fui::TextAlign::Left;
  fui::header(screen.frame(), band, header);
  if (compactSort) {
    // Keep the header's outside controls free. Tap the current order to cycle
    // Recent, Title and Author. Direction remains in the options menu.
    const int16_t w = band.width / 4;
    const int16_t height = std::min<int16_t>(band.height, 52);
    const fui::Rect key{static_cast<int16_t>(band.x + (band.width - w) / 2),
                        static_cast<int16_t>(band.bottom() - height), w, height};
    auto label = theme.smallText;
    label.align = fui::TextAlign::Center;
    const char* text = tabLabel(activeTab());
    auto& target = screen.target();
    target.text(key, text, label);
    const int16_t line = std::min<int16_t>(w, target.measureText(label.font, text, label).width);
    target.fill({static_cast<int16_t>(key.x + (w - line) / 2), static_cast<int16_t>(key.bottom() - 8), line, 2},
                fui::Paint::solid(fui::Color::Black));
    screen.frame().hit(key, ACTION_TAB, (activeTab() + 1) % TAB_SLOTS, fui::InputTouch);
  }
}

void LibraryListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // The position readout owns the line above the hints; rows must not overlap
  // it.
  constexpr int READOUT_GAP = 4;  // the list's fold sits just above the readout's line box
  const int16_t readoutReserved = static_cast<int16_t>(renderer.getLineHeight(SMALL_FONT_ID) + READOUT_GAP);
  const Rect area = UITheme::getContentArea(renderer);
  const auto bottomInset = static_cast<int16_t>(renderer.getScreenHeight() - area.y - area.height);
  buildHeader(screen);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                  static_cast<int16_t>(bottomInset + metrics.buttonHintsHeight + readoutReserved), 0});

  if (!degraded && (!showingCovers() || (tabsFocused() && !mappedInput.hasTouch()))) buildTabBar(screen);
  if (bookRowCount() == 0) {
    const char* message = tr(STR_LIBRARY_NO_RESULTS);
    if (filterFailed) {
      message = tr(STR_LIBRARY_SEARCH_UNAVAILABLE);
    } else if (openedOnly() && index.bookCount() > 0) {
      message = tr(STR_LIBRARY_NO_OPENED);
    } else if (query.empty()) {
      message = tr(STR_LIBRARY_EMPTY);
    }
    screen.centeredText(message);
    return;
  }
  if (showingCovers())
    buildSingleCover(screen);
  else
    buildRows(screen);
}

bool LibraryListActivity::showingCovers() const {
  return layout == Layout::Covers && coverShelf && query.empty() && !groupsCollapsed;
}

void LibraryListActivity::invalidateCovers() {
  if (coverShelf) coverShelf->first = -1;
}

void LibraryListActivity::onRowAction(const fui::ActionEvent& event) {
  // Reuse the row action: the shared UI host has six handler slots. A side
  // cover changes focus, while only the center book can open or show options.
  if (showingCovers() && event.value != selectedEntry()) {
    if (event.value >= 0 && event.value < listCount()) moveRingTo(event.value + 1);
    return;
  }
  UiTabListActivity::onRowAction(event);
}

void LibraryListActivity::buildSingleCover(UiScreen& screen) {
  auto& shelf = *coverShelf;
  const int entry = selectedEntry();
  const int total = listCount();
  if (entry >= total) return;
  const auto& theme = screen.theme();
  auto& target = screen.target();
  const int16_t gap = std::max<int16_t>(theme.spaceSm, 6);
  const int16_t labelLine = target.lineHeight(theme.smallText.font);
  const int16_t titleLine = target.lineHeight(theme.bodyText.font);
  const auto details = screen.takeBottom(titleLine * 2 + labelLine + gap * 2);
  const auto body = screen.body();
  const int16_t height = std::min(body.height - 4 * gap, (body.width - 12 * gap) * 3 / 2);
  if (height < 48) {
    buildRows(screen);
    return;
  }
  if (shelf.first != entry || shelf.order != sortOrder || shelf.count != std::min(total, 3)) {
    shelf.first = entry;
    shelf.count = std::min(total, 3);
    shelf.index[0] = entry;
    shelf.index[1] = (entry + total - 1) % total;
    shelf.index[2] = (entry + 1) % total;
    shelf.order = sortOrder;
    shelf.next = 0;
    shelf.progressEntry = -1;
    shelf.repaint = false;
    for (int slot = 0; slot < shelf.count; ++slot) {
      auto& item = shelf.books[slot];
      rowTextFor(shelf.index[slot], item.title, item.author);
      library::composeDisplayText(item.title);
      library::composeDisplayText(item.author);
      item.thumbnail.clear();
    }
  }

  const int16_t width = height * 2 / 3;
  const int16_t left = body.x + (body.width - width) / 2;
  const int16_t top = body.y + (body.height - height) / 2;
  paintCover(target, {left, top, width, height}, 0);
  screen.frame().hit({left, body.y, width, body.height}, ACTION_ROW, entry, fui::InputTouch | fui::InputLongPress);
  screen.frame().hit(details, ACTION_ROW, entry, fui::InputTouch | fui::InputLongPress);
  if (total > 1) {
    const int16_t side = left - body.x;
    const int16_t inset = height / 12;
    const auto clip = renderer.getClipRect();
    for (int edge = 0; edge < 2; ++edge) {
      const int slot = total == 2 ? 1 : edge + 1;
      const int16_t x = edge ? body.right() - side : body.x;
      const int16_t sideHeight = height - 2 * inset;
      const int16_t sideWidth = sideHeight * 2 / 3;
      const int16_t offset = edge ? x + 2 * gap : x + side - 2 * gap - sideWidth;
      renderer.setClipRect(x, top, side, height);
      paintCover(target, {offset, static_cast<int16_t>(top + inset), sideWidth, sideHeight}, slot);
      renderer.setClipRect(clip[0], clip[1], clip[2], clip[3]);
      screen.frame().hit({x, body.y, side, body.height}, ACTION_ROW, shelf.index[slot], fui::InputTouch);
    }
  }

  const auto& book = shelf.books[0];
  auto title = theme.bodyText;
  title.bold = true;
  title.maxLines = 2;
  title.align = fui::TextAlign::Center;
  target.text({static_cast<int16_t>(details.x + gap), details.y, static_cast<int16_t>(details.width - 2 * gap),
               static_cast<int16_t>(titleLine * 2)},
              book.title.c_str(), title);
  auto author = theme.smallText;
  author.align = fui::TextAlign::Center;
  const int16_t y = details.bottom() - labelLine - gap;
  int16_t reserve = gap;
  if (shelf.progressEntry == entry && shelf.progress >= 0) {
    char progress[8] = {};
    snprintf(progress, sizeof(progress), "%d%%", shelf.progress);
    reserve += target.measureText(author.font, progress, author).width + gap;
    target.text({static_cast<int16_t>(details.right() - reserve), y, reserve, labelLine}, progress, author);
  }
  target.text(
      {static_cast<int16_t>(details.x + reserve), y, static_cast<int16_t>(details.width - 2 * reserve), labelLine},
      book.author.c_str(), author);
}

bool LibraryListActivity::paintCover(fui::DrawTarget& target, const fui::Rect rect, const uint16_t slot) const {
  auto& book = coverShelf->books[slot];
  if (book.width != rect.width || book.height != rect.height) {
    book.width = rect.width;
    book.height = rect.height;
    book.thumbnail.clear();
    coverShelf->next = std::min<int>(coverShelf->next, slot);
  }
  const auto ink = fui::Paint::solid(fui::Color::Black);
  if (!PocketDaily::Home::drawCachedCover(renderer, book.thumbnail.c_str(), rect.x, rect.y, rect.width, rect.height)) {
    auto text = app.theme().smallText;
    text.align = fui::TextAlign::Center;
    text.bold = true;
    text.maxLines = 3;
    const int16_t line = target.lineHeight(text.font);
    const int16_t inset = 6;
    const int16_t height = std::min<int16_t>(rect.height - inset, line * text.maxLines);
    target.text({static_cast<int16_t>(rect.x + inset), static_cast<int16_t>(rect.y + (rect.height - height) / 2),
                 static_cast<int16_t>(rect.width - inset * 2), height},
                book.title.c_str(), text);
  }
  target.stroke(rect, ink, 1);
  target.fill({rect.x, rect.y, 3, rect.height}, ink);
  return true;
}

void LibraryListActivity::prepareCover() {
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased() || optionPopup.isActive()) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock() || !showingCovers() || !routingReady()) return;
  auto& shelf = *coverShelf;
  const int entry = selectedEntry();
  if (shelf.first != entry || shelf.order != sortOrder) return;

  if (shelf.progressEntry != entry) {
    shelf.progressEntry = entry;
    shelf.progress = readBookPath(entry, shelf.path) ? loadBookProgress(shelf.path) : -1;
    shelf.repaint |= shelf.progress >= 0;
  } else if (shelf.next < shelf.count) {
    const int slot = shelf.next++;
    if (!readBookPath(shelf.index[slot], shelf.path)) return;
    auto& book = shelf.books[slot];
    book.thumbnail = PocketDaily::Home::prepareFittedCover(shelf.path, book.width - 4, book.height - 4);
    if (book.thumbnail.empty()) book.thumbnail = PocketDaily::Home::panelCoverPath(shelf.path);
    shelf.repaint |= !book.thumbnail.empty();
  }
  if (shelf.next == shelf.count && shelf.repaint) {
    shelf.repaint = false;
    // The A4's fast waveform is differential and leaves the previous cover's
    // dither behind, so finished covers get one full waveform.
    const bool drawn =
        std::any_of(shelf.books.begin(), shelf.books.end(), [](const auto& book) { return !book.thumbnail.empty(); });
    if (drawn && display.getController() == HalDisplay::Controller::UC8279C)
      renderer.promoteNextRefresh(HalDisplay::HALF_REFRESH);
    requestUpdate();
  }
}

// "12/69 books" at the bottom right: which book is selected, out of how many.
//
// NOT a page count. How many rows fit varies with the view (author headings
// consume band height), so a page total grows and shrinks as you scroll. The
// book position is stable by construction, and it answers the question the
// reader actually has: how far in am I, and how much is left.
void LibraryListActivity::drawPositionReadout() const {
  const int count = listCount();
  if (count <= 0) return;

  char buf[32];
  const char* positionFormat = groupsCollapsed ? tr(STR_LIBRARY_GROUP_POSITION) : tr(STR_LIBRARY_POSITION);
  snprintf(buf, sizeof(buf), positionFormat, selectedEntry() + 1, count);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getTextWidth(SMALL_FONT_ID, buf);
  // Bottom-right of the viewable area, clear of the bezel and rounded corner.
  const Rect area = UITheme::getContentArea(renderer);
  const int right = std::max(renderer.getScreenWidth() - area.x - area.width, bottomCornerClearance());
  const int x = renderer.getScreenWidth() - right - width - SIDE_PADDING;
  const int y = area.y + area.height - metrics.buttonHintsHeight - renderer.getLineHeight(SMALL_FONT_ID);
  renderer.drawText(SMALL_FONT_ID, x, y, buf, true);
}

const char* LibraryListActivity::headerTitle() const {
  if (!headerSearchTitle.empty()) return headerSearchTitle.c_str();
  return degraded ? tr(STR_LIBRARY_TITLE_UNSORTED) : tr(STR_LIBRARY);
}

void LibraryListActivity::drawHoldHelp() const {
  if (mappedInput.hasTouch() || groupsCollapsed) return;
  const char* help = nullptr;
  if (tabsFocused() && !degraded)
    help = tr(STR_LIBRARY_HOLD_OPTIONS);
  else if (!tabsFocused() && (showingCovers() || isRecentSort(sortOrder)) && listCount() > 0)
    help = tr(STR_LIBRARY_HOLD_OPTIONS);  // recent rows: hold opens the row menu
  else if (!tabsFocused() && deleteEligible() && listCount() > 0)
    help = tr(STR_HOLD_OPEN_TO_DELETE);
  else if (!tabsFocused() && groupable())
    help = tr(STR_LIBRARY_HOLD_GROUPS);
  if (!help) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const Rect area = UITheme::getContentArea(renderer);
  const int left = std::max(area.x, bottomCornerClearance());
  const int y = area.y + area.height - metrics.buttonHintsHeight - lineHeight;
  GUI.drawHelpText(renderer,
                   Rect{left + SIDE_PADDING, y, renderer.getScreenWidth() / 2 - left - SIDE_PADDING, lineHeight}, help);
}

// OptionPopup is a self-contained modal: it owns the whole frame (hints
// included) whenever it is up, mirroring the FileBrowser pattern.
void LibraryListActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiTabListActivity::render(std::move(lock));
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::libraryPreparing() && trialRowSelected)
    PocketDaily::DevCapture::libraryFrameDrawn(selectedEntry(), trialWindow, trialDrawn, trialOffset, trialItem);
#endif
}

#ifdef ENABLE_DEV_REMOTE_FLASH
bool LibraryListActivity::preventAutoSleep() { return PocketDaily::DevCapture::libraryTrialActive(); }

// One record fits a separate bounded frame; do not combine it with the
// three cold strings needed for title/path matching in selectTrialRow.
__attribute__((noinline)) bool LibraryListActivity::trialPathAt(int entry, std::string& path) {
  if (entry < pinnedCount()) {
    const auto& books = RECENT_BOOKS.getBooks();
    if (entry < 0 || entry >= static_cast<int>(books.size())) return false;
    path = books[entry].path;
    return true;
  }
  library::ClixRecord record{};
  const auto ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  if (ordinal == UINT16_MAX || !index.readRecord(ordinal, record) || !index.readPath(record, path)) return false;
  if (record.fileSize != PocketDaily::DevCapture::libraryTargetBytes()) path.clear();
  return true;
}

bool LibraryListActivity::selectTrialRow() {
  namespace Trial = PocketDaily::DevCapture;
  if (!index.isOpen() || !query.empty() || groupsCollapsed || activeTabIndex != RECENT_TAB) return false;
  // Cold one-shot search through the same pinned/index row mapping used by
  // openSelectedBook. Reuse three bounded strings instead of retaining rows.
  std::string path;
  path.reserve(256);
  int found = -1;
  const int count = listCount();
  if (count < 0 || count > library::CLIX_MAX_RECORDS + RecentBooksStore::MAX_RECENT_BOOKS) return false;
  const uint32_t began = millis();
  for (int entry = 0; entry < count; ++entry) {
    if (millis() - began > 45000) return false;
    if (!trialPathAt(entry, path)) return false;
    if (path == Trial::libraryTargetPath()) {
      if (found >= 0) return false;
      found = entry;
    }
    if ((entry & 31) == 0) delay(1);
  }
  std::string title, author;
  title.reserve(256);
  author.reserve(256);
  if (found < 0 || !rowTextFor(found, title, author) || !Trial::libraryRowLocated(found, title)) return false;
  trialRowSelected = true;
  moveRingTo(found + 1);
  return true;
}

void LibraryListActivity::runLibraryTrial() {
  namespace Trial = PocketDaily::DevCapture;
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock() || !Trial::libraryPreparing()) return;
  if (!trialRowSelected) {
    if (!selectTrialRow())
      Trial::libraryFailed(Trial::libraryPhase() == Trial::LibraryPhase::Original ? Trial::LibraryError::OriginalMissing
                                                                                  : Trial::LibraryError::OwnedMissing);
    return;
  }
  if (!Trial::libraryFrameReady()) return;
  if (Trial::libraryPhase() == Trial::LibraryPhase::Original) {
    if (!Trial::libraryNextTarget()) {
      Trial::libraryFailed(Trial::LibraryError::Persistence);
      return;
    }
    trialRowSelected = false;
    return;
  }
  openSelectedBook();
}
#endif

void LibraryListActivity::loop() {
#ifdef ENABLE_DEV_REMOTE_FLASH
  if (PocketDaily::DevCapture::libraryTrialActive()) {
    runLibraryTrial();
    return;
  }
#endif
  UiTabListActivity::loop();
  prepareCover();
}

void LibraryListActivity::drawFooter() {
  drawPositionReadout();
  drawHoldHelp();

  const bool exitsToShell = (tabsFocused() || degraded) && !groupsCollapsed && query.empty();
  const bool sortFocus = !mappedInput.hasTouch() && !degraded && !groupsCollapsed && query.empty();
  const char* backLabel =
      exitsToShell ? activityManager.shellReturnLabel() : (sortFocus ? tr(STR_LIBRARY_SORT) : tr(STR_BACK));
  const char* confirmLabel = groupsCollapsed ? tr(STR_SELECT) : tr(STR_POCKET_OPEN);
  const bool canSearch = tabsFocused() && !degraded;
  const char* previous = showingCovers() ? tr(STR_CONTENT_PREVIOUS) : tr(STR_DIR_UP);
  const char* next = showingCovers() ? tr(STR_CONTENT_NEXT) : tr(STR_DIR_DOWN);
  const auto labels =
      mappedInput.mapLabels(backLabel, tabsFocused() ? tr(STR_LIBRARY_SORT) : confirmLabel,
                            canSearch ? tr(STR_LIBRARY_SEARCH) : previous, canSearch ? tr(STR_LIBRARY_BOOKS) : next);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
