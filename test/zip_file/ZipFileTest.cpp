#include <HalStorage.h>
#include <ZipFile.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint16_t METHOD_STORED = 0;
constexpr uint16_t METHOD_DEFLATED = 8;

// "Hello from the deflated entry. " repeated four times, raw deflate (no zlib header).
const std::string DEFLATED_TEXT = [] {
  std::string text;
  for (int i = 0; i < 4; i++) text += "Hello from the deflated entry. ";
  return text;
}();
const std::vector<uint8_t> DEFLATED_BYTES = {0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0x48, 0x2b, 0xca, 0xcf, 0x55, 0x28,
                                             0xc9, 0x48, 0x55, 0x48, 0x49, 0x4d, 0xcb, 0x49, 0x2c, 0x49, 0x4d, 0x51,
                                             0x48, 0xcd, 0x2b, 0x29, 0xaa, 0xd4, 0x53, 0xf0, 0xa0, 0xa5, 0x34, 0x00};

void putLe16(std::vector<uint8_t>& out, uint16_t value) {
  out.push_back(static_cast<uint8_t>(value));
  out.push_back(static_cast<uint8_t>(value >> 8));
}

void putLe32(std::vector<uint8_t>& out, uint32_t value) {
  putLe16(out, static_cast<uint16_t>(value));
  putLe16(out, static_cast<uint16_t>(value >> 16));
}

void putBytes(std::vector<uint8_t>& out, const std::string& bytes) {
  out.insert(out.end(), bytes.begin(), bytes.end());
}

// Minimal zip writer: local headers, central directory, end of central directory.
class ZipBuilder {
 public:
  ZipBuilder& addStored(const std::string& name, const std::string& content, const std::string& extra = "",
                        const std::string& comment = "") {
    entries.push_back({name, std::vector<uint8_t>(content.begin(), content.end()),
                       static_cast<uint32_t>(content.size()), METHOD_STORED, extra, comment, 0});
    return *this;
  }

  ZipBuilder& addDeflated(const std::string& name, const std::vector<uint8_t>& raw, uint32_t uncompressedSize) {
    entries.push_back({name, raw, uncompressedSize, METHOD_DEFLATED, "", "", 0});
    return *this;
  }

  std::vector<uint8_t> build() {
    std::vector<uint8_t> out;
    for (auto& entry : entries) {
      entry.localOffset = static_cast<uint32_t>(out.size());
      putLe32(out, 0x04034b50);
      putLe16(out, 20);  // version needed
      putLe16(out, 0);   // flags
      putLe16(out, entry.method);
      putLe32(out, 0);  // time + date
      putLe32(out, 0);  // crc, not checked by the reader
      putLe32(out, static_cast<uint32_t>(entry.data.size()));
      putLe32(out, entry.uncompressedSize);
      putLe16(out, static_cast<uint16_t>(entry.name.size()));
      putLe16(out, static_cast<uint16_t>(entry.extra.size()));
      putBytes(out, entry.name);
      putBytes(out, entry.extra);
      out.insert(out.end(), entry.data.begin(), entry.data.end());
    }
    centralDirOffset = static_cast<uint32_t>(out.size());
    for (const auto& entry : entries) {
      putLe32(out, 0x02014b50);
      putLe16(out, 20);  // version made by
      putLe16(out, 20);  // version needed
      putLe16(out, 0);   // flags
      putLe16(out, entry.method);
      putLe32(out, 0);  // time + date
      putLe32(out, 0);  // crc
      putLe32(out, static_cast<uint32_t>(entry.data.size()));
      putLe32(out, entry.uncompressedSize);
      putLe16(out, static_cast<uint16_t>(entry.name.size()));
      putLe16(out, static_cast<uint16_t>(entry.extra.size()));
      putLe16(out, static_cast<uint16_t>(entry.comment.size()));
      putLe16(out, 0);  // disk number start
      putLe16(out, 0);  // internal attributes
      putLe32(out, 0);  // external attributes
      putLe32(out, entry.localOffset);
      putBytes(out, entry.name);
      putBytes(out, entry.extra);
      putBytes(out, entry.comment);
    }
    const uint32_t centralDirSize = static_cast<uint32_t>(out.size()) - centralDirOffset;
    putLe32(out, 0x06054b50);
    putLe16(out, 0);  // this disk
    putLe16(out, 0);  // central directory disk
    putLe16(out, static_cast<uint16_t>(entries.size()));
    putLe16(out, static_cast<uint16_t>(entries.size()));
    putLe32(out, centralDirSize);
    putLe32(out, centralDirOffset);
    putLe16(out, 0);  // comment length
    return out;
  }

