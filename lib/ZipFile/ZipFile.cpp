#include "ZipFile.h"

#include <HalStorage.h>
#include <InflateStream.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <climits>
#include <cstring>

struct ZipInflateCtx {
  HalFile* file = nullptr;
  size_t fileRemaining = 0;
  uint8_t* readBuf = nullptr;
  size_t readBufSize = 0;
};

namespace {
constexpr uint16_t ZIP_METHOD_STORED = 0;
constexpr uint16_t ZIP_METHOD_DEFLATED = 8;
// Central directory header excluding the filename, extra field, and comment.
constexpr size_t CENTRAL_HEADER_BYTES = 46;
constexpr uint32_t CENTRAL_HEADER_SIGNATURE = 0x02014b50;
constexpr size_t END_RECORD_BYTES = 22;
constexpr size_t END_SCAN_BYTES = 1024;
constexpr size_t MAX_END_RANGE = END_RECORD_BYTES + UINT16_MAX;

uint16_t readLe16(const uint8_t* bytes) {
  uint16_t value;
  // memcpy to avoid unaligned access issues
  memcpy(&value, bytes, sizeof(value));
  return value;
}

uint32_t readLe32(const uint8_t* bytes) {
  uint32_t value;
  memcpy(&value, bytes, sizeof(value));
  return value;
}

// A signature can also occur in the archive comment. For a single-disk
// ZIP32 file the directory ends here, and the declared comment ends at EOF.
ZipFile::ZipDetails parseEndRecord(const uint8_t* record, const size_t position, const size_t commentBytes) {
  if (readLe32(record) != 0x06054b50 || readLe16(record + 20) != commentBytes) return {};
  const uint16_t count = readLe16(record + 10);
  if (readLe16(record + 4) != 0 || readLe16(record + 6) != 0 || readLe16(record + 8) != count || count == UINT16_MAX) {
    return {};
  }
  const uint32_t size = readLe32(record + 12);
  const uint32_t offset = readLe32(record + 16);
  if (offset > position || size != position - offset || size > UINT32_MAX - offset ||
      count > size / CENTRAL_HEADER_BYTES || (count == 0 && position != 0)) {
    return {};
  }
  return {offset, offset + size, count, true};
}

constexpr size_t MAX_ENTRY_NAME = 255;

struct CentralEntry {
  ZipFile::FileStatSlim stat;
  uint32_t crc;
  uint32_t next;
  uint16_t nameLen;
};

// On success the file is positioned at the name. Check lengths by subtraction
// before adding them, including on 32-bit targets and when seek can pass EOF.
bool readCentralHeader(HalFile& file, uint32_t offset, uint32_t end, CentralEntry& entry) {
  uint8_t header[CENTRAL_HEADER_BYTES];
  if (offset > end || end - offset < sizeof(header) || file.read(header, sizeof(header)) != sizeof(header) ||
      readLe32(header) != CENTRAL_HEADER_SIGNATURE) {
    return false;
  }
  entry.nameLen = readLe16(header + 28);
  const uint32_t tail = entry.nameLen + readLe16(header + 30) + readLe16(header + 32);
  if (tail > end - offset - sizeof(header)) return false;

  entry.next = offset + sizeof(header) + tail;
  entry.crc = readLe32(header + 16);
  entry.stat.method = readLe16(header + 10);
  entry.stat.compressedSize = readLe32(header + 20);
  entry.stat.uncompressedSize = readLe32(header + 24);
  entry.stat.localHeaderOffset = readLe32(header + 42);
  return true;
}

// RAII zip: opens the zip if not already open, closes on destruction only if
// it performed the open.  Removes the wasOpen/close boilerplate from every method.
class ScopedOpenClose final {
 public:
  [[nodiscard]] explicit ScopedOpenClose(ZipFile& zf) : zf(zf), needsClose(!zf.isOpen()) {
    if (needsClose) ok = zf.open();
  }
  ~ScopedOpenClose() {
    if (needsClose && ok) zf.close();
  }
  ScopedOpenClose(const ScopedOpenClose&) = delete;
  ScopedOpenClose& operator=(const ScopedOpenClose&) = delete;
  ScopedOpenClose(ScopedOpenClose&&) = delete;
  ScopedOpenClose& operator=(ScopedOpenClose&&) = delete;
  explicit operator bool() const { return ok || !needsClose; }

