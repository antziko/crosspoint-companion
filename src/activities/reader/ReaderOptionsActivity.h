#pragma once
#include <I18n.h>

#include <string>

#include "../settings/FontComparePane.h"
#include "../settings/TextSettingsPreview.h"
#include "CjkBookPrefs.h"
#include "CrossPointSettings.h"
#include "activities/Activity.h"
#include "activities/ListTouchTarget.h"
#include "util/ButtonNavigator.h"

// In-reader per-book reader settings editor.
// Displays the per-book text settings (font family, font size, line spacing,
// paragraph alignment, hyphenation, extra paragraph spacing, screen margin) plus
// the word-select button assignment, Focus Reading, the stats min-read-time and a
// More Text Settings row (TextSettingsActivity in BookMore mode, as the toolbar's
// Text panel opens). Changes are applied live to the SETTINGS override and
// persisted to reader_settings.bin immediately.
class ReaderOptionsActivity final : public Activity {
 public:
  // epubRows shows the rows only the EPUB reader honours (Focus Reading, min read time
  // for stats); the plain-text reader passes false to hide them.
  // sampleText seeds the live preview with the book's own text (the reader passes its
  // current page); empty falls back to the built-in pangram.
  // languageTag / spineRtl are the EPUB's dc:language and spine direction; with epubRows they
  // drive the Book Language, Vertical Text and Furigana rows (cjk.bin, see CjkBookPrefs).
  explicit ReaderOptionsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookCachePath,
                                 const CrossPointSettings::ReaderOverride& initialOverride, bool epubRows = true,
                                 std::string sampleText = "", std::string languageTag = "", bool spineRtl = false);

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  static constexpr int ITEM_COUNT = 15;
  int itemCount() const { return rowCount_; }
  // Item id of the highlighted row.
  int currentItem() const { return rows_[selectedIndex]; }

  std::string cachePath;
  CrossPointSettings::ReaderOverride localOverride;
  // Visible item ids in display order; rebuilt when the book language changes, since the
  // Vertical Text and Furigana rows show only for a CJK book.
  uint8_t rows_[ITEM_COUNT] = {};
  int rowCount_ = 0;
  bool epubRows_ = true;
  void rebuildRows();

  // Per-book CJK state, edited here and written to cjk.bin on every change.
  CjkBookPrefs cjkPrefs_;
  std::string languageTag_;
  bool spineRtl_ = false;
  CjkScript bookScript() const { return cjk::scriptForLanguage(cjkPrefs_.effectiveLanguage(languageTag_)); }
  // Book text sampled into the preview pane; empty => pangram fallback.
  std::string sampleText;
  int selectedIndex = 0;
  ButtonNavigator buttonNavigator;

  // Cycle the current item to its next value and persist.
  void cycleCurrentItem();
  // Open the Layout/Style rows this list does not carry, editing the same book override.
  // Opens Text Settings for this book on its Layout tab, or its Dictionary tab.
  void openMoreTextSettings(bool dictionaryTab);

  // Embedded font-family picker (no separate screen): the font list replaces the settings
  // list while open, and the preview above shows the highlighted font against the book text.
  void openInlineFontList();
  // Live-apply the highlighted font to localOverride so the preview renders in it.
  void applyHighlightedFont();
  // Persist the highlighted font and close the list.
  void commitInlineFont();
  // Restore the pre-picker font (and resident SD font) and close the list.
  void cancelInlineFont();

  // Write localOverride to reader_settings.bin and re-apply to SETTINGS.
  void persistAndApply();

  // Display name and value string for each item index.
  const char* getItemName(int index) const;
  std::string getItemValue(int index) const;

  // Live sample-text preview shown above the list; reflects the per-book override
  // live via the reader engine (same shared component as the global Text Settings).
  // Cached layout, relaid only when a layout-affecting value or the geometry changes.
  textsettings::PreviewLayout previewLayout_;

  // False means the framebuffer already holds a valid header/preview/hints frame, so render()
  // repaints only the list band. Set wherever anything outside that band can change; see the
  // comment in render() for the framebuffer-ownership assumption this rests on.
  bool fullRedraw_ = true;

  // Embedded font-family picker state. fontPane_ owns the font list + SD-preview loading;
  // the two-pane compare it can draw is unused here — we render a single book-text preview.
  FontComparePane fontPane_;
  bool fontListOpen_ = false;
  // Arm Confirm only on a press seen while the list is open, so the release of the press
  // that opened it (Confirm on the Font Family row) does not immediately commit.
  bool fontConfirmArmed_ = false;
  // Font override saved on open, restored if the picker is cancelled (Back).
  uint8_t savedFontFamily_ = 0;
  char savedSdFontFamilyName_[sizeof(CrossPointSettings::ReaderOverride::sdFontFamilyName)] = "";

  // Rows the last render drew, so a tap can pick one (see ListTouchTarget).
  ListTouchTarget listTouch_;
};
