#include "SdCardFontSystem.h"

#include <Epub/blocks/BookFontSizes.h>
#include <GfxRenderer.h>
#include <LayoutProfile.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <TtfEpdFont.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <iterator>

#include "CrossPointSettings.h"
#include "ReaderFontSizes.h"
#include "fontIds.h"

namespace {

#if CROSSPOINT_VECTOR_FONTS
// Stable, non-zero renderer font id for a vector family at a size (FNV-1a of name + size).
// 0 is the "not found" sentinel, so bump collisions to 1.
int computeTtfFontId(const char* familyName, uint8_t pointSize) {
  uint32_t hash = 2166136261u;
  for (const char* p = familyName; p && *p; ++p) {
    hash ^= static_cast<uint8_t>(*p);
    hash *= 16777619u;
  }
  hash ^= pointSize;
  hash *= 16777619u;
  hash ^= 0x54544600u;  // "TTF\0" salt to avoid colliding with cpfont ids
  const int id = static_cast<int>(hash);
  return id != 0 ? id : 1;
}

// Read big-endian uint16 / uint32 from an sfnt header buffer.
uint16_t readBe16(const uint8_t* p) { return (static_cast<uint16_t>(p[0]) << 8) | p[1]; }
uint32_t readBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

constexpr uint32_t sfntTag(const char a, const char b, const char c, const char d) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) | static_cast<uint32_t>(static_cast<uint8_t>(d));
}

// Compute the prefix byte count needed to cover the font's lookup/metric tables
// (cmap, loca, hmtx, kern, etc.) without caching the multi-MB glyf/CFF body.
// Falls back to min(fileLen, maxPrefix) on TTC collections or unexpected layouts.
size_t computeTtfPrefixBytes(HalFile& file, const size_t fileLen, const size_t maxPrefix) {
  const size_t fallback = std::min(fileLen, maxPrefix);
  uint8_t hdr[12];
  if (!file.seek(0) || file.read(hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr))) return fallback;

  const uint32_t version = readBe32(hdr);
  if (version != 0x00010000u && version != sfntTag('O', 'T', 'T', 'O') && version != sfntTag('t', 'r', 'u', 'e') &&
      version != sfntTag('t', 'y', 'p', '1')) {
    return fallback;  // TTC ('ttcf') or unrecognized container
  }
  const uint16_t numTables = readBe16(hdr + 4);
  if (numTables == 0 || numTables > 128) return fallback;

  const size_t dirEnd = sizeof(hdr) + static_cast<size_t>(numTables) * 16u;
  if (dirEnd > fileLen) return fallback;

  size_t neededEnd = dirEnd;
  bool foundCoreTable = false;
  uint8_t records[16 * 16];  // 256 B stack chunk (16 table records)
  uint16_t remaining = numTables;
  while (remaining > 0) {
    const uint16_t batch = remaining < 16 ? remaining : 16;
    const size_t bytes = static_cast<size_t>(batch) * 16u;
    if (file.read(records, bytes) != static_cast<int>(bytes)) return fallback;
    for (uint16_t i = 0; i < batch; ++i) {
      const uint8_t* rec = records + static_cast<size_t>(i) * 16u;
      const uint32_t tag = readBe32(rec);
      const uint32_t offset = readBe32(rec + 8);
      const uint32_t length = readBe32(rec + 12);
      if (offset > fileLen || length > fileLen - offset) continue;
      const size_t end = static_cast<size_t>(offset) + length;
      switch (tag) {
        case sfntTag('h', 'e', 'a', 'd'):
        case sfntTag('h', 'h', 'e', 'a'):
        case sfntTag('m', 'a', 'x', 'p'):
        case sfntTag('O', 'S', '/', '2'):
        case sfntTag('c', 'm', 'a', 'p'):
        case sfntTag('l', 'o', 'c', 'a'):
        case sfntTag('h', 'm', 't', 'x'):
        case sfntTag('k', 'e', 'r', 'n'):
        case sfntTag('f', 'v', 'a', 'r'):
        case sfntTag('a', 'v', 'a', 'r'):
        case sfntTag('c', 'v', 't', ' '):
        case sfntTag('f', 'p', 'g', 'm'):
        case sfntTag('p', 'r', 'e', 'p'):
          if (end > maxPrefix) {
            if (offset < maxPrefix) return fallback;
            break;
          }
          neededEnd = std::max(neededEnd, end);
          foundCoreTable = true;
          break;
        default:
          break;
      }
    }
    remaining -= batch;
  }
  return foundCoreTable ? neededEnd : fallback;
}
#endif  // CROSSPOINT_VECTOR_FONTS

// Point the GLOBAL reader font size at a size the active family actually ships,
// and persist it so the settings UI and the loaded font never disagree. Guarded
// by the value-change check (a no-op snap must not write SPIFFS) AND by the
// per-book override: while an override is active the loaded size is the override's,
// so persisting it would corrupt the user's global size — skip in that case.
void snapFontPointSizeTo(const uint8_t availablePointSize) {
  if (availablePointSize == 0 || availablePointSize == SETTINGS.fontPointSize) return;
  if (SETTINGS.getReaderOverride().active) return;
  LOG_DBG("SDFS", "Font size %u unavailable, snapping to %u", SETTINGS.fontPointSize, availablePointSize);
  SETTINGS.fontPointSize = availablePointSize;
  SETTINGS.saveToFile();
}

// Built-in UI fonts and their physical point sizes (at 150 DPI, matching the
// SD-font converter). Each is paired with a same-size SD fallback so CJK UI
// text matches the surrounding Latin. See SdCardFontSystem::setupUiFallbacks.
struct UiFontSize {
  int fontId;
  uint8_t pointSize;
};
constexpr UiFontSize kUiFontSizes[] = {
    {SMALL_FONT_ID, 8},
    {UI_10_FONT_ID, 10},
    {UI_12_FONT_ID, 12},
};

}  // namespace

// Out-of-line ctor/dtor: TtfEpdFont is complete here, so unique_ptr<TtfEpdFont> can be
// constructed/destroyed. (Only forward-declared in the header.)
SdCardFontSystem::SdCardFontSystem() = default;
SdCardFontSystem::~SdCardFontSystem() = default;

