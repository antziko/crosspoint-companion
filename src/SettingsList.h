#pragma once

#include <BoardConfig.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <SdCardFontRegistry.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "HomeButtonSettings.h"
#include "KOReaderCredentialStore.h"
#include "ReaderFontSizes.h"
#include "ReaderLineSpacing.h"
#include "activities/settings/SettingsActivity.h"
#include "components/UITheme.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/TranslationTarget.h"

// Build the font size setting dynamically: the options are the point sizes the
// active family actually ships, so an SD family built at 10/12/14 offers three
// sizes and a family built at 8..18 offers six. The selected point size persists
// in SETTINGS.fontPointSize (saved/loaded manually in CrossPointSettings::toJson/
// fromJson — the generic loop skips dynamic entries), while the ENUM contract
// shared with the web UI stays index-based. Mirrors buildFontFamilySetting's
// s.dyn getter/setter pattern.
inline SettingInfo buildFontSizeSetting(const SdCardFontRegistry* registry) {
  // Captured by copy: getSettingsList() returns by value and the lambdas outlive
  // this call, so they must not reference the registry.
  const std::vector<uint8_t> sizes = readerFontPointSizes(registry, SETTINGS.sdFontFamilyName);

  // "pt" is deliberately not translated — see the matching note in
  // TextSettingsActivity::rebuildSizeList().
  std::vector<std::string> labels;
  labels.reserve(sizes.size());
  for (const uint8_t pt : sizes) {
    labels.push_back(std::to_string(pt) + " pt");
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_SIZE;
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(labels);
  s.key = "fontSize";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // matches the static font-size entry it replaces

  s.dyn = std::make_shared<SettingInfo::DynamicAccessors>();
  s.dyn->valueGetter = [sizes]() -> uint8_t {
    const uint8_t pt = snapToNearestPointSize(sizes, SETTINGS.fontPointSize);
    for (int i = 0; i < static_cast<int>(sizes.size()); i++) {
      if (sizes[i] == pt) return static_cast<uint8_t>(i);
    }
    return 0;
  };
  s.dyn->valueSetter = [sizes](uint8_t v) {
    if (v < sizes.size()) SETTINGS.fontPointSize = sizes[v];
  };

  return s;
}

// Point sizes the definition font size setting offers, ascending (dictFontPointSizeList).
inline std::vector<uint8_t> dictFontPointSizes() {
  size_t count = 0;
  const uint8_t* list =
      dictFontPointSizeList(SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER, count);
  return {list, list + count};
}

// The definition font size row. Persisted through kPersistedSettings ("dictionaryFontPointSize"),
// not by this row. SettingsActivity opens a slider instead of the list for a contiguous range.
inline SettingInfo buildDictFontSizeSetting() {
  const std::vector<uint8_t> sizes = dictFontPointSizes();

  std::vector<std::string> labels;
  labels.reserve(sizes.size());
  for (const uint8_t pt : sizes) {
    labels.push_back(std::to_string(pt) + " pt");
  }

  SettingInfo s;
  s.nameId = StrId::STR_DICT_FONT_SIZE;
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(labels);
  s.key = "dictionaryFontPointSize";
  s.category = StrId::STR_READER_DICTIONARY;
  s.inTextSettings = true;  // edited on the device in Text Settings > Dictionary

  s.dyn = std::make_shared<SettingInfo::DynamicAccessors>();
  s.dyn->valueGetter = [sizes]() -> uint8_t {
    const uint8_t pt = snapToNearestPointSize(sizes, SETTINGS.dictionaryFontPointSize);
    for (int i = 0; i < static_cast<int>(sizes.size()); i++) {
      if (sizes[i] == pt) return static_cast<uint8_t>(i);
    }
    return 0;
  };
  s.dyn->valueSetter = [sizes](uint8_t v) {
    if (v < sizes.size()) SETTINGS.dictionaryFontPointSize = sizes[v];
  };

  return s;
}

// Build the font family setting dynamically. When registry is non-null, SD card fonts
// are appended after the built-in fonts. Otherwise only built-in fonts are listed.
inline SettingInfo buildFontFamilySetting(const SdCardFontRegistry* registry) {
  // Built-in font labels (StrId)
  std::vector<StrId> enumValues = {StrId::STR_NOTO_SANS};
  // Runtime string labels for SD card fonts
  std::vector<std::string> enumStringValues;

  // Reserve: first CrossPointSettings::BUILTIN_FONT_COUNT entries use StrId, rest use strings
  if (registry) {
    const auto& families = registry->getFamilies();
    enumStringValues.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(enumStringValues),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  // Capture the SD font count for the lambdas
  const int sdFontCount = static_cast<int>(enumStringValues.size());

  // Total option count = built-in + SD card families
  // For the combined enumStringValues: we need all entries as strings (built-in names + SD names)
  // The render code checks enumStringValues first, then enumValues. So we build enumStringValues
  // with all options when SD fonts are present.
  std::vector<std::string> allStringValues;
  if (sdFontCount > 0) {
    allStringValues.push_back(I18N.get(StrId::STR_NOTO_SANS));
    allStringValues.insert(allStringValues.end(), enumStringValues.begin(), enumStringValues.end());
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_FAMILY;
  s.type = SettingType::ENUM;
  s.enumValues = std::move(enumValues);
  s.enumStringValues = std::move(allStringValues);
  s.key = "fontFamily";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // LOCAL(feat-dictionary): registry-aware font-family lives in Text Settings (#2605)

  // Capture registry families by copy for the lambdas
  std::vector<std::string> sdFamilyNames;
  if (registry) {
    const auto& families = registry->getFamilies();
    sdFamilyNames.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(sdFamilyNames),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  s.dyn = std::make_shared<SettingInfo::DynamicAccessors>();
  s.dyn->valueGetter = [sdFamilyNames]() -> uint8_t {
    // If an SD card font is selected, find its index
    if (SETTINGS.sdFontFamilyName[0] != '\0') {
      for (int i = 0; i < static_cast<int>(sdFamilyNames.size()); i++) {
        if (sdFamilyNames[i] == SETTINGS.sdFontFamilyName) {
          return static_cast<uint8_t>(CrossPointSettings::BUILTIN_FONT_COUNT + i);
        }
      }
      // SD font name not found in registry — fall through to built-in
    }
    return SETTINGS.fontFamily < CrossPointSettings::BUILTIN_FONT_COUNT ? SETTINGS.fontFamily : 0;
  };

  s.dyn->valueSetter = [sdFamilyNames](uint8_t v) {
    if (v < CrossPointSettings::BUILTIN_FONT_COUNT) {
      SETTINGS.fontFamily = v;
      SETTINGS.sdFontFamilyName[0] = '\0';
    } else {
      int sdIdx = v - CrossPointSettings::BUILTIN_FONT_COUNT;
      if (sdIdx < static_cast<int>(sdFamilyNames.size())) {
        strncpy(SETTINGS.sdFontFamilyName, sdFamilyNames[sdIdx].c_str(), sizeof(SETTINGS.sdFontFamilyName) - 1);
        SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
      }
    }
  };

  return s;
}

// Row name per book-font language slot (CrossPointSettings::BOOK_FONT_LANG order).
inline constexpr StrId BOOK_FONT_ROW_IDS[] = {StrId::STR_BOOK_FONT_EN, StrId::STR_BOOK_FONT_JA,
                                              StrId::STR_BOOK_FONT_ZH};
static_assert(std::size(BOOK_FONT_ROW_IDS) == CrossPointSettings::BOOK_FONT_LANG_COUNT);

// The font a new book of one language starts with. Options: the Text Settings font, Noto Sans,
// then each SD family. Stored as a font key in SETTINGS.bookLangFont (saved by toJson), so there
// is no valuePtr and the generic persistence loop skips the row.
inline SettingInfo buildBookFontSetting(const SdCardFontRegistry* registry, const uint8_t slot) {
  std::vector<std::string> options;
  std::vector<std::string> keys;  // parallel to options; "" = the Text Settings font
  const size_t count = 2 + (registry ? registry->getFamilyCount() : 0);
  options.reserve(count);
  keys.reserve(count);
  options.emplace_back(I18N.get(StrId::STR_BOOK_FONT_DEFAULT));
  keys.emplace_back();
  options.emplace_back(I18N.get(StrId::STR_NOTO_SANS));
  keys.emplace_back("@b1");
  if (registry) {
    for (const auto& f : registry->getFamilies()) {
      if (f.name.size() + 2 >= CrossPointSettings::BOOK_FONT_KEY_SIZE) continue;
      options.push_back(f.name);
      keys.push_back("@s" + f.name);
    }
  }

  SettingInfo s;
  s.nameId = BOOK_FONT_ROW_IDS[slot];
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(options);
  s.key = CrossPointSettings::BOOK_FONT_JSON_KEYS[slot];
  // No category: on the device these live on the Default Book Font screen; the web keeps the rows.

  s.dyn = std::make_shared<SettingInfo::DynamicAccessors>();
  s.dyn->valueGetter = [keys, slot]() -> uint8_t {
    for (size_t i = 0; i < keys.size(); i++) {
      if (keys[i] == SETTINGS.bookLangFont[slot]) return static_cast<uint8_t>(i);
    }
    return 0;  // a removed SD family reads as the default, which is what a book would get
  };
  s.dyn->valueSetter = [keys, slot](uint8_t v) {
    if (v >= keys.size()) return;
    char* dst = SETTINGS.bookLangFont[slot];
    strncpy(dst, keys[v].c_str(), CrossPointSettings::BOOK_FONT_KEY_SIZE - 1);
    dst[CrossPointSettings::BOOK_FONT_KEY_SIZE - 1] = '\0';
  };
  return s;
}

// Row name per dictionary language group (DictLang order: Other, Chinese, Japanese).
inline constexpr StrId DICT_LANG_ROW_IDS[] = {StrId::STR_DICT_LANG_EN, StrId::STR_DICT_LANG_ZH,
                                              StrId::STR_DICT_LANG_JA};
inline constexpr const char* DICT_LANG_ROW_KEYS[] = {"dictionaryEn", "dictionaryZh", "dictionaryJa"};

// Index of the language group a dictionary row edits, or -1 when `id` is not one.
inline int dictLangForRow(const StrId id) {
  for (size_t i = 0; i < std::size(DICT_LANG_ROW_IDS); i++) {
    if (DICT_LANG_ROW_IDS[i] == id) return static_cast<int>(i);
  }
  return -1;
}

// One language group's default dictionary, mirroring buildFontFamilySetting. Options are that
// group's installed dictionaries ("None" alone when it has none). The choice is persisted in
// dictionary-<lang>.bin (not the settings file) via Dictionary, so this entry uses a getter/setter
// and no valuePtr: the generic toJson/fromJson loop skips it. Choosing one also makes it the
// global dictionary, which applies where no book language is known. On device the entry opens
// DictionarySelectActivity; on web it renders as a dropdown.
inline SettingInfo buildDictLangSetting(const DictionaryRegistry* registry, const DictLang lang) {
  std::vector<std::string> options;
  std::vector<std::string> basePaths;  // parallel to options
  if (registry) {
    const auto& entries = registry->getEntries();
    options.reserve(entries.size());
    basePaths.reserve(entries.size());
    for (const auto& e : entries) {
      if (e.lang != lang) continue;
      options.push_back(e.name);
      basePaths.push_back(e.basePath);
    }
  }
  if (options.empty()) options.push_back(I18N.get(StrId::STR_DICT_NONE));

  const auto langIndex = static_cast<uint8_t>(lang);
  SettingInfo s;
  s.nameId = DICT_LANG_ROW_IDS[langIndex];
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(options);
  s.key = DICT_LANG_ROW_KEYS[langIndex];
  s.category = StrId::STR_READER_DICTIONARY;

  s.dyn = std::make_shared<SettingInfo::DynamicAccessors>();
  s.dyn->valueGetter = [basePaths, langIndex]() -> uint8_t {
    if (basePaths.empty()) return 0;
    const std::string active = resolveLangDictPath(langIndex);
    for (size_t i = 0; i < basePaths.size(); i++) {
      if (basePaths[i] == active) return static_cast<uint8_t>(i);
    }
    return 0;
  };

  s.dyn->valueSetter = [basePaths, langIndex](uint8_t v) {
    if (v >= basePaths.size()) return;
    const std::string& path = basePaths[v];
    Dictionary::saveLangDictPath(langIndex, path.c_str());
    Dictionary::saveGlobalDictPath(path.c_str());
  };

  return s;
}

inline std::vector<StrId> homeThemeValues() {
  // Ordered by UI_THEME value, not menu preference: SettingInfo::Enum maps the picker
  // index straight to the persisted number. Cover Grid is last because it is 5 here.
  static constexpr StrId VALUES[] = {StrId::STR_THEME_CLASSIC,       StrId::STR_THEME_LYRA,
                                     StrId::STR_THEME_LYRA_EXTENDED, StrId::STR_THEME_ROUNDEDRAFF,
                                     StrId::STR_THEME_VEGA,          StrId::STR_THEME_COVER_GRID};
  // Cover Grid needs PSRAM, so it is simply absent from the picker on the C3 boards.
  const size_t count = UITheme::supportsCoverGrid() ? std::size(VALUES) : std::size(VALUES) - 1;
  return {VALUES, VALUES + count};
}

// Receives the settings list one entry at a time. getSettingsList() collects the entries into a
// vector; the web settings API writes each one out as it arrives, so it never holds the whole
// list (108 x sizeof(SettingInfo) in one block, plus every entry's label vector) at once.
struct SettingSink {
  void* ctx = nullptr;
  void (*fn)(void* ctx, SettingInfo&& setting) = nullptr;
};

namespace settings_list_detail {

// Board-specific visibility and the registry-aware rebuilds, applied to each entry as the builder
// produces it. False drops the entry.
inline bool finalizeSetting(SettingInfo& s, const SdCardFontRegistry* registry,
                            const DictionaryRegistry* dictRegistry) {
  const StrId id = s.nameId;
  // Tilt page turn needs the QMI8658 IMU (X3).
  if (id == StrId::STR_TILT_PAGE_TURN && !halTiltSensor.isAvailable()) return false;
  // Frontlight boards (X4 Pro, EEGO A4) keep the power double click: its frontlight toggle lives there.
  if (id == StrId::STR_DBL_CLICK_PWR && BoardConfig::hasHomeKey() && !BoardConfig::isEegoA4() &&
      !BoardConfig::isX4Pro())
    return false;
  if (id == StrId::STR_DBL_CLICK_BACK && BoardConfig::hasHomeKey()) return false;
  // Japanese and Chinese rows show only when that group has a dictionary installed; the English
  // row stays so a card with no dictionaries still shows where they go.
  if (const int lang = dictLangForRow(id); lang >= 0 && dictRegistry) {
    if (lang != static_cast<int>(DictLang::Other) && dictRegistry->firstIndexInLang(static_cast<DictLang>(lang)) < 0) {
      return false;
    }
    s = buildDictLangSetting(dictRegistry, static_cast<DictLang>(lang));
  }
  // Frontlit and lightless variants of a board share one binary (EEGO A4); presence is the
  // I2C probe result from Frontlight.begin(). UI-only: persistence walks kPersistedSettings,
  // so the probe never drops a saved key.
  if (id == StrId::STR_RESTORE_LIGHT_ON_WAKE && !Frontlight.present()) return false;
  if ((id == StrId::STR_BRIGHTNESS || id == StrId::STR_FRONTLIGHT) && !Frontlight.present()) return false;
  if (id == StrId::STR_WARMTH && (!Frontlight.present() || !Frontlight.hasColorTemperature())) return false;
  if (id == StrId::STR_FONT_FAMILY && registry && registry->getFamilyCount() > 0) {
    s = buildFontFamilySetting(registry);
  }
  for (uint8_t slot = 0; slot < CrossPointSettings::BOOK_FONT_LANG_COUNT; slot++) {
    if (id == BOOK_FONT_ROW_IDS[slot] && registry) s = buildBookFontSetting(registry, slot);
  }
  // Unconditional: even with no SD fonts installed the sizes come from the
  // built-in family rather than a fixed Small/Medium/Large/XL enum.
  if (id == StrId::STR_FONT_SIZE) s = buildFontSizeSetting(registry);
  // Registry-less callers (the persistence cross-check) keep the placeholder's valuePtr.
  // The row itself needs no registry.
  if (id == StrId::STR_DICT_FONT_SIZE && registry) s = buildDictFontSizeSetting();
  // The menu-gesture choice only makes sense where the menu stays reachable
  // without the tap (the capacitive Home key) AND the bottom edge is free;
  // everywhere else the tap is the primary path into the reader menu and the
  // bottom edge is Home, so the row is hidden and resolveShowReaderMenu()
  // treats a stored Swipe Up as Tap.
  if (id == StrId::STR_SHOW_READER_MENU && !BoardConfig::hasHomeKey()) return false;
  if (id == StrId::STR_PANEL_TILE_WARMTH && (!Frontlight.present() || !Frontlight.hasColorTemperature())) return false;
  if (id == StrId::STR_NIGHT_HELD_DRIVE && !BoardConfig::isEegoA4()) return false;
  if (id == StrId::STR_GRAY_COVERS && !BoardConfig::isEegoA4() && !BoardConfig::isX4Pro()) return false;
  if (id == StrId::STR_MANGA_GRAY && !BoardConfig::isEegoA4() && !BoardConfig::isX4Pro()) return false;
  if (id == StrId::STR_CLEAN_REFRESH_TEST && !BoardConfig::isEegoA4()) return false;
  // Touch-vs-button setting visibility (#2481, corrected per #2689). Non-touch boards (X3/X4)
  // hide the touch-only control; touch boards hide the front-button orientation follow, having no
  // front buttons to orient.
  //
  // The sunlight fading fix used to be dropped here too, as a frontlight-device irrelevance. It is
  // not one: the flag is the `turnOffScreen` argument threaded through displayBuffer
  // (GfxRenderer.cpp:2122 -> FreeInkDisplay.cpp:602), so with it off the panel's DC-DC stays
  // energised between refreshes on any board. That bias is panel-wide, not a property of how the
  // device is lit, and on the X4 Pro the erase made the one existing mitigation for it unreachable
  // from both the device and the web settings API.
  if (!BoardConfig::hasTouch()) {
    if (id == StrId::STR_TOUCH_READER_CONTROLS || id == StrId::STR_NEXT_PAGE_GESTURE ||
        id == StrId::STR_PREV_PAGE_GESTURE || id == StrId::STR_PANEL_TILE_1 || id == StrId::STR_PANEL_TILE_2 ||
        id == StrId::STR_PANEL_TILE_3 || id == StrId::STR_PANEL_TILE_4 || id == StrId::STR_PANEL_TILE_5 ||
        id == StrId::STR_PANEL_TILE_WARMTH) {
      return false;
    }
  } else if (id == StrId::STR_FRONT_BTN_FOLLOW_ORIENTATION) {
    return false;
  }
  return true;
}

// The builder's `v`: each push_back is finalized and handed straight to the sink.
class SettingEmitter {
 public:
  SettingEmitter(const SettingSink sink, const SdCardFontRegistry* registry, const DictionaryRegistry* dictRegistry)
      : sink_(sink), registry_(registry), dictRegistry_(dictRegistry) {}
  void push_back(SettingInfo&& s) {
    if (finalizeSetting(s, registry_, dictRegistry_)) sink_.fn(sink_.ctx, std::move(s));
  }
  // Builder calls ending in a chained modifier (.withTextSettings()) hand over an lvalue.
  void push_back(const SettingInfo& s) { push_back(SettingInfo(s)); }

 private:
  SettingSink sink_;
  const SdCardFontRegistry* registry_;
  const DictionaryRegistry* dictRegistry_;
};

}  // namespace settings_list_detail

// Shared settings list used by both the device settings UI and the web settings API, produced
// one entry at a time into `sink`. Each entry has a key (for JSON API) and category (for
// grouping). ACTION-type entries and entries without a key are device-only. When an
// SdCardFontRegistry with SD fonts (or a DictionaryRegistry) is supplied, the font-family /
// dictionary entries are built in their registry-aware form.
inline void forEachSetting(const SdCardFontRegistry* registry, const DictionaryRegistry* dictRegistry,
                           const SettingSink sink) {
  // Use push_back, not brace-init, to avoid placing all ~56 SettingInfo temporaries on the stack
  // at once via std::initializer_list, which would overflow the 8 KB loopTask stack; push_back
  // keeps peak stack usage to ~sizeof(SettingInfo).
  settings_list_detail::SettingEmitter v(sink, registry, dictRegistry);

  // --- Display ---
  // Appearance basics stay at the Display top level; sleep-screen and e-ink refresh tuning live in
  // their two sub-screens (categories STR_DISP_SLEEP / STR_DISP_EINK).
  // Enum settings are persisted as their numeric value, and SettingInfo::Enum maps the picker index
  // straight to that value — so a label list must be ordered by enum value, not by menu preference.
  // Bind each label to its SLEEP_SCREEN_MODE value explicitly so an enum reorder (as #2635 did to
  // COVER_CUSTOM/BLANK) can never again silently swap two modes' labels. (#2644)
  std::vector<StrId> sleepScreenValues(CrossPointSettings::SLEEP_SCREEN_MODE_COUNT);
  sleepScreenValues[CrossPointSettings::DARK] = StrId::STR_DARK;
  sleepScreenValues[CrossPointSettings::LIGHT] = StrId::STR_LIGHT;
  sleepScreenValues[CrossPointSettings::CUSTOM] = StrId::STR_CUSTOM;
  sleepScreenValues[CrossPointSettings::COVER] = StrId::STR_COVER;
  sleepScreenValues[CrossPointSettings::COVER_CUSTOM] = StrId::STR_COVER_CUSTOM;
  sleepScreenValues[CrossPointSettings::BLANK] = StrId::STR_NONE_OPT;
  sleepScreenValues[CrossPointSettings::QUICK_RESUME] = StrId::STR_QUICK_RESUME;
  v.push_back(SettingInfo::Enum(StrId::STR_SLEEP_SCREEN, &CrossPointSettings::sleepScreen, std::move(sleepScreenValues),
                                "sleepScreen", StrId::STR_DISP_SLEEP));
  v.push_back(SettingInfo::Toggle(StrId::STR_SLEEP_REVIEW_ON_WAKE, &CrossPointSettings::reviewSleepImageOnWake,
                                  "reviewSleepImageOnWake", StrId::STR_DISP_SLEEP));
  v.push_back(SettingInfo::Enum(StrId::STR_SLEEP_COVER_MODE, &CrossPointSettings::sleepScreenCoverMode,
                                {StrId::STR_FIT, StrId::STR_CROP}, "sleepScreenCoverMode", StrId::STR_DISP_SLEEP));
  // Display > Images: everything about how pictures are drawn. Shared rows first, then one
  // row per place a picture appears.
  v.push_back(SettingInfo::Enum(StrId::STR_WALLPAPER_TONE, &CrossPointSettings::wallpaperTone,
                                {StrId::STR_TONE_DARKEST, StrId::STR_TONE_DARKER, StrId::STR_TONE_NORMAL,
                                 StrId::STR_TONE_LIGHTER, StrId::STR_TONE_LIGHTEST},
                                "wallpaperTone", StrId::STR_DISP_IMAGES));
  v.push_back(
      SettingInfo::Enum(StrId::STR_IMAGE_DITHER, &CrossPointSettings::imageDither,
                        {StrId::STR_DITHER_BLUE_NOISE, StrId::STR_DITHER_BAYER, StrId::STR_DITHER_ERROR_DIFFUSION},
                        "imageDither", StrId::STR_DISP_IMAGES));
  {
    // Boards that draw pictures only as dots name the first option for what it shows.
    const bool grayOption = CrossPointSettings::imagesBwDiffers();
    std::vector<StrId> imageOptions = {grayOption ? StrId::STR_IMAGES_DISPLAY : StrId::STR_IMAGES_DISPLAY_BW,
                                       StrId::STR_IMAGES_PLACEHOLDER, StrId::STR_IMAGES_SUPPRESS};
    if (grayOption) imageOptions.push_back(StrId::STR_IMAGES_DISPLAY_BW);
    v.push_back(SettingInfo::Enum(StrId::STR_IMAGES, &CrossPointSettings::imageRendering, std::move(imageOptions),
                                  "imageRendering", StrId::STR_DISP_IMAGES));
  }
  // Covers on Home and Library: only panels with the 4-gray image waveform draw them gray. Gray is
  // listed first, as on the other rows; stored 0 = dots, 1 = gray, 2 = same as Book Pictures.
  if (BoardConfig::isX4Pro() || BoardConfig::isEegoA4()) {
    v.push_back(SettingInfo::DynamicEnum(
        StrId::STR_GRAY_COVERS,
        {StrId::STR_IMAGES_DISPLAY, StrId::STR_IMAGES_DISPLAY_BW, StrId::STR_WALLPAPER_SAME_AS_IMAGES},
        [] {
          switch (SETTINGS.grayCovers) {
            case CrossPointSettings::COVERS_GRAY:
              return static_cast<uint8_t>(0);
            case CrossPointSettings::COVERS_SAME_AS_IMAGES:
              return static_cast<uint8_t>(2);
            default:
              return static_cast<uint8_t>(1);
          }
        },
        [](uint8_t v) {
          SETTINGS.grayCovers = v == 0   ? CrossPointSettings::COVERS_GRAY
                                : v == 2 ? CrossPointSettings::COVERS_SAME_AS_IMAGES
                                         : CrossPointSettings::COVERS_DOTS;
        },
        "grayCovers", StrId::STR_DISP_IMAGES));
  }
  if (CrossPointSettings::imagesBwDiffers()) {
    v.push_back(SettingInfo::Enum(StrId::STR_SLEEP_COVER_FILTER, &CrossPointSettings::sleepScreenCoverFilter,
                                  {StrId::STR_IMAGES_DISPLAY, StrId::STR_IMAGES_DISPLAY_BW, StrId::STR_INVERTED_DOTS,
                                   StrId::STR_WALLPAPER_SAME_AS_IMAGES},
                                  "sleepScreenCoverFilter", StrId::STR_DISP_IMAGES));
  } else {
    // No gray on this panel, so only the two dot options are offered (stored 1 and 2).
    v.push_back(SettingInfo::DynamicEnum(
        StrId::STR_SLEEP_COVER_FILTER, {StrId::STR_IMAGES_DISPLAY_BW, StrId::STR_INVERTED_DOTS},
        [] {
          return static_cast<uint8_t>(SETTINGS.sleepScreenCoverFilter ==
                                      CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE);
        },
        [](uint8_t v) {
          SETTINGS.sleepScreenCoverFilter = v ? CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE
                                              : CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::BLACK_AND_WHITE;
        },
        "sleepScreenCoverFilter", StrId::STR_DISP_IMAGES));
  }
  v.push_back(SettingInfo::Enum(StrId::STR_QUICK_RESUME_TIMEOUT, &CrossPointSettings::quickResumeSleepScreen,
                                {StrId::STR_STATE_OFF, StrId::STR_STATE_ON}, "quickResumeSleepScreen",
                                StrId::STR_DISP_SLEEP));
  v.push_back(SettingInfo::Enum(StrId::STR_REFRESH_FREQ, &CrossPointSettings::refreshFrequency,
                                {StrId::STR_PAGES_1, StrId::STR_PAGES_5, StrId::STR_PAGES_10, StrId::STR_PAGES_15,
                                 StrId::STR_PAGES_30, StrId::STR_PAGES_60, StrId::STR_PAGES_NEVER},
                                "refreshFrequency", StrId::STR_DISP_EINK));
  // Replaces Refresh Frequency for as long as night mode is on; "Same as above" defers to it.
  v.push_back(SettingInfo::Enum(StrId::STR_NIGHT_REFRESH_FREQ, &CrossPointSettings::nightRefreshFrequency,
                                {StrId::STR_SAME_AS_REFRESH, StrId::STR_PAGES_1, StrId::STR_PAGES_3, StrId::STR_PAGES_5,
                                 StrId::STR_PAGES_10, StrId::STR_PAGES_15},
                                "nightRefreshFrequency", StrId::STR_DISP_EINK));
  // EEGO A4 diagnostic (temporary): fast-page drive and cleanup variants.
  v.push_back(SettingInfo::Enum(StrId::STR_NIGHT_HELD_DRIVE, &CrossPointSettings::nightHeldDrive,
                                {StrId::STR_NHD_A, StrId::STR_NHD_B, StrId::STR_NHD_C, StrId::STR_NHD_D},
                                "diagNightHeldDrive", StrId::STR_DISP_EINK));
  v.push_back(
      SettingInfo::Enum(StrId::STR_CLEAN_REFRESH_TEST, &CrossPointSettings::cleanRefreshTest,
                        {StrId::STR_CRT_A, StrId::STR_CRT_B, StrId::STR_CRT_C, StrId::STR_CRT_D, StrId::STR_CRT_E},
                        "diagCleanRefresh", StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_FAST_SPEED_TEST, &CrossPointSettings::fastSpeedTest,
                                {StrId::STR_FST_A, StrId::STR_FST_B, StrId::STR_FST_C, StrId::STR_FST_D},
                                "diagFastSpeed", StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_GRAY_LUT_TEST, &CrossPointSettings::grayLutTest,
                                {StrId::STR_GLT_A, StrId::STR_GLT_B, StrId::STR_GLT_C, StrId::STR_GLT_D}, "diagGrayLut",
                                StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_SCREEN_CHANGE_CLEAN, &CrossPointSettings::screenChangeClean,
                                {StrId::STR_STATE_OFF, StrId::STR_NIGHT_ONLY, StrId::STR_ALWAYS}, "screenChangeClean",
                                StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_WORD_SELECT_CLEAN, &CrossPointSettings::wordSelectClean,
                                {StrId::STR_LOOKUPS_5, StrId::STR_LOOKUPS_8, StrId::STR_LOOKUPS_15,
                                 StrId::STR_LOOKUPS_30, StrId::STR_PAGES_NEVER},
                                "wordSelectClean", StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_REFRESH_SCREEN_MODE, &CrossPointSettings::refreshScreenMode,
                                {StrId::STR_REFRESH_MODE_HALF, StrId::STR_REFRESH_MODE_FULL}, "refreshScreenModeV2",
                                StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Toggle(StrId::STR_SUNLIGHT_FADING_FIX, &CrossPointSettings::fadingFix, "fadingFix",
                                  StrId::STR_DISP_EINK));
  v.push_back(SettingInfo::Enum(StrId::STR_HIDE_BATTERY, &CrossPointSettings::hideBatteryPercentage,
                                {StrId::STR_NEVER, StrId::STR_IN_READER, StrId::STR_ALWAYS}, "hideBatteryPercentage",
                                StrId::STR_CAT_DISPLAY));
  v.push_back(SettingInfo::Enum(StrId::STR_UI_THEME, &CrossPointSettings::uiTheme, homeThemeValues(), "uiTheme",
                                StrId::STR_CAT_DISPLAY));
  v.push_back(
      SettingInfo::Enum(StrId::STR_DISPLAY_ORIENTATION, &CrossPointSettings::displayOrientation,
                        {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_INVERTED, StrId::STR_LANDSCAPE_CCW},
                        "displayOrientation", StrId::STR_CAT_DISPLAY));
#if FREEINK_CAP_FRONTLIGHT
  v.push_back(SettingInfo::Toggle(StrId::STR_RESTORE_LIGHT_ON_WAKE, &CrossPointSettings::frontlightRestoreOnWake,
                                  "frontlightRestoreOnWake", StrId::STR_CAT_DISPLAY));
#endif

  // --- Reader ---
  // Built-in font-family entry. Replaced per-call with a registry-aware version when SD fonts installed.
  v.push_back(SettingInfo::Enum(StrId::STR_FONT_FAMILY, &CrossPointSettings::fontFamily, {StrId::STR_NOTO_SANS},
                                "fontFamily", StrId::STR_CAT_READER)
                  .withTextSettings());
  // Placeholder: the selectable sizes depend on the active font family, so this
  // entry is always replaced by buildFontSizeSetting() below. It only fixes the
  // setting's position in the Reader category.
  v.push_back(
      SettingInfo::Enum(StrId::STR_FONT_SIZE, nullptr, {}, "fontSize", StrId::STR_CAT_READER).withTextSettings());
  // Placeholders (no SD families); replaced per-call with registry-aware versions.
  for (uint8_t slot = 0; slot < CrossPointSettings::BOOK_FONT_LANG_COUNT; slot++) {
    v.push_back(buildBookFontSetting(nullptr, slot));
  }
  // Last option = CrossPointSettings::DICT_FONT_MATCH_READER, the only way to get an SD
  // family in the definition viewer. It follows the reader's FAMILY only — the size below
  // still applies. The option count is load-bearing: fromJson() clamps ENUM values to
  // enumValues.size(), so dropping it would silently reset "Same as book".
  v.push_back(SettingInfo::Enum(StrId::STR_DICT_FONT_FAMILY, &CrossPointSettings::dictionaryFontFamily,
                                {StrId::STR_NOTO_SANS, StrId::STR_SAME_AS_BOOK}, "dictionaryFontFamilyV2",
                                StrId::STR_READER_DICTIONARY)
                  .withTextSettings());
  // Placeholder carrying the persisted range; replaced by buildDictFontSizeSetting() below.
  v.push_back(SettingInfo::Value(StrId::STR_DICT_FONT_SIZE, &CrossPointSettings::dictionaryFontPointSize,
                                 {CrossPointSettings::DICT_FONT_POINT_MIN, CrossPointSettings::DICT_FONT_POINT_MAX, 1},
                                 "dictionaryFontPointSize", StrId::STR_READER_DICTIONARY)
                  .withTextSettings());
  v.push_back(SettingInfo::Enum(StrId::STR_DICT_CHAR_SPACING, &CrossPointSettings::dictCharacterSpacing,
                                {StrId::STR_SPACING_MINUS_2, StrId::STR_SPACING_MINUS_1, StrId::STR_SPACING_ZERO,
                                 StrId::STR_SPACING_PLUS_1, StrId::STR_SPACING_PLUS_2, StrId::STR_SPACING_PLUS_3,
                                 StrId::STR_SPACING_PLUS_4, StrId::STR_SPACING_PLUS_5},
                                "dictCharacterSpacing", StrId::STR_READER_DICTIONARY)
                  .withTextSettings());
  // "lineHeight": fromJson() maps the older named-step keys (lineSpacing, V2, V3).
  v.push_back(SettingInfo::Enum(StrId::STR_LINE_SPACING, &CrossPointSettings::lineSpacing,
                                std::vector<StrId>(std::begin(LINE_SPACING_IDS), std::end(LINE_SPACING_IDS)),
                                "lineHeight", StrId::STR_CAT_READER)
                  .withTextSettings());
  v.push_back(SettingInfo::Value(StrId::STR_SCREEN_MARGIN, &CrossPointSettings::screenMargin,
                                 {CrossPointSettings::SCREEN_MARGIN_RAMP_START, CrossPointSettings::SCREEN_MARGIN_MAX,
                                  CrossPointSettings::SCREEN_MARGIN_STEP, CrossPointSettings::SCREEN_MARGIN_MIN},
                                 "screenMargin", StrId::STR_CAT_READER)
                  .withTextSettings());
  v.push_back(SettingInfo::Value(StrId::STR_WORD_SPACING, &CrossPointSettings::wordSpacing,
                                 {CrossPointSettings::WORD_SPACING_MIN, CrossPointSettings::WORD_SPACING_MAX,
                                  CrossPointSettings::WORD_SPACING_STEP},
                                 "wordSpacing", StrId::STR_CAT_READER)
                  .withTextSettings());
  // Stored 0..7, displayed -2..+5 px: an Enum row, so the picker labels carry the sign.
  v.push_back(SettingInfo::Enum(StrId::STR_CHARACTER_SPACING, &CrossPointSettings::characterSpacing,
                                {StrId::STR_SPACING_MINUS_2, StrId::STR_SPACING_MINUS_1, StrId::STR_SPACING_ZERO,
                                 StrId::STR_SPACING_PLUS_1, StrId::STR_SPACING_PLUS_2, StrId::STR_SPACING_PLUS_3,
                                 StrId::STR_SPACING_PLUS_4, StrId::STR_SPACING_PLUS_5},
                                "characterSpacing", StrId::STR_CAT_READER)
                  .withTextSettings());
#ifdef BOARD_HAS_PSRAM  // CROSSPOINT_VECTOR_FONTS: only TTF/OTF fonts can change weight
  // Stored 0..6, displayed -3..+3: an Enum row, so the picker labels carry the sign.
  v.push_back(SettingInfo::Enum(StrId::STR_TEXT_WEIGHT, &CrossPointSettings::textWeight,
                                {StrId::STR_TEXT_WEIGHT_MINUS_3, StrId::STR_TEXT_WEIGHT_MINUS_2,
                                 StrId::STR_TEXT_WEIGHT_MINUS_1, StrId::STR_NORMAL, StrId::STR_TEXT_WEIGHT_PLUS_1,
                                 StrId::STR_TEXT_WEIGHT_PLUS_2, StrId::STR_TEXT_WEIGHT_PLUS_3},
                                "textWeight", StrId::STR_CAT_READER)
                  .withTextSettings());
#endif
  v.push_back(SettingInfo::Enum(StrId::STR_PARA_ALIGNMENT, &CrossPointSettings::paragraphAlignment,
                                {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                                 StrId::STR_BOOK_S_STYLE},
                                "paragraphAlignment", StrId::STR_CAT_READER)
                  .withTextSettings());
  v.push_back(SettingInfo::Toggle(StrId::STR_EMBEDDED_STYLE, &CrossPointSettings::embeddedStyle, "embeddedStyle",
                                  StrId::STR_READER_TEXT)
                  .withTextSettings());
#ifdef BOARD_HAS_PSRAM  // CROSSPOINT_VECTOR_FONTS: embedded fonts load through FreeType
  v.push_back(
      SettingInfo::Enum(StrId::STR_PUBLISHER_FONTS, &CrossPointSettings::publisherFonts,
                        {StrId::STR_STATE_OFF, StrId::STR_PUBLISHER_FONTS_ACCENTS, StrId::STR_PUBLISHER_FONTS_ALL},
                        "publisherFonts", StrId::STR_READER_TEXT)
          .withTextSettings());
#endif
  v.push_back(SettingInfo::Toggle(StrId::STR_FOCUS_READING, &CrossPointSettings::focusReadingEnabled,
                                  "focusReadingEnabled", StrId::STR_READER_TEXT)
                  .withTextSettings());
  v.push_back(SettingInfo::Toggle(StrId::STR_HYPHENATION, &CrossPointSettings::hyphenationEnabled, "hyphenationEnabled",
                                  StrId::STR_READER_TEXT)
                  .withTextSettings());
  v.push_back(
      SettingInfo::Enum(StrId::STR_ORIENTATION, &CrossPointSettings::orientation,
                        {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_INVERTED, StrId::STR_LANDSCAPE_CCW},
                        "orientation", StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Toggle(StrId::STR_ROTATE_MANGA_PANELS, &CrossPointSettings::rotateMangaPanels,
                                  "rotateMangaPanels", StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Toggle(StrId::STR_REVERSE_MANGA_TURN, &CrossPointSettings::reversePageTurn,
                                  "reversePageTurn", StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Enum(StrId::STR_MANGA_GRAY, &CrossPointSettings::mangaGray,
                                {StrId::STR_MANGA_GRAY_FULL, StrId::STR_MANGA_GRAY_SOFT}, "mangaGray",
                                StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Toggle(StrId::STR_MANGA_PAGE_THUMBS, &CrossPointSettings::mangaPageThumbs, "mangaPageThumbs",
                                  StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Enum(StrId::STR_EXTRA_SPACING, &CrossPointSettings::paragraphSpacing,
                                {StrId::STR_STATE_OFF, StrId::STR_PARA_SPACING_ZERO, StrId::STR_SMALL,
                                 StrId::STR_NORMAL, StrId::STR_LARGE, StrId::STR_X_LARGE},
                                "paragraphSpacing", StrId::STR_READER_TEXT)
                  .withTextSettings());
  v.push_back(
      SettingInfo::Enum(StrId::STR_PARAGRAPH_INDENT, &CrossPointSettings::paragraphIndent,
                        {StrId::STR_BOOK, StrId::STR_STATE_OFF, StrId::STR_INDENT_1_SPACE, StrId::STR_INDENT_2_SPACES,
                         StrId::STR_INDENT_3_SPACES, StrId::STR_INDENT_4_SPACES, StrId::STR_INDENT_5_SPACES},
                        "paragraphIndent", StrId::STR_READER_TEXT)
          .withTextSettings());
  v.push_back(SettingInfo::Enum(StrId::STR_TEXT_AA, &CrossPointSettings::textAntiAliasing,
                                {StrId::STR_TEXT_AA_OFF, StrId::STR_TEXT_AA_ANTIALIASED, StrId::STR_TEXT_AA_SHARP},
                                "textAntiAliasing", StrId::STR_READER_TEXT)
                  .withTextSettings());
  // Toolbar is a touch-first overlay (tap targets, a drag scrub bar), so the
  // row is offered only where those work; button boards stay on the list.
  if (BoardConfig::hasTouch()) {
    v.push_back(SettingInfo::Enum(StrId::STR_READER_MENU_STYLE, &CrossPointSettings::readerMenuStyle,
                                  {StrId::STR_MENU_STYLE_LIST, StrId::STR_MENU_STYLE_TOOLBAR}, "readerMenuStyle",
                                  StrId::STR_READER_TEXT));
  }
  // How saved quotes are marked on the page. Deliberately not .withTextSettings(): a highlight
  // only exists where a quote was taken, so the Text Settings preview has nothing to show.
  v.push_back(SettingInfo::Enum(
      StrId::STR_QUOTE_STYLE, &CrossPointSettings::quoteHighlightStyle,
      {StrId::STR_QUOTE_STYLE_OFF, StrId::STR_QUOTE_STYLE_UNDERLINE, StrId::STR_QUOTE_STYLE_HIGHLIGHT},
      "quoteHighlightStyle", StrId::STR_READER_TEXT));
  // Words looked up in the dictionary are underlined on the page the lookup happened on. Same
  // reason as above for not being a Text Settings preview row: the mark only exists where a
  // word was actually looked up.
  v.push_back(SettingInfo::Toggle(StrId::STR_LOOKUP_UNDERLINE, &CrossPointSettings::lookupUnderline, "lookupUnderline",
                                  StrId::STR_READER_TEXT));
  v.push_back(SettingInfo::Toggle(StrId::STR_READING_SUMMARY, &CrossPointSettings::readingSummary, "readingSummary",
                                  StrId::STR_CAT_READER));
  v.push_back(SettingInfo::Value(StrId::STR_JUMP_BACK_PAGES, &CrossPointSettings::jumpBackPages,
                                 {CrossPointSettings::JUMP_BACK_PAGES_MIN, CrossPointSettings::JUMP_BACK_PAGES_MAX, 1},
                                 "jumpBackPages", StrId::STR_CAT_READER));
  // Night mode = inverted output polarity for the whole UI (ActivityManager resolves
  // the polarity per render). It lives with the reader settings because reading in the
  // dark is what it is for, not because its scope is reader-only.
  v.push_back(SettingInfo::Toggle(StrId::STR_NIGHT_MODE, &CrossPointSettings::screenInverted, "screenInverted",
                                  StrId::STR_READER_TEXT));
  // --- Reader > Dictionary sub-group (category STR_READER_DICTIONARY) ---
  // The dictionary rows are special-cased on Confirm (open DictionarySelectActivity); the
  // marker-by-dwell options are a device-only action row added in SettingsActivity. Placeholder
  // entries (no installed dictionaries); replaced per-call with registry-aware versions.
  v.push_back(buildDictLangSetting(nullptr, DictLang::Other));
  v.push_back(buildDictLangSetting(nullptr, DictLang::Japanese));
  v.push_back(buildDictLangSetting(nullptr, DictLang::Chinese));
  v.push_back(SettingInfo::Value(
      StrId::STR_LOOKUP_HIST_CAP, &CrossPointSettings::lookupHistoryCap,
      {CrossPointSettings::HIST_CAP_MIN, CrossPointSettings::HIST_CAP_UNLIMITED, CrossPointSettings::HIST_CAP_STEP},
      "lookupHistoryCap", StrId::STR_READER_DICTIONARY));
  // The three flashcard rows are edited on the device in Text Settings > Cards; inTextSettings
  // keeps them on the web settings page only.
  {
    SettingInfo recount = SettingInfo::Value(
        StrId::STR_FC_RECOUNT_WINDOW, &CrossPointSettings::flashcardRecountMins,
        {CrossPointSettings::FC_RECOUNT_MIN, CrossPointSettings::FC_RECOUNT_MAX, CrossPointSettings::FC_RECOUNT_STEP},
        "flashcardRecountMins", StrId::STR_READER_DICTIONARY);
    recount.inTextSettings = true;
    v.push_back(std::move(recount));
    SettingInfo interval =
        SettingInfo::Enum(StrId::STR_FC_INLINE_INTERVAL, &CrossPointSettings::flashcardInlineMinutesIdx,
                          {StrId::STR_STATE_OFF, StrId::STR_MIN_1, StrId::STR_MIN_5, StrId::STR_MIN_10,
                           StrId::STR_MIN_15, StrId::STR_MIN_20, StrId::STR_MIN_30},
                          "flashcardInlineMinutesIdx", StrId::STR_READER_DICTIONARY);
    interval.inTextSettings = true;
    v.push_back(std::move(interval));
    SettingInfo cards = SettingInfo::Enum(
        StrId::STR_FC_INLINE_CARDS, &CrossPointSettings::flashcardInlineCardsIdx,
        {StrId::STR_CARDS_1, StrId::STR_CARDS_2, StrId::STR_CARDS_3, StrId::STR_CARDS_5, StrId::STR_CARDS_10},
        "flashcardInlineCardsIdx", StrId::STR_READER_DICTIONARY);
    cards.inTextSettings = true;
    v.push_back(std::move(cards));
  }
  // flashcardCardStyle, flashcardSessionSizeIdx and flashcardLearningLimitIdx are NOT
  // registered here: they are chosen on the FlashcardReviewActivity overview and in Text
  // Settings > Cards. Hand-persisted in CrossPointSettings::toJson/fromJson.
  v.push_back(SettingInfo::Toggle(StrId::STR_DICT_FALLBACK, &CrossPointSettings::dictFallbackGroup, "dictFallbackGroup",
                                  StrId::STR_READER_DICTIONARY));
  {
    // Translate Page's target language; Custom reads gemini.lang.
    std::vector<StrId> labels;
    labels.reserve(translation::TARGET_LANGUAGE_COUNT + 1);
    for (const auto& lang : translation::TARGET_LANGUAGES) labels.push_back(lang.label);
    labels.push_back(StrId::STR_XLAT_LANG_CUSTOM);
    v.push_back(SettingInfo::Enum(StrId::STR_TRANSLATE_TO, &CrossPointSettings::translationTarget, std::move(labels),
                                  "translationTarget", StrId::STR_READER_DICTIONARY));
  }
  // --- Reader > Reading Tracking sub-group (category STR_READER_TRACKING) ---
  v.push_back(SettingInfo::Enum(
      StrId::STR_MIN_SESSION_FOR_STATS, &CrossPointSettings::minSessionMinutes,
      {StrId::STR_ALWAYS, StrId::STR_SEC_15, StrId::STR_SEC_30, StrId::STR_MIN_1, StrId::STR_MIN_2, StrId::STR_MIN_5},
      "minSessionMinutes", StrId::STR_READER_TRACKING));
  v.push_back(SettingInfo::Enum(
      StrId::STR_IDLE_PAGE_CAP, &CrossPointSettings::pageIdleCapSeconds,
      {StrId::STR_STATE_OFF, StrId::STR_SEC_15, StrId::STR_SEC_30, StrId::STR_SEC_45, StrId::STR_SEC_60},
      "pageIdleCapSeconds", StrId::STR_READER_TRACKING));
  v.push_back(SettingInfo::Enum(
      StrId::STR_PROGRESS_SAVE_INTERVAL, &CrossPointSettings::progressSaveIntervalIdx,
      {StrId::STR_PAGES_1, StrId::STR_PAGES_5, StrId::STR_PAGES_10, StrId::STR_PAGES_15, StrId::STR_PAGES_30},
      "progressSaveIntervalIdx", StrId::STR_READER_TRACKING));

  // --- Controls ---
  // Grouped by physical button family so related options sit together:
  //   Front buttons -> Side buttons -> Power -> Tilt.
  // On the device SettingsActivity splits these into Controls groups (controlsGroupOf).

  // Front buttons
  v.push_back(SettingInfo::Toggle(StrId::STR_FRONT_BTN_FOLLOW_ORIENTATION,
                                  &CrossPointSettings::frontButtonFollowOrientation, "frontButtonFollowOrientation",
                                  StrId::STR_CAT_CONTROLS));
  v.push_back(
      SettingInfo::Enum(StrId::STR_FRONT_LONG_PRESS_BEHAVIOR, &CrossPointSettings::longPressButtonBehavior,
                        {StrId::STR_LONG_PRESS_BEHAVIOR_OFF, StrId::STR_LONG_PRESS_BEHAVIOR_SKIP,
                         StrId::STR_LONG_PRESS_BEHAVIOR_ORIENTATION, StrId::STR_LONG_PRESS_BEHAVIOR_BOOKMARK_SYNC},
                        "longPressButtonBehavior", StrId::STR_CAT_CONTROLS));
  // What a long press runs: the Confirm hold in the reader, and the capacitive
  // Home key's hold on boards that have one — so "Reader Menu" is a real choice
  // there rather than a duplicate of the tap.
  // Offered on every board (not gated like STR_SHOW_READER_MENU): the persisted
  // bound lives in a constexpr table that cannot hold a board-conditional value,
  // and a gated list without a gated bound trips the CPSVFY verifier. On a
  // button board the extra entry is redundant, not broken.
  v.push_back(SettingInfo::Enum(
      StrId::STR_LONG_PRESS_MENU, &CrossPointSettings::holdConfirmAction,
      {StrId::STR_STATE_OFF, StrId::STR_HOLD_CONFIRM_BOOKMARK, StrId::STR_HOLD_CONFIRM_DICT, StrId::STR_KOSYNC,
       StrId::STR_HOLD_CONFIRM_READER_MENU, StrId::STR_HOLD_CONFIRM_REFRESH, StrId::STR_FOOTNOTES},
      "holdConfirmAction", StrId::STR_CAT_CONTROLS));

  // Side buttons
  v.push_back(SettingInfo::Enum(
      StrId::STR_SIDE_BTN_LAYOUT, &CrossPointSettings::sideButtonLayout,
      {StrId::STR_PREV_NEXT, StrId::STR_NEXT_PREV, StrId::STR_DISABLED, StrId::STR_NEXT_NEXT, StrId::STR_PREV_PREV},
      "sideButtonLayout", StrId::STR_CAT_CONTROLS));
  // Touch reader controls (#2481, split per direction by #3586). All three rows are
  // filtered out below on non-touch boards.
  v.push_back(SettingInfo::Toggle(StrId::STR_TOUCH_READER_CONTROLS, &CrossPointSettings::touchReaderControls,
                                  "touchReaderControls", StrId::STR_CAT_CONTROLS));
  v.push_back(SettingInfo::Enum(StrId::STR_NEXT_PAGE_GESTURE, &CrossPointSettings::pageTurnGesture,
                                {StrId::STR_TAP_AND_SWIPE, StrId::STR_TAP_ONLY, StrId::STR_SWIPE_ONLY,
                                 StrId::STR_INVERTED_TAP, StrId::STR_DISABLED},
                                "pageTurnGesture", StrId::STR_CAT_CONTROLS));
  v.push_back(SettingInfo::Enum(StrId::STR_PREV_PAGE_GESTURE, &CrossPointSettings::previousPageGesture,
                                {StrId::STR_TAP_AND_SWIPE, StrId::STR_TAP_ONLY, StrId::STR_SWIPE_ONLY,
                                 StrId::STR_INVERTED_TAP, StrId::STR_DISABLED},
                                "previousPageGesture", StrId::STR_CAT_CONTROLS));
  v.push_back(SettingInfo::Toggle(StrId::STR_SWAP_SIDE_BTN_CW, &CrossPointSettings::swapSideButtonsCW,
                                  "swapSideButtonsCW", StrId::STR_CAT_CONTROLS));
  v.push_back(
      SettingInfo::Enum(StrId::STR_SIDE_LONG_PRESS_BEHAVIOR, &CrossPointSettings::sideLongPressButtonBehavior,
                        {StrId::STR_LONG_PRESS_BEHAVIOR_OFF, StrId::STR_LONG_PRESS_BEHAVIOR_SKIP,
                         StrId::STR_LONG_PRESS_BEHAVIOR_ORIENTATION, StrId::STR_LONG_PRESS_BEHAVIOR_BOOKMARK_SYNC},
                        "sideLongPressButtonBehavior", StrId::STR_CAT_CONTROLS));

  // How the reader menu opens: off, centre-third tap, or bottom-edge up-swipe.
  // Removed below on boards without a Home key, where the tap is the only way
  // in and the bottom edge already belongs to the Home gesture. Persisted under
  // the legacy "tapForReaderMenu" key, so an old save's 0/1 keeps Off/Tap.
  v.push_back(SettingInfo::Enum(StrId::STR_SHOW_READER_MENU, &CrossPointSettings::showReaderMenu,
                                {StrId::STR_STATE_OFF, StrId::STR_STATE_TAP, StrId::STR_STATE_SWIPE_UP},
                                "tapForReaderMenu", StrId::STR_CAT_CONTROLS));

  // Power button (tiltPageTurn is inserted right after this row further below).
  // Confirm is offered only on touch boards: it exists for hardware whose front
  // buttons are absent (X4 Pro), and on a button board it would shadow the real
  // Confirm key.
#if FREEINK_CAP_TOUCH
  v.push_back(SettingInfo::Enum(StrId::STR_SHORT_PWR_BTN, &CrossPointSettings::shortPwrBtn,
                                {StrId::STR_IGNORE, StrId::STR_SLEEP, StrId::STR_PAGE_TURN, StrId::STR_FORCE_REFRESH,
                                 StrId::STR_FOOTNOTES, StrId::STR_CONFIRM, StrId::STR_GO_HOME_BUTTON},
                                "shortPwrBtn", StrId::STR_CAT_CONTROLS));
#else
  v.push_back(SettingInfo::Enum(StrId::STR_SHORT_PWR_BTN, &CrossPointSettings::shortPwrBtn,
                                {StrId::STR_IGNORE, StrId::STR_SLEEP, StrId::STR_PAGE_TURN, StrId::STR_FORCE_REFRESH,
                                 StrId::STR_FOOTNOTES, StrId::STR_GO_HOME_BUTTON},
                                "shortPwrBtn", StrId::STR_CAT_CONTROLS));
#endif
  // Erased below on Home-key boards other than X4 Pro and EEGO A4, whose key has its own double tap.
  v.push_back(SettingInfo::Enum(
      StrId::STR_DBL_CLICK_PWR, &CrossPointSettings::powerDoubleClickAction,
      std::vector<StrId>(std::begin(home_button::ACTION_LABELS), std::end(home_button::ACTION_LABELS)),
      "powerDoubleClickAction", StrId::STR_CAT_CONTROLS));
  // Reader only; erased with the row above on Home-key boards, which have no Back button.
  v.push_back(SettingInfo::Enum(
      StrId::STR_DBL_CLICK_BACK, &CrossPointSettings::backDoubleClickAction,
      std::vector<StrId>(std::begin(home_button::ACTION_LABELS), std::end(home_button::ACTION_LABELS)),
      "backDoubleClickAction", StrId::STR_CAT_CONTROLS));
  // Control Center tiles; erased below on boards without touch, where the panel has no grid.
  {
    // The warmth tile needs a warmth slider (erased below without one).
    static constexpr StrId kPanelTileRows[] = {StrId::STR_PANEL_TILE_1, StrId::STR_PANEL_TILE_2,
                                               StrId::STR_PANEL_TILE_3, StrId::STR_PANEL_TILE_4,
                                               StrId::STR_PANEL_TILE_5, StrId::STR_PANEL_TILE_WARMTH};
    static constexpr uint8_t CrossPointSettings::* kPanelTileFields[] = {
        &CrossPointSettings::panelTile1, &CrossPointSettings::panelTile2, &CrossPointSettings::panelTile3,
        &CrossPointSettings::panelTile4, &CrossPointSettings::panelTile5, &CrossPointSettings::panelTileWarmth};
    static constexpr const char* kPanelTileKeys[] = {"panelTile1", "panelTile2", "panelTile3",
                                                     "panelTile4", "panelTile5", "panelTileWarmth"};
    for (unsigned i = 0; i < std::size(kPanelTileRows); ++i) {
      v.push_back(SettingInfo::Enum(
          kPanelTileRows[i], kPanelTileFields[i],
          {StrId::STR_NIGHT_MODE, StrId::STR_FORCE_REFRESH, StrId::STR_ORIENTATION, StrId::STR_TOUCH_TOGGLE,
           StrId::STR_FOOTNOTES, StrId::STR_BOOKMARK_OPTION, StrId::STR_DICTIONARY, StrId::STR_KOSYNC,
           StrId::STR_HOLD_CONFIRM_READER_MENU, StrId::STR_TOGGLE_STATUS_BAR, StrId::STR_HOME_SHORTCUT,
           StrId::STR_TOGGLE_TOP_BAR, StrId::STR_NONE_OPT},
          kPanelTileKeys[i], StrId::STR_CAT_CONTROLS));
    }
  }
  // Erased below unless the QMI8658 IMU is present (X3). Pushed here rather than
  // inserted afterwards: insert() into a vector at capacity reallocates at 2x and
  // copies, which is the allocation pattern this list's reserve exists to avoid.
  v.push_back(SettingInfo::Enum(StrId::STR_TILT_PAGE_TURN, &CrossPointSettings::tiltPageTurn,
                                {StrId::STR_STATE_OFF, StrId::STR_NORMAL, StrId::STR_INVERTED}, "tiltPageTurn",
                                StrId::STR_CAT_CONTROLS));
  v.push_back(SettingInfo::Toggle(StrId::STR_BACK_SHORT_TO_FILE_BROWSER, &CrossPointSettings::backShortToFileBrowser,
                                  "backShortToFileBrowser", StrId::STR_CAT_CONTROLS));

  // --- System ---
  v.push_back(SettingInfo::Value(
      StrId::STR_TIME_TO_SLEEP, &CrossPointSettings::sleepTimeoutMinutes,
      {CrossPointSettings::MIN_SLEEP_TIMEOUT_MINUTES, CrossPointSettings::MAX_SLEEP_TIMEOUT_MINUTES, 1},
      "sleepTimeoutMinutes", StrId::STR_CAT_SYSTEM));
  // --- Connectivity > Sync Prompts sub-group (category STR_SYS_SYNC_PROMPTS) ---
  // KOReader sync-before-sleep / sync-before-reading prompts: master toggles + shared
  // reading-minutes-since-last-sync threshold.
  v.push_back(SettingInfo::Toggle(StrId::STR_SYNC_PROMPT_ON_SLEEP, &CrossPointSettings::syncPromptOnSleep,
                                  "syncPromptOnSleep", StrId::STR_SYS_SYNC_PROMPTS));
  v.push_back(SettingInfo::Toggle(StrId::STR_SYNC_PROMPT_ON_OPEN, &CrossPointSettings::syncPromptOnOpen,
                                  "syncPromptOnOpen", StrId::STR_SYS_SYNC_PROMPTS));
  v.push_back(SettingInfo::Enum(StrId::STR_SYNC_PROMPT_MINUTES, &CrossPointSettings::syncPromptMinutesIdx,
                                {StrId::STR_MIN_3, StrId::STR_MIN_5, StrId::STR_MIN_10, StrId::STR_MIN_15,
                                 StrId::STR_MIN_20, StrId::STR_MIN_25, StrId::STR_MIN_30},
                                "syncPromptMinutesIdx", StrId::STR_SYS_SYNC_PROMPTS));
  // --- Library & Storage section (category STR_SYS_LIBRARY; + Clear Cache action) ---
  v.push_back(SettingInfo::Toggle(StrId::STR_SHOW_HIDDEN_FILES, &CrossPointSettings::showHiddenFiles, "showHiddenFiles",
                                  StrId::STR_SYS_LIBRARY));
  v.push_back(SettingInfo::Toggle(StrId::STR_SHOW_FILE_EXTENSIONS, &CrossPointSettings::showFileExtensions,
                                  "showFileExtensions", StrId::STR_SYS_LIBRARY));
  v.push_back(SettingInfo::Toggle(StrId::STR_REMOVE_READ_FROM_RECENTS, &CrossPointSettings::removeReadBooksFromRecents,
                                  "removeReadBooksFromRecents", StrId::STR_SYS_LIBRARY));
  v.push_back(SettingInfo::Enum(StrId::STR_RECENT_BOOKS_VIEW, &CrossPointSettings::recentBooksView,
                                {StrId::STR_VIEW_LIST, StrId::STR_VIEW_SHELF_2, StrId::STR_VIEW_SHELF_3},
                                "recentBooksView", StrId::STR_SYS_LIBRARY));
  v.push_back(SettingInfo::Toggle(StrId::STR_MOVE_FINISHED_TO_READ, &CrossPointSettings::moveFinishedToReadFolder,
                                  "moveFinishedToReadFolder", StrId::STR_SYS_LIBRARY));
  v.push_back(SettingInfo::Toggle(StrId::STR_SD_LOGGING, &CrossPointSettings::sdCardLogging, "sdCardLogging",
                                  StrId::STR_SYS_LIBRARY));
  // OPDS download filename format: persisted + web-exposed, category-less so it is hidden
  // from the on-device Settings screen (cycled from the OPDS server list). Downloads use
  // this branch's per-server folder model, so no global download-folder setting is added. (#2571)
  v.push_back(SettingInfo::Enum(
      StrId::STR_OPDS_FILENAME_FORMAT, &CrossPointSettings::opdsFilenameFormat,
      {StrId::STR_FMT_AUTHOR_TITLE, StrId::STR_FMT_TITLE_AUTHOR, StrId::STR_FMT_TITLE, StrId::STR_FMT_SERVER_FILENAME},
      "opdsFilenameFormat"));

  // --- KOReader Sync (web-only, uses KOReaderCredentialStore) ---
  v.push_back(SettingInfo::DynamicString(
      StrId::STR_KOREADER_USERNAME, [] { return KOREADER_STORE.getUsername(); },
      [](const std::string& v) {
        KOREADER_STORE.setCredentials(v, KOREADER_STORE.getPassword());
        KOREADER_STORE.saveToFile();
      },
      "koUsername", StrId::STR_KOREADER_SYNC));
  v.push_back(SettingInfo::DynamicString(
                  StrId::STR_KOREADER_PASSWORD, [] { return KOREADER_STORE.getPassword(); },
                  [](const std::string& v) {
                    KOREADER_STORE.setCredentials(KOREADER_STORE.getUsername(), v);
                    KOREADER_STORE.saveToFile();
                  },
                  "koPassword", StrId::STR_KOREADER_SYNC)
                  .withObfuscated());
  v.push_back(SettingInfo::DynamicString(
      StrId::STR_SYNC_SERVER_URL, [] { return KOREADER_STORE.getServerUrl(); },
      [](const std::string& v) {
        KOREADER_STORE.setServerUrl(v);
        KOREADER_STORE.saveToFile();
      },
      "koServerUrl", StrId::STR_KOREADER_SYNC));
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_DOCUMENT_MATCHING, {StrId::STR_FILENAME, StrId::STR_BINARY},
      [] { return static_cast<uint8_t>(KOREADER_STORE.getMatchMethod()); },
      [](uint8_t v) {
        KOREADER_STORE.setMatchMethod(static_cast<DocumentMatchMethod>(v));
        KOREADER_STORE.saveToFile();
      },
      "koMatchMethod", StrId::STR_KOREADER_SYNC));
  // Send document metadata with progress sync (#1820); per-server, applies to the active server.
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_SEND_METADATA, {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
      [] { return static_cast<uint8_t>(KOREADER_STORE.getSendMetadata()); },
      [](uint8_t v) {
        KOREADER_STORE.setSendMetadata(v != 0);
        KOREADER_STORE.saveToFile();
      },
      "koSendMetadata", StrId::STR_KOREADER_SYNC));
  // Sync behavior (#2192); per-server, applies to the active server. Order matches the enum:
  // 0 = Ask every time, 1 = Smart sync.
  v.push_back(SettingInfo::DynamicEnum(
      StrId::STR_SYNC_BEHAVIOR, {StrId::STR_ASK_EVERY_TIME, StrId::STR_SMART_SYNC},
      [] { return static_cast<uint8_t>(KOREADER_STORE.getSyncBehavior()); },
      [](uint8_t v) {
        KOREADER_STORE.setSyncBehavior(static_cast<KOReaderSyncBehavior>(v));
        KOREADER_STORE.saveToFile();
      },
      "koSyncBehavior", StrId::STR_KOREADER_SYNC));

  // --- Status Bar Settings (web-only, uses StatusBarSettingsActivity) ---
  v.push_back(SettingInfo::Enum(StrId::STR_XTC_STATUS_BAR, &CrossPointSettings::xtcStatusBarMode,
                                {StrId::STR_HIDE, StrId::STR_BOTTOM, StrId::STR_TOP}, "xtcStatusBarMode",
                                StrId::STR_CUSTOMISE_STATUS_BAR));
  // Clock entries (persistence + web settings; the device UI is ClockSettingsActivity
  // under System settings).
  // LEGACY: retired quarter-hour UTC offset (biased by 48). Persisted so
  // timezones::activeIndex() can migrate it into clockTimezone.
  v.push_back(SettingInfo::Value(StrId::STR_CLOCK, &CrossPointSettings::clockUtcOffsetQ, {0, 104, 1}, "clockUtcOffsetQ",
                                 StrId::STR_CUSTOMISE_STATUS_BAR));
  v.push_back(SettingInfo::Enum(StrId::STR_CLOCK_FORMAT, &CrossPointSettings::clockFormat,
                                {StrId::STR_CLOCK_FORMAT_24H, StrId::STR_CLOCK_FORMAT_12H}, "clockFormat",
                                StrId::STR_CUSTOMISE_STATUS_BAR));
  v.push_back(SettingInfo::Enum(
      StrId::STR_CLOCK_SEPARATOR, &CrossPointSettings::clockSeparator,
      {StrId::STR_CLOCK_SEPARATOR_NONE, StrId::STR_CLOCK_SEPARATOR_THIN, StrId::STR_CLOCK_SEPARATOR_SPACE},
      "clockSeparator", StrId::STR_CUSTOMISE_STATUS_BAR));
  // Index into the append-only table in src/util/Timezones.cpp; 255 = unset.
  v.push_back(SettingInfo::Value(StrId::STR_TIMEZONE, &CrossPointSettings::clockTimezone, {0, 255, 1}, "clockTimezone",
                                 StrId::STR_CUSTOMISE_STATUS_BAR));
  v.push_back(SettingInfo::Enum(StrId::STR_CLOCK_DST, &CrossPointSettings::clockDst,
                                {StrId::STR_CLOCK_DST_AUTO, StrId::STR_STATE_ON, StrId::STR_STATE_OFF}, "clockDst",
                                StrId::STR_CUSTOMISE_STATUS_BAR));
  // Persistence flag for NTP debounce. Resetting from the web UI forces a re-sync
  // on next WiFi connect, which is useful when crossing time zones.
  v.push_back(SettingInfo::Toggle(StrId::STR_CLOCK_SYNCED, &CrossPointSettings::clockHasBeenSynced,
                                  "clockHasBeenSynced", StrId::STR_CUSTOMISE_STATUS_BAR));
  // How stale a sync may get before the next WiFi connection refreshes it. Only consulted on
  // boards with a battery-backed RTC; without one the clock dies with every deep sleep and is
  // re-synced on validity instead (util/ClockSyncPolicy.h).
  v.push_back(SettingInfo::Enum(
      StrId::STR_CLOCK_RESYNC_EVERY, &CrossPointSettings::clockResyncDays,
      {StrId::STR_CLOCK_RESYNC_1D, StrId::STR_CLOCK_RESYNC_3D, StrId::STR_CLOCK_RESYNC_7D, StrId::STR_CLOCK_RESYNC_15D},
      "clockResyncDays", StrId::STR_CUSTOMISE_STATUS_BAR));
  // Date display (needs a clock: X3 DS3231 RTC, or X4 NTP over WiFi)
  v.push_back(
      SettingInfo::Enum(StrId::STR_DATE_FORMAT, &CrossPointSettings::dateFormat,
                        {StrId::STR_DATE_FMT_0, StrId::STR_DATE_FMT_1, StrId::STR_DATE_FMT_2, StrId::STR_DATE_FMT_3},
                        "dateFormat", StrId::STR_CUSTOMISE_STATUS_BAR));
  // Home top bar clock/date (independent from reader status bar)
  v.push_back(
      SettingInfo::Enum(StrId::STR_DATE_FORMAT, &CrossPointSettings::homeTopBarDateFormat,
                        {StrId::STR_DATE_FMT_0, StrId::STR_DATE_FMT_1, StrId::STR_DATE_FMT_2, StrId::STR_DATE_FMT_3},
                        "homeTopBarDateFormat", StrId::STR_CUSTOMISE_TOP_BAR));
  // Header band on every screen but Home. Off collapses the band and reclaims its height.
  v.push_back(SettingInfo::Toggle(StrId::STR_TOP_BAR_OTHER_SCREENS, &CrossPointSettings::topBarOtherScreens,
                                  "topBarOtherScreens", StrId::STR_CUSTOMISE_TOP_BAR));

#if FREEINK_CAP_FRONTLIGHT
  // Frontlight quick-panel state: the swipe panel owns it on the device. Its category is a
  // web card only; SettingsActivity buckets just the top-level categories, so the device
  // Settings screen leaves it out.
  v.push_back(SettingInfo::Value(StrId::STR_BRIGHTNESS, &CrossPointSettings::frontlightBrightness, {0, 100, 5},
                                 "frontlightBrightness", StrId::STR_FRONTLIGHT));
#if FREEINK_CAP_WARMLIGHT
  v.push_back(SettingInfo::Value(StrId::STR_WARMTH, &CrossPointSettings::frontlightWarmth, {0, 100, 5},
                                 "frontlightWarmth", StrId::STR_FRONTLIGHT));
#endif
  v.push_back(SettingInfo::Toggle(StrId::STR_FRONTLIGHT, &CrossPointSettings::frontlightOn, "frontlightOn",
                                  StrId::STR_FRONTLIGHT));
#endif

  // Home-key gestures. Built with this fork's vector-backed Enum rather than upstream's
  // StaticEnum/span, which would mean threading a second representation through every
  // SettingInfo consumer.
  if (dictRegistry && BoardConfig::hasHomeKey()) {
    const std::vector<StrId> actions(std::begin(home_button::ACTION_LABELS), std::end(home_button::ACTION_LABELS));
    for (unsigned i = 0; i < 3; ++i) {
      v.push_back(SettingInfo::Enum(home_button::GESTURE_LABELS[i], home_button::FIELDS[i], actions,
                                    home_button::KEYS[i], StrId::STR_CAT_CONTROLS));
    }
  }
}

// The whole list as a vector, for the settings screen and the persistence cross-check.
//
// Rebuilt on each call rather than cached in a static, so its ~10-12 KB of SettingInfo entries
// is not held resident while reading (where RAM is tightest) — it only lives for the duration of
// a settings render or check, all of which are off the render loop.
inline std::vector<SettingInfo> getSettingsList(const SdCardFontRegistry* registry = nullptr,
                                                const DictionaryRegistry* dictRegistry = nullptr) {
  std::vector<SettingInfo> v;
  // Must be >= the number of entries produced. It was 60 against 74 entries, so every call
  // allocated 60 x sizeof(SettingInfo), then reallocated to 120 while still holding the first
  // block — two contiguous allocations and a copy where one would do. The 8640-byte growth
  // allocation is what aborted (and rebooted the device) when settings were saved at low heap;
  // see SettingsPersistence.h. Keep headroom above the real count.
  //
  // Derived, not guessed: 110 push_back sites in forEachSetting. One is the Home-key loop
  // (3 rows), one the 6-row Control Center tile loop, and the two shortPwrBtn branches never
  // both compile, plus the 3-row book-font loop, so at most 119 rows. 124 keeps headroom.
  constexpr size_t kSettingCount = 124;
  v.reserve(kSettingCount);
  forEachSetting(registry, dictRegistry,
                 SettingSink{&v, [](void* ctx, SettingInfo&& s) {
                               static_cast<std::vector<SettingInfo>*>(ctx)->push_back(std::move(s));
                             }});
  return v;
}
