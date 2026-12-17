#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

class TtfEpdFont;

// The TTF glyph bitmaps of the page a book was closed on, kept in its cache directory
// (pageglyphs.bin) so the first page after a wake or reopen draws them instead of
// rasterizing each one. PSRAM boards only; elsewhere both calls do nothing.
namespace PageGlyphSnapshot {

struct Glyph {
  int fontId;
  uint8_t style;  // 0-3
  uint32_t codepoint;
};

// Appends every codepoint of utf8 once per style in styleMask.
void addText(std::vector<Glyph>& glyphs, int fontId, uint8_t styleMask, const char* utf8);

// Saves the cached bitmaps of `glyphs` (sorted and deduplicated in place). Glyphs of fonts not in
// `fonts`, or not cached, are left out. An unchanged snapshot is not rewritten.
void save(const std::string& cachePath, std::vector<Glyph>& glyphs, const std::map<int, TtfEpdFont*>& fonts);

// Loads a snapshot into the caches of the fonts it was saved for. Returns the glyph count.
int restore(const std::string& cachePath, const std::map<int, TtfEpdFont*>& fonts);

}  // namespace PageGlyphSnapshot