void SdCardFontSystem::begin(GfxRenderer& renderer) {
  registry_.discover();

  // Register this system as the SD font ID resolver in settings.
  // Uses a static trampoline since CrossPointSettings stores a plain function pointer.
  SETTINGS.sdFontIdResolver = [](void* ctx, const char* familyName, uint8_t pointSize) -> int {
    return static_cast<SdCardFontSystem*>(ctx)->resolveFontId(familyName, pointSize);
  };
  SETTINGS.sdFontResolverCtx = this;

  // If user has a saved SD font selection, load it
  if (SETTINGS.sdFontFamilyName[0] != '\0') {
    const auto* family = registry_.familyWithFiles(SETTINGS.sdFontFamilyName);
    if (family) {
#if CROSSPOINT_VECTOR_FONTS
      if (family->vector) {
        // Vector (.ttf/.otf) families load through the FreeInkFont path; the .cpfont manager
        // rejects them ("Invalid magic bytes") and would wipe the user's selection on every
        // boot. loadTtfFamily keeps the selection on transient failures and registers the UI
        // fallbacks itself.
        loadTtfFamily(*family, renderer, /*registryWasDirty=*/false);
      } else if (manager_.loadFamily(*family, renderer, SETTINGS.fontPointSize)) {
#else
      if (manager_.loadFamily(*family, renderer, SETTINGS.fontPointSize)) {
#endif
        snapFontPointSizeTo(manager_.currentPointSize());
        setupUiFallbacks(renderer);
        LOG_DBG("SDFS", "Loaded SD card font family: %s", SETTINGS.sdFontFamilyName);
      } else {
        LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", SETTINGS.sdFontFamilyName);
        SETTINGS.clearSdFontFamily();
      }
    } else {
      LOG_DBG("SDFS", "SD font family not found on card: %s (clearing)", SETTINGS.sdFontFamilyName);
      SETTINGS.clearSdFontFamily();
    }
  }

  LOG_DBG("SDFS", "SD font system ready (%d families discovered)", registry_.getFamilyCount());
}

void SdCardFontSystem::ensureLoaded(GfxRenderer& renderer) {
  // If the web server (or another task) installed/deleted fonts, re-discover.
  // Track whether we just re-discovered so we can force a reload below even
  // when the wanted family/size still maps to the same point size — the file
  // contents on disk may have changed (e.g. user re-uploaded a new build).
  const bool registryWasDirty = registryDirty_.exchange(false, std::memory_order_acquire);
  if (registryWasDirty) {
    LOG_DBG("SDFS", "Registry dirty — re-discovering fonts");
    registry_.discover();
  }

  // Honor the per-book reader override's family AND size when active; otherwise the
  // global. The manager loads exactly one size, so the loaded size must track the
  // effective (override-aware) reader point size.
  const char* wantedFamily = SETTINGS.getReaderSdFontFamilyName();
  const uint8_t wantedPointSize = SETTINGS.getReaderFontSize();
  const std::string& currentFamily = manager_.currentFamilyName();

  // On load failure we only clear the *global* selection; when a per-book override
  // font fails we leave settings untouched (render falls back to a built-in font)
  // so a missing per-book font can't wipe the user's global font choice.
  const bool overrideActive = SETTINGS.getReaderOverride().active;
  const auto clearWantedFamily = [overrideActive]() {
    if (!overrideActive) {
      // Clears the global family, snaps the size back into the built-in set, and
      // persists both — so a missing font isn't re-loaded next boot (#2519) and the
      // size UI never offers a size nothing renders at.
      SETTINGS.clearSdFontFamily();
    }
  };

#if CROSSPOINT_VECTOR_FONTS
  // Vector (.ttf/.otf) family selected: route through the FreeInkFont path and drop any
  // pre-rasterized (.cpfont) font that was loaded.
  if (wantedFamily[0] != '\0') {
    const auto* catalogued = registry_.findFamily(wantedFamily);
    if (catalogued && catalogued->vector) {
      if (!manager_.currentFamilyName().empty()) manager_.unloadAll(renderer);
      // The catalogue entry carries no file listing; the loader needs it.
      const auto* wantedFam = registry_.familyWithFiles(wantedFamily);
      if (!wantedFam) {
        LOG_DBG("SDFS", "Vector family has no font files: %s (clearing)", wantedFamily);
        if (!ttfFamily_.empty()) unloadTtf(renderer);
        clearWantedFamily();
        return;
      }
      loadTtfFamily(*wantedFam, renderer, registryWasDirty);
      return;
    }
  }
  // Not on a vector family — release any previously-loaded TTF before the pre-rasterized /
  // built-in path below takes over.
  if (!ttfFamily_.empty()) unloadTtf(renderer);
#endif

  if (wantedFamily[0] == '\0') {
    if (!currentFamily.empty()) {
      manager_.unloadAll(renderer);
    }
    // Back on a built-in family, which exists only at BUILTIN_READER_POINT_SIZES:
    // a size inherited from an SD family has to come back into that set.
    snapFontPointSizeTo(snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES),
                                               SETTINGS.fontPointSize));
    return;
  }

  // Reload if family changed OR if the user-selected size maps to a
  // different file than what's currently loaded OR if the registry was
  // just rediscovered (file may have been replaced on disk).
  bool familyMatches = (currentFamily == wantedFamily);
  if (familyMatches) {
    const auto* family = registry_.familyWithFiles(wantedFamily);
    if (!family) {
      LOG_DBG("SDFS", "SD font family disappeared: %s (clearing)", wantedFamily);
      manager_.unloadAll(renderer);
      clearWantedFamily();
      return;
    }
    const auto* selected = family->findNearestSize(wantedPointSize);
    const uint8_t wantedPt = selected ? selected->pointSize : 0;
    // Snap before the early return: the wanted size can already be loaded while
    // the setting still names a size this family does not ship.
    snapFontPointSizeTo(wantedPt);
    if (!registryWasDirty && wantedPt == manager_.currentPointSize()) {
      // Resident, but possibly loaded by a font preview, which registers no UI fallbacks:
      // without them every CJK title in the UI (chapter list, flashcards) draws blank.
      if (uiFallbacksFamily_ != currentFamily) setupUiFallbacks(renderer);
      return;
    }
    LOG_DBG("SDFS", "Reloading %s: size %u -> %u%s", wantedFamily, manager_.currentPointSize(), wantedPt,
            registryWasDirty ? " [registry dirty]" : "");
  }

  if (!currentFamily.empty()) {
    manager_.unloadAll(renderer);
  }

  const auto* family = registry_.familyWithFiles(wantedFamily);
  if (family) {
    if (manager_.loadFamily(*family, renderer, wantedPointSize)) {
      snapFontPointSizeTo(manager_.currentPointSize());
      setupUiFallbacks(renderer);
      LOG_DBG("SDFS", "Loaded SD font family: %s", wantedFamily);
    } else {
      LOG_ERR("SDFS", "Failed to load SD font family: %s (clearing)", wantedFamily);
      clearWantedFamily();
    }
  } else {
    LOG_DBG("SDFS", "SD font family not found: %s (clearing)", wantedFamily);
    clearWantedFamily();
  }
}

