#include "RecentBooksActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <SdDebugLog.h>
#include <Xtc.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <iterator>
#include <memory>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/util/ChoicePromptActivity.h"
#include "components/ListCursor.h"
#include "components/TranslationBadge.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "util/BookDelete.h"
#include "util/LoanExpiry.h"
#include "util/PageTranslationStore.h"
#include "util/RecentBooksLine.h"
#include "util/StringUtils.h"

namespace fui = freeink::ui;

namespace {
// Hold threshold for the long-press "remove from list" action (firmware convention).
constexpr unsigned long LONG_PRESS_MS = 1000;
// The folder picker fits 16 rows: "All" and this many folders.
constexpr size_t MAX_FOLDERS = 15;
// Where the Libby plugin puts its loans.
constexpr char LIBBY_FOLDER[] = "Libby";

// The folders the filter offers: each OPDS server's download folder (named
// after the server, see OpdsBookBrowserActivity's serverFolder), then Libby's.
std::vector<std::string> filterFolders() {
  std::vector<std::string> folders;
  folders.reserve(std::min(OPDS_STORE.getCount() + 1, MAX_FOLDERS));
  const auto add = [&folders](std::string folder) {
    if (folder.empty() || folders.size() >= MAX_FOLDERS) return;
    if (std::find(folders.begin(), folders.end(), folder) == folders.end()) folders.push_back(std::move(folder));
  };
  for (const auto& server : OPDS_STORE.getServers()) {
    if (!server.name.empty()) add(StringUtils::sanitizeFilename(server.name));
  }
  add(LIBBY_FOLDER);
  add(loanexpiry::FOLDER_NAME);
  return folders;
}

// Allowed shelf thumbnail heights, largest first. A LADDER rather than a height
// computed from the cell: an exactly-fitted height would mint a new
// thumb_<H>.bmp on every theme, rotation and column change, and each of those
// pays a full decode pass over every book. Snapping to this fixed set keeps the
// possible sizes countable while still letting the layout adapt -- the content
// band is NOT predictable from the panel alone (Lyra's headerHeight is 84 where
// Base's is 45, and the theme's verticalSpacing comes off the top too), so a
// pair of hardcoded heights renders 3x2 on some themes and 3x3 on others.
// Epub::generateThumbBmp fixes the aspect at height * 0.6. There is no caption
// band under the tiles, so the whole cell is cover.
// Stepped at 10px through the band the shelf actually lands in (a 480-wide
// portrait panel fits 200-380 here): the coarse 30-40px steps this replaced
// quantised so hard that freeing the button-hint strip bought no growth at all
// -- 3x3 cleared the 230 rung by 2px and fell back to 210.
constexpr int SHELF_COVER_LADDER[] = {380, 370, 360, 350, 340, 330, 320, 310, 300, 290, 280, 270,
                                      260, 250, 240, 230, 220, 210, 200, 190, 180, 165, 150};

// Selection ring geometry. The stroke is drawn INSIDE its rect
// (GfxRenderer::drawRect), and coverGrid builds that rect as the cover grown by
// selectedCoverFrameGap on each side -- so the ring's innermost pixel lands
// SHELF_RING_GAP - SHELF_RING_WIDTH away from the cover. The gap must therefore
// exceed the stroke width, or the ring sits directly on the cover edge and
// vanishes against an all-black thumbnail. SHELF_RING_PAD is that surviving
// white moat.
constexpr int16_t SHELF_RING_WIDTH = 3;
constexpr int16_t SHELF_RING_PAD = 3;
constexpr int16_t SHELF_RING_GAP = SHELF_RING_PAD + SHELF_RING_WIDTH;
// The ring grows outward from the cover, so the cell must reserve the whole gap
// or the stroke is clipped. Not gap + width: the stroke is drawn inward from
// the frame rect and is already inside the gap.
constexpr int16_t SHELF_CELL_INSET = SHELF_RING_GAP;

// Gap to hand coverGrid so that all `count + 1` white channels along one axis
// -- the two outer margins and the `count - 1` between covers -- come out the
// same width.
//
// The channel is `slot` wide. An interior one is built from the cell inset on
// each of the two neighbouring cells plus the grid gap; an edge one from a
// single inset plus the outer margin. Solving both for the same slot gives
// gap = slot - 2 * inset, and centring the grid rect then yields the matching
// margin = slot - inset for free.
//
// Zero when the covers already fill the axis, which reproduces the old
// flush-packed layout rather than overlapping the cells.
int16_t evenGap(const int available, const int coverExtent, const int count) {
  if (count <= 0) return 0;
  const int slot = (available - count * coverExtent) / (count + 1);
  const int gap = slot - 2 * SHELF_CELL_INSET;
  return gap > 0 ? static_cast<int16_t>(gap) : 0;
}
}  // namespace

bool RecentBooksActivity::isShelf() const { return SETTINGS.recentBooksView != CrossPointSettings::RECENT_VIEW_LIST; }

int RecentBooksActivity::shelfColumns() const {
  return SETTINGS.recentBooksView == CrossPointSettings::RECENT_VIEW_SHELF_2COL ? 2 : 3;
}

// Largest ladder height that still lets `columns` rows of covers fit the
// measured band -- so "Bookshelf 3x3" really is 3x3, on every theme and both
// panels, rather than silently degrading to 3x2. Falls through to the ladder
// floor when even that will not fit (landscape), where the grid pages instead
// of shrinking the covers to stamps.
//
// Measured against zero inter-row gap: whatever the chosen height leaves over
// becomes the gap, distributed by buildShelf(). Reserving a gap here instead
// would come straight off the cover.
int RecentBooksActivity::pickShelfCoverHeight(const int bodyHeight, const int cellWidth, const int columns) {
  const int rows = columns;  // 2 columns -> 2 rows, 3 columns -> 3 rows
  const int innerWidth = cellWidth - 2 * SHELF_CELL_INSET;
  for (const int height : SHELF_COVER_LADDER) {
    const int needed = rows * (height + 2 * SHELF_CELL_INSET);
    if (needed <= bodyHeight && height * 3 / 5 <= innerWidth) return height;
  }
  return SHELF_COVER_LADDER[std::size(SHELF_COVER_LADDER) - 1];
}

RecentBooksActivity::RecentBooksActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("RecentBooks", renderer, mappedInput, /*wantsTouchLongPress=*/true) {}

bool RecentBooksActivity::usesBodyLabel() const { return mappedInput.hasTouch(); }

void RecentBooksActivity::rescan() {
  folders = filterFolders();
  // A filter for a server since renamed or removed falls back to every book.
  std::string& filter = APP_STATE.recentBooksFolder;
  if (!filter.empty() && std::find(folders.begin(), folders.end(), filter) == folders.end()) {
    filter.clear();
    APP_STATE.saveToFile();
  }

  struct ScanContext {
    std::vector<uint32_t>& offsets;
    const std::string& filter;
  } ctx{offsets, filter};
  offsets.clear();
  offsets.reserve(RecentBooksStore::MAX_RECENT_BOOKS);
  RECENT_BOOKS.scan(
      [](void* raw, const std::string_view path, const uint32_t offset) {
        auto& c = *static_cast<ScanContext*>(raw);
        const bool shown = c.filter.empty() || recentline::topFolder(path) == c.filter;
        if (shown && c.offsets.size() < static_cast<size_t>(RecentBooksStore::MAX_RECENT_BOOKS)) {
          c.offsets.push_back(offset);
        }
        return true;
      },
      &ctx);

  rowItems.clear();  // aliases recentBooks
  recentBooks.clear();
  windowValid = false;

  // Header count. Empty stays bare -- the body already says "no recent books",
  // so a "(0)" in the title only repeats it.
  // The filter stays in the title even when it empties the list.
  if (!filter.empty()) {
    snprintf(headerTitleBuf, sizeof(headerTitleBuf), "%s · %s (%d)", tr(STR_MENU_RECENT_BOOKS), filter.c_str(),
             listCount());
  } else if (offsets.empty()) {
    snprintf(headerTitleBuf, sizeof(headerTitleBuf), "%s", tr(STR_MENU_RECENT_BOOKS));
  } else {
    snprintf(headerTitleBuf, sizeof(headerTitleBuf), "%s (%d)", tr(STR_MENU_RECENT_BOOKS), listCount());
  }
}

