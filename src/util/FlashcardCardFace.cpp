#include "FlashcardCardFace.h"

#include <Epub/blocks/BookFontSizes.h>
#include <GfxRenderer.h>
#include <Utf8.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/CjkCellSize.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/FlashcardDeck.h"

namespace {
// Boxes of the underlined words from the last render(), for a double tap on the word.
constexpr int kMaxWordBoxes = 4;
struct WordBox {
  int16_t x, y, w, h;
};
WordBox wordBoxes[kMaxWordBoxes];
int wordBoxCount = 0;

// True when `text` carries a codepoint in a CJK script block -- one no built-in font subset
// can draw. Same predicate the renderer's own UI fallback map uses (resolveTextFontId).
bool containsCjk(const char* text) {
  if (!text) return false;
  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&cursor))) {
    if (utf8IsCjkCodepoint(cp)) return true;
  }
  return false;
}

// The font to draw `text` with, given the card's body font. Returns `bodyFont` unchanged
// unless the text is CJK and bodyFont is a built-in family: those ship no Han glyphs, and
// EpdFont::getGlyph then substitutes U+FFFD silently (EpdFont.cpp:224) -- the replacement
// boxes this fixes. getCardFontId() already follows the book's SD family under "Same as
// book"; this covers its other branch, where the user picked NotoSerif/NotoSans as the
// dictionary font explicitly and the book's own family is the only source of Han glyphs.
//
// Look-up only -- no allocation, no residency call -- because this runs on the render path.
// In that explicit-family case nothing extra was made resident, so the resolver hands back the
// nearest resident size, which is the reader's: correct glyphs for zero extra heap.
int cjkCapableFontId(const GfxRenderer& renderer, const int bodyFont, const char* text, const uint8_t pointSize) {
  if (!containsCjk(text) || renderer.isSdCardFont(bodyFont)) return bodyFont;
  const auto& settings = CrossPointSettings::getInstance();
  if (!settings.sdFontIdResolver) return bodyFont;
  const int id = settings.sdFontIdResolver(settings.sdFontResolverCtx, settings.getReaderSdFontFamilyName(), pointSize);
  return id != 0 ? id : bodyFont;
}

// What drawHeadword actually put on screen, so the caller can place the xN badge against the
// font and scale used rather than assuming the 18pt serif.
struct HeadwordLayout {
  int width;       // advance width of the drawn headword, including any upscale
  int lineHeight;  // line height of the drawn headword, including any upscale
  int top;         // y of its line box
  int bottom;      // y just below its glyphs' ink box (descenders included), on every path
};

// A Latin headword: the card font enlarged kLatinHeadNum/kLatinHeadDen times, shrunk to fit the
// width but never below the card size. On a TTF face each glyph is rasterized at that size
// (drawTtfGlyphScaled: crisp, no extra font size resident; per glyph, so no kerning, which does not
// show at this size). Pixel replication is too blocky for Latin, so a non-TTF face draws the word
// in the book's font at the reader size instead, which is always resident.
constexpr int kLatinHeadNum = 3;
constexpr int kLatinHeadDen = 2;

HeadwordLayout drawLatinHeadword(GfxRenderer& renderer, const int cardFont, const int bandTop, const Rect area,
                                 const std::string& word, const int maxWidth, const bool draw) {
  const int advance = renderer.getTextAdvanceWidth(cardFont, word.c_str());
  const int ascender = renderer.getFontAscenderSize(cardFont);
  if (advance > 0 && renderer.isTtfGlyph(cardFont, 'M')) {
    // Scale num/den in 64ths: kLatinHeadNum/kLatinHeadDen, less when the word is wide, not below 1.
    int num = 64 * kLatinHeadNum / kLatinHeadDen;
    num = std::max(64, std::min(num, maxWidth * 64 / advance));
    constexpr int den = 64;
    const int total = advance * num / den;
    if (draw) {
      int x = area.x + (area.width - total) / 2;
      const int space = renderer.getSpaceWidth(cardFont) * num / den;
      const auto* cursor = reinterpret_cast<const unsigned char*>(word.c_str());
      uint32_t cp;
      while ((cp = utf8NextCodepoint(&cursor))) {
        if (cp == ' ') {
          x += space;
          continue;
        }
        const int drawn = renderer.drawTtfGlyphScaled(cardFont, cp, x, bandTop, num, true, den);
        if (drawn > 0) {
          x += drawn;
        } else {
          // Not in the TTF face (a fallback glyph): draw it plain at its pen position.
          char one[5];
          one[utf8EncodeCodepoint(cp, one)] = '\0';
          renderer.drawText(cardFont, x, bandTop + (ascender * num / den - ascender), one, true);
          x += renderer.getTextAdvanceWidth(cardFont, one) * num / den;
        }
      }
    }
    return {total, renderer.getLineHeight(cardFont) * num / den, bandTop,
            bandTop + renderer.getFontInkHeight(cardFont) * num / den};
  }

  const int readerFont = CrossPointSettings::getInstance().getReaderFontId();
  const std::string fit = renderer.truncatedText(readerFont, word.c_str(), maxWidth);
  if (draw) UITheme::drawCenteredText(renderer, area, readerFont, bandTop, fit.c_str(), true);
  return {renderer.getTextWidth(readerFont, fit.c_str()), renderer.getLineHeight(readerFont), bandTop,
          bandTop + renderer.getFontInkHeight(readerFont)};
}

