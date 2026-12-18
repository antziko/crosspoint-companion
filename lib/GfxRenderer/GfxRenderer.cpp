#include "GfxRenderer.h"

#include <BidiUtils.h>
#include <BoardConfig.h>
#include <BuildScratch.h>
#include <FontDecompressor.h>
#include <HalGPIO.h>
#include <ImageOpsConfig.h>
#include <InkExtent.h>
#include <Logging.h>
#include <Memory.h>
#include <SdCardFont.h>
#include <SdDebugLog.h>
#include <TtfEpdFont.h>
#include <Utf8.h>

#include <algorithm>
#include <cstring>

#include "../Memory/Memory.h"
#include "BitmapHelpers.h"
#include "FontCacheManager.h"
#include "GlyphBitmap.h"
#if CROSSPOINT_ACCELERATED_IMAGES
#include "ImagePackedWriter.h"
#endif

namespace {
// Letter tracking applies only between two visible glyphs: never before the first, and
// never across a space, where word spacing is the control that applies instead.
constexpr int trackingBetween(const uint32_t leftCp, const uint32_t rightCp, const int8_t tracking) {
  const auto isSpace = [](const uint32_t cp) { return cp == ' ' || cp == 0xA0 || cp == 0x3000; };
  return leftCp == 0 || isSpace(leftCp) || isSpace(rightCp) ? 0 : tracking;
}

// Short names for the promoted-refresh trace below. Kept local: the SD log is the only
// consumer, and a panel mode has no other reason to be printable.
const char* refreshModeName(const HalDisplay::RefreshMode mode) {
  switch (mode) {
    case HalDisplay::FULL_REFRESH:
      return "FULL";
    case HalDisplay::HALF_REFRESH:
      return "HALF";
    case HalDisplay::FAST_REFRESH:
      return "FAST";
    case HalDisplay::SCRUB_REFRESH:
      return "SCRUB";
  }
  return "?";
}

/**
 * Resolves the requested style to the best available style in the given SD card font.
 * Falls back gracefully when the font lacks the requested variant.
 */
uint8_t resolveSdCardStyle(const SdCardFont& font, const EpdFontFamily::Style style) {
  return font.resolveStyle(static_cast<uint8_t>(style));
}

uint16_t getSdCardSpaceAdvance(SdCardFont& font, const EpdFontFamily::Style style) {
  const uint8_t resolvedStyle = resolveSdCardStyle(font, style);
  const uint16_t advance = font.getAdvance(' ', resolvedStyle);
  if (advance != 0) return advance;

  // Zero means uncached (full table, style not prewarmed, or failed
  // preparation): read the glyph, as the per-codepoint slow path does.
  const EpdFont* epdFont = font.getEpdFont(resolvedStyle);
  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = epdFont ? epdFont->getGlyph(' ', glyphScratch) : nullptr;
  return glyph ? glyph->advanceX : 0;
}
}  // namespace

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, BidiUtils::BidiBaseDir baseDir);

// Appends the shaped visual form of every RTL token in `text` to `shapedOut`.
// getTextAdvanceX() measures the bidi-reordered, Arabic-shaped codepoint stream,
// so the SD advance table must be warmed with the presentation forms as well as
// the logical codepoints — otherwise every RTL word measurement misses the fast
// path and falls through to onGlyphMiss(), which opens the .cpfont and reads
// glyph metadata + bitmap into the 8-slot overflow ring, once per glyph.
// Tokens without RTL lead bytes (0xD6-0xDB) are skipped with a byte scan, so
// pure-LTR text pays almost nothing.
void appendShapedRtlTokens(const char* text, std::string& shapedOut) {
  const auto isBreak = [](const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; };
  std::string token;
  std::string visual;
  const char* p = text;
  while (*p) {
    while (*p && isBreak(*p)) ++p;
    const char* start = p;
    bool hasRtlBytes = false;
    while (*p && !isBreak(*p)) {
      const auto b = static_cast<unsigned char>(*p);
      hasRtlBytes = hasRtlBytes || (b >= 0xD6 && b <= 0xDB);
      ++p;
    }
    if (!hasRtlBytes) continue;
    token.assign(start, p - start);
    if (BidiUtils::applyBidiVisual(token.c_str(), visual, static_cast<int>(BidiUtils::BidiBaseDir::AUTO))) {
      shapedOut += visual;
    }
  }
}
}  // namespace

const uint8_t* GfxRenderer::getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph,
                                           uint32_t glyphIndex) const {
  // Vector (TTF) fonts: the glyph bitmap lives in the font's own cache, keyed by the EpdGlyph
  // the miss handler returned. Checked first so it never reaches the SdCardFont overflow cast
  // below. nullptr = zero-width glyph (e.g. space).
  if (fontData->vectorBitmapHandler != nullptr) {
    return fontData->vectorBitmapHandler(fontData->glyphMissCtx, glyph);
  }
  if (fontData->groups != nullptr) {
    auto* fd = fontCacheManager_ ? fontCacheManager_->getDecompressor() : nullptr;
    if (!fd) {
      LOG_ERR("GFX", "Compressed font but no FontDecompressor set");
      return nullptr;
    }
    if (glyphIndex >= GLYPH_INDEX_SOLID) {
      if (fontData->builtinGlyphs) {
        LOG_ERR("GFX", "Glyph bitmap requested without a glyph number");
        return nullptr;
      }
      glyphIndex = static_cast<uint32_t>(glyph - fontData->glyph);
    }
    // For page-buffer hits the pointer is stable for the page lifetime.
    // For hot-group hits it is valid only until the next getBitmap() call — callers
    // must consume it (draw the glyph) before requesting another bitmap.
    return fd->getBitmap(fontData, glyph, glyphIndex);
  }
  // For SD card fonts, check if the glyph was loaded on demand into the overflow
  // buffer.  getOverflowBitmap() returns:
  //   - bitmap pointer for overflow glyphs with bitmap data
  //   - nullptr for overflow glyphs without bitmap data (e.g. space: width=0, height=0)
  //   - nullptr for non-overflow glyphs (normal prewarmed path)
  // We distinguish overflow-with-no-bitmap from non-overflow by checking isOverflowGlyph().
  if (fontData->glyphMissCtx) {
    auto* sdFont = SdCardFont::fromMissCtx(fontData->glyphMissCtx);
    if (sdFont->isOverflowGlyph(glyph)) {
      return sdFont->getOverflowBitmap(glyph);  // may be nullptr for zero-width glyphs
    }
  }
  return &fontData->bitmap[glyph->dataOffset];
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    std::string shaped;
    appendShapedRtlTokens(utf8Text, shaped);
    int missed = it->second->buildAdvanceTable(utf8Text, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

void GfxRenderer::ensureSdCardFontReady(const int fontId, const char* const* segments, const size_t* segmentLens,
                                        const size_t segmentCount, const bool includeSpace, const bool includeHyphen,
                                        const uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it == sdCardFonts_.end()) return;
  // Augment the persistent advance-only table for layout measurement. The table survives
  // across paragraphs/sections (capped per font), so repeated indexing of the same SD font
  // amortizes glyph-metric SD reads.
  std::string shaped;
  for (size_t seg = 0; seg < segmentCount; seg++) {
    const char* p = segments[seg];
    const char* const end = p + segmentLens[seg];
    while (p < end) {
      appendShapedRtlTokens(p, shaped);
      p += strlen(p) + 1;
    }
  }
  const int missed =
      it->second->buildAdvanceTablePacked(segments, segmentLens, segmentCount, includeSpace, includeHyphen, styleMask,
                                          shaped.empty() ? nullptr : shaped.c_str());
  if (missed > 0) {
    LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
  }
}

void GfxRenderer::ensureSdCardFontReady(int fontId, const std::deque<std::string>& words, bool includeHyphen,
                                        uint8_t styleMask) const {
  auto it = sdCardFonts_.find(fontId);
  if (it != sdCardFonts_.end()) {
    // Augment the persistent advance-only table for layout measurement.
    // The table survives across paragraphs/sections (capped per font), so
    // repeated indexing of the same SD font amortizes glyph-metric SD reads.
    std::string shaped;
    for (const auto& w : words) {
      appendShapedRtlTokens(w.c_str(), shaped);
    }
    int missed =
        it->second->buildAdvanceTable(words, includeHyphen, styleMask, shaped.empty() ? nullptr : shaped.c_str());
    if (missed > 0) {
      LOG_DBG("GFX", "ensureSdCardFontReady: %d glyph(s) not found", missed);
    }
  }
}

void GfxRenderer::begin() {
  frameBuffer = display.getFrameBuffer();
  if (!frameBuffer) {
    LOG_ERR("GFX", "!! No framebuffer");
    assert(false);
  }
  panelWidth = display.getDisplayWidth();
  panelHeight = display.getDisplayHeight();
  panelWidthBytes = display.getDisplayWidthBytes();
  frameBufferSize = display.getBufferSize();
  bwBufferChunks.assign((frameBufferSize + BW_BUFFER_CHUNK_SIZE - 1) / BW_BUFFER_CHUNK_SIZE, nullptr);
}

void GfxRenderer::releaseFrameBufferForBuild() {
  // Lend the framebuffer's bytes IN PLACE: the allocation is never freed, so
  // it cannot move and repeated loans cannot fragment the heap (the previous
  // free+realloc model measurably decayed the max contiguous block over a
  // session). The bytes are deposited in the build-scratch registry so
  // memory-hungry build phases (e.g. InflateStream's tinfl state + window)
  // can claim them instead of allocating.
  uint32_t size = 0;
  uint8_t* scratch = display.lendFrameBufferStorage(&size);
  frameBuffer = nullptr;
  frameBufferLoans++;
  if (scratch) {
    buildscratch::lend(scratch, size);
  }
}

bool GfxRenderer::restoreFrameBufferAfterBuild() {
  buildscratch::reclaim();
  display.returnFrameBufferStorage();  // cannot fail: the allocation was never freed
  frameBuffer = display.getFrameBuffer();
  return frameBuffer != nullptr;
}

GfxRenderer::FrameBufferLoan::FrameBufferLoan(GfxRenderer& renderer) : renderer_(renderer) {
  // Nesting guard: if the framebuffer is already lent out (an outer loan),
  // stay inert so this end() cannot return storage the outer loan still owns.
  if (!renderer_.hasFrameBuffer()) return;
  renderer_.releaseFrameBufferForBuild();
  active_ = true;
}

void GfxRenderer::FrameBufferLoan::end() {
  if (!active_) return;
  active_ = false;
  if (!renderer_.restoreFrameBufferAfterBuild()) {
    // Only reachable if the framebuffer never existed, which begin() already
    // asserts against; kept as a backstop since running blind helps nobody.
    LOG_ERR("GFX", "Framebuffer restore failed - restarting");
    ESP.restart();
  }
}

bool GfxRenderer::isFontCacheScanning() const { return fontCacheManager_ && fontCacheManager_->isScanning(); }

bool GfxRenderer::drawsSyntheticSolid(const int fontId, const uint32_t cp, const EpdFontFamily::Style style) const {
  if (!syntheticGlyph::isSolid(cp)) return false;
  const auto it = fontMap.find(fontId);
  if (it == fontMap.end()) return false;
  EpdGlyph scratch;
  uint32_t index = GLYPH_INDEX_NONE;
  return it->second.getGlyphMetrics(cp, scratch, style, &index) && index == GLYPH_INDEX_SOLID;
}

void GfxRenderer::insertFont(const int fontId, EpdFontFamily font) {
  auto result = fontMap.insert({fontId, font});
  if (!result.second) {
    LOG_ERR("GFX", "Font ID %d already registered, ignoring duplicate", fontId);
  }
}

int GfxRenderer::resolveTextFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') return fontId;
  const int resolved = resolveFallbackMapFontId(fontId, text, style);
  if (resolved != fontId || uiBuiltinFallback_.empty()) return resolved;
  return resolveUiBuiltinFontId(fontId, text, style);
}

int GfxRenderer::resolveUiBuiltinFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  const auto it = uiBuiltinFallback_.find(fontId);
  if (it == uiBuiltinFallback_.end()) return fontId;
  const auto fontIt = fontMap.find(fontId);
  const auto builtinIt = fontMap.find(it->second);
  if (fontIt == fontMap.end() || builtinIt == fontMap.end()) return fontId;
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    if (cp < 0x80) continue;  // the SD face was checked for printable ASCII when it was bound
    if (!fontIt->second.hasCodepoint(cp, style) && builtinIt->second.hasCodepoint(cp, style)) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        LOG_INF("GFX", "UI font lacks U+%04lX; string drawn in built-in", static_cast<unsigned long>(cp));
      }
      return it->second;
    }
  }
  return fontId;
}

int GfxRenderer::resolveFallbackMapFontId(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (fallbackFontMap_.empty()) {
    return fontId;
  }
  const auto fbIt = fallbackFontMap_.find(fontId);
  if (fbIt == fallbackFontMap_.end()) {
    return fontId;  // no fallback registered for this font
  }
  const int fallbackFontId = fbIt->second;
  const auto fontIt = fontMap.find(fontId);
  const auto fallbackIt = fontMap.find(fallbackFontId);
  if (fontIt == fontMap.end() || fallbackIt == fontMap.end()) {
    return fontId;  // unknown primary or fallback not loaded — let the caller handle it
  }
  const EpdFontFamily& primary = fontIt->second;
  const EpdFontFamily& fallback = fallbackIt->second;
  const char* cursor = text;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&cursor)))) {
    // Only redirect for CJK the primary font cannot draw but the fallback can.
    // Latin/symbol strings the built-in UI fonts already cover are left
    // untouched, and a partial-coverage fallback (e.g. kana-only) is not worth
    // dragging the whole string into for glyphs it would also miss.
    if (utf8IsCjkCodepoint(cp) && !primary.hasCodepoint(cp, style) && fallback.hasCodepoint(cp, style)) {
      return fallbackFontId;
    }
  }
  return fontId;
}

// Batch-load `text`'s glyphs into an SD-card font's resident mini tables before a
// per-glyph measure/draw loop runs. Only worth calling when resolveTextFontId
// redirected the string: UI screens draw those CJK strings with no PrewarmScope
// and no advance table, so every codepoint would otherwise fault through
// SdCardFont::onGlyphMiss -- a .cpfont open + 2 seeks + 2 reads apiece, per
// redraw (#2725/#3026). One prewarm costs a single file open; a repeat measure
// or draw of the same string is then a RAM-only subset check (see
// prewarmStyle's resident-hit early-out). No-op for built-in fonts.
void GfxRenderer::prewarmFallbackText(const int fontId, const TextGetter getter, const void* ctx,
                                      const uint32_t textCount, const EpdFontFamily::Style style) const {
  if (getter == nullptr || textCount == 0) {
    return;
  }
  // Resolve the fallback id from the first string that actually redirects; a screen with no
  // CJK strings resolves nothing and this whole call is a no-op.
  int fallbackFontId = fontId;
  for (uint32_t i = 0; i < textCount && fallbackFontId == fontId; i++) {
    const char* text = getter(ctx, i);
    if (text == nullptr || *text == '\0') continue;
    fallbackFontId = resolveTextFontId(fontId, text, style);
  }
  if (fallbackFontId == fontId) {
    return;
  }
  const auto sdIt = sdCardFonts_.find(fallbackFontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  // Append one virtual index for U+2026: truncation measures every long row as "label...",
  // so an ellipsis missing from the batch forces a union rebuild on the first repaint.
  struct WrapCtx {
    TextGetter getter;
    const void* ctx;
    uint32_t count;
  } wrap{getter, ctx, textCount};
  const auto withEllipsis = [](const void* wc, uint32_t i) -> const char* {
    const auto* w = static_cast<const WrapCtx*>(wc);
    return i < w->count ? w->getter(w->ctx, i) : "\xe2\x80\xa6";
  };
  // loadKernLig=false: see ensureSdGlyphsResident below.
  sdIt->second->prewarm(withEllipsis, &wrap, textCount + 1, styleMask, /*metadataOnly=*/false,
                        /*loadKernLig=*/false);
}

void GfxRenderer::prewarmFallbackText(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') {
    return;
  }
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, false);
  }
}

void GfxRenderer::ensureSdGlyphsResident(const int fontId, const char* text, const EpdFontFamily::Style style,
                                         const bool metadataOnly) const {
  const auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt == sdCardFonts_.end()) {
    return;
  }
  // SUP/SUB bits don't select a distinct .cpfont style bitstream -- mask to the
  // base style. resolveStyleMask() inside prewarm folds absent styles.
  // loadKernLig=false: redirected fallback strings (CJK titles, filenames) have no useful
  // kern pairs, and the ~3KB class tables plus the per-rebuild mini matrix cost heap and SD
  // time exactly where these strings live -- heap-tight UI screens, where that size class is
  // also what strands a TLS record buffer. The reader's PrewarmScope path keeps kern; a
  // kern-wanting request that subset-hits a kern-free mini tops the matrix up in prewarmStyle
  // without re-reading any glyphs.
  const uint8_t styleMask = static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
  sdIt->second->prewarm(text, styleMask, metadataOnly, /*loadKernLig=*/false);
}

// Translate logical (x,y) coordinates to physical panel coordinates based on current orientation
// This should always be inlined for better performance
static inline void rotateCoordinates(const GfxRenderer::Orientation orientation, const int x, const int y, int* phyX,
                                     int* phyY, const uint16_t panelWidth, const uint16_t panelHeight) {
  switch (orientation) {
    case GfxRenderer::Portrait: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees clockwise
      *phyX = y;
      *phyY = panelHeight - 1 - x;
      break;
    }
    case GfxRenderer::LandscapeClockwise: {
      // Logical landscape (800x480) rotated 180 degrees (swap top/bottom and left/right)
      *phyX = panelWidth - 1 - x;
      *phyY = panelHeight - 1 - y;
      break;
    }
    case GfxRenderer::PortraitInverted: {
      // Logical portrait (480x800) → panel (800x480)
      // Rotation: 90 degrees counter-clockwise
      *phyX = panelWidth - 1 - y;
      *phyY = x;
      break;
    }
    case GfxRenderer::LandscapeCounterClockwise: {
      // Logical landscape (800x480) aligned with panel orientation
      *phyX = x;
      *phyY = y;
      break;
    }
  }
}

// Output of screenRectToAlignedMemRect: a rectangle in panel-memory
// coordinates whose x and width are guaranteed to be multiples of 8 (the
// SDK's EInkDisplay::displayWindow alignment requirement). `valid == false`
// means the input was empty or fully outside the panel.
struct AlignedMemRect {
  uint16_t x = 0;
  uint16_t y = 0;
  uint16_t w = 0;
  uint16_t h = 0;
  bool valid = false;
};

// Translate a screen-coordinate rectangle (the coordinate system used by
// fillRect / drawText / the rest of the renderer's public API) into a
// panel-memory rectangle suitable for direct framebuffer indexing and for the
// SDK's EInkDisplay::displayWindow API. Output x and width are snapped
// outward to multiples of 8 (left edge down, right edge up) and clamped to
// panel bounds.
//
// Approach: rotate the screen rectangle's two opposite corners into memory
// coordinates using rotateCoordinates(), take the bounding box of the
// rotated corners (which naturally swaps width/height in Portrait /
// PortraitInverted), then snap the x extent to byte boundaries.
//
// Precondition: panelWidth and panelHeight are multiples of 8 (true for the
// 800x480 panel). The alignment math relies on this so clamping cannot
// re-break alignment.
static AlignedMemRect screenRectToAlignedMemRect(GfxRenderer::Orientation orientation, int sx, int sy, int sw, int sh,
                                                 uint16_t panelWidth, uint16_t panelHeight) {
  AlignedMemRect out;
  if (sw <= 0 || sh <= 0) return out;

  int x0, y0, x1, y1;
  rotateCoordinates(orientation, sx, sy, &x0, &y0, panelWidth, panelHeight);
  rotateCoordinates(orientation, sx + sw - 1, sy + sh - 1, &x1, &y1, panelWidth, panelHeight);

  const int memXLo = std::min(x0, x1);
  const int memYLo = std::min(y0, y1);
  const int memXHi = std::max(x0, x1) + 1;  // exclusive upper bound
  const int memYHi = std::max(y0, y1) + 1;

  // Snap x outward to multiples of 8.
  int alignedXLo = memXLo & ~0x7;        // round down
  int alignedXHi = (memXHi + 7) & ~0x7;  // round up

  // Clamp to panel bounds. Panel dims are multiples of 8 so this preserves
  // alignment.
  if (alignedXLo < 0) alignedXLo = 0;
  if (alignedXHi > panelWidth) alignedXHi = panelWidth;
  int clampedYLo = memYLo;
  int clampedYHi = memYHi;
  if (clampedYLo < 0) clampedYLo = 0;
  if (clampedYHi > panelHeight) clampedYHi = panelHeight;

  if (alignedXHi <= alignedXLo || clampedYHi <= clampedYLo) return out;

  out.x = static_cast<uint16_t>(alignedXLo);
  out.y = static_cast<uint16_t>(clampedYLo);
  out.w = static_cast<uint16_t>(alignedXHi - alignedXLo);
  out.h = static_cast<uint16_t>(clampedYHi - clampedYLo);
  out.valid = true;
  return out;
}

