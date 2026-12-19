#include "MangaReaderActivity.h"

#include <BitmapHelpers.h>
#include <DictIndex.h>
#include <Epub/converters/BmpToFramebufferConverter.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <SdSystemDir.h>
#include <Utf8.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <iterator>
#include <utility>

#include "../settings/DictionarySelectActivity.h"
#include "BookStatsActivity.h"
#include "CjkBookPrefs.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictNotesActivity.h"
#include "DictionaryDefinitionActivity.h"
#include "EpubReaderMenuActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderTranslationActivity.h"
#include "FlashcardListActivity.h"
#include "FlashcardReviewActivity.h"
#include "LookedUpWordsActivity.h"
#include "MangaPageListActivity.h"
#include "MangaSeriesStats.h"
#include "MappedInputManager.h"
#include "ProgressFile.h"
#include "ReaderSettingsIO.h"
#include "ReaderUtils.h"
#include "ReadingSummaryActivity.h"
#include "ReadingTimeHistory.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "WordSelectionScan.h"
#include "activities/TouchFeedback.h"
#include "activities/settings/TextSettingsActivity.h"
#include "activities/util/ChoicePromptActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"
#include "util/CjkScript.h"
#include "util/DictGloss.h"
#include "util/DictTabs.h"
#include "util/DictionaryActivityUtils.h"
#include "util/DictionaryRegistry.h"
#include "util/FlashcardDeck.h"
#include "util/HomeButtonInput.h"
#include "util/ListSwipeScroll.h"
#include "util/MangaSeries.h"
#include "util/OrientationScope.h"
#include "util/ReaderStatusBar.h"
#include "util/ScreenshotUtil.h"
#include "util/SessionTally.h"

using GlossLayout::kGlossClearance;
using GlossLayout::kGlossFrame;
using GlossLayout::kGlossMinWidth;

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
constexpr uint32_t kBookmarkKeyedFlag = 0x80000000u;
constexpr const char* JUMP_MARKS_FILE = "/jumpmarks.bin";
constexpr const char* SOURCE_SIZE_FILE = "/source.size";

uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

void writeU32(uint8_t* p, const uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
  p[3] = (v >> 24) & 0xFF;
}

// The pixel caches (page_*, p*_*), thumbnails and sleep covers a replaced volume must not reuse.
bool isDerivedCacheFile(const char* name) {
  if (strncmp(name, "page_", 5) == 0 || strncmp(name, "thumb_", 6) == 0 || strncmp(name, "cover", 5) == 0 ||
      strncmp(name, "pthumb_", 7) == 0) {
    return true;
  }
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
  seriesKey = mangaseries::seriesKey(bookPath);
  displayTitle = seriesKey != 0 ? std::string(mangaseries::volumeName(bookPath)) : book->getTitle();
  ignoreNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  Storage.mkdir(book->getCachePath().c_str());
  dropCachesIfSourceChanged();
  writeCacheLabel();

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
  loadJumpMarks();
  // This volume's own top/bottom bar toggles (Home key), as EPUB keeps them.
  ReaderStatusBar::load(book->getCachePath());
  xlat.load(book->getFolder(), book->getCachePath());
  // The book's own bar text size or font.
  if (ReaderStatusBar::textOverridden()) sdFontSystem.syncStatusBarFonts(renderer);

  // The book's own dictionary and card style. Manga has no per-book page settings (its Text
  // Settings shows only Dictionary and Cards), so margins, Text AA and fonts follow the globals.
  {
    using RO = CrossPointSettings::ReaderOverride;
    const RO globals = ReaderSettingsIO::seedFromGlobals();
    RO bookOverride = globals;
    RO saved;
    const bool hasSaved = ReaderSettingsIO::load(book->getCachePath(), saved);
    if (hasSaved) {
      // The Font tab: the dictionary's "Same as Book" font and the card font.
      bookOverride.fontFamily = saved.fontFamily;
      memcpy(bookOverride.sdFontFamilyName, saved.sdFontFamilyName, sizeof(bookOverride.sdFontFamilyName));
      bookOverride.minSessionMinutes = saved.minSessionMinutes;
      bookOverride.swapWordSelectAxes = saved.swapWordSelectAxes;
      bookOverride.inlineGlossEnabled = saved.inlineGlossEnabled;
      bookOverride.dictLineSpacing = saved.dictLineSpacing;
      bookOverride.dictFontPointSize = saved.dictFontPointSize;
      bookOverride.dictCharacterSpacing = saved.dictCharacterSpacing;
      bookOverride.otherDictFontPointSize = saved.otherDictFontPointSize;
      bookOverride.otherDictLineSpacing = saved.otherDictLineSpacing;
      bookOverride.otherDictCharSpacing = saved.otherDictCharSpacing;
      bookOverride.dictParaSpacing = saved.dictParaSpacing;
      bookOverride.otherDictParaSpacing = saved.otherDictParaSpacing;
      bookOverride.cardFontPointSize = saved.cardFontPointSize;
      bookOverride.cardLineSpacingIdx = saved.cardLineSpacingIdx;
      bookOverride.cardCharSpacingIdx = saved.cardCharSpacingIdx;
      bookOverride.cardOtherFontPointSize = saved.cardOtherFontPointSize;
      bookOverride.cardStyle = saved.cardStyle;
    }
    // Manga is Japanese: a volume whose font still follows the global one takes Settings' Japanese
    // default font. A font picked for the volume (one other than the global) is kept.
    const bool fontFollowsGlobal = !hasSaved || (saved.fontFamily == globals.fontFamily &&
                                                 strcmp(saved.sdFontFamilyName, globals.sdFontFamilyName) == 0);
    const bool langFont =
        fontFollowsGlobal && ReaderSettingsIO::applyLanguageFont(CrossPointSettings::BOOK_FONT_LANG_JA, bookOverride);
    if ((!hasSaved || langFont) && !ReaderSettingsIO::write(book->getCachePath(), bookOverride)) {
      LOG_ERR("MANGA", "Failed to seed per-book settings");
    }
    SdDebugLog::log("MANGA", "font family=%u sd=%s ja=%d", static_cast<unsigned>(bookOverride.fontFamily),
                    bookOverride.sdFontFamilyName, langFont ? 1 : 0);
    SETTINGS.setReaderOverride(bookOverride);
  }
  sdFontSystem.ensureLoaded(renderer);  // this volume's SD family, when it has its own
  applyBookDictLanguage();
  readingStats = BookReadingStats::load(book->getCachePath());
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  sessionCommittedSecs = 0;
  sessionIdleExcessSecs = 0;
  viewShownMs = sessionStartMs;
  dwellPage = currentPage;
  dwellPanel = currentPanel;
  sessionLedger.reset();
  SessionTally::get().reset();
  summaryStartBp = progressBasisPoints();
  summaryPages = 0;
  summaryShown = false;
  inlineReviewBaseSecs = 0;
  inlineReviewSkips = 0;
  reviewPromptArmed = SETTINGS.flashcardAskOnOpen != 0;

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
  if (book) saveJumpMarks();
  if (lookup) lookup->onExit();  // stops and joins the lookup task
  lookup.reset();
  restoreLookupDict();
  gloss.reset();
  toolbarUi.reset();
  overlay = Overlay::None;
  discardOverlayPage();
  applyBookDictLang(Dictionary::kNoBookLang);
  SETTINGS.clearReaderOverride();
  sdFontSystem.ensureLoaded(renderer);  // back to the global family for the screens after
  {
    const bool barTextOwn = ReaderStatusBar::textOverridden();
    ReaderStatusBar::unload();
    if (barTextOwn) sdFontSystem.syncStatusBarFonts(renderer);
  }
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
  RECENT_BOOKS.addBook(bookPath, displayTitle, book->getAuthor(), book->getThumbBmpPath());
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

// "<manga_hash>--<title>-by-<author>.txt" next to the cache folder, as EPUB writes it: Reading
// Stats names the book from it.
void MangaReaderActivity::writeCacheLabel() const {
  const std::string cachePath = book->getCachePath();
  const size_t slash = cachePath.rfind('/');
  if (slash == std::string::npos) return;
  char titleBuf[80];
  char authorBuf[64];
  FsHelpers::sanitizePathComponentForFat32(book->getTitle().c_str(), titleBuf, sizeof(titleBuf));
  FsHelpers::sanitizePathComponentForFat32(book->getAuthor().c_str(), authorBuf, sizeof(authorBuf));
  std::string labelPath = cachePath + "--" + (titleBuf[0] != '\0' ? titleBuf : "untitled");
  if (authorBuf[0] != '\0') {
    labelPath += "-by-";
    labelPath += authorBuf;
  }
  labelPath += ".txt";
  if (Storage.exists(labelPath.c_str())) return;
  HalFile label;
  Storage.openFileForWrite("MANGA", labelPath, label);  // empty: the name carries it
}

// Called with the renderer already turned for a turned view.
void MangaReaderActivity::setDisplayedRotated(const bool rotated) {
  displayedRotated = rotated;
  turnedSwipeOrientation.store(rotated ? static_cast<int8_t>(renderer.getOrientation()) : int8_t{-1},
                               std::memory_order_relaxed);
}

void MangaReaderActivity::captureFrames() {
  RenderLock lock(*this);
  computeFrames(baseFrame, turnedFrame);
  int topBar = 0;
  int bottomBar = 0;
  barReserves(topBar, bottomBar);
  SdDebugLog::log("MANGA", "frame bars top=%d bottom=%d base=%d,%d %dx%d", topBar, bottomBar, baseFrame.left,
                  baseFrame.top, baseFrame.width, baseFrame.height);
}

// As EPUB reserves them: the bottom bar's text sits 4 px above its lane and the
// board's status offset lowers it (BaseTheme::drawReaderStatusBar).
void MangaReaderActivity::barReserves(int& top, int& bottom) const {
  const int margin = SETTINGS.getReaderVerticalMargin();
  // A hidden top bar keeps a strip so a book's first line clears the edge; a picture needs none,
  // only its progress bar's room.
  const int topBar = APP_STATE.topBarHidden ? UITheme::getProgressBarHeight(ReaderStatusBarPosition::Top)
                                            : UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  const int bottomBar = UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Bottom);
  top = topBar > 0 ? topBar + margin : 0;
  bottom = bottomBar > 0 ? std::max(bottomBar, bottomBar + 4 - UITheme::getStatusBarOffsetY(renderer) +
                                                   UITheme::getBottomBarTextLift(renderer)) +
                               margin
                         : 0;
}

void MangaReaderActivity::computeFrames(Frame& base, Frame& turned) const {
  int topBar = 0;
  int bottomBar = 0;
  barReserves(topBar, bottomBar);
  const auto upright = renderer.getOrientation();
  int top = 0, right = 0, bottom = 0, left = 0;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  base = Frame{left, top + topBar, std::max(1, renderer.getScreenWidth() - left - right),
               std::max(1, renderer.getScreenHeight() - top - bottom - topBar - bottomBar)};
  // Turned a quarter back, the upright top edge is the left one and its bottom the right.
  renderer.setOrientation(static_cast<GfxRenderer::Orientation>((upright + 3) % 4));
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  turned = Frame{left + topBar, top, std::max(1, renderer.getScreenWidth() - left - right - topBar - bottomBar),
                 std::max(1, renderer.getScreenHeight() - top - bottom)};
  renderer.setOrientation(upright);
}

void MangaReaderActivity::fillBarSpec(const uint32_t page, const int panel) {
  // Called after a turned view has turned the renderer: the bars keep the reading orientation.
  const auto o = renderer.getOrientation();
  drawSpec.barOrientation = displayedRotated ? static_cast<GfxRenderer::Orientation>((o + 1) % 4) : o;
  drawSpec.page = page + 1;
  drawSpec.pageCount = book->getPageCount();
  drawSpec.panelInfo[0] = '\0';
  if (panel >= 0) {
    snprintf(drawSpec.panelInfo, sizeof(drawSpec.panelInfo), "%d/%d", panel + 1, static_cast<int>(panels.size()));
  }
  drawSpec.bookmarked = viewBookmarked(page, panel);
  drawSpec.translatedMark = translationCoverage();
  refreshCardMarks(page, panel);
  drawSpec.backLabel = canJumpBack();
  drawSpec.bookTitle = displayTitle;
  drawSpec.chapterTitle = book->hasToc() ? book->getToc()[static_cast<size_t>(currentTocIndex())].title : std::string();
  // The swipe to the next view, marked (drawSwipeHandle) only when it is up: on a turned view,
  // whose left edge is the upright top. Swipes are read in the frame on screen, where left (right
  // when reversed) is next; the usual sideways swipe needs no hint.
  drawSpec.swipeHint = -1;
  if (mappedInput.hasTouch() && SETTINGS.touchReaderControls &&
      ReaderUtils::gestureAllowsSwipe(SETTINGS.pageTurnGesture)) {
    constexpr int8_t kUp = 0;
    constexpr int8_t kLeft = 3;
    constexpr int8_t kRight = 1;
    const int8_t onScreen = SETTINGS.reversePageTurn ? kRight : kLeft;
    const int8_t upright = displayedRotated ? static_cast<int8_t>((onScreen + 1) % 4) : onScreen;
    if (upright == kUp) drawSpec.swipeHint = kUp;
  }
  drawSpec.autoTurn.clear();
  if (automaticPageTurnActive && pageTurnDuration > 0) {
    drawSpec.autoTurn = tr(STR_AUTO_TURN_ENABLED) + std::to_string(60 * 1000 / pageTurnDuration);
  }
}

// The reader's bars, as EPUB draws them, on white bands the picture is kept out of.
void MangaReaderActivity::drawReaderBars() {
  const auto drawn = renderer.getOrientation();
  renderer.setOrientation(drawSpec.barOrientation);
  int topBar = 0;
  int bottomBar = 0;
  barReserves(topBar, bottomBar);
  if (topBar <= 0 && bottomBar <= 0) {
    renderer.setOrientation(drawn);
    return;
  }
  int top = 0, right = 0, bottom = 0, left = 0;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  if (topBar > 0) renderer.fillRect(0, 0, w, top + topBar, false);
  if (bottomBar > 0) renderer.fillRect(0, h - bottom - bottomBar, w, bottom + bottomBar, false);

  ReaderStatusBarContent content;
  content.currentPage = static_cast<int>(drawSpec.page);
  content.pageCount = static_cast<int>(drawSpec.pageCount);
  content.bookProgress =
      drawSpec.pageCount > 0 ? static_cast<float>(drawSpec.page) * 100.0f / static_cast<float>(drawSpec.pageCount) : 0;
  content.pagePrefix = drawSpec.panelInfo;
  content.bookTitle = drawSpec.bookTitle.c_str();
  content.chapterTitle = drawSpec.chapterTitle.c_str();
  if (!drawSpec.autoTurn.empty()) content.autoTurnLabel = drawSpec.autoTurn.c_str();
  // Page Marks may sit in either bar.
  content.bookmarked = drawSpec.bookmarked;
  content.translatedMark = drawSpec.translatedMark;
  content.backLabel = drawSpec.backLabel ? tr(STR_BACK) : nullptr;
  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Top, content);
  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Bottom, content);
  renderer.setOrientation(drawn);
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

