#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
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

TEST(VerticalLayout, TableRowsTakeNoBlankColumnsAndRuleOnTheLeft) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  VerticalBlockParams row;
  row.tableRow = true;
  row.borderEdges = VerticalBoxRect::DRAW_LEFT;
  for (const char* entry : {"环境设定", "收藏", "回合"}) {
    text.markBlockStart(row);
    text.addParagraph(entry);
    text.markBlockEnd();
  }
  const auto pages = text.layoutPages();
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  // One column per row, back to back: no blank column before, between or after the rows.
  ASSERT_EQ(page.glyphs.size(), 8u);
  EXPECT_EQ(page.glyphs[0].column, 0);
  EXPECT_EQ(page.glyphs[4].column, 1);
  EXPECT_EQ(page.glyphs[6].column, 2);
  // Every row starts at the head of its column; no foot reserve shortens it.
  EXPECT_EQ(page.glyphs[4].row, 0);
  EXPECT_EQ(page.glyphs[6].row, 0);
  ASSERT_EQ(page.boxes.size(), 3u);
  for (const VerticalBoxRect& r : page.boxes) EXPECT_EQ(r.edges, VerticalBoxRect::DRAW_LEFT);
  // Each rule sits left of its row and right of the next row's column.
  EXPECT_LT(page.boxes[0].x, page.glyphs[0].x);
  EXPECT_GT(page.boxes[0].x, page.glyphs[4].x);
}

// A quote bar (CSS border-left alone, as on a book's English lines) is a rule in the column gap: no
// blank column before or after the block, unlike a frame.
TEST(VerticalLayout, LoneSideRuleTakesNoBlankColumns) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  VerticalBlockParams bar;
  bar.borderEdges = VerticalBoxRect::DRAW_LEFT;
  text.addParagraph("出阵");
  text.markBlockStart(bar);
  text.addParagraph("部队");
  text.markBlockEnd();
  text.addParagraph("发生");
  const auto pages = text.layoutPages();
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  ASSERT_EQ(page.glyphs.size(), 6u);
  EXPECT_EQ(page.glyphs[2].column, 1);
  EXPECT_EQ(page.glyphs[4].column, 2);
  ASSERT_EQ(page.boxes.size(), 1u);
  EXPECT_LT(page.boxes[0].x, page.glyphs[2].x);
  EXPECT_GT(page.boxes[0].x, page.glyphs[4].x);
}

// A batch that ends on an English run holds the run back for the next batch. The row's end marker,
// and the next row's start, both sit at that boundary: they must land after the held-back run, or
// its column is drawn past the rule, inside the next row.
TEST(VerticalLayout, RowEndingInEnglishKeepsItsLastColumnAcrossABatch) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  VerticalBlockParams row;
  row.tableRow = true;
  row.borderEdges = VerticalBoxRect::DRAW_LEFT;
  std::vector<VerticalPage> pages;
  text.markBlockStart(row);
  text.addParagraph("全固定 Fix All");
  auto first = text.layoutPages(nullptr, nullptr, /*isFinalFlush=*/false);
  pages.insert(pages.end(), first.begin(), first.end());
  text.reset();
  text.markBlockEnd();
  text.markBlockStart(row);
  text.addParagraph("武将");
  text.markBlockEnd();
  auto rest = text.layoutPages(nullptr, nullptr, /*isFinalFlush=*/true);
  pages.insert(pages.end(), rest.begin(), rest.end());
  ASSERT_EQ(pages.size(), 1u);
  const VerticalPage& page = pages[0];
  ASSERT_EQ(page.boxes.size(), 2u);
  int englishX = -1;
  int nextRowX = -1;
  for (const VerticalGlyph& g : page.glyphs) {
    if (g.renderKind == VerticalGlyph::RotatedRun) englishX = g.x;
    if (g.codepoint == 0x6B66) nextRowX = g.x;  // 武
  }
  ASSERT_GE(englishX, 0);
  ASSERT_GE(nextRowX, 0);
  // Columns run right to left: the first row's rule lies left of its English, right of 武.
  EXPECT_LT(page.boxes[0].x, englishX);
  EXPECT_GT(page.boxes[0].x, nextRowX);
}

