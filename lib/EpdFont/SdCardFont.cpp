#include "SdCardFont.h"

#include <FontPsram.h>  // PSRAM-preferring resident buffers
#include <HalStorage.h>
#include <InflateReader.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>  // budget lines must survive an untethered test; LOG_* is serial-only
#include <Utf8.h>
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block: sizes the mini bitmap budget

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>

#include "AdvanceTableMerge.h"
#include "CodepointFreq.h"
#include "EpdFontFamily.h"

// Resident SD-font buffers (glyph/kern arenas, interval + advance tables, the overflow ring)
// go to PSRAM when the board has it; without PSRAM they come from the internal heap as before.
// Every buffer from psramNewArray MUST be released with psramDeleteArray.
using freeink::font::psramDeleteArray;
using freeink::font::psramNewArray;

// The .cpfont glyph record is 16 bytes on disk (<BBHhhH2xI in fontconvert_sdcard.py).
// EpdGlyph is 12 bytes in RAM, so records are decoded field-by-field rather than read
// straight into the struct -- see decodeGlyphRecord(). The file format is unchanged.
static constexpr uint32_t CPFONT_GLYPH_RECORD_SIZE = 16;
static_assert(sizeof(EpdGlyph) == 12, "EpdGlyph should be 12 bytes; update decodeGlyphRecord if it changes");
static_assert(sizeof(EpdUnicodeInterval) == 12, "EpdUnicodeInterval must be 12 bytes to match .cpfont file layout");
static_assert(sizeof(EpdKernClassEntry) == 3, "EpdKernClassEntry must be 3 bytes to match .cpfont file layout");
static_assert(sizeof(EpdLigaturePair) == 8, "EpdLigaturePair must be 8 bytes to match .cpfont file layout");

namespace {

// FNV-1a hash for content-based font ID generation
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t hash = FNV_OFFSET) {
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

// .cpfont magic bytes
constexpr char CPFONT_MAGIC[8] = {'C', 'P', 'F', 'O', 'N', 'T', '\0', '\0'};
// CPFONT_VERSION is defined as a #define in SdCardFont.h so it can be
// stringified into FONT_MANIFEST_URL.
constexpr uint32_t HEADER_SIZE = 32;
constexpr uint32_t STYLE_TOC_ENTRY_SIZE = 32;

// Helper to read little-endian values from byte buffer
inline uint16_t readU16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline int16_t readI16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }

inline uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24); }

/// Decode one 16-byte .cpfont glyph record into the 12-byte in-RAM EpdGlyph.
/// `left`/`top` are int16_t on disk but int8_t in RAM; real fonts stay far inside
/// that range (measured -38..51 over 264k CJK glyphs), so an out-of-range value means
/// a corrupt or hand-built file. Clamp rather than wrap, and report it once per glyph.
inline void decodeGlyphRecord(const uint8_t* p, EpdGlyph& out) {
  const int16_t left = readI16(p + 4);
  const int16_t top = readI16(p + 6);
  if (left < INT8_MIN || left > INT8_MAX || top < INT8_MIN || top > INT8_MAX) {
    LOG_ERR("SDCF", "Glyph bearing out of int8 range (left=%d top=%d); clamping", left, top);
  }
  out.width = p[0];
  out.height = p[1];
  out.advanceX = readU16(p + 2);
  out.left = static_cast<int8_t>(std::clamp<int16_t>(left, INT8_MIN, INT8_MAX));
  out.top = static_cast<int8_t>(std::clamp<int16_t>(top, INT8_MIN, INT8_MAX));
  out.dataLength = readU16(p + 8);
  // bytes 10-11 are on-disk padding
  out.dataOffset = readU32(p + 12);
}

// Walks a null-terminated UTF-8 string and appends each unique codepoint to
// codepoints[0..cpCount-1] via O(n²) dedup.  Returns true if the buffer
// reached maxCount (cap hit), false if all codepoints fit.
bool collectUniqueCodepoints(const char* text, uint32_t* codepoints, uint32_t& cpCount, uint32_t maxCount) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    const uint32_t cp = syntheticGlyph::drawnAs(utf8NextCodepoint(&p));
    if (cp == 0) break;
    bool found = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (codepoints[i] == cp) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (cpCount >= maxCount) return true;
      codepoints[cpCount++] = cp;
    }
  }
  return false;
}

// Packed codepoint + occurrence count for prewarm()'s dedup buffer; see CodepointFreq.h for
// why the count lives in the codepoint's spare high bits rather than in a parallel array.
// Short aliases because these appear in every codepoint comparison in prewarm/prewarmStyle.
constexpr auto cpValue = CodepointFreq::value;
constexpr auto cpFreq = CodepointFreq::freq;
constexpr auto cpPack = CodepointFreq::pack;
constexpr auto cpBump = CodepointFreq::bump;

const char* asCStr(const std::string& s) { return s.c_str(); }
const char* asCStr(const char* s) { return s; }

// resetStyleMiniData retention bounds (see the PerStyle comment in the header).
constexpr size_t MINI_RETAIN_MIN_FREE_HEAP = 40 * 1024;
constexpr uint8_t MINI_UNDERUSE_RUNS_BEFORE_FREE = 3;
// Working headroom left outside the mini bitmap arena's single contiguous block.
constexpr uint32_t PREWARM_MAX_ALLOC_RESERVE = 4 * 1024;

// Bitmap-arena budget, used only when a page's glyphs will not all fit (see the trim in
// prewarmStyle).
//
// This arena is a *cache*. Two rules follow from that, and both are load-bearing — an earlier
// version of this budget had only "largest free block minus a fixed headroom", and it rebooted
// the device on every Chinese lookup:
//
//   1. Never take more than half the largest block. Whatever runs immediately after the prewarm
//      still needs a block of comparable size. The crash was an X3 with free=45016 largest=26612
//      taking 23350 for the arena, leaving largest=3444 — and the very next allocation was the
//      4844-byte DictionaryDefinitionActivity, which aborted under -fno-exceptions.
//   2. Never pull total free below MINI_FREE_FLOOR. Rule 1 alone does not save a *healthy* heap,
//      because half of a 26 KB block is still 13 KB; this is the bound that keeps the render
//      path, the activity push and the TLS buffers in business.
//
// The mistake worth not repeating: the old headroom was calibrated against traces where `largest`
// was 7-15 KB and concluded "the failure is fragmentation, not exhaustion, so consuming the
// largest block is safe because other blocks remain". That generalises a fragmented-heap
// observation to the healthy-heap case, where it is false and fatal.
//
// FLOOR is sized from device data: the definition view needs 14-32 body glyphs and must keep
// fitting (it took misses from 138-179 down to single digits), while the ~95-glyph whole-screen
// PrewarmScope grab that over-ran the heap must not. At the observed free values (30-45 KB) a
// 24 KB floor leaves 6-13 KB of budget, which spans the first and excludes the second.
//
// That calibration has since been outgrown, which is why there are two tiers. "free values
// 30-45 KB" is no longer where the definition view runs: device logs now show it at 14-20 KB
// (opds_debug.txt: `mini unaffordable: want=2211 budget=0 largest=15348 free=18092`). Below the
// floor `freeNow - MINI_FREE_FLOOR` is zero by construction, so the cache was refused
// UNCONDITIONALLY on that screen — 2.2 KB declined against 15 KB of contiguous free — and the
// render paid it back as 122 glyph misses / 482 ms, on every page turn as well as the open.
// Exactly the failure the floor was written to prevent, arrived at from the other side.
//
// So the budget is a BASELINE plus a bonus, not two disjoint tiers:
//
//   baseline: up to MINI_TIGHT_MAX_BUDGET, at any heap level, provided total free stays above
//             the hard MINI_FREE_FLOOR_TIGHT;
//   bonus:    freeNow - MINI_FREE_FLOOR, which only exceeds the baseline past ~28.7 KB free.
//
// It was first written as two disjoint tiers, and that was wrong in a way worth recording: as a
// bare slope, `freeNow - MINI_FREE_FLOOR` is near zero just ABOVE the floor, so the healthy tier
// granted *less* than the tight tier did far below it — `budget=1340 largest=22516 free=25916`
// declining a 2507-byte arena, against `budget=2216 largest=10740 free=14504` granting one. Less
// budget for more memory. Taking the larger of baseline and bonus makes the budget monotonic in
// free heap and continuous at the floor.
//
// Both original rules survive intact: never more than half the largest block, never pull total
// free past a floor (MINI_FREE_FLOOR_TIGHT is that floor; MINI_FREE_FLOOR is now the point where
// the bonus takes over). Above ~28.7 KB the arithmetic is byte-for-byte what it always was — the
// 23,350-byte grab behind the original crash happened at free=45016 and is still bounded by the
// half-largest rule.
//
// To revert to baseline-only behaviour: set MINI_TIGHT_MAX_BUDGET = 0.
//
// General rule this keeps re-teaching: a heap budget must be MONOTONIC in free heap. Whenever a
// gate here is written as `free - FLOOR`, check what it yields just ABOVE FLOOR before trusting
// it — that is where this class of bug hides, not at the extremes anyone tests.
//
// MIN_BUDGET is ~18 CJK glyphs' worth. Below that a partial prewarm buys less than the overflow
// ring already holds, so the SD pass is not worth its cost and we bail as before.
constexpr size_t MINI_FREE_FLOOR = 24 * 1024;
constexpr size_t MINI_FREE_FLOOR_TIGHT = 12 * 1024;
constexpr uint32_t MINI_TIGHT_MAX_BUDGET = 4 * 1024;

// Most uncovered glyphs a kern-free (UI) request may leave to the overflow ring when the
// resident mini is already trimmed, rather than rebuilding it. A rebuild is one SD pass
// (~85ms on X3) that trims again and evicts some other row's glyphs, so a chapter list or
// file browser just over budget rebuilt ~40 times per repaint (2.8-4.7s). An overflow read is
// ~3.7ms per glyph; 8 keeps the worst case well under one rebuild.
constexpr uint32_t TRIMMED_MINI_MAX_OVERFLOW = 8;
constexpr uint32_t MINI_BITMAP_MIN_BUDGET = 1536;

// Keep-if-fits buffer reuse: only reallocate when the needed size exceeds the
// current capacity. Freeing + reallocating slightly different sizes every page
// turn punches non-coalescing holes in the heap (the freed block rarely fits the
// next page's need), eroding the largest contiguous block all session. With
// reuse, capacities converge on the book's max page after a few turns and page
// turns stop touching the allocator. Only three small instantiations exist
// (interval/glyph/byte arrays), so template bloat is negligible.
// Interval tables are shared by content across every loaded SdCardFont. The styles of one file and
// the sizes of one family almost always cover the same codepoints, and on a broad CJK font each
// copy is tens of KB (48 KB for a 4000-interval table above the BMP). Fonts load and unload on one
// task, as SdCardFontManager's own font maps do, so the registry takes no lock.
struct SharedIntervals {
  const void* table = nullptr;
  uint32_t count = 0;
  bool bmp16 = false;
  uint16_t refs = 0;
};
constexpr size_t MAX_SHARED_INTERVALS = 16;
SharedIntervals sharedIntervals[MAX_SHARED_INTERVALS];

template <typename T, typename CapT>
bool ensureArrayCapacity(T*& buf, CapT& capacity, const uint32_t needed) {
  if (buf && capacity >= needed) return true;
  psramDeleteArray(buf);
  buf = psramNewArray<T>(needed > 0 ? needed : 1);
  capacity = buf ? static_cast<CapT>(needed) : 0;
  return buf != nullptr;
}

}  // namespace

SdCardFont::~SdCardFont() { freeAll(); }

// --- Per-style free/cleanup ---

void SdCardFont::freeStyleMiniData(PerStyle& s) {
  psramDeleteArray(s.miniIntervals);
  s.miniIntervals = nullptr;
  psramDeleteArray(s.miniGlyphs);
  s.miniGlyphs = nullptr;
  psramDeleteArray(s.miniBitmap);
  s.miniBitmap = nullptr;
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniTrimmed = false;
  s.miniIntervalCapacity = 0;
  s.miniGlyphCapacity = 0;
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsed = 0;
  s.miniUnderuseRuns = 0;
  freeStyleMiniKern(s);
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;
}

void SdCardFont::resetStyleMiniData(PerStyle& s) {
  // Retention is a bet that the next scope needs similar data. Don't hold it
  // when the heap is tight: the arenas are rebuildable for one page's worth of
  // allocations, and this floor keeps retained fonts out of the way of section
  // builds and the render path's own floors.
  if (ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP) {
    freeStyleMiniData(s);
    return;
  }
  // Underuse hysteresis, on the bitmap arena (the dominant allocation): an
  // outlier page (e.g. three styles cramped together) would otherwise pin its
  // high-water arena for the rest of the book. Keep while the page used at
  // least 3/4 of capacity; release only after several consecutive rebuilds
  // below that, so alternating dense/sparse pages never thrash. Evaluated at
  // most once per rebuild (a scope both constructs and destructs through here,
  // and subset hits load nothing new to judge).
  if (s.miniHysteresisPending && s.miniBitmapCapacity > 0 && s.miniBitmapUsed > 0) {
    s.miniHysteresisPending = false;
    if (s.miniBitmapUsed < s.miniBitmapCapacity - s.miniBitmapCapacity / 4) {
      if (++s.miniUnderuseRuns >= MINI_UNDERUSE_RUNS_BEFORE_FREE) {
        LOG_DBG("SDCF", "mini release (underuse): used=%u cap=%u", s.miniBitmapUsed, s.miniBitmapCapacity);
        freeStyleMiniData(s);
        return;
      }
    } else {
      s.miniUnderuseRuns = 0;
    }
  }
  // Data (intervals/glyphs/bitmaps/kern) deliberately survives the scope: the
  // next prewarm subset-checks against it, which is what lets the idle prewarm
  // of page N+1 serve the actual page turn with zero SD reads.
}

