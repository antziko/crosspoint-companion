#include "ReadingSessionLedger.h"

#include <HalClock.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>

#include "BookReadingStats.h"
#include "CrossPointSettings.h"
#include "DailyReadingLog.h"
#include "GlobalReadingStats.h"
#include "ReadingTimeHistory.h"

namespace {

// The per-book part of recordReadingSession: stats fields, dated history and daily log. Also
// applied to a manga series' summed stats.
void recordBookPart(const std::string& cachePath, BookReadingStats& bookStats, const uint32_t sessionSecs,
                    const bool dated, const uint16_t year, const uint8_t month, const uint8_t day,
                    const uint8_t dayOfWeek, const uint8_t hour, const uint8_t minute) {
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
}

// Persists `sessionSecs` of reading time to both per-book and global stats on exit.
// `dated` is true when a clock source (X3 DS3231 RTC, or X4 NTP-synced system clock)
// supplied a calendar date for this session; dated sessions feed the weekly/monthly/
// yearly/heatmap history, undated ones (no clock available) fall back to
// `unattributedSeconds` — counted in totals but not dated.
void recordReadingSession(const std::string& cachePath, BookReadingStats& bookStats, uint32_t sessionSecs, bool dated,
                          uint16_t year, uint8_t month, uint8_t day, uint8_t dayOfWeek, uint8_t hour, uint8_t minute) {
  if (sessionSecs > 0) {
    recordBookPart(cachePath, bookStats, sessionSecs, dated, year, month, day, dayOfWeek, hour, minute);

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

// The per-book part of unrecordReadingSession.
void unrecordBookPart(const std::string& cachePath, BookReadingStats& bookStats, const uint32_t sessionSecs,
                      const bool dated, const uint16_t year, const uint8_t month, const uint8_t day,
                      const uint8_t dayOfWeek) {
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
}

// Takes a discarded session's `sessionSecs` back out of the same stores recordReadingSession()
// added it to. The sync baselines are clamped so "time since last sync" cannot wrap.
void unrecordReadingSession(const std::string& cachePath, BookReadingStats& bookStats, uint32_t sessionSecs, bool dated,
                            uint16_t year, uint8_t month, uint8_t day, uint8_t dayOfWeek) {
  if (sessionSecs == 0) return;
  const auto takeFrom = [sessionSecs](uint32_t& v) { v = v > sessionSecs ? v - sessionSecs : 0; };
  unrecordBookPart(cachePath, bookStats, sessionSecs, dated, year, month, day, dayOfWeek);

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

}  // namespace

void ReadingSessionLedger::commit(const std::string& cachePath, BookReadingStats& bookStats, const uint32_t deltaSecs) {
  // Use the local calendar day (the RTC's UTC resolved through the active timezone
  // rule), not the RTC's raw date -- a session that starts just after local midnight must be
  // attributed to "today", not the RTC's still-previous UTC-ish day, or the
  // weekly/monthly/yearly/heatmap history buckets it under the wrong date.
  // Evaluated per commit: on X4 a mid-session NTP sync upgrades later deltas
  // from undated to dated.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  const bool dated = halClock.isAvailable() && halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute);
  recordReadingSession(cachePath, bookStats, deltaSecs, dated, year, month, day, dayOfWeek, hour, minute);
  if (seriesStats_ && deltaSecs > 0) {
    recordBookPart(seriesPath_, *seriesStats_, deltaSecs, dated, year, month, day, dayOfWeek, hour, minute);
    seriesStats_->save(seriesPath_);
  }
  Chunk* chunk = &chunks[1];
  for (auto& c : chunks) {
    if (!c.used || (c.dated == dated && (!dated || (c.year == year && c.month == month && c.day == day)))) {
      chunk = &c;
      break;
    }
  }
  if (!chunk->used) *chunk = {true, dated, year, month, day, dayOfWeek, 0};
  chunk->seconds += deltaSecs;
}

uint32_t ReadingSessionLedger::discard(const std::string& cachePath, BookReadingStats& bookStats) {
  uint32_t removed = 0;
  for (auto& c : chunks) {
    if (!c.used || c.seconds == 0) continue;
    unrecordReadingSession(cachePath, bookStats, c.seconds, c.dated, c.year, c.month, c.day, c.dayOfWeek);
    if (seriesStats_) {
      unrecordBookPart(seriesPath_, *seriesStats_, c.seconds, c.dated, c.year, c.month, c.day, c.dayOfWeek);
      seriesStats_->save(seriesPath_);
    }
    removed += c.seconds;
    c = {};
  }
  return removed;
}

void ReadingSessionLedger::reset() {
  for (auto& c : chunks) c = {};
}

uint32_t globalMinSessionSeconds() {
  constexpr size_t kMinSessCount = sizeof(CrossPointSettings::MIN_SESSION_SECONDS) / sizeof(uint16_t);
  const uint8_t idx = SETTINGS.minSessionMinutes;
  return idx < kMinSessCount ? CrossPointSettings::MIN_SESSION_SECONDS[idx] : 0;
}

uint32_t pageIdleExcessSecs(const unsigned long dwellMs) {
  constexpr size_t kCount = sizeof(CrossPointSettings::PAGE_IDLE_CAP_SECONDS) / sizeof(uint16_t);
  const uint8_t idx = SETTINGS.pageIdleCapSeconds;
  if (idx == 0 || idx >= kCount) return 0;
  const uint32_t dwellSecs = static_cast<uint32_t>(dwellMs / 1000UL);
  // The cap is below the threshold, so this cannot underflow.
  if (dwellSecs <= CrossPointSettings::PAGE_IDLE_THRESHOLD_SECONDS) return 0;
  return dwellSecs - CrossPointSettings::PAGE_IDLE_CAP_SECONDS[idx];
}
