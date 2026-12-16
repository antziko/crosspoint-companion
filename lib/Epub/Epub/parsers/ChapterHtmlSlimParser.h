#pragma once

#include <HalStorage.h>
#include <expat.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Epub/FootnoteEntry.h"
#include "Epub/ParsedText.h"
#include "Epub/ReaderRenderSpec.h"
#include "Epub/blocks/ImageBlock.h"
#include "Epub/blocks/TextBlock.h"
#include "Epub/css/CssParser.h"
#include "Epub/css/CssStyle.h"

class Page;
class PageElement;
class GfxRenderer;
class Epub;

#define MAX_WORD_SIZE 200

class ChapterHtmlSlimParser {
  std::shared_ptr<Epub> epub;
  const std::string& filepath;
  GfxRenderer& renderer;
  std::function<void(std::unique_ptr<Page>, uint16_t, uint16_t, uint32_t)> completePageFn;
  std::function<void()> popupFn;  // Popup callback
  bool imagePopupFired = false;   // popupFn fired for the first image probe (single-shot)
  int depth = 0;
  int skipUntilDepth = INT_MAX;
  int boldUntilDepth = INT_MAX;
  int italicUntilDepth = INT_MAX;
  // <pre> state: newlines are hard line breaks and leading indentation is kept.
  int preDepth = INT_MAX;
  bool preSawText = false;     // the newline right after <pre> is dropped, as in HTML
  bool preAtLineStart = true;  // leading whitespace on this line is indentation
  uint8_t prePendingNewlines = 0;
  uint8_t preIndentSpaces = 0;        // leading spaces counted on the current line
  bool suppressParagraphGap = false;  // set while a <pre> line break closes the previous line
  // Outline around the open <pre>, tracked per page: top < 0 means no line on this page yet.
  bool preBoxActive = false;
  int16_t preBoxX = 0;
  int16_t preBoxWidth = 0;
  int16_t preBoxPadV = 0;
  int16_t preBoxTop = -1;
  int16_t preBoxBottom = 0;
  // Depth of the open h1-h6, INT_MAX outside one. Blocks started inside it are not
  // hyphenated: a title split across lines mid-word reads badly.
  int headingDepth = INT_MAX;
  bool blockHyphenationEnabled() const { return hyphenationEnabled && headingDepth == INT_MAX; }
  // Depth of the outermost open <p>/<li>, INT_MAX outside one. A <br> inside it or a heading
  // is a line break within the paragraph: no paragraph gap, no first-line indent. A <br>
  // directly in a <div>/<body> separates paragraphs (CJK web-novel markup) and keeps the gap.
  int lineBreakParaDepth = INT_MAX;
  // The last <br> line break skipped its paragraph gap. If that <br> ends up with no text
  // after it (a trailing <br>), the gap is restored when the next block opens.
  bool brGapDeferred = false;
  // buffer for building up words from characters, will auto break if longer than this
  // leave one char at end for null pointer
  char partWordBuffer[MAX_WORD_SIZE + 1] = {};
  int partWordBufferIndex = 0;
  bool nextWordContinues = false;  // true when next flushed word attaches to previous (inline element boundary)
  // Depth of an open inline element with horizontal margin/padding and no text so far; its end
  // breaks the word (-1 = none). See startElement.
  int spacerGapDepth = -1;
  // Ends the word in progress so the next text starts a new word instead of continuing it.
  void breakInlineWord();
  std::unique_ptr<ParsedText> currentTextBlock = nullptr;
  // Ruby text state
  bool inRuby = false;
  int rubyStartWordIndex = -1;
  bool collectingRubyText = false;
  std::string rubyTextBuffer;
  std::unique_ptr<Page> currentPage = nullptr;
  int16_t currentPageNextY = 0;
  int fontId;
  float lineCompression;
  // Paragraph spacing level (see paragraphGapPx()).
  uint8_t paragraphSpacing;
  uint8_t paragraphAlignment;
  uint16_t viewportWidth;
  uint16_t viewportHeight;
  bool hyphenationEnabled;
  bool focusReadingEnabled;
  // Reader text-spacing, applied to every block this parser lays out. Set through
  // setTextSpacing() rather than the constructor, whose argument list is already long.
  int8_t characterSpacing = 0;
  uint8_t wordSpacingPercent = 100;
  uint8_t imageBleed = 0;                           // see setImageBleed()
  bool furiganaEnabled = true;                      // see setFuriganaEnabled()
  uint8_t paragraphIndent = PARAGRAPH_INDENT_BOOK;  // see setParagraphIndent()
  // Other-language size (setOtherLanguageSize): percent of the reader size, 0 = the book's CSS.
  uint8_t otherLangPercent = 0;
  // The book's primary language subtag, packed by OtherLanguage::code(); 0 = unknown.
  uint16_t bookLanguage = 0;
  float otherLangLineCompression = 0.0f;
  int8_t otherLangCharSpacing = ReaderRenderSpec::OTHER_LANG_SAME;  // see setOtherLanguageSpacing()
  uint8_t otherLangParaSpacing = 0;
  // Letter spacing and paragraph level of a block: its own when it is in the other language.
  int8_t characterSpacingFor(const BlockStyle& style) const {
    return style.langOther && otherLangCharSpacing != ReaderRenderSpec::OTHER_LANG_SAME ? otherLangCharSpacing
                                                                                        : characterSpacing;
  }
  uint8_t paragraphSpacingFor(const BlockStyle& style) const {
    return style.langOther && otherLangParaSpacing != 0 ? otherLangParaSpacing : paragraphSpacing;
  }
  // The line spacing a laid-out line advances by: its own when it is in the other language.
  float lineCompressionFor(const TextBlock& line) const {
    return otherLangLineCompression > 0.0f && line.getBlockStyle().otherLang ? otherLangLineCompression
                                                                             : lineCompression;
  }
  // Sizes of the reader font the laid-out lines use (BlockStyle::fontPt), for the section header.
  uint8_t usedPts[BookFontSizes::MAX_VECTOR_SIZES] = {};
  uint8_t usedPtCount = 0;
  // Book-embedded fonts the laid-out lines use (BlockStyle::embeddedFamily), for the section header.
  EmbeddedFonts::Use usedEmbedded[EmbeddedFonts::MAX_SECTION_FONTS] = {};
  uint8_t usedEmbeddedCount = 0;
  // ReaderRenderSpec::publisherFonts, and the body font mode 1 keeps in the reader font.
  uint8_t publisherFonts = 0;
  uint32_t bodyFontFamily = 0;
  bool bodyFontDetected = false;
  bool detectBodyFont();
  // The embedded font `block` is laid out in, recording it as used; 0 = none.
  int embeddedFontFor(ParsedText& block, BlockStyle& style, bool eligible);
  // The spacing the last laid-out block left below itself (bottom margin + paragraph gap), the
  // page it is on, and whether it was in the other language; see applyBlockTopSpacing.
  struct BlockGap {
    int px = 0;
    int page = -1;
    bool otherLang = false;
  };
  BlockGap lastBlockGap;
  const CssParser* cssParser;
  bool embeddedStyle;
  uint8_t imageRendering;
  std::string contentBase;
  std::string imageBasePath;
  int imageCounter = 0;
  // "[n]" markers written in place of a link's only content, a small image (a note icon): a link
  // with no text has nothing to tap or list. Counted per chapter.
  int imageNoteCounter = 0;

