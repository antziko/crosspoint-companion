#include "VerticalClipCells.h"

#include <Epub/BookFontMap.h>
#include <Epub/blocks/BookFontSizes.h>
#include <GfxRenderer.h>
#include <Kinsoku.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace {

uint32_t countCodepoints(const std::string_view text) {
  return static_cast<uint32_t>(
      std::count_if(text.begin(), text.end(), [](const char c) { return (static_cast<uint8_t>(c) & 0xC0) != 0x80; }));
}

// A run is cut at 64 codepoints (VerticalLayout placeRotatedRun), so its text fits; a longer one
// stays one cell.
constexpr size_t kMaxSplitRunBytes = 160;

// The font a sideways run is drawn with (VerticalTextBlock): its slot's family at the run's size
// when that size is loaded, else the family at body size.
int runDrawFont(const VerticalGlyph& g, const int fontId) {
  const int slotFont = bookfonts::fontIdForSlot(g.fontSlot);
  const int family = slotFont != 0 ? slotFont : fontId;
  const int sized = BookFontSizes::loadedFontIdForScale8(family, g.scale8);
  return sized != 0 ? sized : family;
}

// Advance of text[from, from + len) as drawTextRotated90CCW steps it (per-glyph snapped). Summing
// a run's words and spaces this way matches the whole run's draw but for kerning at a space.
int renderAdvanceOf(const GfxRenderer& renderer, const int font, const std::string& text, const size_t from,
                    const size_t len, const EpdFontFamily::Style style) {
  char buf[kMaxSplitRunBytes];
  const size_t n = std::min(len, sizeof(buf) - 1);
  memcpy(buf, text.data() + from, n);
  buf[n] = '\0';
  return renderer.getRenderAdvanceX(font, buf, style);
}

}  // namespace

void verticalColumnXs(const VerticalPage& page, std::vector<int>& columnX) {
  // Punctuation and small kana are drawn shifted inside their cell, so their glyph x is not the
  // column's. Anchor every cell to the leftmost upright glyph of its column (or the leftmost glyph
  // when a column has none), so a selection reads as one straight column.
  // Narrow other-language columns can put more columns on a page than its body-size count.
  size_t columns = page.columnCount;
  for (const VerticalGlyph& g : page.glyphs) columns = std::max<size_t>(columns, g.column + 1u);
  columnX.assign(columns, -1);
  std::vector<bool> columnUpright(columns, false);
  for (const VerticalGlyph& g : page.glyphs) {
    if (g.column >= columnX.size() || VerticalParsedText::isImageMarker(g.codepoint)) continue;
    const bool upright = g.renderKind == VerticalGlyph::Upright;
    if (upright && !columnUpright[g.column]) {
      columnUpright[g.column] = true;
      columnX[g.column] = g.x;
    } else if (columnX[g.column] < 0 || (upright == columnUpright[g.column] && g.x < columnX[g.column])) {
      columnX[g.column] = g.x;
    }
  }
}

int verticalCellTop(const VerticalPage& page, const size_t glyphIndex, const int cellPx) {
  // A glyph's y is where its ink is drawn. For a full-size upright glyph that is the cell top; a
  // small kana is centred in its frame (JLREQ A.11) and 。、 sit at the cell's head, so their y is
  // off the row, and a cell taken from it overlaps its neighbour. Columns do not share one row
  // grid (a half-width bracket shifts everything after it), so the cell top comes from the
  // nearest full-size neighbour in the same column: one cell above the next, or one cell below
  // the previous.
  const auto shifted = [](const VerticalGlyph& g) {
    if (g.renderKind != VerticalGlyph::Upright) return false;
    const int shiftType = Kinsoku::verticalShiftType(g.codepoint);
    return Kinsoku::isSmallKana(g.codepoint) || shiftType == 1 || shiftType == 5;
  };
  const auto isFullUpright = [&](const VerticalGlyph& g) {
    return g.renderKind == VerticalGlyph::Upright && !VerticalParsedText::isImageMarker(g.codepoint) && !shifted(g);
  };
  const VerticalGlyph& g = page.glyphs[glyphIndex];
  if (!shifted(g)) return g.y;
  for (size_t j = glyphIndex + 1; j < page.glyphs.size() && page.glyphs[j].column == g.column; j++) {
    if (isFullUpright(page.glyphs[j])) return static_cast<int>(page.glyphs[j].y) - glyphCellPx(g, cellPx);
  }
  for (size_t j = glyphIndex; j-- > 0 && page.glyphs[j].column == g.column;) {
    if (isFullUpright(page.glyphs[j])) return static_cast<int>(page.glyphs[j].y) + glyphCellPx(page.glyphs[j], cellPx);
  }
  return g.y;
}