// Draw the card's headword centered, its line box starting at bandTop.
//
// Latin keeps the 18pt bold serif. A CJK word cannot use it: it ships no Han glyphs, and only
// the three UI font ids carry a registered CJK fallback (SdCardFontSystem.cpp:35). It is drawn
// with the card font instead, enlarged per character: rasterized at the wanted size where the
// face is TTF (drawTtfGlyphScaled, crisp at any size), else each pixel replicated 2x
// (drawGlyphScaled), as the gloss box does. Loading the family at a third point size is the
// alternative, and on the no-PSRAM boards it pins another resident .cpfont on the reader's heap.
// With `draw` false nothing is drawn: the cloze front measures where the headword would end, so
// its excerpt sits exactly where the revealed card puts it.
HeadwordLayout drawHeadword(GfxRenderer& renderer, const int bodyFont, const int bandTop, const Rect area,
                            const std::string& word, const int maxWidth, const bool draw) {
  if (!containsCjk(word.c_str())) return drawLatinHeadword(renderer, bodyFont, bandTop, area, word, maxWidth, draw);

  const int fontId = bodyFont;
  const int lineHeight = renderer.getLineHeight(fontId);
  const int ascender = renderer.getFontAscenderSize(fontId);
  const int advance = renderer.getTextAdvanceWidth(fontId, word.c_str());

  // 中's ink height at this font: the enlarged size is set by ink, as in the gloss box.
  int left = 0, inkW = 0, inkTop = 0, hanInk = 0;
  const bool metrics =
      renderer.getGlyphMetrics(fontId, 0x4E2D, EpdFontFamily::REGULAR, &left, &inkW, &inkTop, &hanInk) && hanInk > 0 &&
      ascender > 0 && advance > 0;
  const int descent = metrics ? std::max(0, hanInk - inkTop) : 0;  // ink below the baseline

  // TTF: rasterized so 中's ink is the gloss cell size, shrunk only to fit the width.
  if (metrics && renderer.isTtfGlyph(fontId, 0x4E2D)) {
    const int px = std::min(CjkCellSize::kInk, maxWidth * hanInk / advance);
    if (px >= CjkCellSize::kMinInk) {
      const int total = advance * px / hanInk;
      const int top = bandTop;
      int x = area.x + (area.width - total) / 2;
      const auto* cursor = reinterpret_cast<const unsigned char*>(word.c_str());
      uint32_t cp;
      while (draw && (cp = utf8NextCodepoint(&cursor))) {
        const int drawn = renderer.drawTtfGlyphScaled(fontId, cp, x, top, px, true, hanInk);
        x += drawn > 0 ? drawn : renderer.drawGlyphScaled(fontId, cp, x, top, std::max(1, px / hanInk), true);
      }
      return {total, lineHeight * px / hanInk, top, top + (ascender + descent) * px / hanInk};
    }
  }

  // Otherwise each pixel replicated, at the gloss box's scale for this font (2x to 3x), fewer
  // times if the word would not fit the width; below 2x the plain text is the better path (it
  // keeps the kerning and bidi handling drawText does and the per-glyph loop does not).
  int kScale = metrics ? std::clamp(CjkCellSize::kInk / hanInk, 2, CjkCellSize::kMaxScale) : 2;
  while (kScale >= 2 && advance * kScale > maxWidth) kScale--;
  if (kScale < 2) {
    if (draw) UITheme::drawCenteredText(renderer, area, fontId, bandTop, word.c_str(), true, EpdFontFamily::BOLD);
    return {renderer.getTextWidth(fontId, word.c_str(), EpdFontFamily::BOLD), lineHeight, bandTop,
            bandTop + renderer.getFontInkHeight(fontId)};
  }
  const int total = advance * kScale;
  const int top = bandTop;
  int x = area.x + (area.width - total) / 2;
  const auto* cursor = reinterpret_cast<const unsigned char*>(word.c_str());
  uint32_t cp;
  while (draw && (cp = utf8NextCodepoint(&cursor))) {
    x += renderer.drawGlyphScaled(fontId, cp, x, top, kScale, true);
  }
  return {total, lineHeight * kScale, top, top + (ascender + descent) * kScale};
}

