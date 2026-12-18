#include "TextSettingsActivity.h"

#include <Epub/RubySize.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReaderFontSizes.h"
#include "ReaderLineSpacing.h"
#include "SdCardFontSystem.h"
#include "TextSettingsPreview.h"
#include "activities/reader/ReaderSettingsIO.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/ReaderStatusBar.h"

namespace fui = freeink::ui;

namespace {
// Tab labels, in Tab order: Font | Page | Style | Lang | Dict | Cards.
constexpr StrId TAB_NAME_IDS[] = {StrId::STR_FONT,         StrId::STR_TS_TAB_PAGE,  StrId::STR_STYLE,
                                  StrId::STR_TS_TAB_LANG,  StrId::STR_TS_TAB_DICT,  StrId::STR_TS_TAB_CARDS,
                                  StrId::STR_LANG_ENGLISH, StrId::STR_LANG_CHINESE, StrId::STR_LANG_JAPANESE};

constexpr StrId LAYOUT_ROW_NAME_IDS[] = {
    StrId::STR_TS_FONT_SIZE,      StrId::STR_LINE_SPACING,    StrId::STR_WORD_SPACING,
    StrId::STR_TS_LETTER_SPACING, StrId::STR_TS_PARA_SPACING, StrId::STR_TS_INDENT,
    StrId::STR_ALIGNMENT,         StrId::STR_TS_MARGIN,       StrId::STR_TS_MARGIN_VERTICAL,
    StrId::STR_TOP_BAR_TEXT_SIZE, StrId::STR_TOP_BAR_FONT,    StrId::STR_BOTTOM_BAR_TEXT_SIZE,
    StrId::STR_BOTTOM_BAR_FONT};
constexpr StrId STYLE_ROW_NAME_IDS[] = {StrId::STR_FOCUS_READING,    StrId::STR_TS_HYPHENS,
                                        StrId::STR_TS_BOOK_STYLE,    StrId::STR_PUBLISHER_FONTS,
                                        StrId::STR_TS_ANTI_ALIASING, StrId::STR_TS_TEXT_WEIGHT};
constexpr StrId DICT_ROW_NAME_IDS[] = {
    StrId::STR_TS_GLOSS_BOX,          StrId::STR_TS_SELECT_BUTTONS,    StrId::STR_TS_FONT_FAMILY,
    StrId::STR_TS_FONT_SIZE,          StrId::STR_LINE_SPACING,         StrId::STR_TS_LETTER_SPACING,
    StrId::STR_TS_PARA_SPACING,       StrId::STR_TS_OTHER_FONT_SIZE,   StrId::STR_TS_OTHER_LINE_SPACING,
    StrId::STR_TS_OTHER_CHAR_SPACING, StrId::STR_TS_OTHER_PARA_SPACING};
constexpr StrId CARD_ROW_NAME_IDS[] = {
    StrId::STR_TS_FONT_SIZE,  StrId::STR_LINE_SPACING,    StrId::STR_TS_LETTER_SPACING, StrId::STR_TS_OTHER_FONT_SIZE,
    StrId::STR_TS_CARD_TYPE,  StrId::STR_TS_SESSION_SIZE, StrId::STR_TS_LEARNING_LIMIT, StrId::STR_TS_REVIEW_EVERY,
    StrId::STR_TS_CARDS_EACH, StrId::STR_TS_TODAY_WORDS,  StrId::STR_TS_ASK_ON_OPEN,    StrId::STR_TS_ASK_AGAIN,
    StrId::STR_TS_RECOUNT};

constexpr StrId LANG_ROW_NAME_IDS[] = {
    StrId::STR_TS_LANGUAGE,           StrId::STR_TS_VERTICAL,           StrId::STR_TS_FURIGANA,
    StrId::STR_FURIGANA_SIZE,         StrId::STR_TS_OTHER_SIZE,         StrId::STR_TS_OTHER_LINES,
    StrId::STR_TS_OTHER_CHAR_SPACING, StrId::STR_TS_OTHER_PARA_SPACING, StrId::STR_TS_OTHER_DICT};
constexpr StrId LANG_VERTICAL_IDS[] = {StrId::STR_BOOK_LANG_AUTO, StrId::STR_STATE_ON, StrId::STR_STATE_OFF};

// LOCAL(feat): Hold Confirm this long on a Font-tab row to pin/unpin (vs a tap = commit).
constexpr unsigned long kPinHoldMs = 700;

constexpr StrId PARA_SPACING_IDS[] = {StrId::STR_STATE_OFF, StrId::STR_PARA_SPACING_ZERO,
                                      StrId::STR_SMALL,     StrId::STR_NORMAL,
                                      StrId::STR_LARGE,     StrId::STR_X_LARGE};
static_assert(std::size(PARA_SPACING_IDS) == CrossPointSettings::PARAGRAPH_SPACING_COUNT, "paragraph spacing labels");
constexpr StrId PARA_INDENT_IDS[] = {StrId::STR_BOOK,
                                     StrId::STR_STATE_OFF,
                                     StrId::STR_INDENT_1_SPACE,
                                     StrId::STR_INDENT_2_SPACES,
                                     StrId::STR_INDENT_3_SPACES,
                                     StrId::STR_INDENT_4_SPACES,
                                     StrId::STR_INDENT_5_SPACES};
static_assert(std::size(PARA_INDENT_IDS) == CrossPointSettings::PARAGRAPH_INDENT_COUNT, "paragraph indent labels");
// Popup index 0 is ReaderOverride::DICT_LINE_SPACING_SAME_AS_TEXT; index i is LINE_SPACING_IDS[i - 1].
constexpr StrId DICT_LINE_SPACING_IDS[] = {StrId::STR_SAME_AS_TEXT,
                                           StrId::STR_SPACING_0_PERCENT,
                                           StrId::STR_SPACING_PLUS_10_PERCENT,
                                           StrId::STR_SPACING_PLUS_20_PERCENT_DEFAULT,
                                           StrId::STR_SPACING_PLUS_30_PERCENT,
                                           StrId::STR_SPACING_PLUS_45_PERCENT,
                                           StrId::STR_SPACING_PLUS_60_PERCENT,
                                           StrId::STR_SPACING_PLUS_75_PERCENT};
static_assert(std::size(DICT_LINE_SPACING_IDS) == CrossPointSettings::LINE_COMPRESSION_COUNT + 1,
              "dictionary line spacing labels");
constexpr StrId WORD_SPACING_IDS[] = {StrId::STR_SPACING_50_PERCENT,  StrId::STR_SPACING_75_PERCENT,
                                      StrId::STR_SPACING_100_PERCENT, StrId::STR_SPACING_125_PERCENT,
                                      StrId::STR_SPACING_150_PERCENT, StrId::STR_SPACING_175_PERCENT,
                                      StrId::STR_SPACING_200_PERCENT};
// Indices map straight onto the stored 0..7 value, which getReaderCharacterSpacing() offsets to -2..+5 px.
constexpr StrId CHARACTER_SPACING_IDS[] = {
    StrId::STR_SPACING_MINUS_2, StrId::STR_SPACING_MINUS_1, StrId::STR_SPACING_ZERO,   StrId::STR_SPACING_PLUS_1,
    StrId::STR_SPACING_PLUS_2,  StrId::STR_SPACING_PLUS_3,  StrId::STR_SPACING_PLUS_4, StrId::STR_SPACING_PLUS_5};
static_assert(std::size(CHARACTER_SPACING_IDS) == CrossPointSettings::CHARACTER_SPACING_MAX + 1,
              "CHARACTER_SPACING_IDS must cover every stored tracking value");

// Indices map straight onto the stored 0..6 value, which getReaderTextWeight() offsets to -3..+3.
constexpr StrId TEXT_WEIGHT_IDS[] = {
    StrId::STR_TEXT_WEIGHT_MINUS_3, StrId::STR_TEXT_WEIGHT_MINUS_2, StrId::STR_TEXT_WEIGHT_MINUS_1, StrId::STR_NORMAL,
    StrId::STR_TEXT_WEIGHT_PLUS_1,  StrId::STR_TEXT_WEIGHT_PLUS_2,  StrId::STR_TEXT_WEIGHT_PLUS_3};
static_assert(std::size(TEXT_WEIGHT_IDS) == CrossPointSettings::TEXT_WEIGHT_MAX + 1,
              "TEXT_WEIGHT_IDS must cover every stored text weight");
constexpr StrId ALIGNMENT_IDS[] = {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                                   StrId::STR_BOOK_S_STYLE};
// textAntiAliasing is a TEXT_AA enum (Off / Antialiased / Sharp), not a bool — indices must line up
// with the enum values so the picker index maps straight onto the stored value.
constexpr StrId PUBLISHER_FONTS_IDS[] = {StrId::STR_STATE_OFF, StrId::STR_PUBLISHER_FONTS_ACCENTS,
                                         StrId::STR_PUBLISHER_FONTS_ALL};
static_assert(std::size(PUBLISHER_FONTS_IDS) == CrossPointSettings::PUBLISHER_FONTS_MAX + 1,
              "PUBLISHER_FONTS_IDS must cover every stored mode");
constexpr StrId TEXT_AA_IDS[] = {StrId::STR_TEXT_AA_OFF, StrId::STR_TEXT_AA_ANTIALIASED, StrId::STR_TEXT_AA_SHARP};
static_assert(std::size(TEXT_AA_IDS) == CrossPointSettings::TEXT_AA_COUNT, "TEXT_AA_IDS must cover every TEXT_AA mode");
constexpr int WORD_SPACING_MIN = CrossPointSettings::WORD_SPACING_MIN;
constexpr int WORD_SPACING_MAX = CrossPointSettings::WORD_SPACING_MAX;
constexpr int WORD_SPACING_STEP = CrossPointSettings::WORD_SPACING_STEP;
static_assert(std::size(WORD_SPACING_IDS) == (WORD_SPACING_MAX - WORD_SPACING_MIN) / WORD_SPACING_STEP + 1,
              "WORD_SPACING_IDS must cover every step of the stored range");
}  // namespace

TextSettingsActivity::TextSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           const SdCardFontRegistry* registry, Tab initialTab, Mode mode,
                                           std::string bookCachePath)
    : UiTabListActivity("TextSettings", renderer, mappedInput),
      registry_(registry),
      tab_(initialTab),
      mode_(mode),
      bookCachePath_(std::move(bookCachePath)) {
  // Visible tabs and rows are fixed per mode, and set here because the base sizes its per-tab
  // state from tabCount() in onEnter(). The book modes leave out what the Text panel carries.
  const auto addTab = [this](const Tab t) { visibleTabs_[visibleTabCount_++] = t; };
  const auto addLayout = [this](const LayoutRow r) { layoutRows_[layoutRowCount_++] = static_cast<uint8_t>(r); };
  const auto addStyle = [this](const StyleRow r) { styleRows_[styleRowCount_++] = static_cast<uint8_t>(r); };
  switch (mode_) {
    case Mode::BookFont:
      addTab(Tab::Family);
      break;
    case Mode::BookLang:
      addTab(Tab::Language);
      break;
    case Mode::BookMore:
      addTab(Tab::Layout);
      addTab(Tab::Style);
      addTab(Tab::Dictionary);
      break;
    case Mode::Cards:
      addTab(Tab::Cards);
      break;
    case Mode::BookFonts:
      addTab(Tab::FontEn);
      addTab(Tab::FontZh);
      addTab(Tab::FontJa);
      break;
    case Mode::Book:
      addTab(Tab::Family);
      addTab(Tab::Layout);
      addTab(Tab::Style);
      addTab(Tab::Language);
      addTab(Tab::Dictionary);
      addTab(Tab::Cards);
      break;
    case Mode::Picture:
      addTab(Tab::Family);
      if (ReaderStatusBar::hasBook()) addTab(Tab::Layout);  // the bar rows only
      addTab(Tab::Language);
      addTab(Tab::Dictionary);
      addTab(Tab::Cards);
      break;
    default:
      for (int t = 0; t < static_cast<int>(Tab::Count); t++) {
        if (static_cast<Tab>(t) == Tab::Cards || static_cast<Tab>(t) >= Tab::FontEn) continue;
        addTab(static_cast<Tab>(t));
      }
      break;
  }
  for (int r = 0; r < static_cast<int>(LayoutRow::Count); r++) {
    const auto row = static_cast<LayoutRow>(r);
    if (barRow(row)) {
      // A book's own bar text; the font choice needs a UI Font board, as in Settings > Status Bar.
      if (!bookMode() || !ReaderStatusBar::hasBook()) continue;
      if ((row == LayoutRow::TopBarFont || row == LayoutRow::BottomBarFont) && !SdCardFontSystem::uiFontSupported()) {
        continue;
      }
      addLayout(row);
      continue;
    }
    if (mode_ == Mode::Picture) continue;  // a manga page has no text layout
    // The Text panel carries these for the narrower book screens; the full one has them all.
    if (bookMode() && mode_ != Mode::Book &&
        (row == LayoutRow::FontSize || row == LayoutRow::LineSpacing || row == LayoutRow::Alignment)) {
      continue;
    }
    addLayout(row);
  }
  for (int r = 0; r < static_cast<int>(StyleRow::Count); r++) {
    const auto row = static_cast<StyleRow>(r);
    // Only vector (TTF/OTF) fonts can change weight, and only PSRAM builds load them.
    if (!CROSSPOINT_VECTOR_FONTS && (row == StyleRow::TextWeight || row == StyleRow::PublisherFonts)) continue;
    addStyle(row);
  }
  // A book's dictionary rows: the family is global only, and the other-language rows apply only
  // to a Chinese/Japanese book (the one the reader has open, whose language Dictionary holds).
  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Chinese) || lang == static_cast<uint8_t>(DictLang::Japanese);
  for (int r = 0; r < static_cast<int>(DictRow::Count); r++) {
    const auto row = static_cast<DictRow>(r);
    if (bookMode() && row == DictRow::FontFamily) continue;
    if (bookMode() && !cjkBook && r >= static_cast<int>(DictRow::OtherFontSize)) continue;
    dictRows_[dictRowCount_++] = static_cast<uint8_t>(r);
  }
  if (bookLangMode()) langPrefs_.load(bookCachePath_);
  rebuildLangRows();
  if (tabIndex(tab_) < 0) tab_ = visibleTabs_[0];

  if (bookMode()) {
    book_ = SETTINGS.getReaderOverride();
    f_ = {&book_.fontFamily,          &book_.fontPointSize,    &book_.lineSpacing,         &book_.paragraphAlignment,
          &book_.paragraphSpacing,    &book_.paragraphIndent,  &book_.screenMargin,        &book_.hyphenationEnabled,
          book_.sdFontFamilyName,     &book_.wordSpacing,      &book_.characterSpacing,    &book_.textWeight,
          &book_.embeddedStyle,       &book_.textAntiAliasing, &book_.focusReadingEnabled, &book_.publisherFonts,
          &book_.screenMarginVertical};
  } else {
    f_ = {&SETTINGS.fontFamily,         &SETTINGS.fontPointSize,       &SETTINGS.lineSpacing,
          &SETTINGS.paragraphAlignment, &SETTINGS.paragraphSpacing,    &SETTINGS.paragraphIndent,
          &SETTINGS.screenMargin,       &SETTINGS.hyphenationEnabled,  SETTINGS.sdFontFamilyName,
          &SETTINGS.wordSpacing,        &SETTINGS.characterSpacing,    &SETTINGS.textWeight,
          &SETTINGS.embeddedStyle,      &SETTINGS.textAntiAliasing,    &SETTINGS.focusReadingEnabled,
          &SETTINGS.publisherFonts,     &SETTINGS.screenMarginVertical};
  }
}

