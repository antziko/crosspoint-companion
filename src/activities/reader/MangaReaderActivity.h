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
#include "OpenBookRecord.h"
#include "ReadingSessionLedger.h"
#include "activities/Activity.h"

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
  void onPause() override;
  void onResume() override;
  bool handleHomeGesture() override;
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

  uint32_t currentPage = 0;
  int currentPanel = -1;
  ViewMode viewMode = ViewMode::FullPage;
  bool panelsOnlyMode = false;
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
  std::unique_ptr<ImageBlock> block;
  std::string blockKey;
  // What drawThunk paints: set by the render task before each draw.
  struct DrawSpec {
    bool bmp = false;
    std::string path;
    Geom g;
    Frame frame;
    char status[48] = {};
    bool panelHint = false;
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
  unsigned long lastPageTurnTime = 0;
  unsigned long pageTurnDuration = 0;

  // Page bookmarks, sorted; kept in the book's cache folder.
  std::vector<uint32_t> bookmarks;
  bool showBookmarkMessage = false;
  bool bookmarkRemoved = false;
  unsigned long bookmarkMessageTime = 0;
  bool pendingScreenshot = false;
  bool ignoreNextConfirmRelease = false;

  std::unique_ptr<EndOfBookOptions> endOfBookOptions;
  std::atomic<bool> endOfBookOptionsReady{false};
  OpenBookRecord openBookRecord;

  // Book state
  // Reading time, as the EPUB reader counts it: sub-screen time excluded, committed in
  // checkpoints of at least a minute once past the Minimum Session setting.
  static constexpr uint32_t STATS_CHECKPOINT_MIN_SECS = 60;
  BookReadingStats readingStats;
  ReadingSessionLedger sessionLedger;
  unsigned long sessionStartMs = 0UL;
  unsigned long sessionPauseStartMs = 0UL;
  uint32_t sessionCommittedSecs = 0;
  int summaryStartBp = -1;
  uint16_t summaryPages = 0;
  bool summaryShown = false;
  void commitReadingTime(uint32_t minDeltaSecs);
  void discardSessionTime();
  int progressBasisPoints() const;
  // Runs `leave` after the session summary when one is due (Back to the book cancels both).
  void leaveReader(void (*leave)(MangaReaderActivity*));
  bool showSessionSummary(void (*then)(MangaReaderActivity*));
  bool handleBackKey();

  uint32_t pageCount() const { return book ? book->getPageCount() : 0; }
  bool atEndOfBook() const { return currentPage >= pageCount(); }
  void commitOpenBook();
  void dropCachesIfSourceChanged() const;
  void captureFrames();
  void loadCurrentPagePanels();
  std::string panelCropPathExt(uint32_t page, int panelIdx, const char* ext) const;
  std::string panelCropPath(int panelIdx) const;
  std::string pageCacheStem(uint32_t page) const;
  std::string panelCacheStem(uint32_t page, int panelIdx) const;
  int findPanelWithCrop(int start, int step) const;

  // Navigation
  void nextPanel();
  void prevPanel();
  void nextPage(bool keepPanelMode = false);
  void prevPage(bool keepPanelMode = false);
  void goToPage(uint32_t page);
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
  void onMenuAction(int action);
  std::string viewText(bool translation) const;
  void openPageList(bool toc);
  void toggleBookmark();
  void loadBookmarks();
  void saveBookmarks() const;

  void saveProgress() const;
  void loadProgress();
};
