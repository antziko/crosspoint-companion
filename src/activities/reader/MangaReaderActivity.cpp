#include "MangaReaderActivity.h"

#include <BitmapHelpers.h>
#include <Epub/converters/BmpToFramebufferConverter.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "EpubReaderMenuActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderTranslationActivity.h"
#include "MangaPageListActivity.h"
#include "MappedInputManager.h"
#include "ProgressFile.h"
#include "ReaderUtils.h"
#include "ReadingSummaryActivity.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ScreenshotUtil.h"
#include "util/SessionTally.h"

namespace {

constexpr int PAGE_TURN_RATES[] = {1, 1, 3, 6, 12};
constexpr uint32_t SKIP_PAGE_COUNT = 10;
// Idle time on a view before the worker warms what comes next; shorter for the first panel, the
// likeliest next step from a whole page.
constexpr unsigned long PREFETCH_DWELL_MS = 400;
constexpr unsigned long FIRST_PANEL_PREFETCH_DWELL_MS = 150;
// Largest free block a background decode needs; below it the page decodes on demand only.
constexpr uint32_t PREFETCH_HEAP_FLOOR = 60000;
constexpr uint32_t PREFETCH_TASK_STACK = 8192;
constexpr const char* PANEL_CROP_SUBDIR = "panels";
constexpr const char* BOOKMARKS_FILE = "/pagemarks.bin";
constexpr const char* SOURCE_SIZE_FILE = "/source.size";

uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

void writeU32(uint8_t* p, const uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
  p[3] = (v >> 24) & 0xFF;
}

// The pixel caches (page_*, p*_*) and thumbnails a replaced volume must not reuse.
bool isDerivedCacheFile(const char* name) {
  if (strncmp(name, "page_", 5) == 0 || strncmp(name, "thumb_", 6) == 0) return true;
  return name[0] == 'p' && name[1] >= '0' && name[1] <= '9';
}

}  // namespace

MangaReaderActivity::MangaReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                                         std::unique_ptr<manga::MangaBook> book, const int initialRefreshCountdown)
    : Activity("MangaReader", renderer, mappedInput),
      bookPath(std::move(bookPath)),
      book(std::move(book)),
      pagesUntilFullRefresh(initialRefreshCountdown) {}

MangaReaderActivity::~MangaReaderActivity() = default;

void MangaReaderActivity::onEnter() {
  Activity::onEnter();
  if (!book) return;
  ignoreNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  Storage.mkdir(book->getCachePath().c_str());
  dropCachesIfSourceChanged();

  {
    std::string subdir = book->getFolder();
    if (subdir.empty() || subdir.back() != '/') subdir += '/';
    subdir += PANEL_CROP_SUBDIR;
    panelCropsInSubdir = Storage.exists(subdir.c_str());
  }
  bookHasPanelCrops = book->hasPanelCropCapability();

  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  captureFrames();
  loadProgress();
  loadBookmarks();

  readingStats = BookReadingStats::load(book->getCachePath());
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  sessionCommittedSecs = 0;
  sessionLedger.reset();
  SessionTally::get().reset();
  summaryStartBp = progressBasisPoints();
  summaryPages = 0;
  summaryShown = false;

  if (!APP_STATE.openEpubPath.empty()) {
    APP_STATE.openEpubPath.clear();
    APP_STATE.saveToFile();
  }

  // The worker's stack must not push a foreground decode below its floor; without it every view
  // decodes on demand.
  constexpr uint32_t startupFloor = PREFETCH_HEAP_FLOOR + PREFETCH_TASK_STACK + 8 * 1024;
  if (ESP.getFreeHeap() < startupFloor) {
    SdDebugLog::log("MANGA", "prefetch off: free=%u", static_cast<unsigned>(ESP.getFreeHeap()));
  } else if (xTaskCreate(&prefetchTaskTrampoline, "MangaPrefetch", PREFETCH_TASK_STACK, this, 1, &prefetchTaskHandle) !=
             pdPASS) {
    prefetchTaskHandle = nullptr;
    LOG_ERR("MANGA", "Failed to create prefetch worker");
  }

  loadCurrentPagePanels();
  requestUpdate();
}

void MangaReaderActivity::onExit() {
  // Join the worker before anything it reads goes away. It never takes RenderLock, so waiting here
  // (with the lock possibly held by the caller) cannot deadlock; the exit flag cancels its decode
  // within one block.
  if (prefetchTaskHandle) {
    prefetchExitRequested = true;
    xTaskNotifyGive(prefetchTaskHandle);
    while (!prefetchTaskExited) vTaskDelay(1);
    prefetchTaskHandle = nullptr;
  }
  setPixelToneGamma(100);
  Activity::onExit();
  if (book && sessionStartMs > 0) {
    if (sessionPauseStartMs > 0) onResume();
    commitReadingTime(0);
    sessionStartMs = 0UL;
  }
  saveProgress();
  block.reset();
  ImageBlock::releaseRenderCache();
  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();
  panels.clear();
  book.reset();
}

void MangaReaderActivity::commitOpenBook() {
  if (!book || !openBookRecord.shouldCommit()) return;
  APP_STATE.openEpubPath = bookPath;
  APP_STATE.saveToFile();
  RECENT_BOOKS.addBook(bookPath, book->getTitle(), book->getAuthor(), book->getThumbBmpPath());
}

// A volume converted again under the same name: its page and panel caches belong to the old
// pictures. Progress and bookmarks stay.
void MangaReaderActivity::dropCachesIfSourceChanged() const {
  std::string sourcePath = bookPath;
  if (!FsHelpers::hasMatchaExtension(bookPath)) {
    if (sourcePath.back() != '/') sourcePath += '/';
    sourcePath += "panels.idx";
  }
  uint32_t size = 0;
  {
    HalFile source;
    if (!Storage.openFileForRead("MANGA", sourcePath, source)) return;
    size = static_cast<uint32_t>(source.size());
  }
  const std::string cachePath = book->getCachePath();
  const std::string stampPath = cachePath + SOURCE_SIZE_FILE;
  uint32_t stamped = 0;
  bool hasStamp = false;
  {
    HalFile stamp;
    uint8_t data[4];
    if (Storage.exists(stampPath.c_str()) && Storage.openFileForRead("MANGA", stampPath, stamp) &&
        stamp.read(data, sizeof(data)) == sizeof(data)) {
      stamped = readU32(data);
      hasStamp = true;
    }
  }
  if (hasStamp && stamped == size) return;
  if (hasStamp) {
    std::vector<std::string> stale;
    stale.reserve(64);
    {
      HalFile dir = Storage.open(cachePath.c_str());
      if (dir && dir.isDirectory()) {
        for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
          char name[96];
          if (entry.isDirectory() || entry.getName(name, sizeof(name)) == 0) continue;
          if (isDerivedCacheFile(name)) stale.emplace_back(name);
        }
      }
    }
    for (const auto& name : stale) Storage.remove((cachePath + "/" + name).c_str());
    SdDebugLog::log("MANGA", "source changed %u -> %u, dropped %u caches", static_cast<unsigned>(stamped),
                    static_cast<unsigned>(size), static_cast<unsigned>(stale.size()));
  }
  uint8_t data[4];
  writeU32(data, size);
  HalFile out;
  if (Storage.openFileForWrite("MANGA", stampPath, out)) out.write(data, sizeof(data));
}

