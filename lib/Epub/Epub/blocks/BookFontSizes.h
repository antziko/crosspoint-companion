#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "BuiltinFontSizes.h"

// The sizes a book's lines can be laid out at apart from the reader font (headings, CSS
// font-size, the other-language size). With a built-in reader font they are the built-in family's
// sizes; with a vector (TTF) or SD (.cpfont) reader font, extra sizes of that font the reader
// loads on demand ("vector" below names both: a reader font with a loader).
//
// Lines store a point size, not a font id (see BlockStyle::fontPt). Everything that turns a size
// back into a font goes through fontIdForPt(), which only looks up; sizes are added only by
// ensure(), which loads a font and so must run under the render lock (layout and section load).
namespace BookFontSizes {

// Extra sizes of a vector reader font one book may use. Each is a whole FreeType face, about
// 0.5 MB of PSRAM. Word select indexes the sizes in 3 bits.
inline constexpr int MAX_VECTOR_SIZES = 3;
// A CSS size within this fraction of the reader size keeps the reader font on a vector reader
// font: such sizes (0.85em small print) are not worth a face of their own.
inline constexpr float MIN_CSS_CHANGE = 0.16f;
// The same range the reader's own font size offers for a vector font (VECTOR_READER_POINT_SIZES):
// a heading or other-language size outside it is clamped to its end.
inline constexpr uint8_t MIN_VECTOR_PT = 8;
inline constexpr uint8_t MAX_VECTOR_PT = 22;

// Loads the reader font at `pt` and returns its font id, or 0 when it cannot. `snap`, when set,
// turns a wanted size into one the font ships (a .cpfont family has a few fixed sizes).
struct Loader {
  void* ctx = nullptr;
  int (*load)(void* ctx, uint8_t pt) = nullptr;
  uint8_t (*snap)(void* ctx, uint8_t pt) = nullptr;
};

namespace detail {
struct Slot {
  uint8_t pt;
  int fontId;
};
inline Slot slots[MAX_VECTOR_SIZES];
// Published after the slot is written, so a reader on another task sees whole slots only.
inline std::atomic<int> slotCount{0};
inline int vectorFontId = 0;
inline uint8_t vectorPt = 0;
inline Loader loader;
// How many sizes the current font may load (a board without PSRAM affords fewer).
inline int maxSizes = MAX_VECTOR_SIZES;
// The other-language size: the last free slot is kept for it, so a book's own CSS sizes (met
// first, in headings) cannot leave the user's setting without a face. 0 = none.
inline uint8_t priorityPt = 0;
// priorityPt's scale as a vertical glyph stores it (eighths, VerticalGlyph::scale8); 0 = none.
inline uint8_t priorityScale8 = 0;
// Sizes that failed to load since the table was installed: not tried again for every paragraph.
inline uint8_t failedPts[MAX_VECTOR_SIZES + 2] = {};
inline uint8_t failedCount = 0;
}  // namespace detail

// A vector reader font at `readerPt` serves the book; its extra sizes load through `loader`.
// Drops sizes kept for a previous font. The reader calls it under the render lock.
inline void installVector(const int readerFontId, const uint8_t readerPt, const Loader loader,
                          const int maxSizes = MAX_VECTOR_SIZES) {
  detail::slotCount.store(0, std::memory_order_release);
  detail::vectorFontId = readerFontId;
  detail::vectorPt = readerPt;
  detail::loader = loader;
  detail::maxSizes = maxSizes < 0 ? 0 : maxSizes > MAX_VECTOR_SIZES ? MAX_VECTOR_SIZES : maxSizes;
  detail::priorityPt = 0;
  detail::priorityScale8 = 0;
  detail::failedCount = 0;
}

// Back to the built-in sizes (no vector reader font).
inline void clear() { installVector(0, 0, Loader{}); }

inline bool vectorActive(const int sectionFontId) {
  return detail::vectorFontId != 0 && detail::vectorFontId == sectionFontId;
}

inline int vectorSizeCount() { return detail::slotCount.load(std::memory_order_acquire); }
// The reader font the table serves (0 = built-in sizes), and the font at slot `i`.
inline int installedFontId() { return detail::vectorFontId; }
inline int loadedFontIdAt(const int i) { return i >= 0 && i < vectorSizeCount() ? detail::slots[i].fontId : 0; }
// For logs: the vector reader font's size and the reserved other-language size (0 = none).
inline uint8_t vectorReaderPt() { return detail::vectorPt; }
inline uint8_t reservedPt() { return detail::priorityPt; }

// The font laid out at `pt`, or 0 when no such size is loaded (the caller keeps the section font).
inline int fontIdForPt(const int sectionFontId, const uint8_t pt) {
  if (pt == 0) return 0;
  if (!vectorActive(sectionFontId)) return BuiltinFontSizes::fontIdForPt(pt);
  const int n = vectorSizeCount();
  for (int i = 0; i < n; ++i) {
    if (detail::slots[i].pt == pt) return detail::slots[i].fontId;
  }
  return 0;
}

// Loads `pt` for the vector reader font if it is not loaded yet. Under the render lock only.
// False when the table is full or the font cannot be loaded at that size.
inline bool ensure(const uint8_t pt) {
  const int n = vectorSizeCount();
  bool priorityLoaded = detail::priorityPt == 0;
  for (int i = 0; i < n; ++i) {
    if (detail::slots[i].pt == pt) return true;
    priorityLoaded = priorityLoaded || detail::slots[i].pt == detail::priorityPt;
  }
  if (n >= detail::maxSizes || !detail::loader.load) return false;
  // The last free slot waits for the other-language size while it is not loaded (with one slot,
  // the first size the book needs takes it).
  if (detail::maxSizes > 1 && n == detail::maxSizes - 1 && !priorityLoaded && pt != detail::priorityPt) return false;
  for (uint8_t i = 0; i < detail::failedCount; ++i) {
    if (detail::failedPts[i] == pt) return false;
  }
  const int id = detail::loader.load(detail::loader.ctx, pt);
  if (id == 0) {
    if (detail::failedCount < std::size(detail::failedPts)) detail::failedPts[detail::failedCount++] = pt;
    return false;
  }
  detail::slots[n] = {pt, id};
  detail::slotCount.store(n + 1, std::memory_order_release);
  return true;
}

// The point size a vector font needs for `scale` times `readerPt`, 0 when within a point of it.
inline uint8_t vectorTargetPt(const uint8_t readerPt, const float scale) {
  if (readerPt == 0 || !(scale > 0.0f)) return 0;
  const long rounded = std::lround(static_cast<float>(readerPt) * scale);
  const auto pt = static_cast<uint8_t>(rounded < MIN_VECTOR_PT   ? MIN_VECTOR_PT
                                       : rounded > MAX_VECTOR_PT ? MAX_VECTOR_PT
                                                                 : rounded);
  return pt == readerPt ? 0 : pt;
}

// vectorTargetPt for the installed font, snapped to a size it ships when it has fixed sizes.
inline uint8_t installedTargetPt(const float scale) {
  if (!detail::loader.snap) return vectorTargetPt(detail::vectorPt, scale);
  if (detail::vectorPt == 0 || !(scale > 0.0f)) return 0;
  const long rounded = std::lround(static_cast<float>(detail::vectorPt) * scale);
  const uint8_t pt = detail::loader.snap(detail::loader.ctx, static_cast<uint8_t>(rounded < 1     ? 1
                                                                                  : rounded > 127 ? 127
                                                                                                  : rounded));
  return pt == detail::vectorPt ? 0 : pt;
}

// Keeps a slot for the other-language size, `scale` times the reader size (0 = none), and loads
// it. Under the render lock, before a chapter is laid out.
inline void reserveOtherLanguage(const int sectionFontId, const float scale) {
  if (!vectorActive(sectionFontId)) return;
  detail::priorityPt = scale > 0.0f ? installedTargetPt(scale) : 0;
  detail::priorityScale8 = detail::priorityPt != 0 ? static_cast<uint8_t>(std::lround(scale * 8.0f)) : 0;
  if (detail::priorityPt != 0) ensure(detail::priorityPt);
}

// The size to lay a block out at when it is `scale` times the section font, or 0 for the
// section font. A vector size not loaded yet is loaded here (layout runs under the render lock);
// once the table is full, the nearest loaded size, or the section font when that is closer.
// `fromCss`: the scale is the book's own, which a vector font ignores within MIN_CSS_CHANGE.
inline uint8_t layoutPt(const int sectionFontId, const float scale, const bool fromCss = true) {
  if (!vectorActive(sectionFontId)) return BuiltinFontSizes::variantPt(sectionFontId, scale);
  if (fromCss && std::fabs(scale - 1.0f) < MIN_CSS_CHANGE) return 0;
  const uint8_t target = installedTargetPt(scale);
  if (target == 0 || ensure(target)) return target;
  uint8_t best = 0;
  int bestDiff = std::abs(static_cast<int>(target) - detail::vectorPt);
  const int n = vectorSizeCount();
  for (int i = 0; i < n; ++i) {
    const int diff = std::abs(static_cast<int>(target) - detail::slots[i].pt);
    if (diff < bestDiff) {
      bestDiff = diff;
      best = detail::slots[i].pt;
    }
  }
  return best;
}

// The font already loaded at `scale8` eighths of `sectionFontId`, or 0 for none. Lookup only:
// vertical text draws its other-language runs with it (reserveOtherLanguage loads that size).
inline int loadedFontIdForScale8(const int sectionFontId, const int scale8) {
  if (scale8 == 0 || scale8 == 8) return 0;
  // Vertical glyphs keep their size in eighths, so 60% is stored as 5/8: that is the reserved
  // other-language size, not a 62.5% size nothing loaded.
  if (vectorActive(sectionFontId) && detail::priorityPt != 0 && scale8 == detail::priorityScale8) {
    if (const int id = fontIdForPt(sectionFontId, detail::priorityPt)) return id;
  }
  const float scale = static_cast<float>(scale8) / 8.0f;
  const uint8_t pt =
      vectorActive(sectionFontId) ? installedTargetPt(scale) : BuiltinFontSizes::variantPt(sectionFontId, scale);
  return fontIdForPt(sectionFontId, pt);
}

// Word select keeps a line's size as a small index: 0 = the section font, i = the i-th size.
inline constexpr int MAX_SIZE_INDEX = 7;
static_assert(MAX_VECTOR_SIZES <= MAX_SIZE_INDEX && std::size(BuiltinFontSizes::POINTS) <= MAX_SIZE_INDEX,
              "size index fits in 3 bits");

inline uint8_t sizeIndexForPt(const int sectionFontId, const uint8_t pt) {
  if (pt == 0) return 0;
  if (!vectorActive(sectionFontId)) {
    for (size_t i = 0; i < std::size(BuiltinFontSizes::POINTS); ++i) {
      if (BuiltinFontSizes::POINTS[i] == pt) return static_cast<uint8_t>(i + 1);
    }
    return 0;
  }
  const int n = vectorSizeCount();
  for (int i = 0; i < n; ++i) {
    if (detail::slots[i].pt == pt) return static_cast<uint8_t>(i + 1);
  }
  return 0;
}

inline int fontIdForSizeIndex(const int sectionFontId, const uint8_t index) {
  if (index == 0) return sectionFontId;
  if (!vectorActive(sectionFontId)) {
    return index <= std::size(BuiltinFontSizes::FONT_IDS) ? BuiltinFontSizes::FONT_IDS[index - 1] : sectionFontId;
  }
  return index <= vectorSizeCount() ? detail::slots[index - 1].fontId : sectionFontId;
}

}  // namespace BookFontSizes
