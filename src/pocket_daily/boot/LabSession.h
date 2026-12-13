#pragma once
#ifdef POCKET_READER_LAB
#include <string_view>
class EpubReaderActivity;
namespace PocketDaily::LabSession {
const char* result();
bool start();
void observe(EpubReaderActivity& reader, std::string_view path);
void loop();
}  // namespace PocketDaily::LabSession
#endif