// Loans (Libby and /Expired only, to keep the key-file reads off every other row) whose
// due date has passed show "Expired" in front of the author.
void RecentBooksActivity::markIfExpired(RecentBook& book) {
  const std::string_view top = recentline::topFolder(book.path);
  if (top != LIBBY_FOLDER && top != loanexpiry::FOLDER_NAME) return;
  if (!loanexpiry::isExpired(book.path)) return;
  std::string label = tr(STR_LOAN_EXPIRED_LABEL);
  if (!book.author.empty()) label += " · " + book.author;
  book.author = std::move(label);
}

void RecentBooksActivity::ensureWindow(const int first, const int count) {
  const int total = listCount();
  if (total == 0) {
    rowItems.clear();
    recentBooks.clear();
    windowValid = false;
    return;
  }
  if (windowValid && first >= windowStart && first + count <= windowStart + static_cast<int>(recentBooks.size())) {
    return;
  }
  // Centre the requested rows in the window, so a step either way stays inside it.
  const int start = std::clamp(first - (WINDOW_SIZE - count) / 2, 0, std::max(0, total - WINDOW_SIZE));
  const int size = std::min(WINDOW_SIZE, total - start);
  rowItems.clear();  // aliases recentBooks
  recentBooks.clear();
  recentBooks.reserve(WINDOW_SIZE);
  for (int i = 0; i < size; i++) {
    RecentBook book;
    if (!RECENT_BOOKS.readAt(offsets[start + i], book)) LOG_ERR("RBA", "Unreadable recent entry %d", start + i);
    markIfExpired(book);
    recentBooks.push_back(std::move(book));
  }
  windowStart = start;
  windowValid = true;
  rebuildRowItems();
}

const RecentBook* RecentBooksActivity::windowBook(const int index) const {
  const int slot = index - windowStart;
  if (!windowValid || slot < 0 || slot >= static_cast<int>(recentBooks.size())) return nullptr;
  return &recentBooks[slot];
}

RecentBook RecentBooksActivity::entryAt(const int index) {
  RecentBook book;
  uint32_t offset = 0;
  {
    RenderLock lock(*this);  // the render task moves the window
    if (const RecentBook* cached = windowBook(index)) return *cached;
    if (index < 0 || index >= listCount()) return book;
    offset = offsets[index];
  }
  RECENT_BOOKS.readAt(offset, book);
  return book;
}

// Derives rowItems from the window. Called whenever the window moves, so
// buildScreen() reuses the cached rows on every repaint instead of rebuilding
// them per render.
void RecentBooksActivity::rebuildRowItems() {
  rowItems.clear();
  rowItems.reserve(recentBooks.size());
  for (const auto& book : recentBooks) {
    fui::ListItem item;
    item.label = book.title.c_str();
    if (!book.author.empty()) item.subtitle = book.author.c_str();
    item.icon = listIconFor(UITheme::getFileIcon(book.path), 32);  // subtitle rows carry the larger icon
    item.actionValue = static_cast<int16_t>(windowStart + rowItems.size());
    rowItems.push_back(item);
  }

  // Shelf mode prewarms nothing here. The resident glyph table is exactly what
  // would pin the ~26.6KB contiguous block the cover decoder needs, and the
  // cover pass runs before any of these labels are worth caching. The single
  // title prewarm it does want is issued from loadShelfCovers() once the decode
  // pass is done and the heap has settled.
  if (isShelf()) return;

  // One SD pass for every CJK title/author on the screen; repaints then hit the resident
  // tables instead of re-reading per string. Authors draw bold and titles regular (see
  // buildScreen), so they need separate per-style prewarms, and the title line follows the
  // same font branch the rows are drawn with. Getter form: no concatenated copy, whose
  // bare-new growth is what abort()s under heap pressure. See GfxRenderer::prewarmFallbackText().
  const auto count = static_cast<uint32_t>(recentBooks.size());
  renderer.prewarmFallbackText(
      usesBodyLabel() ? uiScaleSpec().bodyFontId : uiScaleSpec().smallFontId,
      [](const void* ctx, uint32_t i) -> const char* {
        return (*static_cast<const std::vector<RecentBook>*>(ctx))[i].title.c_str();
      },
      &recentBooks, count);
  renderer.prewarmFallbackText(
      uiScaleSpec().smallFontId,
      [](const void* ctx, uint32_t i) -> const char* {
        return (*static_cast<const std::vector<RecentBook>*>(ctx))[i].author.c_str();
      },
      &recentBooks, count, EpdFontFamily::BOLD);
}

// Swaps with the neighbour in the FILTERED order, which may sit several books
// away in the full history; the books between keep their places.
bool RecentBooksActivity::moveSelectedUp() {
  const int index = nav.selected;
  if (index <= 0 || index >= listCount()) return false;
  if (!RECENT_BOOKS.swapEntries(entryAt(index - 1).path, entryAt(index).path)) return false;
  {
    // rescan() empties recentBooks and rowItems, whose label/subtitle pointers
    // the render task dereferences; mutate under the render lock (same race as
    // FileBrowserActivity, #3034). Released before requestUpdate().
    RenderLock lock(*this);
    nav.selected--;
    rescan();
    // The rows swapped under the published interaction table, so a tap arriving
    // before the next render would activate by the pre-move index; and without
    // follow() the moved row can walk off the top of the viewport, which just
    // looks like the book disappearing.
    closeRouting();
    nav.follow(listCount());
  }
  requestUpdate();
  return true;
}

bool RecentBooksActivity::moveSelectedDown() {
  const int index = nav.selected;
  if (index < 0 || index + 1 >= listCount()) return false;
  if (!RECENT_BOOKS.swapEntries(entryAt(index).path, entryAt(index + 1).path)) return false;
  {
    RenderLock lock(*this);  // see moveSelectedUp()
    nav.selected++;
    rescan();
    closeRouting();
    nav.follow(listCount());
  }
  requestUpdate();
  return true;
}

// One row of covers per press, wrapping at the ends the way list mode already does
// (ButtonNavigator::nextIndex/previousIndex are modulo). Clamping instead turned a vertical
// press into a sideways one -- Up on the top row slid to the first cover and stopped -- so
// the last page was unreachable without stepping through every row.
//
// The COLUMN is carried across the wrap so the cursor stays in its lane, and a partial last
// row that has no cover in that column takes its last one instead. `delta` is +/- the column
// count, which is where the grid width comes from.
void RecentBooksActivity::stepShelfSelection(const int delta) {
  const int count = listCount();
  if (count <= 0 || delta == 0) return;
  const int columns = delta < 0 ? -delta : delta;
  const int lastRow = (count - 1) / columns;
  const int currentRow = nav.selected / columns;
  const int column = nav.selected % columns;

  int target = nav.selected + delta;
  if (target >= count) {
    // Down past the end: a partial last row may still hold a cover in another column, so
    // reach that first and only wrap once the cursor is already standing on it.
    target = (currentRow < lastRow) ? count - 1 : std::min(column, count - 1);
  } else if (target < 0) {
    // Up past the top: same column on the last row, which pages the shelf to the end.
    target = std::min(lastRow * columns + column, count - 1);
  }
  if (target == nav.selected) return;
  // A full render re-opens and re-decodes EVERY visible cover from the SD card and then
  // refreshes the whole panel, when all that changed is which cover wears the ring.
  if (!repaintShelfSelection(nav.selected, target)) moveSelectionTo(target);
}

