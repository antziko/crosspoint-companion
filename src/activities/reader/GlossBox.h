#pragma once

#include <EpdFontFamily.h>
#include <HalStorage.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "util/CjkCellSize.h"
#include "util/DictGloss.h"
#include "util/Dictionary.h"

class GfxRenderer;

namespace GlossLayout {
// Gloss box chrome, in pixels: 2 px rounded frame, then padding before the text. Deliberately
// tight — the box costs page rows, so every pixel of chrome is a pixel of definition not shown.
// The weight and the corners set it apart from a book's own 1 px square table rules.
constexpr int kGlossFrame = 2;
constexpr int kGlossCornerRadius = 6;
constexpr int kGlossPad = 4;
// Above the first text row; the row's own leading adds 1-2 px of air over the ink. The box
// height counts kGlossPad here, so the spare pixel falls to the bottom.
constexpr int kGlossPadTop = 3;
// Below this the box cannot hold a useful row, so the feature declines instead.
constexpr int kGlossMinWidth = 80;
// Vertical clearance the box keeps from the highlight: 7 px covers HighlightSnapshot's outward
// byte-alignment (WordSelectNavigator.h:215-231), plus 3 because the box is anchored to the row's
// y and a word may sit up to 2 px off it (the row-grouping tolerance in
// WordSelectNavigator.cpp:41).
constexpr int kGlossClearance = 10;
// Group dictionaries a gloss miss may open (each open is an SD round trip per cursor move).
constexpr int kMaxGlossFallbacks = 3;

// Enlarged characters: the definition font's own glyph, rasterized at the size wanted where the
// face is TTF (GfxRenderer::drawTtfGlyphScaled), each pixel replicated a whole number of times
// otherwise (drawGlyphScaled). Sizes shared with the flashcard headword (CjkCellSize.h).
constexpr int kGlossCellInk = CjkCellSize::kInk;
constexpr int kGlossMinCellInk = CjkCellSize::kMinInk;
constexpr int kGlossCellInkStep = 2;
constexpr int kGlossMaxCellScale = CjkCellSize::kMaxScale;
constexpr int kGlossCellGap = 8;
// Air between the enlarged character's ink and the box's inner bottom edge (kGlossPad is outside it).
constexpr int kCellBottomGap = 3;
// What the text column must keep for the box to still be worth reading, whatever the cells want.
// Portrait is 480 logical px wide, so two 3x cells would leave ~12 Latin characters per row; the
// fraction is what pushes that case down to 2x while landscape keeps 3x, with no orientation
// branch anywhere. The absolute floor covers the smallest box the geometry gates allow.
constexpr int kGlossTextWidthNum = 3;
constexpr int kGlossTextWidthDen = 5;
constexpr int kGlossMinTextWidth = 120;
// Headword band spacing: pinyin to ink, ink to the rule under the band, and between columns.
constexpr int kBandInkGap = 2;
constexpr int kBandRuleGap = 4;
constexpr int kBandColGap = 6;
constexpr const char* kBandEllipsis = "\xe2\x80\xa6";  // …
}  // namespace GlossLayout

// The inline gloss box: a few rows of the dictionary entry for the selected word, drawn over the
// reading page. Shared by EPUB word select (DictionaryWordSelectActivity) and the manga reader.
// The host decides where the box goes (x, width, topY, bottomLimit, y) and which word it shows;
// the box opens the dictionary, reads and fits the entry, lays out enlarged characters and draws.
class GlossBox {
 public:
  static constexpr int kNotDrawn = -1;

  // A card's own dictionary, opened only when the selection is a card word saved from a
  // dictionary other than the book's. One at a time: a different card dictionary replaces it.
  struct GlossAltDict {
    Dictionary::LookupCtx ctx;
    HalFile dict;
    uint32_t hash = 0;  // registry nameHash this holds (or failed to open)
    bool ok = false;
  };

  // A card whose recorded dictionary is not the book's, keyed like LookupMarks (normalised FNV).
  struct GlossCardDict {
    uint32_t wordHash;
    uint32_t dictHash;
    uint16_t byteLen;
  };
  static constexpr int kMaxGlossCardDicts = 32;

  Dictionary::LookupCtx ctx;  // .idx + page index, open for the whole session
  HalFile dict;               // .dict, ditto — a member handle, so closed in onExit()
  uint32_t bookDictHash = 0;  // registry nameHash of ctx's dictionary
  GlossCardDict cardDicts[kMaxGlossCardDicts] = {};
  int cardDictCount = 0;
  std::unique_ptr<GlossAltDict> alt;  // allocated on the first card that needs it
  bool useAlt = false;                // the current peek reads `alt`, not ctx/dict
  bool grammarStop = false;           // the current peek is a grammar stop: no enlarged cells
  uint32_t fallbackHash = 0;          // group dictionary that last answered a book-dictionary miss
  bool probeAlt = false;              // which dictionary `probe` below was read from
  DictGloss::GlossResult result;
  char raw[DictGloss::kPeekBytes] = {};

