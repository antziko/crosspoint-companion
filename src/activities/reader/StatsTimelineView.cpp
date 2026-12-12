#include "StatsTimelineView.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include "ReadingTimeHistory.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
// Matches the abbreviations HalClock::formatDate() draws into its date strings —
// these are short calendar labels, not full sentences, so (like that code) they
// stay as plain English abbreviations rather than going through tr(STR_*).
constexpr const char* MONTH_ABBR[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

const char* monthAbbr(uint8_t month) { return (month >= 1 && month <= 12) ? MONTH_ABBR[month - 1] : "?"; }

int timelineRowHeight(GfxRenderer& renderer) { return renderer.getLineHeight(UI_10_FONT_ID) + 10; }

// Compact H'MM reading-duration for the timeline cells (e.g. 19'02, 99'15) —
// hours, an apostrophe, then zero-padded minutes, so a grid of them stays narrow.
// Always renders as hours even below 1h (0'MM / 0'00); BookReadingStats::
// formatDuration() shares the same H'MM hours form but drops to "45m"/"35s" for
// sub-hour values on the totals/ETA lines.
void formatDurationCompact(uint32_t seconds, char* buf, size_t len) {
  const uint32_t hours = seconds / 3600;
  const uint32_t minutes = (seconds % 3600) / 60;
  snprintf(buf, len, "%lu'%02lu", static_cast<unsigned long>(hours), static_cast<unsigned long>(minutes));
}

// A stored week (keyed by its Monday) overlaps the given calendar month if either
// its Monday or its Sunday (Monday + 6 days) falls in that month/year. A 7-day
// week spans at most two adjacent months, so checking both ends covers every
// overlap. This is what lets a month's leading partial week — whose Monday sits in
// the prior month (e.g. an Aug 1-2 weekend belongs to the week starting Jul 27) —
// still show under the current month, matching how the Monthly bucket attributes
// those days.
bool weekOverlapsMonth(const ReadingTimeHistory::WeekEntry& w, uint16_t year, uint8_t month) {
  if (w.seconds == 0) return false;                     // empty ring slot
  if (w.year == year && w.month == month) return true;  // Monday side
  uint16_t sunYear;
  uint8_t sunMonth, sunDay;
  readingHistoryDateFromDayIndex(readingHistoryDayIndex(w.year, w.month, w.day) + 6, sunYear, sunMonth, sunDay);
  return sunYear == year && sunMonth == month;  // Sunday side
}
}  // namespace

void StatsTimelineView::refreshToday(const ReadingTimeHistory& history) {
  uint8_t dow = 0, date = 0, month = 0;
  uint16_t year = 0;
  if (halClock.isAvailable() && halClock.getDate(dow, date, month, year) && year >= 2000 && month >= 1 && month <= 12) {
    todayYear_ = year;
    todayMonth_ = month;
    return;
  }
  // No clock: the newest recorded day stands in for today.
  if (history.heatmapAnchorDay != 0) {
    uint8_t d = 0;
    readingHistoryDateFromDayIndex(history.heatmapAnchorDay, todayYear_, todayMonth_, d);
  } else if (history.monthly[0].year != 0) {
    todayYear_ = history.monthly[0].year;
    todayMonth_ = history.monthly[0].month;
  } else {
    todayYear_ = history.yearly[0].year;
    todayMonth_ = 12;
  }
  if (todayMonth_ < 1 || todayMonth_ > 12) todayMonth_ = 12;
}

void StatsTimelineView::initSelection(const ReadingTimeHistory& history) {
  // Latest recorded month (monthly[0] is newest); fall back to the latest year.
  selYear_ = todayYear_;
  selMonth_ = todayMonth_;
  if (history.monthly[0].year != 0) {
    selYear_ = history.monthly[0].year;
    selMonth_ = history.monthly[0].month;
  } else if (history.yearly[0].year != 0) {
    selYear_ = history.yearly[0].year;
    selMonth_ = static_cast<uint8_t>(lastMonthOf(selYear_));
  }
}

void StatsTimelineView::build(const ReadingTimeHistory& history) {
  refreshToday(history);
  if (!selectionInit) {
    initSelection(history);
    selectionInit = true;
  }
  rebuild(history);
}

bool StatsTimelineView::focusIn() {
  if (focus_ == Focus::None) {
    focus_ = Focus::Yearly;
    return true;
  }
  if (focus_ == Focus::Yearly) {
    focus_ = Focus::Monthly;
    return true;
  }
  return false;  // already at the deepest focusable level (Monthly)
}

bool StatsTimelineView::focusOut() {
  if (focus_ == Focus::Monthly) {
    focus_ = Focus::Yearly;
    return true;
  }
  if (focus_ == Focus::Yearly) {
    focus_ = Focus::None;  // back up to the tab bar
    return true;
  }
  return false;
}

bool StatsTimelineView::selectNext(const ReadingTimeHistory& history) {
  if (focus_ == Focus::Yearly) return moveYear(history, -1);
  if (focus_ == Focus::Monthly) return moveMonth(history, +1);
  return false;
}

bool StatsTimelineView::selectPrev(const ReadingTimeHistory& history) {
  if (focus_ == Focus::Yearly) return moveYear(history, +1);
  if (focus_ == Focus::Monthly) return moveMonth(history, -1);
  return false;
}

bool StatsTimelineView::stepYear(const ReadingTimeHistory& history, const int delta) {
  return moveYear(history, delta);
}