void SdCardFont::freeStyleKernLigatureData(PerStyle& s) {
  psramDeleteArray(s.kernLeftClasses);
  s.kernLeftClasses = nullptr;
  psramDeleteArray(s.kernRightClasses);
  s.kernRightClasses = nullptr;
  psramDeleteArray(s.ligaturePairs);
  s.ligaturePairs = nullptr;
  // loadStyleKernLigatureData() publishes ligaturePairs into stubData, and
  // applyKernLigaturePointers() publishes it into miniData. Both structures
  // outlive this free -- epdFont.data points at one of them -- so leaving the
  // published copies behind hands the draw path a freed array with a non-zero
  // count. Harmless while this was only reachable from load error paths (the
  // array was still null there) and from freeStyleAll (which unloads the style
  // outright), but releaseCache() now calls it on a LIVE style.
  s.stubData.ligaturePairs = nullptr;
  s.stubData.ligaturePairCount = 0;
  s.miniData.ligaturePairs = nullptr;
  s.miniData.ligaturePairCount = 0;
  s.kernLigLoaded = false;
}

void SdCardFont::freeStyleMiniKern(PerStyle& s) {
  psramDeleteArray(s.miniKernLeftClasses);
  s.miniKernLeftClasses = nullptr;
  psramDeleteArray(s.miniKernRightClasses);
  s.miniKernRightClasses = nullptr;
  psramDeleteArray(s.miniKernMatrix);
  s.miniKernMatrix = nullptr;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  s.miniKernLeftCapacity = 0;
  s.miniKernRightCapacity = 0;
  s.miniKernMatrixCapacity = 0;
  s.miniKernBuilt = false;
}

void SdCardFont::releaseIntervals(PerStyle& s) {
  const void* table = s.intervalsAreBmp16 ? static_cast<const void*>(s.bmpIntervals) : s.fullIntervals;
  // A table the full registry could not take is this style's alone.
  bool lastReference = true;
  for (auto& entry : sharedIntervals) {
    if (!table || entry.table != table) continue;
    lastReference = --entry.refs == 0;
    if (lastReference) entry = SharedIntervals{};
    break;
  }
  if (lastReference) {
    psramDeleteArray(s.fullIntervals);
    psramDeleteArray(s.bmpIntervals);
  }
  s.fullIntervals = nullptr;
  s.bmpIntervals = nullptr;
}

void SdCardFont::freeStyleAll(PerStyle& s) {
  freeStyleMiniData(s);
  releaseIntervals(s);
  s.intervalsAreBmp16 = false;
  freeStyleKernLigatureData(s);
}

// --- Global free/cleanup ---

void SdCardFont::freeAll() {
#ifdef BOARD_HAS_PSRAM
  bitmapReadBuffer_.reset();
#endif
  clearOverflow();
  clearPersistentCache();
  for (uint8_t i = 0; i < styleCount_; i++) {
    freeStyleAll(styles_[i]);
  }
  styles_.reset();
  memset(styleSlots_, 0, sizeof(styleSlots_));
  styleCount_ = 0;
  contentHash_ = 0;
  loaded_ = false;
}

void SdCardFont::clearOverflow() {
  if (overflowCount_ > 0) stats_.overflowClears++;
  while (overflowCount_ > 0) {
    evictOldestOverflow();
  }
  overflowHead_ = 0;
  // Released with the ring it serves: nothing can ask for an on-demand glyph until the next
  // miss, which reopens. Keeping it beyond this point would pin an SD descriptor across a
  // whole reading session for a font that may never miss again.
  //
  // The isOpen() guard is mandatory, not defensive: HalFile::close() asserts impl != nullptr
  // (HalStorage.cpp:178) while isOpen() is null-safe (HalStorage.h). freeAll()/clearCache()
  // reach here at boot on fonts that never missed a glyph, so glyphFile_ is still
  // default-constructed and closing it unconditionally panics before the UI ever comes up.
  if (glyphFile_.isOpen()) glyphFile_.close();
}

uint32_t SdCardFont::overflowByteBudget() const {
  // Measure the heap as it would be WITHOUT this ring, then take half of whatever sits above
  // the floor. Adding overflowBytes_ back is what makes the budget stable: computed from raw
  // free heap it would shrink as the ring filled, so the ring would evict, which would raise
  // free, which would raise the budget — an oscillation that re-reads the evicted glyphs from
  // SD at ~3.7 ms each, the precise cost this cache exists to avoid.
  //
  // Other resident SD fonts' rings are deliberately NOT added back. Their bytes are genuinely
  // spent, so they correctly depress this font's budget, and the formula stays safe when
  // several fonts (reader size + UI CJK fallbacks) miss glyphs in the same session.
  //
  // Half, not all, of the surplus: leaves the render path room to finish the page it is in the
  // middle of drawing. Against the free-heap values an X3 actually reports while rendering CJK,
  // this yields (glyph counts at the measured ~295 B; OVERFLOW_CAPACITY caps the top row at 40):
  //   free=45016 -> 12268 (~41 glyphs)     free=30512 ->  5016 (~17 glyphs)
  //   free=34140 ->  6830 (~23 glyphs)     free=27076 ->  3298 (~11 glyphs)
  //   free<=24576 -> floored to 2048       (~6 glyphs, i.e. exactly today's behaviour)
  // So it degrades to the old fixed cap under pressure and only spends when there is genuine
  // surplus — never worse than before, 2-6x better when the heap allows.
  const size_t freeNow = ESP.getFreeHeap();
  const size_t effectiveFree = freeNow + overflowBytes_;
  if (effectiveFree <= OVERFLOW_FREE_FLOOR) return OVERFLOW_MIN_BYTES;
  const size_t surplus = (effectiveFree - OVERFLOW_FREE_FLOOR) / 2;
  if (surplus < OVERFLOW_MIN_BYTES) return OVERFLOW_MIN_BYTES;
  if (surplus > OVERFLOW_MAX_BYTES) return OVERFLOW_MAX_BYTES;
  return static_cast<uint32_t>(surplus);
}

void SdCardFont::evictOldestOverflow() {
  if (overflowCount_ == 0) return;
  stats_.overflowEvictions++;
  OverflowEntry& oldest = overflow_[overflowHead_];
  overflowBytes_ -= oldest.glyph.dataLength;
  psramDeleteArray(oldest.bitmap);
  oldest.bitmap = nullptr;
  oldest.codepoint = 0;
  oldest.glyph = EpdGlyph{};
  overflowHead_ = (overflowHead_ + 1) % OVERFLOW_CAPACITY;
  overflowCount_--;
}

// --- Per-style kern/ligature ---

void SdCardFont::applyKernLigaturePointers(PerStyle& s, EpdFontData& data) const {
  // Kern data uses the per-page mini tables (renumbered class IDs). The full
  // kern matrix is never resident — see PerStyle::miniKernMatrix comment.
  data.kernLeftClasses = s.miniKernLeftClasses;
  data.kernRightClasses = s.miniKernRightClasses;
  // Packed class maps and dense matrix, as stored in the .cpfont and mapped in place; the split
  // and sparse forms are built-in only. Set explicitly rather than relying on the caller's
  // initialisation: getKerning() picks the representation by which pointer is non-null.
  data.kernLeftCodepoints = nullptr;
  data.kernLeftClassIds = nullptr;
  data.kernRightCodepoints = nullptr;
  data.kernRightClassIds = nullptr;
  data.kernRowOffsets = nullptr;
  data.kernSparseCols = nullptr;
  data.kernSparseValues = nullptr;
  data.kernMatrix = s.miniKernMatrix;
  data.kernLeftEntryCount = s.miniKernLeftEntryCount;
  data.kernRightEntryCount = s.miniKernRightEntryCount;
  data.kernLeftClassCount = s.miniKernLeftClassCount;
  data.kernRightClassCount = s.miniKernRightClassCount;
  // Ligatures are small (typically < 1KB) so they stay resident.
  data.ligaturePairs = s.ligaturePairs;
  data.ligaturePairCount = s.header.ligaturePairCount;
}

