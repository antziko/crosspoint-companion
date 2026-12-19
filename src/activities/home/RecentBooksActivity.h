#pragma once
#include <I18n.h>

#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"
#include "util/LibraryOrder.h"

class RecentBooksActivity final : public UiListActivity {
 public:
  explicit RecentBooksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void onResume() override;
  bool followsDisplayOrientation() const override { return true; }
  // Guards the view picker ahead of the base frame, and drives the cover pass
  // from the render tail (see loadShelfCovers).
  void render(RenderLock&&) override;

 private:
  int listCount() const override { return static_cast<int>(offsets.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool markOpeningCover(int index, const std::string& path);
  void onRowLongPress(int index) override;
  bool canSwipeDelete(int index) const override;
  void swipeDelete(int index) override;
  // Grid cursor step, clamped rather than wrapped: wrapping a 2-D cursor is
  // disorienting, and clamping to the last book keeps a partial final row
  // reachable. delta is +/-1 along the row, +/-columns for a row jump.
  void stepShelfSelection(int delta);
  // Popup input first; then, in shelf mode, a vertical swipe pages the
  // selection (the shelf viewport follows it, so nothing else scrolls it).
  bool handleCustomInput() override;
  // Confirm activates on RELEASE here (a hold is "remove from list"), and Back
  // goes home rather than finishing.
  bool handleButtons() override;
  // No-op: handleButtons() already owns every button this screen navigates
  // with. See the definition for why the base tail double-handled them.
  void navigateButtons() override;
  // "Recent Books (7)", or "Recent · Libby (7)" under a folder filter. Formatted
  // into a fixed buffer by rescan() whenever the list changes, so the header shows
  // the count without building a std::string on every repaint.
  // Move mode renames the header: the count is not what the user needs to read while the
  // side buttons are moving a book, and on a touch board the hint strip that would
  // otherwise say so has no height (UITheme::getMetrics zeroes it).
  const char* headerTitle() const override { return reorderMode ? tr(STR_MOVE_BOOK) : headerTitleBuf; }
  char headerTitleBuf[96] = "";
  void drawFooter() override;
  // The header with the current order in its right corner ("Title A-Z"); on touch a tap on
  // that half of the band flips the direction.
  void drawChrome() override;
  char sortLabelBuf[32] = "";

  // Set when a long-press has fired; input is swallowed until Confirm is released
  // again so the release doesn't also open the book.
  bool longPressFired = false;
  // OptionPopup acts on button PRESS edges; this screen acts on Confirm/Back
  // RELEASE edges. Without this latch the release that ends the press which
  // chose a view would fall straight through to handleButtons() and open the
  // selected book (or, after a Back dismissal, exit to Home). Armed when the
  // popup closes, cleared once both buttons are observed up.
  bool swallowReleaseAfterPopup = false;

  // --- list vs bookshelf -----------------------------------------------------
  // Both read SETTINGS.recentBooksView; there is no cached copy, so a change
  // made in Settings takes effect on the next entry without a sync step.
  bool isShelf() const;
  // 2 or 3; meaningless in list mode.
  int shelfColumns() const;
  // Thumbnail height chosen by the last buildShelf() for the current theme,
  // orientation and column count. Snapped to a fixed ladder, so the set of
  // cached thumb_<H>.bmp sizes stays small; mismatches against the cell are
  // cropped, never scaled (scaling darkens a pre-dithered 1-bit bitmap).
  // The cover pass and the painter must both read THIS, not recompute.
  int shelfCoverHeight() const { return shelfCoverH; }
  int shelfCoverH = 210;
  static int pickShelfCoverHeight(int bodyHeight, int cellWidth, int columns);

  // Back hold (or a header tap) opens View / Folder / Sort (and Search, Rescan card where
  // offered); each opens its picker. The view picker writes the setting, drops the stale
  // interaction table, and repaints.
  void showOptionsMenu();
  void showViewPicker();
  void showFolderPicker();
  void showSortPicker();
  // Choosing the current order again flips its direction.
  void applySort(libraryorder::Sort sort);
  void flipSortDirection();
  // Keyboard entry for the title/author filter; an empty answer clears it.
  void startSearch();
  void applySearch(const std::string& query);
  // Rebuild of the Unread list (card walk) behind a progress popup. Loop task, takes the
  // render lock itself.
  void runUnreadScan();
  bool pendingUnreadScan = false;
  // Persist `folder` (see CrossPointState::recentBooksFolder) and reload the list.
  void applyFolder(const std::string& folder);
  OptionPopup optionPopup;
  // The picker the View / Folder menu chose, opened on the next loop pass: the
  // popup is still inside its own callback when the choice arrives.
  enum class PendingPicker : uint8_t { None, View, Folder, Sort, Search };
  enum class MenuAction : uint8_t { View, Folder, Sort, Search, ClearSearch, Rescan };
  std::vector<MenuAction> menuActions;
  PendingPicker pendingPicker = PendingPicker::None;

  // Switch to `view` and do the bookkeeping a view change needs. No-op when
  // already on it. Shared by the picker and the header tap -- the ordering
  // inside is load-bearing, so there must be exactly one copy of it.
  void applyView(int view);

  // A tap on the header band opens the options menu (its right half, where the order is
  // shown, flips the direction instead). The X4 Pro
  // wires no Back button, so the Back hold that opens it is unreachable there
  // and the title is the only in-screen way in.
  static constexpr freeink::ui::ActionId ACTION_HEADER = ACTION_USER;
  static constexpr freeink::ui::ActionId ACTION_SORT_FLIP = ACTION_USER + 1;
  static void headerActionTrampoline(const freeink::ui::ActionEvent& event, void* user);
  static void sortFlipTrampoline(const freeink::ui::ActionEvent& event, void* user);
  // Touch boards: search, and rescan in the Unread view, as icons at the header's right end.
  static constexpr freeink::ui::ActionId ACTION_SEARCH_ICON = ACTION_USER + 2;
  static constexpr freeink::ui::ActionId ACTION_RESCAN_ICON = ACTION_USER + 3;
  static constexpr int HEADER_ICON_CELLS = 2;
  static void searchIconTrampoline(const freeink::ui::ActionEvent& event, void* user);
  static void rescanIconTrampoline(const freeink::ui::ActionEvent& event, void* user);
  // The icon cells within `header`, right to left (search first); returns how many there are.
  int headerIconCells(const Rect& header, Rect cells[HEADER_ICON_CELLS],
                      freeink::ui::ActionId actions[HEADER_ICON_CELLS]) const;

  // Generates any missing cover thumbnails for the shelf page on screen. Runs from
  // the render tail on the render task — it takes a GfxRenderer::FrameBufferLoan,
  // which is legal only outside a frame build, and draws its own progress popup.
  // Latched per page: shelfCoversPage is the page top it last covered (-1 = none).
  void loadShelfCovers();
  int shelfCoversPage = -1;
  bool shelfCoversLoading = false;
  // Top index of the page the last shelf build laid out.
  int shelfPageTop = 0;
  // Cells the last shelf build laid out; the swipe pager's page size. Written
  // on the render task in buildScreen, read on the loop task under RenderLock.
  int shelfPageItems = 1;

  // Cover rects the last shelf build actually drew, recorded BY the painter as it paints
  // rather than recomputed from coverGrid's layout maths -- so the targeted repaint below
  // cannot drift from what is on screen if that layout ever changes. Written on the render
  // task, read on the loop task under RenderLock, like shelfPageItems above.
  // 24 slots (192 bytes) covers the densest rung of SHELF_COVER_LADDER with room spare; a
  // build that somehow lays out more simply stops recording and falls back to a full render.
  static constexpr int MAX_SHELF_CELLS = 24;
  freeink::ui::Rect shelfCellRects[MAX_SHELF_CELLS]{};
  int shelfCellFirst = -1;  // absolute book index of shelfCellRects[0]; -1 = nothing recorded
  int shelfCellCount = 0;

  void presentListFrame() override;
  // Repaint ONLY the two covers a selection step touches and push them to the panel,
  // returning false when that is not possible (nothing recorded yet, or the step pages the
  // shelf) so the caller can fall back to a full render.
  bool repaintShelfSelection(int previous, int next);
  // One cell: clear the ring band, redraw the cover, stroke the ring when selected.
  void paintShelfCell(int index, bool selected);

  // The shelf half of buildScreen(): lays out fui::coverGrid over the whole
  // content band. Deliberately does NOT call syncListViewport() -- that helper
  // is row-height based; the shelf derives its own page from the SDK's
  // coverGridVisibleCells/coverGridTopIndexFor.
  void buildShelf(UiScreen& screen);

  // fui::coverGrid callbacks. The provider supplies titles straight out of
  // recentBooks (no parallel CoverGridItem array); the painter streams the
  // cached BMP row-by-row and must never trigger generation.
  static freeink::ui::CoverGridItem shelfItemProvider(uint16_t index, void* userData);
  static bool shelfCoverPainter(freeink::ui::DrawTarget& target, freeink::ui::Rect rect,
                                const freeink::ui::CoverGridItem& item, uint16_t index, void* userData);

  // Title-line font, matched to the OPDS browser's book rows: the touch-target
  // sized body font on touch hardware, the denser small font on X3/X4 (where it
  // also fits more of a long title before the line ellipsizes).
  bool usesBodyLabel() const;

  // --- order, groups, search, unread -----------------------------------------
  // The Unread filter (PSRAM boards): the list comes from util/UnreadBooks, not the history.
  bool unreadMode() const;
  // The Manga filter: every manga volume on the card (unreadbooks::MANGA_LIST_FILE).
  bool mangaMode() const;
  // A list the card walk writes (Unread or Manga), rather than the reading history.
  bool cardListMode() const { return unreadMode() || mangaMode(); }
  const char* listFile() const;
  libraryorder::Sort sortOrder() const;
  // Moving a book rewrites the history order, so it is offered only where the screen shows
  // that order unchanged: Recent, newest first, no search, not the Unread list.
  bool canReorder() const;
  // Author order in list view: an author with two or more books gets a header row that
  // collapses and expands their books.
  bool groupsShown() const { return !isShelf(); }  // empty groups draw nothing
  // Row offsets with this bit set are group headers (the rest of the value indexes groups).
  static constexpr uint32_t HEADER_ROW = 0x80000000u;
  bool isHeaderRow(int index) const;
  void toggleGroup(int index);
  // The window entry of a group header: its author (read from the group's first book) and
  // book count. Reads the SD card.
  RecentBook headerBook(uint32_t group) const;
  // Reload after a removal (selection clamped) or after the order changed (back to the top).
  // Loop task; take the render lock themselves.
  void reloadKeepingSelection();
  void reloadFromTop();
  // Derives `offsets` (the rows) from bookOrder and the groups' collapsed state.
  void rebuildRows();
  // The books the filter and search show, in display order, before groups collapse.
  std::vector<uint32_t> bookOrder;
  std::vector<libraryorder::Group> groups;
  // Expanded groups by author identity, so a rescan (a removal, a reorder) keeps them open.
  std::vector<uint32_t> expandedGroups;
  std::string searchQuery;

  // --- history window --------------------------------------------------------
  // Line offsets of the rows on screen (RecentBooksStore::scan over listFile(), in display
  // order, HEADER_ROW for group headers): 4 bytes a row. Titles live only in the window
  // below, so a long history costs no more heap than a short one.
  std::vector<uint32_t> offsets;
  // The folders the filter offers (one per OPDS server, then Libby), refreshed by rescan().
  std::vector<std::string> folders;
  // Rebuild offsets/folders for the current filter and drop the window. Caller
  // holds the render lock once the screen is up (the render task reads both).
  void rescan();

  // Books [windowStart, windowStart + recentBooks.size()) read from SD, and the
  // rows built over them. Moved on the render task by buildScreen/buildShelf.
  static constexpr int WINDOW_SIZE = 24;
  std::vector<RecentBook> recentBooks;
  int windowStart = 0;
  bool windowValid = false;
  // Load the window starting near `first` unless it already covers
  // [first, first + count). Render task, or loop task under the render lock.
  void ensureWindow(int first, int count);
  // Prefixes the author with "Expired" for a loan past its due date.
  static void markIfExpired(RecentBook& book);
  // The window's book at absolute `index`, or null outside it.
  const RecentBook* windowBook(int index) const;
  // A copy of the book at `index`, from the window or the store. Loop task only:
  // takes the render lock itself, so never call it while holding one.
  RecentBook entryAt(int index);
  // Row buffer over the window, rebuilt with it (not per render).
  std::vector<freeink::ui::ListItem> rowItems;
  void rebuildRowItems();

  // Move the selected entry up/down one slot, persist, and repaint. Returns false
  // (no-op) at the list boundary. Driven by Left/Right taps — a tap, not a hold,
  // because the X3 front buttons can't sustain a reliable held reading.
  bool moveSelectedUp();
  bool moveSelectedDown();

  // Show an OK/Cancel prompt to remove the given book from the Recent Books list.
  void promptRemoveBook(const std::string& path, const std::string& title);

  // What a hold on a book offers. Where Left/Right exist they already reorder, so a hold
  // goes straight to the removal prompt as it always has; on a board with no front buttons
  // (X4 Pro) the hold is the ONLY way to reach either action, so it asks which one first.
  void promptBookActions(int index);
  bool holdOffersReorder() const;

  // Move mode: the side buttons move the selected book through the list instead of moving
  // the cursor, and a tap (or Confirm/Back) leaves. Entered from promptBookActions(); the
  // only reorder route on a board with no Left/Right.
  bool reorderMode = false;
  bool handleReorderInput();
  void endReorder();
};
