#pragma once
#include <functional>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "activities/TouchActionBar.h"
#include "fontIds.h"

class ConfirmationActivity : public Activity {
 private:
  // Input data
  std::string heading;
  std::string body;

  // Optional button-label overrides (empty -> defaults: Cancel / Confirm).
  std::string cancelLabel;   // Left button
  std::string confirmLabel;  // Right button

  const int margin = 20;
  const int spacing = 30;
  const int fontId = UI_10_FONT_ID;
  // On-screen Cancel / Confirm pair, laid out in onEnter() and hit-tested in loop(). Inert
  // where the physical button-hint strip is drawn; on touch boards (the X4 Pro wires no front
  // buttons at all) it is the only way to answer. Both outlined; a tap fills the one it hits.
  TouchActionBar touchBar;

  void finishWith(bool cancelled);

  std::vector<std::string> headingLines;
  std::vector<std::string> bodyLines;
  int startY = 0;
  int lineHeight = 0;
  bool requireChoice = false;  // Back does not answer: one of the two buttons must be picked

 public:
  ConfirmationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& heading,
                       const std::string& body, const std::string& cancelLabel = "",
                       const std::string& confirmLabel = "", bool requireChoice = false);

  void onEnter() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  // A prompt is answered in a couple of seconds, so the entry scrub skips it and the
  // return to the screen behind it: two full-panel flashes for a frame nobody looks at twice.
  bool isTransientScreen() const override { return true; }
};