 private:
  ZipFile& zf;
  bool needsClose = false;
  bool ok = true;  // true when zip was already open (no open() call needed)
};

size_t zipFillCallback(void* vctx, const uint8_t** data) {
  auto* ctx = static_cast<ZipInflateCtx*>(vctx);
  if (ctx->fileRemaining == 0) return 0;

  const size_t toRead = ctx->fileRemaining < ctx->readBufSize ? ctx->fileRemaining : ctx->readBufSize;
  const int result = ctx->file->read(ctx->readBuf, toRead);
  // HalFile::read() returns a negative int on error. Treat it as end-of-stream
  // rather than letting the negative-to-size_t conversion underflow fileRemaining
  // and report a huge bytesRead, which would have the inflate library read past
  // the end of readBuf.
  if (result < 0) {
    LOG_ERR("ZIP", "Failed to read compressed data: %d", result);
    return 0;
  }
  const size_t bytesRead = static_cast<size_t>(result);
  ctx->fileRemaining -= bytesRead;

  *data = ctx->readBuf;
  return bytesRead;
}
}  // namespace

bool ZipFile::scanDirectory(EntryVisitor visit, void* context) {
  const ScopedOpenClose zip{*this};
  if (!zip || !loadZipDetails()) return false;

  uint32_t offset = zipDetails.centralDirOffset;
  if (!file.seek(offset)) return false;
  // Bulk callbacks need a contiguous path. Reuse one buffer for the scan
  // instead of holding a 256-byte array on the reader task's stack.
  auto name = makeUniqueNoThrow<char[]>(MAX_ENTRY_NAME + 1);
  if (!name) {
    LOG_ERR("ZIP", "Failed to allocate directory name buffer");
    return false;
  }
  for (uint16_t i = 0; i < zipDetails.totalEntries; ++i) {
    CentralEntry entry;
    if (!readCentralHeader(file, offset, zipDetails.centralDirEnd, entry)) {
      LOG_ERR("ZIP", "Invalid directory entry at %lu", static_cast<unsigned long>(offset));
      return false;
    }
    if (entry.nameLen <= MAX_ENTRY_NAME) {
      if (file.read(name.get(), entry.nameLen) != entry.nameLen || memchr(name.get(), 0, entry.nameLen)) {
        LOG_ERR("ZIP", "Invalid directory entry name");
        return false;
      }
      name[entry.nameLen] = '\0';
      if (!visit(context, {name.get(), entry.nameLen}, entry.crc, entry.stat)) return true;
    }
    offset = entry.next;
    if (!file.seek(offset)) return false;
  }
  return true;
}

bool ZipFile::loadAllFileStatSlims() {
  fileStatSlimCache.clear();
  const bool loaded = scanDirectory([this](std::string_view name, uint32_t, const FileStatSlim& stat) {
    fileStatSlimCache.emplace(name, stat);
    return true;
  });
  if (!loaded) {
    fileStatSlimCache.clear();
    return false;
  }
  lastCentralDirPos = zipDetails.centralDirOffset;
  lastCentralDirPosValid = true;
  return true;
}

bool ZipFile::loadFileStatSlim(const char* filename, FileStatSlim* fileStat) {
  if (!fileStatSlimCache.empty()) {
    const auto it = fileStatSlimCache.find(filename);
    if (it != fileStatSlimCache.end()) {
      *fileStat = it->second;
      return true;
    }
    return false;
  }

  if (lastLookupValid && lastLookupName == filename) {
    *fileStat = lastLookup;
    return true;
  }

  const ScopedOpenClose zip{*this};
  if (!zip) return false;

  if (!loadZipDetails()) return false;

  const size_t targetLen = strlen(filename);
  if (targetLen > MAX_ENTRY_NAME) return false;
  const uint32_t startPos = lastCentralDirPosValid ? lastCentralDirPos : zipDetails.centralDirOffset;
  uint32_t entryStart = startPos;
  bool wrapped = false;
  while (true) {
    if (entryStart == zipDetails.centralDirEnd) {
      if (wrapped || startPos == zipDetails.centralDirOffset) break;
      entryStart = zipDetails.centralDirOffset;
      wrapped = true;
    }
    if (wrapped && entryStart >= startPos) break;
    CentralEntry entry;
    if (!file.seek(entryStart) || !readCentralHeader(file, entryStart, zipDetails.centralDirEnd, entry)) return false;

    // Compare in chunks to keep single-entry lookups allocation-free.
    if (entry.nameLen == targetLen) {
      char chunk[96];
      size_t matched = 0;
      while (matched < targetLen) {
        const size_t length = std::min(sizeof(chunk), targetLen - matched);
        if (file.read(chunk, length) != static_cast<int>(length)) return false;
        if (memcmp(chunk, filename + matched, length) != 0) break;
        matched += length;
      }
      if (matched == targetLen) {
        *fileStat = entry.stat;
        lastCentralDirPos = entry.next;
        lastCentralDirPosValid = true;
        lastLookupName.assign(filename, targetLen);
        lastLookup = *fileStat;
        lastLookupValid = true;
        return true;
      }
    }
    entryStart = entry.next;
  }
  return false;
}