bool SdCardFont::loadStyleKernLigatureData(PerStyle& s) {
  if (s.kernLigLoaded) return true;
  bool hasKern = s.header.kernLeftEntryCount > 0;
  bool hasLig = s.header.ligaturePairCount > 0;
  if (!hasKern && !hasLig) {
    s.kernLigLoaded = true;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for kern/lig: %s", filePath_);
    return false;
  }

  if (hasKern) {
    // Load only the small class-lookup tables (~3KB each). The full matrix
    // (~36KB contiguous for Literata) is built per-page from SD in
    // buildMiniKernMatrix().
    s.kernLeftClasses = psramNewArray<EpdKernClassEntry>(s.header.kernLeftEntryCount);
    s.kernRightClasses = psramNewArray<EpdKernClassEntry>(s.header.kernRightEntryCount);

    if (!s.kernLeftClasses || !s.kernRightClasses) {
      LOG_ERR("SDCF", "Failed to allocate kern classes (%u+%u bytes)", s.header.kernLeftEntryCount * 3u,
              s.header.kernRightEntryCount * 3u);
      freeStyleKernLigatureData(s);
      return false;
    }

    if (!file.seekSet(s.kernLeftFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to kern data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t leftSz = s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
    size_t rightSz = s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
    if (file.read(reinterpret_cast<uint8_t*>(s.kernLeftClasses), leftSz) != static_cast<int>(leftSz) ||
        file.read(reinterpret_cast<uint8_t*>(s.kernRightClasses), rightSz) != static_cast<int>(rightSz)) {
      LOG_ERR("SDCF", "Failed to read kern classes");
      freeStyleKernLigatureData(s);
      return false;
    }
    // An ID past the matrix would index outside it; treat such entries as unkerned.
    for (uint16_t i = 0; i < s.header.kernLeftEntryCount; i++) {
      if (s.kernLeftClasses[i].classId > s.header.kernLeftClassCount) s.kernLeftClasses[i].classId = 0;
    }
    for (uint16_t i = 0; i < s.header.kernRightEntryCount; i++) {
      if (s.kernRightClasses[i].classId > s.header.kernRightClassCount) s.kernRightClasses[i].classId = 0;
    }
  }

  if (hasLig) {
    s.ligaturePairs = psramNewArray<EpdLigaturePair>(s.header.ligaturePairCount);
    if (!s.ligaturePairs) {
      LOG_ERR("SDCF", "Failed to allocate ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
    if (!file.seekSet(s.ligatureFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to ligature data");
      freeStyleKernLigatureData(s);
      return false;
    }
    size_t sz = s.header.ligaturePairCount * sizeof(EpdLigaturePair);
    if (file.read(reinterpret_cast<uint8_t*>(s.ligaturePairs), sz) != static_cast<int>(sz)) {
      LOG_ERR("SDCF", "Failed to read ligature pairs");
      freeStyleKernLigatureData(s);
      return false;
    }
  }

  s.kernLigLoaded = true;

  // Make ligatures visible to the stub (used when no mini data built yet).
  // Kern stays nullptr on the stub — it is only wired in miniData via
  // applyKernLigaturePointers() after buildMiniKernMatrix() runs.
  s.stubData.ligaturePairs = s.ligaturePairs;
  s.stubData.ligaturePairCount = s.header.ligaturePairCount;

  LOG_DBG("SDCF", "Kern classes + lig loaded: kernL=%u, kernR=%u, ligs=%u", s.header.kernLeftEntryCount,
          s.header.kernRightEntryCount, s.header.ligaturePairCount);
  return true;
}

// --- Per-page mini kern matrix ---

// Local copy of EpdFont.cpp's lookupKernClass (that one is file-static there).
// Returns the 1-based class ID for `cp`, or 0 if the codepoint has no kerning class.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) return 0;
  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;
  const auto it =
      std::lower_bound(entries, end, target, [](const EpdKernClassEntry& e, uint16_t v) { return e.codepoint < v; });
  return (it != end && it->codepoint == target) ? it->classId : 0;
}

// Build a small per-page kern matrix containing ONLY the (leftClass, rightClass)
// pairs reachable from codepoints in the current text. Class IDs are renumbered
// to a dense 1..N range so the resulting matrix is usedLeft × usedRight (typical
// Latin page: ~25×25 bytes) instead of the font's full ~180×200 (~36KB).
//
// Correctness: EpdFont::getKerning only touches `kernLeftClasses` /
// `kernRightClasses` / `kernMatrix` / the count fields — we swap all of them to
// the mini versions together in applyKernLigaturePointers, so a codepoint not
// on this page simply returns class 0 (no kerning), which was the pre-existing
// behavior for any codepoint outside the kern classes.
bool SdCardFont::buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount) {
  // No freeStyleMiniKern here: it zeroed the capacities, which forced the
  // ensureArrayCapacity calls below to reallocate every page and defeated the
  // buffer reuse. prewarmStyle is the only caller and the success path
  // overwrites the contents and all four counts, so keeping the buffers is
  // safe. The early returns zero the counts (buffers kept) so a page with no
  // applicable kern pairs kerns as none instead of through the previous
  // page's tables.
  const auto resetMiniKernCounts = [&s]() {
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
  };
  if (!s.kernLeftClasses || !s.kernRightClasses || s.header.kernLeftEntryCount == 0 ||
      s.header.kernRightEntryCount == 0) {
    resetMiniKernCounts();
    return true;  // font has no kern classes — nothing to build
  }

  // Step 1: mark used left/right classes via a 256-wide bitmap (class IDs are uint8_t).
  bool usedLeft[256] = {};
  bool usedRight[256] = {};
  for (uint32_t i = 0; i < cpCount; i++) {
    // codepoints[] carries a packed occurrence count in its high bits (see cpPack).
    const uint32_t cp = cpValue(codepoints[i]);
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
    if (lc) usedLeft[lc] = true;
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
    if (rc) usedRight[rc] = true;
  }

  // Step 2: build renumber maps (oldClassId -> newClassId, 1-based) and
  // reverse maps (newClassId -> oldClassId) for the SD read step.
  uint8_t leftRenumber[256] = {};
  uint8_t rightRenumber[256] = {};
  uint8_t newToOldLeft[256] = {};
  uint8_t newToOldRight[256] = {};
  uint16_t numLeft = 0, numRight = 0;  // up to 255: a uint8_t loop counter would never end
  for (int i = 1; i < 256; i++) {
    if (usedLeft[i]) {
      numLeft++;
      leftRenumber[i] = static_cast<uint8_t>(numLeft);
      newToOldLeft[numLeft] = static_cast<uint8_t>(i);
    }
    if (usedRight[i]) {
      numRight++;
      rightRenumber[i] = static_cast<uint8_t>(numRight);
      newToOldRight[numRight] = static_cast<uint8_t>(i);
    }
  }
  if (numLeft == 0 || numRight == 0) {
    resetMiniKernCounts();
    return true;  // no kern pairs applicable on this page
  }

  // Step 3: count how many codepoint→classId entries the mini class tables need.
  // Each resident class table has one entry per kerned codepoint in the page.
  uint16_t miniLeftCount = 0;
  uint16_t miniRightCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    const uint32_t cp = cpValue(codepoints[i]);  // packed: count in the high bits
    if (miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp) != 0) miniLeftCount++;
    if (miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp) != 0) miniRightCount++;
  }

  // Step 4: size the three mini buffers (reused across pages when they fit; the
  // per-page sizes vary by a few entries, which as free+realloc churn was punching
  // non-coalescing holes in the heap every page turn).
  const uint32_t matrixBytes = static_cast<uint32_t>(numLeft) * numRight;
  if (!ensureArrayCapacity(s.miniKernLeftClasses, s.miniKernLeftCapacity, miniLeftCount) ||
      !ensureArrayCapacity(s.miniKernRightClasses, s.miniKernRightCapacity, miniRightCount) ||
      !ensureArrayCapacity(s.miniKernMatrix, s.miniKernMatrixCapacity, matrixBytes)) {
    LOG_ERR("SDCF", "Failed to allocate mini kern (%u+%u+%u bytes)", miniLeftCount * 3u, miniRightCount * 3u,
            matrixBytes);
    freeStyleMiniKern(s);
    return false;
  }

  // Step 5: populate mini class tables. `codepoints` is already sorted (see
  // prewarm()) so the output is sorted by codepoint — required for binary
  // search in lookupKernClass during render.
  uint16_t lIdx = 0, rIdx = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    // cpValue is essential here, not cosmetic: a packed entry always has bits above 21 set,
    // so the uint16_t guard below would reject every codepoint and silently drop all kerning.
    uint32_t cp = cpValue(codepoints[i]);
    if (cp > 0xFFFF) continue;  // kern class entries are uint16_t
    uint8_t lc = miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, cp);
    if (lc) {
      s.miniKernLeftClasses[lIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernLeftClasses[lIdx].classId = leftRenumber[lc];
      lIdx++;
    }
    uint8_t rc = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount, cp);
    if (rc) {
      s.miniKernRightClasses[rIdx].codepoint = static_cast<uint16_t>(cp);
      s.miniKernRightClasses[rIdx].classId = rightRenumber[rc];
      rIdx++;
    }
  }

  // Step 6: read the full matrix's rows for each used left class, keep only
  // columns for used right classes. One SD seek + one read per used left class;
  // a row is kernRightClassCount bytes (~200 for Literata).
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for mini kern: %s", filePath_);
    freeStyleMiniKern(s);
    return false;
  }

  std::unique_ptr<int8_t[]> rowBuf(new (std::nothrow) int8_t[s.header.kernRightClassCount]);
  if (!rowBuf) {
    LOG_ERR("SDCF", "Failed to allocate row buffer (%u bytes)", s.header.kernRightClassCount);
    freeStyleMiniKern(s);
    return false;
  }

  for (uint16_t newL = 1; newL <= numLeft; newL++) {
    const uint8_t oldL = newToOldLeft[newL];
    const uint32_t rowFileOff = s.kernMatrixFileOffset + (oldL - 1u) * s.header.kernRightClassCount;
    if (!file.seekSet(rowFileOff)) {
      LOG_ERR("SDCF", "Failed to seek to kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    if (file.read(reinterpret_cast<uint8_t*>(rowBuf.get()), s.header.kernRightClassCount) !=
        static_cast<int>(s.header.kernRightClassCount)) {
      LOG_ERR("SDCF", "Failed to read kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    int8_t* miniRow = s.miniKernMatrix + (newL - 1u) * numRight;
    for (uint16_t newR = 1; newR <= numRight; newR++) {
      miniRow[newR - 1] = rowBuf[newToOldRight[newR] - 1u];
    }
  }

  s.miniKernLeftEntryCount = lIdx;
  s.miniKernRightEntryCount = rIdx;
  s.miniKernLeftClassCount = static_cast<uint8_t>(numLeft);
  s.miniKernRightClassCount = static_cast<uint8_t>(numRight);

  LOG_DBG("SDCF", "Built mini kern: %u×%u matrix (%u bytes, full was %u×%u = %u bytes)", numLeft, numRight, matrixBytes,
          s.header.kernLeftClassCount, s.header.kernRightClassCount,
          static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount);
  return true;
}

// --- Glyph miss callback ---

void SdCardFont::applyGlyphMissCallback(uint8_t styleIdx) {
  overflowCtx_[styleIdx].self = this;
  overflowCtx_[styleIdx].styleIdx = styleIdx;

  auto& s = styleData(styleIdx);
  s.stubData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.stubData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.stubData.coverageHandler = &SdCardFont::onCoverageQuery;
}

bool SdCardFont::onCoverageQuery(void* ctx, const uint32_t codepoint) {
  const auto* octx = static_cast<OverflowContext*>(ctx);
  const PerStyle& s = octx->self->styleData(octx->styleIdx);
  if (!s.fullIntervals && !s.bmpIntervals) return false;  // coverage index freed/never loaded
  return octx->self->findGlobalGlyphIndex(s, codepoint) >= 0;
}

// --- Compute per-style file offsets from a base data offset ---

void SdCardFont::computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset) {
  s.intervalsFileOffset = baseOffset;
  s.glyphsFileOffset = s.intervalsFileOffset + s.header.intervalCount * sizeof(EpdUnicodeInterval);
  s.kernLeftFileOffset = s.glyphsFileOffset + s.header.glyphCount * CPFONT_GLYPH_RECORD_SIZE;
  s.kernRightFileOffset = s.kernLeftFileOffset + s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  s.kernMatrixFileOffset = s.kernRightFileOffset + s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  s.ligatureFileOffset =
      s.kernMatrixFileOffset + static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount;
  s.bitmapFileOffset = s.ligatureFileOffset + s.header.ligaturePairCount * sizeof(EpdLigaturePair);
}

// --- Load ---

bool SdCardFont::load(const char* path) {
  freeAll();
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont: %s", path);
    return false;
  }
  fileSize_ = static_cast<uint32_t>(file.fileSize());
  corruptGlyphsLogged_ = 0;

  // Read and validate global header
  uint8_t headerBuf[HEADER_SIZE];
  if (file.read(headerBuf, HEADER_SIZE) != HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read header");
    return false;
  }

  if (memcmp(headerBuf, CPFONT_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid magic bytes");
    return false;
  }

  uint16_t fileVersion = readU16(headerBuf + 8);
  if (fileVersion != CPFONT_VERSION) {
    LOG_ERR("SDCF", "Unsupported version: %u (expected %u)", fileVersion, CPFONT_VERSION);
    return false;
  }

  // Begin content hash: accumulate global header
  uint32_t hash = fnv1a(headerBuf, HEADER_SIZE);

  bool is2Bit = (readU16(headerBuf + 10) & 1) != 0;

  uint8_t styleCount = headerBuf[12];
  if (styleCount == 0 || styleCount > MAX_STYLES) {
    LOG_ERR("SDCF", "Invalid style count: %u", styleCount);
    return false;
  }

  styles_ = makeUniqueNoThrow<PerStyle[]>(styleCount);
  if (!styles_) {
    LOG_ERR("SDCF", "Failed to allocate %zu bytes for style records", styleCount * sizeof(PerStyle));
    return false;
  }
  styleCount_ = styleCount;

  // Read style TOC
  for (uint8_t i = 0; i < styleCount; i++) {
    uint8_t tocBuf[STYLE_TOC_ENTRY_SIZE];
    if (file.read(tocBuf, STYLE_TOC_ENTRY_SIZE) != STYLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read style TOC entry %u", i);
      freeAll();
      return false;
    }

    // Accumulate TOC entry into content hash
    hash = fnv1a(tocBuf, STYLE_TOC_ENTRY_SIZE, hash);

    uint8_t styleId = tocBuf[0];
    if (styleId >= MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid styleId %u in TOC", styleId);
      file.close();
      freeAll();
      return false;
    }

    if (hasStyle(styleId)) {
      LOG_ERR("SDCF", "Duplicate styleId %u in TOC", styleId);
      freeAll();
      return false;
    }
    styleSlots_[styleId] = i + 1;
    auto& s = styleData(styleId);
    s.header.intervalCount = readU32(tocBuf + 4);
    s.header.glyphCount = readU32(tocBuf + 8);
    s.header.advanceY = tocBuf[12];
    s.header.ascender = readI16(tocBuf + 13);
    s.header.descender = readI16(tocBuf + 15);
    s.header.kernLeftEntryCount = readU16(tocBuf + 17);
    s.header.kernRightEntryCount = readU16(tocBuf + 19);
    s.header.kernLeftClassCount = tocBuf[21];
    s.header.kernRightClassCount = tocBuf[22];
    s.header.ligaturePairCount = tocBuf[23];
    s.header.is2Bit = is2Bit;

    // Sanity-check counts to reject malformed files before allocating.
    // Kern class counts are uint8 (bounded by type). Entry counts are uint16
    // but in practice a sane font has far fewer than 4096 per-side kern entries.
    static constexpr uint32_t MAX_INTERVALS = 4096;
    static constexpr uint32_t MAX_GLYPHS = 65536;
    static constexpr uint32_t MAX_KERN_ENTRIES = 4096;
    if (s.header.intervalCount > MAX_INTERVALS || s.header.glyphCount > MAX_GLYPHS ||
        s.header.kernLeftEntryCount > MAX_KERN_ENTRIES || s.header.kernRightEntryCount > MAX_KERN_ENTRIES) {
      LOG_ERR("SDCF", "Style %u: unreasonable counts (iv=%u, gl=%u, kL=%u, kR=%u)", styleId, s.header.intervalCount,
              s.header.glyphCount, s.header.kernLeftEntryCount, s.header.kernRightEntryCount);
      file.close();
      freeAll();
      return false;
    }

    uint32_t dataOffset = readU32(tocBuf + 24);
    computeStyleFileOffsets(s, dataOffset);
  }

  contentHash_ = hash;

  // Load full intervals into RAM for each present style. BMP-only fonts with
  // fewer than 65536 glyphs use a compact 6-byte interval table instead of the
  // on-disk 12-byte table; large sparse CJK subsets otherwise keep tens of KB
  // of always-resident heap just for lookup metadata.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    auto& s = styleData(i);

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to intervals for style %u", i);
      freeAll();
      return false;
    }

    // Validate interval contents before any later code (findGlobalGlyphIndex,
    // glyph reads) trusts them. A malformed file could otherwise drive
    // out-of-range glyph indices into bogus on-disk reads.
    bool canUseBmp16 = s.header.glyphCount <= UINT16_MAX;
    uint32_t expectedOffset = 0;
    uint32_t prevLast = 0;
    EpdUnicodeInterval iv{};

    // A loaded table with this exact content -- another style of this file, or another size of
    // this family -- is shared instead of copied (see SharedIntervals). That saves the PEAK too:
    // allocating first and de-duplicating afterwards would still need both tables at once, which
    // is what fails on a tight heap. The comparison rides along with the validation read below,
    // so it costs no second pass and no buffer. A table stays a candidate only while it has
    // matched every record so far.
    uint16_t shareCandidates = 0;
    for (size_t k = 0; k < MAX_SHARED_INTERVALS; k++) {
      if (sharedIntervals[k].table && sharedIntervals[k].count == s.header.intervalCount) {
        shareCandidates |= static_cast<uint16_t>(1u << k);
      }
    }
    for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
      if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
        LOG_ERR("SDCF", "Failed to read interval %u for style %u", j, i);
        freeAll();
        return false;
      }
      if (iv.first > iv.last) {
        LOG_ERR("SDCF", "Style %u: invalid interval %u (first 0x%lX > last 0x%lX)", i, j,
                static_cast<unsigned long>(iv.first), static_cast<unsigned long>(iv.last));
        file.close();
        freeAll();
        return false;
      }
      const uint32_t span = iv.last - iv.first + 1;
      const bool overlapsPrev = (j > 0 && iv.first <= prevLast);
      const bool spanTooBig = (span > s.header.glyphCount);
      const bool offsetMismatch = (iv.offset != expectedOffset);
      const bool offsetOverruns = (iv.offset > s.header.glyphCount - span);
      if (overlapsPrev || spanTooBig || offsetMismatch || offsetOverruns) {
        LOG_ERR("SDCF", "Style %u: invalid interval layout at %u (overlap=%d span=%u offMis=%d offOver=%d)", i, j,
                overlapsPrev, span, offsetMismatch, offsetOverruns);
        file.close();
        freeAll();
        return false;
      }
      if (iv.first > UINT16_MAX || iv.last > UINT16_MAX || iv.offset > UINT16_MAX) {
        canUseBmp16 = false;
      }
      for (size_t k = 0; k < MAX_SHARED_INTERVALS && shareCandidates != 0; k++) {
        if ((shareCandidates & (1u << k)) == 0) continue;
        const auto& shared = sharedIntervals[k];
        // Compared by value, so an above-BMP record never equals a compact one and drops out here.
        bool same;
        if (shared.bmp16) {
          const auto& r = static_cast<const PerStyle::BmpInterval16*>(shared.table)[j];
          same = r.first == iv.first && r.last == iv.last && r.offset == iv.offset;
        } else {
          const auto& r = static_cast<const EpdUnicodeInterval*>(shared.table)[j];
          same = r.first == iv.first && r.last == iv.last && r.offset == iv.offset;
        }
        if (!same) shareCandidates &= static_cast<uint16_t>(~(1u << k));
      }
      expectedOffset += span;
      prevLast = iv.last;
    }

    // Survived every record: share that table instead of allocating a copy.
    bool shared = false;
    for (size_t k = 0; k < MAX_SHARED_INTERVALS && shareCandidates != 0; k++) {
      if ((shareCandidates & (1u << k)) == 0) continue;
      auto& entry = sharedIntervals[k];
      // Identical content can still be held in the other resident form when the two fonts
      // disagree on glyph count; aliasing across forms would misread the table.
      if (entry.bmp16 != canUseBmp16) continue;
      // The tables are never written after loading, hence the const_cast.
      if (entry.bmp16) {
        s.bmpIntervals = static_cast<PerStyle::BmpInterval16*>(const_cast<void*>(entry.table));
      } else {
        s.fullIntervals = static_cast<EpdUnicodeInterval*>(const_cast<void*>(entry.table));
      }
      s.intervalsAreBmp16 = entry.bmp16;
      entry.refs++;
      shared = true;
      LOG_DBG("SDCF", "Style %u: sharing a loaded %u-interval table (%u B not allocated)", i, s.header.intervalCount,
              s.header.intervalCount * (canUseBmp16 ? 6u : static_cast<uint32_t>(sizeof(EpdUnicodeInterval))));
      break;
    }

    // Only the allocate-and-read path below needs the records again; a shared style is done.
    if (!shared && !file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek back to intervals for style %u", i);
      freeAll();
      return false;
    }

    if (shared) {
      // Aliased above; fall through to the stub/metadata setup without touching the table.
    } else if (canUseBmp16) {
      s.bmpIntervals = psramNewArray<PerStyle::BmpInterval16>(s.header.intervalCount);
      if (!s.bmpIntervals) {
        LOG_ERR("SDCF", "Failed to allocate compact intervals for style %u", i);
        freeAll();
        return false;
      }
      for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
        if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
          LOG_ERR("SDCF", "Failed to read compact interval %u for style %u", j, i);
          freeAll();
          return false;
        }
        s.bmpIntervals[j] = {static_cast<uint16_t>(iv.first), static_cast<uint16_t>(iv.last),
                             static_cast<uint16_t>(iv.offset)};
      }
      s.intervalsAreBmp16 = true;
    } else {
      s.fullIntervals = psramNewArray<EpdUnicodeInterval>(s.header.intervalCount);
      if (!s.fullIntervals) {
        LOG_ERR("SDCF", "Failed to allocate %u intervals for style %u", s.header.intervalCount, i);
        freeAll();
        return false;
      }
      size_t intervalsBytes = s.header.intervalCount * sizeof(EpdUnicodeInterval);
      if (file.read(reinterpret_cast<uint8_t*>(s.fullIntervals), intervalsBytes) != static_cast<int>(intervalsBytes)) {
        LOG_ERR("SDCF", "Failed to read intervals for style %u", i);
        freeAll();
        return false;
      }
    }
    if (!shared) {
      // Offer the complete table to later loads. With the registry full it stays private.
      for (auto& entry : sharedIntervals) {
        if (entry.table) continue;
        entry.table = s.intervalsAreBmp16 ? static_cast<const void*>(s.bmpIntervals) : s.fullIntervals;
        entry.count = s.header.intervalCount;
        entry.bmp16 = s.intervalsAreBmp16;
        entry.refs = 1;
        break;
      }
    }

    // Initialize stub data
    memset(&s.stubData, 0, sizeof(s.stubData));
    s.stubData.advanceY = s.header.advanceY;
    s.stubData.ascender = s.header.ascender;
    s.stubData.descender = s.header.descender;
    s.stubData.is2Bit = s.header.is2Bit;

    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }

  loaded_ = true;

  LOG_DBG("SDCF", "Loaded: %s (v%u, %u styles)", path, CPFONT_VERSION, styleCount_);
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    const auto& h = styleData(i).header;
    LOG_DBG("SDCF", "  style[%u]: %u intervals, %u glyphs, advY=%u, asc=%d, desc=%d, kernL=%u, kernR=%u, ligs=%u", i,
            h.intervalCount, h.glyphCount, h.advanceY, h.ascender, h.descender, h.kernLeftEntryCount,
            h.kernRightEntryCount, h.ligaturePairCount);
  }
  return true;
}