// How one block of card text is set: font, letter tracking, line pitch.
struct TextStyle {
  int fontId;
  int8_t tracking;
  int lineHeight;
  int underlineY;  // from the line's top: below the baseline, clear of the next line
};

// Room under the baseline for the word's underline, and a line pitch that keeps it off the next
// line's glyphs whatever the card's line spacing.
TextStyle makeTextStyle(const GfxRenderer& renderer, const int fontId, const int8_t tracking, const float compression) {
  const int ascender = renderer.getFontAscenderSize(fontId);
  const int natural = renderer.getLineHeight(fontId);
  // Below the lowest ink: Latin descenders, and CJK glyphs, which sit lower than the baseline.
  int descent = 0;
  const auto& fonts = renderer.getFontMap();
  const auto family = fonts.find(fontId);
  for (const uint32_t cp : {uint32_t{'g'}, uint32_t{0x4E2D}, uint32_t{0x308B}}) {  // g 中 る
    // Only what the font carries: a probe of a missing one measures the replacement box and
    // files it as a missing glyph.
    if (family == fonts.end() || !family->second.hasCodepoint(cp)) continue;
    int left = 0, width = 0, inkTop = 0, inkH = 0;
    if (renderer.getGlyphMetrics(fontId, cp, EpdFontFamily::REGULAR, &left, &width, &inkTop, &inkH) && inkH > 0) {
      descent = std::max(descent, inkH - inkTop);
    }
  }
  constexpr int kInkGap = 3;
  const int underlineY = ascender + std::max(std::max(2, (natural - ascender) / 2), descent + kInkGap);
  constexpr int kUnderline = 2, kClear = 4;
  const int pitch = std::max(renderer.getLineHeight(fontId, compression), underlineY + kUnderline + kClear);
  return TextStyle{fontId, tracking, pitch, underlineY};
}

// Closing punctuation that may not start a line (kinsoku): it hangs past the line's end instead.
bool noLineStart(const uint32_t cp) {
  switch (cp) {
    case 0x3001:
    case 0x3002:
    case 0xFF0C:
    case 0xFF0E:
    case 0xFF01:
    case 0xFF1F:
    case 0x300D:
    case 0x300F:
    case 0xFF09:
    case 0x3011:
    case 0x3009:
    case 0x300B:
    case 0x30FC:
    case 0x2026:
    case 0x30FB:
    case 0xFF1A:
    case 0xFF1B:
    case ',':
    case '.':
    case ')':
    case '!':
    case '?':
    case ';':
    case ':':
      return true;
    default:
      return false;
  }
}

// Longest single line the wrapper holds. A line is never wider than the screen, so this bounds
// one line, not the excerpt: ~60 CJK characters or ~190 Latin ones.
constexpr int kLineMax = 192;
// Render task only (the card face is drawn under the render lock), so one static buffer serves
// every line without putting it on the stack.
char lineBuf[kLineMax + 1];
// Per lineBuf byte, its offset in the wrapped text; -1 for a space the wrapper put back.
int16_t lineSrc[kLineMax + 1];

// One furigana annotation of the sentence: its base [start, end) in the plain text (annotations
// stripped) and its reading in the stored excerpt.
struct RubySpan {
  int16_t start;
  int16_t end;
  const char* reading;
  int readingLen;
};
constexpr int kMaxRubySpans = 48;
RubySpan rubySpans[kMaxRubySpans];
int rubySpanCount = 0;
// The sentence without its annotations.
char plainBuf[FlashcardDeck::EXCERPT_MAX + 1];

void collectRubySpan(void*, const int baseStart, const int baseEnd, const char* reading, const int readingLen) {
  if (rubySpanCount >= kMaxRubySpans || readingLen <= 0) return;
  rubySpans[rubySpanCount++] = {static_cast<int16_t>(baseStart), static_cast<int16_t>(baseEnd), reading, readingLen};
}

