#include "EpdFont.h"

#include <Utf8.h>

#include <algorithm>

#include "MissingGlyphLog.h"

void EpdFont::getTextBounds(const char* string, const int startX, const int startY, int* minX, int* minY, int* maxX,
                            int* maxY) const {
  *minX = startX;
  *minY = startY;
  *maxX = startX;
  *maxY = startY;

  if (*string == '\0') {
    return;
  }

  int lastBaseX = startX;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap
  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&string)))) {
    const bool isCombining = utf8IsCombiningMark(cp);

    if (!isCombining) {
      cp = applyLigatures(cp, string);
    }

    EpdGlyph scratch;
    const EpdGlyph* glyph = getGlyphMetrics(cp, scratch);
    if (!glyph) {
      // Keep cursor movement stable when a base glyph is missing, but don't attach subsequent
      // combining marks to stale base metrics.
      if (!isCombining) {
        lastBaseX += fp4::toPixel(prevAdvanceFP);  // flush pending advance before resetting
        prevCp = 0;
        prevAdvanceFP = 0;
        lastBaseLeft = 0;
        lastBaseWidth = 0;
        lastBaseTop = 0;
      }
      continue;
    }

    const combiningMark::Anchor anchor = combiningMark::anchorFor(cp);
    const int raiseBy = isCombining ? combiningMark::raiseAboveBase(anchor, glyph->top, glyph->height, lastBaseTop) : 0;

    if (!isCombining && prevCp != 0) {
      const auto kernFP = getKerning(prevCp, cp);  // 4.4 fixed-point kern
      lastBaseX += fp4::toPixel(prevAdvanceFP + kernFP);
    }

    const int glyphBaseX = isCombining ? combiningMark::anchorOver(anchor, lastBaseX, lastBaseLeft, lastBaseWidth,
                                                                   glyph->left, glyph->width)
                                       : lastBaseX;
    const int glyphBaseY = startY - raiseBy;

    *minX = std::min(*minX, glyphBaseX + glyph->left);
    *maxX = std::max(*maxX, glyphBaseX + glyph->left + glyph->width);
    *minY = std::min(*minY, glyphBaseY + glyph->top - glyph->height);
    *maxY = std::max(*maxY, glyphBaseY + glyph->top);

    if (!isCombining) {
      lastBaseLeft = glyph->left;
      lastBaseWidth = glyph->width;
      lastBaseTop = glyph->top;
      prevAdvanceFP = glyph->advanceX;  // 12.4 fixed-point
      prevCp = cp;
    }
  }
}

void EpdFont::getTextDimensions(const char* string, int* w, int* h) const {
  int minX = 0, minY = 0, maxX = 0, maxY = 0;

  getTextBounds(string, 0, 0, &minX, &minY, &maxX, &maxY);

  *w = maxX - minX;
  *h = maxY - minY;
}

int EpdFont::getAdvanceWidth(const char* string) const {
  if (string == nullptr || *string == '\0') return 0;

  // Mirror getTextBounds' pen advance exactly (same fp4 snapping + kerning), but
  // track only the cursor -- the position drawText would place each glyph's origin.
  int cursor = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point
  uint32_t prevCp = 0;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&string)))) {
    if (utf8IsCombiningMark(cp)) continue;  // combining marks don't advance the pen

    cp = applyLigatures(cp, string);
    EpdGlyph scratch;
    const EpdGlyph* glyph = getGlyph(cp, scratch);
    if (!glyph) {
      cursor += fp4::toPixel(prevAdvanceFP);  // flush pending advance, reset pair state
      prevCp = 0;
      prevAdvanceFP = 0;
      continue;
    }
    if (prevCp != 0) {
      const auto kernFP = getKerning(prevCp, cp);  // 4.4 fixed-point kern
      cursor += fp4::toPixel(prevAdvanceFP + kernFP);
    }
    prevAdvanceFP = glyph->advanceX;  // 12.4 fixed-point
    prevCp = cp;
  }
  cursor += fp4::toPixel(prevAdvanceFP);  // flush the final glyph's advance
  return cursor;
}

void EpdFont::getInkExtents(const char* string, int* minX, int* maxX) const {
  int mnX = 0, mnY = 0, mxX = 0, mxY = 0;
  getTextBounds(string, 0, 0, &mnX, &mnY, &mxX, &mxY);
  *minX = mnX;
  *maxX = mxX;
}