void MangaReaderActivity::captureFrames() {
  RenderLock lock(*this);
  const auto base = renderer.getOrientation();
  const auto frameFor = [this](const GfxRenderer::Orientation o) {
    renderer.setOrientation(o);
    int top = 0, right = 0, bottom = 0, left = 0;
    renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
    return Frame{left, top, std::max(1, renderer.getScreenWidth() - left - right),
                 std::max(1, renderer.getScreenHeight() - top - bottom)};
  };
  turnedFrame = frameFor(static_cast<GfxRenderer::Orientation>((base + 3) % 4));
  baseFrame = frameFor(base);
}

std::string MangaReaderActivity::panelCropPathExt(const uint32_t page, const int panelIdx, const char* ext) const {
  char cropName[48];
  snprintf(cropName, sizeof(cropName), "p%u_%d%s", static_cast<unsigned>(page), panelIdx, ext);
  std::string path = book->getFolder();
  if (path.empty() || path.back() != '/') path += '/';
  if (panelCropsInSubdir) {
    path += PANEL_CROP_SUBDIR;
    path += '/';
  }
  path += cropName;
  return path;
}

std::string MangaReaderActivity::panelCropPath(const int panelIdx) const {
  return panelCropPathExt(currentPage, panelIdx, panelCropIsBmp ? ".bmp" : ".jpg");
}

std::string MangaReaderActivity::pageCacheStem(const uint32_t page) const {
  return book->getCachePath() + "/page_" + std::to_string(page);
}

std::string MangaReaderActivity::panelCacheStem(const uint32_t page, const int panelIdx) const {
  return book->getCachePath() + "/p" + std::to_string(page) + "_" + std::to_string(panelIdx);
}

void MangaReaderActivity::loadCurrentPagePanels() {
  // SD work into locals first; the render task sees only the locked swap below.
  std::vector<manga::Panel> loaded;
  if (book && currentPage < book->getPageCount()) book->loadPagePanels(currentPage, loaded);

  // Which panels have a crop file (a cover or splash page has none), its format (uniform per
  // book), and whether BMP crops are 1-bit.
  bool hasCrops = false;
  bool cropsBmp = false;
  bool panelsBw = false;
  int firstCrop = -1;
  CropDims firstDims;
  for (size_t i = 0; i < loaded.size(); i++) {
    const std::string bmp = panelCropPathExt(currentPage, static_cast<int>(i), ".bmp");
    if (Storage.exists(bmp.c_str())) {
      hasCrops = true;
      cropsBmp = true;
      firstCrop = static_cast<int>(i);
      BmpToFramebufferConverter::Metadata metadata;
      if (BmpToFramebufferConverter::getMetadataStatic(bmp, metadata)) {
        panelsBw = metadata.monochrome;
        firstDims = {metadata.dimensions.width, metadata.dimensions.height};
      }
      break;
    }
    if (Storage.exists(panelCropPathExt(currentPage, static_cast<int>(i), ".jpg").c_str())) {
      hasCrops = true;
      firstCrop = static_cast<int>(i);
      break;
    }
  }
  bool bwOnly = false;
  bool hasPageImage = false;
  if (book && currentPage < book->getPageCount()) {
    const std::string pageImg = book->getPageImagePath(currentPage);
    hasPageImage = !pageImg.empty();
    if (FsHelpers::hasBmpExtension(pageImg)) {
      BmpToFramebufferConverter::Metadata metadata;
      if (BmpToFramebufferConverter::getMetadataStatic(pageImg, metadata)) bwOnly = metadata.monochrome;
    }
  }
  const bool armFirst = panelPrefetchArmed && hasCrops;
  {
    RenderLock lock(*this);
    pageGeneration++;
    panels = std::move(loaded);
    pageHasPanelCrops = hasCrops;
    firstPanelWithCrop = firstCrop;
    currentPageHasImage = hasPageImage;
    currentPageBwOnly = bwOnly;
    panelCropIsBmp = cropsBmp;
    panelsBwOnly = panelsBw;
    panelDims.assign(panels.size(), {});
    if (firstCrop >= 0 && firstDims.w > 0 && firstDims.h > 0) panelDims[firstCrop] = firstDims;
    firstPanelPrefetched = !armFirst;
    nextPanelPrefetched = true;
    // A conversion without whole pages, or Panels Only: start on the first crop.
    if ((!currentPageHasImage || panelsOnlyMode) && firstPanelWithCrop >= 0) {
      if (currentPanel < 0 || currentPanel >= static_cast<int>(panels.size())) currentPanel = firstPanelWithCrop;
      viewMode = ViewMode::PanelZoom;
    }
    if (currentPanel >= static_cast<int>(panels.size())) {
      currentPanel = -1;
      viewMode = ViewMode::FullPage;
    }
  }
}

int MangaReaderActivity::findPanelWithCrop(const int start, const int step) const {
  if (step == 0 || panels.empty()) return -1;
  for (int i = start; i >= 0 && i < static_cast<int>(panels.size()); i += step) {
    if (Storage.exists(panelCropPath(i).c_str())) return i;
  }
  return -1;
}

void MangaReaderActivity::nextPanel() {
  panelGrayPending = false;
  panelGrayUpgrade = false;
  if (panels.empty()) {
    nextPage();
    return;
  }
  if (currentPanel < 0) {
    currentPanel = firstPanelWithCrop;
    viewMode = ViewMode::PanelZoom;
    requestUpdate();
    return;
  }
  if (currentPanel < static_cast<int>(panels.size()) - 1) {
    currentPanel++;
    requestUpdate();
    return;
  }
  // Normal mode shows each page whole before its panels; Panels Only stays in panels.
  nextPage(panelsOnlyMode || !currentPageHasImage);
}

void MangaReaderActivity::prevPanel() {
  panelGrayPending = false;
  panelGrayUpgrade = false;
  if (currentPanel > firstPanelWithCrop) {
    currentPanel--;
    requestUpdate();
  } else if (!panelsOnlyMode && currentPageHasImage) {
    currentPanel = -1;
    viewMode = ViewMode::FullPage;
    requestUpdate();
  } else {
    prevPage(true);
  }
}

void MangaReaderActivity::nextPage(const bool keepPanelMode) {
  if (!book) return;
  if (currentPage + 1 < book->getPageCount()) {
    currentPage++;
    if (summaryPages < UINT16_MAX) ++summaryPages;
    commitReadingTime(STATS_CHECKPOINT_MIN_SECS);
    currentPanel = -1;
    viewMode = ViewMode::FullPage;
    loadCurrentPagePanels();
    if ((keepPanelMode || panelsOnlyMode) && pageHasPanelCrops) {
      currentPanel = firstPanelWithCrop;
      viewMode = ViewMode::PanelZoom;
    }
  } else if (currentPage < book->getPageCount()) {
    currentPage = book->getPageCount();
    currentPanel = -1;
    viewMode = ViewMode::FullPage;
    automaticPageTurnActive = false;
  }
  requestUpdate();
}