// A page's first panel crop, else the whole page.
std::string MangaReaderActivity::pageThumbImage(void* ctx, const uint32_t page) {
  const auto* self = static_cast<const MangaReaderActivity*>(ctx);
  for (const char* ext : {".jpg", ".png", ".bmp"}) {
    std::string crop = self->panelCropPathExt(page, 0, ext);
    if (Storage.exists(crop.c_str())) return crop;
  }
  return self->book->getPageImagePath(page);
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
    if ((!currentPageHasImage || panelsOnly()) && firstPanelWithCrop >= 0) {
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
  nextPage(panelsOnly() || !currentPageHasImage);
}

void MangaReaderActivity::prevPanel() {
  panelGrayPending = false;
  panelGrayUpgrade = false;
  if (currentPanel > firstPanelWithCrop) {
    currentPanel--;
    requestUpdate();
  } else if (!panelsOnly() && currentPageHasImage) {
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
    notePageTurn();
    commitReadingTime(STATS_CHECKPOINT_MIN_SECS);
    currentPanel = -1;
    viewMode = ViewMode::FullPage;
    loadCurrentPagePanels();
    if ((keepPanelMode || panelsOnly()) && pageHasPanelCrops && !pageOnly()) {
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
  notePageTurn();
  currentPanel = -1;
  viewMode = ViewMode::FullPage;
  loadCurrentPagePanels();
  if ((keepPanelMode || panelsOnly()) && pageHasPanelCrops && !pageOnly()) {
    const int lastCrop = findPanelWithCrop(static_cast<int>(panels.size()) - 1, -1);
    if (lastCrop >= 0) {
      currentPanel = lastCrop;
      viewMode = ViewMode::PanelZoom;
    }
  }
  requestUpdate();
}

void MangaReaderActivity::goToPage(const uint32_t page, const int panel) {
  currentPage = std::min(page, pageCount() > 0 ? pageCount() - 1 : 0);
  currentPanel = -1;
  viewMode = ViewMode::FullPage;
  openedFinished = false;
  loadCurrentPagePanels();
  // A card saved in panel zoom reopens its panel, when this conversion still has its crop; Page
  // Only shows its page whole.
  if (!pageOnly() && panel >= 0 && panel < static_cast<int>(panels.size()) && findPanelWithCrop(panel, 1) == panel) {
    RenderLock lock(*this);
    currentPanel = panel;
    viewMode = ViewMode::PanelZoom;
  }
  requestUpdate();
}

uint16_t MangaReaderActivity::pagePermille(const uint32_t page) const {
  // The toolbar knob's formula, so a mark sits under the knob on its page.
  const uint32_t count = pageCount();
  return count > 1 ? static_cast<uint16_t>(std::min<uint64_t>(page * 1000ULL / (count - 1), 1000)) : 0;
}

void MangaReaderActivity::pushJumpMark() {
  if (!book || atEndOfBook()) return;
  const int panel = viewMode == ViewMode::PanelZoom ? currentPanel : -1;
  turnsSinceJump = 0;
  jumpBackArmed = true;
  returnedToMark = false;
  dropJumpMarksAt(currentPage, -1);  // one mark per page: a page left again moves to the newest slot
  if (jumpMarkCount == MAX_JUMP_MARKS) {
    std::copy(jumpMarks + 1, jumpMarks + MAX_JUMP_MARKS, jumpMarks);
    jumpMarkCount--;
  }
  jumpMarks[jumpMarkCount++] = {currentPage, static_cast<int16_t>(panel), pagePermille(currentPage)};
  SdDebugLog::log("MANGA", "jump mark push n=%d page=%u panel=%d", jumpMarkCount, static_cast<unsigned>(currentPage),
                  panel);
}

void MangaReaderActivity::dropJumpMarksAt(const uint32_t page, int /*panel*/) {
  int kept = 0;
  for (int i = 0; i < jumpMarkCount; ++i) {
    if (jumpMarks[i].page != page) jumpMarks[kept++] = jumpMarks[i];
  }
  jumpMarkCount = kept;
}

void MangaReaderActivity::jumpTo(const uint32_t page, const int panel) {
  const uint32_t target = std::min(page, pageCount() > 0 ? pageCount() - 1 : 0);
  if (target != currentPage) pushJumpMark();
  goToPage(page, panel);
}

void MangaReaderActivity::goToMark(const JumpMark& mark) {
  dropJumpMarksAt(mark.page, -1);  // the page landed on needs no flag
  goToPage(mark.page, mark.panel);
}

void MangaReaderActivity::jumpBack() {
  if (jumpMarkCount <= 0) return;
  jumpMarkCount--;
  turnsSinceJump = 0;
  returnedToMark = true;
  jumpBackArmed = jumpMarkCount > 0;
  const JumpMark mark = jumpMarks[jumpMarkCount];
  SdDebugLog::log("MANGA", "jump back n=%d -> page=%u panel=%d", jumpMarkCount, static_cast<unsigned>(mark.page),
                  mark.panel);
  goToMark(mark);
}

void MangaReaderActivity::jumpToMark(const int recent) {
  if (recent < 0 || recent >= jumpMarkCount) return;
  const int index = jumpMarkCount - 1 - recent;
  const JumpMark mark = jumpMarks[index];
  std::copy(jumpMarks + index + 1, jumpMarks + jumpMarkCount, jumpMarks + index);
  jumpMarkCount--;
  {
    RenderLock lock(*this);
    overlay = Overlay::None;
    toolbarUi.reset();
  }
  discardOverlayPage();
  pushJumpMark();  // the page being left, so the flag tap itself can be undone
  returnedToMark = true;
  SdDebugLog::log("MANGA", "jump mark tap #%d -> page=%u n=%d", index + 1, static_cast<unsigned>(mark.page),
                  jumpMarkCount);
  goToMark(mark);
}

void MangaReaderActivity::clearJumpMarks() {
  SdDebugLog::log("MANGA", "jump marks cleared n=%d", jumpMarkCount);
  jumpMarkCount = 0;
  jumpBackArmed = false;
  returnedToMark = false;
}

void MangaReaderActivity::notePageTurn() {
  if (jumpMarkCount <= 0 || !(jumpBackArmed || returnedToMark)) return;
  if (++turnsSinceJump < SETTINGS.jumpBackPages) return;
  // Read on from a mark gone back to: the other marks have served. After a plain jump they stay
  // on the toolbar; only Back stops returning.
  if (returnedToMark) jumpMarkCount = 0;
  jumpBackArmed = false;
  returnedToMark = false;
}

bool MangaReaderActivity::statusBarBackTap() const {
  const int barHeight = UITheme::getInstance().getStatusBarHeight(ReaderStatusBarPosition::Bottom);
  if (barHeight <= 0) return false;
  int x = 0;
  int y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return false;
  int marginTop, marginRight, marginBottom, marginLeft;
  renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
  return y >= renderer.getScreenHeight() - barHeight - marginBottom - 8;
}

// [count | armed 0x20 | returned 0x10] then count x (page u32, panel i16, permille u16), LE.
void MangaReaderActivity::saveJumpMarks() const {
  const std::string path = book->getCachePath() + JUMP_MARKS_FILE;
  if (jumpMarkCount <= 0) {
    Storage.remove(path.c_str());
    return;
  }
  uint8_t data[1 + MAX_JUMP_MARKS * 8];
  size_t size = 0;
  data[size++] = static_cast<uint8_t>(jumpMarkCount | (jumpBackArmed ? 0x20 : 0) | (returnedToMark ? 0x10 : 0));
  for (int i = 0; i < jumpMarkCount; i++) {
    writeU32(data + size, jumpMarks[i].page);
    size += 4;
    const auto panel = static_cast<uint16_t>(jumpMarks[i].panel);
    data[size++] = panel & 0xFF;
    data[size++] = panel >> 8;
    data[size++] = jumpMarks[i].permille & 0xFF;
    data[size++] = jumpMarks[i].permille >> 8;
  }
  HalFile f;
  if (!Storage.openFileForWrite("MANGA", path, f) || f.write(data, size) != size) {
    LOG_ERR("MANGA", "Failed to save jump marks");
  }
}

void MangaReaderActivity::loadJumpMarks() {
  jumpMarkCount = 0;
  const std::string path = book->getCachePath() + JUMP_MARKS_FILE;
  if (!Storage.exists(path.c_str())) return;
  {
    HalFile f;
    uint8_t data[1 + MAX_JUMP_MARKS * 8];
    if (Storage.openFileForRead("MANGA", path, f)) {
      const int size = f.read(data, sizeof(data));
      const int count = size > 0 ? (data[0] & 0x0F) : 0;
      if (count >= 1 && count <= MAX_JUMP_MARKS && size == 1 + count * 8) {
        for (int i = 0; i < count; i++) {
          const uint8_t* p = data + 1 + i * 8;
          const uint32_t page = readU32(p);
          if (page >= pageCount()) continue;
          jumpMarks[jumpMarkCount++] = {page, static_cast<int16_t>(p[4] | (p[5] << 8)),
                                        static_cast<uint16_t>(p[6] | (p[7] << 8))};
        }
        jumpBackArmed = jumpMarkCount > 0 && (data[0] & 0x20) != 0;
        returnedToMark = jumpMarkCount > 0 && (data[0] & 0x10) != 0;
      }
    }
  }
  // Consumed once: an unclean shutdown must not bring back a stale set.
  Storage.remove(path.c_str());
}

void MangaReaderActivity::toggleAutoPageTurn(const uint8_t option) {
  autoTurnOption = option < std::size(PAGE_TURN_RATES) ? option : 0;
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
  trackViewDwell();

  // Touch resolves in the frame actually on screen: a page drawn turned 90 degrees has its outer
  // thirds on other edges. Under a Try lock, since the render task turns the renderer while it
  // draws; on a miss this tick reads in the base orientation.
  if (handleLookupEvents()) return;

  // The toolbar menu owns all input while shown.
  if (overlay != Overlay::None) {
    if (usesToolbarMenu()) {
      handleOverlayInput();
      return;
    }
    // The style was switched off underneath it (Settings, through More).
    {
      RenderLock lock(*this);
      overlay = Overlay::None;
      toolbarUi.reset();
    }
    discardOverlayPage();
    requestUpdate();
    return;
  }

  // The Home key's Translation action, as in EPUB: the view's stored translation or a new one.
  if (mappedInput.homeButtonAction() == HomeButtonAction::Translation) {
    onMenuAction(static_cast<int>(EpubReaderMenuActivity::MenuAction::TRANSLATE_PAGE));
    return;
  }

  ReaderUtils::TouchPageTurn touch{};
  bool touchMenu = false;
  int holdGlyph = -1;
  int holdCardMark = -1;
  int tapGlyph = -1;
  bool tapOnGloss = false;
  auto selectSwipe = MappedInputManager::SwipeDir::None;
  {
    // Touch is read in the frame on screen (swipeOrientation), so a turned panel needs no renderer
    // turn here. displayedMap is the render task's: hit tests only under the lock.
    RenderLock touchLock(RenderLock::Mode::Try);
    // A hold on a speech bubble looks up the word under the finger; read first, so the hold never
    // also reads as a tap. displayedMap is the render task's: only under the lock.
    int holdX = 0;
    int holdY = 0;
    if (touchLock.ownsLock() && mappedInput.hasTouch() && mappedInput.wasScreenLongPress(holdX, holdY) &&
        !holdTarget(holdX, holdY, holdGlyph)) {
      holdGlyph = -1;
    }
    if (holdGlyph >= 0 && !selectionIsCurrent()) holdCardMark = cardMarkAt(holdGlyph);
    // In word select a tap on a bubble picks a word (or ends a phrase); read before the page turn.
    int tapX = 0;
    int tapY = 0;
    if (touchLock.ownsLock() && wordSelect && mappedInput.hasTouch() && mappedInput.wasScreenTapped(tapX, tapY)) {
      // A tap on the gloss box is a tap on the selected word, as in EPUB; the box is drawn in this frame.
      tapOnGloss = gloss && gloss->drawnY != GlossBox::kNotDrawn && tapX >= gloss->x &&
                   tapX < gloss->x + gloss->width && tapY >= gloss->drawnY && tapY < gloss->drawnY + gloss->drawnHeight;
      if (tapOnGloss || !holdTarget(tapX, tapY, tapGlyph)) tapGlyph = -1;
    }
    // The gloss box's word swipe, read in the frame on screen: a turned panel's vertical is the
    // glass's horizontal.
    if (wordSelect && gloss && mappedInput.hasTouch() && !mappedInput.wasHomeGesture()) {
      selectSwipe = mappedInput.wasSwipe();
    }
    touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, SETTINGS.reversePageTurn != 0);
    touchMenu = ReaderUtils::isTouchMenuGesture(renderer, mappedInput);
  }

  if (holdGlyph >= 0) {
    // Selecting already: the hold anchors a phrase there, as in EPUB.
    if (selectionIsCurrent()) {
      anchorRangeAt(holdGlyph);
      return;
    }
    if (holdCardMark >= 0) {
      selectCardWord(holdCardMark, holdGlyph);
      return;
    }
    // With the gloss box the hold only selects: the box shows the entry, Confirm opens it whole.
    if (enterWordSelect(holdGlyph) && !gloss) lookUpSelectedWord();
    return;
  }
  if (tapOnGloss && selectionIsCurrent()) {
    lookUpSelectedWord();
    return;
  }
  if (tapGlyph >= 0 && selectionIsCurrent()) {
    handleWordSelectTap(tapGlyph);
    return;
  }
  if (wordSelect && handleWordSelectInput(selectSwipe)) return;

  if (handleEndOfBookInput()) return;

  // After the first view has painted, so the page shows before the prompt.
  if (reviewPromptArmed && (fullPageRenderedMs > 0 || panelRenderedMs > 0) && !atEndOfBook()) {
    reviewPromptArmed = false;
    if (showReviewPrompt()) return;
  }
  if (showInlineReviewMessage &&
      (millis() - inlineReviewMessageTime) >= ReaderUtils::INLINE_REVIEW_MESSAGE_DURATION_MS) {
    showInlineReviewMessage = false;
    requestUpdate();
  }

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
    openMenu();
    return;
  }

  // After a jump, Back (or a tap on the bar's "« Back") returns to where it came from.
  if (canJumpBack() && ((mappedInput.wasReleased(MappedInputManager::Button::Back) && !mappedInput.wasBackGesture() &&
                         mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS && !ignoreBackUntilRelease) ||
                        (mappedInput.hasTouch() && statusBarBackTap()))) {
    jumpBack();
    return;
  }
  // Back from a panel goes to its whole page; otherwise the usual reader Back.
  if (viewMode == ViewMode::PanelZoom && currentPageHasImage && !panelsOnly() &&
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
  // The key pressed, before Reverse swaps reading directions: a Bookmark & Sync hold goes by the key.
  const bool backKey = prevTriggered;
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
  // Long-press behaviour is set separately for the side and front buttons, as in EPUB.
  const uint8_t lpBehavior = fromSide ? SETTINGS.sideLongPressButtonBehavior : SETTINGS.longPressButtonBehavior;
  const bool longPress = !fromTilt && heldMs >= ReaderUtils::SKIP_HOLD_MS;
  if (longPress && lpBehavior == SETTINGS.BOOKMARK_AND_SYNC) {
    // Hold back = toggle bookmark. Hold forward syncs in EPUB; a manga has no progress sync.
    SdDebugLog::log("MANGA", "hold %s side=%d page=%u", backKey || touch.prev ? "back" : "fwd", fromSide ? 1 : 0,
                    static_cast<unsigned>(currentPage));
    if (backKey || touch.prev) {
      toggleBookmark();
      requestUpdate();
    }
    return;
  }
  if (longPress && lpBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t count = SETTINGS.ORIENTATION_COUNT;
    applyMenuOrientation(nextTriggered ? static_cast<uint8_t>((SETTINGS.orientation + count - 1) % count)
                                       : static_cast<uint8_t>((SETTINGS.orientation + 1) % count));
    requestUpdate();
    return;
  }
  const bool skipPages = longPress && lpBehavior == SETTINGS.CHAPTER_SKIP;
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

  // A due inline review takes the forward press instead of the turn.
  if (nextTriggered && maybeStartInlineReview()) return;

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
    // Into the page's panels when it has crops; a cover or splash page, or Page Only, turns on.
    if (pageHasPanelCrops && !pageOnly()) {
      panelGrayPending = false;
      panelGrayUpgrade = false;
      currentPanel = firstPanelWithCrop;
      viewMode = ViewMode::PanelZoom;
      requestUpdate();
    } else {
      nextPage();
    }
  } else {
    // The reverse of forward: back into the previous page's last panel, then its whole page.
    prevPage(!pageOnly());
  }
}

// Idle tick: upgrade a B/W panel to gray, or warm the view most likely next.
void MangaReaderActivity::idleWork() {
  // Selecting: no gray upgrade (the view stays 1-bit) and no prefetch in the selecting cache mode.
  if (atEndOfBook() || wordSelect) return;
  if (viewMode == ViewMode::FullPage) {
    const unsigned long dwell = millis() - fullPageRenderedMs;
    if (pageHasPanelCrops && !pageOnly() && !firstPanelPrefetched && dwell > FIRST_PANEL_PREFETCH_DWELL_MS) {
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
  // A turned panel is read with the device turned, so a crop only turns when that draws it clearly
  // larger: a near-square crop stays upright.
  static constexpr float kTurnMinGain = 1.25f;
  const auto fitScale = [imgW, imgH](const Frame& fr) {
    return std::min(static_cast<float>(fr.width) / static_cast<float>(imgW),
                    static_cast<float>(fr.height) / static_cast<float>(imgH));
  };
  Geom g;
  g.rotated =
      rotatePanels && (base.height > base.width) == (imgW > imgH) && fitScale(turned) >= fitScale(base) * kTurnMinGain;
  const Frame& f = g.rotated ? turned : base;
  // Crops are enlarged to fill the frame as far as their shape allows.
  const float scale = fitScale(f);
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

  if (lookup && lookup->render()) {
    pageInFramebuffer = false;  // the popup is drawn over the page
    return;
  }
  if (outlineOnlyUpdate) {
    outlineOnlyUpdate = false;
    if (updateOutlineInPlace()) return;
  }
  // Any other render repaints the screen; a page render re-arms both in drawWordOutline().
  pageInFramebuffer = false;
  drawnOutline.clear();
  if (gloss) gloss->drawnY = GlossBox::kNotDrawn;
  displayedMap.valid = false;
  discardOverlayPage();  // re-parked after the page is drawn; the gray passes may need the buffer

  if (atEndOfBook()) {
    setDisplayedRotated(false);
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
    // The bars' settings (or the Home key's bar toggle) may have changed the picture's room.
    Frame base;
    Frame turned;
    computeFrames(base, turned);
    const auto same = [](const Frame& a, const Frame& b) {
      return a.left == b.left && a.top == b.top && a.width == b.width && a.height == b.height;
    };
    if (!same(base, baseFrame) || !same(turned, turnedFrame)) {
      int topBar = 0;
      int bottomBar = 0;
      barReserves(topBar, bottomBar);
      SdDebugLog::log("MANGA", "frame bars top=%d bottom=%d base=%d,%d %dx%d turned=%d,%d %dx%d", topBar, bottomBar,
                      base.left, base.top, base.width, base.height, turned.left, turned.top, turned.width,
                      turned.height);
      baseFrame = base;
      turnedFrame = turned;
      block.reset();  // sized for the old frame
      blockKey.clear();
    }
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
  if (showBookmarkMessage || showInlineReviewMessage) {
    // Over a turned panel the popup reads with the panel.
    OrientationScope turned(renderer, displayedRotated ? turnedSwipeOrientation.load(std::memory_order_relaxed) : -1);
    if (showBookmarkMessage)
      GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
    if (showInlineReviewMessage) GUI.drawPopup(renderer, inlineReviewMessage);
  }

  // Toolbar menu over the page just drawn; the clean page is parked for panel -> toolbar steps.
  if (overlay != Overlay::None && usesToolbarMenu() && toolbarUi) {
    discardOverlayPage();
    overlayPageStored = renderer.storeBwBuffer();
    renderOverlay();
    if (overlayPopup.isActive()) {
      OrientationScope turned(renderer, overlayOrientation);
      overlayPopup.render(renderer);
    }
    pageInFramebuffer = false;  // the chrome is over it
    // HALF: the gray page under the sheet would ghost through a FAST differential.
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }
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
  setDisplayedRotated(false);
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
  displayedMap = HoldMap{true,
                         g.x,
                         g.y,
                         g.w,
                         g.h,
                         0,
                         0,
                         static_cast<int>(book->getPageImgWidth(page)),
                         static_cast<int>(book->getPageImgHeight(page))};
  displayedMap.valid = displayedMap.sw > 0 && displayedMap.sh > 0;
  if (g.rotated) {
    renderer.setOrientation(static_cast<GfxRenderer::Orientation>((renderer.getOrientation() + 3) % 4));
  }
  setDisplayedRotated(g.rotated);
  drawSpec.bmp = bmp;
  drawSpec.path = imgPath;
  drawSpec.g = g;
  drawSpec.frame = g.rotated ? turnedFrame : baseFrame;
  fillBarSpec(page, -1);
  if (!bmp) ensureBlock("page" + std::to_string(page), pageCacheStem(page), g);

  presentView(currentPageBwOnly, /*deferGray=*/false, /*grayOnly=*/false);
  nextPagePrefetched = false;
  fullPageRenderedMs = millis();
}

void MangaReaderActivity::renderPanelZoom() {
  const bool grayUpgrade = panelGrayUpgrade.exchange(false);
  panelGrayPending = false;
  setDisplayedRotated(false);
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
  SdDebugLog::log("MANGA", "panel fit page=%d panel=%d crop=%dx%d drawn=%dx%d turned=%d", currentPage, panel,
                  panelDims[panel].w, panelDims[panel].h, g.w, g.h, g.rotated ? 1 : 0);
  {
    const auto& p = panels[panel];
    displayedMap = HoldMap{p.cropW > 0 && p.cropH > 0, g.x, g.y, g.w, g.h, p.cropX, p.cropY, p.cropW, p.cropH};
  }
  if (g.rotated) {
    renderer.setOrientation(static_cast<GfxRenderer::Orientation>((renderer.getOrientation() + 3) % 4));
  }
  setDisplayedRotated(g.rotated);
  drawSpec.bmp = panelCropIsBmp;
  drawSpec.path = cropPath;
  drawSpec.g = g;
  drawSpec.frame = g.rotated ? turnedFrame : baseFrame;
  fillBarSpec(currentPage, panel);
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
    config.allowUpscale = drawSpec.panelInfo[0] != '\0';
    BmpToFramebufferConverter converter;
    converter.decodeToFramebuffer(drawSpec.path, renderer, config);
  } else if (block) {
    block->render(renderer, g.x, g.y);
  }
  // The B/W pass holds the picture alone: measure where the lettering is printed before anything
  // is drawn over it, and move what was laid out from the OCR boxes onto it.
  if (renderer.getRenderMode() == GfxRenderer::BW && measureViewInk()) {
    layoutCardUnderlines();
    if (wordSelect && selectPage == currentPage && selectPanel == currentPanel) {
      std::string text;
      std::vector<uint32_t> cps;
      std::vector<GlyphCell> cells;
      std::vector<std::string> blockText;
      buildViewCells(viewTextBlocks(), text, cps, cells, blockText);
      if (cells.size() == selectCells.size()) selectCells = std::move(cells);
    }
  }
  // Only into the B/W frame: the gray planes never carry the outline, so inverting it again
  // restores the page exactly.
  if (renderer.getRenderMode() == GfxRenderer::BW) drawWordOutline();
  if (!wordSelect) drawLandingFrame();
  drawCardUnderlines();
  drawSwipeHandle();

  drawReaderBars();
  drawGlossBox();
}

// A card's Go to page frames its word: black with a white rim, drawn in every pass as the
// underline is, so a gray page keeps its gray.
void MangaReaderActivity::drawLandingFrame() const {
  constexpr int kLine = 2;
  const bool ink = !renderer.picturesPreInverted();
  for (const auto& b : landingBoxes) {
    if (b.w <= 2 * kLine || b.h <= 2 * kLine) continue;
    for (int i = 0; i < kLine + 2; i++) {
      // Rim outside and inside the line, then the line.
      const bool black = i >= 1 && i <= kLine;
      const int x = b.x - 1 + i, y = b.y - 1 + i, w = b.w + 2 - 2 * i, h = b.h + 2 - 2 * i;
      if (w <= 0 || h <= 0) break;
      renderer.drawRect(x, y, w, h, black ? ink : !ink);
    }
  }
}

void MangaReaderActivity::presentView(const bool monochrome, const bool deferGray, const bool grayOnly) {
  // The reader's image settings, as book pictures use them.
  renderer.setImageDitherMode(SETTINGS.imageDither);
  renderer.setImageToneGamma(static_cast<uint8_t>(SETTINGS.imageToneGammaX100()));
  const uint8_t aaMode = SETTINGS.getReaderTextAntiAliasing();
  const bool bwImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW;
  // While selecting words the view is drawn 1-bit: the outline and box are updated in place with
  // FAST paints, which would push the 4-gray page's dark B/W base over its grays.
  const bool grayPage = !monochrome && ReaderUtils::absoluteGrayImagePage(renderer, /*hasLargeImage=*/true);
  // Soft: the reading gray overlay over a fast B/W page instead of the flashing picture waveform.
  const bool soft = grayPage && SETTINGS.mangaGray == CrossPointSettings::MANGA_GRAY_SOFT;
  const bool absolute = grayPage && !soft && !selectionIsCurrent();
  selectionOneBit = grayPage && selectionIsCurrent();
  if (selectionOneBit && shownAbsoluteGray) renderer.promoteNextRefresh(HalDisplay::HALF_REFRESH, "manga-select");
  shownAbsoluteGray = false;
  const bool softGray = soft && !selectionOneBit;
  const bool oneBit =
      !absolute && !softGray &&
      (ReaderUtils::oneBitImagePanel(renderer) || aaMode == CrossPointSettings::TEXT_AA_OFF || bwImages);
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
      shownAbsoluteGray = true;
      SdDebugLog::log("MANGA", "gray full page=%u panel=%d", static_cast<unsigned>(currentPage), currentPanel);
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
  if (softGray) {
    // Base and overlay in one go, as an EPUB page: the base is held for the gray pass where the
    // panel combines them. Pictures keep both overlay grays where the panel has them (EEGO).
    struct FullToneScope {
      ~FullToneScope() { display.setOverlayFullTone(false); }
    } fullToneScope;
    display.setOverlayFullTone(true);
    const int countdown = pagesUntilFullRefresh;
    const bool combined = renderer.supportsStripGrayscale() && display.combinedGrayscaleBase();
    if (combined) {
      ReaderUtils::displayBaseWithRefreshCycle(renderer, pagesUntilFullRefresh);
    } else {
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, false, /*grayscaleFollows=*/true);
    }
    const bool painted = ReaderUtils::paintGrayPlanes(renderer, &MangaReaderActivity::drawThunk, this);
    if (!painted && combined) renderer.cleanupGrayscaleWithFrameBuffer();
    SdDebugLog::log("MANGA", "gray soft page=%u panel=%d combined=%d painted=%d countdown=%d",
                    static_cast<unsigned>(currentPage), currentPanel, combined ? 1 : 0, painted ? 1 : 0, countdown);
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

// A Gemini key is what a new translation needs.
bool MangaReaderActivity::canTranslateLive() {
  std::string keyPath;
  return sdsystem::findExistingUserFile("gemini.key", keyPath);
}

void MangaReaderActivity::launchMenu() {
  const int total = static_cast<int>(pageCount());
  const int page = static_cast<int>(std::min(currentPage, pageCount() > 0 ? pageCount() - 1 : 0)) + 1;
  const int percent = total > 0 ? page * 100 / total : 0;
  const bool hasText = !viewText(false).empty();
  auto items = EpubReaderMenuActivity::buildMangaItems(book->hasToc(), bookHasPanelCrops, !viewText(true).empty(),
                                                       hasText, hasText && canTranslateLive());
  startActivityForResultNoThrow<EpubReaderMenuActivity>(
      [this](const ActivityResult& result) {
        const auto* menu = std::get_if<MenuResult>(&result.data);
        if (!menu) {
          requestUpdate();
          return;
        }
        applyMenuOrientation(menu->orientation);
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
      renderer, mappedInput, displayTitle, page, total, percent, static_cast<uint8_t>(SETTINGS.orientation),
      std::move(items), panelViewLabel());
}

StrId MangaReaderActivity::swipeHintLabel() const {
  return swipeHintMode == kHintNextOnly   ? StrId::STR_HINT_NEXT_ONLY
         : swipeHintMode == kHintBackOnly ? StrId::STR_HINT_BACK_ONLY
         : swipeHintMode == kHintOff      ? StrId::STR_STATE_OFF
                                          : StrId::STR_HINT_BOTH;
}

StrId MangaReaderActivity::panelViewLabel() const {
  return panelView == kPanelsOnly ? StrId::STR_PANELS_ONLY
         : panelView == kPageOnly ? StrId::STR_PAGE_ONLY
                                  : StrId::STR_PAGE_AND_PANELS;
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
                jumpTo(
                    static_cast<uint32_t>(static_cast<uint64_t>(pageCount()) * std::clamp(pct->percent, 0, 100) / 100));
              }
            }
            requestUpdate();
          },
          renderer, mappedInput, initial);
      return;
    }
    case MenuAction::TOGGLE_PANELS_ONLY:
      // Page & Panels -> Panels Only -> Page Only. Panels Only goes into the panels; the others
      // show the page whole.
      panelView = static_cast<uint8_t>((panelView + 1) % (kPageOnly + 1));
      if (panelsOnly() && pageHasPanelCrops) {
        currentPanel = currentPanel >= 0 ? currentPanel : firstPanelWithCrop;
        viewMode = ViewMode::PanelZoom;
      } else if (!panelsOnly() && currentPageHasImage) {
        currentPanel = -1;
        viewMode = ViewMode::FullPage;
      }
      saveProgress();
      break;
    case MenuAction::LOOKUP:
      // Selection on the page; the menu's own render repaints first, so this is not in place.
      if (enterWordSelect(-1)) outlineOnlyUpdate = false;
      requestUpdate();
      return;
    case MenuAction::FLASHCARDS_LIST:
      openFlashcardList();
      return;
    case MenuAction::REVIEW_FLASHCARDS: {
      auto review = makeUniqueNoThrow<FlashcardReviewActivity>(renderer, mappedInput, book->getCachePath());
      if (!review) {
        LOG_ERR("MANGA", "OOM: FlashcardReviewActivity");
        break;
      }
      startActivityForResult(std::move(review), [this](const ActivityResult&) { requestUpdate(); });
      return;
    }
    case MenuAction::DICT_NOTES: {
      // Notes belong to the dictionary a lookup here would use, the book's choice included.
      const std::string dictPath = Dictionary::activeDictPath(book->getCachePath().c_str());
      auto notes = makeUniqueNoThrow<DictNotesActivity>(renderer, mappedInput, DictUtils::dictHashOfPath(dictPath),
                                                        DictUtils::dictDisplayName(dictPath), book->getCachePath());
      if (!notes) {
        LOG_ERR("MANGA", "OOM: DictNotesActivity");
        break;
      }
      startActivityForResult(std::move(notes), [this](const ActivityResult&) { requestUpdate(); });
      return;
    }
    case MenuAction::LOOKUP_HISTORY: {
      auto history = makeUniqueNoThrow<LookedUpWordsActivity>(renderer, mappedInput, book->getCachePath());
      if (!history) {
        LOG_ERR("MANGA", "OOM: LookedUpWordsActivity");
        break;
      }
      startActivityForResult(std::move(history), [this](const ActivityResult&) { requestUpdate(); });
      return;
    }
    case MenuAction::DICT_CARD_STYLE: {
      startActivityForResultNoThrow<TextSettingsActivity>(
          [this](const ActivityResult&) {
            applyBookDictLanguage();  // the Language row may have changed
            requestUpdate();
          },
          renderer, mappedInput, &sdFontSystem.registry(), TextSettingsActivity::Tab::Dictionary,
          TextSettingsActivity::Mode::Picture, book->getCachePath());
      return;
    }
    case MenuAction::SET_BOOK_DICTIONARY: {
      auto dictSelect = makeUniqueNoThrow<DictionarySelectActivity>(renderer, mappedInput, book->getCachePath());
      if (!dictSelect) {
        LOG_ERR("MANGA", "OOM: DictionarySelectActivity");
        break;
      }
      startActivityForResult(std::move(dictSelect), [this](const ActivityResult&) {
        SdDebugLog::log("MANGA", "book dictionary now %s",
                        Dictionary::activeDictPath(book->getCachePath().c_str()).c_str());
        requestUpdate();
      });
      return;
    }
    case MenuAction::BOOK_STATS: {
      const uint32_t count = pageCount();
      const int percent = count > 0 ? static_cast<int>(std::min(currentPage + 1, count) * 100ULL / count) : 0;
      BookStatsActivity::SessionContext session;
      if (sessionStartMs > 0) {
        trackViewDwell();
        session.elapsedSecs = readingSecs();
      }
      auto stats = makeUniqueNoThrow<BookStatsActivity>(renderer, mappedInput, displayTitle, book->getCachePath(),
                                                        percent, session);
      if (!stats) {
        LOG_ERR("MANGA", "OOM: BookStatsActivity");
        return;
      }
      ensureSeriesStats();
      if (seriesReady) {
        stats->setSeries(std::string(mangaseries::seriesName(bookPath)), seriesCache,
                         MangaSeriesStats::volumeCount(seriesCache, book->getCachePath()));
      }
      startActivityForResult(std::move(stats), [this](const ActivityResult&) { requestUpdate(); });
      return;
    }
    case MenuAction::TRANSLATE_PAGE:
      openTranslation(false);
      return;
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
        // Reading time reaches the global stats before the book's own go with the folder.
        if (sessionStartMs > 0) {
          if (sessionPauseStartMs > 0) onResume();
          commitReadingTime(0);
          sessionStartMs = 0UL;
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

// This volume's cards; Go to page on one opens the page it was saved on.
void MangaReaderActivity::openFlashcardList() {
  auto cards = makeUniqueNoThrow<FlashcardListActivity>(renderer, mappedInput, book->getCachePath());
  if (!cards) {
    LOG_ERR("MANGA", "OOM: FlashcardListActivity");
    requestUpdate();
    return;
  }
  cards->setPageBook();
  startActivityForResult(std::move(cards), [this](const ActivityResult& result) {
    if (const auto* jump = result.isCancelled ? nullptr : std::get_if<FlashcardJumpResult>(&result.data)) {
      SdDebugLog::log("MANGA", "card go to page %u (%s)", static_cast<unsigned>(jump->spineIndex) + 1,
                      jump->word.c_str());
      {
        RenderLock lock(*this);
        landingCard = jump->word;
        landingPage = jump->spineIndex;
        landingPanel = -2;
        cardMarksStale = true;
      }
      jumpTo(jump->spineIndex, jump->panel);
      return;
    }
    requestUpdate();
  });
}

void MangaReaderActivity::openPageList(const bool toc) {
  if (toc && !book->hasToc()) {
    // Saved beside the page caches, so a replaced volume drops them too (isDerivedCacheFile).
    const std::string thumbDir = SETTINGS.mangaPageThumbs ? book->getCachePath() : std::string();
    startActivityForResultNoThrow<MangaPageListActivity>(
        [this](const ActivityResult& result) {
          if (!result.isCancelled) {
            if (const auto* page = std::get_if<PageResult>(&result.data)) jumpTo(page->page);
          }
          requestUpdate();
        },
        renderer, mappedInput, StrId::STR_MANGA_PAGES, pageCount(),
        std::min(currentPage, pageCount() > 0 ? pageCount() - 1 : 0), thumbDir,
        MangaPageListActivity::ThumbSource{this, &MangaReaderActivity::pageThumbImage});
    return;
  }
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
    char label[48];
    for (const uint32_t key : bookmarks) {
      const uint32_t page = key >> 8;
      const int panel = static_cast<int>(key & 0xFF) - 1;
      if (page <= currentPage) selected = static_cast<int>(entries.size());
      if (panel >= 0) {
        snprintf(label, sizeof(label), tr(STR_PANEL_PLACE_FORMAT), static_cast<unsigned>(panel + 1),
                 static_cast<unsigned>(page + 1));
      } else {
        snprintf(label, sizeof(label), tr(STR_PAGE_NUMBER_FORMAT), static_cast<unsigned>(page + 1));
      }
      entries.push_back({label, page, panel, key});
    }
  }
  auto list = makeUniqueNoThrow<MangaPageListActivity>(
      renderer, mappedInput, toc ? StrId::STR_SELECT_CHAPTER : StrId::STR_BOOKMARKS,
      toc ? StrId::STR_NO_CHAPTERS : StrId::STR_NO_PAGE_BOOKMARKS, std::move(entries), selected);
  if (!list) {
    LOG_ERR("MANGA", "OOM: MangaPageListActivity");
    requestUpdate();
    return;
  }
  if (!toc) list->setRemover({this, &MangaReaderActivity::removeBookmarkFromList});
  startActivityForResult(std::move(list), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      if (const auto* page = std::get_if<PageResult>(&result.data)) {
        jumpTo(page->page, page->panel);
        return;
      }
    }
    requestUpdate();
  });
}

