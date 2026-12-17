#pragma once

#include <I18n.h>

#include <cstdint>
#include <string>
#include <vector>

#include "activities/UiListActivity.h"

// A list of labelled pages (a manga book's TOC or its page bookmarks). Confirm returns the row's
// page as a PageResult; Back cancels.
class MangaPageListActivity final : public UiListActivity {
 public:
  struct Entry {
    std::string label;
    uint32_t page = 0;
  };

  MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, StrId title, StrId emptyText,
                        std::vector<Entry> entries, int selected);
  void onEnter() override;

 private:
  StrId title;
  StrId emptyText;
  std::vector<Entry> entries;
  int initialSelected;
  std::vector<freeink::ui::ListItem> rowItems;

  int listCount() const override { return static_cast<int>(entries.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleButtons() override;
  void drawChrome() override;
};