// Split form: the search touches only the codepoint array. See EpdFontData::kernLeftCodepoints.
static uint8_t lookupKernClassSplit(const uint16_t* codepoints, const uint8_t* classIds, const uint16_t count,
                                    const uint32_t cp) {
  if (!codepoints || count == 0 || cp > 0xFFFF) {
    return 0;
  }
  const auto target = static_cast<uint16_t>(cp);
  const uint16_t* end = codepoints + count;
  const auto it = std::lower_bound(codepoints, end, target);
  return (it != end && *it == target) ? classIds[it - codepoints] : 0;
}

static uint8_t lookupKernClass(const EpdKernClassEntry* entries, const uint16_t count, const uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) {
    return 0;
  }

  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;

  // lower_bound: exact-key lookup. Finds the first entry with codepoint >= target,
  // then the equality check confirms an exact match exists.
  const auto it = std::lower_bound(
      entries, end, target, [](const EpdKernClassEntry& entry, uint16_t value) { return entry.codepoint < value; });

  if (it != end && it->codepoint == target) {
    return it->classId;
  }

  return 0;
}

int8_t EpdFont::getKerning(const uint32_t leftIn, const uint32_t rightIn) const {
  const uint32_t leftCp = syntheticGlyph::drawnAs(leftIn);
  const uint32_t rightCp = syntheticGlyph::drawnAs(rightIn);
  if (utf8IsCjkBreakable(leftCp) || utf8IsCjkBreakable(rightCp)) {
    return 0;
  }
  // Handler-backed fonts (TTF via FreeInkFont) carry no static class tables; their kerning
  // comes from the face's own GPOS/kern at query time.
  if (data->kernHandler) {
    return data->kernHandler(data->glyphMissCtx, leftCp, rightCp);
  }
  if (!data->kernMatrix && !data->kernRowOffsets) {
    return 0;
  }
  if (!data->kernLeftClasses && !data->kernLeftCodepoints) {
    return 0;
  }
  // Built-in fonts carry the split arrays, SD-card fonts the packed ones; never both.
  const bool split = data->kernLeftCodepoints != nullptr;
  const uint8_t lc =
      split ? lookupKernClassSplit(data->kernLeftCodepoints, data->kernLeftClassIds, data->kernLeftEntryCount, leftCp)
            : lookupKernClass(data->kernLeftClasses, data->kernLeftEntryCount, leftCp);
  if (lc == 0) return 0;
  const uint8_t rc = split ? lookupKernClassSplit(data->kernRightCodepoints, data->kernRightClassIds,
                                                  data->kernRightEntryCount, rightCp)
                           : lookupKernClass(data->kernRightClasses, data->kernRightEntryCount, rightCp);
  if (rc == 0) return 0;

  // Sparse (built-in fonts): scan the row. Linear rather than binary — rows hold ~15 entries on
  // average, short enough that the scan measured faster (worst-case mix +11% over dense against
  // +19% for std::lower_bound), and it should widen on hardware that reads these arrays through
  // a flash cache, since the scan walks forwards through a cache line.
  if (data->kernRowOffsets) {
    const uint16_t begin = data->kernRowOffsets[lc - 1];
    const uint16_t end = data->kernRowOffsets[lc];
    const auto target = static_cast<uint8_t>(rc - 1);
    const uint8_t* cols = data->kernSparseCols;
    for (uint16_t i = begin; i < end; i++) {
      if (cols[i] == target) return data->kernSparseValues[i];
      if (cols[i] > target) break;  // sorted ascending, so past the target means absent
    }
    return 0;
  }

  // Dense (SD-card fonts, mapped straight out of the .cpfont).
  return data->kernMatrix[(lc - 1) * data->kernRightClassCount + (rc - 1)];
}

// Arabic contextual joining (including Lam-Alef) is resolved earlier by
// do_shape() in MiniBidi, which emits presentation forms in visual order.
// Font GSUB ligatures must not run a second pass over that output: a shaped
// Alef+Lam ("…ال…") is FEDF+FE8E, which the font's Lam-Alef pairs would
// wrongly re-collapse into FEFB/FEFC — transposing the letters (e.g. کسالت →
// کسلات). Latin ligatures (ff/fi/fl) key off ASCII and are unaffected.
static inline bool isArabicPresentationForm(const uint32_t cp) {
  return (cp >= 0xFB50 && cp <= 0xFDFF) || (cp >= 0xFE70 && cp <= 0xFEFF);
}

