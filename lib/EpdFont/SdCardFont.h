#pragma once

#include <HalStorage.h>  // HalFile, held open across glyph misses (see glyphFile_)
#ifdef BOARD_HAS_PSRAM
#include <HalMemory.h>
#endif

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "EpdFont.h"
#include "EpdFontData.h"

// On-disk binary format version for .cpfont files. Defined as a preprocessor
// macro (rather than a constexpr) so it can be stringified into the SD-fonts
// release URL — see FONT_MANIFEST_URL in FontDownloadActivity.h. No integer
// suffix because stringification would include it (e.g. `4U` → `"4U"`).
//
// The canonical version for the build tooling lives in
// lib/EpdFont/scripts/cpfont_version.py. This firmware-side copy must be
// bumped manually when the firmware is updated to support a new format.
// Reader enforcement: SdCardFont::load().
#define CPFONT_VERSION 4

class SdCardFont {
 public:
  static constexpr uint16_t MAX_PAGE_GLYPHS = 512;
  // prewarmStyle: the bitmap arena did not fit the largest free block.
  // Distinct from a missed-glyph count so the caller can retry smaller.
  static constexpr int PREWARM_ARENA_TOO_LARGE = -2;
  static constexpr uint8_t MAX_STYLES = 4;

  SdCardFont() = default;
  ~SdCardFont();
  // Owns raw buffers freed in dtor — no shallow-copy semantics. Make any
  // accidental pass-by-value or move a compile-time error.
  SdCardFont(const SdCardFont&) = delete;
  SdCardFont& operator=(const SdCardFont&) = delete;
  SdCardFont(SdCardFont&&) = delete;
  SdCardFont& operator=(SdCardFont&&) = delete;

  // Load .cpfont file: reads header + intervals into RAM, records file layout offsets.
  // Supports v4 (multi-style) format.
  // Returns true on success.
  bool load(const char* path);

  // Pre-read glyphs needed for the given UTF-8 text from SD card.
  // styleMask: bitmask of styles to prewarm (bit 0=regular, 1=bold, 2=italic, 3=bolditalic).
  // Default 0x0F = all present styles.
  // When metadataOnly=true, only glyph metrics are loaded (no bitmap data).
  // Accumulative: codepoints already resident from an earlier prewarm stay resident (the
  // rebuild unions them with the request, budget permitting), so per-string callers converge
  // instead of evicting each other's glyphs on every repaint.
  // loadKernLig=false skips the kern/ligature class tables and the mini kern matrix. UI
  // fallback text (CJK titles, filenames) has no useful kern pairs, and the ~3KB class tables
  // are the size class that strands a TLS record buffer on a heap-tight screen. Reader-quality
  // paths keep the default.
  // Returns number of glyphs that couldn't be loaded (0 on full success).
  int prewarm(const char* utf8Text, uint8_t styleMask = 0x0F, bool metadataOnly = false, bool loadKernLig = true);

  // Multi-string variant: extracts codepoints from `textCount` strings fetched one at a time
  // through `getter`. A C-style callback, not std::function -- no closure heap allocation and
  // no per-signature binary bloat -- and callers never build a concatenated copy, which on a
  // heap-tight screen is a bare-new string append that abort()s. A null getter result skips
  // that index.
  using TextGetter = const char* (*)(const void* ctx, uint32_t index);
  int prewarm(TextGetter getter, const void* ctx, uint32_t textCount, uint8_t styleMask = 0x0F,
              bool metadataOnly = false, bool loadKernLig = true);

  // Build a compact advance-only table for layout measurement.
  // Extracts ALL unique codepoints from words (no MAX_PAGE_GLYPHS cap),
  // batch-reads advanceX from SD, stores in a sorted per-style table.
  // extraText: optional additional codepoints to warm in the same SD pass
  // (e.g. shaped Arabic presentation forms the measurement path will look up).
  // Returns number of codepoints not found in font coverage.
  int buildAdvanceTable(const char* utf8Text, uint8_t styleMask = 0x0F, const char* extraText = nullptr);
  // Packed variant: each segment holds consecutive NUL-terminated words (paragraph
  // word-arena chunks), scanned without per-word string objects.
  int buildAdvanceTablePacked(const char* const* segments, const size_t* segmentLens, size_t segmentCount,
                              bool includeSpace, bool includeHyphen, uint8_t styleMask = 0x0F,
                              const char* extraText = nullptr);
  int buildAdvanceTable(const std::deque<std::string>& words, bool includeHyphen, uint8_t styleMask = 0x0F,
                        const char* extraText = nullptr);