long ZipFile::getDataOffset(const FileStatSlim& fileStat) {
  const ScopedOpenClose zip{*this};
  if (!zip) return -1;

  constexpr auto localHeaderSize = 30;

  uint8_t pLocalHeader[localHeaderSize];
  const uint64_t fileOffset = fileStat.localHeaderOffset;

  if (!file.seek(fileOffset) || file.read(pLocalHeader, localHeaderSize) != localHeaderSize) {
    LOG_ERR("ZIP", "Something went wrong reading the local header");
    return -1;
  }

  if (readLe32(pLocalHeader) != 0x04034b50 || readLe16(pLocalHeader + 8) != fileStat.method) {
    LOG_ERR("ZIP", "Not a valid zip file header");
    return -1;
  }

  const uint64_t offset = fileOffset + localHeaderSize + readLe16(pLocalHeader + 26) + readLe16(pLocalHeader + 28);
  if (offset > LONG_MAX || offset + fileStat.compressedSize > zipDetails.centralDirOffset ||
      (fileStat.method == ZIP_METHOD_STORED && fileStat.compressedSize != fileStat.uncompressedSize)) {
    LOG_ERR("ZIP", "Invalid local data range");
    return -1;
  }
  return static_cast<long>(offset);
}

bool ZipFile::loadZipDetails() {
  if (zipDetails.isSet) {
    return true;
  }

  const ScopedOpenClose zip{*this};
  if (!zip) return false;

  const size_t fileSize = file.size();
  if (fileSize < END_RECORD_BYTES) {
    LOG_ERR("ZIP", "File too small to be a valid zip");
    return false;
  }

  const size_t first = fileSize - std::min(fileSize, MAX_END_RANGE);
  auto buffer = makeUniqueNoThrow<uint8_t[]>(std::min(fileSize, END_SCAN_BYTES));
  if (!buffer) {
    LOG_ERR("ZIP", "Failed to allocate memory for EOCD scan buffer");
    return false;
  }

  size_t end = fileSize;
  while (true) {
    const size_t length = std::min(end - first, END_SCAN_BYTES);
    const size_t start = end - length;
    if (!file.seek(start) || file.read(buffer.get(), length) != static_cast<int>(length)) {
      LOG_ERR("ZIP", "Failed to read end of directory");
      return false;
    }
    for (size_t i = length - END_RECORD_BYTES + 1; i > 0; --i) {
      const uint8_t* record = buffer.get() + i - 1;
      if (*record != 0x50) continue;
      const size_t position = start + i - 1;
      zipDetails = parseEndRecord(record, position, fileSize - position - END_RECORD_BYTES);
      if (zipDetails.isSet) return true;
    }
    if (start == first) break;
    // Overlap by 21 bytes so every possible record start is examined once.
    end = start + END_RECORD_BYTES - 1;
  }
  LOG_ERR("ZIP", "Missing or invalid end of directory");
  return false;
}

bool ZipFile::open() {
  if (!Storage.openFileForRead("ZIP", filePath, file)) {
    return false;
  }
  return true;
}

bool ZipFile::close() {
  if (file) {
    // Explicit close() required: member variable persists beyond function scope
    file.close();
  }
  lastCentralDirPos = 0;
  lastCentralDirPosValid = false;
  // the archive may change before the next open
  lastLookupValid = false;
  return true;
}

bool ZipFile::getInflatedFileSize(const char* filename, size_t* size) {
  FileStatSlim fileStat = {};
  if (!loadFileStatSlim(filename, &fileStat)) {
    return false;
  }

  *size = static_cast<size_t>(fileStat.uncompressedSize);
  return true;
}

int ZipFile::fillUncompressedSizes(std::deque<SizeTarget>& targets, std::deque<uint32_t>& sizes) {
  if (targets.empty()) {
    return 0;
  }

  int matched = 0;
  const int targetCount = static_cast<int>(targets.size());
  // Preserve the successfully matched prefix on an I/O failure. The caller
  // falls back to individual lookups for the remaining spine entries.
  scanDirectory([&](std::string_view name, uint32_t, const FileStatSlim& stat) {
    const SizeTarget key = {fnvHash64(name.data(), name.size()), static_cast<uint16_t>(name.size()), 0};
    auto it = std::lower_bound(targets.begin(), targets.end(), key, [](const SizeTarget& a, const SizeTarget& b) {
      return a.hash < b.hash || (a.hash == b.hash && a.len < b.len);
    });
    while (it != targets.end() && it->hash == key.hash && it->len == key.len) {
      if (it->index < sizes.size()) {
        sizes[it->index] = stat.uncompressedSize;
        ++matched;
      }
      ++it;
    }
    return matched < targetCount;
  });
  return matched;
}

