#include "FileBrowserActivity.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <MangaPanel.h>
#include <Memory.h>
#include <Utf8.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/TouchFeedback.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "components/ListCursor.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#include "util/BookYearCache.h"
#include "util/PaintProbe.h"

namespace {
constexpr unsigned long GO_HOME_MS = 1000;
constexpr size_t NAME_BUFFER_SIZE = 500;
// Default window size when the on-screen row count can't be derived yet. The real size
// comes from windowCapacity() (rows that fit one screen).
constexpr size_t DEFAULT_WINDOW = 12;
// Yield to the scheduler every N entries during a directory scan so a folder with tens of
// thousands of files cannot trip the task watchdog.
constexpr size_t SCAN_YIELD_EVERY = 64;

// Strict TOTAL order over entry names: natural order, with a raw byte-compare tiebreak so
// two distinct names are never "equal". Cursor paging relies on this — a non-strict order
// could skip or duplicate an entry at a page boundary.
bool entryNameLess(const std::string& a, const std::string& b) {
  if (FsHelpers::naturalFileLess(a, b)) return true;
  if (FsHelpers::naturalFileLess(b, a)) return false;
  return a < b;
}
}  // namespace

// Defined below, beside the other row-formatting helpers.
std::string getFileExtension(const std::string& filename);

bool FileBrowserActivity::accepts(const char* name, bool isDir) const {
  if ((!SETTINGS.showHiddenFiles && name[0] == '.') || strcmp(name, "System Volume Information") == 0) {
    return false;
  }
  std::string_view fn{name};
  // A book's saved translations keep their images and cover beside the Markdown
  // ("<book>.translations/", "<book>.translations.jpg"); only the Markdown is listed.
  if (isDir) return !FsHelpers::checkFileExtension(fn, ".translations");
  if (const size_t dot = fn.rfind('.'); dot != std::string_view::npos && dot > 0 &&
                                        FsHelpers::checkFileExtension(fn.substr(0, dot), ".translations") &&
                                        !FsHelpers::isTranslationSidecar(fn)) {
    return false;
  }
  if (mode == Mode::PickFirmware) return FsHelpers::checkFileExtension(fn, ".bin");
  return FsHelpers::hasEpubExtension(fn) || FsHelpers::hasXtcExtension(fn) || FsHelpers::hasTxtExtension(fn) ||
         FsHelpers::hasMarkdownExtension(fn) || FsHelpers::hasBmpExtension(fn) || FsHelpers::hasPngExtension(fn) ||
         FsHelpers::hasMatchaExtension(fn);
}

// Rows that fit one screen. Must mirror render()'s content rect exactly so drawList's
// internal paging (rect.height / rowHeight) yields the same row count as the loaded window
// — otherwise the window holds rows that spill onto a drawList sub-page. The safe area is
// orientation-aware: in landscape the front button-hints take screen WIDTH (drawn on a
// physical side edge), not bottom height, so the list keeps full height there.
size_t FileBrowserActivity::windowCapacity() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int pathLineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int pathY = screen.height - metrics.verticalSpacing - pathLineHeight;
  const int contentHeight = (pathY - metrics.verticalSpacing) - contentTop;
  const int items = (contentHeight > 0) ? contentHeight / metrics.listRowHeight : 0;
  return (items > 0) ? static_cast<size_t>(items) : DEFAULT_WINDOW;
}

