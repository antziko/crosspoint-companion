#pragma once

#include <GfxRenderer.h>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"

// Shows that a tap on an on-screen button landed: inverts the button's rect and refreshes just
// that window before the caller acts. The action that follows (a repaint, a new screen) redraws
// the area, so nothing has to be put back. Inverting rather than filling keeps the label legible
// and works the same in night mode. Called from loop(), so it takes the render lock: the render
// task may be painting the same framebuffer.
inline void flashTap(const GfxRenderer& renderer, const int x, const int y, const int w, const int h) {
  if (w <= 0 || h <= 0) return;
  RenderLock lock;
  renderer.invertRect(x, y, w, h);
  renderer.displayFastWindow(x, y, w, h);  // as TouchActionBar::paint: no raw window drive
}

// The standard touch behaviour of an on-screen button: drawn pressed while a finger rests on
// it, acted on when the finger lifts there, released without acting when it slides off or the
// contact becomes a swipe. A tap too quick to register a press is acted on without a fill: the
// action's own repaint answers it (Result::shownPressed is false then). A fill is a full panel
// refresh (~0.6 s on the EEGO), so it waits for a rest longer than a tap (median ~110 ms).
//
// The caller paints: poll() only says what changed. Call it every loop() frame the buttons are
// on screen, so a release is seen. reset() when a repaint has drawn every button released.
//
// With `holds`, a screen hold (the 0.5 s long-press) on the pressed button is reported as Held,
// and the lift that follows reports nothing. Poll before the screen's own wasScreenLongPress:
// a hold taken here is not reported there.
class ButtonPress {
 public:
  enum class Event : uint8_t { None, Pressed, Released, Tapped, Held };
  struct Result {
    Event event = Event::None;
    int index = -1;             // the button pressed, released or tapped
    int previous = -1;          // Pressed/Tapped: the button that was shown pressed before, if another
    bool shownPressed = false;  // Tapped: the button is already drawn pressed
  };
  // The button at a logical point, or -1.
  using HitFn = int (*)(const void* ctx, int x, int y);

  Result poll(const MappedInputManager& input, const HitFn hit, const void* ctx, const bool holds = false) {
    Result r;
    int x = 0;
    int y = 0;
    // Asked only while a button is down, so a hold elsewhere still reaches the screen.
    if (holds && pressed_ >= 0 && input.peekScreenLongPress(x, y) && hit(ctx, x, y) == pressed_) {
      input.takeScreenLongPress();
      r.event = Event::Held;
      r.index = pressed_;
      pressed_ = -1;
      return r;
    }
    if (input.wasScreenTouchDownFor(x, y, kFillDelayMs)) {
      const int i = hit(ctx, x, y);
      if (i >= 0) {
        if (i == pressed_) return r;  // Down repeats every held frame
        r.event = Event::Pressed;
        r.index = i;
        r.previous = pressed_;
        pressed_ = i;
        return r;
      }
    } else if (input.wasScreenTapped(x, y)) {
      const int i = hit(ctx, x, y);
      if (i >= 0) {
        r.event = Event::Tapped;
        r.index = i;
        r.shownPressed = i == pressed_;
        r.previous = i == pressed_ ? -1 : pressed_;
        pressed_ = -1;
        return r;
      }
    }
    if (pressed_ >= 0) {
      r.event = Event::Released;
      r.index = pressed_;
      pressed_ = -1;
    }
    return r;
  }

  int pressed() const { return pressed_; }
  void reset() { pressed_ = -1; }

 private:
  static constexpr unsigned long kFillDelayMs = 220;
  int pressed_ = -1;
};

// A row of `count` equal buttons across [x, x + w), `gap` px between them, for ButtonPress. A
// touch in a gap belongs to neither button.
struct ButtonRow {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
  int count = 0;
  int gap = 0;

  static int hit(const void* self, const int px, const int py) {
    const auto* row = static_cast<const ButtonRow*>(self);
    if (row->count <= 0 || py < row->y || py >= row->y + row->h || px < row->x) return -1;
    const int step = row->w / row->count;
    if (step <= 0) return -1;
    const int i = (px - row->x) / step;
    if (i >= row->count || (px - row->x) % step >= step - row->gap) return -1;
    return i;
  }
};
