#pragma once
#include <Epub/Page.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../Activity.h"
#include "../TouchActionBar.h"
#include "WordSelectionScan.h"
#include "util/CjkWordMerge.h"
#include "util/DictGloss.h"
#include "util/DictionaryLookupController.h"
#include "util/PageMarks.h"
#include "util/PunctGaps.h"
#include "util/RubyNotes.h"
#include "util/WordSelectNavigator.h"

class DictionaryWordSelectActivity final : public Activity {
 public:
  // Dictionary: Confirm/long-press selects a word/phrase and looks it up (default).
  // HighlightRange: the same single-word + long-press-range selection gesture, but
  // Confirm emits a HighlightRangeResult (page-local [start,end] word indices + joined
  // text) for the caller to save as a quote, with no dictionary lookup.
  // Select: the page hold. The held word opens as a range with a drag handle at each end and an
  // action bar beside it (Look Up / Highlight / Bookmark, plus Delete when setSelectDeletable).
  // Look Up runs here as in Dictionary mode; Highlight returns a HighlightRangeResult (or a
  // HighlightContinueResult past the page end); Bookmark and Delete a SelectionActionResult.
  enum class Mode { Dictionary, HighlightRange, Select };

  // reservedBottomHeight is the post-bezel reserved space the caller (EpubReader)
  // left below the page text — status-bar height OR auto-page-turn indicator
  // height, per the caller's own layout formula. The skip-initial-render fast
  // path clears exactly that strip so the framebuffer matches the menu→lookup
  // path (no status bar, no auto-turn label visible during word-select).
  explicit DictionaryWordSelectActivity(
      GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Page> page, int marginLeft, int marginTop,
      const std::string& cachePath, const std::string& nextPageFirstWord = "", bool framebufferContainsPage = false,
      int reservedBottomHeight = 0, Mode mode = Mode::Dictionary,
      WordSelectNavigator::InitialMarker initialMarker = WordSelectNavigator::InitialMarker::Middle,
      const std::string& chapterTitle = "", int initialPointX = -1, int initialPointY = -1)
      : Activity("DictionaryWordSelect", renderer, mappedInput),
        page(std::move(page)),
        marginLeft(marginLeft),
        marginTop(marginTop),
        cachePath(cachePath),
        nextPageFirstWord(nextPageFirstWord),
        controller(renderer, mappedInput, *this, cachePath),
        framebufferContainsPage_(framebufferContainsPage),
        reservedBottomHeight_(reservedBottomHeight),
        mode_(mode),
        initialMarker_(initialMarker),
        chapterTitle_(chapterTitle),
        initialPointX_(initialPointX),
        initialPointY_(initialPointY) {}

  // Gloss-box sessions start at the page's first word outside a title, or at `resumeIdx` (a flat word index
  // from an earlier session on this same page, -1 for none), and write the cursor's flat index
  // back through `out` on exit. `out` belongs to the reader, which outlives this screen.
  // The reader page's identity, so every repaint here draws the same looked-up-word underlines
  // and quote marks the reader drew.
  void setPageMarkKey(const PageMarks::PageKey& key) { markKey_ = key; }
  // Rebuilds the shared lookup-mark table from the deck. Run when the definition screen returns
  // to the gloss box, where a card may have just been deleted.
  // Finds the card underlined at a screen point on a column page, which has no Page here.
  struct CardProbe {
    void* ctx = nullptr;
    bool (*find)(void* ctx, int x, int y, LookupMarks::Mark& out) = nullptr;
  };
  void setCardProbe(const CardProbe& probe) { cardProbe_ = probe; }
  // Remove on a card asks here, so Cancel stays in select mode. title(ctx, mark) names the prompt
  // (nullptr mark: the held word's card); nullptr leaves the reader to sort it out.
  void setCardRemoveTitle(void* ctx, const char* (*title)(void*, const LookupMarks::Mark*)) {
    cardTitleCtx_ = ctx;
    cardTitle_ = title;
  }
  void setMarksReloader(void* ctx, void (*reload)(void*)) {
    marksReloadCtx_ = ctx;
    marksReload_ = reload;
  }

  // A vertical (tategaki) page has no Page: the reader hands over its token list
  // (buildVerticalWordTokens) and a painter that redraws the page into the framebuffer. Call
  // before the activity starts, with `page` null. The inline gloss box stays off: its strip
  // repaints are horizontal-page operations.
  struct PagePainter {
    void* ctx = nullptr;
    void (*draw)(void* ctx) = nullptr;
  };
  void setVerticalPage(std::vector<WordSelectNavigator::WordInfo> words, std::vector<WordSelectNavigator::Row> rows,
                       std::string textPool, const int cellPx, const PagePainter painter,
                       std::unique_ptr<PunctGaps> punct = nullptr, std::unique_ptr<RubyNotes> ruby = nullptr,
                       std::vector<uint8_t> columnWidths = {}) {
    verticalWords_ = std::move(words);
    verticalColumnWidths_ = std::move(columnWidths);
    punct_ = std::move(punct);
    ruby_ = std::move(ruby);
    verticalRows_ = std::move(rows);
    verticalPool_ = std::move(textPool);
    verticalCellPx_ = cellPx;
    painter_ = painter;
  }

