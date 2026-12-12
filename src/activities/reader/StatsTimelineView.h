#pragma once
#include <cstdint>
#include <string>
#include <vector>

class GfxRenderer;
struct Rect;
struct ReadingTimeHistory;

// Shared Timeline/Heatmap presentation for the two reading-stats screens
// (ReadingStatsActivity = global, BookStatsActivity = per-book). The Timeline is a
// year stepper ("<  2026  99'15  >", plus a Today chip), that year's 12 months as a
// grid (3 columns, 6 when the screen is wide), then the selected month's weeks.
//
// Navigation is a focus that moves down the levels (tab bar -> Year -> Months) with the
// side Up/Down buttons; Left/Right then step the year or the month (Left = older, and a
// month step crosses into the neighbouring year). A swipe steps the year (right = older),
// a tap on the arrows, the chip or a month acts on it. Only the newest 24 months and 52
// weeks are stored, so older ones show a note rather than reading as zero.
// The owning activity keeps tab state, input mapping and its own contentRect().
class StatsTimelineView {
 public:
  // Which section the cursor is in. None = focus is on the tab bar (activity
  // handles Left/Right there); the timeline draws no cursor frame.
  enum class Focus : uint8_t { None, Yearly, Monthly };

  // Initializes the selection to the latest recorded month (once), then builds.
  // Safe on an empty history (renders the empty state).
  void build(const ReadingTimeHistory& history);

  bool empty() const { return rows.empty(); }
  Focus focus() const { return focus_; }

  // Move the focus down (None -> Yearly -> Monthly) / up (Monthly -> Yearly ->
  // None). Return true when it moved. No rebuild — only the cursor frame changes.
  bool focusIn();
  bool focusOut();
  void resetFocus() { focus_ = Focus::None; }  // when the tab switches to Heatmap

  // Left/Right within the focused section: step the year or month, Prev = older. A year
  // step keeps the month (clamped to the year's last selectable month). No-op when focus
  // is None. Returns true when the selection moved (caller rescrolls).
  bool selectPrev(const ReadingTimeHistory& history);
  bool selectNext(const ReadingTimeHistory& history);
  // Swipe: step the year whatever the focus (delta > 0 = older).
  bool stepYear(const ReadingTimeHistory& history, int delta);
  // Swipe up/down: scroll the rows when they overflow (delta > 0 = down).
  bool scrollBy(GfxRenderer& renderer, const Rect& rect, int delta);
  // Today: the current month (the clock's, else the newest recorded one).
  bool goToday(const ReadingTimeHistory& history);
  bool atToday(const ReadingTimeHistory& history) const;

  // Tap hit test over the drawn rows: the year arrows step the year, the Today chip
  // jumps to today, the year label focuses the stepper and a month cell selects that
  // month. Returns true when focus or selection moved (caller rescrolls and repaints).
  bool selectAtPoint(const ReadingTimeHistory& history, GfxRenderer& renderer, const Rect& rect, int x, int y);

  // Scrolls so the focused selection (and, at the Monthly level, the Weekly rows
  // below it) stay visible. No-op when the list fits. Call after build()/select*.
  void scrollToSelection(GfxRenderer& renderer, const Rect& rect);

  // Draws the scrolled row list; falls back to renderEmptyState when empty.
  void renderList(GfxRenderer& renderer, const Rect& rect) const;

