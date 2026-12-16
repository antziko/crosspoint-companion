#pragma once

#include <Epub/OtherLanguage.h>
#include <Epub/ReaderRenderSpec.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <cstdint>
#include <iterator>
#include <string>

#include "CrossPointSettings.h"
#include "util/CjkScript.h"

// Book Language labels, parallel to cjk::LanguageChoice.
inline constexpr StrId BOOK_LANGUAGE_IDS[] = {StrId::STR_BOOK_LANG_AUTO, StrId::STR_BOOK_LANG_JA,
                                              StrId::STR_BOOK_LANG_ZH_HANS, StrId::STR_BOOK_LANG_ZH_HANT,
                                              StrId::STR_BOOK_LANG_YUE};
static_assert(std::size(BOOK_LANGUAGE_IDS) == cjk::LANGUAGE_CHOICE_COUNT, "book language labels");
// Other-language size labels, parallel to OtherLanguage::PERCENTS.
inline constexpr StrId OTHER_LANG_SIZE_IDS[] = {StrId::STR_BOOK_S_STYLE, StrId::STR_PERCENT_50, StrId::STR_PERCENT_60,
                                                StrId::STR_PERCENT_70,   StrId::STR_PERCENT_80, StrId::STR_PERCENT_90,
                                                StrId::STR_PERCENT_110,  StrId::STR_PERCENT_120};
static_assert(std::size(OTHER_LANG_SIZE_IDS) == OtherLanguage::COUNT, "other-language size labels");
inline int otherLangSizeIndex(const uint8_t percent) {
  for (int i = 0; i < OtherLanguage::COUNT; ++i) {
    if (OtherLanguage::PERCENTS[i] == percent) return i;
  }
  return 0;
}

// Per-book CJK reading state, kept in the book cache as cjk.bin. Separate from
// reader_settings.bin so the matcha-ported vertical/furigana features stay out of that
// versioned layout.
struct CjkBookPrefs {
  // cjk::LanguageChoice: LANG_AUTO follows the tag (or the sniff), the rest re-tag the book.
  uint8_t languageOverride = cjk::LANG_AUTO;
  // What the content sniff found when the tag named no CJK language: 0 = not yet sniffed,
  // a LanguageChoice, or SNIFFED_NONE for a Latin book (so it is not sniffed again).
  uint8_t detectedLanguage = 0;
  // -1 = the Text Settings > Lang default, 0 = off, 1 = on.
  int8_t verticalOverride = -1;
  int8_t furiganaOverride = -1;
  // GLOBAL follows the Lang tab default.
  static constexpr uint8_t GLOBAL = 0xFF;
  // Other-language size, percent of the reader size (OtherLanguage::PERCENTS); 0 = the book's CSS.
  uint8_t otherLangPercent = GLOBAL;
  // Other-language line spacing: 0 = as the text, else a LINE_COMPRESSION index + 1.
  uint8_t otherLangLineSpacing = GLOBAL;
  // Other-language letter spacing: 0 = as the text, else a characterSpacing value + 1.
  uint8_t otherLangCharSpacing = GLOBAL;
  // Other-language paragraph spacing: 0 = as the text, else a PARAGRAPH_SPACING level (ZERO..EXTRA).
  uint8_t otherLangParaSpacing = GLOBAL;
  // Furigana size, a ruby::SIZE_SCALES index.
  uint8_t furiganaSize = GLOBAL;

  static constexpr uint8_t SNIFFED_NONE = 0xFF;
  // Bumped when the sniff learns something new (v1: Cantonese), so a book sniffed before is
  // looked at again; the override and the toggles are kept.
  static constexpr uint8_t SNIFF_VERSION = 1;
  bool operator==(const CjkBookPrefs&) const = default;

  // The language the book is read as: the override, else the tag when it names a CJK language,
  // else what the sniff found, else the tag as written (possibly empty).
  std::string effectiveLanguage(const std::string& tag) const {
    if (const char* forced = cjk::languageTagForChoice(languageOverride)) return forced;
    if (cjk::isUnscriptedChinese(tag)) {
      // Plain "zh": the text decides between the two scripts.
      return detectedLanguage == cjk::LANG_ZH_HANT || detectedLanguage == cjk::LANG_YUE
                 ? cjk::languageTagForChoice(detectedLanguage)
                 : tag;
    }
    if (cjk::isHongKongChinese(tag) && detectedLanguage == cjk::LANG_YUE) return "yue";
    if (cjk::scriptForLanguage(tag) != CjkScript::None) return tag;
    if (const char* sniffed = cjk::languageTagForChoice(detectedLanguage)) return sniffed;
    return tag;
  }

  bool furiganaOn() const { return furiganaOverride >= 0 ? furiganaOverride == 1 : SETTINGS.langFurigana != 0; }

  uint8_t effectiveFuriganaSize() const { return furiganaSize == GLOBAL ? SETTINGS.langFuriganaSize : furiganaSize; }