// --- Codepoint lookup ---

int32_t SdCardFont::findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const {
  int left = 0;
  int right = static_cast<int>(s.header.intervalCount) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    const uint32_t first = s.intervalsAreBmp16 ? s.bmpIntervals[mid].first : s.fullIntervals[mid].first;
    const uint32_t last = s.intervalsAreBmp16 ? s.bmpIntervals[mid].last : s.fullIntervals[mid].last;
    if (codepoint < first) {
      right = mid - 1;
    } else if (codepoint > last) {
      left = mid + 1;
    } else {
      const uint32_t offset = s.intervalsAreBmp16 ? s.bmpIntervals[mid].offset : s.fullIntervals[mid].offset;
      return static_cast<int32_t>(offset + (codepoint - first));
    }
  }
  return -1;
}

bool SdCardFont::glyphEntryValid(const PerStyle& s, const EpdGlyph& glyph, const uint32_t codepoint) {
  const uint32_t pixels = static_cast<uint32_t>(glyph.width) * glyph.height;
  const uint32_t packed = s.header.is2Bit ? (pixels + 3) / 4 : (pixels + 7) / 8;
  const uint64_t end = static_cast<uint64_t>(s.bitmapFileOffset) + glyph.dataOffset + glyph.dataLength;
  if (glyph.dataLength == packed && end <= fileSize_) return true;
  if (corruptGlyphsLogged_ < 3) {
    corruptGlyphsLogged_++;
    LOG_ERR("SDCF", "Corrupt glyph for U+%04X in %s (%ux%u, %u bytes at %u); drawing it as missing",
            static_cast<unsigned>(codepoint), filePath_, glyph.width, glyph.height, glyph.dataLength,
            static_cast<unsigned>(glyph.dataOffset));
  }
  return false;
}

// --- Prewarm ---

namespace {
const char* singleTextGetter(const void* ctx, uint32_t) { return static_cast<const char*>(ctx); }
}  // namespace

int SdCardFont::prewarm(const char* utf8Text, uint8_t styleMask, bool metadataOnly, bool loadKernLig) {
  return prewarm(&singleTextGetter, utf8Text, 1, styleMask, metadataOnly, loadKernLig);
}

