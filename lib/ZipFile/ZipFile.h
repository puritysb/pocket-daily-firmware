#pragma once
#include <HalStorage.h>

#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>

class ZipFile {
 public:
  struct FileStatSlim {
    uint16_t method;             // Compression method
    uint32_t compressedSize;     // Compressed size
    uint32_t uncompressedSize;   // Uncompressed size
    uint32_t localHeaderOffset;  // Offset of local file header
  };

  struct ZipDetails {
    uint32_t centralDirOffset;
    uint32_t centralDirEnd;
    uint16_t totalEntries;
    bool isSet;
  };

  // Target for batch uncompressed size lookup (sorted by hash, then len)
  struct SizeTarget {
    uint64_t hash;   // FNV-1a 64-bit hash of normalized path
    uint16_t len;    // Length of path for collision reduction
    uint16_t index;  // Caller's index (e.g. spine index)
  };

  // FNV-1a 64-bit hash computed from char buffer (no std::string allocation)
  static uint64_t fnvHash64(const char* s, size_t len) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
      hash ^= static_cast<uint8_t>(s[i]);
      hash *= 1099511628211ull;
    }
    return hash;
  }

 private:
  const std::string& filePath;
  HalFile file;
  ZipDetails zipDetails{};
  std::unordered_map<std::string, FileStatSlim> fileStatSlimCache;

  // Cursor for sequential central-dir scanning optimization
  uint32_t lastCentralDirPos = 0;
  bool lastCentralDirPosValid = false;
  // Reuse the lookup when extraction follows a size query for the same entry
  // while the archive stays open
  std::string lastLookupName;
  FileStatSlim lastLookup = {};
  bool lastLookupValid = false;

  bool loadFileStatSlim(const char* filename, FileStatSlim* fileStat);
  long getDataOffset(const FileStatSlim& fileStat);
  bool loadZipDetails();

  // A full scan shares the same checked header parser as the single-entry lookup.
  // Return false from the visitor when all requested entries have been found.
  using EntryVisitor = bool (*)(void*, std::string_view, uint32_t, const FileStatSlim&);
  bool scanDirectory(EntryVisitor visit, void* context);
  template <typename Visitor>
  bool scanDirectory(Visitor visit) {
    return scanDirectory([](void* context, std::string_view name, uint32_t crc,
                            const FileStatSlim& stat) { return (*static_cast<Visitor*>(context))(name, crc, stat); },
                         &visit);
  }

 public:
  explicit ZipFile(const std::string& filePath) : filePath(filePath) {}
  ~ZipFile() = default;
  // Zip file can be opened and closed by hand in order to allow for quick calculation of inflated file size
  // It is NOT recommended to pre-open it for any kind of inflation due to memory constraints
  bool isOpen() const { return !!file; }
  bool open();
  bool close();
  bool loadAllFileStatSlims();
  // Start the next lookup at the first archive member, as a fresh open does.
  void restartMemberSearch() {
    lastCentralDirPosValid = false;
    lastLookupValid = false;
  }
  bool getInflatedFileSize(const char* filename, size_t* size);
  // Batch lookup: scan ZIP central dir once and fill sizes for matching targets.
  // targets must be sorted by (hash, len). sizes[target.index] receives uncompressedSize.
  // Returns number of targets matched.
  int fillUncompressedSizes(std::deque<SizeTarget>& targets, std::deque<uint32_t>& sizes);
  // Due to the memory required to run each of these, it is recommended to not preopen the zip file for multiple
  // These functions will open and close the zip as needed
  uint8_t* readFileToMemory(const char* filename, size_t* size = nullptr, bool trailingNullByte = false);
  // allowEarlyStop: a short write from `out` is treated as the sink asking to
  // stop (returns true) instead of a write failure — used by header probes
  // that only need the first bytes of an entry.
  bool readFileToStream(const char* filename, Print& out, size_t chunkSize, bool allowEarlyStop = false,
                        size_t singlePassLimit = 0);

  // Why the most recent readFileToStream() on any ZipFile failed (None after a success).
  // Diagnostics only: shared by every instance, so read it right after the call.
  enum class StreamError : uint8_t {
    None = 0,
    Open,          // zip could not be opened
    Entry,         // entry missing or its local header unreadable
    ReadBuffer,    // OOM: compressed read buffer
    OutputBuffer,  // OOM: inflated output buffer
    Window,        // OOM: inflater state or contiguous 32 KiB streaming ring
    Inflate,       // corrupt deflate data or size mismatch
    Read,          // SD read returned no data
    Write,         // destination accepted fewer bytes
    Method,        // unsupported compression method
  };
  static StreamError lastStreamError() { return lastStreamError_; }
#ifdef ENABLE_DEV_REMOTE_FLASH
  // A wrapper may fail before invoking ZIP (e.g. output-file open failure).
  static void clearStreamErrorForDiagnostics() { lastStreamError_ = StreamError::None; }
#endif

 private:
  inline static StreamError lastStreamError_ = StreamError::None;
  static bool streamFailed(StreamError error) {
    lastStreamError_ = error;
    return false;
  }

 public:
  template <typename F>
  bool enumerateFilePaths(F&& callback) {
    if (!fileStatSlimCache.empty()) {
      for (const auto& entry : fileStatSlimCache) {
        callback(std::string_view{entry.first});
      }
      return true;
    }

    return enumerateFileEntries([&callback](std::string_view path, uint32_t, uint32_t) { callback(path); });
  }

  // Callback receives (path, crc32, compressedSize) for each central-directory
  // entry. Always scans the central directory: the slim-stat cache does not
  // hold CRCs.
  template <typename F>
  bool enumerateFileEntries(F&& callback) {
    return scanDirectory([&callback](std::string_view name, uint32_t crc, const FileStatSlim& stat) {
      callback(name, crc, stat.compressedSize);
      return true;
    });
  }
};