int TextSettingsActivity::tabIndex(const Tab tab) const {
  for (int i = 0; i < visibleTabCount_; i++) {
    if (visibleTabs_[i] == tab) return i;
  }
  return -1;
}

void TextSettingsActivity::applyBook() {
  if (!bookMode()) return;
  book_.active = true;
  SETTINGS.setReaderOverride(book_);
}

void TextSettingsActivity::persist() {
  if (!bookMode()) {
    SETTINGS.saveToFile();
    return;
  }
  applyBook();
  if (!ReaderSettingsIO::write(bookCachePath_, book_)) {
    LOG_ERR("TXTS", "Failed to persist per-book reader settings");
  }
}

const char* TextSettingsActivity::tabLabel(const int index) const {
  return I18N.get(TAB_NAME_IDS[static_cast<int>(visibleTabs_[index])]);
}

int TextSettingsActivity::defaultFontSlot() const {
  switch (tab_) {
    case Tab::FontEn:
      return CrossPointSettings::BOOK_FONT_LANG_OTHER;
    case Tab::FontZh:
      return CrossPointSettings::BOOK_FONT_LANG_ZH;
    case Tab::FontJa:
      return CrossPointSettings::BOOK_FONT_LANG_JA;
    default:
      return -1;
  }
}

void TextSettingsActivity::syncFontPaneToTab() {
  const int slot = defaultFontSlot();
  if (slot < 0) return;
  // A slot key is "@b<index>", "@s<family>", or empty for the Text Settings font.
  const char* key = SETTINGS.bookLangFont[slot];
  uint8_t builtin = SETTINGS.fontFamily;
  const char* sdName = SETTINGS.sdFontFamilyName;
  if (key[0] == '@' && key[1] == 'b') {
    builtin = static_cast<uint8_t>(atoi(key + 2));
    sdName = "";
  } else if (key[0] == '@' && key[1] == 's') {
    sdName = key + 2;
  }
  fontPane_.build(registry_, builtin, sdName);
  tabNavs[tabIndex(tab_)].selected = fontPane_.highlightedIndex() + 1;
}

void TextSettingsActivity::onEnter() {
  UiTabListActivity::onEnter();

  metrics_ = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  safeX = safe.x;
  safeWidth = safe.width;
  afterHeader = safe.y + metrics_.topPadding + metrics_.headerHeight + metrics_.verticalSpacing;
  bottomReserved = renderer.getScreenHeight() - (safe.y + safe.height) + metrics_.verticalSpacing;
  usableHeight = renderer.getScreenHeight() - afterHeader - bottomReserved;
  previewHeight = usableHeight * metrics_.previewHeightPercent / 100;

  // LOCAL(feat): the shared compare pane owns the font list (built-in + SD, pinned-first).
  fontPane_.build(registry_, *f_.fontFamily, f_.sdFontFamilyName);
  // Touch commits on the SECOND tap here (see handleFamilyTouch), so the highlighted row
  // has to say so. Button boards commit on Confirm and never show the hint.
  fontPane_.setTapToApplyHint(mappedInput.hasTouch());

  rebuildSizeList();  // populates sizes_ and currentSizeIndex_ from the active family's point sizes

  // Per-tab ring positions (0 = tab bar, 1..N = row). The base reset each tab's
  // nav with followOnBuild armed, so each tab's first build shows its remembered
  // selection (Family opens on the current item).
  for (auto& n : tabNavs) n.selected = 1;  // default to the first list row
  if (tabIndex(Tab::Family) >= 0) tabNavs[tabIndex(Tab::Family)].selected = fontPane_.highlightedIndex() + 1;
  if (mode_ == Mode::BookFonts) {
    // Each language tab opens on its own font; the pane is rebuilt per tab as it is shown.
    const Tab shown = tab_;
    for (int i = 0; i < visibleTabCount_; i++) {
      tab_ = visibleTabs_[i];
      syncFontPaneToTab();
    }
    tab_ = shown;
    syncFontPaneToTab();
  }
  // Opens with the tab bar focused; a single-tab book screen opens on its list instead.
  if (visibleTabCount_ > 1) tabNavs[tabIndex(tab_)].selected = 0;

  rebuildRowItems();
}

void TextSettingsActivity::onExit() {
  // LOCAL(feat): restore the user's resident SD font if a Font-tab preview swapped it out.
  fontPane_.restore(renderer);
  UiTabListActivity::onExit();
}

// Rebuilds rowItems_ (label + actionValue) for the active tab. Structural —
// call only when tab_ or its backing data (sizes_) changes, never from
// buildScreen(), which just refreshes rowValues_/rowItems_[].value in place.
// The Font tab draws its own list through FontComparePane, so it keeps none.
void TextSettingsActivity::rebuildLangRows() {
  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Chinese) || lang == static_cast<uint8_t>(DictLang::Japanese);
  // Furigana Size only while furigana is on: the book's choice (set on the reader's Text panel),
  // or the global default.
  const bool furigana = bookLangMode() ? cjkBook && langPrefs_.furiganaOn() : SETTINGS.langFurigana != 0;
  langRowCount_ = 0;
  // Vertical and Furigana are per-book checkboxes on the Text panel; Language and the
  // dictionary are per-book only.
  for (int r = 0; r < static_cast<int>(LangRow::Count); r++) {
    const auto row = static_cast<LangRow>(r);
    if (row == LangRow::FuriganaSize && !furigana) continue;
    // A picture book has no text to lay out: only what the dictionary reads.
    const bool show = mode_ == Mode::Picture ? row == LangRow::Language || (row == LangRow::OtherDict && cjkBook)
                      : bookLangMode()
                          ? row == LangRow::Language || row == LangRow::FuriganaSize || row == LangRow::OtherSize ||
                                row == LangRow::OtherLines || row == LangRow::OtherLetters ||
                                row == LangRow::OtherParas || (row == LangRow::OtherDict && cjkBook)
                          : row != LangRow::Language && row != LangRow::OtherDict;
    if (show) langRows_[langRowCount_++] = static_cast<uint8_t>(r);
  }
}

void TextSettingsActivity::rebuildRowItems() {
  // The label tables are indexed by the row enums below, so a row added to either enum without a
  // label (or the reverse) is a compile error rather than a blank row.
  static_assert(std::size(LAYOUT_ROW_NAME_IDS) == static_cast<size_t>(LayoutRow::Count),
                "LAYOUT_ROW_NAME_IDS must name every Layout row");
  static_assert(std::size(STYLE_ROW_NAME_IDS) == static_cast<size_t>(StyleRow::Count),
                "STYLE_ROW_NAME_IDS must name every Style row");
  static_assert(std::size(DICT_ROW_NAME_IDS) == static_cast<size_t>(DictRow::Count),
                "DICT_ROW_NAME_IDS must name every Dictionary row");
  static_assert(std::size(CARD_ROW_NAME_IDS) == static_cast<size_t>(CardRow::Count),
                "CARD_ROW_NAME_IDS must name every Cards row");
  static_assert(std::size(TAB_NAME_IDS) == static_cast<size_t>(Tab::Count), "TAB_NAME_IDS must name every tab");
  static_assert(std::size(LANG_ROW_NAME_IDS) == static_cast<size_t>(LangRow::Count),
                "LANG_ROW_NAME_IDS must name every Lang row");

  if (onFamilyTab()) {
    rowValues_.clear();
    rowItems_.clear();
    return;
  }

  const int count = listCount();
  rowValues_.assign(count, std::string());
  rowItems_.clear();
  rowItems_.reserve(count);
  for (int i = 0; i < count; i++) {
    fui::ListItem item;
    switch (tab_) {
      case Tab::Layout:
        item.label = I18N.get(LAYOUT_ROW_NAME_IDS[layoutRowAt(i)]);
        break;
      case Tab::Style:
        item.label = I18N.get(STYLE_ROW_NAME_IDS[styleRowAt(i)]);
        break;
      case Tab::Dictionary:
        item.label = I18N.get(DICT_ROW_NAME_IDS[dictRowAt(i)]);
        break;
      case Tab::Cards:
        item.label = I18N.get(CARD_ROW_NAME_IDS[i]);
        break;
      case Tab::Language:
        item.label = I18N.get(LANG_ROW_NAME_IDS[langRowAt(i)]);
        break;
      default:
        break;
    }
    item.actionValue = static_cast<int16_t>(i);
    rowItems_.push_back(item);
  }
}

// The selectable sizes belong to the active family, so this runs on entry and
// again after every family change. A family change goes through ensureLoaded(),
// which snaps SETTINGS.fontPointSize into the new family's set — but entry does
// not, so the highlight is resolved by snapping rather than by exact match.
void TextSettingsActivity::rebuildSizeList() {
  const std::vector<uint8_t> points = readerFontPointSizes(registry_, f_.sdFontFamilyName);

  // The stored size can still sit outside this family's set — e.g. the family
  // was deleted while selected, or the card was swapped. Highlight the size the
  // reader actually renders, which getReaderFontId() resolves the same way.
  const uint8_t selectedPt = snapToNearestPointSize(points, *f_.fontPointSize);

  sizes_.clear();
  sizes_.reserve(points.size());
  currentSizeIndex_ = 0;
  for (const uint8_t pt : points) {
    // "pt" is deliberately not translated: it is the typographic unit symbol,
    // written the same way in every language CrossPoint ships.
    char label[12];
    snprintf(label, sizeof(label), "%u pt", pt);
    if (pt == selectedPt) currentSizeIndex_ = static_cast<int>(sizes_.size());
    sizes_.push_back({label, pt});
  }
}

// Only the Font tab needs this: the other tabs get their body rect from the FUI
// content margin set in buildScreen(). Mirrors that margin so the pane's list
// occupies exactly the band a FUI list would.
TextSettingsActivity::PaneGeometry TextSettingsActivity::paneGeometry() const {
  const int previewTop = afterHeader;
  const int tabTop = previewTop + previewHeight;
  const int captionH = renderer.getTextHeight(UI_10_FONT_ID) + metrics_.verticalSpacing;
  const int listTop = tabTop + metrics_.tabBarHeight + metrics_.verticalSpacing;
  const int listHeight = usableHeight - previewHeight - metrics_.tabBarHeight - metrics_.verticalSpacing - captionH;
  return {previewTop, tabTop, listTop, listHeight};
}

