#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "CrossPointState.h"
#include "HalStorage.h"
#include "RecentBooksStore.h"
#include "pocket_daily/ContentImageRenderer.h"
#include "pocket_daily/ContentPage.h"
#include "pocket_daily/PocketReadingShelf.h"
#include "pocket_daily/TextValidation.h"
#include "pocket_daily/home/GrayRows.h"
#include "pocket_daily/home/HomeInputs.h"
#include "util/BookCacheIdentity.h"
namespace PocketDaily::Home {
const RecentBook* suggestionFixture = nullptr;
std::string panelCoverPath(const std::string& book) { return book + ".panel"; }
const RecentBook* librarySuggestion() { return suggestionFixture; }
}  // namespace PocketDaily::Home
namespace PocketDaily::ReadingShelf {
Selection testSelection;
bool load(Selection& out) {
  out = testSelection;
  return true;
}
}  // namespace PocketDaily::ReadingShelf

// Compile the real HomeInputs translation unit; only device services and the
// unrelated image painter are faked. A text snapshot must not invoke a painter.
namespace PocketDaily::Content {
int contentImageHeight(const GfxRenderer&, const ManifestSource&, int, int, int, int) {
  ADD_FAILURE() << "readOpenBook must not draw images";
  return 0;
}
bool drawContentImage(const GfxRenderer&, const ManifestSource&, int, int, int, int) {
  ADD_FAILURE() << "readOpenBook must not draw images";
  return false;
}
}  // namespace PocketDaily::Content

