#include "TouchDiag.h"

#include <HalGPIO.h>
#include <SdDebugLog.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "MappedInputManager.h"

namespace TouchDiag {
namespace {
constexpr unsigned long kGapLogMs = 100;
constexpr unsigned long kStepLogMs = 40;

TaskHandle_t mainTask = nullptr;
unsigned long lastFrameMs = 0;
// "name:ms " for the slow steps since the last frame.
char steps[160] = "";
size_t stepsLen = 0;

bool down = false;
unsigned long downMs = 0;
float downX = 0, downY = 0, lastX = 0, lastY = 0;
unsigned frames = 0;
unsigned long maxGapInContact = 0;
}  // namespace

void slowStep(const char* name, const unsigned long ms) {
  if (ms < kStepLogMs || !gpio.hasTouch()) return;
  if (mainTask && xTaskGetCurrentTaskHandle() != mainTask) return;
  const int n = snprintf(steps + stepsLen, sizeof(steps) - stepsLen, "%s:%lu ", name, ms);
  if (n > 0) stepsLen = std::min(sizeof(steps) - 1, stepsLen + static_cast<size_t>(n));
}

void pageTurn(const bool next) {
  if (!gpio.hasTouch()) return;
  SdDebugLog::log("TDG", "turn %s t=%lu", next ? "next" : "prev", millis());
}

void frame(const MappedInputManager& input, const char* activityName) {
  if (!gpio.hasTouch()) return;
  if (!mainTask) mainTask = xTaskGetCurrentTaskHandle();
  const unsigned long now = millis();
  const unsigned long gap = lastFrameMs ? now - lastFrameMs : 0;
  lastFrameMs = now;
  if (gap >= kGapLogMs) {
    SdDebugLog::log("TDG", "gap=%lu t=%lu act=%s touch=%d steps=%s", gap, now, activityName ? activityName : "-",
                    down ? 1 : 0, stepsLen ? steps : "-");
  }
  stepsLen = 0;
  steps[0] = '\0';

  float x = 0, y = 0;
  if (gpio.wasTouchDown(x, y)) {
    down = true;
    downMs = now;
    downX = lastX = x;
    downY = lastY = y;
    frames = 0;
    maxGapInContact = 0;
  }
  if (down) {
    frames++;
    if (gap > maxGapInContact && now != downMs) maxGapInContact = gap;
    float hx = 0, hy = 0;
    if (gpio.isTouchHeldAt(hx, hy)) {
      lastX = hx;
      lastY = hy;
    }
  }
  if (gpio.wasTouchReleased()) {
    float tx = 0, ty = 0;
    const bool tap = gpio.wasTouchTap(tx, ty);
    const auto swipe = input.wasSwipe();
    static constexpr const char* kDir[] = {"none", "L", "R", "U", "D"};
    const auto dirIndex = static_cast<unsigned>(swipe);
    SdDebugLog::log("TDG",
                    "up t=%lu seen=%lums held=%lums frames=%u maxGap=%lu from=(%d,%d) travel=(%d,%d) swipe=%s tap=%d "
                    "menuUp=%d home=%d",
                    now, down ? now - downMs : 0, gpio.lastTouchHeldMs(), frames, maxGapInContact,
                    static_cast<int>(downX * 1000), static_cast<int>(downY * 1000),
                    static_cast<int>((lastX - downX) * 1000), static_cast<int>((lastY - downY) * 1000),
                    dirIndex < std::size(kDir) ? kDir[dirIndex] : "?", tap ? 1 : 0, input.wasReaderMenuSwipeUp() ? 1 : 0,
                    input.wasHomeGesture() ? 1 : 0);
    down = false;
  }
}

}  // namespace TouchDiag