  int forFlatIdx = -1;    // word `result` describes; -1 = nothing peeked yet
  int forAnchorIdx = -1;  // other end of the range `result` describes; -1 = one word
  // Last whole-range probe, keyed by its flat range: the step check and the peek that follows
  // it ask about the same range, and this makes that one SD scan instead of two.
  int probeLo = -1;
  int probeHi = -1;
  Dictionary::PrefixProbe probe;
  // The range phrase `result` was peeked for, named in the box when it misses. Empty for a
  // single word.
  char missPhrase[40] = "";
  int y = 0;               // top edge the box belongs at for the current selection
  bool place = false;      // false = neither side fits this selection; show no box
  int drawnY = kNotDrawn;  // top edge of the box the framebuffer currently holds

  // Fixed for the session by initGloss(): neither orientation nor the page margins can change
  // while this activity is alive.
  int x = 0;
  int width = 0;
  int topY = 0;         // first y the box may occupy
  int bottomLimit = 0;  // first y the bottom chrome occupies; the box must end above it
  int minTextRoom = 0;  // page text that must stay visible outside the box (2 reader rows)

  // Follow the definition font, so they are re-derived by resolveGlossFont() rather than
  // fixed: the size can come and go mid-session (see that function).
  int fontId = 0;
  int lineHeight = 0;
  int8_t tracking = 0;         // getDefinitionCharacterSpacing, resolved with fontId
  int height = 0;              // the current layout's: baseHeight, or bandHeight for a headword band
  int baseHeight = 0;          // rows, or taller in a CJK book so a side cell reaches cellInkMax
  int rowsHeight = 0;          // the definition rows alone (kMaxRows lines)
  int cellHeight = 0;          // baseHeight a cell of cellInkMax with its reading above needs
  int bandHeight = 0;          // band + kBandRows rows; 0 = the font's Han ink is not measured yet
  int drawnHeight = 0;         // height of the box the framebuffer holds at drawnY
  bool bandPlaceable = false;  // a bandHeight box fits beside this selection
  int ascender = 0;            // the enlarged cell's own height unit
  bool fits = false;           // false = the box would not leave enough page visible; draw nothing

  // Enlarged-character columns, re-decided on every peek because they depend on the token as
  // well as the font. cellInk == 0 is the flowed layout — the whole box is text, exactly as
  // it was before the columns existed, and every gate below falls back to it.
  uint32_t tokenCp = 0;    // selected character (first of a 2-character CJK word)
  uint32_t tokenCp2 = 0;   // second character of a 2-character word, drawn in the same cell
  uint32_t variantCp = 0;  // the entry's script variant, when it differs and there is room
  bool dropField = false;  // the entry's headword field is a cell, or repeats the token: not text
  int cellInk = 0;         // the enlarged character's ink height in px (中's ink box)
  int cellCount = 0;
  bool cellPathLogged = false;  // which cell path was taken, logged once per session
  int cellW = 0;                // one cell; both are drawn the same width so the glyphs line up
  int textX = 0;                // left edge of the text column
  int wrapWidth = 0;            // usable width inside it
  // The entry's reading, drawn above the token cell instead of in the rows when it fits there.
  char cellReading[96] = "";
  bool readingInCell = false;
  // The reading above the cell covers only the characters the cell shows (図書 of 図書館, 商业 of
  // 商业区); the full reading then stays in the text as well.
  bool readingPartial = false;
  int tokenCellW = 0;  // token cell width: cellW, or wider to hold the reading above it
  // Ink of the reference Han glyph at scale 1, measured once per font so every character of a
  // session sits at the same height. hanInkHeight == 0 = not measured yet.
  int hanInkTop = 0;  // ink top above the baseline
  int hanInkHeight = 0;
  // The reference glyph comes from a TTF face, so enlarged characters are rasterized at any size;
  // otherwise only whole multiples of hanInkHeight (pixel replication).
  bool ttfInk = false;
  int cellInkMax = 0;  // the largest enlarged size, the same in every book with a TTF face