int StatsTimelineView::yearList(const ReadingTimeHistory& history, uint16_t* out, const int cap) const {
  int n = 0;
  const auto add = [&](uint16_t y) {
    if (y == 0 || n >= cap) return;
    for (int i = 0; i < n; ++i)
      if (out[i] == y) return;
    out[n++] = y;
  };
  for (size_t i = 0; i < ReadingTimeHistory::YEARLY_COUNT; ++i) add(history.yearly[i].year);
  add(todayYear_);
  add(selYear_);
  std::sort(out, out + n, [](uint16_t a, uint16_t b) { return a > b; });
  return n;
}

// delta > 0 = older. Keeps the month, clamped to the new year's last selectable month.
bool StatsTimelineView::moveYear(const ReadingTimeHistory& history, const int delta) {
  uint16_t years[ReadingTimeHistory::YEARLY_COUNT + 2];
  const int n = yearList(history, years, static_cast<int>(sizeof(years) / sizeof(years[0])));
  int pos = -1;
  for (int p = 0; p < n; ++p)
    if (years[p] == selYear_) pos = p;
  const int np = pos + delta;
  if (pos < 0 || np < 0 || np >= n) return false;
  selYear_ = years[np];
  selMonth_ = static_cast<uint8_t>(std::min<int>(selMonth_, lastMonthOf(selYear_)));
  rebuild(history);
  return true;
}

// delta > 0 = later. Past either end of the year it moves into the neighbouring listed year.
bool StatsTimelineView::moveMonth(const ReadingTimeHistory& history, const int delta) {
  const int next = static_cast<int>(selMonth_) + delta;
  if (next >= 1 && next <= lastMonthOf(selYear_)) {
    selMonth_ = static_cast<uint8_t>(next);
    rebuild(history);
    return true;
  }
  const uint16_t prevYear = selYear_;
  if (!moveYear(history, next < 1 ? +1 : -1)) return false;
  // moveYear rebuilt with the clamped month; land on the near edge of the new year instead.
  selMonth_ = static_cast<uint8_t>(selYear_ < prevYear ? lastMonthOf(selYear_) : 1);
  rebuild(history);
  return true;
}

bool StatsTimelineView::goToday(const ReadingTimeHistory& history) {
  refreshToday(history);
  if (atToday(history)) return false;
  selYear_ = todayYear_;
  selMonth_ = todayMonth_;
  rebuild(history);
  return true;
}

bool StatsTimelineView::atToday(const ReadingTimeHistory& history) const {
  (void)history;
  return selYear_ == todayYear_ && selMonth_ == todayMonth_;
}

void StatsTimelineView::syncColumns(GfxRenderer& renderer, const Rect& rect) const {
  // Six columns when a "Sep  99'59" cell still fits six times across, else three.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = rect.width - 2 * metrics.contentSidePadding;
  const int cellW = renderer.getTextWidth(UI_10_FONT_ID, "Sep  99'59") + 2 * 8 + 6 + 4;
  const int cols = width >= MAX_GRID_COLUMNS * cellW ? MAX_GRID_COLUMNS : 3;
  if (cols == gridColumns_) return;
  gridColumns_ = cols;
  if (history_) rebuild(*history_);
}