enum class TextRotation { None, Rotated90CW, Rotated90CCW };

// Shared glyph rendering logic for normal and rotated text.
// Coordinate mapping and cursor advance direction are selected at compile time via the template parameter.
// v at an 8.8 scale, rounded down and up. At 128 these are v / 2 and (v + 1) / 2 exactly, the
// halving SUP/SUB used before ruby sizes existed.
static constexpr int supDown(const int v, const uint16_t scale) { return v * scale / 256; }
static constexpr int supUp(const int v, const uint16_t scale) { return (v * scale + 255) / 256; }
static_assert(supDown(-3, 128) == -3 / 2 && supUp(5, 128) == 3 && supUp(4, 128) == 2, "half size unchanged");

// Render a glyph downscaled to scale/256 (128 = half size). Used for SUP/SUB style bits (and so
// for ruby); the renderer's supScale() is the scale.
//
// The advance width is scaled the same way in drawText() so layout reserves exactly the right
// horizontal space for the scaled glyph.
// Rotation mirrors renderCharImpl's Rotated90CCW mapping applied to the SCALED destination grid, for
// vertical-text ruby whose annotation holds a rotated glyph (a chounpu or a bracket).
template <TextRotation Rotation = TextRotation::None>
static void renderCharScaled(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                             const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                             const bool pixelState, const EpdFontFamily::Style style) {
  const uint16_t scale = std::clamp<uint16_t>(renderer.supScale(), 32, 255);
  EpdGlyph scratch;
  uint32_t glyphIndex = GLYPH_INDEX_NONE;
  const EpdGlyph* glyph = fontFamily.getGlyphMetrics(cp, scratch, style, &glyphIndex);
  if (!glyph) return;

  const EpdFontData* fontData = fontFamily.getData(style);
  if (glyphIndex == GLYPH_INDEX_SOLID) {
    const int w = supUp(glyph->width, scale);
    const int h = supUp(glyph->height, scale);
    if constexpr (Rotation == TextRotation::Rotated90CCW) {
      renderer.fillRect(cursorX + supDown(glyph->top, scale) - h + 1, cursorY + supDown(glyph->left, scale), h, w,
                        pixelState);
    } else {
      renderer.fillRect(cursorX + supDown(glyph->left, scale), cursorY - supDown(glyph->top, scale), w, h, pixelState);
    }
    return;
  }
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, glyphIndex);
  if (!bitmap) return;

  const int srcW = glyph->width;
  const int srcH = glyph->height;
  const int dstW = supUp(srcW, scale);  // ceil so the last partial column isn't clipped
  const int dstH = supUp(srcH, scale);
  // Scale the glyph bearing by the same factor so the scaled glyph sits at the correct
  // pixel offset from the (already-shifted) cursor position.
  const int baseX = cursorX + supDown(glyph->left, scale);
  const int baseY = cursorY - supDown(glyph->top, scale);
  // dstX/dstY index the scaled glyph grid; map them to the screen for the requested rotation.
  const int outerBase = cursorX + supDown(glyph->top, scale);
  const int innerBase = cursorY + supDown(glyph->left, scale);
  const bool is2Bit = fontData->is2Bit;

  // Raw sample: 2-bit fonts 0 (white) .. 3 (black); 1-bit fonts 0 or 3.
  const auto sample = [&](const int pos) -> int {
    if (is2Bit) return (bitmap[pos >> 2] >> ((3 - (pos & 3)) * 2)) & 0x3;
    return ((bitmap[pos >> 3] >> (7 - (pos & 7))) & 1) ? 3 : 0;
  };
  // The source span [lo, hi) a destination index covers: at least one pixel, so a glyph scaled
  // above half still samples every row.
  const auto span = [scale](const int d, int* lo, int* hi) {
    *lo = d * 256 / scale;
    *hi = std::max(*lo + 1, (d + 1) * 256 / scale);
  };

  // Each destination pixel is the rounded mean of its source box, kept as a 2bpp level so the
  // gray passes anti-alias scaled text (furigana, footnote marks) like full-size text. Samples
  // past the glyph edge count as white, so at half size every box is 2x2 and a block summing to
  // 2 or more inks in the BW pass, as before sizes existed. A 1-bit font keeps a 1-bit row (it
  // draws in every pass, as full-size 1-bit glyphs do). glyph->width is uint8_t, so dstW <= 255.
  uint8_t row[64];
  for (int dstY = 0; dstY < dstH; dstY++) {
    memset(row, 0, is2Bit ? (dstW + 3) / 4 : (dstW + 7) / 8);
    int y0, y1;
    span(dstY, &y0, &y1);
    bool anyInk = false;
    for (int dstX = 0; dstX < dstW; dstX++) {
      int x0, x1;
      span(dstX, &x0, &x1);
      int sum = 0;
      for (int sy = y0; sy < y1 && sy < srcH; sy++) {
        for (int sx = x0; sx < x1 && sx < srcW; sx++) sum += sample(sy * srcW + sx);
      }
      const int count = (y1 - y0) * (x1 - x0);
      const int level = (2 * sum + count) / (2 * count);  // rounded mean of the box
      if (level == 0) continue;
      if (is2Bit) {
        row[dstX >> 2] |= static_cast<uint8_t>(level << (6 - (dstX & 3) * 2));
      } else {
        row[dstX >> 3] |= static_cast<uint8_t>(0x80u >> (dstX & 7));
      }
      anyInk = true;
    }
    if (!anyInk) continue;
    glyphBitmap::Frame frame;
    if constexpr (Rotation == TextRotation::Rotated90CCW) {
      frame = {outerBase - dstY, innerBase, 0, 1, -1, 0};
    } else {
      frame = {baseX, baseY + dstY, 1, 0, 0, 1};
    }
    renderer.drawGlyphBitmap(row, dstW, 1, frame, is2Bit, renderMode, pixelState);
  }
}

// Render a glyph at an integer UPSCALE: each source pixel becomes a scale x scale block. The 50%
// path above is the same idea in the other direction; this one exists for the dictionary gloss
// box, which wants a Han character three text rows tall and cannot get there by loading a bigger
// font — SdCardFontSystem::ensureFontSize snaps every request to a size the family actually ships.
//
// Ink is thresholded rather than resampled. A 2-bit glyph's anti-aliased fringe carries the
// stroke's soft edge; replicated 3x3 it stops being an edge and becomes solid ink, so the
// character comes out mushy and several pixels too fat. Dropping only the lightest level (raw 1)
// keeps the stroke core — which at these sizes is 2-3 px of raw 2-3 — and leaves the outline
// crisp. Same >= 2 rule renderCharScaled uses on the same font data.
static void renderCharUpscaled(const GfxRenderer& renderer, const EpdFontFamily& fontFamily, const uint32_t cp,
                               const int cursorX, const int cursorY, const int scale, const bool pixelState,
                               const EpdFontFamily::Style style) {
  EpdGlyph scratch;
  uint32_t glyphIndex = GLYPH_INDEX_NONE;
  const EpdGlyph* glyph = fontFamily.getGlyph(cp, scratch, style, &glyphIndex);
  if (!glyph) return;

  const EpdFontData* fontData = fontFamily.getData(style);
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, glyphIndex);
  if (!bitmap) return;

  const int srcW = glyph->width;
  const int srcH = glyph->height;
  // Bearings scale with the glyph, so the enlarged character keeps its position relative to the
  // pen origin instead of drifting up-left as the scale grows.
  const int baseX = cursorX + glyph->left * scale;
  const int baseY = cursorY - glyph->top * scale;
  const bool is2Bit = fontData->is2Bit;

  int pixelPosition = 0;
  for (int srcY = 0; srcY < srcH; srcY++) {
    for (int srcX = 0; srcX < srcW; srcX++, pixelPosition++) {
      bool ink;
      if (is2Bit) {
        const uint8_t byte = bitmap[pixelPosition >> 2];
        const uint8_t raw = (byte >> ((3 - (pixelPosition & 3)) * 2)) & 0x3;
        ink = raw >= 2;
      } else {
        ink = ((bitmap[pixelPosition >> 3] >> (7 - (pixelPosition & 7))) & 1) != 0;
      }
      if (!ink) continue;

      const int dstX = baseX + srcX * scale;
      const int dstY = baseY + srcY * scale;
      for (int dy = 0; dy < scale; dy++) {
        for (int dx = 0; dx < scale; dx++) {
          renderer.drawPixel(dstX + dx, dstY + dy, pixelState);
        }
      }
    }
  }
}

template <TextRotation rotation = TextRotation::None>
static void renderCharImpl(const GfxRenderer& renderer, GfxRenderer::RenderMode renderMode,
                           const EpdFontFamily& fontFamily, const uint32_t cp, int cursorX, int cursorY,
                           const bool pixelState, const EpdFontFamily::Style style) {
  EpdGlyph scratch;
  uint32_t glyphIndex = GLYPH_INDEX_NONE;
  const EpdGlyph* glyph = fontFamily.getGlyphMetrics(cp, scratch, style, &glyphIndex);
  if (!glyph) {
    if (!syntheticGlyph::isInvisible(cp)) LOG_ERR("GFX", "No glyph for codepoint %d", cp);
    return;
  }

  const EpdFontData* fontData = fontFamily.getData(style);
  const bool is2Bit = fontData->is2Bit;
  const uint8_t width = glyph->width;
  const uint8_t height = glyph->height;
  const int left = glyph->left;
  const int top = glyph->top;

  // Tiled-grayscale band culling: if this glyph's physical y-extent is entirely
  // outside the active strip, skip it before the expensive bitmap decode. This
  // is what makes per-band re-rendering cheap. No-op outside strip mode.
  if constexpr (rotation == TextRotation::Rotated90CW) {
    const int ob = cursorX + fontData->ascender - top;
    const int ib = cursorY - left;
    if (!renderer.glyphIntersectsStrip(ob, ib - (width - 1), ob + height - 1, ib)) {
      return;
    }
  } else if constexpr (rotation == TextRotation::Rotated90CCW) {
    // Baseline at screenX == cursorX; ascent toward larger screenX.
    const int ob = cursorX + top;
    const int ib = cursorY + left;
    if (!renderer.glyphIntersectsStrip(ob - (height - 1), ib, ob, ib + (width - 1))) {
      return;
    }
  } else {
    const int gx0 = cursorX + left;
    const int gy0 = cursorY - top;
    if (!renderer.glyphIntersectsStrip(gx0, gy0, gx0 + width - 1, gy0 + height - 1)) {
      return;
    }
  }

  if (glyphIndex == GLYPH_INDEX_SOLID) {
    if constexpr (rotation == TextRotation::Rotated90CW) {
      renderer.fillRect(cursorX + fontData->ascender - top, cursorY - left - width + 1, height, width, pixelState);
    } else if constexpr (rotation == TextRotation::Rotated90CCW) {
      renderer.fillRect(cursorX + top - (height - 1), cursorY + left, height, width, pixelState);
    } else {
      renderer.fillRect(cursorX + left, cursorY - top, width, height, pixelState);
    }
    return;
  }
  const uint8_t* bitmap = renderer.getGlyphBitmap(fontData, glyph, glyphIndex);
  if (bitmap == nullptr) return;

  // Logical placement of glyph pixel (0, 0) and the logical step for one move
  // along each glyph axis. Rotated text runs glyph x up the screen and glyph
  // y to the right.
  glyphBitmap::Frame frame;
  if constexpr (rotation == TextRotation::Rotated90CW) {
    frame = {cursorX + fontData->ascender - top, cursorY - left, 0, -1, 1, 0};
  } else if constexpr (rotation == TextRotation::Rotated90CCW) {
    // screenX = cursorX + top - glyphY, screenY = cursorY + left + glyphX.
    frame = {cursorX + top, cursorY + left, 0, 1, -1, 0};
  } else {
    frame = {cursorX + left, cursorY - top, 1, 0, 0, 1};
  }
  renderer.drawGlyphBitmap(bitmap, width, height, frame, is2Bit, renderMode, pixelState);
}

// Draw an unscaled glyph placed by a logical frame. Equivalent to calling
// drawPixel() for each ink pixel, but the clip test, orientation rotation,
// strip-band check and address math are resolved once per glyph rather than
// once per pixel.
void GfxRenderer::drawGlyphBitmap(const uint8_t* bitmap, const int width, const int height,
                                  const glyphBitmap::Frame& frame, const bool twoBit, const RenderMode passMode,
                                  const bool state) const {
  // Absolute planes have no "leave alone" bit: text is solid black in both.
  const RenderMode mode = absoluteGrayPlanes ? BW : passMode;
  // No caller-side clip pass: this fork has no logical clip rectangle (upstream's
  // setClipRect() is not ported), and drawPixel() never clipped to one either.
  // glyphBitmap::draw() still bounds the glyph to the framebuffer or strip band.
  glyphBitmap::Clip clip{0, 0, width, height};

  // Writes go to the framebuffer, or to the strip scratch in tiled grayscale
  // mode; getWriteOriginY()/getWriteRows() bound the rows that exist there.
  glyphBitmap::Target target{getWriteTarget(), panelWidth, panelWidthBytes, getWriteOriginY(), getWriteRows(), {}};
  // Rotate the glyph origin once, then derive the two physical axes by
  // rotating its neighbours along each logical axis. Together these encode
  // the text rotation and the panel orientation as one orthogonal transform.
  glyphBitmap::Frame& physical = target.frame;
  rotateCoordinates(orientation, frame.x, frame.y, &physical.x, &physical.y, panelWidth, panelHeight);
  int nextX, nextY;
  rotateCoordinates(orientation, frame.x + frame.dxX, frame.y + frame.dxY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dxX = nextX - physical.x;
  physical.dxY = nextY - physical.y;
  rotateCoordinates(orientation, frame.x + frame.dyX, frame.y + frame.dyY, &nextX, &nextY, panelWidth, panelHeight);
  physical.dyX = nextX - physical.x;
  physical.dyY = nextY - physical.y;

  // "Sharp" mode (textAntiAlias off) keeps glyph edges solid black from the BW
  // pass, so the gray planes contribute nothing. Only antialiased 2-bit glyphs
  // have gray levels to suppress; a 1-bit glyph draws in every mode.
  if (twoBit && mode != BW && !textAntiAlias()) return;

#ifdef BOARD_HAS_PSRAM
  if (_grayPairMsb) {
    glyphBitmap::drawGrayPair(bitmap, width, height, twoBit, /*absolute=*/false, state, target, _grayPairMsb, clip);
    return;
  }
#endif
  const glyphBitmap::Plane plane = mode == BW              ? glyphBitmap::Plane::BW
                                   : mode == GRAYSCALE_MSB ? glyphBitmap::Plane::GrayMSB
                                                           : glyphBitmap::Plane::GrayLSB;
  glyphBitmap::draw(bitmap, width, height, twoBit, plane, state, target, clip);
}

// IMPORTANT: This function is in critical rendering path and is called for every pixel. Please keep it as simple and
// efficient as possible.
void GfxRenderer::drawPixel(const int x, const int y, const bool state) const {
  int phyX = 0;
  int phyY = 0;

  // Note: this call should be inlined for better performance
  rotateCoordinates(orientation, x, y, &phyX, &phyY, panelWidth, panelHeight);

  // Bounds checking against runtime panel dimensions
  if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) {
    LOG_ERR("GFX", "!! Outside range (%d, %d) -> (%d, %d)", x, y, phyX, phyY);
    return;
  }

  // Tiled grayscale: redirect writes to the strip scratch and clip to the
  // current band. Single predictable branch on the hot per-pixel path.
  uint8_t* target = frameBuffer;
  uint32_t rowY = static_cast<uint32_t>(phyY);
  if (_stripActive) {
    if (phyY < _stripY0 || phyY >= _stripY0 + _stripRows) {
      return;  // pixel outside the band currently being rendered
    }
    target = _stripBuf;
    rowY = static_cast<uint32_t>(phyY - _stripY0);
  }

#ifdef BOARD_HAS_PSRAM
  if (_grayPairMsb) {
    const uint32_t pairIndex = rowY * panelWidthBytes + phyX / 8;
    const uint8_t mask = 0x80u >> (phyX & 7);
    if (state)
      _grayPairMsb[pairIndex] &= static_cast<uint8_t>(~mask);
    else
      _grayPairMsb[pairIndex] |= mask;
  }
#endif

  // Calculate byte position and bit position
  const uint32_t byteIndex = rowY * panelWidthBytes + (phyX / 8);
  const uint8_t bitPosition = 7 - (phyX % 8);  // MSB first

  if (state) {
    target[byteIndex] &= ~(1 << bitPosition);  // Clear bit
  } else {
    target[byteIndex] |= 1 << bitPosition;  // Set bit
  }
}

void GfxRenderer::invertRect(const int x, const int y, const int width, const int height) const {
  if (!frameBuffer || _stripActive) return;  // the framebuffer only: a strip band holds no page
  for (int dy = 0; dy < height; dy++) {
    for (int dx = 0; dx < width; dx++) {
      int phyX = 0;
      int phyY = 0;
      rotateCoordinates(orientation, x + dx, y + dy, &phyX, &phyY, panelWidth, panelHeight);
      if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) continue;
      frameBuffer[static_cast<uint32_t>(phyY) * panelWidthBytes + (phyX / 8)] ^=
          static_cast<uint8_t>(1u << (7 - phyX % 8));
    }
  }
}

bool GfxRenderer::picturesPreInverted() const {
  return (renderMode == BW || absoluteGrayPlanes) && display.isInverted() && !_stripActive && frameBuffer;
}

bool GfxRenderer::readPixel(const int x, const int y) const {
  if (!frameBuffer || _stripActive) return false;
  int phyX = 0;
  int phyY = 0;
  rotateCoordinates(orientation, x, y, &phyX, &phyY, panelWidth, panelHeight);
  if (phyX < 0 || phyX >= panelWidth || phyY < 0 || phyY >= panelHeight) return false;
  return (frameBuffer[static_cast<uint32_t>(phyY) * panelWidthBytes + (phyX / 8)] & (1u << (7 - phyX % 8))) == 0;
}

int GfxRenderer::drawGlyphScaled(const int fontId, const uint32_t cp, const int x, const int yTop, const int scale,
                                 const bool black, const EpdFontFamily::Style style) const {
  if (scale < 1 || cp == 0) return 0;

  // Route to the CJK fallback font on the same terms drawText does (resolveTextFontId), so a
  // caller holding a Latin UI font id still gets its Han glyph rather than a replacement box.
  char utf8[5] = {};
  utf8EncodeCodepoint(cp, utf8);
  const int resolvedFontId = resolveTextFontId(fontId, utf8, style);

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }
  const auto& font = fontIt->second;

  // Scan pass: record the codepoint so the batched prewarm loads it, and draw nothing — same
  // contract drawText honours, so a caller inside a prewarm scope behaves as it expects.
  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(utf8, resolvedFontId, style);
    return 0;
  }

  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = font.getGlyph(cp, glyphScratch, style);
  if (!glyph) return 0;
  // Read before rendering: an SD font's glyph miss handler may evict this pointer when the
  // bitmap fetch inside renderCharUpscaled pulls another glyph through the ring.
  const int advance = fp4::toPixel(glyph->advanceX) * scale;

  renderCharUpscaled(*this, font, cp, x, yTop + getFontAscenderSize(resolvedFontId) * scale, scale, black, style);
  return advance;
}

bool GfxRenderer::getCodepointMetrics(const int fontId, const uint32_t cp, const EpdFontFamily::Style style,
                                      int32_t& advanceFP, int& top) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return false;
  EpdGlyph scratch;
  const EpdGlyph* glyph = fontIt->second.getGlyph(cp, scratch, style);
  if (!glyph) return false;
  advanceFP = glyph->advanceX;
  top = glyph->top;
  return true;
}