int SdCardFont::prewarm(TextGetter getter, const void* ctx, uint32_t textCount, uint8_t styleMask, bool metadataOnly,
                        bool loadKernLig) {
  if (!loaded_ || getter == nullptr) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // Cap the unique-codepoint budget by what the heap can actually hold as a full mini arena.
  // Multi-string batches only: a several-hundred-entry CJK table of contents would otherwise
  // extract up to MAX_PAGE_GLYPHS and fail the whole arena allocation, where loading the first
  // screens' worth and letting later pages union theirs in is strictly better. Single-string
  // requests are small and already bounded by the per-style trim below; metadata-only prewarms
  // load no bitmaps at all. Bytes/glyph prefers the measured average from the resident mini --
  // CJK ink boxes run well under the advanceY-squared em estimate, which otherwise roughly
  // halves the usable budget.
  uint32_t cpBudget = MAX_PAGE_GLYPHS;
  if (!metadataOnly && textCount > 1) {
    uint8_t refStyle = MAX_STYLES;
    for (uint8_t si = 0; si < MAX_STYLES && refStyle == MAX_STYLES; si++) {
      if ((styleMask & (1 << si)) && hasStyle(si)) refStyle = si;
    }
    if (refStyle < MAX_STYLES) {
      const auto& s = styleData(refStyle);
      const uint32_t bpp = s.header.is2Bit ? 2 : 1;
      uint32_t bitmapPerGlyph = (static_cast<uint32_t>(s.header.advanceY) * s.header.advanceY * bpp) / 8 + 4;
      if (s.miniGlyphCount > 0 && s.miniBitmapUsed > 0) {
        bitmapPerGlyph = s.miniBitmapUsed / s.miniGlyphCount;
      }
      const uint32_t perGlyph = bitmapPerGlyph + sizeof(EpdGlyph);
      constexpr uint32_t PREWARM_HEAP_HEADROOM = 16 * 1024;
      const uint32_t freeHeap = ESP.getFreeHeap();
      const uint32_t budgetBytes = freeHeap > PREWARM_HEAP_HEADROOM ? freeHeap - PREWARM_HEAP_HEADROOM : 0;
      const uint32_t budgetGlyphs = budgetBytes / (perGlyph > 0 ? perGlyph : 1);
      if (budgetGlyphs < cpBudget) cpBudget = budgetGlyphs;
    }
  }
  if (cpBudget == 0) return -1;

  // Step 1: Extract unique codepoints from the UTF-8 texts (shared across all styles).
  // Dedup uses O(n^2) linear scan — worst case is MAX_PAGE_GLYPHS (512) unique codepoints
  // = ~131K comparisons, but in practice pages contain far fewer unique codepoints so the
  // actual cost is much lower. This is dwarfed by SD I/O that follows. Alternatives (hash
  // set, bitmap) exceed the 256-byte stack limit or add template bloat.
  // Heap-allocated: MAX_PAGE_GLYPHS * 4 = 2048 bytes, too large for stack (limit < 256 bytes)
  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[MAX_PAGE_GLYPHS]);
  if (!codepoints) {
    LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", MAX_PAGE_GLYPHS * 4);
    return -1;
  }
  uint32_t cpCount = 0;

  for (uint32_t ti = 0; ti < textCount; ti++) {
    const char* text = getter(ctx, ti);
    if (text == nullptr) continue;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
    while (*p) {
      const uint32_t cp = syntheticGlyph::drawnAs(utf8NextCodepoint(&p));
      if (cp == 0) break;

      // Entries are packed (count << 21 | codepoint) — see cpPack above. A repeat bumps the
      // count instead of being discarded, which is what lets prewarmStyle rank glyphs when it
      // cannot afford all of them. Repeats keep counting past the budget: a codepoint already
      // in the set costs nothing more, and its rank is what decides who survives the trim.
      bool found = false;
      for (uint32_t i = 0; i < cpCount; i++) {
        if (cpValue(codepoints[i]) == cp) {
          codepoints[i] = cpBump(codepoints[i]);
          found = true;
          break;
        }
      }
      if (!found && cpCount < cpBudget) {
        codepoints[cpCount++] = cpPack(cp);
      }
    }
  }

  // Always include the replacement character
  {
    bool hasReplacement = false;
    for (uint32_t i = 0; i < cpCount; i++) {
      if (cpValue(codepoints[i]) == REPLACEMENT_GLYPH) {
        hasReplacement = true;
        break;
      }
    }
    if (!hasReplacement && cpCount < cpBudget) {
      // Max count: the fallback for every glyph the page fails to render, so it must never
      // be the one the budget drops.
      codepoints[cpCount++] = CodepointFreq::packWith(REPLACEMENT_GLYPH, CodepointFreq::FREQ_MAX);
    }
  }

  // Add ligature output codepoints from all styles being prewarmed.
  // Skip during metadata-only prewarm (layout measurement) to avoid loading
  // kern/lig data for all styles upfront (~22KB per style). Kern/lig is
  // loaded per-style in prewarmStyle() during the full render prewarm instead.
  if (!metadataOnly && loadKernLig) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
      auto& s = styleData(si);

      loadStyleKernLigatureData(s);
      if (s.ligaturePairs && s.header.ligaturePairCount > 0) {
        for (uint8_t li = 0; li < s.header.ligaturePairCount && cpCount < cpBudget; li++) {
          uint32_t leftCp = s.ligaturePairs[li].pair >> 16;
          uint32_t rightCp = s.ligaturePairs[li].pair & 0xFFFF;
          uint32_t outCp = s.ligaturePairs[li].ligatureCp;

          bool hasLeft = false, hasRight = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (cpValue(codepoints[i]) == leftCp) hasLeft = true;
            if (cpValue(codepoints[i]) == rightCp) hasRight = true;
            if (hasLeft && hasRight) break;
          }
          if (!hasLeft || !hasRight) continue;

          bool hasOut = false;
          for (uint32_t i = 0; i < cpCount; i++) {
            if (cpValue(codepoints[i]) == outCp) {
              hasOut = true;
              break;
            }
          }
          if (!hasOut) {
            // A ligature output stands in for both its inputs wherever they occur, so rank
            // it with them rather than at the bottom.
            codepoints[cpCount++] = cpPack(outCp);
          }
        }
      }
    }
  }

  // Sort by codepoint for ordered interval building; the packed counts ride along in the
  // high bits, so the comparator has to look at the value half only.
  std::sort(codepoints.get(), codepoints.get() + cpCount,
            [](const uint32_t a, const uint32_t b) { return cpValue(a) < cpValue(b); });

  // Prewarm each requested style
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
    int missedForStyle = prewarmStyle(si, codepoints.get(), cpCount, metadataOnly, loadKernLig);
    if (missedForStyle == PREWARM_ARENA_TOO_LARGE) {
      // The arena is one contiguous block, so a fragmented heap can fail it with
      // ample free bytes. Retry with the estimated largest prefix, backing off
      // if variable-size glyphs made that estimate too large.
      const uint32_t perGlyph = styleData(si).measuredBytesPerGlyph > 0 ? styleData(si).measuredBytesPerGlyph : 1;
      const uint32_t maxAlloc = ESP.getMaxAllocHeap();
      const uint32_t arenaBytes = maxAlloc > PREWARM_MAX_ALLOC_RESERVE ? maxAlloc - PREWARM_MAX_ALLOC_RESERVE : 0;
      uint32_t fit = arenaBytes / perGlyph;
      if (fit > cpCount) fit = cpCount;
      while (fit > 0) {
        LOG_DBG("SDCF", "Arena retry: %u -> %u glyphs (%uB/glyph, maxAlloc=%u)", cpCount, fit, perGlyph, maxAlloc);
        missedForStyle = prewarmStyle(si, codepoints.get(), fit, metadataOnly, loadKernLig);
        if (missedForStyle != PREWARM_ARENA_TOO_LARGE) break;
        fit /= 2;
      }
      if (missedForStyle == PREWARM_ARENA_TOO_LARGE) {
        missedForStyle = static_cast<int>(cpCount);  // nothing resident
      } else {
        missedForStyle += static_cast<int>(cpCount - fit);  // the dropped suffix is absent too
      }
    }
    totalMissed += missedForStyle;
  }

  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly,
                             bool loadKernLig) {
  auto& s = styleData(styleIdx);

  // Idle-prewarm hit: mini data persists across PrewarmScopes (resetStyleMiniData
  // keeps it), so when the previous scope -- typically the idle prewarm of this
  // exact page -- already loaded every requested codepoint the font covers, this
  // page needs zero SD reads. A mini built metadata-only cannot serve a full
  // request (no bitmaps). Any uncovered codepoint falls through to the rebuild.
  if (s.miniGlyphCount > 0 && !(s.miniMetadataOnly && !metadataOnly)) {
    uint32_t uncovered = 0;
    int missedInMini = 0;
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = cpValue(codepoints[i]);
      bool inMini = false;
      for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
        if (cp < s.miniIntervals[iv].first) break;  // intervals sorted ascending
        if (cp <= s.miniIntervals[iv].last) {
          inMini = true;
          break;
        }
      }
      if (inMini) continue;
      if (findGlobalGlyphIndex(s, cp) < 0) {
        missedInMini++;  // not in font coverage: the rebuild couldn't load it either
      } else if (++uncovered > TRIMMED_MINI_MAX_OVERFLOW) {
        break;  // the rebuild below is taken either way; stop counting
      }
    }
    if (uncovered == 0) {
      // A kern-wanting request (reader path) can subset-hit a mini that a
      // kern-free UI prewarm built: top up the kern matrix and ligatures without
      // re-reading any glyphs. The matrix covers every resident glyph so later
      // subset hits can skip it; a request-only matrix leaves them to rebuild.
      if (!metadataOnly && loadKernLig && !s.miniKernBuilt) {
        auto resident = makeUniqueNoThrow<uint32_t[]>(s.miniGlyphCount);
        uint32_t residentCount = 0;
        if (resident) {
          for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
            for (uint32_t cp = s.miniIntervals[iv].first;
                 cp <= s.miniIntervals[iv].last && residentCount < s.miniGlyphCount; cp++) {
              resident[residentCount++] = cp;
            }
          }
        } else {
          LOG_ERR("SDCF", "OOM: resident kern codepoints (%u) for style %u", s.miniGlyphCount, styleIdx);
        }
        const uint32_t* kernCps = resident ? resident.get() : codepoints;
        const uint32_t kernCount = resident ? residentCount : cpCount;
        if (loadStyleKernLigatureData(s)) {
          s.miniKernBuilt = buildMiniKernMatrix(s, kernCps, kernCount) && resident != nullptr;
          applyKernLigaturePointers(s, s.miniData);
        }
      }
      return missedInMini;
    }
    // Trimmed mini, UI request (kern-free), a few glyphs short: rebuilding would trim again
    // and drop glyphs the next string needs. Leave these to the overflow ring.
    if (s.miniTrimmed && !loadKernLig && uncovered <= TRIMMED_MINI_MAX_OVERFLOW) {
      stats_.miniGuardSkips++;
      return missedInMini + static_cast<int>(uncovered);
    }
  }

  stats_.miniRebuilds++;

  // Union the resident mini's codepoints into the request so the rebuild ACCUMULATES rather
  // than replaces. List screens draw several distinct fallback strings per refresh (browser
  // rows, chapter titles, the reader status bar after the page scope); replacing meant each
  // string evicted the previous one's glyphs and every repaint went back to the SD forever.
  // With the union, residency converges after one pass and repaints stay in RAM.
  //
  // Entries stay PACKED. A codepoint present in both streams keeps the request's occurrence
  // count, so the current page still outranks stale residents when the bitmap budget trims;
  // a resident-only codepoint enters at count 1, which is exactly the "keep it if it fits"
  // priority we want for it.
  std::unique_ptr<uint32_t[]> unionCps;
  if (s.miniGlyphCount > 0 && s.miniIntervalCount > 0 && ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP) {
    // Heap-tight (a chapter list stacked over an open book). Size-aware rather than a flat
    // refusal: a small union -- a screen's worth of titles -- is precisely what stops the
    // per-string eviction, so allow it while the estimated arena still leaves headroom. Only
    // when the union would crowd the remaining heap (page-scale arenas) drop the retained
    // data and rebuild request-only, which is bounded exactly like the pre-union behaviour
    // and hands the freed arena back for the smaller allocation.
    const uint32_t unionMaxCount = s.miniGlyphCount + cpCount;  // pre-dedup upper bound
    const uint32_t avgBitmapBytes =
        (s.miniBitmapUsed > 0 && s.miniGlyphCount > 0) ? s.miniBitmapUsed / s.miniGlyphCount : 64;
    const uint32_t estArenaBytes = unionMaxCount * (static_cast<uint32_t>(sizeof(EpdGlyph)) + avgBitmapBytes);
    constexpr uint32_t UNION_PRESSURE_HEADROOM = 12 * 1024;
    if (estArenaBytes + UNION_PRESSURE_HEADROOM > ESP.getFreeHeap()) {
      freeStyleMiniData(s);
    }
  }
  if (s.miniGlyphCount > 0 && s.miniIntervalCount > 0) {
    const uint32_t unionMax = s.miniGlyphCount + cpCount;
    unionCps.reset(new (std::nothrow) uint32_t[unionMax]);
    if (unionCps) {
      // Two-way sorted merge: the resident stream walks the mini intervals (ascending), the
      // request stream is the caller's array, sorted by cpValue() in prewarm().
      uint32_t n = 0;
      uint32_t ivIdx = 0;
      uint32_t ivCp = s.miniIntervals[0].first;
      bool ivActive = true;
      uint32_t ri = 0;
      while ((ivActive || ri < cpCount) && n < unionMax) {
        uint32_t next;
        if (ivActive && (ri >= cpCount || ivCp <= cpValue(codepoints[ri]))) {
          if (ri < cpCount && cpValue(codepoints[ri]) == ivCp) {
            next = codepoints[ri++];  // in both: keep the request's count
          } else {
            next = cpPack(ivCp);  // resident only: enters at count 1
          }
          if (ivCp < s.miniIntervals[ivIdx].last) {
            ivCp++;
          } else if (++ivIdx < s.miniIntervalCount) {
            ivCp = s.miniIntervals[ivIdx].first;
          } else {
            ivActive = false;
          }
        } else {
          next = codepoints[ri++];
        }
        unionCps[n++] = next;
      }
      if (!ivActive && ri >= cpCount && n <= MAX_PAGE_GLYPHS) {
        // A full mini must stay full: a metadata-only request may not drop bitmaps that other
        // strings on this screen are still rendering from.
        metadataOnly = metadataOnly && s.miniMetadataOnly;
        codepoints = unionCps.get();
        cpCount = n;
      } else {
        unionCps.reset();
      }
    }
  }

  // Map codepoints to global glyph indices for this style
  struct CpGlyphMapping {
    uint32_t codepoint;
    int32_t globalIndex;
  };
  CpGlyphMapping* mappings = new (std::nothrow) CpGlyphMapping[cpCount];
  if (!mappings) {
    LOG_ERR("SDCF", "Failed to allocate mapping array for style %u", styleIdx);
    return static_cast<int>(cpCount);
  }

  uint32_t validCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    int32_t idx = findGlobalGlyphIndex(s, cpValue(codepoints[i]));
    if (idx >= 0) {
      // Stored PACKED, count and all. The budget below ranks by that count, and carrying it
      // in the field that already exists costs nothing — a `freq` member would have added
      // 4 bytes x validCount (~1.6 KB on a CJK page) to the very heap we are short of.
      // Every read of the codepoint itself goes through cpValue().
      mappings[validCount].codepoint = codepoints[i];
      mappings[validCount].globalIndex = idx;
      validCount++;
    }
  }
  int missed = static_cast<int>(cpCount - validCount);

  if (validCount == 0) {
    freeStyleMiniData(s);
    delete[] mappings;
    s.epdFont.data = &s.stubData;
    return missed;
  }

  // Build mini intervals from sorted codepoints. Reset counts and fall back to the
  // stub until the rebuild completes, but KEEP the existing buffers (keep-if-fits
  // reuse) — the free-and-realloc-per-page pattern here was a primary fragmenter.
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;

  // NOTE ON ORDER: the mini intervals are built further down, AFTER the glyph metadata has
  // been read, not here. They have to describe the set that actually ends up in the arena,
  // and which glyphs those are is only decided once their dataLength is known — see the
  // bitmap budget below. Nothing between here and there reads miniIntervals.

  // Mini glyph array (reused across pages when it fits)
  if (!ensureArrayCapacity(s.miniGlyphs, s.miniGlyphCapacity, validCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini glyphs for style %u", styleIdx);
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  // miniGlyphCount stays 0 until the surviving set is known (set after the trim below).
  // Nothing reads it in between: epdFont.data still points at the stub.

  // Build sorted read order for sequential I/O
  uint32_t* readOrder = new (std::nothrow) uint32_t[validCount];
  if (!readOrder) {
    LOG_ERR("SDCF", "Failed to allocate read order for style %u", styleIdx);
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
  std::sort(readOrder, readOrder + validCount,
            [&](uint32_t a, uint32_t b) { return mappings[a].globalIndex < mappings[b].globalIndex; });

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to reopen .cpfont for prewarm (style %u)", styleIdx);
    delete[] readOrder;
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }

  unsigned long sdStart = millis();
  uint32_t seekCount = 0;

  // Read glyph metadata. lastReadIndex tracks sequential reads to skip redundant
  // seeks; INT32_MIN guarantees the first iteration always seeks to the correct
  // offset (otherwise when gIdx == 0, the "gIdx != lastReadIndex + 1" check would
  // be false and we'd read from the file's current position — the header — which
  // decodes to a garbage EpdGlyph with a massive advanceX, inflating any word
  // containing that codepoint beyond page width).
  int32_t lastReadIndex = INT32_MIN;
  for (uint32_t i = 0; i < validCount; i++) {
    uint32_t mapIdx = readOrder[i];
    int32_t gIdx = mappings[mapIdx].globalIndex;

    uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * CPFONT_GLYPH_RECORD_SIZE;
    if (gIdx != lastReadIndex + 1) {
      if (!file.seekSet(fileOff)) {
        LOG_ERR("SDCF", "Prewarm: failed to seek to glyph %d (style %u)", gIdx, styleIdx);
        file.close();
        delete[] readOrder;
        delete[] mappings;
        freeStyleMiniData(s);
        return static_cast<int>(cpCount);
      }
      seekCount++;
    }
    uint8_t glyphRec[CPFONT_GLYPH_RECORD_SIZE];
    if (file.read(glyphRec, CPFONT_GLYPH_RECORD_SIZE) != static_cast<int>(CPFONT_GLYPH_RECORD_SIZE)) {
      LOG_ERR("SDCF", "Prewarm: short glyph read (style %u, glyph %d)", styleIdx, gIdx);
      delete[] readOrder;
      delete[] mappings;
      freeStyleMiniData(s);
      return static_cast<int>(cpCount);
    }
    decodeGlyphRecord(glyphRec, s.miniGlyphs[mapIdx]);
    // A corrupt entry draws as nothing rather than reading its wrong bytes as pixels.
    if (!glyphEntryValid(s, s.miniGlyphs[mapIdx], mappings[mapIdx].codepoint)) s.miniGlyphs[mapIdx] = EpdGlyph{};
    lastReadIndex = gIdx;
  }

  // --- Bitmap budget: keep the glyphs the page leans on, instead of all or nothing ---
  //
  // A CJK page wants 25-38 KB of glyph bitmaps (~400 unique glyphs at ~85 B each) on a heap
  // whose largest free block while reading is 7-15 KB, so the arena allocation below could
  // never succeed — and its failure path frees the mini data outright and returns. Every
  // character on the page then fell through to onGlyphMiss' overflow ring, which under the
  // fixed 2 KB cap it had then held ~7 CJK glyphs and therefore thrashed, making each draw a
  // fresh SD read at ~3.7 ms. That was the Chinese-book page-turn and Reader Options slowness.
  // The ring is heap-adaptive now (overflowByteBudget), so what this trim drops lands somewhere
  // meaningfully larger — but the ranking below still matters, because the ring is FIFO and
  // has no idea which glyphs the page leans on.
  //
  // So trim to what the heap can actually place, most-used glyphs first (the counts packed
  // into mappings[].codepoint). Dropped glyphs still render via the ring exactly as they do
  // today; the difference is that the frequent ones no longer do. Latin pages need ~4 KB and
  // never reach this branch.
  //
  // Consequence worth knowing: a trimmed mini fails the coverage check at the top of this
  // function, so the next prewarm rebuilds rather than reusing it. That costs the
  // idle-prewarm carry on CJK — but it costs nothing against today's behaviour, where the
  // rebuild happens anyway because nothing was ever cached.
  uint32_t keptCount = validCount;
  if (!metadataOnly) {
    uint32_t fullSize = 0;
    for (uint32_t i = 0; i < validCount; i++) fullSize += s.miniGlyphs[i].dataLength;

    // A retained arena that already fits needs no budget: ensureArrayCapacity will not
    // allocate at all, so there is no block to find.
    uint32_t budget = fullSize;
    size_t largest = 0;
    if (s.miniBitmapCapacity < fullSize) {
      largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      const size_t freeNow = ESP.getFreeHeap();
      // Both bounds, lower wins — see the MINI_FREE_FLOOR comment for why neither is
      // sufficient alone.
      const uint32_t fromLargest = static_cast<uint32_t>(largest / 2);
      // Baseline allowance, applied at EVERY heap level: spend up to MINI_TIGHT_MAX_BUDGET as
      // long as that leaves total free above the hard floor. A small cache always beats none —
      // each glyph left out is an SD read per draw.
      const uint32_t headroom =
          freeNow > MINI_FREE_FLOOR_TIGHT ? static_cast<uint32_t>(freeNow - MINI_FREE_FLOOR_TIGHT) : 0;
      uint32_t fromFree = std::min(headroom, MINI_TIGHT_MAX_BUDGET);
      // Above the healthy floor, scale past the baseline. `freeNow - MINI_FREE_FLOOR` only
      // exceeds the baseline past ~28.7KB, which is where the large whole-screen PrewarmScope
      // grabs live and where a bigger arena is genuinely affordable.
      //
      // std::max, not a separate branch: as a bare slope from the floor this term is NOT
      // monotonic in freeNow, and the discontinuity landed exactly where the definition viewer
      // runs. Device log (opds_debug.txt): `budget=1340 largest=22516 free=25916` declining
      // 2507 bytes against 22KB of contiguous free, while the tight tier granted 2216 at
      // free=14504 — more budget for less memory. Taking the larger of the two makes the
      // function monotonic and continuous at the floor, and leaves everything above 28.7KB
      // byte-for-byte unchanged (in particular the 23,350-byte grab at free=45016 that the
      // floor was originally added to stop is still bounded by fromLargest, exactly as before).
      if (freeNow > MINI_FREE_FLOOR) {
        fromFree = std::max(fromFree, static_cast<uint32_t>(freeNow - MINI_FREE_FLOOR));
      }
      budget = std::min(fromLargest, fromFree);
      if (budget > fullSize) budget = fullSize;
    }

    if (fullSize > budget && budget < MINI_BITMAP_MIN_BUDGET) {
      // Too little to be worth an SD pass — give up as before. `largest` is logged raw because
      // it is one of the two inputs the budget is derived from, and a budget of 0 otherwise
      // hides whether the block was 800 bytes or the free floor was the binding constraint.
      LOG_ERR("SDCF", "Mini bitmap unaffordable (%u bytes, budget %u, largest %u) for style %u", fullSize, budget,
              static_cast<unsigned>(largest), styleIdx);
      // Mirrored to SD: this and the trim line below are the only direct evidence of what the
      // budget actually did, and the device is normally read untethered.
      SdDebugLog::log("SDCF", "mini unaffordable: want=%u budget=%u largest=%u free=%u style=%u", fullSize, budget,
                      (unsigned)largest, (unsigned)ESP.getFreeHeap(), styleIdx);
      delete[] readOrder;
      delete[] mappings;
      freeStyleMiniData(s);
      return static_cast<int>(cpCount);
    }

    if (fullSize > budget) {
      // Rank by occurrence count, densest-first on ties so a tie spends the budget on more
      // glyphs. readOrder is scratch here — it is regenerated below either way.
      for (uint32_t i = 0; i < validCount; i++) readOrder[i] = i;
      std::sort(readOrder, readOrder + validCount, [&](const uint32_t a, const uint32_t b) {
        const uint32_t fa = cpFreq(mappings[a].codepoint), fb = cpFreq(mappings[b].codepoint);
        if (fa != fb) return fa > fb;
        return s.miniGlyphs[a].dataLength < s.miniGlyphs[b].dataLength;
      });
      uint32_t spent = 0;
      for (uint32_t i = 0; i < validCount; i++) {
        const uint32_t idx = readOrder[i];
        const uint32_t len = s.miniGlyphs[idx].dataLength;
        if (spent + len > budget) {
          mappings[idx].globalIndex = -1;  // dropped; globalIndex is never negative otherwise
          continue;
        }
        spent += len;
      }
      // Stable-compact both arrays in ascending order, so what survives stays sorted by
      // codepoint — the interval build below depends on that.
      uint32_t w = 0;
      for (uint32_t r = 0; r < validCount; r++) {
        if (mappings[r].globalIndex < 0) continue;
        if (w != r) {
          mappings[w] = mappings[r];
          s.miniGlyphs[w] = s.miniGlyphs[r];
        }
        w++;
      }
      keptCount = w;
      // `largest` is logged alongside the budget because the two bounds are indistinguishable
      // from the budget alone, and knowing which one bound is what the next recalibration needs.
      LOG_DBG("SDCF", "Mini bitmap trimmed: %u/%u glyphs, %u/%u bytes (budget %u, largest %u) style %u", keptCount,
              validCount, spent, fullSize, budget, static_cast<unsigned>(largest), styleIdx);
      SdDebugLog::log("SDCF", "mini trimmed: kept=%u/%u spent=%u/%u budget=%u largest=%u free=%u style=%u", keptCount,
                      validCount, spent, fullSize, budget, (unsigned)largest, (unsigned)ESP.getFreeHeap(), styleIdx);
    }
  }

  s.miniTrimmed = keptCount < validCount;

  if (keptCount == 0) {
    delete[] readOrder;
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }

  // Mini intervals, built from the surviving mappings (see the ORDER note above). Sized to
  // keptCount, which for an untrimmed page is validCount exactly as before.
  if (!ensureArrayCapacity(s.miniIntervals, s.miniIntervalCapacity, keptCount)) {
    LOG_ERR("SDCF", "Failed to allocate mini intervals for style %u", styleIdx);
    delete[] readOrder;
    delete[] mappings;
    freeStyleMiniData(s);
    return static_cast<int>(cpCount);
  }
  s.miniIntervalCount = 0;
  uint32_t rangeStart = 0;
  for (uint32_t i = 1; i <= keptCount; i++) {
    if (i == keptCount || cpValue(mappings[i].codepoint) != cpValue(mappings[i - 1].codepoint) + 1) {
      s.miniIntervals[s.miniIntervalCount].first = cpValue(mappings[rangeStart].codepoint);
      s.miniIntervals[s.miniIntervalCount].last = cpValue(mappings[i - 1].codepoint);
      s.miniIntervals[s.miniIntervalCount].offset = rangeStart;
      s.miniIntervalCount++;
      rangeStart = i;
    }
  }
  s.miniGlyphCount = keptCount;

  // Read order now covers the survivors only; re-sorted by file offset below.
  for (uint32_t i = 0; i < keptCount; i++) readOrder[i] = i;

  uint32_t totalBitmapSize = 0;

  if (!metadataOnly) {
    // Compute total bitmap size
    for (uint32_t i = 0; i < keptCount; i++) {
      totalBitmapSize += s.miniGlyphs[i].dataLength;
    }

    // Rounded up: the retry multiplies this back out to size a glyph set, and a
    // floored figure can yield an arena that still does not fit.
    if (validCount > 0) s.measuredBytesPerGlyph = (totalBitmapSize + validCount - 1) / validCount;

    if (!ensureArrayCapacity(s.miniBitmap, s.miniBitmapCapacity, totalBitmapSize)) {
      LOG_ERR("SDCF", "Failed to allocate mini bitmap (%u bytes) for style %u", totalBitmapSize, styleIdx);
      delete[] readOrder;
      delete[] mappings;
      freeStyleMiniData(s);
      return PREWARM_ARENA_TOO_LARGE;
    }
    s.miniBitmapUsed = totalBitmapSize;  // underuse-hysteresis signal for resetStyleMiniData

    // Read bitmap data sorted by file offset
    std::sort(readOrder, readOrder + keptCount,
              [&](uint32_t a, uint32_t b) { return s.miniGlyphs[a].dataOffset < s.miniGlyphs[b].dataOffset; });

#ifdef BOARD_HAS_PSRAM
    if (!bitmapReadBuffer_ && keptCount > 1) bitmapReadBuffer_ = HalMemory::allocatePsram(BITMAP_READ_BYTES);
    uint32_t batchStart = 0;
    uint32_t batchEnd = 0;
#endif
    uint32_t miniBitmapOffset = 0;
    uint32_t lastBitmapEnd = UINT32_MAX;
    for (uint32_t i = 0; i < keptCount; i++) {
      uint32_t mapIdx = readOrder[i];
      EpdGlyph& glyph = s.miniGlyphs[mapIdx];

      if (glyph.dataLength == 0) {
        glyph.dataOffset = miniBitmapOffset;
        continue;
      }

      uint32_t fileOff = s.bitmapFileOffset + glyph.dataOffset;
#ifdef BOARD_HAS_PSRAM
      if (bitmapReadBuffer_ && glyph.dataLength <= BITMAP_READ_BYTES) {
        if (fileOff < batchStart || static_cast<uint64_t>(fileOff) + glyph.dataLength > batchEnd) {
          batchStart = fileOff;
          batchEnd = fileOff + glyph.dataLength;
          // Read nearby glyphs together, without pulling large unused font regions from SD.
          for (uint32_t next = i + 1; next < keptCount; ++next) {
            const auto& candidate = s.miniGlyphs[readOrder[next]];
            if (!candidate.dataLength) continue;
            const uint64_t start = static_cast<uint64_t>(s.bitmapFileOffset) + candidate.dataOffset;
            const uint64_t end = start + candidate.dataLength;
            if (start > static_cast<uint64_t>(batchEnd) + 1024 ||
                end > static_cast<uint64_t>(batchStart) + BITMAP_READ_BYTES)
              break;
            batchEnd = std::max(batchEnd, static_cast<uint32_t>(end));
          }
          if (batchStart != lastBitmapEnd) {
            if (!file.seekSet(batchStart)) {
              LOG_ERR("SDCF", "Prewarm: failed to seek bitmap batch (style %u)", styleIdx);
              delete[] readOrder;
              delete[] mappings;
              freeStyleMiniData(s);
              return static_cast<int>(cpCount);
            }
            seekCount++;
          }
          const size_t bytes = batchEnd - batchStart;
          if (file.read(bitmapReadBuffer_.get(), bytes) != static_cast<int>(bytes)) {
            LOG_ERR("SDCF", "Prewarm: short bitmap batch (style %u)", styleIdx);
            delete[] readOrder;
            delete[] mappings;
            freeStyleMiniData(s);
            return static_cast<int>(cpCount);
          }
          lastBitmapEnd = batchEnd;
        }
        memcpy(s.miniBitmap + miniBitmapOffset, bitmapReadBuffer_.get() + (fileOff - batchStart), glyph.dataLength);
      } else
#endif
      {
        if (fileOff != lastBitmapEnd) {
          if (!file.seekSet(fileOff)) {
            LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap (style %u)", styleIdx);
            file.close();
            delete[] readOrder;
            delete[] mappings;
            freeStyleMiniData(s);
            return static_cast<int>(cpCount);
          }
          seekCount++;
        }
        if (file.read(s.miniBitmap + miniBitmapOffset, glyph.dataLength) != static_cast<int>(glyph.dataLength)) {
          LOG_ERR("SDCF", "Prewarm: short bitmap read (style %u)", styleIdx);
          delete[] readOrder;
          delete[] mappings;
          freeStyleMiniData(s);
          return static_cast<int>(cpCount);
        }
        lastBitmapEnd = fileOff + glyph.dataLength;
      }

      glyph.dataOffset = miniBitmapOffset;
      miniBitmapOffset += glyph.dataLength;
    }
  }

  uint32_t sdTime = millis() - sdStart;
  delete[] readOrder;
  delete[] mappings;

  // Full render prewarm: load the persistent kern classes + ligatures (one-time
  // per style, small — the big matrix is NOT loaded here) and then build the
  // per-page mini kern matrix restricted to class pairs reachable from this
  // page's codepoints. Skip during metadata-only prewarm — layout only needs
  // advanceX and the mini kern would be thrown away before rendering.
  bool tablesOk = false;
  bool kernOk = false;
  if (!metadataOnly && loadKernLig) {
    tablesOk = loadStyleKernLigatureData(s);
    if (tablesOk) kernOk = buildMiniKernMatrix(s, codepoints, cpCount);
  }

  // Populate miniData and swap
  s.miniMetadataOnly = metadataOnly;
  s.miniKernBuilt = kernOk;
  s.miniHysteresisPending = !metadataOnly;  // one hysteresis evaluation per rebuild
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.miniData.bitmap = s.miniBitmap;
  s.miniData.glyph = s.miniGlyphs;
  s.miniData.intervals = s.miniIntervals;
  s.miniData.intervalCount = s.miniIntervalCount;
  s.miniData.advanceY = s.header.advanceY;
  s.miniData.ascender = s.header.ascender;
  s.miniData.descender = s.header.descender;
  s.miniData.is2Bit = s.header.is2Bit;
  if (tablesOk) {
    // A failed kern build leaves the mini kern empty, so the page keeps its ligatures and kerns as none.
    applyKernLigaturePointers(s, s.miniData);
  }
  s.miniData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.miniData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.miniData.coverageHandler = &SdCardFont::onCoverageQuery;

  s.epdFont.data = &s.miniData;

  // Accumulate stats
  stats_.sdReadTimeMs += sdTime;
  stats_.seekCount += seekCount;
  stats_.uniqueGlyphs += keptCount;
  stats_.bitmapBytes += totalBitmapSize;

  return missed;
}

// --- Cache management ---

void SdCardFont::clearCache() {
  clearOverflow();
  // Note: advance table is intentionally preserved here. It persists across
  // layout passes so repeated section indexing amortizes SD reads. Use
  // clearPersistentCache() to wipe it.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    resetStyleMiniData(styleData(i));
    applyGlyphMissCallback(i);
  }
}

