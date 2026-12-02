#pragma once

#include <GfxRenderer.h>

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
  renderer.displayWindowRegion(x, y, w, h);
}
