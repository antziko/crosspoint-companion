#pragma once

#include <EpdFontFamily.h>
#include <HalDisplay.h>

#include "PanelDoseTrace.h"

namespace BidiUtils {
// Paragraph base direction for the Unicode BiDi algorithm (UAX#9).
// AUTO: scan text for first strong directional character (P2/P3 rules)
// LTR:  force left-to-right paragraph embedding level
// RTL:  force right-to-left paragraph embedding level
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

class FontCacheManager;
class SdCardFont;

#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "Bitmap.h"

namespace glyphBitmap {
struct Frame;
}

// Color representation: uint8_t mapped to 4x4 Bayer matrix dithering levels
// 0 = transparent, 1-16 = gray levels (white to black)
enum Color : uint8_t { Clear = 0x00, White = 0x01, LightGray = 0x05, DarkGray = 0x0A, Black = 0x10 };

class TtfEpdFont;

class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };

  // Logical screen orientation from the perspective of callers
  enum Orientation {
    Portrait,                  // 480x800 logical coordinates (current default)
    LandscapeClockwise,        // 800x480 logical coordinates, rotated 180° (swap top/bottom)
    PortraitInverted,          // 480x800 logical coordinates, inverted
    LandscapeCounterClockwise  // 800x480 logical coordinates, native panel orientation
  };

 private:
  static constexpr size_t BW_BUFFER_CHUNK_SIZE = 8000;  // 8KB chunks to allow for non-contiguous memory

  // Ink extent of `text` from an SD font's metrics table alone, no glyph loads. Returns false
  // (writing nothing) when the table cannot answer exactly, so getTextWidth falls back to the
  // glyph path. See the definition for why it is all-or-nothing per string.
  bool getSdInkWidth(int fontId, const char* text, EpdFontFamily::Style style, int* outWidth) const;

  HalDisplay& display;
  RenderMode renderMode;
  Orientation orientation;
  bool fadingFix;
  // The current gray pass writes absolute planes (white=11) rather than overlay masks.
  mutable bool absoluteGrayPlanes = false;
  void invertAbsolutePlaneForNight() const;
  mutable bool forceCleanRefreshOnce_ = false;  // one-shot HALF_REFRESH override (see forceCleanRefreshNextPaint)
  // Panel-activation history, for the sleep-path ghost trace. Both halves answer a question the
  // timing lines cannot: how long the frame now on the glass has been held (image sticking is set
  // by dwell, not by frame count) and how many differential paints have accumulated since the last
  // deep clean. Reset by deepCleanPanel, so the counts always describe one clean-to-clean span.
  mutable unsigned long lastPaintMs_ = 0;
  mutable uint32_t paintSerial_ = 0;                // B/W panel activations since boot
  mutable uint16_t paintCounts_[4] = {0, 0, 0, 0};  // indexed by HalDisplay::RefreshMode
  mutable uint16_t windowPaints_ = 0;               // displayFastWindow paints that drove only their rect
  // `windowed`: a FAST that drove only a rectangle. Counted apart from the full-panel FASTs and
  // left out of the dose trace, which assumes every held tile was driven.
  void notePaint(HalDisplay::RefreshMode mode, bool windowed = false) const;
  // A FAST paint now would be upgraded to a scrub by applyDwellScrub (no logging).
  bool dwellScrubDue() const;
  // Rail accounting, same clean-to-clean window. The panel's analog domain is energised from a
  // paint until parkPanelIdle() stands it down, so railsMs_ is the time-integral of DC across a
  // static image -- the quantity image retention is set by, and the one the park exists to cut.
  // panelPoweredSinceMs_ is 0 while parked.
  mutable unsigned long panelPoweredSinceMs_ = 0;
  mutable unsigned long railsMs_ = 0;
  mutable uint16_t parkCount_ = 0;
  // Ghost diagnostics: what each tile's held content sat through (see PanelDoseTrace.h).
  mutable PanelDoseTrace doseTrace_;
  uint8_t* frameBuffer = nullptr;
  uint32_t frameBufferLoans = 0;
  uint16_t panelWidth = HalDisplay::DISPLAY_WIDTH;
  uint16_t panelHeight = HalDisplay::DISPLAY_HEIGHT;
  uint16_t panelWidthBytes = HalDisplay::DISPLAY_WIDTH_BYTES;
  uint32_t frameBufferSize = HalDisplay::BUFFER_SIZE;
  // Display > Image Dither, raw setting value (IMG_DITHER_* in OrderedDither.h).
  uint8_t imageDitherMode_ = IMG_DITHER_BLUE_NOISE;
  uint8_t imageToneGammaX100_ = 100;
  // True when images should render as a 1-bit halftone instead of 4-level gray
  // (always on X3; on X4 when text AA is off, for true black + no two-stage flash).
  bool oneBitImages_ = false;
  // When false, glyphs contribute nothing to the grayscale planes, so anti-aliased
  // text edges keep the BW pass's solid black ("Sharp" text). Images are unaffected.
  bool textAntiAlias_ = true;
  std::vector<uint8_t*> bwBufferChunks;
  std::map<int, EpdFontFamily> fontMap;
  uint16_t rubyScale_ = 128;  // see setRubyScale
  // The size SUP/SUB glyphs measure and draw at, 8.8 fixed point; 128 (half) outside a SupScaleScope.
  mutable uint16_t supScale_ = 128;
  // Mutable because ensureSdCardFontReady() is const (called from layout code
  // that holds a const GfxRenderer&) but triggers SD card reads and heap
  // allocation inside the SdCardFont objects. Same pragmatic compromise as
  // fontCacheManager_ below.
  mutable std::map<int, SdCardFont*> sdCardFonts_;
  mutable uint32_t textWidthCalls_ = 0;
  // TTF (vector) fonts. Mutable for the same reason as sdCardFonts_: the const layout path
  // faults glyphs in through them.
  mutable std::map<int, TtfEpdFont*> ttfFonts_;

  // Mutable because drawText() is const but needs to delegate scan-mode
  // recording to the (non-const) FontCacheManager. Same pragmatic compromise
  // as before, concentrated in a single pointer instead of four fields.
  mutable FontCacheManager* fontCacheManager_ = nullptr;

  // One-shot refresh promotion (see promoteNextRefresh). Mutable because
  // displayBuffer() is const but must consume the flag.
  mutable bool promotedRefreshPending_ = false;
  mutable HalDisplay::RefreshMode promotedRefresh_ = HalDisplay::FAST_REFRESH;
  static constexpr size_t PROMOTED_REASON_MAX = 24;
  mutable char promotedRefreshReason_[PROMOTED_REASON_MAX] = {};
  // Swap in (and clear) the promoted mode, if one is pending.
  HalDisplay::RefreshMode applyPromotedRefresh(HalDisplay::RefreshMode refreshMode) const;

  // Anti-retention dwell scrub. A frame held this long biases the pigment in its own shape, and
  // nothing at sleep can undo a multi-minute dwell with a ~1.5 s pass -- cleaning harder there is
  // falsified five times over. Relieved at the moment the content changes instead, which costs
  // only the duration of a paint that was happening anyway.
  static constexpr unsigned long DWELL_SCRUB_MS = 180000;  // 3 minutes
  // Menu chrome (title, hint bar) sits at the same pixels on every screen, so moving through
  // menus redraws often enough that no single frame reaches DWELL_SCRUB_MS while those pixels
  // never get a clean drive. Where enabled, a FAST paint this long after the last clean one is
  // upgraded too. The owner turns it on per board and off in the reader, whose own refresh
  // cadence covers page content.
  static constexpr unsigned long CLEAN_GAP_SCRUB_MS = 180000;  // 3 minutes
  mutable unsigned long lastCleanPaintMs_ = 0;                 // last non-FAST activation (0 = none yet)
  bool cleanGapScrub_ = false;
  // Night mode, where enabled: every Nth consecutive FAST paint is upgraded (0 = off). Progress
  // and list screens repaint every few seconds, so a time gap never elapses there.
  uint8_t nightFastScrubEvery_ = 0;
  mutable uint16_t fastSinceClean_ = 0;
  HalDisplay::RefreshMode applyDwellScrub(HalDisplay::RefreshMode refreshMode) const;

  // Tiled grayscale strip target. When active, drawPixel()/clearScreen()
  // operate on a caller-owned scratch holding one horizontal band of physical
  // rows [_stripY0, _stripY0 + _stripRows) (panelWidthBytes wide) instead of
  // the shared framebuffer, clipping pixels outside the band. Lets grayscale
  // planes render band-by-band straight to the controller without destroying
  // the BW framebuffer (no storeBwBuffer). Mutable because the render path is
  // const. See beginStripTarget()/endStripTarget().
  mutable uint8_t* _stripBuf = nullptr;