// Single directory scan: feed every matching entry to a bounded WindowSelector (RAM ≤ one
// window) and record the global min/max name so has-prev / has-next are known without a
// second scan. `files` ends up holding just the selected window, in sorted order.
void FileBrowserActivity::loadWindow(filewindow::WindowSelector::Mode mode_, std::string cursor) {
  files.clear();
  winFirst.clear();
  winLast.clear();
  hasPrev = false;
  hasNext = false;
  totalMatches = 0;
  totalFiles = 0;
  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    return;
  }

  filewindow::WindowSelector sel(mode_, cursor, windowCapacity(), &entryNameLess);
  std::string globalMin, globalMax;
  bool haveBounds = false;
  size_t lessThanCursor = 0;       // matches sorting strictly before `cursor` (for the global rank)
  size_t filesLessThanCursor = 0;  // non-dir matches strictly before `cursor` (for the files-only number)

  auto root = Storage.open(basepath.c_str());
  if (!root || !root.isDirectory()) return;
  root.rewindDirectory();
  size_t scanned = 0;
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
    const bool isDir = file.isDirectory();
    if (accepts(fileNameBuffer.get(), isDir)) {
      filewindow::Entry e;
      e.name = isDir ? (std::string(fileNameBuffer.get()) + "/") : std::string(fileNameBuffer.get());
      e.size = isDir ? 0u : static_cast<uint32_t>(file.size());
      e.isDir = isDir;
      ++totalMatches;
      if (!isDir) ++totalFiles;
      if (!cursor.empty() && entryNameLess(e.name, cursor)) {
        ++lessThanCursor;
        if (!isDir) ++filesLessThanCursor;
      }
      if (!haveBounds) {
        globalMin = globalMax = e.name;
        haveBounds = true;
      } else {
        if (entryNameLess(e.name, globalMin)) globalMin = e.name;
        if (entryNameLess(globalMax, e.name)) globalMax = e.name;
      }
      sel.consider(e);
    }
    if ((++scanned % SCAN_YIELD_EVERY) == 0) vTaskDelay(1);
  }
  root.close();

  const auto& win = sel.window();
  files.reserve(win.size());
  for (const auto& e : win) files.push_back({e.name, e.size});
  lookupCachedYears();
  if (files.empty()) {
    windowStartRank = 0;
    windowStartFileRank = 0;
    return;
  }

  // Files-only count within the loaded window (dirs carry a trailing '/').
  size_t filesInWindow = 0;
  for (const auto& f : files) {
    if (f.name.empty() || f.name.back() != '/') ++filesInWindow;
  }
  // The cursor entry (a real prior window edge for After mode) is a file iff its name
  // has no trailing '/'. After mode counts it as before the new window's first row.
  const bool cursorIsFile = !cursor.empty() && cursor.back() != '/';

  winFirst = files.front().name;
  winLast = files.back().name;
  // A page exists in a direction iff the window edge isn't the global edge.
  hasPrev = entryNameLess(globalMin, winFirst);
  hasNext = entryNameLess(winLast, globalMax);

  // 0-based global rank of the window's first row, from the single scan above. `cursor`
  // for After/Before is a real matching entry (a prior window edge), so it is counted.
  switch (mode_) {
    case filewindow::WindowSelector::Mode::First:
      windowStartRank = 0;
      windowStartFileRank = 0;
      break;
    case filewindow::WindowSelector::Mode::Last:
      windowStartRank = totalMatches - files.size();
      windowStartFileRank = totalFiles - filesInWindow;
      break;
    case filewindow::WindowSelector::Mode::AtOrAfter:
      windowStartRank = lessThanCursor;
      windowStartFileRank = filesLessThanCursor;
      break;
    case filewindow::WindowSelector::Mode::After:
      windowStartRank = lessThanCursor + 1;  // skip the cursor entry itself
      windowStartFileRank = filesLessThanCursor + (cursorIsFile ? 1 : 0);
      break;
    case filewindow::WindowSelector::Mode::Before:
      windowStartRank = (lessThanCursor >= files.size()) ? lessThanCursor - files.size() : 0;
      windowStartFileRank = (filesLessThanCursor >= filesInWindow) ? filesLessThanCursor - filesInWindow : 0;
      break;
  }

  // One SD pass for every CJK filename now in the window; the repaints that follow (cursor
  // steps, tap flashes) then hit the resident tables instead of re-reading per string. Getter
  // form: no concatenated copy, whose bare-new growth is what abort()s under heap pressure.
  // Rows draw in UI_10_FONT_ID (BaseTheme::drawList); the path band below them draws in
  // SMALL_FONT_ID and is warmed separately -- a different font id means a different arena, so
  // folding it into the row batch would not have covered it.
  const unsigned long tPrewarm = millis();
  renderer.prewarmFallbackText(
      UI_10_FONT_ID,
      [](const void* ctx, uint32_t i) -> const char* {
        return (*static_cast<const std::vector<FileEntry>*>(ctx))[i].name.c_str();
      },
      &files, static_cast<uint32_t>(files.size()));
  renderer.prewarmFallbackText(SMALL_FONT_ID, basepath.c_str());
  SdDebugLog::log("FBR", "window files=%u prewarm=%lums free=%u largest=%u", static_cast<unsigned>(files.size()),
                  millis() - tPrewarm, static_cast<unsigned>(esp_get_free_heap_size()),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

void FileBrowserActivity::lookupCachedYears() {
  yearsPending = false;
  yearFound = false;
  if (mode != Mode::Books) return;
  std::string dir = basepath;
  if (dir.back() != '/') dir += "/";
  // Batches keep the stack small; a screen of rows is normally one batch, so one file pass.
  constexpr size_t BATCH = 16;
  BookYearCache::Query queries[BATCH];
  size_t idx[BATCH];
  size_t i = 0;
  while (i < files.size()) {
    size_t n = 0;
    for (; i < files.size() && n < BATCH; ++i) {
      if (!FsHelpers::hasEpubExtension(std::string_view{files[i].name})) continue;
      queries[n] = {BookYearCache::pathHash(dir + files[i].name), files[i].size, BookYearCache::YEAR_UNKNOWN};
      idx[n++] = i;
    }
    BookYearCache::lookup(queries, n);
    for (size_t q = 0; q < n; ++q) {
      files[idx[q]].year = queries[q].year;
      if (queries[q].year == BookYearCache::YEAR_UNKNOWN) yearsPending = true;
    }
  }
}

// Reads one book per call, so input is still handled between books.
void FileBrowserActivity::probeNextYear() {
  if (!yearsPending) return;
  std::string dir = basepath;
  if (dir.back() != '/') dir += "/";
  for (size_t i = 0; i < files.size(); ++i) {
    if (files[i].year != BookYearCache::YEAR_UNKNOWN) continue;
    const std::string path = dir + files[i].name;
    uint16_t year = 0;
    auto epub = makeUniqueNoThrow<Epub>(path, "/.crosspoint");
    if (epub) {
      year = epub->readPublicationYear();
      BookYearCache::store(BookYearCache::pathHash(path), files[i].size, year);
    } else {
      LOG_ERR("FileBrowser", "OOM: Epub for year");
    }
    RenderLock lock(*this);
    files[i].year = static_cast<int16_t>(year);
    if (year > 0) yearFound = true;
    return;
  }
  yearsPending = false;
  if (yearFound) requestUpdate();
}

void FileBrowserActivity::loadFirstWindow() {
  loadWindow(filewindow::WindowSelector::Mode::First, "");
  selectorIndex = 0;
}

void FileBrowserActivity::loadLastWindow() {
  loadWindow(filewindow::WindowSelector::Mode::Last, "");
  selectorIndex = files.empty() ? 0 : files.size() - 1;
}

void FileBrowserActivity::loadWindowContaining(const std::string& name) {
  loadWindow(filewindow::WindowSelector::Mode::AtOrAfter, name);
  // AtOrAfter anchors the window to START at `name`, dropping every sibling that sorts
  // before it. When `name` actually falls on the first page (rank < one window), that
  // hides earlier siblings the user expects to still see (e.g. returning from a folder
  // into a parent whose folders all fit one screen). In that case reload from the top so
  // the natural first page is shown, then place the cursor on the target.
  if (windowStartRank < windowCapacity()) {
    loadWindow(filewindow::WindowSelector::Mode::First, "");
  }
  // Land the cursor on the requested entry when present; otherwise default to the top.
  selectorIndex = 0;
  for (size_t i = 0; i < files.size(); i++) {
    if (files[i].name == name) {
      selectorIndex = i;
      break;
    }
  }
}

void FileBrowserActivity::reloadCurrentWindow() {
  // Re-pull the window that starts at the current top (used after a delete / hidden toggle).
  const std::string anchor = winFirst;
  if (anchor.empty()) {
    loadFirstWindow();
    return;
  }
  loadWindow(filewindow::WindowSelector::Mode::AtOrAfter, anchor);
  if (files.empty()) {
    loadLastWindow();  // the whole tail was deleted — fall back to the new last page
    return;
  }
  if (selectorIndex >= files.size()) selectorIndex = files.size() - 1;
}

void FileBrowserActivity::pageDown() {
  if (hasNext) {
    loadWindow(filewindow::WindowSelector::Mode::After, winLast);
    selectorIndex = 0;
  } else {
    loadFirstWindow();  // wrap to the top
  }
}

void FileBrowserActivity::pageUp() {
  if (hasPrev) {
    loadWindow(filewindow::WindowSelector::Mode::Before, winFirst);
    selectorIndex = files.empty() ? 0 : files.size() - 1;
  } else {
    loadLastWindow();  // wrap to the bottom
  }
}

void FileBrowserActivity::onEnter() {
  Activity::onEnter();

  // One of the few non-reader screens that follows SETTINGS.displayOrientation
  // (the hold-to-rotate gesture is handled in loop(), see resolveSideNavAction).
  ReaderUtils::applyOrientation(renderer, SETTINGS.displayOrientation);

  fileNameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "malloc failed for name buffer");
    return;
  }

  selectorIndex = 0;

  // If Confirm was held while this activity opened (typical when launched from a menu), ignore
  // its release — otherwise we'd immediately auto-open whatever is at index 0.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);

  auto root = Storage.open(basepath.c_str());
  if (!root) {
    basepath = "/";
    loadFirstWindow();
  } else if (!root.isDirectory()) {
    lockLongPressBack = mappedInput.isPressed(MappedInputManager::Button::Back);

    const std::string oldPath = basepath;
    basepath = FsHelpers::extractFolderPath(basepath);
    const auto pos = oldPath.find_last_of('/');
    const std::string fileName = oldPath.substr(pos + 1);
    loadWindowContaining(fileName);  // open the window holding the previously-selected file
  } else {
    loadFirstWindow();
  }

  requestUpdate();
}