uint32_t EpdFont::getLigature(const uint32_t leftCp, const uint32_t rightCp) const {
  const auto* pairs = data->ligaturePairs;
  const auto count = data->ligaturePairCount;
  if (!pairs || count == 0 || leftCp > 0xFFFF || rightCp > 0xFFFF) {
    return 0;
  }
  if (isArabicPresentationForm(leftCp) || isArabicPresentationForm(rightCp)) {
    return 0;
  }

  const uint32_t key = (leftCp << 16) | rightCp;
  const auto* end = pairs + count;

  // lower_bound: exact-key lookup. Finds the first entry with pair >= key,
  // then the equality check confirms an exact match exists.
  const auto it =
      std::lower_bound(pairs, end, key, [](const EpdLigaturePair& pair, uint32_t value) { return pair.pair < value; });

  if (it != end && it->pair == key) {
    return it->ligatureCp;
  }

  return 0;
}

uint32_t EpdFont::applyLigatures(uint32_t cp, const char*& text) const {
  if (!data->ligaturePairs || data->ligaturePairCount == 0) {
    return cp;
  }
  while (true) {
    const auto saved = reinterpret_cast<const uint8_t*>(text);
    const uint32_t nextCp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text));
    if (nextCp == 0) break;
    const uint32_t lig = getLigature(cp, nextCp);
    if (lig == 0) {
      text = reinterpret_cast<const char*>(saved);
      break;
    }
    cp = lig;
  }
  return cp;
}

const EpdGlyph* EpdFont::findGlyph(const uint32_t cp, EpdGlyph& scratch, uint32_t* index) const {
  if (index) *index = GLYPH_INDEX_NONE;
  const int count = data->intervalCount;
  if (count == 0 && !data->glyphMissHandler) return nullptr;

  if (count > 0) {
    const EpdUnicodeInterval* intervals = data->intervals;
    const auto* end = intervals + count;

    // upper_bound: range lookup. Finds the first interval with first > cp, so the
    // interval just before it is the last one with first <= cp. That's the only
    // candidate that could contain cp. Then we verify cp <= candidate.last.
    const auto it = std::upper_bound(
        intervals, end, cp, [](uint32_t value, const EpdUnicodeInterval& interval) { return value < interval.first; });

    if (it != intervals) {
      const auto& interval = *(it - 1);
      if (cp <= interval.last) {
        const uint32_t i = interval.offset + (cp - interval.first);
        if (index) *index = i;
        return &data->glyphAt(i, scratch);
      }
    }
  }

  // Codepoint not in interval table — try on-demand loading (SD card fonts).
  if (data->glyphMissHandler) return data->glyphMissHandler(data->glyphMissCtx, cp);
  return nullptr;
}

namespace {
struct ScriptSample {
  uint32_t first;
  uint32_t last;
  uint32_t sample;  // a common letter of the script: a font with the script has it
  const char* name;
};
constexpr ScriptSample kScripts[] = {
    {0x0000, 0x024F, 'a', "Latin"},
    {0x1E00, 0x1EFF, 'a', "Latin"},
    {0x0370, 0x03FF, 0x03B1, "Greek"},
    {0x0400, 0x04FF, 0x0430, "Cyrillic"},
    {0x0590, 0x05FF, 0x05D0, "Hebrew"},
    {0x0600, 0x06FF, 0x0627, "Arabic"},
    {0x0900, 0x097F, 0x0915, "Devanagari"},
    {0x0E00, 0x0E7F, 0x0E01, "Thai"},
    {0x3040, 0x309F, 0x3042, "Hiragana"},
    {0x30A0, 0x30FF, 0x30A2, "Katakana"},
    {0x3000, 0x303F, 0x3002, "CJK punctuation"},
    {0xFF00, 0xFFEF, 0xFF0C, "Fullwidth"},
    {0x1100, 0x11FF, 0xAC00, "Hangul"},
    {0xAC00, 0xD7AF, 0xAC00, "Hangul"},
};

bool isSymbolBlock(const uint32_t cp) {
  return (cp >= 0x2000 && cp <= 0x2BFF) || (cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0xE000 && cp <= 0xF8FF);
}

bool isHan(const uint32_t cp) {
  return (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) ||
         (cp >= 0x20000 && cp <= 0x3134F);
}
}  // namespace