  // Look up advanceX for a codepoint from the advance table.
  // Returns the 12.4 fixed-point advance, or 0 if not found.
  uint16_t getAdvance(uint32_t codepoint, uint8_t style) const;

  // Look up the ink metrics (bitmap width + left bearing, both px) for a codepoint.
  // Returns false when the codepoint is not in the table or its bearing did not fit the
  // entry (kNoInkMetrics) — callers must then fall back to a real glyph lookup rather than
  // guess, since a wrong extent shifts line breaks.
  bool getInkMetrics(uint32_t codepoint, uint8_t style, uint8_t* outWidth, int8_t* outLeftBearing) const;

  // Returns true if advance table is populated for at least one style.
  bool hasAdvanceTable() const;

  // Free mini data for all styles and restore stub EpdFontData.
  // Preserves the persistent advance cache so repeated layout passes can reuse
  // previously fetched metrics.
  void clearCache();

  // clearCache() with the retention bets switched off: frees the per-style mini arenas
  // outright instead of keeping them for the next page (resetStyleMiniData only frees under
  // a heap floor or sustained underuse — see its comment). For callers that need the
  // contiguous heap back NOW and will not render book text before it is rebuilt, i.e. the
  // KOSync TLS handshake, whose 55 KB floor the retained arena is exactly big enough to
  // block. clearCache() alone does not guarantee that reclaim.
  void releaseCache();

  // Drop the persistent advance cache. Call when unloading the SD font or
  // when font/size/family/glyph-table state changes.
  void clearPersistentCache();

  // Returns pointer to the managed EpdFont for a given style.
  // Returns nullptr if the style is not present.
  EpdFont* getEpdFont(uint8_t style = 0);

  // Returns true if the given style is present in this font file.
  bool hasStyle(uint8_t style) const;

  // Resolve requested style bits to the closest present style.
  uint8_t resolveStyle(uint8_t style) const;

  // Resolve every requested style bit through fallback and return the actual
  // styles that need cache/advance preparation.
  uint8_t resolveStyleMask(uint8_t styleMask) const;

  // Number of styles present in this font file.
  uint8_t styleCount() const { return styleCount_; }

  // Returns true if the glyph pointer points into the overflow buffer.
  bool isOverflowGlyph(const EpdGlyph* glyph) const;

  // Returns the bitmap for an on-demand-loaded (overflow) glyph.
  const uint8_t* getOverflowBitmap(const EpdGlyph* glyph) const;

  // Extract SdCardFont* from an opaque glyphMissCtx pointer.
  // Used by GfxRenderer::getGlyphBitmap() to recover the SdCardFont from EpdFontData::glyphMissCtx.
  static SdCardFont* fromMissCtx(void* ctx);