void TextSettingsActivity::onTabAction(const int index) {
  if (optionPopup_.isActive()) return;
  if (index < 0 || index >= visibleTabCount_) return;
  if (tab_ != visibleTabs_[index]) {
    tab_ = visibleTabs_[index];
    syncFontPaneToTab();
    rebuildRowItems();
    auto& n = activeNav();
    n.selected = 0;          // tab taps land with the tab bar focused (legacy tap behavior)
    n.followOnBuild = true;  // pull the new tab's viewport to its remembered selection
    requestUpdate();
  }
  // The switched-to tab repaints as the selected pill; a flash overlay on top
  // of it just repaints the pill in the focused style.
  app.clearTapFlash();
}

void TextSettingsActivity::activateIndex(const int index) {
  if (optionPopup_.isActive()) return;
  // Most rows repaint a different surface (popup, preview, new value);
  // a lingering tap flash would gray an unrelated element.
  app.clearTapFlash();
  activateRow(index);
}

bool TextSettingsActivity::handleCustomInput() {
  if (optionPopup_.handleInput(mappedInput, [this] { requestUpdate(); })) return true;  // picker owns input while open
  // LOCAL(feat): the Font tab registers no FUI list, so the base's routeListTouch()
  // has no row rects to hit. Route its taps and swipes here instead. Tab-bar taps
  // still come from the FUI tab pills that buildTabBar() registered.
  if (onFamilyTab()) return handleFamilyTouch();
  return false;
}

bool TextSettingsActivity::handleButtons() {
  // Act on the release, but only when the matching press landed here. Upstream's version
  // acts on a bare wasReleased(), which is wrong for feat: SettingsActivity opens this
  // screen on Confirm PRESS, so the release that ends that same physical click arrives
  // here and would immediately advance the tab. confirmArmed_ doubles as the Confirm
  // latch — it already had exactly this shape for the Font tab's hold-to-pin gesture.
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) backPressActive_ = true;
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) confirmArmed_ = true;

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    const bool originatedHere = backPressActive_;
    backPressActive_ = false;
    if (originatedHere) finish();
    return true;  // swallow either way — a foreign release must not fall through
  }

  // LOCAL(feat): Font-tab rows use tap=commit / hold=pin (like FontSelectionActivity);
  // the tab bar and every other tab keep the simple release-to-activate.
  if (onFamilyTab() && ringPos() != 0) {
    if (confirmArmed_ && mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      if (!pinFiredThisHold_ && mappedInput.getHeldTime() > kPinHoldMs) {
        fontPane_.togglePinSelected();
        activeNav().selected = fontPane_.highlightedIndex() + 1;  // pin re-sort moved the highlighted row
        pinFiredThisHold_ = true;
        requestUpdate();
      }
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      const bool armed = confirmArmed_;
      const bool wasPin = pinFiredThisHold_;
      confirmArmed_ = false;
      pinFiredThisHold_ = false;
      if (armed && !wasPin) activateRow(ringPos() - 1);
      return true;
    }
    return false;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    const bool originatedHere = confirmArmed_;
    confirmArmed_ = false;
    if (originatedHere) {
      if (ringPos() == 0) {
        switchTab();
      } else {
        activateRow(ringPos() - 1);
      }
    }
    return true;  // swallow either way — a foreign release must not fall through
  }

  return false;
}

// LOCAL(feat): gate the ring walk on the compare pane's nav-lock so held or rapid
// input cannot outrun the (slow, SD-loading) bottom preview pane, and mirror the
// resulting ring position onto the pane's highlight.
void TextSettingsActivity::navigateButtons() {
  if (onFamilyTab() && fontPane_.navLocked()) return;
  UiTabListActivity::navigateButtons();
  syncFamilyPaneHighlight();
}

void TextSettingsActivity::syncFamilyPaneHighlight() {
  if (!onFamilyTab()) return;
  if (ringPos() < 1) return;
  const int row = std::clamp(ringPos() - 1, 0, std::max(0, fontPane_.size() - 1));
  // Only on an actual move. setHighlight() arms the pane's nav lock, and this runs from
  // navigateButtons() on EVERY loop pass, not just the ones that moved: re-arming it for a
  // highlight that did not change deadlocked the screen. The lock is cleared by renderPanes(),
  // so a no-op re-arm right after the render left navigateButtons() taking its early return
  // with nothing left to request another render -- one Down into the list and up/down was dead.
  if (fontPane_.highlightedIndex() == row) return;
  fontPane_.setHighlight(row);
}

// Tap/swipe routing for the Font tab. The tab bar is handled by FUI; this covers
// the pane's own list region. Mirrors the base's touch semantics: a tap moves the
// highlight and activates, a vertical swipe pages.
bool TextSettingsActivity::handleFamilyTouch() {
  if (!mappedInput.hasTouch()) return false;

  // Block list/swipe nav while the compare pane is still loading its preview.
  // Tab-bar taps stay live because FUI routes them before this runs.
  if (fontPane_.navLocked()) return false;

  // Touch hold on a row = the Confirm hold in handleButtons() (pin/unpin). The X4 Pro has
  // no Confirm pin at all (BoardConfig.h, XTEINK_X4_PRO), so without this the pin gesture is
  // unreachable there. Resolved before handleListTouch: wasScreenLongPress suppresses the
  // rest of the contact, so the finger lift cannot also commit the font.
  int holdX = 0;
  int holdY = 0;
  if (mappedInput.wasScreenLongPress(holdX, holdY)) {
    if (fontPane_.selectAtPoint(renderer, holdX, holdY)) {
      fontPane_.togglePinSelected();
      activeNav().selected = fontPane_.highlightedIndex() + 1;  // pin re-sort moved the highlighted row
      requestUpdate();
    }
    return true;
  }

  const auto geo = paneGeometry();
  const int count = listCount();

  const int highlighted = std::max(0, ringPos() - 1);

  // Deliberately NOT handleListTouch(): that acts on touch-DOWN, and on this tab moving the
  // highlight loads an SD font into the bottom compare pane and arms the pane's nav lock.
  // A finger placed down to scroll therefore previewed whatever row it landed on ~90ms later
  // (MappedInputManager's TOUCH_DOWN_SELECT_DELAY_MS, which only requires the contact to stay
  // within the 28px stationary slop), and the armed lock then made handleFamilyTouch return
  // early for the rest of the gesture — so the swipe below never ran and the list could not be
  // scrolled at all on a touch-only board. Everything here happens on the lift instead, where
  // wasTouchTap has already rejected anything that travelled past the 60px swipe slop.
  int touched = -1;
  if (mappedInput.wasListItemTapped(touched, count, highlighted, geo.listTop, geo.listHeight,
                                    /*hasSubtitle=*/false)) {
    activeNav().selected = touched + 1;
    syncFamilyPaneHighlight();
    // Two-tap commit. The first tap on a row only previews it, against the committed font
    // shown above; committing applies a global render setting and re-paginates the open book,
    // which is too much to hang off one stray touch on a screen with no physical buttons.
    // "Already highlighted?" is answerable directly now that touch-down moves nothing.
    if (touched != highlighted) {
      requestUpdate();
      return true;
    }
    activateRow(touched);
    return true;
  }

  const int pageItems = GUI.getListPageItems(geo.listHeight, /*hasSubtitle=*/false);
  const int ringSize = count + 1;  // +1 for the tab bar at ring position 0
  const auto swipe = mappedInput.wasSwipe();
  // With the tab bar focused the list still shows the page around the highlighted font, so a
  // swipe pages from there rather than from the first font.
  const int from = ringPos() == 0 ? fontPane_.highlightedIndex() + 1 : ringPos();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    activeNav().selected = ButtonNavigator::nextPageIndex(from, ringSize, pageItems);
    syncFamilyPaneHighlight();
    requestUpdate();
    return true;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    activeNav().selected = ButtonNavigator::previousPageIndex(from, ringSize, pageItems);
    syncFamilyPaneHighlight();
    requestUpdate();
    return true;
  }

  return false;
}

void TextSettingsActivity::buildScreen(UiScreen& screen) {
  // Content sits below the preview pane (render() draws header + preview
  // directly) and above the caption band + button hints.
  const int tabTop = afterHeader + previewHeight;
  const int captionHeight = renderer.getTextHeight(UI_10_FONT_ID) + metrics_.verticalSpacing;
  screen.setContentMargin(
      fui::Insets{static_cast<int16_t>(tabTop), static_cast<int16_t>(renderer.getScreenWidth() - (safeX + safeWidth)),
                  static_cast<int16_t>(bottomReserved + captionHeight), static_cast<int16_t>(safeX)});

  buildTabBar(screen);

  // LOCAL(feat): the Font tab draws its list itself (render() calls
  // FontComparePane::renderList after renderUi), so no FUI list is registered.
  // Only visibleRows is still needed here — the base's page-jump navigation
  // reads it, and syncTabListViewport() is what would normally set it.
  if (onFamilyTab()) {
    const int rows = GUI.getListPageItems(paneGeometry().listHeight, /*hasSubtitle=*/false);
    activeNav().visibleRows = rows > 0 ? rows : 1;
    return;
  }

  // rowItems_ (label/actionValue) was built by rebuildRowItems() when the tab
  // was last switched; only the live value text needs refreshing here, by
  // assigning into the existing rowValues_ strings (no vector growth) rather
  // than building a new items/values vector on every render.
  const int count = listCount();
  for (int i = 0; i < count; i++) {
    switch (tab_) {
      case Tab::Layout:
        rowValues_[i] = layoutValueText(layoutRowAt(i));
        break;
      case Tab::Style: {
        const int row = styleRowAt(i);
        rowValues_[i] = styleRowIsToggle(row) ? std::string() : styleValueText(row);
        break;
      }
      case Tab::Dictionary: {
        const auto row = static_cast<DictRow>(dictRowAt(i));
        if (row == DictRow::GlossBox) {
          rowValues_[i].clear();
        } else if (row == DictRow::SelectButtons) {
          // Names the pair that steps word by word; the other pair moves between rows.
          const uint8_t swap = bookMode() ? book_.swapWordSelectAxes : SETTINGS.swapWordSelectAxes;
          rowValues_[i] = swap ? tr(STR_WORD_SELECT_SIDE) : tr(STR_WORD_SELECT_FRONT);
        } else if (row == DictRow::FontFamily) {
          rowValues_[i] = SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER
                              ? tr(STR_SAME_AS_BOOK)
                              : tr(STR_NOTO_SANS);
        } else {
          rowValues_[i] = dictOptionLabel(row, dictCurrent(row));
        }
        break;
      }
      case Tab::Cards: {
        const auto row = static_cast<CardRow>(i);
        rowValues_[i] = cardOptionLabel(row, cardCurrent(row));
        break;
      }
      case Tab::Language: {
        const auto row = static_cast<LangRow>(langRowAt(i));
        if (row == LangRow::Furigana) {
          rowValues_[i].clear();
        } else {
          rowValues_[i] = langOptionLabel(row, langCurrent(row));
        }
        break;
      }
      default:
        break;
    }
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
    rowItems_[i].toggle = false;  // rowItems_ slots are reused across tabs
    if (tab_ == Tab::Style && styleRowIsToggle(styleRowAt(i))) {
      GUI.setCheckboxRow(rowItems_[i], styleRowChecked(styleRowAt(i)));
    }
    if (tab_ == Tab::Language && langRowAt(i) == static_cast<int>(LangRow::Furigana)) {
      GUI.setCheckboxRow(rowItems_[i], SETTINGS.langFurigana != 0);
    }
    if (tab_ == Tab::Dictionary && dictRowAt(i) == static_cast<int>(DictRow::GlossBox)) {
      GUI.setCheckboxRow(rowItems_[i], bookMode() ? book_.inlineGlossEnabled : SETTINGS.dictInlineGlossEnabled);
    }
  }

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  // No valueInset: sidePadding already insets both edges of the row, so any
  // extra here lands on the trailing side only and the value sits further
  // from the edge than the label does.
  // Titles match the value's font size (smallText) so both sides of a row
  // read as one unit; labels that still don't fit wrap onto a second line.
  // maxLines=2 also marks the style explicitly set (see SettingsActivity).
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  syncTabListViewport(screen, props);
  screen.list(props);
}

const char* TextSettingsActivity::confirmLabelText() const {
  if (ringPos() == 0) {
    // Confirm on the tab bar advances to the next tab.
    const Tab next = visibleTabs_[(tabIndex(tab_) + 1) % visibleTabCount_];
    return I18N.get(TAB_NAME_IDS[static_cast<int>(next)]);
  }
  switch (tab_) {
    case Tab::Layout:
      // Every Layout row opens a picker.
      return tr(STR_SELECT);
    case Tab::Style:
      // Anti-aliasing opens a tri-state picker; the rest toggle
      return styleRowAt(ringPos() - 1) == static_cast<int>(StyleRow::AntiAliasing) ||
                     styleRowAt(ringPos() - 1) == static_cast<int>(StyleRow::PublisherFonts)
                 ? tr(STR_SELECT)
                 : tr(STR_TOGGLE);
    case Tab::Dictionary: {
      const auto row = static_cast<DictRow>(dictRowAt(ringPos() - 1));
      return row == DictRow::GlossBox || row == DictRow::SelectButtons ? tr(STR_TOGGLE) : tr(STR_SELECT);
    }
    case Tab::Language:
      return langRowAt(ringPos() - 1) == static_cast<int>(LangRow::Furigana) ? tr(STR_TOGGLE) : tr(STR_SELECT);
    default:
      return tr(STR_SELECT);
  }
}

