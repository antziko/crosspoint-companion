#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

// Slot-based status bars: the reader's top and bottom bars and the header status line on every
// other screen. Each slot names one item; the bar lays the slots out left, centre and right.

enum class ReaderStatusBarPosition : uint8_t { Top, Bottom };

// Persisted values: append only, never renumber.
enum class ReaderStatusBarItem : uint8_t {
  Empty = 0,
  Clock,
  Date,
  DateTime,
  Battery,
  Light,  // the frontlight indicator; not "Frontlight", which HalFrontlight.h #defines
  ChapterPageCount,
  BookProgress,
  ChapterProgress,
  PrintedPage,
  BookTitle,
  ChapterTitle,
  PageMarks,  // the page's bookmark, quote and saved-translation marks, as one group
  Wifi,       // header only: signal bars while connected
  Count,
};

constexpr bool readerStatusBarItemNeedsClock(const ReaderStatusBarItem item) {
  return item == ReaderStatusBarItem::Clock || item == ReaderStatusBarItem::Date ||
         item == ReaderStatusBarItem::DateTime;
}

constexpr bool validReaderStatusBarItem(const int value) {
  return value >= 0 && value < static_cast<int>(ReaderStatusBarItem::Count);
}

// The header status line carries only device state, never book state.
constexpr bool headerStatusBarItem(const ReaderStatusBarItem item) {
  return item == ReaderStatusBarItem::Empty || item == ReaderStatusBarItem::Clock || item == ReaderStatusBarItem::Date ||
         item == ReaderStatusBarItem::DateTime || item == ReaderStatusBarItem::Battery ||
         item == ReaderStatusBarItem::Light || item == ReaderStatusBarItem::Wifi;
}
constexpr bool validHeaderStatusBarItem(const int value) {
  return validReaderStatusBarItem(value) && headerStatusBarItem(static_cast<ReaderStatusBarItem>(value));
}

struct ReaderStatusBarConfig {
  static constexpr unsigned SLOT_COUNT = 7;
  static constexpr unsigned LEFT_FIRST = 0;
  static constexpr unsigned LEFT_THIRD = 2;
  static constexpr unsigned CENTER = 3;
  static constexpr unsigned RIGHT_FIRST = 4;
  static constexpr unsigned RIGHT_THIRD = 6;

  std::array<ReaderStatusBarItem, SLOT_COUNT> slots{};
  uint8_t progressBar = 2;           // CrossPointSettings::STATUS_BAR_PROGRESS_BAR
  uint8_t progressBarThickness = 1;  // CrossPointSettings::STATUS_BAR_PROGRESS_BAR_THICKNESS
  // Point size of the bar's text, one of TEXT_SIZES. Below 8 pt needs a UI Font; without one it draws at 8.
  uint8_t textSize = DEFAULT_TEXT_SIZE;
  // FONT_UI or FONT_BOOK: the book's vector family at textSize, where one is loaded (PSRAM boards).
  uint8_t font = FONT_UI;
  bool hidden = false;

  static constexpr uint8_t FONT_UI = 0;
  static constexpr uint8_t FONT_BOOK = 1;

  static constexpr uint8_t DEFAULT_TEXT_SIZE = 8;
  static constexpr uint8_t TEXT_SIZES[] = {6, 7, 8, 10, 12};
  static constexpr bool validTextSize(const int pt) {
    for (const uint8_t size : TEXT_SIZES) {
      if (size == pt) return true;
    }
    return false;
  }

  constexpr bool contains(const ReaderStatusBarItem item) const {
    for (const auto slot : slots) {
      if (slot == item) return true;
    }
    return false;
  }

  // Whether any slot can draw text. clockCapable: the device can ever show the time.
  constexpr bool hasTextItems(const bool clockCapable) const {
    for (const auto slot : slots) {
      if (slot != ReaderStatusBarItem::Empty && (clockCapable || !readerStatusBarItemNeedsClock(slot))) return true;
    }
    return false;
  }