void SdCardFontSystem::setupUiFallbacks(GfxRenderer& renderer) {
  const std::string& familyName = manager_.currentFamilyName();
  if (familyName.empty()) return;  // no SD family loaded — nothing to fall back to
  uiFallbacksFamily_ = familyName;

  const auto* family = registry_.familyWithFiles(familyName);
  if (!family) return;

  // Probe the already-loaded reader-size font before paying for the UI sizes:
  // resolveTextFontId only redirects on CJK codepoints, so a Latin-only family
  // can never act as a fallback and its UI sizes would be dead weight in RAM.
  const auto readerIt = renderer.getFontMap().find(manager_.getFontId(familyName));
  if (readerIt == renderer.getFontMap().end()) return;
  // One representative codepoint per script: Han, Hiragana, Katakana, Hangul.
  static constexpr uint32_t kCjkProbes[] = {0x4E00, 0x3042, 0x30A2, 0xAC00};
  bool hasCjk = false;
  for (const uint32_t cp : kCjkProbes) {
    if (readerIt->second.hasCodepoint(cp)) {
      hasCjk = true;
      break;
    }
  }
  if (!hasCjk) {
    LOG_DBG("SDFS", "%s has no CJK coverage - skipping UI fallback sizes", familyName.c_str());
    return;
  }

  for (const auto& ui : kUiFontSizes) {
    const int sdFontId = manager_.loadFamilyExtraSize(*family, renderer, ui.pointSize);
    if (sdFontId != 0) {
      renderer.setFallbackFont(ui.fontId, sdFontId);
    } else {
      LOG_DBG("SDFS", "No %u pt SD glyphs for UI fallback in %s", ui.pointSize, familyName.c_str());
    }
  }
}

int SdCardFontSystem::resolveFontId(const char* familyName, uint8_t pointSize) const {
#if CROSSPOINT_VECTOR_FONTS
  // A loaded vector (.ttf) family answers first — it is not in the .cpfont manager.
  if (ttfFontId_ != 0 && familyName && ttfFamily_ == familyName) {
    if (ttfDictId_ != 0 && pointSize == ttfDictSize_) return ttfDictId_;
    if (ttfCardOtherId_ != 0 && pointSize == ttfCardOtherSize_) return ttfCardOtherId_;
    return ttfFontId_;
  }
#endif
  // Prefer an exactly-matching resident size. Normally there is only the reader-size
  // font and this is that font, but sizes can be loaded additively — the CJK UI
  // fallbacks, and the dictionary's own point size (see ensureFontSize) — and those
  // callers must get the size they asked for.
  const int exact = manager_.getFontIdAtSize(familyName, pointSize);
  if (exact != 0) return exact;
  // Not resident at that exact size: the closest resident size instead. A family ships
  // whatever sizes it was converted at, so the dictionary's 12/14/16/18 slots may match no
  // file at all — ensureFontSize() then loads the nearest size the family DOES ship, and
  // this is what hands that font back for the requested size. When only the reader-size
  // font is resident this returns exactly that, as it always did (and 0 when the family is
  // not loaded), so the reader path is unaffected: it asks for a size that is resident by
  // construction and hits the exact match above.
  return manager_.getFontIdNearestSize(familyName, pointSize);
}

int SdCardFontSystem::ensureFontSize(const char* familyName, const uint8_t pointSize, GfxRenderer& renderer) {
  if (!familyName || !*familyName) return 0;
#if CROSSPOINT_VECTOR_FONTS
  if (ttf_ && ttfFamily_ == familyName) {
    const uint8_t size =
        snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), pointSize);
    if (size == ttfPointSize_) return ttfFontId_;
    if (ttfDictId_ != 0 && ttfDictSize_ == size) return ttfDictId_;
    releaseTtfDict(renderer);
    auto f = makeUniqueNoThrow<TtfEpdFont>();
    if (!f) {
      LOG_ERR("SDFS", "OOM: TtfEpdFont for dictionary @%upt", size);
      return 0;
    }
    addTtfSources(*f);
    f->setTextWeight(ttfTextWeight_);
    // Glyph arenas are PSRAM-backed; a definition page uses far fewer glyphs than a book.
    if (!f->load(size, /*twoBit=*/true, /*glyphCacheBytes=*/256 * 1024, /*maxGlyphs=*/1024)) {
      LOG_ERR("SDFS", "%s failed to load at %upt for the dictionary", familyName, size);
      return 0;
    }
    ttfDictId_ = computeTtfFontId((ttfFamily_ + "\x01dict").c_str(), size);
    renderer.insertFont(ttfDictId_, f->family());
    renderer.registerTtfFont(ttfDictId_, f.get());
    ttfDict_ = std::move(f);
    ttfDictSize_ = size;
    LOG_DBG("SDFS", "Loaded TTF %s at %upt (asked %upt) for the dictionary", familyName, size, pointSize);
    return ttfDictId_;
  }
#endif
  // Already resident (the common case: the wanted size IS the reader's size).
  const int existing = manager_.getFontIdAtSize(familyName, pointSize);
  if (existing != 0) return existing;
  // Only the currently loaded family can gain sizes — loading a second family would
  // unload the reader's (loadFamily unloads first).
  if (manager_.currentFamilyName() != familyName) return 0;

  const auto* family = registry_.familyWithFiles(familyName);
  if (!family) return 0;

  // The dictionary asks in 12/14/16/18 point slots, but a family ships whatever sizes it was
  // converted at — and the reader's size list is built from those same files, so a family
  // converted at e.g. 15/20 is perfectly readable and matches no dictionary slot at all.
  // Requiring an exact file here left every such family rendering definitions at the reader's
  // size (resolveFontId's fallback), silently. Snap to the nearest size the family DOES ship;
  // resolveFontId() serves that same font back for the requested size.
  const SdCardFontFileInfo* file = family->findNearestSize(pointSize);
  if (!file) {
    LOG_DBG("SDFS", "%s ships no regular-style font files", familyName);
    return 0;
  }
  const uint8_t loadSize = file->pointSize;
  // The snapped size can already be resident — a CJK UI fallback size (8/10/12), or the
  // reader's own size when the family ships nothing closer to what was asked for. Free.
  const int snapped = manager_.getFontIdAtSize(familyName, loadSize);
  if (snapped != 0) return snapped;

  // A second .cpfont costs its own resident interval / glyph-metadata tables on top of
  // the reader's (plus kern classes once something prewarms it), and this runs with the
  // reader activity still in memory. Decline rather than starve the render that follows;
  // the caller falls back to the reader-size font.
  constexpr size_t kMinFreeForExtraSize = 28 * 1024;
  const uint32_t freeBefore = ESP.getFreeHeap();
  if (freeBefore < kMinFreeForExtraSize) {
    LOG_DBG("SDFS", "Skipping %upt load of %s: free=%u", loadSize, familyName, (unsigned)freeBefore);
    return 0;
  }

  const int id = manager_.loadFamilyExtraSize(*family, renderer, loadSize);
  if (id == 0) {
    LOG_DBG("SDFS", "%s failed to load at %upt", familyName, loadSize);
    return 0;
  }
  LOG_DBG("SDFS", "Loaded %s at %upt (asked %upt) for the dictionary: free %u -> %u", familyName, loadSize, pointSize,
          (unsigned)freeBefore, (unsigned)ESP.getFreeHeap());
  return id;
}