void FileBrowserActivity::onExit() {
  Activity::onExit();

  // Reset orientation back to portrait for the rest of the UI.
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  files.clear();
  fileNameBuffer.reset();
}

// Re-applies SETTINGS.displayOrientation: the Control Center rotate tile may have changed it
// while this screen sat under the panel. The pop that resumes us holds the render lock.
void FileBrowserActivity::onResume() {
  Activity::onResume();
  const auto before = renderer.getOrientation();
  ReaderUtils::applyOrientation(renderer, SETTINGS.displayOrientation);
  if (renderer.getOrientation() == before) return;
  reloadCurrentWindow();  // window capacity changed with orientation
  requestUpdate();
}

// Delete prompt for files[selectorIndex]. Shared by the Confirm hold and the
// touch hold, so both gestures ask the same question and take the same path.
void FileBrowserActivity::promptDeleteSelectedEntry() {
  if (selectorIndex >= files.size()) return;

  std::string cleanBasePath = basepath;
  if (cleanBasePath.back() != '/') cleanBasePath += "/";
  // Own both strings before the prompt: `files` is rebuilt by the result handler,
  // so a reference into it would dangle by the time the handler runs.
  const std::string entry = files[selectorIndex].name;
  const std::string fullPath = cleanBasePath + entry;

  auto handler = [this, fullPath](const ActivityResult& res) {
    if (!res.isCancelled) {
      LOG_DBG("FileBrowser", "Attempting to delete: %s", fullPath.c_str());
      if (removeDirFile(fullPath)) {
        LOG_DBG("FileBrowser", "Deleted successfully");
        // Drop the deleted book's recent-books entry, or every entry under a
        // deleted folder.
        RECENT_BOOKS.removeUnder(fullPath);
        {
          RenderLock lock(*this);
          reloadCurrentWindow();  // re-pull the window around the current position
        }
        requestUpdate(true);
      } else {
        LOG_ERR("FileBrowser", "Failed to delete: %s", fullPath.c_str());
      }
    } else {
      LOG_DBG("FileBrowser", "Delete cancelled by user");
    }
  };

  // Compose the display copy; `entry` stays raw for the delete path itself.
  startActivityForResultNoThrow<ConfirmationActivity>(handler, renderer, mappedInput, tr(STR_DELETE_ITEM_CONFIRM),
                                                      utf8ComposeNfc(entry));
}