  uint32_t centralDirOffset = 0;

 private:
  struct Entry {
    std::string name;
    std::vector<uint8_t> data;
    uint32_t uncompressedSize;
    uint16_t method;
    std::string extra;
    std::string comment;
    uint32_t localOffset;
  };
  std::vector<Entry> entries;
};

class VectorSink : public Print {
 public:
  size_t write(uint8_t byte) override {
    bytes.push_back(byte);
    return 1;
  }
  size_t write(const uint8_t* data, size_t size) override {
    bytes.insert(bytes.end(), data, data + size);
    return size;
  }
  std::string text() const { return std::string(bytes.begin(), bytes.end()); }

 private:
  std::vector<uint8_t> bytes;
};

class ZipFileTest : public ::testing::Test {
 protected:
  // ZipFile keeps a reference to its path, so the fixture owns the string.
  const std::string path = "/books/sample.epub";

  void install(ZipBuilder& builder) {
    std::vector<uint8_t> bytes = builder.build();
    centralDirOffset = builder.centralDirOffset;
    Storage.setFile(path, std::move(bytes));
  }

  static size_t sizeOf(ZipFile& zip, const char* name) {
    size_t size = 0;
    EXPECT_TRUE(zip.getInflatedFileSize(name, &size)) << name;
    return size;
  }

  static std::string extract(ZipFile& zip, const char* name) {
    size_t size = 0;
    uint8_t* data = zip.readFileToMemory(name, &size, true);
    if (!data) {
      ADD_FAILURE() << "cannot extract " << name;
      return "";
    }
    std::string text(reinterpret_cast<const char*>(data), size);
    EXPECT_EQ(data[size], '\0');
    free(data);
    return text;
  }

  bool touchedCentralDirectory() const {
    return std::any_of(HalFile::readOffsets.begin(), HalFile::readOffsets.end(),
                       [this](size_t offset) { return offset >= centralDirOffset; });
  }

  uint32_t centralDirOffset = 0;
};

TEST_F(ZipFileTest, ReportsSizesForStoredAndDeflatedEntries) {
  ZipBuilder builder;
  builder.addStored("mimetype", "application/epub+zip")
      .addDeflated("OEBPS/chapter.xhtml", DEFLATED_BYTES, static_cast<uint32_t>(DEFLATED_TEXT.size()));
  install(builder);

  ZipFile zip(path);
  EXPECT_EQ(sizeOf(zip, "mimetype"), 20u);
  EXPECT_EQ(sizeOf(zip, "OEBPS/chapter.xhtml"), DEFLATED_TEXT.size());
}

TEST_F(ZipFileTest, ExtractsStoredAndDeflatedEntriesToMemory) {
  ZipBuilder builder;
  builder.addStored("mimetype", "application/epub+zip")
      .addDeflated("OEBPS/chapter.xhtml", DEFLATED_BYTES, static_cast<uint32_t>(DEFLATED_TEXT.size()));
  install(builder);

  ZipFile zip(path);
  EXPECT_EQ(extract(zip, "OEBPS/chapter.xhtml"), DEFLATED_TEXT);
  EXPECT_EQ(extract(zip, "mimetype"), "application/epub+zip");
}

TEST_F(ZipFileTest, StreamsEntriesInChunks) {
  ZipBuilder builder;
  builder.addStored("mimetype", "application/epub+zip")
      .addDeflated("OEBPS/chapter.xhtml", DEFLATED_BYTES, static_cast<uint32_t>(DEFLATED_TEXT.size()));
  install(builder);

  ZipFile zip(path);
  VectorSink deflated;
  ASSERT_TRUE(zip.readFileToStream("OEBPS/chapter.xhtml", deflated, 16));
  EXPECT_EQ(deflated.text(), DEFLATED_TEXT);
  VectorSink stored;
  ASSERT_TRUE(zip.readFileToStream("mimetype", stored, 7));
  EXPECT_EQ(stored.text(), "application/epub+zip");
}

