#pragma once
#include <string_view>

namespace FsHelpers {
inline bool hasEpubExtension(std::string_view name) { return name.ends_with(".epub"); }
inline bool hasXtcExtension(std::string_view name) { return name.ends_with(".xtc"); }
inline bool hasTxtExtension(std::string_view name) { return name.ends_with(".txt"); }
inline bool hasMarkdownExtension(std::string_view name) { return name.ends_with(".md"); }
}  // namespace FsHelpers