// Offset `off` falls inside a reading's base, where a line may not break.
bool insideRuby(const RubySpan* spans, const int count, const int off) {
  for (int i = 0; i < count; i++) {
    if (spans[i].start < off && off < spans[i].end) return true;
  }
  return false;
}

int textAdvance(const GfxRenderer& renderer, const TextStyle& st, const char* text) {
  return renderer.getTextAdvanceX(st.fontId, text, EpdFontFamily::REGULAR, st.tracking);
}

// Greedy wrap of [text, text + len) to `maxWidth`: `emit(line, lineLen)` is called once per line,
// with the line in lineBuf (null-terminated). A token breaks at a space or at a CJK break
// opportunity (the rule layout applies, ParsedText.cpp:150); a space goes back in only where the
// source had one. Returns the number of lines.
// A reading's base (`spans`) is kept on one line.
template <typename Emit>
int wrapLines(const GfxRenderer& renderer, const TextStyle& st, const char* text, const int len, const int maxWidth,
              const RubySpan* spans, const int spanCount, Emit&& emit) {
  int lineLen = 0;
  int lines = 0;
  const auto put = [&](const int at, const char* from, const int n) {
    memcpy(lineBuf + at, from, static_cast<size_t>(n));
    for (int k = 0; k < n; k++) lineSrc[at + k] = static_cast<int16_t>(from - text + k);
  };
  const auto flush = [&]() {
    if (lineLen == 0) return;
    lineBuf[lineLen] = '\0';
    emit(lineBuf, lineLen);
    lines++;
    lineLen = 0;
  };

  const char* p = text;
  const char* const end = text + len;
  bool joinWithSpace = false;
  while (p < end && *p) {
    if (*p == ' ') {
      while (p < end && *p == ' ') p++;
      joinWithSpace = true;
      continue;
    }
    const char* wordStart = p;
    const auto* cursor = reinterpret_cast<const unsigned char*>(p);
    uint32_t cp;
    while (reinterpret_cast<const char*>(cursor) < end && (cp = utf8NextCodepoint(&cursor))) {
      p = reinterpret_cast<const char*>(cursor);
      if (p >= end || *p == '\0' || *p == ' ') break;
      if (spanCount > 0 && insideRuby(spans, spanCount, static_cast<int>(p - text))) continue;
      const auto* peek = cursor;
      if (utf8IsCjkBreakable(cp) || utf8IsCjkBreakable(utf8NextCodepoint(&peek))) break;
    }
    int wordLen = static_cast<int>(p - wordStart);
    // A single token longer than a line (no break opportunity at all): keep whole codepoints.
    if (wordLen > kLineMax) {
      wordLen = kLineMax;
      while (wordLen > 0 && (static_cast<unsigned char>(wordStart[wordLen]) & 0xC0) == 0x80) wordLen--;
    }

    const bool space = lineLen > 0 && joinWithSpace;
    if (lineLen + (space ? 1 : 0) + wordLen > kLineMax) flush();
    const int saved = lineLen;
    if (lineLen > 0 && joinWithSpace) {
      lineSrc[lineLen] = -1;
      lineBuf[lineLen++] = ' ';
    }
    put(lineLen, wordStart, wordLen);
    lineLen += wordLen;
    lineBuf[lineLen] = '\0';
    const auto* first = reinterpret_cast<const unsigned char*>(wordStart);
    const bool hangs = !(lineLen > saved && lineBuf[saved] == ' ') && noLineStart(utf8NextCodepoint(&first));
    if (saved > 0 && !hangs && textAdvance(renderer, st, lineBuf) > maxWidth) {
      lineLen = saved;  // the candidate overflowed: emit the line without it, start a new one
      flush();
      put(0, wordStart, wordLen);
      lineLen = wordLen;
    }
    joinWithSpace = false;
  }
  flush();
  return lines;
}

int codepointCount(const char* s, const int len) {
  int n = 0;
  for (int i = 0; i < len; i++) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) n++;
  }
  return n;
}