// Hold menu for files[selectorIndex]. Directories get no Rename row: renaming one would
// have to re-key every book cache beneath it, which relocateBookSidecars does per file.
void FileBrowserActivity::showEntryActions() {
  if (mode != Mode::Books || optionPopup.isActive() || selectorIndex >= files.size()) return;

  const std::string& entry = files[selectorIndex].name;
  const bool isDirectory = entry.back() == '/';
  // The entry's own name (a folder's without its '/') titles the dialog, so each action reads
  // as a sentence about it. Composed for display only -- files[] keeps the raw directory bytes.
  const std::string title = utf8ComposeNfc(isDirectory ? entry.substr(0, entry.size() - 1) : entry);
  const char* fileOptions[] = {tr(STR_OPEN), tr(STR_RENAME), tr(STR_DELETE)};
  const char* dirOptions[] = {tr(STR_OPEN), tr(STR_DELETE)};
  optionPopup.show(title.c_str(), isDirectory ? dirOptions : fileOptions, isDirectory ? 2 : 3, 0,
                   [this, isDirectory](const int choice) {
                     if (choice == 0) {
                       openSelectedEntry();
                     } else if (isDirectory || choice == 2) {
                       promptDeleteSelectedEntry();
                     } else {
                       startRename();
                     }
                   });
  requestUpdate();
}

void FileBrowserActivity::openSelectedEntry() {
  if (selectorIndex >= files.size()) return;
  const std::string& entry = files[selectorIndex].name;

  if (entry.back() == '/') {
    // A converted manga folder (panels.idx) opens as a book; probed on open, not per listed row.
    if (mode != Mode::PickFirmware) {
      std::string folder = basepath + (basepath.back() == '/' ? "" : "/") + entry.substr(0, entry.length() - 1);
      if (manga::MangaBook::isMangaFolder(folder)) {
        onSelectBook(folder);
        return;
      }
    }
    {
      RenderLock lock(*this);
      // `entry` is a reference INTO files[], which loadFirstWindow() clears
      // -- read it into basepath before the load, never after.
      if (basepath.back() != '/') basepath += "/";
      basepath += entry.substr(0, entry.length() - 1);
      loadFirstWindow();
    }
    requestUpdate();
    return;
  }

  std::string fullPath;
  {
    RenderLock lock(*this);
    // An open can fail and leave this screen up, so the file path must not edit basepath.
    fullPath = basepath + (basepath.back() == '/' ? "" : "/") + entry;  // `entry` points into files[]
  }
  onSelectBook(fullPath);  // launches an activity: never under the lock
}

// Opens the keyboard on the name's stem. The extension is withheld from the field and
// re-attached on commit, so a rename cannot change the file's type -- which would orphan
// the cache dir its prefix is derived from.
void FileBrowserActivity::startRename() {
  if (selectorIndex >= files.size()) return;
  const std::string oldEntry = files[selectorIndex].name;
  if (oldEntry.back() == '/') return;

  std::string cleanBasePath = basepath;
  if (cleanBasePath.back() != '/') cleanBasePath += "/";
  const std::string oldPath = cleanBasePath + oldEntry;
  const std::string extension = getFileExtension(oldEntry);
  const std::string initialStem = utf8ComposeNfc(oldEntry.substr(0, oldEntry.size() - extension.size()));
  const size_t maxStemLength = NAME_BUFFER_SIZE - extension.size() - 1;

  auto handler = [this, oldPath, oldEntry, extension](const ActivityResult& result) {
    if (result.isCancelled) return;
    renameSelectedEntry(oldPath, oldEntry, std::get<KeyboardResult>(result.data).text, extension);
  };
  startActivityForResultNoThrow<KeyboardEntryActivity>(handler, renderer, mappedInput, tr(STR_RENAME), initialStem,
                                                       maxStemLength, InputType::Text);
}

void FileBrowserActivity::renameSelectedEntry(const std::string& oldPath, const std::string& oldEntry,
                                              const std::string& newStem, const std::string& extension) {
  const std::string newEntry = newStem + extension;
  if (newStem.empty() || newEntry.size() >= NAME_BUFFER_SIZE || !FsHelpers::isSafePathComponent(newEntry)) {
    LOG_ERR("FileBrowser", "Invalid rename target: %s", newEntry.c_str());
    return;
  }
  // The field was seeded with the composed form, so compare against that: a user who
  // opened the keyboard and pressed OK unchanged must not trigger a rename.
  if (newEntry == utf8ComposeNfc(oldEntry)) return;

  const std::string parentPath = FsHelpers::extractFolderPath(oldPath);
  const std::string newPath = (parentPath == "/" ? parentPath : parentPath + "/") + newEntry;
  if (Storage.exists(newPath.c_str())) {
    LOG_ERR("FileBrowser", "Rename target already exists: %s", newPath.c_str());
    return;
  }

  if (!Storage.rename(oldPath.c_str(), newPath.c_str())) {
    LOG_ERR("FileBrowser", "Failed to rename: %s -> %s", oldPath.c_str(), newPath.c_str());
    return;
  }
  // Only after the file itself moved: bookmarks, the path-hash cache dir and its label,
  // the recents entry and the resume pointer all key off the path. Same call the web
  // server's rename makes (CrossPointWebServer::handleRename).
  relocateBookSidecars(oldPath, newPath);
  LOG_DBG("FileBrowser", "Renamed: %s -> %s", oldPath.c_str(), newPath.c_str());

  {
    RenderLock lock(*this);
    // Sort position changed with the name; re-anchor the window on the renamed entry so
    // it stays on screen and selected.
    loadWindowContaining(newEntry);
    selectorIndex = 0;
  }
  requestUpdate(true);
}