TEST_F(ZipFileTest, LookupCacheDoesNotOutliveTheOpenArchive) {
  ZipBuilder before;
  before.addStored("a.txt", "aaaa").addStored("b.txt", "bb");
  install(before);

  ZipFile zip(path);
  EXPECT_EQ(sizeOf(zip, "b.txt"), 2u);

  // replace the archive while the ZipFile lives on; same total length keeps
  // the central directory where the remembered zip details expect it
  ZipBuilder after;
  after.addStored("a.txt", "aa").addStored("b.txt", "bbbb");
  install(after);
  EXPECT_EQ(sizeOf(zip, "b.txt"), 4u);
}

TEST_F(ZipFileTest, ExtractAfterSizeQuerySkipsTheCentralDirectory) {
  ZipBuilder builder;
  builder.addStored("a.txt", "aaaa").addStored("b.txt", "bb").addStored("c.txt", "c");
  install(builder);

  ZipFile zip(path);
  // the lookup is only remembered while the archive stays open
  ASSERT_TRUE(zip.open());
  EXPECT_EQ(sizeOf(zip, "b.txt"), 2u);
  HalFile::readOffsets.clear();
  EXPECT_EQ(extract(zip, "b.txt"), "bb");
  EXPECT_FALSE(touchedCentralDirectory());

  // A different entry is a cache miss and must scan again.
  HalFile::readOffsets.clear();
  EXPECT_EQ(extract(zip, "c.txt"), "c");
  EXPECT_TRUE(touchedCentralDirectory());
}

TEST_F(ZipFileTest, AlternatingLookupsWrapAroundTheDirectoryCursor) {
  ZipBuilder builder;
  builder.addStored("one", "1").addStored("two", "22").addStored("three", "333").addStored("four", "4444");
  install(builder);

  ZipFile zip(path);
  // The cursor only survives while the archive stays open, as it does while
  // an EPUB loads. Each lookup then starts from the previous match, so going
  // backwards forces the scan to run off the end and wrap.
  ASSERT_TRUE(zip.open());
  EXPECT_EQ(sizeOf(zip, "four"), 4u);
  HalFile::readOffsets.clear();
  EXPECT_EQ(sizeOf(zip, "one"), 1u);
  // The known directory boundary allows wrapping without reading the end record again.
  ASSERT_FALSE(HalFile::readOffsets.empty());
  EXPECT_EQ(HalFile::readOffsets.front(), centralDirOffset);
  EXPECT_EQ(sizeOf(zip, "three"), 3u);
  EXPECT_EQ(sizeOf(zip, "two"), 2u);
  EXPECT_EQ(sizeOf(zip, "four"), 4u);
  EXPECT_EQ(sizeOf(zip, "three"), 3u);
  EXPECT_EQ(sizeOf(zip, "one"), 1u);
}

TEST_F(ZipFileTest, MissingNamesFailWithoutBreakingLaterLookups) {
  ZipBuilder builder;
  builder.addStored("one.txt", "1").addStored("two.txt", "22").addStored("three.txt", "333");
  install(builder);

  ZipFile zip(path);
  ASSERT_TRUE(zip.open());
  size_t size = 0;
  EXPECT_FALSE(zip.getInflatedFileSize("missing.txt", &size));
  // Same length, different bytes; and a prefix of a real name.
  EXPECT_FALSE(zip.getInflatedFileSize("ona.txt", &size));
  EXPECT_FALSE(zip.getInflatedFileSize("one.tx", &size));
  EXPECT_EQ(sizeOf(zip, "two.txt"), 2u);
  // From a cursor in the middle of the directory the miss must wrap once and stop.
  EXPECT_FALSE(zip.getInflatedFileSize("missing.txt", &size));
  EXPECT_EQ(sizeOf(zip, "one.txt"), 1u);
  EXPECT_EQ(nullptr, zip.readFileToMemory("missing.txt"));
}

TEST_F(ZipFileTest, SkipsOversizedNamesAndEntriesWithExtraFieldsAndComments) {
  const std::string longName(300, 'n');
  ZipBuilder builder;
  builder.addStored(longName, "long")
      .addStored("with-extra", "extra", std::string(12, 'x'), "a comment")
      .addStored("plain", "plain!");
  install(builder);

  ZipFile zip(path);
  ASSERT_TRUE(zip.open());
  size_t size = 0;
  EXPECT_FALSE(zip.getInflatedFileSize(longName.c_str(), &size));
  EXPECT_EQ(sizeOf(zip, "plain"), 6u);
  EXPECT_EQ(sizeOf(zip, "with-extra"), 5u);
  EXPECT_EQ(extract(zip, "with-extra"), "extra");
  EXPECT_EQ(extract(zip, "plain"), "plain!");
}