void RecentBooksActivity::paintShelfCell(const int index, const bool selected) {
  const fui::Rect cover = shelfCellRects[index - shelfCellFirst];
  const int ringX = cover.x - SHELF_RING_GAP;
  const int ringY = cover.y - SHELF_RING_GAP;
  const int ringW = cover.width + SHELF_RING_GAP * 2;
  const int ringH = cover.height + SHELF_RING_GAP * 2;

  // ONLY the ring band is touched. coverGrid strokes the ring inside the cover grown by
  // SHELF_RING_GAP, leaving SHELF_RING_PAD of white between stroke and cover, so the cover's
  // own pixels are identical selected or not -- and coverGrid resolves the cell background
  // from a state with StateSelected masked out, so that does not change either. Re-decoding
  // the thumbnail to redraw pixels that cannot have changed cost ~85ms per cell on an X3
  // (measured: draw=165 for two cells, against ~1 here).
  //
  // The stroke only adds ink, so the band is cleared first or a ring being removed would
  // stay on screen. Four strips around the cover rather than one fill over it.
  renderer.fillRect(ringX, ringY, ringW, SHELF_RING_GAP, false);                           // above
  renderer.fillRect(ringX, cover.y + cover.height, ringW, SHELF_RING_GAP, false);          // below
  renderer.fillRect(ringX, cover.y, SHELF_RING_GAP, cover.height, false);                  // left
  renderer.fillRect(cover.x + cover.width, cover.y, SHELF_RING_GAP, cover.height, false);  // right

  if (selected) renderer.drawRect(ringX, ringY, ringW, ringH, SHELF_RING_WIDTH, true);
}

bool RecentBooksActivity::repaintShelfSelection(const int previous, const int next) {
  if (!isShelf()) return false;

  // Taken before the geometry is read, not just around the drawing: shelfCellRects and the
  // window bounds are written by the render task, and a build landing between the check and
  // the paint would leave this drawing into last frame's layout.
  RenderLock lock(*this);
  if (shelfCellFirst < 0 || shelfCellCount <= 0) return false;  // nothing recorded yet
  // A removal can shrink the list before its re-render lands, leaving the recording wider
  // than the data. The painter and the provider both bound-check, so this is not a safety
  // gate -- it stops the fast path drawing a blank cell where a full build would reflow.
  const int count = listCount();
  if (previous >= count || next >= count || previous < 0 || next < 0) return false;
  const int previousSlot = previous - shelfCellFirst;
  const int nextSlot = next - shelfCellFirst;
  // Either end off the current page means the viewport moves, which only a full build can
  // lay out.
  if (previousSlot < 0 || previousSlot >= shelfCellCount) return false;
  if (nextSlot < 0 || nextSlot >= shelfCellCount) return false;

  const unsigned long drawStart = millis();
  nav.selected = next;
  paintShelfCell(previous, false);
  paintShelfCell(next, true);
  const unsigned long drawMs = millis() - drawStart;

  const fui::Rect& from = shelfCellRects[previousSlot];
  const fui::Rect& to = shelfCellRects[nextSlot];
  constexpr int ring = SHELF_RING_GAP;
  const unsigned long displayStart = millis();
  if (renderer.isX3()) {
    // The X3 panel has no windowed refresh -- HalDisplay::displayWindow falls back to a full
    // FAST one -- so asking for two windows would cost two full-frame refreshes. One is
    // strictly better, and the saved cover decodes are the win on that board.
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    renderer.displayWindowRegion(from.x - ring, from.y - ring, from.width + ring * 2, from.height + ring * 2);
    renderer.displayWindowRegion(to.x - ring, to.y - ring, to.width + ring * 2, to.height + ring * 2);
  }
  SdDebugLog::log("RBA", "shelf step %d->%d draw=%lu display=%lu windowed=%d", previous, next, drawMs,
                  millis() - displayStart, renderer.isX3() ? 0 : 1);
  return true;
}

void RecentBooksActivity::onEnter() {
  UiListActivity::onEnter();

  app.on(ACTION_HEADER, &RecentBooksActivity::headerActionTrampoline, this);

  // One of the few non-reader screens that follows SETTINGS.displayOrientation
  // (the hold-to-rotate gesture is handled in loop(), see resolveSideNavAction).
  ReaderUtils::applyOrientation(renderer, SETTINGS.displayOrientation);

  // Books whose files are gone are not swept here: checking hundreds of paths
  // would stall the screen. Deleting through the File Browser removes them, and
  // opening one that has vanished drops it (activateIndex).
  rescan();
}

void RecentBooksActivity::onExit() {
  Activity::onExit();

  // Reset orientation back to portrait for the rest of the UI.
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  // rowItems' label/subtitle pointers alias recentBooks' strings; drop both.
  rowItems.clear();
  recentBooks.clear();
  offsets.clear();
  folders.clear();
  windowValid = false;
}

void RecentBooksActivity::activateIndex(const int index) {
  // The interaction table can deliver a row index captured before a removal
  // shrank the list; the next render re-registers the rows.
  if (index < 0 || index >= listCount()) return;
  // Opening the book leaves this screen; a lingering flash would gray an
  // unrelated row when the list next appears.
  app.clearTapFlash();
  const RecentBook book = entryAt(index);
  if (book.path.empty()) return;
  if (RecentBooksStore::isMissing(book)) {
    // Moved or deleted outside the File Browser: drop it rather than open nothing.
    LOG_DBG("RBA", "Recent book is gone, removing: %s", book.path.c_str());
    RECENT_BOOKS.removeByPath(book.path);
    {
      RenderLock lock(*this);
      closeRouting();
      rescan();
      if (nav.selected >= listCount()) nav.selected = std::max(0, listCount() - 1);
      nav.follow(listCount());
    }
    requestUpdate(true);
    return;
  }
  LOG_DBG("RBA", "Selected recent book: %s", book.path.c_str());
  onSelectBook(book.path);
}