// To avoid traversing directories twice (once for cache clearing, once for deletion),
// we do both in one pass here, instead of using Storage.removeDir
bool FileBrowserActivity::removeDirFile(const std::string& fullPath) {
  auto file = Storage.open(fullPath.c_str());
  if (!file) {
    LOG_ERR("FileBrowser", "Failed to open for metadata clearing: %s", fullPath.c_str());
    return false;
  }

  if (!file.isDirectory()) {
    file.close();
    clearBookCache(fullPath);
    return Storage.remove(fullPath.c_str());
  }
  file.close();
  clearBookCache(fullPath);  // a manga folder is a book: its cache goes too

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    return false;
  }

  // Stack of (dirPath, postOrder): postOrder=true means rmdir this path after children are processed.
  std::vector<std::pair<std::string, bool>> stack;
  stack.reserve(16);
  stack.push_back({fullPath, false});

  while (!stack.empty()) {
    auto [currentPath, postOrder] = std::move(stack.back());
    stack.pop_back();

    if (postOrder) {
      if (!Storage.rmdir(currentPath.c_str())) {
        LOG_ERR("FileBrowser", "Failed to rmdir: %s", currentPath.c_str());
        return false;
      }
      continue;
    }

    auto dir = Storage.open(currentPath.c_str());
    if (!dir) {
      LOG_ERR("FileBrowser", "Failed to open dir: %s", currentPath.c_str());
      return false;
    }
    if (!dir.isDirectory()) {
      LOG_ERR("FileBrowser", "Not a directory: %s", currentPath.c_str());
      return false;
    }

    // Push this dir for post-order rmdir (after all children are processed).
    stack.push_back({currentPath, true});

    dir.rewindDirectory();
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) {
        continue;
      }
      std::string entryPath = currentPath;
      if (entryPath.back() != '/') {
        entryPath += "/";
      }
      entryPath += fileNameBuffer.get();

      const bool isDir = entry.isDirectory();
      entry.close();

      if (isDir) {
        clearBookCache(entryPath);  // a manga folder inside
        stack.push_back({std::move(entryPath), false});
      } else {
        clearBookCache(entryPath);
        if (!Storage.remove(entryPath.c_str())) {
          LOG_ERR("FileBrowser", "Failed to remove file: %s", entryPath.c_str());
          return false;
        }
      }
    }
  }

  return true;
}