  // Whole-word CJK selection, after matcha-reader: `scan` segments this page against the converted
  // dictionary in /dictionaries/<language>, and this screen merges the page's per-character tokens
  // into the words it finds -- the cursor's neighbourhood before the first frame, the rest in the
  // background while the screen is up. `tokenGlyphs` maps a vertical page's tokens to scan cells
  // (a horizontal page is mapped here, by extractWords). `cachePath` is the scan's wlscan.bin.
  // The book file, for its katakana word list (BookKatakanaWords) beside it.
  void setBookPath(const std::string& path) { bookPath_ = path; }
  // The next page's opening text (a few characters): the page's last CJK word may continue there.
  void setNextPageTail(std::string tail) { nextPageTail_ = std::move(tail); }
  // The previous page's last few characters: the page's first word may finish a word begun there.
  void setPrevPageEnd(std::string end) { prevPageEnd_ = std::move(end); }
  // The next page and the start of the one after it, scanned into wlscan.bin once this page's own
  // scan is done, so a gloss page turn opens on a merged page (PSRAM boards; the reader decides).
  void setNextPagePrescan(std::unique_ptr<Page> next, std::string nextTail, const uint16_t pageIndex) {
    nextPage_ = std::move(next);
    nextNextTail_ = std::move(nextTail);
    nextPageIndex_ = pageIndex;
  }
  // Vertical pages share one slot in the section, so the reader builds the next page's scan itself
  // (glyphs copied, tail appended) and hands it over ready to step.
  void setNextPageScan(std::unique_ptr<WordSelectionScan> scan, const uint16_t pageIndex) {
    nextScan_ = std::move(scan);
    nextScanPrepared_ = nextScan_ != nullptr;
    nextPageIndex_ = pageIndex;
  }
  void setWordScan(std::unique_ptr<WordSelectionScan> scan, std::string cachePath, const uint16_t spine,
                   const uint16_t pageIndex, std::vector<CjkWordMerge::TokenGlyphs> tokenGlyphs = {}) {
    scan_ = std::move(scan);
    scanCachePath_ = std::move(cachePath);
    scanSpine_ = spine;
    scanPage_ = pageIndex;
    tokenGlyphs_ = std::move(tokenGlyphs);
  }

  void setGlossCursorMemory(const int resumeIdx, int* out) {
    glossResumeIdx_ = resumeIdx;
    glossCursorOut_ = out;
  }
  // The gloss box arrived here by running off the previous page (+1: open on the first word) or
  // the next one (-1: open on the last word). Overrides the gloss memory; a pointed word wins.
  // skip: characters at that edge the previous page's joined gloss already showed (移|动 -> 动);
  // whole words they cover are passed over.
  void setStartAtPageEdge(const int edge, const uint8_t skip = 0) {
    startEdge_ = edge;
    startSkip_ = skip;
  }
  // HighlightRange: this page carries on a highlight begun on an earlier one. The range opens
  // already anchored on the first word, and Back drops the whole highlight.
  void setContinuingHighlight(const bool on) { continuingHighlight_ = on; }
  // HighlightRange: a next page can take the range, so running past the last word (or a forward
  // swipe) carries it on there.
  void setHighlightCanContinue(const bool on) { highlightCanContinue_ = on; }
  // The pointed-at word anchors a phrase instead of being looked up; the next tapped word ends it.
  void setPhraseStart(const bool on) { phraseStart_ = on; }
  // Select: the held word is on a lookup underline, so Remove offers its card.
  void setSelectDeletable(const bool on) { selectDeletable_ = on; }
  using PageHighlight = SelectPageHighlight;
  static constexpr int kMaxPageHighlights = HighlightRangeResult::kMaxEdits;
  // Select: the page's highlights. A hold inside one selects it whole and offers Remove; a new
  // highlight over any that stay on this page merges them. marksClock is BOOKMARKS.clock() now.
  void setPageHighlights(const PageHighlight* highlights, int count, uint32_t marksClock);
  // Draws the reader's status bar into the reserved bottom strip. Without one the strip is cleared.
  struct StatusBarPainter {
    void* ctx = nullptr;
    void (*fn)(void* ctx) = nullptr;
  };
  void setStatusBarPainter(const StatusBarPainter painter) { statusBarPainter_ = painter; }
  // The pointed-at word is part of this already-underlined phrase: look the whole phrase up at
  // once instead of waiting for the end word.
  void setPhraseMark(const LookupMarks::Mark& mark) {
    phraseMark_ = mark;
    hasPhraseMark_ = true;
  }

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  // Redraws the reader's page (word boxes over it), so it follows the reading
  // surface's night-mode polarity; a normal-polarity flash mid-lookup jars.
  // The manual screen refresh blanks the framebuffer from the main loop, so the snapshot and
  // dirty-rect state the differential path would restore describes pixels that are no longer
  // there. Same reset the sub-activity returns take.
  void onFramebufferInvalidated() override { forceFullRepaintOnNextRender(); }
  // An overlay on the reader's own page, walked through on the way to a definition and on the
  // way back. The entry scrub therefore skips it in both directions, which is what
  // makes a lookup flash once on the definition and once on the page it returns to, instead of
  // at every step. The gloss box keeps its own scrubs (clearGlossGhostOnNextPaint): those pay
  // for a box that moves around inside one frame, not for a screen change.
  bool isTransientScreen() const override { return true; }