// Rows of every length, at several page heights and batch sizes, so rows end mid-column, exactly at
// a column's foot, at the page's foot, and across batches. Each row's rule must lie left of all of
// its columns and right of the next row's.
TEST(VerticalLayout, TableRowRulesSeparateRowsAtEveryLength) {
  GfxRenderer renderer;
  VerticalBlockParams row;
  row.tableRow = true;
  row.borderEdges = VerticalBoxRect::DRAW_LEFT;
  constexpr uint32_t HEAD = 0x4E00;
  constexpr size_t ROWS = 90;
  auto utf8 = [](const uint32_t u) {
    return std::string{char(0xE0 | (u >> 12)), char(0x80 | ((u >> 6) & 0x3F)), char(0x80 | (u & 0x3F))};
  };
  for (const size_t batch : {100u, 160u, 5000u}) {
    for (const uint16_t height : {180, 240, 300, 420}) {
      VerticalParsedText text(renderer, kFont, kWidth, height);
      std::vector<VerticalPage> pages;
      auto flush = [&](const bool final) {
        auto p = text.layoutPages(nullptr, nullptr, final);
        pages.insert(pages.end(), p.begin(), p.end());
        if (!final) text.reset();
      };
      for (size_t r = 0; r < ROWS; r++) {
        text.markBlockStart(row);
        std::vector<VerticalParsedText::RubyRun> runs(3);
        runs[0].baseText = utf8(HEAD + r);
        runs[0].style = EpdFontFamily::BOLD;
        runs[1].baseText = "\xe3\x80\x80";
        for (size_t w = 0; w < r; w++) runs[2].baseText += w % 5 == 4 ? " " : "x";
        if (runs[2].baseText.empty()) runs.pop_back();
        text.addAnnotatedParagraph(runs);
        if (text.pendingCount() >= batch) flush(false);
        text.markBlockEnd();
      }
      flush(true);
      VerticalPage last;
      if (text.finalizePendingPage(last)) pages.push_back(last);

      // Glyphs come in placement order; a row's span starts at its head.
      size_t next = 0;
      for (size_t pi = 0; pi < pages.size(); pi++) {
        const VerticalPage& page = pages[pi];
        std::vector<std::pair<int, int>> spans;  // min x, max x of each row on the page
        for (const VerticalGlyph& g : page.glyphs) {
          if (next < ROWS && g.codepoint == HEAD + next) {
            next++;
            spans.push_back({g.x, g.x});
          } else if (spans.empty()) {
            spans.push_back({g.x, g.x});
          }
          spans.back().first = std::min<int>(spans.back().first, g.x);
          spans.back().second = std::max<int>(spans.back().second, g.x);
        }
        ASSERT_EQ(page.boxes.size(), spans.size()) << "batch " << batch << " height " << height << " page " << pi;
        for (size_t k = 0; k < spans.size(); k++) {
          EXPECT_LT(page.boxes[k].x, spans[k].first) << "page " << pi << " row " << k;
          if (k + 1 < spans.size()) EXPECT_GT(page.boxes[k].x, spans[k + 1].second) << "page " << pi << " row " << k;
        }
      }
      EXPECT_EQ(next, ROWS);
    }
  }
}

