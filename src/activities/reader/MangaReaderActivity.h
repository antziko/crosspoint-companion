#pragma once

#include <Epub/blocks/ImageBlock.h>
#include <MangaPanel.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "BookReadingStats.h"
#include "EndOfBookOptions.h"
#include "EpubReaderMenuActivity.h"
#include "GlossBox.h"
#include "OpenBookRecord.h"
#include "ReaderToolbarUi.h"
#include "ReadingSessionLedger.h"
#include "activities/Activity.h"
#include "components/OptionPopup.h"
#include "util/DictionaryLookupController.h"
#include "util/PageTranslationStore.h"

// Reads a converted manga volume: a .matcha file or a folder holding panels.idx. Each page shows
// whole, then (Next) its panels one by one, zoomed to fill the screen; Panels Only skips the whole
// pages. Pages and crops draw through ImageBlock, so they follow the Images settings and each
// board's picture refresh. An idle worker task decodes the next page or panel into its pixel cache
// while the reader looks at the current one.
class MangaReaderActivity final : public Activity {
 public:
  MangaReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                      std::unique_ptr<manga::MangaBook> book, int initialRefreshCountdown);
  ~MangaReaderActivity() override;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }
  bool homeKeyLeavesBook() const override { return true; }
  bool preventAutoSleep() override { return automaticPageTurnActive; }
  // A turned panel: edge swipes (light panel, Home, Back) follow the way it is held.
  int swipeOrientation() const override {
    return overlay == Overlay::None ? turnedSwipeOrientation.load(std::memory_order_relaxed) : overlayOrientation;
  }
  void onPause() override;
  void onFramebufferInvalidated() override { pageInFramebuffer = false; }
  void onResume() override;
  bool handleHomeGesture() override;
  // A sleep asks the session summary first: Save or Skip sleeps, Back keeps reading.
  bool wantsManualSleepPrompt() const override { return sessionSummaryPending(); }
  bool onManualSleepRequested() override;
  ScreenshotInfo getScreenshotInfo() const override;

 private:
  enum class ViewMode : uint8_t { FullPage, PanelZoom };

  // The drawable area in one orientation: the screen minus the bezel insets.
  struct Frame {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
  };
  struct Geom {
    bool rotated = false;
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
  };
  struct CropDims {
    int16_t w = 0;  // 0 = not probed yet, -1 = missing or unreadable
    int16_t h = 0;
  };
  // What the pixel cache name depends on, as the last render set it (ImageBlock::stemCachePath).
  struct CacheMode {
    bool oneBit = false;
    bool blueNoise = true;
    int toneGammaX100 = 100;
  };

  struct PrefetchJob {
    bool isPanel = false;
    bool isFirstPanel = false;
    int panelIdx = -1;
    uint32_t gen = 0;
    std::string imgPath;
    std::string cachePath;
    Frame base;
    Frame turned;
    bool rotatePanels = true;
    CacheMode mode;
  };
  struct PrefetchResult {
    bool pending = false;
    bool completed = false;
    bool dimsValid = false;
    CropDims dims;
  };

  std::string bookPath;
  std::unique_ptr<manga::MangaBook> book;
  // The volume's file name inside a series folder (MangaSeries.h), else the book's title.
  std::string displayTitle;
  // The series this volume belongs to: 0 for none.
  uint32_t seriesKey = 0;

  uint32_t currentPage = 0;
  int currentPanel = -1;
  ViewMode viewMode = ViewMode::FullPage;
  // What a step shows, per volume (progress.bin byte 6): each page whole then its panels, the
  // panels alone, or whole pages alone. A conversion without whole pages always shows panels.
  static constexpr uint8_t kPagesAndPanels = 0;
  static constexpr uint8_t kPanelsOnly = 1;
  static constexpr uint8_t kPageOnly = 2;
  uint8_t panelView = kPagesAndPanels;
  bool panelsOnly() const { return panelView == kPanelsOnly; }
  bool pageOnly() const { return panelView == kPageOnly && currentPageHasImage; }
  StrId panelViewLabel() const;
  // Which turn handles a turned view draws (drawSwipeHandle), per volume.
  static constexpr uint8_t kHintBoth = 0, kHintNextOnly = 1, kHintBackOnly = 2, kHintOff = 3;
  uint8_t swipeHintMode = kHintBoth;
  StrId swipeHintLabel() const;
  bool panelPrefetchArmed = false;
  // Opened on the end-of-book page: the book stays Finished while the last page shows.
  bool openedFinished = false;
  int pagesUntilFullRefresh = 0;

  // Per page, from loadCurrentPagePanels(); swapped under RenderLock.
  std::vector<manga::Panel> panels;
  std::vector<CropDims> panelDims;
  bool pageHasPanelCrops = false;
  int firstPanelWithCrop = -1;
  bool currentPageHasImage = false;
  bool currentPageBwOnly = false;  // a 1-bit BMP page: one B/W wave, no gray
  bool panelCropIsBmp = false;
  bool panelsBwOnly = false;
  bool panelCropsInSubdir = false;
  bool bookHasPanelCrops = false;
  uint32_t pageGeneration = 0;

  Frame baseFrame;
  Frame turnedFrame;

  // Render task: whether the frame on screen is turned 90 degrees (touch reads it under a Try lock).
  bool displayedRotated = false;
  // The turned frame's orientation while displayedRotated, else -1; read by the main loop unlocked.
  std::atomic<int8_t> turnedSwipeOrientation{-1};
  void setDisplayedRotated(bool rotated);
  std::unique_ptr<ImageBlock> block;
  std::string blockKey;
  // What drawThunk paints: set by the render task before each draw.
  struct DrawSpec {
    bool bmp = false;
    std::string path;
    Geom g;
    Frame frame;
    // The reader's top and bottom bars, drawn upright whatever the picture's turn.
    GfxRenderer::Orientation barOrientation = GfxRenderer::Portrait;
    char panelInfo[16] = {};  // "3/5" in panel zoom, empty on a whole page
    uint32_t page = 0;        // 1-based
    uint32_t pageCount = 0;
    bool bookmarked = false;
    std::string chapterTitle;
    std::string bookTitle;
    std::string autoTurn;
    int8_t swipeHint = -1;       // the next-view swipe in the upright frame (0 up), for drawSwipeHandle
    uint8_t translatedMark = 0;  // ReaderStatusBarContent::translatedMark for the view
    bool backLabel = false;      // "« Back" leads the bottom bar while a jump can be returned from
  } drawSpec;

  // Deferred gray in panel zoom: B/W first, the gray planes after a dwell.
  std::atomic<bool> panelGrayPending{false};
  std::atomic<bool> panelGrayUpgrade{false};
  unsigned long fullPageRenderedMs = 0;
  unsigned long panelRenderedMs = 0;
  std::atomic<bool> nextPagePrefetched{true};
  std::atomic<bool> firstPanelPrefetched{true};
  std::atomic<bool> nextPanelPrefetched{true};

  // Prefetch worker. The loop task posts one job at a time and applies its result; the worker never
  // takes RenderLock and gives up as soon as a render starts.
  TaskHandle_t prefetchTaskHandle = nullptr;
  std::atomic<bool> prefetchBusy{false};
  std::atomic<bool> prefetchExitRequested{false};
  std::atomic<bool> prefetchTaskExited{false};
  mutable std::atomic<bool> prefetchCancelled{false};
  std::atomic<bool> renderActive{false};
  PrefetchJob prefetchJob;
  PrefetchResult prefetchResult;
  std::atomic<bool> cacheModeKnown{false};
  CacheMode cacheMode;

  bool automaticPageTurnActive = false;
  uint8_t autoTurnOption = 0;  // PAGE_TURN_RATES index; 0 = off

  // Toolbar reader menu (Reader Menu Style: Toolbar, touch boards), over the page on screen:
  // scrub by page, and Contents / View / Bookmarks / More, as in EPUB.
  enum class Overlay : uint8_t { None, Toolbar, Contents, View, More };
  enum ViewRow : uint8_t {
    kViewPanelsOnly,
    kViewSwipeHint,
    kViewRotatePanels,
    kViewReverse,
    kViewTranslation,
    kViewNight,
    kViewLight,
    kViewDictCards
  };
  static constexpr int kMaxViewRows = 8;
  Overlay overlay = Overlay::None;
  // Opened over a turned view: the toolbar is drawn and touched in that view's orientation
  // (-1 = the renderer's). Fixed while it stays open, so a scrub never changes frame mid-drag.
  int overlayOrientation = -1;
  std::unique_ptr<ReaderToolbarUi> toolbarUi;  // ~1 KB, only while the toolbar is open
  OptionPopup overlayPopup;
  bool overlayPageStored = false;  // the clean page parked by storeBwBuffer, for panel -> toolbar steps
  int focusedTool = 0;
  int panelIndex = 0;
  bool panelCursorShown = false;
  bool panelHoldJumped = false;
  uint8_t viewRows[kMaxViewRows] = {};
  int viewRowCount = 0;
  std::vector<EpubReaderMenuActivity::MenuItem> moreItems;
  bool usesToolbarMenu() const;
  void openOverlay(Overlay target);
  void closeOverlay();
  void discardOverlayPage();
  void renderOverlay();
  void paintOverlayPopup();
  void handleOverlayInput();
  void activateOverlayRow();
  void activateMoreRow(int row);
  void buildViewRows();
  int currentTocIndex() const;
  void applyMenuOrientation(uint8_t orientation);
  unsigned long lastPageTurnTime = 0;
  unsigned long pageTurnDuration = 0;

  // Bookmarks, sorted; kept in the book's cache folder. Each is page << 8 | (panel + 1), and
  // panel 0 marks the whole page.
  std::vector<uint32_t> bookmarks;
  static uint32_t bookmarkKey(uint32_t page, int panel) {
    return page << 8 | static_cast<uint32_t>(panel >= 0 && panel < 254 ? panel + 1 : 0);
  }
  bool viewBookmarked(uint32_t page, int panel) const;

  // Flashcard words on the view, underlined as EPUB's are (Underline Lookups): a card whose place
  // is this page, found in the view's text. Built on the render task when the view changes or a
  // sub-screen returns (the deck may have changed); hold reads them under RenderLock.
  struct CardMark {
    uint16_t glyph = 0;  // flat glyph index, as holdTarget gives
    uint16_t len = 0;
    std::string word;     // the card's key
    std::string excerpt;  // the place's sentence: picks the place to remove
  };
  std::vector<CardMark> cardMarks;
  // A card's Go to page frames its word on the view it opens, as the EPUB reader frames it,
  // until another view is drawn. landingPanel is the opened view's panel once drawn (-2 before).
  std::string landingCard;
  uint32_t landingPage = UINT32_MAX;
  int landingPanel = -2;
  uint32_t cardMarksPage = UINT32_MAX;
  int cardMarksPanel = -2;
  std::atomic<bool> cardMarksStale{true};
  void refreshCardMarks(uint32_t page, int panel);
  void layoutCardUnderlines();
  void drawCardUnderlines() const;
  void drawSwipeHandle() const;
  void drawLandingFrame() const;
  int cardMarkAt(int glyph) const;
  // Hold on a card word: Look Up, or Delete the card (its place on this page when it has others).
  void selectCardWord(int mark, int glyph);

  // Jump marks, as EPUB's: every jump (contents, %, bookmark, card, scrub) leaves the view it came
  // from, oldest first. Back returns to the newest until SETTINGS.jumpBackPages page turns; the
  // toolbar shows them all as flags. Kept in the cache across a restart, consumed on open.
  struct JumpMark {
    uint32_t page = 0;
    int16_t panel = -1;
    uint16_t permille = 0;  // its flag on the toolbar's track
  };
  static constexpr int MAX_JUMP_MARKS = 5;
  JumpMark jumpMarks[MAX_JUMP_MARKS] = {};
  int jumpMarkCount = 0;
  int turnsSinceJump = 0;
  bool jumpBackArmed = false;
  bool returnedToMark = false;     // settling after a return clears the other marks
  bool overlayJumpMarked = false;  // a toolbar session's scrubs and steps leave one mark
  bool canJumpBack() const { return jumpMarkCount > 0 && jumpBackArmed; }
  uint16_t pagePermille(uint32_t page) const;
  void pushJumpMark();
  void dropJumpMarksAt(uint32_t page, int panel);
  // Leaves a mark on this view, then goes to page (and panel).
  void jumpTo(uint32_t page, int panel = -1);
  void jumpBack();
  void jumpToMark(int recent);
  void clearJumpMarks();
  void goToMark(const JumpMark& mark);
  void notePageTurn();
  void saveJumpMarks() const;
  void loadJumpMarks();
  bool statusBarBackTap() const;
  static void removeBookmarkFromList(void* ctx, uint32_t key);
  bool showBookmarkMessage = false;
  bool bookmarkRemoved = false;
  unsigned long bookmarkMessageTime = 0;
  bool pendingScreenshot = false;
  bool ignoreNextConfirmRelease = false;
  bool ignoreBackUntilRelease = false;

  // Flashcards, as in EPUB: the review prompt once the first view is up, and the inline review
  // that takes a forward turn once the session's reading passes the interval.
  bool reviewPromptArmed = false;
  bool askReviewGraded = false;
  uint32_t inlineReviewBaseSecs = 0;  // readingSecs() at the last review (or session start)
  uint16_t inlineReviewSkips = 0;     // each skip stretches the interval for the session
  static constexpr uint16_t INLINE_REVIEW_MAX_MULTIPLIER = 6;
  bool showInlineReviewMessage = false;
  unsigned long inlineReviewMessageTime = 0;
  char inlineReviewMessage[64] = {};

  std::unique_ptr<EndOfBookOptions> endOfBookOptions;
  std::atomic<bool> endOfBookOptionsReady{false};
  OpenBookRecord openBookRecord;

  // Book state
  // Reading time, as the EPUB reader counts it: sub-screen time excluded, committed in
  // checkpoints of at least a minute once past the Minimum Session setting.
  static constexpr uint32_t STATS_CHECKPOINT_MIN_SECS = 60;
  BookReadingStats readingStats;
  ReadingSessionLedger sessionLedger;
  // The series' summed stats (MangaSeriesStats), loaded or built on first need.
  BookReadingStats seriesStats;
  std::string seriesCache;
  bool seriesReady = false;
  bool seriesVolumeNoted = false;
  void ensureSeriesStats();
  unsigned long sessionStartMs = 0UL;
  unsigned long sessionPauseStartMs = 0UL;
  uint32_t sessionCommittedSecs = 0;
  // Page Idle Cap: seconds left out for views held past the idle threshold, and the view being timed.
  uint32_t sessionIdleExcessSecs = 0;
  unsigned long viewShownMs = 0UL;
  uint32_t dwellPage = UINT32_MAX;
  int dwellPanel = -1;
  int summaryStartBp = -1;
  uint16_t summaryPages = 0;
  bool summaryShown = false;
  void trackViewDwell();
  uint32_t readingSecs() const;
  bool showReviewPrompt();
  uint16_t inlineReviewMinutes(uint16_t extraSkips) const;
  void recordInlineReview(bool skipped);
  bool maybeStartInlineReview();
  void commitReadingTime(uint32_t minDeltaSecs);
  void discardSessionTime();
  int progressBasisPoints() const;
  // Runs `leave` after the session summary when one is due (Back to the book cancels both).
  void leaveReader(void (*leave)(MangaReaderActivity*));
  bool sessionSummaryPending() const;
  bool showSessionSummary(void (*then)(MangaReaderActivity*), bool forSleep = false);
  bool handleBackKey();

  // --- Word lookup in speech bubbles --------------------------------------------------------
  // The page-image region the frame on screen shows, so a point on the glass maps back onto the
  // text boxes panels.idx measures in page pixels. Render task writes; read under the lock.
  struct HoldMap {
    bool valid = false;
    int dx = 0, dy = 0, dw = 0, dh = 0;  // drawn rect
    int sx = 0, sy = 0, sw = 0, sh = 0;  // page-image region it shows
  };
  HoldMap displayedMap;
  // One word the scan found: its first character (line breaks not counted) and length.
  struct SelectWord {
    uint16_t glyph;
    uint8_t len;
    bool grammar = false;  // a grammar stop: its entry comes from the grammar dictionary
  };
  // The page cell a character is set in; block -1 = no geometry (a v2 volume).
  struct GlyphCell {
    int16_t block = -1;
    int16_t line = -1;
    uint16_t x = 0, y = 0, w = 0, h = 0;
  };
  struct OutlineBox {
    int16_t x, y, w, h;
  };
  // A card word's dotted line in screen pixels.
  struct CardLine {
    int16_t x, y, w, h;
  };
  std::vector<CardLine> cardUnderlines;  // for the view drawn
  std::vector<OutlineBox> landingBoxes;  // the landed card word's frame, for the view drawn
  // Word selection on the page: an XOR outline around one word, stepped with the page keys;
  // Confirm looks it up. Main task writes under RenderLock; render() reads.
  bool wordSelect = false;
  std::vector<uint32_t> selectCps;  // the view's characters, one per cell
  std::vector<SelectWord> selectWords;
  std::vector<GlyphCell> selectCells;
  std::vector<std::string> selectBlockText;  // each bubble's text, for the card excerpt
  int selectCursor = 0;
  // A phrase: the words from selectAnchor to selectCursor (-1 = one word). A button hold on
  // Confirm or a screen hold anchors it; steps grow it.
  int selectAnchor = -1;
  bool phraseTapRanging = false;  // no gloss box: the next tapped word ends the phrase and looks it up
  bool confirmRangeHeld = false;  // the Confirm hold that anchored: its release does nothing
  // A grammar stop's lookup runs on the grammar dictionary; the session's is put back after.
  bool lookupGrammar = false;
  bool grammarDictApplied = false;
  std::string lookupSessionDict;
  bool lookupSessionPromo = false;
  uint32_t selectPage = 0;
  int selectPanel = -1;
  bool selectionIsCurrent() const { return wordSelect && selectPage == currentPage && selectPanel == currentPanel; }
  // The boxes inverted into the framebuffer now, and whether it holds the page render under them.
  std::vector<OutlineBox> drawnOutline;
  bool pageInFramebuffer = false;
  // The view the framebuffer's page render shows (panel -1 = the whole page).
  uint32_t framebufferPage = UINT32_MAX;
  int framebufferPanel = -1;
  bool outlineOnlyUpdate = false;
  bool shownAbsoluteGray = false;  // the panel shows a 4-gray image paint (render task)
  bool selectionOneBit = false;    // the view was drawn 1-bit for selecting in place of 4-gray
  std::unique_ptr<DictionaryLookupController> lookup;
  // The outlined word's dictionary entry in a box (Inline Gloss), open while selecting. Placed at
  // the bottom or top of the frame, clear of the word; a move repaints the page.
  std::unique_ptr<GlossBox> gloss;
  int glossGeomKey = 0;
  static constexpr unsigned long kPhraseHoldMs = 600;  // EPUB's Confirm hold into a phrase
  static constexpr int kMaxGlossRangeChars = 8;        // the gloss box's CJK phrase cap, as in EPUB

  std::vector<const manga::TextBlock*> viewTextBlocks() const;
  // Every character of the blocks with the page cell it is set in (a line's length split evenly
  // into its cells), in the order hold and select index them. False when no line has geometry.
  bool buildViewCells(const std::vector<const manga::TextBlock*>& blocks, std::string& text, std::vector<uint32_t>& cps,
                      std::vector<GlyphCell>& cells, std::vector<std::string>& blockText, bool withInk = true) const;
  // Vertical lines' cell bounds measured from the ink drawn on screen, so a character's cell is
  // where it is printed rather than an even share of an OCR box. Render task writes (drawView,
  // B/W pass); read under the lock. Per view line (blocks in viewTextBlocks order): the offset of
  // its cells+1 page-y bounds in inkBounds, or kNoInk.
  static constexpr uint16_t kNoInk = UINT16_MAX;
  std::vector<uint16_t> inkLineAt;
  std::vector<uint16_t> inkBounds;
  // Per view line, where its lettering's ink starts on the side a card's line is drawn: the left
  // edge (page x) of a vertical column, the bottom (page y) of a horizontal line; kNoInk unmeasured.
  std::vector<uint16_t> inkEdgeAt;
  struct InkKey {
    uint32_t page = UINT32_MAX;
    int panel = -2;
    int dx = 0, dy = 0, dw = 0, dh = 0;
    bool operator==(const InkKey& o) const {
      return page == o.page && panel == o.panel && dx == o.dx && dy == o.dy && dw == o.dw && dh == o.dh;
    }
  };
  InkKey inkKey;
  InkKey currentInkKey() const;
  // Measures the view's lines in the framebuffer just drawn; true when the bounds changed.
  bool measureViewInk();
  // View line `flatLine`'s measured page-y cell bounds (cells+1 of them), or null when it has none
  // for the view on screen. `cells` > 0 must match the measured count; it is set to that count.
  const uint16_t* inkBoundsFor(size_t flatLine, int& cells) const;
  // A hold at (x, y) in the drawn frame: the view character under it. False away from any line.
  bool holdTarget(int x, int y, int& glyph) const;
  // Builds the view's words and cells and enters selection on the word holding `glyph` (or the
  // first word); false when the view has no line geometry or no dictionary words.
  bool enterWordSelect(int glyph);
  void exitWordSelect(bool inPlace);
  // swipe: the touch swipe read in the frame on screen (None without the gloss box).
  bool handleWordSelectInput(MappedInputManager::SwipeDir swipe);
  // Past the view's first or last word: the previous or next view, on its last or first word.
  void stepWordSelectView(int dir);
  void lookUpSelectedWord();
  bool handleLookupEvents();
  void applyBookDictLanguage() const;
  void drawWordOutline();
  void outlineBoxes(int lo, int hi, std::vector<OutlineBox>& out) const;
  void selectionSpan(int& lo, int& hi) const;
  int wordAtGlyph(int glyph) const;
  // Characters in the words [lo, hi]; cjk when every letter is CJK.
  int spanChars(int lo, int hi, bool& cjk) const;
  void anchorRangeAt(int glyph);
  void handleWordSelectTap(int glyph);
  int glossFrame() const;
  static void preLookupTrampoline(void* ctx, const std::string& cleanedWord);
  void applyLookupDict();
  void restoreLookupDict();
  void invertBoxes(const std::vector<OutlineBox>& boxes) const;
  bool updateOutlineInPlace();
  std::string selectedWordText() const;
  void openGlossInto(std::unique_ptr<GlossBox>& out) const;
  // Reads the entry for the outlined word (once per word) and places the box, in the frame the
  // renderer is drawing now.
  void peekGloss();
  int placeGloss(int h, int selTop, int selBottom) const;
  void drawGlossBox();

  uint32_t pageCount() const { return book ? book->getPageCount() : 0; }
  bool atEndOfBook() const { return currentPage >= pageCount(); }
  void commitOpenBook();
  void dropCachesIfSourceChanged() const;
  void writeCacheLabel() const;
  void captureFrames();
  // The picture frames, upright and turned, inside the viewable area less the reader bars.
  void computeFrames(Frame& base, Frame& turned) const;
  // The picture's distance from the viewable top and bottom edges: each shown bar plus the screen margin.
  void barReserves(int& top, int& bottom) const;
  void fillBarSpec(uint32_t page, int panel);
  void drawReaderBars();
  void loadCurrentPagePanels();
  std::string panelCropPathExt(uint32_t page, int panelIdx, const char* ext) const;
  std::string panelCropPath(int panelIdx) const;
  static std::string pageThumbImage(void* ctx, uint32_t page);
  std::string pageCacheStem(uint32_t page) const;
  std::string panelCacheStem(uint32_t page, int panelIdx) const;
  int findPanelWithCrop(int start, int step) const;

  // Navigation
  void nextPanel();
  void prevPanel();
  void nextPage(bool keepPanelMode = false);
  void prevPage(bool keepPanelMode = false);
  void goToPage(uint32_t page, int panel = -1);
  void toggleAutoPageTurn(uint8_t option);
  bool handleEndOfBookInput();
  void idleWork();

  // Geometry: pure math, shared by the render and the worker.
  static Geom fitFullPage(int imgW, int imgH, const Frame& base, const Frame& turned);
  static Geom fitPanel(int imgW, int imgH, const Frame& base, const Frame& turned, bool rotatePanels);

  // Rendering (render task)
  void renderFullPage();
  void renderPanelZoom();
  // Draws the current drawSpec and presents it with this board's picture refresh.
  void presentView(bool monochrome, bool deferGray, bool grayOnly);
  static void drawThunk(void* ctx);
  void drawView();
  void ensureBlock(const std::string& key, const std::string& stem, const Geom& g);

  // Prefetch
  void prefetchNextPageCache();
  void prefetchPanelCache(int panelIdx);
  void postPrefetchJob(PrefetchJob&& job);
  void applyPrefetchResult();
  static void prefetchTaskTrampoline(void* param);
  void prefetchTaskLoop();
  static bool prefetchShouldCancel(const void* self);
  void workerWarm();

  // Menu and its screens
  void launchMenu();
  // Confirm / a middle tap: the toolbar on touch boards set to it, else the list menu.
  void openMenu();
  void onMenuAction(int action);
  std::string viewText(bool translation) const;
  // Saved translations (<volume>.translations.md, as EPUB's): the page is the entry's spine and
  // its panels the range, a panel [k, k+1) and the whole page [0, panel count).
  PageTranslationStore xlat;
  PageTranslationAnchor translationAnchor() const;
  // The view's saved-translation mark: 0 none, 1 part, 2 whole, 3 an incomplete entry.
  uint8_t translationCoverage() const;
  // Shows the view's translation: a saved one, else the converter's, else a new one (saved).
  // forceLive skips both (Translate again).
  void openTranslation(bool forceLive);
  static bool canTranslateLive();
  void openPageList(bool toc);
  void openFlashcardList();
  void toggleBookmark();
  void loadBookmarks();
  void saveBookmarks() const;

  void saveProgress() const;
  void loadProgress();
};