void MangaReaderActivity::removeBookmarkFromList(void* ctx, const uint32_t key) {
  auto* self = static_cast<MangaReaderActivity*>(ctx);
  const auto it = std::lower_bound(self->bookmarks.begin(), self->bookmarks.end(), key);
  if (it == self->bookmarks.end() || *it != key) return;
  self->bookmarks.erase(it);
  self->saveBookmarks();
  SdDebugLog::log("MANGA", "bookmark deleted page=%u panel=%d", static_cast<unsigned>(key >> 8),
                  static_cast<int>(key & 0xFF) - 1);
}

bool MangaReaderActivity::viewBookmarked(const uint32_t page, const int panel) const {
  const auto first = std::lower_bound(bookmarks.begin(), bookmarks.end(), bookmarkKey(page, -1));
  if (first == bookmarks.end() || (*first >> 8) != page) return false;
  // A whole page shows its own mark or any of its panels'; a panel its own or the page's.
  if (panel < 0 || *first == bookmarkKey(page, -1)) return true;
  return std::binary_search(first, bookmarks.end(), bookmarkKey(page, panel));
}

PageTranslationAnchor MangaReaderActivity::translationAnchor() const {
  PageTranslationAnchor anchor;
  if (!book || atEndOfBook()) return anchor;
  const auto panelCount = static_cast<uint32_t>(std::max<size_t>(panels.size(), 1));
  const bool onePanel = viewMode == ViewMode::PanelZoom && currentPanel >= 0;
  anchor.range = {static_cast<uint16_t>(std::min<uint32_t>(currentPage, 0xFFFF)),
                  onePanel ? static_cast<uint32_t>(currentPanel) : 0,
                  onePanel ? static_cast<uint32_t>(currentPanel) + 1 : panelCount};
  const uint32_t count = book->getPageCount();
  anchor.page = static_cast<uint16_t>(std::min<uint32_t>(currentPage + 1, 0xFFFF));
  anchor.pageCount = static_cast<uint16_t>(std::min<uint32_t>(count, 0xFFFF));
  anchor.percent = count > 0 ? static_cast<uint8_t>(std::min<uint32_t>((currentPage + 1) * 100 / count, 100)) : 0;
  if (book->hasToc()) anchor.chapter = book->getToc()[static_cast<size_t>(currentTocIndex())].title;
  anchor.bookPath = book->getFolder();
  anchor.cachePath = book->getCachePath();
  anchor.bookTitle = displayTitle;
  anchor.bookAuthor = book->getAuthor();
  anchor.language = book->getLanguage();
  return anchor;
}

uint8_t MangaReaderActivity::translationCoverage() const {
  if (xlat.empty()) return 0;
  const PageTranslationAnchor anchor = translationAnchor();
  if (!anchor.valid()) return 0;
  const auto& r = anchor.range;
  const auto cover = xlat.coverage(r.spine, r.a, r.b);
  if (cover == page_translation::Coverage::None) return 0;
  if (xlat.anyIncomplete(r.spine, r.a, r.b)) return 3;
  return static_cast<uint8_t>(cover);
}

void MangaReaderActivity::openTranslation(const bool forceLive) {
  std::string source = viewText(false);
  std::string stored = forceLive ? std::string() : viewText(true);
  PageTranslationAnchor anchor = translationAnchor();
  const auto r = anchor.range;
  const auto cover = anchor.valid() ? xlat.coverage(r.spine, r.a, r.b) : page_translation::Coverage::None;
  SdDebugLog::log("MANGA", "translate page=%u panel=%d src=%u stored=%d saved=%d live=%d",
                  static_cast<unsigned>(currentPage), currentPanel, static_cast<unsigned>(source.size()),
                  stored.empty() ? 0 : 1, static_cast<int>(cover), forceLive ? 1 : 0);
  // Back from a saved or new translation: the mark may have changed. Not cancelled = Translate again.
  const auto afterTranslation = [this](const ActivityResult& result) {
    if (book) xlat.load(book->getFolder(), book->getCachePath());
    if (!result.isCancelled) {
      openTranslation(true);
      return;
    }
    requestUpdate();
  };
  if (!forceLive && cover != page_translation::Coverage::None) {
    std::string original;
    std::string translated;
    SavedTranslationInfo info;
    bool read = false;
    {
      RenderLock lock(*this);
      read = PageTranslationStore::readOverlapping(anchor.bookPath, r.spine, r.a, r.b, original, translated, info);
    }
    if (read && !translated.empty()) {
      startActivityForResultNoThrow<EpubReaderTranslationActivity>(
          afterTranslation, renderer, mappedInput, source.empty() ? std::move(original) : std::move(source),
          std::move(translated), false, StrId::STR_TRANSLATE_PAGE, std::move(anchor),
          cover == page_translation::Coverage::Partial, info);
      return;
    }
  }
  if (!stored.empty()) {
    // The converter's translation: shown as it is, not saved again.
    startActivityForResultNoThrow<EpubReaderTranslationActivity>(
        [this](const ActivityResult&) { requestUpdate(); }, renderer, mappedInput, std::move(source), std::move(stored),
        false, StrId::STR_MANGA_TRANSLATION);
    return;
  }
  if (!source.empty() && canTranslateLive()) {
    startActivityForResultNoThrow<EpubReaderTranslationActivity>(afterTranslation, renderer, mappedInput,
                                                                 std::move(source), "", false,
                                                                 StrId::STR_TRANSLATE_PAGE, std::move(anchor));
    return;
  }
  requestUpdate();
}

void MangaReaderActivity::toggleBookmark() {
  if (atEndOfBook()) return;
  // Flips what the bar shows: a panel in zoom is marked alone; a whole page drops every mark on it.
  const int panel = viewMode == ViewMode::PanelZoom ? currentPanel : -1;
  bookmarkRemoved = viewBookmarked(currentPage, panel);
  if (bookmarkRemoved) {
    const auto first = std::lower_bound(bookmarks.begin(), bookmarks.end(), bookmarkKey(currentPage, -1));
    if (panel < 0) {
      auto last = first;
      while (last != bookmarks.end() && (*last >> 8) == currentPage) ++last;
      bookmarks.erase(first, last);
    } else {
      // The panel's own mark, else the page's that it showed.
      const auto own = std::lower_bound(first, bookmarks.end(), bookmarkKey(currentPage, panel));
      bookmarks.erase(own != bookmarks.end() && *own == bookmarkKey(currentPage, panel) ? own : first);
    }
  } else {
    const uint32_t key = bookmarkKey(currentPage, panel);
    bookmarks.insert(std::lower_bound(bookmarks.begin(), bookmarks.end(), key), key);
    SessionTally::bump(SessionTally::get().bookmarks);
  }
  SdDebugLog::log("MANGA", "bookmark %s page=%u panel=%d", bookmarkRemoved ? "removed" : "added",
                  static_cast<unsigned>(currentPage), panel);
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
  // The count's top bit marks panel keys (page << 8 | panel + 1); without it each entry is a page.
  const uint32_t rawCount = readU32(head);
  const bool keyed = (rawCount & kBookmarkKeyedFlag) != 0;
  const uint32_t count = std::min<uint32_t>(rawCount & ~kBookmarkKeyedFlag, 4096);
  bookmarks.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    uint8_t data[4];
    if (f.read(data, sizeof(data)) != sizeof(data)) break;
    const uint32_t value = readU32(data);
    const uint32_t key = keyed ? value : bookmarkKey(value, -1);
    if ((key >> 8) < pageCount()) bookmarks.push_back(key);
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
  writeU32(data, static_cast<uint32_t>(bookmarks.size()) | kBookmarkKeyedFlag);
  f.write(data, sizeof(data));
  for (const uint32_t key : bookmarks) {
    writeU32(data, key);
    f.write(data, sizeof(data));
  }
}

// ---- Progress ----

// 8 bytes, as matcha writes them: page u32 (page count = finished), panel i16, Panels Only,
// panel prefetch armed; then the page count u32 and the Swipe Hint mode.
void MangaReaderActivity::saveProgress() const {
  if (!book) return;
  const uint32_t count = book->getPageCount();
  const bool finished = currentPage >= count || (openedFinished && count > 0 && currentPage == count - 1);
  // Bytes 8-11: the page count, so screens without the open book (Home, Library) can show
  // progress for a .matcha zip, whose panels.idx is not a file on the card.
  uint8_t data[13];
  writeU32(data, finished ? count : currentPage);
  writeU32(data + 8, count);
  const auto panelVal = static_cast<int16_t>(currentPanel);
  memcpy(data + 4, &panelVal, sizeof(panelVal));
  data[6] = panelView;
  data[7] = panelPrefetchArmed ? 1 : 0;
  data[12] = swipeHintMode;
  if (!ProgressFile::writeAtomic(book->getCachePath(), data, sizeof(data))) {
    LOG_ERR("MANGA", "Failed to save progress: page %u", static_cast<unsigned>(currentPage));
  }
}

void MangaReaderActivity::loadProgress() {
  HalFile f;
  if (!Storage.openFileForRead("MANGA", book->getCachePath() + "/progress.bin", f)) return;
  uint8_t data[13] = {};
  const int bytesRead = f.read(data, sizeof(data));
  if (bytesRead < 6) return;
  swipeHintMode = bytesRead >= 13 && data[12] <= kHintOff ? data[12] : kHintBoth;
  currentPage = readU32(data);
  int16_t panelVal = 0;
  memcpy(&panelVal, data + 4, sizeof(panelVal));
  currentPanel = panelVal;
  panelView = bytesRead >= 7 && data[6] <= kPageOnly ? data[6] : kPagesAndPanels;
  // Page Only opens the page whole (a page without a whole image still opens on its panel).
  if (panelView == kPageOnly) currentPanel = -1;
  panelPrefetchArmed = (bytesRead >= 8 && data[7] != 0) || panelsOnly() || currentPanel >= 0;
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
  snprintf(info.title, sizeof(info.title), "%s", displayTitle.c_str());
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
  pageInFramebuffer = false;  // a sub-screen draws over the page
  if (sessionStartMs == 0) return;
  sessionPauseStartMs = millis();
}

void MangaReaderActivity::onResume() {
  cardMarksStale = true;  // a sub-screen may have added or deleted a card
  if (sessionStartMs == 0 || sessionPauseStartMs == 0) return;
  const unsigned long paused = millis() - sessionPauseStartMs;
  sessionStartMs += paused;
  viewShownMs += paused;
  sessionPauseStartMs = 0UL;
}

// A view change closes the last view's dwell: past the idle threshold only the cap counts.
void MangaReaderActivity::trackViewDwell() {
  if (currentPage == dwellPage && currentPanel == dwellPanel) return;
  if (sessionPauseStartMs == 0) {
    sessionIdleExcessSecs += pageIdleExcessSecs(millis() - viewShownMs);
    viewShownMs = millis();
  }
  dwellPage = currentPage;
  dwellPanel = currentPanel;
}

// Session time so far, less the idle cap's share (the view still on screen included).
uint32_t MangaReaderActivity::readingSecs() const {
  const uint32_t wall = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
  const uint32_t excess = sessionIdleExcessSecs + pageIdleExcessSecs(millis() - viewShownMs);
  return wall > excess ? wall - excess : 0;
}

void MangaReaderActivity::commitReadingTime(const uint32_t minDeltaSecs) {
  if (!book || sessionStartMs == 0 || sessionPauseStartMs != 0) return;
  trackViewDwell();
  const uint32_t sessionSecs = readingSecs();
  if (sessionSecs < globalMinSessionSeconds()) return;
  if (sessionSecs <= sessionCommittedSecs) return;
  const uint32_t deltaSecs = sessionSecs - sessionCommittedSecs;
  if (deltaSecs < minDeltaSecs) return;
  ensureSeriesStats();
  sessionLedger.commit(book->getCachePath(), readingStats, deltaSecs);
  sessionCommittedSecs += deltaSecs;
  if (seriesReady && !seriesVolumeNoted) {
    MangaSeriesStats::noteVolume(seriesCache, book->getCachePath());
    seriesVolumeNoted = true;
  }
}

// Built before the first series commit, so the summed past reading never includes this commit.
void MangaReaderActivity::ensureSeriesStats() {
  if (seriesReady || seriesKey == 0 || !book) return;
  seriesCache = mangaseries::cachePath(seriesKey);
  MangaSeriesStats::ensure(seriesCache, std::string(mangaseries::seriesFolder(bookPath)), seriesStats);
  sessionLedger.setSeries(seriesCache, &seriesStats);
  seriesReady = true;
}

void MangaReaderActivity::discardSessionTime() {
  if (!book) return;
  const uint32_t removed = sessionLedger.discard(book->getCachePath(), readingStats);
  SdDebugLog::log("MANGA", "summary skip: removed %lus committed", static_cast<unsigned long>(removed));
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  sessionCommittedSecs = 0;
  inlineReviewBaseSecs = 0;  // the session clock restarts
  sessionIdleExcessSecs = 0;
  viewShownMs = sessionStartMs;
}