void EpdFont::recordMissing(const uint32_t cp) const {
  if (MissingGlyphLog::contains(this, cp)) return;
  MissingGlyphLog::Entry entry{this, cp, MissingGlyphLog::Kind::Other, nullptr};
  if (isHan(cp)) {
    // 一 is in every CJK font; 这 only in fonts that carry simplified Chinese, so a Japanese or
    // traditional-only font lacking it is the wrong font for the book, not missing one character.
    entry.script = "Han";
    if (!hasCodepoint(0x4E00)) {
      entry.kind = MissingGlyphLog::Kind::Script;
    } else if (!hasCodepoint(0x8FD9)) {
      entry.kind = MissingGlyphLog::Kind::Script;
      entry.script = "Han (simplified)";
    } else {
      entry.kind = MissingGlyphLog::Kind::Glyph;
    }
  } else if (isSymbolBlock(cp)) {
    entry.kind = MissingGlyphLog::Kind::Symbol;
  } else {
    for (const auto& script : kScripts) {
      if (cp < script.first || cp > script.last) continue;
      entry.script = script.name;
      entry.kind = hasCodepoint(script.sample) ? MissingGlyphLog::Kind::Glyph : MissingGlyphLog::Kind::Script;
      break;
    }
  }
  MissingGlyphLog::record(entry);
  if (MissingGlyphLog::onNew) MissingGlyphLog::onNew(cp);
}

const EpdGlyph* EpdFont::getGlyph(const uint32_t cpIn, EpdGlyph& scratch, uint32_t* index) const {
  const uint32_t cp = syntheticGlyph::drawnAs(cpIn);
  if (const EpdGlyph* glyph = findGlyph(cp, scratch, index)) return glyph;
  if (cp == REPLACEMENT_GLYPH) return nullptr;
  // nullptr draws nothing and advances nothing; a stand-in glyph would have no bitmap to draw.
  if (syntheticGlyph::isInvisible(cp)) return nullptr;
  for (uint32_t alike = syntheticGlyph::lookAlike(cp); alike != 0; alike = syntheticGlyph::lookAlike(alike)) {
    if (const EpdGlyph* glyph = findGlyph(alike, scratch, index)) return glyph;
  }
  recordMissing(cp);
  return findGlyph(REPLACEMENT_GLYPH, scratch, index);
}

bool EpdFont::hasCodepoint(const uint32_t cpIn) const {
  const uint32_t cp = syntheticGlyph::drawnAs(cpIn);
  const int count = data->intervalCount;
  if (count > 0) {
    const EpdUnicodeInterval* intervals = data->intervals;
    const auto* end = intervals + count;
    const auto it = std::upper_bound(
        intervals, end, cp, [](uint32_t value, const EpdUnicodeInterval& interval) { return value < interval.first; });
    if (it != intervals && cp <= (it - 1)->last) return true;
  }

  // Interval table miss. SD card fonts only keep the current page's glyphs in
  // their interval table — ask their full RAM-resident coverage index instead.
  if (data->coverageHandler) {
    return data->coverageHandler(data->glyphMissCtx, cp);
  }
  return false;
}

const EpdGlyph* EpdFont::getGlyphMetrics(const uint32_t cpIn, EpdGlyph& scratch, uint32_t* index) const {
  const uint32_t cp = syntheticGlyph::drawnAs(cpIn);
  if (!syntheticGlyph::isSolid(cp) || hasCodepoint(cp)) return getGlyph(cp, scratch, index);

  // Match the current font's em width and ascender without allocating a bitmap.
  const EpdGlyph* emGlyph = hasCodepoint('M') ? getGlyph('M', scratch) : nullptr;
  const int ascender = data->ascender > 0 ? data->ascender : 8;
  const uint16_t advance = emGlyph && emGlyph->advanceX > 0
                               ? emGlyph->advanceX
                               : static_cast<uint16_t>(fp4::fromPixel(std::max(1, (ascender * 3 + 3) / 4)));
  const int advancePx = std::max(1, fp4::toPixel(advance));
  const bool square = cp == syntheticGlyph::BLACK_SQUARE;
  const int height = std::clamp(square ? (ascender * 2 + 2) / 3 : ascender, 1, 255);
  const int width = std::min(255, square ? std::min(height, advancePx) : advancePx);
  const int left = square ? std::max(0, (advancePx - width) / 2) : 0;
  const int top = square ? height + std::max(0, (ascender - height) / 2) : height;
  if (index) *index = GLYPH_INDEX_SOLID;
  scratch = {static_cast<uint8_t>(width),
             static_cast<uint8_t>(height),
             advance,
             static_cast<int16_t>(left),
             static_cast<int16_t>(top),
             0,
             0};
  return &scratch;
}