  struct Stats {
    uint32_t prewarmTotalMs = 0;
    uint32_t sdReadTimeMs = 0;
    uint32_t seekCount = 0;
    uint32_t uniqueGlyphs = 0;
    uint32_t bitmapBytes = 0;
    // On-demand glyph loads that fell through the overflow ring into SD I/O
    // (open + seek + read per glyph, see onGlyphMiss). Non-zero on a text-heavy
    // screen means that screen is missing its prewarm — the single most useful
    // signal for diagnosing SD-font render/layout slowness.
    uint32_t overflowMisses = 0;
    uint32_t overflowMissMs = 0;
    // On-demand glyph bitmaps that failed to allocate (see onGlyphMiss). Each one is a
    // glyph drawText silently skips — visible on screen as a missing character. Counted
    // because that symptom otherwise has to be inferred from a low largest-free-block in
    // the logs, and only ever appeared as a serial LOG_ERR the device is not attached for.
    uint32_t bitmapOom = 0;
    // The last few codepoints that fell through to SD, newest at recentMissHead-1, and the
    // style of the newest. Names WHICH glyphs a screen keeps re-reading.
    static constexpr uint8_t RECENT_MISSES = 4;
    uint32_t recentMissCps[RECENT_MISSES] = {};
    // Overflow-ring bookkeeping: lookups served from the ring, entries evicted (by the slot or
    // byte cap, or a clear), clears of a non-empty ring, and misses that failed SD I/O (open,
    // seek or read) and so were never cached. A failed miss is retried on every draw.
    uint32_t overflowHits = 0;
    uint32_t overflowEvictions = 0;
    uint32_t overflowClears = 0;
    uint32_t overflowIoFails = 0;
    // Mini rebuilds (full SD pass) and requests the trimmed-mini guard served from the ring.
    uint32_t miniRebuilds = 0;
    uint32_t miniGuardSkips = 0;
    uint8_t recentMissHead = 0;
    uint8_t lastMissStyle = 0;
  };
  void logStats(const char* label = "SDCF");
  // Bytes releaseCache() would free right now: page arenas, kern/ligature tables, overflow ring.
  uint32_t releasableBytes() const;
  void resetStats();
  const Stats& getStats() const { return stats_; }
  const char* filePath() const { return filePath_; }
  // Current overflow ring occupancy and the byte cap an insertion would see right now.
  uint32_t overflowCount() const { return overflowCount_; }
  uint32_t overflowBytesUsed() const { return overflowBytes_; }
  uint32_t overflowBudgetNow() const { return overflowByteBudget(); }

  // Content hash of the file header + style TOC entries (computed during load).
  // Used to generate deterministic font IDs for section cache invalidation.
  uint32_t contentHash() const { return contentHash_; }

 private:
#ifdef BOARD_HAS_PSRAM
  // Prewarm reads nearby glyph bitmaps in one SD read through this window.
  static constexpr size_t BITMAP_READ_BYTES = 16 * 1024;
  HalMemory::PsramBuffer bitmapReadBuffer_;
#endif
  // Per-style metadata (parsed from file header/TOC)
  struct CpFontHeader {
    uint32_t intervalCount = 0;
    uint32_t glyphCount = 0;
    uint8_t advanceY = 0;
    int16_t ascender = 0;
    int16_t descender = 0;
    bool is2Bit = false;
    uint16_t kernLeftEntryCount = 0;
    uint16_t kernRightEntryCount = 0;
    uint8_t kernLeftClassCount = 0;
    uint8_t kernRightClassCount = 0;
    uint8_t ligaturePairCount = 0;
  };

  // All per-style data: file offsets, intervals, kern/lig, prewarm cache, EpdFont
  struct PerStyle {
    CpFontHeader header{};

    // File layout offsets for this style's data sections
    uint32_t intervalsFileOffset = 0;
    uint32_t glyphsFileOffset = 0;
    uint32_t kernLeftFileOffset = 0;
    uint32_t kernRightFileOffset = 0;
    uint32_t kernMatrixFileOffset = 0;
    uint32_t ligatureFileOffset = 0;
    uint32_t bitmapFileOffset = 0;

    // Full intervals loaded from file (kept in RAM for codepoint lookup)
    EpdUnicodeInterval* fullIntervals = nullptr;
    EPD_PACKED_BEGIN
    struct BmpInterval16 {
      uint16_t first;
      uint16_t last;
      uint16_t offset;
    } EPD_PACKED_ATTR;
    EPD_PACKED_END
    static_assert(sizeof(BmpInterval16) == 6, "BmpInterval16 must remain compact");
    BmpInterval16* bmpIntervals = nullptr;
    bool intervalsAreBmp16 = false;
    // The table may be shared with other styles and other loaded fonts; see releaseIntervals().

