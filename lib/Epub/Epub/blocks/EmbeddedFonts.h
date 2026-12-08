#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Fonts a book embeds through @font-face, at the sizes its lines use. Lines store the family hash
// and point size (BlockStyle::embeddedFamily/embeddedPt), never a font id; fontIdFor() turns them
// back into a loaded font. Fonts are added only by ensure(), which loads one and so must run under
// the render lock (layout and section load). Nothing is evicted while a book is open, so a page
// laid out in a font keeps it while another chapter builds.
//
// The loader is installed by the firmware's BookFontSystem on PSRAM boards only; elsewhere
// active() is false and every line keeps the reader font.
namespace EmbeddedFonts {

// Font+size pairs one book may load. Each is a FreeType size and its glyph cache in PSRAM; the
// font files themselves are shared per family.
inline constexpr int MAX_FONTS = 6;
// The sizes a section's header can list (Section stores this many family/size pairs).
inline constexpr int MAX_SECTION_FONTS = 4;
inline constexpr uint8_t MIN_PT = 6;
inline constexpr uint8_t MAX_PT = 40;

struct Loader {
  void* ctx = nullptr;
  // The font id of `family` at `pt`, loading it if needed; 0 when it cannot.
  int (*load)(void* ctx, uint32_t family, uint8_t pt) = nullptr;
  // Whether a font load() returned draws `cp`.
  bool (*covers)(void* ctx, int fontId, uint32_t cp) = nullptr;
};

struct Use {
  uint32_t family;
  uint8_t pt;
};

namespace detail {
struct Slot {
  uint32_t family;
  uint8_t pt;
  int fontId;
};
inline Slot slots[MAX_FONTS];
// Published after the slot is written, so a reader on another task sees whole slots only.
inline std::atomic<int> slotCount{0};
inline Loader loader;
inline uint8_t readerPt = 0;
// Pairs that failed to load since install(): not tried again for every paragraph.
inline Use failed[MAX_FONTS] = {};
inline uint8_t failedCount = 0;
}  // namespace detail

// The book's embedded fonts load through `loader`, sized against the reader's `readerPt`.
inline void install(const Loader loader, const uint8_t readerPt) {
  detail::slotCount.store(0, std::memory_order_release);
  detail::loader = loader;
  detail::readerPt = readerPt;
  detail::failedCount = 0;
}

inline void clear() { install(Loader{}, 0); }

inline bool active() { return detail::loader.load != nullptr && detail::readerPt != 0; }

// The point size for `scale` times the reader size.
inline uint8_t targetPt(const float scale) {
  const float s = scale > 0.0f ? scale : 1.0f;
  const long rounded = std::lround(static_cast<float>(detail::readerPt) * s);
  return static_cast<uint8_t>(std::clamp<long>(rounded, MIN_PT, MAX_PT));
}

// The loaded font for a line's family and size, or 0 (the caller keeps the section font).
inline int fontIdFor(const uint32_t family, const uint8_t pt) {
  if (family == 0 || pt == 0) return 0;
  const int n = detail::slotCount.load(std::memory_order_acquire);
  for (int i = 0; i < n; ++i) {
    if (detail::slots[i].family == family && detail::slots[i].pt == pt) return detail::slots[i].fontId;
  }
  return 0;
}

// Loads `family` at `pt` if it is not loaded yet and returns its font id, 0 when the table is full
// or the font cannot load. Under the render lock only.
inline int ensure(const uint32_t family, const uint8_t pt) {
  if (family == 0 || pt == 0 || !active()) return 0;
  if (const int id = fontIdFor(family, pt)) return id;
  const int n = detail::slotCount.load(std::memory_order_acquire);
  if (n >= MAX_FONTS) return 0;
  for (uint8_t i = 0; i < detail::failedCount; ++i) {
    if (detail::failed[i].family == family && detail::failed[i].pt == pt) return 0;
  }
  const int id = detail::loader.load(detail::loader.ctx, family, pt);
  if (id == 0) {
    if (detail::failedCount < MAX_FONTS) detail::failed[detail::failedCount++] = {family, pt};
    return 0;
  }
  detail::slots[n] = {family, pt, id};
  detail::slotCount.store(n + 1, std::memory_order_release);
  return id;
}

inline bool covers(const int fontId, const uint32_t cp) {
  return detail::loader.covers == nullptr || detail::loader.covers(detail::loader.ctx, fontId, cp);
}

}  // namespace EmbeddedFonts
