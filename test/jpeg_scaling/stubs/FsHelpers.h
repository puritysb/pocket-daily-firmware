#pragma once
#include <string_view>
namespace FsHelpers {
inline bool hasJpgExtension(std::string_view name) { return name.ends_with(".jpg") || name.ends_with(".jpeg"); }
}  // namespace FsHelpers