 private:
  std::unique_ptr<Page> page;
  // Vertical page (see setVerticalPage); verticalCellPx_ > 0 marks one.
  std::vector<WordSelectNavigator::WordInfo> verticalWords_;
  std::vector<WordSelectNavigator::Row> verticalRows_;
  std::vector<uint8_t> verticalColumnWidths_;  // per Row; empty = every column verticalCellPx_ wide
  std::string verticalPool_;
  int verticalCellPx_ = 0;
  PagePainter painter_;
  // The page's punctuation, which the token list leaves out (extractWords, or the reader's
  // vertical token list); a flashcard excerpt puts it back. Null on OOM: no punctuation.
  std::unique_ptr<PunctGaps> punct_;
  // The page's furigana, for the same excerpt; allocated on the first reading found.
  std::unique_ptr<RubyNotes> ruby_;
  void* marksReloadCtx_ = nullptr;
  void (*marksReload_)(void*) = nullptr;
  void drawPage() const;
  int marginLeft;
  int marginTop;
  std::string cachePath;
  std::string nextPageFirstWord;
  std::string nextPageTail_;
  // The page's last word resolved with the next page's text (立ち止 -> 立ち止まる): the gloss box
  // finds it, and Confirm on that word then looks up the same form. pageEndIdx_ is its flat index.
  std::string pageEndForm_;
  int pageEndIdx_ = -1;
  // Characters of the neighbouring page the edge word's joined gloss used, and that word's index.
  uint8_t edgeCarry_ = 0;
  int edgeCarryIdx_ = -1;
  size_t resolvePageEndWord(int currIdx, const std::string& token, std::string& form);
  std::string prevPageEnd_;
  std::unique_ptr<Page> nextPage_;
  std::string nextNextTail_;
  uint16_t nextPageIndex_ = 0;
  std::unique_ptr<WordSelectionScan> nextScan_;
  unsigned long nextScanStartMs_ = 0;
  char nextScanState_ = 0;         // last logged gate (see stepNextPagePrescan)
  bool nextScanPrepared_ = false;  // nextScan_ built by the reader, not yet given glossary/cache
  void logNextScanState(char state);
  void stepNextPagePrescan();
  void dropNextPagePrescan();
  // The page's first word resolved with the previous page's end (た after 怒鳴っ -> 怒鳴る).
  // From the edge word, past the words the carried characters cover (see setStartAtPageEdge).
  int skipCarriedWords(int edgeIdx, bool forward) const;
  // A word of a bilingual book's other language, while it has a dictionary of its own.
  bool isOtherLangWordAt(int idx) const;
  size_t resolvePageStartWord(int currIdx, const std::string& token, std::string& form);
  bool edgeJoinFirst(bool atStart, const std::string& token) const;
  // The book katakana list's word that a katakana run crossing the page edge spells (ダー|ズリー ->
  // ダーズリー), at least minChars long and ending the run; empty when none. The list is loaded on
  // first use (<= 4 KB) and kept for the session.
  std::string listedKatakanaJoin(const std::string& run, int minChars);
  // Entry for a listed word: the book dictionary, then the group (book notes may hold the name).
  size_t readListedWord(const std::string& word);
  std::vector<uint32_t> edgeKataKeys_;  // RubyGlossary::SpanKey
  bool edgeKataLoaded_ = false;
  void lookupSelectedWord();
  // TOC chapter title for the looked-up page, stored on enrolled flashcards.
  std::string chapterTitle_;

  WordSelectNavigator navigator;
  DictionaryLookupController controller;

  // The session dictionary override in force when this screen opened, restored in onExit()
  // and between lookups. A per-word card dictionary must not outlive the screen that applied
  // it: initGloss() resolves activeDictPath() once at onEnter, so a leaked override would open
  // the NEXT page's gloss box in the last looked-up word's dictionary. EpubReaderActivity's
  // SessionOverrideScope only clears at book close, far too late for that.
  //
  // The RAW override, not activeDictPath(): an empty capture must restore to "no override"
  // rather than pinning the configured dictionary in as an explicit one.
  std::string enterSessionDict_;
  // Whether enterSessionDict_ was a transient fallback promotion, so it is put back with the
  // lifetime it had. Same distinction DictionaryDefinitionActivity draws on entry.
  bool enterSessionDictWasPromotion_ = false;

  // Point the lookup that is about to start at the dictionary this word's flashcard records,
  // falling back to the screen's entry dictionary when it has none. Installed on the
  // controller as a pre-lookup hook, so it covers Confirm, multi-select phrases and the
  // "Did you mean?" re-lookup alike — the last of which matters because a suggestion-derived
  // card is filed under the SUGGESTION, not the word the user pointed at.
  static void preLookupTrampoline(void* ctx, const std::string& cleanedWord);
  void applyCardDictForLookup(const std::string& cleanedWord);

  // Differential repaint state. The first render in a session always goes through
  // the full path (page->render + snapshot setup). After that, cursor moves use the
  // differential path: restore previous highlight pixels, snapshot new region, draw
  // new highlight, push only the dirty rect to the panel. State is reset to FullPage
  // whenever the framebuffer is disturbed by something other than the highlight
  // (controller overlay, multi-select, hyphenated wrap).
  enum class RenderMode { FullPage, Differential };
  RenderMode nextRenderMode_ = RenderMode::FullPage;
  int prevHighlightIdx_ = -1;
  // Windowed refresh bookkeeping. glassKnown_: the glass shows the page this activity last
  // rendered, so a frame that only moved the highlight and the box can refresh just those.
  // lastMarks_: the bounding box of the highlight band(s) and the box drawn on that frame (screen
  // coordinates); lastMarksValid_ is false when there was no selection to name.
  bool glassKnown_ = false;
  bool lastMarksValid_ = false;
  WordSelectNavigator::Rect lastMarks_{};
  // Bounding box of every band the selection draws (a range's words, a split word's halves) plus
  // the box; false when nothing is selected.
  bool currentMarksRect(int currIdx, int lineHeight, WordSelectNavigator::Rect& out) const;

  // One-shot opt-in from the caller: "the framebuffer already contains the
  // page at marginLeft/marginTop (e.g. EpubReader just rendered it before the
  // hold-to-lookup gesture)". When true, the first render() skips clearScreen
  // + page->render and overlays only the highlight + button hints. Consumed
  // (cleared) on the first render() call regardless of which branch is taken,
  // so any future full-repaint goes through the normal re-render path.
  bool framebufferContainsPage_ = false;

  // Bottom-of-screen reserved area the caller left below the page text
  // (status bar OR auto-page-turn indicator). Kept on screen when a status bar painter is set,
  // else cleared in the skip-initial fast path.
  int reservedBottomHeight_ = 0;
  StatusBarPainter statusBarPainter_{};
  void paintStatusBar() const {
    if (statusBarPainter_.fn) statusBarPainter_.fn(statusBarPainter_.ctx);
  }

  Mode mode_ = Mode::Dictionary;

  // Initial marker band, chosen by the caller from current-page dwell (see CrossPointSettings
  // dictMarkerDwellEnabled). Defaults to Middle for callers that don't set it.
  WordSelectNavigator::InitialMarker initialMarker_ = WordSelectNavigator::InitialMarker::Middle;