  // Style tracking (replaces depth-based approach)
  struct StyleStackEntry {
    int depth = 0;
    bool hasBold = false, bold = false;
    bool hasItalic = false, italic = false;
    bool hasTextDecoration = false;
    CssTextDecoration textDecoration = CssTextDecoration::None;
    bool hasDirection = false;
    CssTextDirection direction = CssTextDirection::Ltr;
    bool setsParagraphDirection = false;
    bool hasTextAlign = false;
    CssTextAlign textAlign = CssTextAlign::Left;
    bool hasSup = false, sup = false;
    bool hasSub = false, sub = false;
    bool hasTextTransform = false;
    CssTextTransform textTransform = CssTextTransform::None;
    bool hasSmallCaps = false, smallCaps = false;
    float fontScale = 0.0f;  // the element's font-size against its parent's; 0 = none
  };
  std::vector<StyleStackEntry> inlineStyleStack;
  std::vector<BlockStyle> blockStyleStack;  // accumulated block styles from open ancestor elements
  CssStyle currentCssStyle;
  bool effectiveBold = false;
  bool effectiveItalic = false;
  CssTextDecoration effectiveTextDecoration = CssTextDecoration::None;
  bool effectiveDirectionDefined = false;
  CssTextDirection effectiveDirection = CssTextDirection::Ltr;
  bool effectiveTextAlignDefined = false;
  CssTextAlign effectiveTextAlign = CssTextAlign::Left;
  bool effectiveSup = false;
  bool effectiveSub = false;
  CssTextTransform effectiveTextTransform = CssTextTransform::None;
  bool effectiveSmallCaps = false;
  float effectiveInlineScale = 1.0f;  // inline font-size against the block's (book styles only)
  bool capitalizePending = false;     // text-transform: capitalize has not reached this word's first letter
  static constexpr size_t MAX_GRID_TABLE_COLUMNS = 6;
  static constexpr size_t MAX_GRID_TABLE_CELL_WORDS = 32;
  static constexpr size_t MAX_GRID_TABLE_CELL_BYTES = 512;
  int tableDepth = 0;
  bool insideTableCell = false;
  bool tableRowStacked = false;
  uint8_t gridRowBit = 0;  // BlockStyle::GRID_ROW_BIT on every other grid row
  bool tableRowRtl = false;
  // Column widths set by the table's first grid row (see sizeTableColumns); 0 columns = none yet.
  std::array<uint16_t, MAX_GRID_TABLE_COLUMNS> tableColumnWidths{};
  uint8_t tableColumnCount = 0;
  uint16_t tableRowsSpannedRemaining = 0;
  size_t tableCellTextBytes = 0;
  std::vector<std::unique_ptr<ParsedText>> tableRowCells;
  std::array<std::vector<std::shared_ptr<TextBlock>>, MAX_GRID_TABLE_COLUMNS> tableCellLines;
  std::vector<uint32_t> tableLineVisibleOffsets;
  // A one-cell row keeps the paragraph breaks inside its cell: word indices into the row's first
  // cell where a block element began or ended. Applied only once the row ends with that single
  // cell; a second cell drops them, so multi-column rows render exactly as before.
  static constexpr size_t MAX_TABLE_CELL_BREAKS = 32;
  std::array<uint16_t, MAX_TABLE_CELL_BREAKS> tableCellBreaks{};
  uint8_t tableCellBreakCount = 0;
  uint8_t tableRowCellIndex = 0;                 // 1-based index of the latest cell opened in the row
  std::unique_ptr<ParsedText> pendingFirstCell;  // stacked first cell held until the row's column count is known
  // Language runs of a table cell, for the other-language size: the language of its first word,
  // then the word indices where it flips (at block boundaries inside the cell).
  struct CellLangRuns {
    static constexpr uint8_t MAX_FLIPS = 8;
    bool startsOther = false;
    uint8_t count = 0;
    std::array<uint16_t, MAX_FLIPS> at{};
    bool any() const { return startsOther || count > 0; }
    // Whether word `word` is in the other language.
    bool otherAt(const size_t word) const {
      bool other = startsOther;
      for (uint8_t i = 0; i < count && at[i] <= word; ++i) other = !other;
      return other;
    }
  };
  CellLangRuns cellLang;                                                 // the cell being built
  std::array<CellLangRuns, MAX_GRID_TABLE_COLUMNS> tableRowCellLangs{};  // parallel to tableRowCells
  CellLangRuns pendingFirstCellLang;                                     // pendingFirstCell's
  // Block boundaries inside a grid cell: word indices where a block element began or ended. Each
  // piece between them lays out as a paragraph of its own within the column.
  struct CellBreaks {
    static constexpr uint8_t MAX_BREAKS = 16;
    uint8_t count = 0;
    std::array<uint16_t, MAX_BREAKS> at{};
  };
  CellBreaks cellBreaks;                                                // the cell being built
  std::array<CellBreaks, MAX_GRID_TABLE_COLUMNS> tableRowCellBreaks{};  // parallel to tableRowCells
  // A grid cell's pieces: cut at every language flip and block boundary.
  struct CellPieces {
    const CellLangRuns* runs;
    const CellBreaks* breaks;
    // The first cut after word `taken`, or SIZE_MAX when none.
    size_t nextCut(size_t taken) const {
      size_t cut = SIZE_MAX;
      for (uint8_t i = 0; i < runs->count; ++i) {
        if (runs->at[i] > taken) cut = std::min<size_t>(cut, runs->at[i]);
      }
      for (uint8_t i = 0; i < breaks->count; ++i) {
        if (breaks->at[i] > taken) cut = std::min<size_t>(cut, breaks->at[i]);
      }
      return cut;
    }
    // ParsedText::measureNaturalWidths run key: the word's piece index, with bit 0 = other language.
    static uint16_t runAt(const void* ctx, const size_t word) {
      const auto* p = static_cast<const CellPieces*>(ctx);
      uint16_t cuts = 0;
      for (uint8_t i = 0; i < p->runs->count; ++i) cuts += p->runs->at[i] <= word;
      for (uint8_t i = 0; i < p->breaks->count; ++i) cuts += p->breaks->at[i] <= word;
      return static_cast<uint16_t>(cuts << 1 | (p->runs->otherAt(word) ? 1u : 0u));
    }
  };
  // Other-language state of the blocks open inside the cell; [0] is the cell's own.
  static constexpr uint8_t MAX_CELL_LANG_DEPTH = 8;
  std::array<bool, MAX_CELL_LANG_DEPTH> cellLangStack{};
  uint8_t cellLangDepth = 0;
  uint8_t cellLangOverflow = 0;  // blocks opened past the stack's depth, closed without a pop
  void noteTableCellBreak();
  void shiftTableCellBreaks(size_t consumed);
  void emitPendingFirstCellJoined();
  void emitTableCellParagraphs(std::unique_ptr<ParsedText> cell, const CellLangRuns& runs);
  bool listItemBulletOnly = false;  // true when currentTextBlock has only the <li> bullet

