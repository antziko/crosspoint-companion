#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "Epub/VerticalParsedText.h"
#include "GfxRenderer.h"
#include "VerticalClipCells.h"

namespace {

constexpr int kFont = 1;
constexpr uint16_t kWidth = 480;
constexpr uint16_t kHeight = 800;

std::vector<VerticalPage> layOut(const GfxRenderer& renderer, const std::vector<std::string>& paragraphs) {
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  for (const std::string& p : paragraphs) text.addParagraph(p);
  return text.layoutPages();
}

std::string repeat(const std::string& s, int n) {
  std::string out;
  for (int i = 0; i < n; i++) out += s;
  return out;
}

int runAdvance(const GfxRenderer& renderer, const std::string& text) {
  return renderer.getRenderAdvanceX(kFont, text.c_str(), EpdFontFamily::REGULAR);
}

std::vector<VerticalClipCell> clipCells(const GfxRenderer& renderer, const VerticalPage& page) {
  std::vector<VerticalClipCell> cells;
  forEachVerticalClipCell(
      renderer, page, kFont, 0, 0, &cells,
      [](void* ctx, const VerticalClipCell& cell) {
        static_cast<std::vector<VerticalClipCell>*>(ctx)->push_back(cell);
        return true;
      },
      GfxRenderer::EM_PX);
  return cells;
}

// Columns run right to left; within a column, glyphs run down one cell at a time.
void expectUprightGrid(const VerticalPage& page) {
  ASSERT_FALSE(page.glyphs.empty());
  for (size_t i = 1; i < page.glyphs.size(); i++) {
    const VerticalGlyph& a = page.glyphs[i - 1];
    const VerticalGlyph& b = page.glyphs[i];
    if (a.column == b.column) {
      EXPECT_EQ(b.row, a.row + 1) << "glyph " << i;
      EXPECT_GT(b.y, a.y) << "glyph " << i;
    } else {
      EXPECT_EQ(b.column, a.column + 1) << "glyph " << i;
      EXPECT_LT(b.x, a.x) << "glyph " << i;
    }
  }
}

// Sets the stub font's ascender and descender for one test.
struct TallFont {
  TallFont(const int ascender, const int descender) {
    GfxRenderer::ascenderPx = ascender;
    GfxRenderer::descenderPx = descender;
  }
  ~TallFont() {
    GfxRenderer::ascenderPx = 18;
    GfxRenderer::descenderPx = 5;
  }
};

}  // namespace

TEST(VerticalLayout, JapaneseFillsColumnsCellByCell) {
  GfxRenderer renderer;
  const auto pages = layOut(renderer, {repeat("日本語の文章を縦に書いて読みます", 5)});
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  ASSERT_EQ(page.glyphs.size(), 80u);
  EXPECT_GE(page.columnCount, 2);
  for (const VerticalGlyph& g : page.glyphs) EXPECT_EQ(g.renderKind, VerticalGlyph::Upright);
  expectUprightGrid(page);
  // Upright CJK steps exactly one em down its column.
  EXPECT_EQ(page.glyphs[1].y - page.glyphs[0].y, GfxRenderer::EM_PX);
}

TEST(VerticalLayout, ChinesePunctuationKeepsItsCell) {
  GfxRenderer renderer;
  const auto pages = layOut(renderer, {repeat("我们今天去公园，天气很好。", 4)});
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  ASSERT_EQ(page.glyphs.size(), 52u);
  expectUprightGrid(page);
}

TEST(VerticalLayout, LongEnglishRunCutsAtWordsAndKeepsSpacing) {
  GfxRenderer renderer;
  const std::string sentence =
      "It was a bright cold day in April and the clocks were striking thirteen while everyone had gone on "
      "walking down the long road sitting in the shade of the old trees regardless of which way the wind blew";
  const auto pages = layOut(renderer, {sentence});
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  std::string joined;
  int capCutPairs = 0;
  const VerticalGlyph* previous = nullptr;
  for (const VerticalGlyph& g : page.glyphs) {
    ASSERT_EQ(g.renderKind, VerticalGlyph::RotatedRun);
    const std::string& text = page.glyphTextStr(g);
    ASSERT_FALSE(text.empty());
    EXPECT_LE(text.size(), 64u) << text;
    EXPECT_NE(text.front(), ' ') << text;
    EXPECT_NE(text.back(), ' ') << text;
    if (!joined.empty()) joined += ' ';
    joined += text;
    if (previous && previous->column == g.column) {
      // A run cut at the length cap goes on one word space after the previous run's ink.
      EXPECT_EQ(g.y, previous->y + runAdvance(renderer, page.glyphTextStr(*previous)) + GfxRenderer::SPACE_PX)
          << "after '" << page.glyphTextStr(*previous) << "'";
      capCutPairs++;
    }
    previous = &g;
  }
  EXPECT_EQ(joined, sentence);
  EXPECT_GE(capCutPairs, 1) << "no run was cut at the cap with room left in its column";
}

TEST(VerticalClipCells, EnglishWordBoxesMeetWithoutOverlap) {
  GfxRenderer renderer;
  const auto pages = layOut(renderer, {"the quick brown fox jumps over the lazy dog"});
  ASSERT_EQ(pages.size(), 1u);
  const auto cells = clipCells(renderer, pages[0]);
  ASSERT_EQ(cells.size(), 9u);
  for (size_t i = 1; i < cells.size(); i++) {
    EXPECT_EQ(cells[i].y, cells[i - 1].y + cells[i - 1].height) << "word " << i;
  }
  // Across the column: descender to ascender, baseline on the column's left edge.
  const VerticalGlyph& g = pages[0].glyphs[0];
  EXPECT_EQ(cells[0].x, g.x - GfxRenderer::descenderPx);
  EXPECT_EQ(cells[0].width, GfxRenderer::ascenderPx + GfxRenderer::descenderPx);
  // "quick" is measured where it is drawn: after "the" and one space.
  EXPECT_EQ(cells[1].y + (GfxRenderer::SPACE_PX - GfxRenderer::SPACE_PX / 2),
            cells[0].y + runAdvance(renderer, "the "));
}

TEST(VerticalClipCells, NeighbouringColumnBoxesNeverOverlap) {
  GfxRenderer renderer;
  // A box wider than the column pitch: ascender plus descender exceeds the em.
  const TallFont tall(24, 8);
  const std::string words = repeat("lorem ipsum dolor sit amet ", 20);
  const auto pages = layOut(renderer, {words.substr(0, words.size() - 1)});
  ASSERT_FALSE(pages.empty());
  ASSERT_GE(pages[0].columnCount, 2);
  const auto cells = clipCells(renderer, pages[0]);
  for (const VerticalClipCell& right : cells) {
    for (const VerticalClipCell& left : cells) {
      if (left.column != right.column + 1) continue;
      EXPECT_LE(left.x + left.width, right.x) << "columns " << right.column << "/" << left.column;
    }
  }
}

TEST(VerticalClipCells, JapaneseCellsUnchangedByColumnBounds) {
  GfxRenderer renderer;
  const auto pages = layOut(renderer, {repeat("日本語の文章を縦に書いて読みます", 5)});
  ASSERT_EQ(pages.size(), 1u);
  const auto cells = clipCells(renderer, pages[0]);
  ASSERT_EQ(cells.size(), pages[0].glyphs.size());
  for (size_t i = 0; i < cells.size(); i++) {
    EXPECT_EQ(cells[i].width, GfxRenderer::EM_PX);
    EXPECT_EQ(cells[i].x, pages[0].glyphs[i].x);
  }
}