void SdCardFontSystem::releaseBookSizes(GfxRenderer& renderer) {
#if CROSSPOINT_VECTOR_FONTS
  // The dictionary size is the reader's to keep between lookups (releaseExtraSizes leaves it);
  // it goes with the book.
  releaseTtfDict(renderer);
  if (!ttfBookIds_.empty()) resetBookSizes(renderer);
#else
  (void)renderer;
#endif
}

void SdCardFontSystem::releaseExtraSizes(GfxRenderer& renderer) {
#if CROSSPOINT_VECTOR_FONTS
  releaseTtfCardOther(renderer);
#endif
#if CROSSPOINT_VECTOR_FONTS
  // The TTF dictionary size stays, like the book sizes: it shares the reader face's FreeType
  // face, so it costs an FT_Size and its glyph cache in PSRAM, while dropping it re-rasterizes
  // every definition glyph on the next lookup. releaseBookSizes (reader exit) frees both.
#endif
  const uint32_t freeBefore = ESP.getFreeHeap();
  const int unloaded = manager_.unloadExtraSizes(renderer);
  if (unloaded > 0) {
    LOG_DBG("SDFS", "Released %d extra font size(s): free %u -> %u, largest %u", unloaded, (unsigned)freeBefore,
            (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  }
}

int SdCardFontSystem::loadFamilyForPreview(const char* familyName, uint8_t pointSize, GfxRenderer& renderer) {
  if (!familyName || !*familyName) return 0;
  // Already resident (e.g. it IS the current selection)? Reuse — no SD read.
  const int existing = manager_.getFontId(familyName);
  if (existing != 0) return existing;

  const auto* family = registry_.familyWithFiles(familyName);
  if (!family) {
    LOG_DBG("SDFS", "Preview family not found: %s", familyName);
    return 0;
  }
#if CROSSPOINT_VECTOR_FONTS
  if (family->vector) {
    // The .cpfont manager rejects vector files; drive the TTF face at the preview size instead.
    // ensureLoaded() afterwards swaps the user's selection back in.
    if (family->files.empty()) return 0;
    if (!manager_.currentFamilyName().empty()) {
      manager_.unloadAll(renderer);
      uiFallbacksFamily_.clear();
    }
    loadTtfFace(*family, renderer, /*registryWasDirty=*/false,
                snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), pointSize));
    return ttfFamily_ == family->name ? ttfFontId_ : 0;
  }
  // unloadAll below clears every renderer fallback, the TTF's UI fallbacks included, so drop the
  // TTF whole; ensureLoaded() reloads it cleanly if it is the selection.
  if (!ttfFamily_.empty()) unloadTtf(renderer);
#endif
  manager_.unloadAll(renderer);  // one family resident at a time
  uiFallbacksFamily_.clear();    // unloadAll dropped them; ensureLoaded() puts them back
  if (!manager_.loadFamily(*family, renderer, pointSize)) {
    LOG_ERR("SDFS", "Preview load failed: %s", familyName);
    return 0;
  }
  return manager_.getFontId(familyName);
}

#if CROSSPOINT_VECTOR_FONTS

namespace {
constexpr uint32_t kFontBlockBytes = 1024;  // a CJK outline is a few hundred bytes
constexpr uint32_t kFontBlockWays = 4;
}  // namespace

void SdCardFontSystem::releaseFontBlockCaches() {
  freeink::font::FtFont::LibraryLock lock;
  size_t freed = 0;
  for (auto& s : ttfSources_) {
    freed += static_cast<size_t>(s.blockSets) * kFontBlockWays * kFontBlockBytes;
    s.blockSets = 0;  // prefixRead reads SD directly from here on
    heap_caps_free(s.blocks);
    heap_caps_free(s.blockTag);
    heap_caps_free(s.blockUse);
    s.blocks = nullptr;
    s.blockTag = nullptr;
    s.blockUse = nullptr;
  }
  if (freed) SdDebugLog::log("SDFS", "font block caches released %u KB", (unsigned)(freed / 1024));
}

void SdCardFontSystem::freeTtfSources() {
  releaseFontBlockCaches();
  for (auto& s : ttfSources_) {
    s.hits = s.misses = 0;
    s.bytes.clear();
    freeink::font::PsramVector<uint8_t>().swap(s.bytes);  // actually release
    if (s.file) s.file.close();
    s.streamed = false;
    s.warmPending = false;
    s.size = 0;
    s.present = false;
  }
}

void SdCardFontSystem::releaseTtfCardOther(GfxRenderer& renderer) {
  if (ttfCardOtherId_ == 0) return;
  renderer.unregisterTtfFont(ttfCardOtherId_);
  renderer.removeFont(ttfCardOtherId_);
  ttfCardOther_.reset();
  ttfCardOtherId_ = 0;
  ttfCardOtherSize_ = 0;
}

int SdCardFontSystem::cardOtherFontId(const uint8_t pointSize) const {
  return ttfCardOtherId_ != 0 && ttfCardOtherSize_ == pointSize ? ttfCardOtherId_ : 0;
}

int SdCardFontSystem::ensureCardOtherSize(const char* familyName, const uint8_t pointSize, GfxRenderer& renderer) {
  if (!ttf_ || !familyName || ttfFamily_ != familyName) return 0;
  const uint8_t size =
      snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), pointSize);
  if (size == ttfPointSize_) return ttfFontId_;
  if (ttfDictId_ != 0 && ttfDictSize_ == size) return ttfDictId_;
  if (ttfCardOtherId_ != 0 && ttfCardOtherSize_ == size) return ttfCardOtherId_;
  releaseTtfCardOther(renderer);
  auto f = makeUniqueNoThrow<TtfEpdFont>();
  if (!f) {
    LOG_ERR("SDFS", "OOM: TtfEpdFont for flashcard @%upt", size);
    return 0;
  }
  addTtfSources(*f);
  f->setTextWeight(ttfTextWeight_);
  // A card's translation line needs only a few dozen glyphs.
  if (!f->load(size, /*twoBit=*/true, /*glyphCacheBytes=*/64 * 1024, /*maxGlyphs=*/256)) {
    LOG_ERR("SDFS", "%s failed to load at %upt for flashcards", familyName, size);
    return 0;
  }
  ttfCardOtherId_ = computeTtfFontId((ttfFamily_ + "\x02card").c_str(), size);
  renderer.insertFont(ttfCardOtherId_, f->family());
  renderer.registerTtfFont(ttfCardOtherId_, f.get());
  ttfCardOther_ = std::move(f);
  ttfCardOtherSize_ = size;
  return ttfCardOtherId_;
}