uint8_t* ZipFile::readFileToMemory(const char* filename, size_t* size, const bool trailingNullByte) {
  const ScopedOpenClose zip{*this};
  if (!zip) return nullptr;

  FileStatSlim fileStat = {};
  if (!loadFileStatSlim(filename, &fileStat)) return nullptr;

  const long fileOffset = getDataOffset(fileStat);
  if (fileOffset < 0) return nullptr;

  if (!file.seek(fileOffset)) return nullptr;

  const auto deflatedDataSize = fileStat.compressedSize;
  const auto inflatedDataSize = fileStat.uncompressedSize;
  if (trailingNullByte && inflatedDataSize == UINT32_MAX) return nullptr;
  const size_t dataSize = trailingNullByte ? inflatedDataSize + 1 : inflatedDataSize;
  const auto data = static_cast<uint8_t*>(malloc(dataSize));
  if (data == nullptr) {
    LOG_ERR("ZIP", "Failed to allocate memory for output buffer (%zu bytes)", dataSize);
    return nullptr;
  }

  if (fileStat.method == ZIP_METHOD_STORED) {
    // no deflation, just read content
    const size_t dataRead = file.read(data, inflatedDataSize);

    if (dataRead != inflatedDataSize) {
      LOG_ERR("ZIP", "Failed to read data");
      free(data);
      return nullptr;
    }

    // Continue out of block with data set
  } else if (fileStat.method == ZIP_METHOD_DEFLATED) {
    auto* fileReadBuffer = static_cast<uint8_t*>(malloc(1024));
    if (!fileReadBuffer) {
      LOG_ERR("ZIP", "Failed to allocate memory for zip file read buffer");
      free(data);
      return nullptr;
    }

    ZipInflateCtx ctx;
    ctx.file = &file;
    ctx.fileRemaining = deflatedDataSize;
    ctx.readBuf = fileReadBuffer;
    ctx.readBufSize = 1024;

    // One-shot mode: `data` holds the entire output, so back-references
    // resolve inside it and no 32KB window is allocated.
    InflateStream inflate;
    if (!inflate.init(false)) {
      LOG_ERR("ZIP", "Failed to init inflate stream for %s", filename);
      free(fileReadBuffer);
      free(data);
      return nullptr;
    }
    inflate.setFill(zipFillCallback, &ctx);

    if (!inflate.read(data, inflatedDataSize)) {
      LOG_ERR("ZIP", "Failed to inflate file");
      free(fileReadBuffer);
      free(data);
      return nullptr;
    }
    free(fileReadBuffer);

    // Continue out of block with data set
  } else {
    LOG_ERR("ZIP", "Unsupported compression method");
    free(data);
    return nullptr;
  }

  if (trailingNullByte) data[inflatedDataSize] = '\0';
  if (size) *size = inflatedDataSize;
  return data;
}