  constexpr bool operator==(const ReaderStatusBarConfig& other) const {
    return slots == other.slots && progressBar == other.progressBar &&
           progressBarThickness == other.progressBarThickness && textSize == other.textSize && font == other.font &&
           hidden == other.hidden;
  }
  constexpr bool operator!=(const ReaderStatusBarConfig& other) const { return !(*this == other); }
};

struct HeaderStatusBarConfig {
  // Same seven positions as a reader bar: Left 1-3, Centre, Right 1-3.
  static constexpr unsigned SLOT_COUNT = ReaderStatusBarConfig::SLOT_COUNT;
  static constexpr unsigned LEFT_FIRST = ReaderStatusBarConfig::LEFT_FIRST;
  static constexpr unsigned LEFT_THIRD = ReaderStatusBarConfig::LEFT_THIRD;
  static constexpr unsigned CENTER = ReaderStatusBarConfig::CENTER;
  static constexpr unsigned RIGHT_FIRST = ReaderStatusBarConfig::RIGHT_FIRST;
  static constexpr unsigned RIGHT_THIRD = ReaderStatusBarConfig::RIGHT_THIRD;
  // WiFi bars, frontlight sun, battery: the cluster the header always drew on its right.
  std::array<ReaderStatusBarItem, SLOT_COUNT> slots{
      ReaderStatusBarItem::Empty, ReaderStatusBarItem::Empty, ReaderStatusBarItem::Empty,
      ReaderStatusBarItem::Empty, ReaderStatusBarItem::Wifi,  ReaderStatusBarItem::Light,
      ReaderStatusBarItem::Battery};

  constexpr bool contains(const ReaderStatusBarItem item) const {
    for (const auto slot : slots) {
      if (slot == item) return true;
    }
    return false;
  }
};

// The per-item toggles the slots replaced, read once from an older settings file.
struct LegacyStatusBarSettings {
  bool chapterPageCount = true;
  bool bookProgressPercentage = true;
  uint8_t progressBar = 2;
  uint8_t progressBarThickness = 1;
  uint8_t title = 1;  // 0 book, 1 chapter, 2 hide
  bool battery = true;
  uint8_t clock = 0;  // 0 hide, 1 right, 2 left
  bool date = false;
  bool frontlight = false;  // the board has a frontlight: its sun drew beside the clock
  bool homeClock = false;
  bool homeDate = false;
  bool headerClock = false;  // the clock opposite the battery
};

constexpr ReaderStatusBarConfig migrateBottomStatusBar(const LegacyStatusBarSettings& old) {
  ReaderStatusBarConfig result;
  result.progressBar = old.progressBar;
  result.progressBarThickness = old.progressBarThickness;
  unsigned left = ReaderStatusBarConfig::LEFT_FIRST;
  result.slots[left++] = ReaderStatusBarItem::PageMarks;
  if (old.battery) result.slots[left++] = ReaderStatusBarItem::Battery;
  if (old.clock == 2) result.slots[left++] = ReaderStatusBarItem::Clock;
  if (old.title == 0) result.slots[ReaderStatusBarConfig::CENTER] = ReaderStatusBarItem::BookTitle;
  if (old.title == 1) result.slots[ReaderStatusBarConfig::CENTER] = ReaderStatusBarItem::ChapterTitle;
  // Right cluster, outermost last: [date] [light] [clock] [page count] [percent]. Three slots
  // keep the progress readouts first, then the clock, then the date.
  ReaderStatusBarItem right[5]{};
  unsigned count = 0;
  if (old.date) right[count++] = ReaderStatusBarItem::Date;
  if (old.frontlight && left <= ReaderStatusBarConfig::LEFT_THIRD) {
    result.slots[left++] = ReaderStatusBarItem::Light;
  }
  if (old.clock == 1) right[count++] = ReaderStatusBarItem::Clock;
  if (old.chapterPageCount) right[count++] = ReaderStatusBarItem::ChapterPageCount;
  if (old.bookProgressPercentage) right[count++] = ReaderStatusBarItem::BookProgress;
  const unsigned keep = count < 3 ? count : 3;
  for (unsigned i = 0; i < keep; ++i) {
    result.slots[ReaderStatusBarConfig::RIGHT_FIRST + i] = right[count - keep + i];
  }
  return result;
}

