#pragma once
#include <Epub.h>
#include <I18n.h>

#include <optional>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

class EpubReaderMenuActivity final : public UiListActivity {
 public:
  // Menu actions available from the reader menu.
  enum class MenuAction {
    SELECT_CHAPTER,
    FOOTNOTES,
    GO_TO_PERCENT,
    GO_TO_PAGE,  // a printed page number from the book's page list
    AUTO_PAGE_TURN,
    ROTATE_SCREEN,
    BOOKMARK_TOGGLE,
    VIEW_BOOKMARKS,
    SCREENSHOT,
    DISPLAY_QR,
    TRANSLATE_PAGE,
    VIEW_IMAGE,
    GO_HOME,
    SYNC,
    DELETE_CACHE,
    REPAGINATE,
    LOOKUP,
    LOOKUP_HISTORY,
    DICT_NOTES,
    REVIEW_FLASHCARDS,
    FLASHCARDS_LIST,
    SET_BOOK_DICTIONARY,
    READER_OPTIONS,
    BOOK_STATS,
    ADD_HIGHLIGHT,
    FRONTLIGHT,
    MORE,                // list menu only: opens the rarely used rows in a popup
    TOGGLE_PANELS_ONLY,  // manga: cycles Page & Panels / Panels Only / Page Only
    DICT_CARD_STYLE      // manga: the book's dictionary and card style (Text Settings, two tabs)
  };

  explicit EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                                  const int currentPage, const int totalPages, const int bookProgressPercent,
                                  const uint8_t currentOrientation, const bool hasFootnotes,
                                  const bool hasDictionary = false, std::string activeDictName = "",
                                  std::string loanLine = "", bool hasImage = false, bool hasPageList = false,
                                  bool canTranslate = true);

  struct MenuItem;
  // Manga reader menu: the caller's rows (buildMangaItems) instead of the book rows.
  EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& title,
                         int currentPage, int totalPages, int bookProgressPercent, uint8_t currentOrientation,
                         std::vector<MenuItem> items, StrId panelViewLabel);

  void render(RenderLock&&) override;
  bool handleHomeGesture() override;

  // Public so the toolbar reader menu's "More" panel can reuse the same row set
  // rather than maintaining a second copy of it (EpubReaderActivity::buildMoreActions).
  struct MenuItem {
    MenuAction action;
    StrId labelId;
  };

  // LOCAL(feat): gated on hasDictionary, not upstream's hasBookmarks. feat's
  // reader menu is a different information architecture — Bookmarks is always
  // present, text settings/rotation live behind READER_OPTIONS, and three
  // dictionary rows (lookup history, flashcard review, flashcard list) have no
  // upstream equivalent. Only upstream's FUI row plumbing is taken here.
  // canTranslate: a Gemini key, or a saved translation to show (see EpubReaderActivity::canTranslatePage).
  static std::vector<MenuItem> buildMenuItems(bool hasFootnotes, bool hasDictionary, bool hasImage = false,
                                              bool hasPageList = false, bool canTranslate = true);
  // The list menu's rows: buildMenuItems() with the rare rows folded into one MORE row.
  static std::vector<MenuItem> buildListRows(bool hasFootnotes, bool hasDictionary, bool hasImage, bool hasPageList,
                                             bool canTranslate);
  static std::vector<MenuItem> buildMangaItems(bool hasToc, bool hasPanelCrops, bool hasTranslation, bool hasText,
                                               bool canTranslateLive = false);

 private:
  // Row storage: menuItems is at most MAX_MENU_ITEMS (12 always-present rows +
  // GO_TO_PAGE + FOOTNOTES + VIEW_IMAGE + the 4 dictionary rows in buildMenuItems() + FRONTLIGHT on
  // boards that have one), so a fixed-capacity array avoids any heap
  // allocation for the row list. Labels are set once in the constructor
  // (buildMenuRowItems()); buildScreen() only refreshes the rows whose value
  // reflects live state (rotation, page-turn interval, dictionary, frontlight).
  static constexpr size_t MAX_MENU_ITEMS = 20;
  static constexpr int INFO_LINE_PADDING = 8;  // around the progress line
  freeink::ui::ListItem menuRowItems[MAX_MENU_ITEMS]{};
  void buildMenuRowItems();

  int listCount() const override { return static_cast<int>(menuItems.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void activateAction(MenuAction action);
  // Popup input/close-swallow runs before any button or touch handling.
  bool handleCustomInput() override;
  // Back closes on RELEASE and Confirm activates on RELEASE; everything else
  // (row navigation, page jumps) falls through to the base handler.
  bool handleButtons() override;
  // Header via GUI.drawHeader inside the safe area for the battery indicator.
  void drawChrome() override;

  void closeCancelled();

  // Fixed menu layout
  const std::vector<MenuItem> menuItems;

  OptionPopup optionPopup;
  // True while the button press that closed the popup is still held; its release
  // must not fall through to the menu's own Back/Confirm handlers.
  bool popupClosing = false;
  // A row picked in the More popup, run once the popup has closed.
  std::optional<MenuAction> pendingMoreAction;
  std::string title = "Reader Menu";
  uint8_t pendingOrientation = 0;
  uint8_t selectedPageTurnOption = 0;
  const std::vector<StrId> orientationLabels = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_INVERTED,
                                                StrId::STR_LANDSCAPE_CCW};
  const std::vector<const char*> pageTurnLabels = {I18N.get(StrId::STR_STATE_OFF), "1", "3", "6", "12"};
  int currentPage = 0;
  int totalPages = 0;
  int bookProgressPercent = 0;
  std::string activeDictName;
  // Loan due-date line under the progress summary; empty when not on loan.
  std::string loanLine;
  StrId panelViewLabel = StrId::STR_PAGE_AND_PANELS;
};