void RecentBooksActivity::onRowLongPress(const int index) {
  if (index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  promptBookActions(index);
}

// List view only: the bookshelf's covers are not rows, and reorder mode owns the gestures.
bool RecentBooksActivity::canSwipeDelete(const int /*index*/) const { return !isShelf() && !reorderMode; }

void RecentBooksActivity::swipeDelete(const int index) {
  const RecentBook book = entryAt(index);
  promptRemoveBook(book.path, book.title);
}

// Left/Right reorder on any board that has them, so a hold there keeps meaning exactly one
// thing (remove) and needs no menu in front of it. A touch-only board wires neither, which
// leaves the hold as the only way in to either action.
bool RecentBooksActivity::holdOffersReorder() const {
  return !mappedInput.isAvailable(MappedInputManager::Button::Left);
}

void RecentBooksActivity::promptBookActions(const int index) {
  if (index < 0 || index >= listCount()) return;
  const RecentBook book = entryAt(index);
  const std::string path = book.path;
  const std::string title = book.title;
  if (!holdOffersReorder()) {
    promptRemoveBook(path, title);
    return;
  }
  // The book's own title is the dialog title: the two actions read as a sentence about it,
  // and the removal prompt that may follow names it again anyway.
  const char* options[] = {tr(STR_MOVE_BOOK), tr(STR_REMOVE_BUTTON)};
  optionPopup.show(title.c_str(), options, 2, 0, [this, index, path, title](const int choice) {
    if (choice == 0) {
      if (index >= listCount()) return;
      // Move what the user held, not whatever the cursor was on: on a touch board the
      // cursor is still withheld (ListCursor) and sits wherever the last button press left it.
      moveSelectionTo(index);
      reorderMode = true;
      requestUpdate();
      return;
    }
    promptRemoveBook(path, title);
  });
  requestUpdate();
}

void RecentBooksActivity::endReorder() {
  reorderMode = false;
  // The side presses that moved the book revealed the cursor for every list
  // (MappedInputManager::update): withhold it again. They were moving a book, not choosing
  // one, and a finger that opens a book by tapping it needs no highlight afterwards.
  ListCursor::hide();
  requestUpdate();
}

// Move mode owns every input while it is on: the side buttons move the book, and anything
// else the user can reach on a touch-only board (a tap, the Back edge-swipe) leaves the mode
// rather than acting on the list underneath it.
bool RecentBooksActivity::handleReorderInput() {
  if (listCount() == 0) {
    endReorder();
    return true;
  }
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY) || mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
      mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    endReorder();
    return true;
  }

  // resolveSideNavAction, not a bare release: the side buttons keep the hold-to-rotate
  // gesture here, and that is what decides whether a step fires on press or on release.
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Up)) {
    case ReaderUtils::SideNavAction::STEP:
      moveSelectedUp();
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, 1);
      requestUpdate();
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Down)) {
    case ReaderUtils::SideNavAction::STEP:
      moveSelectedDown();
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, -1);
      requestUpdate();
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
  return true;
}

bool RecentBooksActivity::handleButtons() {
  // The picker selects on a Confirm PRESS and dismisses on a Back PRESS; this
  // screen opens a book on the Confirm RELEASE and goes Home on the Back
  // RELEASE. Swallow whichever release ends the press that closed the popup,
  // or picking "Bookshelf 3x3" also opens the highlighted book.
  if (swallowReleaseAfterPopup) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
        !mappedInput.isPressed(MappedInputManager::Button::Back)) {
      swallowReleaseAfterPopup = false;
    }
    return true;
  }

  // After a long-press has fired, swallow input until Confirm is physically released
  // (so the release doesn't also open the book; re-arm only once the button is up).
  if (longPressFired) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      longPressFired = false;
    }
    return true;
  }

  // Reorder: tap Left = move the selected book up, tap Right = move it down. The
  // cursor is moved with the Up/Down side buttons instead. Tap-based (not hold-based)
  // because the X3 front buttons bounce into a stream of release events when held, so
  // a sustained-press gesture never registers there — only discrete taps are reliable.
  // Intercept before the buttonNavigator block so Left/Right don't also move the cursor.
  // Shelf mode retargets this pair: Left/Right walk the cursor along the row
  // (side Up/Down jump a whole row), which is the only mapping that reads as
  // 2-D. Reordering has no button on the shelf as a result — switch to List to
  // reorder.
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (isShelf()) {
      stepShelfSelection(-1);
    } else {
      moveSelectedUp();
    }
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (isShelf()) {
      stepShelfSelection(1);
    } else {
      moveSelectedDown();
    }
    return true;
  }

  // Long-press Confirm on the selected book: prompt to remove it from the list.
  // Fires when the hold times out while still held (firmware hold-to-act pattern,
  // cf. FileBrowserActivity BACK long-press).
  if (listCount() > 0 && nav.selected < listCount() && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= LONG_PRESS_MS) {
    longPressFired = true;
    promptBookActions(nav.selected);
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (listCount() > 0 && nav.selected < listCount()) {
      activateIndex(nav.selected);
      return true;
    }
  }

  // Back hold opens the List / Bookshelf picker. wasLongPressed (not a
  // hand-rolled isPressed + getHeldTime pair) because it also marks the
  // eventual Back release to be swallowed — otherwise that release falls
  // through to the short-press goHome handler below.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Back, LONG_PRESS_MS)) {
    showOptionsMenu();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    onGoHome();
    return true;
  }

  // LOCAL(feat): side Up/Down are STEP-or-ROTATE, not plain navigation, so the
  // base handler is deliberately not called for them. Holding a side button
  // cycles the display orientation (this is one of the few non-reader screens
  // that follows SETTINGS.displayOrientation); Left/Right are reserved for
  // reordering above. Upstream has neither gesture and just returns false here.
  const int listSize = listCount();
  bool consumed = false;

  // Cursor moves on the Up/Down side buttons only — Left/Right are reserved for
  // reordering above, so they are deliberately excluded from navigation here.
  // Single-step only (no continuous page-jump): holding side Up/Down is
  // reserved for the display-orientation-cycle gesture instead.
  // moveSelectionTo (not a bare nav.selected write): it takes the render lock
  // and pulls the viewport to the new selection, which a raw write does not.
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Down)) {
    case ReaderUtils::SideNavAction::STEP:
      // Shelf: down a whole row. List: the next row.
      if (isShelf()) {
        stepShelfSelection(shelfColumns());
      } else {
        moveSelectionTo(ButtonNavigator::nextIndex(nav.selected, listSize));
      }
      consumed = true;
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, -1);
      requestUpdate();
      consumed = true;
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
  switch (ReaderUtils::resolveSideNavAction(mappedInput, MappedInputManager::Button::Up)) {
    case ReaderUtils::SideNavAction::STEP:
      if (isShelf()) {
        stepShelfSelection(-shelfColumns());
      } else {
        moveSelectionTo(ButtonNavigator::previousIndex(nav.selected, listSize));
      }
      consumed = true;
      break;
    case ReaderUtils::SideNavAction::ROTATE:
      ReaderUtils::cycleDisplayOrientation(renderer, 1);
      requestUpdate();
      consumed = true;
      break;
    case ReaderUtils::SideNavAction::NONE:
      break;
  }
  // false when nothing fired, so touch and swipe still reach the rest of loop().
  return consumed;
}

// This screen owns all four navigable buttons itself (handleButtons): side
// Up/Down step or rotate, front Left/Right reorder. The base tail would claim
// the same four — its next/previous sets are {Down, Right} / {Up, Left} — and
// on a different edge: it steps on RELEASE where resolveSideNavAction's default
// branch steps on PRESS, so every side tap moved the cursor twice, and holding
// Left/Right page-jumped the cursor before the release reordered whatever book
// had scrolled under it.
void RecentBooksActivity::navigateButtons() {}

void RecentBooksActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;

  // Timed against the "shelf step" line below, which is the same screen change done
  // incrementally: this path redraws every visible cover from SD and refreshes the whole
  // panel, that one touches two cells.
  const unsigned long renderStart = millis();
  UiListActivity::render(std::move(lock));
  if (isShelf()) {
    SdDebugLog::log("RBA", "shelf full ms=%lu cells=%d sel=%d", millis() - renderStart, shelfCellCount,
                    nav.selected.load());
  }

  // Cover generation runs AFTER the first paint, so the shelf appears
  // immediately with empty frames and fills in behind the progress popup,
  // rather than stalling on up to ten decodes before anything is on screen.
  if (isShelf() && listCount() > 0 && shelfCoversPage != shelfPageTop && !shelfCoversLoading) {
    shelfCoversLoading = true;
    loadShelfCovers();
  }
}