void SdCardFontSystem::releaseTtfDict(GfxRenderer& renderer) {
  if (ttfDictId_ == 0) return;
  renderer.unregisterTtfFont(ttfDictId_);
  renderer.removeFont(ttfDictId_);
  ttfDict_.reset();
  ttfDictId_ = 0;
  ttfDictSize_ = 0;
}

void SdCardFontSystem::resetBookSizes(GfxRenderer& renderer) {
  for (const int id : ttfBookIds_) {
    renderer.unregisterTtfFont(id);
    renderer.removeFont(id);
  }
  ttfBookIds_.clear();
  ttfBook_.clear();
  bookSizeRenderer_ = &renderer;
  // Extra faces are PSRAM-funded; without PSRAM the book keeps one size (the table stays built-in).
  const bool havePsram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > 0;
  if (ttf_ && ttfFontId_ != 0 && havePsram) {
    BookFontSizes::installVector(ttfFontId_, ttfPointSize_, BookFontSizes::Loader{this, &loadBookSizeThunk});
  } else {
    BookFontSizes::clear();
  }
}

static_assert(BookFontSizes::MIN_VECTOR_PT == VECTOR_READER_POINT_SIZES[0] &&
                  BookFontSizes::MAX_VECTOR_PT == VECTOR_READER_POINT_SIZES[std::size(VECTOR_READER_POINT_SIZES) - 1],
              "book sizes span the reader's vector size range");

int SdCardFontSystem::loadBookSizeThunk(void* ctx, const uint8_t pt) {
  return static_cast<SdCardFontSystem*>(ctx)->loadBookSize(pt);
}

int SdCardFontSystem::loadBookSize(const uint8_t pt) {
  if (!ttf_ || !bookSizeRenderer_ || ttfFamily_.empty()) return 0;
  GfxRenderer& renderer = *bookSizeRenderer_;
  // A size shares the reader's FreeType face (FtFont shared faces), so it costs its FT_Size and
  // its glyph arena of up to 256 KB. Keep 1.5 MB free beyond it for the reader face's glyph cache, images and
  // the dictionary; PSRAM fragments as sizes come and go, so the largest block only has to hold
  // one arena with room to spare.
  constexpr size_t kFaceBytes = 320 * 1024;
  constexpr size_t kMinPsramFreeAfter = 1024 * 1024;
  constexpr size_t kMinPsramLargest = 512 * 1024;
  const auto enoughPsram = [] {
    return heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= kFaceBytes + kMinPsramFreeAfter &&
           heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) >= kMinPsramLargest;
  };
  if (!enoughPsram()) {
    // The glyph caches are what fills PSRAM while a chapter lays out; they refill on demand, a
    // missing size would leave the text at the wrong size. Shed the cheap ones first.
    const size_t before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    releaseTtfDict(renderer);
    releaseFontBlockCaches();
    for (auto& f : ttfUi_) f->releaseResidentCaches();
    for (auto& f : ttfBook_) f->releaseResidentCaches();
    if (!enoughPsram()) ttf_->releaseResidentCaches();
    SdDebugLog::log("MEM", "book-size %upt: font caches released psram %u->%u", pt, (unsigned)before,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }
  if (!enoughPsram()) {
    SdDebugLog::log("MEM", "book-size %upt skipped: psram free=%u largest=%u", pt,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    return 0;
  }
  const uint32_t freeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  const uint32_t psramBefore = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  const unsigned long startMs = millis();
  auto f = makeUniqueNoThrow<TtfEpdFont>();
  if (!f) {
    LOG_ERR("SDFS", "OOM: TtfEpdFont for book size %upt", pt);
    return 0;
  }
  addTtfSources(*f);
  f->setTextWeight(ttfTextWeight_);
  // Glyph arenas are PSRAM-backed. Smaller than the reader face's: these sizes carry the book's
  // secondary text (headings, the other language), not the whole page.
  if (!f->load(pt, /*twoBit=*/true, /*glyphCacheBytes=*/256 * 1024, /*maxGlyphs=*/1024)) {
    LOG_ERR("SDFS", "%s failed to load at %upt for the book", ttfFamily_.c_str(), pt);
    return 0;
  }
  f->build(" ");
  const int id = computeTtfFontId((ttfFamily_ + "\x01book").c_str(), pt);
  renderer.insertFont(id, f->family());
  renderer.registerTtfFont(id, f.get());
  ttfBook_.push_back(std::move(f));
  ttfBookIds_.push_back(id);
  SdDebugLog::log("MEM", "book-size %s @%upt id=%d ms=%lu internal %u->%u psram %u->%u", ttfFamily_.c_str(), pt, id,
                  millis() - startMs, (unsigned)freeBefore, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)psramBefore, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  return id;
}

void SdCardFontSystem::unloadTtf(GfxRenderer& renderer) {
  if (ttfFamily_.empty() && ttfFontId_ == 0 && ttfUiIds_.empty()) return;
  releaseTtfDict(renderer);  // borrows ttfSources_
  releaseTtfCardOther(renderer);
  // Book sizes borrow ttfSources_ too; with the reader id cleared first, the table empties.
  const int readerId = ttfFontId_;
  ttfFontId_ = 0;
  resetBookSizes(renderer);
  // UI-size fallbacks first (they borrow ttfSources_).
  for (const int id : ttfUiIds_) {
    renderer.unregisterTtfFont(id);
    renderer.removeFont(id);
  }
  ttfUiIds_.clear();
  ttfUi_.clear();
  renderer.clearFallbackFonts();
  if (readerId != 0) {
    renderer.unregisterTtfFont(readerId);
    renderer.removeFont(readerId);  // drop from the renderer's fontMap
  }
  ttf_.reset();  // frees the FT faces first (they read ttfSources_)
  freeTtfSources();
  ttfFamily_.clear();
  ttfFontId_ = 0;
  ttfPointSize_ = 0;
}

bool SdCardFontSystem::openTtfSource(const uint8_t style, const std::string& path) {
  if (style >= 4) return false;
  // Small fonts are read fully into RAM (fastest, fewest SD reads; PSRAM when
  // present). Large fonts (e.g. multi-MB variable/CJK) STREAM from SD so the
  // whole file never sits in RAM — the handle is kept open for the font's life.
  // PSRAM boards only (this whole path is vector-font gated), so size the
  // resident cap for the 8MB parts: a 4.5MB variable font held resident gets
  // GPOS kerning (streamed faces skip it, and GPOS-only fonts like
  // Merriweather VF lose ALL kerning when streamed) and skips per-glyph SD
  // reads. The heap gate below still falls back to streaming when PSRAM
  // can't fund the buffer.
  static constexpr size_t kResidentMax = 6 * 1024 * 1024;
  // Working headroom that must remain in internal DRAM after a resident load
  // (FreeType face setup, glyph caches, and the rest of the system).
  static constexpr size_t kInternalHeadroom = 96 * 1024;
  HalFile f = Storage.open(path.c_str());
  if (!f) {
    LOG_ERR("SDFS", "Failed to open TTF: %s", path.c_str());
    return false;
  }
  const size_t len = f.size();
  if (len == 0) {
    LOG_ERR("SDFS", "Empty TTF: %s", path.c_str());
    f.close();
    return false;
  }
  TtfSource& s = ttfSources_[style];
  // A resident buffer lands in PSRAM when fiFontMalloc can place it there;
  // otherwise it competes with everything else in internal DRAM. PsramAlloc
  // aborts on OOM, so this gate is load-bearing on no-PSRAM boards (X4/C3):
  // fall back to streaming instead of attempting an allocation that can fail.
  bool resident = len <= kResidentMax;
  if (resident && heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < len) {
    const size_t internalFree = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (internalFree < len + kInternalHeadroom) {
      LOG_DBG("SDFS", "TTF %s (%u KB) too large for DRAM (largest block %u KB), streaming", path.c_str(),
              static_cast<unsigned>(len / 1024), static_cast<unsigned>(internalFree / 1024));
      resident = false;
    }
  }
  if (resident) {
    s.bytes.resize(len);
    const int got = f.read(s.bytes.data(), len);
    f.close();
    if (static_cast<size_t>(got) != len) {
      LOG_ERR("SDFS", "Short read on TTF %s (%d/%u)", path.c_str(), got, static_cast<unsigned>(len));
      s.bytes.clear();
      return false;
    }
    s.streamed = false;
  } else {
    s.file = std::move(f);  // kept open; prefixRead() reads it on demand
    s.streamed = true;
    s.size = static_cast<unsigned long>(len);
    s.style = style;
    if (style == 0) {
      warmStreamedSource(s, /*withBlockCache=*/true);
    } else {
      s.warmPending = true;
    }
    LOG_DBG("SDFS", "Streaming TTF %s (%u KB) from SD", path.c_str(), static_cast<unsigned>(len / 1024));
  }
  s.size = static_cast<unsigned long>(len);
  s.present = true;
  return true;
}

void SdCardFontSystem::warmStreamedSource(TtfSource& s, const bool withBlockCache) {
  s.warmPending = false;
  const size_t len = static_cast<size_t>(s.size);
  // Cache the font's lookup/metric prefix (cmap, loca, hmtx before glyf) in PSRAM so each glyph
  // fault needs one SD read. The sfnt table directory gives the prefix size (capped at 1 MB);
  // gated per source so a small-PSRAM board takes what fits.
  static constexpr size_t kStreamPrefix = 1024 * 1024;
  const size_t prefix = computeTtfPrefixBytes(s.file, len, kStreamPrefix);
  if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > prefix + 256 * 1024) {
    s.bytes.resize(prefix);
    if (s.file.seek(0) && static_cast<size_t>(s.file.read(s.bytes.data(), prefix)) == prefix) {
      LOG_DBG("SDFS", "Cached %u KB TTF prefix in PSRAM", static_cast<unsigned>(prefix / 1024));
    } else {
      s.bytes.clear();  // fall back to pure streaming
    }
  }
  // Block cache for the rest: 1 MB for the regular file (the one every size reads), 256 KB for
  // the others, only while PSRAM keeps 3 MB free beyond it for the glyph arenas, book sizes and
  // images that grow later. releaseFontBlockCaches() gives it back when PSRAM runs short. A
  // source warmed after the book opened takes none: the first-page caches are released by then.
  const size_t cacheBytes = s.style == 0 ? 1024 * 1024 : 256 * 1024;
  const uint32_t sets = static_cast<uint32_t>(cacheBytes / kFontBlockBytes / kFontBlockWays);
  if (withBlockCache && len > prefix && heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > cacheBytes + 3 * 1024 * 1024 &&
      heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > cacheBytes) {
    const size_t slots = static_cast<size_t>(sets) * kFontBlockWays;
    s.blocks = static_cast<uint8_t*>(heap_caps_malloc(slots * kFontBlockBytes, MALLOC_CAP_SPIRAM));
    s.blockTag = static_cast<uint32_t*>(heap_caps_calloc(slots, sizeof(uint32_t), MALLOC_CAP_SPIRAM));
    s.blockUse = static_cast<uint32_t*>(heap_caps_calloc(slots, sizeof(uint32_t), MALLOC_CAP_SPIRAM));
    if (s.blocks && s.blockTag && s.blockUse) {
      s.blockSets = sets;
    } else {
      heap_caps_free(s.blocks);
      heap_caps_free(s.blockTag);
      heap_caps_free(s.blockUse);
      s.blocks = nullptr;
      s.blockTag = s.blockUse = nullptr;
    }
  }
  SdDebugLog::log("SDFS", "TTF style=%u %u KB: prefix=%u KB block cache=%u KB psram free=%u%s", s.style,
                  static_cast<unsigned>(len / 1024), static_cast<unsigned>(s.bytes.size() / 1024),
                  static_cast<unsigned>(s.blockSets * kFontBlockWays * kFontBlockBytes / 1024),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), withBlockCache ? "" : " lazy");
}

