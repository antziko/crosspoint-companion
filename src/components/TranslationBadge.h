#pragma once

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <KOReaderDocumentId.h>

#include <array>
#include <cstdint>
#include <string>

#include "GrayCovers.h"
#include "fontIds.h"

// An EPUB with no optimised-copy tag ("(x)", "(X3)", "(X4)") in its file name and at least
// kUnoptimizedMinBytes on SD: smaller books rarely need the optimiser. The size costs a file open,
// so answers are kept per path hash in a small ring (Home and Library redraw the same covers).
inline bool isUnoptimizedBook(const std::string& bookPath) {
  constexpr uint32_t kUnoptimizedMinBytes = 1024u * 1024u;
  const size_t slash = bookPath.rfind('/');
  const std::string name = slash == std::string::npos ? bookPath : bookPath.substr(slash + 1);
  if (!FsHelpers::hasEpubExtension(name) || KOReaderDocumentId::stripDeviceTag(name) != name) return false;

  uint32_t hash = 2166136261u;  // FNV-1a
  for (const char c : bookPath) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
  struct Entry {
    uint32_t hash;
    bool large;
  };
  static std::array<Entry, 12> cache{};
  static uint8_t next = 0;
  for (const auto& e : cache) {
    if (e.hash == hash && hash != 0) return e.large;
  }
  bool large = false;
  HalFile file;
  if (Storage.openFileForRead("COVER", bookPath, file)) large = file.fileSize64() >= kUnoptimizedMinBytes;
  cache[next] = Entry{hash, large};
  next = static_cast<uint8_t>((next + 1) % cache.size());
  return large;
}

// A folded corner (dog-ear) at the top right of an unoptimised book's cover: the corner beyond
// the fold is page white, the flap black with a white crease, so it reads on dark and light covers.
inline void drawUnoptimizedCorner(const GfxRenderer& renderer, const std::string& bookPath, const int x, const int y,
                                  const int w, const int h) {
  if (w <= 0 || h <= 0 || !isUnoptimizedBook(bookPath)) return;
  const int s = std::clamp(std::min(w, h) / 6, 12, 28);
  const int left = x + w - s;
  for (int r = 0; r < s; ++r) {
    // Row r: flap [0, r), crease [r, r+2), cut corner (r+2, s).
    if (r > 0) renderer.fillRect(left, y + r, r, 1, true);
    renderer.fillRect(left + r, y + r, s - r, 1, false);
  }
  renderer.drawLine(left, y, x + w - 1, y + s - 1, true);  // the cut edge, so white covers still show it
}

// A "Translation" band across the foot of a saved-translations book's cover
// (<book>.translations.md), which otherwise shows the book's own cover. White with a black frame
// and bold black text: a black band vanished into the dark covers most books have.
inline void drawTranslationBadge(const GfxRenderer& renderer, const std::string& bookPath, const int x, const int y,
                                 const int w, const int h) {
  GrayCovers::noteBadge(bookPath, x, y, w, h);  // the gray cover pass repaints over the cover
  drawUnoptimizedCorner(renderer, bookPath, x, y, w, h);
  if (w <= 0 || h <= 0 || !FsHelpers::isTranslationSidecar(bookPath)) return;
  constexpr int kFrame = 3;
  const char* label = tr(STR_TRANSLATION_BADGE);
  const int lineH = renderer.getLineHeight(SMALL_FONT_ID);
  const int bandH = std::min(h, lineH + 12 + kFrame * 2);
  const int bandY = y + h - bandH;
  renderer.fillRect(x, bandY, w, bandH, true);
  renderer.fillRect(x + kFrame, bandY + kFrame, w - kFrame * 2, bandH - kFrame * 2, false);
  const std::string text =
      renderer.truncatedText(SMALL_FONT_ID, label, std::max(1, w - kFrame * 2 - 6), EpdFontFamily::BOLD);
  const int textW = renderer.getTextWidth(SMALL_FONT_ID, text.c_str(), EpdFontFamily::BOLD);
  renderer.drawText(SMALL_FONT_ID, x + (w - textW) / 2, bandY + (bandH - lineH) / 2, text.c_str(), true,
                    EpdFontFamily::BOLD);
}