// The one place a view change is applied. Both entry points -- the Back-hold
// picker and the header tap -- come through here, because the ordering below is
// load-bearing and a second copy would drift out of step with it.
void RecentBooksActivity::applyView(const int view) {
  if (view < 0 || view >= CrossPointSettings::RECENT_VIEW_COUNT) return;
  if (SETTINGS.recentBooksView == static_cast<uint8_t>(view)) return;
  {
    // The published interaction table indexes the OLD view's hit rects; a tap
    // arriving before the next render would activate by them. Same reason
    // moveSelectedUp closes it.
    RenderLock renderLock(*this);
    SETTINGS.recentBooksView = static_cast<uint8_t>(view);
    closeRouting();
    // The new view wants its own cover pass (or none at all), and its own
    // glyph prewarm.
    shelfCoversPage = -1;
    shelfCoversLoading = false;
    // rowItems' label pointers are what the render task dereferences, and the
    // prewarm inside depends on the new view -- both must move under the lock,
    // like moveSelectedUp's reload does.
    rebuildRowItems();
    nav.follow(listCount());
    SETTINGS.saveToFile();
  }
  requestUpdate(true);
}

// View / Folder. Opened by a Back hold or a header tap.
void RecentBooksActivity::showOptionsMenu() {
  static constexpr StrId OPTIONS[] = {StrId::STR_RECENT_MENU_VIEW, StrId::STR_RECENT_MENU_FOLDER};
  optionPopup.show(StrId::STR_MENU_RECENT_BOOKS, OPTIONS, 2, 0,
                   [this](const int idx) { pendingPicker = idx == 0 ? PendingPicker::View : PendingPicker::Folder; });
  requestUpdate();
}

// All / each OPDS server's folder / Libby.
void RecentBooksActivity::showFolderPicker() {
  std::vector<std::string> options;
  options.reserve(folders.size() + 1);
  options.emplace_back(tr(STR_RECENT_FOLDER_ALL));
  for (const auto& folder : folders) options.push_back(folder);
  const auto it = std::find(folders.begin(), folders.end(), APP_STATE.recentBooksFolder);
  const int selected = it == folders.end() ? 0 : 1 + static_cast<int>(it - folders.begin());
  optionPopup.show(StrId::STR_RECENT_MENU_FOLDER, options, selected, [this](const int idx) {
    if (idx == 0) {
      applyFolder("");
    } else if (idx - 1 < static_cast<int>(folders.size())) {
      applyFolder(folders[idx - 1]);
    }
  });
  requestUpdate();
}

void RecentBooksActivity::applyFolder(const std::string& folder) {
  if (APP_STATE.recentBooksFolder == folder) return;
  APP_STATE.recentBooksFolder = folder;
  APP_STATE.saveToFile();
  {
    RenderLock lock(*this);  // the render task reads offsets and the window
    closeRouting();
    rescan();
    nav.selected = 0;
    nav.top = 0;
    shelfCoversPage = -1;
    nav.follow(listCount());
  }
  requestUpdate(true);
}

// List / Bookshelf 2x2 / Bookshelf 3x3. Opened from the View / Folder menu; the
// same three values are also on the Settings > Library & Storage row.
void RecentBooksActivity::showViewPicker() {
  static constexpr StrId OPTIONS[] = {StrId::STR_VIEW_LIST, StrId::STR_VIEW_SHELF_2, StrId::STR_VIEW_SHELF_3};
  optionPopup.show(StrId::STR_RECENT_BOOKS_VIEW, OPTIONS, CrossPointSettings::RECENT_VIEW_COUNT,
                   SETTINGS.recentBooksView, [this](const int idx) { applyView(idx); });
  requestUpdate();
}

// Header tap: the View / Folder menu, the same one a Back hold opens.
void RecentBooksActivity::headerActionTrampoline(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<RecentBooksActivity*>(user);
  // The flash is keyed to the header rect, which the next layout may not
  // publish; clear it so it cannot gray an unrelated element after the switch.
  self->app.clearTapFlash();
  self->showOptionsMenu();
}

bool RecentBooksActivity::handleCustomInput() {
  if (pendingPicker != PendingPicker::None && !optionPopup.isActive()) {
    const PendingPicker picker = pendingPicker;
    pendingPicker = PendingPicker::None;
    if (picker == PendingPicker::View) {
      showViewPicker();
    } else {
      showFolderPicker();
    }
    return true;
  }
  if (optionPopup.isActive()) {
    optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
    // Closed this pass: the button that closed it is still down, and its
    // release must not reach handleButtons(). See swallowReleaseAfterPopup.
    if (!optionPopup.isActive()) swallowReleaseAfterPopup = true;
    return true;
  }

  // Ahead of the touch routing in the base loop(), so a tap ends the mode instead of
  // opening the book it lands on.
  if (reorderMode) return handleReorderInput();

  // Shelf paging. The base tail scrolls nav.top on a swipe, but the shelf
  // derives its viewport from the SELECTION, so nav.top moves nothing there --
  // page the selection instead. Guarded by isShelf() so list mode never sees
  // this consuming read of wasSwipe().
  if (!isShelf() || listCount() == 0) return false;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe != MappedInputManager::SwipeDir::Up && swipe != MappedInputManager::SwipeDir::Down) return false;

  const int count = listCount();
  int target;
  {
    RenderLock lock(*this);  // shelfPageItems is written by the render task
    const int delta = swipe == MappedInputManager::SwipeDir::Up ? shelfPageItems : -shelfPageItems;
    target = nav.selected + delta;
  }
  // Park on the last (first) book first, and wrap only on the swipe after that -- the same
  // two-step the paged lists have, so no book is skipped past on the way to the edge.
  if (target >= count) target = nav.selected >= count - 1 ? 0 : count - 1;
  if (target < 0) target = nav.selected <= 0 ? count - 1 : 0;
  if (target != nav.selected) moveSelectionTo(target);
  return true;
}

// "Translation" when the book has saved page translations beside it (none for the file itself).
// The hold prompt's extra answer: open the book's translation, or a translation's book.
static std::string companionLabel(const std::string& path) {
  if (PageTranslationStore::companionPath(path).empty()) return {};
  if (FsHelpers::isTranslationSidecar(path)) return tr(STR_OPEN_ORIGINAL);
  return tr(STR_OPEN_TRANSLATION);
}

// Cancel / Delete from device / Remove from recents, as on Home. Removing is the main (Confirm)
// answer, so a stray press never deletes.
void RecentBooksActivity::promptRemoveBook(const std::string& path, const std::string& title) {
  auto handler = [this, path](const ActivityResult& res) {
    const auto* choice = std::get_if<MenuResult>(&res.data);
    if (res.isCancelled || !choice) {
      LOG_DBG("RBA", "Remove from recents cancelled");
      return;
    }
    if (choice->action == ChoicePromptActivity::ACTION_EXTRA) {
      onSelectBook(PageTranslationStore::companionPath(path));
      return;
    }
    const bool removed = choice->action == ChoicePromptActivity::ACTION_SKIP ? deleteBookFromDevice(path)
                                                                             : RECENT_BOOKS.removeByPath(path);
    if (removed) {
      LOG_DBG("RBA", "Removed from recents: %s", path.c_str());
      {
        // Result handlers run with the render lock released (ActivityManager
        // unlocks before dispatch precisely so a handler can take its own), and
        // loadRecentBooks() invalidates every row pointer. See moveSelectedUp().
        RenderLock lock(*this);
        // The interaction table still indexes the pre-removal rows; stop routing
        // touches against it until the next render republishes.
        closeRouting();
        rescan();
        if (listCount() == 0) {
          nav.selected = 0;
        } else if (nav.selected >= listCount()) {
          nav.selected = listCount() - 1;
        }
        nav.follow(listCount());
      }
      requestUpdate(true);
    }
  };

  startActivityForResultNoThrow<ChoicePromptActivity>(std::move(handler), renderer, mappedInput, title,
                                                      tr(STR_RECENT_BOOK_PROMPT), tr(STR_REMOVE_FROM_RECENTS_SHORT),
                                                      tr(STR_DELETE_FROM_DEVICE), companionLabel(path));
}