void MangaReaderActivity::prevPage(const bool keepPanelMode) {
  if (!book || currentPage == 0) return;
  currentPage--;
  currentPanel = -1;
  viewMode = ViewMode::FullPage;
  loadCurrentPagePanels();
  if ((keepPanelMode || panelsOnlyMode) && pageHasPanelCrops) {
    const int lastCrop = findPanelWithCrop(static_cast<int>(panels.size()) - 1, -1);
    if (lastCrop >= 0) {
      currentPanel = lastCrop;
      viewMode = ViewMode::PanelZoom;
    }
  }
  requestUpdate();
}

void MangaReaderActivity::goToPage(const uint32_t page) {
  currentPage = std::min(page, pageCount() > 0 ? pageCount() - 1 : 0);
  currentPanel = -1;
  viewMode = ViewMode::FullPage;
  openedFinished = false;
  loadCurrentPagePanels();
  requestUpdate();
}

void MangaReaderActivity::toggleAutoPageTurn(const uint8_t option) {
  if (option == 0 || option >= std::size(PAGE_TURN_RATES)) {
    automaticPageTurnActive = false;
    return;
  }
  lastPageTurnTime = millis();
  pageTurnDuration = (1UL * 60 * 1000) / PAGE_TURN_RATES[option];
  automaticPageTurnActive = true;
}

bool MangaReaderActivity::handleEndOfBookInput() {
  const bool atEnd = atEndOfBook();
  if (!atEnd && endOfBookOptionsReady.load(std::memory_order_acquire)) {
    RenderLock lock(*this);
    endOfBookOptionsReady.store(false, std::memory_order_release);
    endOfBookOptions.reset();
  }
  if (!atEnd || !endOfBookOptionsReady.load(std::memory_order_acquire) || !endOfBookOptions->menuActive()) {
    return false;
  }
  std::string openPath;
  switch (endOfBookOptions->handleMenuInput(mappedInput, &openPath)) {
    case EndOfBookOptions::Action::OpenBook:
      activityManager.goToReader(openPath);
      return true;
    case EndOfBookOptions::Action::GoHome:
      leaveReader([](MangaReaderActivity* self) { self->onGoHome(); });
      return true;
    case EndOfBookOptions::Action::LastPage:
      goToPage(pageCount() > 0 ? pageCount() - 1 : 0);
      return true;
    case EndOfBookOptions::Action::Redraw:
      requestUpdate();
      return true;
    case EndOfBookOptions::Action::None:
      break;
  }
  return false;
}

void MangaReaderActivity::loop() {
  commitOpenBook();
  if (!book) return;
  applyPrefetchResult();

  // Touch resolves in the frame actually on screen: a page drawn turned 90 degrees has its outer
  // thirds on other edges. Under a Try lock, since the render task turns the renderer while it
  // draws; on a miss this tick reads in the base orientation.
  ReaderUtils::TouchPageTurn touch{};
  bool touchMenu = false;
  {
    RenderLock touchLock(RenderLock::Mode::Try);
    const bool rotateTouch = touchLock.ownsLock() && displayedRotated;
    const auto baseOrientation = renderer.getOrientation();
    if (rotateTouch) renderer.setOrientation(static_cast<GfxRenderer::Orientation>((baseOrientation + 3) % 4));
    touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, SETTINGS.reversePageTurn != 0);
    touchMenu = ReaderUtils::isTouchMenuGesture(renderer, mappedInput);
    if (rotateTouch) renderer.setOrientation(baseOrientation);
  }

  if (handleEndOfBookInput()) return;

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    requestUpdate();
  }

  if (automaticPageTurnActive) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back) || touchMenu) {
      automaticPageTurnActive = false;
      requestUpdate();
      return;
    }
    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }
    if (millis() - lastPageTurnTime >= pageTurnDuration) {
      if (viewMode == ViewMode::PanelZoom) {
        nextPanel();
      } else {
        nextPage();
      }
      lastPageTurnTime = millis();
    }
    return;
  }

  if (ignoreNextConfirmRelease) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) ignoreNextConfirmRelease = false;
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || touchMenu) {
    launchMenu();
    return;
  }

  // Back from a panel goes to its whole page; otherwise the usual reader Back.
  if (viewMode == ViewMode::PanelZoom && currentPageHasImage && !panelsOnlyMode &&
      mappedInput.wasReleased(MappedInputManager::Button::Back) && !mappedInput.wasBackGesture() &&
      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS) {
    panelGrayPending = false;
    panelGrayUpgrade = false;
    currentPanel = -1;
    viewMode = ViewMode::FullPage;
    requestUpdate();
    return;
  }
  if (handleBackKey()) return;

  auto [prevTriggered, nextTriggered, fromTilt, fromSide] = ReaderUtils::detectPageTurn(mappedInput);
  (void)fromSide;
  // Reverse Manga Page Turn: forward keys go back, for right-to-left reading. Touch already
  // follows the setting (detectTouchPageTurn's rtlBook).
  if (SETTINGS.reversePageTurn) std::swap(prevTriggered, nextTriggered);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    idleWork();
    return;
  }

  if (atEndOfBook()) {
    if (endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions->menuActive()) return;
    if (nextTriggered) {
      leaveReader([](MangaReaderActivity* self) { self->onGoHome(); });
    } else {
      goToPage(pageCount() > 0 ? pageCount() - 1 : 0);
    }
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool skipPages =
      !fromTilt && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP && heldMs >= ReaderUtils::SKIP_HOLD_MS;
  if (skipPages) {
    if (prevTriggered) {
      goToPage(currentPage >= SKIP_PAGE_COUNT ? currentPage - SKIP_PAGE_COUNT : 0);
    } else if (currentPage + SKIP_PAGE_COUNT < pageCount()) {
      goToPage(currentPage + SKIP_PAGE_COUNT);
    } else {
      currentPage = pageCount();
      currentPanel = -1;
      viewMode = ViewMode::FullPage;
      requestUpdate();
    }
    return;
  }

  openedFinished = false;
  if (viewMode == ViewMode::PanelZoom) {
    if (nextTriggered) {
      nextPanel();
    } else {
      prevPanel();
    }
    return;
  }
  if (nextTriggered) {
    // Into the page's panels when it has crops; a cover or splash page turns straight on.
    if (pageHasPanelCrops) {
      panelGrayPending = false;
      panelGrayUpgrade = false;
      currentPanel = firstPanelWithCrop;
      viewMode = ViewMode::PanelZoom;
      requestUpdate();
    } else {
      nextPage();
    }
  } else {
    prevPage();
  }
}