  // Tracks the innermost open <ul>/<ol> so <li> knows whether to number itself,
  // bullet itself, or (list-style-type: none) emit no marker at all. Pushed on
  // <ul>/<ol> open, popped on close, so nested lists restart their own counter
  // without disturbing the parent list's.
  struct ListContext {
    bool ordered = false;    // true for <ol>, false for <ul>
    bool styleNone = false;  // true when list-style-type: none is set on this list
    int counter = 0;         // incremented before each direct <li>; used as its number when ordered
    int depth = 0;           // parser depth at open time; matches the depth seen in endElement
                             // for the same tag, so a hidden nested list's close can't pop
                             // an outer list's context
  };
  std::vector<ListContext> listStack;

  // Anchor-to-page mapping: tracks which page each HTML id attribute lands on
  int completedPageCount = 0;
  std::deque<std::pair<std::string, uint16_t>> anchorData;
  std::string pendingAnchorId;          // deferred until after previous text block is flushed
  std::vector<std::string> tocAnchors;  // the list of anchors that are TOC chapter boundaries
  // Inline anchors (<a id>, empty <span id/>) that sit mid-paragraph: recorded on the page of
  // the line holding word `wordIndex` (counted like pendingFootnotes), not at the block start.
  // Fixed pools so a chapter of markers costs no heap beyond each id's string (short ids fit
  // std::string's inline buffer); a full pool falls back to the block-start path.
  struct WordAnchor {
    std::string id;
    int wordIndex = 0;
  };
  static constexpr size_t MAX_PENDING_WORD_ANCHORS = 16;
  std::array<WordAnchor, MAX_PENDING_WORD_ANCHORS> pendingWordAnchors;
  uint8_t pendingWordAnchorCount = 0;
  // Anchors inside a grid table row: the row is laid out (and may move to a new page) only
  // when it ends, so they are recorded on the page its first line lands on.
  static constexpr size_t MAX_PENDING_ROW_ANCHORS = 8;
  std::array<std::string, MAX_PENDING_ROW_ANCHORS> pendingRowAnchors;
  uint8_t pendingRowAnchorCount = 0;
  // An open <span id> that may be an empty marker (<span id="x"/>); text inside cancels it,
  // since converters wrap text in id'd spans by the thousand.
  std::string spanAnchorId;
  int spanAnchorDepth = -1;
  bool splittingTableCell = false;  // emitTableCellParagraphs: a piece's end is not the block's end
  // Per-build counts, reported by Section in the SD debug log.
  struct AnchorStats {
    uint16_t inlineAnchors = 0;  // resolved by word position
    uint16_t rowAnchors = 0;     // resolved to their table row's page
    uint16_t carried = 0;        // marker ended its paragraph; landed on the next block's first line
    uint16_t capped = 0;         // dropped by MAX_ANCHORS_PER_CHAPTER
    uint16_t poolFull = 0;       // a fixed pool was full; recorded by the fallback path instead
  };
  AnchorStats anchorStats;
  uint16_t xpathParagraphIndex = 0;
  uint16_t xpathListItemIndex = 0;
  // Canonical reading-position counter: zero-based Unicode codepoints in visible
  // <body> text. Token offsets flow through line breaking so every completed page
  // records the first source character it renders.
  uint32_t visibleTextOffset = 0;
  uint32_t partWordVisibleOffset = 0;
  uint32_t currentPageVisibleOffset = 0;
  bool currentPageVisibleOffsetSet = false;