void TextSettingsActivity::drawChrome() {
  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer),
                 mode_ == Mode::BookFont    ? tr(STR_FONT)
                 : mode_ == Mode::BookLang  ? tr(STR_TS_LANGUAGE)
                 : mode_ == Mode::Cards     ? tr(STR_SYNC_SCOPE_FLASHCARDS)
                 : mode_ == Mode::BookFonts ? tr(STR_DEFAULT_BOOK_FONT)
                 : mode_ == Mode::Picture   ? tr(STR_DICT_CARD_STYLE)
                                            : tr(STR_TEXT_SETTINGS));

  if (onFamilyTab()) {
    // LOCAL(feat): the Font tab shows the two-pane live compare (committed vs highlighted)
    // in the preview region instead of the shared single-pane preview.
    fontPane_.renderPanes(renderer, afterHeader, previewHeight, safeX, safeWidth);
  } else {
    const char* familyName = fontPane_.committed().name.c_str();
    const char* sizeName = (currentSizeIndex_ >= 0 && currentSizeIndex_ < static_cast<int>(sizes_.size()))
                               ? sizes_[currentSizeIndex_].name.c_str()
                               : "";
    textsettings::renderPreview(renderer, previewLayout_, metrics_.previewPadding, metrics_.verticalSpacing,
                                afterHeader, previewHeight, familyName, sizeName, /*sampleText=*/nullptr,
                                /*showLabel=*/true, safeX, safeWidth);
  }
}