// Idle tick: upgrade a B/W panel to gray, or warm the view most likely next.
void MangaReaderActivity::idleWork() {
  if (atEndOfBook()) return;
  if (viewMode == ViewMode::FullPage) {
    const unsigned long dwell = millis() - fullPageRenderedMs;
    if (pageHasPanelCrops && !firstPanelPrefetched && dwell > FIRST_PANEL_PREFETCH_DWELL_MS) {
      prefetchPanelCache(firstPanelWithCrop);
    } else if (!nextPagePrefetched && dwell > PREFETCH_DWELL_MS) {
      prefetchNextPageCache();
    }
    return;
  }
  if (millis() - panelRenderedMs <= PREFETCH_DWELL_MS) return;
  if (panelGrayPending) {
    panelGrayPending = false;
    panelGrayUpgrade = true;
    requestUpdate();
  } else if (!nextPanelPrefetched) {
    prefetchPanelCache(currentPanel + 1);
  }
}

// ---- Geometry ----

MangaReaderActivity::Geom MangaReaderActivity::fitFullPage(const int imgW, const int imgH, const Frame& base,
                                                           const Frame& turned) {
  Geom g;
  // A page whose shape is across the screen's turns 90 degrees to fill it.
  g.rotated = (base.height > base.width) == (imgW > imgH);
  const Frame& f = g.rotated ? turned : base;
  g.w = imgW;
  g.h = imgH;
  if (imgW > f.width || imgH > f.height) {
    // The size from the aspect ratio first, then centre: the decoder fits the same way, so the
    // pixel cache it writes matches this box exactly.
    const float ratio = static_cast<float>(imgW) / static_cast<float>(imgH);
    const float frameRatio = static_cast<float>(f.width) / static_cast<float>(f.height);
    if (ratio > frameRatio) {
      g.w = f.width;
      g.h = std::min(f.height, static_cast<int>(f.width / ratio + 0.5f));
    } else {
      g.h = f.height;
      g.w = std::min(f.width, static_cast<int>(f.height * ratio + 0.5f));
    }
  }
  g.w = std::max(1, g.w);
  g.h = std::max(1, g.h);
  g.x = f.left + (f.width - g.w) / 2;
  g.y = f.top + (f.height - g.h) / 2;
  return g;
}

MangaReaderActivity::Geom MangaReaderActivity::fitPanel(const int imgW, const int imgH, const Frame& base,
                                                        const Frame& turned, const bool rotatePanels) {
  Geom g;
  g.rotated = rotatePanels && (base.height > base.width) == (imgW > imgH);
  const Frame& f = g.rotated ? turned : base;
  // Crops are enlarged to fill the frame as far as their shape allows.
  const float scale =
      std::min(static_cast<float>(f.width) / static_cast<float>(imgW), static_cast<float>(f.height) / imgH);
  g.w = std::clamp(static_cast<int>(imgW * scale + 0.5f), 1, f.width);
  g.h = std::clamp(static_cast<int>(imgH * scale + 0.5f), 1, f.height);
  g.x = f.left + (f.width - g.w) / 2;
  g.y = f.top + (f.height - g.h) / 2;
  return g;
}

// ---- Rendering ----

void MangaReaderActivity::render(RenderLock&&) {
  if (!book) return;
  renderActive = true;
  struct RenderActiveReset {
    std::atomic<bool>& flag;
    ~RenderActiveReset() { flag = false; }
  } renderActiveReset{renderActive};

  if (atEndOfBook()) {
    displayedRotated = false;
    if (!endOfBookOptions) {
      endOfBookOptions = makeUniqueNoThrow<EndOfBookOptions>(renderer);
      if (!endOfBookOptions) LOG_ERR("MANGA", "OOM: EndOfBookOptions");
    }
    renderer.clearScreen();
    if (endOfBookOptions) {
      endOfBookOptions->loadOnce(bookPath);
      endOfBookOptionsReady.store(true, std::memory_order_release);
      endOfBookOptions->render(renderer, mappedInput);
    }
    renderer.displayBuffer();
    openBookRecord.markPageRendered();
    saveProgress();
    return;
  }

  {
    const ReaderUtils::ReaderRefreshScope readerRefresh;
    const auto baseOrientation = renderer.getOrientation();
    if (viewMode == ViewMode::PanelZoom) {
      renderPanelZoom();
    } else {
      renderFullPage();
    }
    renderer.setOrientation(baseOrientation);
    ImageBlock::releaseRenderCache();
  }

  openBookRecord.markPageRendered();
  saveProgress();

  if (pendingScreenshot) {
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }
  if (showBookmarkMessage) GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
}

void MangaReaderActivity::ensureBlock(const std::string& key, const std::string& stem, const Geom& g) {
  if (block && blockKey == key) return;
  block.reset();
  blockKey.clear();
  block =
      makeUniqueNoThrow<ImageBlock>(drawSpec.path, std::string(), static_cast<int16_t>(g.w), static_cast<int16_t>(g.h));
  if (!block) {
    LOG_ERR("MANGA", "OOM: ImageBlock");
    return;
  }
  block->setCacheStem(stem);
  block->setWhitenPaper(true);
  blockKey = key;
}

void MangaReaderActivity::renderFullPage() {
  const uint32_t page = currentPage;
  displayedRotated = false;
  const std::string imgPath = book->getPageImagePath(page);
  ImageDimensions dims{static_cast<int16_t>(book->getPageImgWidth(page)),
                       static_cast<int16_t>(book->getPageImgHeight(page))};
  const bool bmp = FsHelpers::hasBmpExtension(imgPath);
  if (!imgPath.empty() && (dims.width <= 0 || dims.height <= 0)) {
    bool ok = false;
    if (bmp) {
      ok = BmpToFramebufferConverter::getDimensionsStatic(imgPath, dims);
    } else if (const ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imgPath)) {
      ok = decoder->getDimensions(imgPath, dims);
    }
    if (!ok) dims = {0, 0};
  }
  if (imgPath.empty() || dims.width <= 0 || dims.height <= 0) {
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, renderer.getScreenHeight() / 2, tr(STR_PAGE_LOAD_ERROR), true);
    renderer.displayBuffer();
    return;
  }

  const Geom g = fitFullPage(dims.width, dims.height, baseFrame, turnedFrame);
  if (g.rotated) {
    renderer.setOrientation(static_cast<GfxRenderer::Orientation>((renderer.getOrientation() + 3) % 4));
  }
  displayedRotated = g.rotated;
  drawSpec.bmp = bmp;
  drawSpec.path = imgPath;
  drawSpec.g = g;
  drawSpec.frame = g.rotated ? turnedFrame : baseFrame;
  drawSpec.panelHint = false;
  snprintf(drawSpec.status, sizeof(drawSpec.status), "%u/%u", static_cast<unsigned>(page + 1),
           static_cast<unsigned>(book->getPageCount()));
  if (!bmp) ensureBlock("page" + std::to_string(page), pageCacheStem(page), g);

  presentView(currentPageBwOnly, /*deferGray=*/false, /*grayOnly=*/false);
  nextPagePrefetched = false;
  fullPageRenderedMs = millis();
}

