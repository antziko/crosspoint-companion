#pragma once

#include <EpdFontFamily.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../../lib/Epub/Epub/blocks/BookFontSizes.h"

class GfxRenderer;
class MappedInputManager;

// Orientation-aware word-selection navigator.
// Holds a flat list of on-screen words organised into rows and tracks the
// currently highlighted word.  handleNavigation() processes directional input;
// handleMultiSelectInput() processes Confirm/Back for multi-word selection.
// The calling activity owns single-select Confirm/Back and activity-specific logic.
class WordSelectNavigator {
 public:
  // One selectable token. Kept as small as it can be made: CJK layout tokenises one
  // word per *character* (ParsedText.cpp:399-423), so a Chinese page yields ~400 of
  // these against ~60 for the same page in English, and the flat array needs all of it
  // in ONE contiguous block. At the old 32 bytes a 256-entry growth step asked for 8192
  // against a 7412-byte largest free block and abort()ed in extractWords. Every field
  // below is sized against a single page, not a book.
  struct WordInfo {
    uint16_t textOffset = 0;
    uint16_t textLen = 0;
    uint16_t lookupOffset = 0;
    uint16_t lookupLen = 0;
    int16_t screenX = 0;
    int16_t screenY = 0;
    int16_t width = 0;
    int16_t row = 0;
    // Flat indices of the hyphenated other half (EPUB only), -1 when unpaired. int16_t
    // because these index words on one page, which is in the hundreds.
    int16_t continuationIndex = -1;  // index of hyphenated second half
    int16_t continuationOf = -1;     // index of hyphenated first half
    EpdFontFamily::Style style = EpdFontFamily::REGULAR;
    // Selects between the two font ids held by the navigator (see setFonts). The
    // definition view renders IPA runs in a different font from the body; word-select
    // over book text sets neither flag nor a second font, so it always resolves to the
    // reader font. Storing the flag rather than the id keeps this struct 2-byte aligned.
    bool isIpa : 1 = false;
    // Centre the band on the word's ink rather than its advance box (see inkInsets). Set for
    // book-text Latin words, whose first and last glyphs sit unevenly in their cells.
    bool inkCentred : 1 = false;
    // Horizontal padding of the highlight band (see bandPadX, at most kMaxBandPadX). These four
    // share one byte, so a page of words costs no more than before.
    uint8_t padX : 3 = 2;
    // A line the book sized apart from the reader font (a heading, the other language): its
    // BookFontSizes size index, 0 = the body font. See sizeIndexForPt.
    uint8_t sizeIndex : 3 = 0;
  };

  // Horizontal highlight padding for a Latin word on a line whose inter-word gap is
  // lineGapWidth. A capital like N inks right up to its advance edge, so a 2 px band reads as
  // a box cut through the last letter; half the gap is clear of the neighbour's ink, and the
  // cap keeps a stretched justified line from growing wide slabs. CJK and dash-split parts
  // have no gap to their neighbour and keep the default.
  static constexpr uint8_t kMinBandPadX = 2;
  static constexpr uint8_t kMaxBandPadX = 6;  // fits WordInfo::padX's 3 bits
  static constexpr uint8_t bandPadX(const int lineGapWidth) {
    return static_cast<uint8_t>(
        std::max<int>(kMinBandPadX, std::min<int>({lineGapWidth / 2, lineGapWidth - 2, kMaxBandPadX})));
  }

  // Offsets from the advance box [0, width) to the word's drawn ink: left is where the ink
  // starts, right how far short of width it ends (negative when it draws past width). A band
  // from screenX + left to screenX + width - right, padded equally, has an even margin on both
  // sides. Both are 0 when the metrics are unavailable or implausible. `text` must be
  // NUL-terminated; the glyphs are the ones the band is about to draw, so the lookups are warm.
  static void inkInsets(const GfxRenderer& renderer, int fontId, const char* text, EpdFontFamily::Style style,
                        int width, int& left, int& right);

  // Words are extracted in flat order and assigned to rows in that same order
  // (organizeIntoRows), so a row's members are always the contiguous flat range
  // [firstWord, firstWord + wordCount). Holding that as two integers rather than a
  // std::vector<int> per row removes ~14 small heap blocks per CJK page, each of which
  // used to grow by doubling *interleaved with* the large word-array growth — the
  // allocator traffic that shredded the largest free block right before the abort.
  struct Row {
    int16_t yPos = 0;
    int16_t firstWord = 0;
    int16_t wordCount = 0;
  };