void StatsTimelineView::rebuild(const ReadingTimeHistory& history) const {
  history_ = &history;
  rows.clear();
  selectedMonthRow_ = 0;
  if (!history.hasAnyData()) return;

  const int cols = gridColumns_;
  const int lastMonth = lastMonthOf(selYear_);
  rows.reserve(1 + (12 + cols - 1) / cols + 2 + 6 + 1);

  char cell[24];
  char dur[16];

  // Year stepper.
  {
    uint16_t years[ReadingTimeHistory::YEARLY_COUNT + 2];
    const int n = yearList(history, years, static_cast<int>(sizeof(years) / sizeof(years[0])));
    Row bar;
    bar.kind = Row::Kind::YearBar;
    for (int p = 0; p < n; ++p) {
      if (years[p] != selYear_) continue;
      bar.hasNewer = p > 0;
      bar.hasOlder = p + 1 < n;
    }
    uint32_t yearSeconds = 0;
    for (size_t i = 0; i < ReadingTimeHistory::YEARLY_COUNT; ++i)
      if (history.yearly[i].year == selYear_) yearSeconds = history.yearly[i].seconds;
    formatDurationCompact(yearSeconds, dur, sizeof(dur));
    snprintf(cell, sizeof(cell), "%u  %s", static_cast<unsigned>(selYear_), dur);
    bar.text[0] = cell;
    rows.push_back(std::move(bar));
  }

  // Months: monthly[] holds only months with reading, newest first; once the ring is full,
  // months older than its last entry are simply not stored.
  const auto& oldestMonth = history.monthly[ReadingTimeHistory::MONTHLY_COUNT - 1];
  const bool monthRingFull = oldestMonth.year != 0;
  const auto monthKept = [&](int m) {
    return !monthRingFull || selYear_ > oldestMonth.year || (selYear_ == oldestMonth.year && m >= oldestMonth.month);
  };
  bool anyMonthMissing = false;
  Row grid;
  for (int m = 1; m <= 12; ++m) {
    if (grid.count == 0) {
      grid = Row{};
      grid.kind = Row::Kind::Grid;
      grid.firstMonth = static_cast<uint8_t>(m);
    }
    if (m > lastMonth) {
      cell[0] = '\0';  // the future: a blank cell
    } else {
      uint32_t secs = 0;
      bool stored = false;
      for (size_t i = 0; i < ReadingTimeHistory::MONTHLY_COUNT; ++i)
        if (history.monthly[i].year == selYear_ && history.monthly[i].month == m) {
          secs = history.monthly[i].seconds;
          stored = true;
        }
      if (stored) {
        formatDurationCompact(secs, dur, sizeof(dur));
        snprintf(cell, sizeof(cell), "%s  %s", monthAbbr(static_cast<uint8_t>(m)), dur);
      } else {
        snprintf(cell, sizeof(cell), "%s", monthAbbr(static_cast<uint8_t>(m)));
        if (!monthKept(m)) anyMonthMissing = true;
      }
    }
    if (m == selMonth_) {
      grid.highlightCell = static_cast<int8_t>(grid.count);
      selectedMonthRow_ = static_cast<int>(rows.size());
    }
    grid.text[grid.count++] = cell;
    if (grid.count == cols || m == 12) {
      rows.push_back(std::move(grid));
      grid = Row{};
    }
  }
  if (anyMonthMissing) {
    Row note;
    note.kind = Row::Kind::Note;
    note.text[0] = tr(STR_STATS_MONTHS_NOT_KEPT);
    rows.push_back(std::move(note));
  }

  // Weekly: the selected month's weeks.
  Row header;
  header.kind = Row::Kind::Header;
  snprintf(cell, sizeof(cell), "%s  %s", tr(STR_STATS_WEEKLY), monthAbbr(selMonth_));
  header.text[0] = cell;
  rows.push_back(std::move(header));
  int weeks = 0;
  for (size_t i = 0; i < ReadingTimeHistory::WEEKLY_COUNT; ++i) {
    const auto& w = history.weekly[i];
    if (!weekOverlapsMonth(w, selYear_, selMonth_)) continue;
    Row row;
    row.kind = Row::Kind::Week;
    snprintf(cell, sizeof(cell), "%s %u", monthAbbr(w.month), static_cast<unsigned>(w.day));
    row.text[0] = cell;
    formatDurationCompact(w.seconds, dur, sizeof(dur));
    row.text[1] = dur;
    rows.push_back(std::move(row));
    ++weeks;
  }
  // Once the week ring is full, a month ending before its oldest week was never kept.
  const auto& oldestWeek = history.weekly[ReadingTimeHistory::WEEKLY_COUNT - 1];
  if (weeks == 0 && oldestWeek.seconds != 0 &&
      (selYear_ < oldestWeek.year || (selYear_ == oldestWeek.year && selMonth_ < oldestWeek.month))) {
    Row note;
    note.kind = Row::Kind::Note;
    note.text[0] = tr(STR_STATS_WEEKS_NOT_KEPT);
    rows.push_back(std::move(note));
  }
}

int StatsTimelineView::visibleRows(GfxRenderer& renderer, const Rect& rect) const {
  return std::max(1, rect.height / timelineRowHeight(renderer));
}

int StatsTimelineView::maxOffset(GfxRenderer& renderer, const Rect& rect) const {
  return std::max(0, static_cast<int>(rows.size()) - visibleRows(renderer, rect));
}

void StatsTimelineView::scrollToSelection(GfxRenderer& renderer, const Rect& rect) {
  syncColumns(renderer, rect);
  if (static_cast<int>(rows.size()) <= visibleRows(renderer, rect) || focus_ != Focus::Monthly) {
    scrollOffset = 0;  // fits, or focus is up top (Year/tab) — show from the top
    return;
  }
  // Month focus, overflow: keep the selected month's row (and the weeks below it) on
  // screen by parking it a line from the top.
  scrollOffset = std::max(0, std::min(selectedMonthRow_ - 1, maxOffset(renderer, rect)));
}

bool StatsTimelineView::scrollBy(GfxRenderer& renderer, const Rect& rect, const int delta) {
  syncColumns(renderer, rect);
  const int next = std::clamp(scrollOffset + delta, 0, maxOffset(renderer, rect));
  if (next == scrollOffset) return false;
  scrollOffset = next;
  return true;
}

namespace {
// Year stepper geometry, shared by the draw and the tap test: "< 2026 134'17 >" as one group
// centred on the row (over the month grid), the Today chip at the right edge. The arrow slots
// are always reserved so the label never moves when one of them is hidden.
struct YearBarLayout {
  int olderX = 0, olderW = 0, newerX = 0, newerW = 0, labelLeft = 0, labelRight = 0;
  Rect chip;
};

YearBarLayout yearBarLayout(GfxRenderer& renderer, const int left, const int right, const int rowY, const int rowH,
                            const char* label) {
  YearBarLayout l;
  l.chip = StatsTimelineView::todayChipAt(renderer, right, rowY, rowH);
  const int arrowW = renderer.getTextWidth(UI_10_FONT_ID, "<") + 32;  // generous tap target
  const int textW = renderer.getTextWidth(UI_10_FONT_ID, label, EpdFontFamily::BOLD) + 16;
  const int groupW = arrowW + textW + arrowW;
  int groupX = left + (right - left - groupW) / 2;
  // Narrow rows: keep the newer arrow clear of the chip, then of the left edge.
  groupX = std::max(left, std::min(groupX, l.chip.x - 8 - groupW));
  l.olderX = groupX;
  l.olderW = arrowW;
  l.labelLeft = groupX + arrowW;
  l.labelRight = l.labelLeft + textW;
  l.newerX = l.labelRight;
  l.newerW = arrowW;
  return l;
}
}  // namespace