namespace {
using PocketDaily::Home::OpenBook;
using PocketDaily::Home::readOpenBook;

class HomeInputsTest : public testing::Test {
 protected:
  void SetUp() override {
    APP_STATE.openEpubPath.clear();
    RECENT_BOOKS.books.clear();
    FakeSD::reset();
    PocketDaily::ReadingShelf::testSelection = {};
  }
  void open(const std::string& title, const std::string& author) {
    APP_STATE.openEpubPath = "/Books/reading.epub";
    FakeSD::files[APP_STATE.openEpubPath] = {'P', 'K'};
    RECENT_BOOKS.books.push_back({APP_STATE.openEpubPath, title, author, ""});
  }
  static void expectText(const char* actual, const std::string& expected) {
    EXPECT_STREQ(actual, expected.c_str());
    EXPECT_TRUE(PocketDaily::Text::validUtf8(actual, strlen(actual), false));
  }
};

// Distinct real Korean syllables make prefix/offset corruption visible.
const std::string titlePrefix =
    "오늘도책을읽으며마음에남는문장을천천히기록하는조용한시간을갖자";                     // 31 syllables / 93 B
const std::string authorPrefix = "김민수박서연이도윤최지우정하준강수빈조예린윤시우한별";  // 26 syllables / 78 B

TEST_F(HomeInputsTest, KoreanTitleAndAuthorDropOnlyAnIncompleteFinalSyllable) {
  ASSERT_EQ(titlePrefix.size(), 93u);
  ASSERT_EQ(authorPrefix.size(), 78u);
  open(titlePrefix + "요", authorPrefix + "빛");
  OpenBook book{};
  ASSERT_EQ(readOpenBook(book), &RECENT_BOOKS.books.front());
  expectText(book.title, titlePrefix);    // 95-byte title limit cuts after two UTF-8 bytes.
  expectText(book.author, authorPrefix);  // 79-byte author limit cuts after one byte.
  EXPECT_TRUE(book.valid);
  EXPECT_EQ(book.percent, -1);
  EXPECT_EQ(RECENT_BOOKS.books.front().title, titlePrefix + "요");
  EXPECT_EQ(RECENT_BOOKS.books.front().author, authorPrefix + "빛");
}

TEST_F(HomeInputsTest, ExactFitKoreanTextIsNotShortened) {
  const auto title = std::string("AB") + titlePrefix;
  const auto author = std::string("C") + authorPrefix;
  ASSERT_EQ(title.size(), 95u);
  ASSERT_EQ(author.size(), 79u);
  open(title, author);
  OpenBook book{};
  ASSERT_NE(readOpenBook(book), nullptr);
  expectText(book.title, title);
  expectText(book.author, author);
}

TEST_F(HomeInputsTest, LongTitlesKeepTheirMeaningfulPrefixIncludingMixedWidthText) {
  const auto title = std::string("독서 기록: ") + titlePrefix + " 그리고 내일의 이야기";
  const auto author = std::string("글: ") + authorPrefix + " 옮김: 홍길동";
  open(title, author);
  OpenBook book{};
  ASSERT_NE(readOpenBook(book), nullptr);
  expectText(book.title, "독서 기록: 오늘도책을읽으며마음에남는문장을천천히기록하는조용한");
  expectText(book.author, "글: 김민수박서연이도윤최지우정하준강수빈조예린윤시우");
}

TEST_F(HomeInputsTest, KoreanFilenameFallbackAlsoStopsAtACompleteSyllable) {
  APP_STATE.openEpubPath = "/Books/" + titlePrefix + "요.epub";
  FakeSD::files[APP_STATE.openEpubPath] = {'P', 'K'};
  OpenBook book{};
  EXPECT_EQ(readOpenBook(book), nullptr);
  expectText(book.title, titlePrefix);
  expectText(book.author, "");
  EXPECT_TRUE(book.valid);
}

TEST_F(HomeInputsTest, ShortTextAndStoredProgressArePreserved) {
  open("한강의 책", "한강");
  char path[64];
  snprintf(path, sizeof(path), "/.crosspoint/epub_%zu/progress.bin", std::hash<std::string>{}(APP_STATE.openEpubPath));
  FakeSD::files[path] = {0, 0, 0, 0, 0, 0, 42};
  OpenBook book{};
  ASSERT_NE(readOpenBook(book), nullptr);
  expectText(book.title, "한강의 책");
  expectText(book.author, "한강");
  EXPECT_EQ(book.percent, 42);
}

TEST_F(HomeInputsTest, EmptyReadingStateClearsBothFields) {
  OpenBook book{};
  strcpy(book.title, "이전 책");
  strcpy(book.author, "이전 저자");
  EXPECT_EQ(readOpenBook(book), nullptr);
  expectText(book.title, "");
  expectText(book.author, "");
  EXPECT_FALSE(book.valid);
  EXPECT_EQ(book.percent, -1);
}

TEST_F(HomeInputsTest, ReplacedEpubKeepsItsPathWithoutThePreviousBookOnHomeOrSync) {
  using namespace PocketDaily::Home;
  open("Old title", "Old author");
  const auto& path = APP_STATE.openEpubPath;
  const auto cache = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path));
  FakeSD::modified[path] = 10;
  BookCacheIdentity::refresh(path, cache);
  FakeSD::files[path + ".panel"] = {1, 2};
  FakeSD::files[cache + "/progress.bin"] = {2, 0, 3, 0, 50, 0, 73};

  OpenBook book{};
  ASSERT_NE(readOpenBook(book), nullptr);
  ASSERT_EQ(book.percent, 73);
  const auto key = book.pathKey;
  FakeSD::modified[path] = 11;
  FakeSD::files[path] = {'Q', 'K'};
  const auto before = FakeSD::files;
  ASSERT_TRUE(BookCacheIdentity::isReplaced(path, cache));
  EXPECT_EQ(readOpenBook(book), nullptr);
  EXPECT_TRUE(book.valid);
  EXPECT_EQ(book.pathKey, key);
  expectText(book.title, "reading.epub");
  expectText(book.author, "");
  EXPECT_EQ(book.percent, -1);
  EXPECT_EQ(resolvePreviewBook(key), &path);

  BookSummary books[RECENT_CAP];
  char paths[RECENT_CAP][RECENT_PATH_BYTES], covers[RECENT_CAP][RECENT_PATH_BYTES];
  ASSERT_EQ(readRecentBooks(books, paths, covers), 1);
  EXPECT_EQ(books[0].pathKey, key);
  expectText(books[0].title, "reading.epub");
  expectText(books[0].author, "");
  EXPECT_EQ(books[0].percent, -1);
  EXPECT_STREQ(paths[0], path.c_str());
  EXPECT_STREQ(covers[0], "");
  EXPECT_FALSE(resolveBookCoverPath(RECENT_BOOKS.books.front(), covers[0], sizeof(covers[0])));
  EXPECT_STREQ(covers[0], "");
  EXPECT_EQ(FakeSD::files, before);
}