int GfxRenderer::drawScaledCodepoint(const int fontId, const uint32_t cp, const EpdFontFamily::Style style, const int x,
                                     const int baselineY, const int scale256) const {
  if (scale256 <= 0 || cp == 0) return 0;
  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    char utf8[5] = {};
    utf8EncodeCodepoint(cp, utf8);
    fontCacheManager_->recordText(utf8, fontId, style);
    return 0;
  }
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const EpdFontFamily& font = fontIt->second;

  // rasterizeScaled draws the regular face only, at most 8x.
  if (style == EpdFontFamily::REGULAR && scale256 <= 8 * 256 && isTtfGlyph(fontId, cp)) {
    const int yTop = baselineY - getFontAscenderSize(fontId) * scale256 / 256;
    const int advance = drawTtfGlyphScaled(fontId, cp, x, yTop, scale256, true, 256);
    if (advance > 0) return advance;
  }

  EpdGlyph scratch;
  uint32_t glyphIndex = GLYPH_INDEX_NONE;
  const EpdGlyph* glyph = font.getGlyph(cp, scratch, style, &glyphIndex);
  if (!glyph) return 0;
  // Copied before the bitmap fetch, which may evict an SD font's glyph record.
  const EpdGlyph g = *glyph;
  const int advance = fp4::toPixel(static_cast<int32_t>(g.advanceX) * scale256 / 256);
  const EpdFontData* fontData = font.getData(style);
  const uint8_t* bitmap = getGlyphBitmap(fontData, glyph, glyphIndex);
  if (!bitmap) return advance;

  const int srcW = g.width;
  const int srcH = g.height;
  const bool is2Bit = fontData->is2Bit;
  // Raw coverage: 1-bit fonts read 0 or 3, 2-bit fonts 0 (white) .. 3 (black); 0 outside the bitmap.
  const auto sample = [&](const int sx, const int sy) -> int {
    if (sx < 0 || sy < 0 || sx >= srcW || sy >= srcH) return 0;
    const int pos = sy * srcW + sx;
    if (is2Bit) return (bitmap[pos >> 2] >> ((3 - (pos & 3)) * 2)) & 0x3;
    return ((bitmap[pos >> 3] >> (7 - (pos & 7))) & 1) ? 3 : 0;
  };

  const int dstW = (srcW * scale256 + 255) / 256;
  const int dstH = (srcH * scale256 + 255) / 256;
  const int left = x + g.left * scale256 / 256;
  const int top = baselineY - g.top * scale256 / 256;
  // Source position of each destination pixel centre, 16.16 fixed point.
  const int32_t step = (256 << 16) / scale256;
  const int32_t origin = step / 2 - (1 << 15);
  for (int dy = 0; dy < dstH; ++dy) {
    const int32_t sy = origin + dy * step;
    const int y0 = sy >> 16;
    const int fy = (sy >> 8) & 0xFF;
    for (int dx = 0; dx < dstW; ++dx) {
      const int32_t sx = origin + dx * step;
      const int x0 = sx >> 16;
      const int fx = (sx >> 8) & 0xFF;
      const int upper = sample(x0, y0) * (256 - fx) + sample(x0 + 1, y0) * fx;
      const int lower = sample(x0, y0 + 1) * (256 - fx) + sample(x0 + 1, y0 + 1) * fx;
      // Ink where interpolated coverage reaches half of full black (3).
      if ((upper * (256 - fy) + lower * fy) * 2 >= 3 * 256 * 256) drawPixel(left + dx, top + dy, true);
    }
  }
  return advance;
}

int GfxRenderer::drawTtfGlyphScaled(const int fontId, const uint32_t cp, const int x, const int yTop, const int num,
                                    const bool black, const int den) const {
#if CROSSPOINT_VECTOR_FONTS
  if (cp == 0 || num < 1 || den < 1) return 0;
  char utf8[5] = {};
  utf8EncodeCodepoint(cp, utf8);
  const int resolvedFontId = resolveTextFontId(fontId, utf8, EpdFontFamily::REGULAR);
  const auto it = ttfFonts_.find(resolvedFontId);
  if (it == ttfFonts_.end() || it->second == nullptr) return 0;
  // A scan pass draws nothing; there is nothing to prewarm either, the glyph is never cached.
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return 0;

  const freeink::font::GlyphBitmap* g = it->second->rasterizeScaled(cp, num, den);
  if (g == nullptr) return 0;
  const int baseline = yTop + getFontAscenderSize(resolvedFontId) * num / den;
  // 8-bit coverage to 1 bit from 25%, the level the BW pass inks for a TTF face (TtfEpdFont::faultGlyph).
  const int left = x + g->xoff;
  const int top = baseline + g->yoff;
  for (int row = 0; row < g->height; row++) {
    const uint8_t* line = g->pixels + static_cast<size_t>(row) * g->width;
    for (int col = 0; col < g->width; col++) {
      if (line[col] >= 64) drawPixel(left + col, top + row, black);
    }
  }
  return g->advance;
#else
  (void)fontId;
  (void)cp;
  (void)x;
  (void)yTop;
  (void)num;
  (void)black;
  (void)den;
  return 0;
#endif
}

bool GfxRenderer::isTtfGlyph(const int fontId, const uint32_t cp) const {
#if CROSSPOINT_VECTOR_FONTS
  if (cp == 0) return false;
  char utf8[5] = {};
  utf8EncodeCodepoint(cp, utf8);
  const auto it = ttfFonts_.find(resolveTextFontId(fontId, utf8, EpdFontFamily::REGULAR));
  return it != ttfFonts_.end() && it->second != nullptr;
#else
  (void)fontId;
  (void)cp;
  return false;
#endif
}

int GfxRenderer::getTextWidth(const int fontId, const char* text, const EpdFontFamily::Style style,
                              const BidiUtils::BidiBaseDir baseDir) const {
  if (text == nullptr || *text == '\0') {
    return 0;
  }
  ++textWidthCalls_;

  // Measure with the same font drawText would render with (see resolveTextFontId)
  // so wrapping, truncation and centering of CJK strings stay consistent.
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  // Advance-table fast path for SD card fonts during layout. getTextDimensions below needs a
  // real EpdGlyph per codepoint (left + width, for the ink extent), which for any style the
  // prewarm did not reach means one SdCardFont::onGlyphMiss apiece: a fresh .cpfont open +
  // 2 seeks + 2 reads, ~27ms each. Device log: a 43-codepoint dictionary definition spent
  // 2179ms of a 2229ms wrap in that path. The table carries left/width alongside advanceX
  // (free — they fit AdvanceEntry's existing padding), so the same extent can be computed
  // without touching the SD card at all.
  //
  // Consistent with the getTextAdvanceX fast path below, this skips kerning and ligatures:
  // neither is resident during layout. That is the established SD-layout tradeoff, and it is
  // why SECTION_FILE_VERSION was bumped alongside this change.
  int fastWidth = 0;
  if (getSdInkWidth(resolvedFontId, renderedText, style, &fastWidth)) return fastWidth;

  // No advance table to answer from -- the UI screens never build one, and this
  // is exactly where the redirected CJK strings land. Batch-load the glyphs so
  // getTextDimensions below reads RAM instead of faulting one per codepoint.
  // Deliberately AFTER the fast path (upstream #3026 puts it before): when the
  // table can answer, the prewarm would be pure waste.
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, renderedText, style, /*metadataOnly=*/true);
  }

  int w = 0, h = 0;
  fontIt->second.getTextDimensions(renderedText, &w, &h, style);
  return w;
}

// Ink extent of `text` computed purely from the SD font's metrics table. Returns false — and
// writes nothing — whenever the table cannot answer exactly; the caller then takes the normal
// glyph path. Deliberately all-or-nothing per string: a partly-table, partly-glyph extent
// would be neither faster nor correct, and a wrong extent shifts line breaks.
bool GfxRenderer::getSdInkWidth(const int fontId, const char* text, const EpdFontFamily::Style style,
                                int* outWidth) const {
  const auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt == sdCardFonts_.end() || !sdIt->second->hasAdvanceTable()) return false;
  const uint8_t styleIdx = resolveSdCardStyle(*sdIt->second, style);
  const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
  if (isSupSub && supScale_ != 128) return false;  // the accumulator models half size only

  InkExtent::Accumulator acc;
  const uint8_t* cursor = reinterpret_cast<const uint8_t*>(text);
  while (const uint32_t cp = utf8NextCodepoint(&cursor)) {
    // Combining marks are anchored over the preceding base glyph by combiningMark::anchorOver,
    // which needs that glyph's real metrics. Transparent RTL marks are zero-advance overlays.
    // Both are rare in the text this path exists for, so bail rather than approximate.
    if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp)) return false;
    // A solid block the font lacks is synthesized from font metrics (getGlyphMetrics).
    if (syntheticGlyph::isSolid(cp)) return false;

    uint8_t glyphWidth = 0;
    int8_t leftBearing = 0;
    if (!sdIt->second->getInkMetrics(cp, styleIdx, &glyphWidth, &leftBearing)) return false;

    acc.add(sdIt->second->getAdvance(cp, styleIdx), glyphWidth, leftBearing, isSupSub);
  }

  *outWidth = acc.width();
  return true;
}

int GfxRenderer::getTextAdvanceWidth(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') {
    return 0;
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  // No BiDi reshaping: callers pass byte offsets into the logical string (LTR).
  return fontIt->second.getAdvanceWidth(text, style);
}

void GfxRenderer::getTextInkBounds(const int fontId, const char* text, int* minX, int* maxX,
                                   const EpdFontFamily::Style style) const {
  *minX = 0;
  *maxX = 0;
  if (text == nullptr || *text == '\0') {
    return;
  }
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return;
  }
  fontIt->second.getInkExtents(text, minX, maxX, style);
}

void GfxRenderer::drawCenteredText(const int fontId, const int y, const char* text, const bool black,
                                   const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir) const {
  const int x = (getScreenWidth() - getTextWidth(fontId, text, style, baseDir)) / 2;
  drawText(fontId, x, y, text, black, style, baseDir);
}

void GfxRenderer::drawText(const int fontId, const int x, const int y, const char* text, const bool black,
                           const EpdFontFamily::Style style, const BidiUtils::BidiBaseDir baseDir,
                           const int8_t tracking) const {
  // cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font when the requested font
  // lacks the glyphs (e.g. Chinese book titles drawn with a Latin UI font).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);

  std::string visual;
  const char* renderedText = resolveVisualText(text, visual, baseDir);

  // Baseline from the resolved font; but when the string was redirected to the fallback, the
  // caller positioned this line using the REQUESTED font's metrics (row bands, icon
  // centering), so centre the fallback's line box inside the requested font's line box rather
  // than letting a taller or shorter fallback hang below or float above the row's centre.
  int yPos = y + getFontAscenderSize(resolvedFontId);
  if (resolvedFontId != fontId) {
    yPos += (getLineHeight(fontId) - getLineHeight(resolvedFontId)) / 2;
  }
  int lastBaseX = x;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  if (fontCacheManager_ && fontCacheManager_->isScanning()) {
    fontCacheManager_->recordText(renderedText, resolvedFontId, style);
    return;
  }

  // Redirected to the SD fallback: batch-load the glyphs so the draw loop below
  // doesn't fault them in one SD read at a time (#3026). After the scan
  // early-return -- a scanning pass draws nothing and needs no bitmaps.
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, renderedText, style, /*metadataOnly=*/false);
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }
  const auto& font = fontIt->second;

  const char* textCursor = renderedText;
  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&textCursor)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      // getGlyph falls back to U+FFFD, which would be stamped over the base.
      if (!font.hasCodepoint(cp, style)) continue;
      EpdGlyph combiningGlyphScratch;
      const EpdGlyph* combiningGlyph = font.getGlyph(cp, combiningGlyphScratch, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = combiningMark::anchorOver(anchor, lastBaseX, lastBaseLeft, lastBaseWidth,
                                                       combiningGlyph->left, combiningGlyph->width);
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, combiningX, yPos - raiseBy, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, textCursor, style);

    // Differential rounding: snap (previous advance + current kern) as one unit so
    // identical character pairs always produce the same pixel step regardless of
    // where they fall on the line.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      lastBaseX += fp4::toPixel(prevAdvanceFP + kernFP) + trackingBetween(prevCp, cp, tracking);
    }

    EpdGlyph glyphScratch;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, glyphScratch, style);

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : 0;  // 12.4 fixed-point

    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    if (isSupSub) {
      // Scale the advance so the cursor advances by the same amount the scaled glyph
      // actually occupies, keeping spacing correct without needing a separate smaller font.
      prevAdvanceFP = supUp(prevAdvanceFP, supScale_);
    }

    if (isSupSub) {
      // yPos already carries the vertical offset applied by TextBlock::render().
      renderCharScaled(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    } else {
      renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, lastBaseX, yPos, black, style);
    }
    prevCp = cp;
  }
}

namespace {
const char* resolveVisualText(const char* text, std::string& visualBuffer, const BidiUtils::BidiBaseDir baseDir) {
  if (!text || *text == '\0') return text;

  if (baseDir != BidiUtils::BidiBaseDir::RTL) {
    // Byte-level scan: skip BiDi when no RTL script lead bytes are present.
    // Hebrew UTF-8 lead bytes: 0xD6-0xD7; Arabic/Syriac: 0xD8-0xDB.
    // This covers all RTL content without false negatives and avoids triggering
    // the full UAX#9 algorithm for Latin-extended, em-dashes, accented text, etc.
    bool hasRtlBytes = false;
    for (const unsigned char* q = reinterpret_cast<const unsigned char*>(text); *q; ++q) {
      if (*q >= 0xD6 && *q <= 0xDB) {
        hasRtlBytes = true;
        break;
      }
    }
    if (!hasRtlBytes) return text;
  }

  if (BidiUtils::applyBidiVisual(text, visualBuffer, static_cast<int>(baseDir)) && !visualBuffer.empty()) {
    return visualBuffer.c_str();
  }
  return text;
}
}  // namespace

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const bool state) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;
  if (x1 == x2) {
    if (y2 < y1) {
      std::swap(y1, y2);
    }
    for (int y = y1; y <= y2; y++) {
      drawPixel(x1, y, state);
    }
  } else if (y1 == y2) {
    if (x2 < x1) {
      std::swap(x1, x2);
    }
    for (int x = x1; x <= x2; x++) {
      drawPixel(x, y1, state);
    }
  } else {
    // Bresenham's line algorithm — integer arithmetic only
    int dx = x2 - x1;
    int dy = y2 - y1;
    int sx = (dx > 0) ? 1 : -1;
    int sy = (dy > 0) ? 1 : -1;
    dx = sx * dx;  // abs
    dy = sy * dy;  // abs

    int err = dx - dy;
    while (true) {
      drawPixel(x1, y1, state);
      if (x1 == x2 && y1 == y2) break;
      int e2 = 2 * err;
      if (e2 > -dy) {
        err -= dy;
        x1 += sx;
      }
      if (e2 < dx) {
        err += dx;
        y1 += sy;
      }
    }
  }
}

void GfxRenderer::drawLine(int x1, int y1, int x2, int y2, const int lineWidth, const bool state) const {
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x1, y1 + i, x2, y2 + i, state);
  }
}

void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const bool state) const {
  drawLine(x, y, x + width - 1, y, state);
  drawLine(x + width - 1, y, x + width - 1, y + height - 1, state);
  drawLine(x + width - 1, y + height - 1, x, y + height - 1, state);
  drawLine(x, y, x, y + height - 1, state);
}

// Border is inside the rectangle
void GfxRenderer::drawRect(const int x, const int y, const int width, const int height, const int lineWidth,
                           const bool state) const {
  // Keep the border inside [x, x+width) like the thin overload: the previous
  // right/bottom edges at x+width / y+height sat one pixel outside the rect,
  // so stroked boxes looked shifted against fills computed from the rect.
  for (int i = 0; i < lineWidth; i++) {
    drawLine(x + i, y + i, x + width - 1 - i, y + i, state);
    drawLine(x + width - 1 - i, y + i, x + width - 1 - i, y + height - 1 - i, state);
    drawLine(x + width - 1 - i, y + height - 1 - i, x + i, y + height - 1 - i, state);
    drawLine(x + i, y + height - 1 - i, x + i, y + i, state);
  }
}

void GfxRenderer::drawArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir,
                          const int lineWidth, const bool state) const {
  const int stroke = std::min(lineWidth, maxRadius);
  const int innerRadius = std::max(maxRadius - stroke, 0);
  const int outerRadius = maxRadius;

  if (outerRadius <= 0) {
    return;
  }

  const int outerRadiusSq = outerRadius * outerRadius;
  const int innerRadiusSq = innerRadius * innerRadius;

  int xOuter = outerRadius;
  int xInner = innerRadius;

  for (int dy = 0; dy <= outerRadius; ++dy) {
    while (xOuter > 0 && (xOuter * xOuter + dy * dy) > outerRadiusSq) {
      --xOuter;
    }
    // Keep the smallest x that still lies outside/at the inner radius,
    // i.e. (x^2 + y^2) >= innerRadiusSq.
    while (xInner > 0 && ((xInner - 1) * (xInner - 1) + dy * dy) >= innerRadiusSq) {
      --xInner;
    }

    if (xOuter < xInner) {
      continue;
    }

    const int x0 = cx + xDir * xInner;
    const int x1 = cx + xDir * xOuter;
    const int left = std::min(x0, x1);
    const int width = std::abs(x1 - x0) + 1;
    const int py = cy + yDir * dy;

    if (width > 0) {
      fillRect(left, py, width, 1, state);
    }
  }
};

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool state) const {
  drawRoundedRect(x, y, width, height, lineWidth, cornerRadius, true, true, true, true, state);
}

// Border is inside the rectangle, rounded corners
void GfxRenderer::drawRoundedRect(const int x, const int y, const int width, const int height, const int lineWidth,
                                  const int cornerRadius, bool roundTopLeft, bool roundTopRight, bool roundBottomLeft,
                                  bool roundBottomRight, bool state) const {
  if (lineWidth <= 0 || width <= 0 || height <= 0) {
    return;
  }

  const int maxRadius = std::min({cornerRadius, width / 2, height / 2});
  if (maxRadius <= 0) {
    drawRect(x, y, width, height, lineWidth, state);
    return;
  }

  const int stroke = std::min(lineWidth, maxRadius);
  const int right = x + width - 1;
  const int bottom = y + height - 1;

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    if (roundTopLeft || roundTopRight) {
      fillRect(x + maxRadius, y, horizontalWidth, stroke, state);
    }
    if (roundBottomLeft || roundBottomRight) {
      fillRect(x + maxRadius, bottom - stroke + 1, horizontalWidth, stroke, state);
    }
  }

  const int verticalHeight = height - 2 * maxRadius;
  if (verticalHeight > 0) {
    if (roundTopLeft || roundBottomLeft) {
      fillRect(x, y + maxRadius, stroke, verticalHeight, state);
    }
    if (roundTopRight || roundBottomRight) {
      fillRect(right - stroke + 1, y + maxRadius, stroke, verticalHeight, state);
    }
  }

  if (roundTopLeft) {
    drawArc(maxRadius, x + maxRadius, y + maxRadius, -1, -1, lineWidth, state);
  }
  if (roundTopRight) {
    drawArc(maxRadius, right - maxRadius, y + maxRadius, 1, -1, lineWidth, state);
  }
  if (roundBottomRight) {
    drawArc(maxRadius, right - maxRadius, bottom - maxRadius, 1, 1, lineWidth, state);
  }
  if (roundBottomLeft) {
    drawArc(maxRadius, x + maxRadius, bottom - maxRadius, -1, 1, lineWidth, state);
  }
}

void GfxRenderer::fillRect(const int x, const int y, const int width, const int height, const bool state) const {
  if (state) {
    fillRectImpl<Color::Black>(x, y, width, height);
  } else {
    fillRectImpl<Color::White>(x, y, width, height);
  }
}

void GfxRenderer::dimRegionCheckerboard(const int x, const int y, const int width, const int height) const {
  for (int py = y; py < y + height; py++)
    for (int px = x; px < x + width; px++)
      if ((px + py) % 2 == 0) drawPixel(px, py, false);
}

void GfxRenderer::dimRegionSparse(const int x, const int y, const int width, const int height) const {
  for (int py = y + (y & 1); py < y + height; py += 2)
    for (int px = x + (x & 1); px < x + width; px += 2) drawPixel(px, py, false);
}

// Bit layout reminder (matches drawPixel at top of file): for a physical
// panel pixel at column phyX in a byte, bitPosition = 7 - (phyX % 8), MSB
// first. State=true in drawPixel CLEARS the bit (renders black). White
// pixels therefore have bit=1. To "clear" a region to white, we set all
// the affected bits to 1 (OR the appropriate masks into the panel bytes).
void GfxRenderer::clearRect(const int x, const int y, const int width, const int height) const {
  if (width <= 0 || height <= 0) return;

  // Rotate two opposite corners of the screen rect into panel coordinates
  // and take their axis-aligned bounding box — same approach used by
  // screenRectToAlignedMemRect above, but we don't need to snap to
  // byte boundaries because we mask the leading/trailing bits below.
  int px1, py1, px2, py2;
  rotateCoordinates(orientation, x, y, &px1, &py1, panelWidth, panelHeight);
  rotateCoordinates(orientation, x + width - 1, y + height - 1, &px2, &py2, panelWidth, panelHeight);

  int pMinX = std::min(px1, px2);
  int pMaxX = std::max(px1, px2);
  int pMinY = std::min(py1, py2);
  int pMaxY = std::max(py1, py2);

  // Clamp to panel bounds. Silently drop a fully out-of-bounds rect; that
  // matches the policy of drawPixel (which logs and returns) but without
  // the log spam if the caller intentionally passes margin-overlapping
  // rects.
  if (pMaxX < 0 || pMinX >= panelWidth || pMaxY < 0 || pMinY >= panelHeight) return;
  if (pMinX < 0) pMinX = 0;
  if (pMaxX >= panelWidth) pMaxX = panelWidth - 1;
  if (pMinY < 0) pMinY = 0;
  if (pMaxY >= panelHeight) pMaxY = panelHeight - 1;

  const int firstByte = pMinX / 8;
  const int lastByte = pMaxX / 8;
  const int leftBit = pMinX & 7;
  const int rightBit = pMaxX & 7;

  if (firstByte == lastByte) {
    // Strip fits inside one byte per panel row. Build a single mask
    // covering bits (7 - leftBit) .. (7 - rightBit) inclusive.
    const uint8_t mask = static_cast<uint8_t>(static_cast<uint8_t>(0xFFu >> leftBit) &
                                              static_cast<uint8_t>((0xFFu << (7 - rightBit)) & 0xFFu));
    for (int py = pMinY; py <= pMaxY; py++) {
      frameBuffer[static_cast<uint32_t>(py) * panelWidthBytes + firstByte] |= mask;
    }
    return;
  }

  // Multi-byte case: leading partial byte (OR), middle full bytes (memset
  // 0xFF), trailing partial byte (OR).
  const uint8_t leadingMask = static_cast<uint8_t>(0xFFu >> leftBit);
  const uint8_t trailingMask = static_cast<uint8_t>((0xFFu << (7 - rightBit)) & 0xFFu);
  const int middleStart = firstByte + 1;
  const int middleCount = lastByte - middleStart;  // 0 when lastByte == firstByte + 1

  for (int py = pMinY; py <= pMaxY; py++) {
    const uint32_t rowStart = static_cast<uint32_t>(py) * panelWidthBytes;
    frameBuffer[rowStart + firstByte] |= leadingMask;
    if (middleCount > 0) {
      memset(&frameBuffer[rowStart + middleStart], 0xFF, static_cast<size_t>(middleCount));
    }
    frameBuffer[rowStart + lastByte] |= trailingMask;
  }
}