bool StatsTimelineView::selectAtPoint(const ReadingTimeHistory& history, GfxRenderer& renderer, const Rect& rect,
                                      const int x, const int y) {
  syncColumns(renderer, rect);
  if (rows.empty()) return false;
  const int rowHeight = timelineRowHeight(renderer);
  if (rowHeight <= 0 || y < rect.y) return false;
  const int offsetRow = (y - rect.y) / rowHeight;
  // Same bound renderList draws to: only fully-visible rows are on screen.
  if (offsetRow >= rect.height / rowHeight) return false;
  const size_t idx = static_cast<size_t>(scrollOffset) + offsetRow;
  if (idx >= rows.size()) return false;
  const Row& row = rows[idx];

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int gridLeft = rect.x + metrics.contentSidePadding;
  const int gridRight = rect.x + rect.width - metrics.contentSidePadding;

  if (row.kind == Row::Kind::YearBar) {
    const int rowY = rect.y + offsetRow * rowHeight;
    const YearBarLayout l = yearBarLayout(renderer, gridLeft, gridRight, rowY, rowHeight, row.text[0].c_str());
    if (!atToday(history) && chipContains(l.chip, x, y)) return goToday(history);
    if (x >= l.olderX && x < l.olderX + l.olderW) return row.hasOlder && moveYear(history, +1);
    if (x >= l.newerX && x < l.newerX + l.newerW) return row.hasNewer && moveYear(history, -1);
    if (x >= l.labelLeft && x < l.labelRight && focus_ != Focus::Yearly) {
      focus_ = Focus::Yearly;
      return true;
    }
    return false;
  }

  if (row.kind != Row::Kind::Grid || row.count == 0) return false;
  const int colWidth = std::max(1, (gridRight - gridLeft) / gridColumns_);
  if (x < gridLeft) return false;
  const int col = (x - gridLeft) / colWidth;
  if (col >= row.count) return false;
  const int month = row.firstMonth + col;
  if (month > lastMonthOf(selYear_)) return false;  // a future month
  const bool changed = focus_ != Focus::Monthly || month != selMonth_;
  focus_ = Focus::Monthly;
  if (month != selMonth_) {
    selMonth_ = static_cast<uint8_t>(month);
    rebuild(history);
  }
  return changed;
}

