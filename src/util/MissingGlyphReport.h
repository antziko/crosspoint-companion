#pragma once

class GfxRenderer;

// Appends the glyphs drawn as replacement boxes (MissingGlyphLog) to /missing_glyphs.txt, one
// line per (font, codepoint) per opened book, so they can be collected over time and fixed in
// one go. Runs on the main task; a no-op when nothing new was recorded.
namespace MissingGlyphReport {

inline constexpr const char* PATH = "/missing_glyphs.txt";

// `spine` / `page` are where the reader is now: the box was drawn there or while laying out
// nearby text.
void flush(const GfxRenderer& renderer, const char* bookPath, int spine, int page);

}  // namespace MissingGlyphReport
