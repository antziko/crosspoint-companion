#include "ReaderSettingsIO.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Serialization.h>

#include <algorithm>
#include <cstring>

#include "ReaderFontSizes.h"
#include "SdCardFontSystem.h"

namespace {

// On-disk layout version for reader_settings.bin. Bump when the field layout below
// changes. A bump that only appends a trailing field can stay readable by widening
// READER_SETTINGS_MIN_READABLE_VERSION's range; any other change must reject older
// files so they re-seed instead of being misread.
// v4: minSessionMinutes repurposed from a minutes value to a MIN_SESSION_SECONDS index;
//     bump rejects old per-book overrides so they cleanly re-seed instead of misreading.
// v5: appended per-book screenMargin. Old (v4) files are rejected and re-seed from the
//     current globals (screenMargin included), so the added field can't be misread.
// v6: appended swapWordSelectAxes. Read-compatible with v5 -- the field is the last one
//     on disk and defaults to 0, so a v5 file is loaded as-is rather than being rejected
//     and re-seeded, which would throw away the book's font/margin choices.
// v7: lineSpacing renumbered by the insertion of SEMI_WIDE at index 2. The layout is unchanged,
//     so v5/v6 files are still read -- load() remaps the field in place instead, the same way
//     fontPointSize's pre-1.5 slots are folded up below.
// v8: lineSpacing renumbered again by the insertion of RELAXED at index 2; v7 files are remapped
//     in place the same way.
// v9: paragraphSpacing widened from on/off to a PARAGRAPH_SPACING level; an older On is remapped
//     in place to Normal, the gap it always drew.
// v10: appended paragraphIndent. Older files take the current global, as a newly opened book would.
// v11: appended wordSpacing, characterSpacing, embeddedStyle, textAntiAliasing, focusReadingEnabled;
//      older files take the current globals.
// v12: appended inlineGlossEnabled; older files take the global Inline Gloss Box setting.
// v13: sdFontFamilyName widened from 32 to SD_FONT_FAMILY_NAME_SIZE bytes; older files are read
//      at the old width.
// v14: appended dictLineSpacing; older files follow the book's own line spacing.
// v15: appended textWeight; older files take the global.
// v16: built-in Noto Serif removed, so fontFamily 0 is Noto Sans; older files stored 0 Noto Serif
//      (now the "NotoSerif" SD family) and 1 Noto Sans.
// v17: lineSpacing and dictLineSpacing are percent steps; older files hold the six named steps.
// v18: appended dictFontPointSize; older files use the global definition font size.
// v19: appended dictCharacterSpacing; older files use the global definition character spacing.
// v20: appended otherDictFontPointSize, otherDictLineSpacing, otherDictCharSpacing; older files use
//      the globals. dictLineSpacing 0xFF now means the global dictionary spacing, whose default is
//      the text's spacing (what 0xFF meant before), and 0xFE is an explicit "same as text".
// v21: appended dictParaSpacing, otherDictParaSpacing; older files use the globals.
// v22: appended publisherFonts; older files take the global.
// v23: appended screenMarginVertical; older files follow the side margin.
// v24: appended the flashcard style (card font size, line and character spacing, other-language
//      size, card type); older files use the globals.
constexpr uint8_t READER_SETTINGS_FILE_VERSION = 24;
constexpr size_t LEGACY_SD_FONT_FAMILY_NAME_SIZE = 32;
// Oldest layout load() still understands; everything from here up is read field by field.
constexpr uint8_t READER_SETTINGS_MIN_READABLE_VERSION = 5;

// Relative path inside the epub cache dir (epub_<hash>/).
constexpr char READER_SETTINGS_FILENAME[] = "/reader_settings.bin";

}  // namespace

