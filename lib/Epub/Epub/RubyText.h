#pragma once

#include <GfxRenderer.h>

#include "RubySize.h"

// companion: shim for matcha's RubyText.h. Matcha draws ruby other than half size through a scaled
// glyph path this tree lacks (GfxRenderer::faceScaleFor / sized vector faces). Here ruby of every
// size is the SUP reduction, drawn at the renderer's ruby scale inside a SupScaleScope. Keep
// matcha's names so its engine files compile.
namespace ruby {

// Whether ruby is drawn with the SUP style: at every size.
inline bool drawsWithSup(const GfxRenderer& /*renderer*/, const int /*fontId*/, const uint16_t /*scale*/) {
  return true;
}

}  // namespace ruby