// NOTE: Those are in critical path, and need to be templated to avoid runtime checks for every pixel.
// Any branching must be done outside the loops to avoid performance degradation.
template <>
void GfxRenderer::drawPixelDither<Color::Clear>(const int x, const int y) const {
  // Do nothing
}

template <>
void GfxRenderer::drawPixelDither<Color::Black>(const int x, const int y) const {
  drawPixel(x, y, true);
}

template <>
void GfxRenderer::drawPixelDither<Color::White>(const int x, const int y) const {
  drawPixel(x, y, false);
}

template <>
void GfxRenderer::drawPixelDither<Color::LightGray>(const int x, const int y) const {
  drawPixel(x, y, x % 2 == 0 && y % 2 == 0);
}

template <>
void GfxRenderer::drawPixelDither<Color::DarkGray>(const int x, const int y) const {
  drawPixel(x, y, (x + y) % 2 == 0);  // TODO: maybe find a better pattern?
}

// Additive counterpart of fillRectDither: lays the pattern over whatever is already in the
// framebuffer instead of replacing it. White and Clear have nothing to add, so they are no-ops;
// solid Black is already additive, so it reuses the plain fill.
void GfxRenderer::washRectDither(const int x, const int y, const int width, const int height, Color color) const {
  switch (color) {
    case Color::Clear:
    case Color::White:
      break;
    case Color::Black:
      fillRectImpl<Color::Black>(x, y, width, height);
      break;
    case Color::LightGray:
      fillRectImpl<Color::LightGray, true>(x, y, width, height);
      break;
    case Color::DarkGray:
      fillRectImpl<Color::DarkGray, true>(x, y, width, height);
      break;
  }
}

void GfxRenderer::fillRectDither(const int x, const int y, const int width, const int height, Color color) const {
  switch (color) {
    case Color::Clear:
      break;
    case Color::Black:
      fillRectImpl<Color::Black>(x, y, width, height);
      break;
    case Color::White:
      fillRectImpl<Color::White>(x, y, width, height);
      break;
    case Color::LightGray:
      fillRectImpl<Color::LightGray>(x, y, width, height);
      break;
    case Color::DarkGray:
      fillRectImpl<Color::DarkGray>(x, y, width, height);
      break;
  }
}

template <Color C, bool Additive>
void GfxRenderer::fillRectImpl(const int x, const int y, const int width, const int height) const {
#ifdef BOARD_HAS_PSRAM
  if (_grayPairMsb) {
    uint8_t* lsb = _stripBuf;
    uint8_t* msb = _grayPairMsb;
    _grayPairMsb = nullptr;
    fillRectImpl<C, Additive>(x, y, width, height);
    _stripBuf = msb;
    fillRectImpl<C, Additive>(x, y, width, height);
    _stripBuf = lsb;
    _grayPairMsb = msb;
    return;
  }
#endif
  if constexpr (C == Color::Clear) return;
  if (width <= 0 || height <= 0) return;
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;

  // Clip in logical space.
  const int screenW = getScreenWidth();
  const int screenH = getScreenHeight();
  const int lx0 = std::max(0, x);
  const int ly0 = std::max(0, y);
  const int lx1 = std::min(screenW, x + width);
  const int ly1 = std::min(screenH, y + height);
  if (lx0 >= lx1 || ly0 >= ly1) return;

  // Rotate the two opposing logical corners into physical-framebuffer space.
  // The bounding rect in physical space is the rect we need to fill — rotation
  // is rigid (no shear/stretch) so the bbox of the two corners IS the rect.
  int paX, paY, pbX, pbY;
  rotateCoordinates(orientation, lx0, ly0, &paX, &paY, panelWidth, panelHeight);
  rotateCoordinates(orientation, lx1 - 1, ly1 - 1, &pbX, &pbY, panelWidth, panelHeight);

  const int phyX0 = std::min(paX, pbX);
  const int phyX1 = std::max(paX, pbX);  // inclusive
  int phyY0 = std::min(paY, pbY);
  int phyY1 = std::max(paY, pbY);

  // Strip mode: clip Y range to the active band and redirect writes.
  uint8_t* target = getWriteTarget();
  const int originY = getWriteOriginY();
  const int writeRows = getWriteRows();
  phyY0 = std::max(phyY0, originY);
  phyY1 = std::min(phyY1, originY + writeRows - 1);
  if (phyY0 > phyY1) return;

  // Bit/byte layout: MSB-first within a byte, so phyX → bit (7 - (phyX & 7)).
  // Head and tail masks cover only the in-rect bits of the first/last byte.
  const int byteStart = phyX0 >> 3;
  const int byteEnd = phyX1 >> 3;  // inclusive
  const uint8_t headMask = static_cast<uint8_t>(0xFFu >> (phyX0 & 7));
  const uint8_t tailMask = static_cast<uint8_t>(0xFFu << (7 - (phyX1 & 7)));
  const int32_t panelStride = static_cast<int32_t>(panelWidthBytes);

  if constexpr (C == Color::Black || C == Color::White) {
    // Solid fill. Framebuffer: 0 = black, 1 = white.
    const uint8_t fillByte = (C == Color::Black) ? 0x00u : 0xFFu;
    for (int py = phyY0; py <= phyY1; ++py) {
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t mask = headMask & tailMask;
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~mask);
        } else {
          row[byteStart] |= mask;
        }
      } else {
        if constexpr (C == Color::Black) {
          row[byteStart] &= static_cast<uint8_t>(~headMask);
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] &= static_cast<uint8_t>(~tailMask);
        } else {
          row[byteStart] |= headMask;
          if (byteEnd > byteStart + 1) {
            memset(row + byteStart + 1, fillByte, byteEnd - byteStart - 1);
          }
          row[byteEnd] |= tailMask;
        }
      }
    }
  } else {
    // Dither (LightGray / DarkGray). Both patterns have period 2 in logical
    // (x, y), so per physical row we precompute one byte that represents the
    // pattern across an 8-pixel stretch — every full byte in the row uses
    // that same value.
    //
    // dlxPerPhyX / dlyPerPhyX: how logical (x, y) change as phyX increments
    // along a physical row. Derived from inverting rotateCoordinates.
    int dlxPerPhyX = 0, dlyPerPhyX = 0;
    switch (orientation) {
      case Portrait:
        dlxPerPhyX = 0;
        dlyPerPhyX = 1;
        break;
      case PortraitInverted:
        dlxPerPhyX = 0;
        dlyPerPhyX = -1;
        break;
      case LandscapeClockwise:
        dlxPerPhyX = -1;
        dlyPerPhyX = 0;
        break;
      case LandscapeCounterClockwise:
        dlxPerPhyX = 1;
        dlyPerPhyX = 0;
        break;
    }

    // The dither pattern has period 2 in logical space, and each orientation
    // maps py to logical coords with a fixed parity relationship. The
    // blackMask byte therefore repeats with period 2 in py. Precompute both
    // variants outside the row loop to eliminate the per-row switch + 8-bit
    // construction loop.
    uint8_t blackMasks[2];
    for (int parityIdx = 0; parityIdx < 2; ++parityIdx) {
      const int samplePy = phyY0 + parityIdx;
      int lxBase = 0, lyBase = 0;
      switch (orientation) {
        case Portrait:
          lxBase = panelHeight - 1 - samplePy;
          lyBase = byteStart * 8;
          break;
        case PortraitInverted:
          lxBase = samplePy;
          lyBase = panelWidth - 1 - byteStart * 8;
          break;
        case LandscapeClockwise:
          lxBase = panelWidth - 1 - byteStart * 8;
          lyBase = panelHeight - 1 - samplePy;
          break;
        case LandscapeCounterClockwise:
          lxBase = byteStart * 8;
          lyBase = samplePy;
          break;
      }
      uint8_t mask = 0;
      for (int b = 0; b < 8; ++b) {
        const int lx = lxBase + b * dlxPerPhyX;
        const int ly = lyBase + b * dlyPerPhyX;
        bool isBlack;
        if constexpr (C == Color::LightGray) {
          isBlack = ((lx & 1) == 0) && ((ly & 1) == 0);
        } else {  // DarkGray
          isBlack = (((lx + ly) & 1) == 0);
        }
        if (isBlack) mask |= static_cast<uint8_t>(1u << (7 - b));
      }
      blackMasks[samplePy & 1] = mask;
    }

    for (int py = phyY0; py <= phyY1; ++py) {
      const uint8_t blackMask = blackMasks[py & 1];
      const uint8_t whiteMask = static_cast<uint8_t>(~blackMask);

      // A replacing dither writes BOTH inks (the slow path called drawPixel
      // for every pixel — setting or clearing — so it must do the same).
      // Inside the rect mask: write whiteMask (1s where white, 0s where
      // black). Outside the rect mask: leave the framebuffer untouched.
      //
      // An additive one adds ink only where the pattern is black and never clears a pixel, so
      // content already drawn underneath survives. 1 = white, so that is an AND — and the
      // middle run becomes a byte loop rather than a memset, since it reads before it writes.
      uint8_t* row = target + static_cast<int32_t>(py - originY) * panelStride;
      if (byteStart == byteEnd) {
        const uint8_t rectMask = headMask & tailMask;
        if constexpr (Additive) {
          row[byteStart] &= static_cast<uint8_t>(whiteMask | ~rectMask);
        } else {
          row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~rectMask) | (rectMask & whiteMask));
        }
      } else if constexpr (Additive) {
        row[byteStart] &= static_cast<uint8_t>(whiteMask | ~headMask);
        for (int b = byteStart + 1; b < byteEnd; ++b) {
          row[b] &= whiteMask;
        }
        row[byteEnd] &= static_cast<uint8_t>(whiteMask | ~tailMask);
      } else {
        row[byteStart] = static_cast<uint8_t>((row[byteStart] & ~headMask) | (headMask & whiteMask));
        if (byteEnd > byteStart + 1) {
          // Period 2, so every full byte in this row is exactly whiteMask.
          memset(row + byteStart + 1, whiteMask, byteEnd - byteStart - 1);
        }
        row[byteEnd] = static_cast<uint8_t>((row[byteEnd] & ~tailMask) | (tailMask & whiteMask));
      }
    }
  }
}

template void GfxRenderer::fillRectImpl<Color::Black>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::White>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::LightGray>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::DarkGray>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::LightGray, true>(int, int, int, int) const;
template void GfxRenderer::fillRectImpl<Color::DarkGray, true>(int, int, int, int) const;

void GfxRenderer::maskRoundedRectOutsideCorners(const int x, const int y, const int width, const int height,
                                                const int radius, const Color color) const {
  if (radius <= 0 || color == Color::Clear) {
    return;
  }

  const int rr = radius - 1;
  const int rr2 = rr * rr;
  for (int dy = 0; dy < radius; dy++) {
    for (int dx = 0; dx < radius; dx++) {
      const int tx = rr - dx;
      const int ty = rr - dy;
      if (tx * tx + ty * ty > rr2) {
        if (color == Color::White || color == Color::Black) {
          bool state = color == Color::Black;
          drawPixel(x + dx, y + dy, state);                           // top-left
          drawPixel(x + width - 1 - dx, y + dy, state);               // top-right
          drawPixel(x + dx, y + height - 1 - dy, state);              // bottom-left
          drawPixel(x + width - 1 - dx, y + height - 1 - dy, state);  // bottom-right
        } else if (color == Color::LightGray) {
          drawPixelDither<Color::LightGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::LightGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::LightGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        } else if (color == Color::DarkGray) {
          drawPixelDither<Color::DarkGray>(x + dx, y + dy);                           // top-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + dy);               // top-right
          drawPixelDither<Color::DarkGray>(x + dx, y + height - 1 - dy);              // bottom-left
          drawPixelDither<Color::DarkGray>(x + width - 1 - dx, y + height - 1 - dy);  // bottom-right
        }
      }
    }
  }
}

template <Color color>
void GfxRenderer::fillArc(const int maxRadius, const int cx, const int cy, const int xDir, const int yDir) const {
  if (maxRadius <= 0) return;

  if constexpr (color == Color::Clear) {
    return;
  }

  const int radiusSq = maxRadius * maxRadius;

  // Avoid sqrt by scanning from outer radius inward while y grows.
  int x = maxRadius;
  for (int dy = 0; dy <= maxRadius; ++dy) {
    while (x > 0 && (x * x + dy * dy) > radiusSq) {
      --x;
    }
    if (x < 0) break;

    const int py = cy + yDir * dy;
    if (py < 0 || py >= getScreenHeight()) continue;

    int x0 = cx;
    int x1 = cx + xDir * x;
    if (x0 > x1) std::swap(x0, x1);
    const int width = x1 - x0 + 1;

    if (width <= 0) continue;

    if constexpr (color == Color::Black) {
      fillRect(x0, py, width, 1, true);
    } else if constexpr (color == Color::White) {
      fillRect(x0, py, width, 1, false);
    } else {
      // LightGray / DarkGray: use existing dithered fill path.
      fillRectDither(x0, py, width, 1, color);
    }
  }
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  const Color color) const {
  fillRoundedRect(x, y, width, height, cornerRadius, true, true, true, true, color);
}

void GfxRenderer::fillRoundedRect(const int x, const int y, const int width, const int height, const int cornerRadius,
                                  bool roundTopLeft, bool roundTopRight, bool roundBottomLeft, bool roundBottomRight,
                                  const Color color) const {
  if (width <= 0 || height <= 0) {
    return;
  }

  // Assume if we're not rounding all corners then we are only rounding one side
  const int roundedSides = (!roundTopLeft || !roundTopRight || !roundBottomLeft || !roundBottomRight) ? 1 : 2;
  const int maxRadius = std::min({cornerRadius, width / roundedSides, height / roundedSides});
  if (maxRadius <= 0) {
    fillRectDither(x, y, width, height, color);
    return;
  }

  const int horizontalWidth = width - 2 * maxRadius;
  if (horizontalWidth > 0) {
    fillRectDither(x + maxRadius + 1, y, horizontalWidth - 2, height, color);
  }

  const int leftFillTop = y + (roundTopLeft ? (maxRadius + 1) : 0);
  const int leftFillBottom = y + height - 1 - (roundBottomLeft ? (maxRadius + 1) : 0);
  if (leftFillBottom >= leftFillTop) {
    fillRectDither(x, leftFillTop, maxRadius + 1, leftFillBottom - leftFillTop + 1, color);
  }

  const int rightFillTop = y + (roundTopRight ? (maxRadius + 1) : 0);
  const int rightFillBottom = y + height - 1 - (roundBottomRight ? (maxRadius + 1) : 0);
  if (rightFillBottom >= rightFillTop) {
    fillRectDither(x + width - maxRadius - 1, rightFillTop, maxRadius + 1, rightFillBottom - rightFillTop + 1, color);
  }

  auto fillArcTemplated = [this](int maxRadius, int cx, int cy, int xDir, int yDir, Color color) {
    switch (color) {
      case Color::Clear:
        break;
      case Color::Black:
        fillArc<Color::Black>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::White:
        fillArc<Color::White>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::LightGray:
        fillArc<Color::LightGray>(maxRadius, cx, cy, xDir, yDir);
        break;
      case Color::DarkGray:
        fillArc<Color::DarkGray>(maxRadius, cx, cy, xDir, yDir);
        break;
    }
  };

  if (roundTopLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + maxRadius, -1, -1, color);
  }

  if (roundTopRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + maxRadius, 1, -1, color);
  }

  if (roundBottomRight) {
    fillArcTemplated(maxRadius, x + width - maxRadius - 1, y + height - maxRadius - 1, 1, 1, color);
  }

  if (roundBottomLeft) {
    fillArcTemplated(maxRadius, x + maxRadius, y + height - maxRadius - 1, -1, 1, color);
  }
}

void GfxRenderer::drawImage(const uint8_t bitmap[], const int x, const int y, const int width, const int height) const {
  int rotatedX = 0;
  int rotatedY = 0;
  rotateCoordinates(orientation, x, y, &rotatedX, &rotatedY, panelWidth, panelHeight);
  // Rotate origin corner
  // The bitmap is unrotated, so use its physical blit dimensions.
  switch (orientation) {
    case Portrait:
      rotatedY -= height - 1;
      break;
    case PortraitInverted:
      rotatedX -= width - 1;
      break;
    case LandscapeClockwise:
      rotatedY -= height - 1;
      rotatedX -= width - 1;
      break;
    case LandscapeCounterClockwise:
      break;
  }
  // TODO: Rotate bits
  display.drawImage(bitmap, rotatedX, rotatedY, width, height);
}

void GfxRenderer::drawIcon(const uint8_t bitmap[], const int x, const int y, const int size) const {
  // Plot the icon pixel-by-pixel through drawPixel (which applies the orientation
  // transform) instead of the byte-aligned framebuffer blit. The blit snaps the
  // icon's position to 8px (one byte) along the rotated axis, which prevents it
  // from aligning with adjacent text; per-pixel plotting is pixel-precise.
  // Icons are square and 1bpp (MSB-first, bit==0 = ink). The (size-1-row, col)
  // mapping reproduces the Portrait orientation the blit produced; drawIcon is
  // only called by the UI themes, which all render in forced Portrait.
  const int rowBytes = (size + 7) / 8;
  for (int row = 0; row < size; row++) {
    for (int col = 0; col < size; col++) {
      const uint8_t byte = bitmap[row * rowBytes + (col >> 3)];
      const bool ink = ((byte >> (7 - (col & 7))) & 1) == 0;
      if (ink) {
        drawPixel(x + (size - 1 - row), y + col, true);
      }
    }
  }
}

#if CROSSPOINT_ACCELERATED_IMAGES
namespace {
// Packs up to eight unscaled image rows that share one framebuffer byte and writes them
// together; inactive (scalar per-pixel output) for landscape, other modes or OOM.
imagePacked::Writer makeImagePackedWriter(const GfxRenderer& renderer, const int width, const int imageX, int first,
                                          int end, bool enabled) {
  glyphBitmap::Target target{renderer.getWriteTarget(),  renderer.getDisplayWidth(), renderer.getDisplayWidthBytes(),
                             renderer.getWriteOriginY(), renderer.getWriteRows(),    {}};
  auto& frame = target.frame;
  const auto orientation = renderer.getOrientation();
  const int w = renderer.getDisplayWidth(), h = renderer.getDisplayHeight();
  rotateCoordinates(orientation, imageX, 0, &frame.x, &frame.y, w, h);
  int px, py;
  rotateCoordinates(orientation, imageX + 1, 0, &px, &py, w, h);
  frame.dxX = px - frame.x;
  frame.dxY = py - frame.y;
  rotateCoordinates(orientation, imageX, 1, &px, &py, w, h);
  frame.dyX = px - frame.x;
  frame.dyY = py - frame.y;
  first = std::max(first, -imageX);
  end = std::min(end, renderer.getScreenWidth() - imageX);
  auto plane = glyphBitmap::Plane::BW;
  switch (renderer.getRenderMode()) {
    case GfxRenderer::BW:
      break;
    case GfxRenderer::GRAYSCALE_LSB:
      plane = glyphBitmap::Plane::GrayLSB;
      break;
    case GfxRenderer::GRAYSCALE_MSB:
      plane = glyphBitmap::Plane::GrayMSB;
      break;
    default:
      enabled = false;
      break;
  }
  return imagePacked::Writer(target, width, first, end, 0, renderer.getScreenHeight(), plane,
                             renderer.grayPlanesAreAbsolute(), false, enabled);
}
}  // namespace
#endif