  uint8_t effectiveOtherLangPercent() const {
    return otherLangPercent == GLOBAL ? SETTINGS.otherLangPercent : otherLangPercent;
  }
  // The other-language line spacing as a 0 = as the text, else index + 1 value.
  uint8_t effectiveOtherLangLineSpacing() const {
    return otherLangLineSpacing == GLOBAL ? SETTINGS.otherLangLineSpacingIdx : otherLangLineSpacing;
  }
  // The other-language lines' multiplier, 0 when they keep the text's.
  float otherLangLineCompression() const {
    const uint8_t v = effectiveOtherLangLineSpacing();
    return v == 0 || v > CrossPointSettings::LINE_COMPRESSION_COUNT ? 0.0f
                                                                    : CrossPointSettings::lineSpacingMultiplier(v - 1);
  }

  uint8_t effectiveOtherLangCharSpacing() const {
    return otherLangCharSpacing == GLOBAL ? SETTINGS.otherLangCharSpacingIdx : otherLangCharSpacing;
  }
  uint8_t effectiveOtherLangParaSpacing() const {
    return otherLangParaSpacing == GLOBAL ? SETTINGS.otherLangParaSpacingIdx : otherLangParaSpacing;
  }
  // The other-language letter spacing in px, ReaderRenderSpec::OTHER_LANG_SAME when it keeps the text's.
  int8_t otherLangCharSpacingPx() const {
    const uint8_t v = effectiveOtherLangCharSpacing();
    return v == 0 || v > CrossPointSettings::CHARACTER_SPACING_MAX + 1
               ? ReaderRenderSpec::OTHER_LANG_SAME
               : static_cast<int8_t>(v - 1 - CrossPointSettings::CHARACTER_SPACING_OFFSET);
  }
  // The paragraph level after other-language paragraphs, 0 when it keeps the text's.
  uint8_t otherLangParaLevel() const {
    const uint8_t v = effectiveOtherLangParaSpacing();
    return v < CrossPointSettings::PARAGRAPH_SPACING_COUNT ? v : 0;
  }

  // Vertical (tategaki) only ever applies to a CJK book. Auto: Japanese is vertical; Chinese
  // follows the publisher's page progression.
  bool verticalOn(const CjkScript script, const bool spineRtl) const {
    if (script == CjkScript::None) return false;
    if (verticalOverride >= 0) return verticalOverride == 1;
    if (SETTINGS.langVertical == CrossPointSettings::LANG_VERTICAL_ON) return true;
    if (SETTINGS.langVertical == CrossPointSettings::LANG_VERTICAL_OFF) return false;
    return script == CjkScript::Japanese || (cjk::isChinese(script) && spineRtl);
  }

  static std::string path(const std::string& cachePath) { return cachePath + "/cjk.bin"; }

  bool load(const std::string& cachePath) {
    *this = CjkBookPrefs{};
    HalFile f;
    if (!Storage.exists(path(cachePath).c_str())) return false;
    if (!Storage.openFileForRead("CJK", path(cachePath), f)) return false;
    uint8_t data[10] = {0, 0, 0xFF, 0xFF, 0, GLOBAL, GLOBAL, GLOBAL, GLOBAL, GLOBAL};
    const int n = f.read(data, sizeof(data));
    if (n < 1) return false;
    if (data[0] < cjk::LANGUAGE_CHOICE_COUNT) languageOverride = data[0];
    // A sniff from an older version is dropped, so the next open sniffs again.
    if (n >= 5 && data[4] == SNIFF_VERSION && (data[1] < cjk::LANGUAGE_CHOICE_COUNT || data[1] == SNIFFED_NONE)) {
      detectedLanguage = data[1];
    }
    const auto tri = [](const uint8_t b) -> int8_t { return b <= 1 ? static_cast<int8_t>(b) : -1; };
    verticalOverride = tri(data[2]);
    furiganaOverride = tri(data[3]);
    // Before the Lang tab (6 bytes), 0 was the default: it now follows the global default.
    if (n >= 6 && OtherLanguage::isValidPercent(data[5]) && (n >= 7 || data[5] != 0)) otherLangPercent = data[5];
    if (n >= 7 && data[6] <= CrossPointSettings::LINE_COMPRESSION_COUNT) otherLangLineSpacing = data[6];
    if (n >= 8 && data[7] <= CrossPointSettings::CHARACTER_SPACING_MAX + 1) otherLangCharSpacing = data[7];
    if (n >= 9 && data[8] < CrossPointSettings::PARAGRAPH_SPACING_COUNT) otherLangParaSpacing = data[8];
    if (n >= 10 && data[9] < 4) furiganaSize = data[9];
    return true;
  }

  bool save(const std::string& cachePath) const {
    HalFile f;
    if (!Storage.openFileForWrite("CJK", path(cachePath), f)) {
      LOG_ERR("CJK", "Cannot save cjk.bin");
      return false;
    }
    const uint8_t data[10] = {languageOverride,
                              detectedLanguage,
                              static_cast<uint8_t>(verticalOverride),
                              static_cast<uint8_t>(furiganaOverride),
                              SNIFF_VERSION,
                              otherLangPercent,
                              otherLangLineSpacing,
                              otherLangCharSpacing,
                              otherLangParaSpacing,
                              furiganaSize};
    return f.write(data, sizeof(data)) == sizeof(data);
  }
};
