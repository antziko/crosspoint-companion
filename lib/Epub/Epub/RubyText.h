#pragma once

#include <GfxRenderer.h>

#include "RubySize.h"

// companion: shim for matcha's RubyText.h. Matcha draws ruby other than half size through a scaled
// glyph path this tree lacks (GfxRenderer::faceScaleFor / sized vector faces), so only the half-size
// SUP draw exists here, exactly as before ruby sizes. Keep matcha's names so its engine files compile.
namespace ruby {

// Whether ruby is drawn with the SUP style (the 2x2 reduction): at half size, always.
inline bool drawsWithSup(const GfxRenderer& /*renderer*/, const int /*fontId*/, const uint16_t scale) {
  return scale == HALF;
}

}  // namespace ruby