// Table cells are separated by an ideographic space. After an English run, that blank cell begins
// at the run's ink: the run's cell rounding is taken up, not added to the space.
TEST(VerticalLayout, IdeographicSpaceAfterEnglishTakesUpRunSlack) {
  GfxRenderer renderer;
  for (const char* word : {"Charge", "Surprise Attack", "a", "ab", "abc", "abcd", "abcde"}) {
    VerticalParsedText text(renderer, kFont, kWidth, kHeight);
    std::vector<VerticalParsedText::RubyRun> runs(3);
    runs[0].baseText = "突击\xe3\x80\x80";
    runs[1].baseText = word;
    runs[2].baseText = "\xe3\x80\x80伤害";
    text.addAnnotatedParagraph(runs);
    const auto pages = text.layoutPages(nullptr, nullptr, true);
    ASSERT_EQ(pages.size(), 1u);
    int runY = -1;
    int spaceY = -1;
    for (const VerticalGlyph& g : pages[0].glyphs) {
      if (g.renderKind == VerticalGlyph::RotatedRun) runY = g.y;
      if (g.codepoint == 0x3000 && runY >= 0 && spaceY < 0) spaceY = g.y;
    }
    ASSERT_GE(runY, 0);
    ASSERT_GE(spaceY, 0);
    // One ink gap (6 px with the host font) after the run's ink, whatever its cell rounding left.
    EXPECT_NEAR(spaceY - runY - runAdvance(renderer, word), 6, 1) << word;
  }
}

// "伤害 8": a lone digit or a pair after a space stands upright, as it would without the space.
TEST(VerticalLayout, ShortNumberAfterSpaceStandsUpright) {
  GfxRenderer renderer;
  for (const char* s : {"伤害 8", "伤害 15"}) {
    VerticalParsedText text(renderer, kFont, kWidth, kHeight);
    text.addParagraph(s);
    const auto pages = text.layoutPages(nullptr, nullptr, true);
    ASSERT_EQ(pages.size(), 1u);
    for (const VerticalGlyph& g : pages[0].glyphs) EXPECT_NE(g.renderKind, VerticalGlyph::RotatedRun) << s;
  }
}

// A half-size English run after body text: its cells are counted from where it starts, in its own
// pitch. Counted from the body text's row index instead, it reserved about twice its length and
// wrapped a phrase that fits ("Enemy morale down" + a lone "5" in the next column).
TEST(VerticalLayout, HalfSizeRunAfterBodyTextKeepsItsColumn) {
  GfxRenderer renderer;
  const char* phrase = "Enemy morale down 5";
  const int halfInk = runAdvance(renderer, phrase) / 2;
  const auto height = static_cast<uint16_t>(3 * 24 + halfInk + 18);
  VerticalParsedText text(renderer, kFont, kWidth, height);
  std::vector<VerticalParsedText::RubyRun> runs(2);
  runs[0].baseText = "突击\xe3\x80\x80";
  runs[1].baseText = phrase;
  runs[1].scale8 = 4;
  text.addAnnotatedParagraph(runs);
  const auto pages = text.layoutPages(nullptr, nullptr, true);
  ASSERT_EQ(pages.size(), 1u);
  for (const VerticalGlyph& g : pages[0].glyphs) EXPECT_EQ(g.column, 0) << std::hex << g.codepoint;
}

// ASCII brackets around CJK are laid out as （ ）; around Latin only they stay in the run.
TEST(VerticalLayout, AsciiBracketsAroundCjkBecomeFullWidth) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  text.addParagraph("阵(V型)空(gamersky.com)");
  const auto pages = text.layoutPages(nullptr, nullptr, true);
  ASSERT_FALSE(pages.empty());
  int fullOpen = 0, fullClose = 0;
  for (const VerticalGlyph& g : pages[0].glyphs) {
    fullOpen += g.codepoint == 0xFF08;
    fullClose += g.codepoint == 0xFF09;
  }
  EXPECT_EQ(fullOpen, 1);
  EXPECT_EQ(fullClose, 1);
}