int MangaReaderActivity::progressBasisPoints() const {
  const uint32_t count = pageCount();
  if (count == 0) return -1;
  const uint32_t page = std::min(currentPage + 1, count);
  return static_cast<int>(page * 10000ULL / count);
}

bool MangaReaderActivity::sessionSummaryPending() const {
  return !summaryShown && SETTINGS.readingSummary && book && sessionStartMs > 0;
}

bool MangaReaderActivity::onManualSleepRequested() {
  return showSessionSummary([](MangaReaderActivity*) { APP_STATE.requestManualSleep = true; }, /*forSleep=*/true);
}

bool MangaReaderActivity::showSessionSummary(void (*then)(MangaReaderActivity*), const bool forSleep) {
  if (!sessionSummaryPending()) return false;
  ReadingSummaryActivity::Summary s;
  s.choiceOnly = forSleep;
  s.title = displayTitle;
  trackViewDwell();
  s.seconds = readingSecs();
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
  SdDebugLog::log("MANGA", "summary secs=%lu pages=%u bp=%d..%d look=%u cards=%u show=%d sleep=%d",
                  static_cast<unsigned long>(s.seconds), s.pages, s.startBp, s.endBp, s.lookups, s.cardsAdded,
                  worthIt ? 1 : 0, forSleep ? 1 : 0);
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
  if (ignoreBackUntilRelease) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Back)) ignoreBackUntilRelease = false;
    return false;
  }
  if (mappedInput.wasBackGesture()) return false;
  const auto toBrowser = [](MangaReaderActivity* self) { activityManager.goToFileBrowser(self->bookPath.c_str()); };
  const auto toHome = [](MangaReaderActivity* self) { self->onGoHome(); };
  const bool held = mappedInput.isPressed(MappedInputManager::Button::Back) &&
                    mappedInput.getHeldTime() >= ReaderUtils::GO_BACK_OR_HOME_MS;
  const bool tapped = mappedInput.wasReleased(MappedInputManager::Button::Back) &&
                      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS;
  if (!held && !tapped) return false;
  // Short Back goes to the file browser when the setting is on, and a hold to the other one.
  const bool home = held == static_cast<bool>(SETTINGS.backShortToFileBrowser);
  leaveReader(home ? +toHome : +toBrowser);
  return true;
}

// --- Word lookup in speech bubbles ---------------------------------------------------------

namespace {
// Codepoints of a UTF-8 string, line breaks included.
std::vector<uint32_t> decodeUtf8(const std::string& s) {
  std::vector<uint32_t> out;
  out.reserve(s.size() / 2);
  for (size_t b = 0; b < s.size();) {
    const uint32_t cp = utf8DecodeAt(s, b);
    if (cp == 0) break;  // cut-off trailing sequence (or NUL)
    out.push_back(cp);
  }
  return out;
}

bool isUprightDigit(const uint32_t cp) { return cp >= '0' && cp <= '9'; }
bool isBang(const uint32_t cp) { return cp == '!' || cp == '?' || cp == 0xFF01 || cp == 0xFF1F; }

// Start offsets (within `line`) of the cells manga lettering sets the line in: one per character,
// except that in a vertical line a short run of digits ("360") or a doubled !/? is set
// upright in one cell.
// The length a line's cells are spread over when the view's ink was not measured: the OCR box. Its
// width is no guide to the pitch (it often carries slack either side of the lettering).
int lineSpread(const manga::TextBlock& block, const manga::LineBox& lb, const int /*cells*/) {
  return std::max(1, static_cast<int>(block.vertical ? lb.h : lb.w));
}

// Sentence punctuation in a vertical line inks only the top of its cell, so a line ending in one
// ends its ink about half a cell early.
bool isHalfInkPunct(const uint32_t cp) {
  return cp == 0x3001 || cp == 0x3002 || cp == 0xFF0C || cp == 0xFF0E || cp == 0xFF61 || cp == 0xFF64;
}

std::vector<size_t> lineCells(const std::vector<uint32_t>& line, const bool vertical) {
  std::vector<size_t> cells;
  cells.reserve(line.size());
  for (size_t i = 0; i < line.size();) {
    cells.push_back(i);
    if (!vertical) {
      i++;  // a horizontal line is set letter by letter
    } else if (isUprightDigit(line[i])) {
      size_t j = i;
      while (j < line.size() && j - i < 3 && isUprightDigit(line[j])) j++;
      i = j;
    } else if (isBang(line[i]) && i + 1 < line.size() && isBang(line[i + 1])) {
      i += 2;
    } else {
      i++;
    }
  }
  return cells;
}

void appendUtf8(std::string& out, const uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}
}  // namespace

void MangaReaderActivity::applyBookDictLanguage() const {
  // The volume's Language choice, else its tag; without either it is read as Japanese.
  CjkBookPrefs prefs;
  prefs.load(book->getCachePath());
  const std::string tag = prefs.effectiveLanguage(book->getLanguage());
  const CjkScript script = tag.empty() ? CjkScript::Japanese : cjk::scriptForLanguage(tag);
  DictIndex::setLanguageFolder(DictIndex::installedFolderFor(cjk::dictFolderFor(tag, script)));
  const DictLang lang = script == CjkScript::Japanese ? DictLang::Japanese
                        : script == CjkScript::None   ? DictLang::Other
                                                      : DictLang::Chinese;
  applyBookDictLang(static_cast<uint8_t>(lang));
}

std::vector<const manga::TextBlock*> MangaReaderActivity::viewTextBlocks() const {
  std::vector<const manga::TextBlock*> blocks;
  const bool onPanel =
      viewMode == ViewMode::PanelZoom && currentPanel >= 0 && currentPanel < static_cast<int>(panels.size());
  for (int i = 0; i < static_cast<int>(panels.size()); i++) {
    if (onPanel && i != currentPanel) continue;
    const auto& panel = panels[static_cast<size_t>(i)];
    for (const auto& tb : panel.textBlocks) {
      // The converter can give a panel a block from outside it (a caption along the page edge):
      // on the zoomed panel that text is off the picture, so it cannot be held or stepped to.
      // Block boxes are page rects only from v3, which also records the crop.
      if (onPanel && panel.cropW > 0 && panel.cropH > 0) {
        const int cx = tb.x + tb.w / 2;
        const int cy = tb.y + tb.h / 2;
        if (cx < panel.cropX || cy < panel.cropY || cx >= panel.cropX + panel.cropW ||
            cy >= panel.cropY + panel.cropH) {
          continue;
        }
      }
      blocks.push_back(&tb);
    }
  }
  return blocks;
}

bool MangaReaderActivity::holdTarget(const int x, const int y, int& glyph) const {
  const HoldMap& m = displayedMap;
  if (!m.valid || m.dw <= 0 || m.dh <= 0) return false;
  if (x < m.dx || y < m.dy || x >= m.dx + m.dw || y >= m.dy + m.dh) return false;
  const int px = m.sx + static_cast<int>(static_cast<int64_t>(x - m.dx) * m.sw / m.dw);
  const int py = m.sy + static_cast<int>(static_cast<int64_t>(y - m.dy) * m.sh / m.dh);

  const auto blocks = viewTextBlocks();
  int bestBlock = -1;
  int bestLine = -1;
  size_t bestFlat = 0;
  int bestDistance = INT_MAX;
  size_t flat = 0;
  for (size_t b = 0; b < blocks.size(); b++) {
    const auto& lines = blocks[b]->lines;
    for (size_t l = 0; l < lines.size(); l++, flat++) {
      const auto& lb = lines[l];
      // A measured column reaches as far as its ink, which may run past its OCR box.
      int top = lb.y;
      int bottom = lb.y + lb.h;
      int left = lb.x;
      int right = lb.x + lb.w;
      int measured = 0;
      if (const uint16_t* ink = inkBoundsFor(flat, measured)) {
        int& lo = blocks[b]->vertical ? top : left;
        int& hi = blocks[b]->vertical ? bottom : right;
        lo = std::min<int>(lo, ink[0]);
        hi = std::max<int>(hi, ink[measured]);
      }
      const int ddx = px < left ? left - px : (px >= right ? px - (right - 1) : 0);
      const int ddy = py < top ? top - py : (py >= bottom ? py - (bottom - 1) : 0);
      const int distance = std::max(ddx, ddy);
      if (distance < bestDistance) {
        bestDistance = distance;
        bestBlock = static_cast<int>(b);
        bestLine = static_cast<int>(l);
        bestFlat = flat;
      }
    }
  }
  if (bestBlock < 0) return false;
  const auto& block = *blocks[bestBlock];
  const auto& lb = block.lines[bestLine];
  // Within about a character of a line the intent is clear; further out is artwork.
  const int cellSize = block.vertical ? lb.w : lb.h;
  if (bestDistance > std::max(8, cellSize)) return false;

  // Where this line starts among the view's characters (line breaks not counted).
  int base = 0;
  for (int b = 0; b < bestBlock; b++) {
    const auto cps = decodeUtf8(blocks[b]->text);
    base += static_cast<int>(std::count_if(cps.begin(), cps.end(), [](const uint32_t cp) { return cp != '\n'; }));
  }
  std::vector<uint32_t> line;
  int lineIndex = 0;
  for (const uint32_t cp : decodeUtf8(block.text)) {
    if (cp == '\n') {
      if (lineIndex == bestLine) break;
      lineIndex++;
      continue;
    }
    if (lineIndex == bestLine) {
      line.push_back(cp);
    } else {
      base++;
    }
  }
  if (line.empty()) return false;

  const auto cells = lineCells(line, block.vertical);
  int measured = static_cast<int>(cells.size());
  const uint16_t* ink = inkBoundsFor(bestFlat, measured);
  int cell = 0;
  if (ink) {
    const int along = block.vertical ? py : px;
    while (cell + 1 < measured && along >= ink[cell + 1]) cell++;
  } else {
    const int along = block.vertical ? py - lb.y : px - lb.x;
    const int length = lineSpread(block, lb, static_cast<int>(cells.size()));
    cell = std::clamp(static_cast<int>(static_cast<int64_t>(along) * static_cast<int64_t>(cells.size()) / length), 0,
                      static_cast<int>(cells.size()) - 1);
  }
  glyph = base + static_cast<int>(cells[cell]);
  return true;
}

bool MangaReaderActivity::buildViewCells(const std::vector<const manga::TextBlock*>& blocks, std::string& text,
                                         std::vector<uint32_t>& cps, std::vector<GlyphCell>& cells,
                                         std::vector<std::string>& blockText, const bool withInk) const {
  // Every character gets the cell it is set in: the measured ink when there is some, else a
  // line's length split evenly into its cells.
  blockText.reserve(blocks.size());
  bool anyGeometry = false;
  size_t flatBase = 0;
  for (size_t b = 0; b < blocks.size(); b++) {
    const auto& block = *blocks[b];
    const size_t blockFlat = flatBase;
    flatBase += block.lines.size();
    if (!text.empty()) text += WordSelectionScan::kBlockSeparator;
    text += block.text;
    std::string flat;
    std::vector<uint32_t> line;
    int lineIndex = 0;
    auto flushLine = [&] {
      if (line.empty()) return;
      const bool hasBox = lineIndex < static_cast<int>(block.lines.size());
      const auto starts = lineCells(line, block.vertical);
      const int n = static_cast<int>(starts.size());
      for (int k = 0; k < n; k++) {
        const size_t end = k + 1 < n ? starts[k + 1] : line.size();
        GlyphCell cell;
        if (hasBox) {
          const auto& lb = block.lines[lineIndex];
          cell.block = static_cast<int16_t>(b);
          cell.line = static_cast<int16_t>(lineIndex);
          int measured = n;
          const uint16_t* ink = withInk ? inkBoundsFor(blockFlat + static_cast<size_t>(lineIndex), measured) : nullptr;
          if (ink && !block.vertical) {
            cell.y = lb.y;
            cell.h = lb.h;
            cell.x = ink[k];
            cell.w = static_cast<uint16_t>(std::max(1, ink[k + 1] - ink[k]));
          } else if (ink) {
            cell.x = lb.x;
            cell.w = lb.w;
            cell.y = ink[k];
            cell.h = static_cast<uint16_t>(std::max(1, ink[k + 1] - ink[k]));
          } else if (block.vertical) {
            const int spread = lineSpread(block, lb, n);
            cell.x = lb.x;
            cell.w = lb.w;
            cell.y = static_cast<uint16_t>(lb.y + k * spread / n);
            cell.h = static_cast<uint16_t>(std::max(1, (k + 1) * spread / n - k * spread / n));
          } else {
            cell.y = lb.y;
            cell.h = lb.h;
            cell.x = static_cast<uint16_t>(lb.x + k * lb.w / n);
            cell.w = static_cast<uint16_t>(std::max(1, (k + 1) * lb.w / n - k * lb.w / n));
          }
          anyGeometry = true;
        }
        for (size_t g = starts[k]; g < end; g++) cells.push_back(cell);
      }
      cps.insert(cps.end(), line.begin(), line.end());
      line.clear();
    };
    for (const uint32_t cp : decodeUtf8(block.text)) {
      if (cp == '\n') {
        flushLine();
        lineIndex++;
      } else {
        line.push_back(cp);
        appendUtf8(flat, cp);
      }
    }
    flushLine();
    blockText.push_back(std::move(flat));
  }
  return anyGeometry;
}

namespace {
// The place's page and panel: its last number is the 1-based page, the one before it (when there
// is one) the 1-based panel, whatever words the translation sets round them.
void parseMangaPlace(const char* field, const int len, int& page, int& panel) {
  int end = len;
  const auto numberBefore = [field, &end]() {
    while (end > 0 && (field[end - 1] < '0' || field[end - 1] > '9')) end--;
    int start = end;
    while (start > 0 && field[start - 1] >= '0' && field[start - 1] <= '9' && end - start < 6) start--;
    int value = 0;
    for (int i = start; i < end; i++) value = value * 10 + (field[i] - '0');
    const bool found = start < end;
    end = start;
    return found ? value : 0;
  };
  page = numberBefore();
  panel = numberBefore();
}

bool isCjk(const uint32_t cp) { return cp >= 0x3040 && cp <= 0x9FFF; }
}  // namespace

void MangaReaderActivity::refreshCardMarks(const uint32_t page, const int panel) {
  // The landing frame lasts for the view the jump opened.
  if (!landingCard.empty()) {
    if (page != landingPage || (landingPanel != -2 && landingPanel != panel)) {
      landingCard.clear();
      landingBoxes.clear();
    } else {
      landingPanel = panel;
    }
  }
  if ((!SETTINGS.lookupUnderline && landingCard.empty()) || !book) {
    cardMarks.clear();
    cardUnderlines.clear();
    landingBoxes.clear();
    return;
  }
  if (!cardMarksStale.exchange(false) && cardMarksPage == page && cardMarksPanel == panel) {
    // Same view: only the screen mapping may have changed (a turn, a zoom).
  } else {
    cardMarksPage = page;
    cardMarksPanel = panel;
    cardMarks.clear();
    struct Ctx {
      uint32_t page;
      std::vector<CardMark> found;  // candidates: word + excerpt; matched against the text below
    } ctx{page, {}};
    FlashcardDeck::forEachCardAnchor(
        book->getCachePath(),
        [](void* raw, const char* word, const int wordLen, const char* title, const int titleLen, int, int,
           const char* excerpt, const int excerptLen) {
          auto* c = static_cast<Ctx*>(raw);
          int placePage = 0;
          int placePanel = 0;
          parseMangaPlace(title, titleLen, placePage, placePanel);
          if (placePage <= 0 || static_cast<uint32_t>(placePage - 1) != c->page || c->found.size() >= 64) return true;
          CardMark m;
          m.word.assign(word, static_cast<size_t>(wordLen));
          m.excerpt.assign(excerpt, static_cast<size_t>(std::max(0, excerptLen)));
          c->found.push_back(std::move(m));
          return true;
        },
        &ctx);
    if (!ctx.found.empty()) {
      std::string text;
      std::vector<uint32_t> cps;
      std::vector<GlyphCell> cells;
      std::vector<std::string> blockText;
      buildViewCells(viewTextBlocks(), text, cps, cells, blockText);
      // The card's word as the page prints it: the word itself, else its form in the excerpt, else
      // (a Japanese word saved in its dictionary form) its stem, down to two characters.
      // The bubble the card was saved from: its excerpt is that bubble's text.
      int homeBlock = -1;
      const auto findIn = [&](const std::vector<uint32_t>& needle, uint16_t& at) {
        if (needle.empty() || needle.size() > cps.size()) return false;
        bool found = false;
        for (size_t i = 0; i + needle.size() <= cps.size(); i++) {
          if (!std::equal(needle.begin(), needle.end(), cps.begin() + static_cast<std::ptrdiff_t>(i))) continue;
          if (cells[i].block != cells[i + needle.size() - 1].block) continue;  // across two bubbles
          if (!found || cells[i].block == homeBlock) at = static_cast<uint16_t>(i);
          found = true;
          if (homeBlock < 0 || cells[i].block == homeBlock) return true;
        }
        return found;
      };
      cardMarks.reserve(ctx.found.size());
      for (auto& m : ctx.found) {
        homeBlock = -1;
        for (size_t b = 0; b < blockText.size() && !m.excerpt.empty(); b++) {
          if (blockText[b] == m.excerpt) {
            homeBlock = static_cast<int>(b);
            break;
          }
        }
        std::vector<uint32_t> needle = decodeUtf8(m.word);
        uint16_t at = 0;
        bool hit = findIn(needle, at);
        if (!hit) {
          int surfaceLen = 0;
          const char* surface =
              FlashcardDeck::findSurfaceForm(m.word.c_str(), static_cast<int>(m.word.size()), m.excerpt.c_str(),
                                             static_cast<int>(m.excerpt.size()), &surfaceLen);
          if (surface && surfaceLen > 0) {
            needle = decodeUtf8(std::string(surface, static_cast<size_t>(surfaceLen)));
            hit = findIn(needle, at);
          }
        }
        if (!hit) {
          needle = decodeUtf8(m.word);
          while (!hit && needle.size() > 2 && isCjk(needle.front())) {
            needle.pop_back();
            hit = findIn(needle, at);
          }
        }
        if (!hit) continue;
        m.glyph = at;
        m.len = static_cast<uint16_t>(needle.size());
        cardMarks.push_back(std::move(m));
      }
    }
    SdDebugLog::log("MANGA", "card marks page=%u panel=%d candidates=%u shown=%u", static_cast<unsigned>(page), panel,
                    static_cast<unsigned>(ctx.found.size()), static_cast<unsigned>(cardMarks.size()));
  }

  layoutCardUnderlines();
}

void MangaReaderActivity::layoutCardUnderlines() {
  // Screen rects: a line along each line the word is set on, left of a vertical column and
  // under a horizontal line.
  cardUnderlines.clear();
  landingBoxes.clear();
  const HoldMap& m = displayedMap;
  if (cardMarks.empty() || !m.valid || m.sw <= 0 || m.sh <= 0) return;
  const auto blocks = viewTextBlocks();
  std::string text;
  std::vector<uint32_t> cps;
  std::vector<GlyphCell> cells;
  std::vector<std::string> blockText;
  if (!buildViewCells(blocks, text, cps, cells, blockText)) return;
  auto toX = [&](int px) { return m.dx + static_cast<int>(static_cast<int64_t>(px - m.sx) * m.dw / m.sw); };
  auto toY = [&](int py) { return m.dy + static_cast<int>(static_cast<int64_t>(py - m.sy) * m.dh / m.sh); };
  // A line's ink edge on the underline side, when this view's ink is measured.
  const bool inkLive = inkKey == currentInkKey();
  std::vector<uint16_t> lineBase;  // flat index of each block's first line
  lineBase.reserve(blocks.size());
  for (size_t b = 0, flat = 0; b < blocks.size(); flat += blocks[b]->lines.size(), b++) {
    lineBase.push_back(static_cast<uint16_t>(flat));
  }
  const auto inkEdge = [&](const int block, const int line) -> int {
    if (!inkLive || block < 0 || block >= static_cast<int>(lineBase.size()) || line < 0) return -1;
    const size_t flat = lineBase[static_cast<size_t>(block)] + static_cast<size_t>(line);
    return flat < inkEdgeAt.size() && inkEdgeAt[flat] != kNoInk ? inkEdgeAt[flat] : -1;
  };
  constexpr int kGap = 1;
  constexpr int kThick = 2;
  // The nearest edge of any other line of the view past `edge` (left of a vertical column, below a
  // horizontal line) that overlaps [lo, hi) across it; -1 = none.
  const auto nextLineEdge = [&blocks](const bool vertical, const int edge, const int lo, const int hi) {
    int best = -1;
    for (const auto* block : blocks) {
      for (const auto& lb : block->lines) {
        const int near = vertical ? lb.x + lb.w : lb.y;
        const int a = vertical ? lb.y : lb.x;
        const int b = a + (vertical ? lb.h : lb.w);
        if (b <= lo || a >= hi) continue;
        if (vertical ? near > edge : near < edge) continue;
        if (best < 0 || (vertical ? near > best : near < best)) best = near;
      }
    }
    return best;
  };
  for (const auto& mark : cardMarks) {
    size_t g = mark.glyph;
    const size_t end = std::min(cells.size(), static_cast<size_t>(mark.glyph) + mark.len);
    while (g < end) {
      const GlyphCell& first = cells[g];
      if (first.block < 0) {
        g++;
        continue;
      }
      int x1 = first.x, y1 = first.y, x2 = first.x + first.w, y2 = first.y + first.h;
      size_t h = g + 1;
      while (h < end && cells[h].block == first.block && cells[h].line == first.line) {
        x1 = std::min<int>(x1, cells[h].x);
        y1 = std::min<int>(y1, cells[h].y);
        x2 = std::max<int>(x2, cells[h].x + cells[h].w);
        y2 = std::max<int>(y2, cells[h].y + cells[h].h);
        h++;
      }
      const bool vertical = blocks[static_cast<size_t>(first.block)]->vertical;
      int sx1 = toX(x1), sy1 = toY(y1), sx2 = toX(x2), sy2 = toY(y2);
      // The OCR box carries slack round the lettering: the line goes beside the printed ink. The
      // landing frame keeps the box.
      const int bx1 = sx1, by2 = sy2;
      const int edgeDiag = inkEdge(first.block, first.line);
      if (const int edge = edgeDiag; edge >= 0) {
        if (vertical && toX(edge) > sx1 && toX(edge) < sx2) sx1 = toX(edge);
        if (!vertical && toY(edge) < sy2 && toY(edge) > sy1) sy2 = toY(edge);
      }
      if (!landingCard.empty() && mark.word == landingCard) {
        constexpr int kPad = 3;  // as the selection outline
        landingBoxes.push_back({static_cast<int16_t>(bx1 - kPad), static_cast<int16_t>(sy1 - kPad),
                                static_cast<int16_t>(sx2 - bx1 + 2 * kPad),
                                static_cast<int16_t>(by2 - sy1 + 2 * kPad)});
      }
      // Beside the word as the book reader marks it (VerticalPageMarks, PageMarks): left of a
      // vertical column, clear of its furigana on the right, and under a horizontal line; 1 px
      // from the text, or centred in the gap to the next line when that is narrow.
      const int next = vertical ? nextLineEdge(true, x1, y1, y2) : nextLineEdge(false, y2, x1, x2);
      int thick = kThick;
      int pos = vertical ? sx1 - kGap - thick : sy2 + kGap;
      if (next >= 0) {
        const int gap = vertical ? sx1 - toX(next) : toY(next) - sy2;
        if (gap < kGap * 2 + thick + 2) {
          thick = gap >= 5 ? 2 : 1;
          pos = vertical ? toX(next) + std::max(0, gap - thick) / 2 : sy2 + std::max(0, gap - thick) / 2;
        }
      }
      SdDebugLog::log("ULDIAG",
                      "%s v=%d blk=%d ln=%d box=%d,%d-%d,%d edge=%d next=%d pos=%d thick=%d map=%d,%d %dx%d "
                      "scr=%dx%d rot=%d",
                      mark.word.c_str(), vertical ? 1 : 0, first.block, first.line, bx1, sy1, sx2, by2,
                      edgeDiag >= 0 ? (vertical ? toX(edgeDiag) : toY(edgeDiag)) : -1, next, pos, thick, m.dx, m.dy,
                      m.dw, m.dh, renderer.getScreenWidth(), renderer.getScreenHeight(), displayedRotated ? 1 : 0);
      if (vertical) {
        cardUnderlines.push_back({static_cast<int16_t>(pos), static_cast<int16_t>(sy1), static_cast<int16_t>(thick),
                                  static_cast<int16_t>(std::max(1, sy2 - sy1))});
      } else {
        cardUnderlines.push_back({static_cast<int16_t>(sx1), static_cast<int16_t>(pos),
                                  static_cast<int16_t>(std::max(1, sx2 - sx1)), static_cast<int16_t>(thick)});
      }
      g = h;
    }
  }
}