TEST_F(HomeInputsTest, UnrecordedAndRecopiedBooksKeepTheirArtTextAndProgress) {
  using namespace PocketDaily::Home;
  open("Same title", "Same author");
  const auto& path = APP_STATE.openEpubPath;
  const auto cache = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path));
  FakeSD::files[path].resize(100000, 'a');
  FakeSD::modified[path] = 20;
  FakeSD::files[path + ".panel"] = {1, 2};
  FakeSD::files[cache + "/progress.bin"] = {0, 0, 0, 0, 1, 0, 19};
  for (int i = 0; i < 3; ++i) {
    if (i == 1) BookCacheIdentity::refresh(path, cache);
    if (i == 2) FakeSD::modified[path] = 21;
    const auto before = FakeSD::files;
    FakeSD::bytesRead = 0;
    OpenBook book{};
    EXPECT_EQ(readOpenBook(book), &RECENT_BOOKS.books.front());
    expectText(book.title, "Same title");
    expectText(book.author, "Same author");
    EXPECT_EQ(book.percent, 19);
    BookSummary books[RECENT_CAP];
    char covers[RECENT_CAP][RECENT_PATH_BYTES];
    ASSERT_EQ(readRecentBooks(books, nullptr, covers), 1);
    EXPECT_EQ(books[0].percent, 19);
    EXPECT_EQ(std::string(covers[0]), path + ".panel");
    EXPECT_EQ(FakeSD::files, before);
    if (i < 2) {
      EXPECT_LT(FakeSD::bytesRead, 256u);
    }
  }
}
}  // namespace

TEST_F(HomeInputsTest, OpenBookDeletedFromTheCardIsNoLongerShown) {
  open("Pride and Prejudice", "Jane Austen");
  FakeSD::files.erase(APP_STATE.openEpubPath);
  OpenBook book{};
  EXPECT_EQ(readOpenBook(book), nullptr);
  EXPECT_FALSE(book.valid);
  EXPECT_STREQ(book.title, "");
}

TEST_F(HomeInputsTest, WithoutAnOpenBookContinueReadingFallsBackToTheMostRecentBookOnTheCard) {
  // Stock Home shows the first recent book; Pocket Daily must show the same one.
  RECENT_BOOKS.books.push_back({"/Books/gone.epub", "Gone", "", ""});
  RECENT_BOOKS.books.push_back({"/Books/neko.epub", "吾輩は猫である", "夏目漱石", ""});
  FakeSD::files["/Books/neko.epub"] = {'P', 'K'};
  EXPECT_EQ(PocketDaily::Home::continueReadingPath(), "/Books/neko.epub");
  OpenBook book{};
  ASSERT_NE(readOpenBook(book), nullptr);
  EXPECT_TRUE(book.valid);
  expectText(book.title, "吾輩は猫である");
}

TEST_F(HomeInputsTest, CompanionOffsetWinsOverSavedGlanceAndCrossesMidnight) {
  PocketDaily::AppGlance::Snapshot glance{};
  glance.savedEpoch = 1794242880;
  glance.utcOffsetMinutes = 0;
  // 2026-11-09 16:48 UTC is 01:48 on November 10 in Korea.
  const auto clock = PocketDaily::Home::readDeskClock(glance, 1794242880, 540);
  const auto utc = PocketDaily::Home::readDeskClock(glance, 1794242880);
  EXPECT_EQ(clock.date, 20261110u);
  EXPECT_EQ(clock.minute, 108);
  EXPECT_EQ(utc.date, 20261109u);
  EXPECT_EQ(utc.minute, 1008);
}