void GfxRenderer::drawBitmap(const Bitmap& bitmap, const int x, const int y, const int maxWidth, const int maxHeight,
                             const float cropX, const float cropY) const {
  if (fontCacheManager_ && fontCacheManager_->isScanning()) return;

  // Negative crop means the target tile is proportionally wider/taller than
  // the source bitmap (tileRatio > sourceRatio) -- callers compute crop as
  // 1 - tileRatio/sourceRatio and don't guard against that. Left unclamped,
  // it drives cropPixX/cropPixY negative below and walks outputRow[] out of
  // its malloc'd bounds. Clamp to "no crop" instead -- the bitmap just won't
  // fill the tile on that axis.
  const float safeCropX = std::max(0.0f, cropX);
  const float safeCropY = std::max(0.0f, cropY);

  // For 1-bit bitmaps, use optimized 1-bit rendering path (no crop support for 1-bit)
  if (bitmap.is1Bit() && safeCropX == 0.0f && safeCropY == 0.0f && !bitmapUpscale_) {
    drawBitmap1Bit(bitmap, x, y, maxWidth, maxHeight);
    return;
  }

  float scale = 1.0f;
  bool isScaled = false;
  int cropPixX = std::floor(bitmap.getWidth() * safeCropX / 2.0f);
  int cropPixY = std::floor(bitmap.getHeight() * safeCropY / 2.0f);
  LOG_DBG("GFX", "Cropping %dx%d by %dx%d pix, is %s", bitmap.getWidth(), bitmap.getHeight(), cropPixX, cropPixY,
          bitmap.isTopDown() ? "top-down" : "bottom-up");

  const float croppedWidth = (1.0f - safeCropX) * static_cast<float>(bitmap.getWidth());
  const float croppedHeight = (1.0f - safeCropY) * static_cast<float>(bitmap.getHeight());
  bool hasTargetBounds = false;
  float fitScale = 1.0f;

  if (maxWidth > 0 && croppedWidth > 0.0f) {
    fitScale = static_cast<float>(maxWidth) / croppedWidth;
    hasTargetBounds = true;
  }

  if (maxHeight > 0 && croppedHeight > 0.0f) {
    const float heightScale = static_cast<float>(maxHeight) / croppedHeight;
    fitScale = hasTargetBounds ? std::min(fitScale, heightScale) : heightScale;
    hasTargetBounds = true;
  }

  if (hasTargetBounds && (fitScale < 1.0f || (bitmapUpscale_ && fitScale > 1.0f))) {
    scale = fitScale;
    isScaled = true;
  }
  // Enlarging is only asked for by Fill, whose crop already matches the bounds' shape: take the
  // larger axis scale so rounding cannot leave an unpainted edge row or column (the excess clips).
  if (bitmapUpscale_ && isScaled && scale > 1.0f && maxWidth > 0 && maxHeight > 0) {
    scale = std::max(static_cast<float>(maxWidth) / croppedWidth, static_cast<float>(maxHeight) / croppedHeight);
  }
  // Enlarging: each source pixel covers the block up to the next one's start.
  const bool upscaled = isScaled && scale > 1.0f;
  LOG_DBG("GFX", "Scaling by %f - %s", scale, isScaled ? "scaled" : "not scaled");
  // Dithered images are enlarged before the dither, so the dots are screen-sized; stretching
  // finished dots doubles every few rows and columns into stripes. A file already in the
  // panel's levels (a pre-dithered wallpaper) is smoothed back to grays and dithered again.
  // Falls back on OOM.
  if (upscaled && drawBitmapResampled(bitmap, x, y, cropPixX, cropPixY, scale)) return;

  // Calculate output row size (2 bits per pixel, packed into bytes)
  // IMPORTANT: Use int, not uint8_t, to avoid overflow for images > 1020 pixels wide
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  auto rowScratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(outputRowSize) + rowBytesSize);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate BMP row buffers");
    return;
  }

  auto* outputRow = rowScratch.get();
  auto* rowBytes = rowScratch.get() + outputRowSize;

#if CROSSPOINT_ACCELERATED_IMAGES
  bool canPack = !isScaled;
#ifdef BOARD_HAS_PSRAM
  canPack = canPack && !_grayPairMsb;  // drawPixel also writes that second plane
#endif
  auto packed =
      makeImagePackedWriter(*this, bitmap.getWidth(), x - cropPixX, cropPixX, bitmap.getWidth() - cropPixX, canPack);
#endif
  for (int bmpY = 0; bmpY < (bitmap.getHeight() - cropPixY); bmpY++) {
    // The BMP's (0, 0) is the bottom-left corner (if the height is positive, top-left if negative).
    // Screen's (0, 0) is the top-left corner.
    int screenY = -cropPixY + (bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY);
    int screenYEnd = screenY + 1;
    if (isScaled) {
      if (upscaled) screenYEnd = static_cast<int>(std::floor((screenY + 1) * scale));
      screenY = std::floor(screenY * scale);
      if (!upscaled) screenYEnd = screenY + 1;
    }
    screenY += y;  // the offset should not be scaled
    screenYEnd += y;
    if (screenY >= getScreenHeight()) {
      // Top-down: every later row is lower still. Bottom-up: later rows move up
      // onto the screen, so consume this one and keep going.
      if (bitmap.isTopDown()) break;
      if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) return;
      continue;
    }

    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from bitmap", bmpY);
      return;
    }

    if (screenYEnd <= 0) {
      continue;
    }

    if (bmpY < cropPixY) {
      // Skip the row if it's outside the crop area
      continue;
    }

#if CROSSPOINT_ACCELERATED_IMAGES
    if (packed.writeRow(outputRow, screenY)) continue;
#endif
    for (int bmpX = cropPixX; bmpX < bitmap.getWidth() - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      int screenXEnd = screenX + 1;
      if (isScaled) {
        if (upscaled) screenXEnd = static_cast<int>(std::floor((screenX + 1) * scale));
        screenX = std::floor(screenX * scale);
        if (!upscaled) screenXEnd = screenX + 1;
      }
      screenX += x;  // the offset should not be scaled
      screenXEnd += x;
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenXEnd <= 0) {
        continue;
      }

      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;
      // Which pixels of this block the current pass sets, and to what.
      bool set = false;
      bool state = true;
      if (renderMode == BW && val < 3) {
        set = true;
      } else if (renderMode == GRAYSCALE_LSB || renderMode == GRAYSCALE_MSB) {
        const auto pixel = grayPlanePixel(val, renderMode == GRAYSCALE_MSB, absoluteGrayPlanes);
        set = pixel.write;
        state = pixel.black;
      }
      if (!set) continue;
      const int yEnd = std::min(screenYEnd, getScreenHeight());
      const int xEnd = std::min(screenXEnd, getScreenWidth());
      for (int py = std::max(screenY, 0); py < yEnd; py++) {
        for (int px = std::max(screenX, 0); px < xEnd; px++) drawPixel(px, py, state);
      }
    }
  }

#if CROSSPOINT_ACCELERATED_IMAGES
  packed.flush();
#endif
  const int sourceWidth = bitmap.getWidth() - cropPixX * 2;
  const int sourceHeight = bitmap.getHeight() - cropPixY * 2;
  const int renderedWidth = upscaled   ? static_cast<int>(std::floor(sourceWidth * scale))
                            : isScaled ? static_cast<int>(std::floor((sourceWidth - 1) * scale)) + 1
                                       : sourceWidth;
  const int renderedHeight = upscaled   ? static_cast<int>(std::floor(sourceHeight * scale))
                             : isScaled ? static_cast<int>(std::floor((sourceHeight - 1) * scale)) + 1
                                        : sourceHeight;
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
}

bool GfxRenderer::drawBitmapResampled(const Bitmap& bitmap, const int x, const int y, const int cropPixX,
                                      const int cropPixY, const float scale) const {
  const int srcW = bitmap.getWidth();
  const int srcH = bitmap.getHeight();
  const int firstCol = cropPixX;
  const int lastCol = srcW - cropPixX - 1;
  const int firstRow = cropPixY;
  const int lastRow = srcH - cropPixY - 1;
  if (lastCol < firstCol || lastRow < firstRow) return false;
  const int dstW = static_cast<int>(std::floor((lastCol - firstCol + 1) * scale));
  const int dstH = static_cast<int>(std::floor((lastRow - firstRow + 1) * scale));
  if (dstW <= 0 || dstH <= 0) return false;
  if (!bitmap.setDitherWidth(dstW)) {
    LOG_ERR("GFX", "OOM: dither width %d, stretching dithered rows", dstW);
    return false;
  }

  // One block: two source luminance rows (bilinear pair), the resampled row, its 2bpp packing,
  // the raw file row, and per-column source index + weight. ~6 bytes per screen column.
  const size_t rowBytes = static_cast<size_t>(bitmap.getRowBytes());
  const size_t packed = static_cast<size_t>((dstW + 3) / 4);
  // Dithered files (native levels, or dots the tone probe found) are blurred ([1 2 1] each way)
  // back to grays before the stretch, which takes three more source rows; stretched as they are,
  // their dots beat against the screen grid as stripes.
  const bool redither = bitmap.isPreDithered();
  const size_t ringBytes = redither ? static_cast<size_t>(srcW) * 3 : 0;
  const size_t total = static_cast<size_t>(srcW) * 2 + static_cast<size_t>(dstW) * 4 + packed + rowBytes + ringBytes;
  auto block = makeUniqueNoThrow<uint8_t[]>(total);
  if (!block) {
    LOG_ERR("GFX", "OOM: resample rows (%u bytes)", static_cast<unsigned>(total));
    return false;
  }
  uint8_t* lumPrev = block.get();
  uint8_t* lumCur = lumPrev + srcW;
  uint8_t* lumDst = lumCur + srcW;
  uint8_t* colWeight = lumDst + dstW;
  uint8_t* colIndex = colWeight + dstW;  // uint16_t per column, possibly unaligned: memcpy only
  uint8_t* out = colIndex + static_cast<size_t>(dstW) * 2;
  uint8_t* raw = out + packed;
  uint8_t* ring[3] = {raw + rowBytes, raw + rowBytes + srcW, raw + rowBytes + srcW * 2};
  SdDebugLog::log("GFX", "resample %dx%d->%dx%d redither=%d mode=%d", lastCol - firstCol + 1, lastRow - firstRow + 1,
                  dstW, dstH, redither ? 1 : 0, static_cast<int>(renderMode));

  // Source coordinate of a destination pixel centre, split into a low index and a 0..255 weight
  // toward the next one. Edges clamp to the first/last kept row or column.
  const auto sourceAt = [scale](const int d, const int first, const int last, int& lo, int& weight) {
    const float s = (static_cast<float>(d) + 0.5f) / scale - 0.5f + static_cast<float>(first);
    if (s <= static_cast<float>(first)) {
      lo = first;
      weight = 0;
      return;
    }
    lo = static_cast<int>(s);
    if (lo >= last) {
      lo = last;
      weight = 0;
      return;
    }
    weight = static_cast<int>((s - static_cast<float>(lo)) * 256.0f);
    if (weight > 255) weight = 255;
  };
  for (int dx = 0; dx < dstW; dx++) {
    int lo = 0;
    int w = 0;
    sourceAt(dx, firstCol, lastCol, lo, w);
    const uint16_t idx = static_cast<uint16_t>(lo);
    memcpy(colIndex + dx * 2, &idx, sizeof(idx));
    colWeight[dx] = static_cast<uint8_t>(w);
  }

  const auto emitRow = [&](const int dy, const uint8_t* upper, const uint8_t* lower, const int wy) {
    for (int dx = 0; dx < dstW; dx++) {
      uint16_t sx = 0;
      memcpy(&sx, colIndex + dx * 2, sizeof(sx));
      const int wx = colWeight[dx];
      const int sx1 = sx < lastCol ? sx + 1 : sx;
      const int top = upper[sx] * (256 - wx) + upper[sx1] * wx;
      const int bottom = lower[sx] * (256 - wx) + lower[sx1] * wx;
      lumDst[dx] = static_cast<uint8_t>((top * (256 - wy) + bottom * wy + (1 << 15)) >> 16);
    }
    if (redither) {
      // The file's tones are final: no curve, only the panel's four levels at screen size.
      const bool blueNoise = imageDitherBlueNoise();
      memset(out, 0, packed);
      for (int dx = 0; dx < dstW; dx++) {
        const uint8_t level =
            orderedDither4Level(static_cast<uint8_t>(adjustPixel(lumDst[dx])), dx, dy, blueNoise, X4Tone::None);
        out[dx / 4] |= static_cast<uint8_t>(level << (6 - (dx % 4) * 2));
      }
    } else {
      bitmap.ditherLumRow(lumDst, dstW, out);
    }
    const int screenY = y + dy;
    if (screenY < 0 || screenY >= getScreenHeight()) return;
    const int xEnd = std::min(dstW, getScreenWidth() - x);
    for (int dx = std::max(0, -x); dx < xEnd; dx++) {
      const uint8_t val = out[dx / 4] >> (6 - ((dx * 2) % 8)) & 0x3;
      bool set = false;
      bool state = true;
      if (renderMode == BW && val < 3) {
        set = true;
      } else if (renderMode == GRAYSCALE_LSB || renderMode == GRAYSCALE_MSB) {
        const auto pixel = grayPlanePixel(val, renderMode == GRAYSCALE_MSB, absoluteGrayPlanes);
        set = pixel.write;
        state = pixel.black;
      }
      if (set) drawPixel(x + dx, screenY, state);
    }
  };

  // Rows arrive in file order: top-down files ascend, bottom-up files descend. A destination row
  // is emitted once both of its source rows have been read, so the walk follows the file.
  const bool topDown = bitmap.isTopDown();
  int nextDst = topDown ? 0 : dstH - 1;
  bool havePrev = false;
  // Horizontal [1 2 1] in place, edges clamped.
  const auto blurRow = [srcW](uint8_t* lum) {
    uint8_t left = lum[0];
    for (int i = 0; i < srcW; i++) {
      const uint8_t centre = lum[i];
      const uint8_t right = i + 1 < srcW ? lum[i + 1] : centre;
      lum[i] = static_cast<uint8_t>((left + 2 * centre + right + 2) >> 2);
      left = centre;
    }
  };
  // In redither mode file row i is read into the ring and row i-1 (now with both neighbours)
  // is walked, so the loop runs one extra step to walk the last row.
  for (int i = 0; i < srcH + (redither ? 1 : 0); i++) {
    int fileRow = i;
    if (redither) {
      if (i < srcH) {
        uint8_t* next = ring[i % 3];
        if (bitmap.readRowLum(next, raw) != BmpReaderError::Ok) {
          LOG_ERR("GFX", "Failed to read row %d from bitmap", i);
          break;
        }
        blurRow(next);
      }
      if (i == 0) continue;
      fileRow = i - 1;
      const uint8_t* mid = ring[fileRow % 3];
      const uint8_t* before = fileRow > 0 ? ring[(fileRow - 1) % 3] : mid;
      const uint8_t* after = i < srcH ? ring[i % 3] : mid;
      for (int c = 0; c < srcW; c++) lumCur[c] = static_cast<uint8_t>((before[c] + 2 * mid[c] + after[c] + 2) >> 2);
    } else if (bitmap.readRowLum(lumCur, raw) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from bitmap", i);
      break;
    }
    const int row = topDown ? fileRow : srcH - 1 - fileRow;
    if (row < firstRow || row > lastRow) continue;
    while (topDown ? nextDst < dstH : nextDst >= 0) {
      int lo = 0;
      int wy = 0;
      sourceAt(nextDst, firstRow, lastRow, lo, wy);
      const int hi = wy > 0 ? lo + 1 : lo;
      if (topDown) {
        if (hi != row) break;  // hi > row: wait for it
        emitRow(nextDst, (havePrev && lo != hi) ? lumPrev : lumCur, lumCur, wy);
        nextDst++;
      } else {
        if (lo != row) break;  // lo < row: wait for it
        emitRow(nextDst, lumCur, (havePrev && lo != hi) ? lumPrev : lumCur, wy);
        nextDst--;
      }
    }
    std::swap(lumPrev, lumCur);
    havePrev = true;
  }

  preserveImagePolarity(x, y, std::min(dstW, getScreenWidth() - x), std::min(dstH, getScreenHeight() - y));
  return true;
}

void GfxRenderer::drawBitmap1Bit(const Bitmap& bitmap, const int x, const int y, const int maxWidth,
                                 const int maxHeight) const {
  float scale = 1.0f;
  bool isScaled = false;
  if (maxWidth > 0 && bitmap.getWidth() > maxWidth) {
    scale = static_cast<float>(maxWidth) / static_cast<float>(bitmap.getWidth());
    isScaled = true;
  }
  if (maxHeight > 0 && bitmap.getHeight() > maxHeight) {
    scale = std::min(scale, static_cast<float>(maxHeight) / static_cast<float>(bitmap.getHeight()));
    isScaled = true;
  }

  // For 1-bit BMP, output is still 2-bit packed (for consistency with readNextRow)
  const int outputRowSize = (bitmap.getWidth() + 3) / 4;
  const auto rowBytesSize = static_cast<size_t>(bitmap.getRowBytes());
  auto rowScratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(outputRowSize) + rowBytesSize);
  if (!rowScratch) {
    LOG_ERR("GFX", "!! Failed to allocate 1-bit BMP row buffers");
    return;
  }

  auto* outputRow = rowScratch.get();
  auto* rowBytes = rowScratch.get() + outputRowSize;

  // --- Byte-wise fast path ---------------------------------------------------------------
  // drawPixel costs a rotate call, two bounds checks and a read-modify-write PER PIXEL --
  // ~2.6us on an ESP32-C3, measured as 189ms for one 210x350 cover. A 1-bit source only ever
  // ADDS black (white pixels are left alone), so a whole byte of pixels can be cleared in a
  // single masked write, and a partial group needs no validity mask: bits we do not own are
  // simply never set in the mask.
  //
  // Two orientations qualify, and they pack along different axes:
  //   LandscapeCounterClockwise is the identity map, so a source row IS a panel row and the
  //     mask is built across x.
  //   Portrait maps phyX = y (see rotateCoordinates), so eight consecutive source ROWS at one
  //     x share a single panel byte; the mask is built down y and flushed when the byte
  //     column changes.
  // Everything else -- the other two orientations, any scaling, grayscale strip rendering, a
  // missing framebuffer, or an image reaching outside the screen -- keeps the general loop.
  const bool fastEligible = !isScaled && !_stripActive && hasFrameBuffer() && x >= 0 && y >= 0 &&
                            x + bitmap.getWidth() <= getScreenWidth() && y + bitmap.getHeight() <= getScreenHeight();
  const bool identityFast = fastEligible && orientation == LandscapeCounterClockwise;

  // Portrait accumulates one mask byte per source column before flushing. Allocation failure
  // is not an error: the general loop below runs instead.
  std::unique_ptr<uint8_t[]> pending;
  if (fastEligible && orientation == Portrait) pending = makeUniqueNoThrow<uint8_t[]>(bitmap.getWidth());
  const bool portraitFast = pending != nullptr;
  int pendingByteCol = -1;

  const auto flushPending = [&]() {
    if (pendingByteCol < 0) return;
    for (int bx = 0; bx < bitmap.getWidth(); bx++) {
      const uint8_t mask = pending[bx];
      if (mask == 0) continue;
      const uint32_t idx =
          static_cast<uint32_t>(panelHeight - 1 - (x + bx)) * panelWidthBytes + static_cast<uint32_t>(pendingByteCol);
      frameBuffer[idx] &= static_cast<uint8_t>(~mask);
      pending[bx] = 0;
    }
    pendingByteCol = -1;
  };

  for (int bmpY = 0; bmpY < bitmap.getHeight(); bmpY++) {
    // Read rows sequentially using readNextRow
    if (bitmap.readNextRow(outputRow, rowBytes) != BmpReaderError::Ok) {
      LOG_ERR("GFX", "Failed to read row %d from 1-bit bitmap", bmpY);
      return;
    }

    // Calculate screen Y based on whether BMP is top-down or bottom-up
    const int bmpYOffset = bitmap.isTopDown() ? bmpY : bitmap.getHeight() - 1 - bmpY;
    int screenY = y + (isScaled ? static_cast<int>(std::floor(bmpYOffset * scale)) : bmpYOffset);
    if (screenY >= getScreenHeight()) {
      continue;  // Continue reading to keep row counter in sync
    }
    if (screenY < 0) {
      continue;
    }

    if (portraitFast) {
      // A bottom-up BMP walks y downward, so "the byte column changed" is the flush trigger
      // rather than a fixed group of eight reads -- correct for either row order and for any
      // destination y, aligned or not.
      const int byteCol = screenY >> 3;
      if (byteCol != pendingByteCol) {
        flushPending();
        pendingByteCol = byteCol;
      }
      const auto bit = static_cast<uint8_t>(1u << (7 - (screenY & 7)));
      for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
        const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;
        if (val < 3) pending[bmpX] |= bit;
      }
      continue;
    }

    if (identityFast) {
      const uint32_t rowBase = static_cast<uint32_t>(screenY) * panelWidthBytes;
      uint8_t mask = 0;
      int currentByte = -1;
      for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
        const int phyX = x + bmpX;
        const int byteIndex = phyX >> 3;
        if (byteIndex != currentByte) {
          if (mask != 0) frameBuffer[rowBase + currentByte] &= static_cast<uint8_t>(~mask);
          currentByte = byteIndex;
          mask = 0;
        }
        const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;
        if (val < 3) mask |= static_cast<uint8_t>(1u << (7 - (phyX & 7)));
      }
      if (mask != 0) frameBuffer[rowBase + currentByte] &= static_cast<uint8_t>(~mask);
      continue;
    }

    for (int bmpX = 0; bmpX < bitmap.getWidth(); bmpX++) {
      int screenX = x + (isScaled ? static_cast<int>(std::floor(bmpX * scale)) : bmpX);
      if (screenX >= getScreenWidth()) {
        break;
      }
      if (screenX < 0) {
        continue;
      }

      // Get 2-bit value (result of readNextRow quantization)
      const uint8_t val = outputRow[bmpX / 4] >> (6 - ((bmpX * 2) % 8)) & 0x3;

      // For 1-bit source: 0 or 1 -> map to black (0,1,2) or white (3)
      // val < 3 means black pixel (draw it)
      if (val < 3) {
        drawPixel(screenX, screenY, true);
      }
      // White pixels (val == 3) are not drawn (leave background)
    }
  }
  flushPending();  // portrait fast path: the last byte column is still pending

  const int renderedWidth =
      isScaled ? static_cast<int>(std::floor((bitmap.getWidth() - 1) * scale)) + 1 : bitmap.getWidth();
  const int renderedHeight =
      isScaled ? static_cast<int>(std::floor((bitmap.getHeight() - 1) * scale)) + 1 : bitmap.getHeight();
  preserveImagePolarity(x, y, renderedWidth, renderedHeight);
}

