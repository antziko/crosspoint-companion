#pragma once

#include <EpdFontFamily.h>
#include <Utf8.h>

#include <deque>
#include <string>

namespace BidiUtils {
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

class GfxRenderer {
 public:
  // Ruby measures at the ruby scale in the firmware; the stubs measure at one size.
  struct SupScaleScope {
    explicit SupScaleScope(const GfxRenderer&) {}
  };
  // Small-caps words (WordFont.h) draw run by run; the fixture keeps the runs it was given.
  struct DrawnRun {
    int fontId;
    int x;
    int y;
    std::string text;
  };
  void drawText(int fontId, int x, int y, const char* text, bool = true, EpdFontFamily::Style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir = BidiUtils::BidiBaseDir::AUTO, int8_t = 0) const {
    drawnRuns.push_back({fontId, x, y, text ? text : ""});
  }
  mutable std::deque<DrawnRun> drawnRuns;
  enum class TextMeasureMode { Layout, Rendered };
  // The fixture has no framebuffer to lend; image probes run as without a loan.
  class FrameBufferLoan {
   public:
    explicit FrameBufferLoan(GfxRenderer&) {}
    void end() {}
  };
  // Fixture metrics: every glyph is 8 px wide, a space is 4 px, kerning is zero.
  static int trackingBetween(uint32_t left, uint32_t right, int8_t tracking) {
    return left == 0 || left == ' ' || right == ' ' ? 0 : tracking;
  }
  bool glyphIntersectsStrip(int, int, int, int) const { return true; }
  int getScreenWidth() const { return 480; }
  int getScreenHeight() const { return 800; }
  int getLineHeight(int, float = 1.0f) const { return 16; }
  int getFontAscenderSize(int) const { return 12; }
  int getFontInkHeight(int) const { return 16; }
  int getSpaceWidth(int, EpdFontFamily::Style) const { return 4; }
  // Per CODEPOINT, not per byte: a 3-syllable Hangul word is 24 px, not 72.
  int getTextAdvanceX(int, const char* text, EpdFontFamily::Style, int8_t tracking = 0,
                      TextMeasureMode = TextMeasureMode::Layout) const {
    int width = 0;
    uint32_t previous = 0;
    const auto* p = reinterpret_cast<const uint8_t*>(text);
    while (const uint32_t cp = utf8NextCodepoint(&p)) {
      if (utf8IsCombiningMark(cp)) continue;
      width += 8 + trackingBetween(previous, cp, tracking);
      previous = cp;
    }
    return width;
  }
  int getKerning(int, uint32_t left, uint32_t right, EpdFontFamily::Style, int8_t tracking = 0) const {
    return trackingBetween(left, right, tracking);
  }
  int getSpaceAdvance(int, uint32_t, uint32_t, EpdFontFamily::Style) const { return 4; }
  // Every glyph: 8 px advance, ink 10 px above the baseline.
  bool getCodepointMetrics(int, uint32_t, EpdFontFamily::Style, int32_t& advanceFP, int& top) const {
    advanceFP = 8 << 4;
    top = 10;
    return true;
  }
  bool isSdCardFont(int) const { return false; }
  void ensureSdCardFontReady(int, const std::deque<std::string>&, bool, uint8_t) const {}
  // Packed variant: WordStore arena chunks of NUL-separated words.
  void ensureSdCardFontReady(int, const char* const*, const size_t*, size_t, bool, bool, uint8_t = 0x0F) const {}
};