uint32_t SdCardFont::releasableBytes() const {
  uint32_t bytes = overflowBytes_;
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    const auto& s = styleData(i);
    bytes += s.miniIntervalCapacity * sizeof(EpdUnicodeInterval) + s.miniGlyphCapacity * sizeof(EpdGlyph) +
             s.miniBitmapCapacity;
    bytes += (s.miniKernLeftEntryCount + s.miniKernRightEntryCount) * sizeof(EpdKernClassEntry) +
             s.miniKernLeftClassCount * s.miniKernRightClassCount;
    if (s.kernLigLoaded) {
      bytes += (s.header.kernLeftEntryCount + s.header.kernRightEntryCount) * sizeof(EpdKernClassEntry) +
               s.header.ligaturePairCount * sizeof(EpdLigaturePair);
    }
  }
  return bytes;
}

void SdCardFont::releaseCache() {
  clearOverflow();
  // Advance table preserved for the same reason as in clearCache(): it is small, it is not
  // what the TLS handshake is short of, and rebuilding it costs an SD pass per style.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!hasStyle(i)) continue;
    auto& s = styleData(i);
    freeStyleMiniData(s);
    // Kern class tables + ligature pairs too (~3KB each for the classes). They are
    // rebuildable: loadStyleKernLigatureData() re-reads them from the .cpfont on the next
    // prewarm, gated by the kernLigLoaded flag this clears. Size class matters more than
    // the total here -- a few 3KB blocks sitting mid-heap are exactly what a TLS record
    // buffer cannot allocate around. Upstream's equivalent (#3035
    // releaseResidentCaches) frees these too, but leaves stubData.ligaturePairs pointing
    // at the freed array; freeStyleKernLigatureData() nulls the published copies here.
    freeStyleKernLigatureData(s);
    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }
}