// Underline each case-insensitive occurrence of `hl` in `line`, drawn with its pen origin at
// `startX`. Both span endpoints are measured as cumulative prefixes from the line start so they
// match drawText's own layout (kerning, tracking); measuring the word alone would drop the
// boundary kern and drift. `mask` white-boxes the word first (the cloze blank).
void underlineMatches(const GfxRenderer& renderer, const TextStyle& st, char* line, const int lineLen, const int startX,
                      const int top, const char* hl, const int hlLen, const bool mask) {
  if (hlLen == 0) return;
  for (int i = 0; i + hlLen <= lineLen;) {
    // Never start a match on a UTF-8 continuation byte: this scan is byte-wise.
    if ((static_cast<unsigned char>(line[i]) & 0xC0) == 0x80) {
      i++;
      continue;
    }
    bool match = true;
    for (int k = 0; k < hlLen; k++) {
      if (std::tolower(static_cast<unsigned char>(line[i + k])) != std::tolower(static_cast<unsigned char>(hl[k]))) {
        match = false;
        break;
      }
    }
    if (!match) {
      i++;
      continue;
    }
    const char saveStart = line[i];
    line[i] = '\0';
    int penX = startX + textAdvance(renderer, st, line);
    line[i] = saveStart;
    // drawText puts the tracking gap between two adjacent glyphs, never after a space.
    if (i > 0 && line[i - 1] != ' ') penX += st.tracking;
    const char saveEnd = line[i + hlLen];
    line[i + hlLen] = '\0';
    int inkMinX = 0, inkMaxX = 0;
    renderer.getTextInkBounds(st.fontId, line + i, &inkMinX, &inkMaxX);
    line[i + hlLen] = saveEnd;
    const int ulX = penX + inkMinX;
    const int ulW = inkMaxX - inkMinX + st.tracking * std::max(0, codepointCount(hl, hlLen) - 1);
    if (mask) renderer.fillRect(ulX - 2, top, ulW + 4, st.lineHeight, false);
    renderer.fillRect(ulX, top + st.underlineY, ulW, 2, true);
    if (wordBoxCount < kMaxWordBoxes) {
      wordBoxes[wordBoxCount++] = WordBox{static_cast<int16_t>(ulX), static_cast<int16_t>(top),
                                          static_cast<int16_t>(ulW), static_cast<int16_t>(st.underlineY + 2)};
    }
    i += hlLen;
  }
}

// Pen x of lineBuf byte `i` on a line drawn from `startX` (tracking included, as underlineMatches).
int penAt(const GfxRenderer& renderer, const TextStyle& st, const int lineLen, const int startX, const int i) {
  if (i <= 0) return startX;
  const char save = lineBuf[i];
  lineBuf[i] = '\0';
  int x = startX + textAdvance(renderer, st, lineBuf);
  lineBuf[i] = save;
  if (i < lineLen && lineBuf[i - 1] != ' ') x += st.tracking;
  return x;
}

// Some case-insensitive occurrence of `hl` in lineBuf overlaps bytes [a, b).
bool highlightOverlaps(const int lineLen, const char* hl, const int hlLen, const int a, const int b) {
  if (hlLen == 0) return false;
  for (int i = 0; i + hlLen <= lineLen; i++) {
    int k = 0;
    while (k < hlLen && std::tolower(static_cast<unsigned char>(lineBuf[i + k])) ==
                            std::tolower(static_cast<unsigned char>(hl[k]))) {
      k++;
    }
    if (k == hlLen && i < b && a < i + hlLen) return true;
  }
  return false;
}

// The readings over lineBuf's bases, half size, centred over each base as the reader sets them
// (TextBlock: ascender / 6 above the base's ascender), never overlapping the one before. Under the
// cloze blank (`mask`) the word's reading is left out: it would give the answer away.
void drawRubyLine(GfxRenderer& renderer, const TextStyle& st, const int lineLen, const int startX, const int baseY,
                  const RubySpan* spans, const int spanCount, const char* hl, const int hlLen, const bool mask) {
  const int ascender = renderer.getFontAscenderSize(st.fontId);
  const int rubyY = baseY - ascender - ascender / 6;
  int prevEnd = INT32_MIN;
  for (int r = 0; r < spanCount; r++) {
    int a = -1, b = -1;
    for (int i = 0; i < lineLen; i++) {
      if (lineSrc[i] >= spans[r].start && lineSrc[i] < spans[r].end) {
        if (a < 0) a = i;
        b = i + 1;
      }
    }
    if (a < 0) continue;
    if (mask && highlightOverlaps(lineLen, hl, hlLen, a, b)) continue;
    char reading[64];
    if (spans[r].readingLen >= static_cast<int>(sizeof(reading))) continue;
    memcpy(reading, spans[r].reading, static_cast<size_t>(spans[r].readingLen));
    reading[spans[r].readingLen] = '\0';
    const int x0 = penAt(renderer, st, lineLen, startX, a);
    const int x1 = penAt(renderer, st, lineLen, startX, b);
    const int w = renderer.getTextAdvanceX(st.fontId, reading, EpdFontFamily::SUP, st.tracking);
    const int x = std::max(x0 + (x1 - x0 - w) / 2, prevEnd);
    renderer.drawText(st.fontId, x, rubyY, reading, true, EpdFontFamily::SUP, BidiUtils::BidiBaseDir::AUTO,
                      st.tracking);
    prevEnd = x + w;
  }
}