bool ZipFile::readFileToStream(const char* filename, Print& out, const size_t chunkSize, const bool allowEarlyStop,
                               const size_t singlePassLimit) {
  lastStreamError_ = StreamError::None;
  const ScopedOpenClose zip{*this};
  if (!zip) return streamFailed(StreamError::Open);

  FileStatSlim fileStat = {};
  if (!loadFileStatSlim(filename, &fileStat)) return streamFailed(StreamError::Entry);

  const long fileOffset = getDataOffset(fileStat);
  if (fileOffset < 0) return streamFailed(StreamError::Entry);

  if (!file.seek(fileOffset)) return streamFailed(StreamError::Read);
  const auto deflatedDataSize = fileStat.compressedSize;
  const auto inflatedDataSize = fileStat.uncompressedSize;

  if (fileStat.method == ZIP_METHOD_STORED) {
    // no deflation, just read content
    const auto buffer = static_cast<uint8_t*>(malloc(chunkSize));
    if (!buffer) {
      LOG_ERR("ZIP", "Failed to allocate memory for buffer");
      return streamFailed(StreamError::ReadBuffer);
    }

    size_t remaining = inflatedDataSize;
    while (remaining > 0) {
      const int readResult = file.read(buffer, remaining < chunkSize ? remaining : chunkSize);
      if (readResult <= 0) {  // read() returns -1 on an SD error
        LOG_ERR("ZIP", "Could not read more bytes");
        free(buffer);
        return streamFailed(StreamError::Read);
      }
      const auto dataRead = static_cast<size_t>(readResult);

      if (out.write(buffer, dataRead) != dataRead) {
        free(buffer);
        if (allowEarlyStop) return true;
        return streamFailed(StreamError::Write);
      }
      remaining -= dataRead;
    }

    free(buffer);
    return true;
  }

  if (fileStat.method == ZIP_METHOD_DEFLATED) {
    auto* fileReadBuffer = static_cast<uint8_t*>(malloc(chunkSize));
    if (!fileReadBuffer) {
      LOG_ERR("ZIP", "Failed to allocate memory for zip file read buffer");
      return streamFailed(StreamError::ReadBuffer);
    }

    // Chapter extraction can use the complete destination as the DEFLATE
    // dictionary. Keep input reads bounded independently of that destination.
    size_t outputSize = chunkSize;
    if (inflatedDataSize >= chunkSize && inflatedDataSize < singlePassLimit) {
      outputSize = static_cast<size_t>(inflatedDataSize) + 1;  // room to consume the end marker
    }
    auto* outputBuffer = static_cast<uint8_t*>(malloc(outputSize));
    if (!outputBuffer && outputSize != chunkSize) {
      outputSize = chunkSize;  // the streaming ring may fit in a borrowed framebuffer
      outputBuffer = static_cast<uint8_t*>(malloc(outputSize));
    }
    if (!outputBuffer) {
      LOG_ERR("ZIP", "Failed to allocate memory for output buffer");
      free(fileReadBuffer);
      return streamFailed(StreamError::OutputBuffer);
    }

    ZipInflateCtx ctx;
    ctx.file = &file;
    ctx.fileRemaining = deflatedDataSize;
    ctx.readBuf = fileReadBuffer;
    ctx.readBufSize = chunkSize;

    // A small entry fits entirely in the existing output chunk. Keep one byte
    // of slack for the end marker; exact-sized and larger entries still need
    // the streaming ring because their destination buffer is reused.
    const bool streaming = static_cast<size_t>(inflatedDataSize) >= outputSize;
    InflateStream inflate;
    if (!inflate.init(streaming)) {
      LOG_ERR("ZIP", "Failed to init inflate stream for %s", filename);
      free(outputBuffer);
      free(fileReadBuffer);
      return streamFailed(StreamError::Window);
    }
    inflate.setFill(zipFillCallback, &ctx);

    bool success = false;
    StreamError error = StreamError::Inflate;
    size_t totalProduced = 0;

    while (true) {
      size_t produced;
      const InflateStream::Status status = inflate.readAtMost(outputBuffer, outputSize, &produced);

      // Non-wrapping output must never reuse the buffer start for another call.
      // Validate the whole small entry before a header probe can short-write:
      // malformed/truncated input is not a successful early stop.
      if (!streaming && (status != InflateStream::Status::Done || produced != static_cast<size_t>(inflatedDataSize))) {
        LOG_ERR("ZIP", "Small entry did not finish at its declared size");
        break;
      }

      totalProduced += produced;
      if (totalProduced > static_cast<size_t>(inflatedDataSize)) {
        LOG_ERR("ZIP", "Decompressed size exceeds expected (%zu > %zu)", totalProduced,
                static_cast<size_t>(inflatedDataSize));
        break;
      }

      if (produced > 0) {
        if (out.write(outputBuffer, produced) != produced) {
          if (allowEarlyStop) {
            success = true;  // sink has what it needs
          } else {
            LOG_ERR("ZIP", "Failed to write all output bytes to stream");
            error = StreamError::Write;
          }
          break;
        }
      }

      if (status == InflateStream::Status::Done) {
        if (totalProduced != static_cast<size_t>(inflatedDataSize)) {
          LOG_ERR("ZIP", "Decompressed size mismatch (expected %zu, got %zu)", static_cast<size_t>(inflatedDataSize),
                  totalProduced);
          break;
        }
        LOG_DBG("ZIP", "Decompressed %d bytes into %d bytes", deflatedDataSize, inflatedDataSize);
        success = true;
        break;
      }

      if (status == InflateStream::Status::Error) {
        LOG_ERR("ZIP", "Decompression failed");
        break;
      }
      // InflateStream::Status::Ok: output buffer full, continue
    }

    free(outputBuffer);
    free(fileReadBuffer);
    // The inflater destructor releases its state and optional streaming ring.
    if (!success) return streamFailed(error);
    return true;
  }

  LOG_ERR("ZIP", "Unsupported compression method");
  return streamFailed(StreamError::Method);
}
