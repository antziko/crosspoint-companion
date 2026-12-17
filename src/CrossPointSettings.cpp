#include "CrossPointSettings.h"

#include <BoardConfig.h>
#include <Epub/OtherLanguage.h>
#include <I18n.h>
#include <Logging.h>
#include <SdDebugLog.h>
#include <VectorFontSupport.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#include "I18nKeys.h"
#include "ReaderFontSizes.h"
#include "ReaderLineSpacing.h"
#include "SettingsPersistence.h"
#include "fontIds.h"
#include "util/PluginLocations.h"

// Old defaults migrate to the new defaults, and a full old bar keeps its progress readouts.
static_assert([] {
  LegacyStatusBarSettings old;
  old.frontlight = true;
  const auto bar = migrateBottomStatusBar(old);
  return bar.slots[0] == ReaderStatusBarItem::PageMarks && bar.slots[1] == ReaderStatusBarItem::Battery &&
         bar.slots[2] == ReaderStatusBarItem::Light && bar.slots[3] == ReaderStatusBarItem::ChapterTitle &&
         bar.slots[4] == ReaderStatusBarItem::ChapterPageCount && bar.slots[5] == ReaderStatusBarItem::BookProgress &&
         bar.slots[6] == ReaderStatusBarItem::Empty;
}());
static_assert([] {
  LegacyStatusBarSettings old;
  old.clock = 1;
  old.date = true;
  const auto bar = migrateBottomStatusBar(old);
  return bar.slots[4] == ReaderStatusBarItem::Clock && bar.slots[5] == ReaderStatusBarItem::ChapterPageCount &&
         bar.slots[6] == ReaderStatusBarItem::BookProgress && !bar.contains(ReaderStatusBarItem::Date);
}());
static_assert(migrateHeaderStatusBar(LegacyStatusBarSettings{}).slots == HeaderStatusBarConfig{}.slots);

namespace {

// The per-item status-bar toggles the slot bars replaced. A file older still carries only the
// single combined `statusBar` enum, which maps onto those toggles first.
LegacyStatusBarSettings readLegacyStatusBarSettings(JsonVariantConst doc) {
  LegacyStatusBarSettings old;
  if (doc["statusBarChapterPageCount"].isNull()) {
    switch (static_cast<CrossPointSettings::STATUS_BAR_MODE>(doc["statusBar"] | uint8_t{CrossPointSettings::FULL})) {
      case CrossPointSettings::NONE:
        old = {false, false, CrossPointSettings::HIDE_PROGRESS, 1, CrossPointSettings::HIDE_TITLE, false};
        break;
      case CrossPointSettings::NO_PROGRESS:
        old = {false, false, CrossPointSettings::HIDE_PROGRESS, 1, CrossPointSettings::CHAPTER_TITLE, true};
        break;
      case CrossPointSettings::BOOK_PROGRESS_BAR:
        old = {true, false, CrossPointSettings::BOOK_PROGRESS, 1, CrossPointSettings::CHAPTER_TITLE, true};
        break;
      case CrossPointSettings::ONLY_BOOK_PROGRESS_BAR:
        old = {true, false, CrossPointSettings::BOOK_PROGRESS, 1, CrossPointSettings::HIDE_TITLE, false};
        break;
      case CrossPointSettings::CHAPTER_PROGRESS_BAR:
        old = {false, true, CrossPointSettings::CHAPTER_PROGRESS, 1, CrossPointSettings::CHAPTER_TITLE, true};
        break;
      case CrossPointSettings::FULL:
      default:
        old = {true, true, CrossPointSettings::HIDE_PROGRESS, 1, CrossPointSettings::CHAPTER_TITLE, true};
        break;
    }
  } else {
    const auto choice = [&doc](const char* key, const uint8_t count, const uint8_t fallback) {
      const uint8_t v = doc[key] | fallback;
      return v < count ? v : fallback;
    };
    old.chapterPageCount = choice("statusBarChapterPageCount", 2, 1) != 0;
    old.bookProgressPercentage = choice("statusBarBookProgressPercentage", 2, 1) != 0;
    old.progressBar = choice("statusBarProgressBar", CrossPointSettings::STATUS_BAR_PROGRESS_BAR_COUNT,
                             CrossPointSettings::HIDE_PROGRESS);
    old.progressBarThickness =
        choice("statusBarProgressBarThickness", CrossPointSettings::STATUS_BAR_PROGRESS_BAR_THICKNESS_COUNT,
               CrossPointSettings::PROGRESS_BAR_NORMAL);
    old.title = choice("statusBarTitle", CrossPointSettings::STATUS_BAR_TITLE_COUNT, CrossPointSettings::CHAPTER_TITLE);
    old.battery = choice("statusBarBattery", 2, 1) != 0;
  }
  old.clock = doc["statusBarClock"] | uint8_t{0};
  if (old.clock > 2) old.clock = 0;
  old.date = (doc["statusBarDate"] | uint8_t{0}) != 0;
#if FREEINK_CAP_FRONTLIGHT
  old.frontlight = true;
#endif
  old.homeClock = (doc["homeTopBarClock"] | uint8_t{0}) != 0;
  old.homeDate = (doc["homeTopBarDate"] | uint8_t{0}) != 0;
  old.headerClock = (doc["clockShowHeader"] | uint8_t{0}) != 0;
  return old;
}

void writeReaderStatusBar(JsonObject target, const ReaderStatusBarConfig& config) {
  JsonArray slots = target["slots"].to<JsonArray>();
  for (const auto item : config.slots) slots.add(static_cast<uint8_t>(item));
  target["progressBar"] = config.progressBar;
  target["thickness"] = config.progressBarThickness;
  target["textSize"] = config.textSize;
  target["font"] = config.font;
  target["hidden"] = config.hidden;
}

// Keeps every valid field of a stored bar; returns false when anything had to be repaired.
bool readReaderStatusBar(JsonVariantConst source, ReaderStatusBarConfig& config) {
  bool clean = true;
  const JsonArrayConst slots = source["slots"].as<JsonArrayConst>();
  if (slots.size() == ReaderStatusBarConfig::SLOT_COUNT) {
    for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
      const int item = slots[i] | -1;
      if (validReaderStatusBarItem(item)) {
        config.slots[i] = static_cast<ReaderStatusBarItem>(item);
      } else {
        config.slots[i] = ReaderStatusBarItem::Empty;
        clean = false;
      }
    }
  } else {
    clean = false;
  }
  const int progress = source["progressBar"] | -1;
  if (progress >= 0 && progress < CrossPointSettings::STATUS_BAR_PROGRESS_BAR_COUNT) {
    config.progressBar = static_cast<uint8_t>(progress);
  } else {
    clean = false;
  }
  const int thickness = source["thickness"] | -1;
  if (thickness >= 0 && thickness < CrossPointSettings::STATUS_BAR_PROGRESS_BAR_THICKNESS_COUNT) {
    config.progressBarThickness = static_cast<uint8_t>(thickness);
  } else {
    clean = false;
  }
  // Absent in files written before the setting: the default, with no resave.
  const int textSize = source["textSize"] | static_cast<int>(ReaderStatusBarConfig::DEFAULT_TEXT_SIZE);
  if (ReaderStatusBarConfig::validTextSize(textSize)) {
    config.textSize = static_cast<uint8_t>(textSize);
  } else {
    config.textSize = ReaderStatusBarConfig::DEFAULT_TEXT_SIZE;
    clean = false;
  }
  // Absent in files written before the setting: the UI font, with no resave.
  const int font = source["font"] | static_cast<int>(ReaderStatusBarConfig::FONT_UI);
  if (font == ReaderStatusBarConfig::FONT_UI || font == ReaderStatusBarConfig::FONT_BOOK) {
    config.font = static_cast<uint8_t>(font);
  } else {
    config.font = ReaderStatusBarConfig::FONT_UI;
    clean = false;
  }
  config.hidden = source["hidden"] | false;
  return clean;
}

}  // namespace