void StatsTimelineView::renderList(GfxRenderer& renderer, const Rect& rect) const {
  syncColumns(renderer, rect);
  if (rows.empty()) {
    renderEmptyState(renderer, rect);
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int rowHeight = timelineRowHeight(renderer);
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int gridLeft = rect.x + metrics.contentSidePadding;
  const int gridRight = rect.x + rect.width - metrics.contentSidePadding;
  // Fixed columns so cells line up vertically even on a partially-filled row.
  const int colWidth = std::max(1, (gridRight - gridLeft) / gridColumns_);
  // The selected cell: a rounded box as the selected tab (Lyra drawTabBar) draws it,
  // filled with white text while its level has the focus, outlined otherwise.
  constexpr int CELL_GAP = 6;
  constexpr int BOX_PAD_X = 8;
  constexpr int CORNER_RADIUS = 6;

  int rowY = rect.y;
  for (size_t i = static_cast<size_t>(scrollOffset); i < rows.size() && rowY + rowHeight <= rect.y + rect.height; ++i) {
    const auto& row = rows[i];
    switch (row.kind) {
      case Row::Kind::Header:
        renderer.drawText(UI_10_FONT_ID, gridLeft, rowY + 5, row.text[0].c_str(), true, EpdFontFamily::BOLD);
        break;
      case Row::Kind::Note:
        renderer.drawText(SMALL_FONT_ID, gridLeft, rowY + 5, row.text[0].c_str());
        break;
      case Row::Kind::YearBar: {
        const YearBarLayout l = yearBarLayout(renderer, gridLeft, gridRight, rowY, rowHeight, row.text[0].c_str());
        // Each arrow sits on the label side of its slot.
        if (row.hasOlder) {
          renderer.drawText(UI_10_FONT_ID, l.olderX + l.olderW - 8 - renderer.getTextWidth(UI_10_FONT_ID, "<"),
                            rowY + 5, "<", true, EpdFontFamily::BOLD);
        }
        if (row.hasNewer) renderer.drawText(UI_10_FONT_ID, l.newerX + 8, rowY + 5, ">", true, EpdFontFamily::BOLD);
        const char* label = row.text[0].c_str();
        const int textW = renderer.getTextWidth(UI_10_FONT_ID, label, EpdFontFamily::BOLD);
        const int textX = l.labelLeft + std::max(0, (l.labelRight - l.labelLeft - textW) / 2);
        const bool cursor = focus_ == Focus::Yearly;
        if (cursor) {
          renderer.fillRoundedRect(textX - BOX_PAD_X, rowY + 2, textW + 2 * BOX_PAD_X, lineHeight + 6, CORNER_RADIUS,
                                   Color::Black);
        }
        renderer.drawText(UI_10_FONT_ID, textX, rowY + 5, label, !cursor, EpdFontFamily::BOLD);
        if (history_ && !atToday(*history_)) drawTodayChip(renderer, l.chip);
        break;
      }
      case Row::Kind::Grid: {
        const bool sectionFocused = focus_ == Focus::Monthly;
        for (int c = 0; c < row.count; ++c) {
          if (row.text[c].empty()) continue;  // future month
          const int boxX = gridLeft + c * colWidth + CELL_GAP;
          const int textX = boxX + BOX_PAD_X;
          const int textW = renderer.getTextWidth(UI_10_FONT_ID, row.text[c].c_str());
          const bool selected = c == row.highlightCell;
          const bool cursor = selected && sectionFocused;
          if (cursor) {
            renderer.fillRoundedRect(boxX, rowY + 2, textW + 2 * BOX_PAD_X, lineHeight + 6, CORNER_RADIUS,
                                     Color::Black);
          } else if (selected) {
            renderer.drawRoundedRect(boxX, rowY + 2, textW + 2 * BOX_PAD_X, lineHeight + 6, 1, CORNER_RADIUS, true);
          }
          renderer.drawText(UI_10_FONT_ID, textX, rowY + 5, row.text[c].c_str(), !cursor);
        }
        break;
      }
      case Row::Kind::Week: {
        // Weekly: full-width entry, value right-aligned to the content edge.
        renderer.drawText(UI_10_FONT_ID, gridLeft + 14, rowY + 5, row.text[0].c_str());
        const int valueWidth = renderer.getTextWidth(UI_10_FONT_ID, row.text[1].c_str());
        renderer.drawText(UI_10_FONT_ID, gridRight - valueWidth, rowY + 5, row.text[1].c_str());
        break;
      }
    }
    rowY += rowHeight;
  }
}

Rect StatsTimelineView::todayChipAt(GfxRenderer& renderer, const int rightX, const int bandY, const int bandH) {
  const int w = renderer.getTextWidth(SMALL_FONT_ID, tr(STR_STATS_TODAY)) + 20;
  const int h = std::min(bandH, renderer.getLineHeight(SMALL_FONT_ID) + 8);
  return Rect{rightX - w, bandY + std::max(0, (bandH - h) / 2), w, h};
}

void StatsTimelineView::drawTodayChip(GfxRenderer& renderer, const Rect& chip) {
  renderer.drawRoundedRect(chip.x, chip.y, chip.width, chip.height, 1, 6, true);
  const char* label = tr(STR_STATS_TODAY);
  const int textW = renderer.getTextWidth(SMALL_FONT_ID, label);
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  renderer.drawText(SMALL_FONT_ID, chip.x + (chip.width - textW) / 2, chip.y + (chip.height - lineH) / 2, label);
}

bool StatsTimelineView::chipContains(const Rect& chip, const int x, const int y) {
  // A little slack around the small chip so a fingertip lands.
  constexpr int SLACK = 8;
  return x >= chip.x - SLACK && x < chip.x + chip.width + SLACK && y >= chip.y - SLACK &&
         y < chip.y + chip.height + SLACK;
}

bool StatsTimelineView::compactLayout(const GfxRenderer& renderer) {
  return renderer.getScreenWidth() > renderer.getScreenHeight();
}

void StatsTimelineView::renderEmptyState(GfxRenderer& renderer, const Rect& rect) {
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int midY = rect.y + rect.height / 2 - lineH;
  renderer.drawCenteredText(UI_10_FONT_ID, midY, tr(STR_STATS_NO_HISTORY));
  if (!halClock.isAvailable()) {
    renderer.drawCenteredText(SMALL_FONT_ID, midY + lineH + 6, tr(STR_STATS_NEEDS_CLOCK));
  }
}

namespace {
constexpr int HEATMAP_ROWS = 7;
constexpr int HEATMAP_MAX_COLUMNS =
    static_cast<int>((ReadingTimeHistory::HEATMAP_DAYS + 2 * HEATMAP_ROWS - 1) / HEATMAP_ROWS);
constexpr int HEATMAP_MIN_CELL_SIZE = 8;
constexpr int HEATMAP_MARGIN = 4;
constexpr int HEATMAP_CELL_GAP = 2;
// A rect with height to spare (landscape, chart beside the grid) grows its cells to fill it,
// but never so far that fewer than this many weeks fit.
constexpr int HEATMAP_FILL_MIN_COLUMNS = 13;

// Grid geometry for a heatmap drawn in `rect`; shared by the draw and the tap hit test.
struct HeatmapLayout {
  int smallLineH, cellFloor, dayLabelW, headerH, cellSize, columns, gridX, gridY, gridWidth, gridHeight;
};

HeatmapLayout heatmapLayout(GfxRenderer& renderer, const Rect& rect) {
  HeatmapLayout l{};
  l.smallLineH = renderer.getLineHeight(SMALL_FONT_ID);
  // Each row must be at least one line-height tall, or the day-of-week initial
  // drawn in it overlaps its neighbours and the column turns into an illegible smear.
  l.cellFloor = std::max(HEATMAP_MIN_CELL_SIZE, l.smallLineH);
  l.dayLabelW = std::max(renderer.getTextWidth(SMALL_FONT_ID, "M"), renderer.getTextWidth(SMALL_FONT_ID, "W")) + 4;
  l.headerH = l.smallLineH * 2 + 4;
  const int gridAreaX = rect.x + HEATMAP_MARGIN + l.dayLabelW;
  const int gridAreaY = rect.y + HEATMAP_MARGIN + l.headerH;
  const int gridAreaWidth = std::max(HEATMAP_ROWS * l.cellFloor, rect.width - HEATMAP_MARGIN * 2 - l.dayLabelW);
  const int gridAreaHeight = std::max(HEATMAP_ROWS * l.cellFloor, rect.height - HEATMAP_MARGIN * 2 - l.headerH);
  l.cellSize = std::max(l.cellFloor, gridAreaWidth / HEATMAP_MAX_COLUMNS);
  l.cellSize = std::max(l.cellSize, std::min(gridAreaHeight / HEATMAP_ROWS, gridAreaWidth / HEATMAP_FILL_MIN_COLUMNS));
  l.cellSize = std::min(l.cellSize, std::max(l.cellFloor, gridAreaHeight / HEATMAP_ROWS));
  l.columns = std::min(HEATMAP_MAX_COLUMNS, std::max(1, gridAreaWidth / l.cellSize));
  l.gridWidth = l.columns * l.cellSize;
  l.gridHeight = HEATMAP_ROWS * l.cellSize;
  l.gridX = gridAreaX + std::max(0, (gridAreaWidth - l.gridWidth) / 2);
  // Bottom-aligned: beside the week chart, the last row sits on the chart's baseline.
  l.gridY = gridAreaY + std::max(0, gridAreaHeight - l.gridHeight);
  return l;
}
}  // namespace

int StatsTimelineView::heatmapCompactHeight(GfxRenderer& renderer) {
  const int smallLineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int cellFloor = std::max(HEATMAP_MIN_CELL_SIZE, smallLineH);
  return HEATMAP_MARGIN * 2 + smallLineH * 2 + 4 + HEATMAP_ROWS * cellFloor + 4;
}

void StatsTimelineView::renderWeekChart(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                                        uint32_t monday, const uint16_t seconds[7], bool deviceNote) {
  static constexpr const char* DAY_INITIAL[7] = {"M", "T", "W", "T", "F", "S", "S"};
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int pad = HEATMAP_MARGIN + 4;

  uint32_t total = 0;
  uint32_t maxSecs = 0;
  for (int i = 0; i < 7; i++) {
    total += seconds[i];
    maxSecs = std::max<uint32_t>(maxSecs, seconds[i]);
  }

  // Title: "Week of 16 Nov · 5'12" (the heatmap above already shows the year), with "This device" on the right when the
  // heatmap above also counts other devices.
  uint16_t y;
  uint8_t m, d;
  readingHistoryDateFromDayIndex(monday, y, m, d);
  char date[16];
  snprintf(date, sizeof(date), "%u %s", static_cast<unsigned>(d), monthAbbr(m));
  char title[64];
  snprintf(title, sizeof(title), tr(STR_STATS_WEEK_OF_FORMAT), date);
  char totalBuf[16];
  formatDurationCompact(total, totalBuf, sizeof(totalBuf));
  char line[96];
  snprintf(line, sizeof(line), "%s \xC2\xB7 %s", title, totalBuf);  // "Week of 30 Nov · 8'50"
  const int titleY = rect.y + 4;
  const char* note = deviceNote ? tr(STR_STATS_THIS_DEVICE) : nullptr;
  const int noteW = note ? renderer.getTextWidth(SMALL_FONT_ID, note) : 0;
  const int room = rect.width - 2 * pad - (note ? noteW + 12 : 0);
  const std::string fitted = renderer.truncatedText(SMALL_FONT_ID, line, std::max(0, room), EpdFontFamily::BOLD);
  renderer.drawText(SMALL_FONT_ID, rect.x + pad, titleY, fitted.c_str(), true, EpdFontFamily::BOLD);
  if (note) renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - pad - noteW, titleY, note);

  // Bars between the value labels (one line above the tallest) and two label lines below
  // the baseline (day initial, day of month).
  const int barsTop = titleY + lineH + 6 + lineH;
  const int baseline = rect.y + rect.height - 2 * lineH - 6;
  const int barMaxH = baseline - barsTop;
  if (barMaxH < 4) return;
  const int slotW = (rect.width - 2 * pad) / 7;
  const int barW = std::max(4, slotW * 3 / 5);
  renderer.drawLine(rect.x + pad, baseline, rect.x + pad + slotW * 7 - 1, baseline);

  const uint32_t anchorDay = history.heatmapAnchorDay;
  for (int i = 0; i < 7; i++) {
    const uint32_t day = monday + static_cast<uint32_t>(i);
    const int slotX = rect.x + pad + i * slotW;
    const int centerX = slotX + slotW / 2;

    const auto drawCentered = [&](int textY, const char* text) {
      renderer.drawText(SMALL_FONT_ID, centerX - renderer.getTextWidth(SMALL_FONT_ID, text) / 2, textY, text);
    };
    drawCentered(baseline + 3, DAY_INITIAL[i]);
    uint16_t dy;
    uint8_t dm, dd;
    readingHistoryDateFromDayIndex(day, dy, dm, dd);
    char dom[4];
    snprintf(dom, sizeof(dom), "%u", static_cast<unsigned>(dd));
    drawCentered(baseline + 3 + lineH, dom);

    if (day > anchorDay) continue;  // after the newest recorded day
    if (seconds[i] > 0) {
      const int h = std::max(2, static_cast<int>(static_cast<uint64_t>(seconds[i]) * barMaxH / maxSecs));
      BaseTheme::fillChartBar(renderer, centerX - barW / 2, baseline - h, barW, h);
      char value[16];
      formatDurationCompact(seconds[i], value, sizeof(value));
      drawCentered(baseline - h - lineH - 1, value);
    } else if (history.isHeatmapDaySet(anchorDay - day)) {
      // Shaded on the heatmap but no time here: another device, or read before daily times.
      drawCentered(baseline - lineH - 1, "-");
    }
  }
}