// Mirrors HomeActivity::loadRecentCovers. Runs from the render tail, on the
// render task, after the shelf has already painted once with empty frames.
void RecentBooksActivity::loadShelfCovers() {
  const int coverHeight = shelfCoverHeight();
  bool showingLoading = false;
  Rect popupRect;
  int generated = 0;
  // Only the page on screen: the window holds more books than a page, and a
  // decode is seconds apiece.
  const int pageTop = shelfPageTop;
  const int pageEnd = std::min(pageTop + shelfPageItems, listCount());
  const int pageCount = std::max(1, pageEnd - pageTop);

  SdDebugLog::log("RBA", "shelf cover pass h=%d page=%d+%d free=%u largest=%u", coverHeight, pageTop, pageCount,
                  static_cast<unsigned>(ESP.getFreeHeap()),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));

  // A copy of the page: the decoder below is long, and the window it comes from
  // is rebuilt by any frame. render() still holds the render lock here.
  std::vector<RecentBook> page;
  page.reserve(pageCount);
  for (int index = pageTop; index < pageEnd; index++) {
    if (const RecentBook* cached = windowBook(index)) page.push_back(*cached);
  }

  int progress = 0;
  for (const RecentBook& book : page) {
    progress++;
    if (book.coverBmpPath.empty()) continue;
    if (Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight).c_str())) continue;

    if (!showingLoading) {
      showingLoading = true;
      popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    }
    GUI.fillPopupProgress(renderer, popupRect, 10 + progress * 90 / pageCount);

    // The loan hands the 48KB framebuffer to the decoder as build scratch. The
    // JPEG path wants a ~26.6KB contiguous block, which a fragmented UI heap
    // cannot supply on its own -- this is the only reason generation succeeds.
    // Legal here and nowhere else on this screen: the progress popup above is
    // already flushed to the panel, and no frame build is in progress.
    // Nesting-safe: an already-lent framebuffer yields an inert loan.
    bool ok = false;
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      Epub epub(book.path, "/.crosspoint");
      // Metadata only -- generateThumbBmp needs the cache loaded, nothing else.
      epub.load(/*buildIfMissing=*/false, /*skipLoadingCss=*/true);
      GfxRenderer::FrameBufferLoan loan(renderer);
      ok = epub.generateThumbBmp(coverHeight);
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      Xtc xtc(book.path, "/.crosspoint");
      if (xtc.load()) {
        GfxRenderer::FrameBufferLoan loan(renderer);
        ok = xtc.generateThumbBmp(coverHeight);
      }
    }
    if (ok) generated++;
    // Deliberately NOT clearing book.coverBmpPath on failure: generation can
    // fail transiently under fragmentation, and clearing it would blank the
    // cover until the book is reopened. The painter falls back to the empty
    // frame, and a later entry (fresher heap) retries.
    SdDebugLog::log("RBA", "shelf thumb %s free=%u largest=%u path=%s", ok ? "ok" : "FAILED",
                    static_cast<unsigned>(ESP.getFreeHeap()),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)), book.path.c_str());
  }

  // Now that the decoder is done with the heap, cache the glyphs the tile
  // labels need. One line per tile, one style -- not the two-style pair list
  // mode prewarms. See the note in rebuildRowItems().
  renderer.prewarmFallbackText(
      uiScaleSpec().smallFontId,
      [](const void* ctx, uint32_t i) -> const char* {
        return (*static_cast<const std::vector<RecentBook>*>(ctx))[i].title.c_str();
      },
      &page, static_cast<uint32_t>(page.size()));

  shelfCoversPage = pageTop;
  shelfCoversLoading = false;
  if (generated > 0 || showingLoading) requestUpdate();
}

fui::CoverGridItem RecentBooksActivity::shelfItemProvider(const uint16_t index, void* userData) {
  auto* self = static_cast<RecentBooksActivity*>(userData);
  fui::CoverGridItem item;
  const RecentBook* book = self->windowBook(index);
  if (!book) return item;
  // Points straight into the window; the render lock keeps it alive for the
  // whole build, the same contract rowItems has in list mode.
  item.title = book->title.c_str();
  item.actionValue = static_cast<int16_t>(index);
  return item;
}

// Streams one cached thumbnail into its cell. NEVER generates: generation needs
// a GfxRenderer::FrameBufferLoan, which cannot be taken while a frame is being
// built. A book whose thumb is missing gets the empty frame and its title.
bool RecentBooksActivity::shelfCoverPainter(fui::DrawTarget&, const fui::Rect rect, const fui::CoverGridItem& item,
                                            const uint16_t index, void* userData) {
  auto* self = static_cast<RecentBooksActivity*>(userData);
  const GfxRenderer& renderer = self->renderer;
  // Record where this cover landed, for repaintShelfSelection(). Recorded here, at the one
  // place that knows the real rect, so it can never disagree with what was drawn.
  if (self->shelfCellFirst >= 0) {
    const int slot = static_cast<int>(index) - self->shelfCellFirst;
    if (slot >= 0 && slot < MAX_SHELF_CELLS) {
      self->shelfCellRects[slot] = rect;
      if (slot >= self->shelfCellCount) self->shelfCellCount = slot + 1;
    }
  }
  // drawBitmap composites dark-only (white never overwrites), so clear first or
  // a previous pass's ink ghosts through the light areas of the cover.
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);

  const RecentBook* book = self->windowBook(index);
  if (book && !book->coverBmpPath.empty()) {
    const std::string thumbPath = UITheme::getCoverThumbPath(book->coverBmpPath, self->shelfCoverHeight());
    HalFile file;
    if (Storage.openFileForRead("RBA", thumbPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
        // Crop, never scale: downscaling a pre-dithered 1-bit bitmap darkens it.
        // A negative crop (cell larger than the cover on that axis) is clamped
        // to no-crop by drawBitmap. Same treatment as VegaTheme::drawCoverTile.
        const float cropX = 1.0f - static_cast<float>(rect.width) / static_cast<float>(bitmap.getWidth());
        const float cropY = 1.0f - static_cast<float>(rect.height) / static_cast<float>(bitmap.getHeight());
        // A cover narrower than the cell would sit flush-left; centre it.
        int drawX = rect.x;
        if (bitmap.getWidth() < rect.width) drawX = rect.x + (rect.width - bitmap.getWidth()) / 2;
        renderer.drawBitmap(bitmap, drawX, rect.y, rect.width, rect.height, cropX, cropY);
        drawTranslationBadge(renderer, book->path, rect.x, rect.y, rect.width, rect.height);
        return true;
      }
    }
  }

  // Coverless (or not generated yet): an empty frame with the title wrapped
  // inside it. With no caption band under the tiles, this is the only thing
  // identifying the book — the same treatment VegaTheme::drawCoverTile gives a
  // coverless hero. wrappedText ellipsizes UTF-8-safely on overflow.
  renderer.drawRect(rect.x, rect.y, rect.width, rect.height, true);
  if (item.title != nullptr && item.title[0] != '\0') {
    constexpr int kInset = 4;
    const int fontId = uiScaleSpec().smallFontId;
    const int innerW = rect.width - 2 * kInset;
    const int lineH = renderer.getLineHeight(fontId);
    const int maxLines = std::max(1, (rect.height - 2 * kInset) / lineH);
    const auto lines = renderer.wrappedText(fontId, item.title, innerW, maxLines);
    int lineY = rect.y + (rect.height - static_cast<int>(lines.size()) * lineH) / 2;
    for (const auto& line : lines) {
      const int lineW = renderer.getTextWidth(fontId, line.c_str());
      renderer.drawText(fontId, rect.x + (rect.width - lineW) / 2, lineY, line.c_str(), true);
      lineY += lineH;
    }
  }
  return true;
}

