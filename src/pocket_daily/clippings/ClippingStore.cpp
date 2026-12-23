#include "ClippingStore.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>

namespace ClippingStore {
namespace {

uint64_t fnv1aUpdate(uint64_t hash, std::string_view data) {
  for (const char ch : data) {
    hash ^= static_cast<uint8_t>(ch);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string clampUtf8(std::string_view text, size_t maxBytes) {
  if (text.size() <= maxBytes) {
    return std::string(text);
  }
  size_t end = maxBytes;
  while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string(text.substr(0, end));
}

void appendJsonEscaped(std::string& out, std::string_view value, size_t maxBytes) {
  const std::string clamped = clampUtf8(value, maxBytes);
  out.push_back('"');
  for (const unsigned char ch : clamped) {
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (ch < 0x20) {
          char buf[7];
          snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
          out.append(buf);
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out.push_back('"');
}

bool isClosingPunct(std::string_view token) {
  if (token.empty()) return false;
  if (token.size() == 1) {
    switch (token[0]) {
      case '.':
      case ',':
      case ';':
      case ':':
      case '!':
      case '?':
      case ')':
      case ']':
      case '}':
        return true;
      default:
        return false;
    }
  }
  return false;
}

bool endsWithOpeningPunct(std::string_view s) {
  if (s.empty()) return false;
  const char c = s.back();
  return c == '(' || c == '[' || c == '{';
}

void skipWs(std::string_view s, size_t& pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
    ++pos;
  }
}

bool parseJsonString(std::string_view s, size_t& pos, std::string& out) {
  out.clear();
  if (pos >= s.size() || s[pos] != '"') return false;
  ++pos;
  while (pos < s.size()) {
    const char ch = s[pos++];
    if (ch == '"') return true;
    if (ch == '\\') {
      if (pos >= s.size()) return false;
      const char esc = s[pos++];
      switch (esc) {
        case '"':
        case '\\':
        case '/':
          out.push_back(esc);
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          if (pos + 4 > s.size()) return false;
          uint32_t cp = 0;
          for (int i = 0; i < 4; ++i) {
            const char h = s[pos++];
            cp <<= 4;
            if (h >= '0' && h <= '9') {
              cp |= static_cast<uint32_t>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
              cp |= static_cast<uint32_t>(10 + (h - 'a'));
            } else if (h >= 'A' && h <= 'F') {
              cp |= static_cast<uint32_t>(10 + (h - 'A'));
            } else {
              return false;
            }
          }
          if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
          } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          break;
        }
        default:
          return false;
      }
    } else {
      out.push_back(ch);
    }
  }
  return false;
}

bool parseUint32(std::string_view s, size_t& pos, uint32_t& out) {
  if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
  uint64_t val = 0;
  while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
    val = val * 10 + static_cast<uint64_t>(s[pos] - '0');
    if (val > UINT32_MAX) return false;
    ++pos;
  }
  out = static_cast<uint32_t>(val);
  return true;
}

bool skipUnknownValue(std::string_view s, size_t& pos) {
  skipWs(s, pos);
  if (pos >= s.size()) return false;
  if (s[pos] == '"') {
    std::string dummy;
    return parseJsonString(s, pos, dummy);
  }
  if (s[pos] == '{' || s[pos] == '[') {
    const char open = s[pos];
    const char close = (open == '{') ? '}' : ']';
    int depth = 1;
    ++pos;
    while (pos < s.size() && depth > 0) {
      if (s[pos] == '"') {
        std::string dummy;
        if (!parseJsonString(s, pos, dummy)) return false;
        continue;
      }
      if (s[pos] == open)
        ++depth;
      else if (s[pos] == close)
        --depth;
      ++pos;
    }
    return depth == 0;
  }
  while (pos < s.size() && s[pos] != ',' && s[pos] != '}' && s[pos] != ' ' && s[pos] != '\t' && s[pos] != '\r' &&
         s[pos] != '\n') {
    ++pos;
  }
  return true;
}

}  // namespace

// The reader stores "foo—bar" as "foo—" and "bar". A dash that was spaced in the book is a
// token of its own, so only a dash glued to a word joins the next one.
static bool endsWithGluedDash(const std::string_view word) {
  if (word.size() <= 3) return false;
  const std::string_view last = word.substr(word.size() - 3);
  return last == "\xE2\x80\x92" || last == "\xE2\x80\x93" || last == "\xE2\x80\x94" || last == "\xE2\x80\x95" ||
         last == "\xE2\xB8\xBA" || last == "\xE2\xB8\xBB";
}

std::string makeId(std::string_view bookDigest, std::string_view bookPath, uint16_t spineIndex, uint16_t page,
                   std::string_view text) {
  uint64_t hash = 14695981039346656037ULL;
  hash = fnv1aUpdate(hash, bookDigest.empty() ? bookPath : bookDigest);
  hash = fnv1aUpdate(hash, "|");
  char loc[24];
  const int n = snprintf(loc, sizeof(loc), "%u:%u|", static_cast<unsigned>(spineIndex), static_cast<unsigned>(page));
  if (n > 0) {
    hash = fnv1aUpdate(hash, std::string_view(loc, static_cast<size_t>(n)));
  }
  hash = fnv1aUpdate(hash, text);
  char hex[17];
  snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
  return std::string(hex);
}

std::string joinWords(const std::vector<std::string_view>& words, size_t maxBytes) {
  std::string out;
  const size_t reserveBytes =
      std::accumulate(words.begin(), words.end(), size_t{0},
                      [](size_t bytes, std::string_view word) { return bytes + word.size() + 1; });
  out.reserve(reserveBytes < maxBytes ? reserveBytes : maxBytes);

  bool glued = false;
  for (const auto w : words) {
    if (w.empty()) continue;
    const bool needSpace = !out.empty() && !glued && !isClosingPunct(w) && !endsWithOpeningPunct(out);
    if (out.size() + (needSpace ? 1 : 0) + w.size() > maxBytes) {
      if (needSpace && out.size() + 1 < maxBytes) {
        out.push_back(' ');
      }
      const size_t remaining = maxBytes > out.size() ? maxBytes - out.size() : 0;
      out.append(clampUtf8(w, remaining));
      break;
    }
    if (needSpace) out.push_back(' ');
    out.append(w.data(), w.size());
    glued = endsWithGluedDash(w);
  }
  return out;
}

std::string formatJsonLine(const ClippingEntry& entry) {
  std::string out;
  out.reserve(256 + entry.text.size());
  out.append("{\"id\":");
  appendJsonEscaped(out, entry.id, 32);
  out.append(",\"book\":");
  appendJsonEscaped(out, entry.bookPath, ClippingEntry::MAX_FIELD_BYTES);
  if (!entry.bookDigest.empty()) {
    out.append(",\"digest\":");
    appendJsonEscaped(out, entry.bookDigest, 64);
  }
  if (!entry.bookTitle.empty()) {
    out.append(",\"title\":");
    appendJsonEscaped(out, entry.bookTitle, ClippingEntry::MAX_FIELD_BYTES);
  }
  if (!entry.bookAuthor.empty()) {
    out.append(",\"author\":");
    appendJsonEscaped(out, entry.bookAuthor, ClippingEntry::MAX_FIELD_BYTES);
  }
  out.append(",\"text\":");
  appendJsonEscaped(out, entry.text, ClippingEntry::MAX_TEXT_BYTES);
  if (!entry.xpointer.empty()) {
    out.append(",\"xpointer\":");
    appendJsonEscaped(out, entry.xpointer, ClippingEntry::MAX_FIELD_BYTES);
  }
  char tail[96];
  snprintf(tail, sizeof(tail), ",\"spine\":%u,\"page\":%u,\"percent\":%u,\"createdAt\":%lu}",
           static_cast<unsigned>(entry.spineIndex), static_cast<unsigned>(entry.page),
           static_cast<unsigned>(entry.percent), static_cast<unsigned long>(entry.createdAt));
  out.append(tail);
  return out;
}

bool parseJsonLine(std::string_view line, ClippingEntry& out) {
  out = ClippingEntry{};
  size_t pos = 0;
  skipWs(line, pos);
  if (pos >= line.size() || line[pos] != '{') return false;
  ++pos;

  while (true) {
    skipWs(line, pos);
    std::string key;
    if (!parseJsonString(line, pos, key)) return false;
    skipWs(line, pos);
    if (pos >= line.size() || line[pos] != ':') return false;
    ++pos;
    skipWs(line, pos);

    if (key == "id") {
      if (!parseJsonString(line, pos, out.id)) return false;
    } else if (key == "book") {
      if (!parseJsonString(line, pos, out.bookPath)) return false;
    } else if (key == "digest") {
      if (!parseJsonString(line, pos, out.bookDigest)) return false;
    } else if (key == "title") {
      if (!parseJsonString(line, pos, out.bookTitle)) return false;
    } else if (key == "author") {
      if (!parseJsonString(line, pos, out.bookAuthor)) return false;
    } else if (key == "text") {
      if (!parseJsonString(line, pos, out.text)) return false;
    } else if (key == "xpointer") {
      if (!parseJsonString(line, pos, out.xpointer)) return false;
    } else if (key == "spine") {
      uint32_t v = 0;
      if (!parseUint32(line, pos, v) || v > UINT16_MAX) return false;
      out.spineIndex = static_cast<uint16_t>(v);
    } else if (key == "page") {
      uint32_t v = 0;
      if (!parseUint32(line, pos, v) || v > UINT16_MAX) return false;
      out.page = static_cast<uint16_t>(v);
    } else if (key == "percent") {
      uint32_t v = 0;
      if (!parseUint32(line, pos, v) || v > 100) return false;
      out.percent = static_cast<uint8_t>(v);
    } else if (key == "createdAt") {
      if (!parseUint32(line, pos, out.createdAt)) return false;
    } else {
      if (!skipUnknownValue(line, pos)) return false;
    }

    skipWs(line, pos);
    if (pos < line.size() && line[pos] == ',') {
      ++pos;
    } else if (pos < line.size() && line[pos] == '}') {
      ++pos;
      skipWs(line, pos);
      if (pos != line.size()) return false;
      break;
    } else {
      return false;
    }
  }

  if (out.text.empty()) return false;
  if (out.id.empty()) {
    out.id = makeId(out.bookDigest, out.bookPath, out.spineIndex, out.page, out.text);
  }
  return true;
}

}  // namespace ClippingStore