// Flip every bit of the rendered image rect. The panel driver inverts the whole frame
// on the way out in night mode, so pre-inverting the image here cancels that out and
// the image lands on the panel in its original polarity.
void GfxRenderer::preserveImagePolarity(const int x, const int y, const int width, const int height) const {
  if ((renderMode != BW && !absoluteGrayPlanes) || !display.isInverted() || _stripActive || !frameBuffer ||
      width <= 0 || height <= 0) {
    return;
  }

  int ax, ay, bx, by;
  rotateCoordinates(orientation, x, y, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x + width - 1, y + height - 1, &bx, &by, panelWidth, panelHeight);

  const int left = std::max(0, std::min(ax, bx));
  const int right = std::min(static_cast<int>(panelWidth) - 1, std::max(ax, bx));
  const int top = std::max(0, std::min(ay, by));
  const int bottom = std::min(static_cast<int>(panelHeight) - 1, std::max(ay, by));
  if (left > right || top > bottom) return;

  for (int row = top; row <= bottom; row++) {
    uint8_t* rowData = frameBuffer + static_cast<uint32_t>(row) * panelWidthBytes;
    int col = left;
    // Leading partial byte, then whole bytes, then the trailing partial byte.
    while (col <= right && (col & 7) != 0) {
      rowData[col >> 3] ^= static_cast<uint8_t>(0x80U >> (col & 7));
      col++;
    }
    while (col + 7 <= right) {
      rowData[col >> 3] ^= 0xFF;
      col += 8;
    }
    while (col <= right) {
      rowData[col >> 3] ^= static_cast<uint8_t>(0x80U >> (col & 7));
      col++;
    }
  }
}

void GfxRenderer::fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state) const {
  if (numPoints < 3) return;

  // Find bounding box
  int minY = yPoints[0], maxY = yPoints[0];
  for (int i = 1; i < numPoints; i++) {
    if (yPoints[i] < minY) minY = yPoints[i];
    if (yPoints[i] > maxY) maxY = yPoints[i];
  }

  // Clip to screen
  if (minY < 0) minY = 0;
  if (maxY >= getScreenHeight()) maxY = getScreenHeight() - 1;

  // Allocate node buffer for scanline algorithm
  auto nodeX = makeUniqueNoThrow<int[]>(numPoints);
  if (!nodeX) {
    LOG_ERR("GFX", "!! Failed to allocate polygon node buffer");
    return;
  }

  // Scanline fill algorithm
  for (int scanY = minY; scanY <= maxY; scanY++) {
    int nodes = 0;

    // Find all intersection points with edges
    int j = numPoints - 1;
    for (int i = 0; i < numPoints; i++) {
      if ((yPoints[i] < scanY && yPoints[j] >= scanY) || (yPoints[j] < scanY && yPoints[i] >= scanY)) {
        // Calculate X intersection using fixed-point to avoid float
        int dy = yPoints[j] - yPoints[i];
        if (dy != 0) {
          nodeX[nodes++] = xPoints[i] + (scanY - yPoints[i]) * (xPoints[j] - xPoints[i]) / dy;
        }
      }
      j = i;
    }

    // Sort nodes by X
    std::sort(nodeX.get(), nodeX.get() + nodes);

    // Fill between pairs of nodes
    for (int i = 0; i < nodes - 1; i += 2) {
      int startX = nodeX[i];
      int endX = nodeX[i + 1];

      // Clip to screen
      if (startX < 0) startX = 0;
      if (endX >= getScreenWidth()) endX = getScreenWidth() - 1;

      // Draw horizontal line
      for (int x = startX; x <= endX; x++) {
        drawPixel(x, scanY, state);
      }
    }
  }
}

// For performance measurement (using static to allow "const" methods)
static unsigned long start_ms = 0;

void GfxRenderer::clearScreen(const uint8_t color) const {
  start_ms = millis();
  if (_stripActive) {
    // Clear only the active band's scratch, not the shared framebuffer.
    memset(_stripBuf, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
#ifdef BOARD_HAS_PSRAM
    if (_grayPairMsb) memset(_grayPairMsb, color, static_cast<size_t>(panelWidthBytes) * _stripRows);
#endif
    return;
  }
  display.clearScreen(color);
}

void GfxRenderer::beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const {
  // Band is caller-guaranteed in-bounds (the reader's grayscale loop computes
  // it); assert catches future misuse in debug before it mis-renders or wraps
  // the downstream uint16_t cast in writeGrayscalePlaneStrip.
  assert(scratch != nullptr && stripRows > 0 && stripY0 >= 0 && stripY0 <= static_cast<int>(panelHeight) - stripRows);
  _stripBuf = scratch;
  _stripY0 = stripY0;
  _stripRows = stripRows;
  _stripActive = true;
}

#ifdef BOARD_HAS_PSRAM
void GfxRenderer::beginGrayPairTarget(uint8_t* lsb, uint8_t* msb, int rows) const {
  assert(msb != nullptr && msb != lsb && renderMode == GRAYSCALE_LSB);
  beginStripTarget(lsb, 0, rows);
  _grayPairMsb = msb;
}
#endif

void GfxRenderer::endStripTarget() const {
#ifdef BOARD_HAS_PSRAM
  _grayPairMsb = nullptr;
#endif
  _stripActive = false;
  _stripBuf = nullptr;
  _stripY0 = 0;
  _stripRows = 0;
}

bool GfxRenderer::glyphIntersectsStrip(int x0, int y0, int x1, int y1) const {
  if (!_stripActive) {
    return true;
  }
  // Rotate the two opposite bbox corners to physical coords. For 90-degree
  // orientations the physical bbox stays axis-aligned, so min/max of the two
  // rotated corners' Y bounds the glyph's physical y-extent.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x0, y0, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x1, y1, &bx, &by, panelWidth, panelHeight);
  const int minY = ay < by ? ay : by;
  const int maxY = ay > by ? ay : by;
  return !(maxY < _stripY0 || minY >= _stripY0 + _stripRows);
}

unsigned long GfxRenderer::deepCleanPanel(const uint8_t cycles) const {
  const unsigned long startMs = millis();
  // Zeroed before the clean, not after: the clean's own passes then land in the fresh window and
  // the counts a caller logs before calling still describe the session that preceded it.
  for (uint16_t& count : paintCounts_) count = 0;
  windowPaints_ = 0;
  railsMs_ = 0;
  parkCount_ = 0;
  if (panelPoweredSinceMs_ != 0) panelPoweredSinceMs_ = millis();
  for (uint8_t i = 0; i < cycles; i++) {
    // Per-phase durations, not just the total: a FULL that returns far short of its
    // waveform's cost never drove the panel, and a total alone cannot tell that from a
    // clean that ran and was simply too weak.
    // Black phase: FULL, an absolute waveform on every controller, so against an all-black
    // target every pixel is driven to black whatever the panel held.
    clearScreen(0x00);  // 0x00 = all black (clearScreen memsets the 1bpp buffer; 0xFF is white)
    unsigned long phaseMs = millis();
    displayBuffer(HalDisplay::FULL_REFRESH);
    SdDebugLog::log("GFX", "deepclean cycle=%u black mode=FULL ms=%lu", static_cast<unsigned>(i), millis() - phaseMs);

    // White phase. What HALF drives depends on the controller:
    //   * UC8279 (X4 Pro): OLD = ~target, so every pixel takes a real black->white swing
    //     (Uc8279X4Driver.cpp, the `scrub` branch). A white-seed GC against a white target
    //     would redraw nothing.
    //   * UC8253 (X3): HalDisplay turns HALF into a forced full sync, the OEM _full bank
    //     against the frame actually on the glass, so every pixel transitions from black.
    //   * SSD1677 (X4): HALF is the OTP waveform at a forced 90 C temperature, about half
    //     the drive of FULL, and leaves a ghost behind. The X4 runs FULL here instead.
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_PAPERMONO
    constexpr bool ssd1677Build = false;
#else
    constexpr bool ssd1677Build = true;
#endif
    const bool fullWhite = ssd1677Build && !isX3();
    clearScreen(0xFF);
    phaseMs = millis();
    displayBuffer(fullWhite ? HalDisplay::FULL_REFRESH : HalDisplay::HALF_REFRESH);
    SdDebugLog::log("GFX", "deepclean cycle=%u white mode=%s ms=%lu", static_cast<unsigned>(i),
                    fullWhite ? "FULL" : "HALF", millis() - phaseMs);
  }
  // Duration is the tuning knob: if residue survives N cycles we raise N, and the
  // cost of doing so has to stay visible in the log.
  const unsigned long elapsedMs = millis() - startMs;
  LOG_INF("GFX", "deepCleanPanel: %u cycles in %lu ms", static_cast<unsigned>(cycles), elapsedMs);
  return elapsedMs;
}

void GfxRenderer::invertScreen() const {
  for (uint32_t i = 0; i < frameBufferSize; i++) {
    frameBuffer[i] = ~frameBuffer[i];
  }
}

void GfxRenderer::promoteNextRefresh(const HalDisplay::RefreshMode mode, const char* reason) const {
  promotedRefreshPending_ = true;
  promotedRefresh_ = mode;
  if (reason == nullptr) {
    promotedRefreshReason_[0] = '\0';
    return;
  }
  strncpy(promotedRefreshReason_, reason, PROMOTED_REASON_MAX - 1);
  promotedRefreshReason_[PROMOTED_REASON_MAX - 1] = '\0';
}

HalDisplay::RefreshMode GfxRenderer::applyPromotedRefresh(const HalDisplay::RefreshMode refreshMode) const {
  if (!promotedRefreshPending_) return refreshMode;
  promotedRefreshPending_ = false;
  // Upgrade only. A paint that already asked for more than FAST (the sleep deep clean's
  // black FULL, a cover's HALF) keeps its own waveform; the screen-entry scrub armed just
  // before it would otherwise replace that with a weaker one.
  return refreshMode == HalDisplay::FAST_REFRESH ? promotedRefresh_ : refreshMode;
}

// Upgrade the paint that ENDS a long dwell, so the bias the held frame built is driven out in the
// shape it was built in. Only FAST is upgraded: every other mode already drives at least this
// hard, and an explicit promotion is a deliberate manual clear that must not be second-guessed.
//
// SCRUB, not HALF: both map to the driver's Half (HalDisplay.cpp:52-56), but SCRUB skips the
// X3 requestResync() that HALF fires, which costs three panel passes -- 3203ms against 437ms.
// This runs unattended on every screen, so it must not carry that.
bool GfxRenderer::dwellScrubDue() const {
  if (lastPaintMs_ == 0) return false;
  if (millis() - lastPaintMs_ >= DWELL_SCRUB_MS) return true;
  return cleanGapScrub_ && millis() - lastCleanPaintMs_ >= CLEAN_GAP_SCRUB_MS;
}

HalDisplay::RefreshMode GfxRenderer::applyDwellScrub(const HalDisplay::RefreshMode refreshMode) const {
  if (refreshMode != HalDisplay::FAST_REFRESH || lastPaintMs_ == 0) return refreshMode;
  const unsigned long heldMs = millis() - lastPaintMs_;
  const unsigned long sinceCleanMs = millis() - lastCleanPaintMs_;
  if (heldMs < DWELL_SCRUB_MS) {
    if (nightFastScrubEvery_ > 0 && display.isInverted() && fastSinceClean_ + 1 >= nightFastScrubEvery_) {
      SdDebugLog::log("GFX", "night-count scrub fastSinceClean=%u ink=%d%%", static_cast<unsigned>(fastSinceClean_),
                      frameInkPercent());
      return HalDisplay::SCRUB_REFRESH;
    }
    if (!cleanGapScrub_ || sinceCleanMs < CLEAN_GAP_SCRUB_MS) return refreshMode;
    SdDebugLog::log("GFX", "clean-gap scrub sinceCleanMs=%lu paintsFast=%u inverted=%u ink=%d%%", sinceCleanMs,
                    static_cast<unsigned>(paintCounts_[HalDisplay::FAST_REFRESH]), display.isInverted() ? 1u : 0u,
                    frameInkPercent());
    return HalDisplay::SCRUB_REFRESH;
  }
  // ink is the shape being driven out, and it is read BEFORE the paint, so it describes the
  // OUTGOING frame -- the one that did the imprinting.
  SdDebugLog::log("GFX", "dwell scrub heldMs=%lu inverted=%u ink=%d%%", heldMs, display.isInverted() ? 1u : 0u,
                  frameInkPercent());
  return HalDisplay::SCRUB_REFRESH;
}

void GfxRenderer::displayBuffer(HalDisplay::RefreshMode refreshMode) const {
  auto elapsed = millis() - start_ms;
  LOG_DBG("GFX", "Time = %lu ms from clearScreen to displayBuffer", elapsed);
  // A promotion is always a manual ghost clear (ScreenRefresh.h, the control centre's refresh
  // tile). Remembered across the paint so the trace below can report it.
  const bool promoted = promotedRefreshPending_;
  const HalDisplay::RefreshMode asked = refreshMode;
  HalDisplay::RefreshMode mode = applyDwellScrub(applyPromotedRefresh(refreshMode));
  if (forceCleanRefreshOnce_) {
    // Precedence when both one-shots are armed: this one wins, because it is the
    // device-proven X3 path below and the promoted mode has already been consumed
    // above, so it cannot leak into a later, unrelated paint.
    // SCRUB, not HALF: every caller of forceCleanRefreshNextPaint() is erasing a popup or toast
    // this code drew a moment ago (main.cpp:684, DictionaryDefinitionActivity.cpp:267/918,
    // DictionaryWordSelectActivity.cpp:1184/1269) — none is a cover-image transition, which is
    // what the X3 forced resync on HALF exists for (0a57c0a5). Asking for HALF here bought a
    // three-pass deep sync: the dictionary's first paint measured display=3203ms against 437ms
    // for every later paint in the same activity. SCRUB drives every pixel from scratch exactly
    // as HALF does, in one pass. Explicit displayBuffer(HALF_REFRESH) callers are unaffected.
    mode = HalDisplay::SCRUB_REFRESH;  // clear ghosting once (e.g. first paint after silent reboot)
    forceCleanRefreshOnce_ = false;
  }
  const unsigned long paintStartMs = millis();
  display.displayBuffer(mode, fadingFix);
  notePaint(mode);
  // Every slow paint, promoted or not: which mode it ran and what was asked for. EEGO A4 logs
  // every paint while its Page Speed Test is being tuned.
  if (!promoted && (BoardConfig::isEegoA4() || millis() - paintStartMs >= 800)) {
    SdDebugLog::log("GFX", "slow paint mode=%s asked=%s ms=%lu inverted=%u", refreshModeName(mode),
                    refreshModeName(asked), millis() - paintStartMs, display.isInverted() ? 1u : 0u);
  }
  if (promoted) {
    // Duration is the load-bearing field: a HALF that returns in a FAST's time never ran the
    // GC waveform, and no other evidence of that exists after the fact. inverted+ink say which
    // polarity regime produced it -- a white-seed FULL strands the minority population in the
    // no-transition cell, which under night mode IS the page shape.
    SdDebugLog::log("GFX", "refresh promoted mode=%s asked=%s why=%s ms=%lu inverted=%u ink=%d%%",
                    refreshModeName(mode), refreshModeName(asked),
                    promotedRefreshReason_[0] ? promotedRefreshReason_ : "-", millis() - paintStartMs,
                    display.isInverted() ? 1u : 0u, frameInkPercent());
  }
}

// Panel-activation history. Recorded after the activation, so lastPaintMs_ is when the frame
// reached the glass rather than when the call started -- the sleep trace reads it as "how long
// has this image been held", and a 1.5 s waveform is not part of that hold.
void GfxRenderer::notePaint(const HalDisplay::RefreshMode mode, const bool windowed) const {
  lastPaintMs_ = millis();
  paintSerial_++;
  // The first paint after boot starts the clean-gap clock even when it is FAST: boot and wake
  // both put a fully driven frame on the glass first.
  if (mode != HalDisplay::FAST_REFRESH || lastCleanPaintMs_ == 0) lastCleanPaintMs_ = lastPaintMs_;
  if (!windowed) {
    if (mode != HalDisplay::FAST_REFRESH) {
      fastSinceClean_ = 0;
    } else if (fastSinceClean_ != UINT16_MAX) {
      fastSinceClean_++;
    }
  }
  // An activation always leaves the rails up on panels that do not power down per refresh; the
  // ones that do report it by being parked already, and their next paint just restarts the clock.
  if (panelPoweredSinceMs_ == 0) panelPoweredSinceMs_ = lastPaintMs_;
  if (windowed) {
    if (windowPaints_ != UINT16_MAX) windowPaints_++;
    return;
  }
  const size_t idx = static_cast<size_t>(mode);
  if (idx < sizeof(paintCounts_) / sizeof(paintCounts_[0]) && paintCounts_[idx] != UINT16_MAX) {
    paintCounts_[idx]++;
  }
  PanelDoseTrace::Kind kind = PanelDoseTrace::Fast;
  switch (mode) {
    case HalDisplay::SCRUB_REFRESH:
      kind = PanelDoseTrace::Scrub;
      break;
    case HalDisplay::HALF_REFRESH:
      kind = PanelDoseTrace::Half;
      break;
    case HalDisplay::FULL_REFRESH:
      kind = PanelDoseTrace::Full;
      break;
    default:
      break;
  }
  doseTrace_.notePaint(frameBuffer, panelWidthBytes, panelHeight, kind, railsMs());
}

void GfxRenderer::logDoseTrace(const char* why) const {
  doseTrace_.dump(why, panelWidthBytes, panelHeight, static_cast<int>(orientation), railsMs());
}

unsigned long GfxRenderer::msSinceLastPaint() const { return lastPaintMs_ ? millis() - lastPaintMs_ : 0; }

// Park the panel's analog domain. The image stays: e-ink holds without power. What goes away is
// the standing bias across a static frame, which is what sets image retention -- on the UC8279
// the DC-DC would otherwise stay energised from the first paint after boot until deep sleep,
// because powerOnIfNeeded() skips PON while the screen is already on and POF is issued only for
// an explicit turn-off or at sleep.
//
// No-op on panels whose driver does not override controllerIdle(), and on those that already
// power down after every refresh (fadingFix): they are parked the moment the waveform ends, so
// panelPoweredSinceMs_ is the only thing this still has to settle.
void GfxRenderer::parkPanelIdle() const {
  if (panelPoweredSinceMs_ == 0) return;
  const unsigned long now = millis();
  railsMs_ += now - panelPoweredSinceMs_;
  panelPoweredSinceMs_ = 0;
  if (parkCount_ != UINT16_MAX) parkCount_++;
  display.controllerIdle();
}

unsigned long GfxRenderer::railsMs() const {
  return panelPoweredSinceMs_ ? railsMs_ + (millis() - panelPoweredSinceMs_) : railsMs_;
}

uint16_t GfxRenderer::paintCount(const HalDisplay::RefreshMode mode) const {
  const size_t idx = static_cast<size_t>(mode);
  return idx < sizeof(paintCounts_) / sizeof(paintCounts_[0]) ? paintCounts_[idx] : 0;
}

int GfxRenderer::frameInkPercent() const {
  if (!frameBuffer || frameBufferSize == 0) return 0;
  // 0 bits are black (clearScreen(0x00) is black), so count the zeroes.
  uint32_t blackBits = 0;
  for (uint32_t i = 0; i < frameBufferSize; i++) {
    blackBits += __builtin_popcount(static_cast<uint8_t>(~frameBuffer[i]));
  }
  return static_cast<int>((blackBits * 100ULL) / (static_cast<uint64_t>(frameBufferSize) * 8));
}

// Every board takes the guarded path: the SSD1677 raw window drive (X4, X4 Pro, EEGO) banded a
// pressed button in day mode and left the controller's old plane stale outside the window, so the
// next full FAST paint ghosted the previous screen.
void GfxRenderer::displayWindowRegion(int lx, int ly, int lw, int lh) const { displayFastWindow(lx, ly, lw, lh); }

// Panels whose FAST window leaves pixels outside it undriven: the X3 (UC8253, PTIN/PTOUT), the
// X4 Pro (UC8279 scan limit) and the EEGO A4 (UC8279C held-black LUT). Unchanged pixels then take
// no top-up drive, which a page held through a gloss-box session otherwise built into a ghost. The
// SSD1677 window path is not used: it produced alternating transition failures on consecutive
// partial refreshes.
static bool panelWindowCapable() {
  switch (BoardConfig::ACTIVE.displayController) {
    case BoardConfig::DisplayController::UC8253:
    case BoardConfig::DisplayController::UC8279:
    case BoardConfig::DisplayController::UC8279C:
      return true;
    case BoardConfig::DisplayController::UC8179:
      return BoardConfig::isX4Pro() || BoardConfig::isX4Classic();
    default:
      return false;
  }
}

void GfxRenderer::displayFastWindow(const int lx, const int ly, const int lw, const int lh) const {
  const bool windowCapable = panelWindowCapable();
  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, lx, ly, lw, lh, panelWidth, panelHeight);
  if (!windowCapable || !mem.valid || promotedRefreshPending_ || forceCleanRefreshOnce_ || dwellScrubDue() ||
      display.isInverted()) {
    displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }
  display.displayWindow(mem.x, mem.y, mem.w, mem.h);
  notePaint(HalDisplay::FAST_REFRESH, /*windowed=*/true);
}

