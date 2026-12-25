#pragma once
#include <cstdint>
struct TestEsp {
  uint32_t getFreeHeap() const { return 1024 * 1024; }
};
inline TestEsp ESP;
inline unsigned long millis() { return 0; }
inline void yield() {}
inline void vTaskDelay(unsigned) {}
inline void delay(unsigned long) {}
