#pragma once

#include <GfxRenderer.h>

#include "activities/Activity.h"
#include "components/themes/BaseTheme.h"
#include "util/ButtonNavigator.h"
#include "util/ScreenCalibration.h"

// Settings > Display > Screen Calibration: moves the straight-edge clearances and the
// rounded-corner radius the board profile carries, with a live outline on the panel edge.
// Adapted from CrossInk's screen calibration (Julia Nguyen).
class ScreenCalibrationActivity final : public Activity {
 public:
  ScreenCalibrationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("ScreenCalibration", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Top, Right, Bottom, Left, Corners; then Reset, Save, Cancel.
  static constexpr int CONTROL_COUNT = 6;
  static constexpr int ROW_TOP_CORNERS = 4;  // this row and the next are corner radii
  static constexpr int ROW_RESET = CONTROL_COUNT;
  static constexpr int ROW_SAVE = CONTROL_COUNT + 1;
  static constexpr int ROW_CANCEL = CONTROL_COUNT + 2;
  static constexpr int ROW_COUNT = CONTROL_COUNT + 3;

  ButtonNavigator navigator;
  screencal::Values draft;
  GfxRenderer::Orientation previousOrientation = GfxRenderer::Orientation::Portrait;
  int selected = 0;
  bool editing = false;
  bool saveFailed = false;

  // Touch targets from the last render (render task writes, loop reads under RenderLock).
  Rect rowRects[ROW_COUNT];
  Rect minusRects[CONTROL_COUNT];
  Rect plusRects[CONTROL_COUNT];
  bool rectsReady = false;

  uint8_t& field(int row);
  void activate();
  void navigate(int delta);
  void step(int row, int delta);
  bool handleTap(int x, int y);
  void drawPreview() const;
};