    // Persistent kern-class + ligature tables (lazy-loaded on first prewarm).
    // The full kern MATRIX is NOT resident — on Literata-class fonts a single
    // style's matrix is ~36-42KB contiguous, and 4 styles' worth won't fit
    // alongside bitmaps + framebuffer on a 380KB device. Only kernLeftClasses
    // and kernRightClasses (small codepoint→classId tables, ~3KB each) stay
    // resident; the matrix is reconstructed per-page as miniKernMatrix.
    EpdKernClassEntry* kernLeftClasses = nullptr;
    EpdKernClassEntry* kernRightClasses = nullptr;
    EpdLigaturePair* ligaturePairs = nullptr;
    bool kernLigLoaded = false;

    // Stub EpdFontData returned when not prewarmed
    EpdFontData stubData{};

    // Mini EpdFontData built during prewarm. Buffers are kept-if-fits across pages
    // (capacities below track allocated sizes): freeing and reallocating slightly
    // different sizes on every page turn was a primary heap fragmenter — each page's
    // freed hole rarely fit the next page's need, so maxAlloc eroded all session.
    // The per-render PrewarmScope calls clearCache() -> resetStyleMiniData(), which
    // keeps both the allocations AND the loaded data. Buffers: reuse means
    // ensureArrayCapacity early-returns once capacities converge on the book's
    // max, so page turns stop touching the allocator. Data: the next prewarm
    // subset-checks against the resident tables (see prewarmStyle), so the idle
    // prewarm of page N+1 serves the actual page turn with zero SD reads. Retention
    // is bounded two ways in resetStyleMiniData(): a heap floor frees outright
    // under pressure, and sustained underuse (an outlier page's oversized bitmap
    // arena) frees after a few consecutive low-use rebuilds. freeStyleMiniData()
    // remains the full teardown (zeroes capacities) for style eviction / font unload.
    EpdFontData miniData{};
    EpdUnicodeInterval* miniIntervals = nullptr;
    EpdGlyph* miniGlyphs = nullptr;
    uint8_t* miniBitmap = nullptr;
    uint32_t miniIntervalCount = 0;
    uint32_t miniGlyphCount = 0;
    uint32_t miniIntervalCapacity = 0;
    uint32_t miniGlyphCapacity = 0;
    uint32_t miniBitmapCapacity = 0;
    // Bitmap bytes the current page actually used (set by prewarmStyle), the
    // underuse-hysteresis signal; 0 = no bitmap built this scope (metadata-only
    // prewarm), which leaves the hysteresis counter untouched.
    uint32_t miniBitmapUsed = 0;
    // Exact bitmap bytes per glyph of the last requested set, for the arena retry.
    uint32_t measuredBytesPerGlyph = 0;
    uint8_t miniUnderuseRuns = 0;
    // True when the resident mini was built metadata-only (no bitmaps): it can
    // serve metadata requests but a full render request must rebuild.
    bool miniMetadataOnly = false;
    // True when the resident mini was cut to its heap budget, so some requested glyphs were
    // left out. A UI string missing a few of them is served from the overflow ring instead
    // of rebuilding: every rebuild re-trims and drops another string's glyphs.
    bool miniTrimmed = false;
    // Set by a rebuild, consumed by resetStyleMiniData: gates the underuse
    // hysteresis to one evaluation per rebuild (scopes reset twice, and subset
    // hits load nothing new to judge).
    bool miniHysteresisPending = false;

    // Per-page mini kern matrix (built by buildMiniKernMatrix on each full
    // prewarm). miniKernLeftClasses/miniKernRightClasses map ONLY the codepoints
    // used on the current page to renumbered class IDs (1..miniKern*ClassCount).
    // miniKernMatrix is a small miniKernLeftClassCount × miniKernRightClassCount
    // flat matrix. Typical Latin page: ~25×25 matrix = ~625 bytes per style vs
    // ~36KB for the full Literata matrix — ~50× reduction.
    EpdKernClassEntry* miniKernLeftClasses = nullptr;
    EpdKernClassEntry* miniKernRightClasses = nullptr;
    uint16_t miniKernLeftEntryCount = 0;
    uint16_t miniKernRightEntryCount = 0;
    uint8_t miniKernLeftClassCount = 0;
    uint8_t miniKernRightClassCount = 0;
    int8_t* miniKernMatrix = nullptr;
    // Kept-if-fits capacities, same rationale as the mini glyph buffers above.
    uint16_t miniKernLeftCapacity = 0;
    uint16_t miniKernRightCapacity = 0;
    uint32_t miniKernMatrixCapacity = 0;
    // True once the mini kern tables cover the resident mini glyph set (possibly
    // with no pairs). Subset hits skip the rebuild.
    bool miniKernBuilt = false;

