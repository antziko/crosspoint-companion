#pragma once

#include <cstdint>

#ifdef ARDUINO
#include <freertos/FreeRTOS.h>
#endif

class EpdFont;

// Codepoints a font drew as the replacement box. EpdFont::getGlyph records them from whichever
// task draws or measures; the reader drains them into an SD log. Each (font, codepoint) pair is
// kept once until reset(), in a fixed table, so a page full of one missing glyph costs one scan.
namespace MissingGlyphLog {

// Why the box was drawn.
enum class Kind : uint8_t {
  Glyph,   // the font has the character's script, just not this character
  Script,  // the font has none of this script (or, for Han, of this variant): wrong font for the text
  Symbol,  // a symbol, dingbat or emoji the font does not carry
  Other,   // a script this log has no sample for
};

struct Entry {
  const EpdFont* font;
  uint32_t cp;
  Kind kind;
  // Script name for Glyph/Script (string literal), else nullptr.
  const char* script;
};

inline constexpr int CAPACITY = 64;

// Optional diagnostic hook, called once for each newly recorded pair (outside the lock).
inline void (*onNew)(uint32_t cp) = nullptr;

namespace detail {
inline Entry entries[CAPACITY];
inline int count = 0;
// Entries before this index were already handed out by drain().
inline int drained = 0;
// The table filled up and later pairs were dropped; reported once by drain().
inline bool overflowed = false;
inline bool overflowReported = false;
#ifdef ARDUINO
inline portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
struct Guard {
  Guard() { portENTER_CRITICAL(&mux); }
  ~Guard() { portEXIT_CRITICAL(&mux); }
};
#else
struct Guard {};
#endif
}  // namespace detail

// True when (font, cp) is recorded already, or nothing more can be: the caller can skip
// classifying it.
inline bool contains(const EpdFont* font, const uint32_t cp) {
  detail::Guard guard;
  for (int i = 0; i < detail::count; i++) {
    if (detail::entries[i].cp == cp && detail::entries[i].font == font) return true;
  }
  if (detail::count >= CAPACITY) {
    detail::overflowed = true;
    return true;
  }
  return false;
}

// A Script entry stands for every character of its script in that font: one line says the font
// is wrong for the text, and the rest would only fill the table.
inline void record(const Entry& entry) {
  detail::Guard guard;
  for (int i = 0; i < detail::count; i++) {
    const Entry& e = detail::entries[i];
    if (e.font != entry.font) continue;
    if (e.cp == entry.cp) return;
    if (entry.kind == Kind::Script && e.kind == Kind::Script && e.script == entry.script) return;
  }
  if (detail::count < CAPACITY) {
    detail::entries[detail::count++] = entry;
  } else {
    detail::overflowed = true;
  }
}

// Copies out up to `max` entries not yet drained; returns how many. `overflowed` is set the first
// time it is asked after the table filled up.
inline int drain(Entry* out, const int max, bool* overflowed = nullptr) {
  detail::Guard guard;
  int n = 0;
  while (detail::drained < detail::count && n < max) out[n++] = detail::entries[detail::drained++];
  if (overflowed) {
    *overflowed = detail::overflowed && !detail::overflowReported;
    if (*overflowed) detail::overflowReported = true;
  }
  return n;
}

inline bool hasPending() {
  return detail::drained < detail::count || (detail::overflowed && !detail::overflowReported);
}

inline void reset() {
  detail::Guard guard;
  detail::count = 0;
  detail::drained = 0;
  detail::overflowed = false;
  detail::overflowReported = false;
}

}  // namespace MissingGlyphLog
