#pragma once

#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "activities/TouchActionBar.h"

// One screen shown as a book closes: what this reading session did. Back returns to the book.
// Save (Confirm, a side button, or a tap off the bar) leaves and keeps the reading time. Skip
// (Left/Right) leaves with MenuResult{ACTION_SKIP}: the caller drops this session's time. Skip
// loses data, so a tap asks first and a hold skips at once. Opened by sleep (choiceOnly), only
// Save (Confirm or the bar), Skip and Back answer it: a stray tap or page key must not sleep.
class ReadingSummaryActivity final : public Activity {
 public:
  static constexpr int ACTION_SKIP = 1;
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
    bool choiceOnly = false;
  };

  ReadingSummaryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Summary summary)
      : Activity("ReadingSummary", renderer, mappedInput), summary_(std::move(summary)) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  // Save, Skip or Back answers it; the power button does not sleep past it.
  bool blocksManualSleep() const override { return true; }

 private:
  void cancel();
  void skip();
  void promptSkip();

  Summary summary_;
  TouchActionBar actionBar_;
  // Set once a button goes down on this screen, so the release of the press that closed the
  // book is not taken as the dismissal.
  bool armed_ = false;
};