void MangaReaderActivity::renderPanelZoom() {
  const bool grayUpgrade = panelGrayUpgrade.exchange(false);
  panelGrayPending = false;
  displayedRotated = false;
  const int panel = currentPanel;
  if (panel < 0 || panel >= static_cast<int>(panels.size()) || panelDims[panel].w < 0) {
    renderFullPage();
    return;
  }
  const std::string cropPath = panelCropPath(panel);
  if (panelDims[panel].w == 0) {
    ImageDimensions dims{0, 0};
    bool ok = false;
    if (panelCropIsBmp) {
      ok = BmpToFramebufferConverter::getDimensionsStatic(cropPath, dims);
    } else if (const ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(cropPath)) {
      ok = decoder->getDimensions(cropPath, dims);
    }
    if (!ok || dims.width <= 0 || dims.height <= 0) {
      panelDims[panel] = {-1, -1};
      renderFullPage();
      return;
    }
    panelDims[panel] = {dims.width, dims.height};
  }
  panelPrefetchArmed = true;

  const Geom g =
      fitPanel(panelDims[panel].w, panelDims[panel].h, baseFrame, turnedFrame, SETTINGS.rotateMangaPanels != 0);
  if (g.rotated) {
    renderer.setOrientation(static_cast<GfxRenderer::Orientation>((renderer.getOrientation() + 3) % 4));
  }
  displayedRotated = g.rotated;
  drawSpec.bmp = panelCropIsBmp;
  drawSpec.path = cropPath;
  drawSpec.g = g;
  drawSpec.frame = g.rotated ? turnedFrame : baseFrame;
  drawSpec.panelHint = true;
  snprintf(drawSpec.status, sizeof(drawSpec.status), "%d/%d  %u/%u", panel + 1, static_cast<int>(panels.size()),
           static_cast<unsigned>(currentPage + 1), static_cast<unsigned>(book->getPageCount()));
  if (!panelCropIsBmp) {
    ensureBlock("p" + std::to_string(currentPage) + "_" + std::to_string(panel) + "@" + std::to_string(g.w) + "x" +
                    std::to_string(g.h),
                panelCacheStem(currentPage, panel), g);
  }

  presentView(panelsBwOnly, /*deferGray=*/true, grayUpgrade);
  if (!grayUpgrade) {
    panelRenderedMs = millis();
    nextPanelPrefetched = currentPanel + 1 >= static_cast<int>(panels.size());
  }
}

void MangaReaderActivity::drawThunk(void* ctx) { static_cast<MangaReaderActivity*>(ctx)->drawView(); }

void MangaReaderActivity::drawView() {
  const Geom& g = drawSpec.g;
  if (drawSpec.bmp) {
    RenderConfig config;
    config.x = g.x;
    config.y = g.y;
    config.maxWidth = g.w;
    config.maxHeight = g.h;
    config.allowUpscale = drawSpec.panelHint;
    BmpToFramebufferConverter converter;
    converter.decodeToFramebuffer(drawSpec.path, renderer, config);
  } else if (block) {
    block->render(renderer, g.x, g.y);
  }

  // Page (and panel) number in the frame's bottom-right corner, on a white plate.
  const Frame& f = drawSpec.frame;
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int statusW = renderer.getTextWidth(SMALL_FONT_ID, drawSpec.status);
  const int statusX = f.left + f.width - statusW - 4;
  const int statusY = f.top + f.height - lineH - 2;
  renderer.fillRect(statusX - 2, statusY - 1, statusW + 4, lineH + 2, false);
  renderer.drawText(SMALL_FONT_ID, statusX, statusY, drawSpec.status, true);
  if (drawSpec.panelHint) {
    const char* hint = tr(STR_PANELS_MODE_HINT);
    renderer.fillRect(f.left + 2, statusY - 1, renderer.getTextWidth(SMALL_FONT_ID, hint) + 4, lineH + 2, false);
    renderer.drawText(SMALL_FONT_ID, f.left + 4, statusY, hint, true);
  }
}

void MangaReaderActivity::presentView(const bool monochrome, const bool deferGray, const bool grayOnly) {
  // The reader's image settings, as book pictures use them.
  renderer.setImageDitherMode(SETTINGS.imageDither);
  renderer.setImageToneGamma(static_cast<uint8_t>(SETTINGS.imageToneGammaX100()));
  const uint8_t aaMode = SETTINGS.getReaderTextAntiAliasing();
  const bool bwImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW;
  const bool absolute = !monochrome && ReaderUtils::absoluteGrayImagePage(renderer, /*hasLargeImage=*/true);
  const bool oneBit =
      !absolute && (ReaderUtils::oneBitImagePanel(renderer) || aaMode == CrossPointSettings::TEXT_AA_OFF || bwImages);
  renderer.setOneBitImages(oneBit);
  cacheMode = CacheMode{oneBit, renderer.imageDitherBlueNoise(), renderer.imageToneGamma()};
  cacheModeKnown.store(true, std::memory_order_release);

  renderer.clearScreen();
  drawView();

  if (absolute) {
    // The panel's 4-gray image waveform: full planes carry the whole screen.
    const bool painted = renderer.displayGrayscaleBase(renderer.imageGrayMode());
    if (painted) {
      for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        renderer.clearScreen(0xFF);
        renderer.setRenderMode(plane);
        drawView();
        if (plane == GfxRenderer::GRAYSCALE_LSB) {
          renderer.copyGrayscaleLsbBuffers();
        } else {
          renderer.copyGrayscaleMsbBuffers();
        }
      }
      renderer.displayGrayBuffer();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.clearScreen();
      drawView();
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    return;
  }
  if (monochrome || oneBit) {
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
    return;
  }
  if (grayOnly) {
    // The B/W panel is already on the panel; add only its gray.
    ReaderUtils::paintGrayPlanes(renderer, &MangaReaderActivity::drawThunk, this);
    return;
  }
  if (deferGray) {
    // Panel steps show B/W at once; the gray follows after a dwell (idleWork).
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
    panelGrayPending = true;
    return;
  }
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, false, /*grayscaleFollows=*/true);
  ReaderUtils::paintGrayPlanes(renderer, &MangaReaderActivity::drawThunk, this);
}

// ---- Prefetch ----

void MangaReaderActivity::prefetchNextPageCache() {
  if (RenderLock::peek()) return;
  const uint32_t upcoming = currentPage + 1;
  const std::string imgPath = upcoming < pageCount() ? book->getPageImagePath(upcoming) : std::string();
  // BMP pages keep no pixel cache, and decode quickly anyway.
  if (imgPath.empty() || FsHelpers::hasBmpExtension(imgPath) || !cacheModeKnown.load(std::memory_order_acquire)) {
    nextPagePrefetched = true;
    return;
  }
  PrefetchJob job;
  job.gen = pageGeneration;
  job.imgPath = imgPath;
  job.cachePath = ImageBlock::stemCachePath(pageCacheStem(upcoming), cacheMode.oneBit, cacheMode.blueNoise,
                                            cacheMode.toneGammaX100);
  postPrefetchJob(std::move(job));
}