    // The EpdFont whose data pointer we manage
    EpdFont epdFont{&stubData};
  };

  // Allocated once per load; EpdFont pointers remain stable until unload.
  std::unique_ptr<PerStyle[]> styles_;
  // Zero means absent; present styles store their array slot plus one.
  uint8_t styleSlots_[MAX_STYLES] = {};
  PerStyle& styleData(uint8_t style) { return styles_[styleSlots_[style] - 1]; }
  const PerStyle& styleData(uint8_t style) const { return styles_[styleSlots_[style] - 1]; }
  uint8_t styleCount_ = 0;

  char filePath_[128] = {};

  // Overflow context: glyphMissHandler needs to know which style it's serving
  struct OverflowContext {
    SdCardFont* self;
    uint8_t styleIdx;
  };
  OverflowContext overflowCtx_[MAX_STYLES] = {};

  // Shared on-demand overflow buffer (FIFO of glyphs loaded via glyphMissHandler), used by
  // every style the prewarm could not reach. Two caps, whichever binds first:
  //
  // OVERFLOW_CAPACITY bounds the entry array, which is a fixed member (28 B/slot, asserted
  // below). 8 could not hold the distinct letters of a single word, so common letters were
  // evicted between their own repeats and re-read from SD at ~27ms each; device logs showed 135
  // misses / 3688ms in one dictionary render.
  //
  // The byte cap bounds the bitmaps those slots point at, which the slot count alone does not:
  // dataLength is a uint16_t, and a CJK glyph measures ~295 B at reader size (a device trim log
  // read 28032 bytes / 95 glyphs) against ~50 B for Latin. So Latin text is bounded by slots,
  // CJK by bytes.
  //
  // The byte cap is computed per insertion (overflowByteBudget) rather than fixed, because the
  // old fixed 2048 held only ~7 CJK glyphs while a page needs hundreds. Two things make a
  // bigger ring safe here where a bigger prewarm arena was not:
  //
  //   - Ring bitmaps are individually allocated (~295 B each), so they fit in fragments no
  //     contiguous arena could use. On a heap reading free=30512 largest=7924, the arena is
  //     capped at 7924 while the ring is capped only by total free. The two do NOT compete for
  //     the same resource, which is exactly what the previous version of this comment got wrong.
  //   - Ring memory is reclaimable at any instant (evictOldestOverflow is O(1)), and a failed
  //     ring allocation is already graceful — glyphMissHandler nulls out and the glyph is
  //     skipped, never aborted.
  //
  // Still floored, because the lesson from the prewarm-arena crash applies to any cache: never
  // drain the heap. See overflowByteBudget for the formula and its device calibration.
  static constexpr uint32_t OVERFLOW_CAPACITY = 40;
  // Never below this: the previous fixed cap, so a tight heap is never worse than it was.
  static constexpr uint32_t OVERFLOW_MIN_BYTES = 2048;
  // Hard ceiling, reached only above ~44 KB free. Sized just past what OVERFLOW_CAPACITY can
  // hold in CJK (40 x ~295 B = 11800), so the slot cap binds marginally first on CJK and the
  // byte cap governs everywhere below the ceiling. Neither is dead weight.
  static constexpr uint32_t OVERFLOW_MAX_BYTES = 12 * 1024;
  // Total free heap the ring will not dip below. Lower than the prewarm arena's floor
  // (MINI_FREE_FLOOR, 24 KB) for the two reasons above — no contiguity demand, instantly
  // reclaimable — but present for the same reason it is there.
  static constexpr size_t OVERFLOW_FREE_FLOOR = 20 * 1024;
  struct OverflowEntry {
    EpdGlyph glyph;
    uint8_t* bitmap = nullptr;
    uint32_t codepoint = 0;
    uint8_t styleIdx = 0;
  };
  // The per-slot cost is multiplied by every resident SD font (SdCardFontManager::loaded_ holds
  // the reader size plus any UI CJK fallback sizes), so a silent growth here is not local.
  // Checked on the 32-bit target only; host tests have 8-byte pointers.
  static_assert(sizeof(void*) != 4 || sizeof(OverflowEntry) == 24,
                "OverflowEntry size feeds the OVERFLOW_CAPACITY budget");
  // Ring as head + count rather than next + count, so the OLDEST entry can be dropped in O(1)
  // (evictOldestOverflow) when the byte cap binds before the slot cap. Live entries are
  // overflow_[(overflowHead_ + i) % OVERFLOW_CAPACITY] for i in [0, overflowCount_).
  OverflowEntry overflow_[OVERFLOW_CAPACITY] = {};
  uint32_t overflowHead_ = 0;
  uint32_t overflowCount_ = 0;
  uint32_t overflowBytes_ = 0;
  // Free the oldest entry's bitmap and drop it from the ring. No-op when empty.
  void evictOldestOverflow();
  // Current byte cap for the ring, recomputed per insertion from live free heap.
  uint32_t overflowByteBudget() const;