  // Heatmap tab + shared empty state, used directly by the activities.
  // endWeeksBack: weeks before the newest shown in the rightmost column (scroll).
  // selectedWeeksBack: the framed week, -1 for none; `focused` doubles its frame.
  // `todayChip`: draw the Today chip (the view is away from the newest week).
  static void renderHeatmap(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                            int endWeeksBack = 0, int selectedWeeksBack = -1, bool focused = false,
                            bool todayChip = false);
  // The Today chip's box on a heatmap in `rect`, and on a band ending at `rightX`.
  static Rect heatmapTodayChip(GfxRenderer& renderer, const Rect& rect);
  static Rect todayChipAt(GfxRenderer& renderer, int rightX, int bandY, int bandH);
  static void drawTodayChip(GfxRenderer& renderer, const Rect& chip);
  static bool chipContains(const Rect& chip, int x, int y);
  // Columns a heatmap in `rect` shows.
  static int heatmapColumns(GfxRenderer& renderer, const Rect& rect);
  // Weeks back of the column under (x, y), -1 when outside the grid.
  static int heatmapWeekAtPoint(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                                int endWeeksBack, int x, int y);
  // Monday day index of the newest week, and the oldest week the grid can show.
  static uint32_t heatmapAnchorMonday(const ReadingTimeHistory& history);
  static int heatmapMaxWeeksBack(const ReadingTimeHistory& history);
  // Height of a heatmap at its smallest cells, for stacking the week chart below it.
  static int heatmapCompactHeight(GfxRenderer& renderer);
  // Mon..Sun bars for the week starting `monday`. `deviceNote` labels the bars as this
  // device's time (the heatmap above also counts other devices).
  static void renderWeekChart(GfxRenderer& renderer, const Rect& rect, const ReadingTimeHistory& history,
                              uint32_t monday, const uint16_t seconds[7], bool deviceNote);
  static void renderEmptyState(GfxRenderer& renderer, const Rect& rect);
  // Landscape stats screens drop the header and summary lines: the tabs start at the top,
  // so the heatmap keeps room for its week chart.
  static bool compactLayout(const GfxRenderer& renderer);

 private:
  static constexpr int MAX_GRID_COLUMNS = 6;
  struct Row {
    enum class Kind : uint8_t { Header, YearBar, Grid, Week, Note };
    Kind kind = Kind::Header;
    // Header/Note: text[0]. YearBar: "2026  99'15" in text[0]. Grid: month cells
    // ("Jul  8'14", "Jul" with nothing stored, "" for a future month). Week: left label
    // in text[0], right-aligned value in text[1].
    std::string text[MAX_GRID_COLUMNS];
    uint8_t count = 0;          // Grid: cells used
    uint8_t firstMonth = 0;     // Grid: month (1-12) of text[0]
    int8_t highlightCell = -1;  // Grid: selected cell index, -1 = none
    bool hasOlder = false;      // YearBar: an older year to step to
    bool hasNewer = false;      // YearBar: a newer year to step to
  };

  void initSelection(const ReadingTimeHistory& history);
  void rebuild(const ReadingTimeHistory& history) const;
  // Rebuilds when `rect` asks for a different month-grid width.
  void syncColumns(GfxRenderer& renderer, const Rect& rect) const;
  bool moveYear(const ReadingTimeHistory& history, int delta);
  bool moveMonth(const ReadingTimeHistory& history, int delta);
  // Years with reading plus today's year, newest first. Returns the count.
  int yearList(const ReadingTimeHistory& history, uint16_t* out, int cap) const;
  int lastMonthOf(uint16_t year) const { return year == todayYear_ ? todayMonth_ : 12; }
  void refreshToday(const ReadingTimeHistory& history);

  // Rebuilt from render/hit paths when the column count changes, hence mutable.
  mutable std::vector<Row> rows;
  mutable int gridColumns_ = 3;
  mutable const ReadingTimeHistory* history_ = nullptr;
  int scrollOffset = 0;
  uint16_t todayYear_ = 0;
  uint8_t todayMonth_ = 12;

  Focus focus_ = Focus::None;  // opens on the tab bar; no year/month is selected until the user drills in
  uint16_t selYear_ = 0;
  uint8_t selMonth_ = 0;
  bool selectionInit = false;         // initSelection() runs once, on the first build()
  mutable int selectedMonthRow_ = 0;  // row index of the selected month's grid row, for scroll-follow

  int visibleRows(GfxRenderer& renderer, const Rect& rect) const;
  int maxOffset(GfxRenderer& renderer, const Rect& rect) const;
};
