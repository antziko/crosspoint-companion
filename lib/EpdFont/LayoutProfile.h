#pragma once
#include <cstdint>

#if defined(ESP_PLATFORM)
#include <esp_timer.h>
#endif

// Temporary diagnostic (SCT BUILD-PROF): where a chapter build's time goes. Counts only while a
// build step runs (active), so glyphs faulted by page drawing between steps are not charged to it.
// Builds never overlap, so one global set of totals serves them.
namespace LayoutProfile {

struct Totals {
  uint32_t parseUs = 0;      // whole parse steps (everything below is inside it)
  uint32_t ensureUs = 0;     // SD-font metric preload per paragraph
  uint32_t widthsUs = 0;     // word width measuring
  uint32_t breaksUs = 0;     // line breaking
  uint32_t linesUs = 0;      // line extraction
  uint32_t pageWriteUs = 0;  // page serialize + SD write
  uint32_t imageUs = 0;      // image probe during layout
  uint32_t glyphUs = 0;      // TTF glyph faults (metrics + raster)
  uint32_t rasterUs = 0;     // of which rasterizing
  uint32_t kernUs = 0;       // TTF kern faults
  uint32_t sdReadUs = 0;     // TTF outline reads from SD (inside glyph/kern faults)
  uint32_t sdReads = 0;
  uint32_t glyphFaults = 0;
  uint32_t kernFaults = 0;
  uint32_t glyphFlushes = 0;
  uint32_t paragraphs = 0;
  uint32_t words = 0;
};

inline Totals totals;
inline bool active = false;

inline int64_t nowUs() {
#if defined(ESP_PLATFORM)
  return esp_timer_get_time();
#else
  return 0;
#endif
}

inline void reset() { totals = Totals{}; }

// Adds the scope's duration to `acc` while a build step is active.
class Scope {
  uint32_t& acc;
  const int64_t start;
  const bool counting;

 public:
  explicit Scope(uint32_t& acc) : acc(acc), start(nowUs()), counting(active) {}
  ~Scope() {
    if (counting) acc += static_cast<uint32_t>(nowUs() - start);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
};

}  // namespace LayoutProfile