// A turned view turns up and down: the next view is a swipe up, marked by a solid grab handle over
// the bottom of the picture, where it comes from, as a phone marks a sheet pulled up from its edge;
// the way back by a hollow one over the top. The renderer is turned, so the upright bottom is the
// right edge here and the top the left. A white halo keeps both clear on dark art.
void MangaReaderActivity::drawSwipeHandle() const {
  const HoldMap& m = displayedMap;
  if (drawSpec.swipeHint != 0 || swipeHintMode == kHintOff || !displayedRotated || !m.valid || m.dw <= 0 || m.dh <= 0) {
    return;
  }
  constexpr int kLen = 96;
  constexpr int kThick = 5;
  constexpr int kInset = 6;  // from the picture's edge
  constexpr int kHalo = 2;
  const int len = std::min(kLen, m.dh / 2);
  const int y = m.dy + (m.dh - len) / 2;
  // Over a picture night mode stores inverted, black is drawn as white so it shows black, as the
  // card underline is.
  const bool ink = !renderer.picturesPreInverted();
  const auto halo = [&](const int x) {
    renderer.fillRoundedRect(x - kHalo, y - kHalo, kThick + 2 * kHalo, len + 2 * kHalo, (kThick + 2 * kHalo) / 2,
                             ink ? White : Black);
  };
  if (swipeHintMode != kHintBackOnly) {
    const int x = m.dx + m.dw - kInset - kThick;
    halo(x);
    renderer.fillRoundedRect(x, y, kThick, len, kThick / 2, ink ? Black : White);
  }
  if (swipeHintMode != kHintNextOnly) {
    const int x = m.dx + kInset;
    halo(x);
    renderer.drawRoundedRect(x, y, kThick, len, 1, kThick / 2, ink);
  }
}

void MangaReaderActivity::drawCardUnderlines() const {
  // A turned view's renderer is already turned: the rects are in its frame, as the outline's are.
  // Dotted as the EPUB reader marks looked-up words (PageMarks): 2 px on, 2 px off.
  constexpr int kDot = 2;
  // Over a picture night mode stores inverted, black is drawn as white so it shows black.
  const bool ink = !renderer.picturesPreInverted();
  if (!SETTINGS.lookupUnderline) return;  // marks found only for a card's landing frame
  const bool diag = renderer.getRenderMode() == GfxRenderer::BW;
  for (const auto& r : cardUnderlines) {
    const bool alongY = r.h > r.w;
    const int length = alongY ? r.h : r.w;
    if (diag) {
      int dark = 0;
      for (int y = r.y; y < r.y + r.h; y++) {
        for (int x = r.x; x < r.x + r.w; x++) dark += renderer.readPixel(x, y) == ink ? 1 : 0;
      }
      SdDebugLog::log("ULDIAG", "draw at=%d,%d %dx%d dark=%d/%d", r.x, r.y, r.w, r.h, dark, r.w * r.h);
    }
    // A white rim keeps the dots readable over dark art or a bubble's border.
    renderer.fillRect(r.x - 1, r.y - 1, r.w + 2, r.h + 2, !ink);
    for (int at = 0; at < length; at += 2 * kDot) {
      const int run = std::min(kDot, length - at);
      if (alongY) {
        renderer.fillRect(r.x, r.y + at, r.w, run, ink);
      } else {
        renderer.fillRect(r.x + at, r.y, run, r.h, ink);
      }
    }
  }
}

int MangaReaderActivity::cardMarkAt(const int glyph) const {
  for (size_t i = 0; i < cardMarks.size(); i++) {
    if (glyph >= cardMarks[i].glyph && glyph < cardMarks[i].glyph + cardMarks[i].len) return static_cast<int>(i);
  }
  return -1;
}

// A hold on a card's underlined word selects it whole, as EPUB does, so the gloss box shows the
// card's entry; the definition page offers Delete.
void MangaReaderActivity::selectCardWord(const int mark, const int glyph) {
  int first = -1;
  int len = 0;
  {
    RenderLock lock(*this);
    if (mark < 0 || mark >= static_cast<int>(cardMarks.size())) return;
    first = cardMarks[static_cast<size_t>(mark)].glyph;
    len = cardMarks[static_cast<size_t>(mark)].len;
    SdDebugLog::log("MANGA", "card word hold: %s", cardMarks[static_cast<size_t>(mark)].word.c_str());
  }
  if (!enterWordSelect(glyph)) return;
  const int lo = wordAtGlyph(first);
  const int hi = wordAtGlyph(first + std::max(1, len) - 1);
  if (lo >= 0 && hi > lo) {
    RenderLock lock(*this);
    selectAnchor = lo;
    selectCursor = hi;
    phraseTapRanging = false;
  }
  if (gloss) {
    requestUpdate();
  } else {
    lookUpSelectedWord();
  }
}

MangaReaderActivity::InkKey MangaReaderActivity::currentInkKey() const {
  const bool onPanel =
      viewMode == ViewMode::PanelZoom && currentPanel >= 0 && currentPanel < static_cast<int>(panels.size());
  const HoldMap& m = displayedMap;
  InkKey key;
  key.page = currentPage;
  key.panel = onPanel ? currentPanel : -1;
  key.dx = m.dx;
  key.dy = m.dy;
  key.dw = m.dw;
  key.dh = m.dh;
  return key;
}

const uint16_t* MangaReaderActivity::inkBoundsFor(const size_t flatLine, int& cells) const {
  if (flatLine >= inkLineAt.size() || inkLineAt[flatLine] == kNoInk || !(inkKey == currentInkKey())) return nullptr;
  const uint16_t* at = inkBounds.data() + inkLineAt[flatLine];
  if (cells > 0 && cells != at[0]) return nullptr;
  cells = at[0];
  return at + 1;
}

bool MangaReaderActivity::measureViewInk() {
  const HoldMap& m = displayedMap;
  if (!m.valid || m.sw <= 0 || m.sh <= 0 || m.dw <= 0 || m.dh <= 0) return false;
  const InkKey key = currentInkKey();
  if (key == inkKey) return false;
  inkKey = key;
  inkLineAt.clear();
  inkBounds.clear();
  inkEdgeAt.clear();
  const auto blocks = viewTextBlocks();
  size_t lineCount = 0;
  for (const auto* block : blocks) lineCount += block->lines.size();
  if (lineCount == 0 || lineCount >= kNoInk) return true;
  inkLineAt.assign(lineCount, kNoInk);
  inkEdgeAt.assign(lineCount, kNoInk);
  inkBounds.reserve(lineCount * 12);

  const auto toX = [&](int px) { return m.dx + static_cast<int>(static_cast<int64_t>(px - m.sx) * m.dw / m.sw); };
  const auto toY = [&](int py) { return m.dy + static_cast<int>(static_cast<int64_t>(py - m.sy) * m.dh / m.sh); };
  const auto toPageY = [&](int sy) { return m.sy + static_cast<int>(static_cast<int64_t>(sy - m.dy) * m.sh / m.dh); };
  const auto toPageX = [&](int sx) { return m.sx + static_cast<int>(static_cast<int64_t>(sx - m.dx) * m.sw / m.dw); };
  std::vector<uint8_t> profile;  // black pixels per screen row across the column
  const bool flipped = renderer.picturesPreInverted();
  int measuredLines = 0;
  int verticalLines = 0;

  // A vertical line's ink: the rows of the column the lettering darkens inside the OCR box, followed
  // past its ends (OCR boxes often stop a character short) by at most about a character, across gaps
  // shorter than half a character, then cut at the emptiest row near each step.
  const auto measure = [&](const manga::LineBox& lb, const std::vector<uint32_t>& line,
                           const std::vector<size_t>& starts, const size_t flat) {
    verticalLines++;
    const int n = static_cast<int>(starts.size());
    const int cx1 = toX(lb.x);
    const int cx2 = toX(lb.x + lb.w);
    const int colW = cx2 - cx1;
    if (n <= 0 || colW < 6) return;
    const int xa = cx1 + colW / 10;
    const int xb = std::min(cx2 - colW / 10, xa + 255);
    const int boxTop = std::max(m.dy, toY(lb.y));
    const int boxBottom = std::min(m.dy + m.dh, toY(lb.y + lb.h));
    if (boxBottom - boxTop < n * 2) return;
    const int boxPitch = std::max((boxBottom - boxTop) / n, colW / 2);
    const int reach = boxPitch * 13 / 10;
    const int maxGap = std::max(2, boxPitch * 9 / 20);
    const int ya = std::max(m.dy, boxTop - reach - maxGap);
    const int yb = std::min(m.dy + m.dh, boxBottom + reach + maxGap);
    const int rows = yb - ya;
    if (rows < 4) return;
    profile.assign(static_cast<size_t>(rows), 0);
    for (int r = 0; r < rows; r++) {
      int count = 0;
      for (int x = xa; x < xb; x++) count += renderer.readPixel(x, ya + r) != flipped ? 1 : 0;
      profile[static_cast<size_t>(r)] = static_cast<uint8_t>(count);
    }
    const int inkMin = std::max(1, (xb - xa) / 12);
    const auto inked = [&](const int r) { return profile[static_cast<size_t>(r)] >= inkMin; };
    int s = -1;
    int e = -1;
    for (int r = boxTop - ya; r < boxBottom - ya; r++) {
      if (!inked(r)) continue;
      if (s < 0) s = r;
      e = r + 1;
    }
    if (s < 0 || e - s < n * 2) return;
    // Each run of ink past the box is taken only when it is glyph tall: a bubble's edge or a speed
    // line crossing the column is a few rows.
    const int minRun = std::max(3, boxPitch / 4);
    for (int r = e, gap = 0; r < std::min(rows, boxBottom - ya + reach) && gap <= maxGap;) {
      if (!inked(r)) {
        gap++;
        r++;
        continue;
      }
      int q = r;
      while (q < rows && inked(q)) q++;
      if (q - r < minRun) break;
      e = q;
      r = q;
      gap = 0;
    }
    for (int r = s - 1, gap = 0; r >= std::max(0, boxTop - ya - reach) && gap <= maxGap;) {
      if (!inked(r)) {
        gap++;
        r--;
        continue;
      }
      int q = r;
      while (q >= 0 && inked(q)) q--;
      if (r - q < minRun) break;
      s = q + 1;
      r = q;
      gap = 0;
    }

    inkLineAt[flat] = static_cast<uint16_t>(inkBounds.size());
    inkBounds.push_back(static_cast<uint16_t>(n));
    inkBounds.push_back(static_cast<uint16_t>(std::max(0, toPageY(ya + s))));
    // Weights in half cells: a closing 。 or 、 inks half its cell.
    const auto weight = [&](const int k) {
      const size_t at = starts[static_cast<size_t>(k)];
      const bool single = (k + 1 < n ? starts[static_cast<size_t>(k + 1)] : line.size()) == at + 1;
      return single && isHalfInkPunct(line[at]) ? 1 : 2;
    };
    int weightLeft = 0;
    for (int k = 0; k < n; k++) weightLeft += weight(k);
    int prev = s;
    for (int k = 1; k < n; k++) {
      // What is left of the line shared among the cells left by weight, the cut at the emptiest row
      // near that step (the middle of an empty run), so a narrow っ does not push the rest.
      const int w = weight(k - 1);
      const int pitch = (e - prev) * w / std::max(1, weightLeft);
      weightLeft -= w;
      const int ideal = prev + pitch;
      const int window = std::max(1, pitch * 2 / 5);
      const int lo = std::max(prev + std::max(1, pitch / 3), ideal - window);
      const int hi = std::min(e - 1, ideal + window);
      int best = std::clamp(ideal, prev + 1, std::max(prev + 1, e - 1));
      if (lo <= hi) {
        int bestInk = INT_MAX;
        int bestDistance = INT_MAX;
        for (int r = lo; r <= hi; r++) {
          const int ink = profile[static_cast<size_t>(r)];
          const int distance = std::abs(r - ideal);
          if (ink < bestInk || (ink == bestInk && distance < bestDistance)) {
            bestInk = ink;
            bestDistance = distance;
            best = r;
          }
        }
        int runLo = best;
        int runHi = best;
        while (runLo - 1 >= lo && profile[static_cast<size_t>(runLo - 1)] == bestInk) runLo--;
        while (runHi + 1 <= hi && profile[static_cast<size_t>(runHi + 1)] == bestInk) runHi++;
        best = (runLo + runHi + 1) / 2;
      }
      inkBounds.push_back(static_cast<uint16_t>(std::max(0, toPageY(ya + best))));
      prev = best;
    }
    inkBounds.push_back(static_cast<uint16_t>(std::max(0, toPageY(ya + e))));
    measuredLines++;
    // The column's left ink edge, across its measured rows: the first screen column holding a few
    // black pixels (one is a speck).
    for (int x = cx1; x < cx2; x++) {
      int count = 0;
      for (int y = ya + s; y < ya + e && count < 2; y++) count += renderer.readPixel(x, y) != flipped ? 1 : 0;
      if (count >= 2) {
        inkEdgeAt[flat] = static_cast<uint16_t>(std::max(0, toPageX(x)));
        break;
      }
    }
  };

  // A horizontal line's words: the columns its lettering darkens, split at the widest blank runs,
  // one per space. Lettering is proportional, so only the words are placed by ink; the letters of
  // a word share its span evenly.
  std::vector<uint16_t> colProfile;  // black pixels per screen column across the line
  std::vector<int16_t> gapAt;        // blank runs: start, end (screen x), pairs
  int horizontalLines = 0;
  const auto measureHorizontal = [&](const manga::LineBox& lb, const std::vector<uint32_t>& line, const size_t flat) {
    horizontalLines++;
    const int n = static_cast<int>(line.size());
    if (n == 0 || line.front() == ' ' || line.back() == ' ') return;
    const int bx1 = std::max(m.dx, toX(lb.x));
    const int bx2 = std::min(m.dx + m.dw, toX(lb.x + lb.w));
    const int by1 = toY(lb.y);
    const int lineH = toY(lb.y + lb.h) - by1;
    if (lineH < 5 || bx2 - bx1 < n) return;
    // The middle rows only: ascenders and descenders of the lines above and below stay out.
    const int ya = by1 + lineH / 5;
    const int yb = std::min(by1 + lineH - lineH / 5, ya + 255);
    const int reach = lineH;
    const int maxGap = std::max(2, lineH * 2 / 5);
    const int xa = std::max(m.dx, bx1 - reach);
    const int xb = std::min(m.dx + m.dw, bx2 + reach);
    const int cols = xb - xa;
    if (cols < 4) return;
    colProfile.assign(static_cast<size_t>(cols), 0);
    for (int c = 0; c < cols; c++) {
      int count = 0;
      for (int y = ya; y < yb; y++) count += renderer.readPixel(xa + c, y) != flipped ? 1 : 0;
      colProfile[static_cast<size_t>(c)] = static_cast<uint16_t>(count);
    }
    const auto inked = [&](const int c) { return colProfile[static_cast<size_t>(c)] > 0; };
    int s = -1;
    int e = -1;
    for (int c = bx1 - xa; c < bx2 - xa; c++) {
      if (!inked(c)) continue;
      if (s < 0) s = c;
      e = c + 1;
    }
    if (s < 0) return;
    for (int c = e, gap = 0; c < cols && gap <= maxGap; c++) {
      if (inked(c)) {
        e = c + 1;
        gap = 0;
      } else {
        gap++;
      }
    }
    for (int c = s - 1, gap = 0; c >= 0 && gap <= maxGap; c--) {
      if (inked(c)) {
        s = c;
        gap = 0;
      } else {
        gap++;
      }
    }
    // Words: runs of characters between spaces (a run of spaces is one gap).
    int words = 0;
    for (int i = 0; i < n; i++) {
      if (line[static_cast<size_t>(i)] != ' ' && (i == 0 || line[static_cast<size_t>(i - 1)] == ' ')) words++;
    }
    const int needed = words - 1;
    gapAt.clear();
    if (needed > 0) {
      // The blank runs inside the ink, widest first; the gaps between words must stand clear of
      // the widest gap inside a word, or the split is a guess.
      std::vector<int16_t> runs;  // width, start, end triples
      runs.reserve(static_cast<size_t>(n) * 3);
      for (int c = s; c < e;) {
        if (inked(c)) {
          c++;
          continue;
        }
        int q = c;
        while (q < e && !inked(q)) q++;
        runs.push_back(static_cast<int16_t>(q - c));
        runs.push_back(static_cast<int16_t>(c));
        runs.push_back(static_cast<int16_t>(q));
        c = q;
      }
      const int runCount = static_cast<int>(runs.size() / 3);
      if (runCount < needed) return;
      std::vector<int> order(static_cast<size_t>(runCount));
      for (int i = 0; i < runCount; i++) order[static_cast<size_t>(i)] = i;
      std::stable_sort(order.begin(), order.end(), [&runs](const int a, const int b) {
        return runs[static_cast<size_t>(a) * 3] > runs[static_cast<size_t>(b) * 3];
      });
      const int narrowestChosen = runs[static_cast<size_t>(order[static_cast<size_t>(needed - 1)]) * 3];
      const int widestOther = runCount > needed ? runs[static_cast<size_t>(order[static_cast<size_t>(needed)]) * 3] : 0;
      if (narrowestChosen < std::max(2, lineH / 6) || narrowestChosen <= widestOther) return;
      std::sort(order.begin(), order.begin() + needed);  // run order is left to right
      for (int i = 0; i < needed; i++) {
        const size_t at = static_cast<size_t>(order[static_cast<size_t>(i)]) * 3;
        gapAt.push_back(runs[at + 1]);
        gapAt.push_back(runs[at + 2]);
      }
    }
    // Cell bounds: each word's letters share its span, each gap's spaces share the gap.
    inkLineAt[flat] = static_cast<uint16_t>(inkBounds.size());
    inkBounds.push_back(static_cast<uint16_t>(n));
    const auto push = [&](const int screenX) {
      inkBounds.push_back(static_cast<uint16_t>(std::max(0, toPageX(xa + screenX))));
    };
    int i = 0;
    int spanStart = s;
    for (int w = 0; w < words; w++) {
      int j = i;
      while (j < n && line[static_cast<size_t>(j)] != ' ') j++;
      const int spanEnd = w + 1 < words ? gapAt[static_cast<size_t>(w) * 2] : e;
      for (int k = i; k < j; k++) push(spanStart + (spanEnd - spanStart) * (k - i) / (j - i));
      if (w + 1 == words) break;
      int k = j;
      while (k < n && line[static_cast<size_t>(k)] == ' ') k++;
      const int gapEnd = gapAt[static_cast<size_t>(w) * 2 + 1];
      for (int t = j; t < k; t++) push(spanEnd + (gapEnd - spanEnd) * (t - j) / (k - j));
      spanStart = gapEnd;
      i = k;
    }
    push(e);
    measuredLines++;
    // The line's bottom ink edge across its words: the lowest row holding a few black pixels, so
    // descenders keep it (the middle-row profile above leaves them out).
    for (int y = std::min(m.dy + m.dh, by1 + lineH) - 1; y >= by1 + lineH / 2; y--) {
      int count = 0;
      for (int c = s; c < e && count < 2; c++) count += renderer.readPixel(xa + c, y) != flipped ? 1 : 0;
      if (count >= 2) {
        inkEdgeAt[flat] = static_cast<uint16_t>(std::max(0, toPageY(y + 1)));
        break;
      }
    }
  };

  size_t flatBase = 0;
  for (const auto* blockPtr : blocks) {
    const auto& block = *blockPtr;
    if (!block.vertical) {
      std::vector<uint32_t> line;
      int lineIndex = 0;
      for (const uint32_t cp : decodeUtf8(block.text)) {
        if (cp == '\n') {
          if (lineIndex < static_cast<int>(block.lines.size())) {
            measureHorizontal(block.lines[static_cast<size_t>(lineIndex)], line,
                              flatBase + static_cast<size_t>(lineIndex));
          }
          line.clear();
          lineIndex++;
        } else {
          line.push_back(cp);
        }
      }
      if (!line.empty() && lineIndex < static_cast<int>(block.lines.size())) {
        measureHorizontal(block.lines[static_cast<size_t>(lineIndex)], line, flatBase + static_cast<size_t>(lineIndex));
      }
    }
    if (block.vertical) {
      std::vector<uint32_t> line;
      int lineIndex = 0;
      const auto flush = [&] {
        if (!line.empty() && lineIndex < static_cast<int>(block.lines.size())) {
          measure(block.lines[static_cast<size_t>(lineIndex)], line, lineCells(line, true),
                  flatBase + static_cast<size_t>(lineIndex));
        }
        line.clear();
      };
      for (const uint32_t cp : decodeUtf8(block.text)) {
        if (cp == '\n') {
          flush();
          lineIndex++;
        } else {
          line.push_back(cp);
        }
      }
      flush();
    }
    flatBase += block.lines.size();
  }
  SdDebugLog::log("MANGA", "ink cells page=%u panel=%d vertical=%d horizontal=%d measured=%d",
                  static_cast<unsigned>(key.page), key.panel, verticalLines, horizontalLines, measuredLines);
  return true;
}