TEST_F(HomeInputsTest, RecentShelfKeepsPathsAndProgressAlignedAndOmitsMissingBooks) {
  RECENT_BOOKS.books.push_back({"/missing.epub", "Missing", "", ""});
  for (int i = 0; i < 6; ++i) {
    const auto path = "/Books/" + std::to_string(i) + ".epub";
    RECENT_BOOKS.books.push_back({path, "Book " + std::to_string(i), "Author " + std::to_string(i), ""});
    FakeSD::files[path] = {'P', 'K'};
    const auto progress = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path)) + "/progress.bin";
    FakeSD::files[progress] = {0, 0, 0, 0, 0, 0, static_cast<uint8_t>(11 + i * 17)};
  }
  PocketDaily::Home::BookSummary books[PocketDaily::Home::RECENT_CAP];
  char paths[PocketDaily::Home::RECENT_CAP][PocketDaily::Home::RECENT_PATH_BYTES]{};
  ASSERT_EQ(PocketDaily::Home::readRecentBooks(books, paths), 4);
  for (int i = 0; i < 4; ++i) {
    EXPECT_STREQ(paths[i], ("/Books/" + std::to_string(i) + ".epub").c_str());
    EXPECT_STREQ(books[i].title, ("Book " + std::to_string(i)).c_str());
    EXPECT_EQ(books[i].percent, 11 + i * 17);
  }
}

TEST_F(HomeInputsTest, RecentCoverPathsStayAlignedAfterMissingBooksAndClearOldSlots) {
  RECENT_BOOKS.books = {{"/gone.epub", "Gone", "A", "/wrong.bmp"},
                        {"/one.epub", "One", "B", "/one.bmp"},
                        {"/two.epub", "Two", "C", "/missing.bmp"},
                        {"/three.epub", "Three", "D", "/three.bmp"}};
  for (const auto* path : {"/one.epub", "/two.epub", "/three.epub", "/one.bmp", "/three.bmp"})
    FakeSD::files[path] = {'x'};
  PocketDaily::Home::BookSummary books[PocketDaily::Home::RECENT_CAP];
  char paths[PocketDaily::Home::RECENT_CAP][PocketDaily::Home::RECENT_PATH_BYTES];
  char covers[PocketDaily::Home::RECENT_CAP][PocketDaily::Home::RECENT_PATH_BYTES];
  memset(paths, 'x', sizeof(paths));
  memset(covers, 'x', sizeof(covers));
  EXPECT_EQ(PocketDaily::Home::readRecentBooks(books, paths, covers), 3);
  EXPECT_STREQ(covers[0], "/one.bmp");
  EXPECT_STREQ(covers[1], "");
  EXPECT_STREQ(covers[2], "/three.bmp");
  EXPECT_STREQ(covers[3], "");
  EXPECT_STREQ(paths[3], "");
  EXPECT_STREQ(books[2].title, "Three");
}

TEST_F(HomeInputsTest, ManualShelfKeepsExactOrderAndCoverAssociationSkippingMissingBooks) {
  using namespace PocketDaily;
  auto& selection = ReadingShelf::testSelection;
  selection.automatic = false;
  selection.count = 3;
  strcpy(selection.paths[0], "/b.epub");
  strcpy(selection.paths[1], "/missing.epub");
  strcpy(selection.paths[2], "/a.epub");
  RECENT_BOOKS.books = {{"/a.epub", "Alpha", "A", "/a.bmp"},
                        {"/b.epub", "Beta", "B", "/b.bmp"},
                        {"/missing.epub", "Missing", "", ""},
                        {"/c.epub", "Unselected", "", ""}};
  for (const auto* path : {"/a.epub", "/b.epub", "/c.epub", "/a.bmp", "/b.bmp"}) FakeSD::files[path] = {1};
  Home::BookSummary books[Home::RECENT_CAP];
  char paths[Home::RECENT_CAP][Home::RECENT_PATH_BYTES], covers[Home::RECENT_CAP][Home::RECENT_PATH_BYTES];
  ASSERT_EQ(Home::readRecentBooks(books, paths, covers), 2);
  EXPECT_STREQ(books[0].title, "Beta");
  EXPECT_STREQ(paths[0], "/b.epub");
  ASSERT_NE(Home::resolvePreviewBook(books[0].pathKey), nullptr);
  EXPECT_EQ(*Home::resolvePreviewBook(books[0].pathKey), "/b.epub");
  FakeSD::files.erase("/b.epub");
  EXPECT_EQ(Home::resolvePreviewBook(books[0].pathKey), nullptr);
  EXPECT_EQ(Home::resolvePreviewBook(0), nullptr);
  EXPECT_STREQ(covers[0], "/b.bmp");
  EXPECT_STREQ(books[1].title, "Alpha");
  EXPECT_STREQ(paths[1], "/a.epub");
  EXPECT_STREQ(covers[1], "/a.bmp");
  EXPECT_EQ(selection.count, 3);
  selection.count = 0;
  EXPECT_EQ(Home::readRecentBooks(books, paths, covers), 0);
}