namespace {
// Reset a logical->hardware quad to factory order if any two roles collide.
void validateFrontButtonQuad(uint8_t& back, uint8_t& confirm, uint8_t& left, uint8_t& right) {
  const uint8_t mapping[] = {back, confirm, left, right};
  for (size_t i = 0; i < 4; i++) {
    for (size_t j = i + 1; j < 4; j++) {
      if (mapping[i] == mapping[j]) {
        back = CrossPointSettings::FRONT_HW_BACK;
        confirm = CrossPointSettings::FRONT_HW_CONFIRM;
        left = CrossPointSettings::FRONT_HW_LEFT;
        right = CrossPointSettings::FRONT_HW_RIGHT;
        return;
      }
    }
  }
}
}  // namespace

void CrossPointSettings::validateFrontButtonMapping(CrossPointSettings& settings) {
  validateFrontButtonQuad(settings.frontButtonBack, settings.frontButtonConfirm, settings.frontButtonLeft,
                          settings.frontButtonRight);
  validateFrontButtonQuad(settings.frontButtonBackCW, settings.frontButtonConfirmCW, settings.frontButtonLeftCW,
                          settings.frontButtonRightCW);
}

uint8_t CrossPointSettings::sleepTimeoutEnumToMinutes(const uint8_t legacyValue) {
  switch (legacyValue) {
    case SLEEP_1_MIN:
      return 1;
    case SLEEP_5_MIN:
      return 5;
    case SLEEP_15_MIN:
      return 15;
    case SLEEP_30_MIN:
      return 30;
    case SLEEP_10_MIN:
    default:
      return 10;
  }
}

bool CrossPointSettings::saveToFile() const {
  // Apply the logging toggle live on every persist (device toggle, web API) so the
  // SD-debug master switch tracks the setting without a reboot, then delegate the
  // actual JSON write (and /.crosspoint creation) to the PersistableStore base.
  SdDebugLog::setMasterEnabled(sdCardLogging != 0);
  return PersistableStore<CrossPointSettings>::saveToFile();
}

void CrossPointSettings::toJson(JsonDocument& doc) const {
  const CrossPointSettings& s = *this;

  // Walks the constexpr table in SettingsPersistence.h rather than getSettingsList(), which
  // builds ~5.8 KB of SettingInfo on the heap — a contiguous allocation that aborts (and so
  // reboots) when a save lands at low heap. See the header for the full rationale.
  for (const PersistedU8& p : kPersistedSettings) {
    doc[p.key] = s.*(p.ptr);
  }

  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  doc["frontButtonBack"] = s.frontButtonBack;
  doc["frontButtonConfirm"] = s.frontButtonConfirm;
  doc["frontButtonLeft"] = s.frontButtonLeft;
  doc["frontButtonRight"] = s.frontButtonRight;
  // LandscapeCW front button override — managed by RemapFrontButtonsCW sub-activity.
  doc["frontButtonBackCW"] = s.frontButtonBackCW;
  doc["frontButtonConfirmCW"] = s.frontButtonConfirmCW;
  doc["frontButtonLeftCW"] = s.frontButtonLeftCW;
  doc["frontButtonRightCW"] = s.frontButtonRightCW;
  // Font family and size — both use dynamic getter/setters in SettingsList (the
  // option lists depend on the SD font registry), so the generic loop skips them.
  doc["fontFamily"] = STORED_NOTOSANS;
  doc["fontSize"] = s.fontPointSize;
  // SD card font family name — not in SettingsList, save manually.
  if (s.sdFontFamilyName[0] != '\0') {
    doc["sdFontFamilyName"] = s.sdFontFamilyName;
  }
  if (s.uiFontFamilyName[0] != '\0') doc["uiFontFamilyName"] = s.uiFontFamilyName;
  // Pinned-font set (Font Family picker) — newline-separated keys, save manually.
  if (s.pinnedFonts[0] != '\0') {
    doc["pinnedFonts"] = s.pinnedFonts;
  }
  for (int i = 0; i < BOOK_FONT_LANG_COUNT; i++) {
    if (s.bookLangFont[i][0] != '\0') doc[BOOK_FONT_JSON_KEYS[i]] = s.bookLangFont[i];
  }

  // Dictionary marker-by-dwell — device-only (inline rows in the Reader > Dictionary
  // sub-screen), persisted here by explicit fields rather than a SettingInfo key, so the
  // generic loop doesn't see it. Persist manually.
  doc["dictMarkerDwellEnabled"] = s.dictMarkerDwellEnabled;
  doc["dictMarkerT1Idx"] = s.dictMarkerT1Idx;
  doc["dictMarkerT2Idx"] = s.dictMarkerT2Idx;
  doc["dictInlineGlossEnabled"] = s.dictInlineGlossEnabled;
  // Text Settings > Dictionary tab globals (device-only, index-coded so 0 is the fallback).
  doc["dictLineSpacingIdx"] = s.dictLineSpacingIdx;
  doc["otherDictFontPointSize"] = s.otherDictFontPointSize;
  doc["otherDictLineSpacingIdx"] = s.otherDictLineSpacingIdx;
  doc["otherDictCharSpacingIdx"] = s.otherDictCharSpacingIdx;
  doc["dictParaSpacing"] = s.dictParaSpacing;
  doc["otherDictParaSpacingIdx"] = s.otherDictParaSpacingIdx;
  doc["cardFontPointSize"] = s.cardFontPointSize;
  doc["cardLineSpacingIdx"] = s.cardLineSpacingIdx;
  doc["cardCharSpacingIdx"] = s.cardCharSpacingIdx;
  doc["cardOtherFontPointSize"] = s.cardOtherFontPointSize;
  doc["swapWordSelectAxes"] = s.swapWordSelectAxes;
  doc["langVertical"] = s.langVertical;
  doc["langFurigana"] = s.langFurigana;
  doc["langFuriganaSize"] = s.langFuriganaSize;
  doc["otherLangPercent"] = s.otherLangPercent;
  doc["otherLangLineSpacingIdx"] = s.otherLangLineSpacingIdx;
  doc["otherLangCharSpacingIdx"] = s.otherLangCharSpacingIdx;
  doc["otherLangParaSpacingIdx"] = s.otherLangParaSpacingIdx;

  // Flashcard style, session size, Learning limit — not in SettingsList.
  doc["flashcardCardStyle"] = s.flashcardCardStyle;
  doc["flashcardSessionSizeIdx"] = s.flashcardSessionSizeIdx;
  doc["flashcardLearningLimitIdx"] = s.flashcardLearningLimitIdx;
  doc["flashcardTodayWordsIdx"] = s.flashcardTodayWordsIdx;
  doc["flashcardAskOnOpen"] = s.flashcardAskOnOpen;
  doc["flashcardAskAgainIdx"] = s.flashcardAskAgainIdx;

  // Language — managed by LanguageSelectActivity, not in SettingsList. Stored as ISO code
  // string ("EN", "DE", ...) for stability across enum reorders.
  doc["language"] = (s.language < getLanguageCount()) ? LANGUAGE_CODES[s.language] : "EN";

  // A uint16_t mask, so it does not fit the uint8_t generic loop. Omitted while
  // unconfigured, so the default keeps following the UI language.
  if (s.keyboardLayouts != 0) {
    doc["keyboardLayouts"] = s.keyboardLayouts;
  }

  // A uint32_t epoch, likewise outside the uint8_t table. Omitted until a sync has
  // actually happened, so an untouched file stays free of a meaningless zero.
  if (s.clockLastSyncEpoch != 0) {
    doc["clockLastSyncEpoch"] = s.clockLastSyncEpoch;
  }

  JsonObject bars = doc["readerStatusBars"].to<JsonObject>();
  writeReaderStatusBar(bars["top"].to<JsonObject>(), s.topStatusBar);
  writeReaderStatusBar(bars["bottom"].to<JsonObject>(), s.bottomStatusBar);
  JsonArray header = doc["headerStatusBar"].to<JsonArray>();
  for (const auto item : s.headerStatusBar.slots) header.add(static_cast<uint8_t>(item));
}

