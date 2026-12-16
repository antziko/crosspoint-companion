#include "SdCardFontManager.h"

#include <EpdFontFamily.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <SdCardFontRegistry.h>

SdCardFontManager::~SdCardFontManager() {
  for (auto& lf : loaded_) {
    delete lf.font;
  }
}

// FNV-1a continuation: seeds with contentHash, then hashes family name + point size.
// Produces a deterministic ID that is stable across load/unload cycles and reboots,
// and changes when font content changes (different header/TOC = different contentHash).
int SdCardFontManager::computeFontId(uint32_t contentHash, const char* familyName, uint8_t pointSize) {
  static constexpr uint32_t FNV_PRIME = 16777619u;
  uint32_t hash = contentHash;
  while (*familyName) {
    hash ^= static_cast<uint8_t>(*familyName++);
    hash *= FNV_PRIME;
  }
  hash ^= pointSize;
  hash *= FNV_PRIME;
  int id = static_cast<int>(hash);
  return id != 0 ? id : 1;  // 0 is reserved as "not found" sentinel
}

int SdCardFontManager::loadFile(const SdCardFontFamilyInfo& family, const SdCardFontFileInfo& file,
                                GfxRenderer& renderer) {
  char path[192];
  SdCardFontRegistry::buildPath(family, file, path, sizeof(path));
  const char* familyName = family.name.c_str();

  auto* font = new (std::nothrow) SdCardFont();
  if (!font) {
    LOG_ERR("SDMGR", "Failed to allocate SdCardFont for %s", path);
    return 0;
  }

  if (!font->load(path)) {
    LOG_ERR("SDMGR", "Failed to load %s", path);
    delete font;
    return 0;
  }

  int fontId = computeFontId(font->contentHash(), familyName, file.pointSize);
  // Guard against collision with built-in font IDs (astronomically unlikely
  // with FNV-1a hashes, but provides a safety net)
  if (renderer.getFontMap().count(fontId) != 0) {
    LOG_ERR("SDMGR", "Font ID %d collides with existing font, skipping %s", fontId, path);
    delete font;
    return 0;
  }
  renderer.registerSdCardFont(fontId, font);
  loaded_.push_back({font, fontId, file.pointSize});

  LOG_DBG("SDMGR", "Loaded %s size=%u id=%d styles=%u", path, file.pointSize, fontId, font->styleCount());

  EpdFontFamily fontFamily(file.pointSize, font->getEpdFont(0), font->getEpdFont(1), font->getEpdFont(2),
                           font->getEpdFont(3));
  renderer.insertFont(fontId, fontFamily);
  return fontId;
}

bool SdCardFontManager::loadFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, uint8_t pointSize) {
  // Unload any previously loaded family first
  if (!loadedFamilyName_.empty()) {
    unloadAll(renderer);
  }

  const SdCardFontFileInfo* selected = family.findNearestSize(pointSize);
  if (!selected) {
    LOG_ERR("SDMGR", "Family %s has no files to load", family.name.c_str());
    return false;
  }

  if (loadFile(family, *selected, renderer) == 0) {
    return false;
  }

  loadedFamilyName_ = family.name;
  loadedPointSize_ = selected->pointSize;
  return true;
}

int SdCardFontManager::loadFamilyExtraSize(const SdCardFontFamilyInfo& family, GfxRenderer& renderer,
                                           uint8_t pointSize) {
  const SdCardFontFileInfo* file = family.findFile(pointSize);
  if (!file) return 0;  // family has no .cpfont at this exact size

  // Reuse an already-loaded font of the same size (e.g. when a reader size
  // happens to match a UI size) instead of double-loading the file.
  for (const auto& lf : loaded_) {
    if (lf.size == pointSize) return lf.fontId;
  }

  return loadFile(family, *file, renderer);
}

int SdCardFontManager::unloadExtraSizes(GfxRenderer& renderer, const int* keep, const int keepCount) {
  int unloaded = 0;
  // Back to front so the erase can't shift an index we still have to visit; stop above 0, the
  // reader-size font.
  for (size_t i = loaded_.size(); i-- > 1;) {
    // Keep the sizes the UI depends on. setupUiFallbacks() loads CJK UI sizes through the very
    // same loadFamilyExtraSize() path, so an indiscriminate sweep here would strip the home and
    // settings screens of their CJK glyphs for the rest of the session.
    if (renderer.isFallbackTarget(loaded_[i].fontId)) continue;
    bool kept = false;
    for (int k = 0; k < keepCount && !kept; ++k) kept = keep[k] == loaded_[i].fontId;
    if (kept) continue;
    renderer.removeFont(loaded_[i].fontId);
    delete loaded_[i].font;
    loaded_.erase(loaded_.begin() + static_cast<long>(i));
    unloaded++;
  }
  if (unloaded > 0) {
    LOG_DBG("SDMGR", "Unloaded %d extra size(s), %u still resident", unloaded, (unsigned)loaded_.size());
  }
  return unloaded;
}

bool SdCardFontManager::unloadExtraSize(GfxRenderer& renderer, const int fontId) {
  for (size_t i = loaded_.size(); i-- > 1;) {
    if (loaded_[i].fontId != fontId) continue;
    if (renderer.isFallbackTarget(fontId)) return false;
    renderer.removeFont(fontId);
    delete loaded_[i].font;
    loaded_.erase(loaded_.begin() + static_cast<long>(i));
    return true;
  }
  return false;
}

void SdCardFontManager::unloadAll(GfxRenderer& renderer) {
  // Drop UI CJK fallbacks before the SD fonts they point at are freed.
  renderer.clearFallbackFonts();
  renderer.clearSdCardFonts();
  for (auto& lf : loaded_) {
    renderer.removeFont(lf.fontId);
    delete lf.font;
  }
  loaded_.clear();
  loadedFamilyName_.clear();
  loadedPointSize_ = 0;
}

int SdCardFontManager::getFontId(const std::string& familyName) const {
  if (familyName != loadedFamilyName_ || loaded_.empty()) return 0;
  return loaded_.front().fontId;
}

int SdCardFontManager::getFontIdAtSize(const std::string& familyName, const uint8_t pointSize) const {
  if (familyName != loadedFamilyName_) return 0;
  for (const auto& lf : loaded_) {
    if (lf.size == pointSize) return lf.fontId;
  }
  return 0;
}

int SdCardFontManager::getFontIdNearestSize(const std::string& familyName, const uint8_t pointSize) const {
  if (familyName != loadedFamilyName_) return 0;
  const LoadedFont* best = nullptr;
  uint8_t bestDelta = 255;
  for (const auto& lf : loaded_) {
    const uint8_t delta = lf.size > pointSize ? lf.size - pointSize : pointSize - lf.size;
    // Ties resolve to the smaller size, matching SdCardFontFamilyInfo::findNearestSize().
    if (!best || delta < bestDelta || (delta == bestDelta && lf.size < best->size)) {
      best = &lf;
      bestDelta = delta;
    }
  }
  return best ? best->fontId : 0;
}