void MangaReaderActivity::prefetchPanelCache(const int panelIdx) {
  if (RenderLock::peek()) return;
  std::atomic<bool>& doneFlag = viewMode == ViewMode::FullPage ? firstPanelPrefetched : nextPanelPrefetched;
  if (panelIdx < 0 || panelIdx >= static_cast<int>(panels.size()) || panelCropIsBmp ||
      !cacheModeKnown.load(std::memory_order_acquire)) {
    doneFlag = true;
    return;
  }
  PrefetchJob job;
  job.isPanel = true;
  job.isFirstPanel = viewMode == ViewMode::FullPage;
  job.panelIdx = panelIdx;
  job.gen = pageGeneration;
  job.imgPath = panelCropPath(panelIdx);
  job.cachePath = ImageBlock::stemCachePath(panelCacheStem(currentPage, panelIdx), cacheMode.oneBit,
                                            cacheMode.blueNoise, cacheMode.toneGammaX100);
  postPrefetchJob(std::move(job));
}

void MangaReaderActivity::postPrefetchJob(PrefetchJob&& job) {
  // One slot: a job still running or a result not yet applied keeps it; the dwell retries later.
  if (!prefetchTaskHandle || prefetchBusy || prefetchResult.pending) return;
  prefetchJob = std::move(job);
  prefetchJob.base = baseFrame;
  prefetchJob.turned = turnedFrame;
  prefetchJob.rotatePanels = SETTINGS.rotateMangaPanels != 0;
  prefetchJob.mode = cacheMode;
  prefetchResult = PrefetchResult{};
  prefetchBusy = true;
  xTaskNotifyGive(prefetchTaskHandle);
}

void MangaReaderActivity::applyPrefetchResult() {
  if (prefetchBusy || !prefetchResult.pending) return;
  const bool genOk = prefetchJob.gen == pageGeneration;
  if (prefetchResult.dimsValid && genOk) {
    // Never block input on a render: apply on a later tick instead.
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) return;
    if (prefetchJob.panelIdx >= 0 && prefetchJob.panelIdx < static_cast<int>(panelDims.size())) {
      panelDims[prefetchJob.panelIdx] = prefetchResult.dims;
    }
  }
  if (prefetchResult.completed && genOk) {
    std::atomic<bool>& doneFlag = prefetchJob.isPanel
                                      ? (prefetchJob.isFirstPanel ? firstPanelPrefetched : nextPanelPrefetched)
                                      : nextPagePrefetched;
    doneFlag = true;
  }
  prefetchResult.pending = false;
}

void MangaReaderActivity::prefetchTaskTrampoline(void* param) {
  static_cast<MangaReaderActivity*>(param)->prefetchTaskLoop();
}

void MangaReaderActivity::prefetchTaskLoop() {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (prefetchExitRequested) break;
    if (!prefetchBusy) continue;
    workerWarm();
    prefetchBusy = false;  // last: the loop task now owns job and result
  }
  prefetchTaskExited = true;
  vTaskDelete(nullptr);
}

bool MangaReaderActivity::prefetchShouldCancel(const void* selfPtr) {
  const auto* self = static_cast<const MangaReaderActivity*>(selfPtr);
  if (!self->prefetchExitRequested && !self->renderActive) return false;
  self->prefetchCancelled = true;
  return true;
}

void MangaReaderActivity::workerWarm() {
  prefetchCancelled = false;
  prefetchResult.pending = true;
  if (prefetchShouldCancel(this)) return;
  const PrefetchJob& job = prefetchJob;

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(job.imgPath);
  const bool cached = Storage.exists(job.cachePath.c_str());
  if (cached && !job.isPanel) {
    prefetchResult.completed = true;
    return;
  }
  if (job.isPanel && !cached && !Storage.exists(job.imgPath.c_str())) {
    prefetchResult.dims = {-1, -1};
    prefetchResult.dimsValid = true;
    prefetchResult.completed = true;
    return;
  }
  if (!decoder) {
    prefetchResult.completed = true;
    return;
  }
  ImageDimensions dims{0, 0};
  const bool dimsOk = decoder->getDimensions(job.imgPath, dims) && dims.width > 0 && dims.height > 0;
  if (job.isPanel) {
    prefetchResult.dims = dimsOk ? CropDims{dims.width, dims.height} : CropDims{-1, -1};
    prefetchResult.dimsValid = true;
  }
  if (cached || !dimsOk || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < PREFETCH_HEAP_FLOOR) {
    prefetchResult.completed = true;
    return;
  }

  const Geom g = job.isPanel ? fitPanel(dims.width, dims.height, job.base, job.turned, job.rotatePanels)
                             : fitFullPage(dims.width, dims.height, job.base, job.turned);
  // The same settings ImageBlock::render decodes with, so the render finds this file.
  RenderConfig config;
  config.x = g.x;
  config.y = g.y;
  config.maxWidth = g.w;
  config.maxHeight = g.h;
  config.useGrayscale = true;
  config.useDithering = true;
  config.oneBitDither = job.mode.oneBit;
  config.ditherBlueNoise = job.mode.blueNoise;
  config.useExactDimensions = true;
  config.whitenPaper = true;
  config.cacheOnly = true;
  config.shouldCancel = &prefetchShouldCancel;
  config.cancelCtx = this;
  // Decoded into a private file and published by rename: a render that cached the same view first
  // wins, and the rename then fails cleanly.
  const std::string tmpPath = job.cachePath + ".tmp";
  config.cachePath = tmpPath;
  // A render cancels this decode before it decodes anything itself, so the tone never changes
  // under either.
  setPixelToneGamma(job.mode.toneGammaX100);
  if (decoder->decodeToFramebuffer(job.imgPath, renderer, config)) {
    if (!Storage.rename(tmpPath.c_str(), job.cachePath.c_str())) {
      if (!Storage.exists(job.cachePath.c_str()))
        LOG_ERR("MANGA", "Prefetch publish failed: %s", job.cachePath.c_str());
      Storage.remove(tmpPath.c_str());
    }
    prefetchResult.completed = true;
  } else if (!prefetchCancelled) {
    prefetchResult.completed = true;  // a real failure: the render decodes on demand
  }
}

// ---- Menu ----

std::string MangaReaderActivity::viewText(const bool translation) const {
  std::string out;
  const auto append = [&out](const std::string& text) {
    if (text.empty()) return;
    if (!out.empty()) out += '\n';
    out += text;
  };
  const bool onPanel =
      viewMode == ViewMode::PanelZoom && currentPanel >= 0 && currentPanel < static_cast<int>(panels.size());
  for (int i = 0; i < static_cast<int>(panels.size()); i++) {
    if (onPanel && i != currentPanel) continue;
    if (translation) {
      append(panels[i].translation);
    } else {
      for (const auto& tb : panels[i].textBlocks) append(tb.text);
    }
  }
  return out;
}

