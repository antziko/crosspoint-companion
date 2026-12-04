#pragma once

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <I18n.h>

#include <string>

#include "fontIds.h"

// A "Translation" band across the foot of a saved-translations book's cover
// (<book>.translations.md), which otherwise shows the book's own cover.
inline void drawTranslationBadge(const GfxRenderer& renderer, const std::string& bookPath, const int x, const int y,
                                 const int w, const int h) {
  if (w <= 0 || h <= 0 || !FsHelpers::isTranslationSidecar(bookPath)) return;
  const char* label = tr(STR_TRANSLATION_BADGE);
  const int bandH = std::min(h, renderer.getLineHeight(SMALL_FONT_ID) + 8);
  const int bandY = y + h - bandH;
  renderer.fillRect(x, bandY, w, bandH, true);
  const std::string text = renderer.truncatedText(SMALL_FONT_ID, label, std::max(1, w - 6));
  const int textW = renderer.getTextWidth(SMALL_FONT_ID, text.c_str());
  renderer.drawText(SMALL_FONT_ID, x + (w - textW) / 2, bandY + (bandH - renderer.getLineHeight(SMALL_FONT_ID)) / 2,
                    text.c_str(), false);
}