// Set [text, text + len) from `top` within `area`, each line centered under the headword, and
// return the y after the last line. With readings (`spans`), every line gets the band above it
// that the reader gives a ruby line, so all rows keep one pitch.
int drawBlock(GfxRenderer& renderer, const TextStyle& st, const int top, const int bottom, const Rect area,
              const char* text, const int len, const char* hl, const bool mask, const RubySpan* spans = nullptr,
              const int spanCount = 0) {
  const int pad = UITheme::getInstance().getMetrics().contentSidePadding;
  const int maxWidth = area.width - 2 * pad;
  const int hlLen = hl ? static_cast<int>(strlen(hl)) : 0;
  const int ascender = renderer.getFontAscenderSize(st.fontId);
  const int band = spanCount > 0 ? ascender / 2 + ascender / 6 : 0;
  int y = top;
  wrapLines(renderer, st, text, len, maxWidth, spans, spanCount, [&](const char* line, const int lineLen) {
    if (y + band + st.lineHeight <= bottom) {
      const int baseY = y + band;
      const int x = area.x + (area.width - textAdvance(renderer, st, line)) / 2;
      renderer.drawText(st.fontId, x, baseY, line, true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO,
                        st.tracking);
      if (spanCount > 0) drawRubyLine(renderer, st, lineLen, x, baseY, spans, spanCount, hl, hlLen, mask);
      underlineMatches(renderer, st, lineBuf, lineLen, x, baseY, hl, hlLen, mask);
    }
    y += band + st.lineHeight;
  });
  return y;
}

// Draw the card's chapter title (if any) as a small footer just above the button
// hints. No-op when the chapter is empty.
void drawChapterFooter(GfxRenderer& renderer, int contentBottom, const Rect area, const std::string& chapter) {
  if (chapter.empty()) return;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int y = contentBottom - metrics.listRowHeight;

  // The chapter field may carry a trailing in-chapter page token "X/Y". When present the
  // title goes flush-left and the token flush-right, otherwise the title is centered.
  const char* ch = chapter.c_str();
  const int len = static_cast<int>(chapter.size());
  int sp = -1;
  const bool hasPage = FlashcardDeck::parseChapterPage(ch, len, &sp, nullptr, nullptr);

  // Rendered to match the reader's status-bar chapter title: SMALL_FONT_ID,
  // ellipsis-truncated, then dimmed to a grey checkerboard stipple so the footer
  // recedes from the card body (see BaseTheme::drawStatusBar).
  const int margin = metrics.contentSidePadding;
  const int sw = area.width;
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);

  if (!hasPage) {  // legacy / no page token: centered title, full-width budget
    const std::string trunc = renderer.truncatedText(SMALL_FONT_ID, ch, sw - 2 * margin);
    const int w = renderer.getTextWidth(SMALL_FONT_ID, trunc.c_str());
    UITheme::drawCenteredText(renderer, area, SMALL_FONT_ID, y, trunc.c_str(), true);
    renderer.dimRegionCheckerboard(area.x + (sw - w) / 2, y, w, lineH);
    return;
  }

  // title = bytes [0, sp); page = bytes (sp, len). title may be empty (book with
  // no TOC chapter, where only " X/Y" was stored).
  char titleBuf[FlashcardDeck::CHAPTER_MAX + 1];
  const int titleLen = sp;  // bytes before the space
  memcpy(titleBuf, ch, static_cast<size_t>(titleLen));
  titleBuf[titleLen] = '\0';
  const char* pageBuf = ch + sp + 1;  // null-terminated tail of chapter

  // Chapter title flush-left, page token flush-right at the screen margin. The
  // title is truncated to the gap before the page token so the two never overlap
  // (book-style footer). Both use SMALL_FONT_ID so they share a baseline.
  constexpr int kGap = 10;  // min clearance between title and page token
  const int wPage = renderer.getTextWidth(SMALL_FONT_ID, pageBuf);

  if (titleLen > 0) {
    const int titleMax = sw - 2 * margin - wPage - kGap;
    if (titleMax > 0) {
      const std::string trunc = renderer.truncatedText(SMALL_FONT_ID, titleBuf, titleMax);
      const int w = renderer.getTextWidth(SMALL_FONT_ID, trunc.c_str());
      renderer.drawText(SMALL_FONT_ID, area.x + margin, y, trunc.c_str(), true);
      renderer.dimRegionCheckerboard(area.x + margin, y, w, lineH);
    }
  }
  renderer.drawText(SMALL_FONT_ID, area.x + sw - margin - wPage, y, pageBuf, true);
}