  // Screen point the caller pointed at (the reader's page long-press), or -1 for "none".
  // onEnter resolves it to a word and starts there instead of at initialMarker_'s band; in
  // HighlightRange that word also becomes the range anchor, so the user only has to tap the
  // OTHER end. A point that hits no word falls back to the band.
  int initialPointX_ = -1;
  int initialPointY_ = -1;
  // Set when initialPointX_/Y_ resolved to a word in Dictionary mode: the caller pointed at
  // the word AND asked for a lookup (the reader's long-press menu), so the first loop tick
  // runs it instead of parking the cursor there and waiting for a tap that would only name
  // the word a second time.
  bool autoLookupPending_ = false;
  bool phraseStart_ = false;  // see setPhraseStart
  // An open range the next tap ends with a lookup of the whole phrase (Look Up Phrase, or a screen
  // hold without the gloss box). Cleared whenever the range closes some other way.
  bool phraseTapRanging_ = false;
  LookupMarks::Mark phraseMark_{};  // see setPhraseMark
  bool hasPhraseMark_ = false;
  // The flat range [lo, hi] of phraseMark_'s underlined run that contains `cur`, matched by the
  // same LookupMarks::step the underline is drawn with. False when the page shows no such run.
  bool findMarkedRun(int cur, int& lo, int& hi) const;

  // See setGlossCursorMemory. glossCursorOut_ is written only for a session the gloss box ran in.
  PageMarks::PageKey markKey_;
  // Draw markKey_'s marks over the page just rendered, limited to rows in [bandTop, bandBottom).
  void drawPageMarks(int bandTop = INT16_MIN, int bandBottom = INT16_MAX) const;
  // Put a just-enrolled card's mark in the resident table, so this screen's next repaint shows it.
  void addLookupMark(const std::string& word, const std::string& excerpt) const;
  // On a button board, or with the gloss box up, a cursor step is taken only once the frame for the previous one is on
  // the panel: presses that land while it is still drawing are dropped, so a burst of Left/Right
  // costs one frame per step actually seen instead of a queue of moves racing the render.
  // Set by the loop task when a step requests a frame, cleared by the render task as it returns.
  std::atomic<bool> stepFramePending_{false};
  // A lookup is starting: the gloss peek must not run, since it shares Dictionary's static scan
  // buffers with the lookup task. Set by the loop task before the task starts, cleared by it once
  // the controller is idle again.
  std::atomic<bool> lookupStarting_{false};
  int glossResumeIdx_ = -1;
  int* glossCursorOut_ = nullptr;
  bool glossTracksCursor_ = false;

  // True when opened mid hold-Back (the reader's hold-Back → highlight gesture): swallow that
  // first Back release so it doesn't immediately cancel the selection. Other entry paths have
  // already released Back, so this stays false and Back works on the first tap as usual.
  bool consumeInitialBackRelease_ = false;

  // HighlightRange mode input: single Confirm tap = single-word quote; long-press +
  // move + Confirm = ranged quote. Emits a HighlightRangeResult and finishes. No-op
  // in Dictionary mode.
  void handleHighlightInput();
  // replaced: BOOKMARKS indices of saved highlights this one merges (see setPageHighlights).
  void emitQuoteResult(int fromFlatIdx, int toFlatIdx, std::string previewText, const uint8_t* replaced = nullptr,
                       int replacedCount = 0);

  // --- Select mode (see Mode::Select) ---
  enum class SelectAct : uint8_t { LookUp, Highlight, Remove, RemoveCard };
  void keepCardWordHighlight(int flat);
  enum class DragEnd : uint8_t { None, Start, End };
  bool selectDeletable_ = false;
  int selectCardWord_ = -1;  // flat index of the word whose card Remove deletes
  int entryCardWord_ = -1;   // the held word, when the reader found a card under it
  LookupMarks::Mark selectCardMark_{};
  bool selectCardHasMark_ = false;  // selectCardMark_ was found on this page (else the reader's own)
  CardProbe cardProbe_;
  void* cardTitleCtx_ = nullptr;
  const char* (*cardTitle_)(void*, const LookupMarks::Mark*) = nullptr;
  // The finger that held a word to open the range is still down: sliding it moves the range's end
  // (no handle to grab). carriedWord_ is the held word; the end follows only once the finger leaves it.
  bool selectHoldCarried_ = false;
  bool carriedMoved_ = false;
  bool carriedContact_ = false;  // the judged contact is the carried (suppressed) hold
  int carriedWord_ = -1;
  // When the carried hold took its word (0: disarmed). Held still SELECT_HOLD_LOOKUP_MS more, it looks up.
  unsigned long carriedSinceMs_ = 0;
  static constexpr unsigned long SELECT_HOLD_LOOKUP_MS = 500;
  bool selectHasDict_ = false;
  TouchActionBar selectBar_;
  SelectAct selectActs_[TouchActionBar::kMaxButtons] = {};
  const char* selectLabels_[TouchActionBar::kMaxButtons] = {};
  int selectActCount_ = 0;
  // The bar button the front buttons have focused, -1 while they still move the range.
  int selectFocus_ = -1;
  // The handle a finger is dragging. A contact that began on a handle is a drag of that end, and
  // its lift is never read as a tap.
  DragEnd dragEnd_ = DragEnd::None;
  bool contactJudged_ = false;
  // Finger minus the grabbed word's centre at the grab, so the end follows the word the handle
  // was on rather than whatever lies under the fingertip below it.
  int dragOffsetX_ = 0;
  int dragOffsetY_ = 0;
  // The dragged end ran below the page's last line: its lift carries the highlight on.
  bool dragPastEnd_ = false;
  // Read by the render task: the bar is hidden while a handle is dragged.
  std::atomic<bool> selectDragging_{false};
  std::atomic<bool> selectFingerDown_{false};  // a finger holds or drags the range: handles show
  // The hold named no word: leave on the first loop.
  bool selectMissed_ = false;
  // The range a Look Up closed, put back if the lookup comes back to this screen.
  int selectRestoreLo_ = -1;
  int selectRestoreHi_ = -1;
  PageHighlight pageHighlights_[kMaxPageHighlights] = {};
  int pageHighlightCount_ = 0;
  uint32_t marksClock_ = 0;
  // The saved highlight the hold selected (index into pageHighlights_, -1: none). While the range
  // is still exactly its words, the bar offers Remove instead of Highlight.
  int heldHighlight_ = -1;
  // heldHighlight_'s words now (CJK merging renumbers them); false when there is none.
  bool heldHighlightRange(int& lo, int& hi) const;
  // Select the saved highlight under flat word `flat`, if any: seeds selectRestoreLo_/Hi_.
  // Selects the word at `flat`, or the saved highlight or card it carries, for the bar's Remove.
  void selectMarkAt(int flat);
  // The card underlined at word `flat`, as the reader's page draws it.
  // `found` says `out` was filled (false when only the reader's entry answer is known).
  bool cardMarkAt(int flat, LookupMarks::Mark* out, bool* found = nullptr) const;
  void selectHighlightAt(int flat);
  // Open the range on `flat`, or on the whole saved highlight it is in.
  void openSelectRangeAt(int flat);
  // The bar's buttons for the range lo..hi (render task, before the bar is laid out).
  void buildSelectBar(int lo, int hi);
  // Short enough to have a dictionary entry: up to 4 words, or 8 single CJK characters.
  bool lookupSizedRange(int lo, int hi) const;
  // Every on-screen part of the bar and handles drawn on the last frame (for the windowed refresh).
  WordSelectNavigator::Rect selectChrome_{};
  void handleSelectInput();
  // held: the button was held, so a Remove skips its confirmation.
  void runSelectAction(SelectAct act, bool held = false);
  // The range's ends, lo <= hi; false with no range open.
  bool selectRange(int& lo, int& hi) const;
  WordSelectNavigator::Rect selectHandleRect(bool start, int lineHeight) const;
  // Lays the bar out beside the range and draws handles and bar; selectChrome_ is set to their bounds.
  void drawSelectChrome(int lineHeight);
  // Re-anchors the range so `end` is the end the cursor moves.
  void grabSelectEnd(DragEnd end);
  // The open range runs on past this page: hand its part here to the reader, which turns the page.
  void emitContinueResult();

