#pragma once

#include <cstddef>

class HalMemory {
 public:
  struct HeapStats {
    size_t freeBytes;
    size_t totalBytes;
    size_t minFreeBytes;
    size_t largestBlockBytes;
  };
  static HeapStats getDefaultHeap() { return {1u << 20, 1u << 20, 1u << 20, 1u << 20}; }
};