bool CrossPointSettings::imagesBwDiffers() {
  const auto board = BoardConfig::ACTIVE.board;
  return board != BoardConfig::Board::XteinkX3 && board != BoardConfig::Board::XteinkX3Uc8279;
}

bool CrossPointSettings::fromJson(JsonVariantConst doc) {
  CrossPointSettings& s = *this;
  bool needsResave = false;

  auto clamp = [](uint8_t val, uint8_t maxVal, uint8_t def) -> uint8_t { return val < maxVal ? val : def; };

  // Mirrors toJson(): walks the constexpr table, not getSettingsList(). The clamps below
  // reproduce what the SettingInfo loop applied per SettingType — VALUE sliders clamp into
  // their range, TOGGLE/ENUM fall back to the field's struct-initializer default, which is
  // what keeps sentinel values (minSessionMinutes' MIN_SESSION_USE_GLOBAL) intact instead of
  // folding them onto a bound.
  for (const PersistedU8& p : kPersistedSettings) {
    const uint8_t fieldDefault = s.*(p.ptr);  // struct-initializer default, read before overwrite
    uint8_t v = doc[p.key] | fieldDefault;
    if (p.clampToRange) {
      if (v < p.lo)
        v = p.lo;
      else if (v > p.hi)
        v = p.hi;
    } else if (v < p.lo || v > p.hi) {
      v = fieldDefault;
    }
    s.*(p.ptr) = v;
  }

  // The frontlight double click was its own toggle; it is now powerDoubleClickAction's
  // ToggleFrontlight. On (the old default) took the double click whatever the action said, so
  // it maps to ToggleFrontlight on the boards that had the gesture.
  if (doc["doubleClickPwrLight"].is<uint8_t>()) {
    if (doc["doubleClickPwrLight"].as<uint8_t>() != 0 && (BoardConfig::isX4Pro() || BoardConfig::isEegoA4())) {
      s.powerDoubleClickAction = static_cast<uint8_t>(HomeButtonAction::ToggleFrontlight);
    } else if (doc["powerDoubleClickAction"].isNull()) {
      s.powerDoubleClickAction = static_cast<uint8_t>(HomeButtonAction::Ignore);  // undo setup()'s seed
    }
    needsResave = true;
  }

  // Plugin System did not exist in older settings files. Preserve the behavior
  // of users who already have SD plugins installed, while keeping the new
  // default disabled on clean installs.
  if (doc["pluginsEnabled"].isNull()) {
    s.pluginsEnabled = PluginLocations::anyPluginInstalledOnDisk() ? 1 : 0;
    needsResave = true;
  }

  // Older files stored one combined touch mode under "touchReaderControls":
  // 0=off, 1=tap, 2=swipe, 3=inverted tap. Split it into the master toggle plus the
  // per-direction gesture pair. Read from the raw document, not the member: the loop
  // above has already folded a legacy 2 or 3 back to the On default, since the enum
  // now only reaches 1.
  if (doc["pageTurnGesture"].isNull() && doc["previousPageGesture"].isNull() &&
      doc["touchReaderControls"].is<uint8_t>()) {
    const uint8_t mode = doc["touchReaderControls"].as<uint8_t>();
    if (mode >= 1 && mode <= 3) {
      s.touchReaderControls = TOUCH_READER_ON;
      s.pageTurnGesture = mode == 1 ? TAP_ONLY : mode == 2 ? SWIPE_ONLY : INVERTED_TAP;
      s.previousPageGesture = s.pageTurnGesture;
      needsResave = true;
    }
  }

  // Line spacing is a percent step under "lineHeight". The older named-step keys were renamed at
  // each renumbering, so the newest key present identifies the numbering; remap it once.
  if (doc["lineHeight"].isNull()) {
    static constexpr struct {
      const char* key;
      uint8_t steps;
    } kLegacyLineSpacing[] = {{"lineSpacingV3", 6}, {"lineSpacingV2", 5}, {"lineSpacing", 4}};
    for (const auto& legacy : kLegacyLineSpacing) {
      if (doc[legacy.key].is<uint8_t>()) {
        s.lineSpacing = remapLegacyLineSpacing(doc[legacy.key].as<uint8_t>(), legacy.steps);
        needsResave = true;
        break;
      }
    }
  }

  // Paragraph spacing was an on/off toggle under the old key; On was today's Normal gap.
  if (doc["paragraphSpacing"].isNull() && !doc["extraParagraphSpacing"].isNull()) {
    s.paragraphSpacing = (doc["extraParagraphSpacing"] | (uint8_t)1) ? PARA_SPACING_NORMAL : PARA_SPACING_OFF;
    needsResave = true;
  }

  // refreshScreenMode was FAST/HALF/FULL. FAST cleared nothing, so it folds onto HALF.
  if (doc["refreshScreenModeV2"].isNull() && !doc["refreshScreenMode"].isNull()) {
    s.refreshScreenMode = (doc["refreshScreenMode"] | (uint8_t)1) == 2 ? RSM_FULL : RSM_HALF;
    needsResave = true;
  }

  if (doc["sleepTimeoutMinutes"].isNull() && !doc["sleepTimeout"].isNull()) {
    const uint8_t legacyValue =
        clamp(doc["sleepTimeout"] | (uint8_t)SLEEP_10_MIN, SLEEP_TIMEOUT_COUNT, (uint8_t)SLEEP_10_MIN);
    s.sleepTimeoutMinutes = sleepTimeoutEnumToMinutes(legacyValue);
    needsResave = true;
  }

  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  using S = CrossPointSettings;
  s.frontButtonBack =
      clamp(doc["frontButtonBack"] | (uint8_t)S::FRONT_HW_BACK, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_BACK);
  s.frontButtonConfirm = clamp(doc["frontButtonConfirm"] | (uint8_t)S::FRONT_HW_CONFIRM, S::FRONT_BUTTON_HARDWARE_COUNT,
                               S::FRONT_HW_CONFIRM);
  s.frontButtonLeft =
      clamp(doc["frontButtonLeft"] | (uint8_t)S::FRONT_HW_LEFT, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_LEFT);
  s.frontButtonRight =
      clamp(doc["frontButtonRight"] | (uint8_t)S::FRONT_HW_RIGHT, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_RIGHT);
  // LandscapeCW front button override — default to factory order when absent (older files).
  s.frontButtonBackCW =
      clamp(doc["frontButtonBackCW"] | (uint8_t)S::FRONT_HW_BACK, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_BACK);
  s.frontButtonConfirmCW = clamp(doc["frontButtonConfirmCW"] | (uint8_t)S::FRONT_HW_CONFIRM,
                                 S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_CONFIRM);
  s.frontButtonLeftCW =
      clamp(doc["frontButtonLeftCW"] | (uint8_t)S::FRONT_HW_LEFT, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_LEFT);
  s.frontButtonRightCW =
      clamp(doc["frontButtonRightCW"] | (uint8_t)S::FRONT_HW_RIGHT, S::FRONT_BUTTON_HARDWARE_COUNT, S::FRONT_HW_RIGHT);
  validateFrontButtonMapping(s);

  // Reader font size — an actual point size since 1.5. Files written by 1.4 and
  // earlier hold the old SMALL/MEDIUM/LARGE/EXTRA_LARGE slot in 0..3; no font is
  // renderable at those sizes, so the range is unambiguous and folds to the
  // point sizes those slots used to mean. Drop this once 1.4 upgrades are done.
  uint8_t storedFontSize = doc["fontSize"] | DEFAULT_FONT_POINT_SIZE;
  if (storedFontSize <= LEGACY_FONT_SIZE_MAX) {
    storedFontSize = 12 + storedFontSize * 2;  // 0,1,2,3 -> 12,14,16,18
    needsResave = true;
  }
  fontPointSize = storedFontSize;
  // Dictionary font size: the Small/Medium/Large/XL slot under "dictionaryFontSize" became a
  // point size under "dictionaryFontPointSize"; fold the slot the same way as above.
  if (doc["dictionaryFontPointSize"].isNull() && !doc["dictionaryFontSize"].isNull()) {
    const uint8_t slot = doc["dictionaryFontSize"] | (uint8_t)1;
    if (slot <= LEGACY_FONT_SIZE_MAX) s.dictionaryFontPointSize = 12 + slot * 2;
    needsResave = true;
  }

  // Font family — uses dynamic getter/setter in SettingsList so the generic loop skips it.
  const uint8_t storedFontFamily = doc["fontFamily"] | STORED_NOTOSANS;
  s.fontFamily = NOTOSANS;
  // SD card font family name — not in SettingsList, load manually.

  // The Home key's long press used to run holdConfirmAction. Carry that choice into the
  // new per-gesture setting once, so an X4 Pro keeps the hold it was configured with.
  // holdConfirmAction itself stays: it still owns the Confirm hold on boards without a
  // Home key, and carries REFRESH_SCREEN, which has no Home-key equivalent.
  if (BoardConfig::hasHomeKey() && doc["homeButtonLongPressAction"].isNull() && !doc["holdConfirmAction"].isNull()) {
    static constexpr HomeButtonAction LEGACY[] = {
        HomeButtonAction::Ignore,     HomeButtonAction::Bookmark, HomeButtonAction::Dictionary, HomeButtonAction::Sync,
        HomeButtonAction::ReaderMenu, HomeButtonAction::Refresh,  HomeButtonAction::Footnotes};
    static_assert(sizeof(LEGACY) / sizeof(LEGACY[0]) == HOLD_CONFIRM_ACTION_COUNT);
    if (s.holdConfirmAction < HOLD_CONFIRM_ACTION_COUNT) {
      s.homeButtonLongPressAction = static_cast<uint8_t>(LEGACY[s.holdConfirmAction]);
      needsResave = true;
    }
  }
  const char* sfn = doc["sdFontFamilyName"] | "";
  strncpy(s.sdFontFamilyName, sfn, sizeof(s.sdFontFamilyName) - 1);
  s.sdFontFamilyName[sizeof(s.sdFontFamilyName) - 1] = '\0';
  snprintf(s.uiFontFamilyName, sizeof(s.uiFontFamilyName), "%s", doc["uiFontFamilyName"] | "");
  // Pinned-font set — newline-separated keys, load manually.
  const char* pf = doc["pinnedFonts"] | "";
  strncpy(s.pinnedFonts, pf, sizeof(s.pinnedFonts) - 1);
  s.pinnedFonts[sizeof(s.pinnedFonts) - 1] = '\0';
  for (int i = 0; i < BOOK_FONT_LANG_COUNT; i++) {
    const char* key = doc[BOOK_FONT_JSON_KEYS[i]] | "";
    strncpy(s.bookLangFont[i], key, sizeof(s.bookLangFont[i]) - 1);
    s.bookLangFont[i][sizeof(s.bookLangFont[i]) - 1] = '\0';
  }
  // The former built-in Noto Serif and OpenDyslexic are SD families now.
  if (s.sdFontFamilyName[0] == '\0') {
    const char* legacyFamily = storedFontFamily == LEGACY_NOTOSERIF      ? "NotoSerif"
                               : storedFontFamily == LEGACY_OPENDYSLEXIC ? "OpenDyslexic"
                                                                         : "";
    strncpy(s.sdFontFamilyName, legacyFamily, sizeof(s.sdFontFamilyName) - 1);
    s.sdFontFamilyName[sizeof(s.sdFontFamilyName) - 1] = '\0';
  }
  if (storedFontFamily != STORED_NOTOSANS) needsResave = true;
  // Dictionary font: the old key stored 0 Noto Serif, 1 Noto Sans, 2 Same as book.
  if (doc["dictionaryFontFamilyV2"].isNull() && doc["dictionaryFontFamily"].is<uint8_t>()) {
    s.dictionaryFontFamily = doc["dictionaryFontFamily"].as<uint8_t>() == 2 ? DICT_FONT_MATCH_READER : NOTOSANS;
    needsResave = true;
  }

  // Dictionary marker-by-dwell — not in SettingsList (device-only sub-screen), load manually.
  constexpr uint8_t kDictMarkerT1Count = sizeof(S::DICT_MARKER_T1_SECONDS) / sizeof(uint16_t);
  constexpr uint8_t kDictMarkerT2Count = sizeof(S::DICT_MARKER_T2_SECONDS) / sizeof(uint16_t);
  s.dictMarkerDwellEnabled =
      clamp(doc["dictMarkerDwellEnabled"] | s.dictMarkerDwellEnabled, 2, s.dictMarkerDwellEnabled);
  s.dictMarkerT1Idx = clamp(doc["dictMarkerT1Idx"] | s.dictMarkerT1Idx, kDictMarkerT1Count, s.dictMarkerT1Idx);
  s.dictMarkerT2Idx = clamp(doc["dictMarkerT2Idx"] | s.dictMarkerT2Idx, kDictMarkerT2Count, s.dictMarkerT2Idx);
  s.dictInlineGlossEnabled =
      clamp(doc["dictInlineGlossEnabled"] | s.dictInlineGlossEnabled, 2, s.dictInlineGlossEnabled);
  s.dictLineSpacingIdx = clamp(doc["dictLineSpacingIdx"] | s.dictLineSpacingIdx, S::LINE_COMPRESSION_COUNT + 1, 0);
  s.otherDictFontPointSize =
      clamp(doc["otherDictFontPointSize"] | s.otherDictFontPointSize, S::DICT_FONT_POINT_MAX + 1, 0);
  s.otherDictLineSpacingIdx =
      clamp(doc["otherDictLineSpacingIdx"] | s.otherDictLineSpacingIdx, S::LINE_COMPRESSION_COUNT + 1, 0);
  s.otherDictCharSpacingIdx =
      clamp(doc["otherDictCharSpacingIdx"] | s.otherDictCharSpacingIdx, S::CHARACTER_SPACING_MAX + 2, 0);
  s.dictParaSpacing = clamp(doc["dictParaSpacing"] | s.dictParaSpacing, S::DICT_PARA_SPACING_MAX + 1, 0);
  s.otherDictParaSpacingIdx =
      clamp(doc["otherDictParaSpacingIdx"] | s.otherDictParaSpacingIdx, S::DICT_PARA_SPACING_MAX + 2, 0);
  s.cardFontPointSize = clamp(doc["cardFontPointSize"] | s.cardFontPointSize, S::DICT_FONT_POINT_MAX + 1, 0);
  s.cardLineSpacingIdx = clamp(doc["cardLineSpacingIdx"] | s.cardLineSpacingIdx, S::LINE_COMPRESSION_COUNT + 1, 0);
  s.cardCharSpacingIdx = clamp(doc["cardCharSpacingIdx"] | s.cardCharSpacingIdx, S::CHARACTER_SPACING_MAX + 2, 0);
  s.cardOtherFontPointSize = clamp(doc["cardOtherFontPointSize"] | s.cardOtherFontPointSize, S::DICT_FONT_POINT_MAX + 1,
                                   S::CARD_OTHER_SAME_AS_BOOK);
  s.swapWordSelectAxes = clamp(doc["swapWordSelectAxes"] | s.swapWordSelectAxes, 2, 0);
  s.langVertical = clamp(doc["langVertical"] | s.langVertical, S::LANG_VERTICAL_OFF + 1, S::LANG_VERTICAL_AUTO);
  s.langFurigana = clamp(doc["langFurigana"] | s.langFurigana, 2, 1);
  s.langFuriganaSize = clamp(doc["langFuriganaSize"] | s.langFuriganaSize, 4, 1);
  s.otherLangPercent = doc["otherLangPercent"] | s.otherLangPercent;
  if (!OtherLanguage::isValidPercent(s.otherLangPercent)) s.otherLangPercent = 0;
  s.otherLangLineSpacingIdx =
      clamp(doc["otherLangLineSpacingIdx"] | s.otherLangLineSpacingIdx, S::LINE_COMPRESSION_COUNT + 1, 0);
  s.otherLangCharSpacingIdx =
      clamp(doc["otherLangCharSpacingIdx"] | s.otherLangCharSpacingIdx, S::CHARACTER_SPACING_MAX + 2, 0);
  s.otherLangParaSpacingIdx =
      clamp(doc["otherLangParaSpacingIdx"] | s.otherLangParaSpacingIdx, S::PARAGRAPH_SPACING_COUNT, 0);

  // Flashcard style, session size, Learning limit — not in SettingsList.
  s.flashcardCardStyle =
      clamp(doc["flashcardCardStyle"] | s.flashcardCardStyle, S::FLASHCARD_CARD_STYLE_COUNT, s.flashcardCardStyle);
  s.flashcardSessionSizeIdx = clamp(doc["flashcardSessionSizeIdx"] | s.flashcardSessionSizeIdx,
                                    std::size(S::FC_SESSION_SIZES), s.flashcardSessionSizeIdx);
  s.flashcardLearningLimitIdx = clamp(doc["flashcardLearningLimitIdx"] | s.flashcardLearningLimitIdx,
                                      std::size(S::FC_LEARNING_LIMITS), s.flashcardLearningLimitIdx);
  s.flashcardTodayWordsIdx = clamp(doc["flashcardTodayWordsIdx"] | s.flashcardTodayWordsIdx,
                                   std::size(S::FC_TODAY_WORDS), s.flashcardTodayWordsIdx);
  s.flashcardAskOnOpen = clamp(doc["flashcardAskOnOpen"] | s.flashcardAskOnOpen, 2, s.flashcardAskOnOpen);
  s.flashcardAskAgainIdx = clamp(doc["flashcardAskAgainIdx"] | s.flashcardAskAgainIdx, std::size(S::FC_ASK_AGAIN_HOURS),
                                 s.flashcardAskAgainIdx);

  // Language — stored as code string for stability across enum reorders.
  if (doc["language"].is<const char*>()) {
    s.language = static_cast<uint8_t>(I18n::languageFromCode(doc["language"].as<const char*>()));
  }

  // Absent means unconfigured, which is the default.
  if (doc["keyboardLayouts"].is<uint16_t>()) {
    keyboardLayouts = doc["keyboardLayouts"].as<uint16_t>();
  }

  if (doc["clockLastSyncEpoch"].is<uint32_t>()) {
    clockLastSyncEpoch = doc["clockLastSyncEpoch"].as<uint32_t>();
  }

  // Slot bars. A file from before them carries the per-item toggles, which migrate once.
  const JsonVariantConst bars = doc["readerStatusBars"];
  if (bars.is<JsonObjectConst>()) {
    if (!readReaderStatusBar(bars["top"], topStatusBar)) needsResave = true;
    if (!readReaderStatusBar(bars["bottom"], bottomStatusBar)) needsResave = true;
  } else {
    bottomStatusBar = migrateBottomStatusBar(readLegacyStatusBarSettings(doc));
    needsResave = true;
  }
  const JsonArrayConst header = doc["headerStatusBar"].as<JsonArrayConst>();
  if (header.size() == HeaderStatusBarConfig::SLOT_COUNT) {
    for (unsigned i = 0; i < HeaderStatusBarConfig::SLOT_COUNT; ++i) {
      const int item = header[i] | -1;
      headerStatusBar.slots[i] =
          validHeaderStatusBarItem(item) ? static_cast<ReaderStatusBarItem>(item) : ReaderStatusBarItem::Empty;
    }
  } else {
    headerStatusBar = migrateHeaderStatusBar(readLegacyStatusBarSettings(doc));
    needsResave = true;
    // A three-slot header is the first slot build, before the page marks were a slot: they
    // led the bottom bar's left cluster, so put them back there when a slot is free.
    if (header.size() == 3 && !bottomStatusBar.contains(ReaderStatusBarItem::PageMarks) &&
        bottomStatusBar.slots[ReaderStatusBarConfig::LEFT_THIRD] == ReaderStatusBarItem::Empty) {
      auto& slots = bottomStatusBar.slots;
      slots[ReaderStatusBarConfig::LEFT_THIRD] = slots[ReaderStatusBarConfig::LEFT_FIRST + 1];
      slots[ReaderStatusBarConfig::LEFT_FIRST + 1] = slots[ReaderStatusBarConfig::LEFT_FIRST];
      slots[ReaderStatusBarConfig::LEFT_FIRST] = ReaderStatusBarItem::PageMarks;
    }
  }

  if (imageRendering == IMAGES_DISPLAY_BW && !imagesBwDiffers()) imageRendering = IMAGES_DISPLAY;
  // No gray on these panels: the Gray and Same as Book Images wallpaper options draw dots, so store that.
  if (!imagesBwDiffers() && sleepScreenCoverFilter != INVERTED_BLACK_AND_WHITE)
    sleepScreenCoverFilter = BLACK_AND_WHITE;

  if (needsResave) {
    LOG_DBG("CPS", "Resaving settings to update format");
    requestResave();
  }

  LOG_DBG("CPS", "Settings loaded from file");
  return true;
}

