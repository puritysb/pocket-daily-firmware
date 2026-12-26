#include <Logging.h>
#include <SimLog.h>

#include <barrier>
#include <cstdio>
#include <regex>
#include <thread>

// The native render and network threads can report events at the same time.
// Both the captured serial log and WAIT must see each distinct event.
int main() {
  constexpr int THREADS = 4;
  constexpr int RECORDS = 64;
  std::barrier gate(THREADS);
  std::thread writers[THREADS];
  for (int writer = 0; writer < THREADS; ++writer) {
    writers[writer] = std::thread([writer, &gate] {
      for (int i = 0; i < RECORDS; ++i) {
        gate.arrive_and_wait();
        LOG_INF("WEB", "receipt %d/%d", writer, i);
      }
    });
  }
  for (auto& writer : writers) writer.join();

  for (int writer = 0; writer < THREADS; ++writer) {
    for (int i = 0; i < RECORDS; ++i) {
      char pattern[32];
      snprintf(pattern, sizeof(pattern), "receipt %d/%d$", writer, i);
      if (!sim_log::findSince(0, std::regex(pattern), nullptr)) return 1;
    }
  }
  return 0;
}