void MangaReaderActivity::launchMenu() {
  const int total = static_cast<int>(pageCount());
  const int page = static_cast<int>(std::min(currentPage, pageCount() > 0 ? pageCount() - 1 : 0)) + 1;
  const int percent = total > 0 ? page * 100 / total : 0;
  auto items = EpubReaderMenuActivity::buildMangaItems(book->hasToc(), bookHasPanelCrops, !viewText(true).empty());
  startActivityForResultNoThrow<EpubReaderMenuActivity>(
      [this](const ActivityResult& result) {
        const auto* menu = std::get_if<MenuResult>(&result.data);
        if (!menu) {
          requestUpdate();
          return;
        }
        if (SETTINGS.orientation != menu->orientation) {
          SETTINGS.orientation = menu->orientation;
          SETTINGS.saveToFile();
          ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
          captureFrames();
          RenderLock lock(*this);
          block.reset();
          blockKey.clear();
        }
        if (!result.isCancelled) {
          if (menu->action == static_cast<int>(EpubReaderMenuActivity::MenuAction::AUTO_PAGE_TURN)) {
            toggleAutoPageTurn(menu->pageTurnOption);
          } else {
            onMenuAction(menu->action);
            return;
          }
        }
        requestUpdate();
      },
      renderer, mappedInput, book->getTitle(), page, total, percent, static_cast<uint8_t>(SETTINGS.orientation),
      std::move(items), panelsOnlyMode);
}

void MangaReaderActivity::onMenuAction(const int action) {
  using MenuAction = EpubReaderMenuActivity::MenuAction;
  switch (static_cast<MenuAction>(action)) {
    case MenuAction::SELECT_CHAPTER:
      openPageList(true);
      return;
    case MenuAction::VIEW_BOOKMARKS:
      openPageList(false);
      return;
    case MenuAction::BOOKMARK_TOGGLE:
      toggleBookmark();
      break;
    case MenuAction::GO_TO_PERCENT: {
      const int total = static_cast<int>(pageCount());
      const int initial = total > 0 ? static_cast<int>(currentPage) * 100 / total : 0;
      startActivityForResultNoThrow<EpubReaderPercentSelectionActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              if (const auto* pct = std::get_if<PercentResult>(&result.data)) {
                goToPage(
                    static_cast<uint32_t>(static_cast<uint64_t>(pageCount()) * std::clamp(pct->percent, 0, 100) / 100));
              }
            }
            requestUpdate();
          },
          renderer, mappedInput, initial);
      return;
    }
    case MenuAction::TOGGLE_PANELS_ONLY:
      panelsOnlyMode = !panelsOnlyMode;
      if (panelsOnlyMode && pageHasPanelCrops) {
        currentPanel = firstPanelWithCrop;
        viewMode = ViewMode::PanelZoom;
      } else if (!panelsOnlyMode && currentPageHasImage) {
        currentPanel = -1;
        viewMode = ViewMode::FullPage;
      }
      saveProgress();
      break;
    case MenuAction::TRANSLATE_PAGE: {
      std::string source = viewText(false);
      std::string translated = viewText(true);
      if (!translated.empty()) {
        startActivityForResultNoThrow<EpubReaderTranslationActivity>(
            [this](const ActivityResult&) { requestUpdate(); }, renderer, mappedInput, std::move(source),
            std::move(translated), false, StrId::STR_MANGA_TRANSLATION);
        return;
      }
      break;
    }
    case MenuAction::SCREENSHOT: {
      RenderLock lock(*this);
      pendingScreenshot = true;
      break;
    }
    case MenuAction::DELETE_CACHE:
      if (book) {
        const std::string cachePath = book->getCachePath();
        // The worker writes into this folder: stop it first.
        if (prefetchTaskHandle) {
          prefetchExitRequested = true;
          xTaskNotifyGive(prefetchTaskHandle);
          while (!prefetchTaskExited) vTaskDelay(1);
          prefetchTaskHandle = nullptr;
        }
        Storage.removeDir(cachePath.c_str());
        book.reset();
      }
      onGoHome();
      return;
    case MenuAction::GO_HOME:
      leaveReader([](MangaReaderActivity* self) { self->onGoHome(); });
      return;
    default:
      break;
  }
  requestUpdate();
}

void MangaReaderActivity::openPageList(const bool toc) {
  std::vector<MangaPageListActivity::Entry> entries;
  int selected = 0;
  if (toc) {
    const auto& tocEntries = book->getToc();
    entries.reserve(tocEntries.size());
    for (const auto& entry : tocEntries) {
      if (entry.pageIndex <= currentPage) selected = static_cast<int>(entries.size());
      entries.push_back({entry.title.empty() ? std::string(tr(STR_UNNAMED)) : entry.title, entry.pageIndex});
    }
  } else {
    entries.reserve(bookmarks.size());
    char label[32];
    for (const uint32_t page : bookmarks) {
      if (page <= currentPage) selected = static_cast<int>(entries.size());
      snprintf(label, sizeof(label), tr(STR_PAGE_NUMBER_FORMAT), static_cast<unsigned>(page + 1));
      entries.push_back({label, page});
    }
  }
  startActivityForResultNoThrow<MangaPageListActivity>(
      [this](const ActivityResult& result) {
        if (!result.isCancelled) {
          if (const auto* page = std::get_if<PageResult>(&result.data)) goToPage(page->page);
        }
        requestUpdate();
      },
      renderer, mappedInput, toc ? StrId::STR_SELECT_CHAPTER : StrId::STR_BOOKMARKS,
      toc ? StrId::STR_NO_CHAPTERS : StrId::STR_NO_PAGE_BOOKMARKS, std::move(entries), selected);
}

void MangaReaderActivity::toggleBookmark() {
  if (atEndOfBook()) return;
  const auto it = std::lower_bound(bookmarks.begin(), bookmarks.end(), currentPage);
  bookmarkRemoved = it != bookmarks.end() && *it == currentPage;
  if (bookmarkRemoved) {
    bookmarks.erase(it);
  } else {
    bookmarks.insert(it, currentPage);
    SessionTally::bump(SessionTally::get().bookmarks);
  }
  saveBookmarks();
  showBookmarkMessage = true;
  bookmarkMessageTime = millis();
}

void MangaReaderActivity::loadBookmarks() {
  bookmarks.clear();
  HalFile f;
  if (!Storage.openFileForRead("MANGA", book->getCachePath() + BOOKMARKS_FILE, f)) return;
  uint8_t head[4];
  if (f.read(head, sizeof(head)) != sizeof(head)) return;
  const uint32_t count = std::min<uint32_t>(readU32(head), 4096);
  bookmarks.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    uint8_t data[4];
    if (f.read(data, sizeof(data)) != sizeof(data)) break;
    const uint32_t page = readU32(data);
    if (page < pageCount()) bookmarks.push_back(page);
  }
  std::sort(bookmarks.begin(), bookmarks.end());
  bookmarks.erase(std::unique(bookmarks.begin(), bookmarks.end()), bookmarks.end());
}

void MangaReaderActivity::saveBookmarks() const {
  const std::string path = book->getCachePath() + BOOKMARKS_FILE;
  if (bookmarks.empty()) {
    Storage.remove(path.c_str());
    return;
  }
  HalFile f;
  if (!Storage.openFileForWrite("MANGA", path, f)) {
    LOG_ERR("MANGA", "Failed to save bookmarks");
    return;
  }
  uint8_t data[4];
  writeU32(data, static_cast<uint32_t>(bookmarks.size()));
  f.write(data, sizeof(data));
  for (const uint32_t page : bookmarks) {
    writeU32(data, page);
    f.write(data, sizeof(data));
  }
}