#ifdef BOARD_HAS_PSRAM
  // Second (MSB) plane while a gray-pair target is active; _stripBuf holds the LSB plane.
  mutable uint8_t* _grayPairMsb = nullptr;
#endif
  mutable int _stripY0 = 0;
  mutable int _stripRows = 0;
  mutable bool _stripActive = false;
  bool bitmapUpscale_ = false;

  // CJK UI font fallback map: primary (built-in, Latin-only) UI font id -> a
  // size-matched SD-card font id that carries CJK glyphs. When a string drawn
  // or measured with a mapped primary font contains a CJK codepoint the primary
  // cannot render, the whole string is routed to the mapped fallback so it
  // appears at the same point size as the surrounding UI text. Populated by the
  // app-level SD font setup when an SD family is loaded. See resolveTextFontId().
  std::map<int, int> fallbackFontMap_;
  std::map<int, int> uiBuiltinFallback_;

  // If `text` contains a CJK codepoint that `fontId` cannot render and `fontId`
  // has a registered fallback, returns the fallback id; otherwise returns
  // fontId unchanged. The whole string is routed as a unit so each draw/measure
  // call stays single-font (consistent bit depth, metrics, wrapping).
  int resolveTextFontId(int fontId, const char* text, EpdFontFamily::Style style) const;
  int resolveUiBuiltinFontId(int fontId, const char* text, EpdFontFamily::Style style) const;
  int resolveFallbackMapFontId(int fontId, const char* text, EpdFontFamily::Style style) const;

  // Batch-load `text`'s glyphs into an SD-card font's resident mini tables
  // before a per-glyph measure/draw loop runs. Call only when
  // resolveTextFontId redirected the string: UI screens (home, file browser,
  // recents) draw those CJK strings without the reader's PrewarmScope and
  // without an advance table, so every glyph would otherwise fault through
  // SdCardFont::onGlyphMiss -- one .cpfont open + seek + read per glyph, per
  // redraw (#2725). One prewarm per string costs a single file open;
  // re-measuring or re-drawing resident glyphs is a RAM-only subset check.
  // No-op for built-in fonts.
  void ensureSdGlyphsResident(int fontId, const char* text, EpdFontFamily::Style style, bool metadataOnly) const;

  void renderChar(const EpdFontFamily& fontFamily, uint32_t cp, int* x, int* y, bool pixelState,
                  EpdFontFamily::Style style) const;
  void freeBwBufferChunks();
  template <Color color>
  void drawPixelDither(int x, int y) const;
  template <Color color>
  void fillArc(int maxRadius, int cx, int cy, int xDir, int yDir) const;
  // Byte-aligned, orientation-specialized rectangle fill. Rotates the rect's
  // two opposing corners into physical-framebuffer space once, then walks each
  // physical row with head-mask / middle memset / tail-mask byte writes — no
  // per-pixel rotation, no per-pixel RMW.
  // Additive=true adds ink only where the dither pattern is black, leaving every
  // already-set pixel alone (see washRectDither).
  template <Color color, bool Additive = false>
  void fillRectImpl(int x, int y, int width, int height) const;

 public:
  explicit GfxRenderer(HalDisplay& halDisplay)
      : display(halDisplay), renderMode(BW), orientation(Portrait), fadingFix(false) {}
  ~GfxRenderer() { freeBwBufferChunks(); }

  // Setup
  void begin();  // must be called right after display.begin()
  void insertFont(int fontId, EpdFontFamily font);
  // Clears both the flash-font map and any SD-font registration for fontId.
  // Coupled to avoid dangling SdCardFont* in sdCardFonts_ when callers free
  // the underlying SdCardFont and forget the SD-side unregister.
  void removeFont(int fontId) {
    fontMap.erase(fontId);
    sdCardFonts_.erase(fontId);
  }
  void setFontCacheManager(FontCacheManager* m) { fontCacheManager_ = m; }
  FontCacheManager* getFontCacheManager() const { return fontCacheManager_; }
  // Batch-prewarm CJK fallback glyphs for a screenful of static strings in ONE SD pass. List
  // screens redraw every visible row on each repaint; without an up-front batch each row's
  // draw prewarms per-string, and under heap pressure (union merge declined) each string
  // evicts the previous one -- SD reads on every repaint, forever. Call once when the
  // screen's strings are known (data load); later measures and draws become RAM-only subset
  // hits. No-op when nothing routes to an SD fallback.
  // The getter form fetches strings one at a time and is allocation-free: callers must NOT
  // build a concatenated std::string, whose bare-new growth abort()s on the heap-tight
  // screens this exists for. A null getter result skips that index.
  using TextGetter = const char* (*)(const void* ctx, uint32_t index);
  void prewarmFallbackText(int fontId, TextGetter getter, const void* ctx, uint32_t textCount,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  void prewarmFallbackText(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  bool isFontCacheScanning() const;
  // Ruby size relative to its base, 8.8 fixed point (RubySize.h); vertical ruby is drawn at it.
  void setRubyScale(const uint16_t scale) { rubyScale_ = scale; }
  uint16_t rubyScale() const { return rubyScale_; }
  // While alive, SUP/SUB text measures and draws at the ruby scale instead of half size. Ruby call
  // sites open one; real superscripts and subscripts stay at half size outside it.
  class SupScaleScope {
   public:
    explicit SupScaleScope(const GfxRenderer& r) : r_(r), saved_(r.supScale_) { r.supScale_ = r.rubyScale_; }
    ~SupScaleScope() { r_.supScale_ = saved_; }
    SupScaleScope(const SupScaleScope&) = delete;
    SupScaleScope& operator=(const SupScaleScope&) = delete;

   private:
    const GfxRenderer& r_;
    uint16_t saved_;
  };
  uint16_t supScale() const { return supScale_; }
  // True when `cp` is drawn as a synthetic solid block or square (the font lacks the glyph).
  bool drawsSyntheticSolid(int fontId, uint32_t cp, EpdFontFamily::Style style) const;
  const std::map<int, EpdFontFamily>& getFontMap() const { return fontMap; }
  void registerSdCardFont(int fontId, SdCardFont* font) { sdCardFonts_[fontId] = font; }
  void unregisterSdCardFont(int fontId) { removeFont(fontId); }
  void clearSdCardFonts() { sdCardFonts_.clear(); }
  const std::map<int, SdCardFont*>& getSdCardFonts() const { return sdCardFonts_; }
  // getTextWidth() calls since boot; a paint diffs it to see how much measuring it did.
  uint32_t textWidthCalls() const { return textWidthCalls_; }
  bool isSdCardFont(int fontId) const { return sdCardFonts_.count(fontId) > 0; }
  bool hasFont(int fontId) const { return fontMap.count(fontId) > 0; }
  // Register/clear size-matched CJK UI fallbacks (see fallbackFontMap_).
  // setFallbackFont maps a primary UI font id to an SD font id of the same size.
  void setFallbackFont(int primaryFontId, int fallbackFontId) { fallbackFontMap_[primaryFontId] = fallbackFontId; }
  void clearFallbackFonts() { fallbackFontMap_.clear(); }
  bool hasFallbackFont(int primaryFontId) const { return fallbackFontMap_.count(primaryFontId) > 0; }
  // A UI font id bound to an SD face: a string with a character the face lacks but `builtinId`
  // (the built-in it replaced) has is drawn whole in the built-in. CJK still goes to the
  // setFallbackFont map first. builtinId 0 removes the pairing.
  void setUiBuiltinFallback(int fontId, int builtinId) {
    if (builtinId == 0) {
      uiBuiltinFallback_.erase(fontId);
    } else {
      uiBuiltinFallback_[fontId] = builtinId;
    }
  }
  // The font `text` is actually drawn from with fontId (its CJK fallback when it routes there).
  int textFontId(int fontId, const char* text, EpdFontFamily::Style style) const {
    return resolveTextFontId(fontId, text, style);
  }
  // True when fontId is the TARGET of any fallback (i.e. some UI font resolves CJK through it).
  // Callers freeing individual SD fonts use this to leave the UI's fallbacks alone.
  bool isFallbackTarget(int fontId) const {
    for (const auto& [primary, fallback] : fallbackFontMap_) {
      if (fallback == fontId) return true;
    }
    return false;
  }
  // Ensure SD card font glyph data is loaded for the given text. Called from layout code
  // (which holds a const GfxRenderer&) before measuring word widths. Safe to call on non-SD fonts (no-op).
  // styleMask: bitmask of styles to prepare (bit 0=regular, 1=bold, 2=italic, 3=bold-italic).
  void ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F) const;
  // TTF (vector) fonts rendered via TtfEpdFont/FreeInkFont. Registered like an ordinary
  // EpdFontFamily (insertFont), plus tracked here so the reclaim hook can shed their glyph
  // arenas. The TtfEpdFont is owned by the caller (SdCardFontSystem).
  void registerTtfFont(int fontId, TtfEpdFont* font) { ttfFonts_[fontId] = font; }
  void unregisterTtfFont(int fontId) { ttfFonts_.erase(fontId); }
  const std::map<int, TtfEpdFont*>& getTtfFonts() const { return ttfFonts_; }
  // Packed variant for the paragraph layout path: each segment holds consecutive
  // NUL-terminated words (WordStore chunks), so a whole paragraph is prewarmed without
  // materializing one std::string per word.
  void ensureSdCardFontReady(int fontId, const char* const* segments, const size_t* segmentLens, size_t segmentCount,
                             bool includeSpace, bool includeHyphen, uint8_t styleMask = 0x0F) const;
  void ensureSdCardFontReady(int fontId, const std::deque<std::string>& words, bool includeHyphen,
                             uint8_t styleMask = 0x0F) const;

  // Orientation control (affects logical width/height and coordinate transforms)
  void setOrientation(const Orientation o) { orientation = o; }
  Orientation getOrientation() const { return orientation; }

  // Fading fix control
  void setFadingFix(const bool enabled) { fadingFix = enabled; }
  // See CLEAN_GAP_SCRUB_MS.
  void setCleanGapScrub(const bool enabled) { cleanGapScrub_ = enabled; }
  void setNightFastScrubEvery(const uint8_t every) { nightFastScrubEvery_ = every; }

  // Screen ops
  int getScreenWidth() const;
  int getScreenHeight() const;
  int getScreenWidth(Orientation o) const;
  int getScreenHeight(Orientation o) const;
  void tapToLogical(float nx, float ny, int& outX, int& outY) const;
  // As read in orientation `o`, whatever the renderer is drawing in.
  void tapToLogical(float nx, float ny, int& outX, int& outY, Orientation o) const;
  void displayBuffer(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  // One-shot: the next displayBuffer()/displayBufferAsync() call uses `mode`
  // instead of what its caller asked for, then the override clears itself.
  // Lets a closing overlay (the control center's refresh tile) hand a
  // ghost-cleanup waveform to the repaint of whatever screen is underneath,
  // which it cannot reach directly.
  // `reason` is copied into a small fixed buffer and printed by the trace when the promotion is
  // consumed, so a capture says WHICH promotion ran rather than just that one did. Keep it short
  // (PROMOTED_REASON_MAX including the terminator) and free of spaces.
  void promoteNextRefresh(HalDisplay::RefreshMode mode, const char* reason = nullptr) const;
  // A FAST paint drawn now would not be a plain FAST: it would consume an armed promotion or
  // clean refresh meant for the next screen, or be upgraded by the dwell scrub.
  bool hasPendingPromotion() const { return promotedRefreshPending_ || forceCleanRefreshOnce_ || dwellScrubDue(); }
  // Same as displayFastWindow: windowed on the X3, a full FAST paint elsewhere.
  void displayWindowRegion(int lx, int ly, int lw, int lh) const;
  // FAST paint of the logical rectangle only, on panels whose windowed refresh is proven (X3).
  // Everything else -- other panels, an armed promotion or clean, a dwell scrub due, an invalid
  // rect -- takes displayBuffer(FAST_REFRESH), so those one-shots behave exactly as before. The
  // caller guarantees nothing outside the rectangle changed since the last paint.
  void displayFastWindow(int lx, int ly, int lw, int lh) const;
  // Force the next displayBuffer() to use SCRUB_REFRESH (state-collapsed, ignores stale
  // old-RAM residue) regardless of the mode requested, then revert to normal. Used to
  // clear e-ink ghosting on the first paint after a silent reboot: the seamless boot skips
  // the panel clear, so a fast paint would ghost the pre-reboot frame (e.g. the KOReader
  // sync result screen) under the new content. SCRUB avoids FULL's hard black/white flash,
  // and unlike HALF it does not trigger the X3 cover-transition resync — see the note at
  // the override in GfxRenderer.cpp for why that distinction is worth ~1.8s per dictionary
  // lookup.
  void forceCleanRefreshNextPaint() const { forceCleanRefreshOnce_ = true; }
  // Read a rectangular region of the 1-bpp framebuffer into 'dst'. Inputs are
  // SCREEN coordinates (the same coordinate system fillRect / drawText use).
  // Internally the rectangle is rotated into panel-memory coordinates and
  // snapped outward to byte boundaries, so the bytes actually read can cover
  // up to one extra byte per row vs. the requested screen width. Output is
  // packed MSB-first with (alignedMemoryWidth / 8) bytes per row.
  // Returns the bytes written, or 0 if dstCapacity is insufficient or the
  // rectangle is empty / fully out of bounds.
  //
  // Symmetric with writeFramebufferRegion: passing the SAME screen rectangle
  // to writeFramebufferRegion will restore exactly the pixels this read.
  size_t readFramebufferRegion(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint8_t* dst, size_t dstCapacity) const;

  // Restore a rectangular region of the framebuffer previously captured by
  // readFramebufferRegion using the SAME SCREEN rectangle. Inputs are SCREEN
  // coordinates; src must hold exactly the bytes returned by
  // readFramebufferRegion for the same screen rect (same row layout, same
  // total length). No-op if the rectangle is empty or fully out of bounds.
  void writeFramebufferRegion(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t* src);

  // Non-blocking refresh: starts the waveform and returns so CPU work (e.g.
  // grayscale strip rendering) can overlap the panel's refresh time. The
  // framebuffer must stay untouched until waitRefreshComplete(). Falls back to
  // a blocking refresh when fadingFix is enabled or the panel lacks deferral
  // support. See HalDisplay::displayBufferAsync for the baseline contract.
  void displayBufferAsync(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH) const;
  void waitRefreshComplete() const;
  // True when displayBufferAsync() genuinely overlaps: panel defers and
  // fadingFix isn't forcing the blocking path. Callers can skip overlap
  // scaffolding (e.g. whole-plane grayscale buffers) when false.
  bool supportsAsyncRefresh() const;
  // True when the display can overlap an ordinary B/W refresh with grayscale
  // composition without bypassing a required grayscale base waveform.
  bool supportsAsyncGrayscaleBase() const;
  void invertScreen() const;
  void clearScreen(uint8_t color = 0xFF) const;
  // Output polarity currently in force. The framebuffer always holds normal polarity and the
  // driver inverts on the way to the panel, so anything reasoning about what the GLASS will
  // show -- rather than what the buffer says -- has to ask.
  bool isInverted() const { return display.isInverted(); }
  // Framebuffer value that paints the panel WHITE in the current polarity. In night mode a
  // plain clearScreen() drives the panel black, which is the opposite of a ghost clear.
  uint8_t panelWhiteFill() const { return display.isInverted() ? 0x00 : 0xFF; }

  // Multi-cycle ghost clear: drives every pixel through `cycles` complete
  // black -> white inversions, each half of a cycle a FULL_REFRESH.
  //
  // One FULL_REFRESH already inverts once (the X3 `_full` bank runs VSH then VSL
  // from a forced-white DTM1 baseline — Uc8253X3Driver.cpp:181-185), and that is
  // enough for ordinary differential ghosting. It is NOT enough for image
  // sticking set by minutes of unbroken DC on the same pixels — e.g. the themed
  // header's solid black rule (BaseTheme.cpp:484-487; 3px on Lyra/Vega), which
  // sits at a fixed y on every menu screen and is held black through an entire
  // SD firmware write. Releasing that needs several cycles.
  //
  // Leaves the framebuffer and the panel white — the caller must re-render.
  // Costs 2 x cycles full refreshes (~2.6s each on X3), so this is a deliberate,
  // user-visible operation: never call it from a normal render path.
  //
  // Returns elapsed milliseconds so callers can record the dose in the SD debug
  // log; GfxRenderer itself only logs to serial, which is not available on the
  // device runs this is being tuned against.
  unsigned long deepCleanPanel(uint8_t cycles = 3) const;

  // --- panel-activation history (ghost diagnostics) --------------------------
  // Milliseconds the current frame has been on the glass, i.e. since the last panel
  // activation. 0 when nothing has been painted yet.
  unsigned long msSinceLastPaint() const;
  // Bumped by every B/W panel activation (not by gray passes).
  uint32_t paintSerial() const { return paintSerial_; }
  // Paints since the last deepCleanPanel, by refresh mode (FAST, HALF, FULL, SCRUB order —
  // index with HalDisplay::RefreshMode). Saturating: a long session must not wrap the count.
  uint16_t paintCount(HalDisplay::RefreshMode mode) const;
  // displayFastWindow paints since the last deepCleanPanel (not in paintCount(FAST_REFRESH)).
  uint16_t windowPaintCount() const { return windowPaints_; }
  // Percentage of the framebuffer currently set to BLACK (0 bits — clearScreen(0x00) is black).
  // This is the LOGICAL frame: night mode inverts on the way to the panel, so the panel's black
  // coverage is 100 - this when SETTINGS.screenInverted is set. Cheap: one popcount pass over
  // 48 KB, no allocation.
  int frameInkPercent() const;
  // Stand the panel's analog rails down while nothing is queued (no-op if already parked, or on
  // a panel that powers down after every refresh anyway). The glass keeps its image -- e-ink
  // needs no power to hold one. Call only from a context that holds the render lock.
  void parkPanelIdle() const;
  // True while the rails are up, i.e. a park would do something.
  bool panelRailsUp() const { return panelPoweredSinceMs_ != 0; }
  // Milliseconds the rails have been energised since the last deepCleanPanel, and how many times
  // they were parked over that span. Rails still up are included up to now.
  unsigned long railsMs() const;
  // Writes the per-tile dose grids to the SD log (no-op unless SD logging was on).
  void logDoseTrace(const char* why) const;
  uint16_t parkCount() const { return parkCount_; }

  void getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const;

  // Tiled grayscale strip target. While active, drawPixel() and clearScreen()
  // operate on `scratch` (panelWidthBytes * stripRows bytes, holding physical
  // rows [stripY0, stripY0 + stripRows)) instead of the framebuffer; pixels
  // whose physical row falls outside the band are clipped. The clip is applied
  // after the orientation rotate, so it is orientation-agnostic. Used to render
  // grayscale planes band-by-band without a full second buffer.
  void beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const;
#ifdef BOARD_HAS_PSRAM
  // Both gray planes in one pass: caller owns both full-height targets until endStripTarget().
  // Text-only content: per-plane image paths (DirectPixelWriter, drawBitmap) are not paired.
  void beginGrayPairTarget(uint8_t* lsb, uint8_t* msb, int rows) const;
#endif
  void endStripTarget() const;

  // Band culling for tiled grayscale. Takes a glyph bounding box in logical
  // screen coords and returns false only when a strip is active AND the box's
  // physical y-extent lies entirely outside the active band, letting callers
  // skip an expensive bitmap decode. Returns true when no strip is active.
  // Corners are rotated to physical, so it is orientation-aware.
  bool glyphIntersectsStrip(int x0, int y0, int x1, int y1) const;

  // Active pixel-write target for raw writers (DirectPixelWriter) that bypass
  // drawPixel for speed. When a strip target is active these return the band
  // scratch plus its physical-row origin and extent; otherwise the full
  // framebuffer ([0, panelHeight)). Writers subtract the origin and clip to the
  // extent, so they honor tiled-grayscale banding without per-pixel method calls.
  uint8_t* getWriteTarget() const { return _stripActive ? _stripBuf : frameBuffer; }
  int getWriteOriginY() const { return _stripActive ? _stripY0 : 0; }
  int getWriteRows() const { return _stripActive ? _stripRows : panelHeight; }

  // Drawing
  void drawPixel(int x, int y, bool state = true) const;
  // Flip every pixel of the rectangle in the framebuffer (logical coords, clipped to the panel).
  // Highlights content that cannot simply be redrawn white-on-black, such as a vertical column.
  void invertRect(int x, int y, int width, int height) const;
  // True when (x, y) is black in the B/W framebuffer; false off screen or while a strip band renders.
  bool readPixel(int x, int y) const;
  // True while a picture drawn now lands in the framebuffer inverted (night mode, see
  // preserveImagePolarity): readPixel then reads its black as white.
  bool picturesPreInverted() const;
  // Fast path for unrotated glyphs: same result as drawPixel() per ink pixel, clipped and rotated once per glyph.
  void drawGlyphBitmap(const uint8_t* bitmap, int width, int height, const glyphBitmap::Frame& frame, bool twoBit,
                       RenderMode mode, bool state) const;
  void drawLine(int x1, int y1, int x2, int y2, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
  void drawArc(int maxRadius, int cx, int cy, int xDir, int yDir, int lineWidth, bool state) const;
  void drawRect(int x, int y, int width, int height, bool state = true) const;
  void drawRect(int x, int y, int width, int height, int lineWidth, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool roundTopLeft,
                       bool roundTopRight, bool roundBottomLeft, bool roundBottomRight, bool state) const;
  void maskRoundedRectOutsideCorners(int x, int y, int width, int height, int radius, Color color = Color::White) const;
  void fillRect(int x, int y, int width, int height, bool state = true) const;
  // Dim an already-drawn region to a grey checkerboard stipple: clears every
  // pixel on the (x+y) even diagonal, thinning glyphs/ink so the region recedes
  // (used for dimmed list rows and chapter/status footers). Surrounding pixels
  // should already be white for the stipple to read as grey.
  void dimRegionCheckerboard(int x, int y, int width, int height) const;
  // Lighter dim: clears one pixel in four (even column on even row), so strokes stay joined.
  // Works in night mode too: the cleared pixels are the text's, whichever colour the glass shows.
  void dimRegionSparse(int x, int y, int width, int height) const;
  // Fast clear-to-white over a rectangle. Equivalent in effect to
  // fillRect(x, y, w, h, false) but uses byte-aligned memset for the
  // middle of each panel-memory row, with bit-mask OR only at the byte
  // edges. Roughly 10x faster than fillRect for wide regions because it
  // avoids the per-pixel rotateCoordinates/bounds-check/bit-RMW path.
  // Handles all four orientations via rotateCoordinates on the rect's
  // two opposite corners. Clamps to panel bounds; out-of-bounds rects
  // are silently dropped (unlike drawPixel, which logs each
  // out-of-bounds pixel — callers may legitimately pass slightly
  // margin-overlapping rects).
  void clearRect(int x, int y, int width, int height) const;
  void fillRectDither(int x, int y, int width, int height, Color color) const;
  // Lay a dither pattern over a region without erasing what is already drawn there: adds ink
  // where the pattern is black, never clears a pixel. The additive mirror of
  // dimRegionCheckerboard, and the only safe way to tint a region that already holds text —
  // fillRectDither writes both inks and would wipe the glyphs.
  void washRectDither(int x, int y, int width, int height, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, bool roundTopLeft, bool roundTopRight,
                       bool roundBottomLeft, bool roundBottomRight, Color color) const;
  void drawImage(const uint8_t bitmap[], int x, int y, int width, int height) const;
  void drawIcon(const uint8_t bitmap[], int x, int y, int size) const;
  void drawBitmap(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight, float cropX = 0,
                  float cropY = 0) const;
  void drawBitmap1Bit(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight) const;
  bool drawBitmapResampled(const Bitmap& bitmap, int x, int y, int cropPixX, int cropPixY, float scale) const;
  // Counter-invert content images in the logical framebuffer so output-level night mode
  // leaves their original polarity unchanged (photos stay photos, not negatives).
  // No-op unless the display is actually inverted.
  void preserveImagePolarity(int x, int y, int width, int height) const;
  void fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state = true) const;

  // Text
  // Layout may use advance-only SD font tables; rendered measurement includes kerning and ligatures.
  enum class TextMeasureMode { Layout, Rendered };
  int getTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                   BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  // Pen advance width (cursor end position), NOT the ink bounding box getTextWidth
  // returns. Use for caret/sub-span placement under centered/left-drawn text (e.g.
  // underlining a word). Operates on the raw bytes (no BiDi reshaping) so a byte
  // offset into `text` maps to a stable advance for LTR runs.
  int getTextAdvanceWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // Ink extents (relative to pen origin 0): *minX = first glyph left side bearing,
  // *maxX = rightmost inked pixel. Place a sub-span at penOrigin + minX, width
  // maxX - minX. No BiDi reshaping (LTR byte offsets).
  void getTextInkBounds(int fontId, const char* text, int* minX, int* maxX,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  void drawCenteredText(int fontId, int y, const char* text, bool black = true,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                        BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  /// `tracking` is extra pixels inserted between adjacent glyphs. It is never applied before
  /// the first glyph or across a space -- see trackingBetween in the .cpp.
  void drawText(int fontId, int x, int y, const char* text, bool black = true,
                EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO, int8_t tracking = 0) const;
  /// Draw ONE codepoint with every glyph pixel replicated `scale` times in both axes, from
  /// `yTop` (the top of the scaled text cell, matching drawText's y convention). Returns the
  /// scaled pen advance, or 0 when the glyph is unavailable.
  ///
  /// A codepoint rather than a string: the caller is the dictionary gloss box drawing a single
  /// Han character, so kerning, ligatures, BiDi and combining marks have nothing to do, and
  /// keeping them out keeps this off drawText's hot path entirely.
  ///
  /// Ink only — a replicated pixel block is either drawn or not, so the 2-bit grayscale levels
  /// collapse the same way BW mode already collapses them in renderCharImpl. Scaling up an
  /// anti-aliased edge would smear it into a 3x3 block of solid ink; thresholding is what keeps
  /// the enlarged strokes crisp.
  // drawGlyphScaled's twin for a TTF face: the glyph rasterized at num/den times its font's size
  // (no glyph cache, no extra face) instead of pixel-replicated, placed as drawGlyphScaled places
  // it (baseline at yTop + ascender * num / den). Returns the advance, or 0 when cp does not
  // resolve to a TTF face or cannot raster -- the caller then falls back to drawGlyphScaled.
  int drawTtfGlyphScaled(int fontId, uint32_t cp, int x, int yTop, int num, bool black = true, int den = 1) const;
  // cp resolves to a TTF face, so drawTtfGlyphScaled can draw it at a fractional scale.
  bool isTtfGlyph(int fontId, uint32_t cp) const;
  // A drop cap: cp drawn at scale256/256 times its size with its baseline at baselineY. A regular
  // TTF glyph is rasterized at that size; any other is upscaled from its bitmap (bilinear, then
  // thresholded to ink). Returns the scaled advance.
  int drawScaledCodepoint(int fontId, uint32_t cp, EpdFontFamily::Style style, int x, int baselineY,
                          int scale256) const;
  // Unscaled advance (fixed point) and ink top above the baseline of cp; false when it has no glyph.
  bool getCodepointMetrics(int fontId, uint32_t cp, EpdFontFamily::Style style, int32_t& advanceFP, int& top) const;
  int drawGlyphScaled(int fontId, uint32_t cp, int x, int yTop, int scale, bool black = true,
                      EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getSpaceWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Returns the total inter-word advance: fp4::toPixel(spaceAdvance + kern(leftCp,' ') + kern(' ',rightCp)).
  /// Using a single snap avoids the +/-1 px rounding error that arises when space advance and kern are
  /// snapped separately and then added as integers.
  int getSpaceAdvance(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  /// Returns kerning plus optional tracking between two adjacent codepoints.
  int getKerning(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style, int8_t tracking = 0) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style, int8_t tracking = 0,
                      BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO,
                      TextMeasureMode mode = TextMeasureMode::Layout) const;
  int getFontAscenderSize(int fontId) const;
  int getLineHeight(int fontId) const;
  // Vertical extent of the font's glyph box: ascender above the baseline plus descender below.
  int getFontInkHeight(int fontId) const;
  // Explicit line spacing scales font size; the one-argument form returns font metrics.
  int getLineHeight(int fontId, float compression) const;
  std::string truncatedText(int fontId, const char* text, int maxWidth,
                            EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Word-wrap \p text into at most \p maxLines lines, each no wider than
  /// \p maxWidth pixels. Overflowing words and excess lines are UTF-8-safely
  /// truncated with an ellipsis (U+2026).
  std::vector<std::string> wrappedText(int fontId, const char* text, int maxWidth, int maxLines,
                                       EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;

  // Helper for drawing rotated text (90 degrees clockwise, for side buttons)
  void drawTextRotated90CW(int fontId, int x, int y, const char* text, bool black = true,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // Vertical text (ported from matcha-reader). Runs glyphs down the screen, baseline at x.
  void drawTextRotated90CCW(int fontId, int x, int y, const char* text, bool black = true,
                            EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // Render-truth advance for SHORT strings: resolves glyphs exactly as the draw loops do
  // (on-demand SD load), so layout reservations match drawn ink.
  int getRenderAdvanceX(int fontId, const char* text, EpdFontFamily::Style style) const;
  bool getGlyphMetrics(int fontId, uint32_t cp, EpdFontFamily::Style style, int* left, int* width, int* top,
                       int* height) const;
  // The y drawText() puts `text`'s baseline at, given the same y (CJK may route to a fallback).
  int textBaselineOffset(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // One upright codepoint flush to the top-right of its cell box: vertical-text small kana.
  void drawCharVerticalCornerTopRight(int fontId, int cellLeftX, int cellTopY, int cellSize, uint32_t cp,
                                      bool black = true, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  // Where drawCharVerticalRotatedInCell() would put this glyph's ink (top y, height), without drawing.
  bool verticalPunctInkBox(int fontId, uint32_t cp, EpdFontFamily::Style style, int cellTopY, int cellSize,
                           int shiftType, int* inkTop, int* inkHeight, uint16_t scale = 256) const;
  // One codepoint rotated 90° CCW inside a vertical cell. shiftType is Kinsoku::verticalShiftType():
  // 0 = no bias, 2 = closing bracket, 3 = opening bracket, 4 = dash/choonpu.
  void drawCharVerticalRotatedInCell(int fontId, int cellLeftX, int cellTopY, int cellSize, uint32_t cp, int shiftType,
                                     bool black = true, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                                     int* inkTopOut = nullptr, int* inkHeightOut = nullptr, uint16_t scale = 256) const;
  // matcha's scaled draws (8.8 fixed point, 256 = as is). We have no scaled body-glyph path, so
  // `scale` is ignored, as it is by the two vertical-cell functions above. Ruby at any size draws
  // through SUP inside a SupScaleScope instead.
  void drawTextScaled(int fontId, int x, int y, const char* text, uint16_t scale, bool black = true,
                      EpdFontFamily::Style style = EpdFontFamily::REGULAR) const {
    (void)scale;
    drawText(fontId, x, y, text, black, style);
  }
  void drawTextRotated90CCWScaled(int fontId, int x, int y, const char* text, uint16_t scale, bool black = true,
                                  EpdFontFamily::Style style = EpdFontFamily::REGULAR) const {
    (void)scale;
    drawTextRotated90CCW(fontId, x, y, text, black, style);
  }
  int getTextHeight(int fontId) const;

  // Grayscale functions
  void setRenderMode(RenderMode mode);
  // True between displayGrayscaleBase(GrayscaleMode::Absolute/Direct) and displayGrayBuffer():
  // planes start white (clearScreen(0xFF)) and text draws black in both.
  bool grayPlanesAreAbsolute() const { return absoluteGrayPlanes; }
  freeink::GrayscaleCapabilities grayscaleCapabilities(HalDisplay::GrayscaleMode mode) const {
    return display.grayscaleCapabilities(mode);
  }
  // The full-planes gray mode for an image: Direct (base and grays in one waveform) where the
  // panel has it, else Absolute. Check grayscaleCapabilities() of the result before using it.
  HalDisplay::GrayscaleMode imageGrayMode() const {
    return grayscaleCapabilities(HalDisplay::GrayscaleMode::Direct).supported() ? HalDisplay::GrayscaleMode::Direct
                                                                                : HalDisplay::GrayscaleMode::Absolute;
  }
  RenderMode getRenderMode() const { return renderMode; }
  // Grayscale preconditioning settle pass (no-op on X4). The rect overload
  // takes the gray region in LOGICAL screen coordinates and rotates it to the
  // panel; the no-arg overload settles the full frame. Call after the BW base
  // frame is displayed and before the grayscale planes are written.
  void preconditionGrayscale() const;
  void preconditionGrayscale(int x, int y, int w, int h) const;
  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows (X3: OEM differential base waveform; others: plain display with
  // `fallback`).
  void displayGrayscaleBase(HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  // Starts a gray pass in `mode`; false (nothing painted) when the panel lacks it.
  bool displayGrayscaleBase(HalDisplay::GrayscaleMode mode,
                            HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  // displayBuffer's mode policy (promotion, dwell scrub, forced clean), but the B/W base is
  // stashed for the gray pass that follows; only for display.combinedGrayscaleBase() panels.
  void displayCombinedGrayscaleBase(HalDisplay::RefreshMode refreshMode) const;
  void copyGrayscaleLsbBuffers() const;
  void copyGrayscaleMsbBuffers() const;
  void displayGrayBuffer() const;

  // Tiled grayscale (X4): stream one band of a plane straight to controller RAM
  // from `scratch` (panelWidthBytes * numRows, physical rows [yStart, yStart+
  // numRows)), bypassing the framebuffer. supportsStripGrayscale() gates use.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const;
  bool supportsStripGrayscale() const;

  // True when running on the X3 (UC81xx) panel. Image rendering uses this to
  // choose 1-bit halftone over the X3 4-level grayscale waveform path.
  bool isX3() const { return display.isX3Mode(); }

  // Image dither algorithm (Display > Image Dither). Set from src (which owns
  // CrossPointSettings) with the raw IMG_DITHER_* value; read by ImageBlock and
  // the Bitmap path. Bridges the lib/src boundary so lib code never includes
  // CrossPointSettings.
  void setImageDitherMode(uint8_t mode) { imageDitherMode_ = mode; }
  // Image Tone as a gamma x100 (100 = none), applied to book pictures ahead of their curve.
  void setImageToneGamma(uint8_t gammaX100) { imageToneGammaX100_ = gammaX100; }
  uint8_t imageToneGamma() const { return imageToneGammaX100_; }
  // drawBitmap also enlarges a bitmap smaller than its bounds (nearest neighbour). Wallpapers only.
  void setBitmapUpscale(bool upscale) { bitmapUpscale_ = upscale; }
  uint8_t imageDitherMode() const { return imageDitherMode_; }
  // EPUB convenience: blue-noise vs Bayer for the stateless ordered path.
  // Error-diffusion isn't possible on JPEG block decode, so it maps to blue
  // noise (the best ordered field) for EPUB images.
  bool imageDitherBlueNoise() const { return imageDitherMode_ != IMG_DITHER_BAYER; }
  // 1-bit halftone vs 4-level grayscale for images. Set by the reader from
  // (isX3 || text AA off); read by ImageBlock to pick the render path + cache.
  void setOneBitImages(bool v) { oneBitImages_ = v; }
  bool oneBitImages() const { return oneBitImages_; }
  void setTextAntiAlias(bool v) { textAntiAlias_ = v; }
  bool textAntiAlias() const { return textAntiAlias_; }
  bool storeBwBuffer();  // Returns true if buffer was stored successfully
  // Restore and free the stored buffer. resyncPanelBaseline rewrites the
  // controller's differential baseline to the restored frame — correct after a
  // grayscale render (the glass matches the stored BW plane), WRONG when the
  // glass shows content painted after the store (overlay chrome): the next
  // differential would treat that content as already erased and leave it on
  // the glass. Such callers pass false so the baseline keeps tracking what was
  // last pushed.
  void restoreBwBuffer(bool resyncPanelBaseline = true);
  // Free a stored buffer without restoring it (the page under it changed).
  void discardStoredBwBuffer() { freeBwBufferChunks(); }
  void cleanupGrayscaleWithFrameBuffer() const;

  // Font helpers
  // glyphIndex: the number EpdFont::getGlyph reported. Compressed built-in faces need it,
  // since compact records are expanded into a caller's scratch and have no table address.
  const uint8_t* getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph, uint32_t glyphIndex) const;

  // Lend the 48 KB framebuffer's bytes to a memory-hungry phase (chapter
  // builds) WITHOUT freeing the allocation, so it never moves and repeated
  // loans cannot fragment the heap. Between release and restore NOTHING may
  // draw or display — the panel keeps showing its last refreshed image. The
  // lent bytes are published via buildscratch::claim() for consumers like
  // InflateStream. restore returns the buffer white, so the caller must
  // redraw the full screen; it cannot fail (no allocation involved).
  void releaseFrameBufferForBuild();
  bool restoreFrameBufferAfterBuild();
  bool hasFrameBuffer() const { return frameBuffer != nullptr; }
  // Bumped by every loan. A loan returns the buffer white, so a caller that ran code which may lend
  // (e.g. a background chapter-build step) compares this to know the page it drew is gone.
  uint32_t frameBufferLoanCount() const { return frameBufferLoans; }

  // RAII form of the loan above, for blocking build regions with early-return
  // error paths: restores on scope exit (or explicitly via end()). Display the
  // popup/screen the panel should hold BEFORE constructing one. Constructing
  // while the framebuffer is already lent yields an inert loan (nesting-safe).
  class FrameBufferLoan {
   public:
    explicit FrameBufferLoan(GfxRenderer& renderer);
    ~FrameBufferLoan() { end(); }
    void end();
    FrameBufferLoan(const FrameBufferLoan&) = delete;
    FrameBufferLoan& operator=(const FrameBufferLoan&) = delete;

   private:
    GfxRenderer& renderer_;
    bool active_ = false;
  };

  // Low level functions
  uint8_t* getFrameBuffer() const;
  size_t getBufferSize() const;
  uint16_t getDisplayWidth() const { return panelWidth; }
  uint16_t getDisplayHeight() const { return panelHeight; }
  uint16_t getDisplayWidthBytes() const { return panelWidthBytes; }

  // Region cache: take a logical (orientation-aware) rect, hit the framebuffer
  // bytes that the rect can have touched, and pump them in or out of a caller-
  // supplied buffer. Used by HomeActivity to snapshot just the cover tile
  // (~16 KB in Portrait) instead of cloning the entire 48 KB framebuffer.
  //
  // getRegionByteSize: required buffer length for the rect at current orientation.
  // copyRegionToBuffer / copyBufferToRegion: false if `bufSize` is smaller than that.
  size_t getRegionByteSize(int logicalX, int logicalY, int logicalW, int logicalH) const;
  bool copyRegionToBuffer(int logicalX, int logicalY, int logicalW, int logicalH, uint8_t* buf, size_t bufSize) const;
  bool copyBufferToRegion(int logicalX, int logicalY, int logicalW, int logicalH, const uint8_t* buf,
                          size_t bufSize) const;
};