  // Page-foot line carrying: a paragraph's lone first or last line, and a heading with none of
  // what follows it, move to the next page with their neighbours. Only the page's trailing text
  // lines are tracked; a page completed by any other path (images, tables) resets them.
  static constexpr size_t MAX_CARRIED_LINES = 6;
  const ParsedText* layoutParagraph = nullptr;  // the block whose lines addLineToPage is placing
  uint8_t paragraphLinesOnPage = 0;             // its lines on the current page
  uint8_t keepWithNextLines = 0;                // a closed heading's lines at the page foot
  uint8_t recentLineCount = 0;
  uint32_t recentLineOffsets[MAX_CARRIED_LINES] = {};  // visible offsets of the last lines, newest last
  uint32_t recentLineAnchors[MAX_CARRIED_LINES] = {};  // anchorData size before each of them
  int recentLinesPage = -1;                            // completedPageCount the tracked lines are on
  bool layoutParagraphHasDropCap = false;              // its first lines sit beside a drop cap: none carry

  // An initial letter: a ::first-letter rule armed at block open, or a floated / oversized span
  // opening the paragraph. The captured text waits for the block's layout (layoutDropCapLines).
  static constexpr size_t MAX_DROP_CAP_BYTES = 12;
  struct DropCapState {
    char text[MAX_DROP_CAP_BYTES + 1] = {};
    uint8_t length = 0;
    uint8_t codepoints = 0;
    uint8_t lines = 0;
    bool bold = false;
    bool firstLetterPending = false;  // ::first-letter armed; capture punctuation plus one letter
    int spanDepth = -1;               // depth of the drop-cap span capturing all its text
  };
  DropCapState dropCap;
  static uint8_t dropCapLines(const CssStyle& style);
  void armFirstLetterDropCap(const char* tagName, const std::string& classAttr);
  bool captureDropCapCodepoint(const char* bytes, int length);
  void cancelDropCapToWord();
  // Lays out the current block's lines (a drop cap's spanned lines first); true when its top
  // spacing is still owed (no line was emitted).
  bool layoutBlockLines(uint16_t effectiveWidth, bool includeLastLine);
  void layoutDropCapLines(int layoutFontId, uint16_t effectiveWidth,
                          const std::function<void(std::shared_ptr<TextBlock>, uint32_t)>& emitLine,
                          bool includeLastLine);
  // Set by a widow/orphan/heading carry for the page it completes: emitCurrentPage widens that
  // page's gaps into the room the carried lines leave, measured from carriedTopY (their old top).
  bool pageLostCarriedLines = false;
  int16_t carriedTopY = -1;