// Most of the codepoints in [text, text + len) are CJK.
bool mostlyCjk(const char* text, const int len) {
  int cjk = 0, total = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  const auto* end = p + len;
  uint32_t cp;
  while (p < end && (cp = utf8NextCodepoint(&p))) {
    if (cp == ' ') continue;
    total++;
    if (utf8IsCjkCodepoint(cp)) cjk++;
  }
  return total > 0 && cjk * 2 > total;
}

// The block is in another language than the book: CJK text in a Latin book, or the reverse.
bool otherLanguage(const char* text, const int len) {
  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Chinese) || lang == static_cast<uint8_t>(DictLang::Japanese);
  return mostlyCjk(text, len) != cjkBook;
}

// The font for card text in another language (Text Settings > Cards > Other Font Size). Falls
// back to the card font whenever that size is not resident: the book's own other-language size
// lives in its size table (vector reader fonts only), a fixed size in its own face
// (SdCardFontSystem::ensureCardOtherSize). Both are the book's family, like the card font.
int otherLanguageFontId(const int cardFont, const uint8_t cardPt) {
  const auto& settings = CrossPointSettings::getInstance();
  const uint8_t v = settings.effectiveCardOtherFontPointSize();
  if (v == CrossPointSettings::CARD_OTHER_SAME_AS_CARD) return cardFont;
  const int readerId = settings.getReaderFontId();
  if (!BookFontSizes::vectorActive(readerId)) return cardFont;
  const uint8_t pt = v == CrossPointSettings::CARD_OTHER_SAME_AS_BOOK ? BookFontSizes::reservedPt() : v;
  if (pt == 0 || pt == cardPt) return cardFont;
  if (pt == BookFontSizes::vectorReaderPt()) return readerId;
  if (const int id = BookFontSizes::fontIdForPt(readerId, pt)) return id;
  if (const int id = sdFontSystem.cardOtherFontId(pt)) return id;
  return cardFont;
}

}  // namespace