// Every mutation of the list state below runs under a RenderLock.
//
// render() executes on the ActivityManager render task and reads `basepath`,
// `files[i].name`/`.size`, `selectorIndex`, `totalFiles` and
// `windowStartFileRank`; loop() runs on the main task and rebuilds all of them
// through loadWindow(), which clears and refills `files`. ActivityManager
// deliberately leaves the locking to the activity, and this screen never took
// it. Upstream decoded the resulting crash on hardware: the render task's row
// lambda called getFileExtension() on a freed std::string, rfind('.') over
// garbage returned npos, and substr(npos) aborted (#3034). The window scales
// with render time, so the CJK SD-fallback path widens it considerably.
//
// The lock is always released before requestUpdate(), finish(), onSelectBook(),
// onGoHome() and startActivityForResult*(): RenderLock wraps a plain
// (non-recursive) mutex taken with portMAX_DELAY, so holding it across an
// activity transition deadlocks rather than fails.
void FileBrowserActivity::loop() {
  if (optionPopup.isActive()) {
    optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
    // Closed this pass: the button that closed it is still down, and its release must
    // not reach the activation below.
    if (!optionPopup.isActive()) swallowReleaseAfterPopup = true;
    return;
  }
  probeNextYear();
  if (swallowReleaseAfterPopup) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
        !mappedInput.isPressed(MappedInputManager::Button::Back)) {
      swallowReleaseAfterPopup = false;
    }
    return;
  }

  // Swipe to delete, ahead of every other gesture: while the trash shows, input only hides it.
  if (mode == Mode::Books) {
    const auto swipe = swipeDelete_.handle(
        mappedInput, renderer, listTouch_,
        [](void* self, const int row) {
          return row < static_cast<int>(static_cast<FileBrowserActivity*>(self)->files.size());
        },
        this);
    if (swipe.kind != SwipeDeleteReveal::Kind::None) {
      if (swipe.kind == SwipeDeleteReveal::Kind::Delete) {
        {
          RenderLock lock(*this);
          selectorIndex = swipe.row;
        }
        promptDeleteSelectedEntry();
      }
      requestUpdate();
      return;
    }
  }

  // Hold Back at root (button reads "Home") toggles show-hidden-files and reloads the list.
  if (mode == Mode::Books && basepath == "/" && !lockLongPressBack && !hiddenToggleFired &&
      mappedInput.isPressed(MappedInputManager::Button::Back) && mappedInput.getHeldTime() >= GO_HOME_MS) {
    hiddenToggleFired = true;
    SETTINGS.showHiddenFiles = !SETTINGS.showHiddenFiles;
    SETTINGS.saveToFile();
    {
      RenderLock lock(*this);
      loadFirstWindow();  // the visible set changed; restart from the top
    }
    requestUpdate(true);
    return;
  }
  // Swallow the Back release that ends the hold so the short-press "go home" does not also fire.
  if (hiddenToggleFired) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) hiddenToggleFired = false;
    return;
  }

  // Long press BACK (1s+) goes to root folder (Books mode only).
  // In firmware-pick mode we keep navigation simple: short Back = up dir / cancel.
  if (mode == Mode::Books && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() >= GO_HOME_MS && basepath != "/" && !lockLongPressBack) {
    {
      RenderLock lock(*this);
      basepath = "/";
      loadFirstWindow();
    }
    requestUpdate();
    return;
  }

  if (lockLongPressBack && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockLongPressBack = false;
    return;
  }

  // Touch hold on a row = the Confirm hold below: prompt to delete it. The X4 Pro
  // has no Confirm pin at all (BoardConfig.h, XTEINK_X4_PRO), so without this the
  // delete gesture is unreachable there. Resolved before the tap: wasScreenLongPress
  // suppresses the rest of the contact, so the finger lift cannot also open the row.
  if (mode == Mode::Books) {
    int holdX = 0;
    int holdY = 0;
    if (mappedInput.wasScreenLongPress(holdX, holdY)) {
      const int heldRow = listTouch_.indexAt(renderer, holdX, holdY);
      if (heldRow >= 0 && heldRow < static_cast<int>(files.size())) {
        selectorIndex = heldRow;
        showEntryActions();
      }
      return;
    }
  }

  // A tap on a row selects and opens it in one go, like the FUI list screens.
  // Resolved before the Confirm branch so the two share one activation body.
  int tapX = 0;
  int tapY = 0;
  // One read: wasScreenTapped consumes the tap, so the header and the rows have to be
  // resolved from the same call rather than each asking for their own.
  const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);

  // Tapping the header title ("SD Card", or the folder name) toggles show-hidden-files —
  // the touch counterpart of the Back-hold gesture at the top of this function, and the
  // only way to reach it on a board with no Back button at all.
  // headerTouch_ is the whole band, which now also holds the back button on touch boards;
  // its taps must stay Back (handled below via wasReleased) rather than toggling hidden files.
  if (tapped && !HeaderBackTapTarget::contains(tapX, tapY) && tapX >= headerTouch_.x &&
      tapX < headerTouch_.x + headerTouch_.width && tapY >= headerTouch_.y &&
      tapY < headerTouch_.y + headerTouch_.height) {
    flashTouchedRow(renderer, headerTouch_);
    SETTINGS.showHiddenFiles = !SETTINGS.showHiddenFiles;
    SETTINGS.saveToFile();
    {
      RenderLock lock(*this);
      loadFirstWindow();  // the visible set changed; restart from the top
    }
    requestUpdate(true);
    return;
  }

  const int tappedRow = tapped ? listTouch_.touchRow(renderer, tapX, tapY) : -1;
  if (tappedRow >= 0 && tappedRow < static_cast<int>(files.size())) selectorIndex = tappedRow;

  // Hold Confirm on an entry: open its actions the moment the hold crosses GO_HOME_MS, not on
  // release. wasLongPressed swallows that release, so it cannot also open the entry. A Confirm
  // carried in from the previous screen is not this screen's hold.
  if (mode == Mode::Books && !lockNextConfirmRelease && !files.empty() &&
      mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, GO_HOME_MS)) {
    showEntryActions();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tappedRow >= 0) {
    // A tap is never a hold: it must not reach the long-press delete below, and the
    // Confirm-release lock guards a button edge this did not come from.
    const bool viaTouch = tappedRow >= 0;
    if (lockNextConfirmRelease && !viaTouch) {
      lockNextConfirmRelease = false;
      return;
    }
    if (files.empty()) return;
    // An activation can carry a row index captured before a delete or a reload
    // shrank the list; the next render re-registers the rows.
    if (selectorIndex >= files.size()) return;

    const std::string& entry = files[selectorIndex].name;
    bool isDirectory = (entry.back() == '/');

    // Firmware picker: select file -> return path; navigate into directories normally.
    if (mode == Mode::PickFirmware && !isDirectory) {
      std::string cleanBasePath = basepath;
      if (cleanBasePath.back() != '/') cleanBasePath += "/";
      ActivityResult res{FilePathResult{cleanBasePath + entry}};
      res.isCancelled = false;
      setResult(std::move(res));
      finish();
      return;
    }

    // --- SHORT PRESS ACTION: OPEN/NAVIGATE ---
    openSelectedEntry();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Short press: go up one directory, or go home if at root
    if (mappedInput.getHeldTime() < GO_HOME_MS) {
      if (basepath != "/") {
        const std::string oldPath = basepath;
        const auto pos = oldPath.find_last_of('/');
        const std::string dirName = oldPath.substr(pos + 1) + "/";
        {
          RenderLock lock(*this);
          basepath.replace(basepath.find_last_of('/'), std::string::npos, "");
          if (basepath.empty()) basepath = "/";
          loadWindowContaining(dirName);  // restore selection onto the folder we came out of
        }
        requestUpdate();
      } else if (mode == Mode::PickFirmware) {
        // Firmware picker at root: cancel back to caller instead of going home.
        ActivityResult res;
        res.isCancelled = true;
        setResult(std::move(res));
        finish();
      } else {
        onGoHome();
      }
    }
  }

  // Single-step within the window; crossing an edge loads the adjacent window (which wraps
  // around at the very ends). `files` is one screen, so a step past the edge is a page-turn.
  const auto navigateNext = [this] {
    {
      RenderLock lock(*this);
      if (files.empty()) return;
      if (selectorIndex + 1 < files.size()) {
        selectorIndex++;
      } else {
        pageDown();  // rebuilds files[]
      }
    }
    requestUpdate();
  };
  const auto navigatePrevious = [this] {
    {
      RenderLock lock(*this);
      if (files.empty()) return;
      if (selectorIndex > 0) {
        selectorIndex--;
      } else {
        pageUp();  // rebuilds files[]
      }
    }
    requestUpdate();
  };

  // Swipe up/down turns the page, the touch counterpart of HOLDING Left/Right. Without it a
  // folder longer than one window can only be walked a row at a time on the X4 Pro: it has no
  // Left/Right keys at all (BoardConfig.h, XTEINK_X4_PRO) and its side keys single-step, their
  // hold being reserved for the orientation gesture. Read after the Back/tap handling above:
  // a contact is classified as exactly one of tap / long press / swipe, so no gesture is
  // taken twice.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    {
      RenderLock lock(*this);
      if (swipe == MappedInputManager::SwipeDir::Up) {
        pageDown();
      } else {
        pageUp();
        // pageUp() parks the selection on the last row so button navigation continues upward
        // from there. With the cursor still withheld (a finger opens a row by tapping it and
        // never needs a cursor) that would put a highlight on a row the user never chose, so
        // send it back to the row the hidden cursor is assumed to be on.
        if (ListCursor::hidden()) selectorIndex = 0;
      }
    }
    requestUpdate();
    return;
  }

  // Front Left/Right: single-step on release + continuous page-jump (whole window) while held.
  buttonNavigator.onRelease({MappedInputManager::Button::Right}, navigateNext);
  buttonNavigator.onRelease({MappedInputManager::Button::Left}, navigatePrevious);
  buttonNavigator.onContinuous({MappedInputManager::Button::Right}, [this] {
    {
      RenderLock lock(*this);
      pageDown();
    }
    requestUpdate();
  });
  buttonNavigator.onContinuous({MappedInputManager::Button::Left}, [this] {
    {
      RenderLock lock(*this);
      pageUp();
    }
    requestUpdate();
  });

  // Physical side Up/Down: single-step only (no continuous page-jump) -- holding
  // them is reserved for the display-orientation-cycle gesture.
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Down)) {
    case ReaderUtils::SideNavAction::STEP:
      navigateNext();
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, -1);
      {
        RenderLock lock(*this);
        reloadCurrentWindow();  // window capacity changed with orientation; re-pull from current top
      }
      requestUpdate();
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Up)) {
    case ReaderUtils::SideNavAction::STEP:
      navigatePrevious();
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, 1);
      {
        RenderLock lock(*this);
        reloadCurrentWindow();  // window capacity changed with orientation; re-pull from current top
      }
      requestUpdate();
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
}

