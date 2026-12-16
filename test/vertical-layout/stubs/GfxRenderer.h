#pragma once

#include <EpdFontFamily.h>
#include <Utf8.h>

#include <cstdint>

// Vertical-layout renderer stub with a fixed-advance font: CJK and fullwidth forms take a full
// em, Latin letters LATIN_PX, a space SPACE_PX. Ascender and descender are set so a sideways
// run's box spans ascenderPx + descenderPx across its column.
class GfxRenderer {
 public:
  // Ruby measures at the ruby scale in the firmware; the stubs measure at one size.
  struct SupScaleScope {
    explicit SupScaleScope(const GfxRenderer&) {}
  };
  static constexpr int EM_PX = 24;
  static constexpr int LATIN_PX = 6;
  static constexpr int SPACE_PX = 3;
  // Settable so a test can make a sideways run's box wider than its column.
  static inline int ascenderPx = 18;
  static inline int descenderPx = 5;

  static int advanceOf(const uint32_t cp) {
    if (cp == ' ') return SPACE_PX;
    return cp >= 0x2E80 ? EM_PX : LATIN_PX;
  }
  int getRenderAdvanceX(int, const char* text, EpdFontFamily::Style) const {
    int width = 0;
    const auto* p = reinterpret_cast<const uint8_t*>(text);
    while (const uint32_t cp = utf8NextCodepoint(&p)) width += advanceOf(cp);
    return width;
  }
  int getTextAdvanceX(int font, const char* text, EpdFontFamily::Style style, int8_t = 0) const {
    return getRenderAdvanceX(font, text, style);
  }
  bool getGlyphMetrics(int, uint32_t cp, EpdFontFamily::Style, int* left, int* width, int* top, int* height) const {
    const int advance = advanceOf(cp);
    if (left) *left = 0;
    if (width) *width = advance;
    if (top) *top = ascenderPx;
    if (height) *height = ascenderPx;
    return true;
  }
  bool verticalPunctInkBox(int, uint32_t, EpdFontFamily::Style, int cellTopY, int cellSize, int, int* inkTop,
                           int* inkHeight, uint16_t = 256) const {
    *inkTop = cellTopY + cellSize / 4;
    *inkHeight = cellSize / 2;
    return true;
  }
  int getFontAscenderSize(int) const { return ascenderPx; }
  int getFontInkHeight(int) const { return ascenderPx + descenderPx; }
  int getLineHeight(int, float = 1.0f) const { return EM_PX + 4; }
  void ensureSdCardFontReady(int, const char*, uint8_t = 0x0F) const {}
};