  // The .cppfont, held open for the lifetime of the overflow ring. onGlyphMiss used to reopen
  // it per glyph: a storage-mutex round trip, a HalFile::Impl heap allocation
  // (HalStorage.cpp:104) and a full SdFat path walk with USE_UTF8_LONG_NAMES, all to read
  // ~16 B of EpdGlyph and ~50 B of bitmap. Opened lazily on the first miss, so a font whose
  // styles all prewarmed never holds a descriptor; closed by clearOverflow(), which both
  // clearCache() and freeAll() already call, and on any I/O error so the next miss reopens.
  HalFile glyphFile_;

  // Concurrency tripwire: onGlyphMiss mutates the overflow ring (and frees
  // bitmaps). It must only ever run on the render task. If a second task
  // enters while one is in flight, two contexts are mutating this font — the
  // race that caused the onGlyphMiss use-after-free reboot. Set/cleared by an
  // RAII guard in onGlyphMiss. volatile: cross-task visibility for the check.
  volatile bool inGlyphMiss_ = false;

  // Compact metrics table for layout measurement (per-style).
  // Built by buildAdvanceTable(), queried by getAdvance() / getInkMetrics().
  //
  // `width` and `leftBearing` occupy padding the 6-byte {codepoint, advanceX} pair was already
  // paying for, so carrying them is free: the struct is 8 bytes either way (static_assert
  // below). They exist so GfxRenderer::getTextWidth can compute an INK extent from this table.
  // Advance alone cannot: getTextWidth -> EpdFont::getTextBounds needs per-glyph left/width,
  // which previously forced every codepoint of a non-prewarmed style through onGlyphMiss --
  // one file open + 2 seeks + 2 reads at ~27ms each. A 43-codepoint definition spent 2179ms of
  // a 2229ms wrap in exactly that.
  struct AdvanceEntry {
    uint32_t codepoint;
    uint16_t advanceX;   // 12.4 fixed-point
    uint8_t width;       // glyph bitmap width in px; kNoInkMetrics => ink metrics unavailable
    int8_t leftBearing;  // EpdGlyph::left in px
  };
  static_assert(sizeof(AdvanceEntry) == 8, "ink metrics must fit the existing padding");
  // EpdGlyph::left is an int16_t. Real glyphs at these point sizes sit well inside int8_t, but
  // rather than truncate a bearing that does not fit we mark the entry and let the caller take
  // the slow path for that codepoint. 255px is not a plausible glyph width, so it is free as a
  // sentinel.
  static constexpr uint8_t kNoInkMetrics = 0xFF;
  // Per-style advance table. Sorted by codepoint for binary lookup.
  // Bounded to ADVANCE_CACHE_LIMIT entries; persists across layout passes
  // (across calls to clearCache()) so repeated indexing of the same font
  // amortizes SD reads. Cleared only on font unload or clearPersistentCache().
  //
  // Capacity is tracked separately from size because merges arrive a few (often ONE) codepoint at
  // a time: buildAdvanceTable only fetches what the table is missing, so device logs showed
  // "+1 from SD, total=64/768" then "total=65/768". Reallocating the whole array per merge meant
  // ~700 allocate-copy-free cycles per style to reach the cap, each block 8B larger than the last
  // and each freed hole too small for the next -- the session-long heap fragmenter that collapsed
  // the largest free block from 49KB to 8KB and never recovered. With a capacity, the common case
  // merges in place with no allocator traffic at all, and growth is geometric (<=4 reallocations
  // per style per session). See mergeIntoAdvanceTable.
  static constexpr uint32_t ADVANCE_CACHE_LIMIT = 768;
  // First capacity allocated for a style, and the geometric growth floor.
  static constexpr uint32_t ADVANCE_CACHE_MIN_CAP = 128;
  AdvanceEntry* advanceTable_[MAX_STYLES] = {};
  uint32_t advanceTableSize_[MAX_STYLES] = {};
  uint32_t advanceTableCap_[MAX_STYLES] = {};
  bool advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const;
  // Merge sortedNew (sorted by codepoint, no overlap with existing) into the
  // advance table for styleIdx, preserving sort order; cap-truncates the tail.
  void mergeIntoAdvanceTable(uint8_t styleIdx, const AdvanceEntry* sortedNew, uint32_t newCount);

