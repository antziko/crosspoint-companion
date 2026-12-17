#include "TtfEpdFont.h"

#include "LayoutProfile.h"

#if CROSSPOINT_VECTOR_FONTS

#include <Arduino.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>

namespace {

// Cache growth policy: PsramAlloc ABORTS when fiFontMalloc fails, and vector
// doubling transiently needs old+new blocks, so every cache expansion must be
// an exact, heap-checked reserve. On no-PSRAM boards the block lands in
// internal DRAM and must leave working headroom for the rest of the system.
bool canGrow(const size_t bytes) {
  if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) >= bytes) return true;
  return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= bytes &&
         heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= bytes + 12 * 1024;
}

// Exact reserve to `need` rounded up to `step`, capped at `ceil`. Returns
// false (leaving the vector untouched) when the heap cannot fund it.
template <typename V>
bool reserveChecked(V& v, const size_t need, const size_t step, const size_t ceil) {
  if (v.capacity() >= need) return true;
  size_t newCap = ((need + step - 1) / step) * step;
  if (newCap > ceil) newCap = ceil;
  if (newCap < need) newCap = need;  // need may legitimately exceed ceil rounding
  if (!canGrow(newCap * sizeof(typename V::value_type))) return false;
  v.reserve(newCap);
  return true;
}
}  // namespace

void TtfEpdFont::addResidentSource(const uint8_t style, const uint8_t* data, const uint32_t len) {
  if (style >= 4 || data == nullptr || len == 0) return;
  Source& s = sources_[style];
  s = Source{};
  s.present = true;
  s.streamed = false;
  s.data = data;
  s.len = len;
}

void TtfEpdFont::addStreamSource(const uint8_t style, const freeink::font::FtFont::ReadFn read, void* ctx,
                                 const unsigned long fileSize) {
  if (style >= 4 || read == nullptr || fileSize == 0) return;
  Source& s = sources_[style];
  s = Source{};
  s.present = true;
  s.streamed = true;
  s.read = read;
  s.ctx = ctx;
  s.fileSize = fileSize;
}

void TtfEpdFont::resolveFaces() {
  // Map each style face onto the best available source. Regular (0) anchors the
  // family; the others prefer an explicit file, then fall back to synthesizing
  // from a related source (wght axis / faux bold for weight, ital axis / oblique
  // for slant — all handled inside FtFont).
  const bool haveB = sources_[Bold].present;
  const bool haveI = sources_[Italic].present;
  const bool haveBI = sources_[BoldItalic].present;

  // regular
  faces_[Regular].srcIndex = Regular;
  faces_[Regular].weight = 400;
  faces_[Regular].wantItalic = false;

  // bold
  faces_[Bold].srcIndex = haveB ? Bold : Regular;
  faces_[Bold].weight = haveB ? 400 : 700;
  faces_[Bold].wantItalic = false;

  // italic
  faces_[Italic].srcIndex = haveI ? Italic : Regular;
  faces_[Italic].weight = 400;
  faces_[Italic].wantItalic = !haveI;  // oblique/axis only when using the roman source

  // bold-italic: dedicated file > bold-of-italic-file > italic-of-bold-file > roman
  Face& bi = faces_[BoldItalic];
  if (haveBI) {
    bi.srcIndex = BoldItalic;
    bi.weight = 400;
    bi.wantItalic = false;
  } else if (haveI) {
    bi.srcIndex = Italic;
    bi.weight = 700;  // wght axis / faux bold on the italic design
    bi.wantItalic = false;
  } else if (haveB) {
    bi.srcIndex = Bold;
    bi.weight = 400;
    bi.wantItalic = true;  // oblique on the bold design
  } else {
    bi.srcIndex = Regular;
    bi.weight = 700;
    bi.wantItalic = true;
  }
}

bool TtfEpdFont::load(const uint16_t pointSize, const bool twoBit, const size_t glyphCacheBytes,
                      const uint16_t maxGlyphs) {
  loaded_ = false;
  if (!sources_[Regular].present) return false;
  pointSize_ = pointSize;
  // CrossPoint speaks point-size-at-150-DPI (matching the .cpfont converter's
  // FT_Set_Char_Size(size, size, 150, 150)); FreeInkFont speaks pixels. Convert
  // so vector fonts match the on-glyph size and metrics of the bitmap fonts:
  //   ppem = pointSize * 150 / 72, kept in 26.6 so the fractional part survives
  // (glyphs raster and advance at the exact ppem; the per-face sizePx is the
  // rounded form for the integer-pixel Font API).
  size26_6_ = (static_cast<uint32_t>(pointSize) * FONT_RASTER_DPI * 64u + 36u) / 72u;
  const uint16_t sizePx = static_cast<uint16_t>((size26_6_ + 32u) >> 6);
  resolveFaces();
  for (int i = 0; i < 4; ++i) {
    Face& f = faces_[i];
    f.owner = this;
    f.twoBit = twoBit;
    f.sizePx = sizePx;
    f.cap = glyphCacheBytes;
    f.maxGlyphs = maxGlyphs;
    f.inited = false;
    f.ready = false;
    f.initFailures = 0;
    // Flush the glyph/kern caches, not just the arena cursor: faultGlyph
    // consults the lookup tables before anything else, so entries rasterized
    // at a previous size would serve stale metrics — and their bitmaps get
    // overwritten as new-size glyphs refill the arena from offset 0.
    flushFace(f);
    f.ligPairCount = 0;                  // re-resolved in initFace; stale pairs must not leak
    for (uint32_t& g : f.ligGid) g = 0;  // across a reload with new sources
  }
  initFace(faces_[0]);  // regular eagerly: validates the font + gives metrics
  if (!faces_[0].ready) return false;
  for (int i = 1; i < 4; ++i) setupFace(faces_[i]);  // handlers + placeholder metrics (regular's)
  loaded_ = true;
  return true;
}