// Streamed-source read: serve from the PSRAM prefix cache when the range is
// there, hit SD only for the tail (glyf outlines). A read straddling the
// boundary splits across both.
unsigned long SdCardFontSystem::prefixRead(void* ctx, const unsigned long offset, unsigned char* buffer,
                                           const unsigned long count) {
  auto* s = static_cast<TtfSource*>(ctx);
  if (s->warmPending) warmStreamedSource(*s, /*withBlockCache=*/false);
  const unsigned long cached = s->bytes.size();
  if (offset < cached) {
    const unsigned long fromCache = (offset + count <= cached) ? count : cached - offset;
    if (count == 0) return 0;  // seek probe
    memcpy(buffer, s->bytes.data() + offset, fromCache);
    if (fromCache == count) return count;
    if (LayoutProfile::active) ++LayoutProfile::totals.sdReads;
    LayoutProfile::Scope profScope(LayoutProfile::totals.sdReadUs);
    return fromCache +
           SdCardFontRegistry::halFileRead(&s->file, offset + fromCache, buffer + fromCache, count - fromCache);
  }
  if (count == 0) return SdCardFontRegistry::halFileRead(&s->file, offset, buffer, count);
  if (s->blockSets != 0 && count <= 16 * kFontBlockBytes) return blockRead(*s, offset, buffer, count);
  if (LayoutProfile::active) ++LayoutProfile::totals.sdReads;
  LayoutProfile::Scope profScope(LayoutProfile::totals.sdReadUs);
  return SdCardFontRegistry::halFileRead(&s->file, offset, buffer, count);
}

