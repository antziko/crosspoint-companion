#pragma once

#include <Epub/blocks/TextBlock.h>
#include <Epub/blocks/WordFont.h>
#include <GfxRenderer.h>

#include "PageTokenScan.h"

namespace PageTokens {

// A laid-out line's inter-word gap: the first two words' x distance minus the first word's width.
// A justified line stretches it, so no global space width fits. When the second word continues the
// first (attached punctuation) the layout adds no gap and the distance is only kerning (1-3 px), so
// anything up to half a space falls back to `spaceWidth`. An undersized gap would widen every box
// on the line past its word.
inline int16_t lineGapWidth(const GfxRenderer& renderer, const TextBlock& block, const int lineFontId,
                            const int sectionFontId, const int16_t spaceWidth, const int8_t tracking) {
  if (block.wordCount() < 2 || block.wordTextLen(0) == 0) return spaceWidth;
  const int16_t firstWidth =
      measureAdvance(renderer, WordFont::resolve(lineFontId, sectionFontId, block.wordSize(0)), block.wordText(0),
                     block.wordStyle(0), tracking);
  const int16_t derived = static_cast<int16_t>(block.wordXpos(1) - block.wordXpos(0) - firstWidth);
  return derived > spaceWidth / 2 ? derived : spaceWidth;
}

}  // namespace PageTokens
