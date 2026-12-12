#pragma once

#include <cstdint>

// What the reader did in the open book, for the close-book summary. RAM only: the reader
// resets it on entry, so a deep sleep (which restarts the firmware) starts a new tally.
struct SessionTally {
  uint16_t lookups = 0;
  uint16_t cardsAdded = 0;
  uint16_t highlights = 0;
  uint16_t bookmarks = 0;

  static SessionTally& get() {
    static SessionTally tally;
    return tally;
  }
  static void bump(uint16_t& counter) {
    if (counter < UINT16_MAX) ++counter;
  }
  void reset() { *this = SessionTally{}; }
};
