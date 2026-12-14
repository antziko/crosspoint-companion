#pragma once

#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "activities/TouchActionBar.h"

// One screen shown as a book closes: what this reading session did. Done (any other button, or a
// tap) lets the caller leave the reader as it was going to; Cancel (Back) returns to the book.
class ReadingSummaryActivity final : public Activity {
 public:
  struct Summary {
    std::string title;
    uint32_t seconds = 0;
    uint16_t pages = 0;
    int startBp = -1;  // progress in basis points; below 0 = unknown
    int endBp = -1;
    uint16_t lookups = 0;
    uint16_t cardsAdded = 0;
    uint16_t highlights = 0;
    uint16_t bookmarks = 0;
  };

  ReadingSummaryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Summary summary)
      : Activity("ReadingSummary", renderer, mappedInput), summary_(std::move(summary)) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&& lock) override;

 private:
  void cancel();

  Summary summary_;
  TouchActionBar actionBar_;
  // Set once a button goes down on this screen, so the release of the press that closed the
  // book is not taken as the dismissal.
  bool armed_ = false;
};
