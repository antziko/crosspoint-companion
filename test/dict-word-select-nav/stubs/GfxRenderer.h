#pragma once
// Host-test stub for lib/GfxRenderer/GfxRenderer.h.
// Replaces the full device-bound header with only the surface area that
// WordSelectNavigator.cpp touches.

#include <cstddef>
#include <cstdint>

// Minimal BidiBaseDir definition — referenced by drawText signature.
namespace BidiUtils {
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}

class GfxRenderer {
 public:
  // Ruby measures at the ruby scale in the firmware; the stubs measure at one size.
  struct SupScaleScope {
    explicit SupScaleScope(const GfxRenderer&) {}
  };
  enum Orientation { Portrait, LandscapeClockwise, PortraitInverted, LandscapeCounterClockwise };
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };

  Orientation getOrientation() const { return orientation_; }
  void setOrientation(Orientation o) { orientation_ = o; }

  // Instrumented rendering methods — counters and call-log are mutable so
  // renderHighlight (which takes const GfxRenderer&) can still be observed.
  // Unused parameters are name-elided rather than named: this suite builds under
  // -Wall -Wextra as part of the CTest run, and a stub that only counts calls would
  // otherwise emit a dozen -Wunused-parameter warnings on every build.
  void fillRect(int /*x*/, int /*y*/, int /*width*/, int /*height*/, bool /*state*/ = true) const {
    ++fillRectCallCount;
  }

  void drawRect(int /*x*/, int /*y*/, int /*width*/, int /*height*/, int /*lineWidth*/, bool /*state*/) const {}
  void invertRect(int /*x*/, int /*y*/, int /*width*/, int /*height*/) const {}

  void drawText(int /*fontId*/, int x, int y, const char* text, bool /*black*/ = true, uint8_t /*style*/ = 0,
                BidiUtils::BidiBaseDir /*baseDir*/ = BidiUtils::BidiBaseDir::AUTO, int8_t /*tracking*/ = 0) const {
    if (drawCallCount < MAX_DRAW_CALLS) {
      drawCalls[drawCallCount] = {x, y, text};
    }
    ++drawCallCount;
    ++drawTextCallCount;
  }

  // Glyph metrics for WordSelectNavigator::inkInsets; the fixtures never set inkCentred.
  void getTextInkBounds(int /*fontId*/, const char* /*text*/, int* minX, int* maxX, uint8_t /*style*/ = 0) const {
    *minX = 0;
    *maxX = 0;
  }
  int getTextAdvanceX(int /*fontId*/, const char* /*text*/, uint8_t /*style*/, int8_t /*tracking*/ = 0) const {
    return 0;
  }

  // No-op framebuffer methods (only called by HighlightSnapshot).
  size_t readFramebufferRegion(uint16_t /*x*/, uint16_t /*y*/, uint16_t /*w*/, uint16_t /*h*/, uint8_t* /*dst*/,
                               size_t /*dstCapacity*/) const {
    return 0;
  }
  void writeFramebufferRegion(uint16_t /*x*/, uint16_t /*y*/, uint16_t /*w*/, uint16_t /*h*/,
                              const uint8_t* /*src*/) const {}

  void resetCounters() const {
    fillRectCallCount = 0;
    drawTextCallCount = 0;
    drawCallCount = 0;
  }

  struct DrawCall {
    int x = 0;
    int y = 0;
    const char* text = nullptr;
  };
  static constexpr int MAX_DRAW_CALLS = 8;

  mutable int fillRectCallCount = 0;
  mutable int drawTextCallCount = 0;
  mutable DrawCall drawCalls[MAX_DRAW_CALLS] = {};
  mutable int drawCallCount = 0;

 private:
  Orientation orientation_ = Portrait;
};
