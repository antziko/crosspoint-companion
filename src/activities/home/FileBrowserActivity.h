#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "activities/ListTouchTarget.h"
#include "activities/SwipeDeleteReveal.h"
#include "components/OptionPopup.h"
#include "util/ButtonNavigator.h"
#include "util/FileWindowSelect.h"

class FileBrowserActivity final : public Activity {
 public:
  // Books = standard reader browser; PickFirmware = filter to .bin only and return path via ActivityResult.
  enum class Mode { Books, PickFirmware };

 private:
  // Deletion
  bool removeDirFile(const std::string& fullPath);
  // Confirm-then-delete for the currently selected entry. Shared by the Confirm
  // hold and the touch hold (the only delete gesture a buttonless board has).
  void promptDeleteSelectedEntry();
  // Hold menu for the selected entry: Open/Delete/Rename on a file, Open/Delete on a
  // directory. Both hold gestures route here, so every action stays reachable on a
  // board with no Confirm pin.
  void showEntryActions();
  // Opens a file or descends into a directory. Extracted from loop() so a row tap and
  // the hold menu's Open row share one activation body.
  void openSelectedEntry();
  void startRename();
  // Renames files[selectorIndex] to `newStem` + its original extension and re-keys the
  // book's sidecar state. Every argument is an owned copy: the keyboard result arrives
  // long after `files` has been rebuilt, so a reference into it would dangle.
  void renameSelectedEntry(const std::string& oldPath, const std::string& oldEntry, const std::string& newStem,
                           const std::string& extension);

  ButtonNavigator buttonNavigator;
  // Rows the last render drew, so a tap can pick one (see ListTouchTarget).
  ListTouchTarget listTouch_;
  // Left swipe on a row reveals a trash button (Books mode).
  SwipeDeleteReveal swipeDelete_;
  // The header band the last render drew, so a tap on the title can toggle hidden files
  // (the touch counterpart of the Back-hold gesture). Zero-width until the first paint,
  // which is what makes the hit test fail safely before then.
  Rect headerTouch_{};
  // Hold menu over the current list (Open/Delete/Rename).
  OptionPopup optionPopup;

  size_t selectorIndex = 0;

  bool lockLongPressBack = false;
  bool hiddenToggleFired = false;  // swallow Back release after show-hidden-files toggle fires
  // True when this activity was entered while Confirm was already held; we must swallow the next
  // release so we don't immediately auto-open the first entry.
  bool lockNextConfirmRelease = false;
  // OptionPopup acts on button PRESS edges; this screen activates on Confirm RELEASE.
  // Without this latch the release that ends the press which chose a menu option falls
  // straight through and opens the selected entry. Armed when the popup closes, cleared
  // once both buttons are observed up.
  bool swallowReleaseAfterPopup = false;

  Mode mode = Mode::Books;

  // One listed entry: display name (directories keep a trailing "/") plus the
  // file size in bytes (0 for directories). Size is read from the directory entry
  // during the window scan — no extra SD I/O — and kept beside the name so sorting
  // never desyncs the two. `year` is the EPUB's publication year: 0 when it has none or
  // is not an EPUB, BookYearCache::YEAR_UNKNOWN until read (see probeNextYear).
  struct FileEntry {
    std::string name;
    uint32_t size = 0;
    int16_t year = 0;
  };

  // Files state. `files` holds only ONE on-screen window of the folder, not the whole
  // listing, so RAM is bounded regardless of how many files the folder has (the fix for
  // OOM-aborts on huge folders). The directory is re-scanned once per page-turn and a
  // bounded WindowSelector keeps just the visible window in sorted order.
  std::string basepath = "/";
  std::vector<FileEntry> files;  // current window, ascending, size <= windowCapacity()
  std::unique_ptr<char[]> fileNameBuffer;

  // Window cursors + paging state (derived each load).
  std::string winFirst;            // first name in the current window
  std::string winLast;             // last name in the current window
  bool hasPrev = false;            // a matching entry exists before winFirst
  bool hasNext = false;            // a matching entry exists after winLast
  size_t totalMatches = 0;         // total matching entries in the folder (dirs + files)
  size_t totalFiles = 0;           // total matching non-directory entries (for the title count)
  size_t windowStartRank = 0;      // 0-based global rank of the window's first row (all entries)
  size_t windowStartFileRank = 0;  // 0-based files-only rank of the window's first row (for the "N." prefix)
  int pagesUntilFullRefresh = 0;   // landscape ghost-scrub cadence counter (0 = scrub next render)

  // Window loading. loadWindow() does the single directory scan; the wrappers pick the mode.
  // NOTE: cursor is taken BY VALUE on purpose. pageDown/pageUp pass the winLast/winFirst members
  // as the cursor, and loadWindow clears those members at the top — a const-ref param would alias
  // a string that gets cleared mid-call, collapsing the cursor to "" (stuck-on-page-1 bug).
  void loadWindow(filewindow::WindowSelector::Mode mode, std::string cursor);
  void loadFirstWindow();                              // top of the folder
  void loadLastWindow();                               // bottom of the folder
  void loadWindowContaining(const std::string& name);  // window starting at `name` (position restore)
  void reloadCurrentWindow();                          // re-load around the current top (after delete/toggle)
  void pageDown();                                     // next window (wraps to first)
  void pageUp();                                       // previous window (wraps to last)
  size_t windowCapacity() const;                       // on-screen rows = window size
  // Years: the window is drawn first, then loop() reads one missing year per pass and
  // redraws once the window is done, if any year turned up.
  void lookupCachedYears();
  void probeNextYear();
  bool yearsPending = false;
  bool yearFound = false;
  bool accepts(const char* name, bool isDir) const;  // shared list filter

 public:
  explicit FileBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath = "/",
                               Mode mode = Mode::Books)
      : Activity("FileBrowser", renderer, mappedInput),
        mode(mode),
        basepath(initialPath.empty() ? "/" : std::move(initialPath)) {}
  void onEnter() override;
  void onExit() override;
  void onResume() override;
  bool followsDisplayOrientation() const override { return true; }
  void loop() override;
  void render(RenderLock&&) override;
};