void RecentBooksActivity::buildShelf(UiScreen& screen) {
  const fui::Rect body = screen.body();
  const int columns = shelfColumns();
  // No row band: cells are laid out by coverGrid, not by syncListViewport, so the base's
  // tapped-row tint has no geometry to clamp against. Cleared rather than left alone
  // because the header toggles list <-> shelf inside one activity, and a band recorded by
  // the list build would otherwise still be standing here.
  listBand_ = Rect{};
  fui::CoverGridProps props;

  // Width coverGrid takes off the right for its scroll track once the shelf
  // overflows. Held back from the cover sizing unconditionally: whether it is
  // actually claimed depends on the row count, which is not known until the
  // cover height has been chosen, and a cover sized over it would be clipped.
  const auto scrollGutter = static_cast<int16_t>(props.scrollIndicatorWidth + props.scrollIndicatorGap);

  // Cover box, then the row that contains it. rowHeight follows the cover
  // constant rather than dividing the band by the column count: that is what
  // keeps cells full-size and makes the shelf PAGE when the band is short
  // (landscape) instead of squeezing every tile into an unreadable stamp.
  // Both axes lose SHELF_CELL_INSET on each side to the selection ring.
  constexpr int16_t insetBoth = 2 * SHELF_CELL_INSET;
  // Sized against the whole band bar the gutter: the inter-column gap is
  // whatever the chosen cover leaves over, so it cannot be subtracted before
  // the cover is known.
  const auto cellWidth = static_cast<int16_t>((body.width - scrollGutter) / columns);
  // Measured, not assumed: the band depends on the theme's header/spacing and
  // on the bezel safe area, so it cannot be predicted from the panel size.
  const int picked = pickShelfCoverHeight(body.height, cellWidth, columns);
  if (picked != shelfCoverH) {
    // A different height is a different thumb_<H>.bmp; the cached set for the
    // old height is no longer what the painter asks for. Same task as the
    // render tail that reads this, so no lock is needed.
    shelfCoverH = picked;
    shelfCoversPage = -1;
  }
  auto coverH = static_cast<int16_t>(shelfCoverH);
  auto rowHeight = static_cast<int16_t>(coverH + insetBoth);
  // A theme with unusually tall chrome could leave a band shorter than one row,
  // which would draw nothing at all. Crop the cover down so one row always fits.
  if (rowHeight > body.height && body.height > insetBoth) {
    coverH = static_cast<int16_t>(body.height - insetBoth);
    rowHeight = body.height;
  }
  // generateThumbBmp fixes the aspect at height * 0.6; never let the cover box
  // exceed its cell, or neighbouring tiles would overlap.
  auto coverW = static_cast<int16_t>(coverH * 3 / 5);
  if (coverW > cellWidth - insetBoth) coverW = static_cast<int16_t>(cellWidth - insetBoth);

  props.itemProvider = &RecentBooksActivity::shelfItemProvider;
  props.itemProviderUserData = this;
  props.count = static_cast<uint16_t>(listCount());
  props.columns = static_cast<uint8_t>(columns);
  props.coverSize = fui::Size{coverW, coverH};
  props.rowHeight = rowHeight;
  props.cellInset = fui::Insets{SHELF_CELL_INSET, SHELF_CELL_INSET, SHELF_CELL_INSET, SHELF_CELL_INSET};
  // No caption band: the tile is all cover. A book with no usable cover is
  // identified by its title drawn inside the empty frame (see the painter).
  props.labelHeight = 0;
  props.action = ACTION_ROW;
  // Tap opens; long-press prompts removal — the same pair the list rows carry,
  // so the gesture means the same thing in both views.
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  // Ring the cover rather than washing the whole cell: on e-ink a filled
  // selection block behind a 1-bit cover erases the cover.
  props.selectionIndicator = fui::CoverGridSelectionIndicator::CoverFrame;
  props.selectedCoverFrameGap = SHELF_RING_GAP;
  props.selectedCoverFrameWidth = SHELF_RING_WIDTH;
  // Withheld until the user navigates with the BUTTONS (ListCursor). ListCursor::hidden(),
  // not suppressed(): the shelf scrolls by moving the selection, so a touch swipe walks it
  // off row 0 and suppressed() would start ringing a cover the user never selected — on a
  // shelf a tap opens the book outright, so the finger never needs the ring. The shelf needs
  // its own line at all because it bypasses syncListViewport (see the viewport note below),
  // and -1 is coverGrid's "no selection" — props.topIndex below is derived from nav.selected
  // directly, so paging is unaffected.
  // Move mode rings the cover being moved even with the cursor withheld (see the list build).
  props.selectedIndex = (reorderMode || !ListCursor::hidden()) ? static_cast<int16_t>(nav.selected) : -1;
  // Every cell paints solid white first, selected or not: that white moat
  // between cover and ring is what keeps the selection readable on an
  // all-black thumbnail. Selected cells must NOT take a gray wash — it would
  // sit behind a 1-bit cover and erase it.
  fui::StyleSet cellStyles;
  cellStyles.explicitlySet = true;
  cellStyles.normal.background = fui::Paint::solid(fui::Color::White);
  cellStyles.normal.foreground = fui::Paint::solid(fui::Color::Black);
  cellStyles.selected = cellStyles.normal;
  cellStyles.selected.border = fui::Paint::solid(fui::Color::Black);
  cellStyles.focused = cellStyles.selected;
  cellStyles.active = cellStyles.selected;
  props.cellStyles = cellStyles;

  // Spread the leftover band evenly instead of banking it all as an outer
  // margin, which lumped the covers together in the middle of the screen.
  //
  // Treat the row as `n` covers separated by `n + 1` equal slots -- one at each
  // edge, one between each pair -- so every visible white channel is the same
  // width. Each slot already contains the cell inset the selection ring needs:
  // an interior slot carries two of them (one per neighbouring cell) and an
  // edge slot one, so the gap handed to coverGrid is the slot minus the inset
  // it already spends, and the outer margin falls out of centring the result.
  //
  // coverGrid centres each cover inside its cell (cover-grid.h: coverRect.x =
  // content.x + (content.width - coverSize.width) / 2), so a cell wider than
  // coverW would put its own surplus BETWEEN the covers on top of the gap and
  // desynchronise the two axes. Sizing the grid rect to exactly
  // columns * tightCell + gaps keeps cellW == tightCell.
  //
  // Order matters: coverH was chosen against the FULL-width cellWidth above, so
  // the surplus is known only now.
  const auto tightCell = static_cast<int16_t>(coverW + insetBoth);

  // Rows first: the row count decides whether the shelf overflows, and that
  // decides whether coverGrid claims a scrollbar gutter off the right. Not
  // always `columns` rows -- in landscape the ladder bottoms out and fewer fit,
  // and distributing over a row count the band cannot hold would push the last
  // row off the bottom.
  const int fitRows = rowHeight > 0 ? std::max(1, body.height / rowHeight) : 1;
  props.rowGap = evenGap(body.height, coverH, fitRows);

  // coverGrid takes its scroll track out of the rect it was handed, which would
  // shave the last column and pull every cover off the pitch computed here.
  // Reserve it instead, so the covers keep an exact cell and the track sits in
  // its own gutter.
  const bool overflows = listCount() > fitRows * columns;
  const auto gutter = static_cast<int16_t>(overflows ? scrollGutter : 0);
  props.gap = evenGap(body.width - gutter, coverW, columns);

  // Exactly the cells laid out above, then centred. Sizing the rect to the
  // content (rather than handing over the whole band) is what makes
  // coverGridVisibleCells return fitRows * columns exactly and leaves the
  // residue as a matching outer margin.
  fui::Rect grid = body;
  const auto gridWidth = static_cast<int16_t>(columns * tightCell + (columns - 1) * props.gap);
  const auto claimedWidth = static_cast<int16_t>(gridWidth + gutter);
  if (gridWidth > 0 && claimedWidth < body.width) {
    grid.x = static_cast<int16_t>(body.x + (body.width - claimedWidth) / 2);
    grid.width = claimedWidth;
  }
  const auto gridHeight = static_cast<int16_t>(fitRows * rowHeight + (fitRows - 1) * props.rowGap);
  if (gridHeight > 0 && gridHeight < body.height) {
    grid.y = static_cast<int16_t>(body.y + (body.height - gridHeight) / 2);
    grid.height = gridHeight;
  }

  // The shelf owns its own viewport: syncListViewport() is row-height based and
  // would fight this. topIndex is derived from the selection, so stepping past
  // the last visible cell pages the shelf for free.
  const uint16_t pageItems = fui::coverGridVisibleCells(grid, props.columns, props.rowHeight, props.rowGap);
  shelfPageItems = pageItems > 0 ? static_cast<int>(pageItems) : 1;
  props.topIndex = fui::coverGridTopIndexFor(static_cast<uint16_t>(nav.selected), props.count, props.columns,
                                             pageItems > 0 ? pageItems : props.columns);
  // The provider and painter read the window, so it must hold the whole page.
  shelfPageTop = static_cast<int>(props.topIndex);
  ensureWindow(shelfPageTop, shelfPageItems);

  props.coverPainter = &RecentBooksActivity::shelfCoverPainter;
  props.coverPainterUserData = this;

  // Begin a fresh recording for this build (see shelfCellRects).
  shelfCellFirst = static_cast<int>(props.topIndex);
  shelfCellCount = 0;
  fui::coverGrid(screen.frame(), grid, props);
}

void RecentBooksActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the header band, clear of the button hints in any orientation -- except on
  // the shelf, which draws no hints (drawFooter) and takes the strip as cover
  // height instead. Already 0 on a touch board: UITheme::getMetrics() zeroes
  // buttonHintsHeight whenever the panel has touch.
  if (isShelf()) {
    screen.setContentMargin(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0, 0, 0});
  } else {
    screen.setContentMargin(safeContentInsets(renderer, metrics.topPadding + metrics.headerHeight));
  }
  // The shelf skips the theme's leading spacer too: the covers are their own
  // separation, and on a tall-header theme those pixels are a whole ladder rung.
  if (!isShelf()) screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // Tap the title to cycle List -> 2x2 -> 3x3. drawChrome() paints the header
  // straight to the renderer, outside the frame, so the band carries no hit
  // rect of its own -- this publishes one over exactly the rect drawChrome()
  // draws into. Registered before the empty-list return so the view is still
  // switchable with no books on the shelf.
  //
  // Touch only: a button board reaches the picker through the Back hold, and an
  // unreachable rect would just spend one of the frame's interaction slots.
  if (mappedInput.hasTouch()) {
    screen.frame().hit(
        fui::Rect{0, static_cast<int16_t>(metrics.topPadding), static_cast<int16_t>(renderer.getScreenWidth()),
                  static_cast<int16_t>(metrics.headerHeight)},
        ACTION_HEADER, 0, fui::InputTouch);
  }

  if (listCount() == 0) {
    screen.centeredText(tr(STR_NO_RECENT_BOOKS), screen.theme().smallText);
    return;
  }

  if (isShelf()) {
    buildShelf(screen);
    return;
  }

  // rowItems covers the window (see ensureWindow()), set once the viewport is final below.
  fui::ListProps props;
  props.count = static_cast<uint16_t>(listCount());
  props.action = ACTION_ROW;
  // Tap opens; long-press prompts removal (physical buttons stay in loop()).
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  // Book rows read exactly like the OPDS browser's (buildBrowsingScreen): the
  // title on the first line, the author under it, and only the SHORT line bold
  // — bold glyphs are wider, so the title stays regular and fits more
  // characters before it ellipsizes. Both lines keep the default maxLines, so
  // a row is exactly two lines, never three (a wrapped title would collide
  // with the author anyway: the label band is one line tall).
  props.labelText = usesBodyLabel() ? screen.theme().bodyText : screen.theme().smallText;
  props.subtitleText = screen.theme().smallText;
  props.subtitleText.bold = true;
  // Both styles are final from here: textStylesExplicit stops Screen::list()
  // from substituting the larger bodyText back over an all-default smallText,
  // which it cannot tell apart from "caller left this unset".
  props.textStylesExplicit = true;
  // Minimum air around the two-line block for themes whose row height spares
  // none of its own (see ListProps::subtitleRowPadding).
  props.subtitleRowPadding = screen.theme().spaceMd;
  syncListViewport(screen, props, /*hasSubtitle=*/true);
  // Materialize the window for the FINAL viewport -- syncListViewport has just applied
  // follow/clamping to nav.top -- and hand list() the rows with their absolute base index.
  ensureWindow(nav.top, std::max(1, static_cast<int>(nav.visibleRows)));
  props.items = rowItems.data();
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
  props.itemsWindowCount = static_cast<uint16_t>(rowItems.size());
  // The row being moved has to be visible whatever the cursor rule says: it was picked with
  // a finger, so ListCursor is still withholding the highlight syncListViewport just cleared.
  // Outside the mode the highlight is withheld at ANY row -- hidden(), not the suppressed()
  // syncListViewport applied, whose "only while the selection still sits on row 0" qualifier
  // stops applying the moment a move has walked it down the list.
  if (reorderMode) {
    props.selectedIndex = static_cast<int16_t>(nav.selected);
  } else if (ListCursor::hidden()) {
    props.selectedIndex = -1;
  }
  configureSwipeDelete(screen, props);
  screen.list(props);
}

void RecentBooksActivity::drawFooter() {
  // The shelf trades the whole hint strip for cover height; buildScreen() stops
  // reserving the band to match. The gestures are unchanged -- only the on-screen
  // reminder goes. List view keeps its hints: it has the room, and they are the
  // only place the Left/Right reorder gesture is advertised.
  if (isShelf()) return;

  // No rows: blank the row-action hints, same as FileBrowserActivity.
  const bool empty = listCount() == 0;
  const auto labels = mappedInput.mapLabels(tr(STR_HOME), empty ? "" : tr(STR_OPEN), empty ? "" : tr(STR_DIR_UP),
                                            empty ? "" : tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
