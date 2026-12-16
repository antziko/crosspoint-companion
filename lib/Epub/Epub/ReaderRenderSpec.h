#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>

#include "RubySize.h"

// Paragraph spacing level: 0 = no gap, first lines indented; 1 = no gap and no indent;
// n >= 2 = (n - 1) quarter-lines after each paragraph, no indent synthesized.
inline int paragraphGapPx(const int lineHeight, const uint8_t level) {
  return level > 1 ? lineHeight * (level - 1) / 4 : 0;
}

// Paragraph indent level: 0 = Book (the spacing level and the book's CSS decide, as above);
// 1 = Off; n >= 2 = n - 1 spaces. Off and the space counts replace the book's own first-line
// indent, except a negative (hanging) one.
constexpr uint8_t PARAGRAPH_INDENT_BOOK = 0;

// The resolved text-rendering configuration a reader hands to the layout engine.
// Section-cache validation keys on every field: a section file built with a
// different spec is discarded and rebuilt.
//
// Build one via CrossPointSettings::readerRenderSpec(width, height), which fills
// every field: the settings-derived ones from the store, the viewport from the
// caller. Taking the viewport as arguments is what keeps a spec from existing in
// a half-filled state — the 0 defaults below are a last-resort backstop (a 0x0
// viewport lays out nothing), not an invitation to omit it.
//
// Passing one struct rather than a parameter list is load-bearing for the cache:
// the fields that carry a per-book override must be read through the
// override-aware getters at every site, and a list of ten positional arguments
// made it possible for a build site to read the global value while every load
// site read the override. The factory is the single place that resolution
// happens.
struct ReaderRenderSpec {
  int fontId = 0;
  float lineCompression = 1.0f;
  uint8_t paragraphSpacing = 0;  // level, see paragraphGapPx()
  uint8_t paragraphIndent = PARAGRAPH_INDENT_BOOK;
  int8_t characterSpacing = 0;
  uint8_t wordSpacingPercent = 100;
  uint8_t paragraphAlignment = 0;
  uint16_t viewportWidth = 0;
  uint16_t viewportHeight = 0;
  bool hyphenationEnabled = false;
  bool embeddedStyle = true;
  uint8_t imageRendering = 0;
  bool focusReadingEnabled = false;
  // Px a large image may extend past each side of the viewport, into the reader's screen
  // margin. Text keeps the margin.
  uint8_t imageBleed = 0;
  // Draw <ruby> annotations (furigana / pinyin). Per-book, so the reader sets it on top of the
  // store's spec. Off drops the annotation at parse time, so lines reserve no ruby leading.
  bool furiganaEnabled = true;
  // Hide the ruby matcha's furigana tools generated (class "mr-gen"), keeping the book's own.
  bool generatedRubyHidden = false;
  // Ruby size relative to its base, 8.8 fixed point (RubySize.h).
  uint16_t rubyScale = ruby::HALF;
  // Other-language size, per-book (OtherLanguage::PERCENTS; 0 = the book's CSS), and the book's
  // primary language it is judged against (OtherLanguage::code). Set by the reader.
  uint8_t otherLangPercent = 0;
  uint16_t bookLanguage = 0;
  // Line spacing multiplier of other-language lines (horizontal only); 0 = the text's.
  float otherLangLineCompression = 0.0f;
  // Other-language letter spacing in px; OTHER_LANG_SAME keeps the text's. Horizontal only.
  static constexpr int8_t OTHER_LANG_SAME = INT8_MIN;
  int8_t otherLangCharSpacing = OTHER_LANG_SAME;
  // Paragraph spacing level after an other-language paragraph (paragraphGapPx); 0 keeps the text's.
  uint8_t otherLangParaSpacing = 0;
  // The same setting for vertical columns: 0 = the text's gap, else a LINE_COMPRESSION index + 1.
  uint8_t otherLangLineSpacing = 0;
  // Vertical text only (VerticalSection's cache keys on them; the horizontal Section ignores them).
  // Column-gap step 0 tight .. 2 wide, mapped from the Line Spacing setting.
  uint8_t lineSpacingLevel = 1;
  // The margin right of the text area, bezel inset included: the first column's ruby is drawn
  // there. 0 reserves the full ruby width.
  uint16_t rightMarginPx = 0;
  // Book-embedded @font-face fonts (CrossPointSettings::PUBLISHER_FONTS): 0 off, 1 all but the
  // body font, 2 all. PSRAM boards only; always 0 elsewhere.
  uint8_t publisherFonts = 0;
  // Publisher fonts loaded for the book (matcha's BookFonts); we load none, so always 0.
  uint32_t bookFontsSignature = 0;

  bool operator==(const ReaderRenderSpec&) const = default;
};

// The furigana byte a section cache records: 0 when ruby is off (the column gap then has no ruby
// band), else half the ruby scale (64 at half size), with the top bit set when generated ruby is
// hidden.
inline uint8_t furiganaCacheByte(const ReaderRenderSpec& spec) {
  if (!spec.furiganaEnabled) return 0;
  const auto half = static_cast<uint8_t>(std::max(1, spec.rubyScale >> 1));
  return spec.generatedRubyHidden ? static_cast<uint8_t>(half | 0x80) : half;
}