unsigned long SdCardFontSystem::blockRead(TtfSource& s, const unsigned long offset, unsigned char* buffer,
                                          const unsigned long count) {
  unsigned long done = 0;
  while (done < count) {
    const unsigned long pos = offset + done;
    if (pos >= s.size) break;
    const uint32_t block = static_cast<uint32_t>(pos / kFontBlockBytes);
    const uint32_t set = block % s.blockSets;
    uint32_t* tags = s.blockTag + set * kFontBlockWays;
    uint32_t* uses = s.blockUse + set * kFontBlockWays;
    int way = -1;
    for (uint32_t w = 0; w < kFontBlockWays; ++w) {
      if (tags[w] == block + 1) {
        way = static_cast<int>(w);
        break;
      }
    }
    uint8_t* data;
    if (way >= 0) {
      ++s.hits;
      data = s.blocks + (static_cast<size_t>(set) * kFontBlockWays + way) * kFontBlockBytes;
    } else {
      // Least recently used way (an empty one has use 0, so it goes first).
      way = 0;
      for (uint32_t w = 1; w < kFontBlockWays; ++w) {
        if (uses[w] < uses[way]) way = static_cast<int>(w);
      }
      data = s.blocks + (static_cast<size_t>(set) * kFontBlockWays + way) * kFontBlockBytes;
      const unsigned long start = static_cast<unsigned long>(block) * kFontBlockBytes;
      const unsigned long want = std::min<unsigned long>(kFontBlockBytes, s.size - start);
      unsigned long got;
      {
        ++s.misses;
        if (LayoutProfile::active) ++LayoutProfile::totals.sdReads;
        LayoutProfile::Scope profScope(LayoutProfile::totals.sdReadUs);
        got = SdCardFontRegistry::halFileRead(&s.file, start, data, want);
      }
      if (got != want) {
        tags[way] = 0;  // a short read is not cached; hand back what arrived
        const unsigned long inBlock = pos - start;
        const unsigned long avail = got > inBlock ? got - inBlock : 0;
        const unsigned long n = std::min(avail, count - done);
        memcpy(buffer + done, data + inBlock, n);
        return done + n;
      }
      tags[way] = block + 1;
    }
    uses[way] = ++s.useClock;
    const unsigned long inBlock = pos - static_cast<unsigned long>(block) * kFontBlockBytes;
    const unsigned long n = std::min<unsigned long>(kFontBlockBytes - inBlock, count - done);
    memcpy(buffer + done, data + inBlock, n);
    done += n;
  }
  return done;
}

void SdCardFontSystem::addTtfSources(TtfEpdFont& font) {
  for (uint8_t st = 0; st < 4; ++st) {
    TtfSource& s = ttfSources_[st];
    if (!s.present) continue;
    if (s.streamed) {
      font.addStreamSource(st, &SdCardFontSystem::prefixRead, &s, s.size);
    } else {
      font.addResidentSource(st, s.bytes.data(), static_cast<uint32_t>(s.bytes.size()));
    }
  }
}

void SdCardFontSystem::setupTtfUiFallbacks(GfxRenderer& renderer) {
  if (ttfFamily_.empty()) return;
  // Small caches: UI strings (titles/rows) are short. Each UI family is 4-style
  // but LAZY, so only the regular face is ever built for UI text — the bold/
  // italic faces cost nothing. All faces share the reader's sources (streamed
  // handles or resident bytes), so no extra copy of any font file.
  // Each fallback instance carries its own FreeType face and lazy glyph
  // arena. Without PSRAM those compete with the reader's section build for
  // internal DRAM, and the build must win: below this floor, skip the
  // fallback (built-in bitmap UI fonts keep covering Latin UI text).
  static constexpr size_t kUiFallbackMinInternalHeap = 160 * 1024;
  for (const auto& ui : kUiFontSizes) {
    if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) == 0) {
      const size_t internalFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      if (internalFree < kUiFallbackMinInternalHeap) {
        LOG_DBG("SDFS", "Skipping TTF UI fallback @%upt (%u KB internal free)", ui.pointSize,
                static_cast<unsigned>(internalFree / 1024));
        continue;
      }
    }
    auto f = makeUniqueNoThrow<TtfEpdFont>();
    if (!f) {
      LOG_ERR("SDFS", "OOM: TtfEpdFont for UI fallback @%upt", ui.pointSize);
      continue;  // built-in bitmap UI fonts keep covering this size
    }
    addTtfSources(*f);
    const bool ok = f->load(ui.pointSize, /*twoBit=*/true, /*glyphCacheBytes=*/16 * 1024, /*maxGlyphs=*/384);
    if (!ok) continue;
    LOG_DBG("SDFS", "TTF UI fallback @%upt loaded (heap free %u)", ui.pointSize, (unsigned)ESP.getFreeHeap());
    // Distinct id from the reader-size font: a UI size can equal the reader size
    // (e.g. both 12pt), which would collide on computeTtfFontId and be dropped
    // as a duplicate. Salt the UI family name to separate the id spaces.
    const int id = computeTtfFontId((ttfFamily_ + "\x01ui").c_str(), ui.pointSize);
    renderer.insertFont(id, f->family());
    renderer.registerTtfFont(id, f.get());
    renderer.setFallbackFont(ui.fontId, id);
    ttfUiIds_.push_back(id);
    ttfUi_.push_back(std::move(f));
  }
}

void SdCardFontSystem::loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                     const bool registryWasDirty) {
  // Keep sizes inherited from other families within the selectable vector range.
  snapFontPointSizeTo(
      snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES), SETTINGS.fontPointSize));
  // The effective size, so a per-book override's size applies to a vector family too.
  loadTtfFace(family, renderer, registryWasDirty,
              snapToNearestPointSize(VECTOR_READER_POINT_SIZES, std::size(VECTOR_READER_POINT_SIZES),
                                     SETTINGS.getReaderFontSize()));
}