  // Headword band: a word of 3+ characters (kanji, for a Japanese book) drawn whole across the
  // top of the box at up to cellInkMax (the strip's height), each character with its own pinyin
  // syllable above it, and the definition in kBandRows full-width rows below. bandCount == 0 = no band.
  static constexpr int kMaxBandChars = 8;
  int bandInk = 0;  // the band's ink height in px
  static constexpr int kBandRows = 2;
  uint32_t bandCps[kMaxBandChars] = {};
  int16_t bandColW[kMaxBandChars] = {};
  uint8_t sylStart[kMaxBandChars] = {};  // the character's syllable in cellReading; sylLen 0 = none
  uint8_t sylLen[kMaxBandChars] = {};
  int bandCount = 0;
  bool bandMore = false;          // the word ran past the box: an ellipsis follows the last column
  bool bandWholeReading = false;  // syllables did not pair up: cellReading drawn whole above
  bool bandPathLogged = false;

  explicit GlossBox(GfxRenderer& renderer) : renderer(renderer) {}

  // The book's plain-text dictionary at dictPath, open for a session, or null when it is not
  // plain text, cannot be read, has no page index, or the heap is too low.
  static std::unique_ptr<GlossBox> open(GfxRenderer& renderer, const std::string& dictPath);

  // Point the box at the definition font (family + the dictionary's own point size) and re-derive
  // everything that depends on its line height. Called on every peek, not once, because the size
  // can disappear underneath us — see the comment on the definition.
  void resolveFont();

  // Decide the enlarged-character columns for the token just peeked: how many cells, at what
  // size, and what is left for the text column. Sets cellInk to 0 —
  // the flowed layout — for anything that is not a single CJK codepoint, or when the cells
  // would leave too little width for a definition worth reading.
  // `entry` is the raw bytes readEntry filled, or nullptr on a miss — the variant is read from
  // there, and on a miss the buffer still holds the PREVIOUS word's entry.
  void planCells(const char* token, const char* entry);
  // Copies the entry's reading into cellReading and returns its drawn width, or 0 when there is
  // none. planCells then decides whether it goes above the token cell (readingInCell).
  int prepareCellReading(const char* entry, int maxSyllables = 0);
  // Measure the reference Han glyph's ink for the current font (once) and derive bandHeight and
  // cellHeight.
  bool measureHanInk();
  // Lay the token out as a headword band (see GlossState). False leaves the side-cell planner to it.
  bool planBand(const char* token, const char* entry, bool japanese);
  // Point the peek at the card's dictionary when `token` is such a card's word, else the book's.
  void selectDict(const std::string& token);
  bool openAltDict(uint32_t dictHash);
  // A book-dictionary miss tried in the other dictionaries of its group (Try Other Dictionaries),
  // in the order the full lookup sweeps them, at most kMaxGlossFallbacks opened. Reads into
  // raw and leaves useAlt set on a hit.
  size_t readFallback(const std::string& token);
  Dictionary::LookupCtx& lookupCtx() { return useAlt ? alt->ctx : ctx; }
  HalFile& dictFile() { return useAlt ? alt->dict : dict; }
  // Points the gloss at the grammar dictionary; false when it is not installed or not plain text.
  bool useGrammarDict();

  // probePrefixIn for the whole range [lo, hi], served from the one-entry probe cache.
  const Dictionary::PrefixProbe& probeRange(int lo, int hi, const std::string& phrase);
  // The entry for the multi-word range [lo, hi] (joined as `phrase`) into raw. A CJK phrase that
  // only begins a longer headword falls back to its longest leading headword, marked "~" as
  // partial. 0 when nothing starts with the phrase.
  size_t readPhrase(int lo, int hi, const std::string& phrase, bool cjk);

  // The entry for one word into raw: exact, then (Japanese) its dictionary forms, the group's
  // other dictionaries, and a joined name's parts. via/viaForm say how it was found; formNote
  // gets the forms' description ("negative · past"). Returns the entry's length, 0 on a miss.
  size_t readWord(const std::string& token, const char*& via, std::string& viaForm, char* formNote,
                  size_t formNoteSize);
  // The forms and the grammar mark at the start of the body (single words only).
  size_t addNote(size_t n, const char* via, const char* formNote, const std::string& token);
  // Warm the glyphs, plan the cells and fit the entry read for `token` (n bytes in raw, 0 = miss).
  // cellWord is what the cells show; warmCell warms it too. Returns millis() once the warm is done.
  unsigned long fill(const std::string& token, const std::string& cellWord, bool warmCell, size_t n);

  // Paint the box at y: clear, frame, rows. No panel push. tag, when set, is drawn in the top-right
  // corner. Records drawnY / drawnHeight.
  void draw(int frame, const char* tag);

  // Width measurement injected into DictGloss::fit. ctx is the box.
  static int measureWidth(void* ctx, const char* text, EpdFontFamily::Style style, bool isIpa);

 private:
  GfxRenderer& renderer;
};