  // Confirm-button hint label, shown on the only labeled (full-height) button so the
  // user can tell the two near-identical selection modes apart: "Highlight" in
  // HighlightRange mode, "Look Up" in Dictionary mode.
  const char* confirmHintLabel() const;
  const char* backHintLabel() const;

  // Page-local sentence around the current selection, captured at lookup time to
  // store as the flashcard front-face context. "" if there is no selection.
  std::string buildLookupExcerpt() const;

  bool skipLoopDelay() override {
    return controller.skipLoopDelay() || (scan_ && !scan_->isDone() && scanPausedMs_ == 0);
  }

  // --- Whole-word CJK selection (see setWordScan) ----------------------------------------
  std::unique_ptr<WordSelectionScan> scan_;
  std::string scanCachePath_;
  std::string bookPath_;
  uint16_t scanSpine_ = 0;
  uint16_t scanPage_ = 0;
  // Per character token: the scan cells it covers. Filled before the first merge.
  std::vector<CjkWordMerge::TokenGlyphs> tokenGlyphs_;
  // Horizontal page only: each token's line and codepoint position on it, recorded by
  // extractWords and resolved to scan cells once the scan exists.
  struct TokenCell {
    uint16_t line;
    uint16_t ordinal;
    uint8_t count;
  };
  std::vector<TokenCell> tokenCells_;
  // Merged token -> the character tokens it stands for. Empty while nothing is merged, when flat
  // indices are character indices. Saved highlights and the gloss cursor memory are kept in
  // character indices, so they stay valid whatever the merge does.
  std::vector<CjkWordMerge::Span> spans_;
  // Character-index ranges of the other-language lines a lookup passes over (extractWords).
  WordSelectNavigator::Range skipChars_[WordSelectNavigator::kMaxSkipRanges] = {};
  uint8_t skipCharCount_ = 0;
  // The page's lines in reading order, in character indices (extractWords); 0 = flat order.
  WordSelectNavigator::Range orderChars_[WordSelectNavigator::kMaxOrderRanges] = {};
  uint8_t orderCharCount_ = 0;
  // The ruby band above each line that has one (extractWords): the line's text top and the band's
  // height. The gloss box placed above a line ends above its band, clear of the furigana.
  struct RubyRow {
    int16_t textTop;
    uint8_t band;
  };
  static constexpr uint8_t kMaxRubyRows = 48;
  RubyRow rubyRows_[kMaxRubyRows] = {};
  uint8_t rubyRowCount_ = 0;
  int rubyBandAbove(int textTop) const;
  // Each line that begins a paragraph (extractWords), in page order: its first word as a character
  // index, and whether the book tags it in another language. A table cell's block is a paragraph
  // too. A flashcard excerpt stays inside the selection's paragraph; a bilingual book's
  // translation is a following one.
  struct ParaStart {
    int16_t charIdx;
    bool langOther;
  };
  static constexpr uint8_t kMaxParaRows = 48;
  ParaStart paraStarts_[kMaxParaRows] = {};
  uint8_t paraStartCount_ = 0;
  // First flat word of paraStarts_[i].
  int paraFlat(int i) const;
  // Index of the paragraph holding word `flat`, or -1 when it began before the page's first start.
  int paragraphOf(int flat) const;
  // Word `flat` opens a paragraph. False for the page's first word (its paragraph may have begun
  // on the previous page).
  bool startsParagraph(int flat) const;
  // Most of the words in [lo, hi] are CJK.
  bool mostlyCjk(int lo, int hi) const;
  // The flashcard translation for a selection ending at `hi`, as a flat range; false when none.
  bool findTranslation(int lo, int hi, int& tLo, int& tHi) const;
  // Punctuation left out before word `flat` (wordCount(): after the last word).
  std::string_view gapBefore(int flat) const;
  // With `rubyBudget` > 0, the book's furigana goes in as annotations while they fit that many bytes.
  std::string joinWithPunct(int a, int b, int rubyBudget = 0) const;
  void appendWordRuby(std::string& out, int flat, std::string_view text, int lastChar, int& budget, int& open) const;
  std::string excerptWindow(int lo, int hi, int keepLo, int keepHi, int maxBytes, int maxWords,
                            bool withRuby = false) const;
  size_t mergedScanWords_ = 0;  // scan words the current merge was built from
  unsigned long lastMergeMs_ = 0;
  // Last refused merge: largest block then, and when (0 = none); see stepWordScan's back-off.
  uint32_t mergeRefusedLargest_ = 0;
  unsigned long mergeRefusedMs_ = 0;
  bool scanCacheSaved_ = false;
  bool scanDictReleased_ = false;  // DictIndex caches freed once the scan finished
  // A finished scan waiting on its merge, cut down to what the merge reads (see
  // compactFinishedScan); scan_ is null while scanCompacted_ is set.
  std::vector<CjkWordMerge::ScanWord> pendingScanWords_;
  // Grammar stops (前に after 食べる): the scan words that are one, and the flat indices the last
  // merge gave them.
  std::vector<CjkWordMerge::ScanWord> grammarWords_;
  std::vector<int16_t> grammarFlat_;
  void mapGrammarStops();
  // Points the gloss at the grammar dictionary; false when it is not installed or not plain text.
  bool useGrammarGlossDict();
  bool isGrammarStopAt(int flat) const;
  size_t pendingFound_ = 0;   // the scan's selectableGlyphs.size(), compared with mergedScanWords_
  size_t pendingOnPage_ = 0;  // the scan's onPageGlyphCount()
  bool scanCompacted_ = false;
  bool scanWaitsForFrame_ = false;  // the gloss entry deferred the scan until the first frame
  unsigned long scanPausedMs_ = 0;  // when the scan paused on a starved heap (0 = running)
  uint32_t scanPausedLargest_ = 0;  // largest free block when it paused
  unsigned long lastStepMs_ = 0;    // last accepted cursor step (0 = none); the scan stays quiet after it
  // A scan slice has run since the caches were last released; a cursor step frees them again.
  bool scanCachesHeld_ = false;
  char scanState_ = 0;  // last logged reason the scan did or did not step (see stepWordScan)
  // When the step the next frame shows was accepted, for the render log's step= (0 = none).
  std::atomic<unsigned long> stepAcceptedMs_{0};
  // Set by the render task once a frame has been pushed; read by the loop's scan step.
  std::atomic<bool> firstFrameShown_{false};
  int startEdge_ = 0;
  // Opened at a page edge on a page with no word to stop on: the first loop asks for the next turn.
  bool passEmptyPage_ = false;
  uint8_t startSkip_ = 0;
  // Opened pointing at an other-language word: look the word up on the first loop (see onEnter).
  bool pendingEnterLookup_ = false;
  bool continuingHighlight_ = false;
  bool highlightCanContinue_ = false;
  bool scanCompactTried_ = false;
  // Word grouping as the gloss box reports it. Written by the loop's scan step, read by the
  // render task, which records what it last drew so a change gets one repaint.
  enum GlossScanNote : uint8_t { kNoteNone, kNoteWorking, kNoteReopen };
  bool scanIncomplete_ = false;  // the scan ended on the heap; the page's words are partly grouped
  std::atomic<uint8_t> glossNote_{kNoteNone};
  std::atomic<uint8_t> glossNoteDrawn_{kNoteNone};
  // Stores the note, logging a change with the reason (DGL: note=).
  void setGlossNote(uint8_t note, const char* why);

