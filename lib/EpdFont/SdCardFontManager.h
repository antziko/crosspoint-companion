#pragma once

#include <cstdint>
#include <string>
#include <vector>

class GfxRenderer;
class SdCardFont;
struct SdCardFontFamilyInfo;
struct SdCardFontFileInfo;

class SdCardFontManager {
 public:
  SdCardFontManager() = default;
  ~SdCardFontManager();
  SdCardFontManager(const SdCardFontManager&) = delete;
  SdCardFontManager& operator=(const SdCardFontManager&) = delete;

  // Load the family's .cpfont at `pointSize`, or the nearest size it ships if
  // that exact size is not installed. Only one .cpfont file is loaded; other
  // sizes remain on disk. This keeps resident interval + kern/ligature tables to
  // one size's worth of memory. Returns true on success.
  bool loadFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize);

  // Additively load the .cpfont of `family` at the exact physical `pointSize`
  // (used for size-matched CJK UI fallback alongside the reader-size font).
  // Does not unload anything. If a font of that size is already loaded its id
  // is reused. Returns the font id, or 0 if the family has no file at that size
  // or loading failed.
  int loadFamilyExtraSize(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize);

  // Unload everything, unregister from renderer.
  void unloadAll(GfxRenderer& renderer);

  // Unload additively-loaded sizes (see loadFamilyExtraSize), freeing each SdCardFont and
  // everything that hangs off it — per-style interval / glyph-metadata / kern-class tables and the
  // persistent advance table. Those are session-lifetime allocations sitting in the middle of the
  // reader's arena, so a dictionary-only size left resident permanently costs contiguous heap.
  // Keeps the reader-size font at index 0 (getFontId() depends on it) and any size currently
  // registered as a UI fallback target (setupUiFallbacks loads CJK UI sizes through the same
  // path), and the ids in `keep` (a book's own sizes). Returns the count unloaded.
  int unloadExtraSizes(GfxRenderer& renderer, const int* keep = nullptr, int keepCount = 0);

  // Unload one additively-loaded size by font id. The reader-size font and UI fallback targets
  // stay. True when it was unloaded.
  bool unloadExtraSize(GfxRenderer& renderer, int fontId);

  // Look up the font ID for the loaded family. Returns 0 if nothing loaded
  // or familyName doesn't match.
  int getFontId(const std::string& familyName) const;

  // Look up the font ID of the loaded family at one EXACT point size (the reader size
  // or any additively-loaded extra size). Returns 0 if that size is not resident.
  int getFontIdAtSize(const std::string& familyName, uint8_t pointSize) const;

  // Look up the font ID of the loaded family at the resident size CLOSEST to `pointSize`
  // (ties resolve to the smaller size, matching SdCardFontFamilyInfo::findNearestSize).
  // An exact match wins by construction (delta 0), and with only the reader-size font
  // resident this returns exactly that — same answer getFontId() gives. Returns 0 only
  // when nothing of that family is loaded.
  int getFontIdNearestSize(const std::string& familyName, uint8_t pointSize) const;

  // Get name of currently loaded family (empty if none).
  const std::string& currentFamilyName() const { return loadedFamilyName_; };

  // Point size that was actually loaded.
  // 0 if nothing loaded.
  uint8_t currentPointSize() const { return loadedPointSize_; };

 private:
  struct LoadedFont {
    SdCardFont* font;  // heap-allocated, owned
    int fontId;
    uint8_t size;
  };
  static int computeFontId(uint32_t contentHash, const char* familyName, uint8_t pointSize);

  // Load+register a single .cpfont file and append it to loaded_.
  // Returns the font id, or 0 on failure (allocation, read, or id collision).
  // Takes the family as well as the file: the path is rebuilt from
  // (root, family name, filename) rather than stored per file.
  int loadFile(const SdCardFontFamilyInfo& family, const SdCardFontFileInfo& file, GfxRenderer& renderer);

  std::string loadedFamilyName_;
  uint8_t loadedPointSize_ = 0;
  std::vector<LoadedFont> loaded_;
};
