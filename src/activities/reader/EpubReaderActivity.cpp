#include "EpubReaderActivity.h"

#include <BlockCache.h>
#include <Epub/OtherLanguage.h>
#include <Epub/Page.h>
#include <Epub/PageTextExtractor.h>
#include <Epub/blocks/BookFontSizes.h>
#include <Epub/blocks/TextBlock.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <I18n.h>
#include <InflateReader.h>
#include <KOReaderDocumentId.h>
#include <Logging.h>
#include <Memory.h>
#include <MissingGlyphLog.h>
#include <ResidentFiles.h>
#include <SdDebugLog.h>
#include <SdSystemDir.h>
#include <Serialization.h>
#include <TrustedTime.h>
#include <TtfEpdFont.h>
#include <Utf8.h>
#include <ZipFile.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>

#include "../settings/DictionarySelectActivity.h"
#include "../settings/TextSettingsActivity.h"
#include "BookFontSystem.h"
#include "BookStatsActivity.h"
#include "BookmarkStore.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DailyReadingLog.h"
#include "DictNotesActivity.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderBookmarksActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderFootnoteSelectActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderTranslationActivity.h"
#include "EpubReaderUtils.h"
#include "FlashcardListActivity.h"
#include "FlashcardReviewActivity.h"
#include "GlobalReadingStats.h"
#include "HighlightActionActivity.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncActivity.h"
#include "LookedUpWordsActivity.h"
#include "MappedInputManager.h"
#include "ProgressMapper.h"
#include "QrDisplayActivity.h"
#include "QueuedTurns.h"
#include "ReaderFontSizes.h"
#include "ReaderLineSpacing.h"
#include "ReaderOptionsActivity.h"
#include "ReaderSettingsIO.h"
#include "ReaderToolbarUi.h"
#include "ReaderUtils.h"
#include "ReadingSummaryActivity.h"
#include "ReadingTimeHistory.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SyncScopeSelectionActivity.h"
#include "WordSelectionScan.h"
#include "activities/TapFeedback.h"
#include "activities/TouchFeedback.h"
#include "activities/util/ChoicePromptActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/IntervalSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#include "util/BookDisplayTitle.h"
#include "util/BookmarkAnchors.h"
#include "util/ButtonNavigator.h"
#include "util/Dictionary.h"
#include "util/DictionaryActivityUtils.h"
#include "util/DictionaryRegistry.h"
#include "util/FlashcardDeck.h"
#include "util/IndexTermPage.h"
#include "util/ListSwipeScroll.h"
#include "util/LoanDue.h"
#include "util/LookupMarks.h"
#include "util/MissingGlyphReport.h"
#include "util/PageGlyphSnapshot.h"
#include "util/PageMarks.h"
#include "util/PictureOnlyPage.h"
#include "util/PluginEvents.h"
#include "util/PluginLocations.h"
#include "util/QuoteSpan.h"
#include "util/ReaderStatusBar.h"
#include "util/ScreenRefresh.h"
#include "util/ScreenshotUtil.h"
#include "util/SessionTally.h"
#include "util/TouchDiag.h"

//[[
// The page a stored fraction names.
//
// A mark records page / pageCount, so multiplying back must return that page -- but in
// float it lands a hair under for about 4% of page/total pairs (13 of 22 comes back 12),
// and a plain truncation then opens one page early. That reads as a bookmark landing
// beside its own highlight, because PageMarks slices the page on >= and keeps the mark
// where it belongs while the jump goes elsewhere. The epsilon is far below one page and
// only ever snaps a fraction already within a rounding error of a page boundary.
//]]
static int pageFromFraction(const float fraction, const int pageCount) {
  if (pageCount <= 0) return 0;
  int page = static_cast<int>(fraction * static_cast<float>(pageCount) + 1e-4f);
  if (page < 0) page = 0;
  if (page >= pageCount) page = pageCount - 1;
  return page;
}

// What the book's marks looked like when the book-open adoption pass last ran, so a wake
// from sleep does not re-attempt work that already failed. onEnter runs on every wake,
// and an anchor that does not resolve in this copy would otherwise cost a chapter stream
// each time.
//
// BOTH halves are needed. The clock alone misses the case that matters: a sync merges in
// marks whose versions are BELOW this book's clock -- which is normal, since adopting one
// stamps a version above everything the peer has ever sent -- so observeVersion() does
// not move it and a genuinely new mark looks like no change at all. The pending count
// catches exactly that. The clock then catches the converse, a mark deleted and another
// arriving between two opens, because a deletion stamps a tombstone above the clock.
struct AdoptMarker {
  uint32_t clock = UINT32_MAX;
  uint16_t pending = UINT16_MAX;
  bool operator==(const AdoptMarker& o) const { return clock == o.clock && pending == o.pending; }
};
static constexpr uint8_t ADOPT_MARKER_FILE_VERSION = 2;

static AdoptMarker currentAdoptMarker() {
  return AdoptMarker{BOOKMARKS.clock(), static_cast<uint16_t>(BOOKMARKS.countUnplacedForeign())};
}

// A missing, short or stale-versioned file reads as "never ran", which costs one pass.
static AdoptMarker lastAdoptMarker(const std::string& cachePath) {
  HalFile f;
  if (!Storage.openFileForRead("ERS", cachePath + "/koadopt.bin", f)) return AdoptMarker{};
  uint8_t data[7];
  if (f.read(data, sizeof(data)) != static_cast<int>(sizeof(data)) || data[0] != ADOPT_MARKER_FILE_VERSION) {
    return AdoptMarker{};
  }
  AdoptMarker m;
  m.clock = static_cast<uint32_t>(data[1]) | (static_cast<uint32_t>(data[2]) << 8) |
            (static_cast<uint32_t>(data[3]) << 16) | (static_cast<uint32_t>(data[4]) << 24);
  m.pending = static_cast<uint16_t>(data[5]) | static_cast<uint16_t>(data[6] << 8);
  return m;
}

static void writeAdoptMarker(const std::string& cachePath, const AdoptMarker& m) {
  HalFile f;
  if (!Storage.openFileForWrite("ERS", cachePath + "/koadopt.bin", f)) return;
  const uint8_t data[7] = {ADOPT_MARKER_FILE_VERSION,           static_cast<uint8_t>(m.clock),
                           static_cast<uint8_t>(m.clock >> 8),  static_cast<uint8_t>(m.clock >> 16),
                           static_cast<uint8_t>(m.clock >> 24), static_cast<uint8_t>(m.pending),
                           static_cast<uint8_t>(m.pending >> 8)};
  f.write(data, sizeof(data));
}

namespace {
// The X4 Pro carries the X4's panel but sits outside isXteinkDevice() (that
// helper also gates power management). Overlay refresh choices are per-panel:
// this family runs the grayscale anti-aliasing pass, so chrome painted over a
// fresh page needs the HALF ghost-cleanup and closing re-renders the page.
bool xteinkClassPanel() { return gpio.isXteinkDevice() || BoardConfig::isX4Pro() || BoardConfig::isEegoA4(); }

// Bottom reserve for the status bar under the page text, past the screen margin. The EEGO A4
// draws its progress bar inside the bezel inset and lowers the status line by
// statusBarOffsetY (BaseTheme::drawReaderStatusBar); the text follows it down.
int readerStatusBarReserve(const GfxRenderer& renderer, const bool automaticPageTurnActive) {
  const int statusBarHeight = UITheme::getReaderStatusBarHeight();
  if (automaticPageTurnActive &&
      (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight())) {
    return statusBarHeight + UITheme::getInstance().getMetrics().statusBarVerticalMargin;
  }
  const bool textLane = UITheme::getStatusBarHeight() > UITheme::getProgressBarHeight();
  return textLane ? std::max(0, statusBarHeight - UITheme::getStatusBarOffsetY(renderer) +
                                    UITheme::getBottomBarTextLift(renderer))
                  : statusBarHeight;
}

using ReaderUtils::oneBitImagePanel;

// pagesPerRefresh now comes from SETTINGS.getRefreshFrequency()
// pages per minute, first item is 1 to prevent division by zero if accessed
constexpr int PAGE_TURN_RATES[] = {1, 1, 3, 6, 12};

// Per-book orientation cache file (.crosspoint/epub_<hash>/orientation.bin).
// Byte 0 = version, byte 1 = orientation value.
constexpr uint8_t ORIENTATION_FILE_VERSION = 1;

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

// Name of the finished-books subfolder. The full path is relative to the book's
// own folder, so a book in "/readeck/foo.epub" finishes into "/readeck/read/",
// while a book at the card root still goes to "/read/" (back-compat).
constexpr char READ_SUBFOLDER[] = "read";

// True if the book already sits directly inside a "read" folder, i.e. its
// immediate parent directory is named "read" ("/read/x", "/readeck/read/x").
// Non-allocating-ish; cheap enough for loop(). Prevents re-moving finished books.
bool isInReadFolder(const std::string& path) {
  const size_t lastSlash = path.rfind('/');
  if (lastSlash == std::string::npos || lastSlash == 0) return false;  // root-level file
  const size_t prevSlash = path.rfind('/', lastSlash - 1);
  const std::string dirName = path.substr(prevSlash + 1, lastSlash - prevSlash - 1);
  return dirName == READ_SUBFOLDER;
}

// Pick a non-colliding destination inside the "read" subfolder of the book's own
// directory for a finished book. Mirrors the suffixing scheme used elsewhere:
// "name.epub" -> "name (2).epub", etc.
std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;
  // Parent dir without trailing slash: "" for a root file, "/readeck" for a
  // server-foldered book. readDir then becomes "/read" or "/readeck/read".
  const std::string parentDir = (lastSlash != std::string::npos) ? srcPath.substr(0, lastSlash) : "";
  const std::string readDir = parentDir + "/" + READ_SUBFOLDER;

  Storage.mkdir(readDir.c_str());
  std::string dstPath = readDir + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = readDir + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

// Relocate a finished book and all its sidecar state (cache dir, bookmarks, recents
// entry, resume pointer) into /read/ via relocateBookSidecars().
// On rename failure: LOG_ERR and leave everything in place (no UI alert subsystem here).
void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  relocateBookSidecars(srcPath, dstPath);
}

bool isSnippetWhitespace(const std::string_view word) {
  if (word.empty()) return true;
  return std::all_of(word.begin(), word.end(),
                     [](const char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; });
}

void buildBookmarkSnippet(const Page& page, char* out, const size_t outSize) {
  if (!out || outSize == 0) return;
  out[0] = '\0';
  size_t len = 0;

  for (const auto& el : page.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    const auto& block = line.getBlock();
    if (!block) continue;
    const uint16_t wordCount = block->wordCount();
    for (uint16_t wi = 0; wi < wordCount; wi++) {
      const char* wordStr = block->wordText(wi);  // NUL-terminated
      const size_t wordLen = block->wordTextLen(wi);
      if (isSnippetWhitespace(std::string_view(wordStr, wordLen))) continue;
      const size_t separatorLen = len > 0 ? 1 : 0;
      if (len + separatorLen + wordLen >= outSize) return;
      if (separatorLen > 0) out[len++] = ' ';
      memcpy(out + len, wordStr, wordLen);
      len += wordLen;
      out[len] = '\0';
    }
  }
}

// Persists `sessionSecs` of reading time to both per-book and global stats on exit.
// `dated` is true when a clock source (X3 DS3231 RTC, or X4 NTP-synced system clock)
// supplied a calendar date for this session; dated sessions feed the weekly/monthly/
// yearly/heatmap history, undated ones (no clock available) fall back to
// `unattributedSeconds` — counted in totals but not dated.
void recordReadingSession(const std::string& cachePath, BookReadingStats& bookStats, uint32_t sessionSecs, bool dated,
                          uint16_t year, uint8_t month, uint8_t day, uint8_t dayOfWeek, uint8_t hour, uint8_t minute) {
  if (sessionSecs > 0) {
    bookStats.totalReadingSeconds += sessionSecs;
    if (dated) {
      // "Last read on ..." stamp for the Vega hero card -- only set on dated
      // (clock-available) sessions, encoded the same way as ReadingTimeHistory's
      // heatmapAnchorDay so the UI can reuse its day-index formatting helpers.
      // An undated session further down leaves this untouched rather than
      // clobbering a known-good stamp with "unknown".
      bookStats.lastReadDayIndex = readingHistoryDayIndex(year, month, day);
      bookStats.lastReadHour = hour;
      bookStats.lastReadMinute = minute;

      auto bookHistory = makeUniqueNoThrow<ReadingTimeHistory>();
      if (bookHistory) {
        const std::string historyPath = cachePath + "/book_time_history.bin";
        ReadingTimeHistory::load(historyPath, *bookHistory);
        bookHistory->recordDay(year, month, day, dayOfWeek, sessionSecs);
        ReadingTimeHistory::save(historyPath, *bookHistory);
      }
      DailyReadingLog::add((cachePath + "/book_daily.bin").c_str(), readingHistoryDayIndex(year, month, day),
                           sessionSecs);
    } else {
      bookStats.unattributedSeconds += sessionSecs;
    }

    auto global = makeUniqueNoThrow<GlobalReadingStats>();
    if (global) {
      GlobalReadingStats::load(*global);
      global->totalReadingSeconds += sessionSecs;
      if (dated) {
        global->history.recordDay(year, month, day, dayOfWeek, sessionSecs);
        DailyReadingLog::add(DailyReadingLog::PATH, readingHistoryDayIndex(year, month, day), sessionSecs);
      } else {
        global->unattributedSeconds += sessionSecs;
      }
      global->save();
    }
  }
  bookStats.save(cachePath);
}

// Takes a discarded session's `sessionSecs` back out of the same stores recordReadingSession()
// added it to. The sync baselines are clamped so "time since last sync" cannot wrap.
void unrecordReadingSession(const std::string& cachePath, BookReadingStats& bookStats, uint32_t sessionSecs, bool dated,
                            uint16_t year, uint8_t month, uint8_t day, uint8_t dayOfWeek) {
  if (sessionSecs == 0) return;
  const auto takeFrom = [sessionSecs](uint32_t& v) { v = v > sessionSecs ? v - sessionSecs : 0; };
  takeFrom(bookStats.totalReadingSeconds);
  bookStats.lastSyncReadingSeconds = std::min(bookStats.lastSyncReadingSeconds, bookStats.totalReadingSeconds);
  bookStats.lastSyncPromptSkipSeconds = std::min(bookStats.lastSyncPromptSkipSeconds, bookStats.totalReadingSeconds);
  bookStats.lastInlineReviewSeconds = std::min(bookStats.lastInlineReviewSeconds, bookStats.totalReadingSeconds);
  if (dated) {
    auto bookHistory = makeUniqueNoThrow<ReadingTimeHistory>();
    if (bookHistory) {
      const std::string historyPath = cachePath + "/book_time_history.bin";
      ReadingTimeHistory::load(historyPath, *bookHistory);
      bookHistory->removeDay(year, month, day, dayOfWeek, sessionSecs);
      ReadingTimeHistory::save(historyPath, *bookHistory);
    }
    DailyReadingLog::subtract((cachePath + "/book_daily.bin").c_str(), readingHistoryDayIndex(year, month, day),
                              sessionSecs);
  } else {
    takeFrom(bookStats.unattributedSeconds);
  }

  auto global = makeUniqueNoThrow<GlobalReadingStats>();
  if (global) {
    GlobalReadingStats::load(*global);
    takeFrom(global->totalReadingSeconds);
    if (dated) {
      global->history.removeDay(year, month, day, dayOfWeek, sessionSecs);
      DailyReadingLog::subtract(DailyReadingLog::PATH, readingHistoryDayIndex(year, month, day), sessionSecs);
    } else {
      takeFrom(global->unattributedSeconds);
    }
    global->save();
  } else {
    LOG_ERR("ERS", "OOM: global stats, skip left global time in place");
  }
  bookStats.save(cachePath);
}

// Chapter image number of the page's first image, UINT16_MAX when it shows none.
uint16_t firstChapterImageIndex(const Page& page) {
  for (const auto& el : page.elements) {
    if (el->getTag() == TAG_PageImage) return static_cast<const PageImage&>(*el).getImageBlock().chapterImageIndex();
  }
  return UINT16_MAX;
}

// Pages at and after `from` searched for an image bookmark's image: the offset it carries
// names the page right after the text before the image, and a run of photos with no text
// between them follows from there.
constexpr int kImageSearchPages = 8;

// The page in [from, from + kImageSearchPages) that shows chapter image `imageIndex`, or -1.
int pageShowingImage(Section& section, const int from, const int pageCount, const uint16_t imageIndex) {
  if (imageIndex == UINT16_MAX) return -1;
  for (int p = std::max(0, from); p < pageCount && p < from + kImageSearchPages; p++) {
    const auto page = section.loadPage(p);
    if (!page) continue;
    for (const auto& el : page->elements) {
      if (el->getTag() == TAG_PageImage &&
          static_cast<const PageImage&>(*el).getImageBlock().chapterImageIndex() == imageIndex) {
        return p;
      }
    }
  }
  return -1;
}

// A button contact is closed right now. Reads the Xteink ADC ladder and power pin only; on other
// boards a press stops the build once the loop has debounced it.
// A button contact is closed or a finger is on the screen. Touch is only sampled by the main loop,
// so a build step pumps it here: a swipe made during the step is kept for the next frame.
bool inputContactClosed() {
  if (gpio.rawInputActive()) return true;
  if (!gpio.hasTouch()) return false;
  gpio.pumpButtons();
  return gpio.isTouchContactDown();
}

}  // namespace

namespace {
// Glyphs the vector fonts drew blank for want of memory; 0 on builds without them.
uint32_t fontGlyphDrops() {
#if CROSSPOINT_VECTOR_FONTS
  return TtfEpdFont::droppedGlyphCount();
#else
  return 0;
#endif
}
}  // namespace

bool EpubReaderActivity::deferPageToWordSelect() {
  if (!deferNextPageDisplay_) return false;
  deferNextPageDisplay_ = false;
  // The refresh cadence advances exactly as displayWithRefreshCycle would; a cleanup that is due
  // is handed to word-select's first frame, which pushes this page.
  const bool disabled = pagesUntilFullRefresh == CrossPointSettings::REFRESH_COUNTDOWN_DISABLED;
  const bool maintenanceDue = !disabled && pagesUntilFullRefresh <= 1;
  if (maintenanceDue) {
    SdDebugLog::log("RFRSH", "maint (gloss turn) countdown=%d", pagesUntilFullRefresh);
    renderer.promoteNextRefresh(HalDisplay::HALF_REFRESH, "gloss-turn");
    statsCheckpointPending = true;
    pagesUntilFullRefresh = SETTINGS.getEffectiveRefreshFrequency();
  } else if (!disabled) {
    pagesUntilFullRefresh--;
  }
  pageDisplayDeferred_ = true;
  return true;
}

size_t EpubReaderActivity::shedResidentDictionaries(const size_t wantFree, const char* why) {
  const size_t before = HalMemory::getPsramHeap().freeBytes;
  if (HalMemory::getPsramHeap().totalBytes == 0 || before >= wantFree) return 0;
  size_t freed = ResidentFiles::shed(wantFree);
  // Still short: the dictionary block cache (about 1 MB) goes too. A paused prescan may hold
  // pointers into it, so it goes first.
  if (HalMemory::getPsramHeap().freeBytes < wantFree) {
    dropLookupPrescan();
    freed += BlockCache::release();
  }
  SdDebugLog::log("MEM", "resident dictionaries shed (%s) %u KB psram %u->%u drops=%u", why, (unsigned)(freed / 1024),
                  (unsigned)before, (unsigned)HalMemory::getPsramHeap().freeBytes, (unsigned)fontGlyphDrops());
  return freed;
}

void EpubReaderActivity::onEnter() {
  Activity::onEnter();

  if (!epub) {
    return;
  }
  pluginDocument = PluginLocations::isPluginFile(epub->getPath());
  // The last book's dictionary indexes stay resident in PSRAM; this book's fonts load next and
  // draw blank characters when their glyph arenas cannot grow, so the indexes give way first.
  shedResidentDictionaries(kPsramFreeAtOpen, "open");
  // Missing glyphs are reported once per opened book.
  MissingGlyphLog::reset();

  // If the book was moved/renamed outside the firmware, re-key its orphaned cache dir
  // (progress, stats, sections) before setupCacheDir() creates a fresh empty one.
  tryRecoverBookCache(epub->getPath());

  // Reset the per-session image render-failure memory (upstream #1003 placeholders).
  // Orientation is applied below from the book's saved value (APP_STATE.activeOrientation).
  ImageBlock::clearSessionRenderFailures();

  // Lazy image extraction (#2611): section builds only header-probe images for
  // their dimensions; the first render of an image page pulls the file out of the
  // EPUB through this hook. Function pointer + context (not std::function) — this
  // feeds render-loop code. Cleared in onExit before the epub shared_ptr drops.
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest) {
    return static_cast<Epub*>(ctx)->extractItemToFile(src, dest);
  });

  epub->setupCacheDir();
  ensureCacheContentId(epub->getPath(), epub->getCachePath());
  // First open of a device-tagged book (e.g. "book (X3).epub"): seed its fresh
  // cache with reading stats + heatmap/timeline from the untagged sibling. When
  // an import happens, arm the open sync prompt below (regardless of threshold) so
  // the freshly seeded book reconciles progress with the server.
  const bool importedSiblingStats = importSiblingStatsIfNew(epub->getPath(), epub->getCachePath());

  // Load this book's saved orientation; fall back to the global default if none.
  APP_STATE.activeOrientation = SETTINGS.orientation;
  {
    HalFile of;
    if (Storage.openFileForRead("ERS", epub->getCachePath() + "/orientation.bin", of)) {
      uint8_t odata[2];
      if (of.read(odata, 2) == 2 && odata[0] == ORIENTATION_FILE_VERSION &&
          odata[1] < CrossPointSettings::ORIENTATION_COUNT) {
        APP_STATE.activeOrientation = odata[1];
      }
    }
  }

  // Also layout math (the hidden band's strip goes to the page), so before any render too.
  ReaderStatusBar::load(epub->getCachePath());

  // Configure screen orientation for this book.
  // NOTE: This affects layout math and must be applied before any render calls.
  ReaderUtils::applyOrientation(renderer, APP_STATE.activeOrientation);

  // Load per-book reader settings; seed from current globals on first open.
  bool freshBookSettings = false;
  {
    CrossPointSettings::ReaderOverride bookOverride;
    if (!ReaderSettingsIO::load(epub->getCachePath(), bookOverride)) {
      freshBookSettings = true;
      // First open — snapshot the current global render defaults for this book.
      bookOverride.active = true;
      bookOverride.fontFamily = SETTINGS.fontFamily;
      bookOverride.fontPointSize = SETTINGS.fontPointSize;
      bookOverride.lineSpacing = SETTINGS.lineSpacing;
      bookOverride.paragraphAlignment = SETTINGS.paragraphAlignment;
      bookOverride.hyphenationEnabled = SETTINGS.hyphenationEnabled;
      bookOverride.paragraphSpacing = SETTINGS.paragraphSpacing;
      bookOverride.paragraphIndent = SETTINGS.paragraphIndent;
      bookOverride.screenMargin = SETTINGS.screenMargin;
      bookOverride.screenMarginVertical = SETTINGS.screenMarginVertical;
      bookOverride.wordSpacing = SETTINGS.wordSpacing;
      bookOverride.characterSpacing = SETTINGS.characterSpacing;
      bookOverride.textWeight = SETTINGS.textWeight;
      bookOverride.embeddedStyle = SETTINGS.embeddedStyle;
      bookOverride.publisherFonts = SETTINGS.publisherFonts;
      bookOverride.textAntiAliasing = SETTINGS.textAntiAliasing;
      bookOverride.focusReadingEnabled = SETTINGS.focusReadingEnabled;
      bookOverride.inlineGlossEnabled = SETTINGS.dictInlineGlossEnabled;
      bookOverride.swapWordSelectAxes = SETTINGS.swapWordSelectAxes;
      bookOverride.dictLineSpacing = CrossPointSettings::ReaderOverride::DICT_LINE_SPACING_GLOBAL;
      bookOverride.dictFontPointSize = CrossPointSettings::ReaderOverride::DICT_FONT_SIZE_GLOBAL;
      bookOverride.dictCharacterSpacing = CrossPointSettings::ReaderOverride::DICT_CHAR_SPACING_GLOBAL;
      bookOverride.otherDictFontPointSize = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
      bookOverride.otherDictLineSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
      bookOverride.otherDictCharSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
      bookOverride.dictParaSpacing = CrossPointSettings::ReaderOverride::DICT_PARA_SPACING_GLOBAL;
      bookOverride.otherDictParaSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
      static_assert(sizeof(bookOverride.sdFontFamilyName) == sizeof(SETTINGS.sdFontFamilyName),
                    "sdFontFamilyName size mismatch");
      strncpy(bookOverride.sdFontFamilyName, SETTINGS.sdFontFamilyName, sizeof(bookOverride.sdFontFamilyName) - 1);
      bookOverride.sdFontFamilyName[sizeof(bookOverride.sdFontFamilyName) - 1] = '\0';
      if (!ReaderSettingsIO::write(epub->getCachePath(), bookOverride)) {
        LOG_ERR("ERS", "Failed to seed per-book reader settings");
      }
    }
    SETTINGS.setReaderOverride(bookOverride);
  }

  // Reload any SD-card font at this book's (override) size before the first layout,
  // so SD/CJK fonts honor the per-book font size like built-in fonts do.
  sdFontSystem.ensureLoaded(renderer);
#if CROSSPOINT_VECTOR_FONTS
  bookFontSystem.sync(epub, renderer);
#endif

  bool progressLoaded = false;
  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[10];
    int dataSize = f.read(data, sizeof(data));
    if (dataSize == 4 || dataSize == 6 || dataSize == 10) {
      progressLoaded = true;
      currentSpineIndex = data[0] + (data[1] << 8);
      nextPageNumber = data[2] + (data[3] << 8);
      if (nextPageNumber == UINT16_MAX) {
        // UINT16_MAX is an in-memory navigation sentinel for "open previous
        // chapter on its last page". It should never be treated as persisted
        // resume state after sleep or reopen.
        LOG_DBG("ERS", "Ignoring stale last-page sentinel from progress cache");
        nextPageNumber = 0;
      }
      cachedSpineIndex = currentSpineIndex;
      LOG_DBG("ERS", "Loaded cache: %d, %d", currentSpineIndex, nextPageNumber);
    }
    if (dataSize == 6) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
    } else if (dataSize == 10) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
      cachedVisibleTextOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                                (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
    }
  }
  // Only a book with no saved position starts at the text reference; a reader
  // who paged back into spine 0 stays there.
  if (!progressLoaded && currentSpineIndex == 0) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
      cachedVisibleTextOffset.reset();
      LOG_DBG("ERS", "Opened for first time, navigating to text reference at index %d", textSpineIndex);
    }
  }

  // The book's reading language decides furigana labels and the layout spec; settle it before
  // the first layout. The sniff reads the current spine item, so it follows the position load.
  loadLanguageChoice();
  sniffLanguageIfNeeded();
  refreshBookScript();
  // The language's default font replaces the seeded one; the language is settled only now.
  if (freshBookSettings) applyBookLanguageFont();
  // After every font this book draws with is loaded, before the first page renders.
  restorePageGlyphSnapshot();

  // Drop the remembered book before the first layout, and put it back only once a page
  // has rendered (commitOpenBook). A book that cannot be indexed would otherwise be
  // reopened on every wake, with no way out but pulling the card.
  if (!APP_STATE.openEpubPath.empty()) {
    APP_STATE.openEpubPath.clear();
    APP_STATE.saveToFile();
  }

  loadLinkStack();
  BOOKMARKS.loadForBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), "epub");
  // A translations file from an earlier format is rewritten in the current one first.
  PageTranslationStore::upgrade(epub->getPath(), epub->getCachePath(), epub->getTitle(), epub->getAuthor(),
                                effectiveLanguage_.empty() ? epub->getLanguage() : effectiveLanguage_);
  xlat_.load(epub->getPath(), epub->getCachePath());
  // Place anything a sync pulled from a KOReader peer before the first page is drawn.
  // Such a mark arrives carrying that peer's own estimate of where it is, which is not a
  // page fraction of this pagination, so until it is placed it opens on the wrong page
  // and PageMarks looks for its text on a page the text is not on. Adopting it here --
  // rather than only at the start of the next sync -- is what makes it right on the sync
  // that fetched it instead of the one after.
  //
  // Gated twice, because onEnter runs on every wake from sleep, not just a real open, and
  // a mark whose anchor does not resolve in this copy of the book would otherwise cost a
  // chapter stream every time. Both tests are free: a resident field, and 5 bytes.
  if (BOOKMARKS.countUnplacedForeign() > 0 && !(currentAdoptMarker() == lastAdoptMarker(epub->getCachePath()))) {
    // Same discipline as launchKoSync's release block: resolving an anchor re-streams and
    // inflates the spine item. No section exists yet (the first is built by the render
    // below) so there is only the framebuffer to lend, and nothing renders until then.
    {
      RenderLock lock(*this);
      GfxRenderer::FrameBufferLoan loan(renderer);
      BookmarkAnchors::adoptForeign(epub, renderer, /*onlyUnplaced=*/true);
    }
    // After the pass, so it records what the pass left behind: whatever is still unplaced
    // now stays unplaced until something actually changes this book's marks.
    writeAdoptMarker(epub->getCachePath(), currentAdoptMarker());
  }
  reloadLookupMarks();

  readingStats = BookReadingStats::load(epub->getCachePath());
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  SessionTally::get().reset();
  summaryStartBp_ = -1;
  summaryPages_ = 0;
  currentPageVisibleMs = 0UL;
  sessionIdleExcessSecs = 0;
  sessionCommittedSecs = 0;
  for (auto& c : sessionChunks_) c = {};
  statsCheckpointPending = false;
  // Start the inline-review clock at this session's zero, with no skips carried in: the first
  // review of a session is always a full interval away, however long the book has been read.
  inlineReviewBaseSecs = readingTotalSeconds();
  inlineReviewSkips = 0;

  // Arm the open/wake sync prompt if enough reading has accrued since the last sync. Evaluated
  // here (session just started, so the count is the prior unsynced reading), but shown only after
  // the first page render — see loop(). After a sync the marker resets, so resuming via goToReader
  // from KOReaderSyncActivity won't re-arm. Pointless without credentials.
  // A first-open sibling-stats import also arms it (one-time event), bypassing the threshold/opt-in
  // gate so the freshly seeded book reconciles progress with the server immediately.
  openSyncPromptArmed_ = !pluginDocument && KOREADER_STORE.hasCredentials() &&
                         (importedSiblingStats || (SETTINGS.syncPromptOnOpen && syncPromptThresholdReached()));
  reviewPromptArmed_ = SETTINGS.flashcardAskOnOpen != 0;

  // Trigger first update
  requestUpdate();
}

void EpubReaderActivity::onExit() {
  Activity::onExit();
  savePageGlyphSnapshot();                     // before the fonts below reload at the global size
  applyBookDictLang(Dictionary::kNoBookLang);  // screens outside the book see every dictionary
  dropLookupPrescan();

  // Flush BEFORE the ReaderExit event: the session's final progress must be
  // durable before a subscriber can act on the exit notification.
  flushReaderSession();
  if (epub && !pluginDocument && pluginevents::anySubscriber(pluginevents::Event::ReaderExit)) {
    const ScreenshotInfo info = getScreenshotInfo();
    char percent[8];
    char endPercent[8];
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    const pluginevents::Var vars[] = {
        {"book", epub->getPath().c_str()}, {"percent", percent}, {"end_percent", endPercent}};
    pluginevents::emit(pluginevents::Event::ReaderExit, vars, 3);
  }

  dropLookahead();

  // The lazy-image extractor holds a raw pointer to this activity's epub; drop it
  // before the activity (and the shared_ptr) goes away (#2611).
  ImageBlock::setExtractor(nullptr, nullptr);

  // Free the toolbar overlay's page snapshot (up to 48 KB of BW chunks) if one
  // is still held. Upstream does this in a destructor; this fork frees in
  // onExit() like every other activity resource.
  discardOverlayPage();

  // The looked-up-word index is per book: hand its 2 KB back for the home screen.
  LookupMarks::getInstance().clear();

  if (epub && sessionStartMs > 0) {
    // Account the page being viewed at exit: fold its final visible segment into the page's
    // accumulated visible time, then apply the idle cap to that total before committing.
    accumulateVisibleSegment();
    accountIdleExcess(currentPageVisibleMs);
    currentPageVisibleMs = 0UL;

    // Final flush of any reading time the periodic checkpoints haven't persisted yet.
    commitReadingTime(0);

    sessionStartMs = 0UL;
    pageShownAtMs = 0UL;
  }

  // Restore global render settings view for home screen / settings / TXT reader.
  SETTINGS.clearReaderOverride();
#if CROSSPOINT_VECTOR_FONTS
  bookFontSystem.close();
#endif
  // Reload any SD-card font back to the global size so the home/library UI (which
  // does not re-sync the SD font itself) matches the global font size again.
  sdFontSystem.ensureLoaded(renderer);
  // Drop any size the dictionary added on top (ensureFontSize). ensureLoaded above only
  // reloads when the family changed, so a dictionary-only size otherwise stays resident for
  // the rest of the session, holding per-style tables mid-heap. Reloaded on the next lookup.
  sdFontSystem.releaseExtraSizes(renderer);
  sdFontSystem.releaseBookSizes(renderer);

  // Reset orientation back to portrait for the rest of the UI
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  // Restore the global-default invariant for non-reader UI.
  APP_STATE.activeOrientation = SETTINGS.orientation;
  ReaderStatusBar::unload();

  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();
  BOOKMARKS.unload();
  // Flush any progress the debounce hasn't written yet, so a normal exit/sleep never loses pages
  // (only a hard power-off between debounced writes can). No-op when already current.
  if (epub && section &&
      (currentSpineIndex != lastSavedSpine_ || static_cast<int>(section->currentPage) != lastSavedPage_)) {
    saveProgress(currentSpineIndex, section->currentPage, section->pageCount);
  } else if (epub && verticalSection && !verticalSection->isBuilding() &&
             (currentSpineIndex != lastSavedSpine_ || verticalSection->currentPage != lastSavedPage_)) {
    saveProgress(currentSpineIndex, verticalSection->currentPage, verticalSection->pageCount);
  }

  // Leaving mid-link loses the in-RAM return stack on deep sleep. Progress stays on the
  // page being viewed; the stack is persisted so Back still returns to the link origin.
  if (jumpMarkCount_ > 0 && epub) saveLinkStack();

  resetSections();
  // Only an answered "Move" relocates the book; sleep, sync and other exits leave it in place.
  if (pendingReadFolderMove && readFolderMoveConfirmed && epub) {
    const std::string srcPath = epub->getPath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();  // release the Epub (and any open handles) before renaming on the SD card
    moveFinishedBookToReadFolder(srcPath, dstPath);
  } else {
    epub.reset();
  }

  // Do NOT add a FontCacheManager::releaseCache() here. It was tried (08-15) to give Home's
  // cover snapshot back some contiguity, and measured on device across three reader->Home
  // cycles as recovering exactly nothing:
  //     EPUB: font cache released free=56952->56952 largest=17396->17396
  // The SD fonts' arenas are already gone by this point -- sdFontSystem.ensureLoaded() and
  // releaseExtraSizes() above handle them -- so the call was pure cost. KOSync still needs its
  // own release (KOReaderSyncActivity.cpp:145-158); that one runs mid-session before a TLS
  // handshake, not after this teardown, so it is not the same situation.
}

void EpubReaderActivity::onPause() {
  // The sub-activity gets the heap the next chapter's build holds; it starts over on return.
  dropLookahead();
  // Reader suspended while a sub-activity (menu, word-select, chapter select, stats, ...) is
  // foreground. Anchor the instant so onResume can exclude the gap from reading time.
  if (sessionStartMs == 0) return;
  sessionPauseStartMs = millis();
}

void EpubReaderActivity::onResume() {
  // The control-center orientation tile cannot turn the renderer while its sheet is up,
  // so it parks the new orientation and this book adopts it. Latch it here and apply it
  // from loop(): ActivityManager calls onResume() holding the render lock, which
  // applyOrientation() takes again — and RenderLock is not recursive.
  if (APP_STATE.pendingOrientation != CrossPointState::NO_ORIENTATION_REQUEST) {
    pendingOrientationAdopt = APP_STATE.pendingOrientation;
  }

  // Returning from a sub-activity: shift the session anchor forward by the suspended gap so
  // every wall-clock delta (commitReadingTime, sync delta) excludes the in-sub-activity time.
  if (sessionStartMs == 0 || sessionPauseStartMs == 0) return;
  sessionStartMs += millis() - sessionPauseStartMs;
  sessionPauseStartMs = 0UL;
}

uint32_t EpubReaderActivity::currentChapterHash() {
  if (chapterHashSpine == currentSpineIndex) return chapterHash;
  chapterHashSpine = currentSpineIndex;
  // A chapter with no TOC entry stores an empty title on its cards, which hashes to the empty
  // hash — not zero.
  chapterHash = LookupMarks::hashChapter(nullptr, 0);
  if (epub) {
    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    if (tocIndex != -1) {
      // The live title, hashed raw: the deck stores it sanitized ('|' and control bytes turned
      // into spaces), and the hash skips punctuation and spaces alike, so the two agree without
      // this having to reproduce the sanitize. A long title is cut as the card's is
      // (chapterTitleKeep), so its page token survives.
      const std::string title = epub->getTocItem(tocIndex).title;
      chapterHash =
          LookupMarks::hashChapter(title.c_str(), FlashcardDeck::chapterTitleKeep(title.c_str(), title.size()));
    }
  }
  return chapterHash;
}

const char* EpubReaderActivity::cardSurfaceForm(const char* word, const int wordLen, const char* excerpt,
                                                const int excerptLen, int& outLen) {
  const char* surface = FlashcardDeck::findSurfaceForm(word, wordLen, excerpt, excerptLen, &outLen);
  if (!surface || outLen <= 0) {
    surface = word;
    outLen = wordLen;
  }
  return surface;
}

// A saved position lands near its text, not on it: the chapter may have re-paginated (another
// font, size or spacing; a mark from another device), and a mark saved while its chapter was
// still building recorded an estimated page total. Look on the landing page, then alternately
// one page further each way, so the nearest page printing the text wins; stay put if none does.
// One SD read per page tried, only on a deliberate jump.
int EpubReaderActivity::nearestPageWhere(bool (*has)(const Page&, int, void*), void* ctx) const {
  const int pageCount = section->pageCount;
  const int landed = section->currentPage;
  const int reach = std::max(landed, pageCount - 1 - landed);
  for (int i = 0; i <= 2 * reach; i++) {
    const int p = landed + ((i % 2) ? (i + 1) / 2 : -(i / 2));  // landed, +1, -1, +2, -2, ...
    if (p < 0 || p >= pageCount) continue;
    const auto page = section->loadPage(p);
    if (page && has(*page, p, ctx)) return p;
  }
  return -1;
}

bool EpubReaderActivity::seekSavedTextNearCurrentPage() {
  const std::string card = std::move(pendingSeekCard_);
  const std::string snippet = std::move(pendingSeekSnippet_);
  pendingSeekCard_.clear();
  pendingSeekSnippet_.clear();
  const bool quote = pendingSeekQuote_;
  pendingSeekQuote_ = false;
  const int landed = section->currentPage;
  if (!snippet.empty()) {
    struct Find {
      const char* snippet;
      PageMarks::SnippetAt at;
      PageMarks::SnippetMiss miss;
    } find{snippet.c_str(), PageMarks::SnippetAt::None, {}};
    int p = nearestPageWhere(
        [](const Page& page, const int pageIndex, void* ctx) {
          auto* f = static_cast<Find*>(ctx);
          f->miss.curPage = pageIndex + 1;
          f->at = PageMarks::findSnippet(page, f->snippet, &f->miss);
          return f->at != PageMarks::SnippetAt::None;
        },
        &find);
    const int found = p;
    // Words crossing the page break: a quote opens where its band starts, a bookmark on the
    // page they finish on, which is the one a reader would have been looking at.
    if (p >= 0 && find.at == PageMarks::SnippetAt::RunsOff && !quote && p + 1 < section->pageCount) p++;
    LOG_DBG("ERS", "Saved text on page %d (position landed on %d)", p + 1, landed + 1);
    SdDebugLog::log("ERS",
                    "seek spine=%d quote=%d landed=%d found=%d at=%d final=%d pages=%d best=%u/%u bestPage=%d "
                    "want=\"%s\" got=\"%s\" hex=%s snip=\"%.63s\"",
                    currentSpineIndex, quote ? 1 : 0, landed + 1, found + 1, static_cast<int>(find.at), p + 1,
                    section->pageCount, find.miss.best, (unsigned)snippet.size(), find.miss.page, find.miss.want,
                    find.miss.got, find.miss.gotHex, snippet.c_str());
    if (p >= 0) section->currentPage = p;
    return p >= 0;
  }
  const int p = nearestPageWhere(
      [](const Page& page, int, void* ctx) {
        return PageMarks::pageHasWord(page, *static_cast<const LookupMarks::Mark*>(ctx));
      },
      &pendingSeekMark_);
  LOG_DBG("ERS", "Card word on page %d (fraction landed on %d)", p + 1, landed + 1);
  if (p < 0) {
    SdDebugLog::log("ERS", "card seek spine=%d word=\"%.32s\" landed=%d/%d not found", currentSpineIndex, card.c_str(),
                    landed + 1, section->pageCount);
    return false;
  }
  section->currentPage = p;
  // Framed on the page it opens, like an index term, until another page is drawn.
  if (const auto landedPage = section->loadPage(p)) {
    uint16_t start = 0, end = 0;
    if (PageMarks::findWord(*landedPage, pendingSeekMark_, start, end)) {
      indexTermMark_ = {true, currentSpineIndex, p, start, end};
    }
  }
  // The card now names this page, so the underline and the card's page agree with it.
  const bool repaged =
      FlashcardDeck::setPlacePage(epub->getCachePath(), card, pendingSeekPlace_, p + 1, section->pageCount);
  if (repaged || (lookupMarksOverflow_ && lookupMarksSpine_ != currentSpineIndex)) reloadLookupMarks();
  SdDebugLog::log("ERS", "card seek spine=%d word=\"%.32s\" landed=%d found=%d/%d repaged=%d", currentSpineIndex,
                  card.c_str(), landed + 1, p + 1, section->pageCount, repaged ? 1 : 0);
  // Why the underline would not draw here: the word missing from the table (dropped by its cap,
  // or a card with no page anchor), its chapter title hashing differently from the live one,
  // or its page not overlapping this one.
  const PageMarks::PageKey key = currentPageMarkKey();
  const LookupMarks::Mark* mark = LookupMarks::getInstance().findWord(pendingSeekMark_.wordHash);
  if (!mark) {
    SdDebugLog::log("ERS", "card mark \"%.32s\": NOT in table (size=%d underline=%d)", card.c_str(),
                    LookupMarks::getInstance().size(), SETTINGS.lookupUnderline ? 1 : 0);
  } else {
    const LookupMarks::Mark* hits[8] = {};
    const int n =
        LookupMarks::getInstance().collectForPage(key.chapterHash, key.pageNumber, key.markPageCount, hits, 8);
    bool hit = false;
    for (int i = 0; i < n; i++) hit = hit || hits[i] == mark;
    SdDebugLog::log("ERS", "card mark \"%.32s\": chapter %08lx vs page %08lx, page %u/%u vs %d/%d, collected=%d",
                    card.c_str(), static_cast<unsigned long>(mark->chapterHash),
                    static_cast<unsigned long>(key.chapterHash), mark->page, mark->pageCount, key.pageNumber,
                    key.markPageCount, hit ? 1 : 0);
  }
  return true;
}

void EpubReaderActivity::refreshBookmarkSpans() const {
  if (!section || section->pageCount <= 0) {
    bookmarkSpanCount_ = 0;
    spansValid_ = false;
    return;
  }
  // A partial or a building section is resolved over the pages it has laid out. A build only
  // runs a few pages ahead of the reader, so waiting for completion would leave every quote to
  // the progress fallback, whose page count is only an estimate.
  const int pageCount = section->pageCount;
  const bool partial = section->isPartial();
  const bool building = section->isBuilding();
  const int totalPages = section->estimatedTotalPages();
  const bool sameBase = spansValid_ && spansSection_ == section.get() && spansSpine_ == currentSpineIndex &&
                        spansClock_ == BOOKMARKS.clock();
  if (sameBase && spansPageCount_ == pageCount && spansBuilding_ == building) return;
  // Laid-out pages never change, so a build that only added pages keeps the settled marks.
  const bool extend = sameBase && spansBuilding_ && building && pageCount > spansPageCount_;
  spansValid_ = true;
  spansSection_ = section.get();
  spansSpine_ = currentSpineIndex;
  spansPageCount_ = pageCount;
  spansClock_ = BOOKMARKS.clock();
  spansBuilding_ = building;
  if (!extend) {
    bookmarkSpanCount_ = 0;
    memset(spansSettled_, 0, sizeof(spansSettled_));
  }
  const auto settle = [this](const size_t bi) { spansSettled_[bi >> 3] |= static_cast<uint8_t>(1u << (bi & 7)); };
  const auto isSettled = [this](const size_t bi) { return (spansSettled_[bi >> 3] >> (bi & 7)) & 1u; };

  // How far either side of its saved page a bookmark's opening words are looked for. A
  // re-flow moves text a few pages at most from an offset-anchored landing. A page fraction
  // can be off by far more (a chapter whose opening pages do not scale with the font), so a
  // local quote with no offset yet scans the chapter once and records the offset it finds.
  constexpr int kSearchPages = 4;
  // How many pages a recorded length is counted across. A bookmark is one page long, so
  // even a much smaller font spreads it over two or three.
  constexpr int kSpanPages = 4;

  bool repaged = false;
  bool anchored = false;
  const auto& bms = BOOKMARKS.getBookmarks();
  for (size_t bi = 0; bi < bms.size(); bi++) {
    const auto& b = bms[bi];
    if (b.spineIndex != static_cast<uint16_t>(currentSpineIndex)) continue;
    // A peer's highlight is placed by PageMarks from its own page span, not its opening words.
    if (b.quote && BookmarkStore::isForeignMark(b)) continue;
    if (bi > UINT8_MAX) break;
    if (extend) {
      if (isSettled(bi)) continue;
      // Re-resolved over more pages: drop the span the last pass found for it.
      uint8_t kept = 0;
      for (uint8_t i = 0; i < bookmarkSpanCount_; i++) {
        if (bookmarkSpans_[i].bmIndex != bi) bookmarkSpans_[kept++] = bookmarkSpans_[i];
      }
      bookmarkSpanCount_ = kept;
    }
    if (bookmarkSpanCount_ >= MAX_BOOKMARK_SPANS) {
      SdDebugLog::log("BMS", "spine=%d more than %u marks, rest placed by position", currentSpineIndex,
                      (unsigned)MAX_BOOKMARK_SPANS);
      break;
    }
    const bool scanChapter = b.quote && b.visibleTextOffset == 0 && b.snippet[0] != '\0';
    // Mid-build, a whole-chapter scan waits for the finished layout, and an offset past the
    // laid-out pages has no page yet.
    if (building && (scanChapter || (b.visibleTextOffset != 0 && !visibleOffsetLaidOut(b.visibleTextOffset)))) {
      continue;
    }
    int landed = pageFromFraction(b.progress, totalPages);
    // Saved past the watermark: its page is not laid out yet, so there is nothing to search.
    if (!scanChapter && b.visibleTextOffset == 0 && landed >= pageCount + kSearchPages) continue;
    landed = std::min(landed, pageCount - 1);
    if (b.visibleTextOffset != 0) {
      const auto offsetPage = section->getPageForVisibleTextOffset(b.visibleTextOffset, /*preferFirstAtOffset=*/true);
      if (offsetPage.has_value() && *offsetPage < pageCount) landed = *offsetPage;
    } else if (!b.quote && b.paragraphIndex != UINT16_MAX && !BookmarkStore::isForeignMark(b)) {
      const auto anchored = section->getPageForParagraphIndex(b.paragraphIndex);
      if (anchored.has_value() && *anchored < pageCount) landed = *anchored;
    }

    // A bookmark made on a page with no text (a full-page image) has no words to look for: it
    // sits on the page its offset names, and gets no margin mark. Without an offset it falls
    // back to its saved position, like any mark that is not found.
    if (b.snippet[0] == '\0') {
      // Its image pins it exactly: photos with no text between them share one offset.
      const int from = b.visibleTextOffset != 0 ? landed : landed - kImageSearchPages / 2;
      const int imagePage = pageShowingImage(*section, from, pageCount, b.imageIndex);
      if (imagePage >= 0) landed = imagePage;
      if (imagePage >= 0 || from + kImageSearchPages < pageCount) settle(bi);
      if (b.visibleTextOffset != 0 || imagePage >= 0) {
        BookmarkSpan span;
        span.bmIndex = static_cast<uint8_t>(bi);
        span.textless = true;
        span.startPage = span.endPage = static_cast<uint16_t>(landed);
        bookmarkSpans_[bookmarkSpanCount_++] = span;
        if (!partial && !building && BOOKMARKS.setDisplayPage(bi, span.startPage, static_cast<uint16_t>(pageCount))) {
          repaged = true;
        }
      }
      SdDebugLog::log("BMS", "spine=%d textless landed=%d/%d vto=%u im=%u found=%d", currentSpineIndex, landed + 1,
                      pageCount, b.visibleTextOffset, (unsigned)b.imageIndex, imagePage >= 0 ? 1 : 0);
      continue;
    }

    int startPage = -1;
    uint16_t startIndex = 0;
    bool runsOff = false;
    // A short quote (one word) would match on any page nearby, so it is looked for only from the
    // page its offset names onward: the text of the page it was made on starts there.
    // Offset 0 is also the chapter's first page: a quote saved there (progress 0) is pinned too.
    const bool pinned = b.visibleTextOffset != 0 || (b.quote && b.progress <= 0.0f);
    const bool shortQuote = pinned && std::strlen(b.snippet) < PageMarks::kMinSnippetLen;
    const int reach = scanChapter ? std::max(landed, pageCount - 1 - landed) : kSearchPages;
    for (int i = 0; i <= 2 * reach; i++) {
      const int p = shortQuote ? landed + i : landed + ((i % 2) ? (i + 1) / 2 : -(i / 2));  // landed, +1, -1, ...
      if (shortQuote && i >= kSpanPages) break;
      if (p < 0 || p >= pageCount) continue;
      const auto page = section->loadPage(p);
      if (!page) continue;
      const PageMarks::SnippetAt at = PageMarks::findSnippet(*page, b.snippet, nullptr, &startIndex, shortQuote);
      if (at != PageMarks::SnippetAt::None) {
        startPage = p;
        runsOff = at == PageMarks::SnippetAt::RunsOff;
        break;
      }
    }
    if (startPage < 0) {
      // Searched in full only once every page of the window is laid out.
      if (!building || landed + reach < pageCount - 1) {
        settle(bi);
        SdDebugLog::log("BMS", "spine=%d q=%d landed=%d/%d reach=%d start not found \"%.40s\"", currentSpineIndex,
                        b.quote ? 1 : 0, landed + 1, pageCount, reach, b.snippet);
      }
      continue;
    }
    // A character offset survives re-layout, so the next pagination lands on this page directly.
    if (scanChapter) {
      const auto offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(startPage));
      if (offset.has_value() && BOOKMARKS.setVisibleTextOffset(bi, *offset)) anchored = true;
    }

    BookmarkSpan span;
    span.bmIndex = static_cast<uint8_t>(bi);
    span.quote = b.quote;
    span.returnMark = b.returnMark;
    span.hasLength = !b.quote && b.endWord > 0;
    span.startPage = static_cast<uint16_t>(startPage);
    span.startIndex = startIndex;
    span.endPage = span.startPage;
    span.endIndex = startIndex;
    // A point bookmark's recorded length, or a quote's word count: either way its end is that
    // many words on from where its opening words are now, which may be a page or two later.
    const uint16_t lengthWords =
        b.quote ? static_cast<uint16_t>(std::max(b.startWord, b.endWord) - std::min(b.startWord, b.endWord) + 1)
                : b.endWord;
    if (lengthWords > 0) {
      uint16_t remaining = lengthWords;
      uint16_t from = startIndex;
      span.endIndex = UINT16_MAX;
      for (int p = startPage; p < pageCount && p < startPage + kSpanPages; p++, from = 0) {
        const auto page = section->loadPage(p);
        if (!page) break;
        span.endPage = static_cast<uint16_t>(p);
        uint16_t endIndex = 0;
        if (PageMarks::advanceSpan(*page, from, remaining, endIndex)) {
          span.endIndex = endIndex;
          break;
        }
      }
    }
    // Opening words that run off a page's foot: the bookmark belongs to the page they finish on,
    // the one seekSavedTextNearCurrentPage jumps to, so its start mark goes on that page's top
    // line. Its length was still counted from where the words begin.
    if (runsOff && !b.quote && span.startPage + 1 < pageCount && (lengthWords == 0 || span.endPage > span.startPage)) {
      span.startPage++;
      span.startIndex = 0;
      if (span.endPage < span.startPage) {
        span.endPage = span.startPage;
        span.endIndex = 0;
      }
    }
    bookmarkSpans_[bookmarkSpanCount_++] = span;
    // Its end counted short at the last laid-out page may run further once more pages exist.
    const bool endCut = lengthWords > 0 && span.endIndex == UINT16_MAX && span.endPage + 1 >= pageCount &&
                        span.endPage < span.startPage + kSpanPages - 1;
    if (!endCut) settle(bi);
    SdDebugLog::log(
        "BMS",
        "spine=%d q=%d landed=%d start=%u:%u end=%u:%u words=%u runsOff=%d vto=%u pages=%d partial=%d building=%d",
        currentSpineIndex, b.quote ? 1 : 0, landed + 1, span.startPage + 1, span.startIndex, span.endPage + 1,
        span.endIndex, (unsigned)lengthWords, runsOff ? 1 : 0, b.visibleTextOffset, pageCount, partial ? 1 : 0,
        building ? 1 : 0);
    // The list's "page X/Y" was the page count when the mark was made; show where it is now.
    // Not from a partial or a build: its page count is a watermark, not the chapter's.
    if (!partial && !building && BOOKMARKS.setDisplayPage(bi, span.startPage, static_cast<uint16_t>(pageCount))) {
      repaged = true;
    }
  }
  if (repaged || anchored) BOOKMARKS.saveToFile();  // one write per re-pagination, not per mark
}

bool EpubReaderActivity::pageHasMarginMark() const {
  if (!section) return false;
  refreshBookmarkSpans();
  const int cur = section->currentPage;
  for (uint8_t i = 0; i < bookmarkSpanCount_; i++) {
    const BookmarkSpan& s = bookmarkSpans_[i];
    if (s.quote || s.textless || s.returnMark) continue;
    if (cur == s.startPage || (s.hasLength && cur == s.endPage && s.endIndex != UINT16_MAX)) return true;
  }
  return false;
}

int EpubReaderActivity::markIndexOnCurrentPage(const bool quote) const {
  if (verticalSection) {
    // The span resolver reads horizontal pages; a vertical page matches marks by saved progress.
    if (verticalSection->pageCount <= 0 || verticalSection->isBuilding()) return -1;
    const float slice = 1.0f / static_cast<float>(verticalSection->pageCount);
    const float pageStart = static_cast<float>(verticalSection->currentPage) * slice;
    const auto& marks = BOOKMARKS.getBookmarks();
    for (size_t bi = 0; bi < marks.size(); bi++) {
      const auto& b = marks[bi];
      if (b.quote != quote || b.spineIndex != static_cast<uint16_t>(currentSpineIndex)) continue;
      if (b.progress >= pageStart && b.progress < pageStart + slice) return static_cast<int>(bi);
    }
    return -1;
  }
  if (!section || section->pageCount <= 0) return -1;
  refreshBookmarkSpans();
  const int cur = section->currentPage;
  // The scale marks are saved on (addBookmark), not a partial's watermark.
  const float pageSlice = 1.0f / static_cast<float>(section->estimatedTotalPages());
  const float pageStart = static_cast<float>(cur) * pageSlice;
  const auto& bms = BOOKMARKS.getBookmarks();
  for (size_t bi = 0; bi < bms.size(); bi++) {
    const auto& b = bms[bi];
    if (b.quote != quote || b.spineIndex != static_cast<uint16_t>(currentSpineIndex)) continue;
    const BookmarkSpan* placed = nullptr;
    for (uint8_t i = 0; i < bookmarkSpanCount_; i++) {
      if (bookmarkSpans_[i].bmIndex == bi) {
        placed = &bookmarkSpans_[i];
        break;
      }
    }
    // A point mark belongs to its start page; a quote to every page it runs across.
    const float endProgress = quote ? std::max(b.progress, b.endProgress) : b.progress;
    const bool here = placed ? placed->startPage == cur || (quote && placed->startPage < cur && cur <= placed->endPage)
                             : (endProgress >= pageStart && b.progress < pageStart + pageSlice);
    if (here) return static_cast<int>(bi);
  }
  return -1;
}

void EpubReaderActivity::cleanRefreshForNightQuotes(const uint32_t pageKey) {
  const bool turned = pageKey != shownPageKey_;
  // Turning AWAY from a filled highlight: FAST would leave the block's charge behind as a ghost
  // on this page. Turning onto one stays FAST. An underline leaves nothing to clear.
  const bool filled = SETTINGS.quoteHighlightStyle == CrossPointSettings::QUOTE_STYLE_HIGHLIGHT;
  if (SETTINGS.screenInverted && filled && turned && quoteOnShownPage_) {
    pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
  }
  shownPageKey_ = pageKey;
  quoteOnShownPage_ = quoteOnThisPaint_;
}

void EpubReaderActivity::reloadLookupMarks() {
  LookupMarks::getInstance().clear();
  lookupMarksSpine_ = currentSpineIndex;
  lookupMarksOverflow_ = false;
  if (!epub || !SETTINGS.lookupUnderline) return;
  LookupMarks::getInstance().setPreferredChapter(currentChapterHash());
  const uint32_t startMs = millis();
  struct Counts {
    int cards = 0;  // every card the deck holds for this book
    int added = 0;  // those with a page anchor; the table keeps only the newest MAX_MARKS
  } counts;
  // Captureless lambda -> plain function pointer: no std::function, nothing allocated.
  FlashcardDeck::forEachCardAnchor(
      epub->getCachePath(),
      [](void* ctx, const char* word, int wordLen, const char* title, int titleLen, int page, int pageCount,
         const char* excerpt, int excerptLen) {
        auto* c = static_cast<Counts*>(ctx);
        c->cards++;
        // Mark the word the PAGE prints, which a "Did you mean?" card does not carry as its
        // headword — cardSurfaceForm recovers it from the card's own excerpt.
        int surfaceLen = 0;
        const char* surface = cardSurfaceForm(word, wordLen, excerpt, excerptLen, surfaceLen);
        if (LookupMarks::getInstance().add(surface, surfaceLen, title, titleLen, page, pageCount)) {
          c->added++;
        } else if (c->cards - c->added <= 3) {
          SdDebugLog::log("LMK", "unanchored '%.*s' chapterBytes=%d page=%d/%d", std::min(wordLen, 32), word, titleLen,
                          page, pageCount);
        }
        return true;
      },
      &counts);
  lookupMarksOverflow_ = counts.added >= LookupMarks::MAX_MARKS;
  SdDebugLog::log("LMK", "reload spine=%d cards=%d anchored=%d table=%d/%d ms=%lu", currentSpineIndex, counts.cards,
                  counts.added, LookupMarks::getInstance().size(), LookupMarks::MAX_MARKS,
                  static_cast<unsigned long>(millis() - startMs));
}

void EpubReaderActivity::commitReadingTime(uint32_t minDeltaSecs) {
  if (!epub || sessionStartMs == 0) return;

  const uint32_t sessionSecs = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
  // Subtract idle-page excess so leaving the device on a page doesn't inflate reading
  // time. With the cap Off, sessionIdleExcessSecs is 0 and this equals wall-clock.
  const uint32_t effectiveSecs = (sessionSecs > sessionIdleExcessSecs) ? (sessionSecs - sessionIdleExcessSecs) : 0;

  // Determine effective minimum session threshold: per-book override wins unless
  // it is set to MIN_SESSION_USE_GLOBAL, in which case fall back to global setting.
  // Nothing is committed (checkpoints included) until the session crosses it, so
  // sub-threshold sessions still write no stats at all.
  const auto& ov = SETTINGS.getReaderOverride();
  const uint8_t thresholdIdx =
      (ov.active && ov.minSessionMinutes != CrossPointSettings::ReaderOverride::MIN_SESSION_USE_GLOBAL)
          ? ov.minSessionMinutes
          : SETTINGS.minSessionMinutes;
  constexpr size_t kMinSessCount = sizeof(CrossPointSettings::MIN_SESSION_SECONDS) / sizeof(uint16_t);
  const uint32_t thresholdSecs =
      (thresholdIdx < kMinSessCount) ? CrossPointSettings::MIN_SESSION_SECONDS[thresholdIdx] : 0;
  if (effectiveSecs < thresholdSecs) return;

  if (effectiveSecs <= sessionCommittedSecs) return;
  const uint32_t deltaSecs = effectiveSecs - sessionCommittedSecs;
  if (deltaSecs < minDeltaSecs) return;

  // Use the local calendar day (the RTC's UTC resolved through the active timezone
  // rule), not the RTC's raw date -- a session that starts just after local midnight must be
  // attributed to "today", not the RTC's still-previous UTC-ish day, or the
  // weekly/monthly/yearly/heatmap history buckets it under the wrong date.
  // Evaluated per commit: on X4 a mid-session NTP sync upgrades later deltas
  // from undated to dated.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  const bool dated = halClock.isAvailable() && halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute);
  recordReadingSession(epub->getCachePath(), readingStats, deltaSecs, dated, year, month, day, dayOfWeek, hour, minute);
  sessionCommittedSecs += deltaSecs;
  SessionChunk* chunk = &sessionChunks_[1];
  for (auto& c : sessionChunks_) {
    if (!c.used || (c.dated == dated && (!dated || (c.year == year && c.month == month && c.day == day)))) {
      chunk = &c;
      break;
    }
  }
  if (!chunk->used) *chunk = {true, dated, year, month, day, dayOfWeek, 0};
  chunk->seconds += deltaSecs;
}

void EpubReaderActivity::discardSessionTime() {
  if (!epub) return;
  uint32_t removed = 0;
  for (auto& c : sessionChunks_) {
    if (!c.used || c.seconds == 0) continue;
    unrecordReadingSession(epub->getCachePath(), readingStats, c.seconds, c.dated, c.year, c.month, c.day, c.dayOfWeek);
    removed += c.seconds;
    c = {};
  }
  SdDebugLog::log("ERS", "summary skip: removed %lus committed, total now %lu", static_cast<unsigned long>(removed),
                  static_cast<unsigned long>(readingStats.totalReadingSeconds));
  // A fresh session from here: if the reader stays open (sleep prompt cancelled), only time read
  // after the Skip counts.
  sessionStartMs = millis();
  sessionPauseStartMs = 0UL;
  sessionIdleExcessSecs = 0;
  sessionCommittedSecs = 0;
  currentPageVisibleMs = 0UL;
}

bool EpubReaderActivity::buildAwaitsHeap() {
  if (buildAwaitsHeapSpine_ != currentSpineIndex) return false;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < BUILD_RESTART_MIN_LARGEST) return true;
  buildAwaitsHeapSpine_ = -1;
  return false;
}

bool EpubReaderActivity::buildTickHeapGate() {
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t maxBlock = ESP.getMaxAllocHeap();
  // Below the floors: just wait. The tick is deferrable — page-turn transients
  // free up between turns and the tick retries every loop pass. Track the
  // paused state so skipLoopDelay() stops pinning the CPU at full speed while
  // no build work is actually happening (the gate can stay closed for a long
  // stretch if the retained build context itself holds the heap down).
  buildHeapPaused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  return !buildHeapPaused;
}

void EpubReaderActivity::drawIndexingPopup() {
  // Draw (or redraw) the indexing popup and arm its progress bar. Records the returned rect so the
  // build loops can fill the bar, and resets the throttle so the first fill repaints. The popup's own
  // refresh is a plain FAST, so force the page that replaces it onto the HALF ghost-cleanup path --
  // otherwise the "INDEXING" text and its bar ghost under the rendered page.
  indexingPopupRect_ = GUI.drawPopup(renderer, tr(STR_INDEXING));
  lastIndexingPct_ = -1;
  pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
}

void EpubReaderActivity::showRelayoutPopup() {
  if (!renderer.hasFrameBuffer()) return;
  drawIndexingPopup();
  relayoutPopupRect_ = indexingPopupRect_;
}

void EpubReaderActivity::updateIndexingProgress() {
  // Only while the popup is actually on screen this pass and the framebuffer is ours to draw into.
  if (indexingPopupRect_.width <= 0 || !renderer.hasFrameBuffer() || !section) return;
  const int pct = section->buildProgressPercent();
  // -1 => build not reporting yet. Throttle to at most one repaint per INDEXING_PROGRESS_STEP percent
  // so a long index doesn't pay a full-panel FAST refresh on every chunk.
  if (pct < 0 || pct < lastIndexingPct_ + INDEXING_PROGRESS_STEP) return;
  lastIndexingPct_ = pct;
  GUI.fillPopupProgress(renderer, indexingPopupRect_, pct);
}

void EpubReaderActivity::showBuildPopup() {
  // Mid-build indexing popup: only during render()'s blocking build-to-target phase
  // (buildPopupPending), at most once, and only when the framebuffer isn't on loan.
  // If it were called while the loan is active the draw would be lost, so pending
  // stays set and the deadline check retries on the next chunk after the loan ends.
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  drawIndexingPopup();
  buildPopupPending = false;
}

void EpubReaderActivity::openFootnoteSelect(const bool reopenMenuOnCancel) {
  if (!section || currentPageLinks.empty()) return;
  // One link: follow it. A page with a single link cannot read as an index, so no term.
  if (currentPageLinks.size() == 1) {
    navigateToHref(currentPageLinks[0].href, true);
    return;
  }

  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop +=
      SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  orientedMarginLeft += SETTINGS.getReaderScreenMargin();
  auto selector = makeUniqueNoThrow<EpubReaderFootnoteSelectActivity>(renderer, mappedInput, std::move(page),
                                                                      orientedMarginLeft, orientedMarginTop);
  if (!selector) {
    LOG_ERR("ERA", "OOM: EpubReaderFootnoteSelectActivity");
    return;
  }
  startActivityForResult(std::move(selector), [this, reopenMenuOnCancel](const ActivityResult& result) {
    if (result.isCancelled) {
      if (reopenMenuOnCancel) {
        openReaderMenu();
      } else {
        requestUpdate();
      }
      return;
    }
    const auto& footnoteResult = std::get<FootnoteResult>(result.data);
    // The selector listed this same page's links, and the section stays loaded under it.
    char term[IndexTerm::kMaxEntry];
    const bool fromIndex = footnoteResult.linkIndex >= 0 &&
                           indexTermForCurrentLink(static_cast<size_t>(footnoteResult.linkIndex), term, sizeof(term));
    navigateToHref(footnoteResult.href, true, fromIndex ? term : nullptr);
    requestUpdate();
  });
}

// Debounced state of every button. Covers the frame between a raw release and its debounced
// release edge, which would otherwise run a build step before the page turn.
bool EpubReaderActivity::anyButtonPressed() const {
  using Button = MappedInputManager::Button;
  for (const Button button :
       {Button::Back, Button::Confirm, Button::Left, Button::Right, Button::Up, Button::Down, Button::Power}) {
    if (mappedInput.isPressed(button)) return true;
  }
  return false;
}

// The try-lock keeps the step off a pending render: every predicate below is evaluated with the
// lock held, so the render task cannot finalize the build or expand retained glyph buffers between
// the test and the step.
void EpubReaderActivity::backgroundBuildTick() {
  TouchDiag::Scope diagScope("bgBuild");
  RenderLock lock(RenderLock::Mode::Try);
  // Not under an open toolbar or panel: those repaint straight onto the page in the framebuffer.
  if (!lock.ownsLock() || overlay != Overlay::None || !backgroundBuildWanted()) return;
  // A button is down or a page turn is queued: the next loop frames act on it first.
  if (inputContactClosed() || anyButtonPressed() || pendingManualTurn != 0 || !buildTickHeapGate()) return;
  // A build step can lend the framebuffer (image probes), which hands it back white while the
  // panel still shows the page; redraw so nothing is later painted over the blank buffer.
  const uint32_t loansBefore = renderer.frameBufferLoanCount();
  const bool built = section->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK, &inputContactClosed);
  if (renderer.frameBufferLoanCount() != loansBefore) {
    pageBufferStale = true;
    requestUpdate();
  }
  if (built && section->isBuildComplete()) {
    // Heap left once a chapter is fully paginated, and the build's low-water mark: the budget any
    // extra resident font sizes would have to fit in.
    LOG_INF("MEM", "chapter-built spine=%d pages=%u free=%u largest=%u minEver=%u", currentSpineIndex,
            (unsigned)section->pageCount, (unsigned)ESP.getFreeHeap(),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)ESP.getMinFreeHeap());
    logBuildHeap("background", currentSpineIndex, section->pageCount);
  }
  if (!built && section->lastBuildFailure().reason == Section::BuildFailure::Reason::LowHeap &&
      section->pageCount > 0) {
    // The build kept its pages as a partial (Section::buildSomeMore): keep reading from them
    // and restart the build once the heap has recovered.
    buildAwaitsHeapSpine_ = currentSpineIndex;
    SdDebugLog::log("SCT", "BUILD-FAIL LOWHEAP spine=%d kept-partial=%u background=1 free=%u largest8=%u",
                    currentSpineIndex, (unsigned)section->pageCount, (unsigned)ESP.getFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (section->currentPage >= static_cast<int>(section->pageCount)) requestUpdate();
  } else if (!built) {
    LOG_ERR("ERS", "Background section build failed");
    backgroundBuildFailedSpine = currentSpineIndex;
    resetSections();
    requestUpdate();
  } else if (section->isBuildComplete() && applyDeferredReposition()) {
    // The chapter re-paginated since the saved progress (settings changed): we now know the
    // real page count, so re-render at the remapped page. No-op for an unchanged resume.
    requestUpdate();
  }
}

void EpubReaderActivity::lookaheadTick() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock() || overlay != Overlay::None || !epub || !section || verticalSection || section->isBuilding() ||
      section->isPartial() || buildViewportWidth == 0) {
    return;
  }
  const int nextSpine = currentSpineIndex + 1;
  if (nextSpine >= epub->getSpineItemsCount() || nextSpine == lookaheadDoneSpine_) return;
  if (!lookahead_ && section->currentPage + LOOKAHEAD_START_PAGES < static_cast<int>(section->pageCount)) return;
  if (inputContactClosed() || anyButtonPressed() || pendingManualTurn != 0 || !buildTickHeapGate()) return;
  TouchDiag::Scope diagScope("lookahead");

  const ReaderRenderSpec spec = readerSpec(buildViewportWidth, buildViewportHeight);
  if (lookahead_ && (lookahead_->getSpineIndex() != nextSpine || !(lookaheadSpec_ == spec))) dropLookahead();

  // A build step can lend the framebuffer (image probes), handing it back white under the page.
  const uint32_t loansBefore = renderer.frameBufferLoanCount();
  if (!lookahead_) {
    auto next = makeUniqueNoThrow<Section>(epub, nextSpine, renderer);
    if (!next) {
      LOG_ERR("ERS", "OOM: lookahead Section");
      return;
    }
    // Already laid out, or a partial the reader resumes on entry.
    if (next->loadSectionFile(spec)) {
      lookaheadDoneSpine_ = nextSpine;
      return;
    }
    // No framebuffer loan here (the page owns it): the spine's 32 KB inflate window comes from the heap.
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < LOOKAHEAD_MIN_MAX_ALLOC) return;
    if (!next->startBuild(spec)) {
      LOG_ERR("ERS", "Failed to start lookahead build of chapter %d", nextSpine);
      lookaheadDoneSpine_ = nextSpine;
    } else {
      SdDebugLog::log("SCT", "LOOKAHEAD start spine=%d at page %d/%u", nextSpine, section->currentPage + 1,
                      (unsigned)section->pageCount);
      lookahead_ = std::move(next);
      lookaheadSpec_ = spec;
    }
  } else if (!lookahead_->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK, &inputContactClosed) ||
             lookahead_->isBuildComplete()) {
    // Done, or failed (a low-heap stop keeps its pages as a partial): either way not retried here.
    if (lookahead_->isBuildComplete()) logBuildHeap("lookahead", nextSpine, lookahead_->pageCount);
    lookaheadDoneSpine_ = nextSpine;
    lookahead_.reset();
  }
  if (renderer.frameBufferLoanCount() != loansBefore) {
    pageBufferStale = true;
    requestUpdate();
  }
}

// Heap after a chapter build, and what freeing the SD-font caches would add (upstream #4469 frees
// them after every build; the fork does not). `when`: foreground (waited for), background, lookahead.
void EpubReaderActivity::logBuildHeap(const char* when, const int spine, const unsigned pages) const {
  const auto* fcm = renderer.getFontCacheManager();
  SdDebugLog::log("MEM", "chapter-built %s spine=%d pages=%u free=%u largest=%u minEver=%u sdFontCache=%u", when, spine,
                  pages, (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  (unsigned)ESP.getMinFreeHeap(), fcm ? (unsigned)fcm->sdFontReleasableBytes() : 0u);
}

void EpubReaderActivity::dropLookahead() {
  if (!lookahead_) return;
  lookahead_->abandonBuild();
  lookahead_.reset();
}

bool EpubReaderActivity::renderIdleWork() {
  // Glyph prewarm for the likely next pages (forward, or back after a backward turn), on the
  // render task so a CJK page's glyph loads (often 1-2 s) never stall the input loop. The scan
  // pass draws nothing (FCM scan mode suppresses pixels), so the displayed framebuffer is untouched;
  // endScanAndPrewarm loads only glyphs not already cached. One page per call: the render task
  // asks again after a short gap, so a page turn preempts the rest. A TTF reader font keeps glyphs
  // across pages (its cache drops only non-core glyphs when full) and prewarms several pages; an SD
  // font's prewarm replaces the last one, so it does one. Skipped while a build runs or the heap is
  // at the render floor. Cross-chapter prewarm is out of scope (the next spine's section isn't loaded).
  if (!section || section->isBuilding() || !renderer.hasFrameBuffer() || lastRenderCompleteMs == 0 ||
      ESP.getFreeHeap() <= RENDER_MIN_FREE_HEAP || ESP.getMaxAllocHeap() <= BACKGROUND_BUILD_MIN_MAX_ALLOC) {
    return false;
  }
  if (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage) {
    // Look ahead in the direction the reader last moved; page 0 (e.g. a chapter jump) reads forward.
    idlePrewarmBackward =
        section->currentPage > 0 && (currentSpineIndex < idlePrewarmSpine ||
                                     (currentSpineIndex == idlePrewarmSpine && section->currentPage < idlePrewarmPage));
    idlePrewarmSpine = currentSpineIndex;
    idlePrewarmPage = section->currentPage;
    idlePrewarmDone = 0;
  }
  const int fontId = SETTINGS.getReaderFontId();
  static constexpr uint8_t kTtfPrewarmPages = 3;
  const uint8_t maxPages = renderer.getTtfFonts().count(fontId) != 0 ? kTtfPrewarmPages : 1;
  if (idlePrewarmDone >= maxPages) return false;
  const int step = idlePrewarmDone + 1;
  const int nextPage = section->currentPage + (idlePrewarmBackward ? -step : step);
  if (nextPage < 0 || nextPage >= static_cast<int>(section->pageCount)) {
    idlePrewarmDone = maxPages;
    return false;
  }
  ++idlePrewarmDone;
  const auto p = section->loadPage(nextPage);
  auto* fcm = renderer.getFontCacheManager();
  if (!p || !fcm) {
    idlePrewarmDone = maxPages;
    return false;
  }
  const auto t0 = millis();
  auto scope = fcm->createPrewarmScope();
  p->render(renderer, fontId, 0, 0);  // scan only, no pixels
  scope.endScanAndPrewarm();
  SdDebugLog::log("TDG", "prewarm(render task) page %d in %lums", nextPage, millis() - t0);
  return idlePrewarmDone < maxPages;
}

void EpubReaderActivity::loop() {
  commitOpenBook();
  if (!epub) {
    // Should never happen
    finish();
    return;
  }

  if (MissingGlyphLog::hasPending()) {
    MissingGlyphReport::flush(renderer, epub->getPath().c_str(), currentSpineIndex,
                              section ? static_cast<int>(section->currentPage) : -1);
  }

  // Adopt a control-center rotation latched by onResume(). Here, not there: this runs
  // on the main task with no lock held, so applyOrientation() can take the render lock.
  if (pendingOrientationAdopt != CrossPointState::NO_ORIENTATION_REQUEST) {
    const uint8_t orientation = pendingOrientationAdopt;
    pendingOrientationAdopt = CrossPointState::NO_ORIENTATION_REQUEST;
    applyOrientation(orientation);
    requestUpdate();
  }

  // The gloss box ran off the page: turn it, let it paint, and open the box again on it. An
  // inline flashcard review due at this turn takes it instead, as it does for a page-turn press.
  if (glossPageTurn_.load() != 0 && !RenderLock::peek()) {
    const bool forward = glossPageTurn_.exchange(0) > 0;
    if (forward && maybeStartInlineReview()) return;
    const unsigned long turnStart = millis();
    pageTurn(forward);
    deferNextPageDisplay_ = true;
    pageDisplayDeferred_ = false;
    requestUpdateAndWait();
    deferNextPageDisplay_ = false;  // a frame that was not a text page left it set
    const bool deferred = pageDisplayDeferred_;
    pageDisplayDeferred_ = false;
    SdDebugLog::log("ERS", "gloss page turn dir=%d spine=%d page=%d deferred=%d ms=%lu", forward ? 1 : -1,
                    currentSpineIndex,
                    section ? section->currentPage : (verticalSection ? verticalSection->currentPage : -1),
                    deferred ? 1 : 0, millis() - turnStart);
    wordSelectStarted_ = false;
    if (hasPage()) {
      glossStartEdge_ = forward ? 1 : -1;
      openWordSelect(/*framebufferContainsPage=*/true);
      glossStartEdge_ = 0;
    }
    glossPageSkip_ = 0;
    // Word-select did not open over the deferred page: the reader pushes it itself.
    if (deferred && !wordSelectStarted_) {
      SdDebugLog::log("ERS", "gloss page turn: deferred page shown by the reader");
      requestUpdate();
    }
    return;
  }

  // A highlight range ran off the page: turn it and pick the highlight's end there. A turn that
  // did not land on the next page of the same chapter keeps what was selected.
  if (highlightPageTurn_ && !RenderLock::peek()) {
    highlightPageTurn_ = false;
    const int before = section ? section->currentPage : -1;
    pageTurn(true);
    requestUpdateAndWait();
    const bool landed = pendingQuote_.active && section && currentSpineIndex == pendingQuote_.spine &&
                        section->currentPage == before + 1;
    if (landed) {
      launchHighlightWordSelect();
    } else if (pendingQuote_.active) {
      savePendingQuoteSoFar(before);
      requestUpdate();
    }
    return;
  }

  // The translation panel floats over the page, so the menu it was picked from must be painted
  // over first.
  if (translatePending_ && !RenderLock::peek()) {
    translatePending_ = false;
    requestUpdateAndWait();
    openTranslationPanel();
    return;
  }
  if (viewImagePending_ && !RenderLock::peek()) {
    viewImagePending_ = false;
    if (!openImageViewer()) requestUpdate();
    return;
  }

  // An image on the page could not be extracted or decoded, usually because the chapter build
  // holds the heap: give that memory back and draw the page again.
  if (ImageBlock::takeHeapRetry()) {
    const char* how = "idle";
    if (verticalSection && verticalSection->isBuilding()) {
      if (finishVerticalBuildNow()) how = "finished";
    } else if (section && section->isBuilding()) {
      RenderLock lock;
      if (section && section->isBuilding()) {
        section->suspendBuild();
        imageRetryHoldsBuild_ = true;
        buildAwaitsHeapSpine_ = currentSpineIndex;
        how = "suspended";
      }
    }
    SdDebugLog::log("ERS", "image retry after heap fail (build %s) free=%u largest=%u", how,
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    requestUpdate();
  }

  // Periodic reading-time checkpoint, requested by the render task on full-refresh
  // pages. Handled here on the main task (same context as onExit's final flush) so
  // the session counters stay single-task. A crash then loses at most the time
  // since the last full-refresh page instead of the whole session.
  if (statsCheckpointPending) {
    statsCheckpointPending = false;
    commitReadingTime(STATS_CHECKPOINT_MIN_SECS);
  }

  // Open/wake sync prompt: fire once, after the first page has actually rendered (pageShownAtMs
  // is set by renderContents), so the page paints first and a failed book load never prompts.
  if (openSyncPromptArmed_ && hasPage() && pageShownAtMs > 0) {
    openSyncPromptArmed_ = false;
    showOpenSyncPrompt();
    return;  // prompt pushed; resume handling next loop iteration
  }
  if (reviewPromptArmed_ && !openSyncPromptArmed_ && hasPage() && pageShownAtMs > 0) {
    reviewPromptArmed_ = false;
    if (showReviewPrompt()) return;
  }

  // Lazily resume a partial's extension build once the reader nears its watermark. Far from
  // it the rebuild is all cost (whole-chapter re-layout from page 0) and no benefit this
  // session, so reopening a partial deliberately does NOT start it (see the deferral in
  // render()); crossing this margin is the signal that the reader will actually need pages
  // past the watermark soon. Uses the last render's viewport so pagination matches the
  // partial being extended.
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock() && section && !section->isBuilding() && section->isPartial() && buildViewportWidth > 0 &&
        !partialRebuildStartFailed && !imageRetryHoldsBuild_ && !buildAwaitsHeap() &&
        section->currentPage + PARTIAL_REBUILD_START_MARGIN >= static_cast<int>(section->pageCount)) {
      const ReaderRenderSpec buildSpec = readerSpec(buildViewportWidth, buildViewportHeight);
      dropLookahead();  // one build at a time: they share the book's CSS parser
      if (!section->startBuild(buildSpec)) {
        // Not fatal: the partial keeps serving its pages; crossing the watermark falls back to
        // the blocking extension in render(). Don't retry every tick.
        partialRebuildStartFailed = true;
        LOG_ERR("ERS", "Failed to start deferred partial extension build");
      } else {
        LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
                section->pageCount);
      }
    }
  }

  // A vertical chapter render() left building: one slice per tick, never blocking a pending render.
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) tickVerticalBuild();
  }

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();

  // Paged back into the book: drop the end screen's suggestion menu (its app +
  // theme tokens, ~2KB) so long sessions read with the smaller footprint.
  if (!atEndOfBook && endOfBookOptionsReady.load(std::memory_order_acquire)) {
    RenderLock lock(*this);
    endOfBookOptionsReady.store(false, std::memory_order_release);
    endOfBookOptions.reset();
  }

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved) — no per-frame writes.
  if (SETTINGS.removeReadBooksFromRecents && !keepInRecentsOnExit) {
    if (atEndOfBook && !recentsEntryRemoved) {
      // Only treat the book as "removed by us" if it was actually in the list, so the
      // re-add branch below doesn't insert a book the feature never removed.
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      // Re-add (goes to front of the list via addBook — accepted ordering side effect).
      RECENT_BOOKS.addBook(epub->getPath(), bookDisplayTitle(epub->getPath(), epub->getTitle()), epub->getAuthor(),
                           epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  // Arm the move here so ANY exit path (Back, Home, file browser) relocates the book into
  // /Read/ in onExit(); paging back off the end screen disarms it (book not actually
  // finished). If removeReadBooksFromRecents also fired, RecentBooksStore::updatePath in the
  // move path becomes a safe no-op since the entry was already removed.
  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  // The page action menu is modal over the page and owns all input while up.
  if (pageActionPopup.isActive()) {
    pageActionPopup.handleInput(mappedInput, [this] {
      if (pageActionPopup.isActive()) {
        paintPageActionPopup();  // highlight moved
        return;
      }
      // Dismissed with nothing chosen: repaint the page to clear the dialog off it --
      // cheaper here than a storeBwBuffer() snapshot whose lifetime would have to be
      // untangled from the overlay's own (overlayPageStored). A choice has already pushed
      // its screen, which repaints the page itself, so leave the framebuffer to it.
      if (!pageActionChose_) requestUpdate();
    });
    return;
  }

  // The toolbar reader menu owns all input while shown. Placed after the
  // background build/prewarm ticks above so those keep running underneath it.
  if (overlay != Overlay::None) {
    if (usesToolbarMenu()) {
      handleOverlayInput();
      return;
    }
    // The style was switched off while an overlay was up (Settings reached via
    // the More panel); fall back to the clean page.
    overlay = Overlay::None;
    discardOverlayPage();
    requestUpdate();
    return;
  }

  switch (mappedInput.homeButtonAction()) {
    case HomeButtonAction::ReaderMenu:
    case HomeButtonAction::Bookmark:
    case HomeButtonAction::Sync:
    case HomeButtonAction::Dictionary:
    case HomeButtonAction::Footnotes:
      automaticPageTurnActive = false;
      break;
    default:
      break;
  }

  if (automaticPageTurnActive) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        ReaderUtils::isTouchMenuGesture(renderer, mappedInput)) {
      automaticPageTurnActive = false;
      // updates chapter title space to indicate page turn disabled
      requestUpdate();
      return;
    }

    if (!hasPage()) {
      requestUpdate();
      return;
    }

    // Skips page turn if renderingMutex is busy
    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      pageTurn(true);
      return;
    }
  }

  // Hold dispatch — one user-selected function, reachable from a Confirm hold
  // and, on home-key boards, a Home-key hold. Dictionary::LONG_PRESS_MS and
  // ReaderUtils::BOOKMARK_HOLD_MS are both 400 ms; the functions are mutually
  // exclusive by setting, so there is no reason for them to feel different.
  if (hasPage() && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
    if (runHoldAction()) {
      ignoreNextConfirmRelease = true;
      return;
    }
  }

  // The X4 Pro's capacitive Home key no longer routes through holdConfirmAction: its
  // hold is homeButtonLongPressAction, dispatched with the tap and double-tap below.
  // wasHomeKeyHold() stays true only while that action is the reader menu, which
  // isTouchMenuGesture() then opens.

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    if (!bookmarkMessageLightRefresh) {
      // Popup path: re-render to clear the center popup off the page content.
      requestUpdate();
    }
    bookmarkMessageLightRefresh = false;
  }

  // Configured Home-key actions. Ahead of the end-of-book menu, which owns input while
  // it is up, so a remapped key cannot fire behind it.
  if (!(atEndOfBook && endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions &&
        endOfBookOptions->menuActive())) {
    // Refresh is deliberately absent: main.cpp runs it for every activity, and handling
    // it here as well would scrub the panel twice.
    switch (const auto action = mappedInput.homeButtonAction()) {
      case HomeButtonAction::Bookmark:
      case HomeButtonAction::Sync:
      case HomeButtonAction::Dictionary:
      case HomeButtonAction::ReaderMenu:
      case HomeButtonAction::Translation:
        if (hasPage() && runReaderAction(action)) return;
        break;
      default:
        break;
    }
  }

  if (showNoDictionaryMessage && (millis() - noDictionaryMessageTime) >= ReaderUtils::DICTIONARY_MESSAGE_DURATION_MS) {
    showNoDictionaryMessage = false;
    requestUpdate();
  }

  if (showInlineReviewMessage &&
      (millis() - inlineReviewMessageTime) >= ReaderUtils::INLINE_REVIEW_MESSAGE_DURATION_MS) {
    showInlineReviewMessage = false;
    requestUpdate();  // re-render clears the toast off the page content
  }

  // While the end screen suggestion menu is showing it owns Confirm/Back/navigation
  // input. Anything it doesn't handle (e.g. long-press Back to the file browser) falls
  // through to the regular handlers below; page turns are absorbed by the end-of-book
  // block. A Confirm release after a long-press function (bookmark/sync) fired is left
  // to the regular Confirm handler below, which consumes it via ignoreNextConfirmRelease.
  if (atEndOfBook && endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions->menuActive() &&
      !(ignoreNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm))) {
    std::string openPath;
    switch (endOfBookOptions->handleMenuInput(mappedInput, &openPath)) {
      case EndOfBookOptions::Action::OpenBook:
        leaveReader([openPath] { activityManager.goToReader(openPath); });
        return;
      case EndOfBookOptions::Action::GoHome:
        leaveReader([this] { onGoHome(); });
        return;
      case EndOfBookOptions::Action::LastPage:
        currentSpineIndex = std::max(epub->getSpineItemsCount() - 1, 0);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        requestUpdate();
        return;
      case EndOfBookOptions::Action::Redraw:
        requestUpdate();
        return;
      case EndOfBookOptions::Action::None:
        break;
    }
  }

  // After following a link, a tap on the status bar band ("« Back" at its left) returns.
  // Ahead of the link and page-turn taps, which would otherwise claim the bottom corners.
  if (canJumpBack() && mappedInput.hasTouch() && isStatusBarBackTap()) {
    restoreSavedPosition();
    return;
  }
  if (cardBackIndex_ >= 0 && mappedInput.hasTouch() && isStatusBarBackTap()) {
    returnToFlashcard();
    return;
  }

  // A tap that lands on a link follows it, ahead of both the reader-menu gesture below and
  // the page-turn zones further down: a footnote marker usually sits in the middle third,
  // which is the menu's own tap band, so checking later would make links unreachable.
  // Gated on touchReaderControls because this IS a reading-surface touch control -- unlike
  // the menu gesture, which #3319 deliberately decoupled from that setting.
  if (!atEndOfBook && !currentPageLinks.empty() && SETTINGS.touchReaderControls && mappedInput.hasTouch()) {
    int touchX = 0;
    int touchY = 0;
    if (mappedInput.wasScreenTapped(touchX, touchY)) {
      const auto* link = EpubReaderUtils::linkAtPoint(currentPageLinks, touchX, touchY, currentPageLinkMarginLeft,
                                                      currentPageLinkMarginTop);
      if (link) {
        // Show the tap landed on the marker before the (slower) jump repaints the page.
        constexpr int kFlashPad = 3;
        flashTap(renderer, currentPageLinkMarginLeft + link->x - kFlashPad,
                 currentPageLinkMarginTop + link->y - kFlashPad, link->width + kFlashPad * 2,
                 link->height + kFlashPad * 2);
        char term[IndexTerm::kMaxEntry];
        const size_t linkIndex = static_cast<size_t>(link - currentPageLinks.data());
        const bool fromIndex = indexTermForCurrentLink(linkIndex, term, sizeof(term));
        navigateToHref(link->href, true, fromIndex ? term : nullptr);
        return;
      }
    }
  }

  if (!atEndOfBook && handleMarkDoubleTap()) return;

  // A hold on the page opens the word action menu (Look Up / Highlight). On a touch-only
  // board this is the only route to either: hold-Back below never fires without a Back
  // button, and the Home-key hold runs one user-chosen function at a time.
  // Deliberately NOT gated on touchReaderControls -- that setting owns the page-turn zones,
  // and switching it off must not take highlighting away with them (same call #3319 made
  // for the menu gesture). wasScreenLongPress suppresses the rest of the contact, so the
  // finger lift cannot also tap through to the menu gesture or a page-turn zone below.
  if (hasPage() && !atEndOfBook && mappedInput.hasTouch()) {
    int holdX = 0;
    int holdY = 0;
    if (mappedInput.wasScreenLongPress(holdX, holdY)) {
      // A hold on a picture views it; anywhere else it names a word.
      if (!openImageViewer(holdX, holdY)) openSelectionAt(holdX, holdY);
      return;
    }
  }

  // Enter reader menu activity on short-press Confirm, the board's menu edge-swipe, or a
  // middle-third tap (see ReaderUtils::isTouchMenuGesture). A long-press
  // that fired a bound function (bookmark or KOReader sync) sets ignoreNextConfirmRelease so the release
  // following the hold does not also open the menu.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      ReaderUtils::isTouchMenuGesture(renderer, mappedInput)) {
    if (ignoreNextConfirmRelease) {
      ignoreNextConfirmRelease = false;
    } else if (usesToolbarMenu() && hasPage()) {
      // Toolbar style: the page is on screen and in the framebuffer, so paint
      // the toolbar over it (one refresh) instead of pushing a full-screen menu.
      pendingManualTurn = 0;
      openOverlay(Overlay::Toolbar);
    } else {
      openReaderMenu();
    }
    return;  // no build step before the menu shows
  }

  // Suppress Back bleed-through after dictionary chain exit. Capture the flag BEFORE
  // updating it so the release frame itself is gated — otherwise the flag clears and
  // wasReleased(Back) fires onGoHome() on the same tick the user lets go.
  const bool suppressBack = ignoreBackUntilRelease;
  if (ignoreBackUntilRelease && !mappedInput.isPressed(MappedInputManager::Button::Back)) {
    ignoreBackUntilRelease = false;
  }

  // Long press BACK (>= Dictionary::LONG_PRESS_MS, matching the confirm-hold dictionary gesture)
  // starts a highlight selection on the current page. The child word-select swallows the release
  // that ends this launching hold (see its onEnter), so letting go doesn't immediately cancel;
  // ignoreBackUntilRelease is re-armed on return.
  if (!suppressBack && hasPage() && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS && !highlightHoldFired) {
    highlightHoldFired = true;  // one-shot until Back is released, so we don't relaunch each tick
    openHighlightSelect();
    return;
  }
  if (highlightHoldFired && !mappedInput.isPressed(MappedInputManager::Button::Back)) {
    highlightHoldFired = false;
  }

  // Short press BACK: restore footnote position first, else navigate. When
  // backShortToFileBrowser is set, a short Back goes to the file browser instead of home.
  // (Long-press Back is owned by the highlight-select gesture above, so ReaderUtils::
  // handleBackNavigation's long/short split is not used for the Epub reader.)
  if (!suppressBack && !ReaderUtils::backGestureIsPageTurn(mappedInput, readsRightToLeft()) &&
      mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < Dictionary::LONG_PRESS_MS) {
    if (canJumpBack()) {
      restoreSavedPosition();
      return;
    }
    if (cardBackIndex_ >= 0) {
      returnToFlashcard();
      return;
    }
    leaveReader([this] {
      if (SETTINGS.backShortToFileBrowser) {
        activityManager.goToFileBrowser(epub ? epub->getPath() : "");
      } else {
        onGoHome();
      }
    });
    return;
  }

  // After the open sync prompt is dismissed with Skip, the release of the answering Left/Right
  // button bleeds into the resumed reader as a page turn. Swallow it until all nav buttons are up.
  if (suppressPageTurnUntilRelease_) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Left) &&
        !mappedInput.isPressed(MappedInputManager::Button::Right) &&
        !mappedInput.isPressed(MappedInputManager::Button::PageBack) &&
        !mappedInput.isPressed(MappedInputManager::Button::PageForward)) {
      suppressPageTurnUntilRelease_ = false;
    }
    return;
  }

  // Short power-button press = quick footnote access (#1658), when the user has
  // mapped the power button to FOOTNOTES. Down-press combo is excluded so the
  // power+down gesture (handled elsewhere) isn't swallowed. In a footnote, the
  // same press returns to the saved reading position.
  if (mappedInput.homeButtonAction() == HomeButtonAction::Footnotes ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES && mappedInput.wasPowerShortPress() &&
       !mappedInput.wasReleased(MappedInputManager::Button::Down))) {
    if (canJumpBack()) {
      restoreSavedPosition();
    } else {
      // Single footnote follows straight through; several open the in-page selector.
      openFootnoteSelect(/*reopenMenuOnCancel=*/false);
    }
    return;
  }

  // Touch page-turn (#2481): left third = previous, right third = next; OR'd with
  // the button/tilt result. The middle third is the reader-menu tap.
  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput, readsRightToLeft());
  if (touch.prev || touch.next) TouchDiag::pageTurn(touch.next);

  // Manual turns can't outrun the panel, so the guard further down refuses to
  // start a turn while a render is in flight or inside a short post-turn gap.
  // But the press itself shouldn't be lost: it's latched into pendingManualTurn
  // and executed here, on the first idle tick after the guard clears.
  constexpr unsigned long kMinManualTurnGapMs = 200;
  const bool turnGuardActive = RenderLock::peek() || (millis() - lastPageTurnTime) < kMinManualTurnGapMs;
  if (pendingManualTurn != 0 && !turnGuardActive) {
    if (!hasPage()) {
      // Turns carried past a chapter edge wait briefly for the next chapter; otherwise the
      // section was dropped (re-layout, build failure, bookmark jump) and they name no page.
      if (millis() - lastPageTurnTime >= kQueuedTurnsSectionWaitMs) pendingManualTurn = 0;
      if (pendingManualTurn != 0) requestUpdate();
      return;
    }
    // Queued presses collapse into one refresh on the final page: the extra turns skip built
    // pages silently, the last one is a normal turn. A run that reaches the chapter edge carries
    // the rest into the next chapter once it has loaded.
    const bool forward = pendingManualTurn > 0;
    const int count = forward ? pendingManualTurn : -pendingManualTurn;
    pendingManualTurn = 0;
    const int carried = count - 1 - skipQueuedPages(forward, count - 1);
    const int spineBefore = currentSpineIndex;
    const int pageBefore = currentPageIndexForQueue();
    pageTurn(forward);
    // Carry only past a real move: an inline review or the book's first page ends the run.
    const bool moved = currentSpineIndex != spineBefore || currentPageIndexForQueue() != pageBefore;
    if (carried > 0 && moved && currentSpineIndex >= 0 && currentSpineIndex < epub->getSpineItemsCount()) {
      pendingManualTurn = static_cast<int8_t>(forward ? carried : -carried);
    }
    return;
  }

  auto [prevTriggered, nextTriggered, fromTilt, fromSide] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    // Nothing to act on in this frame: build more of the chapter, or else of the next one.
    if (backgroundBuildWanted()) {
      backgroundBuildTick();
    } else if (!stepSpxBuild() && !stepDictIndexBuild() && !stepLookupPrescan()) {
      lookaheadTick();
    }
    // Glyphs went blank for want of memory: give the fonts the dictionary indexes' PSRAM and
    // redraw. Only on drops -- shedding on low PSRAM alone would reload the indexes on every
    // word-select open (a CJK book runs with little PSRAM free). No lookup runs while the reader
    // is in front, so no index can be in use.
    if (millis() - lastPsramCheckMs_ >= kPsramCheckEveryMs) {
      lastPsramCheckMs_ = millis();
      const uint32_t drops = fontGlyphDrops();
      if (drops != glyphDropsSeen_) {
        glyphDropsSeen_ = drops;
        if (shedResidentDictionaries(kPsramFreeAfterShed, "glyph drops") > 0) requestUpdate();
      }
    }
    return;
  }

  // Long-press behavior is configured separately for side vs front buttons.
  const uint8_t lpBehavior = fromSide ? SETTINGS.sideLongPressButtonBehavior : SETTINGS.longPressButtonBehavior;

  // At end of the book with no suggestion menu, forward button goes home and back
  // button returns to last page
  if (currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount()) {
    if (endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions->menuActive()) {
      // Selection movement was handled above; absorb leftover page-turn triggers so
      // e.g. "previous" at the top of the list doesn't jump back into the book
      return;
    }
    if (nextTriggered) {
      leaveReader([this] { onGoHome(); });
    } else {
      currentSpineIndex = epub->getSpineItemsCount() - 1;
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      requestUpdate();
    }
    return;
  }

  const bool longPress = !fromTilt && mappedInput.getHeldTime() >= ReaderUtils::SKIP_HOLD_MS;

  // Don't skip chapter after screenshot
  if (gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.wasReleased(HalGPIO::BTN_DOWN)) {
    return;
  }

  if (longPress && lpBehavior == SETTINGS.CHAPTER_SKIP) {
    // Long-press back mid-chapter jumps to the chapter start first; only at the
    // chapter start does it cross into the previous chapter.
    if (!nextTriggered && hasPage() && pageIndex() > 0) {
      if (section) section->currentPage = 0;
      if (verticalSection) verticalSection->currentPage = 0;
      requestUpdate();
      return;
    }

    // We don't want to delete the section mid-render, so grab the semaphore
    {
      RenderLock lock(*this);
      nextPageNumber = 0;
      if (nextTriggered) {
        currentSpineIndex++;
      } else if (currentSpineIndex > 0) {
        currentSpineIndex--;
      }
      resetSections();
    }
    // A skip is navigation, not reading: it never counts toward session dwell.
    notePageTurn(false, true);
    requestUpdate();
    return;
  }

  if (longPress && lpBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t newOrientation =
        nextTriggered ? (APP_STATE.activeOrientation - 1 + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT
                      : (APP_STATE.activeOrientation + 1) % SETTINGS.ORIENTATION_COUNT;
    applyOrientation(newOrientation);
    requestUpdate();
    return;
  }

  if (longPress && lpBehavior == SETTINGS.BOOKMARK_AND_SYNC) {
    // Hold right (forward) = sync progress; hold left (back) = toggle bookmark.
    onReaderMenuConfirm(nextTriggered ? EpubReaderMenuActivity::MenuAction::SYNC
                                      : EpubReaderMenuActivity::MenuAction::BOOKMARK_TOGGLE);
    return;
  }

  // No current section, attempt to rerender the book. Presses while it loads adjust turns carried
  // over from the previous chapter.
  if (!hasPage()) {
    if (pendingManualTurn != 0) pendingManualTurn = queueTurn(pendingManualTurn, !prevTriggered);
    requestUpdate();
    return;
  }

  // Refuse to START a turn while a render is in flight, OR within a short window
  // of the last turn. render() runs on its own task (renderTaskLoop) concurrently
  // with input; a slow AA/image page display lags behind fast taps, and a second
  // turn firing before the first commits its differential baseline writes the
  // panel twice -> two overlapping page segments. RenderLock::peek() catches a
  // render that has already taken the lock (mirrors the automatic-turn guard),
  // but there is a brief window between requesting a turn and the render task
  // acquiring the lock where peek() is still false — a mashed second tap slips
  // through there, which is what still triggered after slow image pages. The
  // lastPageTurnTime gap bridges that startup latency; after it, peek() takes
  // over for the rest of the (variable-length) render. The press is latched, not
  // dropped: the consume block above runs it on the first idle tick. Presses
  // count up to kMaxQueuedTurns either way and land as one refresh.
  if (turnGuardActive) {
    pendingManualTurn = queueTurn(pendingManualTurn, !prevTriggered);
    return;
  }

  if (prevTriggered) {
    pageTurn(false);
  } else {
    pageTurn(true);
  }
}

// Translate an absolute percent into a spine index plus a normalized position
// within that spine so we can jump after the section is loaded.
void EpubReaderActivity::jumpToPercent(int percent) {
  if (!epub) {
    return;
  }

  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) {
    return;
  }

  // Normalize input to 0-100 to avoid invalid jumps.
  percent = clampPercent(percent);

  // Convert percent into a byte-like absolute position across the spine sizes.
  // Use an overflow-safe computation: (bookSize / 100) * percent + (bookSize % 100) * percent / 100
  size_t targetSize =
      (bookSize / 100) * static_cast<size_t>(percent) + (bookSize % 100) * static_cast<size_t>(percent) / 100;
  if (percent >= 100) {
    // Ensure the final percent lands inside the last spine item.
    targetSize = bookSize - 1;
  }

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) {
    return;
  }

  int targetSpineIndex = spineCount - 1;
  size_t prevCumulative = 0;

  for (int i = 0; i < spineCount; i++) {
    const size_t cumulative = epub->getCumulativeSpineItemSize(i);
    if (targetSize <= cumulative) {
      // Found the spine item containing the absolute position.
      targetSpineIndex = i;
      prevCumulative = (i > 0) ? epub->getCumulativeSpineItemSize(i - 1) : 0;
      break;
    }
  }

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  // Store a normalized position within the spine so it can be applied once loaded.
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  if (pendingSpineProgress < 0.0f) {
    pendingSpineProgress = 0.0f;
  } else if (pendingSpineProgress > 1.0f) {
    pendingSpineProgress = 1.0f;
  }

  pushJumpMark();
  // Reset state so render() reloads and repositions on the target spine.
  {
    RenderLock lock(*this);
    clearDeferredReposition();
    cardBackIndex_ = -1;
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    pendingPercentJump = true;
    // A percentage jump targets a position, not a paragraph. Drop any anchor still pending
    // from an earlier bookmark jump so it cannot override this one.
    pendingParagraphAnchor = UINT16_MAX;
    resetSections();
  }
}

void EpubReaderActivity::openReaderMenu() {
  // A turn latched during a render must not fire after the menu round-trip:
  // the user has moved on to a different interaction.
  pendingManualTurn = 0;
  if (usesToolbarMenu()) {
    // Reached from a child activity's result handler (footnotes, bookmarks,
    // go-to-percent... cancelled back to the menu), so the framebuffer holds
    // that screen, not the page: re-render the page and let renderBook() put
    // the toolbar on top. The in-reader fast path is openOverlay().
    overlay = Overlay::Toolbar;
    focusedTool = 0;
    panelHoldJumped = false;
    panelCursorShown = !mappedInput.hasTouch();
    if (!toolbarUi) toolbarUi = makeUniqueNoThrow<ReaderToolbarUi>(renderer);
    if (!toolbarUi) {
      LOG_ERR("EPUB", "OOM: ReaderToolbarUi");
      overlay = Overlay::None;
      return;
    }
    toolbarUi->begin();
    discardOverlayPage();
    requestUpdate();
    return;
  }
  // Fall back to the cached position when a child screen released the section, the same
  // pattern the other three position readers use. Without it, re-entering the menu from a
  // submenu showed page 0 of 0 at 0% (upstream #3437).
  const int currentPageIndex = pageIndex();
  const int totalPages =
      verticalSection ? verticalSection->pageCount : (section ? section->pageCount : cachedChapterTotalPageCount);
  const int currentPage = currentPageIndex + 1;
  float bookProgress = 0.0f;
  if (epub->getBookSize() > 0 && totalPages > 0) {
    const float chapterProgress = static_cast<float>(currentPageIndex) / static_cast<float>(totalPages);
    bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
  }
  const int bookProgressPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));

  // Folder name of the *configured* dictionary for display in the menu. Deliberately
  // readDictPath, not activeDictPath: the menu reports the saved selection, so a
  // session override from the definition screen must not be shown here as if it were
  // the setting.
  const std::string activeDictName = DictUtils::dictDisplayName(Dictionary::readDictPath(epub->getCachePath().c_str()));

  // Opening the reader menu returns to the same page, so freeze the marker dwell across the
  // round-trip (excludes the in-menu time) instead of restarting it on return. If the menu
  // changes layout (font/orientation), the subsequent re-layout re-renders the page anyway.
  pauseMarkerDwell();
  accumulateVisibleSegment();
  std::string loanLine;
  char loanText[64];
  if (loandue::describe(epub->getLoanExpiresAt(), loanText, sizeof(loanText))) loanLine = loanText;
  startActivityForResultNoThrow<EpubReaderMenuActivity>(
      [this](const ActivityResult& result) {
        // Always apply orientation change even if the menu was cancelled
        const auto& menu = std::get<MenuResult>(result.data);
        applyOrientation(menu.orientation);
        toggleAutoPageTurn(menu.pageTurnOption);
        if (!result.isCancelled) {
          onReaderMenuConfirm(static_cast<EpubReaderMenuActivity::MenuAction>(menu.action));
        }
      },
      renderer, mappedInput, bookDisplayTitle(epub->getPath(), epub->getTitle()), currentPage, totalPages,
      bookProgressPercent, APP_STATE.activeOrientation, !currentPageLinks.empty(),
      Dictionary::exists(epub->getCachePath().c_str()), std::move(activeDictName), std::move(loanLine),
      pageHasViewableImage(), epub->hasPageList(), canTranslatePage());
}

bool EpubReaderActivity::runHoldAction() {
  // holdConfirmAction still owns the Confirm hold on boards without a Home key, and is
  // the only route to REFRESH_SCREEN. Map it onto the shared action set rather than
  // keeping a second copy of the dispatch.
  switch (SETTINGS.holdConfirmAction) {
    case CrossPointSettings::HOLD_CONFIRM_DICTIONARY:
      return runReaderAction(HomeButtonAction::Dictionary);
    case CrossPointSettings::HOLD_CONFIRM_BOOKMARK:
      return runReaderAction(HomeButtonAction::Bookmark);
    case CrossPointSettings::HOLD_CONFIRM_KOSYNC:
      return runReaderAction(HomeButtonAction::Sync);
    case CrossPointSettings::HOLD_CONFIRM_READER_MENU:
      return runReaderAction(HomeButtonAction::ReaderMenu);
    case CrossPointSettings::HOLD_CONFIRM_REFRESH_SCREEN:
      return runReaderAction(HomeButtonAction::Refresh);
    case CrossPointSettings::HOLD_CONFIRM_FOOTNOTES:
      return runReaderAction(HomeButtonAction::Footnotes);
    default:
      return false;
  }
}

bool EpubReaderActivity::runReaderAction(const HomeButtonAction action) {
  switch (action) {
    case HomeButtonAction::Dictionary:
      if (Dictionary::exists(epub->getCachePath().c_str())) {
        openWordSelect(/*framebufferContainsPage=*/true);
        return true;
      }
      // Message already up: report unhandled so the caller stops returning
      // early every frame and its timeout below can actually run.
      if (showNoDictionaryMessage) return false;
      showNoDictionaryMessage = true;
      noDictionaryMessageTime = millis();
      requestUpdate();
      return true;
    case HomeButtonAction::Bookmark:
      if (showBookmarkMessage) return false;  // same reasoning as above
      addBookmark(false, /*lightRefresh=*/true);
      return true;
    case HomeButtonAction::Sync:
      onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction::SYNC);
      return true;
    case HomeButtonAction::ReaderMenu:
      openReaderMenu();
      return true;
    case HomeButtonAction::Translation:
      // The saved translation, or a new one; loop() opens it once this input is handled.
      translatePending_ = true;
      return true;
    case HomeButtonAction::Refresh:
      // Exactly the power button's Refresh Screen action, honouring Settings > Display >
      // Refresh Screen Mode -- not a private variant, so the two cannot drift apart.
      // refreshScreenNow() takes the render lock itself and this runs from the input handler,
      // which does not hold it.
      refreshScreenNow(renderer);
      // The page has to be repainted either way: in the default HALF mode the repaint is what
      // carries the scrub waveform, and the other modes blank the framebuffer. The reader keeps
      // no differential state across a render, so requestUpdate() is enough -- unlike the popup
      // paths above, which only ask for a light repaint.
      requestUpdate();
      return true;
    case HomeButtonAction::Footnotes:
      // Nothing to follow or return from: unhandled, so the hold falls back to a Confirm tap.
      if (!hasFootnoteAction()) return false;
      if (canJumpBack()) {
        restoreSavedPosition();
      } else {
        openFootnoteSelect(/*reopenMenuOnCancel=*/false);
      }
      return true;
    default:
      return false;
  }
}

// The gloss cursor is remembered for this page only: any other page (or the same page number
// after a re-layout) starts again from its first word outside a title. A chapter still building
// in the background grows its page count without re-laying out the pages already written, so
// growth from a count keyed mid-build is the same layout.
void EpubReaderActivity::attachGlossCursorMemory(DictionaryWordSelectActivity& wordSelect, const int page,
                                                 const int pageCount, const bool stillBuilding) {
  const bool grewWhileBuilding = glossCursorBuilding_ && pageCount >= glossCursorPageCount_;
  if (glossCursorSpine_ != currentSpineIndex || glossCursorPage_ != page ||
      (glossCursorPageCount_ != pageCount && !grewWhileBuilding)) {
    SdDebugLog::log("DWS", "gloss memory reset spine=%d->%d page=%d->%d count=%d->%d building=%d", glossCursorSpine_,
                    currentSpineIndex, glossCursorPage_, page, glossCursorPageCount_, pageCount,
                    glossCursorBuilding_ ? 1 : 0);
    glossCursorSpine_ = currentSpineIndex;
    glossCursorPage_ = page;
    glossCursorWord_ = -1;
  }
  glossCursorPageCount_ = pageCount;
  glossCursorBuilding_ = stillBuilding;
  wordSelect.setGlossCursorMemory(glossCursorWord_, &glossCursorWord_);
}

void EpubReaderActivity::openWordSelect(const bool framebufferContainsPage, const int pointX, const int pointY,
                                        const bool phrase, const bool select) {
  if (verticalSection) {
    openVerticalWordSelect(framebufferContainsPage, pointX, pointY, /*highlight=*/false, phrase);
    return;
  }
  // Temporary diag (WSO): where the hold-to-gloss stall goes before word select starts.
  const unsigned long wsoStart = millis();
  auto pageForLookup = section ? section->loadPage(section->currentPage) : nullptr;
  const unsigned long wsoPage = millis();
  if (!pageForLookup) {
    requestUpdate();
    return;
  }
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop +=
      SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  orientedMarginLeft += SETTINGS.getReaderScreenMargin();

  // Bottom reserved-area height (matches renderContents() at line 695-703). The
  // word-select activity uses this to clear exactly the strip we drew the
  // status-bar / auto-turn label into, so its first frame matches the menu
  // path which wipes everything via clearScreen + page->render.
  const int reservedBottomHeight =
      SETTINGS.getReaderVerticalMargin() + readerStatusBarReserve(renderer, automaticPageTurnActive);
  // Runs before the word scan's heap check, which needs what this frees.
  // An in-flight chapter build pins its parser and CSS parser for as long as that chapter is
  // being read — finalizeBuild() only runs once the chapter is fully consumed, so on device
  // logs BUILD-START appears and BUILD-DONE never does. The cost is stark: mid-build the reader
  // sits at free=35,952 largest=15,860, against free=71,936 largest=55,284 on a section served
  // from cache. Word-select then opens at 23,556 instead of 58,880, and the definition view on
  // top of it at 7,136 — which is where every dictionary crash has happened.
  //
  // suspendBuild() is the purpose-built release: it persists the laid-out pages as a partial
  // and drops the parser, and the build resumes from that watermark on the next page turn past
  // the built region. It was only ever called from ~Section(), so nothing freed this while the
  // reader stayed open.
  //
  // Gated rather than unconditional: a cached section is already the healthy profile and must
  // not pay the resume cost. First estimates, same standing as kMinFreeForWordSelect — the
  // thresholds sit between the two measured states with margin on both sides; tune from the
  // logged values.
  constexpr size_t kMinFreeForDict = 48 * 1024;
  constexpr size_t kMinBlockForDict = 24 * 1024;
  // Blocking, not a try: skipping the suspend while a page render held the lock left word select
  // on the build's heap (1 s renders, glyphs missing). This runs on the main task, no lock held.
  if (section && section->isBuilding() &&
      (ESP.getFreeHeap() < kMinFreeForDict || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kMinBlockForDict)) {
    RenderLock lock;  // suspendBuild() mutates pageCount/build_/file, which the render task reads
    // Re-check under the lock: peek() and acquisition are not atomic, so the render task may
    // have finished or replaced the build in between (same reason as the idle-prewarm gate).
    if (section && section->isBuilding()) {
      section->suspendBuild();
      SdDebugLog::log("EPUB", "build suspended for dict: free=%u largest=%u", (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
  }
  const unsigned long wsoSuspend = millis();
  dropLookupPrescan();  // word-select scans (or loads the cache) itself: give it the heap
  std::string nextPageFirstWord;
  std::string nextPageTail;               // start of the next page: a CJK word split by the page end resolves whole
  std::string prevPageEnd;                // end of the previous page: the page's first word may be a word's second half
  std::unique_ptr<Page> prescanNextPage;  // handed to word-select for its next-page prescan
  std::string nextNextTail;
  if (section && section->currentPage > 0 && isCjkBook()) {
    if (auto prevPage = section->loadPage(section->currentPage - 1)) {
      prevPageEnd = wordScanPageEnd(*prevPage);
    } else {
      SdDebugLog::log("ERS", "page-start: previous page %d did not load", section->currentPage - 1);
    }
  }
  // Whole-word CJK selection: segmented in word-select, which steps the scan.
  auto wordScan = newWordScan();
  if (wordScan) wordScan->initFromPage(*pageForLookup);
  const unsigned long wsoScan = millis();
  if (section && section->currentPage < section->pageCount - 1) {
    auto nextPage = section->loadPage(section->currentPage + 1);
    if (nextPage) {
      nextPageTail = wordScanLookupTail(*nextPage);
      if (wordScan && !nextPageTail.empty()) wordScan->appendLookupContext(nextPageTail, 0);
    }
    if (nextPage && !nextPage->elements.empty()) {
      const auto it = std::find_if(nextPage->elements.begin(), nextPage->elements.end(),
                                   [](const auto& el) { return el->getTag() == TAG_PageLine; });
      if (it != nextPage->elements.end()) {
        const auto* firstLine = static_cast<const PageLine*>(it->get());
        const auto& block = firstLine->getBlock();
        if (block && block->wordCount() > 0) {
          nextPageFirstWord.assign(block->wordText(0), block->wordTextLen(0));
        }
      }
    }
    // PSRAM boards: word-select scans the next page in the background once this one is merged,
    // so a gloss page turn opens on a cached page. The scan needs the page after it for its tail,
    // exactly as opening word-select there would build it.
    if (nextPage && wordScan && HalMemory::getPsramHeap().totalBytes > 0) {
      const int after = section->currentPage + 2;
      if (after < static_cast<int>(section->pageCount)) {
        if (auto afterPage = section->loadPage(after)) nextNextTail = wordScanLookupTail(*afterPage);
      }
      prescanNextPage = std::move(nextPage);
    }
  }
  const unsigned long wsoNext = millis();
  const std::string bookCachePath = epub->getCachePath();
  // TOC chapter title for the current page, stored on any flashcard enrolled
  // from this lookup (same lookup as addBookmark / openHighlightSelect).
  std::string chapterTitle;
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) chapterTitle = epub->getTocItem(tocIndex).title;
  // Select mode can save a highlight, which is filed under the bare TOC title (as the highlight
  // path files it), against the page's best-known total.
  HighlightAnchor highlightAt;
  int highlightPages = 0;
  if (select && section) {
    highlightPages = section->estimatedTotalPages();
    highlightAt.spine = static_cast<uint16_t>(currentSpineIndex);
    highlightAt.pageCount = highlightPages;
    highlightAt.currentPage = section->currentPage;
    highlightAt.progress = highlightPages > 0 ? static_cast<float>(section->currentPage) / highlightPages : 0.0f;
    highlightAt.chapterTitle = chapterTitle;
    if (const auto off = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(section->currentPage))) {
      highlightAt.visibleOffset = *off;
    }
  }
  // Append in-chapter page position (X/Y) so an enrolled flashcard shows where in
  // the chapter the lookup happened. Stored inside the chapter field (deck format
  // unchanged); FlashcardReviewActivity's chapter footer renders it as-is.
  // The total is the best-known one: mid-build pageCount only counts the pages laid out so far,
  // which a later render would never match.
  if (section && section->pageCount > 0) {
    chapterTitle.resize(FlashcardDeck::chapterTitleKeep(chapterTitle.c_str(), chapterTitle.size()));
    char pos[24];
    snprintf(pos, sizeof(pos), " %d/%d", section->currentPage + 1, section->estimatedTotalPages());
    chapterTitle += pos;  // enroll() caps the chapter field to FlashcardDeck::CHAPTER_MAX
  }
  // Choose the marker band from this page's dwell BEFORE the dwell is consumed/reset below.
  const unsigned long wsoToc = millis();
  const WordSelectNavigator::InitialMarker initialMarker = computeWordSelectMarker();
  pauseMarkerDwell();  // freeze the dwell across this word-select round-trip (excludes in-dict time)
  accumulateVisibleSegment();

  // Nothrow: a CJK page leaves the heap at ~13 KB largest by the time this is pushed. On
  // failure pageForLookup is untouched (a failed nothrow new never runs the constructor, so
  // the move never happens) and the reader simply stays on the page.
  auto wordSelect = makeUniqueNoThrow<DictionaryWordSelectActivity>(
      renderer, mappedInput, std::move(pageForLookup), orientedMarginLeft, orientedMarginTop, bookCachePath,
      nextPageFirstWord, framebufferContainsPage, reservedBottomHeight,
      select ? DictionaryWordSelectActivity::Mode::Select : DictionaryWordSelectActivity::Mode::Dictionary,
      initialMarker, chapterTitle, pointX, pointY);
  if (!wordSelect) {
    LOG_ERR("EPUB", "OOM: DictionaryWordSelectActivity");
    // pauseMarkerDwell() above is safe to leave armed: preserveMarkerDwell_ makes the next
    // render resume the dwell from markerDwellPausedElapsedMs, which is exactly right for a
    // round-trip that never happened. The page is still on screen, so nothing to repaint.
    return;
  }
  attachGlossCursorMemory(*wordSelect, section->currentPage, section->pageCount, !section->isBuildComplete());
  wordSelect->setStartAtPageEdge(glossStartEdge_, glossPageSkip_);
  wordSelect->setPhraseStart(phrase);
  if (select) {
    // A fresh highlight (pendingQuote_ is idle here): it may run onto the next page of the chapter.
    wordSelect->setHighlightCanContinue(section->currentPage + 1 < highlightPages);
    // Remove offers the card under the held word, else the saved highlight it is in.
    wordSelect->setSelectDeletable(pageActionHasMark_);
    wordSelect->setCardRemoveTitle(this, &EpubReaderActivity::cardRemoveTitle);
    SelectPageHighlight highlights[DictionaryWordSelectActivity::kMaxPageHighlights];
    int highlightCount = 0;
    {
      RenderLock lock(*this);
      highlightCount = collectPageHighlights(highlights, DictionaryWordSelectActivity::kMaxPageHighlights);
    }
    SdDebugLog::log("PGM", "select page highlights n=%d spans=%u first=%d..%d style=%u", highlightCount,
                    bookmarkSpanCount_, highlightCount > 0 ? highlights[0].lo : -1,
                    highlightCount > 0 ? highlights[0].hi : -1, SETTINGS.quoteHighlightStyle);
    wordSelect->setPageHighlights(highlights, highlightCount, BOOKMARKS.clock());
  }
  // The status bar stays up under word select; this activity is paused beneath it, so the
  // section the bar reads cannot change while it is drawn. Touch boards only: elsewhere word
  // select draws the front-button hints, which sit on the bar's strip (portrait) or its end
  // (landscape).
  if ((section || verticalSection) && mappedInput.hasTouch()) {
    wordSelect->setStatusBarPainter(
        {this, [](void* self) { static_cast<const EpubReaderActivity*>(self)->renderStatusBar(); }});
  }
  if (phrase && pageActionHasMark_ && pageActionMark_.multiWord) wordSelect->setPhraseMark(pageActionMark_);
  wordSelect->setPageMarkKey(currentPageMarkKey());
  wordSelect->setMarksReloader(this, &EpubReaderActivity::reloadLookupMarksThunk);
  wordSelect->setNextPageTail(std::move(nextPageTail));
  wordSelect->setPrevPageEnd(std::move(prevPageEnd));
  SdDebugLog::log("ERS", "next-page prescan handover page=%d given=%d scan=%d psram=%d", section->currentPage + 1,
                  prescanNextPage ? 1 : 0, wordScan ? 1 : 0, HalMemory::getPsramHeap().totalBytes > 0 ? 1 : 0);
  if (prescanNextPage) {
    wordSelect->setNextPagePrescan(std::move(prescanNextPage), std::move(nextNextTail),
                                   static_cast<uint16_t>(section->currentPage + 1));
  }
  if (wordScan) {
    wordSelect->setBookPath(epub->getPath());
    wordSelect->setWordScan(std::move(wordScan), wordScanCachePath(), static_cast<uint16_t>(currentSpineIndex),
                            static_cast<uint16_t>(section->currentPage));
  }
  const unsigned long wsoMake = millis();
  SdDebugLog::log("WSO", "open page=%lu suspend=%lu scan=%lu next=%lu toc=%lu make=%lu total=%lu free=%u largest=%u",
                  wsoPage - wsoStart, wsoSuspend - wsoPage, wsoScan - wsoSuspend, wsoNext - wsoScan, wsoToc - wsoNext,
                  wsoMake - wsoToc, wsoMake - wsoStart, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  wordSelectStarted_ = true;
  startActivityForResult(std::move(wordSelect), [this, highlightAt](const ActivityResult& result) {
    if (std::holds_alternative<HighlightRangeResult>(result.data) ||
        std::holds_alternative<HighlightContinueResult>(result.data)) {
      onHighlightResult(result, highlightAt);
      return;
    }
    if (const auto* act = std::get_if<SelectionActionResult>(&result.data)) {
      ignoreBackUntilRelease = true;
      if (act->action == SelectionActionResult::Action::LookUpGloss) {
        // Select mode drew its handles and bar over the page: word select repaints it.
        openWordSelect(/*framebufferContainsPage=*/false, act->x, act->y);
        return;
      }
      // DeleteMark: Remove on a card word (highlights come back as HighlightRangeResult).
      adoptSelectedCard(*act);
      if (pageActionHasMark_) {
        promptDeleteMarkedCard(!act->skipConfirm);
      } else {
        requestUpdate();
      }
      return;
    }
    ignoreBackUntilRelease = true;
    if (const auto* turn = std::get_if<GlossPageTurnResult>(&result.data)) {
      acceptGlossPageTurn(*turn);
      return;
    }
    glossHops_ = 0;  // the box closed on a page it stopped on
    // A lookup enrolls a flashcard, which is what anchors the page underline — so the word
    // just looked up is underlined on the repaint below.
    reloadLookupMarks();
    requestUpdate();
  });
  SdDebugLog::log("WSO", "push=%lu", millis() - wsoMake);
}

void EpubReaderActivity::acceptGlossPageTurn(const GlossPageTurnResult& turn) {
  glossHops_ = turn.passedEmpty ? glossHops_ + 1 : 0;
  if (glossHops_ > kMaxGlossHops) {
    // A long run of the other language: stop on this page, box closed. Word select never painted
    // it (the turn's display was deferred to it), so the reader shows it now.
    SdDebugLog::log("ERS", "gloss hop cap reached at %u pages", static_cast<unsigned>(kMaxGlossHops));
    glossHops_ = 0;
    requestUpdate();
    return;
  }
  glossPageTurn_.store(turn.forward ? 1 : -1);  // loop() turns the page and repaints
  glossPageSkip_ = turn.skipChars;
}

PageMarks::PageKey EpubReaderActivity::currentPageMarkKey() {
  PageMarks::PageKey key;
  if (!section || section->pageCount <= 0) return key;
  key.valid = true;
  key.spineIndex = static_cast<uint16_t>(currentSpineIndex);
  // Marks save their progress against the best-known total (addBookmark, the highlight save),
  // so a partial's watermark would put this page on a different scale from theirs.
  const int totalPages = section->estimatedTotalPages();
  key.pageProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
  key.pageCount = totalPages;
  key.chapterHash = currentChapterHash();
  key.pageNumber = section->currentPage + 1;
  key.markPageCount = totalPages;
  return key;
}

namespace {
// Smaller pictures are icons in the text (a controller button, a dingbat): a hold there names the
// word beside it, and the menu offers no viewer for them.
constexpr int kMinViewableImagePx = 64;
}  // namespace

bool EpubReaderActivity::collectPageImages(std::vector<ViewerImage>& out, const int hitX, const int hitY,
                                           int& hitIndex) {
  hitIndex = -1;
  out.clear();
  // The page's origin, as render() draws it.
  int marginTop = 0, marginRight = 0, marginBottom = 0, marginLeft = 0;
  renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
  marginTop += SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  marginLeft += SETTINGS.getReaderScreenMargin();
  const auto add = [&](const ImageBlock& block, const int x, const int y) {
    if (block.getWidth() < kMinViewableImagePx && block.getHeight() < kMinViewableImagePx) return;
    if (out.size() == out.capacity() && !reserveNoThrow(out, out.size() + 4)) return;
    if (hitX >= 0 && hitX >= x && hitX < x + block.getWidth() && hitY >= y && hitY < y + block.getHeight()) {
      hitIndex = static_cast<int>(out.size());
    }
    out.push_back({block.getImagePath(), block.getSrcPath(), block.getWidth(), block.getHeight()});
  };
  // The render task reads the same section while it paints.
  RenderLock lock(*this);
  if (verticalSection) {
    const VerticalPage* vpage = verticalSection->getPage(verticalSection->currentPage);
    if (!vpage || !vpage->isImagePage()) return false;
    int iw = vpage->imageWidth;
    int ih = vpage->imageHeight;
    ImageBlock::fitWithin(buildViewportWidth, buildViewportHeight, iw, ih);
    const ImageBlock block(vpage->imagePath, vpage->imageSrcPath, static_cast<int16_t>(iw), static_cast<int16_t>(ih));
    add(block, marginLeft + (buildViewportWidth - iw) / 2, marginTop + (buildViewportHeight - ih) / 2);
    return !out.empty();
  }
  if (!section || section->pageCount <= 0) return false;
  const auto page = section->loadPage(section->currentPage);
  if (!page) return false;
  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageImage) continue;
    const auto& image = static_cast<const PageImage&>(*element);
    add(image.getImageBlock(), marginLeft + image.xPos, marginTop + image.yPos);
  }
  return !out.empty();
}

bool EpubReaderActivity::ensureSectionFontSizes(const Section& sec) {
  const uint8_t* pts = sec.fontPts();
  for (int i = 0; i < BookFontSizes::MAX_VECTOR_SIZES && pts[i] != 0; ++i) {
    if (!BookFontSizes::fontIdForPt(SETTINGS.getReaderFontId(), pts[i]) && !BookFontSizes::ensure(pts[i])) {
      LOG_ERR("ERS", "Chapter %d needs the reader font at %upt, which did not load", currentSpineIndex, pts[i]);
      return false;
    }
  }
  const EmbeddedFonts::Use* embedded = sec.embeddedFonts();
  for (int i = 0; i < EmbeddedFonts::MAX_SECTION_FONTS && embedded[i].family != 0; ++i) {
    if (EmbeddedFonts::ensure(embedded[i].family, embedded[i].pt) == 0) {
      LOG_ERR("ERS", "Chapter %d needs embedded font %08x at %upt, which did not load", currentSpineIndex,
              static_cast<unsigned>(embedded[i].family), embedded[i].pt);
      return false;
    }
  }
  return true;
}

bool EpubReaderActivity::pageHasViewableImage() {
  std::vector<ViewerImage> images;
  int hit = -1;
  return collectPageImages(images, -1, -1, hit);
}

bool EpubReaderActivity::openImageViewer(const int x, const int y) {
  std::vector<ViewerImage> images;
  int hit = -1;
  if (!collectPageImages(images, x, y, hit)) return false;
  if (x >= 0 && hit < 0) return false;
  auto viewer = makeUniqueNoThrow<ImageViewerActivity>(renderer, mappedInput, std::move(images), std::max(hit, 0));
  if (!viewer) {
    LOG_ERR("ERS", "OOM: ImageViewerActivity");
    return false;
  }
  pauseMarkerDwell();
  accumulateVisibleSegment();
  startActivityForResult(std::move(viewer), [this](const ActivityResult&) {
    // The viewer drew over the whole panel in its own orientation, gray planes included: redraw the
    // page with the cleanup waveform.
    pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
    onFramebufferInvalidated();
    requestUpdate();
  });
  return true;
}

namespace {
constexpr unsigned long kMarkDoubleTapMs = 350;
}  // namespace

bool EpubReaderActivity::lookupMarkAt(const int x, const int y, LookupMarks::Mark& out) {
  if (verticalSection) return verticalLookupMarkAt(x, y, out);
  if (!section || section->pageCount <= 0) return false;
  // Pages without a mark pay only this table walk, not the page load below.
  const PageMarks::PageKey key = currentPageMarkKey();
  const LookupMarks::Mark* hits[1] = {};
  if (LookupMarks::getInstance().collectForPage(key.chapterHash, key.pageNumber, key.markPageCount, hits, 1) == 0) {
    return false;
  }
  int marginTop, marginRight, marginBottom, marginLeft;
  renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
  marginTop += SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  marginLeft += SETTINGS.getReaderScreenMargin();
  const auto page = section->loadPage(section->currentPage);
  if (!page) return false;
  const LookupMarks::Mark* mark =
      PageMarks::lookupMarkAtPoint(renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, x, y,
                                   currentChapterHash(), section->currentPage + 1, section->estimatedTotalPages());
  if (!mark) return false;
  out = *mark;  // copied: reloadLookupMarks() rebuilds the table wholesale
  return true;
}

bool EpubReaderActivity::handleMarkDoubleTap() {
  // The replayed tap belongs to the page-turn and menu handlers below, not to this one.
  if (markTapReplayFrame_) {
    markTapReplayFrame_ = false;
    return false;
  }
  if (markTapPending_ && millis() - markTapMs_ >= kMarkDoubleTapMs) {
    markTapPending_ = false;
    markTapReplayFrame_ = true;
    mappedInput.replayTap(markTapX_, markTapY_);
    return false;
  }
  if (!SETTINGS.lookupUnderline || !SETTINGS.touchReaderControls || !mappedInput.hasTouch() || !hasPage()) {
    return false;
  }
  int x = 0;
  int y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return false;
  // A lost edge swipe is not a tap on the word: leave it to the page-turn filter, which a replay
  // would bypass.
  if (!markTapPending_ && mappedInput.wasBackEdgeBrush(x)) return false;
  LookupMarks::Mark mark{};
  const bool onMark = lookupMarkAt(x, y, mark);
  if (markTapPending_) {
    markTapPending_ = false;
    if (onMark && mark.wordHash == markTapWordHash_) {
      SdDebugLog::log("ERS", "mark double tap at (%d,%d)", x, y);
      // Word select decides what the word gets: a CJK word its gloss box, an other-language word
      // (or any word with the box off) its definition page.
      openWordSelect(/*framebufferContainsPage=*/true, x, y);
      return true;
    }
    // A second tap off the word: the first still does what it would have; this one is dropped.
    mappedInput.replayTap(markTapX_, markTapY_);
    markTapReplayFrame_ = true;
    return true;
  }
  if (!onMark) return false;
  markTapPending_ = true;
  markTapX_ = x;
  markTapY_ = y;
  markTapMs_ = millis();
  markTapWordHash_ = mark.wordHash;
  return true;
}

void EpubReaderActivity::openSelectionAt(const int x, const int y) {
  if (verticalSection) {
    // Columns: the card under the hold (for Delete), then select mode laid out for columns.
    pageActionX_ = x;
    pageActionY_ = y;
    pageActionWord_[0] = '\0';
    pageActionHasMark_ = verticalLookupMarkAt(x, y, pageActionMark_);
    openVerticalWordSelect(/*framebufferContainsPage=*/true, x, y, /*highlight=*/false, /*phrase=*/false,
                           /*select=*/true);
    return;
  }
  if (!section || section->pageCount <= 0) {
    openPageActionMenu(x, y);
    return;
  }
  pageActionX_ = x;
  pageActionY_ = y;
  pageActionHasMark_ = false;
  pageActionWord_[0] = '\0';
  {
    int marginTop, marginRight, marginBottom, marginLeft;
    renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
    marginTop += SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
    marginLeft += SETTINGS.getReaderScreenMargin();
    // Answer the hold at once: invert the held word and push just that rect while word select is
    // set up. Word select then draws its band over the same word on the same framebuffer.
    RenderLock lock;
    if (const auto page = section->loadPage(section->currentPage)) {
      PageMarks::WordHit hit;
      if (PageMarks::invertWordAtPoint(renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, x, y, hit)) {
        renderer.displayWindowRegion(hit.x, hit.y, hit.width, hit.height);
        SdDebugLog::log("ERS", "hold band=(%d,%d %dx%d) at (%d,%d) '%s' night=%d tracking=%d", hit.x, hit.y, hit.width,
                        hit.height, x, y, hit.text, renderer.isInverted() ? 1 : 0,
                        static_cast<int>(SETTINGS.getReaderCharacterSpacing()));
      }
      // As openPageActionMenu: ask about the centre of the inverted token, not the raw point.
      const int probeX = hit.width > 0 ? hit.x + hit.width / 2 : x;
      const int probeY = hit.height > 0 ? hit.y + hit.height / 2 : y;
      if (const LookupMarks::Mark* mark = PageMarks::lookupMarkAtPoint(
              renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, probeX, probeY, currentChapterHash(),
              section->currentPage + 1, section->estimatedTotalPages())) {
        pageActionMark_ = *mark;
        pageActionHasMark_ = true;
        snprintf(pageActionWord_, sizeof(pageActionWord_), "%s", hit.text);
      }
    }
  }
  openWordSelect(/*framebufferContainsPage=*/true, x, y, /*phrase=*/false, /*select=*/true);
}

void EpubReaderActivity::openPageActionMenu(const int x, const int y) {
  // Word-level actions for a board with no Confirm and no Back: a hold on the page names
  // the word, this names what to do with it. Look Up needs a prepared dictionary; Highlight
  // is always available, so the menu is never empty.
  const bool hasDict = Dictionary::exists(epub->getCachePath().c_str());
  // Parallel to `labels`, so a conditional row can never shift what an index means. The old
  // two-row form did the mapping with index arithmetic against `hasDict`; a third conditional
  // row makes that unreadable and one edit away from wrong.
  enum class Act : uint8_t { LookUp, LookUpPhrase, Highlight, DeleteCard };
  const char* labels[4];
  Act actions[4];
  int count = 0;
  const auto add = [&](const Act act, const char* label) {
    labels[count] = label;
    actions[count] = act;
    ++count;
  };
  if (hasDict) {
    add(Act::LookUp, tr(STR_LOOKUP_SHORT));
    add(Act::LookUpPhrase, tr(STR_LOOKUP_PHRASE));
  }
  add(Act::Highlight, tr(STR_ADD_HIGHLIGHT));
  if (count == 0) return;

  // Answer the hold before asking what to do with it: invert the word the finger landed on and
  // push just that rect, so the user sees which word they got while the dialog is still being
  // drawn. The point is resolved a second time by whichever screen the dialog opens (each takes
  // pageActionX_/Y_ and hit-tests the page it re-renders), so this is feedback only -- it holds
  // no state either screen depends on.
  char title[48];
  const char* titleText = tr(STR_SELECT);
  PageMarks::WordHit hit;
  pageActionHasMark_ = false;
  pageActionWord_[0] = '\0';
  if (section && section->pageCount > 0) {
    int marginTop, marginRight, marginBottom, marginLeft;
    renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
    marginTop += SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
    marginLeft += SETTINGS.getReaderScreenMargin();
    // One scope: the band lives in the framebuffer the render task also paints into, so the
    // page read, the band and its push have to happen without a repaint landing between them.
    // Closed before paintPageActionPopup(), which takes the same non-recursive lock.
    RenderLock lock;
    if (const auto page = section->loadPage(section->currentPage)) {
      if (PageMarks::invertWordAtPoint(renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, x, y, hit)) {
        renderer.displayWindowRegion(hit.x, hit.y, hit.width, hit.height);
      }
      // Ask about the CENTRE of the token just inverted rather than the raw finger point: the
      // tap boxes invertWordAtPoint resolves against are grown by the inter-word gap, so a point
      // in that gap picks a word while sitting outside its underline. The centre of the band the
      // user can see is unambiguously inside the span drawn for it.
      const int probeX = hit.width > 0 ? hit.x + hit.width / 2 : x;
      const int probeY = hit.height > 0 ? hit.y + hit.height / 2 : y;
      if (const LookupMarks::Mark* mark = PageMarks::lookupMarkAtPoint(
              renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, probeX, probeY, currentChapterHash(),
              section->currentPage + 1, section->estimatedTotalPages())) {
        pageActionMark_ = *mark;  // copied: reloadLookupMarks() rebuilds the table wholesale
        pageActionHasMark_ = true;
      }
    }
  }
  // Destructive row last, furthest from the one a finger aims at most -- the same ordering the
  // definition screen's footer chips follow.
  if (pageActionHasMark_) {
    snprintf(pageActionWord_, sizeof(pageActionWord_), "%s", hit.text);
    add(Act::DeleteCard, tr(STR_DELETE));
  }
  // The centred dialog covers the middle of the page, so a word there is hidden the moment it
  // appears -- naming it in the title keeps it readable. Book text, not UI text, like the quote
  // preview openHighlightSelect hands to HighlightActionActivity.
  if (hit.text[0] != '\0') {
    snprintf(title, sizeof(title), "\"%s\"", hit.text);
    titleText = title;
  }

  pageActionX_ = x;
  pageActionY_ = y;
  pageActionChose_ = false;
  // actions is 4 bytes, so the closure still fits std::function's inline buffer -- no allocation
  // on a path the heap is already tight on.
  const Act a0 = actions[0];
  const Act a1 = count > 1 ? actions[1] : Act::Highlight;
  const Act a2 = count > 2 ? actions[2] : Act::Highlight;
  const Act a3 = count > 3 ? actions[3] : Act::Highlight;
  pageActionPopup.show(titleText, labels, count, /*currentIndex=*/0, [this, a0, a1, a2, a3, count](const int idx) {
    pageActionChose_ = true;
    if (idx < 0 || idx >= count) return;
    const Act act = idx == 0 ? a0 : (idx == 1 ? a1 : (idx == 2 ? a2 : a3));
    // The popup is drawn over the page, so whatever this opens has to repaint it: the two
    // selection screens pass framebufferContainsPage = false and re-render from the Page
    // themselves, and the delete confirmation covers the dialog outright.
    switch (act) {
      case Act::LookUp:
        openWordSelect(/*framebufferContainsPage=*/false, pageActionX_, pageActionY_);
        break;
      case Act::LookUpPhrase:
        openWordSelect(/*framebufferContainsPage=*/false, pageActionX_, pageActionY_, /*phrase=*/true);
        break;
      case Act::Highlight:
        openHighlightSelect(pageActionX_, pageActionY_);
        break;
      case Act::DeleteCard:
        promptDeleteMarkedCard(!pageActionPopup.selectionWasHeld());
        break;
    }
  });
  pageActionPopup.enableHoldSelect();
  paintPageActionPopup();
}

void EpubReaderActivity::adoptSelectedCard(const SelectionActionResult& act) {
  // Word select found the card itself: it may be under another word than the one first held.
  if (!act.hasMark) return;
  pageActionMark_ = act.mark;
  pageActionHasMark_ = true;
  snprintf(pageActionWord_, sizeof(pageActionWord_), "%s", act.word);
}

bool EpubReaderActivity::resolveMarkedCard(const LookupMarks::Mark& mark, std::string& word, int& place) {
  if (!epub) return false;
  // The mark carries hashes, not text, and the hash is of the word the PAGE prints -- the card may
  // be filed under something else entirely (a "Did you mean?" suggestion). So the card's own key,
  // and which of its places this page is, are recovered by streaming the deck and re-deriving each
  // place's surface form exactly as reloadLookupMarks does, then matching the whole mark identity.
  // One pass over a small file, on a deliberate action; nothing is allocated per card.
  struct Ctx {
    const LookupMarks::Mark* mark;
    std::string found;
    std::string excerpt;
  } ctx{&mark, {}, {}};
  FlashcardDeck::forEachCardAnchor(
      epub->getCachePath(),
      [](void* raw, const char* word, int wordLen, const char* title, int titleLen, int page, int pageCount,
         const char* excerpt, int excerptLen) {
        auto* c = static_cast<Ctx*>(raw);
        if (page != c->mark->page || pageCount != c->mark->pageCount) return true;
        if (LookupMarks::hashChapter(title, titleLen > 0 ? static_cast<size_t>(titleLen) : 0) != c->mark->chapterHash) {
          return true;
        }
        int surfaceLen = 0;
        const char* surface = cardSurfaceForm(word, wordLen, excerpt, excerptLen, surfaceLen);
        uint16_t byteLen = 0;
        if (LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, surface, static_cast<size_t>(surfaceLen), &byteLen) !=
                c->mark->wordHash ||
            byteLen != c->mark->byteLen) {
          return true;
        }
        c->found.assign(word, static_cast<size_t>(wordLen));
        c->excerpt.assign(excerpt, static_cast<size_t>(excerptLen));
        return false;
      },
      &ctx);

  if (ctx.found.empty()) return false;

  // A card saved on other pages too loses only this page.
  const std::string cachePath = epub->getCachePath();
  place =
      FlashcardDeck::placeCount(cachePath, ctx.found) > 1
          ? FlashcardDeck::placeIndexOf(cachePath, ctx.found, ctx.excerpt.c_str(), static_cast<int>(ctx.excerpt.size()))
          : -1;
  word = std::move(ctx.found);
  return true;
}

const char* EpubReaderActivity::cardRemoveTitle(void* self, const LookupMarks::Mark* mark) {
  auto* reader = static_cast<EpubReaderActivity*>(self);
  if (!mark && !reader->pageActionHasMark_) return nullptr;
  std::string word;
  int place = -1;
  if (!reader->resolveMarkedCard(mark ? *mark : reader->pageActionMark_, word, place)) return nullptr;
  return place >= 0 ? tr(STR_REMOVE_PLACE_TITLE) : tr(STR_FLASHCARD_DELETE_TITLE);
}

void EpubReaderActivity::promptDeleteMarkedCard(const bool confirm) {
  if (!pageActionHasMark_ || !epub) {
    requestUpdate();
    return;
  }
  std::string found;
  int place = -1;
  if (!resolveMarkedCard(pageActionMark_, found, place)) {
    // The mark outlived its card (deleted from the flashcard list, or dropped by a sync while the
    // menu was up). Rebuild the table so the stale underline goes too.
    LOG_ERR("EPUB", "hold delete: no card behind the mark");
    reloadLookupMarks();
    requestUpdate();
    return;
  }
  if (!confirm) {
    deleteMarkedCard(found, place);
    return;
  }
  // Captured by value: the confirmation runs a frame or more later.
  const std::string word = found;
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word, place](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the page, card untouched
          return;
        }
        deleteMarkedCard(word, place);
      },
      renderer, mappedInput, place >= 0 ? tr(STR_REMOVE_PLACE_TITLE) : tr(STR_FLASHCARD_DELETE_TITLE), pageActionWord_);
}

void EpubReaderActivity::deleteMarkedCard(const std::string& word, const int place) {
  const std::string cachePath = epub->getCachePath();
  if (place >= 0) {
    FlashcardDeck::removePlace(cachePath, word, place);
    SdDebugLog::log("EPUB", "hold delete place %d: %s", place, word.c_str());
  } else {
    FlashcardDeck::remove(cachePath, word);
    // The re-count throttle keys on the word, not the card: without this a lookup of the
    // same word inside the window is suppressed against a card that no longer exists, and
    // the underline never comes back.
    FlashcardDeck::clearEnrollCooldown();
    SdDebugLog::log("EPUB", "hold delete: %s", word.c_str());
  }
  reloadLookupMarks();  // drops this underline
  requestUpdate();
}

void EpubReaderActivity::paintPageActionPopup() {
  RenderLock lock;
  pageActionPopup.render(renderer);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void EpubReaderActivity::openHighlightSelect(const int pointX, const int pointY, const bool afterDelete) {
  if (!finishVerticalBuildNow()) return;
  int pageCount = 0;
  {
    RenderLock lock(*this);
    if (verticalSection) {
      pageCount = verticalSection->isBuilding() ? 0 : verticalSection->pageCount;
    } else if (section) {
      pageCount = section->pageCount;
    }
  }
  if (pageCount <= 0) {
    requestUpdate();
    return;
  }

  const uint16_t spine = static_cast<uint16_t>(currentSpineIndex);

  // No existing highlight on this page. Entering that way is a request to make one; but
  // arriving here by deleting the last one means the page is now clear and the user is
  // done, so go back to reading rather than opening a selection they did not ask for.
  int quoteIndex;
  {
    RenderLock lock(*this);
    quoteIndex = markIndexOnCurrentPage(true);
  }
  if (quoteIndex < 0) {
    if (afterDelete) {
      requestUpdate();
      return;
    }
    launchHighlightWordSelect(pointX, pointY);
    return;
  }

  // The first quote belonging to this page (markIndexOnCurrentPage) and its full preview text.
  const auto& bms = BOOKMARKS.getBookmarks();
  uint16_t qStartWord = 0, qEndWord = 0;
  std::string quoteText;
  {
    const size_t i = static_cast<size_t>(quoteIndex);
    const auto& b = bms[i];
    qStartWord = b.startWord;
    qEndWord = b.endWord;
    if (!BOOKMARKS.readPreviewAt(i, quoteText) || quoteText.empty()) {
      quoteText = b.snippet;  // fall back to the resident teaser if .qtext is unavailable
    }
  }

  startActivityForResultNoThrow<HighlightActionActivity>(
      [this, spine, qStartWord, qEndWord, pointX, pointY](const ActivityResult& result) {
        ignoreBackUntilRelease = true;
        if (result.isCancelled) {
          requestUpdate();
          return;
        }
        const int action = std::get<MenuResult>(result.data).action;
        if (action == HighlightActionActivity::ACTION_DELETE) {
          BOOKMARKS.removeQuoteByRange(spine, qStartWord, qEndWord);
          // Offer whatever is still on the page. The scan below always takes the FIRST
          // quote anchored here, so re-entering walks them one at a time without tracking
          // an index that the erase would have invalidated anyway. Terminates on the
          // afterDelete branch above once the page is clear.
          openHighlightSelect(pointX, pointY, /*afterDelete=*/true);
        } else {
          // ACTION_ADD_NEW: existing highlight kept, start a fresh selection. The dialog
          // overwrote the page, so the long-pressed point no longer describes what is on
          // screen -- but it still describes the same word on the same page, and the child
          // resolves it against the page it re-renders itself.
          launchHighlightWordSelect(pointX, pointY);
        }
      },
      renderer, mappedInput, std::move(quoteText));
}

void EpubReaderActivity::launchHighlightWordSelect(const int pointX, const int pointY) {
  if (verticalSection) {
    openVerticalWordSelect(false, pointX, pointY, /*highlight=*/true);
    return;
  }
  auto pageForSelect = section ? section->loadPage(section->currentPage) : nullptr;
  if (!pageForSelect) {
    // A highlight carried onto this page keeps what the earlier pages selected.
    savePendingQuoteSoFar(section ? section->currentPage - 1 : pendingQuote_.startPage);
    requestUpdate();
    return;
  }

  int pageCount, currentPage;
  {
    RenderLock lock(*this);
    pageCount = section->estimatedTotalPages();  // as addBookmark: a partial's watermark is not the chapter
    currentPage = section->currentPage;
  }
  if (pageCount == 0) {
    savePendingQuoteSoFar(currentPage - 1);
    requestUpdate();
    return;
  }
  uint32_t visibleOffset = 0;
  if (const auto off = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) visibleOffset = *off;

  // Anchor captured at launch = the page being highlighted (same as addBookmark()).
  const uint16_t spine = static_cast<uint16_t>(currentSpineIndex);
  const float progress = static_cast<float>(currentPage) / static_cast<float>(pageCount);
  std::string chapterTitle;
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) chapterTitle = epub->getTocItem(tocIndex).title;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop +=
      SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  orientedMarginLeft += SETTINGS.getReaderScreenMargin();

  // Choose the marker band from this page's dwell BEFORE the dwell is consumed/reset below.
  const WordSelectNavigator::InitialMarker initialMarker = computeWordSelectMarker();
  pauseMarkerDwell();  // freeze the dwell across this word-select round-trip (excludes in-dict time)
  accumulateVisibleSegment();

  auto wordScan = newWordScan();
  if (wordScan) wordScan->initFromPage(*pageForSelect);

  // Launched from the menu: framebuffer holds the menu, not the page, so a full repaint
  // (framebufferContainsPage=false, reservedBottomHeight=0) and HighlightRange mode.
  // Nothrow — see openWordSelect(); same heap conditions, same untouched-on-failure argument.
  auto highlightSelect = makeUniqueNoThrow<DictionaryWordSelectActivity>(
      renderer, mappedInput, std::move(pageForSelect), orientedMarginLeft, orientedMarginTop, epub->getCachePath(), "",
      false, 0, DictionaryWordSelectActivity::Mode::HighlightRange, initialMarker, "", pointX, pointY);
  if (!highlightSelect) {
    LOG_ERR("EPUB", "OOM: DictionaryWordSelectActivity (highlight)");
    savePendingQuoteSoFar(currentPage - 1);
    requestUpdate();
    return;
  }
  highlightSelect->setPageMarkKey(currentPageMarkKey());
  highlightSelect->setContinuingHighlight(pendingQuote_.active);
  // Running past the last word turns the page only while a next page of the chapter can take it.
  highlightSelect->setHighlightCanContinue(
      currentPage + 1 < pageCount &&
      (!pendingQuote_.active ||
       (pendingQuote_.pagesAdded + 1 < MAX_HIGHLIGHT_EXTRA_PAGES && pendingQuote_.preview.size() < QUOTE_PREVIEW_MAX)));
  if (wordScan) {
    highlightSelect->setBookPath(epub->getPath());
    highlightSelect->setWordScan(std::move(wordScan), wordScanCachePath(), spine, static_cast<uint16_t>(currentPage));
  }
  HighlightAnchor at;
  at.spine = spine;
  at.progress = progress;
  at.pageCount = pageCount;
  at.currentPage = currentPage;
  at.chapterTitle = std::move(chapterTitle);
  at.visibleOffset = visibleOffset;
  startActivityForResult(std::move(highlightSelect),
                         [this, at](const ActivityResult& result) { onHighlightResult(result, at); });
}

void EpubReaderActivity::onHighlightResult(const ActivityResult& result, const HighlightAnchor& at) {
  const uint16_t spine = at.spine;
  const float progress = at.progress;
  const int pageCount = at.pageCount;
  const int currentPage = at.currentPage;
  const std::string& chapterTitle = at.chapterTitle;
  const uint32_t visibleOffset = at.visibleOffset;
  ignoreBackUntilRelease = true;
  if (result.isCancelled) {
    pendingQuote_ = PendingQuote{};
  } else if (const auto* cont = std::get_if<HighlightContinueResult>(&result.data)) {
    auto& q = pendingQuote_;
    const uint32_t pageTokens = static_cast<uint32_t>(std::max(0, cont->pageTokenCount));
    if (!q.active) {
      q.active = true;
      q.spine = spine;
      q.progress = progress;
      q.pageCount = pageCount;
      q.startPage = currentPage;
      q.startWord = static_cast<uint16_t>(std::max(0, cont->startWordIndex));
      q.visibleOffset = visibleOffset;
      q.tokensBefore = pageTokens > q.startWord ? pageTokens - q.startWord : 0;
      q.pagesAdded = 0;
      q.chapterTitle = chapterTitle;
      q.preview = cont->previewText;
    } else {
      q.tokensBefore += pageTokens;
      QuoteSpan::appendContinued(q.preview, cont->previewText);
      q.pagesAdded++;
    }
    // Within the chapter, the span resolver's reach (kSpanPages) and the text the sync anchors by.
    const bool canContinue = q.pagesAdded < MAX_HIGHLIGHT_EXTRA_PAGES && currentPage + 1 < pageCount &&
                             q.preview.size() < QUOTE_PREVIEW_MAX && q.tokensBefore > 0;
    if (canContinue) {
      highlightPageTurn_ = true;  // loop() turns the page and reopens highlight select
      return;
    }
    // Nowhere further to go: keep what is selected, ending at this page's last word.
    savePendingQuoteSoFar(currentPage);
  } else if (const auto* hr = std::get_if<HighlightRangeResult>(&result.data)) {
    if (applySelectHighlightEdits(*hr)) {
      requestUpdate();
      return;
    }
    if (pendingQuote_.active) {
      auto& q = pendingQuote_;
      QuoteSpan::appendContinued(q.preview, hr->previewText);
      savePendingQuote(QuoteSpan::crossPageEndWord(q.startWord, q.tokensBefore,
                                                   static_cast<uint16_t>(std::max(0, hr->endWordIndex))),
                       currentPage, false);
    } else {
      SdDebugLog::log("PGM", "save spine=%u page=%d/%d progress=%.4f sw=%d ew=%d \"%.63s\"", spine, currentPage + 1,
                      pageCount, progress, hr->startWordIndex, hr->endWordIndex, hr->previewText.c_str());
      QuoteToAdd q;
      q.spine = spine;
      q.progress = progress;
      q.startWord = static_cast<uint16_t>(std::max(0, hr->startWordIndex));
      q.endWord = static_cast<uint16_t>(std::max(0, hr->endWordIndex));
      q.pageCount = pageCount;
      q.chapterTitle = chapterTitle;
      q.preview = hr->previewText;
      q.page = currentPage;
      q.visibleOffset = visibleOffset;
      addQuoteNow(q);
    }
  }
  requestUpdate();
}

void EpubReaderActivity::addQuoteNow(const QuoteToAdd& q) {
  const auto addRes = BOOKMARKS.addQuote(q.spine, q.progress, q.startWord, q.endWord, q.pageCount,
                                         q.chapterTitle.empty() ? nullptr : q.chapterTitle.c_str(), q.preview.c_str(),
                                         q.page, q.visibleOffset);
  if (addRes == BookmarkStore::AddResult::Added) SessionTally::bump(SessionTally::get().highlights);
  if (addRes == BookmarkStore::AddResult::LimitReached) showMarkNotice(tr(STR_MARK_LIMIT));
}

bool EpubReaderActivity::applySelectHighlightEdits(const HighlightRangeResult& hr) {
  if (hr.editCount == 0) return hr.remove;
  if (hr.marksClock != BOOKMARKS.clock()) {
    // The store changed under word select (a sync): its indices no longer name those highlights.
    SdDebugLog::log("PGM", "select edits skipped: marks changed clock=%u now=%u", static_cast<unsigned>(hr.marksClock),
                    static_cast<unsigned>(BOOKMARKS.clock()));
    return hr.remove;
  }
  uint8_t marks[HighlightRangeResult::kMaxEdits];
  const int count = std::min<int>(hr.editCount, HighlightRangeResult::kMaxEdits);
  std::copy(hr.editMarks, hr.editMarks + count, marks);
  std::sort(marks, marks + count, std::greater<uint8_t>());  // the highest first keeps the rest valid
  int removed = 0;
  for (int i = 0; i < count; i++) {
    if (i > 0 && marks[i] == marks[i - 1]) continue;
    const auto& bms = BOOKMARKS.getBookmarks();
    if (marks[i] >= bms.size() || !bms[marks[i]].quote) continue;
    if (BOOKMARKS.removeBookmarkAt(marks[i])) removed++;
  }
  SdDebugLog::log("PGM", "select %s removed=%d of %d", hr.remove ? "remove" : "merge", removed, count);
  return hr.remove;
}

int EpubReaderActivity::collectPageHighlights(SelectPageHighlight* out, const int cap) const {
  if (!section || section->pageCount <= 0 || SETTINGS.quoteHighlightStyle == CrossPointSettings::QUOTE_STYLE_OFF) {
    return 0;
  }
  refreshBookmarkSpans();
  const int cur = section->currentPage;
  int n = 0;
  for (uint8_t i = 0; i < bookmarkSpanCount_ && n < cap; i++) {
    const BookmarkSpan& s = bookmarkSpans_[i];
    if (!s.quote || s.textless || cur < s.startPage || cur > s.endPage) continue;
    const bool endsHere = s.endPage == cur && s.endIndex != UINT16_MAX;
    SelectPageHighlight h;
    h.lo = s.startPage == cur ? s.startIndex : 0;
    h.hi = endsHere ? s.endIndex : UINT16_MAX;
    h.bmIndex = s.bmIndex;
    h.crossesPage = s.startPage != cur || !endsHere;
    out[n++] = h;
  }
  return n;
}

// Saves the highlight pendingQuote_ holds, ending at endWord (QuoteSpan::crossPageEndWord) on
// chapter page endPage, then clears it. `cutShort` says it stopped before the user ended it.
void EpubReaderActivity::savePendingQuote(const uint16_t endWord, const int endPage, const bool cutShort) {
  auto& q = pendingQuote_;
  if (!q.active) return;
  const float endProgress =
      q.pageCount > 0 ? static_cast<float>(endPage) / static_cast<float>(q.pageCount) : q.progress;
  SdDebugLog::log("PGM", "save cross-page spine=%u pages=%d..%d sw=%u ew=%u cut=%d \"%.63s\"", q.spine, q.startPage + 1,
                  endPage + 1, q.startWord, endWord, cutShort ? 1 : 0, q.preview.c_str());
  const auto addRes = BOOKMARKS.addQuote(q.spine, q.progress, q.startWord, endWord, q.pageCount,
                                         q.chapterTitle.empty() ? nullptr : q.chapterTitle.c_str(), q.preview.c_str(),
                                         q.startPage, q.visibleOffset, endProgress);
  if (addRes == BookmarkStore::AddResult::Added) SessionTally::bump(SessionTally::get().highlights);
  pendingQuote_ = PendingQuote{};
  const char* message = addRes == BookmarkStore::AddResult::LimitReached ? tr(STR_MARK_LIMIT)
                        : cutShort                                       ? tr(STR_HIGHLIGHT_ENDS_HERE)
                                                                         : nullptr;
  if (message) showMarkNotice(message);
}

void EpubReaderActivity::showMarkNotice(const char* message) {
  RenderLock lock(*this);
  GUI.drawPopup(renderer, message);  // refreshes internally (BaseTheme.cpp:803)
  activityManager.holdForReading(900);
}

void EpubReaderActivity::savePendingQuoteSoFar(const int endPage) {
  if (!pendingQuote_.active) return;
  const uint32_t covered = pendingQuote_.tokensBefore;
  savePendingQuote(QuoteSpan::crossPageEndWord(pendingQuote_.startWord, covered > 0 ? covered - 1 : 0, 0),
                   std::max(endPage, pendingQuote_.startPage), true);
}

int EpubReaderActivity::currentTocIndex() const {
  if (!epub) return 0;
  if (section) return std::max(0, section->getTocIndexForPage(section->currentPage));
  // Child screens may have released the section; its saved anchor map remains readable.
  Section cachedSection(epub, currentSpineIndex, renderer);
  return std::max(0, cachedSection.getTocIndexForPage(nextPageNumber));
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action) {
  auto progressChangeResultHandler = [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      const auto& sync = std::get<ProgressChangeResult>(result.data);
      int targetSpineIndex = sync.spineIndex;
      int targetPage = sync.page;
      const int activeTotalPages = hasPage() ? pageTotal() : 0;
      const bool cachedPageMatchesActiveSection = hasPage() && sync.totalPages > 0 &&
                                                  currentSpineIndex == sync.spineIndex && sync.page >= 0 &&
                                                  sync.page < sync.totalPages && activeTotalPages == sync.totalPages;

      if (!cachedPageMatchesActiveSection && sync.hasSavedProgress) {
        const int totalPages = pageTotal();
        CrossPointPosition fallback =
            ProgressMapper::toCrossPoint(epub, {sync.xpath, sync.percentage}, renderer, currentSpineIndex, totalPages);
        targetSpineIndex = fallback.spineIndex;
        targetPage = fallback.pageNumber;
      }

      // Any explicit selection supersedes the session-start resume/reflow anchor, including a
      // selection that resolves to the page already showing. One lock covers the whole decision:
      // RenderLock wraps a non-recursive mutex, so the branches must not take their own.
      pushJumpMark();
      RenderLock lock(*this);
      clearDeferredReposition();
      cardBackIndex_ = -1;

      if (currentSpineIndex != targetSpineIndex) {
        currentSpineIndex = targetSpineIndex;
        nextPageNumber = targetPage;
        resetSections();
      } else if (section && section->currentPage != targetPage) {
        const int clampedTargetPage = std::max(0, targetPage);
        section->currentPage = clampedTargetPage;
      } else if (verticalSection && verticalSection->currentPage != targetPage) {
        verticalSection->currentPage = std::max(0, targetPage);
      } else if (!hasPage()) {
        nextPageNumber = targetPage;
      }
    }
  };

  switch (action) {
    case EpubReaderMenuActivity::MenuAction::BOOKMARK_TOGGLE: {
      if (!hasPage() || pageTotal() == 0) break;
      int existing;
      {
        RenderLock lock(*this);  // the mark cache is the render task's; read it under its lock
        existing = markIndexOnCurrentPage(false);
      }
      if (existing >= 0) {
        // Remove: update only the status-bar strip so the image stays untouched.
        BOOKMARKS.removeBookmarkAt(static_cast<size_t>(existing));
        lightStatusBarRefresh();
      } else {
        // Add: same light-refresh path — tab appears without re-rendering the page.
        addBookmark(false, /*lightRefresh=*/true);
      }
      break;
    }
    case EpubReaderMenuActivity::MenuAction::SELECT_CHAPTER: {
      int tocIndex;
      {
        RenderLock lock(*this);  // the section is the render task's
        tocIndex = currentTocIndex();
      }
      startActivityForResultNoThrow<EpubReaderChapterSelectionActivity>(
          [this](const ActivityResult& result) {
            // Cancelled (Back / back gesture) steps one level back to the
            // reader menu rather than dropping to the reading surface.
            if (result.isCancelled) {
              openReaderMenu();
            } else {
              const auto chapterResult = std::get<ChapterResult>(result.data);

              if (chapterJumpLeavesPage(chapterResult.spineIndex, chapterResult.anchor)) pushJumpMark();
              RenderLock lock(*this);
              clearDeferredReposition();
              cardBackIndex_ = -1;
              currentSpineIndex = chapterResult.spineIndex;
              pendingAnchor = chapterResult.anchor;
              nextPageNumber = 0;
              resetSections();
            }
          },
          renderer, mappedInput, epub, tocIndex);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FOOTNOTES: {
      openFootnoteSelect(/*reopenMenuOnCancel=*/true);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_TO_PAGE: {
      openGoToPrintedPage();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_TO_PERCENT: {
      float bookProgress = 0.0f;
      if (epub && epub->getBookSize() > 0 && hasPage() && pageTotal() > 0) {
        const float chapterProgress = static_cast<float>(pageIndex()) / static_cast<float>(pageTotal());
        bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
      }
      const int initialPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));
      startActivityForResultNoThrow<EpubReaderPercentSelectionActivity>(
          [this](const ActivityResult& result) {
            // Cancelled steps back to the reader menu, not to the page.
            if (result.isCancelled) {
              openReaderMenu();
            } else {
              const int targetPercent = clampPercent(std::get<PercentResult>(result.data).percent);
              jumpToPercent(targetPercent);
            }
          },
          renderer, mappedInput, initialPercent);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DISPLAY_QR: {
      if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
        std::string fullText = section->getTextFromSectionFile();
        if (!fullText.empty()) {
          // QR display has no confirm path — its only exit is Back, so it
          // always steps back to the reader menu.
          startActivityForResultNoThrow<QrDisplayActivity>([this](const ActivityResult&) { openReaderMenu(); },
                                                           renderer, mappedInput, fullText);
          break;
        }
      }
      // If no text or page loading failed, just close menu
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TRANSLATE_PAGE: {
      translatePending_ = true;
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::VIEW_IMAGE: {
      viewImagePending_ = true;
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_HOME: {
      leaveReader([this] { onGoHome(); });
      return;
    }
    case EpubReaderMenuActivity::MenuAction::REPAGINATE: {
      // Drop this book's cached stylesheet and pagination and re-flow in place. Unlike
      // DELETE_CACHE the Epub object stays valid — book.bin, the cover and progress are all
      // untouched — so there is no need to leave the book: the position is remembered and
      // render() rebuilds the current chapter exactly as a settings change does.
      startActivityForResultNoThrow<ConfirmationActivity>(
          [this](const ActivityResult& confirmResult) {
            if (confirmResult.isCancelled) {
              return;
            }
            RenderLock lock(*this);
            if (!epub) {
              return;
            }
            // Preserve the reading position so applyDeferredReposition() can remap it onto the
            // new pagination; the page count itself may change, which is the whole point.
            rememberPositionForReflow();
            // Before the rebuild, never after: the section holds an open HalFile on
            // sections/<spine>.bin, and SdFat cannot remove a directory with a file open in it.
            resetSections();
            // The stylesheet goes too, not just the pagination. css_rules.cache is written once
            // and reused forever, so a book whose rules were dropped under low heap stays
            // unstyled through any number of pure re-paginations.
            if (!epub->rebuildCssCache()) {
              LOG_ERR("ERS", "CSS rebuild failed during re-pagination");
            }
            ignoreBackUntilRelease = true;
          },
          renderer, mappedInput, tr(STR_CONFIRM_REPAGINATE), "");
      return;
    }
    case EpubReaderMenuActivity::MenuAction::DELETE_CACHE: {
      startActivityForResultNoThrow<ConfirmationActivity>(
          [this](const ActivityResult& confirmResult) {
            if (confirmResult.isCancelled) {
              return;
            }
            {
              RenderLock lock(*this);
              if (epub && hasPage()) {
                uint16_t backupSpine = currentSpineIndex;
                uint16_t backupPage = pageIndex();
                uint16_t backupPageCount = section ? section->pageCount : verticalSection->pageCount;
                resetSections();
                epub->clearCache();
                epub->setupCacheDir();
                if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
                  LOG_ERR("ERS", "Failed to save progress before cache clear");
                }
              }
            }
            onGoHome();
          },
          renderer, mappedInput, tr(STR_CONFIRM_DELETE_CACHE), "");
      return;
    }
    case EpubReaderMenuActivity::MenuAction::SCREENSHOT: {
      {
        RenderLock lock(*this);
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::SYNC: {
      if (KOREADER_STORE.hasCredentials()) {
        // Let the user pick what to sync (everything, or one feature). On a real
        // choice, launch the matching scope; on Back, do nothing.
        startActivityForResultNoThrow<SyncScopeSelectionActivity>(
            [this](const ActivityResult& result) {
              if (result.isCancelled) {
                // The picker closes on the Back PRESS, so its release lands here: swallow it,
                // or the reader reads it as a short Back and goes Home.
                ignoreBackUntilRelease = true;
                return;
              }
              if (const auto* scopeResult = std::get_if<SyncScopeResult>(&result.data)) {
                launchKoSync(/*sleepWhenDone=*/false, scopeResult->scope);
              }
            },
            renderer, mappedInput);
      }
      break;
    }
    case EpubReaderMenuActivity::MenuAction::LOOKUP: {
      // Menu activity rendered over the page; the framebuffer no longer
      // matches what DictionaryWordSelectActivity expects.
      openWordSelect(/*framebufferContainsPage=*/false);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::ADD_HIGHLIGHT: {
      openHighlightSelect();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::LOOKUP_HISTORY: {
      auto history = makeUniqueNoThrow<LookedUpWordsActivity>(renderer, mappedInput, epub->getCachePath());
      if (!history) {
        LOG_ERR("EPUB", "OOM: LookedUpWordsActivity");
        openReaderMenu();
        break;
      }
      startActivityForResult(std::move(history), [this](const ActivityResult&) {
        ignoreBackUntilRelease = true;
        requestUpdate();
      });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DICT_NOTES: {
      // Notes belong to the dictionary, not to this book, so the list is opened for whichever
      // dictionary a lookup would resolve through right now -- the book override included.
      const std::string dictPath = Dictionary::activeDictPath(epub->getCachePath().c_str());
      // The cache path travels too: a definition opened from a note then has the same flashcard
      // offers and chained back-navigation it would have if opened from the page.
      auto notes = makeUniqueNoThrow<DictNotesActivity>(renderer, mappedInput, DictUtils::dictHashOfPath(dictPath),
                                                        DictUtils::dictDisplayName(dictPath), epub->getCachePath());
      if (!notes) {
        LOG_ERR("EPUB", "OOM: DictNotesActivity");
        openReaderMenu();
        break;
      }
      startActivityForResult(std::move(notes), [this](const ActivityResult&) {
        ignoreBackUntilRelease = true;
        requestUpdate();
      });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::REVIEW_FLASHCARDS: {
      auto review = makeUniqueNoThrow<FlashcardReviewActivity>(renderer, mappedInput, epub->getCachePath());
      if (!review) {
        LOG_ERR("EPUB", "OOM: FlashcardReviewActivity");
        openReaderMenu();
        break;
      }
      startActivityForResult(std::move(review), [this](const ActivityResult&) {
        ignoreBackUntilRelease = true;
        requestUpdate();
      });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FLASHCARDS_LIST:
      if (!openFlashcardList(-1, {})) openReaderMenu();
      break;
    case EpubReaderMenuActivity::MenuAction::SET_BOOK_DICTIONARY: {
      // Its Prepare screen writes the same index files (and may re-extract the .idx the build
      // reads), so the background build stops here; on return it re-checks the chosen dictionary.
      dictIndexBuilder_.reset();
      dictIndexQueue_.clear();
      dictIndexChecked_ = false;
      auto dictSelect = makeUniqueNoThrow<DictionarySelectActivity>(renderer, mappedInput, epub->getCachePath());
      if (!dictSelect) {
        LOG_ERR("EPUB", "OOM: DictionarySelectActivity");
        openReaderMenu();
        break;
      }
      startActivityForResult(std::move(dictSelect), [this](const ActivityResult&) { openReaderMenu(); });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::READER_OPTIONS: {
      auto options = makeUniqueNoThrow<ReaderOptionsActivity>(
          renderer, mappedInput, epub->getCachePath(), SETTINGS.getReaderOverride(),
          /*epubRows=*/true,
          // Seed the preview with the page the reader is on, so the user
          // previews font/size/margin changes against their own text.
          section ? section->getTextFromSectionFile() : std::string(), epub->getLanguage(), epub->pageProgressionRtl());
      if (!options) {
        LOG_ERR("EPUB", "OOM: ReaderOptionsActivity");
        openReaderMenu();
        break;
      }
      startActivityForResult(std::move(options), [this](const ActivityResult&) {
        // Re-layout: the per-book settings may have changed, so discard the
        // cached section and let render() rebuild it with the new parameters.
        RenderLock lock(*this);
        // Preserve current reading position so applyDeferredReposition() can
        // remap it onto the new pagination after reflow -- without this the
        // rebuild lands on a stale nextPageNumber and jumps the reader back.
        rememberPositionForReflow();
        // Book Language / Furigana / Vertical Text are written to cjk.bin by the options screen.
        const uint8_t languageBefore = cjkPrefs.languageOverride;
        loadLanguageChoice();
        refreshBookScript();
        // Vertical caches bake in the language's punctuation and are keyed by font and viewport
        // only, so a re-tagged book must lay out afresh.
        if (cjkPrefs.languageOverride != languageBefore) {
          Storage.removeDir((epub->getCachePath() + "/vsections").c_str());
        }
        // Reload any SD-card font at the new (override) size first; the
        // size-encoded font ID then forces the section cache to rebuild.
        sdFontSystem.ensureLoaded(renderer);
#if CROSSPOINT_VECTOR_FONTS
        bookFontSystem.sync(epub, renderer);
#endif
        resetSections();
        // The options screen exits on a Back press; swallow the matching
        // release so it doesn't bubble up to the reader's onGoHome().
        ignoreBackUntilRelease = true;
      });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::VIEW_BOOKMARKS: {
      startActivityForResultNoThrow<EpubReaderBookmarksActivity>(
          [this](const ActivityResult& result) {
            // The bookmark list is a full-screen activity. On return the reader repaints via
            // the normal FAST_REFRESH cadence, which can't clear the full-screen list image —
            // it ghosts through ("frozen list"). Force the next text-page paint onto the
            // HALF_REFRESH ghost-cleanup path so the list is wiped cleanly. (Image/grayscale
            // pages take their own refresh path and are unaffected.)
            pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
            if (!result.isCancelled) {
              const auto& bm = std::get<BookmarkResult>(result.data);

              {
                // Reopening a "return here" mark (made before jump marks existed) consumes it:
                // the one-shot aid for getting back has done its job (no-op for a normal bookmark).
                BOOKMARKS.removeReturnMarkAt(bm.spineIndex, bm.paragraphIndex, bm.progress);
                pushJumpMark();
                RenderLock lock(*this);
                cardBackIndex_ = -1;
                currentSpineIndex = bm.spineIndex;
                pendingSpineProgress = bm.progress;
                pendingPercentJump = true;
                // Prefer the recorded paragraph over the progress fraction so the jump
                // survives a re-layout; the fraction stays as the fallback. An exact
                // character offset, when one was recorded, beats both.
                pendingParagraphAnchor = bm.paragraphIndex;
                pendingVisibleOffset = bm.visibleTextOffset;
                pendingImageIndex_ = bm.imageIndex;
                pendingSeekSnippet_ = bm.snippet;
                pendingSeekQuote_ = bm.quote;
                resetSections();
              }
            }
          },
          renderer, mappedInput, epub->getPath());
      break;
    }
    case EpubReaderMenuActivity::MenuAction::BOOK_STATS: {
      float bookProgress = 0.0f;
      if (epub && epub->getBookSize() > 0 && hasPage() && pageTotal() > 0) {
        const float chapterProgress = static_cast<float>(pageIndex()) / static_cast<float>(pageTotal());
        bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
      }
      const int progressPercent = clampPercent(static_cast<int>(bookProgress + 0.5f));
      BookStatsActivity::SessionContext session;
      // Mirror commitReadingTime's effectiveSecs: subtract idle-page excess so "This session"
      // matches what gets persisted. The current page's dwell is accumulated in
      // currentPageVisibleMs but not yet committed to sessionIdleExcessSecs (that happens when
      // the page is left), so apply the cap to it live here. openReaderMenu() already folded the
      // open segment into currentPageVisibleMs (pageShownAtMs is 0 here); the pageShownAtMs term
      // is defensive for any other caller.
      const uint32_t sessionSecs =
          sessionStartMs > 0 ? static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL) : 0UL;
      const unsigned long liveDwellMs = currentPageVisibleMs + (pageShownAtMs > 0 ? millis() - pageShownAtMs : 0UL);
      const uint32_t reducible = sessionIdleExcessSecs + computeIdleExcessSecs(liveDwellMs);
      session.elapsedSecs = sessionSecs > reducible ? sessionSecs - reducible : 0UL;
      // TEMPORARY (idle-page-cap report, X4 Pro): every input the "This session" line is derived
      // from, so a device run says which assumption is wrong -- the cap index not reaching the
      // reader, the page dwell being reset before it can exceed the threshold, or neither.
      // Needs SD Card Logging on; strip once the report is settled.
      LOG_INF("STAT", "book-stats capIdx=%u sess=%us dwell=%ums shown=%d banked=%us red=%us line=%us",
              (unsigned)SETTINGS.pageIdleCapSeconds, (unsigned)sessionSecs, (unsigned)liveDwellMs,
              pageShownAtMs > 0 ? 1 : 0, (unsigned)sessionIdleExcessSecs, (unsigned)reducible,
              (unsigned)session.elapsedSecs);
      SdDebugLog::log("STAT",
                      "book-stats capIdx=%u capSecs=%u sess=%us dwell=%ums shown=%d banked=%us red=%us line=%us",
                      static_cast<unsigned>(SETTINGS.pageIdleCapSeconds),
                      static_cast<unsigned>(SETTINGS.pageIdleCapSeconds < 5
                                                ? CrossPointSettings::PAGE_IDLE_CAP_SECONDS[SETTINGS.pageIdleCapSeconds]
                                                : 0),
                      static_cast<unsigned>(sessionSecs), static_cast<unsigned>(liveDwellMs), pageShownAtMs > 0 ? 1 : 0,
                      static_cast<unsigned>(sessionIdleExcessSecs), static_cast<unsigned>(reducible),
                      static_cast<unsigned>(session.elapsedSecs));
      // Live reading pace (avg real reading seconds per forward page) from the in-progress stats,
      // shown on the Book Stats summary. Fresher than the on-disk copy the activity reloads.
      session.pacePerPageSecs = readingStats.avgSecondsPerForwardPage;
      startActivityForResultNoThrow<BookStatsActivity>(
          [this](const ActivityResult&) {
            ignoreBackUntilRelease = true;
            requestUpdate();
          },
          renderer, mappedInput, bookDisplayTitle(epub->getPath(), epub->getTitle()), epub->getCachePath(),
          progressPercent, session);
      break;
    }
  }
}

bool EpubReaderActivity::launchKOReaderSync() {
  if (!KOREADER_STORE.hasCredentials()) return false;  // no-op: nothing to launch

  const int currentPage = pageIndex();
  const int totalPages = pageTotal();

  // Pre-compute local KO position and chapter name while Epub is still in RAM. The XPath
  // resolution itself is deferred to the release block below, where the section is already
  // gone and the framebuffer can be lent to it.
  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos;
  const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
  std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
  const std::string savedEpubPath = epub->getPath();

  // Persist current position so the reader resumes at the right page on return.
  // goToReader() depends on this file, so abort the sync if the write fails.
  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;  // acted: surfaced a save error to the user
  }

  // Release Epub and Section to free ~65KB RAM for the TLS handshake.
  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    RenderLock lock(*this);
    if (hasPage()) {
      nextPageNumber = pageIndex();
    }
    resetSections();
    // Resolving the upload XPath streams and inflates the spine item; with the section
    // already freed, lend it the framebuffer too (upstream #3412). No rendering may run
    // while the loan is held.
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
    }
    // onExit can no longer save the back-stack once epub is gone.
    if (jumpMarkCount_ > 0) saveLinkStack();
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  // Nothrow, and home is the only honest fallback: the epub was released just above, so there
  // is no reader left to return to if this allocation fails.
  auto sync = makeUniqueNoThrow<KOReaderSyncActivity>(renderer, mappedInput, savedEpubPath, localPos,
                                                      std::move(localKoPos), std::move(localChapterName));
  if (!sync) {
    LOG_ERR("KOSync", "OOM: KOReaderSyncActivity; returning home");
    activityManager.goHome();
    return true;
  }
  activityManager.replaceActivity(std::move(sync));
  return true;  // acted: launched the sync activity
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  // No-op if the selected orientation matches the book's current orientation.
  if (APP_STATE.activeOrientation == orientation) {
    return;
  }

  // Preserve current reading position so we can restore after reflow.
  {
    RenderLock lock(*this);
    rememberPositionForReflow();

    // Persist per-book so this book keeps the new orientation on next launch.
    // The global default (SETTINGS.orientation) is intentionally left untouched.
    APP_STATE.activeOrientation = orientation;
    saveOrientation();

    // Update renderer orientation to match the new logical coordinate system.
    ReaderUtils::applyOrientation(renderer, APP_STATE.activeOrientation);

    // Reset section to force re-layout in the new orientation.
    resetSections();
  }
}

void EpubReaderActivity::saveOrientation() const {
  HalFile f;
  if (Storage.openFileForWrite("ERS", epub->getCachePath() + "/orientation.bin", f)) {
    const uint8_t data[2] = {ORIENTATION_FILE_VERSION, APP_STATE.activeOrientation};
    f.write(data, 2);
  } else {
    LOG_ERR("ERS", "Failed to save per-book orientation");
  }
}

void EpubReaderActivity::toggleAutoPageTurn(const uint8_t selectedPageTurnOption) {
  if (selectedPageTurnOption == 0 || selectedPageTurnOption >= std::size(PAGE_TURN_RATES)) {
    automaticPageTurnActive = false;
    return;
  }

  lastPageTurnTime = millis();
  // calculates page turn duration by dividing by number of pages
  pageTurnDuration = (1UL * 60 * 1000) / PAGE_TURN_RATES[selectedPageTurnOption];
  automaticPageTurnActive = true;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  // resets cached section so that space is reserved for auto page turn indicator when None or progress bar only
  if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
    // Preserve current reading position so we can restore after reflow.
    RenderLock lock(*this);
    rememberPositionForReflow();
    resetSections();
  }
}

WordSelectNavigator::InitialMarker EpubReaderActivity::computeWordSelectMarker() const {
  using Marker = WordSelectNavigator::InitialMarker;
  // Auto page-turn drives dwell on a timer, not reading; the setting being off keeps the
  // legacy centred marker. A fresh/unknown page (pageShownAtMs == 0) has no meaningful dwell.
  if (!SETTINGS.dictMarkerDwellEnabled || automaticPageTurnActive) return Marker::Middle;
  if (markerDwellStartMs == 0) return Marker::Top;
  const uint32_t dwellSecs = static_cast<uint32_t>((millis() - markerDwellStartMs) / 1000UL);
  // Idle guard: when the idle-page cap is enabled, a dwell beyond the selected cap is treated
  // as idle/AFK rather than reading, so the marker falls back to the neutral middle band instead
  // of drifting to the bottom. Cap = Off disables the guard (raw dwell, legacy bands).
  const uint8_t capIdx = SETTINGS.pageIdleCapSeconds;
  constexpr size_t kCapCount = sizeof(CrossPointSettings::PAGE_IDLE_CAP_SECONDS) / sizeof(uint16_t);
  if (capIdx != 0 && capIdx < kCapCount && dwellSecs > CrossPointSettings::PAGE_IDLE_CAP_SECONDS[capIdx]) {
    return Marker::Middle;
  }
  constexpr size_t kT1Count = sizeof(CrossPointSettings::DICT_MARKER_T1_SECONDS) / sizeof(uint16_t);
  constexpr size_t kT2Count = sizeof(CrossPointSettings::DICT_MARKER_T2_SECONDS) / sizeof(uint16_t);
  const uint8_t t1Idx = SETTINGS.dictMarkerT1Idx < kT1Count ? SETTINGS.dictMarkerT1Idx : 0;
  const uint8_t t2Idx = SETTINGS.dictMarkerT2Idx < kT2Count ? SETTINGS.dictMarkerT2Idx : 0;
  const uint32_t t1 = CrossPointSettings::DICT_MARKER_T1_SECONDS[t1Idx];
  // Guard against a user setting T2 < T1, which would otherwise erase the middle band.
  const uint32_t t2 = std::max<uint32_t>(t1, CrossPointSettings::DICT_MARKER_T2_SECONDS[t2Idx]);
  if (dwellSecs <= t1) return Marker::Top;
  if (dwellSecs <= t2) return Marker::Middle;
  return Marker::Bottom;
}

void EpubReaderActivity::pauseMarkerDwell() {
  // Stash reading ms accrued on this page so the return render can resume from it, excluding the
  // word-select time. A fresh/unknown page (anchor 0) stashes 0 so it resumes from zero.
  markerDwellPausedElapsedMs = (markerDwellStartMs != 0) ? (millis() - markerDwellStartMs) : 0UL;
  preserveMarkerDwell_ = true;
}

uint32_t EpubReaderActivity::computeIdleExcessSecs(unsigned long dwellMs) const {
  const uint8_t idx = SETTINGS.pageIdleCapSeconds;
  if (idx == 0) return 0;  // Off — full wall-clock, no idle cap.
  constexpr size_t kCount = sizeof(CrossPointSettings::PAGE_IDLE_CAP_SECONDS) / sizeof(uint16_t);
  if (idx >= kCount) return 0;  // out of range (shouldn't happen) — treat as Off.
  const uint32_t capSecs = CrossPointSettings::PAGE_IDLE_CAP_SECONDS[idx];
  const uint32_t dwellSecs = static_cast<uint32_t>(dwellMs / 1000UL);
  // Only pages held past the idle threshold are capped; cap <= threshold so this can't
  // underflow.
  if (dwellSecs > CrossPointSettings::PAGE_IDLE_THRESHOLD_SECONDS) {
    return dwellSecs - capSecs;
  }
  return 0;
}

void EpubReaderActivity::accountIdleExcess(unsigned long dwellMs) {
  sessionIdleExcessSecs += computeIdleExcessSecs(dwellMs);
}

void EpubReaderActivity::accumulateVisibleSegment() {
  if (pageShownAtMs > 0) {
    currentPageVisibleMs += millis() - pageShownAtMs;
    pageShownAtMs = 0UL;
  }
}

void EpubReaderActivity::pageTurn(bool isForwardTurn) {
  // An inline flashcard review takes the forward press INSTEAD of the turn: the reader returns to
  // the page it was already showing, and continuing is a second, deliberate press. Ahead of
  // clearDeferredReposition() because no turn happens on this path -- the resume/reflow anchor is
  // still valid and must not be dropped.
  if (isForwardTurn && maybeStartInlineReview()) return;

  // A page turn is authoritative: it must not be undone by a resume/reflow anchor captured at
  // session start once the incremental build completes. Safe to lock here — every caller bails
  // out on RenderLock::peek() before reaching this point, so the lock is never already held.
  {
    RenderLock lock(*this);
    clearDeferredReposition();
  }
  bool moved = true;
  if (isForwardTurn) {
    // Fold the final visible segment into the page's accumulated reading time (sub-activity
    // time is already excluded). The idle cap is applied to this total by the new-page render
    // branch (renderCurrentPage). The pace sample also uses the total, not just the last
    // segment, so a page interrupted by the menu/dictionary still reflects all the real reading
    // done on it (excluding the sub-activity time), and the outlier rejection still applies.
    if (pageShownAtMs > 0) {
      currentPageVisibleMs += millis() - pageShownAtMs;
      pageShownAtMs = 0UL;
    }
    constexpr unsigned long MIN_DWELL_MS = 2000UL;
    if (currentPageVisibleMs >= MIN_DWELL_MS) {
      const uint32_t dwellSecs = static_cast<uint32_t>(currentPageVisibleMs / 1000UL);
      // Outlier rejection, but two guards against the old feedback trap where a single fast
      // page-flip seeded a tiny average that then rejected every real reading sample:
      //   (1) Warm-up: accept the first PACE_WARMUP_SAMPLES unconditionally so the average forms
      //       from real reading before any gating.
      //   (2) Loosened, floored gate: accept up to max(4*avg, idle threshold) instead of 2*avg.
      //       Genuinely-idle long pages are already handled by the idle-page cap, so the pace
      //       gate can be generous without re-admitting AFK pages.
      constexpr uint16_t PACE_WARMUP_SAMPLES = 5;
      const uint32_t avg = readingStats.avgSecondsPerForwardPage;
      const uint32_t acceptLimit = std::max<uint32_t>(4U * avg, CrossPointSettings::PAGE_IDLE_THRESHOLD_SECONDS);
      if (avg == 0 || readingStats.paceSampleCount < PACE_WARMUP_SAMPLES || dwellSecs <= acceptLimit) {
        readingStats.recordForwardPageRead(dwellSecs);
      }
    }

    // Advance within the section while there are (or may still be) more pages: either a built
    // page ahead, or the section is still building (windowed), in which case more pages exist
    // beyond the current watermark and render()'s ensure-built pump will lay them out. Only when
    // the section is fully built AND we're on its last page do we move to the next spine -- using
    // the live pageCount alone would mistake the build watermark for the end of a giant spine.
    if (verticalSection) {
      // Mid-build, pages past the count are laid out by render() as it reaches them.
      if (verticalSection->currentPage < verticalSection->pageCount - 1 || verticalSection->isBuilding()) {
        RenderLock lock(*this);
        verticalSection->currentPage++;
      } else {
        RenderLock lock(*this);
        nextPageNumber = 0;
        currentSpineIndex++;
        resetSections();
      }
    } else if (section->currentPage < section->pageCount - 1 || section->isBuilding()) {
      section->currentPage++;
    } else {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        currentSpineIndex++;
        resetSections();
      }
    }
  } else {
    if (verticalSection && verticalSection->currentPage > 0) {
      RenderLock lock(*this);
      verticalSection->currentPage--;
    } else if (section && section->currentPage > 0) {
      section->currentPage--;
    } else if (currentSpineIndex > 0) {
      // We don't want to delete the section mid-render, so grab the semaphore
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        currentSpineIndex--;
        resetSections();
      }
    } else {
      moved = false;
    }
  }
  notePageTurn(isForwardTurn, moved);
  lastPageTurnTime = millis();
  requestUpdate();
}

int EpubReaderActivity::currentPageIndexForQueue() const {
  if (verticalSection) return verticalSection->currentPage;
  return section ? section->currentPage : -1;
}

int EpubReaderActivity::skipQueuedPages(const bool forward, int count) {
  RenderLock lock(*this);
  int skipped = 0;
  // Built pages only. The run's last turn is pageTurn()'s, with its chapter edge, reading stats
  // and inline review. The pages skipped here were never shown.
  while (count-- > 0) {
    int& page = verticalSection ? verticalSection->currentPage : section->currentPage;
    const int pageCount = verticalSection ? verticalSection->pageCount : section->pageCount;
    if (forward ? page + 1 >= pageCount : page <= 0) break;
    page += forward ? 1 : -1;
    ++skipped;
  }
  if (skipped) readerSession.noteTurn(forward, true);
  return skipped;
}

void EpubReaderActivity::notePageTurn(const bool forward, const bool succeeded) {
  RenderLock lock(*this);
  readerSession.noteTurn(forward, succeeded);
  if (succeeded && forward && summaryPages_ < UINT16_MAX) ++summaryPages_;
  const int backPages = SETTINGS.jumpBackPages;
  if (succeeded && jumpMarkCount_ > 0 && (jumpBackArmed_ || returnedToMark_) && ++turnsSinceLink_ >= backPages) {
    SdDebugLog::log("ERS", "link-back settled after %d turns (marks=%d returned=%d)", turnsSinceLink_, jumpMarkCount_,
                    returnedToMark_ ? 1 : 0);
    // Read on from a mark gone back to: the other marks have served. After a plain jump
    // they stay on the toolbar; only Back stops returning.
    if (returnedToMark_) jumpMarkCount_ = 0;
    jumpBackArmed_ = false;
    returnedToMark_ = false;
  }
  if (succeeded && cardBackIndex_ >= 0 && ++turnsSinceCard_ >= backPages) cardBackIndex_ = -1;
}

void EpubReaderActivity::prepareForSleep() { flushReaderSession(); }

void EpubReaderActivity::flushReaderSession() {
  if (!epub || pluginDocument || !readerSession.isEmitWorthy() ||
      !pluginevents::anySubscriber(pluginevents::Event::ReaderSession)) {
    readerSession.reset();
    return;
  }

  const std::string& bookPath = epub->getPath();
  const std::string document = KOReaderDocumentId::calculate(bookPath);
  const bool validDocument =
      document.size() == 32 && std::all_of(document.begin(), document.end(), [](const unsigned char c) {
        return std::isdigit(c) || (c >= 'a' && c <= 'f');
      });
  if (validDocument) {
    char startTime[24];
    char endTime[24];
    char duration[16];
    char startProgress[8];
    char endProgress[8];
    snprintf(startTime, sizeof(startTime), "%lld", static_cast<long long>(readerSession.startTime()));
    snprintf(endTime, sizeof(endTime), "%lld", static_cast<long long>(readerSession.endTime()));
    snprintf(duration, sizeof(duration), "%lu", static_cast<unsigned long>(readerSession.durationSeconds()));
    snprintf(startProgress, sizeof(startProgress), "%u", readerSession.startProgressBp());
    snprintf(endProgress, sizeof(endProgress), "%u", readerSession.endProgressBp());
    const pluginevents::Var vars[] = {{"book", bookPath.c_str()},       {"document", document.c_str()},
                                      {"start_time", startTime},        {"end_time", endTime},
                                      {"duration_seconds", duration},   {"start_progress_bp", startProgress},
                                      {"end_progress_bp", endProgress}, {"progress_scale", "10000"}};
    pluginevents::emit(pluginevents::Event::ReaderSession, vars, 8);
  }
  readerSession.reset();
}

int EpubReaderActivity::getProgressBasisPoints() const {
  if (epub && currentSpineIndex >= epub->getSpineItemsCount()) return 10000;
  const int fallback = getScreenshotInfo().progressPercent * 100;
  if (!epub || !hasPage() || epub->getBookSize() == 0) return fallback;
  const int totalPages = pageTotal();
  if (totalPages <= 0) return fallback;
  const float chapterProgress = static_cast<float>(pageIndex()) / static_cast<float>(totalPages);
  const int basisPoints =
      static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 10000.0f + 0.5f);
  return std::clamp(basisPoints, 0, 10000);
}

// TODO: Failure handling
void EpubReaderActivity::commitOpenBook() {
  if (!epub || pluginDocument || !openBookRecord.shouldCommit()) return;
  APP_STATE.openEpubPath = epub->getPath();
  APP_STATE.saveToFile();
  RECENT_BOOKS.addBook(epub->getPath(), bookDisplayTitle(epub->getPath(), epub->getTitle()), epub->getAuthor(),
                       epub->getThumbBmpPath());
  const pluginevents::Var openVars[] = {{"book", epub->getPath().c_str()}};
  pluginevents::emit(pluginevents::Event::ReaderOpen, openVars, 1);
}

// A started build runs to the end of the chapter, one bounded step per idle loop frame, so the
// parser and its page LUT are freed soon. Not in a spine whose background build failed.
bool EpubReaderActivity::backgroundBuildWanted() const {
  return section && section->isBuilding() && currentSpineIndex != backgroundBuildFailedSpine;
}

void EpubReaderActivity::render(RenderLock&& lock) {
  if (!epub) {
    return;
  }

  // A control-center rotation is latched and loop() is about to reflow for it: painting
  // the page in the orientation being left would only put a frame on the panel that the
  // rotation immediately replaces. loop() requests its own update once applied.
  if (pendingOrientationAdopt != CrossPointState::NO_ORIENTATION_REQUEST) {
    return;
  }
  // The gloss box ran off the page and loop() is about to turn it: repainting this page (the
  // return from word select asks for one) would flash it without the box, a frame that reads as
  // the next page. The turn's own frame is pushed by word select, box and all.
  if (glossPageTurn_.load() != 0) {
    return;
  }

  // No indexing popup carried over from a previous pass, except the one a setting change already
  // put on screen (showRelayoutPopup); the build sites below re-arm it as needed.
  indexingPopupRect_ = relayoutPopupRect_;
  relayoutPopupRect_ = Rect{};
  lastIndexingPct_ = -1;
  // Drop the previous page's tap targets up front: every return path below leaves the screen
  // showing something other than that page, and a stale rect would route a tap to a link the
  // reader can no longer see.
  currentPageLinks.clear();

  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  // A section build failure (e.g. an invalid/corrupt EPUB that fails XML parsing) leaves the
  // "Indexing" popup on screen with no way forward. Surface an explicit error instead of hanging.
  // clearScreen first so the error popup doesn't overlay the stale "Indexing" popup.
  const auto showBuildError = [this](const Section::BuildFailure& bf = Section::BuildFailure{}) {
    renderer.clearScreen();
    // Hints, not just the popup: this screen is a dead end otherwise, and the book it was
    // reached from is exactly the one that must not be reopened on the next wake.
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    // Out of heap with no page laid out yet: the book is fine, so don't call it invalid.
    GUI.drawPopup(renderer, bf.reason == Section::BuildFailure::Reason::LowHeap ? tr(STR_INDEX_LOW_MEMORY)
                                                                                : tr(STR_INDEX_FAILED));
    // Same fields as the [E2] overlay, so a failure the user didn't photograph is still on record.
    SdDebugLog::log("SCT", "BUILD-FAIL %s:%s spine=%d heap=%u floor=%u html=%u free=%u largest8=%u",
                    Section::buildFailureTag(bf.reason),
                    bf.reason == Section::BuildFailure::Reason::Stream
                        ? ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(bf.streamSub))
                        : "-",
                    currentSpineIndex, (unsigned)bf.failHeap, (unsigned)bf.floor, (unsigned)bf.htmlSize,
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Phase-A [E2] diagnostics: which build branch failed + the heap captured AT the failure point
    // (before the build's cleanup recovered it), so the number is real, not the post-reset heap.
    // Line 1: reason (+ ZipFile sub-reason for STREAM) + heap. Line 2: floor + inflated HTML size.
    // Only when a reason was recorded (createSectionFile/startBuild/buildSomeMore populated it).
    if (bf.reason != Section::BuildFailure::Reason::None) {
      char dbg[72];
      if (bf.reason == Section::BuildFailure::Reason::Stream) {
        snprintf(dbg, sizeof(dbg), "[E2/STREAM:%s spine=%d heap=%u]",
                 ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(bf.streamSub)), currentSpineIndex,
                 (unsigned)bf.failHeap);
      } else {
        snprintf(dbg, sizeof(dbg), "[E2/%s spine=%d heap=%u]", Section::buildFailureTag(bf.reason), currentSpineIndex,
                 (unsigned)bf.failHeap);
      }
      renderer.drawCenteredText(uiScaleSpec().smallFontId, 330, dbg, true);
      char dbg2[64];
      snprintf(dbg2, sizeof(dbg2), "floor=%u html=%u", (unsigned)bf.floor, (unsigned)bf.htmlSize);
      renderer.drawCenteredText(uiScaleSpec().smallFontId, 355, dbg2, true);
      renderer.displayBuffer();  // flush the appended diagnostics
    }
    automaticPageTurnActive = false;
  };

  // A section build failure: latch this spine so loop() doesn't retry the build every frame
  // (buildFailedSpine), capture the failure diagnostics before section.reset() recovers heap,
  // then surface the [E2] error overlay. Call with `section` still non-null.
  const auto failBuild = [this, &showBuildError, &showPendingSyncSaveError]() {
    buildFailedSpine = currentSpineIndex;  // stop the per-frame rebuild loop
    const Section::BuildFailure bf = section ? section->lastBuildFailure() : Section::BuildFailure{};
    resetSections();
    showBuildError(bf);
    showPendingSyncSaveError();
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    // Sole creation + load site: runs on the render task (serialized by
    // RenderLock); the main task only reads the suggestions once the loaded
    // flag is published. Created here so the app + theme tokens only exist
    // while the end screen shows; on OOM the end screen renders empty.
    if (!endOfBookOptions) {
      endOfBookOptions = makeUniqueNoThrow<EndOfBookOptions>(renderer);
      if (!endOfBookOptions) LOG_ERR("ERS", "OOM: EndOfBookOptions");
    }
    renderer.clearScreen();
    if (endOfBookOptions) {
      endOfBookOptions->loadOnce(epub->getPath());
      // Release-publish AFTER loadOnce(), not after construction: the main task's
      // acquire load must not observe an object whose names/selector are still
      // being populated. Stays false on OOM because it never runs.
      endOfBookOptionsReady.store(true, std::memory_order_release);
      endOfBookOptions->render(renderer, mappedInput);
    }
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  // Apply screen viewable areas and additional padding
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop +=
      SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  orientedMarginLeft += SETTINGS.getReaderScreenMargin();
  orientedMarginRight += SETTINGS.getReaderScreenMargin();

  // Reserves space for the automatic page turn indicator when no status bar or progress bar only.
  orientedMarginBottom +=
      SETTINGS.getReaderVerticalMargin() + readerStatusBarReserve(renderer, automaticPageTurnActive);

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  // The viewport moved under a laid-out section (the status bar hide toggle hands its strip to
  // the page): reflow, keeping the reading position.
  if (hasPage() && (viewportWidth != buildViewportWidth || viewportHeight != buildViewportHeight)) {
    rememberPositionForReflow();
    resetSections();
  }
  // Capture for loop()'s lazy partial-extension start (must match this render's layout params).
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  // Vertical text and the horizontal layout never coexist: switching carries the position across
  // by content offset.
  if (useVerticalText()) {
    if (section) {
      rememberPositionForReflow();
      section.reset();
    }
    renderVertical(orientedMarginRight, viewportWidth, viewportHeight);
    return;
  }
  if (verticalSection) {
    rememberPositionForReflow();
    verticalSection.reset();
  }

  if (!section && currentSpineIndex == buildFailedSpine) {
    // This chapter already failed to index once (e.g. SD write error / card
    // full). Don't re-enter createSectionFile every frame — that spun forever on
    // "Indexing". Show an error; navigating to another chapter clears the flag.
    LOG_ERR("ERS", "Skipping rebuild of chapter %d that already failed to index", currentSpineIndex);
    renderer.clearScreen();
    renderer.drawCenteredText(uiScaleSpec().titleFontId, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    {
      char dbg[48];
      snprintf(dbg, sizeof(dbg), "[E1 spine=%d heap=%u]", currentSpineIndex, (unsigned)esp_get_free_heap_size());
      renderer.drawCenteredText(uiScaleSpec().smallFontId, 330, dbg, true);
    }
    // No renderStatusBar(): section is null here, and it dereferences section->.
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }
  if (!section) {
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
    // The next chapter's background build, when this is that chapter at the same layout: carry on
    // from the pages it has (a percent jump needs the one-shot full build below instead).
    const bool adopted = lookahead_ && lookahead_->getSpineIndex() == currentSpineIndex &&
                         lookaheadSpec_ == readerSpec(viewportWidth, viewportHeight) && !pendingPercentJump;
    if (adopted) {
      SdDebugLog::log("SCT", "LOOKAHEAD adopt spine=%d pages=%u", currentSpineIndex, (unsigned)lookahead_->pageCount);
      section = std::move(lookahead_);
    } else {
      dropLookahead();
      section = std::unique_ptr<Section>(new Section(epub, currentSpineIndex, renderer));
    }
    lookaheadDoneSpine_ = -1;
    // Fresh section, fresh chance: a failed lazy extension start in a previous
    // section must not suppress watermark-triggered rebuilds for this one.
    partialRebuildStartFailed = false;
    // The new section can reuse the freed one's address, so spansSection_ alone cannot tell
    // them apart: marks resolved in the old layout would be drawn at their old word indices.
    spansValid_ = false;

    // A finalized cache serves every page as-is. A partial cache (suspended build from a
    // previous session) serves its pages instantly too, but a build must still run to lay
    // out the rest -- it re-parses from the top in the background (HTML already cached,
    // pages are deterministic) and finalizes, so the partial machinery retires itself.
    bool cacheLoaded = !adopted && section->loadSectionFile(readerSpec(viewportWidth, viewportHeight));
    if (cacheLoaded && !ensureSectionFontSizes(*section)) {
      // A size its lines need could not be loaded: drawn at the reader size they would overrun the
      // margin, so lay the chapter out again with the sizes that are available.
      section->clearCache();
      section = std::unique_ptr<Section>(new Section(epub, currentSpineIndex, renderer));
      cacheLoaded = false;
    }
    if (cacheLoaded) {
      // Matching render params means identical pagination, so the saved page number is valid
      // as-is: consume any pending settings-change reposition. Without this, a chapter total
      // saved while the section was still building (i.e. a watermark, not the real count)
      // would remap the resume page against the finalized count and teleport the reader.
      // A saved content offset stays: a synced position's page number is only an estimate, and
      // the offset names the text. resolveResumeOffset() lands it once its page is laid out.
      cachedChapterTotalPageCount = 0;
      resolveResumeOffset();
      if (!resumeOffsetPending()) clearDeferredReposition();
    }
    const bool cacheComplete = cacheLoaded && !section->isPartial();
    if (!cacheComplete) {
      if (section->isPartial()) {
        LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
      } else {
        LOG_DBG("ERS", "Cache not found, building...");
      }

      // Jumps that need the final pagination or the anchor map -- explicit page jumps,
      // fragment anchors, percent jumps, and cross-setting progress repositioning -- can't
      // resolve their landing page until the whole chapter is laid out, so they take the full
      // (blocking) build with the indexing popup. Everything else -- plain forward reads, resume,
      // and explicit page jumps -- only needs a specific page, so it builds incrementally to that
      // page and finishes the rest in loop(). The settings-change reposition (cachedChapterTotal*)
      // is NOT a full-build trigger: it's deferred to applyDeferredReposition() once the real page
      // count is known, so it never blocks the first page.
      // Only a percent jump truly needs the whole chapter up front (percent -> page needs the final
      // page count). Anchor jumps (TOC / chapter select / footnotes) resolve incrementally below --
      // the anchor is recorded as its page is laid out, so a chapter-top anchor lands on page 0
      // without indexing the whole chapter.
      const bool needsFullBuild = pendingPercentJump;
      if (needsFullBuild) {
        drawIndexingPopup();
        // No progress bar on this path: createSectionFile() runs the whole build under the
        // framebuffer loan (below), so mid-build repaints would be lost. Only the incremental
        // build-to-target path (the common first-open/deep-jump case) shows the animated bar.
        // No popup redraws while the framebuffer is lent to the build below;
        // the panel holds the popup displayed above (e-ink is persistent).
        const auto popupFn = [this]() {
          if (renderer.hasFrameBuffer()) GUI.drawPopup(renderer, tr(STR_INDEXING));
        };
        // Lend the framebuffer's 48 KB to the blocking full build; restored
        // (white) at scope exit, and the page render below redraws everything.
        GfxRenderer::FrameBufferLoan loan(renderer);
        if (!section->createSectionFile(readerSpec(viewportWidth, viewportHeight), popupFn)) {
          LOG_ERR("ERS", "Failed to persist page data to SD");
          loan.end();  // restore before failBuild() draws the error overlay
          failBuild();
          return;
        }
        loan.end();
        logBuildHeap("foreground", currentSpineIndex, section->pageCount);
      } else {
        // Lay out just enough to show the landing page; loop() builds the rest behind it. Show the
        // indexing popup up front only when the build will actually be slow: a large spine (its
        // whole HTML must be inflated before page 1 can lay out -- the giant single-spine case), or
        // a deep resume/jump that must lay out many pages to reach the landing page. Tiny sections
        // build in a blink and stay popup-free.
        const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
        const bool anchorJump = !pendingAnchor.empty();
        // A saved offset whose page isn't laid out yet: build until it is, not to the
        // (estimated) saved page number.
        const bool offsetJump = !anchorJump && resumeOffsetPending();

        // Landing well inside a partial: the page (or anchor, via the on-disk map) is already
        // servable, so don't restart the extension build now -- it re-lays out the WHOLE chapter
        // from page 0 (minutes of background CPU + SD writes on a giant spine), pure waste when
        // the reader never nears the watermark this session. loop() starts it lazily once the
        // reader is within PARTIAL_REBUILD_START_MARGIN pages of the watermark.
        if (section->isPartial() && (anchorJump ? section->getPageForAnchor(pendingAnchor).has_value()
                                                : !offsetJump && target + PARTIAL_REBUILD_START_MARGIN <
                                                                     static_cast<int>(section->pageCount))) {
          LOG_DBG("ERS", "Partial covers target %d of %d; deferring extension build", target, section->pageCount);
        } else {
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          // Popup only when the build will actually be slow: a big spine whose HTML still needs
          // inflating (the multi-second cost), or a deep page target. A reopen with cached HTML builds
          // fast, so no popup -- that's what made an already-indexed book look like it was reindexing.
          // A partial cache that already covers the target page shows it instantly: never popup.
          const bool willInflate = !section->hasHtmlCache();
          bool showPopup;
          if (anchorJump) {
            // An anchor jump's cost is bounded by the anchor's page, not `target`. An anchor already
            // in the on-disk map (partial or finalized cache) lands instantly: no popup. Otherwise it
            // lies beyond the indexed watermark and the build may lay out the whole spine to find it,
            // so gate on spine size alone -- laying out a big spine takes seconds even with cached
            // HTML. Ordinary chapter-top TOC jumps resolve on page 0 and stay popup-free.
            showPopup = !section->findAnchor(pendingAnchor).has_value() && spineBytes > BUILD_POPUP_BYTE_THRESHOLD;
          } else {
            const bool targetAvailable = target < static_cast<int>(section->pageCount);
            showPopup = !targetAvailable && ((spineBytes > BUILD_POPUP_BYTE_THRESHOLD && willInflate) ||
                                             target > BUILD_POPUP_PAGE_THRESHOLD);
          }
          // A setting change may have put the popup up already: it then shows this build's progress.
          const bool popupUp = indexingPopupRect_.width > 0;
          if (showPopup && !popupUp) {
            drawIndexingPopup();
          }
          // Mid-build popup surfacing for slow builds the up-front prediction can't
          // see (image extraction/probing per page, or the chunk loop overrunning
          // the deadline). buildPopupPending gates it to this blocking phase so a
          // background build in loop() can never draw over a displayed page.
          buildPopupPending = !showPopup && !popupUp;
          // Section (re)builds are the heap-hungriest path (arena + parallel arrays for a
          // whole section). Under TTF heap pressure, shed every rebuildable font cache
          // first — dropped glyphs re-fault on demand after the build. Skipped for
          // cpfont/builtin reading: releaseCache() there drops the mini tables and forces
          // SD metric re-reads on every fresh chapter for no gain.
          if (!renderer.getTtfFonts().empty()) {
            if (auto* fcm = renderer.getFontCacheManager()) {
              fcm->releaseCache();
            }
          }
          const unsigned long buildStartMs = millis();
          bool started = section->isBuilding();
          if (!started) {
            // Lend the framebuffer's 48 KB to startBuild only (the spine HTML
            // inflation peak). The chunk loop below runs without it so the popup can
            // draw mid-build; the background buildSomeMore chunks in loop() never had
            // the loan either, so per-chunk layout is already known to fit.
            GfxRenderer::FrameBufferLoan loan(renderer);
            started = section->startBuild(readerSpec(viewportWidth, viewportHeight));
          }
          if (!started) {
            LOG_ERR("ERS", "Failed to start section build");
            buildPopupPending = false;
            failBuild();
            return;
          }
          // The parser records an anchor on the page it is still filling, so finding it is not
          // enough: that page must also be complete before it can be shown.
          // An index jump also needs the pages its term search reads (seekIndexTerm).
          const auto anchorPageBuilt = [this]() {
            const auto page = section->findAnchor(pendingAnchor);
            if (!page.has_value()) return false;
            const int needed = *page + 1 + (pendingIndexTerm_[0] ? MAX_INDEX_SEEK_PAGES - 1 : 0);
            return needed <= static_cast<int>(section->pageCount);
          };
          while (!section->isBuildComplete() && (anchorJump   ? !anchorPageBuilt()
                                                 : offsetJump ? !visibleOffsetLaidOut(*cachedVisibleTextOffset)
                                                              : static_cast<int>(section->pageCount) <= target)) {
            // Anchor jump: build until the anchor's page is laid out (usually page 0), checking a
            // partial's on-disk anchor map too so an already-indexed anchor resolves immediately.
            // Otherwise: build until the target page exists. loop() builds the rest behind it.
            if (buildPopupPending && millis() - buildStartMs >= BUILD_POPUP_DEADLINE_MS) {
              // The up-front prediction guessed fast but the build blew the silent budget.
              showBuildPopup();
            }
            // One page at a time until the popup is up, so the deadline is checked per page: a
            // chunk of CJK pages takes several seconds, which is the whole wait.
            if (BoardConfig::isEegoA4()) display.controllerIdle();  // see the partial-build loop below
            if (!section->buildSomeMore(buildPopupPending ? 1 : BUILD_PAGES_PER_CHUNK)) {
              LOG_ERR("ERS", "Failed during incremental section build");
              buildPopupPending = false;
              failBuild();
              return;
            }
            updateIndexingProgress();
          }
          buildPopupPending = false;
          // The rest of the chapter builds behind the page; the "background" line follows.
          logBuildHeap(section->isBuildComplete() ? "foreground" : "foreground-to-page", currentSpineIndex,
                       section->pageCount);
        }
      }
      buildFailedSpine = -1;      // built OK; allow this chapter again
      sectionJustRebuilt = true;  // built fresh this pass; page load must work now
    } else {
      LOG_DBG("ERS", "Cache found, skipping build...");
      sectionJustRebuilt = false;  // using existing cache; one rebuild is allowed if it's stale
      buildFailedSpine = -1;       // loaded OK; allow this chapter again
    }
    resolveResumeOffset();

    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) {
        section->currentPage = 0;
      }
    }

    if (!pendingAnchor.empty()) {
      // Resolve from the pages laid out so far and/or the on-disk map (finalized or partial).
      auto page = section->findAnchor(pendingAnchor);
      if (page && *page >= section->pageCount && section->pageCount > 0) {
        // Recorded on a page the build had not finished; its predecessor is the nearest one there.
        SdDebugLog::log("ERS", "anchor spine=%d id=%.40s page %d not built (pages=%u); clamped", currentSpineIndex,
                        pendingAnchor.c_str(), *page + 1, section->pageCount);
        page = static_cast<uint16_t>(section->pageCount - 1);
      }
      if (page) {
        section->currentPage = *page;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
        // The landed page's opening text, to check a jump against the book without the device.
        std::string head;
        if (const auto landed = section->loadPage(*page)) head = PageTextExtractor::fromHorizontalPage(*landed);
        for (char& c : head) {
          if (c == '\n' || c == '"') c = ' ';
        }
        SdDebugLog::log("ERS", "anchor spine=%d id=%.40s -> page %d/%u partial=%d head=\"%.60s\"", currentSpineIndex,
                        pendingAnchor.c_str(), *page + 1, section->pageCount, section->isPartial() ? 1 : 0,
                        head.c_str());
        if (pendingIndexTerm_[0]) seekIndexTerm(*page);
      } else {
        LOG_DBG("ERS", "Anchor '%s' not found in section %d", pendingAnchor.c_str(), currentSpineIndex);
        SdDebugLog::log("ERS", "anchor spine=%d id=%.40s UNRESOLVED -> page %d/%u partial=%d", currentSpineIndex,
                        pendingAnchor.c_str(), section->currentPage + 1, section->pageCount,
                        section->isPartial() ? 1 : 0);
      }
      pendingAnchor.clear();
    }
    pendingIndexTerm_[0] = '\0';  // consumed with its anchor, found or not

    // An exact character offset is the best anchor there is: like the paragraph it names
    // the text rather than the layout, so it survives a re-flow, but it also keeps the
    // position WITHIN the paragraph. A peer's page routinely begins mid-paragraph, and on
    // a smaller screen that paragraph can span pages -- the paragraph anchor alone would
    // then open a page before the text the peer had at the top.
    if (pendingVisibleOffset != 0 && section->pageCount > 0) {
      // First page at the offset: an image-only page shares its offset with the text page after
      // it, and a bookmark made on it means the image. A text bookmark that lands there instead
      // is carried on to its text by the snippet seek below.
      const auto offsetPage = section->getPageForVisibleTextOffset(pendingVisibleOffset, /*preferFirstAtOffset=*/true);
      if (offsetPage.has_value() && *offsetPage < section->pageCount) {
        section->currentPage = *offsetPage;
        pendingPercentJump = false;
        pendingParagraphAnchor = UINT16_MAX;
        LOG_DBG("ERS", "Bookmark offset %u -> page %u", pendingVisibleOffset, *offsetPage);
        SdDebugLog::log("ERS", "jump spine=%d offset=%u -> page %u/%u", currentSpineIndex, pendingVisibleOffset,
                        *offsetPage + 1, section->pageCount);
      } else {
        LOG_DBG("ERS", "Bookmark offset %u unresolved; using the paragraph", pendingVisibleOffset);
        SdDebugLog::log("ERS", "jump spine=%d offset=%u unresolved", currentSpineIndex, pendingVisibleOffset);
      }
      pendingVisibleOffset = 0;
    }

    // Land on the bookmarked paragraph when one was recorded: it names the actual text, so
    // it stays correct across a re-layout that moved every page number. Falls through to
    // the percentage below when the section carries no page for it.
    if (pendingParagraphAnchor != UINT16_MAX && section->pageCount > 0) {
      const auto anchoredPage = section->getPageForParagraphIndex(pendingParagraphAnchor);
      if (anchoredPage.has_value() && *anchoredPage < section->pageCount) {
        section->currentPage = *anchoredPage;
        pendingPercentJump = false;
        LOG_DBG("ERS", "Bookmark paragraph %u -> page %u", pendingParagraphAnchor, *anchoredPage);
        SdDebugLog::log("ERS", "jump spine=%d paragraph=%u -> page %u/%u", currentSpineIndex, pendingParagraphAnchor,
                        *anchoredPage + 1, section->pageCount);
      } else {
        LOG_DBG("ERS", "Bookmark paragraph %u unresolved; using progress", pendingParagraphAnchor);
        SdDebugLog::log("ERS", "jump spine=%d paragraph=%u unresolved", currentSpineIndex, pendingParagraphAnchor);
      }
      pendingParagraphAnchor = UINT16_MAX;
    }

    if (pendingPercentJump && section->pageCount > 0) {
      // Apply the pending percent jump now that we know the new section's page count.
      section->currentPage = pageFromFraction(pendingSpineProgress, section->pageCount);
      pendingPercentJump = false;
      if (!pendingSeekSnippet_.empty()) {
        SdDebugLog::log("ERS", "jump spine=%d progress=%.4f -> page %d/%u partial=%d", currentSpineIndex,
                        pendingSpineProgress, section->currentPage + 1, section->pageCount,
                        section->isPartial() ? 1 : 0);
      }
      if (pendingSeekWord_) {
        pendingSeekWord_ = false;
        const std::string card = pendingSeekCard_;
        if (!seekSavedTextNearCurrentPage() && cardSeekNextSpine(card)) {
          resetSections();
          requestUpdate();
          return;
        }
      }
    }
    if (pendingImageIndex_ != UINT16_MAX && section->pageCount > 0) {
      // Every route above lands at or just before the image's page; the fraction can overshoot.
      const int imagePage =
          pageShowingImage(*section, section->currentPage - 2, section->pageCount, pendingImageIndex_);
      if (imagePage >= 0) section->currentPage = imagePage;
      SdDebugLog::log("ERS", "jump spine=%d image=%u -> page %d/%u found=%d", currentSpineIndex,
                      (unsigned)pendingImageIndex_, section->currentPage + 1, section->pageCount,
                      imagePage >= 0 ? 1 : 0);
      pendingImageIndex_ = UINT16_MAX;
    }
    // A bookmark or quote opens on the page that prints its text, however its position was
    // resolved above.
    if (!pendingSeekSnippet_.empty() && section->pageCount > 0) seekSavedTextNearCurrentPage();
  }

  // Extend the build to the requested page if needed (for partials and in-progress builds).
  // This runs every render, so it covers both the first page and any forward turn that gets
  // ahead of the background builder; pages already built do no work here.
  //
  // Crossing a partial's watermark before the extension rebuild has caught up means a
  // synchronous wait spanning the remaining prefix re-layout -- potentially tens of
  // seconds on a giant spine. Show the indexing popup so it isn't a silent freeze
  // (the page that replaces it takes the HALF ghost-cleanup path). Ordinary window
  // catch-ups on a non-partial build are a page or two and stay popup-free.
  // Out of heap is not the book's fault, and the section keeps the pages it laid out (a build that
  // runs out suspends into a partial): show the last of them and say why the next one is missing.
  // The background restart waits for the heap to recover (buildAwaitsHeap); a page turn past the
  // last built page tries again at once.
  const auto fallBackToBuiltPages = [this](const Section::BuildFailure& bf) {
    if (bf.reason != Section::BuildFailure::Reason::LowHeap || section->pageCount == 0) return false;
    SdDebugLog::log("SCT", "BUILD-FAIL LOWHEAP spine=%d kept-partial=%u wanted=%d free=%u largest8=%u",
                    currentSpineIndex, (unsigned)section->pageCount, section->currentPage + 1,
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    buildAwaitsHeapSpine_ = currentSpineIndex;
    section->currentPage = static_cast<int>(section->pageCount) - 1;
    showLowMemoryNotice_ = true;
    return true;
  };
  if (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    drawIndexingPopup();
  }
  while (section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    // Start a build to extend a partial toward the requested page.
    if (!section->isBuilding()) dropLookahead();
    if (!section->isBuilding() && !section->startBuild(readerSpec(viewportWidth, viewportHeight))) {
      LOG_ERR("ERS", "Failed to start partial extension build");
      const Section::BuildFailure bf = section->lastBuildFailure();
      if (fallBackToBuiltPages(bf)) break;
      resetSections();
      showBuildError(bf);
      return;
    }
    // Extend until either the target page exists or the build completes.
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      // The render lock is held for the whole build, so the main loop cannot power the EEGO A4
      // panel down; left powered it fuzzes.
      if (BoardConfig::isEegoA4()) display.controllerIdle();
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        const Section::BuildFailure bf = section->lastBuildFailure();
        if (fallBackToBuiltPages(bf)) break;
        resetSections();
        showBuildError(bf);
        return;
      }
      updateIndexingProgress();
    }
  }
  // For an in-progress incremental build, make sure the page we're about to show has been laid out.
  if (section->isBuilding()) {
    while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
      // The render lock is held for the whole build, so the main loop cannot power the EEGO A4
      // panel down; left powered it fuzzes.
      if (BoardConfig::isEegoA4()) display.controllerIdle();
      if (!section->buildSomeMore(BUILD_PAGES_PER_CHUNK)) {
        LOG_ERR("ERS", "Failed during incremental section build");
        const Section::BuildFailure bf = section->lastBuildFailure();
        if (fallBackToBuiltPages(bf)) break;
        resetSections();
        showBuildError(bf);
        return;
      }
      updateIndexingProgress();
    }
  }

  // The requested page is now as built as it will get. If it still lands past the end,
  // clamp to the last real page: the UINT16_MAX "last page" sentinel from backward chapter
  // navigation, an explicit jump beyond a finished chapter, or a stale saved position.
  // Guarded on !isBuilding() because a still-building section's pageCount is only the current
  // watermark (not the final count) and has already been driven far enough by the loops above.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  // Apply a deferred settings-change reposition now that the real page count is known (a no-op for
  // a plain resume / unchanged pagination). If still building, this defers to loop() on completion.
  applyDeferredReposition();

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    renderer.drawCenteredText(uiScaleSpec().titleFontId, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    pageBufferStale = false;
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    // Stale/overflowed reading position: re-pagination (different font, margins,
    // orientation, or a partial low-memory build) produced fewer pages than when
    // this position was saved, so currentPage now points past the last page.
    // Recover by clamping into range and rendering the nearest valid page instead
    // of dead-ending on an "Out of bounds" screen. pageCount >= 1 here (the
    // pageCount == 0 case returned above), so pageCount - 1 is a valid index.
    const int clamped = section->currentPage < 0 ? 0 : section->pageCount - 1;
    LOG_DBG("ERS", "Page out of bounds: %d (max %d) -> clamped to %d", section->currentPage, section->pageCount,
            clamped);
    section->currentPage = clamped;
  }

  // Arriving at the page a session "return here" mark sits on consumes it, exactly as
  // reopening it from the bookmark list does — paging back is still finding the way back.
  // Done before the page is drawn so the status bar never shows a mark that is already
  // gone; the page key below is the one renderStatusBar() uses for its indicator, so this
  // removes precisely the mark that page would have shown. Skipped while the section is
  // building or partial, where pageCount is only a watermark: the key would then name the
  // wrong page, and getting that wrong deletes a mark the user still needs.
  if (!section->isBuilding() && !section->isPartial()) {
    BOOKMARKS.removeReturnMarkForPage(static_cast<uint16_t>(currentSpineIndex),
                                      static_cast<float>(section->currentPage) / static_cast<float>(section->pageCount),
                                      section->pageCount);
  }

  {
    refreshBookmarkSpans();
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    auto p = section->loadPage(section->currentPage);
    if (!p) {
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache");
      automaticPageTurnActive = false;
      // Retrying rebuilds a transiently corrupt section and usually recovers, but a page that keeps
      // failing would loop forever on a blank screen, so bound the retries before giving up.
      const bool giveUp = ++pageLoadRetryCount > MAX_PAGE_LOAD_RETRIES;
      // Abandon (not suspend) any active build BEFORE clearing: clearCache deletes the files,
      // and the destructor's suspend would otherwise commit tables into a deleted handle.
      section->abandonBuild();
      section->clearCache();
      resetSections();
      if (giveUp) {
        LOG_ERR("ERS", "Page load retry limit reached, aborting");
        pageLoadRetryCount = 0;  // Reset so a later user-initiated navigation can try afresh
        renderer.clearScreen();
        renderer.drawCenteredText(uiScaleSpec().titleFontId, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        {
          // [E4] diagnostic: the page still won't load after abandoning the build, clearing the
          // cache, and exhausting retries. Reports spine + free heap for the USB-locked X3.
          char dbg[48];
          snprintf(dbg, sizeof(dbg), "[E4 spine=%d heap=%u]", currentSpineIndex, (unsigned)ESP.getFreeHeap());
          renderer.drawCenteredText(uiScaleSpec().smallFontId, 330, dbg, true);
        }
        renderer.displayBuffer();
        showPendingSyncSaveError();
        return;
      }
      requestUpdate();  // Try again after clearing cache
      showPendingSyncSaveError();
      return;
    }
    pageLoadRetryCount = 0;  // Reset the retry counter once a page loads cleanly

    // The page's links; the link list and index jumps work from these, not Page::footnotes.
    currentPageLinks = std::move(p->links);
    currentPageLinkMarginLeft = orientedMarginLeft;
    currentPageLinkMarginTop = orientedMarginTop;

    const auto start = millis();
    renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft);
    if (showLowMemoryNotice_) {
      showLowMemoryNotice_ = false;
      GUI.drawPopup(renderer, tr(STR_LOW_MEMORY_PAGES));
      pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;  // the popup ghosts otherwise
    }
    LOG_DBG("ERS", "Rendered page in %dms", millis() - start);
    lastRenderCompleteMs = millis();
    imageRetryHoldsBuild_ = false;
    openBookRecord.markPageRendered();
    readerSession.onRenderComplete(lastRenderCompleteMs, trustedtime::trustedNow(), getProgressBasisPoints());
    if (summaryStartBp_ < 0) summaryStartBp_ = getProgressBasisPoints();
    // EPUB steady-state heap profile (post-render, font cache already freed). Watch
    // `largest` for fragmentation and `minEver` for the worst-case low-water mark.
    LOG_DBG("MEM", "epub-page free=%u largest=%u minEver=%u", (unsigned)ESP.getFreeHeap(),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)ESP.getMinFreeHeap());
    SdDebugLog::setEnabled(true);
    SdDebugLog::log("MEM", "epub-page free=%u largest=%u minEver=%u", (unsigned)ESP.getFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)ESP.getMinFreeHeap());
    // Which screen state this repaint drew and how long it took, page to glass: names the
    // redraws a night-mode menu waits behind (each costs a full refresh there).
    SdDebugLog::log("ERS", "page paint ms=%lu overlay=%d popup=%d chose=%d spine=%d page=%d", millis() - start,
                    static_cast<int>(overlay), pageActionPopup.isActive() ? 1 : 0, pageActionChose_ ? 1 : 0,
                    currentSpineIndex, section ? section->currentPage : -1);
  }
  finishPageRender(viewportWidth, viewportHeight);
}

void EpubReaderActivity::finishPageRender(const uint16_t viewportWidth, const uint16_t viewportHeight) {
  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  // estimatedTotalPages (not pageCount): while a giant spine is still building, pageCount is only
  // the build watermark, and saving it as the chapter total would teleport the reader on resume.
  // estimatedTotalPages returns the smoothed real total. maybeSaveProgress dedups internally.
  // A vertical chapter still building has only a partial page count; it saves once finished.
  if (!(verticalSection && verticalSection->isBuilding())) {
    maybeSaveProgress(currentSpineIndex, pageIndex(), pageTotal());
  }
  // Fold any still-open visible segment into the page's accumulated dwell. The forward-turn /
  // menu / dictionary / exit paths reset pageShownAtMs to 0 first; this only fires for
  // transitions that don't (e.g. a backward page turn) — no double counting.
  accumulateVisibleSegment();
  pageShownAtMs = millis();
  // Re-anchor the marker dwell on a genuine new page. When returning from word-select, resume
  // instead: shift the anchor so only the pre-launch reading time counts (the time spent inside
  // word-select is excluded), giving a paused-then-resumed dwell on the same page. The idle-page
  // accumulator follows the same rule: on a genuine new page, apply the cap to the page just
  // left and reset; on a resume, keep accumulating into the same page.
  // TEMPORARY (idle-page-cap report): says on every page paint whether this render preserved or
  // reset the page's accumulated dwell, and what the reset banked. A reset seen while the user is
  // idle is the bug; no line at all during an idle means no render happened. Strip once settled.
  const unsigned long traceDwellMs = currentPageVisibleMs;
  if (preserveMarkerDwell_) {
    preserveMarkerDwell_ = false;
    markerDwellStartMs = millis() - markerDwellPausedElapsedMs;
    LOG_INF("STAT", "page-anchor PRESERVE spine=%d page=%d dwell=%ums banked=%us", currentSpineIndex, pageIndex(),
            (unsigned)traceDwellMs, (unsigned)sessionIdleExcessSecs);
  } else {
    accountIdleExcess(currentPageVisibleMs);
    currentPageVisibleMs = 0UL;
    markerDwellStartMs = millis();
    LOG_INF("STAT", "page-anchor RESET spine=%d page=%d dwell=%ums excess=%us banked=%us", currentSpineIndex,
            pageIndex(), (unsigned)traceDwellMs, (unsigned)computeIdleExcessSecs(traceDwellMs),
            (unsigned)sessionIdleExcessSecs);
  }

  showPendingSyncSaveError();

  // Vertical text is on for this book but the reader font has none of its glyphs, so the page
  // was laid out horizontally. Say why, once per session.
  if (!verticalSection && !verticalFontNoticeShown_ && epub &&
      cjkPrefs.verticalOn(bookScript_, epub->pageProgressionRtl()) && !readerFontCoversScript()) {
    verticalFontNoticeShown_ = true;
    GUI.drawPopup(renderer, tr(STR_VERTICAL_NEEDS_CJK_FONT));
  }

  if (pendingScreenshot) {
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }

  if (showBookmarkMessage && !bookmarkMessageLightRefresh) {
    const StrId msgId = bookmarkMessageRemoved  ? StrId::STR_BOOKMARK_REMOVED
                        : bookmarkMessageReturn ? StrId::STR_RETURN_MARK_ADDED
                                                : StrId::STR_BOOKMARK_ADDED;
    GUI.drawPopup(renderer, I18n::getInstance().get(msgId));
  }

  if (showNoDictionaryMessage) {
    GUI.drawPopup(renderer, tr(STR_DICT_NO_DICT_SET));
  }

  if (showInlineReviewMessage) {
    GUI.drawPopup(renderer, inlineReviewMessage_);
  }

  pageBufferStale = false;  // the page is back in the framebuffer

  // Toolbar menu: overlay the toolbar / panel on top of the freshly rendered page.
  if (overlay != Overlay::None && usesToolbarMenu()) {
    // The page just re-rendered under the overlay: refresh the snapshot that
    // backs panel->toolbar restores (any previous copy is stale).
    discardOverlayPage();
    overlayPageStored = renderer.storeBwBuffer();
    renderOverlay();
    // An open option picker rides on top of the freshly drawn panel.
    if (overlayPopup.isActive()) overlayPopup.render(renderer);
    // HALF on the Xteink grayscale panels: the page render above just ran the
    // anti-aliasing waveform, and a FAST differential leaves the covered text
    // ghosting gray through the chrome background (see openOverlay).
    renderer.displayBuffer(xteinkClassPanel() ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  }
  overlayInputHeldSinceMs_.store(0);
}

bool EpubReaderActivity::applyDeferredReposition() {
  if ((!cachedVisibleTextOffset.has_value() && cachedChapterTotalPageCount == 0) || !section || section->isBuilding()) {
    return false;
  }
  bool changed = false;
  // Re-derive the page from the saved content offset after a settings reflow.
  // Older 4/6-byte progress files retain the page-fraction fallback.
  if (currentSpineIndex == cachedSpineIndex) {
    int newPage = section->currentPage;
    bool mappedOffset = false;
    if (cachedVisibleTextOffset.has_value()) {
      if (const auto offsetPage = section->getPageForVisibleTextOffset(*cachedVisibleTextOffset)) {
        newPage = *offsetPage;
        mappedOffset = true;
      }
    }
    if (!mappedOffset && cachedChapterTotalPageCount > 0 && section->pageCount != cachedChapterTotalPageCount) {
      const float progress = static_cast<float>(section->currentPage) / static_cast<float>(cachedChapterTotalPageCount);
      newPage = pageFromFraction(progress, section->pageCount);
    }
    if (newPage < 0) newPage = 0;
    if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
      newPage = section->pageCount - 1;
    }
    if (newPage != section->currentPage) {
      section->currentPage = newPage;
      changed = true;
    }
  }
  clearDeferredReposition();  // consumed; don't read cached progress again
  return changed;
}

void EpubReaderActivity::clearDeferredReposition() {
  cachedChapterTotalPageCount = 0;
  cachedVisibleTextOffset.reset();
}

bool EpubReaderActivity::resumeOffsetPending() const {
  return cachedVisibleTextOffset.has_value() && currentSpineIndex == cachedSpineIndex && !pendingPageJump.has_value() &&
         pendingAnchor.empty() && !pendingPercentJump;
}

bool EpubReaderActivity::visibleOffsetLaidOut(const uint32_t offset) const {
  if (!section || section->pageCount == 0) return false;
  if (!section->isBuilding() && !section->isPartial()) return true;
  const auto lastStart = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(section->pageCount - 1));
  return lastStart.has_value() && *lastStart > offset;
}

bool EpubReaderActivity::resolveResumeOffset() {
  if (!resumeOffsetPending() || !visibleOffsetLaidOut(*cachedVisibleTextOffset)) return false;
  const auto page = section->getPageForVisibleTextOffset(*cachedVisibleTextOffset, /*preferFirstAtOffset=*/true);
  if (!page.has_value()) return false;
  LOG_DBG("ERS", "Resume offset %u -> page %u (saved page %d)", *cachedVisibleTextOffset, *page, nextPageNumber);
  nextPageNumber = *page;
  clearDeferredReposition();
  return true;
}

void EpubReaderActivity::rememberCurrentContentOffset() {
  cachedVisibleTextOffset.reset();
  if (verticalSection && verticalSection->currentPage >= 0 &&
      verticalSection->currentPage < verticalSection->pageCount) {
    cachedVisibleTextOffset = verticalSection->getVisibleTextOffsetForPage(verticalSection->currentPage);
    return;
  }
  if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
    cachedVisibleTextOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(section->currentPage));
  }
}

bool EpubReaderActivity::launchKoSync(bool sleepWhenDone, SyncScope scope) {
  const int currentPage = pageIndex();
  const int totalPages =
      verticalSection ? verticalSection->pageCount : (section ? section->pageCount : cachedChapterTotalPageCount);

  // Pre-compute local KO position and chapter name while Epub is still in RAM. The XPath
  // resolution itself is deferred to the release block below, where the section is already
  // gone and the framebuffer can be lent to it.
  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos;
  const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
  std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
  const std::string savedEpubPath = epub->getPath();

  // Persist current position so the reader resumes at the right page on return.
  // goToReader() depends on this file, so abort the sync if the write fails.
  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return false;
  }

  // Release Epub and Section to free ~65KB RAM for the TLS handshake.
  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    RenderLock lock(*this);
    if (hasPage()) {
      nextPageNumber = pageIndex();
    }
    resetSections();
    // Resolving the upload XPath streams and inflates the spine item; with the section
    // already freed, lend it the framebuffer too (upstream #3412). No rendering may run
    // while the loan is held.
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
      // Same streaming cost and the same borrowed framebuffer, so the bookmarks get their
      // KOReader anchors here too. Only for scopes that actually upload them — a
      // progress-only sync would otherwise parse a chapter per bookmarked chapter for
      // nothing. Must not move into KOReaderSyncActivity: that runs against a ~56KB
      // post-WiFi ceiling and releases the epub before the PUT.
      if (scope == SyncScope::All || scope == SyncScope::Bookmarks) {
        BookmarkAnchors::backfill(epub);
        // After the backfill, so a mark whose anchor only just reached the sidecar is
        // not passed over. Re-files what a KOReader peer sent under this device's own
        // coordinates, which is what puts it on the right page.
        BookmarkAnchors::adoptForeign(epub, renderer);
      }
    }
    // onExit can no longer save the back-stack once epub is gone.
    if (jumpMarkCount_ > 0) saveLinkStack();
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  // Nothrow; see launchKOReaderSync() — the epub is already released by this point.
  auto sync =
      makeUniqueNoThrow<KOReaderSyncActivity>(renderer, mappedInput, savedEpubPath, localPos, std::move(localKoPos),
                                              std::move(localChapterName), sleepWhenDone, scope);
  if (!sync) {
    LOG_ERR("KOSync", "OOM: KOReaderSyncActivity; returning home");
    activityManager.goHome();
    return true;
  }
  activityManager.replaceActivity(std::move(sync));
  return true;
}

uint32_t EpubReaderActivity::readingTotalSeconds() const {
  // The book's odometer (readingStats.totalReadingSeconds, which already includes this session's
  // *committed* checkpoints) plus only the not-yet-committed effective remainder of the live
  // session. Mirror commitReadingTime()'s accounting so the count matches the stats odometer:
  // exclude idle-page excess, and exclude the part already folded into readingStats (no double-
  // count). onPause/onResume keep sessionStartMs free of sub-screen time, so the delta is reading.
  uint32_t totalNow = readingStats.totalReadingSeconds;
  if (sessionStartMs > 0) {
    const uint32_t sessionSecs = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
    const uint32_t effectiveSecs = (sessionSecs > sessionIdleExcessSecs) ? (sessionSecs - sessionIdleExcessSecs) : 0;
    if (effectiveSecs > sessionCommittedSecs) {
      totalNow += effectiveSecs - sessionCommittedSecs;
    }
  }
  return totalNow;
}

uint32_t EpubReaderActivity::readingSecondsSinceLastSync() const {
  const uint32_t totalNow = readingTotalSeconds();
  return totalNow > readingStats.lastSyncReadingSeconds ? totalNow - readingStats.lastSyncReadingSeconds : 0;
}

bool EpubReaderActivity::syncPromptThresholdReached() const {
  constexpr size_t kCount = sizeof(CrossPointSettings::SYNC_PROMPT_MINUTES) / sizeof(uint8_t);
  const uint8_t idx = SETTINGS.syncPromptMinutesIdx < kCount ? SETTINGS.syncPromptMinutesIdx : 0;
  const uint32_t thresholdMinutes = CrossPointSettings::SYNC_PROMPT_MINUTES[idx];
  // Gate on reading since the LATER of the last successful sync and the last prompt-Skip, so a
  // Skip defers the next prompt by a full interval rather than re-firing while still over the
  // sync gate. A real sync (lastSyncReadingSeconds) supersedes a stale skip via the max().
  const uint32_t totalNow = readingTotalSeconds();
  const uint32_t ref = std::max(readingStats.lastSyncReadingSeconds, readingStats.lastSyncPromptSkipSeconds);
  const uint32_t sinceRef = totalNow > ref ? totalNow - ref : 0;
  return sinceRef >= thresholdMinutes * 60UL;
}

uint16_t EpubReaderActivity::inlineReviewIntervalMinutes() const {
  constexpr size_t kCount = sizeof(CrossPointSettings::FC_INLINE_MINUTES) / sizeof(uint8_t);
  const uint8_t idx = SETTINGS.flashcardInlineMinutesIdx < kCount ? SETTINGS.flashcardInlineMinutesIdx : 0;
  return CrossPointSettings::FC_INLINE_MINUTES[idx];  // index 0 is the Off sentinel (0 minutes)
}

uint16_t EpubReaderActivity::inlineReviewEffectiveMinutes() const {
  const uint16_t minutes = inlineReviewIntervalMinutes();
  if (minutes == 0) return 0;
  const uint16_t mult = std::min<uint16_t>(inlineReviewSkips + 1, INLINE_REVIEW_MAX_MULTIPLIER);
  return static_cast<uint16_t>(minutes * mult);
}

uint16_t EpubReaderActivity::inlineReviewSkippedMinutes() const {
  const uint16_t minutes = inlineReviewIntervalMinutes();
  if (minutes == 0) return 0;
  const uint16_t mult = std::min<uint16_t>(inlineReviewSkips + 2, INLINE_REVIEW_MAX_MULTIPLIER);
  return static_cast<uint16_t>(minutes * mult);
}

bool EpubReaderActivity::inlineReviewThresholdReached() const {
  const uint16_t minutes = inlineReviewEffectiveMinutes();
  if (minutes == 0) return false;
  const uint32_t totalNow = readingTotalSeconds();
  // The baseline is stamped from the same odometer, so it can never lead it; guard the
  // unsigned subtraction anyway rather than rely on that invariant holding forever.
  if (totalNow <= inlineReviewBaseSecs) return false;
  return (totalNow - inlineReviewBaseSecs) >= static_cast<uint32_t>(minutes) * 60UL;
}

void EpubReaderActivity::recordInlineReview(bool skipped) {
  if (skipped && inlineReviewSkips < INLINE_REVIEW_MAX_MULTIPLIER) {
    inlineReviewSkips++;
  }
  inlineReviewBaseSecs = readingTotalSeconds();
  // Session-scoped state only -- nothing to persist. The stats field is kept current so a
  // save triggered elsewhere still carries a truthful value for the v7 format.
  readingStats.lastInlineReviewSeconds = inlineReviewBaseSecs;
}

bool EpubReaderActivity::maybeStartInlineReview() {
  // Cheapest gates first: the only cost paid on an ordinary page turn is the settings read
  // and (once past it) one subtract-and-compare. The deck file is not touched until the
  // interval has actually elapsed.
  if (inlineReviewIntervalMinutes() == 0) return false;
  if (automaticPageTurnActive) return false;  // hands-free reading is not interrupted
  if (!epub || !section || pendingPageJump.has_value()) return false;
  if (RenderLock::peek()) return false;
  // No clock means no schedule: nothing could be saved. Leave the deck alone and let the
  // reader-menu review run it as practice.
  if (!halClock.isAvailable()) return false;
  if (!inlineReviewThresholdReached()) return false;

  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  if (!halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute)) return false;
  const uint32_t today = readingHistoryDayIndex(year, month, day);

  // A same-day check (a word looked up a while ago today) can carry a review on its own.
  uint16_t dueCheck = 0;
  const bool checkDue = SETTINGS.flashcardTodayWords() > 0 && FlashcardDeck::hasDueSameDayCheck(millis()) &&
                        FlashcardDeck::dueSameDayChecks(epub->getCachePath(), millis(), &dueCheck, 1) > 0;
  if (!checkDue && !FlashcardDeck::hasReadyCards(epub->getCachePath(), today)) {
    // Nothing ready. Restart the clock anyway, otherwise this re-reads the deck file on
    // every subsequent page turn for as long as no card is ready. Not a skip:
    // the user declined nothing, so the interval must not stretch.
    recordInlineReview(/*skipped=*/false);
    return false;
  }

  constexpr size_t kCardCount = sizeof(CrossPointSettings::FC_INLINE_CARDS) / sizeof(uint8_t);
  const uint8_t cardIdx = SETTINGS.flashcardInlineCardsIdx < kCardCount ? SETTINGS.flashcardInlineCardsIdx : 0;
  const uint8_t cards = CrossPointSettings::FC_INLINE_CARDS[cardIdx];
  const bool started = startActivityForResultNoThrow<FlashcardReviewActivity>(
      [this](const ActivityResult& res) {
        // A skip lengthens the interval for the rest of the session; a completed review --
        // including a partial one, which the review screen reports as not-skipped -- just
        // restarts the clock at the current length. A cancelled result should not happen
        // (inline mode always sets a FlashcardReviewResult) but is treated as a skip to be safe.
        const auto* fc = std::get_if<FlashcardReviewResult>(&res.data);
        const bool skipped = res.isCancelled || !fc || fc->skipped;
        recordInlineReview(skipped);
        // Report the tally as a toast over the page rather than a summary screen. Nothing to
        // report if no card was actually graded (an immediate Back), so stay silent there.
        if (fc && fc->reviewed > 0) {
          if (fc->mastered > 0) {
            snprintf(inlineReviewMessage_, sizeof(inlineReviewMessage_), tr(STR_FC_REVIEW_TALLY_MASTERED),
                     static_cast<int>(fc->correct), static_cast<int>(fc->reviewed), static_cast<int>(fc->mastered));
          } else {
            snprintf(inlineReviewMessage_, sizeof(inlineReviewMessage_), tr(STR_FC_REVIEW_TALLY),
                     static_cast<int>(fc->correct), static_cast<int>(fc->reviewed));
          }
          showInlineReviewMessage = true;
          inlineReviewMessageTime = millis();
        }
        // Swallow the answering button's release so it doesn't bleed into a page turn / Back
        // on the resumed reader (same guard the sync prompts use).
        suppressPageTurnUntilRelease_ = true;
        ignoreBackUntilRelease = true;
        requestUpdate();
      },
      renderer, mappedInput, epub->getCachePath(), cards, inlineReviewEffectiveMinutes(), inlineReviewSkippedMinutes());
  if (started) {
    // Same-page round trip: freeze the marker dwell and fold the open visible segment, so the
    // review's own time is excluded and the page keeps the reading time already accrued on it.
    // The same pair the reader menu and word-select launches use. After the push, not before:
    // an OOM failure falls through to an ordinary page turn, which must not find
    // preserveMarkerDwell_ armed against a genuinely new page.
    pauseMarkerDwell();
    accumulateVisibleSegment();
  }
  return started;
}

void EpubReaderActivity::recordSyncPromptSkip() {
  // Stamp the odometer at the moment of Skip and persist, so the deferral survives a
  // Skip-then-sleep then a later open (the open prompt reloads stats from SD).
  readingStats.lastSyncPromptSkipSeconds = readingTotalSeconds();
  if (epub) {
    readingStats.save(epub->getCachePath());
  }
}

bool EpubReaderActivity::wantsManualSleepPrompt() const {
  // The session summary, or the opt-in sync prompt (needs credentials and the reading threshold).
  return sessionSummaryPending() || (SETTINGS.syncPromptOnSleep && epub && !pluginDocument &&
                                     KOREADER_STORE.hasCredentials() && syncPromptThresholdReached());
}

bool EpubReaderActivity::onManualSleepRequested() {
  // Summary first; its Done goes on to the sync prompt, or to sleep. A session too short for a
  // summary goes straight there.
  if (showSessionSummary(
          [this] {
            if (!showSleepSyncPrompt()) APP_STATE.requestManualSleep = true;
          },
          /*forSleep=*/true)) {
    return true;
  }
  return showSleepSyncPrompt();  // false: the main loop sleeps normally
}

bool EpubReaderActivity::showSleepSyncPrompt() {
  if (!(SETTINGS.syncPromptOnSleep && epub && !pluginDocument && KOREADER_STORE.hasCredentials() &&
        syncPromptThresholdReached())) {
    return false;
  }

  // Take over the gesture: ask Sync / Skip / Cancel before sleeping. The reader stays on the
  // stack and resumes to run this result handler after the prompt is dismissed.
  //   Cancel (Back)  -> abort the sleep, stay reading
  //   Skip   (Left)  -> sleep now, no sync
  //   Sync   (Right) -> sync then deep-sleep on success
  startActivityForResultNoThrow<ChoicePromptActivity>(
      [this](const ActivityResult& res) {
        if (res.isCancelled) {
          // Cancel: don't sleep. Swallow the answering button's release so it
          // doesn't bleed into a page turn / Back on the resumed reader.
          suppressPageTurnUntilRelease_ = true;
          ignoreBackUntilRelease = true;
          return;
        }
        const auto* menu = std::get_if<MenuResult>(&res.data);
        if (menu && menu->action == ChoicePromptActivity::ACTION_PRIMARY) {
          // Sync -> hand off; KOReaderSyncActivity deep-sleeps on success (sleepWhenDone).
          // If the pre-sync save failed, don't strand the user awake — sleep anyway.
          if (!launchKoSync(/*sleepWhenDone=*/true)) {
            APP_STATE.requestManualSleep = true;
          }
          return;
        }
        // Skip -> sleep now, no sync. Defer the next prompt by a full
        // interval (survives this sleep + the next open).
        recordSyncPromptSkip();
        APP_STATE.requestManualSleep = true;
      },
      renderer, mappedInput, tr(STR_SYNC_BEFORE_SLEEP), tr(STR_SYNC_BEFORE_SLEEP_BODY), tr(STR_SYNC));
  return true;
}

void EpubReaderActivity::showOpenSyncPrompt() {
  // Reader stays on the stack and resumes to run this handler after the prompt is dismissed.
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this](const ActivityResult& res) {
        if (res.isCancelled) {
          // Skip: keep reading. Defer the next prompt by a full interval so it doesn't
          // re-fire on the next open while still over the sync gate.
          recordSyncPromptSkip();
          // Swallow the answering button's release so it doesn't bleed into a page turn /
          // Back on the resumed reader.
          suppressPageTurnUntilRelease_ = true;
          ignoreBackUntilRelease = true;
          return;
        }
        // Sync → let the user pick what to sync first (same as the reader-menu Sync
        // path), then launch the matching scope and return to the reader (no sleep).
        // On Back at the scope picker, stay reading without launching.
        startActivityForResultNoThrow<SyncScopeSelectionActivity>(
            [this](const ActivityResult& scopeRes) {
              if (scopeRes.isCancelled) {
                ignoreBackUntilRelease = true;  // same Back-release swallow as the menu path
                return;
              }
              if (const auto* scopeResult = std::get_if<SyncScopeResult>(&scopeRes.data)) {
                launchKoSync(/*sleepWhenDone=*/false, scopeResult->scope);
              }
            },
            renderer, mappedInput);
      },
      renderer, mappedInput, tr(STR_SYNC_BEFORE_READING), tr(STR_SYNC_BEFORE_READING_BODY), tr(STR_SKIP), tr(STR_SYNC));
}

bool EpubReaderActivity::showReviewPrompt() {
  if (!epub) return false;
  // Without a clock no card is scheduled and Later could not be timed.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  if (!halClock.isAvailable() || !halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute)) return false;
  const uint32_t today = readingHistoryDayIndex(year, month, day);
  const uint32_t nowMin = today * 1440u + hour * 60u + minute;

  // "<wait> <laters>": a local minute stamp with no prompt before it, then how many times Later
  // was pressed since the last graded review. A stamp more than a day ahead was written under a
  // wrong clock and is ignored, or it could silence the prompt for years.
  std::string askPath = epub->getCachePath() + "/flashcard_ask.txt";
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

  // The session Review would start: new words first, the rest from ready cards (buildSession).
  const FlashcardDeck::Stats stats = FlashcardDeck::computeStats(epub->getCachePath(), today);
  const int size = SETTINGS.flashcardSessionSize();
  const int fresh = FlashcardDeck::newWordQuota(size, stats.boxHist[FlashcardDeck::LEARNING_BOX], stats.inboxReady,
                                                SETTINGS.flashcardLearningLimit());
  const int cards = fresh + std::min(size - fresh, stats.ready);
  SdDebugLog::log("ERS", "review ask cards=%d new=%d ready=%d laters=%u", cards, fresh, stats.ready,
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
        // Either answer waits the Ask Again After time before the next offer; Later also counts.
        const auto save = [askPath](const uint32_t wake, const uint32_t count) {
          char line[24];
          snprintf(line, sizeof(line), "%u %u", static_cast<unsigned>(wake), static_cast<unsigned>(count));
          Storage.writeFile(askPath.c_str(), String(line));
        };
        suppressPageTurnUntilRelease_ = true;
        ignoreBackUntilRelease = true;
        if (res.isCancelled) {
          save(wakeMin, laters + 1);
          requestUpdate();
          return;
        }
        save(wakeMin, laters);
        auto review = makeUniqueNoThrow<FlashcardReviewActivity>(renderer, mappedInput, epub->getCachePath());
        if (!review) {
          LOG_ERR("EPUB", "OOM: FlashcardReviewActivity");
          requestUpdate();
          return;
        }
        askReviewGraded_ = false;
        review->startOnEnter(&askReviewGraded_);
        startActivityForResult(std::move(review), [this, save, wakeMin](const ActivityResult&) {
          // A graded card is a real review: the Later count starts over.
          if (askReviewGraded_) save(wakeMin, 0);
          ignoreBackUntilRelease = true;
          requestUpdate();
        });
      },
      renderer, mappedInput, tr(STR_FC_ASK_TITLE), body, laterLabel, tr(STR_FC_ASK_REVIEW), /*requireChoice=*/true);
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
  std::optional<uint32_t> offset;
  if (verticalSection && spineIndex == currentSpineIndex && currentPage >= 0 &&
      currentPage < verticalSection->pageCount) {
    offset = verticalSection->getVisibleTextOffsetForPage(currentPage);
  }
  if (section && spineIndex == currentSpineIndex && currentPage >= 0 && currentPage < section->pageCount) {
    offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage));
  }
  const bool ok = EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount, offset);
  if (ok) {
    // Track what is now persisted so the debounce knows when the on-SD position is current.
    lastSavedSpine_ = spineIndex;
    lastSavedPage_ = currentPage;
    turnsSinceProgressSave_ = 0;
  }
  return ok;
}

void EpubReaderActivity::maybeSaveProgress(int spineIndex, int currentPage, int pageCount) {
  // Unchanged position (e.g. a resume re-render after the position was already saved): nothing to do.
  if (spineIndex == lastSavedSpine_ && currentPage == lastSavedPage_) return;
  const uint8_t idx = SETTINGS.progressSaveIntervalIdx;
  constexpr size_t kCount = sizeof(CrossPointSettings::PROGRESS_SAVE_PAGES) / sizeof(uint16_t);
  const uint16_t interval = CrossPointSettings::PROGRESS_SAVE_PAGES[idx < kCount ? idx : 0];
  // ++turns then compare: interval 1 saves every change (legacy behaviour). A resume re-render
  // while already dirty can over-count by one, which only makes the next save happen sooner —
  // the safe direction (less potential page loss, marginally more wear).
  if (++turnsSinceProgressSave_ >= interval) {
    saveProgress(spineIndex, currentPage, pageCount);  // resets the counter + last-saved tracking
  }
}
void EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft) {
  const ReaderUtils::ReaderRefreshScope readerRefresh;
  const auto t0 = millis();
  lastPageUsedGrayscale = false;  // cleared here; set below if grayscale pass runs
  // Image residue (set below once a large image is on the glass) needs the HALF cleanup only when
  // another page replaces it. Re-rendering the same page (closing the toolbar, leaving word
  // select) diffs against the same image and stays FAST.
  const uint32_t pageKey =
      (static_cast<uint32_t>(currentSpineIndex) << 16) | static_cast<uint16_t>(section->currentPage);
  if (imageResiduePageKey_ != NO_IMAGE_RESIDUE && imageResiduePageKey_ != pageKey) {
    pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
    imageResiduePageKey_ = NO_IMAGE_RESIDUE;
  }

  // The image pixel-cache RAM slot (#2611) lives for exactly one page render (it
  // feeds the BW double-refresh and every grayscale band pass); release it on
  // every exit path so nothing stays resident across page turns.
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  // Propagate the image-dither choice (Display > Image Dither) to the renderer
  // so ImageBlock picks the dither field. EPUB images decode in JPEG blocks, so
  // error-diffusion isn't possible there — imageDitherBlueNoise() maps it to
  // blue noise (the best ordered field) for EPUB.
  renderer.setImageDitherMode(SETTINGS.imageDither);
  renderer.setImageToneGamma(static_cast<uint8_t>(SETTINGS.imageToneGammaX100()));

  // Text AA mode (X4): Off = 1-bit images + black text; Antialiased = grey images +
  // grey (AA) text; Sharp = grey images + true-black text. Images are 1-bit in Off
  // mode and with Images set to Black & White; text contributes grey to the grayscale planes only in Antialiased mode.
  const uint8_t aaMode = SETTINGS.getReaderTextAntiAliasing();
  const bool bwImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW;
  // EEGO A4 included: its overlay gray levels crush photo shadows, the 1-bit halftone keeps them.
  const bool oneBitImages = oneBitImagePanel(renderer);
  // EEGO A4 and X4 Pro, Images = Gray: a page with a picture is painted with the panel's 4-gray
  // image waveform instead (absolute planes; slow, flashes black twice).
  static constexpr int16_t IMAGE_LARGE_MIN_PX = 64;  // see hasLargeImage below
  const bool absoluteImagePage = ReaderUtils::absoluteGrayImagePage(renderer, page->hasImages());
  renderer.setOneBitImages(!absoluteImagePage &&
                           (oneBitImages || aaMode == CrossPointSettings::TEXT_AA_OFF || bwImages));
  renderer.setTextAntiAlias(aaMode == CrossPointSettings::TEXT_AA_ANTIALIASED);

  // Font prewarm: scan pass accumulates text, then prewarm, then real render
  auto* fcm = renderer.getFontCacheManager();
  auto scope = fcm->createPrewarmScope();
  page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);  // scan pass
  // Scan the status bar too: a CJK book or chapter title redirected to the SD fallback font
  // joins this page's single batch prewarm instead of triggering its own SD pass after the
  // scope ends. Guarded because renderStatusBar() dereferences section unconditionally.
  if (section) renderStatusBar();
  scope.endScanAndPrewarm();
  const auto tPrewarm = millis();

  // Force special handling for pages with images when anti-aliasing is on.
  // Not needed on X3: images render as a 1-bit halftone that survives the
  // grayscale text-AA pass untouched (gc bb cell preserves it), so the
  // image-blanking double-refresh dance below would only add a visible flash.
  // Grayscale (4-level) images must render via the grayscale pass on X4 even when
  // text anti-aliasing is OFF — otherwise the image falls back to 1-bit BW and
  // looks too dark. Text AA only governs whether *text* is antialiased. (X3 uses
  // a 1-bit image halftone, so it doesn't need the 4-level gray pass.)
  // 4-level grayscale images only exist when text AA is on (AA off => images are
  // 1-bit, drawn in the BW frame, needing no grayscale pass or blanking dance).
  // A "large" image (both dimensions >= this) is a real figure/photo. Small inline
  // icons, emoji, and thin dividers fall below it and must NOT force the next-page
  // ghost-clear HALF_REFRESH (their residue is negligible). Rendering still uses the
  // unconditional hasImages() path so even tiny icons draw correctly; only the
  // refresh-cadence forcing and the bookmark light-refresh gate on the size check.
  const bool hasLargeImage = page->hasLargeImages(IMAGE_LARGE_MIN_PX);

  lastPageHadImages = hasLargeImage;  // gates the bookmark light-refresh (see header)
  const bool grayImages = page->hasImages() && !renderer.oneBitImages();
  // Antialiased always runs the gray pass (text AA, even text-only pages). Sharp runs
  // it only for image pages — pure-text Sharp pages stay single-pass solid black.
  const bool doGrayscalePass = (aaMode == CrossPointSettings::TEXT_AA_ANTIALIASED) || grayImages;
  // X4 Pro text pages: the B/W base and the gray planes go out as one waveform. The EEGO A4
  // combines image pages too: its driver shows base and grays itself.
  const bool combinedGrayscaleBase = doGrayscalePass && (!page->hasImages() || BoardConfig::isEegoA4()) &&
                                     renderer.supportsStripGrayscale() && display.combinedGrayscaleBase();
  // Any grayscale image page must use the FAST_REFRESH blanking dance below
  // (even with text AA off): a HALF/FULL refresh sets the e-ink particles too
  // firmly for the following grayscale LUT to adjust, which washed image pages
  // out to near-white. So gate this on grayImages, not on text AA.
  bool imagePageWithAA = grayImages && !combinedGrayscaleBase;
  if (page->hasImages()) {
    SdDebugLog::log("ERS", "image page aa=%d imgMode=%d dither=%d oneBit=%d grayPass=%d combined=%d", aaMode,
                    SETTINGS.imageRendering, SETTINGS.imageDither, renderer.oneBitImages() ? 1 : 0,
                    doGrayscalePass ? 1 : 0, combinedGrayscaleBase ? 1 : 0);
  }

  // Whether any image on this page still needs decoding — gates the placeholder
  // pre-pass below (upstream #1003). Grayscale/refresh cadence still keys off
  // grayImages / hasLargeImage above.
  const bool pageHasImagesNeedingDecode = page->hasImages() && page->hasImagesNeedingDecode(renderer);

  // Grayscale-pass content selector (perf; upstream #2393's Page::renderImages()).
  // Antialiased: text contributes grey, so render the whole page each strip.
  // Sharp / images-only: text is already solid-black in the BW frame, so the
  // grayscale strips only need the images — skip the redundant text render.
  auto renderGrayscalePass = [&]() {
    if (aaMode == CrossPointSettings::TEXT_AA_ANTIALIASED) {
      page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
    } else {
      page->renderImages(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
    }
    // A4 replaces the whole frame with its gray planes, including the status bar.
    if (BoardConfig::isEegoA4()) renderStatusBar();
  };

  // Saved highlights sit on top of the freshly drawn page, on every BW pass that paints it.
  // The grayscale strips deliberately skip them, exactly as they skip the status bar: the mark
  // is solid black in the BW frame and needs no grey plane. The page key is the one the quote
  // was anchored with, so a chapter that has re-paginated since simply fails the match and
  // draws nothing.
  const auto drawPageMarks = [&]() {
    quoteOnThisPaint_ = false;
    // The term an index jump landed on, on that page only: any other page drawn ends it.
    if (indexTermMark_.active) {
      if (indexTermMark_.spine == currentSpineIndex && indexTermMark_.page == section->currentPage) {
        PageMarks::drawTermBox(renderer, *page, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop,
                               indexTermMark_.start, indexTermMark_.end);
      } else {
        indexTermMark_.active = false;
      }
    }
    const PageMarks::PageKey key = currentPageMarkKey();
    if (!key.valid) return;
    // A full table holds the chapter it was built in first; a new chapter needs its own.
    if (lookupMarksOverflow_ && lookupMarksSpine_ != currentSpineIndex) reloadLookupMarks();
    // This device's quotes, as the span resolver placed them: a quote a re-flow pushed across a
    // page break is drawn on both pages, from where its text is now.
    refreshBookmarkSpans();
    const int curPage = section->currentPage;
    const auto& marks = BOOKMARKS.getBookmarks();
    PageMarks::QuotePlacement placements[MAX_BOOKMARK_SPANS];
    size_t placementCount = 0;
    for (uint8_t i = 0; i < bookmarkSpanCount_; i++) {
      const BookmarkSpan& s = bookmarkSpans_[i];
      if (!s.quote || s.bmIndex >= marks.size()) continue;
      PageMarks::QuotePlacement& q = placements[placementCount++];
      q.snippet = marks[s.bmIndex].snippet;
      q.onThisPage = curPage >= s.startPage && curPage <= s.endPage;
      q.start = curPage == s.startPage ? s.startIndex : 0;
      q.end = curPage == s.endPage ? s.endIndex : UINT16_MAX;
    }
    // A quote found by its text (one saved before a re-flow) counts too: the status bar's quote
    // mark follows what is drawn.
    const bool drewQuote =
        PageMarks::drawForPage(renderer, *page, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop,
                               key.spineIndex, key.pageProgress, key.pageCount, key.chapterHash, key.pageNumber,
                               key.markPageCount, INT16_MIN, INT16_MAX, placements, placementCount);
    if (SETTINGS.quoteHighlightStyle != CrossPointSettings::QUOTE_STYLE_OFF) {
      quoteOnThisPaint_ = drewQuote;
      for (size_t i = 0; i < placementCount; i++) quoteOnThisPaint_ |= placements[i].onThisPage;
    }
    // Bookmark marks sit in the left margin, clear of the text and inside the viewable area. The
    // blocks are as bold as the margin allows, leaving a pixel before the text.
    const int viewableLeft = orientedMarginLeft - SETTINGS.getReaderScreenMargin();
    const int barX = std::max(viewableLeft, orientedMarginLeft - 7);
    const int blockWidth = std::clamp(orientedMarginLeft - 1 - barX, 2, 5);
    const int cur = section->currentPage;
    paintedMarginMark_ = pageHasMarginMark();
    for (uint8_t i = 0; i < bookmarkSpanCount_; i++) {
      const BookmarkSpan& s = bookmarkSpans_[i];
      if (s.quote || s.textless || s.returnMark || cur < s.startPage || cur > s.endPage) continue;
      const bool startsHere = cur == s.startPage;
      const bool endsHere = cur == s.endPage && s.endIndex != UINT16_MAX;
      PageMarks::drawBookmarkSpan(renderer, *page, SETTINGS.getReaderFontId(), orientedMarginTop, barX,
                                  startsHere ? s.startIndex : 0, endsHere ? s.endIndex : UINT16_MAX, startsHere,
                                  endsHere, s.hasLength, blockWidth);
    }
  };

  // No automatic ghost-clear flash on image page turns — the power-button manual
  // refresh (HALF clear + re-render) is the ghost-clear tool when the user wants it.

  // Placeholder pre-pass (upstream #1003): show text + image-placeholder boxes with a
  // FAST_REFRESH immediately so the reader isn't blank while images decode. clearScreen()
  // wipes the framebuffer; the normal render/grayscale flow below then repaints for real.
  // PSRAM boards decode a page's picture in about the time this extra refresh takes, so there
  // it would only delay the finished page.
#ifdef BOARD_HAS_PSRAM
  constexpr bool kPlaceholderPass = false;
#else
  constexpr bool kPlaceholderPass = true;
#endif
  if (kPlaceholderPass && pageHasImagesNeedingDecode) {
    page->renderWithImagePlaceholders(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
    drawPageMarks();
    renderStatusBar();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    renderer.clearScreen();
  }

  page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
  drawPageMarks();
  renderStatusBar();
  // An image ran out of heap and loop() is about to free memory and draw the page again: this
  // frame would only push its empty box to the panel, at the cost of a refresh.
  if (ImageBlock::heapRetryQueued()) {
    SdDebugLog::log("ERS", "frame held for image retry spine=%d page=%d", currentSpineIndex, section->currentPage);
    return;
  }
  const auto tBwRender = millis();

  if (absoluteImagePage) {
    deferNextPageDisplay_ = false;
    // Absolute planes carry the whole screen: every level of every pixel, text and status bar
    // included (text draws solid black in them).
    bool painted = renderer.displayGrayscaleBase(renderer.imageGrayMode());
    if (painted) {
      for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        renderer.clearScreen(0xFF);
        renderer.setRenderMode(plane);
        page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
        drawPageMarks();
        renderStatusBar();
        if (plane == GfxRenderer::GRAYSCALE_LSB) {
          renderer.copyGrayscaleLsbBuffers();
        } else {
          renderer.copyGrayscaleMsbBuffers();
        }
      }
      renderer.displayGrayBuffer();
      renderer.setRenderMode(GfxRenderer::BW);
      // Later overlays (menus, word select) draw over the B/W page, not the last plane.
      renderer.clearScreen();
      page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
      drawPageMarks();
      renderStatusBar();
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    // The 4-gray paint drives every pixel, so it counts as the periodic clean; the next page
    // still takes a clean pass to clear the picture's gray charge.
    pagesUntilFullRefresh = SETTINGS.getEffectiveRefreshFrequency();
    statsCheckpointPending = true;
    imageResiduePageKey_ = pageKey;
    lastPageUsedGrayscale = painted;
    SdDebugLog::log("ERS", "image page gray=absolute ok=%d night=%d ms=%lu", painted ? 1 : 0,
                    renderer.isInverted() ? 1 : 0, millis() - tBwRender);
    return;
  }

  // A gloss page turn on a text page: word-select pushes this frame with its box (no gray pass:
  // that screen is black and white; the reader repaints in full when it closes).
  if (!page->hasImages()) {
    cleanRefreshForNightQuotes(pageKey);
    if (deferPageToWordSelect()) return;
  } else {
    deferNextPageDisplay_ = false;
  }

  if (imagePageWithAA) {
    // Double FAST_REFRESH with selective image blanking (pablohc's technique):
    // HALF_REFRESH sets particles too firmly for the grayscale LUT to adjust.
    // Instead, blank only the image area and do two fast refreshes.
    // Step 1: Display page with image area blanked (text appears, image area white)
    // Step 2: Re-render with images and display again (images appear clean)
    int16_t imgX, imgY, imgW, imgH;
    if (page->getImageBoundingBox(imgX, imgY, imgW, imgH)) {
      // Port of upstream #2747 (X4 AA image path only; X3 never reaches here since
      // imagePageWithAA is false). When a full scrub is due -- returning from
      // KOReader sync / wake / cold boot (pagesUntilFullRefresh == FORCE_FULL, set
      // by ReaderActivity::initialRefreshCountdown), or the periodic maintenance
      // page -- the double-FAST dance below would otherwise run straight over the
      // retained frame (e.g. the sync "Progress found" screen), leaving the old UI
      // mixed under the image. Lay a clean HALF base first. The gate mirrors
      // displayWithRefreshCycle's maintenance check, so the "Refresh: Never"
      // (DISABLED) sentinel is excluded and does not force a base pass.
      const bool cleanImageBasePending =
          pagesUntilFullRefresh != CrossPointSettings::REFRESH_COUNTDOWN_DISABLED && pagesUntilFullRefresh <= 1;
      if (cleanImageBasePending) {
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      }
      renderer.fillRect(imgX + orientedMarginLeft, imgY + orientedMarginTop, imgW, imgH, false);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);

      // Re-render page content to restore images into the blanked area
      // Status bar is not re-rendered here to avoid reading stale dynamic values (e.g. battery %)
      page->render(renderer, SETTINGS.getReaderFontId(), orientedMarginLeft, orientedMarginTop);
      drawPageMarks();
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    } else {
      // No image bounding box (e.g. full-page image): still use FAST_REFRESH, not
      // HALF — a HALF/FULL refresh sets the e-ink particles too firmly for the
      // grayscale pass that follows, washing the page out to near-white.
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    // The image's own page is handled above and doesn't count toward the full
    // refresh cadence. But the grayscale pass below leaves gray charge in the
    // image region that a plain fast diff on the *next* page can't clear, so
    // text there ghosts gray (#2190). Force the next ordinary page onto the
    // HALF ghost-cleanup path, which drives every pixel to its target
    // regardless of residue. Only large images leave enough residue to warrant
    // this — small icons/emoji skip it (no needless refresh on the next page).
    if (hasLargeImage) imageResiduePageKey_ = pageKey;
  } else {
    // Full-refresh pages double as reading-time checkpoints: the 1-2s HALF_REFRESH
    // masks the stats SD writes. loop() (main task) performs the actual commit.
    cleanRefreshForNightQuotes((static_cast<uint32_t>(currentSpineIndex) << 16) |
                               static_cast<uint16_t>(section->currentPage));
    if (pagesUntilFullRefresh <= 1) {
      statsCheckpointPending = true;
    }
    // The strip grayscale pass below writes planes over this base, so tell the
    // helper when the panel needs its controller-specific grayscale base (X3).
    if (combinedGrayscaleBase) {
      ReaderUtils::displayBaseWithRefreshCycle(renderer, pagesUntilFullRefresh);
    } else {
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, /*async=*/false,
                                           /*grayscaleFollows=*/doGrayscalePass && renderer.supportsStripGrayscale());
    }
    // Halftone image residue: 1-bit halftone dots leave charge that FAST_REFRESH
    // can't fully clear on the next page. Force HALF on the next page to drive every
    // pixel to its target — same fix as the X4 grayscale residue path above. Applies
    // to every panel that renders images as a halftone, not just the X3.
    if (hasLargeImage && oneBitImagePanel(renderer)) imageResiduePageKey_ = pageKey;
  }
  const auto tDisplay = millis();

  // The 4-level gray planes (ReaderUtils::paintGrayPlanes): a strip panel re-renders the page per
  // band into a small scratch and keeps the BW framebuffer, so no full-frame storeBwBuffer is
  // needed; renderCharImpl culls out-of-band glyphs, so each band costs close to one render.
  // Both text (drawPixel) and images (DirectPixelWriter) honor the active strip target.
  if (doGrayscalePass) {
    lastPageUsedGrayscale = true;
    // Images keep every gray level on panels that otherwise render the text overlay with fewer.
    struct FullToneScope {
      ~FullToneScope() { display.setOverlayFullTone(false); }
    } fullToneScope;
    display.setOverlayFullTone(grayImages);
    const bool painted = ReaderUtils::paintGrayPlanes(
        renderer, [](void* ctx) { (*static_cast<decltype(renderGrayscalePass)*>(ctx))(); }, &renderGrayscalePass,
        /*textOnly=*/!page->hasImages());
    // The combined base is still deferred when the planes could not be painted: flush it so the
    // page reaches the panel in B/W.
    if (!painted && combinedGrayscaleBase) renderer.cleanupGrayscaleWithFrameBuffer();
    const auto tEnd = millis();
    LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums gray=%lums total=%lums strip=%d ok=%d",
            tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - tDisplay, tEnd - t0,
            static_cast<int>(renderer.supportsStripGrayscale()), static_cast<int>(painted));
  } else {
    // No anti-aliasing: BW frame already displayed above, no grayscale to render.
    const auto tEnd = millis();
    LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
            tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
  }
}

void EpubReaderActivity::renderStatusBar() const {
  // Calculate progress in book. Use the estimated total while a giant spine is still building so
  // "page X of Y" and the progress bar don't read off the small build watermark.
  const int currentPage = pageIndex() + 1;
  const float pageCount = pageTotal();
  const float sectionChapterProg = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) : 0;
  if (statusBarSpine_ != currentSpineIndex) {
    // Same arithmetic as Epub::calculateProgress, split so only the page fraction varies per paint.
    const size_t bookSize = epub->getBookSize();
    const size_t prevSize = currentSpineIndex >= 1 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
    const size_t curSize = epub->getCumulativeSpineItemSize(currentSpineIndex) - prevSize;
    statusBarChapterStart_ = bookSize ? static_cast<float>(prevSize) / static_cast<float>(bookSize) : 0.0f;
    statusBarChapterShare_ = bookSize ? static_cast<float>(curSize) / static_cast<float>(bookSize) : 0.0f;
    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    statusBarChapterTitle_ = tocIndex != -1 ? epub->getTocItem(tocIndex).title : std::string(tr(STR_UNNAMED));
    statusBarSpine_ = currentSpineIndex;
  }
  const float bookProgress = (statusBarChapterStart_ + sectionChapterProg * statusBarChapterShare_) * 100;

  ReaderStatusBarContent content;
  content.bookProgress = bookProgress;
  content.currentPage = currentPage;
  content.pageCount = static_cast<int>(pageCount);
  // The section is still building, so the page total is a smoothed estimate ("~" before it).
  content.pageCountEstimated = (section && section->isBuilding()) || (verticalSection && verticalSection->isBuilding());

  std::string autoTurn;
  if (automaticPageTurnActive) {
    autoTurn = tr(STR_AUTO_TURN_ENABLED) + std::to_string(60 * 1000 / pageTurnDuration);
    content.autoTurnLabel = autoTurn.c_str();
    // An empty text lane (progress bar only, or nothing): lift the label into the band.
    const int statusBarHeight = UITheme::getStatusBarHeight();
    if (statusBarHeight == 0 || statusBarHeight == UITheme::getProgressBarHeight()) {
      content.textYOffset = UITheme::getInstance().getMetrics().statusBarVerticalMargin;
    }
  }

  // The printed book's page number: its own slot when one holds it, else it leads the titles.
  const char* printed = automaticPageTurnActive ? nullptr : printedPageLabel();
  content.printedPage = printed;
  std::string chapterTitle = statusBarChapterTitle_;
  std::string bookTitle = bookDisplayTitle(epub->getPath(), epub->getTitle());
  if (printed && !SETTINGS.topStatusBar.contains(ReaderStatusBarItem::PrintedPage) &&
      !SETTINGS.bottomStatusBar.contains(ReaderStatusBarItem::PrintedPage)) {
    char prefix[PageList::LABEL_LEN + 16];
    snprintf(prefix, sizeof(prefix), tr(STR_PRINTED_PAGE_FMT), printed);
    chapterTitle = std::string(prefix) + "  \xC2\xB7  " + chapterTitle;
    bookTitle = std::string(prefix) + "  \xC2\xB7  " + bookTitle;
  }
  content.chapterTitle = chapterTitle.c_str();
  content.bookTitle = bookTitle.c_str();

  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Top, content);

  const bool hasSection = pageTotal() > 0 && hasPage();
  // Split by type so a page can show both the bookmark tab and the quote glyph.
  const int pointIndex = hasSection ? markIndexOnCurrentPage(false) : -1;
  content.bookmarked = pointIndex >= 0;
  content.quoted = hasSection && (quoteOnThisPaint_ || markIndexOnCurrentPage(true) >= 0);
  content.returnMark = content.bookmarked && BOOKMARKS.getBookmarks()[pointIndex].returnMark;
  content.translatedMark = hasSection ? translationCoverageForPage() : 0;
  // After following a link a way back exists (Back, the Home key, or a tap on this band).
  content.backLabel = canJumpBack() || cardBackIndex_ >= 0 ? tr(STR_BACK) : nullptr;
  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Bottom, content);
}

const char* EpubReaderActivity::printedPageLabel() const {
  if (!epub || !section || verticalSection || !hasPage() || !epub->hasPageList()) return nullptr;
  const int count = section->pageCount;
  if (printedPagesSpine_ != currentSpineIndex || printedPagesSection_ != section.get() || printedPagesCount_ != count) {
    printedPagesSpine_ = currentSpineIndex;
    printedPagesSection_ = section.get();
    printedPagesCount_ = count;
    printedPages_.clear();
    printedPageBefore_[0] = '\0';
    std::vector<PageList::Record> records;
    PageList::Record before{};
    if (PageList::loadSpine(epub->getCachePath(), currentSpineIndex, records, before)) {
      if (before.spine >= 0) memcpy(printedPageBefore_, before.label, sizeof(printedPageBefore_));
      if (!records.empty()) {
        std::vector<const char*> ids;
        std::vector<uint16_t> pages(records.size());
        ids.reserve(records.size());
        for (const auto& record : records) ids.push_back(record.anchor);
        section->findAnchors(ids.data(), ids.size(), pages.data());
        printedPages_.reserve(records.size());
        for (size_t i = 0; i < records.size(); ++i) {
          if (pages[i] == UINT16_MAX) continue;  // not built yet, or an id the layout dropped
          PrintedPage entry{pages[i], {}};
          memcpy(entry.label, records[i].label, sizeof(entry.label));
          printedPages_.push_back(entry);
        }
      }
    }
  }
  // The last printed page that starts on or before this screen. Lists run in reading order.
  const int page = pageIndex();
  const char* label = printedPageBefore_[0] ? printedPageBefore_ : nullptr;
  for (const auto& entry : printedPages_) {
    if (entry.page > page) break;
    label = entry.label;
  }
  return label;
}

void EpubReaderActivity::openGoToPrintedPage() {
  const char* current = printedPageLabel();
  startActivityForResultNoThrow<KeyboardEntryActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) {
          openReaderMenu();
          return;
        }
        const std::string label = std::get<KeyboardResult>(result.data).text;
        if (!jumpToPrintedPage(label)) {
          showMarkNotice(tr(STR_PAGE_NOT_FOUND));
          requestUpdate();
        }
      },
      renderer, mappedInput, tr(STR_GO_TO_PRINTED_PAGE), current ? std::string(current) : std::string(),
      PageList::LABEL_LEN - 1, InputType::Text);
}

bool EpubReaderActivity::jumpToPrintedPage(const std::string& label) {
  PageList::Record record{};
  if (!epub || !PageList::find(epub->getCachePath(), label.c_str(), record)) {
    LOG_DBG("ERS", "Printed page \"%s\" not in the page list", label.c_str());
    return false;
  }
  navigateToSpineAnchor(record.spine, record.anchor, /*savePosition=*/true, nullptr, record.label);
  return true;
}

// ---------------------------------------------------------------------------
// Toolbar reader menu
// ---------------------------------------------------------------------------

namespace {
// Text panel rows, by what they edit. Which of them a book shows, and in what order, is
// EpubReaderActivity::textRowId's list.
enum TextRowId : uint8_t {
  kTextRowFont,
  kTextRowSize,
  kTextRowSpacing,
  kTextRowAlign,
  kTextRowNight,
  kTextRowVertical,
  kTextRowFurigana,
  kTextRowLang,
  kTextRowMore,
};
// Every book: its type first, then how it is set. More opens a screen, so it stays last. Focus
// Reading lives in More (Text Settings); this panel offers Night Mode in its place.
constexpr TextRowId kLatinTextRows[] = {kTextRowFont,  kTextRowSize, kTextRowSpacing, kTextRowAlign,
                                        kTextRowNight, kTextRowLang, kTextRowMore};
// Japanese/Chinese: the layout choices right after spacing; alignment only for horizontal
// text.
constexpr TextRowId kCjkTextRows[] = {kTextRowFont,  kTextRowSize,  kTextRowSpacing, kTextRowVertical, kTextRowFurigana,
                                      kTextRowAlign, kTextRowNight, kTextRowLang,    kTextRowMore};
constexpr StrId kAlignIds[] = {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                               StrId::STR_BOOK_S_STYLE};
static_assert(std::size(kAlignIds) == CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT, "alignment labels");
}  // namespace

bool EpubReaderActivity::usesToolbarMenu() const {
#if FREEINK_CAP_TOUCH
  return SETTINGS.readerMenuStyle == CrossPointSettings::READER_MENU_TOOLBAR;
#else
  return false;
#endif
}

std::string EpubReaderActivity::currentChapterTitle() const {
  if (!epub) return "";
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) {
    return epub->getTocItem(tocIndex).title;
  }
  return tr(STR_UNNAMED);
}

int EpubReaderActivity::textPanelRows(uint8_t (&out)[kTextPanelMaxRows]) const {
  static_assert(std::size(kCjkTextRows) <= kTextPanelMaxRows && std::size(kLatinTextRows) <= kTextPanelMaxRows,
                "Text panel row cap");
  int n = 0;
  if (isCjkBook()) {
    // Alignment does nothing to vertical columns.
    const bool vertical = useVerticalText();
    for (const TextRowId id : kCjkTextRows) {
      if (id != kTextRowAlign || !vertical) out[n++] = id;
    }
  } else {
    for (const TextRowId id : kLatinTextRows) out[n++] = id;
  }
  return n;
}

int EpubReaderActivity::textRowId(const int row) const {
  uint8_t rows[kTextPanelMaxRows];
  const int n = textPanelRows(rows);
  return row >= 0 && row < n ? rows[row] : -1;
}

int EpubReaderActivity::textPanelRowCount() const {
  uint8_t rows[kTextPanelMaxRows];
  return textPanelRows(rows);
}

std::string EpubReaderActivity::textRowName(const int row) const {
  switch (textRowId(row)) {
    case kTextRowFont:
      return tr(STR_FONT);
    case kTextRowSize:
      return tr(STR_FONT_SIZE);
    case kTextRowSpacing:
      return tr(STR_LINE_SPACING);
    case kTextRowAlign:
      return tr(STR_PARA_ALIGNMENT);
    case kTextRowNight:
      return tr(STR_NIGHT_MODE);
    case kTextRowVertical:
      return tr(STR_VERTICAL_TEXT_LABEL);
    case kTextRowFurigana:
      return isChineseBook() ? tr(STR_PINYIN_LABEL) : tr(STR_FURIGANA_LABEL);
    case kTextRowLang:
      return tr(STR_TS_LANGUAGE);
    case kTextRowMore:
      return tr(STR_MORE_TEXT_SETTINGS);
    default:
      return "";
  }
}

std::string EpubReaderActivity::textRowValue(const int row) const {
  static constexpr StrId kFamily[] = {StrId::STR_NOTO_SANS};
  // Show what the PAGE is laid out from -- the per-book override -- so the panel
  // can never display a global the book is not using.
  const auto& ov = SETTINGS.getReaderOverride();
  switch (textRowId(row)) {
    case kTextRowFont:
      if (ov.sdFontFamilyName[0] != '\0') return ov.sdFontFamilyName;
      return I18N.get(kFamily[ov.fontFamily % CrossPointSettings::FONT_FAMILY_COUNT]);
    case kTextRowSize:
      return std::to_string(ov.fontPointSize) + " pt";
    case kTextRowSpacing:
      return I18N.get(LINE_SPACING_IDS[ov.lineSpacing % CrossPointSettings::LINE_COMPRESSION_COUNT]);
    case kTextRowAlign:
      return I18N.get(kAlignIds[ov.paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT]);
    case kTextRowLang:
      return I18N.get(BOOK_LANGUAGE_IDS[cjkPrefs.languageOverride % cjk::LANGUAGE_CHOICE_COUNT]);
    default:  // Vertical Text, Furigana and Night Mode draw a checkbox instead
      return "";
  }
}

// Live apply: persist, re-paginate, and let renderBook() redraw the page with
// the open panel back on top -- the book itself is the preview.
void EpubReaderActivity::applyTextSettingLive() {
  applyReaderTextSettings();
  discardOverlayPage();  // the stored page is laid out with the old settings
  holdOverlayInputUntilRedrawn();
  {
    RenderLock lock;
    showRelayoutPopup();
  }
  requestUpdate();
}

void EpubReaderActivity::holdOverlayInputUntilRedrawn() { overlayInputHeldSinceMs_.store(millis()); }

// Settings-style option pickers for the Text panel's enum rows. Every
// selection applies immediately to the page under the sheet.
// Persist a per-book override and make it live. Mirrors ReaderOptionsActivity::
// persistAndApply(); the reader's other text editor writes through the same file.
void EpubReaderActivity::commitBookOverride(CrossPointSettings::ReaderOverride& ov) {
  ov.active = true;
  SETTINGS.setReaderOverride(ov);
  if (epub && !ReaderSettingsIO::write(epub->getCachePath(), ov)) {
    LOG_ERR("EPUB", "Failed to persist per-book reader settings");
  }
}

void EpubReaderActivity::syncBookOverrideFromGlobals() {
  auto ov = SETTINGS.getReaderOverride();
  ov.fontFamily = SETTINGS.fontFamily;
  ov.fontPointSize = SETTINGS.fontPointSize;
  ov.lineSpacing = SETTINGS.lineSpacing;
  ov.paragraphAlignment = SETTINGS.paragraphAlignment;
  ov.hyphenationEnabled = SETTINGS.hyphenationEnabled;
  ov.paragraphSpacing = SETTINGS.paragraphSpacing;
  ov.paragraphIndent = SETTINGS.paragraphIndent;
  ov.screenMargin = SETTINGS.screenMargin;
  ov.screenMarginVertical = SETTINGS.screenMarginVertical;
  ov.wordSpacing = SETTINGS.wordSpacing;
  ov.characterSpacing = SETTINGS.characterSpacing;
  ov.textWeight = SETTINGS.textWeight;
  ov.embeddedStyle = SETTINGS.embeddedStyle;
  ov.publisherFonts = SETTINGS.publisherFonts;
  ov.textAntiAliasing = SETTINGS.textAntiAliasing;
  ov.focusReadingEnabled = SETTINGS.focusReadingEnabled;
  ov.inlineGlossEnabled = SETTINGS.dictInlineGlossEnabled;
  ov.swapWordSelectAxes = SETTINGS.swapWordSelectAxes;
  ov.dictLineSpacing = CrossPointSettings::ReaderOverride::DICT_LINE_SPACING_GLOBAL;
  ov.dictFontPointSize = CrossPointSettings::ReaderOverride::DICT_FONT_SIZE_GLOBAL;
  ov.dictCharacterSpacing = CrossPointSettings::ReaderOverride::DICT_CHAR_SPACING_GLOBAL;
  ov.otherDictFontPointSize = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  ov.otherDictLineSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  ov.otherDictCharSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  ov.dictParaSpacing = CrossPointSettings::ReaderOverride::DICT_PARA_SPACING_GLOBAL;
  ov.otherDictParaSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  static_assert(sizeof(ov.sdFontFamilyName) == sizeof(SETTINGS.sdFontFamilyName), "sdFontFamilyName size mismatch");
  strncpy(ov.sdFontFamilyName, SETTINGS.sdFontFamilyName, sizeof(ov.sdFontFamilyName) - 1);
  ov.sdFontFamilyName[sizeof(ov.sdFontFamilyName) - 1] = '\0';
  commitBookOverride(ov);
}

void EpubReaderActivity::showTextRowPopup(const int rowId) {
  switch (rowId) {
    case kTextRowSize: {
      // The point sizes the book's family actually ships (the size edited below is the book's too).
      const auto sizes = readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.getReaderOverride().sdFontFamilyName);
      if (sizes.empty()) return;
      std::vector<std::string> labels;
      labels.reserve(sizes.size());
      for (const uint8_t size : sizes) labels.push_back(std::to_string(size) + " pt");
      const uint8_t cur = snapToNearestPointSize(sizes, SETTINGS.getReaderOverride().fontPointSize);
      int curIdx = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        if (sizes[i] == cur) curIdx = static_cast<int>(i);
      }
      overlayPopup.show(StrId::STR_FONT_SIZE, labels, curIdx, [this, sizes](int idx) {
        if (idx < 0 || idx >= static_cast<int>(sizes.size())) return;
        auto ov = SETTINGS.getReaderOverride();
        ov.fontPointSize = sizes[idx];
        commitBookOverride(ov);
        applyTextSettingLive();
      });
      break;
    }
    case kTextRowSpacing:
      overlayPopup.show(StrId::STR_LINE_SPACING, LINE_SPACING_IDS, static_cast<int>(std::size(LINE_SPACING_IDS)),
                        SETTINGS.getReaderOverride().lineSpacing % CrossPointSettings::LINE_COMPRESSION_COUNT,
                        [this](int idx) {
                          auto ov = SETTINGS.getReaderOverride();
                          ov.lineSpacing = static_cast<uint8_t>(idx);
                          commitBookOverride(ov);
                          applyTextSettingLive();
                        });
      break;
    case kTextRowAlign:
      overlayPopup.show(StrId::STR_PARA_ALIGNMENT, kAlignIds, static_cast<int>(std::size(kAlignIds)),
                        SETTINGS.getReaderOverride().paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT,
                        [this](int idx) {
                          auto ov = SETTINGS.getReaderOverride();
                          ov.paragraphAlignment = static_cast<uint8_t>(idx);
                          commitBookOverride(ov);
                          applyTextSettingLive();
                        });
      break;
    default:
      return;
  }
  paintOverlayPopup();
}

void EpubReaderActivity::discardOverlayPage() {
  if (!overlayPageStored) return;
  renderer.discardStoredBwBuffer();
  overlayPageStored = false;
}

void EpubReaderActivity::openOverlay(Overlay target) {
  mappedInput.resetHomeButtonInput();
  // Held for the whole transition: a page render still running would otherwise see the new
  // overlay in finishPageRender, paint it itself, and leave it in the framebuffer this
  // function snapshots as the clean page.
  // Probed first: it takes the render lock itself, which is not recursive.
  const bool pageHasImage = target == Overlay::More && pageHasViewableImage();
  RenderLock lock;
  const Overlay previous = overlay;
  overlay = target;
  // makeUniqueNoThrow, not make_unique: with -fno-exceptions a failed new
  // abort()s rather than returning null (AGENTS.md).
  if (!toolbarUi) toolbarUi = makeUniqueNoThrow<ReaderToolbarUi>(renderer);
  if (!toolbarUi) {
    LOG_ERR("EPUB", "OOM: ReaderToolbarUi");
    overlay = Overlay::None;
    return;
  }
  if (previous == Overlay::None) {
    toolbarUi->begin();
    overlayJumpMarked_ = false;
    // A mark on the page already showing would only take you here: no flag for it.
    if (hasPage()) dropJumpMarksAt(currentSpineIndex, pageIndex());
  }
  // Buttons show a cursor from the start; touch boards only once a button moves it.
  panelCursorShown = !mappedInput.hasTouch();
  switch (target) {
    case Overlay::Toolbar:
      focusedTool = 0;
      break;
    case Overlay::Contents: {
      panelIndex = currentTocIndex();
      // Fresh viewport opening on the current chapter, cursor shown or not.
      toolbarUi->nav().reset(panelIndex);
      toolbarUi->nav().top = panelIndex;
      break;
    }
    case Overlay::Text:
      panelIndex = 0;
      toolbarUi->nav().reset();
      break;
    case Overlay::More:
      panelIndex = 0;
      buildMoreActions(pageHasImage);
      toolbarUi->nav().reset();
      break;
    default:
      break;
  }
  panelHoldJumped = false;

  // The page is already on screen and still in the framebuffer, so paint the
  // chrome straight onto it and push one refresh. requestUpdate() would
  // re-render the whole page first: slow, and visibly wrong, since that repaint
  // lands before the overlay does.
  //
  // Refresh mode: FAST for every overlay paint, first open included. The AA
  // pass only grays glyph edges, and residue a FAST differential leaves under
  // the sheet has not shown in practice; it also self-heals on the
  // Xteink-class panels, whose close path re-renders the page. If text or
  // images ever visibly ghost through the chrome, restore a HALF cleanup on
  // the first open (see #2190 for the mechanism).
  if (hasPage() && !pageBufferStale) {
    if (previous == Overlay::None) {
      // Snapshot the clean page so stepping back from a panel to the toolbar
      // (and closing, where supported) can restore it without a re-render.
      overlayPageStored = renderer.storeBwBuffer();
    } else if (overlayPageStored) {
      // Overlay -> overlay: wipe the previous chrome (toolbar header, sheet,
      // progress row) back to the clean page so none of it shows around or
      // through the new sheet; re-store for the next transition. No baseline
      // resync: the glass still shows the old chrome, and the differential
      // must keep diffing against it to erase it.
      renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
      overlayPageStored = renderer.storeBwBuffer();
    }
    renderOverlay();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    requestUpdate();  // no page in the framebuffer: renderBook() draws the overlay once it is
  }
}

// Grayscale panels re-render to restore AA; other boards restore the B/W snapshot.
void EpubReaderActivity::closeOverlayToPage() {
  mappedInput.resetHomeButtonInput();
  // The render task may be drawing the overlay (finishPageRender) from toolbarUi.
  RenderLock lock;
  overlay = Overlay::None;
  overlayPopup.dismiss();  // an option picker cannot outlive its panel
  toolbarUi.reset();       // ~1 KB of interaction table + props, only needed while open
  if (BoardConfig::isEegoA4()) pagesUntilFullRefresh = 1;
  if (!xteinkClassPanel() && overlayPageStored) {
    // No baseline resync: the glass shows the chrome, and erasing it needs
    // the differential to keep diffing against the last pushed frame.
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }
  discardOverlayPage();
  requestUpdate();  // redraw the clean page
}

void EpubReaderActivity::renderOverlay() {
  if (!epub || !hasPage() || !toolbarUi) return;

  ReaderToolbarUi::Model model;
  // The toolbar's tool pill is the button-navigation cursor: tap-first (same
  // convention as the panel lists), it only shows once a button has moved it.
  // Panels override below: there the pill marks the open panel on every board.
  model.activeTool = (overlay == Overlay::Toolbar && !panelCursorShown) ? -1 : focusedTool;
  // Strings the model points at live here until render() returns.
  std::string chapterTitle, pageInfo;

  if (overlay == Overlay::Toolbar) {
    chapterTitle = currentChapterTitle();
    const int pageCount = pageTotal();
    const float chapterProgress =
        pageCount > 0 ? static_cast<float>(pageIndex() + 1) / static_cast<float>(pageCount) : 0.0f;
    const float bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress);
    pageInfo = std::to_string(pageIndex() + 1) + "/" + std::to_string(pageCount) + "   " +
               std::to_string(clampPercent(static_cast<int>(bookProgress * 100.0f + 0.5f))) + "%";
    model.chapterTitle = chapterTitle.c_str();
    model.pageInfo = pageInfo.c_str();
    model.progressPermille = static_cast<int>(bookProgress * 1000.0f + 0.5f);
    model.markCount = std::min(jumpMarkCount_, ReaderToolbarUi::kMaxMarks);
    for (int i = 0; i < model.markCount; ++i) model.markPermille[i] = savedPositions[jumpMarkCount_ - 1 - i].permille;
    toolbarUi->setModel(model);
    toolbarUi->render();
    return;
  }

  // Panels (Contents / Text / More): a bottom sheet over the page + button hints.
  model.panel = true;
  if (!mappedInput.hasTouch()) {
    model.bottomReserve = UITheme::getInstance().getMetrics().buttonHintsHeight;
  }
  // Tap-first: the cursor is only drawn once a button has moved it, so a
  // tapped row does not stay inverted after its action.
  model.selectedIndex = panelCursorShown ? panelIndex : -1;
  if (overlay == Overlay::Contents) {
    model.panelTitle = tr(STR_TOOL_CONTENTS);
    model.itemCount = epub->getTocItemsCount();
    model.rowText = [this](int i) {
      const auto item = epub->getTocItem(i);
      const int depth = item.level > 1 ? (item.level - 1) * 2 : 0;
      return std::string(depth, ' ') + item.title;
    };
  } else if (overlay == Overlay::Text) {
    model.panelTitle = tr(STR_TOOL_TEXT);
    model.itemCount = textPanelRowCount();
    model.rowText = [this](int i) { return textRowName(i); };
    model.rowValue = [this](int i) { return textRowValue(i); };
    model.rowCheckboxContext = this;
    model.rowCheckbox = [](void* ctx, int i, freeink::ui::ListItem& item) {
      const auto* self = static_cast<EpubReaderActivity*>(ctx);
      switch (self->textRowId(i)) {
        case kTextRowNight:
          GUI.setCheckboxRow(item, SETTINGS.screenInverted != 0);
          break;
        case kTextRowVertical:
          GUI.setCheckboxRow(item, self->cjkPrefs.verticalOn(self->bookScript(), self->epub->pageProgressionRtl()));
          break;
        case kTextRowFurigana:
          GUI.setCheckboxRow(item, self->cjkPrefs.furiganaOn());
          break;
        default:
          break;
      }
    };
  } else {
    model.panelTitle = tr(STR_TOOL_MORE);
    model.itemCount = static_cast<int>(moreItems.size());
    model.rowText = [this](int i) { return moreRowName(i); };
    model.rowValue = [this](int i) { return moreRowValue(i); };
    model.rowCheckboxContext = this;
    model.rowCheckbox = [](void* ctx, int i, freeink::ui::ListItem& item) {
      const auto* self = static_cast<EpubReaderActivity*>(ctx);
      using MA = EpubReaderMenuActivity::MenuAction;
      const auto action = self->moreItems[i].action;
      if (action == MA::FRONTLIGHT) GUI.setCheckboxRow(item, Frontlight.isOn());
    };
  }
  toolbarUi->setModel(model);
  toolbarUi->render();

  if (!mappedInput.hasTouch()) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
}

void EpubReaderActivity::handleOverlayInput() {
  if (!toolbarUi) return;
  // A setting change is laying the book out again. The panel on screen is about to be redrawn,
  // so a tap now would land on whatever row it hits in the old frame (Font, More) instead.
  if (const unsigned long heldSince = overlayInputHeldSinceMs_.load()) {
    if (millis() - heldSince < kOverlayInputHoldMaxMs) return;
    overlayInputHeldSinceMs_.store(0);
  }

  // A modal option picker over the panel owns all input while open.
  if (overlayPopup.isActive()) {
    overlayPopup.handleInput(mappedInput, [this] {
      if (overlayPopup.isActive()) {
        paintOverlayPopup();  // highlight moved
        return;
      }
      // Dismissed or selected: erase the dialog -- clean page back, then the
      // panel over it (the dialog can overhang the sheet onto the page).
      RenderLock lock;
      if (overlayPageStored) {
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
    RenderLock lock;  // the render task shares the framebuffer
    renderOverlay();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  };

  // Jump to another spine item (chapter scrub). The overlay stays up and is
  // re-drawn over the new page by renderBook().
  const auto gotoSpine = [this](int target) {
    const int spineCount = epub->getSpineItemsCount();
    target = std::clamp(target, 0, spineCount - 1);
    if (target != currentSpineIndex) {
      if (!overlayJumpMarked_) pushJumpMark();
      overlayJumpMarked_ = true;
      RenderLock lock;
      clearDeferredReposition();
      cardBackIndex_ = -1;
      nextPageNumber = 0;
      currentSpineIndex = target;
      resetSections();
    }
    requestUpdate();
  };
  const auto toolOverlay = [](int tool) {
    return tool == 0 ? Overlay::Contents : (tool == 1 ? Overlay::Text : Overlay::More);
  };
  // Tool 2 (Bookmarks) is no panel: it opens the bookmark list, as a leaf More row does.
  const auto openTool = [this, &toolOverlay](int tool) {
    focusedTool = tool;
    if (tool == kToolBookmarks) {
      overlay = Overlay::None;
      discardOverlayPage();
      onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction::VIEW_BOOKMARKS);
      return;
    }
    openOverlay(toolOverlay(tool));
  };

  // Touch first: FreeInkUI routes the frame against the tap targets the last
  // render registered and hands back the action it mapped to.
  const auto routed = toolbarUi->route(mappedInput);

  // --- Toolbar ---
  if (overlay == Overlay::Toolbar) {
    switch (routed.event) {
      case ReaderToolbarUi::Event::Dismiss:
        closeOverlayToPage();
        return;
      case ReaderToolbarUi::Event::Tool:
        openTool(routed.value);
        return;
      case ReaderToolbarUi::Event::PrevChapter:
        gotoSpine(currentSpineIndex - 1);
        return;
      case ReaderToolbarUi::Event::NextChapter:
        gotoSpine(currentSpineIndex + 1);
        return;
      case ReaderToolbarUi::Event::JumpMark:
        SdDebugLog::log("ERS", "toolbar mark tap value=%d n=%d", routed.value, jumpMarkCount_);
        {
          RenderLock lock;  // the render task may be drawing the overlay from toolbarUi
          overlay = Overlay::None;
          toolbarUi.reset();
          discardOverlayPage();
        }
        jumpToMark(routed.value);
        return;
      case ReaderToolbarUi::Event::ClearMarks:
        clearJumpMarks();
        discardOverlayPage();  // the sheet shrinks: repaint the page under it
        requestUpdate();
        return;
      case ReaderToolbarUi::Event::Scrub:
        gotoSpine(static_cast<int>((static_cast<float>(routed.permille) / 1000.0f) *
                                       static_cast<float>(epub->getSpineItemsCount() - 1) +
                                   0.5f));
        return;
      default:
        break;
    }
    if (routed.routed) return;  // a touch frame the chrome consumed (or dead space)

    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      closeOverlayToPage();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      focusedTool = (focusedTool + kToolCount - 1) % kToolCount;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      focusedTool = (focusedTool + 1) % kToolCount;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      openTool(focusedTool);
      return;
    }
    const bool prev = mappedInput.wasReleased(MappedInputManager::Button::Up);
    const bool next = mappedInput.wasReleased(MappedInputManager::Button::Down);
    if (prev || next) {
      gotoSpine(currentSpineIndex + (next ? 1 : -1));
    }
    return;
  }

  // --- Panels (Contents / Text / More) ---
  const int count = overlay == Overlay::Contents ? epub->getTocItemsCount()
                    : overlay == Overlay::Text   ? textPanelRowCount()
                                                 : static_cast<int>(moreItems.size());
  const int pageRows = std::max(1, toolbarUi->visibleRows());

  // Activate the highlighted row: change a value / jump to a chapter / run an
  // action. Shared by the Confirm button and a row tap.
  const auto activateRow = [this, count, &fastRedraw] {
    if (panelIndex < 0 || panelIndex >= count) return;
    if (overlay == Overlay::Text) {
      const int rowId = textRowId(panelIndex);
      if (rowId == kTextRowLang || rowId == kTextRowFont || rowId == kTextRowMore) {
        // The book's own Text Settings: the global screen's five tabs, opened on the row's tab.
        // Every edit lands on this book: the reader override, and its language and
        // other-language rows in cjk.bin / otherdict.bin.
        const int returnRow = panelIndex;
        const CjkBookPrefs before = cjkPrefs;
        const auto tab = rowId == kTextRowLang   ? TextSettingsActivity::Tab::Language
                         : rowId == kTextRowFont ? TextSettingsActivity::Tab::Family
                                                 : TextSettingsActivity::Tab::Layout;
        // A book read only through the classic menu may never have been given an override.
        if (!SETTINGS.getReaderOverride().active) syncBookOverrideFromGlobals();
        overlay = Overlay::None;
        overlayPopup.dismiss();
        discardOverlayPage();
        startActivityForResultNoThrow<TextSettingsActivity>(
            [this, returnRow, before](const ActivityResult&) {
              applyReaderTextSettings();
              overlay = Overlay::Text;  // back to the Text panel
              panelIndex = returnRow;
              if (toolbarUi) toolbarUi->begin();  // the screen drew its own FUI frame
              CjkBookPrefs after = before;
              if (epub) {
                after.load(epub->getCachePath());
                // The sniff result is the reader's; the screen only edits the user's choices.
                after.detectedLanguage = before.detectedLanguage;
              }
              if (after != before) {
                cjkPrefs = after;
                applyCjkPrefsChange(after.languageOverride != before.languageOverride);
              } else {
                requestUpdate();  // re-render page + Text panel
              }
            },
            renderer, mappedInput, &sdFontSystem.registry(), tab, TextSettingsActivity::Mode::Book,
            epub->getCachePath());
      } else if (rowId == kTextRowNight) {
        // Night Mode flips the whole UI's polarity, as the control centre's tile does: every pixel
        // changes, so the repaint drives each one from scratch.
        SETTINGS.screenInverted = SETTINGS.screenInverted ? 0 : 1;
        SETTINGS.saveToFile();
        SdDebugLog::log("ERS", "text panel night mode=%d", SETTINGS.screenInverted);
        renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "polarity");
        requestUpdate();
      } else if (rowId == kTextRowVertical) {
        cjkPrefs.verticalOverride = cjkPrefs.verticalOn(bookScript(), epub->pageProgressionRtl()) ? 0 : 1;
        applyCjkPrefsChange(/*languageChanged=*/false);
      } else if (rowId == kTextRowFurigana) {
        cjkPrefs.furiganaOverride = cjkPrefs.furiganaOn() ? 0 : 1;
        applyCjkPrefsChange(/*languageChanged=*/false);
      } else if (const auto sizes =
                     rowId == kTextRowSize
                         ? readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.getReaderOverride().sdFontFamilyName)
                         : std::vector<uint8_t>{};
                 isContiguousPointRange(sizes)) {
        // A vector family's 8..22 run is a slider, not a 15-row list.
        const int returnRow = panelIndex;
        if (!SETTINGS.getReaderOverride().active) syncBookOverrideFromGlobals();
        overlay = Overlay::None;
        overlayPopup.dismiss();
        discardOverlayPage();
        startActivityForResultNoThrow<IntervalSelectionActivity>(
            [this, returnRow](const ActivityResult& result) {
              if (!result.isCancelled) {
                auto ov = SETTINGS.getReaderOverride();
                ov.fontPointSize = static_cast<uint8_t>(std::get<IntervalResult>(result.data).value);
                commitBookOverride(ov);
              }
              applyReaderTextSettings();
              overlay = Overlay::Text;  // back to the Text panel
              panelIndex = returnRow;
              if (toolbarUi) toolbarUi->begin();
              requestUpdate();
            },
            renderer, mappedInput, "ReaderFontSize", StrId::STR_FONT_SIZE,
            snapToNearestPointSize(sizes, SETTINGS.getReaderOverride().fontPointSize), sizes.front(), sizes.back(), 1,
            2, StrId::STR_POINT_SIZE_VALUE_FORMAT, /*readerActivity=*/true, /*ignoreInitialConfirmRelease=*/true);
      } else {
        // Enum rows open the Settings-style option picker.
        showTextRowPopup(rowId);
      }
    } else if (overlay == Overlay::Contents) {
      const auto item = epub->getTocItem(panelIndex);
      const bool leavesPage = chapterJumpLeavesPage(item.spineIndex, item.anchor);
      overlay = Overlay::None;
      discardOverlayPage();
      if (item.spineIndex != -1) {
        if (leavesPage) pushJumpMark();
        RenderLock lock;
        clearDeferredReposition();
        cardBackIndex_ = -1;
        currentSpineIndex = item.spineIndex;
        pendingAnchor = item.anchor;
        nextPageNumber = 0;
        resetSections();
      }
      requestUpdate();
    } else if (overlay == Overlay::More) {
      activateMoreRow(panelIndex);
    }
  };

  // Steps up to the toolbar -- the Back button and a tap on the page above
  // the sheet.
  const auto dismissPanel = [this, &fastRedraw] {
    overlay = Overlay::Toolbar;
    // Restore the snapshotted page under the toolbar instead of re-rendering
    // it (2+ refreshes -> one FAST). Re-store right away so another panel
    // round-trip can restore again.
    if (overlayPageStored) {
      {
        RenderLock lock;  // the render task shares the framebuffer
        // No baseline resync: the glass shows the panel, and erasing it needs
        // the differential to keep diffing against the last pushed frame.
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
      }
      fastRedraw();  // takes its own RenderLock
      return;
    }
    requestUpdate();
  };

  // Pages the list by one screen of rows, wrapping at both ends like the list screens'
  // swipes. A shown cursor moves a page (to the other end from the first/last row) and the
  // viewport follows it; on touch boards only the viewport moves.
  const auto pageList = [this, count, pageRows, &fastRedraw](int direction) {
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
    auto& nav = toolbarUi->nav();
    const int topBefore = nav.top;
    int pinEnd = -1;
    const bool moved = listSwipeScroll(nav, direction > 0, count, &pinEnd);
    SdDebugLog::log("TBR", "page %s top %d->%d drawn=%d count=%d pin=%d", direction > 0 ? "next" : "prev", topBefore,
                    nav.top, nav.drawnRows, count, pinEnd);
    if (!moved) return;
    toolbarUi->setPinEnd(pinEnd);
    fastRedraw();
  };

  switch (routed.event) {
    case ReaderToolbarUi::Event::Dismiss:
      // A tap on the page closes everything in one go; Back steps out to the toolbar.
      closeOverlayToPage();
      return;
    case ReaderToolbarUi::Event::Tool: {
      // Sheet-bottom tool switcher: hop straight to another panel (or the bookmark list).
      if (routed.value == kToolBookmarks || toolOverlay(routed.value) != overlay) openTool(routed.value);
      return;
    }
    case ReaderToolbarUi::Event::Row:
      // A tap on the right-edge strip pages the sheet instead (upper half =
      // previous page, lower half = next): swipes are unreliable on etched
      // glass, and a long contents list needs a fast way through.
      if (routed.x >= renderer.getScreenWidth() - 44) {
        pageList(routed.y >= renderer.getScreenHeight() - (renderer.getScreenHeight() * 62) / 200 ? 1 : -1);
        return;
      }
      panelIndex = routed.value;
      panelCursorShown = false;
      // A contents row leaves the sheet: show which one was hit before the jump paints.
      if (overlay == Overlay::Contents) {
        const auto& r = routed.rowRect;
        const int left = std::max<int>(r.x, 0);
        const int right = std::min<int>(r.x + r.width, renderer.getScreenWidth());
        if (right > left && r.height > 0) flashTouchedRow(renderer, Rect{left, r.y, right - left, r.height});
      }
      activateRow();
      return;
    default:
      break;
  }
  // Swipe up/down pages the list. Checked before the routed-frame return:
  // FUI routes every touch frame over the sheet, so a swipe's frames count as
  // routed (without dispatching -- too much travel for a tap) and the gesture
  // would otherwise never be seen.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    pageList(swipe == MappedInputManager::SwipeDir::Up ? 1 : -1);
    return;
  }
  if (routed.routed) return;  // consumed by the chrome (title band, dead space)

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    dismissPanel();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateRow();
    return;
  }

  // Up/Down (side) and Left/Right (front) move the cursor: a tap steps one
  // row, holding past PANEL_HOLD_MS jumps PANEL_HOLD_STEP rows in one go, which
  // is how you cross a hundreds-of-chapters contents list without a press per
  // row. The jump fires once on the hold and swallows the release that ends it,
  // so it never doubles up with the tap step.
  if (count > 0) {
    const bool up = mappedInput.isPressed(MappedInputManager::Button::Up) ||
                    mappedInput.isPressed(MappedInputManager::Button::Left);
    const bool down = mappedInput.isPressed(MappedInputManager::Button::Down) ||
                      mappedInput.isPressed(MappedInputManager::Button::Right);
    if (!panelHoldJumped && (up || down) && mappedInput.getHeldTime() >= PANEL_HOLD_MS) {
      const int step = down ? PANEL_HOLD_STEP : -PANEL_HOLD_STEP;
      panelIndex = std::clamp(panelIndex + step, 0, count - 1);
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
}

// First paint of the option picker over the panel (and highlight repaints).
// The dialog draws over the current framebuffer without clearing; erasing it
// on dismissal is the popup gate's restore in handleOverlayInput().
void EpubReaderActivity::paintOverlayPopup() {
  RenderLock lock;
  overlayPopup.render(renderer);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void EpubReaderActivity::applyReaderTextSettings() {
  {
    RenderLock lock;
    rememberPositionForReflow();
    // Release the old parser and page table before the save and the font reload need heap.
    resetSections();  // force re-pagination with the new settings
  }
  SETTINGS.saveToFile();
  // (Re)load or unload the selected SD-card font for the current family/size.
  // The reader otherwise only loads SD fonts on book open, so without this an
  // in-reader font change wouldn't take effect until re-opening the book.
  // Locked because the render task can load or unload SD font variants too.
  RenderLock lock;
  sdFontSystem.ensureLoaded(renderer);
#if CROSSPOINT_VECTOR_FONTS
  bookFontSystem.sync(epub, renderer);
#endif
}

// The More panel carries everything the classic list menu offers except the
// two entries that have their own tool (chapters -> Contents, text -> Text).
void EpubReaderActivity::buildMoreActions(const bool pageHasImage) {
  using MA = EpubReaderMenuActivity::MenuAction;
  // feat's builder returns the vector and gates on hasDictionary (see its
  // LOCAL(feat) note) rather than upstream's out-param + hasBookmarks.
  moreItems = EpubReaderMenuActivity::buildMenuItems(!currentPageLinks.empty(),
                                                     Dictionary::exists(epub->getCachePath().c_str()), pageHasImage,
                                                     epub->hasPageList(), canTranslatePage());
  // READER_OPTIONS is this fork's equivalent of upstream's TEXT_SETTINGS row:
  // both are what the Text tool already covers.
  moreItems.erase(std::remove_if(moreItems.begin(), moreItems.end(),
                                 [](const auto& item) {
                                   return item.action == MA::SELECT_CHAPTER || item.action == MA::READER_OPTIONS ||
                                          item.action == MA::VIEW_BOOKMARKS;
                                 }),
                  moreItems.end());
}

std::string EpubReaderActivity::moreRowName(int row) const {
  return row >= 0 && row < static_cast<int>(moreItems.size()) ? I18N.get(moreItems[row].labelId) : "";
}

std::string EpubReaderActivity::moreRowValue(int row) const {
  using MA = EpubReaderMenuActivity::MenuAction;
  static constexpr StrId kOrient[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_ORIENTATION_INVERTED,
                                      StrId::STR_LANDSCAPE_CCW};
  static_assert(std::size(kOrient) == CrossPointSettings::ORIENTATION_COUNT, "orientation labels");
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return "";
  switch (moreItems[row].action) {
    case MA::ROTATE_SCREEN:
      return I18N.get(kOrient[SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT]);
    case MA::AUTO_PAGE_TURN:
      return (autoTurnOption == 0 || autoTurnOption >= static_cast<int>(std::size(PAGE_TURN_RATES)))
                 ? std::string(tr(STR_STATE_OFF))
                 : std::to_string(PAGE_TURN_RATES[autoTurnOption]);
    // No NIGHT_MODE row here: this fork's reader menu has none (it lives on the
    // frontlight panel's tile grid instead). FRONTLIGHT draws a checkbox (rowCheckbox).
    default:
      return "";
  }
}

void EpubReaderActivity::activateMoreRow(int row) {
  using MA = EpubReaderMenuActivity::MenuAction;
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return;
  const auto action = moreItems[row].action;
  // In-place toggles keep the panel open and re-render the page beneath it.
  switch (action) {
    case MA::ROTATE_SCREEN: {
      static constexpr StrId kOrientIds[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                             StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
      static_assert(std::size(kOrientIds) == CrossPointSettings::ORIENTATION_COUNT, "orientation options");
      overlayPopup.show(StrId::STR_ORIENTATION, kOrientIds, static_cast<int>(std::size(kOrientIds)),
                        SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT, [this](int idx) {
                          if (idx == SETTINGS.orientation) return;
                          applyOrientation(static_cast<uint8_t>(idx));
                          // The stored page is laid out for the old orientation.
                          discardOverlayPage();
                          requestUpdate();
                        });
      paintOverlayPopup();
      return;
    }
    case MA::AUTO_PAGE_TURN: {
      std::vector<std::string> labels;
      labels.reserve(std::size(PAGE_TURN_RATES));
      labels.emplace_back(tr(STR_STATE_OFF));
      for (size_t i = 1; i < std::size(PAGE_TURN_RATES); ++i) labels.push_back(std::to_string(PAGE_TURN_RATES[i]));
      overlayPopup.show(StrId::STR_AUTO_TURN_PAGES_PER_MIN, labels, autoTurnOption, [this](int idx) {
        autoTurnOption = idx;
        toggleAutoPageTurn(static_cast<uint8_t>(idx));
      });
      paintOverlayPopup();
      return;
    }
    case MA::FRONTLIGHT: {
      const bool lightOn = !Frontlight.isOn();
      Frontlight.setOn(lightOn);
      SETTINGS.frontlightOn = lightOn ? 1 : 0;
      SETTINGS.saveToFile();
      {
        RenderLock lock;  // the render task shares the framebuffer
        renderOverlay();
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      return;
    }
    default:
      break;
  }
  // Leaf actions open their own screen / perform the action; close the overlay first.
  overlay = Overlay::None;
  if (action == MA::GO_TO_PERCENT && overlayPageStored) {
    // The percent dialog is a popup over the current frame: wipe the toolbar
    // chrome back to the clean page first so the dialog draws over the page,
    // not the sheet. No refresh push -- the dialog's first frame carries it.
    RenderLock lock;
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
  } else {
    discardOverlayPage();
  }
  if (action == MA::BOOKMARK_TOGGLE) {
    // No child activity here to trigger the re-render the list menu relies on:
    // show the same confirmation popup the long-press path does.
    addBookmark();
    showBookmarkMessage = true;
    bookmarkMessageTime = millis();
    requestUpdate();
    return;
  }
  onReaderMenuConfirm(action);
  // Actions that neither open a screen nor leave the reader (a sync with no
  // credentials, say) would otherwise leave the closed panel on screen.
  if (action != MA::GO_HOME && action != MA::DELETE_CACHE) requestUpdate();
}

void EpubReaderActivity::lightStatusBarRefresh() {
  const int barH = static_cast<int>(UITheme::getInstance().getStatusBarHeight());
  if (barH == 0) return;  // no status bar → no bookmark indicator to update

  if (lastPageHadImages) {
    // Image page: a full-frame FAST drives the SSD1677 grayscale LUT and darkens the
    // image on every toggle. Re-render the whole page (its own stable image refresh)
    // so the status bar / tab updates without disturbing the image.
    requestUpdate();
    return;
  }

  RenderLock lock(*this);
  // A bookmark's margin blocks are page content: a toggle that adds or removes one needs the
  // page repainted, which also redraws the status bar.
  if (paintedMarginMark_ || pageHasMarginMark()) {
    lock.unlock();
    requestUpdate();
    return;
  }

  int orientedTop, orientedRight, orientedBottom, orientedLeft;
  renderer.getOrientedViewableTRBL(&orientedTop, &orientedRight, &orientedBottom, &orientedLeft);

  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();

  // Blank ONLY the status-bar region (from its top edge down). The bookmark icon sits
  // inside the bar (top edge at bar_top, 14px tall), so blanking the bar clears a
  // removed tab. We deliberately do NOT extend the blank above the bar (the old
  // BOOKMARK_TAB_EXTRA=20 did, erasing the page's bottom text line — visible as cut
  // text, worst in landscape). The only above-bar content is the progress text, which
  // does not change on a bookmark toggle, so it needs no blank/redraw region here.
  // The band the page leaves the bar (EEGO A4: the text runs into the full bar's height).
  int stripY = sh - readerStatusBarReserve(renderer, false) - orientedBottom;
  if (stripY < 0) stripY = 0;
  const int stripH = sh - stripY;
  renderer.fillRect(0, stripY, sw, stripH, false);
  renderStatusBar();

  // Push the WHOLE current framebuffer with a full-frame FAST refresh, NOT a windowed
  // sub-rect: on this X4 (SSD1677, single-buffer) a windowed FAST exposes stale
  // RED-RAM in the untouched page area, reverting the panel to the *previous* rendered
  // page. A full-frame FAST drives the entire current framebuffer (current page + the
  // updated tab) — correct page, ~0.4s, no page re-render, no 1.5s HALF. AA text
  // reverts to 1-bit until the next page turn re-applies grayscale.
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  lastPageUsedGrayscale = false;
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition, const char* indexTerm) {
  if (!epub) return;

  // Extract fragment anchor (e.g. "#note1" or "chapter2.xhtml#note1")
  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  // Check for same-file anchor reference (#anchor only)
  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';

  int targetSpineIndex;
  if (sameFile) {
    targetSpineIndex = currentSpineIndex;
  } else {
    targetSpineIndex = epub->resolveHrefToSpineIndex(hrefStr);
  }

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    SdDebugLog::log("ERS", "link href=%.64s UNRESOLVED from spine=%d", hrefStr.c_str(), currentSpineIndex);
    return;
  }
  navigateToSpineAnchor(targetSpineIndex, std::move(anchor), savePosition, indexTerm, hrefStr.c_str());
}

void EpubReaderActivity::navigateToSpineAnchor(const int targetSpineIndex, std::string anchor, const bool savePosition,
                                               const char* indexTerm, const char* hrefForLog) {
  // Only a jump out of the index to an anchor elsewhere searches for its term: a "see also"
  // stays inside the index, and without an anchor there is no printed-page start to correct.
  const bool seekTerm = indexTerm && indexTerm[0] && !anchor.empty() && targetSpineIndex != currentSpineIndex;
  // The term alone; a sub-entry's heading follows its separator and is logged by IDX.
  const int termLen = seekTerm ? static_cast<int>(std::strcspn(indexTerm, "\x1F")) : 0;
  SdDebugLog::log("ERS", "link href=%.64s spine=%d page=%d -> spine=%d save=%d depth=%d term=\"%.*s\"", hrefForLog,
                  currentSpineIndex, pageIndex() + 1, targetSpineIndex, savePosition ? 1 : 0, jumpMarkCount_, termLen,
                  seekTerm ? indexTerm : "");

  if (savePosition) pushJumpMark();

  {
    RenderLock lock(*this);
    clearDeferredReposition();
    pendingAnchor = std::move(anchor);
    if (seekTerm) {
      strncpy(pendingIndexTerm_, indexTerm, sizeof(pendingIndexTerm_) - 1);
      pendingIndexTerm_[sizeof(pendingIndexTerm_) - 1] = '\0';
    } else {
      pendingIndexTerm_[0] = '\0';
    }
    indexTermMark_.active = false;
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    resetSections();
  }
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefForLog);
}

bool EpubReaderActivity::indexTermForCurrentLink(const size_t linkIndex, char* out, const size_t cap) {
  out[0] = '\0';
  if (!section || linkIndex >= currentPageLinks.size()) return false;
  // The displayed page's words are not kept once drawn; read it back, with the page before: an
  // entry, or the heading of its sub-entries, can begin there (two SD reads, on a tap).
  std::unique_ptr<Page> page;
  std::unique_ptr<Page> before;
  {
    RenderLock lock(*this);
    page = section->loadPage(section->currentPage);
    if (page && section->currentPage > 0) before = section->loadPage(section->currentPage - 1);
  }
  return page && IndexTermPage::termForLink(*page, before.get(), linkIndex, out, cap);
}

void EpubReaderActivity::seekIndexTerm(const int anchorPage) {
  auto& candidates = indexTermCandidates_;
  const size_t candidateCount = IndexTerm::buildCandidates(pendingIndexTerm_, candidates, IndexTerm::kMaxCandidates);
  // The anchor marks where the printed page begins, so the term most often follows within about a
  // printed page. An index is as often a page off, the mention sitting in the printed page before,
  // so that comes next, nearest first; then the rest of the window ahead. "A printed page" is
  // INDEX_PRINTED_PAGE_WORDS of text, as many screen pages as the font fits it on. Each page is read
  // once and tried against every candidate still better than the best found, so a more specific
  // candidate on a later page beats a fallback on an earlier one within the first stretch; the
  // later stretches are only read while nothing has matched.
  size_t best = candidateCount;
  int bestPage = -1;
  uint16_t bestStart = 0;
  uint16_t bestEnd = 0;
  int pagesRead = 0;
  uint16_t screenWords = 0;  // the most words on a page read so far
  const int pageCount = section->pageCount;
  const auto tryPage = [&](const int p) {
    if (p < 0 || p >= pageCount) return;
    const auto page = section->loadPage(p);
    if (!page) return;
    pagesRead++;
    screenWords = std::max(screenWords, PageMarks::countSpanWords(*page));
    for (size_t c = 0; c < best; c++) {
      uint16_t start = 0;
      uint16_t end = 0;
      const PageMarks::SnippetAt at = PageMarks::findSnippet(*page, candidates[c], nullptr, &start,
                                                             /*allowShort=*/true, &end, /*caseFold=*/true);
      // Whole only: a term running off the page bottom matched just its first word ("Fred" of
      // "Fred Anderson"), which says nothing about the page.
      if (at != PageMarks::SnippetAt::Whole) continue;
      best = c;
      bestPage = p;
      bestStart = start;
      bestEnd = end;
      return;
    }
  };
  // The anchor's page and the next give the words a screen page holds (a chapter's opening page
  // alone can be nearly empty).
  tryPage(anchorPage);
  if (best > 0) tryPage(anchorPage + 1);
  const int perPrinted =
      screenWords > 0 ? (INDEX_PRINTED_PAGE_WORDS + screenWords - 1) / screenWords : MAX_INDEX_SEEK_PAGES;
  const int span = std::clamp(perPrinted, 2, MAX_INDEX_SEEK_PAGES);
  for (int i = 2; i < span && best > 0; i++) tryPage(anchorPage + i);
  for (int i = 1; i <= span && best == candidateCount; i++) tryPage(anchorPage - i);
  for (int i = span; i < MAX_INDEX_SEEK_PAGES && best == candidateCount; i++) tryPage(anchorPage + i);
  SdDebugLog::log("ERS",
                  "index-term \"%.*s\" cands=%u found=%d/\"%.40s\" anchor=%d -> page %d (read %d of %u, span %d at %u "
                  "words) mark=%u-%u free=%u",
                  std::min<int>(40, static_cast<int>(std::strcspn(pendingIndexTerm_, "\x1F"))), pendingIndexTerm_,
                  (unsigned)candidateCount, best < candidateCount ? (int)best : -1,
                  best < candidateCount ? candidates[best] : "", anchorPage + 1,
                  (bestPage >= 0 ? bestPage : anchorPage) + 1, pagesRead, section->pageCount, span,
                  (unsigned)screenWords, bestStart, bestEnd, (unsigned)esp_get_free_heap_size());
  if (bestPage < 0) return;  // not in reach: stay where the index pointed
  section->currentPage = bestPage;
  indexTermMark_ = {true, currentSpineIndex, bestPage, bestStart, bestEnd};
}

bool EpubReaderActivity::isStatusBarBackTap() const {
  const int barHeight = UITheme::getInstance().getStatusBarHeight();
  if (barHeight <= 0) return false;  // hidden: the Home key and Back still return
  int x = 0;
  int y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return false;
  int marginTop, marginRight, marginBottom, marginLeft;
  renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
  return y >= renderer.getScreenHeight() - barHeight - marginBottom - kStatusBarTapSlack;
}

void EpubReaderActivity::saveLinkStack() const {
  // [count | flags] then count x (spine u16 LE, page u16 LE, visible offset u32 LE, permille u16 LE).
  // Older files: without LINK_STACK_MARKS each entry stops after the offset (and Back is armed);
  // without LINK_STACK_OFFSETS it is only spine and page.
  uint8_t data[1 + MAX_JUMP_MARKS * 10];
  size_t size = 0;
  data[size++] =
      static_cast<uint8_t>(jumpMarkCount_ | LINK_STACK_OFFSETS | LINK_STACK_MARKS |
                           (jumpBackArmed_ ? LINK_STACK_ARMED : 0) | (returnedToMark_ ? LINK_STACK_RETURNED : 0));
  for (int i = 0; i < jumpMarkCount_; i++) {
    const SavedPosition& pos = savedPositions[i];
    data[size++] = pos.spineIndex & 0xFF;
    data[size++] = (pos.spineIndex >> 8) & 0xFF;
    data[size++] = pos.pageNumber & 0xFF;
    data[size++] = (pos.pageNumber >> 8) & 0xFF;
    for (int b = 0; b < 4; b++) data[size++] = (pos.visibleOffset >> (8 * b)) & 0xFF;
    data[size++] = pos.permille & 0xFF;
    data[size++] = (pos.permille >> 8) & 0xFF;
  }
  HalFile f;
  if (!Storage.openFileForWrite("ERS", epub->getCachePath() + "/links.bin", f)) return;
  if (f.write(data, size) != size) LOG_ERR("ERS", "Failed to write link stack");
}

void EpubReaderActivity::loadLinkStack() {
  const std::string path = epub->getCachePath() + "/links.bin";
  if (!Storage.exists(path.c_str())) return;
  {
    HalFile f;
    uint8_t data[1 + MAX_JUMP_MARKS * 10];
    if (Storage.openFileForRead("ERS", path, f)) {
      const int size = f.read(data, sizeof(data));
      const uint8_t head = size > 0 ? data[0] : 0;
      const bool hasOffsets = (head & LINK_STACK_OFFSETS) != 0;
      const bool hasMarks = (head & LINK_STACK_MARKS) != 0;
      const int depth = hasMarks ? (head & LINK_STACK_COUNT_MASK) : (head & ~LINK_STACK_OFFSETS);
      const int entryBytes = hasMarks ? 10 : (hasOffsets ? 8 : 4);
      if (depth >= 1 && depth <= MAX_JUMP_MARKS && size == 1 + depth * entryBytes) {
        const int spineCount = epub->getSpineItemsCount();
        bool valid = true;
        for (int i = 0; i < depth; i++) {
          const uint8_t* p = data + 1 + i * entryBytes;
          uint32_t offset = 0;
          if (hasOffsets) offset = p[4] | (p[5] << 8) | (p[6] << 16) | (static_cast<uint32_t>(p[7]) << 24);
          const uint16_t permille = hasMarks ? static_cast<uint16_t>(p[8] | (p[9] << 8)) : 0;
          savedPositions[i] = {p[0] | (p[1] << 8), p[2] | (p[3] << 8), offset, permille};
          valid = valid && savedPositions[i].spineIndex < spineCount;
        }
        if (valid) {
          jumpMarkCount_ = depth;
          jumpBackArmed_ = !hasMarks || (head & LINK_STACK_ARMED) != 0;
          returnedToMark_ = hasMarks && (head & LINK_STACK_RETURNED) != 0;
          LOG_DBG("ERS", "Loaded link stack, depth %d", depth);
        }
      }
    }
  }
  // Consumed once: a later exit rewrites it, and an unclean shutdown must not
  // resurrect a stale stack.
  Storage.remove(path.c_str());
}

void EpubReaderActivity::pushJumpMark() {
  if (!epub) return;
  // A child screen (menu, footnote list) may have released the section;
  // nextPageNumber then holds the page it was on.
  const int page = pageIndex();
  turnsSinceLink_ = 0;
  jumpBackArmed_ = true;
  returnedToMark_ = false;
  // One mark per page: a page left again moves to the newest slot.
  dropJumpMarksAt(currentSpineIndex, page);
  // Full: drop the oldest so Back always returns from the newest jump.
  if (jumpMarkCount_ == MAX_JUMP_MARKS) {
    std::copy(savedPositions + 1, savedPositions + MAX_JUMP_MARKS, savedPositions);
    jumpMarkCount_--;
  }
  uint32_t offset = 0;
  if (section && page >= 0 && page < section->pageCount) {
    offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(page)).value_or(0);
  }
  // Same position formula as the toolbar knob, so a mark on this page sits under it.
  const int pageCount = pageTotal();
  const float chapterProgress = pageCount > 0 ? static_cast<float>(page + 1) / static_cast<float>(pageCount) : 0.0f;
  const int permille = std::clamp(
      static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 1000.0f + 0.5f), 0, 1000);
  savedPositions[jumpMarkCount_] = {currentSpineIndex, page, offset, static_cast<uint16_t>(permille)};
  jumpMarkCount_++;
  SdDebugLog::log("ERS", "jump mark push n=%d spine=%d page=%d permille=%d", jumpMarkCount_, currentSpineIndex,
                  page + 1, permille);
}

void EpubReaderActivity::dropJumpMarksAt(const int spineIndex, const int pageNumber) {
  int kept = 0;
  for (int i = 0; i < jumpMarkCount_; ++i) {
    if (savedPositions[i].spineIndex == spineIndex && savedPositions[i].pageNumber == pageNumber) continue;
    savedPositions[kept++] = savedPositions[i];
  }
  jumpMarkCount_ = kept;
}

void EpubReaderActivity::jumpToMark(const int recent) {
  if (recent < 0 || recent >= jumpMarkCount_) return;
  const int index = jumpMarkCount_ - 1 - recent;
  const SavedPosition pos = savedPositions[index];
  std::copy(savedPositions + index + 1, savedPositions + jumpMarkCount_, savedPositions + index);
  jumpMarkCount_--;
  pushJumpMark();  // the page being left, so the flag tap itself can be undone
  returnedToMark_ = true;
  SdDebugLog::log("ERS", "jump mark tap #%d -> spine=%d page=%d n=%d", index + 1, pos.spineIndex, pos.pageNumber + 1,
                  jumpMarkCount_);
  goToSavedPosition(pos);
}

void EpubReaderActivity::clearJumpMarks() {
  SdDebugLog::log("ERS", "jump marks cleared n=%d", jumpMarkCount_);
  jumpMarkCount_ = 0;
  jumpBackArmed_ = false;
  returnedToMark_ = false;
}

void EpubReaderActivity::restoreSavedPosition() {
  if (jumpMarkCount_ <= 0) return;
  jumpMarkCount_--;
  turnsSinceLink_ = 0;
  returnedToMark_ = true;
  jumpBackArmed_ = jumpMarkCount_ > 0;
  const SavedPosition pos = savedPositions[jumpMarkCount_];
  SdDebugLog::log("ERS", "link-back depth=%d -> spine=%d page=%d", jumpMarkCount_, pos.spineIndex, pos.pageNumber + 1);
  goToSavedPosition(pos);
}

void EpubReaderActivity::goToSavedPosition(const SavedPosition& pos) {
  dropJumpMarksAt(pos.spineIndex, pos.pageNumber);  // the page landed on needs no flag
  {
    RenderLock lock(*this);
    clearDeferredReposition();
    pendingIndexTerm_[0] = '\0';
    indexTermMark_.active = false;
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    pendingVisibleOffset = pos.visibleOffset;
    resetSections();
  }
  requestUpdate();
}

bool EpubReaderActivity::handleHomeGesture() {
  leaveReader([this] { onGoHome(); });
  return true;
}

bool EpubReaderActivity::sessionSummaryPending() const {
  return !summaryShown_ && SETTINGS.readingSummary && epub && !pluginDocument && sessionStartMs > 0;
}

bool EpubReaderActivity::showSessionSummary(std::function<void()> then, const bool forSleep) {
  if (!sessionSummaryPending()) return false;
  ReadingSummaryActivity::Summary s;
  s.choiceOnly = forSleep;
  s.title = bookDisplayTitle(epub->getPath(), epub->getTitle());
  const uint32_t wallSecs = static_cast<uint32_t>((millis() - sessionStartMs) / 1000UL);
  s.seconds = wallSecs > sessionIdleExcessSecs ? wallSecs - sessionIdleExcessSecs : 0;
  s.pages = summaryPages_;
  s.startBp = summaryStartBp_;
  s.endBp = summaryStartBp_ >= 0 ? getProgressBasisPoints() : -1;
  const auto& t = SessionTally::get();
  s.lookups = t.lookups;
  s.cardsAdded = t.cardsAdded;
  s.highlights = t.highlights;
  s.bookmarks = t.bookmarks;
  // A glance into the book is not a session worth a screen.
  const bool worthIt = s.seconds >= 60 || s.pages >= 3 || t.lookups || t.cardsAdded || t.highlights || t.bookmarks;
  SdDebugLog::log("ERS", "summary secs=%lu pages=%u bp=%d..%d look=%u cards=%u hl=%u bm=%u show=%d sleep=%d",
                  static_cast<unsigned long>(s.seconds), s.pages, s.startBp, s.endBp, s.lookups, s.cardsAdded,
                  s.highlights, s.bookmarks, worthIt ? 1 : 0, forSleep ? 1 : 0);
  if (!worthIt) return false;
  summaryShown_ = true;  // once: the summary's own dismissal comes back through its caller
  return startActivityForResultNoThrow<ReadingSummaryActivity>(
      [this, then = std::move(then)](const ActivityResult& res) {
        if (res.isCancelled) {
          // Back to the book: the session goes on, and the next exit shows its summary.
          summaryShown_ = false;
          suppressPageTurnUntilRelease_ = true;
          ignoreBackUntilRelease = true;
          requestUpdate();
          return;
        }
        const auto* choice = std::get_if<MenuResult>(&res.data);
        if (choice && choice->action == ReadingSummaryActivity::ACTION_SKIP) discardSessionTime();
        then();
      },
      renderer, mappedInput, std::move(s));
}

void EpubReaderActivity::leaveReader(std::function<void()> leave) {
  if (showSessionSummary([this, leave] { leaveReader(leave); })) return;
  if (!pendingReadFolderMove || readFolderMoveConfirmed || !epub) {
    leave();
    return;
  }
  // Cancel stays on the end screen with the move still armed; Skip leaves the book where
  // it is (and back in Recents); Move lets onExit() relocate it.
  startActivityForResultNoThrow<ChoicePromptActivity>(
      [this, leave = std::move(leave)](const ActivityResult& res) {
        if (res.isCancelled) {
          suppressPageTurnUntilRelease_ = true;
          ignoreBackUntilRelease = true;
          requestUpdate();
          return;
        }
        const auto* choice = std::get_if<MenuResult>(&res.data);
        if (choice && choice->action == ChoicePromptActivity::ACTION_PRIMARY) {
          readFolderMoveConfirmed = true;
        } else {
          pendingReadFolderMove = false;
          keepInRecentsOnExit = true;  // the loop must not drop it again before onExit()
          if (recentsEntryRemoved && epub) {
            RECENT_BOOKS.addBook(epub->getPath(), bookDisplayTitle(epub->getPath(), epub->getTitle()),
                                 epub->getAuthor(), epub->getThumbBmpPath());
            recentsEntryRemoved = false;
          }
        }
        leave();
      },
      renderer, mappedInput, tr(STR_MOVE_TO_READ_PROMPT), tr(STR_MOVE_TO_READ_BODY), tr(STR_MOVE));
}

bool EpubReaderActivity::chapterJumpLeavesPage(const int spineIndex, const std::string& anchor) const {
  if (spineIndex == -1) return false;  // no destination -- both callers skip the navigation too
  if (spineIndex != currentSpineIndex) return true;
  if (!section) return false;
  // Same spine, so the section that answers this is the one already loaded. Resolve the
  // destination the way the navigation will: both callers set nextPageNumber = 0, then the
  // anchor overrides it when it resolves (see the pendingAnchor block in render()).
  // findAnchor, not getPageForAnchor: it covers the in-progress build as well as the on-disk
  // map, which is what the jump itself uses.
  RenderLock lock;
  int destinationPage = 0;
  if (!anchor.empty()) {
    if (const auto page = section->findAnchor(anchor)) destinationPage = *page;
  }
  return destinationPage != section->currentPage;
}

// The book's flashcard list; `cardIndex` >= 0 reopens it on that card (Back after its Go to page).
bool EpubReaderActivity::openFlashcardList(const int cardIndex, std::string cardWord, const int cardPlace) {
  auto cards = makeUniqueNoThrow<FlashcardListActivity>(renderer, mappedInput, epub->getCachePath(), epub.get(),
                                                        cardIndex, std::move(cardWord), -1, cardPlace);
  if (!cards) {
    LOG_ERR("EPUB", "OOM: FlashcardListActivity");
    return false;
  }
  cardBackIndex_ = -1;  // a jump from this visit sets it again
  startActivityForResult(std::move(cards), [this](const ActivityResult& result) {
    ignoreBackUntilRelease = true;
    reloadLookupMarks();  // cards can be deleted here, dropping their page underline
    if (const auto* jump = result.isCancelled ? nullptr : std::get_if<FlashcardJumpResult>(&result.data)) {
      markFlashcardReturn();
      // Go to page on a card: the chapter fraction it recorded, then the nearby page that
      // prints the word (the fraction drifts once the chapter re-paginates).
      RenderLock lock(*this);
      pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
      jumpBackArmed_ = false;  // Back goes to the card; the marks stay on the toolbar
      currentSpineIndex = jump->spineIndex;
      pendingSpineProgress = jump->progress;
      pendingPercentJump = true;
      pendingParagraphAnchor = UINT16_MAX;
      pendingVisibleOffset = 0;
      pendingImageIndex_ = UINT16_MAX;
      pendingSeekWord_ = jump->hasWord;
      pendingSeekMark_ = LookupMarks::Mark{};
      pendingSeekMark_.wordHash = jump->wordHash;
      pendingSeekMark_.headHash = jump->headHash;
      pendingSeekMark_.byteLen = jump->byteLen;
      pendingSeekCard_ = jump->word;
      pendingSeekPlace_ = jump->place;
      // Back (or a tap on the status bar's "Back") returns to the card, like a followed link.
      cardSeekHops_ = 0;
      cardBackIndex_ = jump->cardIndex;
      cardBackWord_ = jump->word;
      cardBackPlace_ = jump->place;
      turnsSinceCard_ = 0;
      resetSections();
    }
    requestUpdate();
  });
  return true;
}

// Back after a card's Go to page: the list again, open on that card.
void EpubReaderActivity::returnToFlashcard() {
  const int index = cardBackIndex_;
  std::string word = std::move(cardBackWord_);
  cardBackIndex_ = -1;
  cardBackWord_.clear();
  if (!openFlashcardList(index, std::move(word), cardBackPlace_)) requestUpdate();
}

// A card names its chapter by TOC title, which leads to the chapter's first spine item; a book
// that gives the chapter heading a file of its own keeps the text in the next one. When the word
// is not in this spine, carry the jump to the next spine of the same chapter, at the same fraction.
bool EpubReaderActivity::cardSeekNextSpine(const std::string& card) {
  static constexpr uint8_t kMaxHops = 4;
  if (!epub || cardSeekHops_ >= kMaxHops) return false;
  const int next = currentSpineIndex + 1;
  if (next >= epub->getSpineItemsCount()) return false;
  const int toc = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (toc < 0 || epub->getTocIndexForSpineIndex(next) != toc) return false;
  cardSeekHops_++;
  SdDebugLog::log("ERS", "card seek spine=%d -> %d (same chapter)", currentSpineIndex, next);
  currentSpineIndex = next;
  pendingPercentJump = true;  // the fraction pendingSpineProgress still holds
  pendingSeekWord_ = true;
  pendingSeekCard_ = card;
  return true;
}

void EpubReaderActivity::markFlashcardReturn() {
  if (BOOKMARKS.hasCardReturnMark() || !hasPage() || pageTotal() == 0) return;
  int existing;
  {
    RenderLock lock(*this);
    existing = markIndexOnCurrentPage(false);
  }
  if (existing >= 0) {
    BOOKMARKS.setCardReturn(static_cast<size_t>(existing));
  } else {
    addBookmark(/*returnMark=*/true, /*lightRefresh=*/true, /*cardReturn=*/true);
  }
}

void EpubReaderActivity::addBookmark(bool returnMark, bool lightRefresh, bool cardReturn) {
  if (!hasPage() || !epub) {
    return;
  }

  int pageCount;
  int currentPage;
  int replaced;
  {
    RenderLock lock(*this);
    pageCount = pageTotal();
    currentPage = pageIndex();
    // The bookmark this page already shows is the one a new one replaces -- by where its text
    // is now, not by its saved position, which a re-flow may have moved onto this page.
    replaced = markIndexOnCurrentPage(false);
  }
  if (pageCount == 0) return;
  if (replaced >= 0) BOOKMARKS.removeBookmarkAt(static_cast<size_t>(replaced));

  const uint16_t spine = static_cast<uint16_t>(currentSpineIndex);
  const float progress = static_cast<float>(currentPage) / static_cast<float>(pageCount);

  const char* chapterTitle = nullptr;
  std::string titleStr;
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) {
    titleStr = epub->getTocItem(tocIndex).title;
    chapterTitle = titleStr.c_str();
  }

  uint16_t paragraphIndex = UINT16_MAX;
  char snippet[BOOKMARK_SNIPPET_MAX] = {};
  uint16_t spanWords = 0;
  // The page's exact starting character: unlike paragraphIndex, which names the paragraph the
  // page ENDS in, this re-finds the page's first line after a re-flow.
  uint32_t visibleOffset = 0;
  uint16_t imageIndex = UINT16_MAX;
  if (verticalSection) {
    // A vertical page carries no paragraph table or word spans; its offset and text are enough.
    RenderLock lock(*this);
    if (const auto off = verticalSection->getVisibleTextOffsetForPage(currentPage)) visibleOffset = *off;
    if (const VerticalPage* vpage = verticalSection->getPage(currentPage)) {
      const std::string text = PageTextExtractor::fromVerticalPage(*vpage);
      const int len = utf8SafeTruncateBuffer(text.c_str(), std::min<int>(text.size(), sizeof(snippet) - 1));
      memcpy(snippet, text.data(), len);
      snippet[len] = '\0';
    }
  } else {
    if (const auto pIdx = section->getParagraphIndexForPage(static_cast<uint16_t>(currentPage))) {
      paragraphIndex = *pIdx;
    }
    if (const auto off = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) {
      visibleOffset = *off;
    }
    if (auto page = section->loadPage(section->currentPage)) {
      buildBookmarkSnippet(*page, snippet, sizeof(snippet));
      spanWords = PageMarks::countSpanWords(*page);
      if (snippet[0] == '\0') imageIndex = firstChapterImageIndex(*page);
    }
  }

  LOG_DBG("ERS", "Adding bookmark at spine %d, page %d", currentSpineIndex, currentPage);
  const auto addResult = BOOKMARKS.addBookmark(spine, progress, pageCount, chapterTitle, paragraphIndex, snippet,
                                               returnMark, currentPage, spanWords, visibleOffset,
                                               /*replaceSamePage=*/false, imageIndex, cardReturn);
  if (addResult == BookmarkStore::AddResult::Added && !returnMark && !cardReturn) {
    SessionTally::bump(SessionTally::get().bookmarks);
  }
  if (addResult == BookmarkStore::AddResult::Added) {
    if (lightRefresh) {
      // Interactive toggle: update only the status-bar strip (image untouched).
      // Also set showBookmarkMessage + bookmarkMessageTime as a debounce timer so
      // hold-Confirm doesn't re-fire every loop tick while the button is held.
      showBookmarkMessage = true;
      bookmarkMessageLightRefresh = true;
      bookmarkMessageTime = millis();
      lightStatusBarRefresh();
    } else {
      // Navigation return-mark or other full-render path: show the timed popup
      // and schedule a full re-render as before.
      showBookmarkMessage = true;
      bookmarkMessageRemoved = false;
      bookmarkMessageReturn = returnMark;
      bookmarkMessageTime = millis();
      requestUpdate();
    }
  } else {
    LOG_ERR("ERS", "Bookmark limit reached");
    // Tell the user (a deliberate add only — auto-dropped return marks stay silent).
    if (!returnMark) {
      showMarkNotice(tr(STR_MARK_LIMIT));
      requestUpdate();
    }
  }
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
  }
  if (hasPage()) {
    info.currentPage = pageIndex() + 1;
    info.totalPages = pageTotal();
    if (epub && epub->getBookSize() > 0 && info.totalPages > 0) {
      const float chapterProgress = static_cast<float>(pageIndex()) / static_cast<float>(info.totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
      // 100 only on the last page of a fully laid-out chapter: rounding must not
      // report a long book finished early.
      const bool lastPage = section && currentSpineIndex == epub->getSpineItemsCount() - 1 && !section->isBuilding() &&
                            !section->isPartial() && info.currentPage >= info.totalPages;
      const float chapterEnd = static_cast<float>(info.currentPage) / static_cast<float>(info.totalPages);
      const int endPct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterEnd) * 100.0f);
      info.endProgressPercent = lastPage ? 100 : std::clamp(endPct, 0, 99);
    }
  }
  // Past the last spine item: the end-of-book screen.
  if (epub && currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount()) info.endProgressPercent = 100;
  return info;
}

CrossPointPosition EpubReaderActivity::getCurrentPosition() const {
  const int currentPage = pageIndex();
  const int totalPages = pageTotal();
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
  localPos.hasResolvedSpineIndex = true;
  localPos.hasMappedPage = true;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    if (const auto offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) {
      localPos.visibleTextOffset = *offset;
      localPos.hasVisibleTextOffset = true;
    }
  } else if (verticalSection && currentPage >= 0 && currentPage < verticalSection->pageCount) {
    // Same units as the horizontal offset, so a sync or a layout switch lands on the same text.
    if (const auto offset = verticalSection->getVisibleTextOffsetForPage(currentPage)) {
      localPos.visibleTextOffset = *offset;
      localPos.hasVisibleTextOffset = true;
    }
  }
  if (paragraphIndex.has_value()) {
    localPos.paragraphIndex = *paragraphIndex;
    localPos.hasParagraphIndex = true;
  }
  return localPos;
}

bool EpubReaderActivity::currentPageTextRange(uint32_t& a, uint32_t& b) const {
  b = 0;
  if (verticalSection) {
    const int page = verticalSection->currentPage;
    const auto start = verticalSection->getVisibleTextOffsetForPage(page);
    if (!start) return false;
    a = *start;
    if (const auto next = verticalSection->getVisibleTextOffsetForPage(page + 1); next && *next > a) {
      b = *next;
    } else if (!verticalSection->isBuilding() && page + 1 >= static_cast<int>(verticalSection->pageCount)) {
      b = page_translation::END_OF_CHAPTER;
    }
    return true;
  }
  if (section && section->currentPage >= 0) {
    const auto page = static_cast<uint16_t>(section->currentPage);
    const auto start = section->getVisibleTextOffsetForPage(page);
    if (!start) return false;
    a = *start;
    if (const auto next = section->getVisibleTextOffsetForPage(page + 1); next && *next > a) {
      b = *next;
    } else if (!section->isBuilding() && !section->isPartial() && page + 1 >= section->pageCount) {
      b = page_translation::END_OF_CHAPTER;
    }
    return true;
  }
  return false;
}

PageTranslationAnchor EpubReaderActivity::translationAnchor(const std::string& pageText) const {
  PageTranslationAnchor anchor;
  uint32_t a = 0;
  uint32_t b = 0;
  if (!epub || currentSpineIndex < 0 || !currentPageTextRange(a, b)) return anchor;
  if (b == 0) {
    // The next page is not laid out yet: the page's own length stands in for its end.
    uint32_t codepoints = 0;
    for (const char c : pageText) {
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80 && c != '\n') codepoints++;
    }
    b = a + std::max<uint32_t>(codepoints, 1);
  }
  anchor.range = {static_cast<uint16_t>(currentSpineIndex), a, b};
  const int page = verticalSection ? verticalSection->currentPage : section->currentPage;
  const int count = verticalSection ? verticalSection->pageCount : section->pageCount;
  anchor.page = static_cast<uint16_t>(page + 1);
  anchor.pageCount = static_cast<uint16_t>(count);
  anchor.vertical = verticalSection != nullptr;
  if (statusBarSpine_ == currentSpineIndex) {
    anchor.chapter = statusBarChapterTitle_;
    // From the text position, so it reads the same in any layout: the chapter's text length is
    // its last page's start plus an average page.
    float chapterProg = count > 0 ? static_cast<float>(page) / static_cast<float>(count) : 0.0f;
    if (count > 1) {
      const std::optional<uint32_t> last = verticalSection ? verticalSection->getVisibleTextOffsetForPage(count - 1)
                                                           : section->getVisibleTextOffsetForPage(count - 1);
      if (last && *last > 0) {
        const float length = static_cast<float>(*last) + static_cast<float>(*last) / static_cast<float>(count - 1);
        chapterProg = std::min(static_cast<float>(a) / length, 1.0f);
      }
    }
    anchor.percent = static_cast<uint8_t>(
        std::clamp((statusBarChapterStart_ + chapterProg * statusBarChapterShare_) * 100.0f, 0.0f, 100.0f));
  } else {
    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    anchor.chapter = tocIndex != -1 ? epub->getTocItem(tocIndex).title : std::string(tr(STR_UNNAMED));
  }
  anchor.bookPath = epub->getPath();
  anchor.cachePath = epub->getCachePath();
  anchor.bookTitle = epub->getTitle();
  anchor.bookAuthor = epub->getAuthor();
  anchor.language = effectiveLanguage_;
  return anchor;
}

uint8_t EpubReaderActivity::translationCoverageForPage() const {
  if (xlat_.empty() || currentSpineIndex < 0) return 0;
  uint32_t a = 0;
  uint32_t b = 0;
  if (!currentPageTextRange(a, b)) return 0;
  if (b == 0) b = a + 1;  // only the page's start is known
  const auto spine = static_cast<uint16_t>(currentSpineIndex);
  const auto cover = xlat_.coverage(spine, a, b);
  if (cover == page_translation::Coverage::None) return 0;
  if (xlat_.anyIncomplete(spine, a, b)) return 3;
  return static_cast<uint8_t>(cover);
}

bool EpubReaderActivity::canTranslatePage() const {
  std::string keyPath;
  return !xlat_.empty() || sdsystem::findExistingUserFile("gemini.key", keyPath);
}

void EpubReaderActivity::openTranslationPanel() {
  const bool forceNetwork = xlatForceNetwork_;
  xlatForceNetwork_ = false;
  std::string pageText;
  PageTranslationAnchor anchor;
  {
    RenderLock lock(*this);
    // The page's images go with a saved translation: their book hrefs, until
    // copyTranslationImages() copies them beside the Markdown.
    // A chapter's picture often sits on a page that is never translated (its title page): the
    // pages before this one back to the chapter start, or to a page already saved, bring theirs.
    std::vector<std::string> imageHrefs;
    const auto verticalImages = [](const VerticalPage& vpage, std::vector<std::string>& out) {
      if (!vpage.imageSrcPath.empty()) out.push_back(vpage.imageSrcPath);
      for (const VerticalGlyph& g : vpage.glyphs) {
        if (!VerticalParsedText::isImageMarker(g.codepoint)) continue;
        const std::string& info = vpage.glyphTextStr(g);  // "path\tsrc\twidth\theight"
        const size_t t1 = info.find('\t');
        const size_t t2 = t1 == std::string::npos ? t1 : info.find('\t', t1 + 1);
        if (t2 != std::string::npos && t2 > t1 + 1) out.push_back(info.substr(t1 + 1, t2 - t1 - 1));
      }
    };
    const auto flowImages = [](const Page& page, std::vector<std::string>& out) {
      for (const auto& element : page.elements) {
        if (element->getTag() != TAG_PageImage) continue;
        const std::string& href = static_cast<const PageImage&>(*element).getImageBlock().getSrcPath();
        if (!href.empty()) out.push_back(href);
      }
    };
    constexpr int MAX_IMAGE_PAGES_BEFORE = 20;
    std::vector<std::string> before;
    bool reachedChapterStart = false;
    // A page some saved translation already covers: its images went with that one.
    const auto pageSaved = [this](const int page) {
      const auto start = verticalSection ? verticalSection->getVisibleTextOffsetForPage(page)
                                         : section->getVisibleTextOffsetForPage(page);
      const auto end = verticalSection ? verticalSection->getVisibleTextOffsetForPage(page + 1)
                                       : section->getVisibleTextOffsetForPage(page + 1);
      if (!start || currentSpineIndex < 0) return false;
      const uint32_t b = end && *end > *start ? *end : *start + 1;
      return xlat_.coverage(static_cast<uint16_t>(currentSpineIndex), *start, b) != page_translation::Coverage::None;
    };
    if (verticalSection) {
      const int current = verticalSection->currentPage;
      if (const VerticalPage* vpage = verticalSection->getPage(current)) {
        pageText = PageTextExtractor::forTranslation(*vpage, /*ruby=*/true);
        verticalImages(*vpage, imageHrefs);
      }
      // getPage() keeps one page: the current page is read first, then the ones before it.
      int i = current - 1;
      for (; !pageText.empty() && i >= 0 && i >= current - MAX_IMAGE_PAGES_BEFORE; i--) {
        if (pageSaved(i)) break;
        const VerticalPage* prev = verticalSection->getPage(i);
        if (!prev) break;
        std::vector<std::string> found;
        verticalImages(*prev, found);
        before.insert(before.begin(), found.begin(), found.end());
      }
      reachedChapterStart = i < 0;
    } else if (section) {
      const int current = section->currentPage;
      if (const auto page = section->loadPage(current)) {
        pageText = PageTextExtractor::forTranslation(*page, /*ruby=*/true);
        flowImages(*page, imageHrefs);
      }
      int i = current - 1;
      for (; !pageText.empty() && i >= 0 && i >= current - MAX_IMAGE_PAGES_BEFORE; i--) {
        if (pageSaved(i)) break;
        const auto prev = section->loadPage(i);
        if (!prev) break;
        std::vector<std::string> found;
        flowImages(*prev, found);
        before.insert(before.begin(), found.begin(), found.end());
      }
      reachedChapterStart = i < 0;
    }
    // Back at the chapter's first page: a picture page filed just before it is this chapter's.
    if (reachedChapterStart && !pageText.empty()) previousPictureImages(before);
    if (!before.empty()) imageHrefs.insert(imageHrefs.begin(), before.begin(), before.end());
    if (!pageText.empty()) {
      anchor = translationAnchor(page_translation::stripRuby(pageText));
      anchor.images = std::move(imageHrefs);
    }
  }
  if (pageText.empty()) return;
  // Translation is always to English: an English book (or, with no language named, a page of
  // plain ASCII text) has nothing to translate.
  if (bookIsEnglish(page_translation::stripRuby(pageText))) {
    LOG_INF("XLAT", "Book is in English (lang='%s'); not translating", effectiveLanguage_.c_str());
    showMarkNotice(tr(STR_XLAT_ALREADY_ENGLISH));
    requestUpdate();  // the page comes back once the notice has been read
    return;
  }

  if (!forceNetwork && anchor.valid()) {
    const auto& r = anchor.range;
    const auto cover = xlat_.coverage(r.spine, r.a, r.b);
    if (cover != page_translation::Coverage::None) {
      std::string original;
      std::string translated;
      bool read = false;
      SavedTranslationInfo info;
      {
        RenderLock lock(*this);
        read = PageTranslationStore::readOverlapping(anchor.bookPath, r.spine, r.a, r.b, original, translated, info);
      }
      // The text check catches offsets that moved under a saved entry (a parser change).
      if (read &&
          page_translation::textMatches(page_translation::stripRuby(original), page_translation::stripRuby(pageText))) {
        openSavedTranslation(std::move(pageText), std::move(translated), std::move(anchor),
                             cover == page_translation::Coverage::Partial, info);
        return;
      }
      LOG_INF("XLAT", "Saved translation does not match this page (read=%d); translating", read ? 1 : 0);
    }
  }
  openTranslationFor(std::move(pageText), StrId::STR_TRANSLATE_PAGE, std::move(anchor));
}

void EpubReaderActivity::openSavedTranslation(std::string pageText, std::string translated,
                                              PageTranslationAnchor anchor, const bool partial,
                                              SavedTranslationInfo info) {
  // No network: the chapter stays laid out, so Back returns straight to the page.
  auto translation = makeUniqueNoThrow<EpubReaderTranslationActivity>(
      renderer, mappedInput, std::move(pageText), std::move(translated), /*resumedAfterRestart=*/false,
      StrId::STR_TRANSLATE_PAGE, std::move(anchor), partial, info);
  if (!translation) {
    LOG_ERR("XLAT", "OOM: EpubReaderTranslationActivity (saved)");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(translation), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      // Translate again, straight from the saved view: the network translation is pushed before
      // the reader repaints, so the page does not flash up in between.
      xlatForceNetwork_ = true;
      openTranslationPanel();
      return;
    }
    requestUpdate();
  });
}

bool EpubReaderActivity::bookIsEnglish(const std::string& pageText) const {
  if (!effectiveLanguage_.empty()) return OtherLanguage::code(effectiveLanguage_.c_str()) == OtherLanguage::code("en");
  // No language named: English when nothing past ASCII shows but typographic punctuation (’ “ —).
  size_t i = 0;
  while (i < pageText.size()) {
    const uint32_t cp = page_translation::detail::nextCodepoint(pageText, i);
    if (cp >= 0x80 && !(cp >= 0x2000 && cp <= 0x206F) && cp != 0xA0) return false;
  }
  return true;
}

void EpubReaderActivity::previousPictureImages(std::vector<std::string>& out) const {
  if (!epub || currentSpineIndex <= 0) return;
  const int prev = currentSpineIndex - 1;
  const auto entry = epub->getSpineItem(prev);
  const uint32_t start = prev > 0 ? epub->getSpineItem(prev - 1).cumulativeSize : 0;
  // A picture page is a few hundred bytes of markup; anything bigger is a chapter of its own.
  constexpr uint32_t MAX_PICTURE_PAGE_BYTES = 8192;
  if (entry.href.empty() || entry.cumulativeSize < start || entry.cumulativeSize - start > MAX_PICTURE_PAGE_BYTES) {
    return;
  }
  size_t size = 0;
  uint8_t* raw = epub->readItemContentsToBytes(entry.href, &size, /*trailingNullByte=*/false);
  if (!raw) return;
  const auto refs = page_translation::pictureOnlyImages(std::string_view(reinterpret_cast<const char*>(raw), size));
  free(raw);  // readItemContentsToBytes hands over a malloc'd buffer
  const size_t slash = entry.href.find_last_of('/');
  const std::string base = slash == std::string::npos ? "" : entry.href.substr(0, slash + 1);
  std::vector<std::string> found;
  found.reserve(refs.size());
  for (const std::string& ref : refs) {
    if (!FsHelpers::hasJpgExtension(ref) && !FsHelpers::hasPngExtension(ref) && !FsHelpers::hasGifExtension(ref)) {
      continue;
    }
    found.push_back(FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(base + ref)));
  }
  SdDebugLog::log("XLAT", "picture page spine=%d images=%u", prev, static_cast<unsigned>(found.size()));
  out.insert(out.begin(), found.begin(), found.end());
}

void EpubReaderActivity::ensureTranslationCover() const {
  // The translations file's companion cover ("<book>.translations.jpg"), copied once from the
  // book, so the library shows it with the book's cover.
  if (!epub || epub->isTextBook() || epub->isProtected()) return;
  const std::string md = PageTranslationStore::mdPathFor(epub->getPath());
  if (md.size() <= 3) return;
  const std::string stem = md.substr(0, md.size() - 3);
  static constexpr const char* EXTENSIONS[] = {".jpg", ".jpeg", ".png", ".bmp"};
  for (const char* ext : EXTENSIONS) {
    if (Storage.exists((stem + ext).c_str())) return;
  }
  const std::string href = epub->getCoverItemHref();
  const size_t dot = href.find_last_of('.');
  if (href.empty() || dot == std::string::npos) return;
  std::string ext = href.substr(dot);
  for (char& c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  if (std::find_if(std::begin(EXTENSIONS), std::end(EXTENSIONS), [&](const char* e) { return ext == e; }) ==
      std::end(EXTENSIONS)) {
    return;
  }
  if (!epub->extractItemToFile(href, stem + ext)) LOG_ERR("XLAT", "Could not copy the cover for %s", md.c_str());
}

void EpubReaderActivity::copyTranslationImages(PageTranslationAnchor& anchor) const {
  // Into "<book>.translations/" beside the Markdown, named by chapter and file name so pages
  // sharing an image share the copy; anchor.images turns from book hrefs into paths relative to
  // the Markdown.
  std::vector<std::string> hrefs = std::move(anchor.images);
  anchor.images.clear();
  LOG_INF("XLAT", "Page images: %u", static_cast<unsigned>(hrefs.size()));
  SdDebugLog::log("XLAT", "page images=%u spine=%u", static_cast<unsigned>(hrefs.size()),
                  static_cast<unsigned>(anchor.range.spine));
  if (hrefs.empty() || !epub || epub->isProtected()) return;
  const std::string md = PageTranslationStore::mdPathFor(epub->getPath());
  const size_t slash = md.find_last_of('/');
  if (md.size() <= 3 || slash == std::string::npos) return;
  const std::string folderName = md.substr(slash + 1, md.size() - 3 - slash - 1);  // "<book>.translations"
  const std::string folder = md.substr(0, slash + 1) + folderName;
  if (!Storage.ensureDirectoryExists(folder.c_str())) {
    LOG_ERR("XLAT", "Could not create %s", folder.c_str());
    return;
  }
  anchor.images.reserve(hrefs.size());
  for (const std::string& href : hrefs) {
    std::string name = href.substr(href.find_last_of('/') + 1);
    for (char& c : name) {
      if (c == '|' || c == '<' || c == '>' || c == ' ' || c == '\t') c = '_';
    }
    char prefix[12];
    snprintf(prefix, sizeof(prefix), "s%u-", static_cast<unsigned>(anchor.range.spine));
    name.insert(0, prefix);
    const std::string dest = folder + "/" + name;
    if (!Storage.exists(dest.c_str()) && !epub->extractItemToFile(href, dest)) {
      LOG_ERR("XLAT", "Could not copy image %s", href.c_str());
      continue;
    }
    anchor.images.push_back(folderName + "/" + name);
    SdDebugLog::log("XLAT", "image %s -> %s", href.c_str(), dest.c_str());
  }
}

void EpubReaderActivity::openTranslationFor(std::string text, const StrId title, PageTranslationAnchor anchor) {
  // The text is all Translation needs: the laid-out chapter is dead weight while WiFi and TLS
  // run. nextPageNumber is synced first so render() reopens the same page on return.
  {
    RenderLock lock(*this);  // the render task may still be in its warm tail
    // The translation exits through a restart, which skips onExit()'s flush of debounced progress.
    if (section && (currentSpineIndex != lastSavedSpine_ || static_cast<int>(section->currentPage) != lastSavedPage_)) {
      saveProgress(currentSpineIndex, section->currentPage, section->pageCount);
    } else if (verticalSection && !verticalSection->isBuilding() &&
               (currentSpineIndex != lastSavedSpine_ || verticalSection->currentPage != lastSavedPage_)) {
      saveProgress(currentSpineIndex, verticalSection->currentPage, verticalSection->pageCount);
    }
    if (hasPage()) nextPageNumber = pageIndex();
    resetSections();
    if (anchor.valid()) {
      ensureTranslationCover();
      copyTranslationImages(anchor);
    } else {
      anchor.images.clear();
    }
  }
  auto translation = makeUniqueNoThrow<EpubReaderTranslationActivity>(
      renderer, mappedInput, std::move(text), "", /*resumedAfterRestart=*/false, title, std::move(anchor));
  if (!translation) {
    LOG_ERR("XLAT", "OOM: EpubReaderTranslationActivity");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(translation), [this](const ActivityResult&) {
    // Reached only when the translation ended before WiFi came up; with WiFi it restarts into
    // the reader instead. It gave the inflate window up on entry.
    InflateReader::ensureWindow();
    requestUpdate();
  });
}

namespace {
void addScannedText(void* ctx, const int fontId, const uint8_t styleMask, const char* text) {
  PageGlyphSnapshot::addText(*static_cast<std::vector<PageGlyphSnapshot::Glyph>*>(ctx), fontId, styleMask, text);
}
}  // namespace

// Runs from onExit(), which ActivityManager calls holding the render lock.
void EpubReaderActivity::savePageGlyphSnapshot() {
#if CROSSPOINT_VECTOR_FONTS
  auto* fcm = renderer.getFontCacheManager();
  if (!epub || !fcm || renderer.getTtfFonts().empty()) return;
  std::vector<PageGlyphSnapshot::Glyph> glyphs;
  glyphs.reserve(1024);
  if (verticalSection) {
    if (verticalSection->isBuilding()) return;
    const VerticalPage* vpage = verticalSection->getPage();
    if (!vpage || vpage->isImagePage()) return;
    std::string texts[4];
    verticalStyleTexts(*vpage, texts);
    for (uint8_t style = 0; style < 4; style++) {
      PageGlyphSnapshot::addText(glyphs, SETTINGS.getReaderFontId(), static_cast<uint8_t>(1u << style),
                                 texts[style].c_str());
    }
  } else if (section && section->pageCount > 0) {
    const auto page = section->loadPage(section->currentPage);
    if (!page) return;
    // A scan pass records every font, style and character the page draws, without drawing.
    auto scope = fcm->createPrewarmScope();
    page->render(renderer, SETTINGS.getReaderFontId(), 0, 0);
    scope.endScanAndVisit(&addScannedText, &glyphs);
  } else {
    return;
  }
  PageGlyphSnapshot::save(epub->getCachePath(), glyphs, renderer.getTtfFonts());
#endif
}

void EpubReaderActivity::restorePageGlyphSnapshot() {
#if CROSSPOINT_VECTOR_FONTS
  if (!epub || renderer.getTtfFonts().empty()) return;
  PageGlyphSnapshot::restore(epub->getCachePath(), renderer.getTtfFonts());
#endif
}