void TtfEpdFont::initFace(Face& f) {
  if (f.inited && f.ready) return;
  if (f.initFailures >= 2) return;
  const Source& s = sources_[f.srcIndex];
  if (!s.present) {
    f.ready = false;
    f.inited = true;
    return;
  }
  const uint32_t psramBefore = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  const uint32_t internalBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const int64_t initStart = LayoutProfile::nowUs();
  const auto tryInit = [&]() {
    return s.streamed ? f.ft.initStream(s.read, s.ctx, s.fileSize, f.sizePx, f.weight, f.wantItalic)
                      : f.ft.init(s.data, s.len, f.sizePx, f.weight, f.wantItalic);
  };
  f.ready = tryInit();
  if (!f.ready) {
    evictionLocked_ = true;
    reclaimHeap(16 * 1024);
    evictionLocked_ = false;
    f.ready = tryInit();
  }
  if (!f.ready) {
    // Transient failure under heap pressure; leave f.inited false so a later fault can retry,
    // but bound retries so a persistent failure doesn't thrash the reclaim on every glyph.
    // faultGlyph serves a failed style from the regular face meanwhile.
    f.inited = false;
    f.initFailures++;
    SdDebugLog::log("TTF", "face init failed style=%d pt=%u try=%u why=%d err=%d internal=%u psram=%u",
                    static_cast<int>(&f - faces_), (unsigned)pointSize_, (unsigned)f.initFailures,
                    static_cast<int>(f.ft.lastInitFailure()), f.ft.lastInitError(),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return;
  }
  f.initFailures = 0;
  f.inited = true;
  // Temporary diagnostic: users > 1 means this size joined an already-open FreeType face.
  SdDebugLog::log("TTF", "face up style=%d pt=%u users=%d ms=%lu psram %u->%u internal %u->%u",
                  static_cast<int>(&f - faces_), (unsigned)pointSize_, f.ft.faceUsers(),
                  (unsigned long)((LayoutProfile::nowUs() - initStart) / 1000), (unsigned)psramBefore,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)internalBefore,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  if (f.ready) {
    // Full auto-hinting + stem darkening pair with the BW-aware quantizer in
    // faultGlyph: the 50% ink threshold needs stems snapped to full-coverage
    // pixels or strokes break up / vary per letter on BW page turns (see
    // platformio.ini's FREEINK_FONT_ENABLE_AUTOHINT note). Auto (both axes)
    // rather than Light (vertical only): Light leaves stem WIDTHS fractional,
    // so the ink threshold prints the same-width stem as 1px or 2px depending
    // on each glyph's horizontal phase — visibly uneven letter weights. Auto
    // equalizes stem widths across the face. Darkening nudges borderline-thin
    // strokes over the threshold.
    freeink::font::FtFont::RenderOptions ro;
    ro.hinting = freeink::font::FtFont::HintingMode::Auto;
    ro.stemDarkening = true;
    // FtFont's faux bold is pixelSize/26; a text-weight step is a quarter of that,
    // negative steps thinning the outline instead.
    ro.embolden26_6 = textWeight_ * static_cast<int32_t>(size26_6_) / 104;
    if (!f.ft.setRenderOptions(ro)) {
      LOG_ERR("TTF", "Auto hinting unavailable (FREEINK_FONT_ENABLE_AUTOHINT not compiled)");
    }
    // GPOS kerning for RESIDENT faces only (they borrow a view into the font
    // bytes — free). Unlike GSUB, GPOS must stay resident for render-time
    // pair queries, and a STREAMED face would need an owned DRAM copy exactly
    // when the C3 is poorest (a font big enough to stream, i.e. CJK, where
    // Latin pair kerning barely matters). Budget 0 = streamed faces skip it.
    f.ft.setGposByteBudget(0);
    resolveLigatures(f);
  }
  // Caches are NOT pre-reserved: the byte arena (f.bmp) and the glyph tables
  // grow on demand in faultGlyph and converge on the book's page needs (see the
  // header's memory note). f.cap is only the hard ceiling that triggers a flush.
  setupFace(f);
}

void TtfEpdFont::resolveLigatures(Face& f) {
  // One GSUB pass per face init: resolve the standard Latin ligatures to glyph
  // IDs, then drop the table — nothing else queries GSUB, so a streamed face
  // never keeps its (budgeted) table copy resident.
  static constexpr uint32_t kComps[5][3] = {
      {'f', 'f', 0}, {'f', 'i', 0}, {'f', 'l', 0}, {'f', 'f', 'i'}, {'f', 'f', 'l'}};
  f.ft.setGsubByteBudget(48 * 1024);  // C3 DRAM discipline: oversized GSUB → no ligatures, not OOM
  for (int i = 0; i < 5; ++i) f.ligGid[i] = f.ft.ligatureGlyphId(kComps[i], kComps[i][2] ? 3 : 2);
  f.ft.releaseLigatureTable();

  // Pair table for EpdFont::applyLigatures(), keyed on the U+FB00–FB04
  // presentation codepoints. A ligature is usable if GSUB named a glyph or the
  // cmap maps the presentation codepoint directly. Entries are appended in
  // ascending key order (the ff/fi/fl keys sort below the FB00-chained ones).
  auto avail = [&f](const int i) { return f.ligGid[i] != 0 || f.ft.hasGlyph(0xFB00u + i); };
  f.ligPairCount = 0;
  auto add = [&f](const uint32_t left, const uint32_t right, const uint32_t out) {
    f.ligPairs[f.ligPairCount++] = EpdLigaturePair{(left << 16) | right, out};
  };
  if (avail(0)) add('f', 'f', 0xFB00);
  if (avail(1)) add('f', 'i', 0xFB01);
  if (avail(2)) add('f', 'l', 0xFB02);
  if (avail(0)) {  // ffi/ffl chain through the ff result as the new left
    if (avail(3)) add(0xFB00, 'i', 0xFB03);
    if (avail(4)) add(0xFB00, 'l', 0xFB04);
  }
}

void TtfEpdFont::setupFace(Face& f) {
  // Metrics from this face once live, else borrow the (always-live) regular
  // face's — same font/size, so a fine placeholder until this face is faulted.
  freeink::font::FtFont& src = f.ready ? f.ft : faces_[0].ft;
  // Fractional-ppem line metrics, rounded once here rather than per-call.
  freeink::font::FtFont::LineMetrics lm;
  int ascent, lineHeight;
  if (src.lineMetrics26_6(f.owner->size26_6_, lm)) {
    ascent = static_cast<int>((lm.ascender26_6 + 32) >> 6);
    lineHeight = static_cast<int>((lm.height26_6 + 32) >> 6);
  } else {
    ascent = src.ascent(f.sizePx);
    lineHeight = src.lineHeight(f.sizePx);
  }
  f.data = EpdFontData{};
  f.data.advanceY = static_cast<uint8_t>(lineHeight > 255 ? 255 : (lineHeight < 0 ? 0 : lineHeight));
  f.data.ascender = ascent;
  f.data.descender = lineHeight - ascent > 0 ? lineHeight - ascent : 0;
  f.data.is2Bit = f.twoBit;
  f.data.glyphMissHandler = &TtfEpdFont::missThunk;
  f.data.glyphMissCtx = &f;
  f.data.coverageHandler = &TtfEpdFont::coverageThunk;
  f.data.vectorBitmapHandler = &TtfEpdFont::bitmapThunk;
  // GSUB-derived ligature pairs (resolveLigatures). Empty until this face
  // inits — a lazy style renders its first pass ligature-free, then picks
  // them up once its glyphs fault the face in.
  f.data.ligaturePairs = f.ligPairCount ? f.ligPairs : nullptr;
  f.data.ligaturePairCount = f.ligPairCount;
  f.data.kernHandler = &TtfEpdFont::kernThunk;
}

void TtfEpdFont::flushFace(Face& f) {
  f.glyphs.clear();
  f.cps.clear();
  f.slot.clear();
  f.kernKeys.clear();
  f.kernVals.clear();
  f.used = 0;
  f.coreCount = 0;
  f.coreUsed = 0;
  f.coreSealed = false;
}

void TtfEpdFont::trimTail(Face& f) {
  size_t w = 0;
  for (size_t r = 0; r < f.cps.size(); ++r) {
    if (f.slot[r] < f.coreCount) {
      f.cps[w] = f.cps[r];
      f.slot[w] = f.slot[r];
      ++w;
    }
  }
  f.cps.resize(w);
  f.slot.resize(w);
  f.glyphs.resize(f.coreCount);
  f.used = f.coreUsed;
}

void TtfEpdFont::clearCache() {
  // Keeps the cached glyphs. Every page render and prewarm scope calls this, and a CJK page
  // re-rasterizes ~1 s of glyphs from the outlines after a flush, most of them the same
  // characters as the page before; dropping them also threw away the next-page prewarm and made
  // word select re-rasterize the page it was opened on. The caches stay bounded by f.cap and
  // f.maxGlyphs (faultGlyph drops the non-core glyphs when full), load() flushes on a size or weight change,
  // and releaseResidentCaches() still frees them under heap pressure.
}

void TtfEpdFont::releaseResidentCaches() {
  if (evictionLocked_) return;  // mid-fault: this font's faces are live
  for (int i = 0; i < 4; ++i) {
    Face& f = faces_[i];
    f.initFailures = 0;
    // Actually RELEASE the caches (swap-with-empty frees capacity; clear() alone
    // would not).
    flushFace(f);
    freeink::font::PsramVector<uint8_t>().swap(f.bmp);
    freeink::font::PsramVector<EpdGlyph>().swap(f.glyphs);
    freeink::font::PsramVector<uint32_t>().swap(f.cps);
    freeink::font::PsramVector<uint16_t>().swap(f.slot);
    freeink::font::PsramVector<uint64_t>().swap(f.kernKeys);
    freeink::font::PsramVector<int8_t>().swap(f.kernVals);
    // Keep the regular face's FreeType face live so coverage()/metrics still
    // answer without a reload (mirrors SD keeping its interval table resident).
    // Shed the lazy bold/italic/bold-italic faces entirely; they re-init on the
    // next glyph fault for that style.
    if (i == 0) continue;
    if (f.inited) {
      f.ft.deinit();
      f.inited = false;
      f.ready = false;
    }
  }
}

void TtfEpdFont::noteDroppedGlyph(const uint32_t cp, const char* why) {
  // A dropped glyph draws as a gap: count them, and log the first few of each boot with the
  // memory that was left, so "kanji missing" can be told apart from a font that lacks them.
  const uint32_t dropped = ++droppedGlyphs_;
  lastDropMs_ = millis();
  if (lastDropMs_ == 0) lastDropMs_ = 1;
  if (dropped <= 20 || (dropped % 100) == 0) {
    SdDebugLog::log("TTF", "glyph dropped U+%04X why=%s pt=%u n=%u internal=%u psram=%u psramLargest=%u",
                    static_cast<unsigned>(cp), why, static_cast<unsigned>(pointSize_), static_cast<unsigned>(dropped),
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
  }
}

const EpdGlyph* TtfEpdFont::faultGlyph(Face& f, const uint32_t cp) {
  if (!f.inited) initFace(f);
  if (!f.ready) {
    // A bold/italic face that cannot init draws as regular rather than as nothing: the styles
    // share one source, so advances match and layout is unchanged. bitmapThunk finds the
    // regular face's arena from the glyph pointer.
    return &f != &faces_[0] && faces_[0].ready ? faultGlyph(faces_[0], cp) : nullptr;
  }
  {
    const auto it = std::lower_bound(f.cps.begin(), f.cps.end(), cp);
    if (it != f.cps.end() && *it == cp) return &f.glyphs[f.slot[static_cast<size_t>(it - f.cps.begin())]];
  }

  LayoutProfile::Scope profScope(LayoutProfile::totals.glyphUs);
  if (LayoutProfile::active) ++LayoutProfile::totals.glyphFaults;

  // Resolve to a glyph ID: cmap first, then the GSUB result for the ligature
  // presentation codepoints (whose glyphs commonly have no cmap entry at all).
  freeink::font::FtFont::GlyphId gid = f.ft.glyphId(cp);
  if (gid == 0 && cp >= 0xFB00u && cp <= 0xFB04u) gid = f.ligGid[cp - 0xFB00u];
  const uint32_t size26_6 = f.owner->size26_6_;
  // A sign the font lacks but its letters can spell (CJK fonts rarely carry ™).
  freeink::font::GlyphBitmap composed{};
  std::unique_ptr<uint8_t[]> composedPixels;
  int32_t composedAdvance26_6 = 0;
  const bool isComposed = gid == 0 && composeSign(f, cp, size26_6, composed, composedPixels, composedAdvance26_6);
  if (gid == 0 && !isComposed && cp != REPLACEMENT_GLYPH) return nullptr;

  // The metrics pass costs a second glyph load per miss, but retains the
  // fractional advance; GlyphBitmap.advance is whole pixels. Truncate to 12.4
  // below so only the renderer rounds advance + kerning to whole pixels.
  const freeink::font::GlyphBitmap* g;
  freeink::font::FtFont::GlyphMetrics gm;
  bool haveMetrics;
  if (isComposed) {
    g = &composed;
    gm.advance26_6 = composedAdvance26_6;
    haveMetrics = true;
  } else {
    {
      LayoutProfile::Scope rasterScope(LayoutProfile::totals.rasterUs);
      g = f.ft.rasterizeGlyph26_6(gid, size26_6);
    }
    // The advance comes from the load the raster just did; only a failed raster loads again.
    haveMetrics = g != nullptr;
    if (g) {
      gm.advance26_6 = f.ft.lastLinearAdvance26_6();
    } else {
      haveMetrics = f.ft.metricsGlyph26_6(gid, size26_6, gm);
    }
  }
  // FreeType could not rasterize a glyph the font has: out of memory, not a missing character.
  // A glyph too large for the bounds stays failed; only a load/render/buffer failure is transient.
  using Failure = freeink::font::FtFont::GlyphFailure;
  bool dropped = !isComposed && g == nullptr && gid != 0 && f.ft.lastGlyphFailure() != Failure::Bounds &&
                 f.ft.lastGlyphFailure() != Failure::MissingGlyph;
  uint32_t px = (g && g->pixels) ? static_cast<uint32_t>(g->width) * g->height : 0;
  size_t bytes = px ? (f.twoBit ? (px + 3) / 4 : (px + 7) / 8) : 0;
  if (bytes > f.cap) {
    bytes = 0;
    px = 0;
  }
  if (!f.coreSealed && (f.glyphs.size() >= (f.maxGlyphs * 3u) / 4u || f.used + bytes > (f.cap * 3) / 4)) {
    f.coreSealed = true;
    f.coreCount = static_cast<uint16_t>(f.glyphs.size());
    f.coreUsed = f.used;
  }
  if (f.glyphs.size() >= f.maxGlyphs || f.used + bytes > f.cap) {
    if (LayoutProfile::active) ++LayoutProfile::totals.glyphFlushes;
    trimTail(f);
    if (f.glyphs.size() >= f.maxGlyphs || f.used + bytes > f.cap) flushFace(f);
  }

  // All growth below is exact and heap-checked (see reserveChecked). On a
  // failed grow, ask the memory manager to evict rebuildable caches (render
  // glyph cache, other fonts' arenas — evictionLocked_ keeps THIS font's
  // faces alive) and retry once. After that: a failed table grow is an
  // uncached miss (caller skips the glyph this pass); a failed arena grow
  // degrades to an advance-only glyph so layout survives.
  static constexpr size_t kTableStep = 64;
  const auto growTables = [&]() {
    return reserveChecked(f.glyphs, f.glyphs.size() + 1, kTableStep, f.maxGlyphs) &&
           reserveChecked(f.cps, f.cps.size() + 1, kTableStep, f.maxGlyphs) &&
           reserveChecked(f.slot, f.slot.size() + 1, kTableStep, f.maxGlyphs);
  };
  // A dropped glyph is retried on every draw (it is not cached); while memory stays short, the
  // retry must not flush the other caches each time, or one page re-rasterizes itself over and
  // over. So no eviction within a second of the last drop.
  const auto evictOthers = [&]() {
    if (lastDropMs_ != 0 && millis() - lastDropMs_ < 1000) return;
    evictionLocked_ = true;
    reclaimHeap(16 * 1024);
    evictionLocked_ = false;
  };
  if (!growTables()) {
    evictOthers();
    if (!growTables()) {
      noteDroppedGlyph(cp, "table");
      return nullptr;
    }
  }
  if (px && !reserveChecked(f.bmp, f.used + bytes, 4096, f.cap)) {
    evictOthers();
    if (!reserveChecked(f.bmp, f.used + bytes, 4096, f.cap)) {
      bytes = 0;
      px = 0;
      dropped = true;
    }
  }

  EpdGlyph eg{};
  const int32_t adv12_4 = haveMetrics ? fp4::truncate26_6_to_4(gm.advance26_6) : (g ? g->advance << 4 : 0);
  eg.advanceX = static_cast<uint16_t>(adv12_4 < 0 ? 0 : adv12_4);
  if (px && g && g->pixels) {
    // Grow the byte arena on demand toward the book's page high-water mark.
    // flush above guarantees f.used + bytes <= f.cap, so this never exceeds the
    // ceiling; capacity is retained across page turns (clearCache keeps it).
    if (f.bmp.size() < f.used + bytes) f.bmp.resize(f.used + bytes, 0);
    uint8_t* dst = f.bmp.data() + f.used;
    for (size_t i = 0; i < bytes; ++i) dst[i] = 0;
    for (uint32_t i = 0; i < px; ++i) {
      const uint8_t a = g->pixels[i];
      if (f.twoBit) {
        // Same 25/50/75% level thresholds as the .cpfont converter
        // (fontconvert_sdcard.py's 4-bit >=4/8/12 downsample), so a TTF face
        // prints at the same stroke weight as its .cpfont rendition. The BW
        // page-turn pass inks ANY nonzero level, so the 25% start is what
        // gives CJK strokes their full weight; starting at 50% rendered
        // visibly thinner than cpfont.
        const uint8_t v = a < 64 ? 0 : a < 128 ? 1 : a < 192 ? 2 : 3;
        dst[i >> 2] |= static_cast<uint8_t>(v << ((3 - (i & 3)) * 2));
      } else if (a >= 128) {
        dst[i >> 3] |= static_cast<uint8_t>(1u << (7 - (i & 7)));
      }
    }
    eg.width = static_cast<uint8_t>(g->width);
    eg.height = static_cast<uint8_t>(g->height);
    eg.left = g->xoff;
    // FreeInkFont's yoff is negative-above (top offset from baseline); CrossPoint's
    // EpdGlyph.top is positive-above (renderer computes screen Y = cursorY - top,
    // matching the .cpfont converter's top = FreeType bitmap_top). Flip the sign.
    eg.top = static_cast<int16_t>(-g->yoff);
    eg.dataOffset = static_cast<uint32_t>(f.used);
    eg.dataLength = static_cast<uint16_t>(bytes);
    f.used += bytes;
  } else {
    eg.dataOffset = static_cast<uint32_t>(f.used);
    eg.dataLength = 0;
  }

  if (dropped) {
    noteDroppedGlyph(cp, g == nullptr ? "raster" : "arena");
    eg.dataLength = 0;
    f.transient = eg;
    return &f.transient;
  }
  f.glyphs.push_back(eg);
  const uint16_t newIdx = static_cast<uint16_t>(f.glyphs.size() - 1);
  const auto it = std::lower_bound(f.cps.begin(), f.cps.end(), cp);
  const size_t pos = static_cast<size_t>(it - f.cps.begin());
  f.cps.insert(it, cp);
  f.slot.insert(f.slot.begin() + pos, newIdx);
  return &f.glyphs[newIdx];
}

int8_t TtfEpdFont::faultKern(Face& f, const uint32_t leftCp, const uint32_t rightCp) {
  if (leftCp == 0 || rightCp == 0) return 0;
  if (!f.inited) initFace(f);
  if (!f.ready) return 0;
  const uint64_t key = (uint64_t(leftCp) << 32) | rightCp;
  {
    const auto it = std::lower_bound(f.kernKeys.begin(), f.kernKeys.end(), key);
    if (it != f.kernKeys.end() && *it == key) return f.kernVals[static_cast<size_t>(it - f.kernKeys.begin())];
  }

  LayoutProfile::Scope profScope(LayoutProfile::totals.kernUs);
  if (LayoutProfile::active) ++LayoutProfile::totals.kernFaults;

  // 26.6 → 4.4 (round-half-away), clamped to the int8 contract (±8px, far
  // beyond any real kern at reader sizes).
  const int32_t k26 = f.ft.kerning26_6(leftCp, rightCp, f.owner->size26_6_);
  int32_t k4 = (k26 + (k26 < 0 ? -2 : 2)) / 4;
  if (k4 < -128) k4 = -128;
  if (k4 > 127) k4 = 127;

  // Text uses few distinct pairs; the cap only guards against pathological
  // content churning the cache without bound.
  static constexpr size_t kKernCap = 512;
  if (f.kernKeys.size() >= kKernCap) {
    f.kernKeys.clear();
    f.kernVals.clear();
  }
  // One-time exact reserve: with capacity pinned at the cap, the sorted
  // inserts below never touch the allocator. Uncached result if the heap
  // cannot fund the cache at all.
  if (!reserveChecked(f.kernKeys, kKernCap, kKernCap, kKernCap) ||
      !reserveChecked(f.kernVals, kKernCap, kKernCap, kKernCap)) {
    return static_cast<int8_t>(k4);
  }
  const auto it = std::lower_bound(f.kernKeys.begin(), f.kernKeys.end(), key);
  const size_t pos = static_cast<size_t>(it - f.kernKeys.begin());
  f.kernKeys.insert(it, key);
  f.kernVals.insert(f.kernVals.begin() + pos, static_cast<int8_t>(k4));
  return static_cast<int8_t>(k4);
}

const EpdGlyph* TtfEpdFont::missThunk(void* ctx, const uint32_t codepoint) {
  Face* f = static_cast<Face*>(ctx);
  return f->owner->faultGlyph(*f, codepoint);
}
int8_t TtfEpdFont::kernThunk(void* ctx, const uint32_t leftCp, const uint32_t rightCp) {
  Face* f = static_cast<Face*>(ctx);
  return f->owner->faultKern(*f, leftCp, rightCp);
}
const uint8_t* TtfEpdFont::bitmapThunk(void* ctx, const EpdGlyph* glyph) {
  if (glyph == nullptr || glyph->dataLength == 0) return nullptr;
  const Face* f = static_cast<Face*>(ctx);
  // A glyph borrowed from the regular face (see faultGlyph) lives in that face's arena.
  const Face& reg = f->owner->faces_[0];
  const bool borrowed =
      f != &reg && !reg.glyphs.empty() && glyph >= reg.glyphs.data() && glyph < reg.glyphs.data() + reg.glyphs.size();
  return (borrowed ? reg : *f).bmp.data() + glyph->dataOffset;
}
bool TtfEpdFont::coverageThunk(void* ctx, const uint32_t codepoint) {
  // All styles share one file → coverage comes from the always-live regular face.
  Face& reg = static_cast<Face*>(ctx)->owner->faces_[0];
  if (reg.ft.hasGlyph(codepoint)) return true;
  // Signs composeSign spells from the font's own letters.
  if (codepoint == 0x2122u) return reg.ft.hasGlyph('T') && reg.ft.hasGlyph('M');
  if (codepoint == 0x2120u) return reg.ft.hasGlyph('S') && reg.ft.hasGlyph('M');
  // Ligature presentation codepoints resolvable through GSUB despite no cmap
  // entry (some EPUBs carry literal U+FB01/U+FB02 in their text).
  return codepoint >= 0xFB00u && codepoint <= 0xFB04u && reg.ligGid[codepoint - 0xFB00u] != 0;
}

EpdFontFamily TtfEpdFont::family() const {
  return EpdFontFamily(pointSize_, &faces_[0].font, &faces_[1].font, &faces_[2].font, &faces_[3].font);
}

bool TtfEpdFont::build(const char* utf8) {
  if (!loaded_) return false;
  flushFace(faces_[0]);
  return addCoverage(utf8);
}
bool TtfEpdFont::addCoverage(const char* utf8) {
  if (!loaded_ || utf8 == nullptr) return false;
  const auto* p = reinterpret_cast<const unsigned char*>(utf8);
  while (*p != '\0') faultGlyph(faces_[0], syntheticGlyph::drawnAs(utf8NextCodepoint(&p)));
  return true;
}

bool TtfEpdFont::composeSign(Face& f, const uint32_t cp, const uint32_t size26_6, freeink::font::GlyphBitmap& out,
                             std::unique_ptr<uint8_t[]>& pixels, int32_t& advance26_6) {
  // Superscript letter pairs, drawn at 55% and raised to the capital height.
  const char* letters = cp == 0x2122 ? "TM" : cp == 0x2120 ? "SM" : nullptr;
  if (letters == nullptr) return false;
  const freeink::font::FtFont::GlyphId capGid = f.ft.glyphId(static_cast<uint8_t>(letters[0]));
  if (capGid == 0) return false;
  const freeink::font::GlyphBitmap* cap = f.ft.rasterizeGlyph26_6(capGid, size26_6);
  if (cap == nullptr) return false;
  const int capTop = cap->yoff;  // negative: the full-size capital's top above the baseline
  const uint32_t small26_6 = size26_6 * 55 / 100;

  struct Part {
    int x = 0, yoff = 0, w = 0, h = 0;
    std::unique_ptr<uint8_t[]> px;
  } parts[2];
  int pen = 0;
  int32_t adv26_6 = 0;
  int top = 0, bottom = 0, right = 0, left = 0;
  bool any = false;
  for (int i = 0; i < 2; ++i) {
    const freeink::font::FtFont::GlyphId gid = f.ft.glyphId(static_cast<uint8_t>(letters[i]));
    const freeink::font::GlyphBitmap* g = gid ? f.ft.rasterizeGlyph26_6(gid, small26_6) : nullptr;
    if (g == nullptr) return false;
    Part& p = parts[i];
    p.x = pen + g->xoff;
    p.w = g->width;
    p.h = g->height;
    p.yoff = g->yoff;
    if (p.w && p.h) {
      p.px = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(p.w) * p.h);
      if (!p.px) return false;
      memcpy(p.px.get(), g->pixels, static_cast<size_t>(p.w) * p.h);
    }
    adv26_6 += f.ft.lastLinearAdvance26_6();
    pen = static_cast<int>(adv26_6 >> 6);
  }
  // Raise the pair so its capitals' tops meet the full-size capital's.
  const int lift = capTop - std::min(parts[0].yoff, parts[1].yoff);
  for (int i = 0; i < 2; ++i) {
    const Part& p = parts[i];
    if (!p.w || !p.h) continue;
    const int pTop = p.yoff + lift;
    if (!any) {
      left = p.x;
      right = p.x + p.w;
      top = pTop;
      bottom = pTop + p.h;
      any = true;
    } else {
      left = std::min(left, p.x);
      right = std::max(right, p.x + p.w);
      top = std::min(top, pTop);
      bottom = std::max(bottom, pTop + p.h);
    }
  }
  if (!any) return false;
  const int w = right - left;
  const int h = bottom - top;
  if (w <= 0 || h <= 0 || w > 255 || h > 255) return false;
  pixels = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(w) * h);
  if (!pixels) return false;
  memset(pixels.get(), 0, static_cast<size_t>(w) * h);
  for (const Part& p : parts) {
    if (!p.px) continue;
    for (int r = 0; r < p.h; ++r) {
      uint8_t* dst = pixels.get() + static_cast<size_t>(p.yoff + lift - top + r) * w + (p.x - left);
      const uint8_t* src = p.px.get() + static_cast<size_t>(r) * p.w;
      for (int c = 0; c < p.w; ++c) dst[c] = std::max(dst[c], src[c]);
    }
  }
  out.pixels = pixels.get();
  out.width = static_cast<uint16_t>(w);
  out.height = static_cast<uint16_t>(h);
  out.xoff = static_cast<int16_t>(left);
  out.yoff = static_cast<int16_t>(top);
  out.advance = static_cast<int16_t>(adv26_6 >> 6);
  // A little air after it, as the font's own sign would have.
  advance26_6 = adv26_6 + (size26_6 / 16);
  return true;
}

