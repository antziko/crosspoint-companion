#pragma once

#include <HalDisplay.h>

#include <string>

class GfxRenderer;

// Gray covers on Home and Library (X4 Pro, EEGO A4, setting on). Those screens draw their frame in
// black and white as usual; each cover draw from a 2-bit thumbnail is noted here, and present()
// then shows that frame with the covers repainted in the panel's 4-gray image waveform. Any B/W
// paint after a gray pass turns the covers back to B/W, so every frame of these screens goes
// through present(): an unchanged frame is skipped, a changed one gets its own gray pass.
namespace GrayCovers {

// Setting on, a board that paints Home in gray, and the panel's gray mode available.
bool active(const GfxRenderer& renderer);

// Point thumbnail paths and generation at gray or 1-bit thumbnails. Home and Library call it on
// entry, before any thumbnail is looked up.
void syncThumbMode(const GfxRenderer& renderer);

// A new frame: the next note replaces the previous frame's covers.
void beginFrame();
// This frame put the previous frame's covers back unchanged (Home's cover snapshot, the
// Library's selection step), so they are grayed again where they were.
void keepCovers();

// A cover drawn with GfxRenderer::drawBitmap(bitmap, x, y, w, h, cropX, cropY) from thumbPath.
void noteBitmap(const std::string& thumbPath, int x, int y, int w, int h, float cropX, float cropY);
// A badge drawn over a cover (drawTranslationBadge), repainted after the covers.
void noteBadge(const std::string& bookPath, int x, int y, int w, int h);

// Display the framebuffer with this frame's covers in gray. False when there is nothing to
// gray or the pass cannot run: the caller then displays the frame as it normally would.
bool present(GfxRenderer& renderer, HalDisplay::RefreshMode fallback);

}  // namespace GrayCovers