// static
uint8_t CrossPointSettings::remapLegacyLineSpacing(const uint8_t legacy, const uint8_t legacySteps) {
  // Tight/Normal/Wide/Extra Wide.
  static constexpr uint8_t V1[] = {LINE_SPACING_110, LINE_SPACING_120, LINE_SPACING_160, LINE_SPACING_175};
  // Semi-Wide inserted at index 2.
  static constexpr uint8_t V2[] = {LINE_SPACING_110, LINE_SPACING_120, LINE_SPACING_145, LINE_SPACING_160,
                                   LINE_SPACING_175};
  // Relaxed inserted at index 2.
  static constexpr uint8_t V3[] = {LINE_SPACING_110, LINE_SPACING_120, LINE_SPACING_130,
                                   LINE_SPACING_145, LINE_SPACING_160, LINE_SPACING_175};
  const uint8_t* table = legacySteps == 4 ? V1 : legacySteps == 5 ? V2 : V3;
  return legacy < legacySteps && legacySteps <= std::size(V3) ? table[legacy] : static_cast<uint8_t>(LINE_SPACING_120);
}

// static
float CrossPointSettings::lineSpacingMultiplier(const uint8_t lineSpacing) {
  return LINE_SPACING_MULTIPLIERS[lineSpacing < LINE_COMPRESSION_COUNT ? lineSpacing : LINE_SPACING_120];
}