void TextSettingsActivity::drawFooter() {
  if (focusedRowHasNoPreview()) {
    const int captionHeight = renderer.getTextHeight(UI_10_FONT_ID) + metrics_.verticalSpacing;
    const int capY = afterHeader + usableHeight - captionHeight + metrics_.verticalSpacing;
    renderer.drawText(UI_10_FONT_ID, safeX + metrics_.previewPadding, capY, tr(STR_NOT_IN_PREVIEW));
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabelText(), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void TextSettingsActivity::render(RenderLock&&) {
  if (optionPopup_.processRender(renderer, mappedInput)) return;  // picker draws over everything

  // Not UiListActivity::render(): the Font tab's own list is drawn AFTER
  // renderUi(), into the body region the FUI frame leaves empty, and the base
  // frame has no hook there. renderListFrame() is what matters -- it repeats
  // the build while onListRendered() is still correcting the viewport, which
  // is what a single renderUi() call was missing.
  renderListFrame(
      [](void* ctx) {
        auto* self = static_cast<TextSettingsActivity*>(ctx);
        self->renderer.clearScreen();
        self->drawChrome();
        // Tab bar + (on every tab but Font) the active tab's list draw inside the screen builder.
        self->renderUi();
        // LOCAL(feat): drawn after renderUi so it lands in the body region the FUI frame left empty.
        if (self->onFamilyTab()) {
          const auto geo = self->paneGeometry();
          self->fontPane_.renderList(self->renderer, geo.listTop, geo.listHeight, self->safeX, self->safeWidth);
        }
      },
      this);

  drawFooter();
  renderer.displayBuffer();
}

// Font switching runs on the main task from loop(), which deliberately holds no
// RenderLock. ensureLoaded() deletes the resident SdCardFont before loading the
// next one, and the render task walks that same object inside the preview's
// prewarmCache() — so without this lock a font switch can free the mini glyph
// arrays out from under prewarmStyle() (crash: null s.miniGlyphs mid-read/sort).
void TextSettingsActivity::applyFamily() {
  RenderLock lock;
  // LOCAL(feat): apply the compare pane's highlighted font live to global settings.
  const auto& font = fontPane_.highlighted();
  if (const int slot = defaultFontSlot(); slot >= 0) {
    // Picking the Text Settings font itself stores "follow Text Settings", so the default keeps
    // tracking it rather than pinning today's choice.
    char globalKey[CrossPointSettings::BOOK_FONT_KEY_SIZE];
    if (SETTINGS.sdFontFamilyName[0] != '\0') {
      snprintf(globalKey, sizeof(globalKey), "@s%s", SETTINGS.sdFontFamilyName);
    } else {
      snprintf(globalKey, sizeof(globalKey), "@b%u", static_cast<unsigned>(SETTINGS.fontFamily));
    }
    const char* key = font.key == globalKey ? "" : font.key.c_str();
    snprintf(SETTINGS.bookLangFont[slot], CrossPointSettings::BOOK_FONT_KEY_SIZE, "%s", key);
    fontPane_.commitHighlighted();
    return;
  }
  constexpr size_t kNameSize = sizeof(SETTINGS.sdFontFamilyName);
  static_assert(sizeof(book_.sdFontFamilyName) == kNameSize, "sdFontFamilyName size mismatch");
  if (font.isBuiltin) {
    *f_.fontFamily = font.settingIndex;
    f_.sdFontFamilyName[0] = '\0';
  } else if (registry_) {
    const int sdIdx = font.settingIndex - CrossPointSettings::BUILTIN_FONT_COUNT;
    const auto& families = registry_->getFamilies();
    if (sdIdx >= static_cast<int>(families.size())) return;
    strncpy(f_.sdFontFamilyName, families[sdIdx].name.c_str(), kNameSize - 1);
    f_.sdFontFamilyName[kNameSize - 1] = '\0';
  } else {
    return;
  }
  if (bookMode()) {
    // The loader snaps only the global size, so keep the book's size inside the new family's set.
    *f_.fontPointSize = snapToNearestPointSize(readerFontPointSizes(registry_, f_.sdFontFamilyName), *f_.fontPointSize);
    applyBook();
  }
  sdFontSystem.ensureLoaded(renderer);  // also unloads the previously resident SD font
  fontPane_.commitHighlighted();        // move the top (committed) pane onto the applied font

  // The new family ships its own set of point sizes, and ensureLoaded() may have
  // snapped the selection into it, so the size list has to be rebuilt.
  rebuildSizeList();
}

void TextSettingsActivity::activateRow(int row) {
  switch (tab_) {
    case Tab::FontEn:
    case Tab::FontZh:
    case Tab::FontJa:
    case Tab::Family:
      // Re-applying the font already in use costs a settings write and a re-pagination for
      // no visible change, so skip it — the same guard the size picker carries. applyFamily()
      // ends in commitHighlighted(), so the pane's committed entry is what is really in use.
      if (fontPane_.empty() || fontPane_.highlighted().key == fontPane_.committed().key) break;
      // LOCAL(feat): `row` is the pane's highlighted index; apply it live.
      applyFamily();
      // Persist immediately (#2806): the parent's result callback only fires on a normal
      // finish(), so relying on it loses the change when this screen is left via the home
      // gesture/key or a sleep. Saved here, outside applyFamily()'s RenderLock (released on
      // return), so the SD write does not happen under it.
      persist();
      requestUpdate();
      break;
    case Tab::Layout:
      confirmLayoutRow(layoutRowAt(row));
      break;
    case Tab::Style:
      confirmStyleRow(styleRowAt(row));
      break;
    case Tab::Dictionary:
      confirmDictRow(dictRowAt(row));
      break;
    case Tab::Cards:
      confirmCardRow(row);
      break;
    case Tab::Language:
      confirmLangRow(langRowAt(row));
      break;
    default:
      break;
  }
}

// Same RenderLock rationale as applyFamily(): a size change reloads the SD font
// file, which frees and replaces the SdCardFont the render task may be reading.
void TextSettingsActivity::applySize(int listIndex) {
  RenderLock lock;

  currentSizeIndex_ = listIndex;
  *f_.fontPointSize = sizes_[listIndex].pointSize;
  applyBook();
  sdFontSystem.ensureLoaded(renderer);
}

bool TextSettingsActivity::barRow(const LayoutRow row) {
  return row == LayoutRow::TopBarSize || row == LayoutRow::TopBarFont || row == LayoutRow::BottomBarSize ||
         row == LayoutRow::BottomBarFont;
}

int TextSettingsActivity::barSizeChoices(uint8_t* out) {
  int n = 0;
  for (const uint8_t pt : ReaderStatusBarConfig::TEXT_SIZES) {
    if (pt < ReaderStatusBarConfig::DEFAULT_TEXT_SIZE && !SdCardFontSystem::uiFontSupported()) continue;
    out[n++] = pt;
  }
  return n;
}

namespace {
constexpr int kBarSizeMax = static_cast<int>(std::size(ReaderStatusBarConfig::TEXT_SIZES));

std::string barSizeLabel(const uint8_t pt) {
  char buf[16];
  snprintf(buf, sizeof(buf), tr(STR_POINT_SIZE_VALUE_FORMAT), static_cast<unsigned>(pt));
  return buf;
}

const char* barFontLabel(const uint8_t font) {
  return I18N.get(font == ReaderStatusBarConfig::FONT_BOOK ? StrId::STR_BAR_FONT_BOOK : StrId::STR_UI_FONT);
}

std::string globalLabel(const std::string& value) {
  char buf[48];
  snprintf(buf, sizeof(buf), tr(STR_GLOBAL_VALUE_FMT), value.c_str());
  return buf;
}
}  // namespace

std::string TextSettingsActivity::barValueText(const LayoutRow row) const {
  const bool top = row == LayoutRow::TopBarSize || row == LayoutRow::TopBarFont;
  const ReaderStatusBarConfig& global = top ? SETTINGS.topStatusBar : SETTINGS.bottomStatusBar;
  const ReaderStatusBar::BookText own = ReaderStatusBar::bookText(top);
  if (row == LayoutRow::TopBarSize || row == LayoutRow::BottomBarSize) {
    return own.size == ReaderStatusBar::BookText::GLOBAL ? globalLabel(barSizeLabel(global.textSize))
                                                         : barSizeLabel(own.size);
  }
  return own.font == ReaderStatusBar::BookText::GLOBAL ? globalLabel(barFontLabel(global.font))
                                                       : std::string(barFontLabel(own.font));
}

void TextSettingsActivity::confirmBarRow(const LayoutRow row) {
  const bool top = row == LayoutRow::TopBarSize || row == LayoutRow::TopBarFont;
  const bool sizeRow = row == LayoutRow::TopBarSize || row == LayoutRow::BottomBarSize;
  const ReaderStatusBarConfig& global = top ? SETTINGS.topStatusBar : SETTINGS.bottomStatusBar;
  const ReaderStatusBar::BookText own = ReaderStatusBar::bookText(top);
  std::vector<std::string> options;
  int current = 0;
  if (sizeRow) {
    uint8_t sizes[kBarSizeMax];
    const int n = barSizeChoices(sizes);
    options.reserve(n + 1);
    options.push_back(globalLabel(barSizeLabel(global.textSize)));
    for (int i = 0; i < n; ++i) {
      options.push_back(barSizeLabel(sizes[i]));
      if (sizes[i] == own.size) current = i + 1;
    }
  } else {
    options.reserve(3);
    options.push_back(globalLabel(barFontLabel(global.font)));
    options.emplace_back(barFontLabel(ReaderStatusBarConfig::FONT_UI));
    options.emplace_back(barFontLabel(ReaderStatusBarConfig::FONT_BOOK));
    if (own.font == ReaderStatusBarConfig::FONT_UI) current = 1;
    if (own.font == ReaderStatusBarConfig::FONT_BOOK) current = 2;
  }
  const auto rowIndex = static_cast<int>(row);
  optionPopup_.show(LAYOUT_ROW_NAME_IDS[rowIndex], options, current, [this, top, sizeRow](int idx) {
    ReaderStatusBar::BookText text = ReaderStatusBar::bookText(top);
    if (sizeRow) {
      uint8_t sizes[kBarSizeMax];
      const int n = barSizeChoices(sizes);
      if (idx < 0 || idx > n) return;
      text.size = idx == 0 ? ReaderStatusBar::BookText::GLOBAL : sizes[idx - 1];
    } else {
      if (idx < 0 || idx > 2) return;
      text.font = idx == 0   ? ReaderStatusBar::BookText::GLOBAL
                  : idx == 1 ? ReaderStatusBarConfig::FONT_UI
                             : ReaderStatusBarConfig::FONT_BOOK;
    }
    {
      // The bar faces are swapped under the lock: the render task may be drawing with one.
      RenderLock lock;
      ReaderStatusBar::setBookText(top, text, /*save=*/false);
      sdFontSystem.syncStatusBarFonts(renderer);
    }
    ReaderStatusBar::setBookText(top, text);  // SD write outside the lock
    SdDebugLog::log("TXS", "book bar %s size=%u font=%u", top ? "top" : "bottom", text.size, text.font);
  });
  requestUpdate();
}

void TextSettingsActivity::confirmLayoutRow(int row) {
  if (barRow(static_cast<LayoutRow>(row))) {
    confirmBarRow(static_cast<LayoutRow>(row));
    return;
  }
  switch (static_cast<LayoutRow>(row)) {
    case LayoutRow::FontSize: {
      std::vector<std::string> names;
      names.reserve(sizes_.size());
      for (const auto& size : sizes_) names.push_back(size.name);
      optionPopup_.show(StrId::STR_TS_FONT_SIZE, names, currentSizeIndex_, [this](int idx) {
        if (idx == currentSizeIndex_ || idx < 0 || idx >= static_cast<int>(sizes_.size())) return;
        applySize(idx);
        persist();  // persist immediately (#2806); outside applySize()'s RenderLock
      });
      requestUpdate();
      break;
    }
    case LayoutRow::ParaSpacing:
      optionPopup_.show(StrId::STR_TS_PARA_SPACING, PARA_SPACING_IDS, static_cast<int>(std::size(PARA_SPACING_IDS)),
                        *f_.paragraphSpacing, [this](int idx) {
                          *f_.paragraphSpacing = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    case LayoutRow::ParaIndent:
      optionPopup_.show(StrId::STR_TS_INDENT, PARA_INDENT_IDS, static_cast<int>(std::size(PARA_INDENT_IDS)),
                        *f_.paragraphIndent, [this](int idx) {
                          *f_.paragraphIndent = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    case LayoutRow::LineSpacing:
      optionPopup_.show(StrId::STR_LINE_SPACING, LINE_SPACING_IDS, static_cast<int>(std::size(LINE_SPACING_IDS)),
                        *f_.lineSpacing, [this](int idx) {
                          *f_.lineSpacing = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    case LayoutRow::Alignment:
      optionPopup_.show(StrId::STR_ALIGNMENT, ALIGNMENT_IDS, static_cast<int>(std::size(ALIGNMENT_IDS)),
                        *f_.paragraphAlignment, [this](int idx) {
                          *f_.paragraphAlignment = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    case LayoutRow::WordSpacing: {
      const int cur =
          (std::clamp<int>(*f_.wordSpacing, WORD_SPACING_MIN, WORD_SPACING_MAX) - WORD_SPACING_MIN) / WORD_SPACING_STEP;
      optionPopup_.show(StrId::STR_WORD_SPACING, WORD_SPACING_IDS, static_cast<int>(std::size(WORD_SPACING_IDS)), cur,
                        [this](int idx) {
                          *f_.wordSpacing = static_cast<uint8_t>(WORD_SPACING_MIN + idx * WORD_SPACING_STEP);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    }
    case LayoutRow::CharacterSpacing:
      optionPopup_.show(StrId::STR_TS_LETTER_SPACING, CHARACTER_SPACING_IDS,
                        static_cast<int>(std::size(CHARACTER_SPACING_IDS)), *f_.characterSpacing, [this](int idx) {
                          *f_.characterSpacing = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      break;
    case LayoutRow::ScreenMargin: {
      std::vector<std::string> options;
      options.reserve(CrossPointSettings::SCREEN_MARGIN_OPTION_COUNT);
      for (int i = 0; i < CrossPointSettings::SCREEN_MARGIN_OPTION_COUNT; ++i) {
        options.push_back(std::to_string(CrossPointSettings::screenMarginOption(i)));
      }
      const int cur = CrossPointSettings::screenMarginIndex(*f_.screenMargin);
      optionPopup_.show(StrId::STR_TS_MARGIN, options, cur, [this](int idx) {
        *f_.screenMargin = CrossPointSettings::screenMarginOption(idx);
        persist();  // persist immediately (#2806)
      });
      requestUpdate();
      break;
    }
    case LayoutRow::ScreenMarginVertical: {
      // "Same as sides" first, then the side margin's choices.
      std::vector<std::string> options;
      options.reserve(CrossPointSettings::SCREEN_MARGIN_OPTION_COUNT + 1);
      options.emplace_back(tr(STR_SAME_AS_SIDES));
      for (int i = 0; i < CrossPointSettings::SCREEN_MARGIN_OPTION_COUNT; ++i) {
        options.push_back(std::to_string(CrossPointSettings::screenMarginOption(i)));
      }
      const uint8_t v = *f_.screenMarginVertical;
      const int cur =
          v == CrossPointSettings::SCREEN_MARGIN_SAME_AS_SIDES ? 0 : 1 + CrossPointSettings::screenMarginIndex(v);
      optionPopup_.show(StrId::STR_TS_MARGIN_VERTICAL, options, cur, [this](int idx) {
        *f_.screenMarginVertical = idx <= 0 ? CrossPointSettings::SCREEN_MARGIN_SAME_AS_SIDES
                                            : CrossPointSettings::screenMarginOption(idx - 1);
        persist();
      });
      requestUpdate();
      break;
    }

    default:
      break;
  }
}

std::string TextSettingsActivity::layoutValueText(int row) const {
  if (barRow(static_cast<LayoutRow>(row))) return barValueText(static_cast<LayoutRow>(row));
  switch (static_cast<LayoutRow>(row)) {
    case LayoutRow::FontSize:
      return currentSizeIndex_ >= 0 && currentSizeIndex_ < static_cast<int>(sizes_.size())
                 ? sizes_[currentSizeIndex_].name
                 : std::string();
    case LayoutRow::LineSpacing: {
      const uint8_t v = *f_.lineSpacing;
      return I18N.get(LINE_SPACING_IDS[v < std::size(LINE_SPACING_IDS) ? v : CrossPointSettings::LINE_SPACING_120]);
    }
    case LayoutRow::ParaSpacing: {
      const uint8_t v = *f_.paragraphSpacing;
      return v < std::size(PARA_SPACING_IDS) ? I18N.get(PARA_SPACING_IDS[v]) : I18N.get(StrId::STR_NORMAL);
    }
    case LayoutRow::ParaIndent: {
      const uint8_t v = *f_.paragraphIndent;
      return v < std::size(PARA_INDENT_IDS) ? I18N.get(PARA_INDENT_IDS[v]) : I18N.get(StrId::STR_BOOK);
    }
    case LayoutRow::Alignment: {
      const uint8_t v = *f_.paragraphAlignment;
      return v < std::size(ALIGNMENT_IDS) ? I18N.get(ALIGNMENT_IDS[v]) : I18N.get(StrId::STR_JUSTIFY);
    }
    case LayoutRow::WordSpacing:
      return std::to_string(*f_.wordSpacing) + "%";
    case LayoutRow::CharacterSpacing: {
      const uint8_t v = *f_.characterSpacing;
      return v < std::size(CHARACTER_SPACING_IDS) ? I18N.get(CHARACTER_SPACING_IDS[v])
                                                  : I18N.get(StrId::STR_SPACING_ZERO);
    }
    case LayoutRow::ScreenMargin:
      return std::to_string(*f_.screenMargin);
    case LayoutRow::ScreenMarginVertical:
      return *f_.screenMarginVertical == CrossPointSettings::SCREEN_MARGIN_SAME_AS_SIDES
                 ? std::string(tr(STR_SAME_AS_SIDES))
                 : std::to_string(*f_.screenMarginVertical);

    default:
      return "";
  }
}

void TextSettingsActivity::confirmStyleRow(int row) {
  switch (static_cast<StyleRow>(row)) {
    case StyleRow::FocusReading:
      *f_.focusReadingEnabled = !*f_.focusReadingEnabled;
      break;
    case StyleRow::Hyphenation:
      *f_.hyphenationEnabled = !*f_.hyphenationEnabled;
      persist();  // a book field: saves to the book in a book mode
      requestUpdate();
      return;
    case StyleRow::EmbeddedStyle:
      *f_.embeddedStyle = !*f_.embeddedStyle;
      break;
    case StyleRow::PublisherFonts:
      optionPopup_.show(StrId::STR_PUBLISHER_FONTS, PUBLISHER_FONTS_IDS,
                        static_cast<int>(std::size(PUBLISHER_FONTS_IDS)), *f_.publisherFonts, [this](int idx) {
                          *f_.publisherFonts = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      return;
    case StyleRow::AntiAliasing:
      // Tri-state picker, not a toggle: negating it made Sharp unreachable (!2 == 0).
      optionPopup_.show(StrId::STR_TS_ANTI_ALIASING, TEXT_AA_IDS, static_cast<int>(std::size(TEXT_AA_IDS)),
                        *f_.textAntiAliasing, [this](int idx) {
                          *f_.textAntiAliasing = static_cast<uint8_t>(idx);
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      return;
    case StyleRow::TextWeight:
      optionPopup_.show(StrId::STR_TS_TEXT_WEIGHT, TEXT_WEIGHT_IDS, static_cast<int>(std::size(TEXT_WEIGHT_IDS)),
                        *f_.textWeight, [this](int idx) {
                          {
                            // Same RenderLock rationale as applySize(): the reload replaces the
                            // TTF face the render task may be drawing with.
                            RenderLock lock;
                            *f_.textWeight = static_cast<uint8_t>(idx);
                            applyBook();
                            sdFontSystem.ensureLoaded(renderer);
                          }
                          persist();  // persist immediately (#2806)
                        });
      requestUpdate();
      return;

    default:
      return;
  }
  persist();  // persist immediately (#2806); a book field in a book mode
  requestUpdate();
}

std::string TextSettingsActivity::styleValueText(int row) const {
  switch (static_cast<StyleRow>(row)) {
    case StyleRow::PublisherFonts: {
      const uint8_t v = *f_.publisherFonts;
      return v < std::size(PUBLISHER_FONTS_IDS) ? I18N.get(PUBLISHER_FONTS_IDS[v])
                                                : I18N.get(StrId::STR_PUBLISHER_FONTS_ACCENTS);
    }
    case StyleRow::AntiAliasing: {
      const uint8_t v = *f_.textAntiAliasing;
      return v < std::size(TEXT_AA_IDS) ? I18N.get(TEXT_AA_IDS[v]) : I18N.get(StrId::STR_TEXT_AA_ANTIALIASED);
    }
    case StyleRow::TextWeight: {
      const uint8_t v = *f_.textWeight;
      return v < std::size(TEXT_WEIGHT_IDS) ? I18N.get(TEXT_WEIGHT_IDS[v]) : I18N.get(StrId::STR_NORMAL);
    }

    default:
      return "";
  }
}

// On/off Style rows draw a checkbox; the rest show their value text.
bool TextSettingsActivity::styleRowIsToggle(int row) {
  const auto r = static_cast<StyleRow>(row);
  return r == StyleRow::FocusReading || r == StyleRow::Hyphenation || r == StyleRow::EmbeddedStyle;
}

bool TextSettingsActivity::styleRowChecked(int row) const {
  switch (static_cast<StyleRow>(row)) {
    case StyleRow::FocusReading:
      return *f_.focusReadingEnabled;
    case StyleRow::Hyphenation:
      return *f_.hyphenationEnabled;
    case StyleRow::EmbeddedStyle:
      return *f_.embeddedStyle;

    default:
      return false;
  }
}

// --- Dictionary tab ---
// Pickers list the inherit choices first, then the values. Global rows store index-coded values
// (0 = Same as Text / Same as Main); book rows store a value or a ReaderOverride sentinel.

namespace {
using RO = CrossPointSettings::ReaderOverride;
constexpr uint8_t kCharCount = CrossPointSettings::CHARACTER_SPACING_MAX + 1;
constexpr uint8_t kLineCount = CrossPointSettings::LINE_COMPRESSION_COUNT;

enum class DictKind : uint8_t { Size, Line, Char, Para };

// Paragraph gap levels, in quarter lines.
constexpr StrId DICT_PARA_SPACING_IDS[] = {StrId::STR_STATE_OFF, StrId::STR_SMALL, StrId::STR_NORMAL, StrId::STR_LARGE,
                                           StrId::STR_X_LARGE};
static_assert(std::size(DICT_PARA_SPACING_IDS) == CrossPointSettings::DICT_PARA_SPACING_MAX + 1,
              "a label per dictionary paragraph spacing level");
constexpr int kParaCount = static_cast<int>(std::size(DICT_PARA_SPACING_IDS));

// By DictRow value (a private enum; dictPrefix() asserts the numbers).
DictKind dictKindOf(const int row) {
  switch (row) {
    case 3:  // FontSize
    case 7:  // OtherFontSize
      return DictKind::Size;
    case 4:  // LineSpacing
    case 8:  // OtherLineSpacing
      return DictKind::Line;
    case 6:   // ParaSpacing
    case 10:  // OtherParaSpacing
      return DictKind::Para;
    default:
      return DictKind::Char;
  }
}

const uint8_t* dictSizes(size_t& count) {
  return dictFontPointSizeList(SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER, count);
}

// Index of `pt` in the definition size list, snapped to the nearest offered size.
int dictSizeIndex(const uint8_t pt) {
  size_t count = 0;
  const uint8_t* sizes = dictSizes(count);
  const uint8_t snapped = snapToNearestPointSize(sizes, count, pt);
  for (size_t i = 0; i < count; i++) {
    if (sizes[i] == snapped) return static_cast<int>(i);
  }
  return 0;
}

std::string dictValueLabel(const DictKind kind, const int value) {
  switch (kind) {
    case DictKind::Size: {
      size_t count = 0;
      const uint8_t* sizes = dictSizes(count);
      char buf[16];
      snprintf(buf, sizeof(buf), tr(STR_POINT_SIZE_VALUE_FORMAT),
               static_cast<unsigned>(sizes[std::clamp<int>(value, 0, static_cast<int>(count) - 1)]));
      return buf;
    }
    case DictKind::Line:
      return I18N.get(DICT_LINE_SPACING_IDS[std::clamp<int>(value, 0, kLineCount - 1) + 1]);
    case DictKind::Para:
      return I18N.get(DICT_PARA_SPACING_IDS[std::clamp<int>(value, 0, kParaCount - 1)]);
    default:
      return I18N.get(CHARACTER_SPACING_IDS[std::clamp<int>(value, 0, kCharCount - 1)]);
  }
}

int dictValueCount(const DictKind kind) {
  if (kind == DictKind::Size) {
    size_t count = 0;
    dictSizes(count);
    return static_cast<int>(count);
  }
  if (kind == DictKind::Para) return kParaCount;
  return kind == DictKind::Line ? kLineCount : kCharCount;
}
}  // namespace

int TextSettingsActivity::dictPrefix(const DictRow row) const {
  static_assert(static_cast<int>(DictRow::FontSize) == 3 && static_cast<int>(DictRow::LineSpacing) == 4 &&
                    static_cast<int>(DictRow::ParaSpacing) == 6 && static_cast<int>(DictRow::OtherFontSize) == 7 &&
                    static_cast<int>(DictRow::OtherLineSpacing) == 8 &&
                    static_cast<int>(DictRow::OtherParaSpacing) == 10,
                "dictKindOf() numbers the DictRow values");
  static_assert(RO::OTHER_DICT_GLOBAL == RO::DICT_LINE_SPACING_GLOBAL &&
                    RO::OTHER_DICT_SAME_AS_MAIN == RO::DICT_LINE_SPACING_SAME_AS_TEXT,
                "book line spacing shares the other-dictionary sentinels");
  const bool sameAs = row == DictRow::LineSpacing || row >= DictRow::OtherFontSize;
  return (bookMode() ? 1 : 0) + (sameAs ? 1 : 0);
}

int TextSettingsActivity::dictOptionCount(const DictRow row) const {
  return dictPrefix(row) + dictValueCount(dictKindOf(static_cast<int>(row)));
}

int TextSettingsActivity::dictCurrent(const DictRow row) const {
  const int p = dictPrefix(row);
  // A book's other-language rows and its line spacing share one sentinel pair.
  const auto bookOption = [p](const uint8_t v, const int value) {
    if (v == RO::OTHER_DICT_GLOBAL) return 0;        // == DICT_LINE_SPACING_GLOBAL
    if (v == RO::OTHER_DICT_SAME_AS_MAIN) return 1;  // == DICT_LINE_SPACING_SAME_AS_TEXT
    return p + value;
  };
  switch (row) {
    case DictRow::FontSize:
      if (bookMode()) {
        return book_.dictFontPointSize == RO::DICT_FONT_SIZE_GLOBAL ? 0 : p + dictSizeIndex(book_.dictFontPointSize);
      }
      return dictSizeIndex(SETTINGS.dictionaryFontPointSize);
    case DictRow::CharSpacing: {
      const uint8_t v = bookMode() ? book_.dictCharacterSpacing : SETTINGS.dictCharacterSpacing;
      return v >= kCharCount ? 0 : p + v;
    }
    case DictRow::LineSpacing:
      if (bookMode()) return bookOption(book_.dictLineSpacing, std::min<int>(book_.dictLineSpacing, kLineCount - 1));
      return std::min<int>(SETTINGS.dictLineSpacingIdx, kLineCount);
    case DictRow::OtherFontSize:
      if (bookMode()) return bookOption(book_.otherDictFontPointSize, dictSizeIndex(book_.otherDictFontPointSize));
      return SETTINGS.otherDictFontPointSize < CrossPointSettings::DICT_FONT_POINT_MIN
                 ? 0
                 : p + dictSizeIndex(SETTINGS.otherDictFontPointSize);
    case DictRow::OtherLineSpacing:
      if (bookMode()) {
        return bookOption(book_.otherDictLineSpacing, std::min<int>(book_.otherDictLineSpacing, kLineCount - 1));
      }
      return std::min<int>(SETTINGS.otherDictLineSpacingIdx, kLineCount);
    case DictRow::OtherCharSpacing:
      if (bookMode()) {
        return bookOption(book_.otherDictCharSpacing, std::min<int>(book_.otherDictCharSpacing, kCharCount - 1));
      }
      return std::min<int>(SETTINGS.otherDictCharSpacingIdx, kCharCount);
    case DictRow::ParaSpacing: {
      const uint8_t v = bookMode() ? book_.dictParaSpacing : SETTINGS.dictParaSpacing;
      return v >= kParaCount ? 0 : p + v;
    }
    case DictRow::OtherParaSpacing:
      if (bookMode()) {
        return bookOption(book_.otherDictParaSpacing, std::min<int>(book_.otherDictParaSpacing, kParaCount - 1));
      }
      return std::min<int>(SETTINGS.otherDictParaSpacingIdx, kParaCount);
    default:
      return 0;
  }
}

std::string TextSettingsActivity::globalDictValueText(const DictRow row) const {
  switch (row) {
    case DictRow::FontSize:
      return dictValueLabel(DictKind::Size, dictSizeIndex(SETTINGS.dictionaryFontPointSize));
    case DictRow::CharSpacing:
      return dictValueLabel(DictKind::Char, SETTINGS.dictCharacterSpacing);
    case DictRow::LineSpacing:
      return SETTINGS.dictLineSpacingIdx == 0 ? std::string(tr(STR_SAME_AS_TEXT))
                                              : dictValueLabel(DictKind::Line, SETTINGS.dictLineSpacingIdx - 1);
    case DictRow::OtherFontSize:
      return SETTINGS.otherDictFontPointSize < CrossPointSettings::DICT_FONT_POINT_MIN
                 ? std::string(tr(STR_SAME_AS_MAIN))
                 : dictValueLabel(DictKind::Size, dictSizeIndex(SETTINGS.otherDictFontPointSize));
    case DictRow::OtherLineSpacing:
      return SETTINGS.otherDictLineSpacingIdx == 0
                 ? std::string(tr(STR_SAME_AS_MAIN))
                 : dictValueLabel(DictKind::Line, SETTINGS.otherDictLineSpacingIdx - 1);
    case DictRow::OtherCharSpacing:
      return SETTINGS.otherDictCharSpacingIdx == 0
                 ? std::string(tr(STR_SAME_AS_MAIN))
                 : dictValueLabel(DictKind::Char, SETTINGS.otherDictCharSpacingIdx - 1);
    case DictRow::ParaSpacing:
      return dictValueLabel(DictKind::Para, SETTINGS.dictParaSpacing);
    case DictRow::OtherParaSpacing:
      return SETTINGS.otherDictParaSpacingIdx == 0
                 ? std::string(tr(STR_SAME_AS_MAIN))
                 : dictValueLabel(DictKind::Para, SETTINGS.otherDictParaSpacingIdx - 1);
    default:
      return "";
  }
}

std::string TextSettingsActivity::dictOptionLabel(const DictRow row, const int option) const {
  const int p = dictPrefix(row);
  if (option >= p) return dictValueLabel(dictKindOf(static_cast<int>(row)), option - p);
  if (bookMode() && option == 0) {
    char buf[64];
    snprintf(buf, sizeof(buf), tr(STR_GLOBAL_VALUE_FMT), globalDictValueText(row).c_str());
    return buf;
  }
  return row == DictRow::LineSpacing ? tr(STR_SAME_AS_TEXT) : tr(STR_SAME_AS_MAIN);
}

void TextSettingsActivity::setDictOption(const DictRow row, const int option) {
  const int p = dictPrefix(row);
  const int value = option - p;  // < 0: an inherit choice
  size_t count = 0;
  const uint8_t* sizes = dictSizes(count);
  const auto sizeAt = [&](const int i) { return sizes[std::clamp<int>(i, 0, static_cast<int>(count) - 1)]; };
  // Book sentinel for an inherit choice: option 0 Global, option 1 Same as Text / Same as Main.
  const auto bookInherit = [](const int opt) { return opt == 0 ? RO::OTHER_DICT_GLOBAL : RO::OTHER_DICT_SAME_AS_MAIN; };
  switch (row) {
    case DictRow::FontSize:
      if (bookMode()) {
        book_.dictFontPointSize = value < 0 ? RO::DICT_FONT_SIZE_GLOBAL : sizeAt(value);
      } else {
        SETTINGS.dictionaryFontPointSize = sizeAt(value);
      }
      break;
    case DictRow::CharSpacing:
      if (bookMode()) {
        book_.dictCharacterSpacing = value < 0 ? RO::DICT_CHAR_SPACING_GLOBAL : static_cast<uint8_t>(value);
      } else {
        SETTINGS.dictCharacterSpacing = static_cast<uint8_t>(std::max(value, 0));
      }
      break;
    case DictRow::LineSpacing:
      if (bookMode()) {
        book_.dictLineSpacing = value < 0 ? bookInherit(option) : static_cast<uint8_t>(value);
      } else {
        SETTINGS.dictLineSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case DictRow::OtherFontSize:
      if (bookMode()) {
        book_.otherDictFontPointSize = value < 0 ? bookInherit(option) : sizeAt(value);
      } else {
        SETTINGS.otherDictFontPointSize = value < 0 ? 0 : sizeAt(value);
      }
      break;
    case DictRow::OtherLineSpacing:
      if (bookMode()) {
        book_.otherDictLineSpacing = value < 0 ? bookInherit(option) : static_cast<uint8_t>(value);
      } else {
        SETTINGS.otherDictLineSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case DictRow::OtherCharSpacing:
      if (bookMode()) {
        book_.otherDictCharSpacing = value < 0 ? bookInherit(option) : static_cast<uint8_t>(value);
      } else {
        SETTINGS.otherDictCharSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case DictRow::ParaSpacing:
      if (bookMode()) {
        book_.dictParaSpacing = value < 0 ? RO::DICT_PARA_SPACING_GLOBAL : static_cast<uint8_t>(value);
      } else {
        SETTINGS.dictParaSpacing = static_cast<uint8_t>(std::max(value, 0));
      }
      break;
    case DictRow::OtherParaSpacing:
      if (bookMode()) {
        book_.otherDictParaSpacing = value < 0 ? bookInherit(option) : static_cast<uint8_t>(value);
      } else {
        SETTINGS.otherDictParaSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    default:
      break;
  }
}

void TextSettingsActivity::confirmDictRow(const int r) {
  const auto row = static_cast<DictRow>(r);
  switch (row) {
    case DictRow::GlossBox:
      if (bookMode()) {
        book_.inlineGlossEnabled = book_.inlineGlossEnabled ? 0 : 1;
      } else {
        SETTINGS.dictInlineGlossEnabled = SETTINGS.dictInlineGlossEnabled ? 0 : 1;
      }
      persist();
      requestUpdate();
      return;
    case DictRow::SelectButtons:
      // Input only: nothing to re-lay out.
      if (bookMode()) {
        book_.swapWordSelectAxes = book_.swapWordSelectAxes ? 0 : 1;
      } else {
        SETTINGS.swapWordSelectAxes = SETTINGS.swapWordSelectAxes ? 0 : 1;
      }
      persist();
      requestUpdate();
      return;
    case DictRow::FontFamily: {
      static constexpr StrId kFamilies[] = {StrId::STR_NOTO_SANS, StrId::STR_SAME_AS_BOOK};
      const int cur = SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER ? 1 : 0;
      optionPopup_.show(StrId::STR_TS_FONT_FAMILY, kFamilies, static_cast<int>(std::size(kFamilies)), cur,
                        [this](int idx) {
                          SETTINGS.dictionaryFontFamily =
                              idx == 1 ? CrossPointSettings::DICT_FONT_MATCH_READER : CrossPointSettings::NOTOSANS;
                          persist();
                        });
      requestUpdate();
      return;
    }
    default: {
      // Dictionary screens only: persisted, nothing on the page to re-lay out.
      const int count = dictOptionCount(row);
      std::vector<std::string> labels;
      labels.reserve(count);
      for (int i = 0; i < count; i++) labels.push_back(dictOptionLabel(row, i));
      optionPopup_.show(DICT_ROW_NAME_IDS[r], labels, dictCurrent(row), [this, row](int idx) {
        setDictOption(row, idx);
        persist();
      });
      requestUpdate();
      return;
    }
  }
}

namespace {
// Re-count After: Off, then FC_RECOUNT_STEP-minute steps up to FC_RECOUNT_MAX.
constexpr int kRecountOptions = CrossPointSettings::FC_RECOUNT_MAX / CrossPointSettings::FC_RECOUNT_STEP + 1;
constexpr StrId kInlineMinuteIds[] = {StrId::STR_STATE_OFF, StrId::STR_MIN_1,  StrId::STR_MIN_5, StrId::STR_MIN_10,
                                      StrId::STR_MIN_15,    StrId::STR_MIN_20, StrId::STR_MIN_30};
constexpr StrId kInlineCardIds[] = {StrId::STR_CARDS_1, StrId::STR_CARDS_2, StrId::STR_CARDS_3, StrId::STR_CARDS_5,
                                    StrId::STR_CARDS_10};
static_assert(std::size(kInlineMinuteIds) == std::size(CrossPointSettings::FC_INLINE_MINUTES),
              "a Review While Reading label per interval");
static_assert(std::size(kInlineCardIds) == std::size(CrossPointSettings::FC_INLINE_CARDS),
              "a Cards Per Review label per count");
}  // namespace

// Option 0 of the three style rows is Same as Dict; the rest follow the dictionary rows' lists.
// The card face rows (font size through card type) a book can set for itself.
bool TextSettingsActivity::cardStyleRow(const CardRow row) { return row <= CardRow::CardType; }

uint8_t* TextSettingsActivity::cardField(const CardRow row) {
  const bool book = bookMode();
  switch (row) {
    case CardRow::FontSize:
      return book ? &book_.cardFontPointSize : &SETTINGS.cardFontPointSize;
    case CardRow::LineSpacing:
      return book ? &book_.cardLineSpacingIdx : &SETTINGS.cardLineSpacingIdx;
    case CardRow::CharSpacing:
      return book ? &book_.cardCharSpacingIdx : &SETTINGS.cardCharSpacingIdx;
    case CardRow::OtherFontSize:
      return book ? &book_.cardOtherFontPointSize : &SETTINGS.cardOtherFontPointSize;
    case CardRow::CardType:
      return book ? &book_.cardStyle : &SETTINGS.flashcardCardStyle;
    default:
      return nullptr;
  }
}

uint8_t TextSettingsActivity::globalCardValue(const CardRow row) {
  switch (row) {
    case CardRow::FontSize:
      return SETTINGS.cardFontPointSize;
    case CardRow::LineSpacing:
      return SETTINGS.cardLineSpacingIdx;
    case CardRow::CharSpacing:
      return SETTINGS.cardCharSpacingIdx;
    case CardRow::OtherFontSize:
      return SETTINGS.cardOtherFontPointSize;
    case CardRow::CardType:
      return SETTINGS.flashcardCardStyle;
    default:
      return 0;
  }
}

// A card face value's option in the global list (no "Global" entry).
int TextSettingsActivity::cardStyleOption(const CardRow row, const uint8_t v) const {
  switch (row) {
    case CardRow::FontSize:
      return v < CrossPointSettings::DICT_FONT_POINT_MIN ? 0 : 1 + dictSizeIndex(v);
    case CardRow::LineSpacing:
      return std::min<int>(v, kLineCount);
    case CardRow::CharSpacing:
      return std::min<int>(v, kCharCount);
    case CardRow::OtherFontSize:
      if (v < CrossPointSettings::DICT_FONT_POINT_MIN) return v == CrossPointSettings::CARD_OTHER_SAME_AS_CARD ? 1 : 0;
      return 2 + dictSizeIndex(v);
    case CardRow::CardType:
      return v == CrossPointSettings::FLASHCARD_STYLE_CLOZE ? 0 : 1;
    default:
      return 0;
  }
}

uint8_t TextSettingsActivity::cardStyleValue(const CardRow row, const int option) const {
  size_t count = 0;
  const uint8_t* sizes = dictSizes(count);
  const auto sizeAt = [&](const int i) { return sizes[std::clamp<int>(i, 0, static_cast<int>(count) - 1)]; };
  switch (row) {
    case CardRow::FontSize:
      return option <= 0 ? 0 : sizeAt(option - 1);
    case CardRow::LineSpacing:
    case CardRow::CharSpacing:
      return static_cast<uint8_t>(std::max(option, 0));
    case CardRow::OtherFontSize:
      if (option <= 1) {
        return option == 1 ? CrossPointSettings::CARD_OTHER_SAME_AS_CARD : CrossPointSettings::CARD_OTHER_SAME_AS_BOOK;
      }
      return sizeAt(option - 2);
    case CardRow::CardType:
      return option == 0 ? CrossPointSettings::FLASHCARD_STYLE_CLOZE : CrossPointSettings::FLASHCARD_STYLE_WORD_CONTEXT;
    default:
      return 0;
  }
}

int TextSettingsActivity::cardOptionCount(const CardRow row) const {
  if (bookMode() && cardStyleRow(row)) return 1 + globalCardOptionCount(row);
  return globalCardOptionCount(row);
}

int TextSettingsActivity::globalCardOptionCount(const CardRow row) const {
  switch (row) {
    case CardRow::FontSize:
      return 1 + dictValueCount(DictKind::Size);
    case CardRow::LineSpacing:
      return 1 + kLineCount;
    case CardRow::CharSpacing:
      return 1 + kCharCount;
    case CardRow::OtherFontSize:
      return 2 + dictValueCount(DictKind::Size);
    case CardRow::CardType:
      return 2;
    case CardRow::SessionSize:
      return static_cast<int>(std::size(CrossPointSettings::FC_SESSION_SIZES));
    case CardRow::LearningLimit:
      return static_cast<int>(std::size(CrossPointSettings::FC_LEARNING_LIMITS));
    case CardRow::ReviewWhileReading:
      return static_cast<int>(std::size(kInlineMinuteIds));
    case CardRow::CardsPerReview:
      return static_cast<int>(std::size(kInlineCardIds));
    case CardRow::TodayWords:
      return static_cast<int>(std::size(CrossPointSettings::FC_TODAY_WORDS));
    case CardRow::AskOnOpen:
      return 2;
    case CardRow::AskAgain:
      return static_cast<int>(std::size(CrossPointSettings::FC_ASK_AGAIN_HOURS));
    case CardRow::Recount:
      return kRecountOptions;
    default:
      return 0;
  }
}

std::string TextSettingsActivity::cardOptionLabel(const CardRow row, const int option) const {
  if (bookMode() && cardStyleRow(row)) {
    if (option > 0) return globalCardOptionLabel(row, option - 1);
    char buf[64];
    snprintf(buf, sizeof(buf), tr(STR_GLOBAL_VALUE_FMT),
             globalCardOptionLabel(row, cardStyleOption(row, globalCardValue(row))).c_str());
    return buf;
  }
  return globalCardOptionLabel(row, option);
}

std::string TextSettingsActivity::globalCardOptionLabel(const CardRow row, const int option) const {
  switch (row) {
    case CardRow::FontSize:
    case CardRow::LineSpacing:
    case CardRow::CharSpacing: {
      if (option <= 0) return tr(STR_SAME_AS_DICT);
      const DictKind kind = row == CardRow::FontSize      ? DictKind::Size
                            : row == CardRow::LineSpacing ? DictKind::Line
                                                          : DictKind::Char;
      return dictValueLabel(kind, option - 1);
    }
    case CardRow::OtherFontSize:
      if (option <= 0) return tr(STR_SAME_AS_BOOK);
      if (option == 1) return tr(STR_SAME_AS_CARD);
      return dictValueLabel(DictKind::Size, option - 2);
    case CardRow::CardType:
      return option == CrossPointSettings::FLASHCARD_STYLE_CLOZE ? tr(STR_FLASHCARD_STYLE_CLOZE)
                                                                 : tr(STR_FLASHCARD_STYLE_WORD_CONTEXT);
    case CardRow::SessionSize:
    case CardRow::LearningLimit: {
      const bool size = row == CardRow::SessionSize;
      const int n = size ? CrossPointSettings::FC_SESSION_SIZES[std::clamp<int>(
                               option, 0, std::size(CrossPointSettings::FC_SESSION_SIZES) - 1)]
                         : CrossPointSettings::FC_LEARNING_LIMITS[std::clamp<int>(
                               option, 0, std::size(CrossPointSettings::FC_LEARNING_LIMITS) - 1)];
      char buf[24];
      snprintf(buf, sizeof(buf), size ? tr(STR_FC_N_CARDS) : tr(STR_FC_N_WORDS), n);
      return buf;
    }
    case CardRow::ReviewWhileReading:
      return I18N.get(kInlineMinuteIds[std::clamp<int>(option, 0, std::size(kInlineMinuteIds) - 1)]);
    case CardRow::CardsPerReview:
      return I18N.get(kInlineCardIds[std::clamp<int>(option, 0, std::size(kInlineCardIds) - 1)]);
    case CardRow::TodayWords: {
      const int n = CrossPointSettings::FC_TODAY_WORDS[std::clamp<int>(
          option, 0, std::size(CrossPointSettings::FC_TODAY_WORDS) - 1)];
      if (n == 0) return tr(STR_STATE_OFF);
      char buf[24];
      snprintf(buf, sizeof(buf), tr(STR_FC_N_WORDS), n);
      return buf;
    }
    case CardRow::AskOnOpen:
      return option == 0 ? tr(STR_STATE_OFF) : tr(STR_STATE_ON);
    case CardRow::AskAgain: {
      const int h = CrossPointSettings::FC_ASK_AGAIN_HOURS[std::clamp<int>(
          option, 0, std::size(CrossPointSettings::FC_ASK_AGAIN_HOURS) - 1)];
      if (h == 0) return tr(STR_TOMORROW);
      char buf[16];
      snprintf(buf, sizeof(buf), tr(STR_HOURS_SHORT), h);
      return buf;
    }
    case CardRow::Recount: {
      if (option <= 0) return tr(STR_STATE_OFF);
      char buf[16];
      snprintf(buf, sizeof(buf), tr(STR_MINUTES_VALUE_FORMAT),
               static_cast<unsigned>(option * CrossPointSettings::FC_RECOUNT_STEP));
      return buf;
    }
    default:
      return "";
  }
}

int TextSettingsActivity::cardCurrent(const CardRow row) const {
  if (cardStyleRow(row)) {
    if (!bookMode()) return cardStyleOption(row, globalCardValue(row));
    const uint8_t v = row == CardRow::FontSize        ? book_.cardFontPointSize
                      : row == CardRow::LineSpacing   ? book_.cardLineSpacingIdx
                      : row == CardRow::CharSpacing   ? book_.cardCharSpacingIdx
                      : row == CardRow::OtherFontSize ? book_.cardOtherFontPointSize
                                                      : book_.cardStyle;
    return v == RO::CARD_STYLE_GLOBAL ? 0 : 1 + cardStyleOption(row, v);
  }
  switch (row) {
    case CardRow::SessionSize:
      return std::min<int>(SETTINGS.flashcardSessionSizeIdx, std::size(CrossPointSettings::FC_SESSION_SIZES) - 1);
    case CardRow::LearningLimit:
      return std::min<int>(SETTINGS.flashcardLearningLimitIdx, std::size(CrossPointSettings::FC_LEARNING_LIMITS) - 1);
    case CardRow::ReviewWhileReading:
      return std::min<int>(SETTINGS.flashcardInlineMinutesIdx, std::size(kInlineMinuteIds) - 1);
    case CardRow::CardsPerReview:
      return std::min<int>(SETTINGS.flashcardInlineCardsIdx, std::size(kInlineCardIds) - 1);
    case CardRow::TodayWords:
      return std::min<int>(SETTINGS.flashcardTodayWordsIdx, std::size(CrossPointSettings::FC_TODAY_WORDS) - 1);
    case CardRow::AskOnOpen:
      return SETTINGS.flashcardAskOnOpen ? 1 : 0;
    case CardRow::AskAgain:
      return std::min<int>(SETTINGS.flashcardAskAgainIdx, std::size(CrossPointSettings::FC_ASK_AGAIN_HOURS) - 1);
    case CardRow::Recount:
      return std::min<int>(SETTINGS.flashcardRecountMins / CrossPointSettings::FC_RECOUNT_STEP, kRecountOptions - 1);
    default:
      return 0;
  }
}

void TextSettingsActivity::setCardOption(const CardRow row, const int option) {
  const auto u8 = [](const int v) { return static_cast<uint8_t>(std::max(v, 0)); };
  if (cardStyleRow(row)) {
    uint8_t* field = cardField(row);
    if (!bookMode()) {
      *field = cardStyleValue(row, option);
    } else {
      *field = option <= 0 ? RO::CARD_STYLE_GLOBAL : cardStyleValue(row, option - 1);
    }
    return;
  }
  switch (row) {
    case CardRow::SessionSize:
      SETTINGS.flashcardSessionSizeIdx = u8(option);
      break;
    case CardRow::LearningLimit:
      SETTINGS.flashcardLearningLimitIdx = u8(option);
      break;
    case CardRow::ReviewWhileReading:
      SETTINGS.flashcardInlineMinutesIdx = u8(option);
      break;
    case CardRow::CardsPerReview:
      SETTINGS.flashcardInlineCardsIdx = u8(option);
      break;
    case CardRow::TodayWords:
      SETTINGS.flashcardTodayWordsIdx = u8(option);
      break;
    case CardRow::AskOnOpen:
      SETTINGS.flashcardAskOnOpen = option ? 1 : 0;
      break;
    case CardRow::AskAgain:
      SETTINGS.flashcardAskAgainIdx = u8(option);
      break;
    case CardRow::Recount:
      SETTINGS.flashcardRecountMins = u8(option * CrossPointSettings::FC_RECOUNT_STEP);
      break;
    default:
      break;
  }
}

void TextSettingsActivity::confirmCardRow(const int r) {
  const auto row = static_cast<CardRow>(r);
  const int count = cardOptionCount(row);
  std::vector<std::string> labels;
  labels.reserve(count);
  for (int i = 0; i < count; i++) labels.push_back(cardOptionLabel(row, i));
  optionPopup_.show(CARD_ROW_NAME_IDS[r], labels, cardCurrent(row), [this, row](int idx) {
    setCardOption(row, idx);
    persist();
  });
  requestUpdate();
}

// Only Focus Reading shows in the preview (bold prefixes); the other Style rows
// and every Dictionary row have no distinct preview.
bool TextSettingsActivity::focusedRowHasNoPreview() const {
  if (ringPos() == 0) return false;
  if (tab_ == Tab::Dictionary || tab_ == Tab::Cards || tab_ == Tab::Language) return true;
  if (tab_ == Tab::Layout) return barRow(static_cast<LayoutRow>(layoutRowAt(ringPos() - 1)));
  if (tab_ != Tab::Style) return false;
  const StyleRow row = static_cast<StyleRow>(styleRowAt(ringPos() - 1));
  return row == StyleRow::Hyphenation || row == StyleRow::EmbeddedStyle || row == StyleRow::PublisherFonts ||
         row == StyleRow::AntiAliasing;
}

void TextSettingsActivity::switchTab(int direction) {
  const bool onTabBar = ringPos() == 0;
  const int count = visibleTabCount_;
  tab_ = visibleTabs_[(tabIndex(tab_) + direction + count) % count];
  syncFontPaneToTab();
  rebuildRowItems();
  auto& n = activeNav();
  if (onTabBar) n.selected = 0;
  n.followOnBuild = true;  // pull the new tab's viewport to its remembered selection
  requestUpdate();
}

int TextSettingsActivity::listCount() const {
  switch (tab_) {
    case Tab::FontEn:
    case Tab::FontZh:
    case Tab::FontJa:
    case Tab::Family:
      return fontPane_.size();  // LOCAL(feat): pane owns the font list
    case Tab::Layout:
      return layoutRowCount_;
    case Tab::Style:
      return styleRowCount_;
    case Tab::Dictionary:
      return dictRowCount_;
    case Tab::Cards:
      // A book sets only how its cards look; how much to review stays global.
      return bookMode() ? static_cast<int>(CardRow::CardType) + 1 : static_cast<int>(CardRow::Count);
    case Tab::Language:
      return langRowCount_;

    default:
      return 0;
  }
}

// --- Lang tab ---
// Settings mode edits the globals; BookLang edits the book's cjk.bin, whose rows offer
// "Global (x)" first (option 0) and then the same values.

int TextSettingsActivity::langOptionCount(const LangRow row) const {
  const int prefix = bookLangMode() ? 1 : 0;
  switch (row) {
    case LangRow::Language:
      return cjk::LANGUAGE_CHOICE_COUNT;
    case LangRow::Vertical:
      return static_cast<int>(std::size(LANG_VERTICAL_IDS));
    case LangRow::Furigana:
      return 2;
    case LangRow::FuriganaSize:
      return prefix + ruby::SIZE_COUNT;
    case LangRow::OtherSize:
      return prefix + OtherLanguage::COUNT;
    case LangRow::OtherLines:
      return prefix + CrossPointSettings::LINE_COMPRESSION_COUNT + 1;
    case LangRow::OtherLetters:
      return prefix + CrossPointSettings::CHARACTER_SPACING_MAX + 2;
    case LangRow::OtherParas:
      return prefix + CrossPointSettings::PARAGRAPH_SPACING_COUNT;
    case LangRow::OtherDict: {
      int n = 1;  // None
      for (const auto& entry : dictionaryRegistry.getEntries()) {
        if (entry.lang == DictLang::Other && n < OptionPopup::MAX_OPTIONS) n++;
      }
      return n;
    }
    default:
      return 0;
  }
}

std::string TextSettingsActivity::langOptionLabel(const LangRow row, int option) const {
  const bool book = bookLangMode();
  if (book && (row == LangRow::FuriganaSize || row == LangRow::OtherSize || row == LangRow::OtherLines ||
               row == LangRow::OtherLetters || row == LangRow::OtherParas)) {
    if (option == 0) {
      int globalOption = 0;
      switch (row) {
        case LangRow::FuriganaSize:
          globalOption = SETTINGS.langFuriganaSize;
          break;
        case LangRow::OtherSize:
          globalOption = otherLangSizeIndex(SETTINGS.otherLangPercent);
          break;
        case LangRow::OtherLines:
          globalOption = SETTINGS.otherLangLineSpacingIdx;
          break;
        case LangRow::OtherLetters:
          globalOption = SETTINGS.otherLangCharSpacingIdx;
          break;
        default:
          globalOption = SETTINGS.otherLangParaSpacingIdx;
          break;
      }
      char buf[64];
      snprintf(buf, sizeof(buf), tr(STR_GLOBAL_VALUE_FMT), langOptionLabel(row, globalOption + 1).c_str());
      return buf;
    }
    option--;
  }
  switch (row) {
    case LangRow::Language:
      return I18N.get(BOOK_LANGUAGE_IDS[option % cjk::LANGUAGE_CHOICE_COUNT]);
    case LangRow::Vertical:
      return I18N.get(LANG_VERTICAL_IDS[option % std::size(LANG_VERTICAL_IDS)]);
    case LangRow::Furigana:
      return option ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    case LangRow::FuriganaSize: {
      char buf[8];
      snprintf(buf, sizeof(buf), "%d%%", (ruby::scaleForSize(static_cast<uint8_t>(option)) * 100 + 128) / 256);
      return buf;
    }
    case LangRow::OtherSize:
      return I18N.get(OTHER_LANG_SIZE_IDS[option % OtherLanguage::COUNT]);
    case LangRow::OtherLines:
      return I18N.get(DICT_LINE_SPACING_IDS[option % (CrossPointSettings::LINE_COMPRESSION_COUNT + 1)]);
    // Option 0 keeps the text's; then the main rows' values.
    case LangRow::OtherLetters:
      if (option <= 0 || option > CrossPointSettings::CHARACTER_SPACING_MAX + 1) return tr(STR_SAME_AS_TEXT);
      return I18N.get(CHARACTER_SPACING_IDS[option - 1]);
    case LangRow::OtherParas:
      if (option <= 0 || option >= CrossPointSettings::PARAGRAPH_SPACING_COUNT) return tr(STR_SAME_AS_TEXT);
      return I18N.get(PARA_SPACING_IDS[option]);
    case LangRow::OtherDict: {
      if (option == 0) return tr(STR_DICT_NONE);
      int n = 1;
      for (const auto& entry : dictionaryRegistry.getEntries()) {
        if (entry.lang != DictLang::Other) continue;
        if (n == option) return entry.name;
        n++;
      }
      return tr(STR_DICT_NONE);
    }
    default:
      return "";
  }
}

int TextSettingsActivity::langCurrent(const LangRow row) const {
  const bool book = bookLangMode();
  switch (row) {
    case LangRow::Language:
      return langPrefs_.languageOverride % cjk::LANGUAGE_CHOICE_COUNT;
    case LangRow::Vertical:
      return SETTINGS.langVertical % std::size(LANG_VERTICAL_IDS);
    case LangRow::Furigana:
      return SETTINGS.langFurigana ? 1 : 0;
    case LangRow::FuriganaSize:
      if (book) return langPrefs_.furiganaSize == CjkBookPrefs::GLOBAL ? 0 : 1 + langPrefs_.furiganaSize;
      return SETTINGS.langFuriganaSize % ruby::SIZE_COUNT;
    case LangRow::OtherSize:
      if (book) {
        return langPrefs_.otherLangPercent == CjkBookPrefs::GLOBAL
                   ? 0
                   : 1 + otherLangSizeIndex(langPrefs_.otherLangPercent);
      }
      return otherLangSizeIndex(SETTINGS.otherLangPercent);
    case LangRow::OtherLines:
      if (book)
        return langPrefs_.otherLangLineSpacing == CjkBookPrefs::GLOBAL ? 0 : 1 + langPrefs_.otherLangLineSpacing;
      return SETTINGS.otherLangLineSpacingIdx;
    case LangRow::OtherLetters:
      if (book)
        return langPrefs_.otherLangCharSpacing == CjkBookPrefs::GLOBAL ? 0 : 1 + langPrefs_.otherLangCharSpacing;
      return SETTINGS.otherLangCharSpacingIdx;
    case LangRow::OtherParas:
      if (book)
        return langPrefs_.otherLangParaSpacing == CjkBookPrefs::GLOBAL ? 0 : 1 + langPrefs_.otherLangParaSpacing;
      return SETTINGS.otherLangParaSpacingIdx;
    case LangRow::OtherDict: {
      const char* current = Dictionary::bookOtherDict();
      if (current[0] == '\0') return 0;
      int n = 1;
      for (const auto& entry : dictionaryRegistry.getEntries()) {
        if (entry.lang != DictLang::Other) continue;
        if (n >= OptionPopup::MAX_OPTIONS) break;
        if (entry.basePath == current) return n;
        n++;
      }
      return 0;
    }
    default:
      return 0;
  }
}

void TextSettingsActivity::setLangOption(const LangRow row, const int option) {
  const bool book = bookLangMode();
  switch (row) {
    case LangRow::Language:
      if (option >= 0 && option < cjk::LANGUAGE_CHOICE_COUNT)
        langPrefs_.languageOverride = static_cast<uint8_t>(option);
      break;
    case LangRow::Vertical:
      SETTINGS.langVertical = static_cast<uint8_t>(option);
      break;
    case LangRow::Furigana:
      SETTINGS.langFurigana = option ? 1 : 0;
      break;
    case LangRow::FuriganaSize:
      if (book) {
        langPrefs_.furiganaSize = option == 0 ? CjkBookPrefs::GLOBAL : static_cast<uint8_t>(option - 1);
      } else {
        SETTINGS.langFuriganaSize = static_cast<uint8_t>(option);
      }
      break;
    case LangRow::OtherSize:
      if (book) {
        langPrefs_.otherLangPercent = option == 0 ? CjkBookPrefs::GLOBAL : OtherLanguage::PERCENTS[option - 1];
      } else {
        SETTINGS.otherLangPercent = OtherLanguage::PERCENTS[option];
      }
      break;
    case LangRow::OtherLines:
      if (book) {
        langPrefs_.otherLangLineSpacing = option == 0 ? CjkBookPrefs::GLOBAL : static_cast<uint8_t>(option - 1);
      } else {
        SETTINGS.otherLangLineSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case LangRow::OtherLetters:
      if (book) {
        langPrefs_.otherLangCharSpacing = option == 0 ? CjkBookPrefs::GLOBAL : static_cast<uint8_t>(option - 1);
      } else {
        SETTINGS.otherLangCharSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case LangRow::OtherParas:
      if (book) {
        langPrefs_.otherLangParaSpacing = option == 0 ? CjkBookPrefs::GLOBAL : static_cast<uint8_t>(option - 1);
      } else {
        SETTINGS.otherLangParaSpacingIdx = static_cast<uint8_t>(option);
      }
      break;
    case LangRow::OtherDict: {
      const char* path = "";
      int n = 1;
      for (const auto& entry : dictionaryRegistry.getEntries()) {
        if (entry.lang != DictLang::Other) continue;
        if (n == option) {
          path = entry.basePath.c_str();
          break;
        }
        n++;
      }
      // Its own file (otherdict.bin), live at once.
      Dictionary::saveBookOtherDictPath(bookCachePath_.c_str(), path);
      break;
    }
    default:
      break;
  }
}

void TextSettingsActivity::persistLang() {
  if (bookLangMode()) {
    langPrefs_.save(bookCachePath_);
  } else {
    SETTINGS.saveToFile();
  }
}

void TextSettingsActivity::confirmLangRow(const int r) {
  const auto row = static_cast<LangRow>(r);
  if (row == LangRow::Furigana) {
    setLangOption(row, langCurrent(row) ? 0 : 1);
    persistLang();
    // Furigana Size comes and goes with it, below this row, so the cursor stays put.
    rebuildLangRows();
    rebuildRowItems();
    requestUpdate();
    return;
  }
  const int count = langOptionCount(row);
  std::vector<std::string> labels;
  labels.reserve(count);
  for (int i = 0; i < count; i++) labels.push_back(langOptionLabel(row, i));
  optionPopup_.show(LANG_ROW_NAME_IDS[r], labels, langCurrent(row), [this, row](int idx) {
    if (idx == langCurrent(row)) return;
    setLangOption(row, idx);
    if (row != LangRow::OtherDict) persistLang();
  });
  requestUpdate();
}