  // Vertical justification by paragraph gaps. Each blank between two text lines of a page (the
  // paragraph gap plus block margins) is recorded as laid out; a line that misses the page foot
  // by a little tightens them to fit, and a page that lost lines to widow/orphan/heading carrying
  // widens them so its text still reaches the foot. Only plain-flow pages (pageAdjustable).
  struct PageGap {
    int16_t y;     // where the blank starts (bottom of the line above it)
    int16_t base;  // its laid-out size
    int16_t cur;   // its size now
  };
  static constexpr size_t MAX_PAGE_GAPS = 24;
  static constexpr int MIN_ADJUSTABLE_GAP = 4;
  PageGap pageGaps[MAX_PAGE_GAPS] = {};
  uint8_t pageGapCount = 0;
  int pageGapsPage = -1;  // completedPageCount the gaps are on
  bool pageAdjustable() const;
  void notePageGap();
  void shiftPageBelow(int y, int delta);
  int spreadOverGaps(int amount, const int (&room)[MAX_PAGE_GAPS], int totalRoom, int sign);
  bool shrinkGapsToFit(int deficit);
  int expandGaps(int roomAtFoot);
  bool gapsCanAbsorbCarry(size_t carry) const;
  // A page-break-after waiting for the next block or image; see applyPendingPageBreak.
  bool pendingPageBreak = false;
  // Open elements with a CSS border or light shade; each emits a PageBorderBox around its
  // content on every page it spans. Deeper nesting than this draws no further boxes.
  struct BoxScope {
    int depth = 0;
    int16_t left = 0;
    int16_t right = 0;
    int16_t padTop = 0;  // outer edge to content, border included
    int16_t padBottom = 0;
    CssBorderSide sides[4];  // top, right, bottom, left
    bool shaded = false;
    int16_t top = -1;  // content extent on the current page, -1 while it has none
    int16_t bottom = -1;
    bool continued = false;  // began on an earlier page
  };
  static constexpr size_t MAX_BOX_SCOPES = 2;
  BoxScope boxScopes[MAX_BOX_SCOPES];
  uint8_t boxScopeCount = 0;
  // Boxes closed on the current page, newest last: a carry moves those holding only carried
  // lines (a bordered heading kept with its text) to the next page.
  struct ClosedBox {
    PageElement* element = nullptr;
    int16_t contentTop = 0;
  };
  static constexpr size_t MAX_CLOSED_BOXES = 4;
  ClosedBox closedBoxes[MAX_CLOSED_BOXES];
  uint8_t closedBoxCount = 0;
  int closedBoxesPage = -1;  // completedPageCount they are on
  bool insideBody = false;
  bool htmlEnded_ = false;
  bool syntheticCharacterData = false;
  uint16_t nonVisibleTextDepth = 0;