TEST_F(ZipFileTest, PreloadedDirectoryServesLookupsWithoutOpeningTheArchive) {
  ZipBuilder builder;
  builder.addStored("a.txt", "aaaa").addStored("b.txt", "bb");
  install(builder);

  ZipFile zip(path);
  ASSERT_TRUE(zip.loadAllFileStatSlims());
  const int opensAfterPreload = Storage.openCount;
  EXPECT_EQ(sizeOf(zip, "a.txt"), 4u);
  EXPECT_EQ(sizeOf(zip, "b.txt"), 2u);
  EXPECT_EQ(Storage.openCount, opensAfterPreload);
}

TEST_F(ZipFileTest, InvalidDirectoryLengthsCannotPublishAnEntryOrReturnItsSize) {
  ZipBuilder builder;
  builder.addStored("a.txt", "hello");
  const auto original = builder.build();
  for (const size_t field : {28U, 30U, 32U}) {
    SCOPED_TRACE(field);
    auto bytes = original;
    // Extend the name, extra data or comment one byte into the end record.
    ++bytes.at(builder.centralDirOffset + field);
    Storage.setFile(path, std::move(bytes));
    ZipFile zip(path);
    unsigned visits = 0;
    EXPECT_FALSE(zip.enumerateFilePaths([&](std::string_view) { ++visits; }));
    EXPECT_EQ(visits, 0U);
    EXPECT_FALSE(zip.loadAllFileStatSlims());
    size_t size = 123;
    EXPECT_FALSE(zip.getInflatedFileSize("a.txt", &size));
    EXPECT_EQ(size, 123U);
    std::deque<ZipFile::SizeTarget> targets = {{ZipFile::fnvHash64("a.txt", 5), 5, 0}};
    std::deque<uint32_t> sizes = {77};
    EXPECT_EQ(zip.fillUncompressedSizes(targets, sizes), 0);
    EXPECT_EQ(sizes.front(), 77U);
  }
}

TEST_F(ZipFileTest, TruncatedDirectoryCannotLeaveAPartialPreload) {
  ZipBuilder builder;
  builder.addStored("ok", "aaa").addStored("tail", "bbb");
  auto bytes = builder.build();
  bytes.at(builder.centralDirOffset + 46 + 2) = 0;
  Storage.setFile(path, std::move(bytes));
  ZipFile zip(path);
  EXPECT_FALSE(zip.loadAllFileStatSlims());
  HalFile::readOffsets.clear();
  EXPECT_EQ(sizeOf(zip, "ok"), 3U);
  EXPECT_FALSE(HalFile::readOffsets.empty());
}

TEST_F(ZipFileTest, BatchScanSkipsOversizedEntriesAndPreservesTargetOrder) {
  ZipBuilder builder;
  builder.addStored(std::string(256, 'x'), "skip").addStored("title", "testing", "extra", "note").addStored("b", "xy");
  install(builder);
  ZipFile zip(path);
  std::deque<ZipFile::SizeTarget> targets = {{ZipFile::fnvHash64("title", 5), 5, 1},
                                             {ZipFile::fnvHash64("b", 1), 1, 0}};
  std::sort(targets.begin(), targets.end(), [](const auto& a, const auto& b) { return a.hash < b.hash; });
  std::deque<uint32_t> sizes = {99, 98};
  EXPECT_EQ(zip.fillUncompressedSizes(targets, sizes), 2);
  EXPECT_EQ(sizes[0], 2U);
  EXPECT_EQ(sizes[1], 7U);
  std::vector<std::string> names;
  ASSERT_TRUE(zip.enumerateFilePaths([&](std::string_view name) { names.emplace_back(name); }));
  EXPECT_EQ(names, (std::vector<std::string>{"title", "b"}));
}

TEST_F(ZipFileTest, RejectsArchivesWithoutAnEndOfCentralDirectoryRecord) {
  Storage.setFile(path, std::vector<uint8_t>(64, 0));
  ZipFile zip(path);
  size_t size = 0;
  EXPECT_FALSE(zip.getInflatedFileSize("anything", &size));

  Storage.setFile(path, std::vector<uint8_t>(8, 'P'));
  ZipFile tiny(path);
  EXPECT_FALSE(tiny.getInflatedFileSize("anything", &size));
}