namespace ReaderSettingsIO {

bool load(const std::string& cachePath, CrossPointSettings::ReaderOverride& out) {
  HalFile f;
  if (!Storage.openFileForRead("ERS", cachePath + READER_SETTINGS_FILENAME, f)) {
    return false;
  }
  uint8_t version;
  serialization::readPod(f, version);
  if (version < READER_SETTINGS_MIN_READABLE_VERSION || version > READER_SETTINGS_FILE_VERSION) {
    LOG_ERR("ERS", "reader_settings.bin: unknown version %u", version);
    return false;
  }
  serialization::readPod(f, out.fontFamily);
  serialization::readPod(f, out.fontPointSize);
  // Reader size is a point size since 1.5. A per-book file written by 1.4 holds the
  // old 0..3 SMALL/MEDIUM/LARGE/EXTRA_LARGE slot; that range renders at no font, so
  // it is unambiguous — fold it up to the point size it meant (12,14,16,18).
  if (out.fontPointSize <= CrossPointSettings::LEGACY_FONT_SIZE_MAX) {
    out.fontPointSize = 12 + out.fontPointSize * 2;
  }
  serialization::readPod(f, out.lineSpacing);
  // Written under an older numbering; carry the book's choice across rather than letting it shift
  // a step (and needlessly re-paginate).
  if (version < 17) {
    out.lineSpacing = CrossPointSettings::remapLegacyLineSpacing(out.lineSpacing, version < 7    ? 4
                                                                                  : version == 7 ? 5
                                                                                                 : 6);
  }
  serialization::readPod(f, out.paragraphAlignment);
  serialization::readPod(f, out.hyphenationEnabled);
  serialization::readPod(f, out.paragraphSpacing);
  if (version < 9) {
    out.paragraphSpacing =
        out.paragraphSpacing ? CrossPointSettings::PARA_SPACING_NORMAL : CrossPointSettings::PARA_SPACING_OFF;
  }
  static_assert(sizeof(out.sdFontFamilyName) >= LEGACY_SD_FONT_FAMILY_NAME_SIZE);
  const size_t nameBytes = version >= 13 ? sizeof(out.sdFontFamilyName) : LEGACY_SD_FONT_FAMILY_NAME_SIZE;
  f.read(reinterpret_cast<uint8_t*>(out.sdFontFamilyName), nameBytes);
  out.sdFontFamilyName[nameBytes - 1] = '\0';
  serialization::readPod(f, out.minSessionMinutes);
  serialization::readPod(f, out.screenMargin);
  // Absent before v6; assign explicitly so a reused `out` cannot carry a stale value.
  out.swapWordSelectAxes = 0;
  if (version >= 6) {
    serialization::readPod(f, out.swapWordSelectAxes);
  }
  out.paragraphIndent = SETTINGS.paragraphIndent;
  if (version >= 10) {
    serialization::readPod(f, out.paragraphIndent);
    if (out.paragraphIndent >= CrossPointSettings::PARAGRAPH_INDENT_COUNT) {
      out.paragraphIndent = CrossPointSettings::PARA_INDENT_BOOK;
    }
  }
  out.wordSpacing = SETTINGS.wordSpacing;
  out.characterSpacing = SETTINGS.characterSpacing;
  out.embeddedStyle = SETTINGS.embeddedStyle;
  out.textAntiAliasing = SETTINGS.textAntiAliasing;
  out.focusReadingEnabled = SETTINGS.focusReadingEnabled;
  if (version >= 11) {
    serialization::readPod(f, out.wordSpacing);
    serialization::readPod(f, out.characterSpacing);
    serialization::readPod(f, out.embeddedStyle);
    serialization::readPod(f, out.textAntiAliasing);
    serialization::readPod(f, out.focusReadingEnabled);
    out.wordSpacing =
        std::clamp(out.wordSpacing, CrossPointSettings::WORD_SPACING_MIN, CrossPointSettings::WORD_SPACING_MAX);
    if (out.characterSpacing > CrossPointSettings::CHARACTER_SPACING_MAX) {
      out.characterSpacing = CrossPointSettings::CHARACTER_SPACING_OFFSET;
    }
    if (out.textAntiAliasing >= CrossPointSettings::TEXT_AA_COUNT) {
      out.textAntiAliasing = CrossPointSettings::TEXT_AA_ANTIALIASED;
    }
    out.embeddedStyle = out.embeddedStyle ? 1 : 0;
    out.focusReadingEnabled = out.focusReadingEnabled ? 1 : 0;
  }
  out.inlineGlossEnabled = SETTINGS.dictInlineGlossEnabled;
  if (version >= 12) {
    serialization::readPod(f, out.inlineGlossEnabled);
    out.inlineGlossEnabled = out.inlineGlossEnabled ? 1 : 0;
  }
  using RO = CrossPointSettings::ReaderOverride;
  out.dictLineSpacing = RO::DICT_LINE_SPACING_GLOBAL;
  if (version >= 14) {
    serialization::readPod(f, out.dictLineSpacing);
    // v14..v16 held the six named steps (always the Relaxed numbering).
    if (version < 17 && out.dictLineSpacing != RO::DICT_LINE_SPACING_GLOBAL) {
      out.dictLineSpacing = CrossPointSettings::remapLegacyLineSpacing(out.dictLineSpacing, 6);
    }
    if (out.dictLineSpacing >= CrossPointSettings::LINE_COMPRESSION_COUNT &&
        out.dictLineSpacing != RO::DICT_LINE_SPACING_SAME_AS_TEXT) {
      out.dictLineSpacing = RO::DICT_LINE_SPACING_GLOBAL;
    }
  }
  out.textWeight = SETTINGS.textWeight;
  if (version >= 15) {
    serialization::readPod(f, out.textWeight);
    if (out.textWeight > CrossPointSettings::TEXT_WEIGHT_MAX) out.textWeight = CrossPointSettings::TEXT_WEIGHT_OFFSET;
  }
  out.dictFontPointSize = CrossPointSettings::ReaderOverride::DICT_FONT_SIZE_GLOBAL;
  if (version >= 18) {
    serialization::readPod(f, out.dictFontPointSize);
    if (out.dictFontPointSize < CrossPointSettings::DICT_FONT_POINT_MIN ||
        out.dictFontPointSize > CrossPointSettings::DICT_FONT_POINT_MAX) {
      out.dictFontPointSize = CrossPointSettings::ReaderOverride::DICT_FONT_SIZE_GLOBAL;
    }
  }
  out.dictCharacterSpacing = CrossPointSettings::ReaderOverride::DICT_CHAR_SPACING_GLOBAL;
  if (version >= 19) {
    serialization::readPod(f, out.dictCharacterSpacing);
    if (out.dictCharacterSpacing > CrossPointSettings::CHARACTER_SPACING_MAX) {
      out.dictCharacterSpacing = CrossPointSettings::ReaderOverride::DICT_CHAR_SPACING_GLOBAL;
    }
  }
  out.otherDictFontPointSize = RO::OTHER_DICT_GLOBAL;
  out.otherDictLineSpacing = RO::OTHER_DICT_GLOBAL;
  out.otherDictCharSpacing = RO::OTHER_DICT_GLOBAL;
  if (version >= 20) {
    serialization::readPod(f, out.otherDictFontPointSize);
    serialization::readPod(f, out.otherDictLineSpacing);
    serialization::readPod(f, out.otherDictCharSpacing);
    const auto inherit = [](const uint8_t v) { return v == RO::OTHER_DICT_GLOBAL || v == RO::OTHER_DICT_SAME_AS_MAIN; };
    if (!inherit(out.otherDictFontPointSize) &&
        (out.otherDictFontPointSize < CrossPointSettings::DICT_FONT_POINT_MIN ||
         out.otherDictFontPointSize > CrossPointSettings::DICT_FONT_POINT_MAX)) {
      out.otherDictFontPointSize = RO::OTHER_DICT_GLOBAL;
    }
    if (!inherit(out.otherDictLineSpacing) && out.otherDictLineSpacing >= CrossPointSettings::LINE_COMPRESSION_COUNT) {
      out.otherDictLineSpacing = RO::OTHER_DICT_GLOBAL;
    }
    if (!inherit(out.otherDictCharSpacing) && out.otherDictCharSpacing > CrossPointSettings::CHARACTER_SPACING_MAX) {
      out.otherDictCharSpacing = RO::OTHER_DICT_GLOBAL;
    }
  }
  out.dictParaSpacing = RO::DICT_PARA_SPACING_GLOBAL;
  out.otherDictParaSpacing = RO::OTHER_DICT_GLOBAL;
  if (version >= 21) {
    serialization::readPod(f, out.dictParaSpacing);
    serialization::readPod(f, out.otherDictParaSpacing);
    if (out.dictParaSpacing > CrossPointSettings::DICT_PARA_SPACING_MAX) {
      out.dictParaSpacing = RO::DICT_PARA_SPACING_GLOBAL;
    }
    if (out.otherDictParaSpacing > CrossPointSettings::DICT_PARA_SPACING_MAX &&
        out.otherDictParaSpacing != RO::OTHER_DICT_SAME_AS_MAIN) {
      out.otherDictParaSpacing = RO::OTHER_DICT_GLOBAL;
    }
  }
  out.publisherFonts = SETTINGS.publisherFonts;
  if (version >= 22) {
    serialization::readPod(f, out.publisherFonts);
    if (out.publisherFonts > CrossPointSettings::PUBLISHER_FONTS_MAX) out.publisherFonts = SETTINGS.publisherFonts;
  }
  out.screenMarginVertical = CrossPointSettings::SCREEN_MARGIN_SAME_AS_SIDES;
  if (version >= 23) {
    serialization::readPod(f, out.screenMarginVertical);
    if (out.screenMarginVertical > CrossPointSettings::SCREEN_MARGIN_MAX) {
      out.screenMarginVertical = CrossPointSettings::SCREEN_MARGIN_SAME_AS_SIDES;
    }
  }
  out.cardFontPointSize = RO::CARD_STYLE_GLOBAL;
  out.cardLineSpacingIdx = RO::CARD_STYLE_GLOBAL;
  out.cardCharSpacingIdx = RO::CARD_STYLE_GLOBAL;
  out.cardOtherFontPointSize = RO::CARD_STYLE_GLOBAL;
  out.cardStyle = RO::CARD_STYLE_GLOBAL;
  if (version >= 24) {
    serialization::readPod(f, out.cardFontPointSize);
    serialization::readPod(f, out.cardLineSpacingIdx);
    serialization::readPod(f, out.cardCharSpacingIdx);
    serialization::readPod(f, out.cardOtherFontPointSize);
    serialization::readPod(f, out.cardStyle);
    const auto keep = [](uint8_t& v, const bool valid) {
      if (v != RO::CARD_STYLE_GLOBAL && !valid) v = RO::CARD_STYLE_GLOBAL;
    };
    keep(out.cardFontPointSize, out.cardFontPointSize <= CrossPointSettings::DICT_FONT_POINT_MAX);
    keep(out.cardLineSpacingIdx, out.cardLineSpacingIdx <= CrossPointSettings::LINE_COMPRESSION_COUNT);
    keep(out.cardCharSpacingIdx, out.cardCharSpacingIdx <= CrossPointSettings::CHARACTER_SPACING_MAX + 1);
    keep(out.cardOtherFontPointSize, out.cardOtherFontPointSize <= CrossPointSettings::DICT_FONT_POINT_MAX);
    keep(out.cardStyle, out.cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE ||
                            out.cardStyle == CrossPointSettings::FLASHCARD_STYLE_WORD_CONTEXT);
  }
  if (version < 16) {
    if (out.fontFamily == 0 && out.sdFontFamilyName[0] == '\0') {
      strncpy(out.sdFontFamilyName, "NotoSerif", sizeof(out.sdFontFamilyName) - 1);
    }
    out.fontFamily = CrossPointSettings::NOTOSANS;
  } else if (out.fontFamily >= CrossPointSettings::FONT_FAMILY_COUNT) {
    out.fontFamily = CrossPointSettings::NOTOSANS;
  }
  out.active = true;
  return true;
}

CrossPointSettings::ReaderOverride seedFromGlobals() {
  CrossPointSettings::ReaderOverride bookOverride;
  bookOverride.active = true;
  bookOverride.fontFamily = SETTINGS.fontFamily;
  bookOverride.fontPointSize = SETTINGS.fontPointSize;
  bookOverride.lineSpacing = SETTINGS.lineSpacing;
  bookOverride.paragraphAlignment = SETTINGS.paragraphAlignment;
  bookOverride.hyphenationEnabled = SETTINGS.hyphenationEnabled;
  bookOverride.paragraphSpacing = SETTINGS.paragraphSpacing;
  bookOverride.paragraphIndent = SETTINGS.paragraphIndent;
  bookOverride.screenMargin = SETTINGS.screenMargin;
  bookOverride.screenMarginVertical = SETTINGS.screenMarginVertical;
  bookOverride.wordSpacing = SETTINGS.wordSpacing;
  bookOverride.characterSpacing = SETTINGS.characterSpacing;
  bookOverride.textWeight = SETTINGS.textWeight;
  bookOverride.embeddedStyle = SETTINGS.embeddedStyle;
  bookOverride.publisherFonts = SETTINGS.publisherFonts;
  bookOverride.textAntiAliasing = SETTINGS.textAntiAliasing;
  bookOverride.focusReadingEnabled = SETTINGS.focusReadingEnabled;
  bookOverride.inlineGlossEnabled = SETTINGS.dictInlineGlossEnabled;
  bookOverride.swapWordSelectAxes = SETTINGS.swapWordSelectAxes;
  bookOverride.dictLineSpacing = CrossPointSettings::ReaderOverride::DICT_LINE_SPACING_GLOBAL;
  bookOverride.dictFontPointSize = CrossPointSettings::ReaderOverride::DICT_FONT_SIZE_GLOBAL;
  bookOverride.dictCharacterSpacing = CrossPointSettings::ReaderOverride::DICT_CHAR_SPACING_GLOBAL;
  bookOverride.otherDictFontPointSize = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  bookOverride.otherDictLineSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  bookOverride.otherDictCharSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  bookOverride.dictParaSpacing = CrossPointSettings::ReaderOverride::DICT_PARA_SPACING_GLOBAL;
  bookOverride.otherDictParaSpacing = CrossPointSettings::ReaderOverride::OTHER_DICT_GLOBAL;
  static_assert(sizeof(bookOverride.sdFontFamilyName) == sizeof(SETTINGS.sdFontFamilyName),
                "sdFontFamilyName size mismatch");
  strncpy(bookOverride.sdFontFamilyName, SETTINGS.sdFontFamilyName, sizeof(bookOverride.sdFontFamilyName) - 1);
  bookOverride.sdFontFamilyName[sizeof(bookOverride.sdFontFamilyName) - 1] = '\0';
  return bookOverride;
}

bool write(const std::string& cachePath, const CrossPointSettings::ReaderOverride& ov) {
  HalFile f;
  if (!Storage.openFileForWrite("ERS", cachePath + READER_SETTINGS_FILENAME, f)) {
    LOG_ERR("ERS", "Failed to open reader_settings.bin for write");
    return false;
  }
  serialization::writePod(f, READER_SETTINGS_FILE_VERSION);
  serialization::writePod(f, ov.fontFamily);
  serialization::writePod(f, ov.fontPointSize);
  serialization::writePod(f, ov.lineSpacing);
  serialization::writePod(f, ov.paragraphAlignment);
  serialization::writePod(f, ov.hyphenationEnabled);
  serialization::writePod(f, ov.paragraphSpacing);
  f.write(reinterpret_cast<const uint8_t*>(ov.sdFontFamilyName), sizeof(ov.sdFontFamilyName));
  serialization::writePod(f, ov.minSessionMinutes);
  serialization::writePod(f, ov.screenMargin);
  serialization::writePod(f, ov.swapWordSelectAxes);
  serialization::writePod(f, ov.paragraphIndent);
  serialization::writePod(f, ov.wordSpacing);
  serialization::writePod(f, ov.characterSpacing);
  serialization::writePod(f, ov.embeddedStyle);
  serialization::writePod(f, ov.textAntiAliasing);
  serialization::writePod(f, ov.focusReadingEnabled);
  serialization::writePod(f, ov.inlineGlossEnabled);
  serialization::writePod(f, ov.dictLineSpacing);
  serialization::writePod(f, ov.textWeight);
  serialization::writePod(f, ov.dictFontPointSize);
  serialization::writePod(f, ov.dictCharacterSpacing);
  serialization::writePod(f, ov.otherDictFontPointSize);
  serialization::writePod(f, ov.otherDictLineSpacing);
  serialization::writePod(f, ov.otherDictCharSpacing);
  serialization::writePod(f, ov.dictParaSpacing);
  serialization::writePod(f, ov.otherDictParaSpacing);
  serialization::writePod(f, ov.publisherFonts);
  serialization::writePod(f, ov.screenMarginVertical);
  serialization::writePod(f, ov.cardFontPointSize);
  serialization::writePod(f, ov.cardLineSpacingIdx);
  serialization::writePod(f, ov.cardCharSpacingIdx);
  serialization::writePod(f, ov.cardOtherFontPointSize);
  serialization::writePod(f, ov.cardStyle);
  return true;
}

bool applyLanguageFont(const uint8_t slot, CrossPointSettings::ReaderOverride& ov) {
  if (slot >= CrossPointSettings::BOOK_FONT_LANG_COUNT) return false;
  const char* key = SETTINGS.bookLangFont[slot];
  if (key[0] == '\0') return false;
  char sdName[sizeof(ov.sdFontFamilyName)] = "";
  if (strncmp(key, "@s", 2) == 0) {
    if (!sdFontSystem.registry().findFamily(key + 2)) {
      LOG_INF("RSIO", "Language font %s not installed, keeping the default", key);
      return false;
    }
    strncpy(sdName, key + 2, sizeof(sdName) - 1);
  } else if (strcmp(key, "@b1") != 0) {
    return false;
  }
  if (strcmp(sdName, ov.sdFontFamilyName) == 0)
    return false;  // already the seeded font (Noto Sans is the one built-in)
  ov.fontFamily = CrossPointSettings::NOTOSANS;
  memcpy(ov.sdFontFamilyName, sdName, sizeof(sdName));
  ov.fontPointSize = snapToNearestPointSize(readerFontPointSizes(&sdFontSystem.registry(), sdName), ov.fontPointSize);
  return true;
}

}  // namespace ReaderSettingsIO