  // Footnote link tracking
  bool insideFootnoteLink = false;
  int footnoteLinkDepth = -1;
  uint8_t currentFootnoteLinkId = 0;
  FootnoteEntry currentFootnote = {};
  int currentFootnoteLinkTextLen = 0;
  std::vector<std::pair<int, FootnoteEntry>> pendingFootnotes;  // <wordIndex, entry>
  int wordsExtractedInBlock = 0;

  // Resumable parse state. The one-shot parseAndBuildPages() drives these
  // internally; the incremental section builder drives them across render ticks
  // so a large single chapter can yield between pages instead of blocking the UI
  // until the whole thing is laid out. parseFile_ and the expat parser stay alive
  // for the lifetime of the parse so it can be paused and resumed at buffer
  // boundaries.
  XML_Parser xmlParser_ = nullptr;
  // Latched when a text block ran out of contiguous heap and the parse was stopped
  // (flushPartWordBuffer). Fresh per build (a new parser is created for each Section
  // build), so it needs no explicit reset. Read via outOfMemory().
  bool outOfMemory_ = false;
  HalFile parseFile_;
  uint32_t parseStartTime_ = 0;

  // Latch the OOM flag and, if the parse is still live, halt expat from inside the
  // handler so parseStep() returns Error and the build is abandoned gracefully — instead
  // of the next allocation calling abort() under -fno-exceptions. Safe to call after
  // finishParse() has torn the parser down (xmlParser_ == nullptr): it just sets the flag.
  void signalOutOfMemory(const char* where);