TEST_F(HomeInputsTest, CacheTemplatesResolvePerBookToFullCoverOrConfiguredThumbnail) {
  using namespace PocketDaily;
  RECENT_BOOKS.books = {{"/a.epub", "Full", "", "/cache/a/thumb_[HEIGHT].bmp"},
                        {"/b.epub", "Thumb", "", "/cache/b/thumb_[HEIGHT].bmp"},
                        {"/c.epub", "Oversize full", "", "/cache/c/thumb_[HEIGHT].bmp"},
                        {"/d.epub", "Missing", "", "/cache/d/thumb_[HEIGHT].bmp"}};
  for (const auto* path : {"/a.epub", "/b.epub", "/c.epub", "/d.epub"}) FakeSD::files[path] = {1};
  FakeSD::files["/cache/a/cover.bmp"] = {1, 2, 3};
  FakeSD::files["/cache/a/thumb_320.bmp"] = {4};
  FakeSD::files["/cache/b/thumb_320.bmp"] = {5, 6};
  FakeSD::files["/cache/c/cover.bmp"] = std::vector<uint8_t>(131073, 1);
  FakeSD::files["/cache/c/thumb_320.bmp"] = {7, 8, 9, 10};
  // Other-size or empty cache files must not be mistaken for the configured image.
  FakeSD::files["/cache/d/thumb_200.bmp"] = {11};
  FakeSD::files["/cache/d/thumb_320.bmp"] = {};
  Home::BookSummary books[Home::RECENT_CAP];
  char covers[Home::RECENT_CAP][Home::RECENT_PATH_BYTES];
  ASSERT_EQ(Home::readRecentBooks(books, nullptr, covers), 4);
  EXPECT_STREQ(covers[0], "/cache/a/cover.bmp");
  EXPECT_STREQ(covers[1], "/cache/b/thumb_320.bmp");
  EXPECT_STREQ(covers[2], "/cache/c/thumb_320.bmp");
  EXPECT_STREQ(covers[3], "");
  for (unsigned i = 0; i < 4; ++i) {
    char resolved[Home::RECENT_PATH_BYTES];
    EXPECT_EQ(Home::resolveBookCoverPath(RECENT_BOOKS.books[i], resolved, sizeof(resolved)), i < 3);
    EXPECT_STREQ(resolved, covers[i]);
  }
  char tiny[8] = "stale";
  EXPECT_FALSE(Home::resolveBookCoverPath(RECENT_BOOKS.books[0], tiny, sizeof(tiny)));
  EXPECT_STREQ(tiny, "");
}

TEST_F(HomeInputsTest, FallsBackToLibraryThumbnailWithoutReplacingFullCover) {
  const RecentBook book{"/book.epub", "Book", "Writer", "/cache/thumb_[HEIGHT].bmp"};
  char path[PocketDaily::Home::RECENT_PATH_BYTES]{};
  FakeSD::files["/cache/thumb_192.bmp"] = {};
  EXPECT_FALSE(PocketDaily::Home::resolveBookCoverPath(book, path, sizeof(path)));
  for (const auto* expected :
       {"/cache/thumb_192.bmp", "/cache/thumb_320.bmp", "/cache/thumb_576.bmp", "/cache/cover.bmp"}) {
    FakeSD::files[expected] = {'x'};
    ASSERT_TRUE(PocketDaily::Home::resolveBookCoverPath(book, path, sizeof(path)));
    EXPECT_STREQ(path, expected);
  }
}

