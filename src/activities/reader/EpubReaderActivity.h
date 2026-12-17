#pragma once
#include <DictIndex.h>
#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/PageLink.h>
#include <Epub/PageList.h>
#include <Epub/Section.h>
#include <Epub/VerticalSection.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "BookReadingStats.h"
#include "CjkBookPrefs.h"
#include "CrossPointState.h"  // NO_ORIENTATION_REQUEST
#include "EndOfBookOptions.h"
#include "EpubReaderMenuActivity.h"
#include "ImageViewerActivity.h"  // ViewerImage
#include "OpenBookRecord.h"
#include "ProgressMapper.h"
#include "ReaderSession.h"
#include "ReaderToolbarUi.h"
#include "SyncScope.h"
#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "components/themes/BaseTheme.h"  // Rect (indexing popup progress bar)
#include "util/DictIndexBuilder.h"        // dictIndexBuilder_ member
#include "util/Dictionary.h"              // Dictionary::SessionOverrideScope member
#include "util/IndexTerm.h"               // IndexTerm::kMaxEntry (pendingIndexTerm_)
#include "util/LookupMarks.h"             // LookupMarks::Mark member (the held word's card anchor)
#include "util/PageMarks.h"               // PageMarks::PageKey return type
#include "util/PageTranslationStore.h"
#include "util/WordSelectNavigator.h"

class DictionaryWordSelectActivity;
class WordSelectionScan;

class EpubReaderActivity final : public Activity {
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  // Vertical (tategaki) layout of the current chapter; only one of section / verticalSection is
  // ever live. See EpubReaderVertical.cpp.
  std::unique_ptr<VerticalSection> verticalSection;
  // Clears any session dictionary override (set by long-press Confirm on the definition
  // screen) when this activity is destroyed. This is the one that defines "session" for
  // the feature: a switched dictionary lasts for the rest of the book and reverts to the
  // configured selection on close. RAII rather than a call in onExit(): activities are
  // heap-allocated and deleted on exit, so the destructor always runs.
  Dictionary::SessionOverrideScope dictOverrideScope_;
  // True right after this render rebuilt the section cache from scratch. If a
  // page then STILL fails to load, the cache isn't the problem — stop instead of
  // clearing + rebuilding forever (the old behavior looked "stuck on Indexing").
  bool sectionJustRebuilt = false;
  // Spine index whose cache build (createSectionFile) failed — e.g. SD write
  // error / card full. Prevents re-entering the build every frame (the endless
  // "Indexing" loop). Cleared when a chapter builds/loads OK.
  int buildFailedSpine = -1;
  int currentSpineIndex = 0;
  // Hash of the current chapter's TOC title, memoised per spine item: it keys this page's
  // looked-up words in LookupMarks, and the render path must not build a std::string per frame.
  // -1 spine = not computed yet.
  int chapterHashSpine = -1;
  uint32_t chapterHash = 0;
  int nextPageNumber = 0;
  std::optional<uint16_t> pendingPageJump;
  // Set when navigating to a footnote href with a fragment (e.g. #note1).
  // Cleared on the next render after the new section loads and resolves it to a page.
  std::string pendingAnchor;
  // An index entry's term ("Bob Hawke") riding with the pending anchor: an index links to where
  // the printed page begins, so render() looks around it for the term itself. Consumed in the
  // same pass as the anchor, resolved or not, so it can never apply to a later jump.
  static constexpr int MAX_INDEX_SEEK_PAGES = 8;  // from the anchor's page on
  // A printed page's worth of text, searched ahead of the anchor first and then behind it: an
  // index is often a page off. Tuned on a full index (3,806 links) at 50 to 150 words a screen.
  static constexpr int INDEX_PRINTED_PAGE_WORDS = 350;
  char pendingIndexTerm_[IndexTerm::kMaxEntry] = {};
  // The term the last index jump found, boxed on that one page until another page is drawn.
  struct IndexTermMark {
    bool active = false;
    int spine = -1;
    int page = -1;
    uint16_t start = 0;
    uint16_t end = 0;  // UINT16_MAX: runs off the page
  };
  IndexTermMark indexTermMark_;
  // The card word a flashcard's Go to page landed on, framed on that vertical page until another
  // page is drawn (indexTermMark_ does this for a horizontal page).
  struct CardWordBox {
    bool active = false;
    int spine = -1;
    int page = -1;
    LookupMarks::Mark mark;
  };
  CardWordBox cardWordBox_;
  // seekIndexTerm's search strings: 256 bytes, too many for the render task's stack.
  char indexTermCandidates_[IndexTerm::kMaxCandidates][IndexTerm::kMaxTerm] = {};
  // Control-center orientation parked by onResume() for loop() to adopt. onResume()
  // runs with the render lock held (ActivityManager's pop path), and applyOrientation()
  // takes that same non-recursive lock — calling it there deadlocks the main task.
  uint8_t pendingOrientationAdopt = CrossPointState::NO_ORIENTATION_REQUEST;
  int pagesUntilFullRefresh = 0;
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  std::optional<uint32_t> cachedVisibleTextOffset;
  // The offset the last reflow landed on, carried into the next one while the page still shows it.
  std::optional<uint32_t> reflowAnchor_;
  int reflowAnchorSpine_ = -1;
  unsigned long lastPageTurnTime = 0UL;
  unsigned long pageTurnDuration = 0UL;
  // A turn that arrived while a render was in flight (or inside the debounce
  // gap), latched instead of dropped: -1 back, +1 forward, 0 none. Holds at
  // most one turn — mashing collapses to the latest direction — and is
  // executed by loop() once the render task is idle again.
  int8_t pendingManualTurn = 0;
  // Signals that the next render should reposition within the newly loaded section
  // based on a cross-book percentage jump.
  bool pendingPercentJump = false;
  // Normalized 0.0-1.0 progress within the target spine item, computed from book percentage.
  float pendingSpineProgress = 0.0f;
  // Paragraph anchor to land on once the target section is built, taking precedence over
  // pendingSpineProgress. A bookmark's progress is a page-count fraction captured when it
  // was made, so re-pagination (font size, margins, line spacing, rotation) moves it;
  // the paragraph index names the actual text and survives. UINT16_MAX means unavailable
  // (legacy bookmark, or a section whose cache carries no paragraph map) and the
  // percentage jump then applies unchanged.
  uint16_t pendingParagraphAnchor = UINT16_MAX;
  // Go to page from a flashcard: after the fraction jump, settle on the nearest page that
  // prints this word (seekSavedTextNearCurrentPage).
  bool pendingSeekWord_ = false;
  LookupMarks::Mark pendingSeekMark_{};
  std::string pendingSeekCard_;  // its card, which takes the page found
  int pendingSeekPlace_ = 0;     // ...on this place of it (FlashcardDeck::placeCount)
  // Opening a bookmark or quote: after its position resolves, the nearest page printing this.
  std::string pendingSeekSnippet_;
  bool pendingSeekQuote_ = false;
  // Exact character position to land on, 0 when unknown. Tried before the paragraph: a
  // peer's mark can sit mid-paragraph, and the paragraph alone lands on the page that
  // paragraph starts on.
  uint32_t pendingVisibleOffset = 0;
  // An image-only page bookmark's image, UINT16_MAX for none: placed by finding the page that
  // shows it, since photos with no text between them share one offset.
  uint16_t pendingImageIndex_ = UINT16_MAX;
  bool pendingScreenshot = false;
  bool pendingSyncSaveError = false;
  // Consecutive page-load failures. Each failure drops the section and rebuilds on the next render,
  // which recovers a transiently corrupt cache; capped so a persistently bad page can't spin forever.
  uint8_t pageLoadRetryCount = 0;
  static constexpr uint8_t MAX_PAGE_LOAD_RETRIES = 3;
  bool skipNextButtonCheck = false;  // Skip button processing for one frame after subactivity exit
  bool automaticPageTurnActive = false;
  bool ignoreBackUntilRelease = false;    // Suppress Back bleed-through after dictionary chain exit
  bool ignoreNextConfirmRelease = false;  // Suppress menu open after hold-Confirm gesture fires
  // Idle-time glyph prewarm: after a page settles, scan the LIKELY next page
  // (scan mode draws nothing) and load its missing glyphs from SD during idle,
  // so the next turn's in-render prewarm is a cache hit instead of ~100 ms of
  // SD reads on the page-turn critical path. One attempt per position.
  int idlePrewarmSpine = -1;
  int idlePrewarmPage = -1;
  bool idlePrewarmBackward = false;  // last move was back a page: prewarm the previous one
  uint8_t idlePrewarmDone = 0;       // pages prewarmed ahead of idlePrewarmPage
  unsigned long lastRenderCompleteMs = 0;
  bool highlightHoldFired = false;  // One-shot guard: hold-Back launched highlight, until Back released
  bool showBookmarkMessage = false;
  bool bookmarkMessageRemoved = false;  // false = "added", true = "removed" text
  bool bookmarkMessageReturn = false;   // true = "return mark added" (overrides added text)
  // Set when the bookmark action used a light (windowed) refresh instead of a
  // full re-render. The showBookmarkMessage flag is still set as a debounce timer
  // so hold-Confirm doesn't re-fire every tick; this flag prevents the dismiss
  // from calling requestUpdate() and prevents the popup from drawing.
  bool bookmarkMessageLightRefresh = false;
  bool showNoDictionaryMessage = false;
  // Inline-review tally toast, drawn over the page the reader repaints on return from a
  // review. Pre-formatted into a fixed buffer at dismissal time rather than re-snprintf'd
  // per render pass, and sized for "%d/%d correct, %d mastered" in any translation.
  bool showInlineReviewMessage = false;
  unsigned long inlineReviewMessageTime = 0UL;
  char inlineReviewMessage_[64] = {};
  // Tracks whether this book is currently removed from Recent Books by the
  // removeReadBooksFromRecents feature (set at End-of-Book, cleared if paged back in).
  bool recentsEntryRemoved = false;
  unsigned long bookmarkMessageTime = 0UL;
  unsigned long noDictionaryMessageTime = 0UL;
  // Set when the reader is left at end-of-book and SETTINGS.moveFinishedToReadFolder is on.
  // Consumed in onExit() to relocate the finished book into /Read/.
  bool pendingReadFolderMove = false;
  // Set when the user answers "Move" on the leave prompt; onExit() moves only then.
  bool readFolderMoveConfirmed = false;
  // Set on "Skip": the book is leaving unfinished-by-choice, so it stays in Recent Books.
  bool keepInRecentsOnExit = false;