void GfxRenderer::displayBufferAsync(HalDisplay::RefreshMode refreshMode) const {
  const bool promoted = promotedRefreshPending_;
  refreshMode = applyDwellScrub(applyPromotedRefresh(refreshMode));
  if (promoted) {
    // No duration here: the async paint has not finished when this returns. Night mode always
    // lands on the blocking path above (FreeInkDisplay redirects while inverted), so the timed
    // trace is the one that covers the ghosting case.
    SdDebugLog::log("GFX", "refresh promoted async mode=%s why=%s inverted=%u ink=%d%%", refreshModeName(refreshMode),
                    promotedRefreshReason_[0] ? promotedRefreshReason_ : "-", display.isInverted() ? 1u : 0u,
                    frameInkPercent());
  }
  // The async path has no turn-off-screen hook, which the sunlight fading fix
  // relies on; keep those users on the blocking path.
  if (fadingFix) {
    display.displayBuffer(refreshMode, fadingFix);
    notePaint(refreshMode);
    return;
  }
  display.displayBufferAsync(refreshMode);
  notePaint(refreshMode);
}

void GfxRenderer::waitRefreshComplete() const { display.waitRefreshComplete(); }

bool GfxRenderer::supportsAsyncRefresh() const { return !fadingFix && display.supportsAsyncRefresh(); }

bool GfxRenderer::supportsAsyncGrayscaleBase() const { return !fadingFix && display.supportsAsyncGrayscaleBase(); }

size_t GfxRenderer::readFramebufferRegion(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t* dst,
                                          size_t dstCapacity) const {
  if (dst == nullptr || w == 0 || h == 0) return 0;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return 0;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8
  const size_t needed = rowBytes * mem.h;
  if (needed > dstCapacity) return 0;

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    uint8_t* dstRow = dst + (static_cast<size_t>(row) * rowBytes);
    memcpy(dstRow, srcRow, rowBytes);
  }
  return needed;
}

void GfxRenderer::writeFramebufferRegion(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t* src) {
  if (src == nullptr || w == 0 || h == 0) return;

  const AlignedMemRect mem = screenRectToAlignedMemRect(orientation, x, y, w, h, panelWidth, panelHeight);
  if (!mem.valid) return;

  const size_t rowBytes = mem.w / 8;  // exact: mem.w is a multiple of 8

  for (uint16_t row = 0; row < mem.h; ++row) {
    const uint8_t* srcRow = src + (static_cast<size_t>(row) * rowBytes);
    uint8_t* dstRow = frameBuffer + (static_cast<uint32_t>(mem.y + row) * panelWidthBytes) + (mem.x / 8);
    memcpy(dstRow, srcRow, rowBytes);
  }
}

std::string GfxRenderer::truncatedText(const int fontId, const char* text, const int maxWidth,
                                       const EpdFontFamily::Style style) const {
  if (!text || maxWidth <= 0) return "";

  std::string item = text;
  // U+2026 HORIZONTAL ELLIPSIS (UTF-8: 0xE2 0x80 0xA6)
  const char* ellipsis = "\xe2\x80\xa6";
  int textWidth = getTextWidth(fontId, item.c_str(), style);
  if (textWidth <= maxWidth) {
    // Text fits, return as is
    return item;
  }

  // Longest codepoint prefix k whose "prefix + ellipsis" is narrower than maxWidth, by binary
  // search. Width grows with k, so this finds the same k as trimming one codepoint at a time,
  // in ~log2(n) measures instead of up to n. Each measure walks the whole candidate string, so
  // the linear trim was quadratic, and a long CJK filename paid it on every list repaint.
  // The full string (k = n) is known not to fit, so the answer lies in [0, n-1].
  const auto prefixBytes = [&item](int codepoints) {
    size_t pos = 0;
    for (int seen = 0; pos < item.size(); ++pos) {
      if ((static_cast<unsigned char>(item[pos]) & 0xC0) != 0x80 && seen++ == codepoints) break;
    }
    return pos;
  };
  int count = 0;
  for (const char c : item) {
    if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++count;
  }
  int lo = 0;
  int hi = count - 1;
  std::string candidate;
  while (lo < hi) {
    const int mid = (lo + hi + 1) / 2;
    candidate.assign(item, 0, prefixBytes(mid));
    candidate += ellipsis;
    if (getTextWidth(fontId, candidate.c_str(), style) < maxWidth) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }

  if (lo == 0) return ellipsis;
  item.resize(prefixBytes(lo));
  return item + ellipsis;
}

std::vector<std::string> GfxRenderer::wrappedText(const int fontId, const char* text, const int maxWidth,
                                                  const int maxLines, const EpdFontFamily::Style style) const {
  std::vector<std::string> lines;

  if (!text || maxWidth <= 0 || maxLines <= 0) return lines;

  std::string remaining = text;
  std::string currentLine;

  while (!remaining.empty()) {
    if (static_cast<int>(lines.size()) == maxLines - 1) {
      // Last available line: combine any word already started on this line with
      // the rest of the text, then let truncatedText fit it with an ellipsis.
      std::string lastContent = currentLine.empty() ? remaining : currentLine + " " + remaining;
      lines.push_back(truncatedText(fontId, lastContent.c_str(), maxWidth, style));
      return lines;
    }

    // Find next word
    size_t spacePos = remaining.find(' ');
    std::string word;

    if (spacePos == std::string::npos) {
      word = remaining;
      remaining.clear();
    } else {
      word = remaining.substr(0, spacePos);
      remaining.erase(0, spacePos + 1);
    }

    std::string testLine = currentLine.empty() ? word : currentLine + " " + word;

    if (getTextWidth(fontId, testLine.c_str(), style) <= maxWidth) {
      currentLine = testLine;
    } else {
      if (!currentLine.empty()) {
        lines.push_back(currentLine);
        // If the carried-over word itself exceeds maxWidth, truncate it and
        // push it as a complete line immediately — storing it in currentLine
        // would allow a subsequent short word to be appended after the ellipsis.
        if (getTextWidth(fontId, word.c_str(), style) > maxWidth) {
          lines.push_back(truncatedText(fontId, word.c_str(), maxWidth, style));
          currentLine.clear();
          if (static_cast<int>(lines.size()) >= maxLines) return lines;
        } else {
          currentLine = word;
        }
      } else {
        // Single word wider than maxWidth: truncate and stop to avoid complicated
        // splitting rules (different between languages). Results in an aesthetically
        // pleasing end.
        lines.push_back(truncatedText(fontId, word.c_str(), maxWidth, style));
        return lines;
      }
    }
  }

  if (!currentLine.empty() && static_cast<int>(lines.size()) < maxLines) {
    lines.push_back(currentLine);
  }

  return lines;
}

// Note: Internal driver treats screen in command orientation; this library exposes a logical orientation
int GfxRenderer::getScreenWidth() const { return getScreenWidth(orientation); }

int GfxRenderer::getScreenWidth(const Orientation o) const {
  switch (o) {
    case Portrait:
    case PortraitInverted:
      // 480px wide in portrait logical coordinates
      return panelHeight;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 800px wide in landscape logical coordinates
      return panelWidth;
  }
  return panelHeight;
}

int GfxRenderer::getScreenHeight() const { return getScreenHeight(orientation); }

int GfxRenderer::getScreenHeight(const Orientation o) const {
  switch (o) {
    case Portrait:
    case PortraitInverted:
      // 800px tall in portrait logical coordinates
      return panelWidth;
    case LandscapeClockwise:
    case LandscapeCounterClockwise:
      // 480px tall in landscape logical coordinates
      return panelHeight;
  }
  return panelWidth;
}

void GfxRenderer::tapToLogical(float nx, float ny, int& outX, int& outY) const {
  tapToLogical(nx, ny, outX, outY, orientation);
}

void GfxRenderer::tapToLogical(float nx, float ny, int& outX, int& outY, const Orientation o) const {
  int phyX = static_cast<int>(nx * panelWidth);
  int phyY = static_cast<int>(ny * panelHeight);
  if (phyX < 0) phyX = 0;
  if (phyX > panelWidth - 1) phyX = panelWidth - 1;
  if (phyY < 0) phyY = 0;
  if (phyY > panelHeight - 1) phyY = panelHeight - 1;

  switch (o) {
    case Portrait:
      outX = panelHeight - 1 - phyY;
      outY = phyX;
      break;
    case PortraitInverted:
      outX = phyY;
      outY = panelWidth - 1 - phyX;
      break;
    case LandscapeClockwise:
      outX = panelWidth - 1 - phyX;
      outY = panelHeight - 1 - phyY;
      break;
    case LandscapeCounterClockwise:
    default:
      outX = phyX;
      outY = phyY;
      break;
  }
}

// Translate a logical rect through rotateCoordinates and take the bounding
// box of its four corners on the physical panel. Output coords are inclusive
// and clamped. Returns false if the rect ends up fully off-panel.
static bool logicalRectToPhysicalBounds(GfxRenderer::Orientation orientation, int lx, int ly, int lw, int lh,
                                        uint16_t panelWidth, uint16_t panelHeight, int* outX0, int* outY0, int* outX1,
                                        int* outY1) {
  if (lw <= 0 || lh <= 0) return false;
  int minX = INT32_MAX;
  int minY = INT32_MAX;
  int maxX = INT32_MIN;
  int maxY = INT32_MIN;
  const int corners[4][2] = {{lx, ly}, {lx + lw - 1, ly}, {lx, ly + lh - 1}, {lx + lw - 1, ly + lh - 1}};
  for (auto& c : corners) {
    int phyX;
    int phyY;
    rotateCoordinates(orientation, c[0], c[1], &phyX, &phyY, panelWidth, panelHeight);
    if (phyX < minX) minX = phyX;
    if (phyY < minY) minY = phyY;
    if (phyX > maxX) maxX = phyX;
    if (phyY > maxY) maxY = phyY;
  }
  if (minX < 0) minX = 0;
  if (minY < 0) minY = 0;
  if (maxX >= panelWidth) maxX = panelWidth - 1;
  if (maxY >= panelHeight) maxY = panelHeight - 1;
  if (minX > maxX || minY > maxY) return false;
  *outX0 = minX;
  *outY0 = minY;
  *outX1 = maxX;
  *outY1 = maxY;
  return true;
}

size_t GfxRenderer::getRegionByteSize(int lx, int ly, int lw, int lh) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return 0;
  }
  // x bounds are in pixels; widen to byte boundaries on either side so per-row
  // memcpy stays byte-aligned even when the logical rect doesn't.
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  return static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
}

bool GfxRenderer::copyRegionToBuffer(int lx, int ly, int lw, int lh, uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    const uint8_t* src = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(buf + row * bytesPerRow, src, bytesPerRow);
  }
  return true;
}

bool GfxRenderer::copyBufferToRegion(int lx, int ly, int lw, int lh, const uint8_t* buf, size_t bufSize) const {
  int x0, y0, x1, y1;
  if (!logicalRectToPhysicalBounds(orientation, lx, ly, lw, lh, panelWidth, panelHeight, &x0, &y0, &x1, &y1)) {
    return false;
  }
  const int byteX0 = x0 / 8;
  const int byteX1 = x1 / 8;
  const int bytesPerRow = byteX1 - byteX0 + 1;
  const int rowCount = y1 - y0 + 1;
  const size_t needed = static_cast<size_t>(bytesPerRow) * static_cast<size_t>(rowCount);
  if (bufSize < needed || !frameBuffer || !buf) return false;
  for (int row = 0; row < rowCount; row++) {
    uint8_t* dst = frameBuffer + (y0 + row) * panelWidthBytes + byteX0;
    memcpy(dst, buf + row * bytesPerRow, bytesPerRow);
  }
  return true;
}

int GfxRenderer::getSpaceWidth(const int fontId, const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    return fp4::toPixel(getSdCardSpaceAdvance(*sdIt->second, style));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  EpdGlyph spaceGlyphScratch;
  const EpdGlyph* spaceGlyph = fontIt->second.getGlyph(' ', spaceGlyphScratch, style);
  return spaceGlyph ? fp4::toPixel(spaceGlyph->advanceX) : 0;  // snap 12.4 fixed-point to nearest pixel
}

int GfxRenderer::getSpaceAdvance(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                                 const EpdFontFamily::Style style) const {
  // Advance table fast-path for SD card fonts during layout.
  // Kern data is not loaded during layout (consistent with previous metadataOnly behavior),
  // so we return just the space advance without kerning.
  auto sdIt = sdCardFonts_.find(fontId);
  if (sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    return fp4::toPixel(getSdCardSpaceAdvance(*sdIt->second, style));
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const auto& font = fontIt->second;
  EpdGlyph spaceGlyphScratch;
  const EpdGlyph* spaceGlyph = font.getGlyph(' ', spaceGlyphScratch, style);
  const int32_t spaceAdvanceFP = spaceGlyph ? static_cast<int32_t>(spaceGlyph->advanceX) : 0;
  // Combine space advance + flanking kern into one fixed-point sum before snapping.
  // Snapping the combined value avoids the +/-1 px error from snapping each component separately.
  const int32_t kernFP = static_cast<int32_t>(font.getKerning(leftCp, ' ', style)) +
                         static_cast<int32_t>(font.getKerning(' ', rightCp, style));
  return fp4::toPixel(spaceAdvanceFP + kernFP);
}

int GfxRenderer::getKerning(const int fontId, const uint32_t leftCp, const uint32_t rightCp,
                            const EpdFontFamily::Style style, const int8_t tracking) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) return 0;
  const int kernFP = fontIt->second.getKerning(leftCp, rightCp, style);      // 4.4 fixed-point
  return fp4::toPixel(kernFP) + trackingBetween(leftCp, rightCp, tracking);  // snap 4.4 fixed-point to nearest pixel
}

int GfxRenderer::getTextAdvanceX(const int fontId, const char* text, EpdFontFamily::Style style, const int8_t tracking,
                                 const BidiUtils::BidiBaseDir baseDir, const TextMeasureMode mode) const {
  // Match the font drawText would use for CJK-bearing strings (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // Measure the exact codepoint stream drawText renders: bidi-reordered and
  // Arabic-shaped (contextual presentation forms, Lam-Alef collapse).
  // Measuring the raw logical text counts the Alef a ligature absorbs and
  // uses base-letter advances instead of presentation-form advances, so RTL
  // lines come out wider than they draw — uneven word gaps and a ragged
  // right margin.
  std::string visual;
  text = resolveVisualText(text, visual, baseDir);

  // Advance table fast-path for SD card fonts during layout.
  // Snap each advance like drawText. Kerning/ligature data is not resident
  // during layout, so kerned-pair steps can still differ.
  auto sdIt = sdCardFonts_.find(resolvedFontId);
  if (mode == TextMeasureMode::Layout && sdIt != sdCardFonts_.end() && sdIt->second->hasAdvanceTable()) {
    int widthPx = 0;
    int32_t prevAdvanceFP = 0;
    uint32_t prevCp = 0;
    const bool isSupSub = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
    const uint8_t styleIdx = resolveSdCardStyle(*sdIt->second, style);
    const auto fontIt = fontMap.find(resolvedFontId);
    if (fontIt == fontMap.end()) {
      LOG_ERR("GFX", "Font %d not found", resolvedFontId);
      return 0;
    }
    const auto& font = fontIt->second;
    while (uint32_t cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text))) {
      // RTL vowel marks (niqqud/harakat) and combining marks are zero-advance overlays in drawText.
      if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp)) {
        continue;
      }
      int32_t advFP = sdIt->second->getAdvance(cp, styleIdx);
      if (advFP == 0 || (syntheticGlyph::isSolid(cp) && !font.hasCodepoint(cp, style))) {
        EpdGlyph glyphScratch;
        const EpdGlyph* glyph = font.getGlyphMetrics(cp, glyphScratch, style);
        advFP = glyph ? glyph->advanceX : 0;
      }
      if (prevCp != 0) {
        widthPx += fp4::toPixel(prevAdvanceFP) + trackingBetween(prevCp, cp, tracking);
      }
      prevAdvanceFP = isSupSub ? supUp(advFP, supScale_) : advFP;
      prevCp = cp;
    }
    widthPx += fp4::toPixel(prevAdvanceFP);  // final glyph's advance
    return widthPx;
  }

  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return 0;
  }

  uint32_t cp;
  uint32_t prevCp = 0;
  int widthPx = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap
  const auto& font = fontIt->second;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (niqqud/harakat) are zero-advance overlays in drawText — no width.
    if (BidiUtils::isTransparentMark(cp)) {
      continue;
    }
    if (utf8IsCombiningMark(cp)) {
      continue;
    }
    cp = font.applyLigatures(cp, text, style);

    // Differential rounding: snap (previous advance + current kern) together,
    // matching drawText so measurement and rendering agree exactly.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      widthPx += fp4::toPixel(prevAdvanceFP + kernFP) + trackingBetween(prevCp, cp, tracking);
    }

    EpdGlyph glyphScratch;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, glyphScratch, style);
    prevAdvanceFP = glyph ? glyph->advanceX : 0;
    if ((style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
      prevAdvanceFP = supUp(prevAdvanceFP, supScale_);
    }
    prevCp = cp;
  }
  widthPx += fp4::toPixel(prevAdvanceFP);  // final glyph's advance
  return widthPx;
}

int GfxRenderer::getFontInkHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  const EpdFontData* data = fontIt->second.getData(EpdFontFamily::REGULAR);
  // Built-in and SD fonts store the descender below zero, TTF faces above it.
  return data->ascender + std::abs(data->descender);
}

int GfxRenderer::getFontAscenderSize(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

int GfxRenderer::getLineHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }

  return fontIt->second.getData(EpdFontFamily::REGULAR)->advanceY;
}

int GfxRenderer::getLineHeight(const int fontId, const float compression) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  return static_cast<int>(fontIt->second.getSizeInPixels() * compression + 0.5f);
}

int GfxRenderer::getTextHeight(const int fontId) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  return fontIt->second.getData(EpdFontFamily::REGULAR)->ascender;
}