  void updateEffectiveInlineStyle();
  void startNewTextBlock(const BlockStyle& blockStyle);
  void flushPendingAnchor();
  bool isTocAnchor(const std::string& id) const;
  bool anchorCapReached() const;
  int lastLineGlyphBottom() const;
  void placeInlineAnchor(std::string id);
  void queueRowAnchor(std::string id);
  void flushRowAnchors();
  void deferRowAnchorsToNextLine();
  void resolveWordAnchors();
  void carryWordAnchorsToNextBlock();
  void placeWordAnchorsOnCurrentPage();  // a non-text element (image, rule) follows them
  void flushAllPendingAnchors(uint16_t page);
  void flushPartWordBuffer();
  bool replaceLinkIconWithMarker(void* userData);
  void fallbackTableRowToStacked();
  void closeTableCell();
  bool sizeTableColumns(size_t columnCount, uint16_t equalWidth, bool equalSplitAllowed,
                        std::array<uint16_t, MAX_GRID_TABLE_COLUMNS>& widths);
  // Other-language size in table cells. Off unless the setting and the book language are set.
  bool cellLanguagesOn() const { return otherLangPercent != 0 && bookLanguage != 0; }
  void beginCellLanguage(const char* cellLang);
  void openCellBlockLanguage(const char* lang);
  void closeCellBlockLanguage();
  void noteCellLanguage(bool other);
  // Marks a piece of a cell as in the other language or not, and sizes it to match.
  void applyPieceLanguage(ParsedText& piece, bool other) const;
  // Lays `cell` out as stacked paragraphs, one per language run (just the cell when it has one).
  void makeCellPages(std::unique_ptr<ParsedText> cell, const CellLangRuns& runs);
  void finishTableRow();
  void addTableRowSeparator();
  void setCurrentPageVisibleOffset(uint32_t offset);
  void flushLongTextBlockIfNeeded();
  void applyBlockTopSpacing();
  void makePages();
  size_t linesToCarry(size_t& paragraphLines) const;
  size_t keepWithNextCarry() const;
  bool canCarry(size_t carry) const;
  void breakPageCarryingLines(size_t carry, size_t paragraphLines, uint32_t visibleOffset);
  void applyPendingPageBreak();
  // Hands the current page to completePageFn, first closing each open box's slice on it.
  void emitCurrentPage();
  void noteContent(int top, int bottom);
  void openBoxScope(BlockStyle& ownStyle, const CssStyle& cssStyle);
  void closeBoxScope();
  void emitBoxSegment(const BoxScope& box, bool closing);
  // CSS font-size and heading defaults (book styles only), then the other-language size for an
  // element whose `lang` (attribute value, may be null) is not the book's, onto its own block style.
  void applyBlockFontScale(BlockStyle& ownStyle, const CssStyle& cssStyle, const char* tagName, const char* lang) const;
  void applyBlockFontFamily(BlockStyle& ownStyle, const CssStyle& cssStyle, const char* tagName);
  // Font to lay the current text block out in; records its size on the block.
  int layoutFontFor(ParsedText& block);
  // Inline small caps and font sizes (WordFont.h). Entries take them from the element's CSS.
  void applyCaseAndSizeToEntry(StyleStackEntry& entry, const CssStyle& css, const char* tagName) const;
  // The size byte for the word being flushed, from the effective inline style.
  uint8_t inlineWordSize();
  // Small-caps size byte for a block: SMALL_CAPS | the small size (0 when none loads).
  uint8_t smallCapsSize(const BlockStyle& style);
  // Records a size the section's lines use in its header (loaded again before the section draws).
  void noteUsedPt(uint8_t pt);
  void armFirstLineStyle(const char* tagName, const std::string& classAttr);
  bool insidePre() const { return preDepth != INT_MAX && tableDepth == 0; }
  void breakPreLine();
  void emitPreBox();
  static EpdFontFamily::Style fontStyleForTextDecoration(CssTextDecoration decoration);
  static void applyDirectionToEntry(StyleStackEntry& entry, const CssStyle& css);
  static void applyTextDecorationToEntry(StyleStackEntry& entry, const CssStyle& css);
  static void applyVerticalAlignToEntry(StyleStackEntry& entry, const CssStyle& css);
  void pushTableTextStyleEntry(const CssStyle& cssStyle);
  void pushDecorationStyleEntry(CssTextDecoration defaultDecoration, const CssStyle& cssStyle);
  void emitHorizontalRule(const BlockStyle& blockStyle);
  // XML callbacks
  static void XMLCALL startElement(void* userData, const XML_Char* name, const XML_Char** atts);
  static void XMLCALL characterData(void* userData, const XML_Char* s, int len);
  static void XMLCALL defaultHandlerExpand(void* userData, const XML_Char* s, int len);
  static void XMLCALL endElement(void* userData, const XML_Char* name);

 public:
  explicit ChapterHtmlSlimParser(
      std::shared_ptr<Epub> epub, const std::string& filepath, GfxRenderer& renderer, const int fontId,
      const float lineCompression, const uint8_t paragraphSpacing, const uint8_t paragraphAlignment,
      const uint16_t viewportWidth, const uint16_t viewportHeight, const bool hyphenationEnabled,
      const bool focusReadingEnabled,
      const std::function<void(std::unique_ptr<Page>, uint16_t, uint16_t, uint32_t)>& completePageFn,
      const bool embeddedStyle, const std::string& contentBase, const std::string& imageBasePath,
      const uint8_t imageRendering = 0, std::vector<std::string> tocAnchors = {},
      const std::function<void()>& popupFn = nullptr, const CssParser* cssParser = nullptr)

      : epub(epub),
        filepath(filepath),
        renderer(renderer),
        fontId(fontId),
        lineCompression(lineCompression),
        paragraphSpacing(paragraphSpacing),
        paragraphAlignment(paragraphAlignment),
        viewportWidth(viewportWidth),
        viewportHeight(viewportHeight),
        hyphenationEnabled(hyphenationEnabled),
        focusReadingEnabled(focusReadingEnabled),
        completePageFn(completePageFn),
        popupFn(popupFn),
        cssParser(cssParser),
        embeddedStyle(embeddedStyle),
        imageRendering(imageRendering),
        contentBase(contentBase),
        imageBasePath(imageBasePath),
        tocAnchors(std::move(tocAnchors)) {}