// --- Advance table ---

void SdCardFont::clearPersistentCache() {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    psramDeleteArray(advanceTable_[i]);
    advanceTable_[i] = nullptr;
    advanceTableSize_[i] = 0;
    // Must clear alongside the pointer: a stale capacity would send the next merge down the
    // in-place path and write through the freed buffer.
    advanceTableCap_[i] = 0;
  }
}

bool SdCardFont::advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const {
  const AdvanceEntry* table = advanceTable_[styleIdx];
  const uint32_t size = advanceTableSize_[styleIdx];
  if (!table || size == 0) return false;
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    if (outAdvance) *outAdvance = table[lo].advanceX;
    return true;
  }
  return false;
}

void SdCardFont::mergeIntoAdvanceTable(uint8_t styleIdx, const AdvanceEntry* sortedNew, uint32_t newCount) {
  if (newCount == 0) return;
  const uint32_t oldSize = advanceTableSize_[styleIdx];
  if (oldSize >= ADVANCE_CACHE_LIMIT) return;  // already full

  // Cap the merged size at ADVANCE_CACHE_LIMIT. Anything past the cap is
  // dropped from the tail of the sorted merge — a deterministic, bounded loss
  // that doesn't bias which codepoints get cached on subsequent passes.
  const uint32_t needed = AdvanceTableMerge::mergedSize(oldSize, newCount, ADVANCE_CACHE_LIMIT);

  // Fast path: the resident buffer is already big enough, so merge backwards in place and touch
  // the allocator zero times. This is the steady state — merges are typically a single codepoint
  // (see the capacity note in the header), and reallocating per merge is what shredded the heap.
  if (needed <= advanceTableCap_[styleIdx]) {
    AdvanceTableMerge::mergeInPlace(advanceTable_[styleIdx], oldSize, sortedNew, newCount, needed);
    advanceTableSize_[styleIdx] = needed;
    return;
  }

  // Grow path: geometric, so a style reallocates at most 128 -> 256 -> 512 -> 768 per session.
  const uint32_t newCap =
      AdvanceTableMerge::nextCapacity(advanceTableCap_[styleIdx], needed, ADVANCE_CACHE_MIN_CAP, ADVANCE_CACHE_LIMIT);

  AdvanceEntry* merged = psramNewArray<AdvanceEntry>(newCap);
  if (!merged) {
    LOG_ERR("SDCF", "mergeIntoAdvanceTable: alloc failed (%u entries) style %u", newCap, styleIdx);
    return;
  }

  const uint32_t written =
      AdvanceTableMerge::mergeForward(merged, needed, advanceTable_[styleIdx], oldSize, sortedNew, newCount);

  psramDeleteArray(advanceTable_[styleIdx]);
  advanceTable_[styleIdx] = merged;
  advanceTableSize_[styleIdx] = written;
  advanceTableCap_[styleIdx] = newCap;
}

bool SdCardFont::hasAdvanceTable() const {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (advanceTable_[i]) return true;
  }
  return false;
}

uint16_t SdCardFont::getAdvance(uint32_t codepoint, uint8_t style) const {
  style &= (MAX_STYLES - 1);
  if (!advanceTable_[style]) return 0;
  const AdvanceEntry* table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  // Binary search sorted by codepoint
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    return table[lo].advanceX;
  }
  return 0;
}

bool SdCardFont::getInkMetrics(uint32_t codepoint, uint8_t style, uint8_t* outWidth, int8_t* outLeftBearing) const {
  style &= (MAX_STYLES - 1);
  if (!advanceTable_[style]) return false;
  const AdvanceEntry* table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo >= size || table[lo].codepoint != codepoint) return false;
  if (table[lo].width == kNoInkMetrics) return false;  // bearing didn't fit; caller must not guess
  if (outWidth) *outWidth = table[lo].width;
  if (outLeftBearing) *outLeftBearing = table[lo].leftBearing;
  return true;
}

// Given a sorted array of unique codepoints, resolve glyph indices per style,
// batch-read advanceX from SD, and merge into the persistent advance table.
// Caller owns the codepoints buffer.
int SdCardFont::fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask) {
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !hasStyle(si)) continue;
    const auto& s = styleData(si);

    // Stop fetching once the cache is full — further inserts would be dropped
    // by the merge anyway. The renderer fast path tolerates missing entries
    // (returns 0); the slow path is still correct for those codepoints.
    if (advanceTableSize_[si] >= ADVANCE_CACHE_LIMIT) continue;

    // For each codepoint in `codepoints`, skip those already cached, then
    // resolve to a glyph index. Build a parallel array sorted by glyph index
    // for sequential SD reads.
    struct CpIdx {
      uint32_t codepoint;
      int32_t glyphIndex;
    };
    std::unique_ptr<CpIdx[]> mappings(new (std::nothrow) CpIdx[cpCount]);
    if (!mappings) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate mappings for style %u", si);
      totalMissed += cpCount;
      continue;
    }

    uint32_t needCount = 0;
    uint32_t missedThisStyle = 0;
    const int32_t replacementIdx = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = codepoints[i];
      if (advanceTableLookup(si, cp, nullptr)) continue;  // already cached
      // Left out, so its advance reads 0 as EpdFont::getGlyph draws it.
      if (syntheticGlyph::isInvisible(cp) && findGlobalGlyphIndex(s, cp) < 0) continue;
      int32_t idx = findGlobalGlyphIndex(s, cp);
      for (uint32_t alike = syntheticGlyph::lookAlike(cp); idx < 0 && alike != 0;
           alike = syntheticGlyph::lookAlike(alike)) {
        idx = findGlobalGlyphIndex(s, alike);
      }
      if (idx < 0) {
        if (replacementIdx < 0) {
          missedThisStyle++;
          continue;
        }
        idx = replacementIdx;
      }
      mappings[needCount].codepoint = cp;
      mappings[needCount].glyphIndex = idx;
      needCount++;
    }
    totalMissed += static_cast<int>(missedThisStyle);

    if (needCount == 0) continue;

    // Sort by glyph index so SD reads are mostly sequential.
    std::sort(mappings.get(), mappings.get() + needCount,
              [](const CpIdx& a, const CpIdx& b) { return a.glyphIndex < b.glyphIndex; });

    // Open file once and read advanceX for each needed glyph.
    HalFile file;
    if (!Storage.openFileForRead("SDCF", filePath_, file)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to open .cpfont for style %u", si);
      continue;
    }

    std::unique_ptr<AdvanceEntry[]> staged(new (std::nothrow) AdvanceEntry[needCount]);
    if (!staged) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate staging for style %u", si);
      file.close();
      continue;
    }

    uint32_t fetched = 0;
    EpdGlyph tempGlyph;
    int32_t lastReadIndex = INT32_MIN;
    for (uint32_t i = 0; i < needCount; i++) {
      int32_t gIdx = mappings[i].glyphIndex;
      uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * CPFONT_GLYPH_RECORD_SIZE;
      if (gIdx != lastReadIndex + 1) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "buildAdvanceTable: failed to seek to glyph %d (style %u)", gIdx, si);
          break;
        }
      }
      uint8_t glyphRec[CPFONT_GLYPH_RECORD_SIZE];
      if (file.read(glyphRec, CPFONT_GLYPH_RECORD_SIZE) != static_cast<int>(CPFONT_GLYPH_RECORD_SIZE)) {
        LOG_ERR("SDCF", "buildAdvanceTable: short glyph read (style %u, glyph %d)", si, gIdx);
        break;
      }
      decodeGlyphRecord(glyphRec, tempGlyph);
      lastReadIndex = gIdx;
      staged[fetched].codepoint = mappings[i].codepoint;
      staged[fetched].advanceX = glyphEntryValid(s, tempGlyph, mappings[i].codepoint) ? tempGlyph.advanceX : 0;
      // Ink metrics come off the EpdGlyph already in hand — no extra seek or read. They let
      // getTextWidth compute an extent from this table instead of faulting in the glyph.
      // EpdGlyph::left is int16_t; if it does not fit, flag the entry rather than truncate.
      // (A width of exactly kNoInkMetrics is treated as unavailable too, so the sentinel can
      // never be confused with a real 255px glyph.)
      const bool inkFits = tempGlyph.left >= INT8_MIN && tempGlyph.left <= INT8_MAX && tempGlyph.width != kNoInkMetrics;
      staged[fetched].width = inkFits ? tempGlyph.width : kNoInkMetrics;
      staged[fetched].leftBearing = inkFits ? static_cast<int8_t>(tempGlyph.left) : 0;
      fetched++;
    }
    file.close();

    if (fetched > 0) {
      // Sort staged by codepoint, then merge into the persistent table.
      std::sort(staged.get(), staged.get() + fetched,
                [](const AdvanceEntry& a, const AdvanceEntry& b) { return a.codepoint < b.codepoint; });
      mergeIntoAdvanceTable(si, staged.get(), fetched);
    }

    LOG_DBG("SDCF", "Advance table style %u: +%u from SD, total=%u/%u", si, fetched, advanceTableSize_[si],
            ADVANCE_CACHE_LIMIT);
  }

  return totalMissed;
}