TEST_F(ZipFileTest, FindsTheEndOfCentralDirectoryRecordBehindAnyCommentLength) {
  // Keep the recovered 4 KiB cases and cover every possible split in the first
  // two 1 KiB scan windows. The end record itself is 22 bytes.
  std::vector<size_t> commentLengths = {0, 1002, 1003, 65535};
  for (size_t length = 1003; length <= 1024; length++) commentLengths.push_back(length);
  for (size_t length = 2005; length <= 2027; length++) commentLengths.push_back(length);
  for (size_t length = 4074; length <= 4096; length++) commentLengths.push_back(length);
  for (size_t length = 8149; length <= 8171; length++) commentLengths.push_back(length);

  ZipBuilder builder;
  builder.addStored("padding.bin", std::string(10000, 'p')).addStored("chapter.xhtml", "chapter text");
  const std::vector<uint8_t> archive = builder.build();
  for (const size_t length : commentLengths) {
    SCOPED_TRACE(length);
    std::vector<uint8_t> bytes = archive;
    bytes[bytes.size() - 2] = static_cast<uint8_t>(length);
    bytes[bytes.size() - 1] = static_cast<uint8_t>(length >> 8);
    bytes.insert(bytes.end(), length, 'c');
    Storage.setFile(path, std::move(bytes));
    ZipFile zip(path);
    EXPECT_EQ(extract(zip, "chapter.xhtml"), "chapter text");
  }
}

TEST_F(ZipFileTest, IgnoresEndRecordSignaturesInsideAnArchiveComment) {
  ZipBuilder builder;
  builder.addStored("chapter.xhtml", "chapter text");
  std::vector<uint8_t> bytes = builder.build();
  std::vector<uint8_t> fakeEnd = {0x50, 0x4b, 0x05, 0x06};
  fakeEnd.resize(22);
  bytes[bytes.size() - 2] = 0x16;
  bytes[bytes.size() - 1] = 0x10;
  bytes.insert(bytes.end(), 4096, 'c');
  // Even an extra 22-byte signature at EOF cannot point back past the true record.
  bytes.insert(bytes.end(), fakeEnd.begin(), fakeEnd.end());
  Storage.setFile(path, std::move(bytes));
  ZipFile zip(path);
  EXPECT_EQ(extract(zip, "chapter.xhtml"), "chapter text");
}

TEST_F(ZipFileTest, RejectsTruncatedCommentsTrailingJunkAndInconsistentDirectoryPositions) {
  ZipBuilder builder;
  builder.addStored("chapter.xhtml", "chapter text");
  const auto archive = builder.build();
  const auto rejects = [this](std::vector<uint8_t> bytes) {
    Storage.setFile(path, std::move(bytes));
    ZipFile zip(path);
    size_t size = 0;
    EXPECT_FALSE(zip.getInflatedFileSize("chapter.xhtml", &size));
  };

  for (const size_t field : {4, 6, 8, 12, 16, 20}) {
    SCOPED_TRACE(field);
    auto bytes = archive;
    ++bytes[bytes.size() - 22 + field];
    rejects(std::move(bytes));
  }
  auto trailing = archive;
  trailing.push_back('x');
  rejects(std::move(trailing));
  auto tooLong = archive;
  tooLong.insert(tooLong.end(), 65536, 'x');
  rejects(std::move(tooLong));
}

TEST_F(ZipFileTest, ScansOnlyTheMaximumEndRecordRange) {
  constexpr size_t fileSize = 100000;
  Storage.setFile(path, std::vector<uint8_t>(fileSize, 'x'));
  HalFile::readOffsets.clear();
  ZipFile zip(path);
  size_t size = 0;
  EXPECT_FALSE(zip.getInflatedFileSize("missing", &size));
  ASSERT_FALSE(HalFile::readOffsets.empty());
  EXPECT_EQ(HalFile::readOffsets.front(), fileSize - 1024);
  EXPECT_EQ(HalFile::readOffsets.back(), fileSize - 65535 - 22);
  EXPECT_LE(HalFile::readOffsets.size(), 66u);
}

}  // namespace