  ~ChapterHtmlSlimParser();

  // One-shot parse: builds every page before returning (begin + step* + finish).
  // Must be called before parseAndBuildPages(); the values are read per block during layout.
  void setTextSpacing(const int8_t character, const uint8_t wordPercent) {
    characterSpacing = character;
    wordSpacingPercent = wordPercent;
  }
  // Px a large image may extend past each side of the viewport (the reader's screen margin).
  void setImageBleed(const uint8_t px) { imageBleed = px; }
  // False drops every <rt> annotation, so no word carries ruby and no line reserves its leading.
  void setFuriganaEnabled(const bool enabled) { furiganaEnabled = enabled; }
  // A horizontal Japanese book with furigana on gives every line the ruby band (see BlockStyle).
  void reserveRubyBand(TextBlock& line) const;
  // Paragraph indent level, see PARAGRAPH_INDENT_BOOK.
  void setParagraphIndent(const uint8_t level) { paragraphIndent = level; }
  // Blocks whose lang names another language than `bookLanguageCode` (OtherLanguage::code) are
  // laid out at `percent` of the reader size; 0 leaves them to the book's CSS.
  void setOtherLanguageSize(const uint8_t percent, const uint16_t bookLanguageCode) {
    otherLangPercent = percent;
    bookLanguage = bookLanguageCode;
    // Its face is loaded first, ahead of the sizes the book's CSS asks for.
    BookFontSizes::reserveOtherLanguage(fontId, percent != 0 && bookLanguageCode != 0 ? percent / 100.0f : 0.0f);
  }
  // Other-language lines' line spacing multiplier; 0 = the text's.
  void setOtherLanguageLineCompression(const float compression) { otherLangLineCompression = compression; }
  // Other-language letter spacing (px, ReaderRenderSpec::OTHER_LANG_SAME = the text's) and
  // paragraph spacing level after its paragraphs (0 = the text's).
  void setOtherLanguageSpacing(const int8_t character, const uint8_t paragraph) {
    otherLangCharSpacing = character;
    otherLangParaSpacing = paragraph;
  }
  // The reader-font sizes the lines laid out so far use; 0-terminated when fewer than the max.
  const uint8_t* usedFontPts() const { return usedPts; }
  void setPublisherFonts(const uint8_t mode) { publisherFonts = mode; }
  const EmbeddedFonts::Use* usedEmbeddedFonts() const { return usedEmbedded; }
  bool parseAndBuildPages();

  // Resumable parse, for the incremental section builder. Drive as:
  //   if (!beginParse()) fail;
  //   loop: switch (parseStep()) { More: keep going / yield; Done: finishParse(); Error: abortParse(); }
  // Pages are emitted via completePageFn as they complete during parseStep(), so
  // the caller can stop once enough pages are built and resume on a later tick.
  enum class ParseStatus { More, Done, Error };
  bool beginParse();
  // chunkBytes = 0 parses the default 1 KB; background builds pass less so a yield check
  // comes before a dense CJK chunk's many glyph faults, not after them.
  ParseStatus parseStep(size_t chunkBytes = 0);
  // True when the last Error was a graceful stop after the heap could no longer grow a
  // text block's word vectors (see flushPartWordBuffer), not a malformed-markup error.
  // The caller reports it as a low-heap build failure rather than a parse failure.
  bool outOfMemory() const { return outOfMemory_; }
  bool finishParse();  // flush the trailing page and tear down; returns true
  void abortParse();   // tear down without flushing (error / abandon)

  void addLineToPage(std::shared_ptr<TextBlock> line, uint32_t visibleOffset);
  const std::deque<std::pair<std::string, uint16_t>>& getAnchors() const { return anchorData; }
  const AnchorStats& getAnchorStats() const { return anchorStats; }

  // Byte progress of the in-flight parse, used to estimate a still-building section's total page
  // count (a giant single-spine book never fully lays out, so its real count is unknown). Valid
  // between beginParse() and finishParse()/abortParse().
  size_t parseBytesConsumed() { return parseFile_ ? parseFile_.position() : 0; }
  size_t parseTotalBytes() { return parseFile_ ? parseFile_.size() : 0; }
};