constexpr HeaderStatusBarConfig migrateHeaderStatusBar(const LegacyStatusBarSettings& old) {
  HeaderStatusBarConfig result;
  if (old.homeClock && old.homeDate) {
    result.slots[HeaderStatusBarConfig::CENTER] = ReaderStatusBarItem::DateTime;
  } else if (old.homeClock) {
    result.slots[HeaderStatusBarConfig::CENTER] = ReaderStatusBarItem::Clock;
  } else if (old.homeDate) {
    result.slots[HeaderStatusBarConfig::CENTER] = ReaderStatusBarItem::Date;
  }
  if (old.headerClock) result.slots[HeaderStatusBarConfig::LEFT_FIRST] = ReaderStatusBarItem::Clock;
  return result;
}

struct ReaderStatusBarGeometry {
  std::array<int, ReaderStatusBarConfig::SLOT_COUNT> x{};
  int centerLeft = 0;
  int centerRight = 0;
};

// Short edge items keep their natural width; when the two edge clusters would overlap, the
// longest items are trimmed until both fit the row.
inline void fitReaderStatusBarSideWidths(std::array<int, ReaderStatusBarConfig::SLOT_COUNT>& widths,
                                         const int available, const int gap) {
  int count = 0;
  for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
    if (i != ReaderStatusBarConfig::CENTER && widths[i] > 0) ++count;
  }
  if (count == 0) return;
  const int budget = std::max(0, available - std::max(0, count - 1) * gap);
  int low = 0;
  int high = budget;
  while (low < high) {
    const int cap = low + (high - low + 1) / 2;
    int used = 0;
    for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
      if (i != ReaderStatusBarConfig::CENTER) used += std::min(widths[i], cap);
    }
    if (used <= budget)
      low = cap;
    else
      high = cap - 1;
  }
  for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
    if (i != ReaderStatusBarConfig::CENTER) widths[i] = std::min(widths[i], low);
  }
}

// Left slots pack rightward from leftEdge, right slots leftward from rightEdge; the centre item
// gets whatever lies between them.
inline ReaderStatusBarGeometry layoutReaderStatusBarItems(
    const int leftEdge, const int rightEdge, const std::array<int, ReaderStatusBarConfig::SLOT_COUNT>& widths,
    const int gap) {
  ReaderStatusBarGeometry result;
  int leftX = leftEdge;
  bool hasLeft = false;
  for (unsigned i = ReaderStatusBarConfig::LEFT_FIRST; i <= ReaderStatusBarConfig::LEFT_THIRD; ++i) {
    if (widths[i] <= 0) continue;
    if (hasLeft) leftX += gap;
    result.x[i] = leftX;
    leftX += widths[i];
    hasLeft = true;
  }
  int rightWidth = 0;
  for (unsigned i = ReaderStatusBarConfig::RIGHT_FIRST; i <= ReaderStatusBarConfig::RIGHT_THIRD; ++i) {
    if (widths[i] <= 0) continue;
    if (rightWidth > 0) rightWidth += gap;
    rightWidth += widths[i];
  }
  int rightX = rightEdge - rightWidth;
  for (unsigned i = ReaderStatusBarConfig::RIGHT_FIRST; i <= ReaderStatusBarConfig::RIGHT_THIRD; ++i) {
    if (widths[i] <= 0) continue;
    result.x[i] = rightX;
    rightX += widths[i] + gap;
  }
  result.centerLeft = std::clamp(leftX + (hasLeft ? gap : 0), leftEdge, rightEdge);
  result.centerRight = std::clamp(rightEdge - rightWidth - (rightWidth > 0 ? gap : 0), result.centerLeft, rightEdge);
  return result;
}