bool MangaReaderActivity::enterWordSelect(const int glyph) {
  if (!displayedMap.valid) return false;
  const auto blocks = viewTextBlocks();
  std::string text;
  std::vector<uint32_t> cps;
  std::vector<GlyphCell> cells;
  std::vector<std::string> blockText;
  // The measured cells are the render task's: they are taken under the lock below.
  if (!buildViewCells(blocks, text, cps, cells, blockText, /*withInk=*/false)) return false;

  // The words come from the same segmentation EPUB word select uses, so what is outlined is what
  // Confirm looks up. A view is a few bubbles: scanning it all is quick.
  auto scan = makeUniqueNoThrow<WordSelectionScan>();
  if (!scan) {
    LOG_ERR("MANGA", "OOM: WordSelectionScan");
    return false;
  }
  scan->setBookKatakana(bookPath);  // <book>.katakana / .names: listed words select whole
  scan->initFromUtf8Text(text);
  while (!scan->isDone()) scan->step(50);
  std::vector<SelectWord> words;
  words.reserve(scan->selectToAllIdx.size() + cps.size() / 4);  // Latin words are added below
  int cursor = 0;
  for (size_t i = 0; i < scan->selectToAllIdx.size(); i++) {
    const size_t start = scan->selectToAllIdx[i];
    const size_t len = std::max<size_t>(scan->selectableGlyphs[i].matchLen, 1);
    if (start >= cells.size() || cells[start].block < 0) continue;  // nothing to outline
    if (glyph >= static_cast<int>(start) && glyph < static_cast<int>(start + len)) {
      cursor = static_cast<int>(words.size());
    }
    words.push_back(SelectWord{static_cast<uint16_t>(start), static_cast<uint8_t>(std::min<size_t>(len, 255)),
                               scan->grammarStopsEnabled() && scan->isGrammarCell(start)});
  }
  scan.reset();
  // The scan finds dictionary words in CJK text only. A run of Latin letters on one line (an
  // apostrophe inside it included: HUNTER'S) is one word, as EPUB selects English.
  const auto latin = [](const uint32_t cp) {
    return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
           (cp >= 0xC0 && cp <= 0x24F && cp != 0xD7 && cp != 0xF7);
  };
  const size_t scanned = words.size();
  for (size_t i = 0; i < cps.size() && i < cells.size();) {
    if (!latin(cps[i]) || cells[i].block < 0) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < cps.size() && j < cells.size() && cells[j].block == cells[i].block && cells[j].line == cells[i].line &&
           (latin(cps[j]) || ((cps[j] == '\'' || cps[j] == 0x2019) && j + 1 < cps.size() && latin(cps[j + 1])))) {
      j++;
    }
    if (i <= UINT16_MAX) {
      words.push_back(SelectWord{static_cast<uint16_t>(i), static_cast<uint8_t>(std::min<size_t>(j - i, 255)), false});
    }
    i = j;
  }
  if (words.size() > scanned) {
    std::stable_sort(words.begin(), words.end(),
                     [](const SelectWord& a, const SelectWord& b) { return a.glyph < b.glyph; });
    cursor = 0;
    for (size_t i = 0; i < words.size(); i++) {
      if (glyph >= words[i].glyph && glyph < words[i].glyph + words[i].len) {
        cursor = static_cast<int>(i);
        break;
      }
    }
  }
  if (words.empty()) return false;
  if (glyph >= 0 && (glyph < words[cursor].glyph || glyph >= words[cursor].glyph + words[cursor].len)) {
    // No word starts over the held character: the nearest one before it.
    for (int i = static_cast<int>(words.size()) - 1; i >= 0; i--) {
      if (words[i].glyph <= glyph) {
        cursor = i;
        break;
      }
    }
  }

  std::unique_ptr<GlossBox> box;
  if (!gloss) openGlossInto(box);
  {
    RenderLock lock(*this);
    if (box) gloss = std::move(box);
    if (gloss) {
      gloss->forFlatIdx = -1;  // new word list: indices mean other words
      gloss->probeLo = -1;
    }
    selectAnchor = -1;
    phraseTapRanging = false;
    confirmRangeHeld = false;
    {
      std::string inkText;
      std::vector<uint32_t> inkCps;
      std::vector<GlyphCell> inkCells;
      std::vector<std::string> inkBlockText;
      buildViewCells(blocks, inkText, inkCps, inkCells, inkBlockText);
      if (inkCells.size() == cells.size()) cells = std::move(inkCells);
    }
    selectCps = std::move(cps);
    selectCells = std::move(cells);
    selectWords = std::move(words);
    selectBlockText = std::move(blockText);
    selectCursor = cursor;
    selectPage = currentPage;
    selectPanel = currentPanel;
    wordSelect = true;
    automaticPageTurnActive = false;  // a turn would take the selection away
    // A 4-gray page is redrawn 1-bit for selecting (presentView); anything else takes the outline in place.
    outlineOnlyUpdate = !shownAbsoluteGray;
  }
  requestUpdate();
  return true;
}

void MangaReaderActivity::exitWordSelect(const bool inPlace) {
  {
    RenderLock lock(*this);
    wordSelect = false;
    // A view drawn 1-bit for selecting goes back to its grays.
    outlineOnlyUpdate = inPlace && !(gloss && gloss->drawnY != GlossBox::kNotDrawn) && !selectionOneBit;
    gloss.reset();
    selectAnchor = -1;
    phraseTapRanging = false;
    confirmRangeHeld = false;
    selectWords.clear();
    selectCells.clear();
    selectCps.clear();
    selectBlockText.clear();
  }
  if (!lookup || !lookup->isActive()) restoreLookupDict();
  requestUpdate();
}

bool MangaReaderActivity::handleWordSelectInput(const MappedInputManager::SwipeDir swipe) {
  if (!selectionIsCurrent()) {
    // The view changed under it: drop it quietly; that change already asked for a full render.
    exitWordSelect(/*inPlace=*/false);
    return false;
  }
  // A vertical swipe steps a word before anything else reads it: in the glass's frame the same
  // swipe can look like the Back edge swipe or a page turn.
  const int swipeStep =
      swipe == MappedInputManager::SwipeDir::Down ? 1 : (swipe == MappedInputManager::SwipeDir::Up ? -1 : 0);
  if (swipeStep == 0 && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (selectAnchor >= 0) {
      // Back drops the phrase first, as in EPUB.
      {
        RenderLock lock(*this);
        selectAnchor = -1;
        phraseTapRanging = false;
        outlineOnlyUpdate = true;
      }
      requestUpdate();
      return true;
    }
    exitWordSelect(/*inPlace=*/true);
    return true;
  }
  if (confirmRangeHeld) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) confirmRangeHeld = false;
  } else if (selectAnchor < 0 && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
             mappedInput.getHeldTime() >= kPhraseHoldMs) {
    // Held Confirm anchors a phrase on this word; steps grow it, Confirm looks it up.
    {
      RenderLock lock(*this);
      selectAnchor = std::clamp(selectCursor, 0, static_cast<int>(selectWords.size()) - 1);
      phraseTapRanging = false;
      outlineOnlyUpdate = true;
    }
    confirmRangeHeld = true;
    requestUpdate();
    return true;
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lookUpSelectedWord();
    return true;
  }
  // The page keys step the outline, in the direction they turn pages (Reverse included).
  auto [prev, next, fromTilt, fromSide] = ReaderUtils::detectPageTurn(mappedInput);
  (void)fromTilt;
  (void)fromSide;
  if (SETTINGS.reversePageTurn) std::swap(prev, next);
  int step = swipeStep != 0 ? swipeStep : (next ? 1 : (prev ? -1 : 0));
  if (step == 0) {
    using B = MappedInputManager::Button;
    if (mappedInput.wasPressed(B::Right)) {
      step = 1;
    } else if (mappedInput.wasPressed(B::Left)) {
      step = -1;
    }
  }
  if (step == 0) return false;
  const int count = static_cast<int>(selectWords.size());
  if (selectCursor + step < 0 || selectCursor + step >= count) {
    if (selectAnchor < 0) stepWordSelectView(step);  // a phrase stays in its view
    return true;
  }
  const int target = std::clamp(selectCursor + step, 0, count - 1);
  if (selectAnchor >= 0 && gloss && target != selectAnchor &&
      std::abs(target - selectAnchor) > std::abs(selectCursor - selectAnchor)) {
    // With the gloss box a CJK phrase stops growing at the box's cap, as in EPUB.
    bool cjk = false;
    const int chars = spanChars(std::min(selectAnchor, target), std::max(selectAnchor, target), cjk);
    if (cjk && chars > kMaxGlossRangeChars) return true;
  }
  if (target != selectCursor) {
    {
      RenderLock lock(*this);
      selectCursor = target;
      outlineOnlyUpdate = true;
    }
    requestUpdate();
  }
  return true;
}

void MangaReaderActivity::stepWordSelectView(const int dir) {
  const uint32_t pageBefore = currentPage;
  const int panelBefore = currentPanel;
  const ViewMode modeBefore = viewMode;
  if (dir > 0) {
    if (viewMode == ViewMode::PanelZoom) {
      nextPanel();
    } else {
      nextPage();
    }
  } else {
    if (viewMode == ViewMode::PanelZoom) {
      prevPanel();
    } else {
      prevPage();
    }
  }
  if (currentPage == pageBefore && currentPanel == panelBefore && viewMode == modeBefore) return;  // book edge
  // The new view's first word going on, its last going back; a view with no words ends selection.
  if (atEndOfBook() || !enterWordSelect(dir > 0 ? -1 : INT_MAX)) exitWordSelect(/*inPlace=*/false);
}

void MangaReaderActivity::lookUpSelectedWord() {
  if (!book || selectWords.empty()) return;
  const std::string word = selectedWordText();
  if (word.empty()) return;
  if (!lookup) {
    lookup = makeUniqueNoThrow<DictionaryLookupController>(renderer, mappedInput, *this, book->getCachePath());
    if (!lookup) {
      LOG_ERR("MANGA", "OOM: DictionaryLookupController");
      return;
    }
    lookup->setPreLookupHook(&preLookupTrampoline, this);
  }
  int lo = 0;
  int hi = 0;
  selectionSpan(lo, hi);
  lookupGrammar = lo == hi && selectWords[static_cast<size_t>(lo)].grammar;
  if (selectAnchor >= 0) {
    // The phrase is looked up; the selection goes back to one word, its last.
    RenderLock lock(*this);
    selectCursor = hi;
    selectAnchor = -1;
    phraseTapRanging = false;
  }
  SdDebugLog::log("MANGA", "lookup page=%u panel=%d word=%s", static_cast<unsigned>(currentPage), currentPanel,
                  word.c_str());
  // Toasts read with a turned panel.
  lookup->setDrawOrientation(displayedRotated ? turnedSwipeOrientation.load(std::memory_order_relaxed) : -1);
  lookup->startLookup(word);
}

bool MangaReaderActivity::handleLookupEvents() {
  if (!lookup || !lookup->isActive()) return false;
  switch (lookup->handleInput()) {
    case DictionaryLookupController::LookupEvent::FoundDefinition: {
      DictIndex::releaseCaches();  // the definition screen needs the heap more; they rebuild
      // A card made here keeps the bubble as its excerpt and the page as its place.
      std::string excerpt;
      if (selectionIsCurrent() && !selectWords.empty()) {
        const auto& w = selectWords[static_cast<size_t>(selectCursor)];
        const int b = w.glyph < selectCells.size() ? selectCells[w.glyph].block : -1;
        if (b >= 0 && b < static_cast<int>(selectBlockText.size())) excerpt = selectBlockText[b];
      }
      char place[48];
      // A panel place keeps the page as its last number: FlashcardListActivity reads them back that way.
      if (viewMode == ViewMode::PanelZoom && currentPanel >= 0) {
        snprintf(place, sizeof(place), tr(STR_PANEL_PLACE_FORMAT), static_cast<unsigned>(currentPanel + 1),
                 static_cast<unsigned>(currentPage + 1));
      } else {
        snprintf(place, sizeof(place), tr(STR_PAGE_NUMBER_FORMAT), static_cast<unsigned>(currentPage + 1));
      }
      // As the EPUB reader's word select enrols every lookup (DictionaryWordSelectActivity), with
      // its re-count window; an English word (all ASCII) is only offered the definition's Add.
      const std::string& word = lookup->getLookupWord();
      const bool english =
          std::all_of(word.begin(), word.end(), [](const char c) { return static_cast<uint8_t>(c) < 0x80; });
      bool enrolled = false;
      if (!english) {
        uint8_t dow = 0, day = 0, month = 0, hour = 0, minute = 0;
        uint16_t year = 0;
        const uint32_t today = halClock.isAvailable() && halClock.getLocalDateTime(dow, day, month, year, hour, minute)
                                   ? readingHistoryDayIndex(year, month, day)
                                   : 0;
        const std::string& cachePath = book->getCachePath();
        // A word already carded from another bubble keeps that one and gains this bubble as a
        // place, so each bubble it was looked up in stays underlined; the re-enroll still counts
        // the lookup, without context so the card's own is kept.
        int placeResult = -1;
        if (!excerpt.empty() && FlashcardDeck::placeCount(cachePath, word) > 0 &&
            !FlashcardDeck::hasPlace(cachePath, word, excerpt, place)) {
          placeResult =
              static_cast<int>(FlashcardDeck::addPlace(cachePath, word, excerpt, place, /*placeWithoutPage=*/true));
        }
        const bool placed = placeResult == static_cast<int>(FlashcardDeck::AddPlaceResult::Added);
        enrolled = FlashcardDeck::enroll(cachePath, word, placed ? std::string() : excerpt,
                                         placed ? std::string() : std::string(place),
                                         DictUtils::activeDictHash(cachePath.c_str()), millis(),
                                         static_cast<uint32_t>(SETTINGS.flashcardRecountMins) * 60000UL, today);
        if (enrolled || placed) cardMarksStale = true;  // its underline, once back on the page
        SdDebugLog::log("MANGA", "card auto-add %s enrolled=%d place=%d", word.c_str(), enrolled ? 1 : 0, placeResult);
      }
      auto definition = makeUniqueNoThrow<DictionaryDefinitionActivity>(
          renderer, mappedInput, lookup->getFoundWord(), lookup->getFoundLocation(), true, book->getCachePath(),
          lookup->getRecordHistory(), lookup->getLookupWord(),
          DictionaryLookupController::toHistStatus(lookup->getFoundStatus()),
          // As EPUB's word select: Delete is offered for the word's card, made here or before.
          /*allowCardDelete=*/true);
      if (!definition) {
        LOG_ERR("MANGA", "OOM: DictionaryDefinitionActivity");
        requestUpdate();
        break;
      }
      definition->setDictTabHits(lookup->foundSlots());
      definition->setPageCardContext(lookup->getLookupWord(), std::move(excerpt), place, /*placeWithoutPage=*/true);
      startActivityForResult(std::move(definition), [this](const ActivityResult&) {
        // Back on the page, still selecting: the next word is one press away. A card deleted there
        // loses its underline.
        cardMarksStale = true;
        requestUpdate();
      });
      break;
    }
    case DictionaryLookupController::LookupEvent::None:
      break;
    default:
      requestUpdate();
      break;
  }
  return true;
}

void MangaReaderActivity::drawWordOutline() {
  pageInFramebuffer = true;
  framebufferPage = currentPage;
  framebufferPanel = viewMode == ViewMode::PanelZoom ? currentPanel : -1;
  drawnOutline.clear();
  if (!selectionIsCurrent() || selectWords.empty()) return;
  int lo = 0;
  int hi = 0;
  selectionSpan(lo, hi);
  outlineBoxes(lo, hi, drawnOutline);
  invertBoxes(drawnOutline);
}

void MangaReaderActivity::outlineBoxes(const int lo, const int hi, std::vector<OutlineBox>& out) const {
  const HoldMap& m = displayedMap;
  if (!m.valid || m.sw <= 0 || m.sh <= 0 || lo < 0 || hi < lo || hi >= static_cast<int>(selectWords.size())) return;
  const auto& first = selectWords[static_cast<size_t>(lo)];
  const auto& last = selectWords[static_cast<size_t>(hi)];
  // One box per line the words are set on, each the union of its characters' cells.
  auto toX = [&](int px) { return m.dx + static_cast<int>(static_cast<int64_t>(px - m.sx) * m.dw / m.sw); };
  auto toY = [&](int py) { return m.dy + static_cast<int>(static_cast<int64_t>(py - m.sy) * m.dh / m.sh); };
  constexpr int kPad = 3;
  size_t g = first.glyph;
  const size_t end = std::min(selectCells.size(), static_cast<size_t>(last.glyph) + last.len);
  while (g < end) {
    const GlyphCell& first = selectCells[g];
    if (first.block < 0) {
      g++;
      continue;
    }
    int x1 = first.x, y1 = first.y, x2 = first.x + first.w, y2 = first.y + first.h;
    size_t h = g + 1;
    while (h < end && selectCells[h].block == first.block && selectCells[h].line == first.line) {
      const GlyphCell& c = selectCells[h];
      x1 = std::min<int>(x1, c.x);
      y1 = std::min<int>(y1, c.y);
      x2 = std::max<int>(x2, c.x + c.w);
      y2 = std::max<int>(y2, c.y + c.h);
      h++;
    }
    const int sx1 = toX(x1) - kPad, sy1 = toY(y1) - kPad;
    out.push_back({static_cast<int16_t>(sx1), static_cast<int16_t>(sy1), static_cast<int16_t>(toX(x2) + kPad - sx1),
                   static_cast<int16_t>(toY(y2) + kPad - sy1)});
    g = h;
  }
}

void MangaReaderActivity::invertBoxes(const std::vector<OutlineBox>& boxes) const {
  constexpr int kLine = 2;
  for (const auto& b : boxes) {
    // Four strips that never overlap: a corner inverted twice would cancel out.
    renderer.invertRect(b.x, b.y, b.w, kLine);
    renderer.invertRect(b.x, b.y + b.h - kLine, b.w, kLine);
    renderer.invertRect(b.x, b.y + kLine, kLine, b.h - 2 * kLine);
    renderer.invertRect(b.x + b.w - kLine, b.y + kLine, kLine, b.h - 2 * kLine);
  }
}

bool MangaReaderActivity::updateOutlineInPlace() {
  // Only over the view it belongs to: a step to the next view selects before that view is drawn.
  if (!pageInFramebuffer || framebufferPage != currentPage ||
      framebufferPanel != (viewMode == ViewMode::PanelZoom ? currentPanel : -1)) {
    return false;
  }
  std::vector<OutlineBox> next;
  if (selectionIsCurrent() && !selectWords.empty()) {
    int lo = 0;
    int hi = 0;
    selectionSpan(lo, hi);
    outlineBoxes(lo, hi, next);
  }
  // The boxes are in the frame the page was drawn in.
  const auto saved = renderer.getOrientation();
  if (displayedRotated) renderer.setOrientation(static_cast<GfxRenderer::Orientation>((saved + 3) % 4));
  bool glossShown = false;
  if (gloss) {
    const int heldY = gloss->drawnY;
    const int heldH = gloss->drawnHeight;
    peekGloss();
    if (heldY != GlossBox::kNotDrawn && (!gloss->place || gloss->y != heldY || gloss->height != heldH)) {
      // Only a page repaint gives back what the box covered.
      if (displayedRotated) renderer.setOrientation(saved);
      return false;
    }
    glossShown = gloss->place;
  }
  if (drawnOutline.empty() && next.empty() && !glossShown) {
    if (displayedRotated) renderer.setOrientation(saved);
    return true;
  }
  invertBoxes(drawnOutline);  // XOR: restores the page under the old outline exactly
  invertBoxes(next);
  drawnOutline = std::move(next);
  // The box never covers either outline: it is placed clear of the word it shows, and it stays put
  // only while it is clear of the next one too.
  if (glossShown) gloss->draw(glossFrame(), nullptr);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  if (displayedRotated) renderer.setOrientation(saved);
  return true;
}