// Narrow other-language columns pull the page's last columns in from a provisional place left of
// the screen. A two-digit pair placed there keeps its offset like every glyph; clamped to 0, it
// was moved right of its column by what the clamp cut off.
TEST(VerticalLayout, DigitPairStaysOnItsColumnWhenColumnsNarrow) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  text.setOtherColumnGap(1, 1);
  for (int r = 0; r < 40; r++) {
    std::vector<VerticalParsedText::RubyRun> en(1), zh(1);
    en[0].baseText = "Damage";
    en[0].scale8 = 4;
    en[0].otherLang = true;
    text.addAnnotatedParagraph(en);
    zh[0].baseText = "伤害10天";
    text.addAnnotatedParagraph(zh);
  }
  auto pages = text.layoutPages(nullptr, nullptr, true);
  VerticalPage last;
  if (text.finalizePendingPage(last)) pages.push_back(last);
  int pairs = 0;
  for (const VerticalPage& page : pages) {
    int harmX = -1, harmCol = -1;
    for (const VerticalGlyph& g : page.glyphs) {
      if (g.codepoint == 0x5BB3) {
        harmX = g.x;
        harmCol = g.column;
      }
      if (g.renderKind != VerticalGlyph::UprightRun || harmCol != g.column) continue;
      pairs++;
      EXPECT_NEAR(g.x, harmX, 8) << "column " << g.column;
    }
  }
  EXPECT_GT(pairs, 0);
}

// Other-language columns at a smaller size fill the page to the left edge: the page closes only
// when not even one of them fits, and body text that follows one still never runs off the edge.
TEST(VerticalLayout, NarrowOtherLanguageColumnsFillThePage) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  text.setOtherColumnGap(1, 1);
  for (int r = 0; r < 60; r++) {
    std::vector<VerticalParsedText::RubyRun> en(1);
    en[0].baseText = "Mrs. Dursley was thin and blonde";
    en[0].scale8 = 4;
    en[0].otherLang = true;
    text.addAnnotatedParagraph(en);
    if (r % 7 == 6) {
      std::vector<VerticalParsedText::RubyRun> zh(1);
      zh[0].baseText = "伤害十天";
      text.addAnnotatedParagraph(zh);
    }
  }
  auto pages = text.layoutPages(nullptr, nullptr, true);
  VerticalPage last;
  if (text.finalizePendingPage(last)) pages.push_back(last);
  ASSERT_GT(pages.size(), 2u);
  int filled = 0;
  for (size_t p = 0; p < pages.size(); p++) {
    int minX = kWidth;
    bool lastColumnOther = true;
    uint16_t lastColumn = 0;
    for (const VerticalGlyph& g : pages[p].glyphs) {
      EXPECT_GE(g.x, 0) << "page " << p << " codepoint " << g.codepoint;
      minX = std::min<int>(minX, g.x);
      if (g.column > lastColumn) {
        lastColumn = g.column;
        lastColumnOther = true;
      }
      if (g.column == lastColumn && g.renderKind == VerticalGlyph::Upright) lastColumnOther = false;
    }
    if (p + 1 < pages.size() && lastColumnOther) {
      filled++;
      EXPECT_LT(minX, text.columnAdvancePx() / 2 + 2) << "page " << p;
    }
  }
  EXPECT_GT(filled, 0);
}

// A "7. " list mark that ends a layout batch turns with the English item it leads, which only the
// next batch holds. Placed at once, it saw no Latin after it and stood upright.
TEST(VerticalLayout, ListMarkEndingABatchTurnsWithItsItem) {
  GfxRenderer renderer;
  VerticalParsedText text(renderer, kFont, kWidth, kHeight);
  std::vector<VerticalPage> pages;
  text.addAnnotatedParagraph({VerticalParsedText::RubyRun{"7. ", {}, 1, false, 0}});
  auto first = text.layoutPages(nullptr, nullptr, /*isFinalFlush=*/false);
  pages.insert(pages.end(), first.begin(), first.end());
  text.reset();
  text.addAnnotatedParagraph({VerticalParsedText::RubyRun{"Mrs. Potter was a Dursley", {}, 0, false, 3}},
                             /*continuesPreviousParagraph=*/true);
  auto rest = text.layoutPages(nullptr, nullptr, /*isFinalFlush=*/true);
  pages.insert(pages.end(), rest.begin(), rest.end());
  ASSERT_EQ(pages.size(), 1u);
  ASSERT_FALSE(pages[0].glyphs.empty());
  for (const VerticalGlyph& g : pages[0].glyphs) {
    EXPECT_EQ(g.renderKind, VerticalGlyph::RotatedRun) << "codepoint " << g.codepoint;
  }
}