uint32_t StatsTimelineView::heatmapAnchorMonday(const ReadingTimeHistory& history) {
  // HalClock's day-of-week convention is 1=Sunday..7=Saturday (readingHistoryDayOfWeek
  // matches it); the number of days past that week's Monday is `(dow + 5) % 7`, which
  // doubles as the Mon=0..Sun=6 row index for any day index.
  const uint32_t anchorDay = history.heatmapAnchorDay;
  return anchorDay - (static_cast<uint32_t>(readingHistoryDayOfWeek(anchorDay)) + 5U) % 7U;
}

int StatsTimelineView::heatmapMaxWeeksBack(const ReadingTimeHistory& history) {
  const int byWindow = HEATMAP_MAX_COLUMNS - 1;
  const int byEpoch = static_cast<int>(heatmapAnchorMonday(history) / 7U);
  return std::min(byWindow, byEpoch);
}

int StatsTimelineView::heatmapColumns(GfxRenderer& renderer, const Rect& rect) {
  return heatmapLayout(renderer, rect).columns;
}

int StatsTimelineView::heatmapWeekAtPoint(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                                          int endWeeksBack, int x, int y) {
  if (!history.hasAnyData()) return -1;
  const HeatmapLayout l = heatmapLayout(renderer, rect);
  // The month ticks above the grid count too: a column is an easy target only if its whole
  // height takes the tap.
  if (x < l.gridX || x >= l.gridX + l.gridWidth || y < l.gridY - l.smallLineH - 2 || y >= l.gridY + l.gridHeight) {
    return -1;
  }
  const int col = (x - l.gridX) / l.cellSize;
  const int back = endWeeksBack + (l.columns - 1 - col);
  return back <= heatmapMaxWeeksBack(history) ? back : -1;
}