std::string MangaReaderActivity::selectedWordText() const {
  if (selectWords.empty()) return {};
  int lo = 0;
  int hi = 0;
  selectionSpan(lo, hi);
  const auto& first = selectWords[static_cast<size_t>(lo)];
  const auto& last = selectWords[static_cast<size_t>(hi)];
  std::string word;
  const size_t end = std::min(selectCps.size(), static_cast<size_t>(last.glyph) + last.len);
  for (size_t g = first.glyph; g < end; g++) {
    // A phrase across two bubbles: Latin words keep a space between them.
    if (g > first.glyph && g < selectCells.size() && selectCells[g].block != selectCells[g - 1].block &&
        selectCps[g - 1] < 0x2E80 && selectCps[g] < 0x2E80) {
      word += ' ';
    }
    appendUtf8(word, selectCps[g]);
  }
  return Dictionary::cleanWord(word);
}

void MangaReaderActivity::openGlossInto(std::unique_ptr<GlossBox>& out) const {
  if (!book || !SETTINGS.getReaderInlineGloss()) return;
  // The book's own dictionary, as EPUB word select picks it.
  const std::string& cachePath = book->getCachePath();
  std::string dictPath = Dictionary::activeDictPath(cachePath.c_str());
  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Chinese) || lang == static_cast<uint8_t>(DictLang::Japanese);
  if (Dictionary::sessionPathIsFallbackPromotion() ||
      (cjkBook && DictionaryRegistry::langForBasePath(dictPath) == DictLang::Other)) {
    std::string own = Dictionary::readDictPath(cachePath.c_str());
    if (!own.empty()) dictPath = std::move(own);
  }
  if (dictPath.empty()) return;
  out = GlossBox::open(renderer, dictPath);
  SdDebugLog::log("MANGA", "gloss dict=%s open=%d", dictPath.c_str(), out ? 1 : 0);
}

int MangaReaderActivity::placeGloss(const int h, const int selTop, const int selBottom) const {
  const auto clear = [&](const int y) {
    return y >= gloss->topY && y + h <= gloss->bottomLimit &&
           (y + h + kGlossClearance <= selTop || y >= selBottom + kGlossClearance);
  };
  // Where it is, while that still clears the word: a box that stays put costs no page repaint.
  if (gloss->drawnY != GlossBox::kNotDrawn && gloss->drawnHeight == h && clear(gloss->drawnY)) return gloss->drawnY;
  if (clear(gloss->bottomLimit - h)) return gloss->bottomLimit - h;
  if (clear(gloss->topY)) return gloss->topY;
  return -1;
}

void MangaReaderActivity::peekGloss() {
  if (!gloss) return;
  gloss->place = false;
  if (!selectionIsCurrent() || selectWords.empty() || (lookup && lookup->isActive())) return;
  const int cursor = std::clamp(selectCursor, 0, static_cast<int>(selectWords.size()) - 1);
  int lo = 0;
  int hi = 0;
  selectionSpan(lo, hi);
  const bool ranged = lo != hi;
  std::vector<OutlineBox> boxes;
  outlineBoxes(lo, hi, boxes);
  if (boxes.empty()) return;
  int selTop = INT_MAX;
  int selBottom = INT_MIN;
  for (const auto& b : boxes) {
    selTop = std::min<int>(selTop, b.y);
    selBottom = std::max<int>(selBottom, b.y + b.h);
  }

  // The frame being drawn: the whole viewable screen, page or turned panel alike.
  constexpr int kInset = 4;
  int bezelTop, bezelRight, bezelBottom, bezelLeft;
  renderer.getOrientedViewableTRBL(&bezelTop, &bezelRight, &bezelBottom, &bezelLeft);
  const int x = bezelLeft + kInset;
  const int width = renderer.getScreenWidth() - bezelLeft - bezelRight - 2 * kInset;
  const int topY = bezelTop + kInset;
  const int bottomLimit = renderer.getScreenHeight() - bezelBottom - kInset;
  if (width < kGlossMinWidth) return;
  const int key = width * 4099 + (bottomLimit - topY);
  if (key != glossGeomKey) {
    glossGeomKey = key;
    gloss->forFlatIdx = -1;  // rows wrap to the width
  }
  gloss->x = x;
  gloss->width = width;
  gloss->topY = topY;
  gloss->bottomLimit = bottomLimit;
  gloss->minTextRoom = 0;  // the box covers picture, which stays visible around it
  gloss->resolveFont();
  gloss->fits = bottomLimit - topY >= gloss->baseHeight + kGlossClearance;
  if (!gloss->fits) return;

  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Japanese) || lang == static_cast<uint8_t>(DictLang::Chinese);
  gloss->bandPlaceable = false;
  if (cjkBook && gloss->measureHanInk()) {
    if (gloss->baseHeight < gloss->cellHeight && bottomLimit - topY >= gloss->cellHeight + kGlossClearance) {
      if (gloss->height == gloss->baseHeight) gloss->height = gloss->cellHeight;
      gloss->baseHeight = gloss->cellHeight;
    }
    gloss->bandPlaceable = placeGloss(gloss->bandHeight, selTop, selBottom) >= 0;
  }
  if (gloss->height == gloss->bandHeight && !gloss->bandPlaceable) gloss->forFlatIdx = -1;

  const int keyAnchor = ranged ? selectAnchor : -1;
  if (cursor != gloss->forFlatIdx || keyAnchor != gloss->forAnchorIdx) {
    gloss->forFlatIdx = cursor;
    gloss->forAnchorIdx = keyAnchor;
    const unsigned long t0 = millis();
    const std::string token = selectedWordText();
    // A phrase that misses is reported by name.
    snprintf(gloss->missPhrase, sizeof(gloss->missPhrase), "%s", ranged ? token.c_str() : "");
    gloss->selectDict(token);
    // A grammar stop (前に after 食べる) reads the grammar dictionary, unless a card chose one.
    gloss->grammarStop =
        !ranged && !gloss->useAlt && selectWords[static_cast<size_t>(cursor)].grammar && gloss->useGrammarDict();
    const char* via = ranged ? "phrase" : "exact";
    std::string viaForm;
    char formNote[80] = "";
    size_t n = 0;
    if (ranged) {
      bool cjk = false;
      spanChars(lo, hi, cjk);
      if (!token.empty()) n = gloss->readPhrase(lo, hi, token, cjk);
    } else {
      if (!token.empty() && !DictGloss::isLoneSmallKana(token.c_str())) {
        n = gloss->readWord(token, via, viaForm, formNote, sizeof(formNote));
      }
      n = gloss->addNote(n, via, formNote, token);
    }
    gloss->fill(token, token, /*warmCell=*/false, n);
    const unsigned long ms = millis() - t0;
    if (ms > 1000) SdDebugLog::log("MANGA", "slow gloss '%s' %lums", token.c_str(), ms);
    LOG_DBG("MANGA", "gloss '%s' %s via=%s %lums", token.c_str(), gloss->result.found ? "hit" : "miss", via, ms);
  }
  const int y = placeGloss(gloss->height, selTop, selBottom);
  gloss->place = y >= 0;
  if (gloss->place) gloss->y = y;
}

void MangaReaderActivity::drawGlossBox() {
  if (!gloss) return;
  if (renderer.getRenderMode() == GfxRenderer::BW) {
    peekGloss();
    if (gloss->place) gloss->draw(glossFrame(), nullptr);
  } else if (gloss->place) {
    // The gray planes keep the picture's gray out of the box.
    renderer.fillRect(gloss->x, gloss->y, gloss->width, gloss->height, false);
  }
}

// ---- Toolbar reader menu ----

bool MangaReaderActivity::usesToolbarMenu() const {
#if FREEINK_CAP_TOUCH
  return SETTINGS.readerMenuStyle == CrossPointSettings::READER_MENU_TOOLBAR;
#else
  return false;
#endif
}

void MangaReaderActivity::openMenu() {
  if (usesToolbarMenu() && !atEndOfBook()) {
    openOverlay(Overlay::Toolbar);
    return;
  }
  launchMenu();
}

void MangaReaderActivity::applyMenuOrientation(const uint8_t orientation) {
  if (SETTINGS.orientation == orientation) return;
  SETTINGS.orientation = orientation;
  SETTINGS.saveToFile();
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  captureFrames();
  RenderLock lock(*this);
  block.reset();
  blockKey.clear();
}

int MangaReaderActivity::currentTocIndex() const {
  const auto& toc = book->getToc();
  int index = 0;
  for (size_t i = 0; i < toc.size(); i++) {
    if (toc[i].pageIndex <= currentPage) index = static_cast<int>(i);
  }
  return index;
}

void MangaReaderActivity::buildViewRows() {
  viewRowCount = 0;
  if (bookHasPanelCrops) viewRows[viewRowCount++] = kViewPanelsOnly;
  if (mappedInput.hasTouch()) viewRows[viewRowCount++] = kViewSwipeHint;
  viewRows[viewRowCount++] = kViewRotatePanels;
  viewRows[viewRowCount++] = kViewReverse;
  if (!viewText(true).empty() || (!viewText(false).empty() && canTranslateLive())) {
    viewRows[viewRowCount++] = kViewTranslation;
  }
  viewRows[viewRowCount++] = kViewNight;
  if (Frontlight.present()) viewRows[viewRowCount++] = kViewLight;
  viewRows[viewRowCount++] = kViewDictCards;
}

void MangaReaderActivity::discardOverlayPage() {
  if (!overlayPageStored) return;
  renderer.discardStoredBwBuffer();
  overlayPageStored = false;
}

void MangaReaderActivity::openOverlay(const Overlay target) {
  mappedInput.resetHomeButtonInput();
  if (target == Overlay::Toolbar) {
    overlayJumpMarked = false;
    dropJumpMarksAt(currentPage, -1);  // the page on show needs no flag
  }
  if (target == Overlay::Contents && !book->hasToc()) {
    // No contents in this volume: its pages are the list.
    closeOverlay();
    openPageList(true);
    return;
  }
  if (target == Overlay::View) buildViewRows();  // reads the view's text: outside the lock
  if (target == Overlay::More) {
    using MA = EpubReaderMenuActivity::MenuAction;
    moreItems = EpubReaderMenuActivity::buildMangaItems(book->hasToc(), bookHasPanelCrops, !viewText(true).empty(),
                                                        !viewText(false).empty());
    // What the other tools already hold.
    moreItems.erase(std::remove_if(moreItems.begin(), moreItems.end(),
                                   [](const auto& item) {
                                     return item.action == MA::SELECT_CHAPTER || item.action == MA::VIEW_BOOKMARKS ||
                                            item.action == MA::TOGGLE_PANELS_ONLY ||
                                            item.action == MA::TRANSLATE_PAGE || item.action == MA::FRONTLIGHT ||
                                            item.action == MA::DICT_CARD_STYLE;
                                   }),
                    moreItems.end());
  }
  RenderLock lock(*this);
  const Overlay previous = overlay;
  overlay = target;
  if (!toolbarUi) toolbarUi = makeUniqueNoThrow<ReaderToolbarUi>(renderer);
  if (!toolbarUi) {
    LOG_ERR("MANGA", "OOM: ReaderToolbarUi");
    overlay = Overlay::None;
    return;
  }
  if (previous == Overlay::None) {
    overlayOrientation = displayedRotated ? turnedSwipeOrientation.load(std::memory_order_relaxed) : -1;
    OrientationScope turned(renderer, overlayOrientation);
    toolbarUi->begin();
    automaticPageTurnActive = false;  // a turn would pull the page out from under the sheet
  }
  // Buttons show a cursor from the start; touch boards only once a button moves it.
  panelCursorShown = !mappedInput.hasTouch();
  panelHoldJumped = false;
  switch (target) {
    case Overlay::Toolbar:
      focusedTool = 0;
      break;
    case Overlay::Contents:
      panelIndex = currentTocIndex();
      toolbarUi->nav().reset(panelIndex);
      toolbarUi->nav().top = panelIndex;
      break;
    default:
      panelIndex = 0;
      toolbarUi->nav().reset();
      break;
  }

  // The page is on screen and in the framebuffer: paint the chrome straight over it.
  if (pageInFramebuffer || overlayPageStored) {
    if (previous == Overlay::None) {
      overlayPageStored = renderer.storeBwBuffer();
    } else if (overlayPageStored) {
      // Wipe the previous sheet back to the clean page; no baseline resync, so the
      // differential still erases the old chrome on the glass.
      renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
      overlayPageStored = renderer.storeBwBuffer();
    }
    pageInFramebuffer = false;
    renderOverlay();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    requestUpdate();  // render() draws the page, then the sheet over it
  }
}

void MangaReaderActivity::closeOverlay() {
  mappedInput.resetHomeButtonInput();
  {
    RenderLock lock(*this);
    overlay = Overlay::None;
    overlayPopup.dismiss();
    toolbarUi.reset();
  }
  discardOverlayPage();
  requestUpdate();  // the page again, grays and all
}

void MangaReaderActivity::renderOverlay() {
  if (!book || !toolbarUi) return;
  OrientationScope turned(renderer, overlayOrientation);
  ReaderToolbarUi::Model model;
  model.activeTool = (overlay == Overlay::Toolbar && !panelCursorShown) ? -1 : focusedTool;
  std::string title;
  std::string pageInfo;
  if (overlay == Overlay::Toolbar) {
    const uint32_t count = pageCount();
    const uint32_t page = std::min(currentPage + 1, count);
    title = book->hasToc() ? book->getToc()[static_cast<size_t>(currentTocIndex())].title : displayTitle;
    const int percent = count > 0 ? static_cast<int>(page * 100ULL / count) : 0;
    pageInfo = std::to_string(page) + "/" + std::to_string(count) + "   " + std::to_string(percent) + "%";
    model.chapterTitle = title.c_str();
    model.pageInfo = pageInfo.c_str();
    model.progressPermille = count > 1 ? static_cast<int>((page - 1) * 1000ULL / (count - 1)) : 0;
    model.markCount = std::min(jumpMarkCount, ReaderToolbarUi::kMaxMarks);
    for (int i = 0; i < model.markCount; ++i) model.markPermille[i] = jumpMarks[jumpMarkCount - 1 - i].permille;
    toolbarUi->setModel(model);
    toolbarUi->render();
    return;
  }

  model.panel = true;
  if (!mappedInput.hasTouch()) model.bottomReserve = UITheme::getInstance().getMetrics().buttonHintsHeight;
  model.selectedIndex = panelCursorShown ? panelIndex : -1;
  if (overlay == Overlay::Contents) {
    model.panelTitle = tr(STR_TOOL_CONTENTS);
    model.itemCount = static_cast<int>(book->getToc().size());
    model.rowText = [this](int i) {
      const auto& title = book->getToc()[static_cast<size_t>(i)].title;
      return title.empty() ? std::string(tr(STR_UNNAMED)) : title;
    };
    model.rowValue = [this](int i) { return std::to_string(book->getToc()[static_cast<size_t>(i)].pageIndex + 1); };
  } else if (overlay == Overlay::View) {
    model.panelTitle = tr(STR_TOOL_VIEW);
    model.itemCount = viewRowCount;
    model.rowValue = [this](int i) -> std::string {
      if (viewRows[i] == kViewPanelsOnly) return I18N.get(panelViewLabel());
      if (viewRows[i] == kViewSwipeHint) return I18N.get(swipeHintLabel());
      return std::string();
    };
    model.rowText = [this](int i) -> std::string {
      switch (viewRows[i]) {
        case kViewPanelsOnly:
          return tr(STR_MANGA_SHOW);
        case kViewSwipeHint:
          return tr(STR_SWIPE_HINT);
        case kViewRotatePanels:
          return tr(STR_ROTATE_MANGA_PANELS);
        case kViewReverse:
          return tr(STR_REVERSE_MANGA_TURN);
        case kViewTranslation:
          return viewText(true).empty() ? tr(STR_TRANSLATE_PAGE) : tr(STR_MANGA_TRANSLATION);
        case kViewNight:
          return tr(STR_NIGHT_MODE);
        case kViewDictCards:
          return tr(STR_DICT_CARD_STYLE);
        default:
          return tr(STR_FRONTLIGHT);
      }
    };
    model.rowCheckboxContext = this;
    model.rowCheckbox = [](void* ctx, int i, freeink::ui::ListItem& item) {
      const auto* self = static_cast<MangaReaderActivity*>(ctx);
      switch (self->viewRows[i]) {
        case kViewRotatePanels:
          GUI.setCheckboxRow(item, SETTINGS.rotateMangaPanels != 0);
          break;
        case kViewReverse:
          GUI.setCheckboxRow(item, SETTINGS.reversePageTurn != 0);
          break;
        case kViewNight:
          GUI.setCheckboxRow(item, SETTINGS.screenInverted != 0);
          break;
        case kViewLight:
          GUI.setCheckboxRow(item, Frontlight.isOn());
          break;
        default:
          break;
      }
    };
  } else {
    model.panelTitle = tr(STR_TOOL_MORE);
    model.itemCount = static_cast<int>(moreItems.size());
    model.rowText = [this](int i) { return std::string(I18N.get(moreItems[static_cast<size_t>(i)].labelId)); };
    model.rowValue = [this](int i) -> std::string {
      using MA = EpubReaderMenuActivity::MenuAction;
      static constexpr StrId kOrient[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_ORIENTATION_INVERTED,
                                          StrId::STR_LANDSCAPE_CCW};
      switch (moreItems[static_cast<size_t>(i)].action) {
        case MA::ROTATE_SCREEN:
          return I18N.get(kOrient[SETTINGS.orientation % std::size(kOrient)]);
        case MA::AUTO_PAGE_TURN:
          return automaticPageTurnActive && autoTurnOption > 0 ? std::to_string(PAGE_TURN_RATES[autoTurnOption])
                                                               : std::string(tr(STR_STATE_OFF));
        default:
          return {};
      }
    };
  }
  toolbarUi->setModel(model);
  toolbarUi->render();
  if (!mappedInput.hasTouch()) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
}

