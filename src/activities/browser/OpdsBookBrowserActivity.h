#pragma once
#include <OpdsParser.h>

#include <string>
#include <utility>
#include <vector>

#include "OpdsServerStore.h"
#include "activities/Activity.h"
#include "components/UiAppHost.h"
#include "util/ButtonNavigator.h"
#include "util/OpdsTruncationNotice.h"

/**
 * Activity for browsing and downloading books from an OPDS server.
 * Supports navigation through catalog hierarchy and downloading EPUBs.
 */
class OpdsBookBrowserActivity final : public Activity, private UiAppHost {
 public:
  enum class BrowserState { CHECK_WIFI, WIFI_SELECTION, LOADING, BROWSING, DOWNLOADING, ERROR, SEARCH_INPUT };

  explicit OpdsBookBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, OpdsServer server);

  void onEnter() override;
  void onExit() override;
  void onResume() override;
  bool followsDisplayOrientation() const override { return true; }
  void loop() override;
  void render(RenderLock&&) override;

 private:
  ButtonNavigator buttonNavigator;
  BrowserState state = BrowserState::LOADING;
  std::vector<OpdsEntry> entries;
  OpdsTruncationNotice truncationNotice;
  // Owns the text every entry above points at. Taken from the parser together with the
  // vector (OpdsParser::takeEntries) and released with it in releaseEntries() — an entry
  // outliving this arena is a dangling read, not an empty string.
  OpdsStringArena entriesArena;
  // Cached "book already on SD" flag per entry (1=on device, 0=not/navigation).
  // Computed once per feed load — NOT per render — so cursor moves don't re-stat
  // the SD card (~276 Storage.exists() calls/keypress before this cache). Parallel
  // to `entries`; refreshed by refreshDownloadedCache() whenever entries change.
  std::vector<uint8_t> downloadedCache;
  // Row buffer, built whenever entries changes (fetchFeed()/releaseEntries())
  // so buildBrowsingScreen() reuses it on every repaint instead of rebuilding
  // a ListItem vector per render.
  std::vector<freeink::ui::ListItem> rowItems;
  // Owned row labels: ListItem::label is a bare pointer, and the "already on
  // SD" marker prefixes the entry title, so the prefixed string needs a home
  // that outlives the build. Parallel to rowItems.
  std::vector<std::string> rowLabels;
  void rebuildRowItems();
  // Drop the feed vector (and its row buffers) to reclaim heap before TLS.
  void releaseEntries();
  std::vector<std::string> navigationHistory;
  std::string currentPath;
  std::string searchTemplate;
  bool consumeConfirm = false;
  bool consumeBack = false;
  // Set true (from the fetch progress callback, which polls Back) to abort an
  // in-flight feed download. Read/written only on the main task — fetchFeed and
  // its progress callback both run there — so no volatile/barrier needed.
  bool cancelFetch = false;
  // Largest free block measured at the previous contiguous-heap abort (fetch or
  // download), 0 if none this session. Only used to label a repeat abort as WEDGED in
  // the SD trace: nothing in this activity defragments, so an abort at the same-or-worse
  // block means retrying is futile and only onExit()'s silent restart will clear it.
  size_t lastAbortLargestBlock = 0;
  bool lockLongPressBack = false;  // swallow BACK release after long-press-to-home
  int selectorIndex = 0;
  bool leftSearchPending = false;
  std::string errorMessage;
  std::string statusMessage;
  // Transfer progress, shared by the book download and the feed fetch: bytes so far, the
  // total (0 = unknown), and when it started (0 = no transfer on screen).
  size_t downloadProgress = 0;
  size_t downloadTotal = 0;
  uint32_t transferStartMs = 0;

  OpdsServer server;  // Copied at construction — safe even if the store changes during browsing

  // Viewport memory (top/visibleRows) for the browsing list; `selected` is
  // mirrored from selectorIndex at build/move time.
  freeink::ui::ListNav listNav;
  // Set when the cancel came from the home gesture (consumed by the download
  // callback's own input pump); exit to home after the abort unwinds.
  bool goHomeAfterCancel = false;

  // Single screen fn dispatching on `state`: every state shares the themed
  // header and gets built through FreeInkUI.
  static void rootScreen(UiScreen& screen, void* user);
  static void onRowEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onSearchEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onCancelEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onRetryEvent(const freeink::ui::ActionEvent& event, void* user);
  // What the ERROR screen's retry does, shared by the Confirm press and the body tap.
  void retryFromError();
  void screenHeader(UiScreen& screen, bool withSearch);
  void buildBrowsingScreen(UiScreen& screen);
  void buildTruncationNotice(UiScreen& screen);
  // allowCache: re-parse this depth's cached body if one is on the card, skipping the
  // network entirely. Opt-in, and only the two callers that return to a page they just
  // left pass true (navigateBack, the post-download reload) — a forward navigation or an
  // explicit retry always goes to the server. See feedCachePath() in the .cpp.
  void drawTransferProgress(int x, int y, int width) const;
  void buildDownloadScreen(UiScreen& screen);
  void buildStatusScreen(UiScreen& screen);
  void activateSelected();
  // Opens the selected entry if it is a book already on the card; false otherwise.
  bool openDownloadedBook();
  bool openAfterExit = false;  // onExit() reboots into the reader rather than back here

  void checkAndConnectWifi();
  void launchWifiSelection();
  void onWifiSelectionComplete(bool connected);
  void fetchFeed(const std::string& path, bool allowCache = false);
  void refreshDownloadedCache();
  void navigateToEntry(const OpdsEntry& entry);
  void navigateBack();
  void downloadBook(const OpdsEntry& book);
  void launchSearch();
  void performSearch(const std::string& query);
  bool preventAutoSleep() override;
};