float CrossPointSettings::getReaderLineCompression() const {
  return lineSpacingMultiplier(readerOverride.active ? readerOverride.lineSpacing : lineSpacing);
}

bool CrossPointSettings::isFontPinned(const char* key) const {
  if (!key || key[0] == '\0') return false;
  const size_t keyLen = strlen(key);
  // pinnedFonts is newline-separated; match a full line (between separators).
  const char* p = pinnedFonts;
  while (*p) {
    const char* nl = strchr(p, '\n');
    const size_t lineLen = nl ? static_cast<size_t>(nl - p) : strlen(p);
    if (lineLen == keyLen && strncmp(p, key, keyLen) == 0) return true;
    if (!nl) break;
    p = nl + 1;
  }
  return false;
}

void CrossPointSettings::setFontPinned(const char* key, const bool pinned) {
  if (!key || key[0] == '\0') return;
  const bool already = isFontPinned(key);
  if (pinned == already) return;

  if (pinned) {
    // Append "key\n". Bounds-check against the fixed buffer; silently skip if full.
    const size_t cur = strlen(pinnedFonts);
    const size_t keyLen = strlen(key);
    if (cur + keyLen + 2 > sizeof(pinnedFonts)) return;  // +1 '\n' +1 '\0'
    memcpy(pinnedFonts + cur, key, keyLen);
    pinnedFonts[cur + keyLen] = '\n';
    pinnedFonts[cur + keyLen + 1] = '\0';
    return;
  }

  // Remove: rebuild the buffer omitting the matching line.
  const size_t keyLen = strlen(key);
  char rebuilt[sizeof(pinnedFonts)];
  size_t w = 0;
  const char* p = pinnedFonts;
  while (*p) {
    const char* nl = strchr(p, '\n');
    const size_t lineLen = nl ? static_cast<size_t>(nl - p) : strlen(p);
    const bool isMatch = (lineLen == keyLen && strncmp(p, key, keyLen) == 0);
    if (!isMatch && lineLen > 0) {
      memcpy(rebuilt + w, p, lineLen);
      w += lineLen;
      rebuilt[w++] = '\n';
    }
    if (!nl) break;
    p = nl + 1;
  }
  rebuilt[w] = '\0';
  memcpy(pinnedFonts, rebuilt, w + 1);
}

