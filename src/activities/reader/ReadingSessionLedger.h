#pragma once

#include <cstdint>
#include <string>

struct BookReadingStats;

// Reading time a reader has committed this session, and where it went: per-book stats, the
// book's history and daily log, and the global stats and daily log. Kept so the session
// summary's Skip can take it back out.
class ReadingSessionLedger {
 public:
  // Records `deltaSecs` under the local calendar day (undated without a clock) and saves the
  // book's stats.
  void commit(const std::string& cachePath, BookReadingStats& bookStats, uint32_t deltaSecs);
  // Takes every committed second back out; returns how many.
  uint32_t discard(const std::string& cachePath, BookReadingStats& bookStats);
  void reset();
  // A second book target for the per-book part (a manga series' summed stats); global stats are
  // still recorded once. Null clears it. `stats` must outlive the ledger's use of it.
  void setSeries(const std::string& path, BookReadingStats* stats) {
    seriesPath_ = path;
    seriesStats_ = stats;
  }

 private:
  std::string seriesPath_;
  BookReadingStats* seriesStats_ = nullptr;
  // One entry per (dated, day); a session crossing midnight uses two. A third day folds into the last.
  struct Chunk {
    bool used = false;
    bool dated = false;
    uint16_t year = 0;
    uint8_t month = 0, day = 0, dayOfWeek = 0;
    uint32_t seconds = 0;
  };
  Chunk chunks[2];
};

// The global Minimum Session setting in seconds; nothing is committed below it.
uint32_t globalMinSessionSeconds();

// Seconds of a `dwellMs` page view that the Page Idle Cap leaves out of reading time: a page held
// past the idle threshold counts only the cap. 0 with the cap Off.
uint32_t pageIdleExcessSecs(unsigned long dwellMs);
