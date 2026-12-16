#pragma once
// Host-test stub for lib/GfxRenderer/GfxRenderer.h.
// Only the surface PageTokenScan.cpp touches: one advance query, with a width that is a
// deterministic function of the byte length so a test can assert what was measured.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace BidiUtils {
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

class GfxRenderer {
 public:
  // Ruby measures at the ruby scale in the firmware; the stubs measure at one size.
  struct SupScaleScope {
    explicit SupScaleScope(const GfxRenderer&) {}
  };
  // Small-caps words (WordFont.h) also draw and match baselines.
  void drawText(int /*fontId*/, int /*x*/, int /*y*/, const char* /*text*/, bool /*black*/ = true,
                uint8_t /*style*/ = 0, BidiUtils::BidiBaseDir /*dir*/ = BidiUtils::BidiBaseDir::AUTO,
                int8_t /*tracking*/ = 0) const {}
  int getFontAscenderSize(int /*fontId*/) const { return 0; }

  int getTextAdvanceX(int /*fontId*/, const char* text, uint8_t /*style*/ = 0, int8_t /*tracking*/ = 0) const {
    lastMeasured = text ? text : "";
    return text ? static_cast<int>(std::strlen(text)) : 0;
  }

  mutable const char* lastMeasured = "";
};