unsigned long CrossPointSettings::getSleepTimeoutMs() const {
  if (sleepTimeoutMinutes >= SLEEP_TIMEOUT_NEVER_MINUTES) return 0UL;
  const uint8_t minutes =
      std::clamp(sleepTimeoutMinutes, MIN_SLEEP_TIMEOUT_MINUTES, static_cast<uint8_t>(SLEEP_TIMEOUT_NEVER_MINUTES - 1));
  return static_cast<unsigned long>(minutes) * 60UL * 1000UL;
}

int CrossPointSettings::getRefreshFrequency() const {
  switch (refreshFrequency) {
    case REFRESH_1:
      return 1;
    case REFRESH_5:
      return 5;
    case REFRESH_10:
      return 10;
    case REFRESH_15:
    default:
      return 15;
    case REFRESH_30:
      return 30;
    case REFRESH_60:
      return 60;
    case REFRESH_NEVER:
      return REFRESH_COUNTDOWN_DISABLED;
  }
}

int CrossPointSettings::getNightRefreshFrequency() const {
  switch (nightRefreshFrequency) {
    case NIGHT_REFRESH_1:
      return 1;
    case NIGHT_REFRESH_3:
      return 3;
    case NIGHT_REFRESH_5:
      return 5;
    case NIGHT_REFRESH_10:
      return 10;
    case NIGHT_REFRESH_15:
      return 15;
    case NIGHT_REFRESH_SAME:
    default:
      return 0;
  }
}

int CrossPointSettings::getEffectiveRefreshFrequency() const {
  const int base = getRefreshFrequency();
  // REFRESH_COUNTDOWN_DISABLED ("Never") is negative and must stay exactly that.
  if (!screenInverted || base <= 0) return base;
  const int night = getNightRefreshFrequency();
  return night > 0 ? night : base;
}

uint8_t CrossPointSettings::getDefinitionPointSize(const bool otherDict) const {
  uint8_t pt = readerOverride.active && readerOverride.dictFontPointSize != ReaderOverride::DICT_FONT_SIZE_GLOBAL
                   ? readerOverride.dictFontPointSize
                   : dictionaryFontPointSize;
  if (otherDict) {
    const uint8_t book =
        readerOverride.active ? readerOverride.otherDictFontPointSize : ReaderOverride::OTHER_DICT_GLOBAL;
    if (book != ReaderOverride::OTHER_DICT_GLOBAL) {
      if (book != ReaderOverride::OTHER_DICT_SAME_AS_MAIN) pt = book;
    } else if (otherDictFontPointSize >= DICT_FONT_POINT_MIN) {
      pt = otherDictFontPointSize;
    }
  }
  return std::clamp(pt, DICT_FONT_POINT_MIN, DICT_FONT_POINT_MAX);
}

