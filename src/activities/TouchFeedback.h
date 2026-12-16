#pragma once

#include <GfxRenderer.h>

#include "RenderLock.h"
#include "components/UITheme.h"

// Touch acknowledgment for list rows: invert the row the finger landed on (white text on
// black, like the selection bar) and push just that row to the panel, so a tap is answered
// before whatever it opens appears. Inverting keeps the row's text and icon readable, where a
// fill would wipe them; a light gray wash was too faint to see on the E-ink panels. The push is one FAST
// paint (windowed only where the panel's window drive is proven, see displayFastWindow).
//
// The inversion is deliberately never restored: a row that navigates is painted over by the new
// screen, and a row that stays put is redrawn by that screen's own next repaint. Restoring
// it would cost a second refresh for no information.
//
// Called from the loop task, so it takes the render lock. That lock is NOT recursive --
// never call this from render() or from inside a RenderLock scope.
inline void flashTouchedRow(const GfxRenderer& renderer, const Rect& row) {
  if (row.width <= 0 || row.height <= 0) return;
  RenderLock lock;
  renderer.invertRect(row.x, row.y, row.width, row.height);
  renderer.displayWindowRegion(row.x, row.y, row.width, row.height);
}