  // Maps extractWords' token positions to scan cells (horizontal page).
  void mapTokenCells();
  // Opening burst: scan around the cursor's character and merge before the first frame.
  void startWordScan();
  // One background slice; re-merges when the scan has found words and the user is idle.
  void stepWordScan();
  void logScanState(char state);
  // Saves the finished scan's cache, keeps its word list and frees the scan. Leaves the scan in
  // place when the list does not fit.
  void compactFinishedScan();
  // Merge the words the scan has found since the last merge into the navigator's list, the
  // cursor on character `cursorChar` (-1: the one it is on now). False when the heap could not
  // hold it, leaving the list as it was.
  bool remergeWords(int cursorChar = -1);
  // Aim the scan at the cursor's character when it has not been segmented yet.
  void aimScanAtCursor();
  // Character-token range of flat index `flat` (identity while nothing is merged).
  int charLoOf(int flat) const;
  int charHiOf(int flat) const;
  int flatOfChar(int charIdx) const;
  // Hand skipChars_ and orderChars_ to the navigator in its current (merged) word numbering.
  void applyNavRanges();

  // Force the next render() to take the full-repaint path. Used after the lookup controller
  // or a sub-activity (e.g. DictionaryDefinitionActivity) has drawn directly to the
  // framebuffer outside our render(), making the snapshot/dirty-rect state stale. Without
  // this reset, the differential path would restore a small region of "page bg + word text"
  // onto a framebuffer full of unrelated content, and the next push would show that
  // unrelated content with one word's worth of correct page state overlaid.
  void forceFullRepaintOnNextRender() {
    nextRenderMode_ = RenderMode::FullPage;
    prevHighlightIdx_ = -1;
    glassKnown_ = false;
    // Whatever drew over us also erased the box, so nothing holds one any more. Left stale,
    // restoreVacatedGlossStrip would clear and re-render a strip of a framebuffer that no
    // longer contains the page.
    if (gloss_) gloss_->drawnY = kGlossNotDrawn;
  }

  // --- Inline gloss box ------------------------------------------------------------------
  // The box sits directly above the selected row, or directly below it when the selection is
  // too near the top of the page for the box to fit above. Above is preferred because it
  // covers rows already read, where the opposite-half band this replaced could cover rows the
  // reader had not reached yet.
  //
  // A box that follows the selection has to give back the page text it was covering when it
  // moves. Doing that with page->render would cost the very thing the differential path above
  // exists to avoid, so restoreVacatedGlossStrip re-renders only the handful of page elements
  // that intersect the vacated strip. The box moves once per ROW change, not once per
  // keypress: a left/right scan along a row leaves it parked.
  static constexpr int kGlossNotDrawn = -1;