int CrossPointSettings::definitionFontIdAt(const uint8_t pointSize) const {
  // "Same as book": the FAMILY follows the reader (including the per-book override and
  // any SD family), but the SIZE stays the dictionary's own setting — a definition read
  // at the book's 18pt wastes most of the screen.
  //
  // Allocation-free by contract: this runs inside layout/render loops, so it only ever
  // LOOKS UP a font. Making the SD family resident at the dictionary's point size is
  // DictionaryDefinitionActivity::onEnter's job (SdCardFontSystem::ensureFontSize); until
  // that has run, the resolver returns the reader-size font and definitions simply render
  // at the book's size rather than failing.
  if (dictionaryFontFamily == DICT_FONT_MATCH_READER) {
    const char* sdFamily = getReaderSdFontFamilyName();
    if (sdFamily[0] != '\0' && sdFontIdResolver) {
      const int id = sdFontIdResolver(sdFontResolverCtx, sdFamily, pointSize);
      if (id != 0) return id;
    }
    return computeBuiltinFontId(readerOverride.active ? readerOverride.fontFamily : fontFamily, pointSize);
  }

  // A built-in dictionary family exists only at BUILTIN_READER_POINT_SIZES; this snaps to them.
  return computeBuiltinFontId(dictionaryFontFamily, pointSize);
}

int CrossPointSettings::getDefinitionFontId(const bool otherDict) const {
  return definitionFontIdAt(getDefinitionPointSize(otherDict));
}

int CrossPointSettings::getCardFontId() const {
  // The book's own family, whatever the dictionary font is set to: a card is a piece of the book.
  const uint8_t pointSize = getCardPointSize();
  const char* sdFamily = getReaderSdFontFamilyName();
  if (sdFamily[0] != '\0' && sdFontIdResolver) {
    const int id = sdFontIdResolver(sdFontResolverCtx, sdFamily, pointSize);
    if (id != 0) return id;
  }
  return computeBuiltinFontId(readerOverride.active ? readerOverride.fontFamily : fontFamily, pointSize);
}

namespace {
uint8_t bookCardValue(const CrossPointSettings::ReaderOverride& ov, const uint8_t bookValue, const uint8_t global) {
  return ov.active && bookValue != CrossPointSettings::ReaderOverride::CARD_STYLE_GLOBAL ? bookValue : global;
}
}  // namespace

uint8_t CrossPointSettings::effectiveCardFontPointSize() const {
  return bookCardValue(readerOverride, readerOverride.cardFontPointSize, cardFontPointSize);
}

uint8_t CrossPointSettings::effectiveCardLineSpacingIdx() const {
  return bookCardValue(readerOverride, readerOverride.cardLineSpacingIdx, cardLineSpacingIdx);
}

uint8_t CrossPointSettings::effectiveCardCharSpacingIdx() const {
  return bookCardValue(readerOverride, readerOverride.cardCharSpacingIdx, cardCharSpacingIdx);
}

uint8_t CrossPointSettings::effectiveCardOtherFontPointSize() const {
  return bookCardValue(readerOverride, readerOverride.cardOtherFontPointSize, cardOtherFontPointSize);
}

uint8_t CrossPointSettings::getCardStyle() const {
  return bookCardValue(readerOverride, readerOverride.cardStyle, flashcardCardStyle);
}

uint8_t CrossPointSettings::getCardPointSize() const {
  const uint8_t pt = effectiveCardFontPointSize();
  if (pt >= DICT_FONT_POINT_MIN && pt <= DICT_FONT_POINT_MAX) return pt;
  return getDefinitionPointSize();
}

float CrossPointSettings::getCardLineCompression() const {
  const uint8_t idx = effectiveCardLineSpacingIdx();
  if (idx > 0 && idx <= LINE_COMPRESSION_COUNT) return lineSpacingMultiplier(idx - 1);
  return getDefinitionLineCompression();
}

int8_t CrossPointSettings::getCardCharacterSpacing() const {
  const uint8_t idx = effectiveCardCharSpacingIdx();
  if (idx > 0 && idx <= CHARACTER_SPACING_MAX + 1) return static_cast<int8_t>(idx - 1 - CHARACTER_SPACING_OFFSET);
  return getDefinitionCharacterSpacing();
}

void CrossPointSettings::clearSdFontFamily() {
  sdFontFamilyName[0] = '\0';
  fontPointSize =
      snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES), fontPointSize);
  saveToFile();
}

int CrossPointSettings::getReaderFontId() const {
  // Per-book override takes precedence when active.
  if (readerOverride.active) {
    if (readerOverride.sdFontFamilyName[0] != '\0' && sdFontIdResolver) {
      int id = sdFontIdResolver(sdFontResolverCtx, readerOverride.sdFontFamilyName, readerOverride.fontPointSize);
      if (id != 0) return id;
    }
    return computeBuiltinFontId(readerOverride.fontFamily, readerOverride.fontPointSize);
  }

  // Check SD card font first
  if (sdFontFamilyName[0] != '\0' && sdFontIdResolver) {
    int id = sdFontIdResolver(sdFontResolverCtx, sdFontFamilyName, fontPointSize);
    if (id != 0) return id;
    // Fall through to built-in if SD font not found
  }

  return computeBuiltinFontId(fontFamily, fontPointSize);
}

float CrossPointSettings::getDefinitionLineCompression(const bool otherDict) const {
  const uint8_t text = readerOverride.active ? readerOverride.lineSpacing : lineSpacing;
  // Main dictionary spacing: the book's level, its explicit "same as text", else the global.
  uint8_t spacing =
      dictLineSpacingIdx > 0 && dictLineSpacingIdx <= LINE_COMPRESSION_COUNT ? dictLineSpacingIdx - 1 : text;
  if (readerOverride.active) {
    const uint8_t book = readerOverride.dictLineSpacing;
    if (book < LINE_COMPRESSION_COUNT) {
      spacing = book;
    } else if (book == ReaderOverride::DICT_LINE_SPACING_SAME_AS_TEXT) {
      spacing = text;
    }
  }
  if (otherDict) {
    const uint8_t book =
        readerOverride.active ? readerOverride.otherDictLineSpacing : ReaderOverride::OTHER_DICT_GLOBAL;
    if (book < LINE_COMPRESSION_COUNT) {
      spacing = book;
    } else if (book == ReaderOverride::OTHER_DICT_GLOBAL && otherDictLineSpacingIdx > 0 &&
               otherDictLineSpacingIdx <= LINE_COMPRESSION_COUNT) {
      spacing = otherDictLineSpacingIdx - 1;
    }
  }
  return lineSpacingMultiplier(spacing);
}

uint8_t CrossPointSettings::getDefinitionParagraphQuarters(const bool otherDict) const {
  uint8_t quarters = dictParaSpacing;
  if (readerOverride.active && readerOverride.dictParaSpacing <= DICT_PARA_SPACING_MAX) {
    quarters = readerOverride.dictParaSpacing;
  }
  if (otherDict) {
    const uint8_t book =
        readerOverride.active ? readerOverride.otherDictParaSpacing : ReaderOverride::OTHER_DICT_GLOBAL;
    if (book <= DICT_PARA_SPACING_MAX) {
      quarters = book;
    } else if (book == ReaderOverride::OTHER_DICT_GLOBAL && otherDictParaSpacingIdx > 0 &&
               otherDictParaSpacingIdx <= DICT_PARA_SPACING_MAX + 1) {
      quarters = otherDictParaSpacingIdx - 1;
    }
  }
  return std::min<uint8_t>(quarters, DICT_PARA_SPACING_MAX);
}

