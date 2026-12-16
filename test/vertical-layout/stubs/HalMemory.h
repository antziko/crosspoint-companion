#pragma once
#include <cstddef>
#include <cstdint>

// Host stub: the heap-fit checks always pass, as the Arduino stub's ESP heap does.
class HalMemory {
 public:
  static size_t largestBlockFor(size_t) { return UINT32_MAX; }
  static size_t freeBytesFor(size_t) { return UINT32_MAX; }
};