  // Toolbar reader menu (SETTINGS.readerMenuStyle == READER_MENU_TOOLBAR): drawn
  // over the page instead of pushing the full-screen list menu. Select opens the
  // Toolbar; its tools open the Contents/Text/More bottom-sheet panels and the bookmark list.
  enum class Overlay { None, Toolbar, Contents, Text, More };
  Overlay overlay = Overlay::None;
  // Toolbar tool focus: 0=Contents, 1=Text, 2=Bookmarks (opens the bookmark list), 3=More.
  static constexpr int kToolCount = 4;
  static constexpr int kToolBookmarks = 2;
  int focusedTool = 0;
  int panelIndex = 0;  // selected row within the active panel
  // Panel list navigation: a tap steps one row, a hold jumps PANEL_HOLD_STEP rows in one go
  // (a contents list runs to hundreds of chapters). One jump per hold, not a repeat -- every
  // step repaints the panel, so repeating is bounded by the e-ink refresh anyway and reads as
  // sluggish. True once a hold has jumped, so the release that ends it is swallowed.
  static constexpr unsigned long PANEL_HOLD_MS = 1000;
  static constexpr int PANEL_HOLD_STEP = 10;
  bool panelHoldJumped = false;
  // Whether the panel draws its cursor row. Button boards always do; touch
  // boards only once a button has moved it, so a tapped row is not left inverted.
  bool panelCursorShown = false;
  // FreeInkUI chrome + tap targets for the overlay; created when it opens,
  // released when it closes.
  std::unique_ptr<ReaderToolbarUi> toolbarUi;
  // Modal option picker over the panel (same component the Settings screens
  // use), for enum rows: font size / line spacing / alignment / orientation /
  // auto page turn. Toggle rows stay one-tap toggles, as in Settings.
  OptionPopup overlayPopup;
  // True while a clean-page snapshot (renderer.storeBwBuffer) backs the open
  // overlay, letting panel->toolbar steps restore the page without a full
  // re-render. Discarded on close / whenever the page under the overlay changes.
  bool overlayPageStored = false;
  // Page long-press menu (Look Up / Highlight), drawn over the reading page. A separate
  // instance from overlayPopup, which belongs to the toolbar overlay -- handleOverlayInput()
  // early-returns without a toolbarUi, so the two can never be open at once anyway.
  OptionPopup pageActionPopup;
  int pageActionX_ = -1;  // the long-pressed point, handed to the activity the menu opens
  int pageActionY_ = -1;
  // Set by the menu's select callback, which has already pushed the chosen screen by the
  // time OptionPopup calls back for a repaint. Only a dismissal repaints the page here; a
  // choice leaves that to the screen it opened and to this activity's own result handler.
  bool pageActionChose_ = false;
  // The looked-up word the menu was opened over, when there was one: it is what the Delete row
  // acts on. A COPY of the mark rather than a pointer into the LookupMarks table, which is
  // rebuilt wholesale by reloadLookupMarks(). pageActionHasMark_ false means the row was not
  // offered. pageActionWord_ is the word as the PAGE prints it, for the confirmation body --
  // the card may be filed under something else entirely (a "Did you mean?" suggestion).
  LookupMarks::Mark pageActionMark_{};
  bool pageActionHasMark_ = false;
  // handleMarkDoubleTap: the held-back first tap, and the frame its replay lands on.
  bool markTapPending_ = false;
  bool markTapReplayFrame_ = false;
  int markTapX_ = 0;
  int markTapY_ = 0;
  unsigned long markTapMs_ = 0;
  uint32_t markTapWordHash_ = 0;
  char pageActionWord_[40] = {};
  // A build step lent the framebuffer: it came back white while the panel still shows the
  // page. Until renderBook() redraws, nothing may be painted straight onto it. Set by the
  // loop task (background build) or the render task (silent next-chapter index), cleared by
  // the render task.
  std::atomic<bool> pageBufferStale{false};
  int autoTurnOption = 0;  // current auto page-turn rate index (More panel)
  std::vector<EpubReaderMenuActivity::MenuItem> moreItems;
  // Armed in onEnter() when the "sync prompt on open" gate passes; consumed once in loop() after
  // the first page renders, to show the open/wake sync prompt without blocking the initial paint.
  bool openSyncPromptArmed_ = false;
  // Armed in onEnter() when Ask on Open is set; consumed once after the first page (and any
  // open sync prompt) to offer a flashcard review.
  bool reviewPromptArmed_ = false;
  // Set by the review the prompt starts once a card is graded; that resets the Later count.
  bool askReviewGraded_ = false;
  // One-shot: after the open sync prompt is dismissed with Skip, swallow the page-turn (and Back)
  // that the answering button release would otherwise bleed into the resumed reader. Cleared once
  // all navigation buttons are released.
  bool suppressPageTurnUntilRelease_ = false;