std::string getFileName(std::string filename) {
  if (filename.empty()) return filename;
  // Display copy only — `files[]` keeps the raw directory-entry bytes, because
  // FAT long-filename lookup is byte-exact: an NFC-normalized path would fail
  // to open the NFD entry macOS wrote. Composing here fixes rendering (fonts
  // carry precomposed syllables / letters only) without touching paths.
  filename = utf8ComposeNfc(filename);
  if (filename.back() == '/') {
    filename.pop_back();
    if (!UITheme::getInstance().getTheme().showsFileIcons()) {
      return "[" + filename + "]";
    }
    return filename;
  }
  // A book's saved translations ("<book>.translations.md") list as "(t) <book>", in the style
  // of the "(x)" optimized-copy tag; the file name sorts them right after the book.
  if (FsHelpers::isTranslationSidecar(filename)) {
    static constexpr size_t SUFFIX = sizeof(".translations.md") - 1;
    return std::string(tr(STR_TRANSLATION_TAG)) + " " + filename.substr(0, filename.size() - SUFFIX);
  }
  if (SETTINGS.showFileExtensions) return filename;
  const auto pos = filename.rfind('.');
  // pos==npos (no dot) -> whole name. A name that is only an extension (".epub") keeps it, or
  // the row would have no visible text.
  const std::string stem = filename.substr(0, pos);
  return stem.find_first_not_of(' ') == std::string::npos ? filename : stem;
}

std::string getFileExtension(const std::string& filename) {
  if (filename.empty() || filename.back() == '/') {
    return "";
  }
  const auto pos = filename.rfind('.');
  // No dot: substr(npos) would throw out_of_range -> abort under -fno-exceptions. Return no ext.
  if (pos == std::string::npos) return "";
  return filename.substr(pos);
}