// ---- Progress ----

// 8 bytes, as matcha writes them: page u32 (page count = finished), panel i16, Panels Only,
// panel prefetch armed.
void MangaReaderActivity::saveProgress() const {
  if (!book) return;
  const uint32_t count = book->getPageCount();
  const bool finished = currentPage >= count || (openedFinished && count > 0 && currentPage == count - 1);
  uint8_t data[8];
  writeU32(data, finished ? count : currentPage);
  const auto panelVal = static_cast<int16_t>(currentPanel);
  memcpy(data + 4, &panelVal, sizeof(panelVal));
  data[6] = panelsOnlyMode ? 1 : 0;
  data[7] = panelPrefetchArmed ? 1 : 0;
  if (!ProgressFile::writeAtomic(book->getCachePath(), data, sizeof(data))) {
    LOG_ERR("MANGA", "Failed to save progress: page %u", static_cast<unsigned>(currentPage));
  }
}

void MangaReaderActivity::loadProgress() {
  HalFile f;
  if (!Storage.openFileForRead("MANGA", book->getCachePath() + "/progress.bin", f)) return;
  uint8_t data[8] = {};
  const int bytesRead = f.read(data, sizeof(data));
  if (bytesRead < 6) return;
  currentPage = readU32(data);
  int16_t panelVal = 0;
  memcpy(&panelVal, data + 4, sizeof(panelVal));
  currentPanel = panelVal;
  panelsOnlyMode = bytesRead >= 7 && data[6] != 0;
  panelPrefetchArmed = (bytesRead >= 8 && data[7] != 0) || panelsOnlyMode || currentPanel >= 0;
  openedFinished = currentPage >= pageCount();
  if (openedFinished) {
    currentPage = pageCount() > 0 ? pageCount() - 1 : 0;
    currentPanel = -1;
  }
  viewMode = currentPanel >= 0 ? ViewMode::PanelZoom : ViewMode::FullPage;
}

ScreenshotInfo MangaReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Xtc;
  if (!book) return info;
  snprintf(info.title, sizeof(info.title), "%s", book->getTitle().c_str());
  const uint32_t count = pageCount();
  const uint32_t page = count > 0 && currentPage >= count ? count - 1 : currentPage;
  info.totalPages = static_cast<int>(count);
  info.currentPage = static_cast<int>(page) + 1;
  info.progressPercent = count > 0 ? static_cast<int>((page + 1) * 100 / count) : 0;
  info.endProgressPercent = info.progressPercent;
  return info;
}

// --- Reading time --------------------------------------------------------------------------

void MangaReaderActivity::onPause() {
  if (sessionStartMs == 0) return;
  sessionPauseStartMs = millis();
}

void MangaReaderActivity::onResume() {
  if (sessionStartMs == 0 || sessionPauseStartMs == 0) return;
  sessionStartMs += millis() - sessionPauseStartMs;
  sessionPauseStartMs = 0UL;
}

void MangaReaderActivity::commitReadingTime(const uint32_t minDeltaSecs) {
  if (!book || sessionStartMs == 0 || sessionPauseStartMs != 0) return;
  const uint32_t sessionSecs = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
  if (sessionSecs < globalMinSessionSeconds()) return;
  if (sessionSecs <= sessionCommittedSecs) return;
  const uint32_t deltaSecs = sessionSecs - sessionCommittedSecs;
  if (deltaSecs < minDeltaSecs) return;
  sessionLedger.commit(book->getCachePath(), readingStats, deltaSecs);
  sessionCommittedSecs += deltaSecs;
}

void MangaReaderActivity::discardSessionTime() {
  if (!book) return;
  const uint32_t removed = sessionLedger.discard(book->getCachePath(), readingStats);
  SdDebugLog::log("MANGA", "summary skip: removed %lus committed", static_cast<unsigned long>(removed));
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  sessionCommittedSecs = 0;
}

int MangaReaderActivity::progressBasisPoints() const {
  const uint32_t count = pageCount();
  if (count == 0) return -1;
  const uint32_t page = std::min(currentPage + 1, count);
  return static_cast<int>(page * 10000ULL / count);
}

bool MangaReaderActivity::showSessionSummary(void (*then)(MangaReaderActivity*)) {
  if (summaryShown || !SETTINGS.readingSummary || !book || sessionStartMs == 0) return false;
  ReadingSummaryActivity::Summary s;
  s.title = book->getTitle();
  s.seconds = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
  s.pages = summaryPages;
  s.startBp = summaryStartBp;
  s.endBp = summaryStartBp >= 0 ? progressBasisPoints() : -1;
  const auto& t = SessionTally::get();
  s.lookups = t.lookups;
  s.cardsAdded = t.cardsAdded;
  s.highlights = t.highlights;
  s.bookmarks = t.bookmarks;
  // A glance into the book is not a session worth a screen.
  const bool worthIt = s.seconds >= 60 || s.pages >= 3 || t.lookups || t.cardsAdded || t.bookmarks;
  SdDebugLog::log("MANGA", "summary secs=%lu pages=%u bp=%d..%d look=%u cards=%u show=%d",
                  static_cast<unsigned long>(s.seconds), s.pages, s.startBp, s.endBp, s.lookups, s.cardsAdded,
                  worthIt ? 1 : 0);
  if (!worthIt) return false;
  summaryShown = true;
  return startActivityForResultNoThrow<ReadingSummaryActivity>(
      [this, then](const ActivityResult& res) {
        if (res.isCancelled) {
          summaryShown = false;
          requestUpdate();
          return;
        }
        const auto* choice = std::get_if<MenuResult>(&res.data);
        if (choice && choice->action == ReadingSummaryActivity::ACTION_SKIP) discardSessionTime();
        then(this);
      },
      renderer, mappedInput, std::move(s));
}

void MangaReaderActivity::leaveReader(void (*leave)(MangaReaderActivity*)) {
  if (showSessionSummary(leave)) return;
  leave(this);
}

bool MangaReaderActivity::handleHomeGesture() {
  leaveReader([](MangaReaderActivity* self) { self->onGoHome(); });
  return true;
}

// ReaderUtils::handleBackNavigation's mapping, routed through the session summary.
bool MangaReaderActivity::handleBackKey() {
  if (mappedInput.wasBackGesture()) return false;
  const auto toBrowser = [](MangaReaderActivity* self) { activityManager.goToFileBrowser(self->bookPath.c_str()); };
  const auto toHome = [](MangaReaderActivity* self) { self->onGoHome(); };
  const bool held = mappedInput.isPressed(MappedInputManager::Button::Back) &&
                    mappedInput.getHeldTime() >= ReaderUtils::GO_BACK_OR_HOME_MS;
  const bool tapped = mappedInput.wasReleased(MappedInputManager::Button::Back) &&
                      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS;
  if (!held && !tapped) return false;
  const bool home = held != static_cast<bool>(SETTINGS.backShortToFileBrowser);
  leaveReader(home ? +toHome : +toBrowser);
  return true;
}