template <typename Iter>
int SdCardFont::buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                                       const char* extraText) {
  if (!loaded_) return -1;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // A full table takes no more entries (mergeIntoAdvanceTable), so once every requested style is
  // full there is nothing to collect. The table is only cleared on unload, so on CJK text this is
  // most layout passes.
  bool anyOpen = false;
  for (uint8_t si = 0; si < MAX_STYLES && !anyOpen; si++) {
    anyOpen = (styleMask & (1 << si)) && hasStyle(si) && advanceTableSize_[si] < ADVANCE_CACHE_LIMIT;
  }
  if (!anyOpen) {
    stats_.prewarmTotalMs = millis() - startMs;
    return 0;
  }

  // +2 reserved slots for space and hyphen injected after the main scan.
  static constexpr uint32_t MAX_UNIQUE_CODEPOINTS = 4096;
  static constexpr size_t CODEPOINTS_BYTES = (MAX_UNIQUE_CODEPOINTS + 2) * sizeof(uint32_t);  // ~16KB
  // Prefer the reserved 32KB inflate window over a heap alloc. Allocating+freeing
  // this ~16KB buffer on every layout/prewarm pass was itself a primary heap
  // fragmenter on long reading sessions (largest-free collapses, tripping the
  // recovered OOMs in fetchAdvancesForCodepoints). The window is free here:
  // section-build inflate completes before layout/prewarm, and plain render
  // doesn't inflate; both run on the render task (sequential). Fall back to a
  // heap alloc only when the window is busy (rare concurrent inflate, e.g. the
  // web-server task) or released (post-TLS, pre-reboot) — strictly no worse than
  // the previous heap-first order.
  bool borrowedScratch = false;
  uint32_t* codepoints = reinterpret_cast<uint32_t*>(InflateReader::acquireScratch(CODEPOINTS_BYTES));
  if (codepoints) {
    borrowedScratch = true;
  } else {
    codepoints = new (std::nothrow) uint32_t[MAX_UNIQUE_CODEPOINTS + 2];
    if (!codepoints) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate codepoint buffer (%zu bytes); window busy/released",
              CODEPOINTS_BYTES);
      return -1;
    }
  }
  // Path trace for fragmentation troubleshooting: "scratch" = zero heap churn
  // (good); repeated "heap" lines indicate window contention/release and signal
  // returning fragmentation pressure.
  LOG_DBG("SDCF", "buildAdvanceTable: codepoint buf via %s (%zu B)", borrowedScratch ? "scratch-window" : "heap",
          CODEPOINTS_BYTES);
  uint32_t cpCount = 0;
  bool hitCap = false;

  for (auto it = begin; it != end && !hitCap; ++it) {
    hitCap = collectUniqueCodepoints(asCStr(*it), codepoints, cpCount, MAX_UNIQUE_CODEPOINTS);
  }
  if (extraText && !hitCap) {
    hitCap = collectUniqueCodepoints(extraText, codepoints, cpCount, MAX_UNIQUE_CODEPOINTS);
  }

  if (includeSpace && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == ' '; }))
    codepoints[cpCount++] = ' ';
  if (includeHyphen && std::none_of(codepoints, codepoints + cpCount, [](uint32_t c) { return c == '-'; }))
    codepoints[cpCount++] = '-';

  if (hitCap) {
    LOG_ERR("SDCF", "buildAdvanceTable: unique codepoint cap (%u) hit, layout may be approximate",
            MAX_UNIQUE_CODEPOINTS);
  }
  std::sort(codepoints, codepoints + cpCount);
  int totalMissed = fetchAdvancesForCodepoints(codepoints, cpCount, styleMask);
  if (borrowedScratch) {
    InflateReader::releaseScratch();
  } else {
    delete[] codepoints;
  }
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::buildAdvanceTable(const char* utf8Text, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(&utf8Text, &utf8Text + 1, false, false, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const std::deque<std::string>& words, bool includeHyphen, uint8_t styleMask,
                                  const char* extraText) {
  return buildAdvanceTableRange(words.begin(), words.end(), words.size() > 1, includeHyphen, styleMask, extraText);
}

namespace {
// Forward iterator over the NUL-terminated words packed into a paragraph's word-arena
// chunks. Dereferences to const char*, so buildAdvanceTableRange consumes it unchanged and
// the whole paragraph is scanned without materializing one std::string per word.
class PackedWordIter {
 public:
  PackedWordIter(const char* const* segments, const size_t* lens, const size_t count, const size_t seg)
      : segments_(segments), lens_(lens), count_(count), seg_(seg) {
    if (seg_ < count_) {
      cursor_ = segments_[seg_];
      settle();
    }
  }
  const char* operator*() const { return cursor_; }
  PackedWordIter& operator++() {
    cursor_ += strlen(cursor_) + 1;
    settle();
    return *this;
  }
  bool operator!=(const PackedWordIter& other) const { return seg_ != other.seg_ || cursor_ != other.cursor_; }

 private:
  // Step past exhausted segments so cursor_ always points at a real word, or the iterator
  // lands exactly on the end sentinel (seg_ == count_, cursor_ == nullptr).
  void settle() {
    while (seg_ < count_ && cursor_ >= segments_[seg_] + lens_[seg_]) {
      if (++seg_ >= count_) {
        cursor_ = nullptr;
        return;
      }
      cursor_ = segments_[seg_];
    }
  }
  const char* const* segments_;
  const size_t* lens_;
  size_t count_;
  size_t seg_;
  const char* cursor_ = nullptr;
};
}  // namespace

int SdCardFont::buildAdvanceTablePacked(const char* const* segments, const size_t* segmentLens,
                                        const size_t segmentCount, const bool includeSpace, const bool includeHyphen,
                                        const uint8_t styleMask, const char* extraText) {
  const PackedWordIter begin(segments, segmentLens, segmentCount, 0);
  const PackedWordIter end(segments, segmentLens, segmentCount, segmentCount);
  return buildAdvanceTableRange(begin, end, includeSpace, includeHyphen, styleMask, extraText);
}

// --- Stats ---

void SdCardFont::logStats(const char* label) {
  LOG_DBG("SDCF", "[%s] total=%ums sd_read=%ums seeks=%u glyphs=%u bitmap=%u bytes miss=%u (%ums) oom=%u", label,
          stats_.prewarmTotalMs, stats_.sdReadTimeMs, stats_.seekCount, stats_.uniqueGlyphs, stats_.bitmapBytes,
          stats_.overflowMisses, stats_.overflowMissMs, stats_.bitmapOom);
}

void SdCardFont::resetStats() { stats_ = Stats{}; }

// --- Public accessors ---

EpdFont* SdCardFont::getEpdFont(uint8_t style) {
  style &= (MAX_STYLES - 1);
  if (!hasStyle(style)) return nullptr;
  return &styleData(style).epdFont;
}

bool SdCardFont::hasStyle(uint8_t style) const { return styleSlots_[style & (MAX_STYLES - 1)] != 0; }

uint8_t SdCardFont::resolveStyle(uint8_t style) const {
  static const uint8_t kFallbacks[MAX_STYLES][MAX_STYLES] = {
      // REGULAR: REGULAR -> BOLD -> ITALIC -> BOLD_ITALIC
      {EpdFontFamily::REGULAR, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC},
      // BOLD: BOLD -> REGULAR -> BOLD_ITALIC -> ITALIC
      {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::ITALIC},
      // ITALIC: ITALIC -> REGULAR -> BOLD_ITALIC -> BOLD
      {EpdFontFamily::ITALIC, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD},
      // BOLD_ITALIC: BOLD_ITALIC -> BOLD -> ITALIC -> REGULAR
      {EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::REGULAR},
  };

  const uint8_t styleBits = style & (MAX_STYLES - 1);
  for (uint8_t candidate : kFallbacks[styleBits]) {
    if (hasStyle(candidate)) return candidate;
  }
  return EpdFontFamily::REGULAR;
}

uint8_t SdCardFont::resolveStyleMask(uint8_t styleMask) const {
  uint8_t resolvedMask = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (styleMask & (1 << si)) {
      resolvedMask |= static_cast<uint8_t>(1u << resolveStyle(si));
    }
  }
  return resolvedMask;
}

// --- On-demand glyph loading (overflow buffer) ---

const EpdGlyph* SdCardFont::onGlyphMiss(void* ctx, uint32_t codepoint) {
  auto* oc = static_cast<OverflowContext*>(ctx);
  auto* self = oc->self;
  uint8_t styleIdx = oc->styleIdx;

  if (!self->loaded_ || styleIdx >= MAX_STYLES || !self->hasStyle(styleIdx)) return nullptr;

  // Concurrency tripwire (see inGlyphMiss_ in header). Only logs on detected
  // reentry from a second task — no per-glyph log spam on the hot path. RAII
  // guard clears the flag on every return path.
  if (self->inGlyphMiss_) {
    LOG_ERR("SDCF", "onGlyphMiss REENTRANT (concurrent font access) cp=U+%04X style=%u", codepoint, styleIdx);
  }
  struct MissGuard {
    volatile bool& flag;
    ~MissGuard() { flag = false; }
  } missGuard{self->inGlyphMiss_};
  self->inGlyphMiss_ = true;

  const auto& s = self->styleData(styleIdx);
  if (!s.fullIntervals && !s.bmpIntervals) return nullptr;

  // Check overflow cache first (matching both codepoint and style)
  for (uint32_t i = 0; i < self->overflowCount_; i++) {
    OverflowEntry& e = self->overflow_[(self->overflowHead_ + i) % OVERFLOW_CAPACITY];
    if (e.codepoint == codepoint && e.styleIdx == styleIdx) {
      self->stats_.overflowHits++;
      return &e.glyph;
    }
  }

  // Look up global glyph index via full intervals
  int32_t globalIdx = self->findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) return nullptr;

  // From here on this glyph costs SD I/O (open + seek + read). Timed via RAII so
  // the error returns below still record the time they spent. Counted per glyph,
  // not per call: ring hits returned above are free.
  struct MissTimer {
    Stats& stats;
    unsigned long start;
    uint32_t codepoint;
    uint8_t styleIdx;
    ~MissTimer() {
      stats.recentMissCps[stats.recentMissHead] = codepoint;
      stats.recentMissHead = (stats.recentMissHead + 1) % Stats::RECENT_MISSES;
      stats.lastMissStyle = styleIdx;
      stats.overflowMisses++;
      stats.overflowMissMs += static_cast<uint32_t>(millis() - start);
    }
  } missTimer{self->stats_, millis(), codepoint, styleIdx};

  // Read into temporaries first, so the ring is left untouched if any of the I/O below fails.
  // Eviction and bookkeeping happen once every read has succeeded.

  // Opened once and kept (see glyphFile_), not per glyph. Closed on every I/O failure below so
  // the next miss reopens — that retry is the only thing the old per-glyph open was buying.
  HalFile& file = self->glyphFile_;
  if (!file.isOpen() && !Storage.openFileForRead("SDCF", self->filePath_, file)) {
    LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
    self->stats_.overflowIoFails++;
    file.close();
    return nullptr;
  }

  EpdGlyph tempGlyph = {};
  uint32_t glyphFileOff = s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * CPFONT_GLYPH_RECORD_SIZE;
  if (!file.seekSet(glyphFileOff)) {
    LOG_ERR("SDCF", "Overflow: failed to seek to glyph for U+%04X style %u", codepoint, styleIdx);
    self->stats_.overflowIoFails++;
    file.close();
    return nullptr;
  }
  uint8_t glyphRec[CPFONT_GLYPH_RECORD_SIZE];
  if (file.read(glyphRec, CPFONT_GLYPH_RECORD_SIZE) != static_cast<int>(CPFONT_GLYPH_RECORD_SIZE)) {
    LOG_ERR("SDCF", "Overflow: failed to read glyph metadata for U+%04X style %u", codepoint, styleIdx);
    self->stats_.overflowIoFails++;
    file.close();
    return nullptr;
  }
  decodeGlyphRecord(glyphRec, tempGlyph);
  if (!self->glyphEntryValid(s, tempGlyph, codepoint)) tempGlyph = EpdGlyph{};

  // Read bitmap data into temporary (if any)
  uint8_t* tempBitmap = nullptr;
  if (tempGlyph.dataLength > 0) {
    tempBitmap = psramNewArray<uint8_t>(tempGlyph.dataLength);
    if (!tempBitmap) {
      // Returning nullptr here makes drawText skip the glyph outright, so this counter is
      // the direct measure of "characters missing on screen" under heap pressure.
      self->stats_.bitmapOom++;
      LOG_ERR("SDCF", "Overflow: failed to allocate %u bytes for U+%04X bitmap", tempGlyph.dataLength, codepoint);
      // Handle deliberately left open: the heap failed, not the card, and the next glyph has
      // every chance of fitting.
      return nullptr;
    }
    if (!file.seekSet(s.bitmapFileOffset + tempGlyph.dataOffset)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to bitmap for U+%04X", codepoint);
      self->stats_.overflowIoFails++;
      psramDeleteArray(tempBitmap);
      file.close();
      return nullptr;
    }
    if (file.read(tempBitmap, tempGlyph.dataLength) != static_cast<int>(tempGlyph.dataLength)) {
      LOG_ERR("SDCF", "Overflow: failed to read bitmap for U+%04X", codepoint);
      self->stats_.overflowIoFails++;
      psramDeleteArray(tempBitmap);
      file.close();
      return nullptr;
    }
  }

  // All reads succeeded — make room, then commit. Both caps are enforced here rather than at
  // entry because dataLength is only known once the metadata has been read. The byte cap keeps
  // at least one entry so a single glyph larger than the whole budget still renders (it is
  // simply evicted by the next one) instead of being dropped from the page.
  // Read once per insertion rather than per eviction. The value is invariant across the loop
  // anyway — an eviction returns ~dataLength to free heap and removes exactly dataLength from
  // overflowBytes_, so the effectiveFree the budget is built from does not move — and hoisting
  // it keeps one ESP.getFreeHeap() per miss instead of one per evicted glyph.
  const uint32_t byteBudget = self->overflowByteBudget();
  while (self->overflowCount_ == OVERFLOW_CAPACITY ||
         (self->overflowCount_ > 0 && self->overflowBytes_ + tempGlyph.dataLength > byteBudget)) {
    self->evictOldestOverflow();
  }
  const uint32_t slot = (self->overflowHead_ + self->overflowCount_) % OVERFLOW_CAPACITY;
  self->overflowCount_++;
  self->overflowBytes_ += tempGlyph.dataLength;
  self->overflow_[slot].glyph = tempGlyph;
  self->overflow_[slot].bitmap = tempBitmap;
  self->overflow_[slot].codepoint = codepoint;
  self->overflow_[slot].styleIdx = styleIdx;

  // No per-glyph log here: on-demand overflow loads are normal operation and fire
  // once per uncached glyph in the render hot path — logging each one floods serial
  // and adds ~20ms/glyph (serial drain + the SD read it gates).

  return &self->overflow_[slot].glyph;
}

bool SdCardFont::isOverflowGlyph(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[(overflowHead_ + i) % OVERFLOW_CAPACITY].glyph == glyph) return true;
  }
  return false;
}

const uint8_t* SdCardFont::getOverflowBitmap(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    const OverflowEntry& e = overflow_[(overflowHead_ + i) % OVERFLOW_CAPACITY];
    if (&e.glyph == glyph) return e.bitmap;
  }
  return nullptr;
}

SdCardFont* SdCardFont::fromMissCtx(void* ctx) { return static_cast<OverflowContext*>(ctx)->self; }