// Human-readable size in MB (1 decimal); switches to GB past 1 GB. Sub-MB files
// still read as "0.x MB" — fine for ebooks, avoids a noisy KB/B unit.
std::string formatFileSize(uint32_t bytes) {
  char buf[16];
  if (bytes < 1024u * 1024u * 1024u) {
    snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
  } else {
    snprintf(buf, sizeof(buf), "%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
  }
  return std::string(buf);
}

void FileBrowserActivity::render(RenderLock&&) {
  // Drawn over the list already on screen, so this must precede the clear.
  if (optionPopup.processRender(renderer, mappedInput)) return;
  PaintProbe probe(renderer);
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  // Orientation-aware: in landscape the front button-hints occupy a physical side edge
  // (drawButtonHints forces portrait internally), so the safe area reserves WIDTH there and
  // keeps full height — no wasted bottom padding, and the row count matches windowCapacity().
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  std::string folderName =
      (mode == Mode::PickFirmware)
          ? std::string(tr(STR_SELECT_FIRMWARE_FILE))
          : ((basepath == "/") ? std::string(tr(STR_SD_CARD)) : basepath.substr(basepath.rfind('/') + 1));
  // Append the folder's total file count (whole folder, not just the loaded window).
  char countBuf[24];
  snprintf(countBuf, sizeof(countBuf), " (%u)", static_cast<unsigned>(totalFiles));
  folderName += countBuf;
  headerTouch_ = Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight};
  GUI.drawHeader(renderer, headerTouch_, folderName.c_str());

  const int pathLineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int contentTop = screen.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int pathY = screen.y + screen.height - metrics.verticalSpacing - pathLineHeight;
  const int contentHeight = (pathY - metrics.verticalSpacing) - contentTop;
  if (files.empty()) {
    const char* emptyMsg = (mode == Mode::PickFirmware) ? tr(STR_NO_BIN_FILES) : tr(STR_NO_FILES_FOUND);
    renderer.drawText(UI_10_FONT_ID, screen.x + metrics.contentSidePadding, contentTop + 20, emptyMsg);
    listTouch_.clear();
  } else {
    listTouch_.record(Rect{screen.x, contentTop, screen.width, contentHeight}, static_cast<int>(files.size()),
                      selectorIndex);
    GUI.drawList(
        renderer, Rect{screen.x, contentTop, screen.width, contentHeight}, files.size(), selectorIndex,
        [this](int index) {
          // Number files only (folders are unnumbered), continuous across pages: 1., 2., …
          // over the whole folder. The files-only rank skips interspersed directories.
          const bool isDir = !files[index].name.empty() && files[index].name.back() == '/';
          if (isDir) return getFileName(files[index].name);
          size_t filesBefore = 0;
          for (int i = 0; i < index; i++) {
            if (files[i].name.empty() || files[i].name.back() != '/') ++filesBefore;
          }
          char prefix[16];
          snprintf(prefix, sizeof(prefix), "%u. ", static_cast<unsigned>(windowStartFileRank + filesBefore + 1));
          return prefix + getFileName(files[index].name);
        },
        nullptr, [this](int index) { return UITheme::getFileIcon(files[index].name); },
        // Trailing value: "<year>  <size>", or just the size (directories show nothing).
        [this](int index) {
          if (files[index].name.empty() || files[index].name.back() == '/') return std::string("");
          if (files[index].year <= 0) return formatFileSize(files[index].size);
          return std::to_string(files[index].year) + "  " + formatFileSize(files[index].size);
        },
        false, nullptr, /*valueSmallFont=*/true);
    swipeDelete_.draw(renderer);
  }

  // Full path display
  {
    const int separatorY = pathY - metrics.verticalSpacing / 2;
    renderer.drawLine(screen.x, separatorY, screen.x + screen.width - 1, separatorY, 3, true);
    const int pathMaxWidth = screen.width - metrics.contentSidePadding * 2;
    // Left-truncate so the deepest directory is always visible
    const char* pathStr = basepath.c_str();
    const char* pathDisplay = pathStr;
    char leftTruncBuf[256];
    if (renderer.getTextWidth(SMALL_FONT_ID, pathStr) > pathMaxWidth) {
      const char ellipsis[] = "\xe2\x80\xa6";  // UTF-8 ellipsis (…)
      const int ellipsisWidth = renderer.getTextWidth(SMALL_FONT_ID, ellipsis);
      const int available = pathMaxWidth - ellipsisWidth;
      // Walk forward from the start until the suffix fits, skipping UTF-8 continuation bytes
      const char* p = pathStr;
      while (*p) {
        if (renderer.getTextWidth(SMALL_FONT_ID, p) <= available) break;
        ++p;
        while (*p && (static_cast<unsigned char>(*p) & 0xC0) == 0x80) ++p;
      }
      snprintf(leftTruncBuf, sizeof(leftTruncBuf), "%s%s", ellipsis, p);
      pathDisplay = leftTruncBuf;
    }
    renderer.drawText(SMALL_FONT_ID, screen.x + metrics.contentSidePadding, pathY, pathDisplay);
  }

  // Help text
  const char* backLabel = (basepath == "/") ? (mode == Mode::PickFirmware ? tr(STR_BACK) : tr(STR_HOME)) : tr(STR_BACK);
  // In PickFirmware mode, Confirm on a .bin returns the path to the caller (not "open"); show
  // STR_SELECT instead. Directories in the same picker still descend, so keep STR_OPEN there.
  const bool selectingFirmwareFile = mode == Mode::PickFirmware && !files.empty() && selectorIndex < files.size() &&
                                     files[selectorIndex].name.back() != '/';
  const char* confirmLabel = files.empty() ? "" : (selectingFirmwareFile ? tr(STR_SELECT) : tr(STR_OPEN));
  const auto labels = mappedInput.mapLabels(backLabel, confirmLabel, files.empty() ? "" : tr(STR_DIR_UP),
                                            files.empty() ? "" : tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  // FAST_REFRESH is a differential waveform that resolves cleanly only in the
  // panel's native portrait scan direction; in landscape repeated up/down
  // accumulates DC bias into progressive whitening. Keep FAST (snappy) and scrub
  // with one HALF every N moves (N = the user's Refresh Frequency) instead of
  // paying HALF on every move. Portrait stays pure FAST (no washout there).
  const auto orient = renderer.getOrientation();
  const bool landscape = orient == GfxRenderer::Orientation::LandscapeClockwise ||
                         orient == GfxRenderer::Orientation::LandscapeCounterClockwise;
  // Entry render scrubs (counter starts at 0) for a clean baseline, then FAST until
  // the next periodic HALF (insurance for the X3 turbo path; X4 FAST self-resyncs).
  HalDisplay::RefreshMode mode = HalDisplay::FAST_REFRESH;
  if (landscape && --pagesUntilFullRefresh <= 0) {
    mode = HalDisplay::HALF_REFRESH;
    pagesUntilFullRefresh = std::max(1, SETTINGS.getRefreshFrequency());
  }
  probe.markDrawn();
  renderer.displayBuffer(mode);
  probe.log("FBR", mode == HalDisplay::HALF_REFRESH ? "paint(half)" : "paint");
}