TEST_F(HomeInputsTest, PanelFitSupersedesLegacyCoverEvenWithoutThumbnailTemplate) {
  const RecentBook book{"/book.epub", "Book", "Writer", "/cache/thumb_[HEIGHT].bmp"};
  char path[PocketDaily::Home::RECENT_PATH_BYTES]{};
  FakeSD::files["/cache/cover.bmp"] = {1};
  FakeSD::files["/cache/thumb_576.bmp"] = {2};
  FakeSD::files["/book.epub.panel"] = {3};
  ASSERT_TRUE(PocketDaily::Home::resolveBookCoverPath(book, path, sizeof(path)));
  EXPECT_STREQ(path, "/book.epub.panel");
  const RecentBook unread{"/book.epub", "Book", "Writer", ""};
  ASSERT_TRUE(PocketDaily::Home::resolveBookCoverPath(unread, path, sizeof(path)));
  EXPECT_STREQ(path, "/book.epub.panel");
  FakeSD::files["/book.epub.panel"] = {};
  ASSERT_TRUE(PocketDaily::Home::resolveBookCoverPath(book, path, sizeof(path)));
  EXPECT_STREQ(path, "/cache/cover.bmp");
}

TEST_F(HomeInputsTest, SuggestionIsAutomaticOnlyAndNeverDisplacesRealHistory) {
  using namespace PocketDaily;
  const RecentBook unread{"/unread.epub", "Unread", "", ""};
  FakeSD::files[unread.path] = {'x'};
  const RecentBook* entries[Home::RECENT_CAP]{};
  Home::suggestionFixture = &unread;
  EXPECT_EQ(Home::readRecentBookEntries(entries), 1);
  EXPECT_EQ(entries[0], &unread);
  EXPECT_TRUE(RECENT_BOOKS.books.empty());
  ReadingShelf::testSelection.automatic = false;
  EXPECT_EQ(Home::readRecentBookEntries(entries), 0);
  ReadingShelf::testSelection.automatic = true;
  FakeSD::files["/read.epub"] = {'y'};
  RECENT_BOOKS.books = {{"/read.epub", "Read", "", ""}};
  EXPECT_EQ(Home::readRecentBookEntries(entries), 1);
  EXPECT_EQ(entries[0], &RECENT_BOOKS.books[0]);
  Home::suggestionFixture = nullptr;
}

TEST(GrayRows, LosslessAcrossPredictorsAndOddTails) {
  using namespace PocketDaily::Home::GrayRows;
  uint8_t previous[2048]{}, pixels[2048], encoded[2048], result[2048]{};
  uint32_t random = 21;
  for (size_t width = 1; width <= sizeof(pixels); ++width) {
    for (unsigned variant = 0; variant < 5; ++variant) {
      for (size_t x = 0; x < width; ++x) {
        random = random * 1664525u + 1013904223u;
        switch (variant) {
          case 0:
            pixels[x] = 0;
            break;
          case 1:
            pixels[x] = uint8_t(random >> 24);
            break;
          case 2:
            pixels[x] = uint8_t(previous[x] + int(random >> 29) - 3);
            break;
          case 3:
            pixels[x] = uint8_t(x);
            break;
          default:
            pixels[x] = 255;
        }
      }
      auto count = encode(pixels, previous, width, encoded);
      ASSERT_LE(count, width);
      if (count == width) memcpy(encoded, pixels, width);
      memcpy(result, previous, width);
      ASSERT_TRUE(decode(encoded, count, result, width));
      ASSERT_EQ(0, memcmp(result, pixels, width));
      memcpy(previous, pixels, width);
    }
  }
}

TEST(GrayRows, RejectsTruncatedAndOversizedRows) {
  using namespace PocketDaily::Home::GrayRows;
  uint8_t row[64]{}, input[64]{}, encoded[64]{};
  for (size_t x = 0; x < 64; ++x) input[x] = uint8_t(x);
  auto count = encode(input, row, 64, encoded);
  ASSERT_LT(count, 64u);
  for (size_t n = 0; n < count; ++n) EXPECT_FALSE(decode(encoded, n, row, 64));
  EXPECT_FALSE(decode(encoded, 65, row, 64));
}
