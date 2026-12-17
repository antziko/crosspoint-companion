#pragma once

#include <GfxRenderer.h>

// Draws in another orientation for a scope (-1 = leave it); hold the RenderLock.
class OrientationScope {
 public:
  OrientationScope(GfxRenderer& renderer, const int orientation)
      : renderer(renderer), saved(renderer.getOrientation()), active(orientation >= 0) {
    if (active) renderer.setOrientation(static_cast<GfxRenderer::Orientation>(orientation));
  }
  ~OrientationScope() {
    if (active) renderer.setOrientation(saved);
  }
  OrientationScope(const OrientationScope&) = delete;
  OrientationScope& operator=(const OrientationScope&) = delete;

 private:
  GfxRenderer& renderer;
  GfxRenderer::Orientation saved;
  bool active;
};