void SdCardFontSystem::loadTtfFace(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                   const bool registryWasDirty, const uint8_t size) {
  // Already loaded, same family + size + weight, and disk unchanged → nothing to do.
  const int8_t weight = SETTINGS.getReaderTextWeight();
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name && ttfPointSize_ == size && ttfTextWeight_ == weight) {
    return;
  }

  // Reader-face glyph-cache budget (used by both the resize fast path and the
  // full load below): the default 32 KB holds ~90 CJK glyphs, but a CJK page
  // uses 300+, so the cache flush-cycles mid-page and every page turn
  // re-rasterizes the whole page through streamed SD reads (multi-second
  // turns). The arenas are PSRAM-backed (FontPsram); 1 MB / 4096 glyphs holds
  // a whole Japanese novel's working set (~3000 unique kanji+kana at ~350 B
  // each), so the flush-everything ceiling is never hit and warm page turns
  // are pure cache hits. Without PSRAM keep the internal-DRAM-safe default.
  const bool havePsram = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > 0;
  const size_t cacheBytes = havePsram ? 1024 * 1024 : 32 * 1024;
  const uint16_t maxGlyphs = havePsram ? 4096 : 768;

  // Same family, only the reader size or weight changed (settings preview): the open
  // style sources and the size-independent UI fallbacks don't need rebuilding — just
  // re-drive the reader face, reusing the already-open files instead of reopening all
  // four and rebuilding every UI fallback.
  if (!registryWasDirty && ttf_ && ttfFamily_ == family.name) {
    // The dictionary face reloads at the new weight on its next ensureFontSize().
    if (ttfTextWeight_ != weight) releaseTtfDict(renderer);
    renderer.unregisterTtfFont(ttfFontId_);
    renderer.removeFont(ttfFontId_);
    ttf_->setTextWeight(weight);
    if (ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs)) {
      ttf_->build(" ");
      ttfFontId_ = computeTtfFontId(family.name.c_str(), size);
      renderer.insertFont(ttfFontId_, ttf_->family());
      renderer.registerTtfFont(ttfFontId_, ttf_.get());
      ttfPointSize_ = size;
      ttfTextWeight_ = weight;
      resetBookSizes(renderer);  // sized against the old reader size and weight
      return;
    }
    // Resize failed: fall through to a clean full reload.
  }

  unloadTtf(renderer);

  if (family.files.empty()) {
    // Callers pass a familyWithFiles() listing, which is never empty; keep the selection.
    LOG_ERR("SDFS", "Vector family %s has no file", family.name.c_str());
    return;
  }

  // Open each style source the family ships (0=regular, 1=bold, 2=italic,
  // 3=bold-italic). A single-file family (loose .ttf, or a folder with one file)
  // supplies only regular; TtfEpdFont then derives bold/italic from the wght axis
  // or an oblique shear. Extra files upgrade those styles to the real designs.
  // feat's registry stores a catalogue (family name + root) and a LEAF FILENAME per file,
  // never a per-file std::string path -- that per-file string was the 09-17 heap tax. Build
  // the path here instead.
  char pathBuf[256];
  for (const auto& file : family.files) {
    const uint8_t role = file.style < 4 ? file.style : 0;
    if (ttfSources_[role].present) continue;  // registry already deduped by role
    SdCardFontRegistry::buildPath(family, file, pathBuf, sizeof(pathBuf));
    openTtfSource(role, pathBuf);
  }
  if (!ttfSources_[0].present) {
    // Possibly a transient SD read failure: keep the user's selection so the
    // next ensureLoaded() retries; this session falls back to the built-in.
    LOG_ERR("SDFS", "Vector family %s: regular file failed to open (keeping selection)", family.name.c_str());
    freeTtfSources();
    return;
  }

  ttf_ = makeUniqueNoThrow<TtfEpdFont>();
  if (!ttf_) {
    // Transient OOM: keep the user's selection (unlike a parse failure) so the
    // next ensureLoaded() can retry once heap pressure passes.
    LOG_ERR("SDFS", "OOM: TtfEpdFont for %s", family.name.c_str());
    freeTtfSources();
    return;
  }
  addTtfSources(*ttf_);
  ttf_->setTextWeight(weight);
  const bool ok = ttf_->load(size, /*twoBit=*/true, cacheBytes, maxGlyphs);
  if (!ok) {
    // init failure is ambiguous (corrupt font vs. transient OOM inside
    // FreeType): keep the selection and retry next ensureLoaded() rather than
    // silently reverting the user to the built-in font. A genuinely broken
    // font costs one failed load per reader entry, visible in the log.
    LOG_ERR("SDFS", "FreeInkFont could not parse %s (keeping selection)", family.name.c_str());
    ttf_.reset();
    freeTtfSources();
    return;
  }
  // Seed the regular face's glyph cache; other styles + glyphs fault on demand.
  ttf_->build(" ");

  ttfFontId_ = computeTtfFontId(family.name.c_str(), size);
  renderer.insertFont(ttfFontId_, ttf_->family());
  renderer.registerTtfFont(ttfFontId_, ttf_.get());
  ttfFamily_ = family.name;
  ttfPointSize_ = size;
  ttfTextWeight_ = weight;
  resetBookSizes(renderer);
  LOG_DBG("SDFS", "Reader TTF face loaded (heap free %u, max block %u)", (unsigned)ESP.getFreeHeap(),
          (unsigned)ESP.getMaxAllocHeap());
  setupTtfUiFallbacks(renderer);  // CJK/script UI fallback at the built-in UI sizes
  LOG_DBG("SDFS", "Loaded TTF font: %s @ %upt (id %d)", family.name.c_str(), size, ttfFontId_);
}

#endif  // CROSSPOINT_VECTOR_FONTS

void SdCardFontSystem::logFontMemory(const char* tag) const {
  size_t reader = 0, dict = 0, ui = 0, book = 0, src = 0;
  int live = 0;
#if CROSSPOINT_VECTOR_FONTS
  if (ttf_) {
    reader = ttf_->cacheBytes();
    live += ttf_->liveFaces();
  }
  if (ttfDict_) {
    dict = ttfDict_->cacheBytes();
    live += ttfDict_->liveFaces();
  }
  for (const auto& f : ttfUi_) {
    ui += f->cacheBytes();
    live += f->liveFaces();
  }
  for (const auto& f : ttfBook_) {
    book += f->cacheBytes();
    live += f->liveFaces();
  }
  uint32_t hits = 0, misses = 0, blockKb = 0;
  for (const auto& s : ttfSources_) {
    src += s.bytes.capacity();
    hits += s.hits;
    misses += s.misses;
    blockKb += s.blockSets * kFontBlockWays * kFontBlockBytes / 1024;
  }
  SdDebugLog::log("MEM",
                  "fonts %s: psram free=%u largest=%u internal free=%u largest=%u | KB reader=%u dict=%u(%upt) "
                  "ui=%u(x%u) book=%u(x%u) src=%u liveFtFaces=%d blocks=%uKB hit=%u miss=%u",
                  tag, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)(reader / 1024),
                  (unsigned)(dict / 1024), (unsigned)ttfDictSize_, (unsigned)(ui / 1024), (unsigned)ttfUi_.size(),
                  (unsigned)(book / 1024), (unsigned)ttfBook_.size(), (unsigned)(src / 1024), live, (unsigned)blockKb,
                  (unsigned)hits, (unsigned)misses);
#else
  (void)reader, (void)dict, (void)ui, (void)book, (void)src, (void)live;
  SdDebugLog::log("MEM", "fonts %s: internal free=%u largest=%u", tag,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
#endif
}

#if !CROSSPOINT_VECTOR_FONTS
void SdCardFontSystem::releaseFontBlockCaches() {}
// Pre-rasterized .cpfont families: a third resident size is the heap risk the C3 boards avoid.
int SdCardFontSystem::ensureCardOtherSize(const char*, uint8_t, GfxRenderer&) { return 0; }
int SdCardFontSystem::cardOtherFontId(uint8_t) const { return 0; }
#endif