void GfxRenderer::drawTextRotated90CW(const int fontId, const int x, const int y, const char* text, const bool black,
                                      const EpdFontFamily::Style style) const {
  // Cannot draw a NULL / empty string
  if (text == nullptr || *text == '\0') {
    return;
  }

  // Route CJK-bearing strings to the fallback font (see resolveTextFontId).
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  // Redirected to the SD fallback: batch-load the glyphs (#3026).
  if (resolvedFontId != fontId) {
    ensureSdGlyphsResident(resolvedFontId, text, style, /*metadataOnly=*/false);
  }
  const auto fontIt = fontMap.find(resolvedFontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", resolvedFontId);
    return;
  }

  const auto& font = fontIt->second;

  int lastBaseY = y;
  int lastBaseLeft = 0;
  int lastBaseWidth = 0;
  int lastBaseTop = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point: prev glyph's advance + next kern for snap

  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    // RTL vowel marks (Hebrew niqqud, Arabic harakat) ride the combining-mark
    // path: zero-advance overlays on the preceding base glyph (applyBidiVisual
    // emits base-then-marks per UAX#9 L3). anchorFor pins position-sensitive
    // niqqud (dagesh, shin/sin dots, holam) to their spot on the base; other
    // marks stay centered, raised above the base or (kasra) at their
    // font-native position. Fonts without their glyphs — the built-ins — miss
    // the getGlyph lookup and skip them, as before.
    if (utf8IsCombiningMark(cp) || BidiUtils::isTransparentMark(cp)) {
      // getGlyph falls back to U+FFFD, which would be stamped over the base.
      if (!font.hasCodepoint(cp, style)) continue;
      EpdGlyph combiningGlyphScratch;
      const EpdGlyph* combiningGlyph = font.getGlyph(cp, combiningGlyphScratch, style);
      if (!combiningGlyph) continue;
      const auto anchor = combiningMark::anchorFor(cp);
      const int raiseBy =
          combiningMark::raiseAboveBase(anchor, combiningGlyph->top, combiningGlyph->height, lastBaseTop);
      const int combiningX = x - raiseBy;
      const int combiningY = combiningMark::anchorOverRotated90CW(anchor, lastBaseY, lastBaseLeft, lastBaseWidth,
                                                                  combiningGlyph->left, combiningGlyph->width);
      renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, combiningX, combiningY, black, style);
      continue;
    }

    cp = font.applyLigatures(cp, text, style);

    // Differential rounding: snap (previous advance + current kern) as one unit,
    // subtracting for the rotated coordinate direction.
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);  // 4.4 fixed-point kern
      lastBaseY -= fp4::toPixel(prevAdvanceFP + kernFP);       // snap 12.4 fixed-point to nearest pixel
    }

    EpdGlyph glyphScratch;
    const EpdGlyph* glyph = font.getGlyphMetrics(cp, glyphScratch, style);

    lastBaseLeft = glyph ? glyph->left : 0;
    lastBaseWidth = glyph ? glyph->width : 0;
    lastBaseTop = glyph ? glyph->top : 0;
    prevAdvanceFP = glyph ? glyph->advanceX : 0;  // 12.4 fixed-point

    renderCharImpl<TextRotation::Rotated90CW>(*this, renderMode, font, cp, x, lastBaseY, black, style);
    prevCp = cp;
  }
}

void GfxRenderer::drawTextRotated90CCW(const int fontId, const int x, const int y, const char* text, const bool black,
                                       const EpdFontFamily::Style style) const {
  if (text == nullptr || *text == '\0') return;

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return;
  }

  const auto& font = fontIt->second;
  int lastBaseY = y;
  int32_t prevAdvanceFP = 0;

  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp)) continue;

    cp = font.applyLigatures(cp, text, style);

    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);
      lastBaseY += fp4::toPixel(prevAdvanceFP + kernFP);
    }

    EpdGlyph glyphScratch;
    const EpdGlyph* glyph = font.getGlyph(cp, glyphScratch, style);
    prevAdvanceFP = glyph ? glyph->advanceX : 0;

    renderCharImpl<TextRotation::Rotated90CCW>(*this, renderMode, font, cp, x, lastBaseY, black, style);
    prevCp = cp;
  }
}

int GfxRenderer::getRenderAdvanceX(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  // Render-truth measurement: walks the same glyph/kerning sequence as drawTextRotated90CCW,
  // resolving glyphs through getGlyph() (on-demand SD load) exactly as rendering will.
  // getTextAdvanceX's advance-table fast path can under-report a non-resident glyph. Short
  // strings only: each cold glyph costs an SD read.
  if (text == nullptr || *text == '\0') return 0;
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return 0;
  }
  const auto& font = fontIt->second;
  int widthPx = 0;
  int32_t prevAdvanceFP = 0;  // 12.4 fixed-point, same snap arithmetic as the draw loops
  uint32_t cp;
  uint32_t prevCp = 0;
  while ((cp = utf8NextCodepoint(reinterpret_cast<const uint8_t**>(&text)))) {
    if (BidiUtils::isTransparentMark(cp) || utf8IsCombiningMark(cp)) continue;
    cp = font.applyLigatures(cp, text, style);
    if (prevCp != 0) {
      const auto kernFP = font.getKerning(prevCp, cp, style);
      widthPx += fp4::toPixel(prevAdvanceFP + kernFP);
    }
    EpdGlyph glyphScratch;
    const EpdGlyph* glyph = font.getGlyph(cp, glyphScratch, style);
    prevAdvanceFP = glyph ? glyph->advanceX : 0;
    if ((style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
      prevAdvanceFP = supUp(prevAdvanceFP, supScale_);
    }
    prevCp = cp;
  }
  widthPx += fp4::toPixel(prevAdvanceFP);
  return widthPx;
}

bool GfxRenderer::getGlyphMetrics(const int fontId, const uint32_t cp, const EpdFontFamily::Style style, int* left,
                                  int* width, int* top, int* height) const {
  if (!left || !width || !top || !height) return false;
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return false;
  }
  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = fontIt->second.getGlyph(cp, glyphScratch, style);
  if (!glyph) return false;
  *left = glyph->left;
  *width = glyph->width;
  *top = glyph->top;
  *height = glyph->height;
  return true;
}

int GfxRenderer::textBaselineOffset(const int fontId, const char* text, const EpdFontFamily::Style style) const {
  // Mirrors drawText()'s own yPos derivation; keep the two in step.
  const int resolvedFontId = resolveTextFontId(fontId, text, style);
  int offset = getFontAscenderSize(resolvedFontId);
  if (resolvedFontId != fontId) {
    offset += (getLineHeight(fontId) - getLineHeight(resolvedFontId)) / 2;
  }
  return offset;
}

void GfxRenderer::drawCharVerticalCornerTopRight(const int fontId, const int cellLeftX, const int cellTopY,
                                                 const int cellSize, const uint32_t cp, const bool black,
                                                 const EpdFontFamily::Style style) const {
  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return;
  }
  const auto& font = fontIt->second;
  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = font.getGlyph(cp, glyphScratch, style);
  if (!glyph) return;

  const int top = glyph->top;
  const int height = glyph->height;
  const int left = glyph->left;
  const int width = glyph->width;
  // Small kana sit in the right half, inset so they don't touch neighbouring columns/rows.
  const int padX = std::max(1, cellSize / 4);
  const int cursorX = cellLeftX + cellSize - padX - width - left;
  // Vertically around the middle of the cell, not at its top, or they collide with the previous
  // character in the column.
  int topPos = cellTopY + cellSize / 2 - height / 2;
  const int minTop = cellTopY + 1;
  const int maxTop = cellTopY + std::max(1, cellSize - height - 1);
  topPos = std::clamp(topPos, minTop, maxTop);
  const int cursorY = topPos + top;

  renderCharImpl<TextRotation::None>(*this, renderMode, font, cp, cursorX, cursorY, black, style);
}

// Round parens, angle brackets and braces are symmetric about the column axis, so they are drawn
// ink-centred across it. The corner/lenticular/tortoise family hugs one side of the em box and is
// flushed to the matching edge of the cell instead.
static bool isSymmetricBracket(const uint32_t cp) {
  switch (cp) {
    case 0x0028:  // (
    case 0x0029:  // )
    case 0xFF08:  // （
    case 0xFF09:  // ）
    case 0x3008:  // 〈
    case 0x3009:  // 〉
    case 0x300A:  // 《
    case 0x300B:  // 》
    case 0xFF5B:  // ｛
    case 0xFF5D:  // ｝
      return true;
    default:
      return false;
  }
}

// Shared by the drawing path and by verticalPunctInkBox(): when inkTopOut is non-null the function
// stops once the ink box is known and reports it instead of painting, so layout and drawing agree.
void GfxRenderer::drawCharVerticalRotatedInCell(const int fontId, const int cellLeftX, const int cellTopY,
                                                const int cellSize, const uint32_t cp, const int shiftType,
                                                const bool black, const EpdFontFamily::Style style, int* inkTopOut,
                                                int* inkHeightOut, const uint16_t /*scale*/) const {
  // Ellipsis glyphs are designed horizontally and come out too tall rotated; draw a centred
  // vertical dot stack instead.
  if (cp == 0x2026 || cp == 0x2025) {
    const int dotCount = (cp == 0x2026) ? 3 : 2;
    const int pitch = std::max(2, cellSize / 3);
    const int dotSize = std::max(1, pitch / 2);
    const int gap = pitch - dotSize;
    const int totalH = dotCount * dotSize + (dotCount - 1) * gap;
    const int startY = cellTopY + (cellSize - totalH) / 2;
    if (inkTopOut) {
      *inkTopOut = startY;
      *inkHeightOut = totalH;
      return;
    }
    const int startX = cellLeftX + (cellSize - dotSize) / 2;
    for (int i = 0; i < dotCount; i++) {
      fillRect(startX, startY + i * (dotSize + gap), dotSize, dotSize, black);
    }
    return;
  }

  const auto fontIt = fontMap.find(fontId);
  if (fontIt == fontMap.end()) {
    LOG_ERR("GFX", "Font %d not found", fontId);
    return;
  }
  const auto& font = fontIt->second;
  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = font.getGlyph(cp, glyphScratch, style);
  if (!glyph) return;

  // SUP/SUB render at supScale_ (renderCharScaled); scale the extents to match.
  const bool scaledStyle = (style & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0;
  // After CCW rotation, glyph height maps to X extent and glyph width to Y extent.
  const int rotatedW = scaledStyle ? supUp(glyph->height, supScale_) : glyph->height;
  const int rotatedH = scaledStyle ? supUp(glyph->width, supScale_) : glyph->width;

  int drawX = cellLeftX + (cellSize - rotatedW) / 2;
  int drawY = cellTopY + (cellSize - rotatedH) / 2;

  if (shiftType == 2) {  // closing bracket/quote: first half of its em, left across the column
    drawY = cellTopY + (cellSize / 2 - rotatedH) / 2;
    if (!isSymmetricBracket(cp)) drawX = cellLeftX;
  } else if (shiftType == 3) {  // opening bracket/quote: second half of its em, right across the column
    drawY = cellTopY + cellSize / 2 + (cellSize / 2 - rotatedH) / 2;
    if (!isSymmetricBracket(cp)) drawX = cellLeftX + cellSize - rotatedW;
  }

  const int minX = cellLeftX;
  // A rotated glyph wider than its cell would make the clamp bounds cross (UB); let it overhang.
  const int maxX = std::max(minX, cellLeftX + cellSize - rotatedW);
  const int minY = cellTopY;
  // An opening bracket is placed into the following cell on purpose, so the box spans two.
  const int maxY = cellTopY + cellSize * 2;
  drawX = std::clamp(drawX, minX, maxX);
  drawY = std::clamp(drawY, minY, maxY);

  if (inkTopOut) {
    *inkTopOut = drawY;
    *inkHeightOut = rotatedH;
    return;
  }

  // Solve for the cursor so the rotated bbox starts at (drawX, drawY), with the same bearing
  // halving the chosen renderer applies.
  if (scaledStyle) {
    const int cursorXs = (drawX + rotatedW - 1) - supDown(glyph->top, supScale_);
    const int cursorYs = drawY - supDown(glyph->left, supScale_);
    renderCharScaled<TextRotation::Rotated90CCW>(*this, renderMode, font, cp, cursorXs, cursorYs, black, style);
    return;
  }
  const int cursorX = (drawX + rotatedW - 1) - glyph->top;
  const int cursorY = drawY - glyph->left;
  renderCharImpl<TextRotation::Rotated90CCW>(*this, renderMode, font, cp, cursorX, cursorY, black, style);
}

bool GfxRenderer::verticalPunctInkBox(const int fontId, const uint32_t cp, const EpdFontFamily::Style style,
                                      const int cellTopY, const int cellSize, const int shiftType, int* inkTop,
                                      int* inkHeight, const uint16_t /*scale*/) const {
  if (!inkTop || !inkHeight) return false;
  *inkTop = INT32_MIN;
  drawCharVerticalRotatedInCell(fontId, 0, cellTopY, cellSize, cp, shiftType, true, style, inkTop, inkHeight);
  return *inkTop != INT32_MIN;  // INT32_MIN: no glyph / font missing
}

uint8_t* GfxRenderer::getFrameBuffer() const { return frameBuffer; }

size_t GfxRenderer::getBufferSize() const { return frameBufferSize; }

// unused
// void GfxRenderer::grayscaleRevert() const { display.grayscaleRevert(); }

void GfxRenderer::displayGrayscaleBase(HalDisplay::RefreshMode fallback) const {
  absoluteGrayPlanes = false;
  display.displayGrayscaleBase(fallback, fadingFix);
  doseTrace_.noteGlobal(PanelDoseTrace::Gray);
}

void GfxRenderer::displayCombinedGrayscaleBase(const HalDisplay::RefreshMode refreshMode) const {
  HalDisplay::RefreshMode mode = applyDwellScrub(applyPromotedRefresh(refreshMode));
  if (forceCleanRefreshOnce_) {
    mode = HalDisplay::SCRUB_REFRESH;
    forceCleanRefreshOnce_ = false;
  }
  display.displayGrayscaleBase(mode, fadingFix);
  notePaint(mode);
}

void GfxRenderer::preconditionGrayscale() const {
  display.preconditionGrayscale();
  doseTrace_.noteGlobal(PanelDoseTrace::Gray);
}

void GfxRenderer::preconditionGrayscale(int x, int y, int w, int h) const {
  if (w <= 0 || h <= 0) return;
  // Rotate the logical rect's opposite corners to physical panel coords; the
  // physical bbox stays axis-aligned for all four orientations.
  int ax, ay, bx, by;
  rotateCoordinates(orientation, x, y, &ax, &ay, panelWidth, panelHeight);
  rotateCoordinates(orientation, x + w - 1, y + h - 1, &bx, &by, panelWidth, panelHeight);
  int x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
  int y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= panelWidth) x1 = panelWidth - 1;
  if (y1 >= panelHeight) y1 = panelHeight - 1;
  if (x1 < x0 || y1 < y0) return;
  display.preconditionGrayscale(static_cast<uint16_t>(x0), static_cast<uint16_t>(y0),
                                static_cast<uint16_t>(x1 - x0 + 1), static_cast<uint16_t>(y1 - y0 + 1));
  doseTrace_.noteGlobal(PanelDoseTrace::Gray);
}

// Night mode on absolute planes: the plane is drawn as a normal page (pictures already
// counter-inverted by preserveImagePolarity) and flipped here, so the glass shows a dark page
// with the pictures in their own tones. Flipping both planes maps black<->white, dark<->light.
void GfxRenderer::invertAbsolutePlaneForNight() const {
  if (!absoluteGrayPlanes || !display.isInverted() || !frameBuffer) return;
  for (uint32_t i = 0; i < frameBufferSize; i++) frameBuffer[i] = static_cast<uint8_t>(~frameBuffer[i]);
}

void GfxRenderer::copyGrayscaleLsbBuffers() const {
  invertAbsolutePlaneForNight();
  display.copyGrayscaleLsbBuffers(frameBuffer);
  invertAbsolutePlaneForNight();
}

void GfxRenderer::copyGrayscaleMsbBuffers() const {
  invertAbsolutePlaneForNight();
  display.copyGrayscaleMsbBuffers(frameBuffer);
  invertAbsolutePlaneForNight();
}

bool GfxRenderer::displayGrayscaleBase(HalDisplay::GrayscaleMode mode, HalDisplay::RefreshMode fallback) const {
  absoluteGrayPlanes = false;
  if (!display.displayGrayscaleBase(mode, fallback, fadingFix)) return false;
  absoluteGrayPlanes = mode != HalDisplay::GrayscaleMode::Overlay;
  doseTrace_.noteGlobal(PanelDoseTrace::Gray);
  return true;
}

void GfxRenderer::displayGrayBuffer() const {
  display.displayGrayBuffer(fadingFix);
  absoluteGrayPlanes = false;
  doseTrace_.noteGlobal(PanelDoseTrace::Gray);
}

void GfxRenderer::setRenderMode(const RenderMode mode) {
  if (mode == BW && absoluteGrayPlanes) {
    display.cleanupGrayscaleBuffers(nullptr);  // cancel an unfinished absolute pass
    absoluteGrayPlanes = false;
  }
  renderMode = mode;
}

void GfxRenderer::writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const {
  // Guard the uint16_t casts below: a negative would wrap to a huge length.
  assert(yStart >= 0 && numRows > 0 && yStart <= static_cast<int>(panelHeight) - numRows);
  display.writeGrayscalePlaneStrip(lsbPlane, scratch, static_cast<uint16_t>(yStart), static_cast<uint16_t>(numRows));
}

bool GfxRenderer::supportsStripGrayscale() const { return display.supportsStripGrayscale(); }

void GfxRenderer::freeBwBufferChunks() {
  for (auto& bwBufferChunk : bwBufferChunks) {
    if (bwBufferChunk) {
      free(bwBufferChunk);
      bwBufferChunk = nullptr;
    }
  }
}

/**
 * This should be called before grayscale buffers are populated.
 * A `restoreBwBuffer` call should always follow the grayscale render if this method was called.
 * Uses chunked allocation to avoid needing 48KB of contiguous memory.
 * Returns true if buffer was stored successfully, false if allocation failed.
 */
bool GfxRenderer::storeBwBuffer() {
  // Allocate and copy each chunk
  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    // Check if any chunks are already allocated
    if (bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! BW buffer chunk %zu already stored - this is likely a bug, freeing chunk", i);
      free(bwBufferChunks[i]);
      bwBufferChunks[i] = nullptr;
    }

    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    bwBufferChunks[i] = static_cast<uint8_t*>(malloc(chunkSize));

    if (!bwBufferChunks[i]) {
      LOG_ERR("GFX", "!! Failed to allocate BW buffer chunk %zu (%zu bytes)", i, chunkSize);
      // Free previously allocated chunks
      freeBwBufferChunks();
      return false;
    }

    memcpy(bwBufferChunks[i], frameBuffer + offset, chunkSize);
  }

  LOG_DBG("GFX", "Stored BW buffer in %zu chunks (%zu bytes each)", bwBufferChunks.size(), BW_BUFFER_CHUNK_SIZE);
  return true;
}

/**
 * This can only be called if `storeBwBuffer` was called prior to the grayscale render.
 * It should be called to restore the BW buffer state after grayscale rendering is complete.
 * Uses chunked restoration to match chunked storage.
 */
void GfxRenderer::restoreBwBuffer(const bool resyncPanelBaseline) {
  // Check if all chunks are allocated
  bool missingChunks = false;
  for (const auto& bwBufferChunk : bwBufferChunks) {
    if (!bwBufferChunk) {
      missingChunks = true;
      break;
    }
  }

  if (missingChunks) {
    freeBwBufferChunks();
    return;
  }

  for (size_t i = 0; i < bwBufferChunks.size(); i++) {
    const size_t offset = i * BW_BUFFER_CHUNK_SIZE;
    const size_t chunkSize = std::min(BW_BUFFER_CHUNK_SIZE, static_cast<size_t>(frameBufferSize - offset));
    memcpy(frameBuffer + offset, bwBufferChunks[i], chunkSize);
  }

  if (resyncPanelBaseline) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }

  freeBwBufferChunks();
  LOG_DBG("GFX", "Restored and freed BW buffer chunks");
}

/**
 * Cleanup grayscale buffers using the current frame buffer.
 * Use this when BW buffer was re-rendered instead of stored/restored.
 */
void GfxRenderer::cleanupGrayscaleWithFrameBuffer() const {
  if (frameBuffer) {
    display.cleanupGrayscaleBuffers(frameBuffer);
  }
}

void GfxRenderer::getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const {
  // Board truth: the bezel insets live in the active profile (panel-native
  // portrait frame); this only rotates them into the current orientation.
  const BoardConfig::ViewableInsets& vi = BoardConfig::ACTIVE.viewableInsets;
  switch (orientation) {
    case Portrait:
      *outTop = vi.top;
      *outRight = vi.right;
      *outBottom = vi.bottom;
      *outLeft = vi.left;
      break;
    // Landscape sides never get less than the portrait side insets: the portrait top and bottom
    // insets are sized for chrome that sits on those edges, not for content running beside them.
    case LandscapeClockwise:
      *outTop = vi.left;
      *outRight = std::max(vi.top, vi.right);
      *outBottom = vi.right;
      *outLeft = std::max(vi.bottom, vi.left);
      break;
    case PortraitInverted:
      *outTop = vi.bottom;
      *outRight = vi.left;
      *outBottom = vi.top;
      *outLeft = vi.right;
      break;
    case LandscapeCounterClockwise:
      *outTop = vi.right;
      *outRight = std::max(vi.bottom, vi.right);
      *outBottom = vi.left;
      *outLeft = std::max(vi.top, vi.left);
      break;
  }
}