  BookReadingStats readingStats;
  unsigned long sessionStartMs = 0UL;
  // Wall-clock instant the reader was suspended by a pushed sub-activity (menu, word-select,
  // chapter select, stats, ...). 0 = not paused. onResume() shifts sessionStartMs forward by
  // this gap so time spent in sub-screens is not counted as reading. See onPause/onResume.
  unsigned long sessionPauseStartMs = 0UL;
  // Set to millis() after each full page render; cleared to 0 while a subactivity is active.
  // Forward pageTurn measures elapsed time here for pace estimation.
  unsigned long pageShownAtMs = 0UL;
  // Accumulated VISIBLE time (ms) on the current page, summed across sub-activity round-trips
  // (menu/dict/highlight). Sub-activity time itself is excluded (handled by onPause/onResume).
  // The idle-page cap is applied to this total when the page is genuinely left, so an
  // interrupted long dwell is capped just like a continuous one. Reset on a genuine new page;
  // preserved on a sub-activity resume (mirrors markerDwellStartMs / preserveMarkerDwell_).
  unsigned long currentPageVisibleMs = 0UL;
  // Anchor for the dictionary/highlight marker-by-dwell feature: when the current page first
  // became visible. Unlike pageShownAtMs (reset whenever a subactivity opens), this survives a
  // word-select round-trip so re-triggering on the same page continues accumulating dwell rather
  // than restarting. Re-anchored to millis() on every genuine new-page render; preserved across a
  // word-select launch via preserveMarkerDwell_.
  unsigned long markerDwellStartMs = 0UL;
  // One-shot: the next page render is a return from word-select (not a new page), so it must
  // resume (not re-anchor) the marker dwell. Set via pauseMarkerDwell() at the launch sites.
  bool preserveMarkerDwell_ = false;
  // Reading ms accumulated on the current page at the moment word-select opened. On return the
  // dwell anchor is shifted so the time spent inside word-select (not reading) is excluded.
  unsigned long markerDwellPausedElapsedMs = 0UL;
  // Where the gloss-box word select left its cursor, and the page that index belongs to
  // (DictionaryWordSelectActivity::setGlossCursorMemory). RAM only: it matters for one page.
  int glossCursorWord_ = -1;
  // The gloss box ran off the page (+1 forward, -1 back): loop() turns it and reopens word select.
  // Atomic: render() reads it on the render task to skip the stale repaint.
  std::atomic<int8_t> glossPageTurn_{0};
  // A gloss page turn draws the new page without pushing it: word-select's first frame pushes it
  // together with the box, one refresh instead of two (deferPageToWordSelect).
  bool deferNextPageDisplay_ = false;
  bool pageDisplayDeferred_ = false;  // the page in the framebuffer has not reached the panel
  bool wordSelectStarted_ = false;    // the last open*WordSelect call started the activity
  bool deferPageToWordSelect();
  // PSRAM headroom for the fonts: resident dictionary indexes (ResidentFiles) are shed below it.
  static constexpr size_t kPsramFreeAtOpen = 3 * 1024 * 1024;
  static constexpr size_t kPsramFreeAfterShed = 2 * 1024 * 1024;
  static constexpr unsigned long kPsramCheckEveryMs = 2000;
  unsigned long lastPsramCheckMs_ = 0;
  uint32_t glyphDropsSeen_ = 0;
  // Returns the bytes freed.
  size_t shedResidentDictionaries(size_t wantFree, const char* why);
  // Where the reopened gloss box starts (see DictionaryWordSelectActivity::setStartAtPageEdge).
  int8_t glossStartEdge_ = 0;
  // Characters at that edge the joined gloss already showed (GlossPageTurnResult::skipChars).
  uint8_t glossPageSkip_ = 0;
  // Consecutive gloss turns past pages with nothing to gloss; capped by kMaxGlossHops.
  uint8_t glossHops_ = 0;
  static constexpr uint8_t kMaxGlossHops = 5;
  void acceptGlossPageTurn(const GlossPageTurnResult& turn);
  // A highlight carried past a page break, held while the user picks its end on a later page.
  // Strings are empty (no heap) while no highlight is open; cleared on save or cancel.
  struct PendingQuote {
    bool active = false;
    uint16_t spine = 0;
    float progress = 0.0f;  // the start page's fraction, on pageCount's scale
    int pageCount = 0;
    int startPage = 0;
    uint16_t startWord = 0;
    uint32_t visibleOffset = 0;
    uint32_t tokensBefore = 0;  // tokens the quote covers before the page it is on now
    uint8_t pagesAdded = 0;
    std::string chapterTitle;
    std::string preview;
  };
  PendingQuote pendingQuote_;
  // Pages a highlight may run on past its start page: the span resolver's reach (kSpanPages).
  static constexpr uint8_t MAX_HIGHLIGHT_EXTRA_PAGES = 3;
  // A highlight range ran off the page: loop() turns it and reopens highlight select there.
  bool highlightPageTurn_ = false;
  // Translate Page was picked: loop() repaints the page under the menu, then opens the panel.
  bool translatePending_ = false;
  // View Image was picked from the menu: opened from loop() once the menu is gone.
  bool viewImagePending_ = false;
  // The translation panel for this page (names follow matcha-reader). A saved translation of
  // the page opens without the network unless xlatForceNetwork_ (Translate again) is set.
  void openTranslationPanel();
  // Translate Page has something to do: a Gemini key, or this book's saved translations to show.
  bool canTranslatePage() const;
  bool bookIsEnglish(const std::string& pageText) const;
  void ensureTranslationCover() const;
  // The images of a picture-only spine item just before this chapter, added in front of `out`.
  void previousPictureImages(std::vector<std::string>& out) const;
  void copyTranslationImages(PageTranslationAnchor& anchor) const;
  void openTranslationFor(std::string text, StrId title, PageTranslationAnchor anchor = {});
  void openSavedTranslation(std::string pageText, std::string translated, PageTranslationAnchor anchor, bool partial,
                            SavedTranslationInfo info);
  // The current page's visible-text range; b = 0 when the next page is not laid out yet.
  bool currentPageTextRange(uint32_t& a, uint32_t& b) const;
  PageTranslationAnchor translationAnchor(const std::string& pageText) const;
  // The status bar's translation mark: 0 none, 1 part of the page, 2 all of it, 3 incomplete.
  uint8_t translationCoverageForPage() const;
  PageTranslationStore xlat_;
  bool xlatForceNetwork_ = false;
  int glossCursorSpine_ = -1;
  int glossCursorPage_ = -1;
  int glossCursorPageCount_ = -1;
  bool glossCursorBuilding_ = false;  // the chapter was still laying out when the memory was keyed
  // Progress-save debounce state. lastSaved{Spine,Page}_ track what is currently persisted in
  // /progress.bin (-1 = unknown). turnsSinceProgressSave_ counts position changes since the last
  // write; when it reaches SETTINGS.PROGRESS_SAVE_PAGES[...] a write fires. onExit() flushes any
  // unsaved position so a normal exit/sleep never loses pages (only a hard power-off can).
  int lastSavedSpine_ = -1;
  int lastSavedPage_ = -1;
  uint16_t turnsSinceProgressSave_ = 0;
  // Accumulated idle-page excess (seconds) for the current session. When the idle-page
  // cap (SETTINGS.pageIdleCapSeconds) is enabled, a page held longer than
  // PAGE_IDLE_THRESHOLD_SECONDS contributes only the cap value; the excess is summed here
  // and subtracted from the wall-clock session total at onExit. Reset in onEnter.
  uint32_t sessionIdleExcessSecs = 0;
  // Reading seconds of this session already persisted by incremental checkpoints
  // (see commitReadingTime). onExit flushes only the remaining delta, so a crash
  // mid-session loses at most one checkpoint interval, not the whole session.
  uint32_t sessionCommittedSecs = 0;
  // Where this session's checkpoints went, so the summary's Skip can take them back out. One
  // entry per (dated, day); a session crossing midnight uses two. A third day folds into the last.
  struct SessionChunk {
    bool used = false;
    bool dated = false;
    uint16_t year = 0;
    uint8_t month = 0, day = 0, dayOfWeek = 0;
    uint32_t seconds = 0;
  };
  SessionChunk sessionChunks_[2];
  // --- Inline flashcard review, session-scoped state --------------------------------
  // The review clock counts from the moment this reading session began, not from the book's
  // lifetime odometer: opening a book always buys a full interval of undisturbed reading.
  // Both fields are deliberately RAM-only, so they reset on close and on the chip reset that
  // ends a deep sleep -- that is exactly the session boundary the schedule is meant to track.
  // Baseline is an odometer reading (readingTotalSeconds() at session start), which keeps the
  // idle-page and sub-activity exclusions that accounting already applies.
  uint32_t inlineReviewBaseSecs = 0;
  // Skips taken this session. Each one permanently lengthens the interval for the rest of the
  // session (interval x (1 + skips)), so "not now" keeps meaning "not this often" even after a
  // review is completed. Capped by INLINE_REVIEW_MAX_MULTIPLIER.
  uint16_t inlineReviewSkips = 0;
  // Ceiling on 1 + inlineReviewSkips. At the longest configurable interval (30 min) this caps
  // the effective gap at 3 hours, past which further stretching is indistinguishable from Off.
  static constexpr uint16_t INLINE_REVIEW_MAX_MULTIPLIER = 6;
  // Set by the render task on full-refresh pages (the e-ink ghost-clear cadence,
  // SETTINGS.refreshFrequency); consumed by loop() on the main task -- the same
  // context as onExit -- so all session accounting stays single-task.
  volatile bool statsCheckpointPending = false;
  // Minimum uncommitted delta for a checkpoint write. Skips per-page writes for
  // REFRESH_1 users and keeps SD write throttling sane; onExit passes 0 so the
  // final flush always lands.
  static constexpr uint32_t STATS_CHECKPOINT_MIN_SECS = 60;

  // Set after a page is rendered with the AA grayscale strip passes. Used by
  // lightStatusBarRefresh to skip the panel push on AA image pages: even a
  // windowed FAST_REFRESH applies the LUT to the full panel and gradually
  // darkens grayscale particles. Cleared at the start of each new render.
  bool lastPageUsedGrayscale = false;
  // Page (spine << 16 | page) whose large image left residue on the glass; the next render of
  // a different page takes the HALF cleanup. NO_IMAGE_RESIDUE when none is pending.
  static constexpr uint32_t NO_IMAGE_RESIDUE = UINT32_MAX;
  uint32_t imageResiduePageKey_ = NO_IMAGE_RESIDUE;

  // True when the current page contains an image. No partial/fast refresh can update
  // the status-bar strip without darkening the grayscale image (any FAST_REFRESH
  // charges the LUT) or erasing unrecoverable image pixels, so bookmark toggles on
  // image pages do a full page re-render instead of the windowed light-refresh.
  // Set in renderContents().
  bool lastPageHadImages = false;

  // Next-book suggestion menu for the End-of-Book screen. Lazy: it embeds a
  // GfxRendererTarget + FreeInkApp (theme tokens by value, ~2KB), so it only
  // exists while the end screen is actually showing — created at the render
  // path's sole load site, dropped by loop() when the user pages back in.
  std::unique_ptr<EndOfBookOptions> endOfBookOptions;
  // Publication flag for the pointer above: the render task creates the object
  // and release-stores true; the main task acquire-loads before dereferencing,
  // so it never sees a partially constructed object. Cleared (main task, under
  // RenderLock) before reset.
  std::atomic<bool> endOfBookOptionsReady{false};