  // Everything the gloss needs, in one heap block allocated by initGloss() only when every
  // gate passes — a non-CJK session with an ordinary dictionary pays nothing at all. Allocated
  // AFTER extractWords, because the word array is the largest contiguous request this screen
  // makes (WordSelectNavigator.h:28-63) and must have first claim; a failed allocation here
  // just leaves the feature off.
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

  struct GlossState {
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
    int y = 0;                    // top edge the box belongs at for the current selection
    bool place = false;           // false = neither side fits this selection; show no box
    int drawnY = kGlossNotDrawn;  // top edge of the box the framebuffer currently holds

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
  };
  std::unique_ptr<GlossState> gloss_;

  // Page-composition counters filled by extractWords, used by initGloss's CJK gate. Counting
  // there rather than re-scanning costs nothing: the tokeniser already computes both.
  int selectableTokenCount_ = 0;
  int cjkTokenCount_ = 0;
  // Enter timing split (TouchDiag, temporary): extractWords' counting pass and advance-table prebuild.
  unsigned long extractCountMs_ = 0;
  unsigned long extractAdvanceMs_ = 0;

  // Open the dictionary handles, compute the band geometry and allocate gloss_ — or leave it
  // null, which is the "feature off, behave exactly as before" state every gate falls back to.
  void initGloss();

  // Longest a CJK range may grow to with the gloss box up. Real entries run to 7 (中华人民共和国).
  static constexpr int kMaxGlossRangeChars = 8;

  // True when every token in [lo, hi] is CJK: the only ranges the cap and the partial fallback
  // apply to.
  bool rangeIsCjk(int lo, int hi) const;

  // Whether the multi-select range [anchor, cursor] may stand with the gloss box up: false only
  // past kMaxGlossRangeChars on a CJK range. Logs the dictionary's verdict on every CJK step.
  bool glossRangeAllowed(int anchor, int cursor);

  // probePrefixIn for the whole range [lo, hi], served from GlossState's one-entry cache.
  const Dictionary::PrefixProbe& probeGlossRange(int lo, int hi, const std::string& phrase);

  // Read the entry for the multi-token range [lo, hi] (joined as `phrase`) into gloss_->raw. A CJK
  // phrase that only begins a longer headword falls back to its longest leading headword, marked
  // "~" as partial. 0 when nothing starts with the phrase.
  size_t readGlossPhraseEntry(int lo, int hi, const std::string& phrase, bool cjk);

  // One deck pass: cards saved from a dictionary other than the book's into gloss_->cardDicts,
  // and every multi-token card word printed on this page into cardRanges_.
  void loadGlossCards();

  // --- Card-word auto-select (gloss box only) --------------------------------------------
  // Landing on any token of a card word printed on this page selects the whole word, as a
  // range the navigator holds like a manual one (so the highlight, the box's phrase peek and
  // Confirm's phrase lookup all just work). A word-axis step back from it drops to its last
  // token alone and leaves the word "suppressed" until the cursor walks out of it, so the
  // tokens inside a card word stay reachable one by one.
  struct CardRange {
    int16_t lo;
    int16_t hi;
  };
  static constexpr int kMaxCardRanges = 24;
  CardRange cardRanges_[kMaxCardRanges] = {};
  int cardRangeCount_ = 0;
  int autoLo_ = -1;  // the auto-selected range, while the navigator still holds it
  int autoHi_ = -1;
  int suppressLo_ = -1;
  int suppressHi_ = -1;
  bool autoRangeActive() const {
    return autoLo_ >= 0 && navigator.isMultiSelecting() && navigator.getAnchorFlatIndex() == autoLo_;
  }
  // Whether `hit` is what the screen already shows selected: the single cursor, or inside the
  // auto-selected card word.
  // True when (x, y) lands on the gloss box the framebuffer currently shows. A touch there is
  // aimed at the box, so it acts on the selection the box describes, not the word underneath.
  bool glossBoxHit(const int x, const int y) const {
    return gloss_ && gloss_->drawnY != kGlossNotDrawn && x >= gloss_->x && x < gloss_->x + gloss_->width &&
           y >= gloss_->drawnY && y < gloss_->drawnY + gloss_->height;
  }
  bool isSelectedHit(const int hit) const {
    if (autoRangeActive()) return hit >= autoLo_ && hit <= autoHi_;
    return !navigator.isMultiSelecting() && hit == navigator.getCurrentFlatIndex();
  }
  // A range the user opened (a screen hold or the Confirm hold), as opposed to an auto card word.
  bool manualRangeActive() const { return navigator.isMultiSelecting() && !autoRangeActive(); }
  // With the gloss box up a tap on an unselected word only selects it; a second tap looks it up.
  // The touch-down edge moves the cursor before the tap arrives, so the verdict is taken there.
  bool touchDownSeen_ = false;
  bool touchDownWasSelected_ = false;
  // The contact landed on the gloss box. Decided at touch-down, against the box then on screen:
  // the touch-down moves the cursor and with it the box, which may then lie under the lift.
  bool touchDownOnBox_ = false;
  // After a navigation step taken out of an auto range: settle the cursor as single-token select.
  void leaveAutoRange();
  // Select the card word under the cursor, if any. True when it did.
  bool maybeAutoSelectCardWord();
  // Point the peek at the card's dictionary when `token` is such a card's word, else the book's.
  void selectGlossDict(const std::string& token);
  bool openGlossAltDict(uint32_t dictHash);
  // A book-dictionary miss tried in the other dictionaries of its group (Try Other Dictionaries),
  // in the order the full lookup sweeps them, at most kMaxGlossFallbacks opened. Reads into
  // gloss_->raw and leaves useAlt set on a hit.
  size_t readGlossFallback(const std::string& token);
  Dictionary::LookupCtx& glossCtx() { return gloss_->useAlt ? gloss_->alt->ctx : gloss_->ctx; }
  HalFile& glossDictFile() { return gloss_->useAlt ? gloss_->alt->dict : gloss_->dict; }