void forEachVerticalClipCell(const GfxRenderer& renderer, const VerticalPage& page, const int fontId,
                             const int marginLeft, const int marginTop, void* ctx, const VerticalClipCellVisitor visit,
                             const int knownCellPx) {
  const int cellPx = knownCellPx > 0 ? knownCellPx : verticalCellPx(renderer, fontId);
  std::vector<int> columnX;
  verticalColumnXs(page, columnX);
  // A cell's span across its column, margins not applied. A sideways run is drawn with its
  // baseline on the column's left edge and its ascent to the right
  // (GfxRenderer::drawTextRotated90CCW), so its box spans its draw font's descender to ascender.
  const auto acrossOf = [&](const VerticalGlyph& g, int& left, int& width) {
    left = g.column < columnX.size() && columnX[g.column] >= 0 ? columnX[g.column] : g.x;
    width = glyphCellPx(g, cellPx);
    if (g.renderKind != VerticalGlyph::RotatedRun) return;
    const int font = runDrawFont(g, fontId);
    const int ascender = renderer.getFontAscenderSize(font);
    if (ascender <= 0) return;
    const int descender = std::max(0, renderer.getFontInkHeight(font) - ascender);
    left -= descender;
    width = ascender + descender;
  };
  // Where a run's descender or a tall ascender reaches into a neighbouring column's box (Other
  // Lines at its tightest), both stop at the middle of the overlap: a range across the two columns
  // would otherwise invert the shared strip twice and show it as a stripe. Columns run right to
  // left, so column c + 1 is on c's left.
  // Per column: [2c] the lowest left any cell may take, [2c + 1] the highest right. Filled first
  // with the cells' own extents; each extent is read by exactly one neighbour pair, which then
  // overwrites it with that pair's bound.
  std::vector<int> bound;
  if (columnX.size() < bound.max_size() / 2) bound.assign(columnX.size() * 2, 0);
  for (size_t c = 0; c < columnX.size() && !bound.empty(); c++) {
    bound[2 * c] = INT_MAX;
    bound[2 * c + 1] = INT_MIN;
  }
  if (!bound.empty()) {
    for (const VerticalGlyph& g : page.glyphs) {
      if (g.column >= columnX.size() || VerticalParsedText::isImageMarker(g.codepoint)) continue;
      int left = 0;
      int width = 0;
      acrossOf(g, left, width);
      bound[2 * g.column] = std::min(bound[2 * g.column], left);
      bound[2 * g.column + 1] = std::max(bound[2 * g.column + 1], left + width);
    }
    const size_t columns = columnX.size();
    for (size_t c = 0; c + 1 < columns; c++) {
      int& rightColumnLeft = bound[2 * c];      // column c
      int& leftColumnRight = bound[2 * c + 3];  // column c + 1, on its left
      const bool bothDrawn = rightColumnLeft != INT_MAX && leftColumnRight != INT_MIN;
      if (bothDrawn && leftColumnRight > rightColumnLeft) {
        const int middle = rightColumnLeft + (leftColumnRight - rightColumnLeft) / 2;
        rightColumnLeft = middle;
        leftColumnRight = middle;
      } else {
        rightColumnLeft = INT_MIN;
        leftColumnRight = INT_MAX;
      }
    }
    bound[1] = INT_MAX;                  // column 0 has nothing on its right
    bound[2 * (columns - 1)] = INT_MIN;  // the last column has nothing on its left
  }
  uint32_t offset = page.visibleTextOffset;
  uint32_t previousParagraph = UINT32_MAX;
  // Cells are handed over one behind, so a cell can be stretched down to the next one in its
  // column: a selection then reads as one unbroken bar per column, across the air that
  // punctuation shifts and kinsoku spacing leave between glyphs.
  VerticalClipCell pending;
  bool hasPending = false;
  const auto emit = [&](const VerticalClipCell* next) {
    if (!hasPending) return true;
    // A word of a sideways run already reaches half way into its spaces.
    if (pending.runByteLen == 0 && next && next->column == pending.column && next->y > pending.y) {
      pending.height = static_cast<int16_t>(std::max<int>(pending.height, next->y - pending.y));
    }
    hasPending = false;
    return visit(ctx, pending);
  };
  for (size_t i = 0; i < page.glyphs.size(); i++) {
    const VerticalGlyph& g = page.glyphs[i];
    if (VerticalParsedText::isImageMarker(g.codepoint)) continue;
    const bool run = g.renderKind == VerticalGlyph::RotatedRun || g.renderKind == VerticalGlyph::UprightRun;
    uint32_t codepoints = 1;
    const int glyphCell = glyphCellPx(g, cellPx);
    int height = glyphCell;
    if (run) {
      const std::string& text = page.glyphTextStr(g);
      if (text.empty()) continue;
      codepoints = countCodepoints(text);
      if (g.renderKind == VerticalGlyph::RotatedRun) {
        const int font = runDrawFont(g, fontId);
        height =
            std::max(1, renderer.getRenderAdvanceX(font, text.c_str(), static_cast<EpdFontFamily::Style>(g.style)));
      }
    } else if (g.codepoint == 0) {
      continue;
    }
    VerticalClipCell cell;
    int left = 0;
    int width = 0;
    acrossOf(g, left, width);
    if (g.column < columnX.size() && !bound.empty()) {
      const int right = std::min(left + width, bound[2 * g.column + 1]);
      left = std::max(left, bound[2 * g.column]);
      width = std::max(1, right - left);
    }
    cell.x = static_cast<int16_t>(left + marginLeft);
    cell.y = static_cast<int16_t>(verticalCellTop(page, i, cellPx) + marginTop);
    cell.width = static_cast<int16_t>(width);
    cell.height = static_cast<int16_t>(height);
    cell.column = g.column;
    cell.row = g.row;
    cell.glyphIndex = static_cast<uint16_t>(std::min<size_t>(i, UINT16_MAX));
    cell.startOffset = offset;
    cell.endOffset = offset + codepoints;
    cell.paragraphStart = previousParagraph != UINT32_MAX && g.paragraphIndex != previousParagraph;
    previousParagraph = g.paragraphIndex;
    const std::string* runText = g.renderKind == VerticalGlyph::RotatedRun ? &page.glyphTextStr(g) : nullptr;
    if (runText && runText->find(' ') != std::string::npos && runText->size() < kMaxSplitRunBytes) {
      // A sideways Latin run keeps its spaces: each word is its own cell, placed down the column
      // where the draw puts it, so a word can be selected and looked up on its own.
      const auto style = static_cast<EpdFontFamily::Style>(g.style);
      const int font = runDrawFont(g, fontId);
      const std::string& text = *runText;
      const auto advanceOf = [&](const size_t from, const size_t len) {
        return renderAdvanceOf(renderer, font, text, from, len, style);
      };
      int pen = 0;        // advance from the run's top to the next character
      int gapBefore = 0;  // the spaces before this word
      size_t b = 0;
      while (b < text.size()) {
        if (text[b] == ' ') {
          size_t spaces = b;
          while (spaces < text.size() && text[spaces] == ' ') spaces++;
          gapBefore = advanceOf(b, spaces - b);
          pen += gapBefore;
          offset += spaces - b;
          b = spaces;
          continue;
        }
        size_t e = b;
        while (e < text.size() && text[e] != ' ') e++;
        size_t nextWord = e;
        while (nextWord < text.size() && text[nextWord] == ' ') nextWord++;
        const int start = pen;
        const int end = pen + advanceOf(b, e - b);
        // Half of each neighbouring gap, so a word's box sits evenly in its spaces and two words'
        // boxes meet exactly, without overlapping (a range's inversions would cancel where they did).
        const int padBefore = b > 0 ? gapBefore - gapBefore / 2 : 0;
        const int padAfter = nextWord < text.size() ? advanceOf(e, nextWord - e) / 2 : 0;
        const uint32_t wordCps = countCodepoints(std::string_view(text.data() + b, e - b));
        VerticalClipCell part = cell;
        part.y = static_cast<int16_t>(cell.y + start - padBefore);
        part.height = static_cast<int16_t>(std::max(1, end - start + padBefore + padAfter));
        part.runByteStart = static_cast<uint8_t>(b);
        part.runByteLen = static_cast<uint8_t>(e - b);
        part.startOffset = offset;
        part.endOffset = offset + wordCps;
        part.paragraphStart = cell.paragraphStart && b == 0;
        offset += wordCps;
        pen = end;
        if (!emit(&part)) return;
        pending = part;
        hasPending = true;
        b = e;
      }
      continue;
    }
    offset += codepoints;
    if (!emit(&cell)) return;
    pending = cell;
    hasPending = true;
  }
  emit(nullptr);
}
