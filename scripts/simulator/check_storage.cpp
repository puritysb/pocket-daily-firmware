#include <HalStorage.h>
#include <sys/resource.h>

#include <utility>

// This process uses a fresh simulator SD root and a descriptor limit below
// the iteration count. A leaked directory must exhaust it before completion.
int main() {
  rlimit limit{};
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return 1;
  if (limit.rlim_cur > 32) {
    limit.rlim_cur = 32;
    if (setrlimit(RLIMIT_NOFILE, &limit) != 0) return 2;
  }
  if (!Storage.begin() || !Storage.mkdir("/books")) return 3;
  if (Storage.open("/missing-read")) return 4;
  if (Storage.open("/missing-write", O_WRONLY)) return 5;
  {
    auto file = Storage.open("/regular", O_WRONLY | O_CREAT | O_TRUNC);
    if (!file || file.write(static_cast<uint8_t>(42)) != 1) return 6;
  }
  if (Storage.open("/regular/child")) return 7;
  for (int i = 0; i < 128; ++i) {
    auto directory = Storage.open("/books");
    if (!directory.isDirectory()) return 8;
  }
  HalFile entry;
  for (int i = 0; i < 128; ++i) {
    entry = Storage.open("/books");
    if (!entry.isDirectory()) return 9;
  }
  HalFile moved = std::move(entry);
  if (entry || !moved.isDirectory() || !moved.close() || !moved.close()) return 10;
  auto file = Storage.open("/regular");
  return file && file.read() == 42 ? 0 : 11;
}