  // Flat index of the page's first word outside a title (a centred or wholly bold line), or -1.
  int findFirstBodyWord() const;

  // Point the box at the definition font (family + the dictionary's own point size) and re-derive
  // everything that depends on its line height. Called on every peek, not once, because the size
  // can disappear underneath us — see the comment on the definition.
  void resolveGlossFont();

  // Decide the enlarged-character columns for the token just peeked: how many cells, at what
  // size, and what is left for the text column. Sets gloss_->cellInk to 0 —
  // the flowed layout — for anything that is not a single CJK codepoint, or when the cells
  // would leave too little width for a definition worth reading.
  // `entry` is the raw bytes readEntry filled, or nullptr on a miss — the variant is read from
  // there, and on a miss the buffer still holds the PREVIOUS word's entry.
  void planGlossCells(const char* token, const char* entry);
  // Copies the entry's reading into cellReading and returns its drawn width, or 0 when there is
  // none. planGlossCells then decides whether it goes above the token cell (readingInCell).
  int prepareCellReading(const char* entry, int maxSyllables = 0);
  // Measure the reference Han glyph's ink for the current font (once) and derive bandHeight and
  // cellHeight.
  bool measureHanInk();
  // Lay the token out as a headword band (see GlossState). False leaves the side-cell planner to it.
  bool planGlossBand(const char* token, const char* entry, bool japanese);
  // Set gloss_->y / gloss_->place for a box of height h beside the selection at currIdx.
  void placeGlossBox(int currIdx, int selectionLineHeight, int h);

  // Peek the word at currIdx and place its box relative to the selected row. Returns true when
  // the caller must take the full-repaint path — only when the strip the box is leaving holds
  // an image, which restoreVacatedGlossStrip cannot put back cheaply.
  bool updateGloss(int currIdx, int selectionLineHeight);

  // Give the page back the strip the box has just moved off. Must run BEFORE the highlight is
  // drawn: it re-renders page lines, which would otherwise paint text over a fresh highlight.
  // No-op while the box is parked, which is every keypress except a row change.
  // Every kRelocationsPerScrub-th relocation also scrubs. Reports whether the box relocated and
  // whether it scrubbed, which the caller records in the render log: a scrub frame costs roughly
  // twice a plain one, so the two must stay distinguishable there.
  struct StripRestore {
    bool relocated = false;
    bool scrubbed = false;
  };
  StripRestore restoreVacatedGlossStrip();
  static constexpr uint8_t kRelocationsPerScrub = 3;
  uint8_t relocationsSinceScrub_ = 0;
  // Promotes every Word Select Clean-th repaint to a scrub (see the .cpp).
  void countRepaint(bool scrubbed);
  uint8_t repaintsSinceClean_ = 0;

  // Clear `height` pixels of the box column at `y` and re-render the page elements that
  // intersect it. Over-inclusive by a line either side: redrawing a line that is already
  // correct paints identical pixels, whereas missing one leaves a white gap.
  void renderPageStrip(int y, int height);

  // True if an image, border box or <pre> outline intersects [y, y+height). Text and rules are
  // cheap to re-render; those cannot be redrawn for a strip alone, so it is left to the
  // full-repaint path.
  bool stripNeedsFullRepaint(int y, int height) const;

  // Paint the box at gloss_->y: clear, frame, rows. No panel push — the caller's single
  // displayBuffer covers the highlight and the box in one refresh.
  void drawGloss();

  // Ask the NEXT paint to collapse the box's accumulated refresh residue. Called on the
  // transitions out of the box; relocations scrub through restoreVacatedGlossStrip. Never on a plain left/right step: a
  // refresh there is a flash in the middle of a stationary box the user is reading.
  void clearGlossGhostOnNextPaint();

  // Width measurement injected into DictGloss::fit. ctx is `this`. isIpa is ignored: the gloss
  // is drawn entirely in the reader font, which is the CJK-capable one and is already partly
  // resident from the page render.
  static int measureGlossWidth(void* ctx, const char* text, EpdFontFamily::Style style, bool isIpa);

  // Batched bitmap-glyph prewarm for the word at currIdx, so the upcoming
  // drawText (inside renderHighlightDifferential / renderHighlight) doesn't
  // serialize cold-miss SD reads one character at a time. No-op for invalid
  // indices or missing FontCacheManager.
  void prewarmHighlightGlyphs(int currIdx);

  // Build SdCardFont's persistent advance table for every codepoint on the
  // current page, in one batched SD operation. After this, all subsequent
  // getTextAdvanceX calls take the in-RAM binary-search fast path instead
  // of the slow per-glyph fontMap fallback (~50ms each).
  void prebuildAdvanceTable();

  // Allocation-free dry run of extractWords: how many WordInfo entries it will emit, how
  // many text-pool bytes they need, and how many rows they fall into. Lets extractWords
  // size its containers in one shot instead of growing into an abort on a CJK page, where
  // per-character tokenisation makes the word array the largest contiguous block the
  // reader asks for outside the framebuffer. Counts are exact except for dash-split
  // tokens, which are bounded high.
  void countTokens(size_t& outWords, size_t& outPoolBytes, size_t& outRows) const;

  // The page's book-embedded fonts, by size index - WordSelectNavigator::FIRST_EMBEDDED_INDEX.
  int embeddedFontIds_[WordSelectNavigator::MAX_EMBEDDED] = {};
  uint8_t embeddedSizeIndex(int fontId);
  void extractWords(std::vector<WordSelectNavigator::WordInfo>& words, std::vector<WordSelectNavigator::Row>& rows,
                    std::string& textPool);
  void mergeHyphenatedWords(std::vector<WordSelectNavigator::WordInfo>& words,
                            std::vector<WordSelectNavigator::Row>& rows, std::string& textPool);
};