  Stats stats_;
  uint32_t contentHash_ = 0;
  uint32_t fileSize_ = 0;  // bounds glyph bitmap offsets (glyphEntryValid)
  uint8_t corruptGlyphsLogged_ = 0;
  bool loaded_ = false;

  // Per-style helpers
  void freeStyleMiniData(PerStyle& s);
  // Per-render mini-data reset (PrewarmScope -> clearCache). Unlike freeStyleMiniData
  // this KEEPS the buffers and loaded data (keep-if-fits reuse + idle-prewarm carry),
  // freeing only under a heap floor or sustained bitmap-arena underuse.
  void resetStyleMiniData(PerStyle& s);
  void freeStyleAll(PerStyle& s);
  void freeStyleKernLigatureData(PerStyle& s);
  void freeStyleMiniKern(PerStyle& s);
  bool loadStyleKernLigatureData(PerStyle& s);
  // WARNING: `codepoints` here is prewarm()'s PACKED buffer — each entry carries an
  // occurrence count in its high bits (CodepointFreq.h). Read every entry through
  // CodepointFreq::value(); a raw entry always has bits above 21 set, so a uint16_t range
  // check on one silently rejects it and the page loses its kerning with no error.
  bool buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount);
  void applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const;
  void applyGlyphMissCallback(uint8_t styleIdx);
  // Drops this style's reference to its interval table and frees the table with the last one.
  static void releaseIntervals(PerStyle& s);
  // False for a glyph entry the file cannot back (a corrupt .cpfont): its data length must be the
  // packed size of its pixels and its bitmap must lie inside the file. Logs the first few per font.
  bool glyphEntryValid(const PerStyle& s, const EpdGlyph& glyph, uint32_t codepoint);
  int32_t findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const;
  int fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask);
  template <typename Iter>
  int buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                             const char* extraText = nullptr);
  // `codepoints` is prewarm()'s PACKED buffer (see the warning on buildMiniKernMatrix below,
  // and CodepointFreq.h). The counts are what let this pick which glyphs to keep when the
  // page's bitmaps do not all fit the heap.
  int prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly, bool loadKernLig);

  // Global helpers
  void freeAll();
  void clearOverflow();
  static void computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset);

  // Static callback for EpdFontData::glyphMissHandler (per-style via OverflowContext)
  static const EpdGlyph* onGlyphMiss(void* ctx, uint32_t codepoint);

  // Static callback for EpdFontData::coverageHandler: answers hasCodepoint()
  // from the RAM-resident full interval table, without SD I/O.
  static bool onCoverageQuery(void* ctx, uint32_t codepoint);
};