Rect StatsTimelineView::heatmapTodayChip(GfxRenderer& renderer, const Rect& rect) {
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  return todayChipAt(renderer, rect.x + rect.width - HEATMAP_MARGIN, rect.y + HEATMAP_MARGIN - 1, lineH + 2);
}

void StatsTimelineView::renderHeatmap(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                                      int endWeeksBack, int selectedWeeksBack, bool focused, bool todayChip) {
  if (!history.hasAnyData()) {
    renderEmptyState(renderer, rect);
    return;
  }

  // 730 days laid out as a GitHub-style calendar grid: 7 rows (Mon..Sun, a fixed
  // weekday order so the day-of-week labels never rotate) x up to 106 columns
  // (ISO calendar weeks), oldest week on the left. Cells whose date falls outside
  // the tracked range (before the oldest recorded day, or after today) are left
  // blank, so "no data yet" reads differently from "no reading that day". A
  // summary line and month ticks sit above the grid; cell size adapts to the
  // remaining space with a floor. When the columns do not all fit, the rightmost one
  // shows the week `endWeeksBack` weeks before the newest.
  constexpr int ROWS = HEATMAP_ROWS;
  constexpr int CELL_GAP = HEATMAP_CELL_GAP;
  constexpr int MARGIN = HEATMAP_MARGIN;
  // Fixed Mon..Sun row order (ISO week) — the legend never rotates with "today",
  // unlike a most-recent-day-relative layout whose labels would cycle through the
  // week and stop matching whichever weekday lands in row 0.
  static constexpr const char* DAY_INITIAL[ROWS] = {"M", "T", "W", "T", "F", "S", "S"};

  const HeatmapLayout l = heatmapLayout(renderer, rect);
  const int smallLineH = l.smallLineH;
  const int cellSize = l.cellSize;
  const int columns = l.columns;
  const int gridWidth = l.gridWidth;
  const int gridHeight = l.gridHeight;
  const int gridX = l.gridX;
  const int gridY = l.gridY;

  const uint32_t anchorDay = history.heatmapAnchorDay;
  const uint32_t anchorWeekMonday = heatmapAnchorMonday(history);
  const uint32_t oldestTrackedDay =
      anchorDay >= ReadingTimeHistory::HEATMAP_DAYS - 1 ? anchorDay - (ReadingTimeHistory::HEATMAP_DAYS - 1) : 0;

  // Monday day-index of the week drawn in column `col` (0 = oldest/leftmost).
  const auto weekMonday = [&](int col) -> uint32_t {
    const uint32_t back = static_cast<uint32_t>(endWeeksBack + columns - 1 - col) * 7U;
    return anchorWeekMonday >= back ? anchorWeekMonday - back : 0;
  };

  // Summary line: the visible date range plus how many tracked days in it had any
  // reading, e.g. "Jun '24 - Jun '26  |  142 days active". The tally walks the
  // same in-range test the grid below uses, so the count matches what's drawn.
  size_t activeDays = 0;
  for (int col = 0; col < columns; ++col) {
    const uint32_t monday = weekMonday(col);
    for (uint32_t row = 0; row < static_cast<uint32_t>(ROWS); ++row) {
      const uint32_t dayIdx = monday + row;
      if (dayIdx > anchorDay || dayIdx < oldestTrackedDay) continue;
      if (history.isHeatmapDaySet(anchorDay - dayIdx)) ++activeDays;
    }
  }
  uint16_t oldYear, newYear;
  uint8_t oldMonth, oldDay, newMonth, newDay;
  readingHistoryDateFromDayIndex(weekMonday(0), oldYear, oldMonth, oldDay);
  readingHistoryDateFromDayIndex(std::min(anchorDay, weekMonday(columns - 1) + 6U), newYear, newMonth, newDay);

  char summary[64];
  snprintf(summary, sizeof(summary), "%s '%02u - %s '%02u  |  %u %s", monthAbbr(oldMonth),
           static_cast<unsigned>(oldYear % 100), monthAbbr(newMonth), static_cast<unsigned>(newYear % 100),
           static_cast<unsigned>(activeDays), tr(STR_STATS_DAYS_ACTIVE));
  if (todayChip) {
    // Scrolled back: the range moves left to make room for the chip on the right.
    const Rect chip = heatmapTodayChip(renderer, rect);
    const int summaryW = renderer.getTextWidth(SMALL_FONT_ID, summary);
    const int summaryX =
        std::max(rect.x + MARGIN, std::min(rect.x + (rect.width - summaryW) / 2, chip.x - 8 - summaryW));
    renderer.drawText(SMALL_FONT_ID, summaryX, rect.y + MARGIN, summary);
    drawTodayChip(renderer, chip);
  } else {
    // Centred on the heatmap's own rect, not the screen: the week chart may sit beside it.
    const std::string fitted = renderer.truncatedText(SMALL_FONT_ID, summary, rect.width - 2 * MARGIN);
    const int summaryW = renderer.getTextWidth(SMALL_FONT_ID, fitted.c_str());
    renderer.drawText(SMALL_FONT_ID, rect.x + (rect.width - summaryW) / 2, rect.y + MARGIN, fitted.c_str());
  }

  // Month ticks along the top of the grid, drawn wherever a column's Monday
  // crosses into a new calendar month. A tick is only drawn if the label fits
  // within that month's own columns, so it can never run into the next tick —
  // the leading month is usually a single column wide (the range starts
  // mid-month) and labelling it would smear into the month after it. Each tick
  // is therefore held back until the following month change reveals its span.
  const auto drawMonthTick = [&](int col, uint8_t month, int nextCol) {
    const char* label = monthAbbr(month);
    if (renderer.getTextWidth(SMALL_FONT_ID, label) > (nextCol - col) * cellSize) return;
    renderer.drawText(SMALL_FONT_ID, gridX + col * cellSize, gridY - smallLineH - 2, label);
  };
  int lastTickMonth = -1;
  int pendingCol = -1;
  uint8_t pendingMonth = 0;
  for (int col = 0; col < columns; ++col) {
    uint16_t y;
    uint8_t m, d;
    readingHistoryDateFromDayIndex(weekMonday(col), y, m, d);
    if (m == lastTickMonth) continue;
    lastTickMonth = m;
    if (pendingCol >= 0) drawMonthTick(pendingCol, pendingMonth, col);
    pendingCol = col;
    pendingMonth = m;
  }
  if (pendingCol >= 0) drawMonthTick(pendingCol, pendingMonth, columns);

  // Day-of-week initials down the left edge — fixed Mon..Sun, one-to-one with
  // DAY_INITIAL and every column's row order.
  for (int row = 0; row < ROWS; ++row) {
    const char* initial = DAY_INITIAL[row];
    const int textW = renderer.getTextWidth(SMALL_FONT_ID, initial);
    const int labelY = gridY + row * cellSize + (cellSize - smallLineH) / 2;
    renderer.drawText(SMALL_FONT_ID, gridX - 4 - textW, labelY, initial);
  }

  // Grid: shade each tracked day by reading-intensity level — light gray for
  // <=30min, dark gray for <=1h, solid black for >1h. Each cell's footprint is
  // cellSize - CELL_GAP, leaving a CELL_GAP-px white strip on its right and bottom, so
  // every neighbour (horizontal and vertical) is separated by CELL_GAP px of white and
  // no two cells ever share or double a border. Untracked days and tracked days
  // with no reading both render as plain white (None), so "no data yet" and "no
  // reading that day" are visually indistinguishable by design.
  for (int col = 0; col < columns; ++col) {
    const uint32_t monday = weekMonday(col);
    for (uint32_t row = 0; row < static_cast<uint32_t>(ROWS); ++row) {
      const uint32_t dayIdx = monday + row;
      if (dayIdx > anchorDay || dayIdx < oldestTrackedDay) continue;
      const int cx = gridX + col * cellSize;
      const int cy = gridY + static_cast<int>(row) * cellSize;
      const int cellFootprint = cellSize - CELL_GAP;
      switch (history.getHeatmapLevel(anchorDay - dayIdx)) {
        case ReadingTimeHistory::HeatmapLevel::Heavy:
          renderer.fillRect(cx, cy, cellFootprint, cellFootprint, true);
          break;
        case ReadingTimeHistory::HeatmapLevel::Moderate:
          renderer.fillRectDither(cx, cy, cellFootprint, cellFootprint, Color::DarkGray);
          break;
        case ReadingTimeHistory::HeatmapLevel::Light:
          renderer.fillRectDither(cx, cy, cellFootprint, cellFootprint, Color::LightGray);
          break;
        case ReadingTimeHistory::HeatmapLevel::None:
          break;
      }
    }
  }

  // No frame around the grid: the white gaps between cells already draw it.
  // Selected week: a frame around its column (gridHeight includes the trailing CELL_GAP),
  // 2 px while the buttons move it.
  const int selCol = columns - 1 - (selectedWeeksBack - endWeeksBack);
  if (selectedWeeksBack >= 0 && selCol >= 0 && selCol < columns) {
    const int fx = gridX + selCol * cellSize - 2;
    const int fw = cellSize - CELL_GAP + 4;
    const int fh = gridHeight - CELL_GAP + 4;
    renderer.drawRect(fx, gridY - 2, fw, fh, focused ? 2 : 1, true);
  }
}