void MangaReaderActivity::paintOverlayPopup() {
  RenderLock lock(*this);
  {
    OrientationScope turned(renderer, overlayOrientation);
    overlayPopup.render(renderer);
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void MangaReaderActivity::handleOverlayInput() {
  if (!toolbarUi) return;
  if (overlayPopup.isActive()) {
    overlayPopup.handleInput(mappedInput, [this] {
      if (overlayPopup.isActive()) {
        paintOverlayPopup();
        return;
      }
      // Dismissed or chosen: the clean page back, then the panel over it.
      RenderLock lock(*this);
      if (overlayPageStored && overlay != Overlay::None && toolbarUi) {
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
        renderOverlay();
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      } else {
        requestUpdate();
      }
    });
    return;
  }
  const auto fastRedraw = [this] {
    RenderLock lock(*this);
    renderOverlay();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  };
  const auto toolOverlay = [](int tool) {
    return tool == 0 ? Overlay::Contents : (tool == 1 ? Overlay::View : Overlay::More);
  };
  constexpr int kToolBookmarks = 2;
  constexpr int kToolCount = 4;
  const auto openTool = [this, &toolOverlay](int tool) {
    focusedTool = tool;
    if (tool == kToolBookmarks) {
      {
        RenderLock lock(*this);
        overlay = Overlay::None;
        toolbarUi.reset();
      }
      discardOverlayPage();
      openPageList(false);
      return;
    }
    openOverlay(toolOverlay(tool));
  };
  // Prev/next: a contents entry at a time, or SKIP_PAGE_COUNT pages without contents.
  const auto stepSection = [this](const int dir) {
    if (!overlayJumpMarked) pushJumpMark();
    overlayJumpMarked = true;
    if (book->hasToc()) {
      const auto& toc = book->getToc();
      const int index = currentTocIndex();
      // Back from inside an entry goes to its own start first.
      int target = index + dir;
      if (dir < 0 && toc[static_cast<size_t>(index)].pageIndex < currentPage) target = index;
      if (target < 0 || target >= static_cast<int>(toc.size())) return;
      goToPage(toc[static_cast<size_t>(target)].pageIndex);
      return;
    }
    goToPage(dir < 0 ? (currentPage >= SKIP_PAGE_COUNT ? currentPage - SKIP_PAGE_COUNT : 0)
                     : currentPage + SKIP_PAGE_COUNT);
  };

  ReaderToolbarUi::Routed routed;
  if (overlayOrientation >= 0) {
    // Touch points map through the renderer's orientation: read them in the toolbar's frame.
    RenderLock lock(*this);
    OrientationScope turned(renderer, overlayOrientation);
    routed = toolbarUi->route(mappedInput);
  } else {
    routed = toolbarUi->route(mappedInput);
  }

  if (overlay == Overlay::Toolbar) {
    switch (routed.event) {
      case ReaderToolbarUi::Event::Dismiss:
        closeOverlay();
        return;
      case ReaderToolbarUi::Event::Tool:
        openTool(routed.value);
        return;
      case ReaderToolbarUi::Event::PrevChapter:
        stepSection(-1);
        return;
      case ReaderToolbarUi::Event::NextChapter:
        stepSection(1);
        return;
      case ReaderToolbarUi::Event::Scrub: {
        const uint32_t count = pageCount();
        if (count > 0) {
          if (!overlayJumpMarked) pushJumpMark();
          overlayJumpMarked = true;
          goToPage(static_cast<uint32_t>((static_cast<uint64_t>(routed.permille) * (count - 1) + 500) / 1000));
        }
        return;
      }
      case ReaderToolbarUi::Event::JumpMark:
        jumpToMark(routed.value);
        return;
      case ReaderToolbarUi::Event::ClearMarks:
        clearJumpMarks();
        fastRedraw();
        return;
      default:
        break;
    }
    if (routed.routed) return;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      closeOverlay();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Left) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      const int step = mappedInput.wasReleased(MappedInputManager::Button::Left) ? kToolCount - 1 : 1;
      focusedTool = (focusedTool + step) % kToolCount;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      openTool(focusedTool);
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
      stepSection(-1);
    } else if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
      stepSection(1);
    }
    return;
  }

  // --- Panels ---
  const int count = overlay == Overlay::Contents ? static_cast<int>(book->getToc().size())
                    : overlay == Overlay::View   ? viewRowCount
                                                 : static_cast<int>(moreItems.size());
  const int pageRows = std::max(1, toolbarUi->visibleRows());
  const auto dismissPanel = [this, &fastRedraw] {
    overlay = Overlay::Toolbar;
    if (overlayPageStored) {
      {
        RenderLock lock(*this);
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
      }
      fastRedraw();
      return;
    }
    requestUpdate();
  };
  const auto pageList = [this, count, pageRows, &fastRedraw](const int direction) {
    if (count <= 0) return;
    if (panelCursorShown) {
      if (direction > 0) {
        panelIndex = panelIndex >= count - 1 ? 0 : std::min(panelIndex + pageRows, count - 1);
      } else {
        panelIndex = panelIndex <= 0 ? count - 1 : std::max(panelIndex - pageRows, 0);
      }
      fastRedraw();
      return;
    }
    int pinEnd = -1;
    if (!listSwipeScroll(toolbarUi->nav(), direction > 0, count, &pinEnd)) return;
    toolbarUi->setPinEnd(pinEnd);
    fastRedraw();
  };

  switch (routed.event) {
    case ReaderToolbarUi::Event::Dismiss:
      closeOverlay();
      return;
    case ReaderToolbarUi::Event::Tool:
      if (routed.value == kToolBookmarks || toolOverlay(routed.value) != overlay) openTool(routed.value);
      return;
    case ReaderToolbarUi::Event::Row: {
      // The sheet's own frame (a turned toolbar's width is the glass's height).
      const auto frame = static_cast<GfxRenderer::Orientation>(
          overlayOrientation >= 0 ? overlayOrientation : static_cast<int>(renderer.getOrientation()));
      const int sheetW = renderer.getScreenWidth(frame);
      const int sheetH = renderer.getScreenHeight(frame);
      // The right-edge strip pages the sheet (upper half back, lower half on).
      if (routed.x >= sheetW - 44) {
        pageList(routed.y >= sheetH - (sheetH * 62) / 200 ? 1 : -1);
        return;
      }
      panelIndex = routed.value;
      panelCursorShown = false;
      if (overlay == Overlay::Contents) {
        const auto& r = routed.rowRect;
        const int left = std::max<int>(r.x, 0);
        const int right = std::min<int>(r.x + r.width, sheetW);
        if (right > left && r.height > 0) {
          RenderLock lock(*this);
          OrientationScope turned(renderer, overlayOrientation);
          renderer.invertRect(left, r.y, right - left, r.height);
          renderer.displayWindowRegion(left, r.y, right - left, r.height);
        }
      }
    }
      activateOverlayRow();
      return;
    default:
      break;
  }
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    pageList(swipe == MappedInputManager::SwipeDir::Up ? 1 : -1);
    return;
  }
  if (routed.routed) return;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    dismissPanel();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateOverlayRow();
    return;
  }
  if (count <= 0) return;
  constexpr unsigned long kHoldMs = 1000;
  constexpr int kHoldStep = 10;
  const bool up =
      mappedInput.isPressed(MappedInputManager::Button::Up) || mappedInput.isPressed(MappedInputManager::Button::Left);
  const bool down = mappedInput.isPressed(MappedInputManager::Button::Down) ||
                    mappedInput.isPressed(MappedInputManager::Button::Right);
  if (!panelHoldJumped && (up || down) && mappedInput.getHeldTime() >= kHoldMs) {
    panelIndex = std::clamp(panelIndex + (down ? kHoldStep : -kHoldStep), 0, count - 1);
    panelHoldJumped = true;
    panelCursorShown = true;
    fastRedraw();
    return;
  }
  const bool releasedUp = mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                          mappedInput.wasReleased(MappedInputManager::Button::Left);
  const bool releasedDown = mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                            mappedInput.wasReleased(MappedInputManager::Button::Right);
  if (releasedUp || releasedDown) {
    if (!panelHoldJumped) {
      panelIndex = releasedUp ? ButtonNavigator::previousIndex(panelIndex, count)
                              : ButtonNavigator::nextIndex(panelIndex, count);
      panelCursorShown = true;
      fastRedraw();
    }
    panelHoldJumped = false;
  }
}

void MangaReaderActivity::activateOverlayRow() {
  if (overlay == Overlay::Contents) {
    const auto& toc = book->getToc();
    if (panelIndex < 0 || panelIndex >= static_cast<int>(toc.size())) return;
    const uint32_t page = toc[static_cast<size_t>(panelIndex)].pageIndex;
    {
      RenderLock lock(*this);
      overlay = Overlay::None;
      toolbarUi.reset();
    }
    discardOverlayPage();
    jumpTo(page);
    return;
  }
  if (overlay == Overlay::More) {
    activateMoreRow(panelIndex);
    return;
  }
  if (panelIndex < 0 || panelIndex >= viewRowCount) return;
  using MA = EpubReaderMenuActivity::MenuAction;
  switch (viewRows[panelIndex]) {
    case kViewPanelsOnly:
      onMenuAction(static_cast<int>(MA::TOGGLE_PANELS_ONLY));  // re-renders, the panel stays over it
      return;
    case kViewSwipeHint:
      swipeHintMode = static_cast<uint8_t>((swipeHintMode + 1) % (kHintOff + 1));
      saveProgress();
      requestUpdate();
      return;
    case kViewRotatePanels:
      SETTINGS.rotateMangaPanels = SETTINGS.rotateMangaPanels ? 0 : 1;
      SETTINGS.saveToFile();
      requestUpdate();
      return;
    case kViewReverse:
      SETTINGS.reversePageTurn = SETTINGS.reversePageTurn ? 0 : 1;
      SETTINGS.saveToFile();
      break;
    case kViewTranslation: {
      {
        RenderLock lock(*this);
        overlay = Overlay::None;
        toolbarUi.reset();
      }
      discardOverlayPage();
      onMenuAction(static_cast<int>(MA::TRANSLATE_PAGE));
      return;
    }
    case kViewDictCards: {
      const int returnRow = panelIndex;
      {
        RenderLock lock(*this);
        overlay = Overlay::None;
        toolbarUi.reset();
      }
      discardOverlayPage();
      // Back from the screen: the View panel again, on this row.
      startActivityForResultNoThrow<TextSettingsActivity>(
          [this, returnRow](const ActivityResult&) {
            applyBookDictLanguage();  // the Language row may have changed
            openOverlay(Overlay::View);
            RenderLock lock(*this);
            if (overlay != Overlay::View || !toolbarUi || returnRow >= viewRowCount) return;
            panelIndex = returnRow;
            toolbarUi->nav().reset(returnRow);
          },
          renderer, mappedInput, &sdFontSystem.registry(), TextSettingsActivity::Tab::Dictionary,
          TextSettingsActivity::Mode::Picture, book->getCachePath());
      return;
    }
    case kViewNight:
      // Every pixel changes polarity: the repaint drives each from scratch.
      SETTINGS.screenInverted = SETTINGS.screenInverted ? 0 : 1;
      SETTINGS.saveToFile();
      renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "polarity");
      requestUpdate();
      return;
    case kViewLight: {
      const bool lightOn = !Frontlight.isOn();
      Frontlight.setOn(lightOn);
      SETTINGS.frontlightOn = lightOn ? 1 : 0;
      SETTINGS.saveToFile();
      break;
    }
    default:
      return;
  }
  RenderLock lock(*this);
  renderOverlay();
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void MangaReaderActivity::activateMoreRow(const int row) {
  using MA = EpubReaderMenuActivity::MenuAction;
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return;
  const auto action = moreItems[static_cast<size_t>(row)].action;
  if (action == MA::ROTATE_SCREEN) {
    static constexpr StrId kOrientIds[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                           StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
    overlayPopup.show(StrId::STR_ORIENTATION, kOrientIds, static_cast<int>(std::size(kOrientIds)),
                      SETTINGS.orientation % std::size(kOrientIds), [this](int idx) {
                        if (idx == SETTINGS.orientation) return;
                        applyMenuOrientation(static_cast<uint8_t>(idx));
                        discardOverlayPage();  // laid out for the old orientation
                        requestUpdate();
                      });
    paintOverlayPopup();
    return;
  }
  if (action == MA::AUTO_PAGE_TURN) {
    std::vector<std::string> labels;
    labels.reserve(std::size(PAGE_TURN_RATES));
    labels.emplace_back(tr(STR_STATE_OFF));
    for (size_t i = 1; i < std::size(PAGE_TURN_RATES); ++i) labels.push_back(std::to_string(PAGE_TURN_RATES[i]));
    overlayPopup.show(StrId::STR_AUTO_TURN_PAGES_PER_MIN, labels, automaticPageTurnActive ? autoTurnOption : 0,
                      [this](int idx) {
                        // Turns start once the sheet is closed. Not closeOverlay(): that
                        // dismisses the popup, freeing this callback while it runs.
                        toggleAutoPageTurn(static_cast<uint8_t>(idx));
                        {
                          RenderLock lock(*this);
                          overlay = Overlay::None;
                          toolbarUi.reset();
                        }
                        discardOverlayPage();  // the popup's close hook then repaints the page
                      });
    paintOverlayPopup();
    return;
  }
  // Leaf actions: close the sheet, then run the action as the list menu does.
  {
    RenderLock lock(*this);
    overlay = Overlay::None;
    toolbarUi.reset();
  }
  discardOverlayPage();
  onMenuAction(static_cast<int>(action));
}

// ---- Flashcard reviews ----

// The inline interval stretched by this session's skips (plus extraSkips); 0 when Off.
uint16_t MangaReaderActivity::inlineReviewMinutes(const uint16_t extraSkips) const {
  constexpr size_t kCount = sizeof(CrossPointSettings::FC_INLINE_MINUTES) / sizeof(uint8_t);
  const uint8_t idx = SETTINGS.flashcardInlineMinutesIdx < kCount ? SETTINGS.flashcardInlineMinutesIdx : 0;
  const uint16_t minutes = CrossPointSettings::FC_INLINE_MINUTES[idx];
  const uint16_t mult = std::min<uint16_t>(inlineReviewSkips + 1 + extraSkips, INLINE_REVIEW_MAX_MULTIPLIER);
  return static_cast<uint16_t>(minutes * mult);
}

void MangaReaderActivity::recordInlineReview(const bool skipped) {
  if (skipped && inlineReviewSkips < INLINE_REVIEW_MAX_MULTIPLIER) inlineReviewSkips++;
  inlineReviewBaseSecs = readingSecs();
}

bool MangaReaderActivity::maybeStartInlineReview() {
  const uint16_t minutes = inlineReviewMinutes(0);
  if (minutes == 0 || automaticPageTurnActive || !book || RenderLock::peek()) return false;
  if (!halClock.isAvailable()) return false;
  const uint32_t secs = readingSecs();
  if (secs <= inlineReviewBaseSecs || secs - inlineReviewBaseSecs < static_cast<uint32_t>(minutes) * 60UL) return false;

  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  if (!halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute)) return false;
  const uint32_t today = readingHistoryDayIndex(year, month, day);
  uint16_t dueCheck = 0;
  const bool checkDue = SETTINGS.flashcardTodayWords() > 0 && FlashcardDeck::hasDueSameDayCheck(millis()) &&
                        FlashcardDeck::dueSameDayChecks(book->getCachePath(), millis(), &dueCheck, 1) > 0;
  if (!checkDue && !FlashcardDeck::hasReadyCards(book->getCachePath(), today)) {
    recordInlineReview(/*skipped=*/false);  // nothing ready: restart the clock, no stretch
    return false;
  }

  constexpr size_t kCardCount = sizeof(CrossPointSettings::FC_INLINE_CARDS) / sizeof(uint8_t);
  const uint8_t cardIdx = SETTINGS.flashcardInlineCardsIdx < kCardCount ? SETTINGS.flashcardInlineCardsIdx : 0;
  const uint8_t cards = CrossPointSettings::FC_INLINE_CARDS[cardIdx];
  return startActivityForResultNoThrow<FlashcardReviewActivity>(
      [this](const ActivityResult& res) {
        const auto* fc = std::get_if<FlashcardReviewResult>(&res.data);
        recordInlineReview(res.isCancelled || !fc || fc->skipped);
        if (fc && fc->reviewed > 0) {
          if (fc->mastered > 0) {
            snprintf(inlineReviewMessage, sizeof(inlineReviewMessage), tr(STR_FC_REVIEW_TALLY_MASTERED),
                     static_cast<int>(fc->correct), static_cast<int>(fc->reviewed), static_cast<int>(fc->mastered));
          } else {
            snprintf(inlineReviewMessage, sizeof(inlineReviewMessage), tr(STR_FC_REVIEW_TALLY),
                     static_cast<int>(fc->correct), static_cast<int>(fc->reviewed));
          }
          showInlineReviewMessage = true;
          inlineReviewMessageTime = millis();
        }
        ignoreNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
        ignoreBackUntilRelease = true;
        requestUpdate();
      },
      renderer, mappedInput, book->getCachePath(), cards, minutes, inlineReviewMinutes(1));
}

bool MangaReaderActivity::showReviewPrompt() {
  if (!book) return false;
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  if (!halClock.isAvailable() || !halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute)) return false;
  const uint32_t today = readingHistoryDayIndex(year, month, day);
  const uint32_t nowMin = today * 1440u + hour * 60u + minute;

  // "<wait> <laters>", the EPUB format: a stamp over a day ahead came from a wrong clock.
  std::string askPath = book->getCachePath() + "/flashcard_ask.txt";
  uint32_t laters = 0;
  if (Storage.exists(askPath.c_str())) {
    char stamp[24] = {};
    if (Storage.readFileToBuffer(askPath.c_str(), stamp, sizeof(stamp)) > 0) {
      char* end = nullptr;
      const uint32_t wait = strtoul(stamp, &end, 10);
      laters = strtoul(end, nullptr, 10);
      if (nowMin < wait && wait - nowMin <= 1440u) return false;
    }
  }

  const FlashcardDeck::Stats stats = FlashcardDeck::computeStats(book->getCachePath(), today);
  const int size = SETTINGS.flashcardSessionSize();
  const int fresh = FlashcardDeck::newWordQuota(size, stats.boxHist[FlashcardDeck::LEARNING_BOX], stats.inboxReady,
                                                SETTINGS.flashcardLearningLimit());
  const int cards = fresh + std::min(size - fresh, stats.ready);
  SdDebugLog::log("MANGA", "review ask cards=%d new=%d ready=%d laters=%u", cards, fresh, stats.ready,
                  static_cast<unsigned>(laters));
  if (cards <= 0) return false;

  char body[80];
  int n = fresh > 0 ? snprintf(body, sizeof(body), tr(STR_FC_ASK_BODY_NEW), cards, fresh)
                    : snprintf(body, sizeof(body), tr(STR_FC_ASK_BODY), cards);
  if (laters > 0 && n > 0 && n < static_cast<int>(sizeof(body))) {
    snprintf(body + n, sizeof(body) - n, tr(STR_FC_ASK_LATER_N), static_cast<int>(laters));
  }
  const int hours = SETTINGS.flashcardAskAgainHours();
  char laterLabel[24];
  if (hours == 0) {
    snprintf(laterLabel, sizeof(laterLabel), "%s", tr(STR_TOMORROW));
  } else {
    snprintf(laterLabel, sizeof(laterLabel), tr(STR_FC_ASK_LATER_H), hours);
  }
  const uint32_t wakeMin = hours == 0 ? (today + 1) * 1440u : nowMin + static_cast<uint32_t>(hours) * 60u;
  return startActivityForResultNoThrow<ConfirmationActivity>(
      [this, askPath = std::move(askPath), wakeMin, laters](const ActivityResult& res) {
        const auto save = [askPath](const uint32_t wake, const uint32_t count) {
          char line[24];
          snprintf(line, sizeof(line), "%u %u", static_cast<unsigned>(wake), static_cast<unsigned>(count));
          Storage.writeFile(askPath.c_str(), String(line));
        };
        ignoreNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
        ignoreBackUntilRelease = true;
        if (res.isCancelled) {
          save(wakeMin, laters + 1);
          requestUpdate();
          return;
        }
        save(wakeMin, laters);
        auto review = makeUniqueNoThrow<FlashcardReviewActivity>(renderer, mappedInput, book->getCachePath());
        if (!review) {
          LOG_ERR("MANGA", "OOM: FlashcardReviewActivity");
          requestUpdate();
          return;
        }
        askReviewGraded = false;
        review->startOnEnter(&askReviewGraded);
        startActivityForResult(std::move(review), [this, save, wakeMin](const ActivityResult&) {
          if (askReviewGraded) save(wakeMin, 0);  // a graded card starts the Later count over
          ignoreBackUntilRelease = true;
          requestUpdate();
        });
      },
      renderer, mappedInput, tr(STR_FC_ASK_TITLE), body, laterLabel, tr(STR_FC_ASK_REVIEW), /*requireChoice=*/true);
}

// ---- Phrase selection and grammar stops ----

void MangaReaderActivity::selectionSpan(int& lo, int& hi) const {
  const int n = static_cast<int>(selectWords.size());
  const int cursor = std::clamp(selectCursor, 0, std::max(0, n - 1));
  const int anchor = selectAnchor >= 0 && selectAnchor < n ? selectAnchor : cursor;
  lo = std::min(anchor, cursor);
  hi = std::max(anchor, cursor);
}

int MangaReaderActivity::wordAtGlyph(const int glyph) const {
  int best = -1;
  for (size_t i = 0; i < selectWords.size(); i++) {
    if (selectWords[i].glyph > glyph) break;
    best = static_cast<int>(i);  // the word holding it, or the nearest before
  }
  return best;
}

int MangaReaderActivity::spanChars(const int lo, const int hi, bool& cjk) const {
  cjk = true;
  int chars = 0;
  const size_t end = std::min(selectCps.size(), static_cast<size_t>(selectWords[static_cast<size_t>(hi)].glyph) +
                                                    selectWords[static_cast<size_t>(hi)].len);
  for (size_t g = selectWords[static_cast<size_t>(lo)].glyph; g < end; g++) {
    const uint32_t cp = selectCps[g];
    if (cp == ' ' || cp == 0x3000) continue;
    chars++;
    if (cp < 0x2E80) cjk = false;
  }
  return chars;
}

void MangaReaderActivity::anchorRangeAt(const int glyph) {
  const int hit = wordAtGlyph(glyph);
  if (hit < 0) return;
  {
    RenderLock lock(*this);
    selectCursor = hit;
    selectAnchor = hit;
    // Without the box nothing shows the phrase growing: the next tapped word ends it.
    phraseTapRanging = !gloss;
    outlineOnlyUpdate = true;
  }
  requestUpdate();
}

void MangaReaderActivity::handleWordSelectTap(const int glyph) {
  const int hit = wordAtGlyph(glyph);
  if (hit < 0) return;
  if (selectAnchor >= 0) {
    int lo = 0;
    int hi = 0;
    selectionSpan(lo, hi);
    if (phraseTapRanging || (hit >= lo && hit <= hi)) {
      // The phrase ends on the tapped word, or a tap inside it looks it up.
      if (phraseTapRanging) {
        RenderLock lock(*this);
        selectCursor = hit;
      }
      lookUpSelectedWord();
      return;
    }
    // Outside the phrase: drop it and select the word tapped.
    {
      RenderLock lock(*this);
      selectAnchor = -1;
      selectCursor = hit;
      outlineOnlyUpdate = true;
    }
    requestUpdate();
    return;
  }
  // Without the box a tap looks the word up; with it, the first tap selects and the second opens.
  if (!gloss || hit == selectCursor) {
    {
      RenderLock lock(*this);
      selectCursor = hit;
    }
    lookUpSelectedWord();
    return;
  }
  {
    RenderLock lock(*this);
    selectCursor = hit;
    outlineOnlyUpdate = true;
  }
  requestUpdate();
}

// A 4 px frame says a phrase is open.
int MangaReaderActivity::glossFrame() const { return selectAnchor >= 0 ? 4 : kGlossFrame; }

void MangaReaderActivity::preLookupTrampoline(void* ctx, const std::string&) {
  static_cast<MangaReaderActivity*>(ctx)->applyLookupDict();
}

void MangaReaderActivity::applyLookupDict() {
  if (!lookupGrammar) {
    restoreLookupDict();
    return;
  }
  // A grammar stop opens on the grammar dictionary's full entry, as in EPUB.
  const int idx = DictTabs::grammarDictIndex();
  if (idx < 0) return;
  if (!grammarDictApplied) {
    lookupSessionDict = Dictionary::sessionDictPath();
    lookupSessionPromo = Dictionary::sessionPathIsFallbackPromotion();
  }
  grammarDictApplied =
      DictUtils::applyCardDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
  if (!grammarDictApplied) DictUtils::restoreSessionDict(lookupSessionDict, lookupSessionPromo);
  SdDebugLog::log("MANGA", "grammar stop lookup applied=%d", grammarDictApplied ? 1 : 0);
}

void MangaReaderActivity::restoreLookupDict() {
  if (!grammarDictApplied) return;
  DictUtils::restoreSessionDict(lookupSessionDict, lookupSessionPromo);
  grammarDictApplied = false;
}