const freeink::font::GlyphBitmap* TtfEpdFont::rasterizeScaled(const uint32_t cp, const int num, const int den) {
  Face& f = faces_[0];
  if (!f.inited) initFace(f);
  if (!f.ready || num < 1 || den < 1 || num > 8 * den) return nullptr;
  const freeink::font::FtFont::GlyphId gid = f.ft.glyphId(cp);
  if (gid == 0) return nullptr;
  return f.ft.rasterizeGlyph26_6(gid, static_cast<uint32_t>(static_cast<uint64_t>(size26_6_) * num / den));
}

size_t TtfEpdFont::cacheBytes() const {
  size_t total = 0;
  for (const Face& f : faces_) {
    total += f.bmp.capacity() + f.glyphs.capacity() * sizeof(EpdGlyph) + f.cps.capacity() * sizeof(uint32_t) +
             f.slot.capacity() * sizeof(uint16_t) + f.kernKeys.capacity() * sizeof(uint64_t) + f.kernVals.capacity();
  }
  return total;
}

int TtfEpdFont::liveFaces() const {
  int n = 0;
  for (const Face& f : faces_) n += f.ready ? 1 : 0;
  return n;
}

uint32_t TtfEpdFont::contentKey() const {
  uint32_t h = 2166136261u;
  const auto mix = [&h](const uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      h ^= (v >> (i * 8)) & 0xFFu;
      h *= 16777619u;
    }
  };
  mix(size26_6_);
  mix(static_cast<uint32_t>(static_cast<int32_t>(textWeight_)));
  for (const Source& s : sources_) {
    mix(s.present ? 1u : 0u);
    mix(s.streamed ? static_cast<uint32_t>(s.fileSize) : s.len);
  }
  for (const Face& f : faces_) {
    mix(f.twoBit ? 1u : 0u);
    mix(f.srcIndex);
    mix(static_cast<uint32_t>(f.weight));
    mix(f.wantItalic ? 1u : 0u);
  }
  // The regular face's line metrics tell apart two files of the same size.
  mix(static_cast<uint32_t>(faces_[0].data.ascender));
  mix(faces_[0].data.advanceY);
  return h;
}

