#pragma once
#include <cstdint>
uint32_t millis();

struct EspStub {
  uint32_t getFreeHeap() const { return 1u << 20; }
  uint32_t getMaxAllocHeap() const { return 1u << 20; }
};
inline EspStub ESP;
