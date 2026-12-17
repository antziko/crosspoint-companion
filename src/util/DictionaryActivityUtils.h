#pragma once
#include <I18n.h>
#include <SdDebugLog.h>

#include <cstdint>
#include <string>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "activities/Activity.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"

namespace DictUtils {

// Human-readable name for a dictionary base path. Paths are <root>/<folder>/<stem>
// (e.g. /.dictionaries/dict-en-en/dict-data) and <folder> is what the user recognises,
// so pull that component out. Falls back to the whole path when it has no folder
// component, and to the "None" label when empty.
inline std::string dictDisplayName(const std::string& basePath) {
  if (basePath.empty()) return tr(STR_DICT_NONE);
  const size_t lastSlash = basePath.rfind('/');
  if (lastSlash == std::string::npos || lastSlash == 0) return basePath;
  const size_t prevSlash = basePath.rfind('/', lastSlash - 1);
  if (prevSlash == std::string::npos) return basePath.substr(0, lastSlash);
  return basePath.substr(prevSlash + 1, lastSlash - prevSlash - 1);
}

// "Same as book" resolves the definition font to the reader's FAMILY at the DICTIONARY's
// size, so an SD family has to be resident at that size before getDefinitionFontId() can
// return it — otherwise the resolver falls back to the nearest resident size, which is the
// reader's, and the text renders at the book's size. Every screen that draws
// definition-font text has to do this for itself: DictionaryDefinitionActivity::onEnter()
// does, and so must the flashcard faces (FlashcardCardFace::render also resolves through
// getDefinitionFontId()).
//
// Cheap to call repeatedly: a no-op once the size is resident. Must be re-called on
// onResume(), because a sub-activity's releaseDefinitionFont() drops the size again.
inline void ensureDefinitionFontResident(GfxRenderer& renderer) {
  if (SETTINGS.dictionaryFontFamily != CrossPointSettings::DICT_FONT_MATCH_READER) return;
  sdFontSystem.ensureFontSize(SETTINGS.getReaderSdFontFamilyName(), SETTINGS.getDefinitionPointSize(), renderer);
}

// The flashcard screens' twin of the above: the book's SD family (cards always use the book's
// font) at the Cards font size. No-op for a built-in reader font, which has every size in flash.
inline void ensureCardFontResident(GfxRenderer& renderer) {
  if (SETTINGS.getReaderSdFontFamilyName()[0] == '\0') return;
  sdFontSystem.ensureFontSize(SETTINGS.getReaderSdFontFamilyName(), SETTINGS.getCardPointSize(), renderer);
  // A fixed Other Font Size (X4 Pro TTF only; 0 elsewhere and the card falls back to its size).
  const uint8_t otherPt = SETTINGS.effectiveCardOtherFontPointSize();
  if (otherPt >= CrossPointSettings::DICT_FONT_POINT_MIN) {
    sdFontSystem.ensureCardOtherSize(SETTINGS.getReaderSdFontFamilyName(), otherPt, renderer);
  }
}

// Before a card's definition opens over a flashcard screen. On the boards without PSRAM an
// extra .cpfont size is a heap block of its own, so the card size is dropped before the
// definition takes the dictionary size: never both at once. The flashcard screen's onResume()
// takes it back. With PSRAM a TTF size is a few KB and both stay.
inline void releaseCardFontForDefinition(GfxRenderer& renderer) {
#ifndef BOARD_HAS_PSRAM
  if (SETTINGS.getCardPointSize() == SETTINGS.getDefinitionPointSize()) return;
  RenderLock lock;  // the render task may still be drawing the card face with it
  sdFontSystem.releaseExtraSizes(renderer);
#else
  (void)renderer;
#endif
}

// Undo of the above, for onExit(). An extra .cpfont holds session-lifetime per-style tables
// mid-heap, and these activities run with the reader still allocated below them — see
// SdCardFontSystem::releaseExtraSizes(), which keeps the reader-size font and the CJK UI
// fallback sizes, so this cannot strip whatever screen is resumed underneath.
inline void releaseDefinitionFont(GfxRenderer& renderer) { sdFontSystem.releaseExtraSizes(renderer); }

// Stable identity of the dictionary a lookup would currently resolve through, for recording on
// a flashcard. Reads activeDictPath(), so a session override (the long-press dictionary switch)
// is captured rather than only the configured selection. 0 when no dictionary is set.
//
// The path is <root>/<folder>/<stem>; only <folder> is hashed, because that is the component
// the user copies between devices — see DictionaryRegistry::nameHash.
// Hash the <folder> component of a dictionary base path. Split out of activeDictHash so a
// caller that has ALREADY resolved the active path (render(), which draws its name in the
// footer) can hash that string instead of resolving and allocating a second one.
inline uint32_t dictHashOfPath(const std::string& basePath) {
  if (basePath.empty()) return 0;
  const size_t lastSlash = basePath.rfind('/');
  if (lastSlash == std::string::npos || lastSlash == 0) return 0;
  const size_t prevSlash = basePath.rfind('/', lastSlash - 1);
  if (prevSlash == std::string::npos) return 0;
  return DictionaryRegistry::nameHash(basePath.substr(prevSlash + 1, lastSlash - prevSlash - 1).c_str());
}

inline uint32_t activeDictHash(const char* cachePath) { return dictHashOfPath(Dictionary::activeDictPath(cachePath)); }

// Point subsequent lookups at the dictionary a flashcard was saved from. Returns false — falling
// back to the configured dictionary — when the card records none, or when the recorded one is not
// installed here (deleted, renamed, or the card came from a device with a different set). That
// fallback is deliberate and silent: showing the definition from some other dictionary is a far
// better outcome than refusing to show one.
//
// The failure paths CLEAR the override rather than leaving it alone. These screens call this once
// per card, so "leave it" would mean an unassociated card inherits whatever the previously viewed
// card set, and the definition you get for a legacy card would depend on review order. Clearing
// is also what the host's SessionOverrideScope does on exit, so the two agree.
//
// THREADING: setSessionDictPath is UI-task-only and must not race a running lookup
// (Dictionary.h:94-99) — call this immediately before startLookup(), never from render().
// Callers must own a Dictionary::SessionOverrideScope so the override cannot outlive the screen.
inline bool applyCardDict(uint32_t dictHash) {
  const int idx = dictHash != 0 ? dictionaryRegistry.indexOfHash(dictHash) : -1;
  if (idx < 0) {
    // To SD as well, for the same reason the fallback sweep logs there: "this card opened in
    // the wrong dictionary" is only diagnosable from a device session, and the two causes --
    // a card recording nothing, and one whose dictionary is not installed here -- are
    // indistinguishable on screen.
    SdDebugLog::log("DICT", "card dict apply: hash=%lu -> none", static_cast<unsigned long>(dictHash));
    Dictionary::setSessionDictPath("");
    return false;
  }
  SdDebugLog::log("DICT", "card dict apply: hash=%lu -> %s", static_cast<unsigned long>(dictHash),
                  dictionaryRegistry.getEntries()[idx].name.c_str());
  // basePath, not name: despite its parameter being called folderPath, setSessionDictPath stores
  // exactly what activeDictPath() returns, and that is consumed as a base path (Dictionary.cpp:669
  // feeds it to buildPath). The existing long-press switch passes basePath for the same reason
  // (DictionaryDefinitionActivity.cpp:1084).
  Dictionary::setSessionDictPath(dictionaryRegistry.getEntries()[idx].basePath.c_str());
  return true;
}

// Put a saved session override back with the lifetime it had. The counterpart of applyCardDict
// for any screen that SAVES the override on entry instead of clearing it on exit: restoring a
// fallback promotion through setSessionDictPath would promote a transient choice into an
// explicit one that outlives the entry it answered (Dictionary.h:105-124).
//
// Same threading rule as setSessionDictPath — UI task only, no lookup in flight.
inline void restoreSessionDict(const std::string& saved, bool wasPromotion) {
  if (wasPromotion && !saved.empty()) {
    Dictionary::promoteFallbackDictPath(saved.c_str());
  } else {
    Dictionary::setSessionDictPath(saved.c_str());
  }
}

// D-006: Back-cancel pattern — sets isCancelled=true and finishes the activity.
inline void cancelAndFinish(Activity& act) {
  ActivityResult r;
  r.isCancelled = true;
  act.setResult(std::move(r));
  act.finish();
}

}  // namespace DictUtils
