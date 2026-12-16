#pragma once

#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <Utf8.h>

#include <cstddef>
#include <cstdint>

#include "BookFontSizes.h"

// A word's own size, kept per word beside its line's font (ParsedText while laying out,
// TextBlock::wordSize on the page):
//   bits 0-6: a point size (BookFontSizes) the word is set in; 0 = the line's font.
//   bit 7:    small caps. Lowercase letters draw as capitals in bits 0-6's size (0 = no smaller
//             size loaded: full-size capitals); every other character draws in the line's font.
// The word's text is never changed, so highlights, lookups and positions see the book's text.
namespace WordFont {

inline constexpr uint8_t SMALL_CAPS = 0x80;
inline constexpr uint8_t PT_MASK = 0x7F;
// The small capitals' size, as a share of the line's.
inline constexpr float SMALL_CAPS_SCALE = 0.8f;

struct Fonts {
  int fontId;       // the whole word, or a small-caps word's capitals
  int smallFontId;  // a small-caps word's lowercase letters; 0 = not small caps
};

inline Fonts resolve(const int lineFontId, const int sectionFontId, const uint8_t size) {
  if (size == 0) return {lineFontId, 0};
  const uint8_t pt = size & PT_MASK;
  const int sized = pt != 0 ? BookFontSizes::fontIdForPt(sectionFontId, pt) : 0;
  if ((size & SMALL_CAPS) != 0) return {lineFontId, sized != 0 ? sized : lineFontId};
  return {sized != 0 ? sized : lineFontId, 0};
}

namespace detail {
constexpr size_t RUN_BYTES = 96;
constexpr uint32_t SOFT_HYPHEN = 0x00AD;

// Calls emit(ctx, small, run) for each run of a small-caps word, the run already in capitals and
// NUL-terminated. Soft hyphens draw nothing, except a trailing one: the hyphen of a line-end break.
// Combining marks stay with the run of the letter they sit on.
inline void forEachRun(const char* text, const size_t len, void* ctx,
                       void (*emit)(void* ctx, bool small, const char* run)) {
  char buf[RUN_BYTES + 5];
  size_t n = 0;
  bool runSmall = false;
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  const auto* end = p + len;
  bool trailingHyphen = false;
  while (p < end && *p) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == SOFT_HYPHEN) {
      trailingHyphen = p >= end || *p == 0;
      continue;
    }
    const uint32_t upper = utf8ToUpper(cp);
    const bool small = n > 0 && utf8IsCombiningMark(cp) ? runSmall : upper != cp;
    if (n > 0 && (small != runSmall || n >= RUN_BYTES)) {
      buf[n] = '\0';
      emit(ctx, runSmall, buf);
      n = 0;
    }
    runSmall = small;
    n += static_cast<size_t>(utf8EncodeCodepoint(upper, buf + n));
  }
  if (trailingHyphen) {
    if (n > 0 && runSmall) {
      buf[n] = '\0';
      emit(ctx, runSmall, buf);
      n = 0;
    }
    runSmall = false;
    buf[n++] = '-';
  }
  if (n > 0) {
    buf[n] = '\0';
    emit(ctx, runSmall, buf);
  }
}

struct RunPen {
  const GfxRenderer* renderer;
  Fonts fonts;
  EpdFontFamily::Style style;
  int8_t tracking;
  int x;
  int y;
  int smallDrop;  // baseline match: the capitals' ascender minus the small font's
  bool draw;
  bool started;
};

inline void penRun(void* ctx, const bool small, const char* run) {
  auto& pen = *static_cast<RunPen*>(ctx);
  const int fontId = small ? pen.fonts.smallFontId : pen.fonts.fontId;
  if (pen.started) pen.x += pen.tracking;
  pen.started = true;
  if (pen.draw) {
    pen.renderer->drawText(fontId, pen.x, pen.y + (small ? pen.smallDrop : 0), run, true, pen.style,
                           BidiUtils::BidiBaseDir::LTR, pen.tracking);
  }
  pen.x += pen.renderer->getTextAdvanceX(fontId, run, pen.style, pen.tracking);
}
}  // namespace detail

// Pen advance of a small-caps word (fonts.smallFontId != 0) over its first `len` bytes.
inline int smallCapsAdvance(const GfxRenderer& renderer, const Fonts& fonts, const char* text, const size_t len,
                            const EpdFontFamily::Style style, const int8_t tracking) {
  detail::RunPen pen{&renderer, fonts, style, tracking, 0, 0, 0, false, false};
  detail::forEachRun(text, len, &pen, &detail::penRun);
  return pen.x;
}

// Draws a small-caps word with its line box top at y, as drawText places text.
inline void drawSmallCaps(const GfxRenderer& renderer, const Fonts& fonts, const int x, const int y,
                          const char* text, const size_t len, const EpdFontFamily::Style style,
                          const int8_t tracking) {
  const int drop = renderer.getFontAscenderSize(fonts.fontId) - renderer.getFontAscenderSize(fonts.smallFontId);
  detail::RunPen pen{&renderer, fonts, style, tracking, x, y, drop, true, false};
  detail::forEachRun(text, len, &pen, &detail::penRun);
}

// Line box top for a word set in a smaller font than its line, so the baselines match.
inline int baselineDrop(const GfxRenderer& renderer, const int lineFontId, const int wordFontId) {
  return wordFontId == lineFontId
             ? 0
             : renderer.getFontAscenderSize(lineFontId) - renderer.getFontAscenderSize(wordFontId);
}

}  // namespace WordFont