namespace FlashcardCardFace {

void render(GfxRenderer& renderer, int contentTop, int contentBottom, int left, int width, const std::string& word,
            const std::string& excerpt, const std::string& chapter, bool showWord, uint32_t lookupCount,
            const int placeIndex, const int placeCount) {
  wordBoxCount = 0;
  const Rect area{left, contentTop, width, contentBottom - contentTop};
  const auto& settings = CrossPointSettings::getInstance();
  const uint8_t cardPt = settings.getCardPointSize();
  const int cardFont = settings.getCardFontId();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // The source sentence, then (bilingual books) the translation after FlashcardDeck::kTranslationSep.
  const int sourceLen = FlashcardDeck::sourceLength(excerpt.c_str(), static_cast<int>(excerpt.size()));
  const bool hasTranslation = sourceLen < static_cast<int>(excerpt.size());
  // The sentence's furigana (FlashcardDeck::kRubyOpen) apart from its text: everything below
  // matches and wraps the plain text.
  rubySpanCount = 0;
  const int plainLen =
      FlashcardDeck::stripRuby(excerpt.c_str(), sourceLen, plainBuf, FlashcardDeck::EXCERPT_MAX, collectRubySpan);

  const int otherFont = otherLanguageFontId(cardFont, cardPt);
  // Each block in the card size, or the Other Font Size when it is not in the book's language.
  const auto styleFor = [&](const char* text, const int len) {
    const int base = otherLanguage(text, len) ? otherFont : cardFont;
    const int font = cjkCapableFontId(renderer, base, text, cardPt);
    return makeTextStyle(renderer, font, settings.getCardCharacterSpacing(), settings.getCardLineCompression());
  };
  const TextStyle body = styleFor(plainBuf, plainLen);
  const int bodyFont = body.fontId;

  // Word header, drawn only when the answer is shown. The cloze front measures it without
  // drawing, so the excerpt below keeps the same position either way.
  const int wordY = contentTop + metrics.listRowHeight;
  const int headFont = cjkCapableFontId(renderer, cardFont, word.c_str(), cardPt);
  const HeadwordLayout head =
      drawHeadword(renderer, headFont, wordY, area, word, width - 2 * metrics.contentSidePadding, showWord);
  // Small "xN" lookup-count badge just right of the centered word, only when > 1.
  // Small font + bottom-aligned so it reads as a subtle annotation, not a second word.
  if (showWord && lookupCount > 1) {
    char cbuf[12];
    snprintf(cbuf, sizeof(cbuf), "x%lu", static_cast<unsigned long>(lookupCount));
    const int gap = renderer.getTextWidth(NOTOSANS_18_FONT_ID, "  ", EpdFontFamily::BOLD);  // ~2 word-spaces
    const int x = left + (width + head.width) / 2 + gap;  // right edge of the centered word + the gap
    const int dy = head.lineHeight - renderer.getLineHeight(SMALL_FONT_ID);
    renderer.drawText(SMALL_FONT_ID, x, head.top + dy, cbuf, true);
  }

  // Stop above the chapter footer, and above the place dots when there are several places.
  constexpr int kDot = 8;
  constexpr int kDotGap = 8;
  const int dotsY = contentBottom - metrics.listRowHeight - kDot - kDotGap / 2;
  const int textBottom = placeCount > 1 ? dotsY - kDotGap : contentBottom - metrics.listRowHeight;
  if (placeCount > 1) {
    const int dotsW = placeCount * kDot + (placeCount - 1) * kDotGap;
    int x = left + (width - dotsW) / 2;
    for (int i = 0; i < placeCount; i++, x += kDot + kDotGap) {
      if (i == placeIndex) {
        renderer.fillRect(x, dotsY, kDot, kDot, true);
      } else {
        renderer.drawRect(x, dotsY, kDot, kDot, true);
      }
    }
  }
  // The same gap below the headword for every language and headword path: measured from its
  // ink, three quarters of a body line.
  const int excerptTop = head.bottom + body.lineHeight * 3 / 4;
  if (plainLen > 0) {
    // Mark the word as the page printed it, which is not always the headword: a "Did you mean?"
    // lookup files the card under the suggestion ("pontificate") while the excerpt keeps the
    // printed form ("pontifications"). Falls back to the headword when nothing is recovered.
    char surfaceBuf[64];
    const char* highlight = word.c_str();
    int surfaceLen = 0;
    const char* surface =
        FlashcardDeck::findSurfaceForm(word.c_str(), static_cast<int>(word.size()), plainBuf, plainLen, &surfaceLen);
    if (surface && surfaceLen > 0 && surfaceLen < static_cast<int>(sizeof(surfaceBuf))) {
      memcpy(surfaceBuf, surface, static_cast<size_t>(surfaceLen));
      surfaceBuf[surfaceLen] = '\0';
      highlight = surfaceBuf;
    }

    // Excerpt with the word underlined in context; masked (white-boxed) when hidden.
    int y = drawBlock(renderer, body, excerptTop, textBottom, area, plainBuf, plainLen, highlight,
                      /*mask=*/!showWord, rubySpans, rubySpanCount);

    if (hasTranslation) {
      // The book's own translation of the sentence, set apart by half a line.
      const char* trText = excerpt.c_str() + sourceLen + FlashcardDeck::kTranslationSepLen;
      const int trLen = static_cast<int>(excerpt.size()) - sourceLen - FlashcardDeck::kTranslationSepLen;
      const TextStyle trStyle = styleFor(trText, trLen);
      const int trTop = y + body.lineHeight / 2;
      if (trLen > 0 && trTop + trStyle.lineHeight <= textBottom) {
        drawBlock(renderer, trStyle, trTop, textBottom, area, trText, trLen, nullptr, false);
      }
    }
  } else if (!showWord) {
    // No excerpt to blank into: fall back to a centered "____" placeholder.
    UITheme::drawCenteredText(renderer, area, bodyFont, excerptTop, "____");
  }

  drawChapterFooter(renderer, contentBottom, area, chapter);
}

bool underlinedWordAt(const int x, const int y, const int slack) {
  for (int i = 0; i < wordBoxCount; ++i) {
    const WordBox& b = wordBoxes[i];
    if (x >= b.x - slack && x < b.x + b.w + slack && y >= b.y - slack && y < b.y + b.h + slack) return true;
  }
  return false;
}

}  // namespace FlashcardCardFace
