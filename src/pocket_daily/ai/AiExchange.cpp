#include "pocket_daily/ai/AiExchange.h"

#include <cstdio>
#include <cstring>

namespace PocketDaily::Ai {
namespace {

uint64_t fnv1aUpdate(uint64_t hash, std::string_view data) {
  for (const char ch : data) {
    hash ^= static_cast<uint8_t>(ch);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string clampUtf8(std::string_view text, size_t maxBytes) {
  if (text.size() <= maxBytes) return std::string(text);
  size_t end = maxBytes;
  while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) --end;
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

void skipWs(std::string_view s, size_t& pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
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
            if (h >= '0' && h <= '9')
              cp |= static_cast<uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f')
              cp |= static_cast<uint32_t>(10 + (h - 'a'));
            else if (h >= 'A' && h <= 'F')
              cp |= static_cast<uint32_t>(10 + (h - 'A'));
            else
              return false;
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

bool parseBool(std::string_view s, size_t& pos, bool& out) {
  if (s.substr(pos, 4) == "true") {
    pos += 4;
    out = true;
    return true;
  }
  if (s.substr(pos, 5) == "false") {
    pos += 5;
    out = false;
    return true;
  }
  return false;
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

void writeLe16(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void writeLe32(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFF);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  dst[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  dst[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

}  // namespace

std::string makeRequestId(std::string_view mode, std::string_view prompt, uint32_t createdAt, uint32_t nonce) {
  uint64_t hash = 14695981039346656037ULL;
  hash = fnv1aUpdate(hash, mode);
  hash = fnv1aUpdate(hash, "|");
  hash = fnv1aUpdate(hash, prompt);
  char buf[32];
  const int n =
      snprintf(buf, sizeof(buf), "|%lu:%lu", static_cast<unsigned long>(createdAt), static_cast<unsigned long>(nonce));
  if (n > 0) hash = fnv1aUpdate(hash, std::string_view(buf, static_cast<size_t>(n)));
  char hex[17];
  snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
  return std::string(hex);
}

void writeWavHeader(uint8_t headerOut[44], uint32_t sampleRate, uint32_t pcmDataBytes) {
  const uint16_t channels = 1;
  const uint16_t bitsPerSample = 16;
  const uint32_t byteRate = sampleRate * channels * (bitsPerSample / 8);
  const uint16_t blockAlign = channels * (bitsPerSample / 8);
  const uint32_t riffSize = 36 + pcmDataBytes;

  std::memcpy(headerOut + 0, "RIFF", 4);
  writeLe32(headerOut + 4, riffSize);
  std::memcpy(headerOut + 8, "WAVE", 4);
  std::memcpy(headerOut + 12, "fmt ", 4);
  writeLe32(headerOut + 16, 16);
  writeLe16(headerOut + 20, 1);  // PCM
  writeLe16(headerOut + 22, channels);
  writeLe32(headerOut + 24, sampleRate);
  writeLe32(headerOut + 28, byteRate);
  writeLe16(headerOut + 32, blockAlign);
  writeLe16(headerOut + 34, bitsPerSample);
  std::memcpy(headerOut + 36, "data", 4);
  writeLe32(headerOut + 40, pcmDataBytes);
}

std::string formatRequestJson(const AiRequest& req) {
  std::string out;
  out.reserve(384 + req.prompt.size() + req.selectedText.size() + req.pageExcerpt.size());
  out.append("{\"id\":");
  appendJsonEscaped(out, req.id, 32);
  out.append(",\"mode\":");
  appendJsonEscaped(out, req.mode.empty() ? "general" : req.mode, 16);
  out.append(",\"prompt\":");
  appendJsonEscaped(out, req.prompt, AiRequest::MAX_PROMPT_BYTES);
  out.append(req.hasAudio ? ",\"hasAudio\":true" : ",\"hasAudio\":false");
  char nums[128];
  snprintf(nums, sizeof(nums), ",\"audioBytes\":%lu,\"spine\":%u,\"page\":%u,\"percent\":%u,\"createdAt\":%lu",
           static_cast<unsigned long>(req.audioBytes), static_cast<unsigned>(req.spineIndex),
           static_cast<unsigned>(req.page), static_cast<unsigned>(req.percent),
           static_cast<unsigned long>(req.createdAt));
  out.append(nums);
  if (!req.bookPath.empty()) {
    out.append(",\"bookPath\":");
    appendJsonEscaped(out, req.bookPath, AiRequest::MAX_FIELD_BYTES);
  }
  if (!req.bookDigest.empty()) {
    out.append(",\"bookDigest\":");
    appendJsonEscaped(out, req.bookDigest, 64);
  }
  if (!req.bookTitle.empty()) {
    out.append(",\"bookTitle\":");
    appendJsonEscaped(out, req.bookTitle, AiRequest::MAX_FIELD_BYTES);
  }
  if (!req.bookAuthor.empty()) {
    out.append(",\"bookAuthor\":");
    appendJsonEscaped(out, req.bookAuthor, AiRequest::MAX_FIELD_BYTES);
  }
  if (!req.xpointer.empty()) {
    out.append(",\"xpointer\":");
    appendJsonEscaped(out, req.xpointer, AiRequest::MAX_FIELD_BYTES);
  }
  if (!req.selectedText.empty()) {
    out.append(",\"selectedText\":");
    appendJsonEscaped(out, req.selectedText, AiRequest::MAX_EXCERPT_BYTES);
  }
  if (!req.pageExcerpt.empty()) {
    out.append(",\"pageExcerpt\":");
    appendJsonEscaped(out, req.pageExcerpt, AiRequest::MAX_EXCERPT_BYTES);
  }
  out.push_back('}');
  return out;
}

bool parseRequestJson(std::string_view json, AiRequest& out) {
  out = AiRequest{};
  size_t pos = 0;
  skipWs(json, pos);
  if (pos >= json.size() || json[pos] != '{') return false;
  ++pos;
  while (pos < json.size()) {
    skipWs(json, pos);
    if (pos >= json.size()) return false;
    if (json[pos] == '}') {
      ++pos;
      break;
    }
    std::string key;
    if (!parseJsonString(json, pos, key)) return false;
    skipWs(json, pos);
    if (pos >= json.size() || json[pos] != ':') return false;
    ++pos;
    skipWs(json, pos);

    if (key == "id") {
      if (!parseJsonString(json, pos, out.id)) return false;
    } else if (key == "mode") {
      if (!parseJsonString(json, pos, out.mode)) return false;
    } else if (key == "prompt") {
      if (!parseJsonString(json, pos, out.prompt)) return false;
    } else if (key == "hasAudio") {
      if (!parseBool(json, pos, out.hasAudio)) return false;
    } else if (key == "audioBytes") {
      if (!parseUint32(json, pos, out.audioBytes)) return false;
    } else if (key == "bookPath") {
      if (!parseJsonString(json, pos, out.bookPath)) return false;
    } else if (key == "bookDigest") {
      if (!parseJsonString(json, pos, out.bookDigest)) return false;
    } else if (key == "bookTitle") {
      if (!parseJsonString(json, pos, out.bookTitle)) return false;
    } else if (key == "bookAuthor") {
      if (!parseJsonString(json, pos, out.bookAuthor)) return false;
    } else if (key == "xpointer") {
      if (!parseJsonString(json, pos, out.xpointer)) return false;
    } else if (key == "selectedText") {
      if (!parseJsonString(json, pos, out.selectedText)) return false;
    } else if (key == "pageExcerpt") {
      if (!parseJsonString(json, pos, out.pageExcerpt)) return false;
    } else if (key == "spine") {
      uint32_t v = 0;
      if (!parseUint32(json, pos, v) || v > UINT16_MAX) return false;
      out.spineIndex = static_cast<uint16_t>(v);
    } else if (key == "page") {
      uint32_t v = 0;
      if (!parseUint32(json, pos, v) || v > UINT16_MAX) return false;
      out.page = static_cast<uint16_t>(v);
    } else if (key == "percent") {
      uint32_t v = 0;
      if (!parseUint32(json, pos, v) || v > 100) return false;
      out.percent = static_cast<uint8_t>(v);
    } else if (key == "createdAt") {
      if (!parseUint32(json, pos, out.createdAt)) return false;
    } else {
      if (!skipUnknownValue(json, pos)) return false;
    }

    skipWs(json, pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
    } else if (pos < json.size() && json[pos] == '}') {
      ++pos;
      break;
    } else {
      return false;
    }
  }
  return !out.id.empty() && (!out.prompt.empty() || out.hasAudio);
}

std::string formatAnswerJson(const AiAnswer& ans) {
  std::string out;
  out.reserve(256 + ans.question.size() + ans.answer.size());
  out.append("{\"id\":");
  appendJsonEscaped(out, ans.id, 32);
  out.append(",\"question\":");
  appendJsonEscaped(out, ans.question, AiRequest::MAX_PROMPT_BYTES);
  out.append(",\"answer\":");
  appendJsonEscaped(out, ans.answer, AiAnswer::MAX_ANSWER_BYTES);
  if (!ans.model.empty()) {
    out.append(",\"model\":");
    appendJsonEscaped(out, ans.model, 64);
  }
  char tail[48];
  snprintf(tail, sizeof(tail), ",\"answeredAt\":%lu}", static_cast<unsigned long>(ans.answeredAt));
  out.append(tail);
  return out;
}

bool parseAnswerJson(std::string_view json, AiAnswer& out) {
  out = AiAnswer{};
  size_t pos = 0;
  skipWs(json, pos);
  if (pos >= json.size() || json[pos] != '{') return false;
  ++pos;
  while (pos < json.size()) {
    skipWs(json, pos);
    if (pos >= json.size()) return false;
    if (json[pos] == '}') {
      ++pos;
      break;
    }
    std::string key;
    if (!parseJsonString(json, pos, key)) return false;
    skipWs(json, pos);
    if (pos >= json.size() || json[pos] != ':') return false;
    ++pos;
    skipWs(json, pos);

    if (key == "id") {
      if (!parseJsonString(json, pos, out.id)) return false;
    } else if (key == "question") {
      if (!parseJsonString(json, pos, out.question)) return false;
    } else if (key == "answer") {
      if (!parseJsonString(json, pos, out.answer)) return false;
    } else if (key == "model") {
      if (!parseJsonString(json, pos, out.model)) return false;
    } else if (key == "answeredAt") {
      if (!parseUint32(json, pos, out.answeredAt)) return false;
    } else {
      if (!skipUnknownValue(json, pos)) return false;
    }

    skipWs(json, pos);
    if (pos < json.size() && json[pos] == ',') {
      ++pos;
    } else if (pos < json.size() && json[pos] == '}') {
      ++pos;
      break;
    } else {
      return false;
    }
  }
  return !out.id.empty() && !out.answer.empty();
}

}  // namespace PocketDaily::Ai