  // The whole point of the two structs above is their size; a stray int would undo it.
  static_assert(sizeof(WordInfo) == 22, "WordInfo must stay 22 bytes - see the comment above");
  static_assert(sizeof(Row) == 6, "Row must stay 6 bytes - see the comment above");

  // Members of row r, by position within the row. No bounds checking: callers index
  // with values derived from rowSize(r), exactly as they did with wordIndices[i].
  int rowSize(int r) const { return rows[r].wordCount; }
  bool rowEmpty(int r) const { return rows[r].wordCount == 0; }
  int wordAt(int r, int i) const { return rows[r].firstWord + i; }
  // Position of flat index `flat` within row r. Replaces the linear scans that used to
  // search wordIndices for it.
  int posInRow(int r, int flat) const { return flat - rows[r].firstWord; }
  // Top y of row r. organizeIntoRows groups words into a row with a 2 px tolerance, so two words
  // on the same row can report screenY values a pixel or two apart. Anything that positions UI
  // relative to "the row the cursor is on" must use this, or a plain left/right step inside one
  // row moves that UI. Unchecked, like the three accessors above.
  int rowY(int r) const { return rows[r].yPos; }

  // Bounding rectangle in framebuffer coordinates. Used by the differential
  // repaint path to identify which screen region to push to the panel.
  struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };

  // Initial vertical placement of the selection marker. Caller (EpubReader) chooses
  // the band from current-page dwell when the dwell-marker setting is enabled; defaults
  // to Middle (legacy behaviour) for every other caller.
  enum class InitialMarker { Top, Middle, Bottom };

  // Load pre-populated, pre-organised words, rows, and string pool.
  // Places the initial selection on the row given by initialMarker (Top = ~1/4 down,
  // Middle = centre, Bottom = ~3/4 down), clamped to the available rows.
  // When consumeInitialConfirm is true, the first Confirm release is ignored
  // (prevents the long-press that opened word selection from also triggering multi-select).
  void load(std::vector<WordInfo> words, std::vector<Row> rows, std::string textPool,
            bool consumeInitialConfirm = false, InitialMarker initialMarker = InitialMarker::Middle);

  // Hand the loaded list back (the navigator is empty until the next load or replaceWords).
  void takeWords(std::vector<WordInfo>& w, std::vector<Row>& r, std::string& pool) {
    w = std::move(words);
    r = std::move(rows);
    pool = std::move(textPool);
    words.clear();
    rows.clear();
    textPool.clear();
  }
  // Swap in a re-tokenised list of the SAME page (CJK characters merged into words) and put the
  // cursor on flat index `cursor`. Every other piece of state -- the swallowed Confirm release,
  // the repeat arming, the highlight snapshot -- carries over. Not during a range.
  void replaceWords(std::vector<WordInfo> w, std::vector<Row> r, std::string pool, int cursor);

  // Access null-terminated display text from the pool.
  const char* getDisplay(const WordInfo& w) const { return textPool.data() + w.textOffset; }
  // Access null-terminated lookup text from the pool.
  const char* getLookup(const WordInfo& w) const { return textPool.data() + w.lookupOffset; }

  // Fonts the word list was laid out in. Only ever two across both callers — the body
  // font, and the IPA font the definition view uses for pronunciation runs — so they
  // live here once instead of costing 4 bytes in every WordInfo. Call before load();
  // ipa defaults to body, which is what word-select over book text wants.
  // ipaDy shifts an IPA word's draw y so it keeps the body font's baseline: drawText places a
  // run by the top of its cell, so a font with a different ascender would otherwise sit on its
  // own baseline. Pass the same value the caller draws the unhighlighted line with.
  void setFonts(int bodyFontId, int ipaFontId = 0, int ipaDy = 0) {
    bodyFontId_ = bodyFontId;
    ipaFontId_ = ipaFontId != 0 ? ipaFontId : bodyFontId;
    ipaDy_ = ipaFontId_ != bodyFontId_ ? ipaDy : 0;
  }
  // Extra px between glyphs when a highlighted word is redrawn; match what the page drew with.
  void setTracking(const int8_t tracking) { tracking_ = tracking; }
  int fontIdFor(const WordInfo& w) const {
    if (w.isIpa) return ipaFontId_;
    if (w.sizeIndex >= FIRST_EMBEDDED_INDEX) {
      const int id = embeddedFontIds_[w.sizeIndex - FIRST_EMBEDDED_INDEX];
      return id != 0 ? id : bodyFontId_;
    }
    return BookFontSizes::fontIdForSizeIndex(bodyFontId_, w.sizeIndex);
  }
  // Size indexes from here up are the page's book-embedded fonts (EmbeddedFonts), in the order
  // setEmbeddedFonts lists them; below, the reader font's sizes (BookFontSizes).
  static constexpr uint8_t FIRST_EMBEDDED_INDEX = 5;
  static constexpr int MAX_EMBEDDED = BookFontSizes::MAX_SIZE_INDEX - FIRST_EMBEDDED_INDEX + 1;
  static_assert(BookFontSizes::MAX_VECTOR_SIZES < FIRST_EMBEDDED_INDEX &&
                    std::size(BuiltinFontSizes::POINTS) < FIRST_EMBEDDED_INDEX,
                "embedded fonts take the size indexes the reader font's sizes leave free");
  // Call before load(); 0 = unused.
  void setEmbeddedFonts(const int (&ids)[MAX_EMBEDDED]) { std::copy(std::begin(ids), std::end(ids), embeddedFontIds_); }
  // The word's line height: its own size's, else the caller's (the body font's).
  int lineHeightFor(const WordInfo& w, const int lineHeight) const {
    return w.sizeIndex && sizedLineHeights_[w.sizeIndex - 1] ? sizedLineHeights_[w.sizeIndex - 1] : lineHeight;
  }
  static uint8_t sizeIndexForPt(const int bodyFontId, const uint8_t pt) {
    return BookFontSizes::sizeIndexForPt(bodyFontId, pt);
  }
  // Line heights of the book's sizes, by size index - 1 (BookFontSizes::fontIdForSizeIndex), for
  // words laid out at one of them. Call before load().
  void setSizedLineHeights(const uint8_t (&heights)[BookFontSizes::MAX_SIZE_INDEX]) {
    std::copy(std::begin(heights), std::end(heights), sizedLineHeights_);
  }
  int drawYFor(const WordInfo& w) const { return w.screenY + (w.isIpa ? ipaDy_ : 0); }

  // Whether the cursor avoids DictStopwords closed-class words ("the", "a", "you"): it is
  // placed on a content word at load(), row navigation prefers one, and a left/right step
  // walks past them. On for lookup, where those words are never the target. Off for quote
  // selection, which has to reach every word of the quote verbatim. Call before load().
  void setSkipStopwords(bool enabled) { skipStopwords_ = enabled; }
  // DictStopwords::HAN_STOPWORDS (的, 了, 我) are skipped only once set: a page still split one
  // stop per character would otherwise skip 了 in 了解. Set for a Chinese book once its page's
  // characters are merged into words.
  void setHanStopwordsActive(bool active) { hanStopwordsActive_ = active; }
  // Words never skipped as stopwords (grammar stops such as まで after a verb). Not owned: the
  // caller keeps the list alive and clears it before replacing it.
  void setKeptWords(const int16_t* flats, size_t count) {
    keptWords_ = flats;
    keptCount_ = count;
  }
  // Holding a direction jumps instead of repeating: Left/Right to the first/last token of the
  // row, Up/Down to the first/last row (nearest the current column). The hold's release is then
  // swallowed rather than taken as one more step.
  void setHoldJumps(bool enabled) { holdJumps_ = enabled; }
  // A single step that would wrap past either end of the page (Next on the last word, Prev on
  // the first, or a row step off the last/first row) leaves the cursor where it is and is
  // reported by takePageEdge() instead: +1 past the end, -1 before the start, 0 none. The gloss
  // box turns the page on it. Not in multi-select, which keeps wrapping.
  void setStopAtPageEdges(bool enabled) { stopAtPageEdges_ = enabled; }
  // The multi-select counterpart, forward only: a step past the last word while a range is open
  // reports +1 instead of wrapping, so a highlight can carry on onto the next page.
  void setRangeStopsAtPageEnd(bool enabled) { rangeStopsAtPageEnd_ = enabled; }
  // Flat index ranges [lo, hi) the cursor never stops on: arrows, jumps and taps pass over them
  // (a bilingual book's other-language lines in a lookup). Ranges past kMaxSkipRanges stay
  // reachable. Moves the cursor off a skipped word; call again after replaceWords.
  struct Range {
    int16_t lo;
    int16_t hi;
  };
  static constexpr uint8_t kMaxSkipRanges = 24;
  void setSkipRanges(const Range* ranges, uint8_t count);
  bool isSkippedAt(int flatIdx) const;
  // Taps still reach words in the skip ranges (steps pass over them): a bilingual book's
  // other-language lines with the gloss box on, whose words open their own dictionary.
  void setSkipRangesTappable(bool on) { skipRangesTappable_ = on; }
  // Also skip tokens that are only a number (digits, full-width digits, and the punctuation a
  // number carries: "8.", "1-3", "50%"). Stepping, tapping and placement all pass over them.
  void setSkipNumbers(bool on) {
    skipNumbers_ = on;
    moveOffSkipped();
  }
  // The order Prev/Next walk the words in, as flat ranges (one per line) that together cover
  // every word; none = flat order. A grid table row lists its lines column by column. A count
  // over kMaxOrderRanges is ignored.
  static constexpr uint8_t kMaxOrderRanges = 64;
  void setReadingOrder(const Range* ranges, uint8_t count);
  // The word after (or before) flatIdx in reading order, -1 past either end.
  int readingNeighbor(int flatIdx, bool forward) const;
  // The first / last word in reading order, -1 when there are none.
  int firstInReadingOrder() const;
  int lastInReadingOrder() const;
  int takePageEdge() {
    const int edge = pageEdge_;
    pageEdge_ = 0;
    return edge;
  }
  // A vertical (tategaki) page: each Row is a column, rows run right to left, and a word's
  // `width` is its extent DOWN the column; every column is columnWidth wide. Highlights invert
  // the box rather than redraw the text, which a column cannot be drawn through. Call before load().
  // `columnWidths`, one per Row when given, narrows a column whose text is set smaller than the
  // body (Other Size): its box then covers the text, not the body's whole cell.
  void setVertical(int columnWidth, std::vector<uint8_t> columnWidths = {}) {
    vertical_ = columnWidth > 0;
    columnWidth_ = columnWidth;
    columnWidths_ = std::move(columnWidths);
  }
  bool isVertical() const { return vertical_; }
  // Words [first, first + count) are characters drawn enlarged (the definition page's CJK headword
  // band), `height` px tall from their screenY. Their highlight inverts that box, as a vertical
  // page's does, since redrawing the text would draw it at body size. Cleared by reset().
  void setInvertBand(int first, int count, int height) {
    bandFirst_ = count > 0 ? first : -1;
    bandCount_ = count > 0 ? count : 0;
    bandHeight_ = height;
  }
  bool inInvertBand(int flatIdx) const { return flatIdx >= bandFirst_ && flatIdx < bandFirst_ + bandCount_; }

  // Organise a flat word list into rows by Y coordinate (2px tolerance).
  // Sets each word's row field and populates the rows vector.
  static void organizeIntoRows(std::vector<WordInfo>& words, std::vector<Row>& rows);

  // Link the last word of each row that ends with a trailing hyphen to the
  // first word of the next row, marking them as a compound pair via
  // continuationIndex / continuationOf. Also stores a merged lookup text
  // (hyphen stripped) shared by both halves for dictionary lookup.
  // Words whose text both starts and ends with '-' (e.g. -re-) are standalone
  // affix tokens and are skipped — they are not compound-word first halves.
  static void mergeHyphenatedPairs(std::vector<WordInfo>& words, const std::vector<Row>& rows, std::string& textPool);

  // Append a null-terminated string to a text pool. Returns the offset.
  // Uses manual linear +256 growth to avoid std::string doubling.
  static uint16_t poolAppend(std::string& pool, const char* s, size_t len);

  // Process navigation input for the current screen orientation.
  // Returns true if the selection changed (caller should requestUpdate).
  // Does NOT consume Confirm or Back.
  // swapAxes trades the two button pairs' roles: the side pair walks word by word
  // and the front pair moves between rows. Passed in rather than read from settings
  // so this file stays free of CrossPointSettings (see test/dict-word-select-nav).
  // wordStep: +1/-1 steps one word along the reading order as if the word-next/prev button was
  // released (a touch swipe), 0 for none.
  bool handleNavigation(const MappedInputManager& input, const GfxRenderer& renderer, bool swapAxes = false,
                        int wordStep = 0);

  // Flat index of the word whose box contains (x, y) in screen coordinates, grown by
  // `slop` on every side for finger error; -1 when the point hits no word. Word boxes
  // never overlap once the slop is applied — at worst they touch — so first hit wins.
  int wordIndexAtPoint(int x, int y, int lineHeight, int slop = 4) const;

  // Put the cursor on flat index `idx`. Returns true when it actually moved, so the
  // caller knows whether to repaint. For a pointing device, which addresses a word
  // directly instead of stepping to it: the goal column is cleared exactly as a
  // left/right step clears it, so the next row move aims from the word the finger
  // picked rather than from wherever the cursor came from.
  // allowSkipped: a tap may land on a skip-range word (setSkipRangesTappable).
  bool selectFlatIndex(int idx, bool allowSkipped = false);

  // Currently highlighted word. nullptr if the word list is empty.
  const WordInfo* getSelected() const;

  // The paired half of the selected hyphenated word (EPUB use only).
  // When on the first half returns the second half; when on the second half returns the first.
  // Returns nullptr when the selected word has no paired half.
  const WordInfo* getPairedHalf() const;

  bool isEmpty() const { return words.empty(); }
  int wordCount() const { return static_cast<int>(words.size()); }

  // Flat index of the current cursor word. -1 if empty.
  int getCurrentFlatIndex() const;

  // Word at flat index idx. nullptr if out of bounds.
  const WordInfo* getWordAt(int idx) const;

  // Join display text of words in range [fromIdx, toIdx] (inclusive, either order).
  // Returns raw joined string; caller should apply Dictionary::cleanWord() if needed.
  std::string buildPhrase(int fromIdx, int toIdx) const;

  // Join the words in [fromIdx, toIdx] as they are DRAWN, not as they are looked up.
  // buildPhrase joins getLookup(), which in the definition view is Dictionary::cleanWord()
  // of the token -- right for a lookup, wrong for text the user asked to keep, because it
  // drops the punctuation they can see. A dictionary note stores this instead, which is also
  // what lets it be matched back against the page it came from (DictNotes::findSpans).
  std::string buildDisplayPhrase(int fromIdx, int toIdx) const;

  // Join words within [lo, hi] while ALWAYS keeping [keepLo, keepHi], growing outward one
  // word at a time (the side that has taken fewer words goes first) for as long as the
  // joined text stays within maxBytes and the window within maxWords words.
  //
  // The flashcard excerpt needs this: trimming a too-long sentence from either end drops
  // the looked-up word itself, and the card face underlines the word by searching for it
  // in the excerpt, so a dropped word is an un-underlined card.
  //
  // The budget counts lookupLen + 1 per word, which is an upper bound on what the join
  // costs (it over-counts the separator CJK does not take, and a hyphenated second half
  // buildPhrase skips), so the result never exceeds maxBytes.
  std::string buildPhraseWindow(int lo, int hi, int keepLo, int keepHi, int maxBytes, int maxWords) const;

  // The drawn sentence around [keepLo, keepHi] (bounded by endsSentence tokens), within
  // maxBytes and maxWords and always keeping the selection. A flashcard excerpt for a word
  // chosen inside a definition.
  std::string buildSentenceExcerpt(int keepLo, int keepHi, int maxBytes, int maxWords) const;

  // The token closes a sentence: . ! ? or CJK 。！？ (or …), optionally inside closing quotes.
  static bool endsSentence(const char* s);

  // --- Multi-select support (shared by WordSelect and Definition activities) ---

  enum class MultiSelectAction { None, Consumed, PhraseReady, ExitedMultiSelect, EnteredMultiSelect };

  bool isMultiSelecting() const { return inMultiSelectMode; }

  // Anchor (start) flat word index of the in-progress / just-confirmed multi-select range.
  // Stays valid after handleMultiSelectInput returns PhraseReady (only the mode flag is
  // cleared there), so a caller can pair it with getCurrentFlatIndex() to recover the
  // confirmed [anchor, cursor] range. -1 when no range was started.
  int getAnchorFlatIndex() const { return anchorFlatIndex; }

  // Start a ranged selection at `flatIdx` and put the cursor there, without the Confirm
  // long-press handleMultiSelectInput waits for. For a pointing device, which names the
  // anchor directly, and for a caller that already knows it. No Confirm hold is in flight,
  // so there is no release to swallow. Returns false (changing nothing) when out of range.
  bool beginMultiSelectAt(int flatIdx);
  // Drop a range begun by beginMultiSelectAt, keeping the cursor where it is.
  void endMultiSelect() {
    inMultiSelectMode = false;
    anchorFlatIndex = -1;
  }

  // Process Confirm/Back for multi-select state machine.
  // Returns PhraseReady when a phrase range is confirmed (raw phrase in outPhrase).
  // Returns EnteredMultiSelect on long-press Confirm that enters multi-select.
  // Returns Consumed when a long-press was detected but no valid word (caller should return).
  // Returns ExitedMultiSelect on Back during multi-select.
  // Returns None when no multi-select-relevant input occurred.
  MultiSelectAction handleMultiSelectInput(const MappedInputManager& input, std::string& outPhrase,
                                           unsigned long longPressMs = 600);

  // Draw inverted highlight for selected word(s).  Uses WordInfo::fontId.
  // In multi-select: highlights the anchor..cursor range.
  // In single-select: highlights the cursor word (+ hyphenated continuation if any).
  // hollowAnchor draws a range's anchor as plain text boxed inside its own cell, not as a band.
  void renderHighlight(const GfxRenderer& renderer, int lineHeight, bool hollowAnchor = false) const;

  // Compute the union of the previous and current highlight bounding rectangles,
  // padded by 2 px on every side to cover renderHighlight's fillRect border.
  // When prevWordIdx is -1 (no previous highlight), returns just the current
  // highlight's padded bounds.
  // renderer is needed only for inkCentred words; without it their bands use the advance box.
  Rect computeDirtyRect(int prevWordIdx, int currWordIdx, int lineHeight, const GfxRenderer* renderer = nullptr) const;

  // Differential repaint: restore pixels under the previous highlight, snapshot
  // pixels under the new highlight, then draw the new highlight. The caller
  // pushes via GfxRenderer::displayBuffer (full panel) — the savings come from
  // skipping page->render, not from a smaller push. The returned dirty rect is
  // unused by current callers; only the optional's .has_value() distinguishes
  // success from fallback.
  //
  // Returns std::nullopt when the caller must fall back to a full repaint:
  //   - the new highlight is too large for HighlightSnapshot's buffer
  //   - the selection has a hyphenated continuation (multi-word fallback for now)
  //   - the navigator is in multi-select mode
  //   - the snapshot capture is rejected by the renderer (e.g. out of bounds)
  //
  // Mutates internal snapshot state, so this method is non-const.
  std::optional<Rect> renderHighlightDifferential(GfxRenderer& renderer, int lineHeight, int prevWordIdx,
                                                  int currWordIdx);

  // Pixel snapshot for one rectangular framebuffer region. The pixel buffer is
  // allocated on the first capture and kept for the navigator's lifetime, so a
  // screen that never highlights (a definition opened from a flashcard) does not
  // carry 4 KB inside its activity object, and the cursor moves that do use it
  // allocate nothing. If the buffer cannot be had, capture() fails and the caller
  // takes its full-repaint fallback. Used by renderHighlightDifferential to
  // capture pixels under a highlight before it is drawn, so a later cursor move
  // can restore them and wipe the old highlight without re-rendering the page.
  //
  // Relationship to GfxRenderer::storeBwBuffer / restoreBwBuffer: that pair
  // captures the *entire* framebuffer to a heap-allocated buffer for grayscale
  // rendering. HighlightSnapshot is region-scoped (one word's bounding rect)
  // and reuses its one buffer, so it can run on every cursor move without
  // fragmentation pressure.
  //
  // Safety: the renderer byte-aligns the captured rectangle along the
  // panel-memory x-axis, expanding the captured region by up to 7 pixels per
  // side along that axis. In Landscape orientations this is the screen
  // horizontal axis (extra pixels on the left/right of the highlight); in
  // Portrait orientations the memory x-axis is the screen vertical axis, so
  // the extra pixels sit above and below the highlight in screen space.
  // restore() pastes those back unchanged, which is correct only as long as
  // nothing else writes to the framebuffer between capture() and restore().
  // In word-select that holds: the page is drawn once on entry and the only
  // other framebuffer writer is the highlight itself. Adding a path that
  // draws over those neighboring pixels (e.g. an overlay layered above this
  // one) would invalidate that assumption.
  //
  // Sizing: 4096 bytes covers a worst-case ~800 x 40 px region (e.g., a single
  // wide word's bounding rect in landscape). When the requested region exceeds
  // capacity, capture() returns false and the caller falls back to a full
  // repaint instead.
  struct HighlightSnapshot {
    static constexpr size_t MAX_SNAPSHOT_BYTES = 4096;

    // Capture the framebuffer rectangle into the internal buffer.
    // Returns true on success; false if the region exceeds capacity, is empty,
    // is out of bounds, or the renderer rejects it.
    bool capture(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const GfxRenderer& renderer);

    // Paste the captured pixels back into the framebuffer at the original
    // coordinates. No-op if the snapshot is not valid.
    void restore(GfxRenderer& renderer) const;

    bool valid() const { return bytes_ > 0; }
    void clear() { bytes_ = 0; }

    uint16_t x() const { return x_; }
    uint16_t y() const { return y_; }
    uint16_t w() const { return w_; }
    uint16_t h() const { return h_; }

   private:
    uint16_t x_ = 0;
    uint16_t y_ = 0;
    uint16_t w_ = 0;
    uint16_t h_ = 0;
    size_t bytes_ = 0;
    std::unique_ptr<uint8_t[]> buf_;
  };

  void reset();

 private:
  std::vector<WordInfo> words;
  std::vector<Row> rows;
  std::string textPool;
  int bodyFontId_ = 0;
  int ipaFontId_ = 0;
  // Baseline shift applied to IPA words (see setFonts). Also widens their highlight band so a
  // raised glyph is neither clipped by the inverse fill nor left behind by a differential
  // restore, which only repaints boundsForWord's rect.
  int ipaDy_ = 0;
  int8_t tracking_ = 0;
  uint8_t sizedLineHeights_[BookFontSizes::MAX_SIZE_INDEX] = {};
  int embeddedFontIds_[MAX_EMBEDDED] = {};
  bool skipStopwords_ = true;
  bool hanStopwordsActive_ = false;
  const int16_t* keptWords_ = nullptr;
  size_t keptCount_ = 0;
  bool skipNumbers_ = false;
  bool skipRangesTappable_ = false;
  bool isTapSkippedAt(int flatIdx) const;
  bool isNumberAt(int flatIdx) const;
  Range skipRanges_[kMaxSkipRanges] = {};
  uint8_t skipRangeCount_ = 0;
  Range order_[kMaxOrderRanges] = {};
  uint8_t orderCount_ = 0;
  // Index into order_ of the range holding flatIdx, -1 for none.
  int orderRangeOf(int flatIdx) const;
  // flatIdx's position in reading order (flat order without one).
  int readingPos(int flatIdx) const;
  // Put the cursor on flatIdx (unchecked).
  void placeAt(int flatIdx) {
    currentRow = words[flatIdx].row;
    currentWordInRow = posInRow(currentRow, flatIdx);
  }
  bool vertical_ = false;
  int columnWidth_ = 0;
  std::vector<uint8_t> columnWidths_;
  int columnWidthOf(const WordInfo& w) const {
    return w.row >= 0 && static_cast<size_t>(w.row) < columnWidths_.size() && columnWidths_[w.row] > 0
               ? columnWidths_[w.row]
               : columnWidth_;
  }
  int bandFirst_ = -1;
  int bandCount_ = 0;
  int bandHeight_ = 0;
  int currentRow = 0;
  int currentWordInRow = 0;
  bool inMultiSelectMode = false;
  bool confirmReleaseConsumed = false;
  int anchorFlatIndex = -1;

  // Centre X of one word — the coordinate every row-navigation comparison is made against.
  // On a vertical page the same comparison runs down the column, so it is the centre Y.
  int wordCenterX(int flatIdx) const {
    return vertical_ ? words[flatIdx].screenY + words[flatIdx].width / 2
                     : words[flatIdx].screenX + words[flatIdx].width / 2;
  }

  // Position within targetRow of the word nearest refCenterX. With preferContentWord the
  // search is run over non-stopwords first and only falls back to the whole row when it
  // holds nothing else, so row navigation stops on "harbour" rather than the "the" beside
  // it.
  int findClosestWordFromX(int targetRow, int refCenterX, bool preferContentWord = true) const;

  // One left/right step: move by a single word, wrapping at the page ends, then apply
  // hyphenated-pair smoothing so both halves of a word broken across rows count as one
  // stop. Split out of handleNavigation so the stopword skip can repeat a whole step,
  // smoothing included, rather than re-implement it.
  void advanceHorizontal(bool forward);

  // True when the word's lookup text is a DictStopwords closed-class word.
  bool isStopwordAt(int flatIdx) const;
  // Every word of the row is skipped (an empty row is not).
  bool rowSkipped(int row) const;
  // Put the cursor on the nearest word that is not skipped, forward first.
  void moveOffSkipped();

  // Position within `row` of the first non-stopword at or beside index `pos`. Returns pos
  // unchanged when it is already a content word, or when the row holds nothing but
  // stopwords.
  int contentWordNear(int row, int pos) const;

  // Centre X of the page's whole text block, or -1 when there are no words. Seeds
  // rowNavGoalX so the first row move has a column to aim at that does not depend on which
  // word the starting row happens to hold.
  int textBlockCenterX() const;

  // Goal column for vertical navigation, in screen X. Seeded by load() from the page's text
  // block, held across row moves, and cleared by any left/right step, so a row carrying a
  // single short word (a heading, a paragraph's last line) cannot rewrite the reference to
  // its own X and drag every later row move to the start of the line -- not even when it is
  // the row the cursor started on. -1 means "derive it from the cursor", which is the state
  // a left/right step leaves behind.
  int rowNavGoalX = -1;

  // Flat index of the second half we snapped from on wordPrev. Allows subsequent
  // rowPrev/rowNext to reference that half's position rather than the first half's.
  // -1 means inactive.
  int pendingSnapIdx = -1;

  // --- Word-step auto-repeat (horizontal axis only) ---
  // Buttons whose CURRENT hold began while this navigator was alive, one bit per
  // MappedInputManager::Button. Repeat may only run for those. Without it, a word-select
  // screen opened BY a long press starts with that button already down and getHeldTime()
  // already past the threshold, so the repeat would fire on the first frame and walk a
  // selection the user never touched. Same hazard 69bf1d55 fixed in ButtonNavigator; the
  // release-suppression path cannot cover it, because that guards the release EDGE while
  // this fires from the held LEVEL.
  uint16_t wordRepeatArmed_ = 0;
  bool holdJumps_ = false;
  bool stopAtPageEdges_ = false;
  bool rangeStopsAtPageEnd_ = false;
  int8_t pageEdge_ = 0;
  // Same arming rule as wordRepeatArmed_, for the four jump directions; and the directions whose
  // jump has fired this hold, so its release is not also a step.
  uint16_t jumpArmed_ = 0;
  uint16_t jumpFired_ = 0;
  // millis() of the last repeat-driven step; 0 = none this hold.
  unsigned long lastWordRepeatMs_ = 0;

  // Snapshot of pixels under the most recently drawn highlight. Used by
  // renderHighlightDifferential to restore the framebuffer before drawing the
  // next highlight, so a cursor move repaints only the affected regions.
  HighlightSnapshot snapshot_;

  // Single-word highlight draw. Used by both renderHighlight (for each word it
  // chooses to highlight) and renderHighlightDifferential.
  void drawSingleHighlight(const GfxRenderer& renderer, int lineHeight, int wordIndex) const;
  // Plain text in a box kept inside the word's own advance, so edge-to-edge CJK neighbours are
  // never touched. Vertically it spans the same rows as the band.
  void drawHollowHighlight(const GfxRenderer& renderer, int lineHeight, int wordIndex) const;

  // Draw the hyphenated continuation partner(s) of w when they fall outside [lo, hi].
  // No-op when w is nullptr or w has no continuation links.
  void drawContinuationsIfOutside(const GfxRenderer& renderer, int lineHeight, const WordInfo* w, int lo, int hi) const;

  // Padded band rectangle for one word, the same rect renderHighlight fills. An inkCentred
  // word is centred on its ink when renderer is given. Returns Rect{0,0,0,0} when wordIndex
  // is invalid.
  Rect boundsForWord(int wordIndex, int lineHeight, const GfxRenderer* renderer = nullptr) const;
};