void TtfEpdFont::visitCachedGlyphs(const uint8_t style, const uint32_t* cps, const size_t count,
                                   const GlyphVisitor visit, void* ctx) const {
  if (!loaded_ || cps == nullptr || style >= 4 || visit == nullptr) return;
  const Face& f = faces_[style];
  for (size_t i = 0; i < count; ++i) {
    const auto it = std::lower_bound(f.cps.begin(), f.cps.end(), cps[i]);
    if (it == f.cps.end() || *it != cps[i]) continue;
    const EpdGlyph& g = f.glyphs[f.slot[static_cast<size_t>(it - f.cps.begin())]];
    visit(ctx, cps[i], g, g.dataLength > 0 ? f.bmp.data() + g.dataOffset : nullptr);
  }
}

bool TtfEpdFont::restoreGlyph(const uint8_t style, const uint32_t cp, const EpdGlyph& glyph, const uint8_t* bitmap) {
  if (!loaded_ || style >= 4 || (glyph.dataLength > 0 && bitmap == nullptr)) return false;
  Face& f = faces_[style];
  const auto found = std::lower_bound(f.cps.begin(), f.cps.end(), cp);
  if (found != f.cps.end() && *found == cp) return true;
  // Only into free room: a restore never evicts what this session already cached.
  const size_t bytes = glyph.dataLength;
  if (f.glyphs.size() >= f.maxGlyphs || f.used + bytes > f.cap) return false;
  static constexpr size_t kTableStep = 64;
  if (!reserveChecked(f.glyphs, f.glyphs.size() + 1, kTableStep, f.maxGlyphs) ||
      !reserveChecked(f.cps, f.cps.size() + 1, kTableStep, f.maxGlyphs) ||
      !reserveChecked(f.slot, f.slot.size() + 1, kTableStep, f.maxGlyphs)) {
    return false;
  }
  if (bytes > 0) {
    if (!reserveChecked(f.bmp, f.used + bytes, 4096, f.cap)) return false;
    if (f.bmp.size() < f.used + bytes) f.bmp.resize(f.used + bytes, 0);
    memcpy(f.bmp.data() + f.used, bitmap, bytes);
  }
  EpdGlyph eg = glyph;
  eg.dataOffset = static_cast<uint32_t>(f.used);
  f.used += bytes;
  f.glyphs.push_back(eg);
  const uint16_t newIdx = static_cast<uint16_t>(f.glyphs.size() - 1);
  const auto it = std::lower_bound(f.cps.begin(), f.cps.end(), cp);
  const size_t pos = static_cast<size_t>(it - f.cps.begin());
  f.cps.insert(it, cp);
  f.slot.insert(f.slot.begin() + pos, newIdx);
  return true;
}

#endif  // CROSSPOINT_VECTOR_FONTS