  // Footnote support
  std::vector<PageLink> currentPageLinks;
  int currentPageLinkMarginLeft = 0;
  int currentPageLinkMarginTop = 0;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
    // The page's first visible text offset, 0 = unknown: lands on the same text after a relayout.
    uint32_t visibleOffset = 0;
    uint16_t permille = 0;  // book position, for its flag on the toolbar's progress track
  };
  // Jump marks: the pages every jump (link, contents, %, page, bookmark, scrub) left, oldest
  // first. Back pops the newest while armed; the toolbar shows them all as numbered flags.
  static constexpr int MAX_JUMP_MARKS = 5;
  // links.bin header: low bits = count, then flags.
  static constexpr uint8_t LINK_STACK_OFFSETS = 0x80;  // entries carry offsets
  static constexpr uint8_t LINK_STACK_MARKS = 0x40;    // entries carry permille; ARMED/RETURNED valid
  static constexpr uint8_t LINK_STACK_ARMED = 0x20;
  static constexpr uint8_t LINK_STACK_RETURNED = 0x10;
  static constexpr uint8_t LINK_STACK_COUNT_MASK = 0x0F;
  SavedPosition savedPositions[MAX_JUMP_MARKS] = {};
  int jumpMarkCount_ = 0;
  // Page turns since the last jump or return. After SETTINGS.jumpBackPages of them Back stops
  // returning (the marks stay on the toolbar), and after a return to a mark the rest are cleared.
  int turnsSinceLink_ = 0;
  bool jumpBackArmed_ = false;      // Back / the status-bar Back / the Home key return to the newest mark
  bool returnedToMark_ = false;     // the last move was a return to a mark: settling clears the rest
  bool overlayJumpMarked_ = false;  // a toolbar session's chapter steps leave one mark, not one each
  bool canJumpBack() const { return jumpMarkCount_ > 0 && jumpBackArmed_; }
  // Saves the page being left as the newest mark (skipped when it already is the newest).
  void pushJumpMark();
  // Toolbar flag tap: go to the mark `recent` (0 = newest), leaving a mark on this page.
  void jumpToMark(int recent);
  void clearJumpMarks();
  void dropJumpMarksAt(int spineIndex, int pageNumber);
  void goToSavedPosition(const SavedPosition& pos);
  // A flashcard's Go to page left a way back to the card: its list index, -1 = none. Dropped
  // like a followed link (LINK_BACK_MAX_TURNS turns, or another jump).
  int cardBackIndex_ = -1;
  std::string cardBackWord_;
  int cardBackPlace_ = 0;  // the card's place the jump went to
  int turnsSinceCard_ = 0;
  uint8_t cardSeekHops_ = 0;  // spines a card's Go to page moved past (cardSeekNextSpine)

  // Viewport of the last render(), captured so loop()'s lazy partial-extension start
  // builds with IDENTICAL layout parameters to the pages already rendered (a mismatch
  // would paginate differently than the partial being extended). 0 = no render yet.
  uint16_t buildViewportWidth = 0;
  uint16_t buildViewportHeight = 0;
  // Set when the lazy extension start failed, so loop() doesn't retry (and log) every
  // tick; the blocking extension in render() remains the fallback past the watermark.
  bool partialRebuildStartFailed = false;
  // An image heap retry suspended the build: keep it suspended until the page has drawn again,
  // or the lazy extension start retakes the heap before the image decodes. Set by the loop
  // task, cleared by the render task.
  std::atomic<bool> imageRetryHoldsBuild_{false};
  // Spine whose build stopped for lack of heap (an image retry suspended it, or the build itself
  // ran out), -1 for none. Its build is not restarted until the largest free block reaches
  // BUILD_RESTART_MIN_LARGEST: a restart lays the chapter out again from page 0, and on the heap
  // that just ran out it is the build most likely to fail -- which used to end on the index error.
  std::atomic<int> buildAwaitsHeapSpine_{-1};
  // A build ran out of heap and the reader fell back to the last page it laid out: say so once
  // that page is on screen. Render task only.
  bool showLowMemoryNotice_ = false;
  // True while the current chapter's build must wait for the heap; clears the wait once it has recovered.
  bool buildAwaitsHeap();

  // Last position persisted by render()'s saveProgress, used to skip redundant
  // writeAtomic calls on no-op re-renders (menu/bookmark/screenshot).
  int lastSavedSpineIndex = -1;
  int lastSavedPage = -1;
  int lastSavedPageCount = -1;

  // Everything after the page is on the panel: progress save, dwell bookkeeping, popups and the
  // toolbar overlay. Shared by the horizontal and vertical paths.
  void finishPageRender(uint16_t viewportWidth, uint16_t viewportHeight);
  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  void renderStatusBar() const;
  // renderStatusBar's per-chapter inputs, which live in the SD-backed book metadata: read once per
  // spine item instead of on every paint (word select repaints the bar on each full frame).
  mutable int statusBarSpine_ = -1;
  mutable float statusBarChapterStart_ = 0.0f;  // the chapter's start, as a fraction of the book
  mutable float statusBarChapterShare_ = 0.0f;  // its length, as a fraction of the book
  mutable std::string statusBarChapterTitle_;
  // The printed page number of the current screen (the book's page list), resolved once per
  // chapter build: each printed page's start as a screen page of this section.
  struct PrintedPage {
    uint16_t page;
    char label[PageList::LABEL_LEN];
  };
  mutable std::vector<PrintedPage> printedPages_;
  mutable char printedPageBefore_[PageList::LABEL_LEN] = {};  // the page a chapter opens on
  mutable int printedPagesSpine_ = -1;
  mutable const void* printedPagesSection_ = nullptr;
  mutable int printedPagesCount_ = -1;  // section page count they were resolved against
  const char* printedPageLabel() const;
  void openGoToPrintedPage();
  bool jumpToPrintedPage(const std::string& label);
  // Hash of the current chapter's TOC title, recomputed only when the spine item changes.
  // Keys the page's looked-up words; see LookupMarks.
  uint32_t currentChapterHash();
  // The page identity PageMarks::drawForPage takes, for this reader page; invalid with no section.
  PageMarks::PageKey currentPageMarkKey();
  // (Re)build the resident looked-up-word index from this book's flashcard deck. One streaming
  // pass; called at book open and on return from any screen that can change the deck.
  void reloadLookupMarks();
  // The spine the table was built for, and whether the book has more anchored cards than the
  // table holds: only then does the table depend on the chapter, and need rebuilding on entry.
  int lookupMarksSpine_ = -1;
  bool lookupMarksOverflow_ = false;
  int nearestPageWhere(bool (*has)(const Page&, int, void*), void* ctx) const;
  bool seekSavedTextNearCurrentPage();  // false: the text is not in this chapter
  // Where each mark of the current chapter lies in this pagination: re-found by its opening
  // words, so it follows the text through a re-flow. A point bookmark also counts its recorded
  // length in words on from there, for its margin bar; one with no recorded length spans just
  // its start token. Page-local token indices, as PageMarks numbers them. The status-bar icons
  // and the bookmark toggle go by startPage, so they agree with the page a jump opens.
  struct BookmarkSpan {
    uint8_t bmIndex = 0;  // into BOOKMARKS.getBookmarks(); valid while spansClock_ holds
    bool quote = false;
    bool hasLength = false;   // a recorded length, so the mark runs past its start line
    bool textless = false;    // made on a page with no text: placed by offset, nothing to draw
    bool returnMark = false;  // a "return here" mark: placed for the toggle and list, no margin mark
    uint16_t startPage = 0;
    uint16_t startIndex = 0;
    uint16_t endPage = 0;
    uint16_t endIndex = 0;  // UINT16_MAX: runs on to the end of endPage
  };
  static constexpr size_t MAX_BOOKMARK_SPANS = 16;
  // A cache over the section and BOOKMARKS, refreshed from const render paths.
  mutable BookmarkSpan bookmarkSpans_[MAX_BOOKMARK_SPANS];
  mutable uint8_t bookmarkSpanCount_ = 0;
  // What the spans were resolved against; a change to any of these re-resolves them.
  mutable bool spansValid_ = false;
  mutable const Section* spansSection_ = nullptr;
  mutable int spansSpine_ = -1;
  mutable int spansPageCount_ = -1;
  mutable uint32_t spansClock_ = 0;
  mutable bool spansBuilding_ = false;
  // Marks (by bookmark index) whose placement more laid-out pages cannot change: found, or
  // their whole search window already laid out. A build that only adds pages skips them.
  mutable uint8_t spansSettled_[32] = {};
  // Resolves bookmarkSpans_ for the current section when stale. A few page reads per
  // bookmark, once per chapter pagination; mid-build, once per mark as its pages appear.
  void refreshBookmarkSpans() const;
  // Index into BOOKMARKS of a mark of this kind belonging to the current page, or -1: the page
  // its text was found on (for a quote, any page it runs across), or, for a mark not re-found,
  // the page its saved position falls on.
  int markIndexOnCurrentPage(bool quote) const;
  // Whether the current page carries a bookmark's margin block, from the resolved spans.
  bool pageHasMarginMark() const;
  // Whether the last paint of the current page drew a margin block. A toggle that changes
  // either has to repaint the page, not just the status bar, or a removed block stays on screen.
  mutable bool paintedMarginMark_ = false;
  // Night mode: the page after one showing a filled quote highlight gets the clean (HALF)
  // refresh -- FAST leaves the band's charge behind as ghosting. Keyed on the page so a
  // repaint of the same page (menu closed, status bar) does not flash again.
  bool quoteOnThisPaint_ = false;
  bool quoteOnShownPage_ = false;
  uint32_t shownPageKey_ = UINT32_MAX;
  void cleanRefreshForNightQuotes(uint32_t pageKey);
  // The word a card is anchored under as the PAGE prints it. A "Did you mean?" card is filed
  // under the suggestion, so the printed form is recovered from the card's own excerpt; falls
  // back to the headword when it cannot be. The one derivation shared by the mark table and the
  // delete that resolves a mark back to its card -- if the two drift, the hold menu offers a
  // Delete that then finds nothing.
  static const char* cardSurfaceForm(const char* word, int wordLen, const char* excerpt, int excerptLen, int& outLen);
  // Pages laid out per incremental-build pump: on the render path (catching up to the page
  // being shown) and per loop() tick (background build of a large chapter). Kept small so a
  // background build chunk never noticeably delays input or a pending render.
  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  static constexpr int BACKGROUND_BUILD_PAGES_PER_TICK = 2;

  // MEMFIX-PORT: background-build heap floor; portable
  // Skip background build ticks below this free-heap floor. The parse path grows
  // word vectors of heap strings — throwing allocations that abort() on OOM under
  // -fno-exceptions (field crash: bad_alloc in ParsedText::addWord during a
  // background tick under heap pressure). The tick is deferrable work:
  // page-turn transients free up between turns and the build resumes; the render
  // path still builds the page it actually needs regardless of this floor.
  static constexpr size_t BACKGROUND_BUILD_MIN_FREE_HEAP = 32 * 1024;
  // Fragmentation floor for the same gate: a tick passed the free-heap floor at
  // 34.7 KB free but the largest block was ~11 KB, and a parse allocation inside the
  // tick aborted anyway. Free heap says how much memory exists; maxAlloc says whether
  // any single allocation can actually have it. 16 KB also keeps the advance-table
  // batch path (16 KB scratch) viable during builds.
  static constexpr size_t BACKGROUND_BUILD_MIN_MAX_ALLOC = 16 * 1024;
  // True while a started build still owes pages. Says nothing about heap admission —
  // buildTickHeapGate() decides that separately.
  bool backgroundBuildWanted() const;
  // One bounded build step on the loop task, in a frame whose input did nothing. Lays out about
  // BACKGROUND_BUILD_PAGES_PER_TICK pages (one 1 KB parse step may add more) and hands the loop
  // back as soon as a button is down, so a short press is seen before more pages are built.
  void backgroundBuildTick();
  bool anyButtonPressed() const;
  // A background build failed in this spine. The error would likely recur, so from then on the
  // spine is built only as far as the reader goes.
  int backgroundBuildFailedSpine = -1;
  // Records the open book once its first page has reached the panel.
  OpenBookRecord openBookRecord;
  void commitOpenBook();
  // Active-reading summary for the reader.session plugin event.
  ReaderSession readerSession;
  // Close-book summary: progress at the first page shown, forward turns, shown once per exit.
  int summaryStartBp_ = -1;
  uint16_t summaryPages_ = 0;
  bool summaryShown_ = false;
  // A plugin README opened from the plugin picker: no recents, last-read, sync prompts or events.
  bool pluginDocument = false;
  void notePageTurn(bool forward, bool succeeded);
  void flushReaderSession();
  int getProgressBasisPoints() const;
  // Gate for a background build tick: true when the heap can take parse allocations.
  // Updates buildHeapPaused as a side effect.
  bool buildTickHeapGate();
  // True while the background build is gated on the heap floors. Lets skipLoopDelay()
  // return the loop to normal delay/power-saving during the pause: isBuilding() stays
  // true the whole time, and without this the loop would spin at full CPU speed doing
  // no build work — indefinitely, if the build context itself keeps the heap low.
  bool buildHeapPaused = false;
  // Heap floor for optional render-adjacent work (idle prewarm). Page
  // deserialization (TextBlock word vectors/strings) and glyph caching allocate
  // through throwing paths that abort() on OOM; skip deferrable work below it.
  static constexpr size_t RENDER_MIN_FREE_HEAP = 24 * 1024;
  // The next-chapter lookahead build runs WITHOUT a
  // FrameBufferLoan -- the on-screen reading page still owns the framebuffer, so
  // this path's ZIP inflate window (a fixed 32 KB tinfl dictionary) must come
  // from the fragmented heap instead of the lent 48 KB scratch. When the largest
  // free block can't supply it the inflate init fails, thrashes 3 SD retries, and
  // logs an error for a chapter that will build fine on open (with the loan
  // active). Gate the optional lookahead on a largest-block floor above the 32 KB
  // window so it skips cleanly rather than failing loudly. Pure optimization: a
  // skipped lookahead just means the chapter lays out when the reader opens it.
  static constexpr size_t LOOKAHEAD_MIN_MAX_ALLOC = 36 * 1024;
  // Reopening a partial does NOT immediately restart its extension build (a whole-chapter
  // re-layout from page 0 -- minutes of background CPU + SD writes on a giant spine, wasted
  // when the reader never crosses the watermark that session). Instead loop() starts it once
  // the reader is within this many pages of the watermark: at ~30s per page read and ~100-300ms
  // per page rebuilt, this margin gives the rebuild ample runway to catch up (and finalize)
  // before the reader arrives.
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  // A build's own start floor tops out at 28KB (Section.cpp PARSE_FLOOR_MAX).
  static constexpr size_t BUILD_RESTART_MIN_LARGEST = 28 * 1024;
  // Show the indexing popup when an initial build must lay out more than this many pages up front
  // (a deep resume/jump into a not-yet-built section), so it isn't a silent wait. Kept independent
  // of the small look-ahead window so ordinary landings stay popup-free.
  static constexpr int BUILD_POPUP_PAGE_THRESHOLD = 20;
  // Also show the popup when first building a spine larger than this (uncompressed bytes): its
  // whole HTML must be inflated before page 1 can lay out (the giant single-spine case), which is
  // a multi-second wait. Normal chapters are well under this and stay popup-free.
  static constexpr size_t BUILD_POPUP_BYTE_THRESHOLD = 96 * 1024;
  // Deadline backstop for the predictive gates above: if the blocking build-to-target still
  // hasn't produced the landing page this long after the build started, surface the popup
  // mid-build. Builds that finish under the deadline stay popup-free.
  static constexpr unsigned long BUILD_POPUP_DEADLINE_MS = 1000;
  // True only during render()'s blocking build-to-target phase, until the popup has been
  // drawn. Gates showBuildPopup() so a background buildSomeMore in loop() can never draw
  // over a displayed page.
  bool buildPopupPending = false;
  // While the indexing popup is on screen for the current render() pass, its layout rect
  // (width > 0) and the last progress percent painted into its bar. Both reset at the top of
  // render(); the build-to-target chunk loops advance the bar via updateIndexingProgress() as the
  // build consumes HTML. lastIndexingPct_ throttles the (full-panel FAST) e-ink refresh so the bar
  // repaints at most once every INDEXING_PROGRESS_STEP percent instead of on every chunk.
  Rect indexingPopupRect_{};
  // The popup a setting change drew before its relayout (showRelayoutPopup), handed to the next
  // render pass so the build fills its bar instead of drawing a second one.
  Rect relayoutPopupRect_{};
  int lastIndexingPct_ = -1;
  static constexpr int INDEXING_PROGRESS_STEP = 10;
  // Draw the indexing popup and arm its progress bar: records the popup rect, resets the throttle,
  // and forces the replacing page onto the HALF ghost-cleanup path. Centralizes the popup draw sites.
  void drawIndexingPopup();
  // Advance the indexing popup's progress bar from the active build's byte progress (throttled).
  // No-op when the popup isn't showing, the framebuffer is on loan, or the build has no progress yet.
  void updateIndexingProgress();
  // Draw the indexing popup mid-build (deadline backstop in render()'s build-to-target loop).
  void showBuildPopup();
  // Remap the cached relative reading position once the section's real page count is known
  // (used after a settings change re-paginates a chapter). Returns true if currentPage moved.
  // No-op while the section is still building or when the pagination is unchanged (plain resume).
  bool applyDeferredReposition();
  // The saved resume/reflow anchor is only valid until it has established the initial landing page.
  // Every deliberate navigation (page turn, percent jump, chapter select, href, progress change)
  // must drop it, or a background build finishing afterwards would snap the reader back. Callers
  // must already hold the RenderLock.
  void clearDeferredReposition();
  void rememberCurrentContentOffset();
  // A saved content offset (sync download or reflow) that still has to pick the landing page:
  // same spine, and no explicit jump overriding it.
  bool resumeOffsetPending() const;
  // True once the page holding `offset` is laid out: a later page starts past it, or the
  // section is complete.
  bool visibleOffsetLaidOut(uint32_t offset) const;
  // Lands a pending resume offset on its page once that page is laid out, consuming the
  // deferred reposition. Returns true if nextPageNumber was set.
  bool resolveResumeOffset();
  // Builds the next chapter's section cache in the background while the penultimate page of the
  // current chapter is on screen, so the forward turn into it is instant. No-op if already cached.
  // The next chapter, laid out a step per idle loop frame once the reader is within
  // LOOKAHEAD_START_PAGES of this chapter's end. render() adopts it as `section` when a turn enters
  // that chapter, so the turn waits only for the pages it shows, never the whole chapter.
  std::unique_ptr<Section> lookahead_;
  ReaderRenderSpec lookaheadSpec_{};
  // Next spine already cached, or whose lookahead failed: not started again for this section.
  int lookaheadDoneSpine_ = -1;
  static constexpr int LOOKAHEAD_START_PAGES = 5;
  void lookaheadTick();
  // Discard the lookahead build. Under the render lock (or on the render task).
  void dropLookahead();
  void logBuildHeap(const char* when, int spine, unsigned pages) const;
  bool saveProgress(int spineIndex, int currentPage, int pageCount);
  // Debounced progress save for the per-render path: writes only every PROGRESS_SAVE_PAGES[...]
  // position changes. Skips when the position is unchanged from the last write.
  void maybeSaveProgress(int spineIndex, int currentPage, int pageCount);
  // Jump to a percentage of the book (0-100), mapping it to spine and page.
  void jumpToPercent(int percent);
  int currentTocIndex() const;
  void openReaderMenu();
  // Toolbar reader menu (see Overlay above).
  bool usesToolbarMenu() const;
  void openOverlay(Overlay target);
  void closeOverlayToPage();
  void discardOverlayPage();
  void handleOverlayInput();
  void renderOverlay();
  std::string currentChapterTitle() const;
  // Text panel rows (font, size, line spacing, alignment, focus reading).
  std::string textRowName(int row) const;
  // Text panel rows: the fixed ones plus Book Language, and Vertical Text / Furigana on a CJK book.
  int textPanelRowCount() const;
  // The Text panel's rows for this book, as TextRowIds (.cpp), in display order.
  static constexpr int kTextPanelMaxRows = 10;
  int textPanelRows(uint8_t (&out)[kTextPanelMaxRows]) const;
  // What Text panel row `row` edits, or -1.
  int textRowId(int row) const;
  // Book Language / Vertical Text / Furigana changed in cjk.bin: lay the book out again.
  void applyCjkPrefsChange(bool languageChanged);
  std::string textRowValue(int row) const;
  void showTextRowPopup(int rowId);
  // The reader lays out from the PER-BOOK override, which is active for the whole
  // time a book is open (loadBook seeds it on first open). The Text panel therefore
  // reads and writes that override, not the globals -- writing a global would save
  // fine and change nothing on the page.
  void commitBookOverride(CrossPointSettings::ReaderOverride& ov);
  // Fold the render-relevant globals into this book's override, for the full
  // Text Settings screen, which edits the globals. Same field set loadBook()
  // snapshots on first open.
  void syncBookOverrideFromGlobals();
  // Persist + re-paginate + re-render under the open panel (live preview).
  void applyTextSettingLive();
  void paintOverlayPopup();
  // Persist the reader text settings, (re)load the selected SD font, and
  // re-paginate the current chapter so changes apply without re-opening the book.
  void applyReaderTextSettings();
  // More panel rows.
  // pageHasImage: pageHasViewableImage(), probed by the caller before it takes the render lock.
  void buildMoreActions(bool pageHasImage);
  std::string moreRowName(int row) const;
  std::string moreRowValue(int row) const;
  void activateMoreRow(int row);
  // Footnote follow-up for the current page: none does nothing, one navigates straight
  // through, several open EpubReaderFootnoteSelectActivity to pick a marker on the page
  // itself. reopenMenuOnCancel returns to the reader menu on Back (the menu route) rather
  // than to the page (the power-button route).
  void openFootnoteSelect(bool reopenMenuOnCancel);
  // framebufferContainsPage = true means the caller guarantees the framebuffer
  // currently shows the page at the renderer's oriented page margins. The
  // DictionaryWordSelectActivity will skip its initial clearScreen +
  // page->render in that case. Only the hold-to-lookup path can pass true;
  // the reader-menu → Lookup path must pass false because the menu has
  // overwritten the framebuffer.
  // Run SETTINGS.holdConfirmAction. Shared by the Confirm hold and the
  // Home-key hold so the two cannot drift. Returns false when the function did
  // nothing this frame (Off, or a message it already put up is still showing),
  // which tells the caller not to swallow the frame.
  bool runHoldAction();
  // Shared by the Confirm/Home hold (holdConfirmAction) and the Home key's configured
  // gestures. Returns false when the action is not one the reader owns, or when its
  // message is already showing -- the caller must then stop returning early so the
  // message's own timeout can run.
  bool runReaderAction(HomeButtonAction action);
  // phrase: the long-press menu's Look Up Phrase -- the pointed word anchors a range and the next
  // tapped word ends it and looks the phrase up.
  // select: the page hold -- word select opens in Select mode, the held word a range with drag
  // handles and an action bar (Look Up / Highlight / Bookmark / Delete).
  void openWordSelect(bool framebufferContainsPage, int pointX = -1, int pointY = -1, bool phrase = false,
                      bool select = false);
  // Hands word select the gloss cursor memory for this page, forgetting it first when the page
  // (or its layout) differs from the one it was left on.
  void attachGlossCursorMemory(DictionaryWordSelectActivity& wordSelect, int page, int pageCount,
                               bool stillBuilding = false);
  // Highlight entry point (hold-Back on button boards, the page long-press menu on touch
  // ones). If the current page already has a quote, shows a confirm dialog (existing text +
  // Delete/Add-new/Cancel) and acts on the choice; with no existing quote, launches the
  // selection directly. pointX/Y is the screen point the user pointed at, or -1 for none.
  //
  // afterDelete marks a re-entry from the dialog's own Delete: a page can carry several
  // quotes, so deleting one offers the next, and the next, until the page is clear or the
  // user picks something else. It only changes what "no quote left" means -- entering with
  // none is a request to make one, but ARRIVING at none by deleting the last is done, and
  // must not drop the user into a new selection they never asked for.
  void openHighlightSelect(int pointX = -1, int pointY = -1, bool afterDelete = false);
  // Launch word-select in HighlightRange mode; saves the returned range as a quote via
  // BookmarkStore::addQuote. Shared by the no-existing-quote path and the "Add new" choice.
  void launchHighlightWordSelect(int pointX = -1, int pointY = -1);
  // Where a highlight started: the page it is saved against.
  struct HighlightAnchor {
    uint16_t spine = 0;
    float progress = 0.0f;
    int pageCount = 0;
    int currentPage = 0;
    std::string chapterTitle;  // TOC title only, no page position
    uint32_t visibleOffset = 0;
  };
  // Saves (or carries on to the next page) the range a highlight selection returned.
  void onHighlightResult(const ActivityResult& result, const HighlightAnchor& at);
  // Select mode's Remove, or the highlights a new one merges: removes hr.editMarks. True when the
  // result was a Remove, leaving nothing to save.
  bool applySelectHighlightEdits(const HighlightRangeResult& hr);
  // The current page's saved highlights, for Select mode (SelectPageHighlight). Returns the count.
  int collectPageHighlights(SelectPageHighlight* out, int cap) const;
  int collectVerticalPageHighlights(const VerticalPage& vpage, int marginLeft, int marginTop, SelectPageHighlight* out,
                                    int cap) const;
  // A one-page highlight, as BookmarkStore::addQuote takes it.
  struct QuoteToAdd {
    uint16_t spine = 0;
    float progress = 0.0f;
    uint16_t startWord = 0;
    uint16_t endWord = 0;
    int pageCount = 0;
    std::string chapterTitle;
    std::string preview;
    int page = 0;
    uint32_t visibleOffset = 0;
  };
  void addQuoteNow(const QuoteToAdd& q);
  // The page hold: Select-mode word select on a horizontal page, the action menu on a vertical one.
  void openSelectionAt(int x, int y);
  void savePendingQuote(uint16_t endWord, int endPage, bool cutShort);
  // Saves the open highlight as far as the pages already passed (it ends on endPage's last word).
  void savePendingQuoteSoFar(int endPage);
  // Shows a short notice over the page (a mark that could not be saved, a highlight cut short).
  void showMarkNotice(const char* message);
  // The page long-press menu (touch boards): offer Look Up / Highlight for the word at
  // (x, y), plus Delete when that word is one this book already has a flashcard for. The point
  // is not resolved to a word for the first two -- the activity each choice opens does that,
  // against the page it re-renders itself -- so this cannot fail and always opens.
  void openPageActionMenu(int x, int y);
  // A double tap on a dotted (looked-up) word opens its definition. The first tap on such a word
  // is held back for kMarkDoubleTapMs and replayed if no second tap follows. True when the tap
  // this frame was taken.
  bool handleMarkDoubleTap();
  // The lookup mark under (x, y) on the current page, copied into `out`; false when none.
  bool lookupMarkAt(int x, int y, LookupMarks::Mark& out);
  bool verticalLookupMarkAt(int x, int y, LookupMarks::Mark& out);  // EpubReaderVertical.cpp
  // The current page's images, in page order. With a point (screen coordinates), hitIndex is the
  // image under it that is big enough to view, else -1.
  bool collectPageImages(std::vector<ViewerImage>& out, int hitX, int hitY, int& hitIndex);
  bool pageHasViewableImage();
  // Loads the reader-font sizes `sec`'s lines are laid out at (BookFontSizes). Under the render
  // lock. False when one could not be loaded.
  bool ensureSectionFontSizes(const Section& sec);
  // Text panel input is ignored from a setting change until the page under it is drawn again
  // (finishPageRender), so taps made during the relayout cannot hit rows of the old frame.
  // 0 = not held; a cap frees input if no redraw ever comes.
  void holdOverlayInputUntilRedrawn();
  // Puts the indexing popup up at once for a setting change that lays the book out again; under
  // the render lock. The relayout then shows on screen right away instead of looking stuck.
  void showRelayoutPopup();
  std::atomic<unsigned long> overlayInputHeldSinceMs_{0};
  static constexpr unsigned long kOverlayInputHoldMaxMs = 30000;
  // Opens the image viewer on the image under the point, or on the page's first image when no
  // point is given (x < 0). False when there is nothing there to view.
  bool openImageViewer(int x = -1, int y = -1);
  // Confirm, then delete the flashcard behind `pageActionMark_`, dropping the word's page
  // underline with it. The mark carries hashes, not text, so the card's own key is recovered by
  // streaming the deck -- see the definition for why it cannot simply be the printed word.
  // confirm false: the Delete/Remove button was held, so delete without asking.
  void promptDeleteMarkedCard(bool confirm = true);
  void deleteMarkedCard(const std::string& word, int place);
  // The card behind an underline: its deck key, and which place this page is (-1: its only one).
  bool resolveMarkedCard(const LookupMarks::Mark& mark, std::string& word, int& place);
  // For word select's Remove prompt: its title, or nullptr when no card is behind the mark
  // (nullptr mark: the held word's, pageActionMark_).
  static const char* cardRemoveTitle(void* self, const LookupMarks::Mark* mark);
  void adoptSelectedCard(const SelectionActionResult& act);
  // First paint of the page action menu, and its highlight repaints. Drawn over the page
  // without clearing; the page comes back via requestUpdate() when the menu closes.
  void paintPageActionPopup();
  void onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action);
  // Persist the current position, release the Epub/Section to free RAM for TLS, and hand off
  // to KOReaderSyncActivity. sleepWhenDone makes the sync deep-sleep the device on success
  // instead of returning to the reader (used by the "sync before sleep" flow). Caller must
  // have confirmed KOREADER_STORE.hasCredentials(). Returns false if the pre-sync progress
  // save failed (sync not launched). Shared by the reader menu and the sleep prompt.
  bool launchKoSync(bool sleepWhenDone, SyncScope scope = SyncScope::All);
  // This book's live reading odometer: persisted totalReadingSeconds plus the uncommitted
  // effective remainder of the current session (matching commitReadingTime accounting).
  uint32_t readingTotalSeconds() const;
  // Reading seconds accrued since this book's last successful sync (odometer minus the
  // last-sync marker). Shared by the sleep + open sync prompts.
  uint32_t readingSecondsSinceLastSync() const;
  // True when reading accrued since the later of the last sync and the last prompt-Skip
  // meets the SYNC_PROMPT_MINUTES[syncPromptMinutesIdx] gate. The Skip baseline defers the
  // next prompt by one full interval instead of re-firing while still over the sync gate.
  bool syncPromptThresholdReached() const;
  // Record a "Skip" of a sync prompt: stamp lastSyncPromptSkipSeconds at the current
  // odometer and persist, so the next prompt waits a full interval. Shared by both prompts.
  void recordSyncPromptSkip();
  // Show the "sync before continuing" prompt on open/wake (Sync runs KOReaderSyncActivity then
  // returns to the reader; Skip resumes reading). Called once after the first page render.
  void showOpenSyncPrompt();
  // Offers a review when this book's deck has cards ready and Later's wait has run out.
  // Returns whether the prompt was pushed.
  bool showReviewPrompt();

  // --- Inline flashcard review ("review while reading") ----------------------------
  // Configured review interval in minutes, or 0 when the feature is off.
  uint16_t inlineReviewIntervalMinutes() const;
  // Configured interval scaled by the skips taken this session, in minutes; 0 when off.
  uint16_t inlineReviewEffectiveMinutes() const;
  // Same, projected for one MORE skip -- what the next gap becomes if the user skips now.
  uint16_t inlineReviewSkippedMinutes() const;
  // Reading accrued this session past inlineReviewBaseSecs meets the effective interval.
  // Uses the same odometer as syncPromptThresholdReached(), so time inside sub-activities
  // (the review screen itself included) and idle-page excess are already excluded.
  bool inlineReviewThresholdReached() const;
  // Restart the session review clock. A skip also lengthens every later interval this
  // session; a completed review (including a partial one) keeps the current length.
  void recordInlineReview(bool skipped);
  // Called at the START of a forward page turn. Runs the gates cheapest-first and, if they all
  // pass, opens a short capped flashcard review over the page still on screen. Returns true if a
  // review was launched -- in which case the caller must ABANDON the turn: the review takes the
  // press, and the reader stays on its current page until the user presses forward again.
  bool maybeStartInlineReview();
  // Returns true if sync acted (launched, or surfaced a save error); false if it was a no-op
  // because no KOReader credentials are stored.
  bool launchKOReaderSync();
  void applyOrientation(uint8_t orientation);
  void saveOrientation() const;
  void toggleAutoPageTurn(uint8_t selectedPageTurnOption);
  void pageTurn(bool isForwardTurn);
  // Steps up to count built pages without drawing them, up to the chapter edge. Returns the
  // pages stepped.
  int skipQueuedPages(bool forward, int count);
  int currentPageIndexForQueue() const;
  // Idle-page-cap excess (seconds) for a given visible dwell. Returns 0 when the cap is Off
  // or the dwell is within PAGE_IDLE_THRESHOLD_SECONDS. Pure — used both to account on page
  // leave and to compute the live reduction for the "This session" display.
  uint32_t computeIdleExcessSecs(unsigned long dwellMs) const;
  // Adds computeIdleExcessSecs(dwellMs) to sessionIdleExcessSecs. Called when a page is
  // genuinely left (render of a new page, or onExit).
  void accountIdleExcess(unsigned long dwellMs);
  // Folds the current visible segment (millis() - pageShownAtMs) into currentPageVisibleMs and
  // clears pageShownAtMs. Called when a sub-activity opens, so the page's dwell accumulates
  // across the round-trip instead of resetting.
  void accumulateVisibleSegment();
  // Chooses the initial word-select marker band from the current page's dwell when the
  // dictMarkerDwellEnabled setting is on. Must be called BEFORE pageShownAtMs is reset for
  // the launch. Returns Middle when the feature is off, during auto page-turn, or when no
  // dwell is known; longer (idle-adjusted) dwell -> lower band.
  WordSelectNavigator::InitialMarker computeWordSelectMarker() const;
  // Freeze the current page's marker dwell across a word-select launch: stash the reading ms
  // accrued so far and arm preserveMarkerDwell_ so the return render resumes instead of resetting.
  void pauseMarkerDwell();
  // Persist the not-yet-committed reading time of this session (book + global
  // stats, dated history) if it crosses the min-session threshold and the
  // uncommitted delta is at least minDeltaSecs. Main-task only.
  void commitReadingTime(uint32_t minDeltaSecs);
  // Summary Skip: removes this session's committed reading time and restarts the session clock.
  void discardSessionTime();
  // returnMark=true drops a session "return here" bookmark (distinct icon) used when
  // jumping to another chapter, so the user can get back to where they were.
  // lightRefresh=true performs a status-bar-only windowed panel update instead of a
  // full page re-render (use for interactive same-page toggles on image/AA pages).
  // cardReturn=true tags it as the flashcard return mark (see markFlashcardReturn).
  void addBookmark(bool returnMark = false, bool lightRefresh = false, bool cardReturn = false);
  // Before a flashcard's Go to page: tag the page being left as the way back, unless an
  // earlier card jump already placed that mark. A page that already holds a bookmark keeps
  // it and gains the tag.
  void markFlashcardReturn();
  bool openFlashcardList(int cardIndex, std::string cardWord, int cardPlace = 0);
  void returnToFlashcard();
  // Runs leave() to exit the reader, first asking Cancel / Skip / Move when the book sits
  // on the end screen with a read-folder move armed. Cancel keeps the reader open.
  void leaveReader(std::function<void()> leave);
  // Shows this session's reading summary when it is worth a screen; Done runs then(), Cancel
  // returns to the book. Returns whether it was shown.
  bool showSessionSummary(std::function<void()> then, bool forSleep = false);
  bool sessionSummaryPending() const;
  // The "sync before sleep" prompt; true when it was wanted and shown.
  bool showSleepSyncPrompt();
  // True when a contents jump to (spineIndex, anchor) would actually land on a different page.
  // Mirrors the Go-to-% path's targetPercent != initialPercent test. A spine-index comparison
  // alone is not enough: nested TOCs and multi-chapter XHTML files put several entries in one
  // spine item, and re-selecting the current chapter jumps to its start from wherever you were.
  // Takes the render lock while resolving the anchor, so never call it holding one.
  bool chapterJumpLeavesPage(int spineIndex, const std::string& anchor) const;

  // Redraw only the status-bar strip and push it via a windowed sub-rectangle
  // refresh, leaving the page content (including any AA images) untouched on the
  // panel. Used for interactive bookmark toggles that must not disturb the image.
  void lightStatusBarRefresh();

  // Footnote navigation
  // `indexTerm`: the index entry the link was picked from, if any (IndexTermPage::termForLink).
  void navigateToHref(const std::string& href, bool savePosition = false, const char* indexTerm = nullptr);
  void navigateToSpineAnchor(int targetSpineIndex, std::string anchor, bool savePosition, const char* indexTerm,
                             const char* hrefForLog);
  // Moves section->currentPage from an index anchor to the first page printing the term.
  void seekIndexTerm(int anchorPage);
  // The term of currentPageLinks[linkIndex] when the current page is an index; false otherwise.
  bool indexTermForCurrentLink(size_t linkIndex, char* out, size_t cap);
  void restoreSavedPosition();
  // Persist / restore the link back-stack across sleep (<cache>/links.bin, consumed on load).
  void saveLinkStack() const;
  void loadLinkStack();
  bool renderIdleWork() override;
  // A tap on the status bar band, where "« Back" shows after following a link.
  bool isStatusBarBackTap() const;
  static constexpr int kStatusBarTapSlack = 12;  // px above the band, for a finger landing short

  // Per-book CJK state (cjk.bin) and what follows from it. Names follow matcha-reader's
  // EpubReaderActivity so its fixes map across; see EpubReaderCjk.cpp.
  CjkBookPrefs cjkPrefs;
  CjkScript bookScript_ = CjkScript::None;
  std::string effectiveLanguage_;
  void loadLanguageChoice();
  // Decide a tagless or mis-tagged book's language from its text, once per book.
  void sniffLanguageIfNeeded();
  // Recomputed where the language settles: bookScript() sits on the render path.
  void refreshBookScript();
  // First open only: switch the freshly seeded per-book font to the one set for the book's
  // language (SETTINGS.bookLangFont), when one is set and still installed.
  void applyBookLanguageFont();
  CjkScript bookScript() const { return bookScript_; }
  bool isCjkBook() const { return bookScript_ != CjkScript::None; }
  bool isJapaneseBook() const { return bookScript_ == CjkScript::Japanese; }
  bool isChineseBook() const { return cjk::isChinese(bookScript_); }
  bool useFurigana() const { return cjkPrefs.furiganaOn(); }
  // The horizontal layout spec for THIS book: the store's spec plus the per-book furigana
  // toggle, which is a cache-key field. Build every section spec through here.
  ReaderRenderSpec readerSpec(uint16_t viewportWidth, uint16_t viewportHeight) const;

  // --- Vertical text (EpubReaderVertical.cpp; names follow matcha-reader) ---
  // Drop both layouts. Every navigation that used to reset `section` goes through here.
  void resetSections() {
    section.reset();
    verticalSection.reset();
  }
  // A page is laid out in either layout.
  bool hasPage() const { return section || verticalSection; }
  // Page turns run right-to-left: an RTL script, or vertical columns (tategaki).
  bool readsRightToLeft() const;
  // Current page and best-known chapter total of whichever layout is live (nextPageNumber /
  // cachedChapterTotalPageCount when none is).
  int pageIndex() const;
  int pageTotal() const;
  // Remember the reading position (content offset + page) so the next layout lands on it.
  void rememberPositionForReflow();
  // Whether the live layout's current page holds the character at `offset`.
  bool currentPageShowsOffset(uint32_t offset) const;
  bool useVerticalText() const;
  // Whether the reader font can draw the book's script: vertical needs a CJK font.
  bool readerFontCoversScript() const;
  // readerSpec() plus the vertical-only fields.
  ReaderRenderSpec verticalSpec(uint16_t viewportWidth, uint16_t viewportHeight, int marginRight) const;
  // The vertical counterpart of render()'s horizontal path; marginRight holds the first column's ruby.
  void renderVertical(int marginRight, uint16_t viewportWidth, uint16_t viewportHeight);
  // `marks`: saved quotes and looked-up words on top (the black-and-white pass only).
  void renderVerticalPageBody(const VerticalPage& vpage, bool glyphsAlreadyWarm = false, bool imagesOnly = false,
                              bool marks = true);
  void drawVerticalMarks(const VerticalPage& vpage, int marginLeft, int marginTop);
  bool prewarmVerticalPageGlyphs(const VerticalPage& vpage);
  // The page's text per style (0-3) as the vertical prewarm loads it; empty for styles not used.
  static void verticalStyleTexts(const VerticalPage& vpage, std::string (&texts)[4]);
  // The TTF glyphs of the page the book closes on, kept in its cache for a faster first page.
  void savePageGlyphSnapshot();
  void restorePageGlyphSnapshot();
  void presentVerticalPage(const VerticalPage& vpage, bool glyphsWarm);
  static void earlyRenderVerticalPageThunk(void* ctx, const VerticalPage& page, int pageIndex);
  void earlyRenderVerticalPage(const VerticalPage& page, int pageIndex);
  // Continue a chapter build render() left running, one slice per loop() tick.
  void tickVerticalBuild();
  // After a build that lost characters on low heap: free the caches and rebuild the chapter once
  // now, at the same text position. False when the finished build needs no rebuild.
  bool rebuildVerticalAfterLostText();
  bool seekCardWordVertical();  // false: not in this spine
  bool cardSeekNextSpine(const std::string& card);
  // Lays out the rest of a vertical chapter now, behind the indexing popup. False when the build
  // failed or must restart; the caller then abandons what it was opening.
  bool finishVerticalBuildNow();
  // A word-select page scan (matcha-reader's WordSelectionScan) for whole-word selection, or null:
  // not a CJK book, no converted dictionary in /dictionaries/<language>, or too little heap.
  std::unique_ptr<WordSelectionScan> newWordScan() const;
  // Background whole-word scan of the shown page (matcha's stepLookupPrescan), so word-select
  // opens on a cached, already-merged page. PSRAM boards only. True when it did work this tick.
  bool stepLookupPrescan();
  void dropLookupPrescan();
  // Builds a missing or stale .spx sidecar for the Japanese/Chinese dictionaries while the reader
  // rests on a page (matcha's stepSpxBuild); the prescan waits for it, since a scan is slow without
  // one. True when it did work this tick.
  bool stepSpxBuild();
  std::unique_ptr<DictIndex::SpxBuilder> spxBuilder_;
  bool spxChecked_ = false;
  // Builds the missing page indexes (.oft/.cspt) of the book's dictionary and its group while the
  // reader rests, as the Prepare screen would. True when it did work this tick.
  bool stepDictIndexBuild();
  // The shared idle gate of the background dictionary work: the page is up and rested, nothing is
  // building or open over it, no button is down, and the heap has minAlloc in one block.
  bool backgroundDictWorkAllowed(uint32_t minAlloc) const;
  std::unique_ptr<DictIndexBuilder> dictIndexBuilder_;
  std::vector<std::string> dictIndexQueue_;  // dictionary base paths still to check
  bool dictIndexChecked_ = false;
  // Deleter defined beside the scan code: this header only forward-declares WordSelectionScan.
  struct PrescanDeleter {
    void operator()(WordSelectionScan* scan) const;
  };
  std::unique_ptr<WordSelectionScan, PrescanDeleter> prescan_;
  int prescanSpine_ = -1;
  int prescanPage_ = -1;
  unsigned long prescanStartMs_ = 0;
  std::string wordScanCachePath() const;
  // The next page's first characters, flattened as WordSelectionScan::initFromPage flattens a page.
  static std::string wordScanLookupTail(const Page& next);
  // The last few characters of a page, flattened like the tail: a CJK word the page end cut
  // continues on the next page, whose first word resolves whole with them.
  static std::string wordScanPageEnd(const Page& prev);
  // Word lookup on a vertical page: tokens from its cells, the page redrawn by paintVerticalPage.
  // `highlight`: pick a range to save as a quote instead of a word to look up. `select`: the
  // hold's select mode (handles and an action bar), as openSelectionAt opens on a horizontal page.
  void openVerticalWordSelect(bool framebufferContainsPage, int pointX, int pointY, bool highlight = false,
                              bool phrase = false, bool select = false);
  static void paintVerticalPageThunk(void* ctx);
  static void reloadLookupMarksThunk(void* ctx) { static_cast<EpubReaderActivity*>(ctx)->reloadLookupMarks(); }
  int failedVerticalSpineIndex = -1;
  // The page whose glyphs the font cache holds, so a redraw of it skips the prewarm.
  int prewarmedVPage_ = -1;
  // Set by the early-render hook once the reader's page is on the panel mid-build.
  bool earlyPageShown_ = false;
  // The build finished in loop(): the next render places the position against the final count.
  bool verticalBuildFinished_ = false;
  // One-shot notice that vertical text needs a font with the book's script.
  bool verticalFontNoticeShown_ = false;

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::unique_ptr<Epub> epub,
                              int initialRefreshCountdown)
      : Activity("EpubReader", renderer, mappedInput),
        epub(std::move(epub)),
        pagesUntilFullRefresh(initialRefreshCountdown) {}
  void onEnter() override;
  void onExit() override;
  // Home leaves through leaveReader, so the reading summary shows first.
  bool handleHomeGesture() override;
  void prepareForSleep() override;
  void onPause() override;
  void onResume() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  // Full CPU speed + fast loop ticks while a section build runs: at the low-power
  // frequency a giant chapter's background rebuild stretches from ~40s to many
  // minutes, so the reader exits before it can finalize and the next open restarts
  // it from page 0. Reverts to normal power behavior the moment the build finishes,
  // and while the build is heap-paused (no work is happening, so spinning at full
  // speed would only burn battery; the paused gate still retries every loop pass).
  // Shares backgroundBuildWanted() with the build tick in loop() so the two can never
  // disagree: a spine whose background build failed keeps isBuilding() true with no
  // build work, and keying only on isBuilding() would spin at full clock indefinitely.
  // It keeps yielding while a button is down: a press that starts inside a long build
  // step gets its second debounce sample ~5 ms after the step instead of after a 10 ms
  // sleep. The main loop queries this under the render lock, so the section cannot
  // change underneath it.
  bool skipLoopDelay() override {
    // A lookup prescan runs in slices too; idle pacing would stretch a sub-second scan to minutes.
    return (overlay == Overlay::None && !buildHeapPaused && backgroundBuildWanted()) ||
           (verticalSection && verticalSection->isBuilding()) || prescan_ != nullptr;
  }
  bool isReaderActivity() const override { return true; }
  bool homeKeyLeavesBook() const override { return overlay == Overlay::None && !pageActionPopup.isActive(); }
  bool hasFootnoteAction() const override { return canJumpBack() || (section && !currentPageLinks.empty()); }
  bool onManualSleepRequested() override;
  bool wantsManualSleepPrompt() const override;
  ScreenshotInfo getScreenshotInfo() const override;
  CrossPointPosition getCurrentPosition() const;
};
