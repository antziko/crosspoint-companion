#pragma once

#include <I18n.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

// A list of labelled pages (a manga book's TOC or its page bookmarks), or every page of a book
// without contents, each with an optional thumbnail of its first panel. Confirm returns the row's
// page as a PageResult; Back cancels.
class MangaPageListActivity final : public UiListActivity {
 public:
  struct Entry {
    std::string label;
    uint32_t page = 0;
    int panel = -1;    // the panel a bookmark is on, -1 for the whole page
    uint32_t key = 0;  // handed to Remover
  };
  // Makes the entries deletable (hold Confirm, a row hold or a swipe), as EPUB's bookmarks are.
  struct Remover {
    void* ctx = nullptr;
    void (*remove)(void* ctx, uint32_t key) = nullptr;
  };
  // The picture a page's thumbnail is made from (its first panel's crop, or the whole page);
  // empty when there is none. Called from this list's loop, while the reader below is alive.
  struct ThumbSource {
    void* ctx = nullptr;
    std::string (*imagePath)(void* ctx, uint32_t page) = nullptr;
  };

  MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, StrId title, StrId emptyText,
                        std::vector<Entry> entries, int selected);
  // Every page of the book; thumbDir is a folder in the book's cache, empty for no thumbnails.
  MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, StrId title, uint32_t pageCount,
                        uint32_t selected, std::string thumbDir, ThumbSource source);
  void onEnter() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  void setRemover(const Remover r) { remover = r; }

 private:
  struct Thumb {
    uint32_t page = UINT32_MAX;
    uint16_t width = 0;
    uint16_t height = 0;
    std::unique_ptr<uint8_t[]> bits;  // BW1, set bit = ink
    bool failed = false;
  };
  static constexpr int kThumbSlots = 16;

  StrId title;
  StrId emptyText = StrId::STR_NO_CHAPTERS;
  std::vector<Entry> entries;
  int initialSelected;
  std::vector<freeink::ui::ListItem> rowItems;
  // Pages mode
  bool pagesMode = false;
  uint32_t pageCount = 0;
  std::string thumbDir;
  ThumbSource source;
  int thumbBox = 0;
  Thumb thumbs[kThumbSlots];
  char rowLabel[32] = {};
  bool invertSelected = false;
  int drawnSelected = -1;
  bool closing = false;
  Remover remover;
  OptionPopup confirmPopup;
  bool popupClosing = false;
  std::atomic<bool> listUnderPopupStale{false};

  int listCount() const override { return pagesMode ? static_cast<int>(pageCount) : static_cast<int>(entries.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleButtons() override;
  void drawChrome() override;
  bool handleCustomInput() override;
  void onRowLongPress(int index) override;
  bool canSwipeDelete(int index) const override;
  void swipeDelete(int index) override;
  void swipeDeleteHeld(int index) override;
  bool deletable() const { return !pagesMode && remover.remove && !entries.empty(); }
  void showDeleteConfirmation();
  void deleteSelected();
  void rebuildRows();

  static void pageRow(void* ctx, uint16_t index, freeink::ui::ListItem& item);
  const Thumb* thumbFor(uint32_t page) const;
  // Makes or loads one missing thumbnail of the rows on screen; true when one was added.
  bool fillThumbs();
  bool makeThumbFile(uint32_t page, const std::string& out) const;
  bool loadThumb(const std::string& path, Thumb& slot) const;
};