// static
// `pointSize` is an actual reader point size. A built-in family only exists at
// BUILTIN_READER_POINT_SIZES, so a size carried over from an SD family is snapped
// to the nearest built-in size first (allocation-free — this runs in the render loop).
int CrossPointSettings::computeBuiltinFontId(const uint8_t family, const uint8_t pointSize) {
  const uint8_t pt =
      snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES), pointSize);
  (void)family;
  switch (pt) {
    case 12:
      return NOTOSANS_12_FONT_ID;
    case 16:
      return NOTOSANS_16_FONT_ID;
    case 18:
      return NOTOSANS_18_FONT_ID;
    case 14:
    default:
      return NOTOSANS_14_FONT_ID;
  }
}

uint8_t CrossPointSettings::getReaderFontSize() const {
  return readerOverride.active ? readerOverride.fontPointSize : fontPointSize;
}

uint8_t CrossPointSettings::getReaderScreenMargin() const {
  return readerOverride.active ? readerOverride.screenMargin : screenMargin;
}

uint8_t CrossPointSettings::getReaderVerticalMargin() const {
  const uint8_t vertical = readerOverride.active ? readerOverride.screenMarginVertical : screenMarginVertical;
  return vertical == SCREEN_MARGIN_SAME_AS_SIDES ? getReaderScreenMargin() : vertical;
}

const char* CrossPointSettings::getReaderSdFontFamilyName() const {
  return readerOverride.active ? readerOverride.sdFontFamilyName : sdFontFamilyName;
}

void CrossPointSettings::setReaderOverride(const ReaderOverride& ov) { readerOverride = ov; }

void CrossPointSettings::clearReaderOverride() {
  readerOverride = ReaderOverride{};  // resets active = false + all fields to defaults
}

uint8_t CrossPointSettings::getReaderParagraphAlignment() const {
  return readerOverride.active ? readerOverride.paragraphAlignment : paragraphAlignment;
}

uint8_t CrossPointSettings::getReaderHyphenationEnabled() const {
  return readerOverride.active ? readerOverride.hyphenationEnabled : hyphenationEnabled;
}

uint8_t CrossPointSettings::getReaderParagraphSpacing() const {
  return readerOverride.active ? readerOverride.paragraphSpacing : paragraphSpacing;
}

uint8_t CrossPointSettings::getReaderParagraphIndent() const {
  return readerOverride.active ? readerOverride.paragraphIndent : paragraphIndent;
}

uint8_t CrossPointSettings::getReaderWordSpacing() const {
  return readerOverride.active ? readerOverride.wordSpacing : wordSpacing;
}

int8_t CrossPointSettings::getDefinitionCharacterSpacing(const bool otherDict) const {
  uint8_t v = dictCharacterSpacing;
  if (readerOverride.active && readerOverride.dictCharacterSpacing <= CHARACTER_SPACING_MAX) {
    v = readerOverride.dictCharacterSpacing;
  }
  if (otherDict) {
    const uint8_t book =
        readerOverride.active ? readerOverride.otherDictCharSpacing : ReaderOverride::OTHER_DICT_GLOBAL;
    if (book <= CHARACTER_SPACING_MAX) {
      v = book;
    } else if (book == ReaderOverride::OTHER_DICT_GLOBAL && otherDictCharSpacingIdx > 0 &&
               otherDictCharSpacingIdx <= CHARACTER_SPACING_MAX + 1) {
      v = otherDictCharSpacingIdx - 1;
    }
  }
  return static_cast<int8_t>(std::min(v, CHARACTER_SPACING_MAX) - CHARACTER_SPACING_OFFSET);
}

int8_t CrossPointSettings::getReaderCharacterSpacing() const {
  const uint8_t v = readerOverride.active ? readerOverride.characterSpacing : characterSpacing;
  return static_cast<int8_t>(v - CHARACTER_SPACING_OFFSET);
}

int8_t CrossPointSettings::getReaderTextWeight() const {
  const uint8_t v = readerOverride.active ? readerOverride.textWeight : textWeight;
  return static_cast<int8_t>(v - TEXT_WEIGHT_OFFSET);
}

uint8_t CrossPointSettings::getReaderEmbeddedStyle() const {
  return readerOverride.active ? readerOverride.embeddedStyle : embeddedStyle;
}

uint8_t CrossPointSettings::getReaderPublisherFonts() const {
#if CROSSPOINT_VECTOR_FONTS
  const uint8_t v = readerOverride.active ? readerOverride.publisherFonts : publisherFonts;
  return v <= PUBLISHER_FONTS_MAX ? v : PUBLISHER_FONTS_ACCENTS;
#else
  return PUBLISHER_FONTS_OFF;
#endif
}

uint8_t CrossPointSettings::getReaderTextAntiAliasing() const {
  return readerOverride.active ? readerOverride.textAntiAliasing : textAntiAliasing;
}

uint8_t CrossPointSettings::getReaderFocusReading() const {
  return readerOverride.active ? readerOverride.focusReadingEnabled : focusReadingEnabled;
}

uint8_t CrossPointSettings::getReaderInlineGloss() const {
  return readerOverride.active ? readerOverride.inlineGlossEnabled : dictInlineGlossEnabled;
}

ReaderRenderSpec CrossPointSettings::readerRenderSpec(const uint16_t viewportWidth,
                                                      const uint16_t viewportHeight) const {
  ReaderRenderSpec spec;
  // Every field with a per-book counterpart goes through its getReader* accessor.
  // Reading the raw member here is what silently invalidates a cache: the load path
  // compares against the override, so a build that wrote the global value can never
  // match and the section is rebuilt on every open.
  spec.fontId = getReaderFontId();
  spec.lineCompression = getReaderLineCompression();
  spec.paragraphSpacing = getReaderParagraphSpacing();
  spec.paragraphIndent = getReaderParagraphIndent();
  spec.characterSpacing = getReaderCharacterSpacing();
  spec.wordSpacingPercent = getReaderWordSpacing();
  spec.paragraphAlignment = getReaderParagraphAlignment();
  spec.viewportWidth = viewportWidth;
  spec.viewportHeight = viewportHeight;
  spec.hyphenationEnabled = getReaderHyphenationEnabled() != 0;
  spec.embeddedStyle = getReaderEmbeddedStyle() != 0;
  spec.publisherFonts = getReaderPublisherFonts();
  // No per-book counterpart: the global value is the resolved one.
  // Same layout as Display, so switching between them keeps the section cache.
  spec.imageRendering = imageRendering == IMAGES_DISPLAY_BW ? static_cast<uint8_t>(IMAGES_DISPLAY) : imageRendering;
  spec.focusReadingEnabled = getReaderFocusReading() != 0;
  spec.imageBleed = getReaderScreenMargin();
  return spec;
}

bool CrossPointSettings::getReaderSwapWordSelectAxes() const {
  return readerOverride.active && readerOverride.swapWordSelectAxes != 0;
}
