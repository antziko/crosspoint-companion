#include "LyraTheme.h"

#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "RecentBooksStore.h"
#include "components/ListCursor.h"
#include "components/TranslationBadge.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/icons/blocks.h"
#include "components/icons/book.h"
#include "components/icons/book24.h"
#include "components/icons/bookmark.h"
#include "components/icons/bookmarkReturn.h"
#include "components/icons/chart.h"
#include "components/icons/cover.h"
#include "components/icons/file24.h"
#include "components/icons/folder.h"
#include "components/icons/folder24.h"
#include "components/icons/highlight.h"
#include "components/icons/hotspot.h"
#include "components/icons/image24.h"
#include "components/icons/library.h"
#include "components/icons/recent.h"
#include "components/icons/settings2.h"
#include "components/icons/text24.h"
#include "components/icons/transfer.h"
#include "components/icons/wifi.h"
#include "fontIds.h"

// Internal constants
namespace {
constexpr int hPaddingInSelection = 8;
constexpr int cornerRadius = 6;
constexpr int topHintButtonY = 345;
constexpr int maxListValueWidth = 200;
constexpr int mainMenuIconSize = 32;
constexpr int listIconSize = 24;
constexpr int mainMenuColumns = 2;
int coverWidth = 0;

const uint8_t* iconForName(UIIcon icon, int size) {
  if (size == 24) {
    switch (icon) {
      case UIIcon::Folder:
        return Folder24Icon;
      case UIIcon::Text:
        return Text24Icon;
      case UIIcon::Image:
        return Image24Icon;
      case UIIcon::Book:
        return Book24Icon;
      case UIIcon::File:
        return File24Icon;
      default:
        return nullptr;
    }
  } else if (size == 32) {
    switch (icon) {
      case UIIcon::Folder:
        return FolderIcon;
      case UIIcon::Book:
        return BookIcon;
      case UIIcon::Recent:
        return RecentIcon;
      case UIIcon::Settings:
        return Settings2Icon;
      case UIIcon::Transfer:
        return TransferIcon;
      case UIIcon::Library:
        return LibraryIcon;
      case UIIcon::Plugins:
        return BlocksIcon;
      case UIIcon::Wifi:
        return WifiIcon;
      case UIIcon::Hotspot:
        return HotspotIcon;
      case UIIcon::BookmarkRibbon:
        return BookmarkIcon;
      case UIIcon::BookmarkReturn:
        return BookmarkReturnIcon;
      case UIIcon::Chart:
        return ChartIcon;
      case UIIcon::Highlight:
        return HighlightIcon;
      default:
        return nullptr;
    }
  }
  return nullptr;
}
}  // namespace

void LyraTheme::fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const {
  const bool charging = gpio.isUsbConnected();

  if (charging) {
    // Solid fill when charging so lightning bolt is visible
    renderer.fillRect(rect.x + 2, rect.y + 2, rect.width - 5, rect.height - 4);
    drawBatteryLightningBolt(renderer, rect.x + 4, rect.y + 2);
  } else {
    if (percentage > 10) {
      renderer.fillRect(rect.x + 2, rect.y + 2, 3, rect.height - 4);
    }
    if (percentage > 40) {
      renderer.fillRect(rect.x + 6, rect.y + 2, 3, rect.height - 4);
    }
    if (percentage > 70) {
      renderer.fillRect(rect.x + 10, rect.y + 2, 3, rect.height - 4);
    }
  }
}

void LyraTheme::drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label, const char* rightLabel) const {
  const int contentWidth = std::max(0, rect.width - UITheme::getInstance().getMetrics().contentSidePadding * 2);

  int labelWidth = contentWidth;
  if (rightLabel) {
    auto truncatedRightLabel = renderer.truncatedText(SMALL_FONT_ID, rightLabel, contentWidth, EpdFontFamily::REGULAR);
    const int rightLabelWidth = renderer.getTextWidth(SMALL_FONT_ID, truncatedRightLabel.c_str());
    renderer.drawText(SMALL_FONT_ID,
                      rect.x + rect.width - UITheme::getInstance().getMetrics().contentSidePadding - rightLabelWidth,
                      rect.y + 7, truncatedRightLabel.c_str());
    labelWidth = std::max(0, contentWidth - rightLabelWidth - hPaddingInSelection);
  }

  if (labelWidth > 0) {
    auto truncatedLabel = renderer.truncatedText(UI_10_FONT_ID, label, labelWidth, EpdFontFamily::REGULAR);
    renderer.drawText(UI_10_FONT_ID, rect.x + UITheme::getInstance().getMetrics().contentSidePadding, rect.y + 6,
                      truncatedLabel.c_str(), true, EpdFontFamily::REGULAR);
  }

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

void LyraTheme::drawTabBar(const GfxRenderer& renderer, Rect rect, const std::vector<TabInfo>& tabs,
                           bool selected) const {
  int currentX = rect.x + UITheme::getInstance().getMetrics().contentSidePadding;

  if (selected) {
    renderer.fillRectDither(rect.x, rect.y, rect.width, rect.height, Color::LightGray);
  }

  for (const auto& tab : tabs) {
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, tab.label, EpdFontFamily::REGULAR);

    if (tab.selected) {
      if (selected) {
        renderer.fillRoundedRect(currentX, rect.y + 1, textWidth + 2 * hPaddingInSelection, rect.height - 4,
                                 cornerRadius, Color::Black);
      } else {
        renderer.fillRectDither(currentX, rect.y, textWidth + 2 * hPaddingInSelection, rect.height - 3,
                                Color::LightGray);
        renderer.drawLine(currentX, rect.y + rect.height - 3, currentX + textWidth + 2 * hPaddingInSelection,
                          rect.y + rect.height - 3, 2, true);
      }
    }

    renderer.drawText(UI_10_FONT_ID, currentX + hPaddingInSelection, rect.y + 6, tab.label, !(tab.selected && selected),
                      EpdFontFamily::REGULAR);

    currentX += textWidth + LyraMetrics::values.tabSpacing + 2 * hPaddingInSelection;
  }

  renderer.drawLine(rect.x, rect.y + rect.height - 1, rect.x + rect.width - 1, rect.y + rect.height - 1, true);
}

bool LyraTheme::tabIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                                  const int x, const int y, int& index) const {
  if (tabs.empty() || y < rect.y || y >= rect.y + rect.height) {
    return false;
  }

  int currentX = rect.x + UITheme::getInstance().getMetrics().contentSidePadding;
  for (size_t i = 0; i < tabs.size(); i++) {
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, tabs[i].label, EpdFontFamily::REGULAR);
    const int tabWidth = textWidth + 2 * hPaddingInSelection;
    const int left = (i == 0) ? rect.x : currentX - LyraMetrics::values.tabSpacing / 2;
    const int right = currentX + tabWidth + LyraMetrics::values.tabSpacing / 2;
    if (x >= left && x < right) {
      index = static_cast<int>(i);
      return true;
    }
    currentX += tabWidth + LyraMetrics::values.tabSpacing;
  }

  return false;
}

int LyraTheme::getListRowStep(bool hasSubtitle) const {
  int rowHeight = (hasSubtitle) ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  return rowHeight;
}

int LyraTheme::getListPageItems(int contentHeight, bool hasSubtitle) const {
  const int rowStep = getListRowStep(hasSubtitle);
  if (rowStep <= 0) return 1;
  return std::max(1, contentHeight / rowStep);
}

bool LyraTheme::listIndexFromPoint(const GfxRenderer&, const Rect rect, const int itemCount, const int selectedIndex,
                                   const bool hasSubtitle, const int x, const int y, int& index, Rect* rowRect) const {
  if (itemCount <= 0) return false;
  const int rowHeight = hasSubtitle ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  if (rowHeight <= 0) return false;
  const int pageItems = std::max(1, rect.height / rowHeight);
  if (x < rect.x || x >= rect.x + rect.width || y < rect.y) return false;
  const int row = (y - rect.y) / rowHeight;
  if (row >= pageItems) return false;
  const int hit = std::max(0, selectedIndex) / pageItems * pageItems + row;
  if (hit >= itemCount) return false;
  index = hit;
  if (rowRect) *rowRect = Rect{rect.x, rect.y + row * rowHeight, rect.width, rowHeight};
  return true;
}

void LyraTheme::drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                         const std::function<std::string(int index)>& rowTitle,
                         const std::function<std::string(int index)>& rowSubtitle,
                         const std::function<UIIcon(int index)>& rowIcon,
                         const std::function<std::string(int index)>& rowValue, bool highlightValue,
                         const std::function<bool(int index)>& rowDimmed, bool valueSmallFont,
                         const std::function<bool(int index)>& rowSubtitleLarge) const {
  const auto valueFont = valueSmallFont ? SMALL_FONT_ID : UI_10_FONT_ID;
  // The row band's inset, from getMetrics() rather than the theme's own constant:
  // it follows the reader's Screen Margin at runtime, and it is the same token
  // FreeInkUI lists lay their band out on (uiThemeTokens) -- so a legacy list and
  // a FUI one sit at one indent and one setting moves both.
  const int listInset = UITheme::getInstance().getMetrics().listInset;
  int rowHeight =
      (rowSubtitle != nullptr) ? LyraMetrics::values.listWithSubtitleRowHeight : LyraMetrics::values.listRowHeight;
  int pageItems = rowHeight > 0 ? std::max(1, rect.height / rowHeight) : 1;

  const int totalPages = (itemCount + pageItems - 1) / pageItems;
  // Scroll track geometry mirrors FreeInkUI's drawListScrollIndicator: the track
  // hugs the band's right edge at listScrollWidth, and the rows give up only the
  // width the band inset does not already clear (the track plus 2px of air). Both
  // renderers therefore end their rows -- and the selection pill -- at the same x.
  constexpr int kScrollAir = 2;
  const int scrollWidth = LyraMetrics::values.listScrollWidth;
  const int scrollCut = std::max(0, scrollWidth + kScrollAir - listInset);
  if (totalPages > 1) {
    const int scrollAreaHeight = rect.height;
    const int scrollBarHeight = (scrollAreaHeight * pageItems) / itemCount;
    const int currentPage = selectedIndex / pageItems;
    const int scrollBarY = rect.y + ((scrollAreaHeight - scrollBarHeight) * currentPage) / (totalPages - 1);
    const int scrollBarX = rect.x + rect.width - scrollWidth;
    renderer.fillRect(scrollBarX, scrollBarY, scrollWidth, scrollBarHeight, true);
  }

  // Draw selection. cursorIndex, not selectedIndex: a list the user has not navigated yet
  // withholds the highlight (ListCursor), while the paging maths keeps the real selection.
  const int cursorIndex = ListCursor::suppressed(selectedIndex) ? -1 : selectedIndex;
  int contentWidth = rect.width - (totalPages > 1 ? scrollCut : 0);
  if (cursorIndex >= 0) {
    renderer.fillRoundedRect(rect.x + listInset, rect.y + cursorIndex % pageItems * rowHeight,
                             contentWidth - listInset * 2, rowHeight, cornerRadius, Color::LightGray);
  }

  //
  // Icon column is reserved per-row: a row whose icon is None lets its title use
  // the full width, while a row with an icon indents past it.
  // Text sits listSidePadding inside the band: together they put it on the screen-margin edge.
  const int textPad = UITheme::getInstance().getMetrics().listSidePadding;
  const int baseTextX = rect.x + listInset + textPad;
  const int baseTextWidth = contentWidth - listInset * 2 - textPad * 2;
  const int iconSize = (rowIcon != nullptr) ? ((rowSubtitle != nullptr) ? mainMenuIconSize : listIconSize) : 0;

  // Draw all items
  const auto pageStartIndex = selectedIndex / pageItems * pageItems;
  int iconY = (rowSubtitle != nullptr) ? 16 : 10;
  for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; i++) {
    const int itemY = rect.y + (i % pageItems) * rowHeight;
    const UIIcon rowIconValue = (rowIcon != nullptr) ? rowIcon(i) : None;
    const int rowIndent = (rowIconValue != None) ? (iconSize + hPaddingInSelection) : 0;
    const int textX = baseTextX + rowIndent;
    int rowTextWidth = baseTextWidth - rowIndent;

    // Draw name
    // The value's own width, kept apart from what the title gives up for it: the
    // title also yields a gap, but the value is POSITIONED off its text width
    // alone, or the gap is spent twice and it sits a padding short of the edge.
    int valueTextWidth = 0;
    std::string valueText = "";
    if (rowValue != nullptr) {
      valueText = rowValue(i);
      valueText = renderer.truncatedText(valueFont, valueText.c_str(), maxListValueWidth);
      valueTextWidth = renderer.getTextWidth(valueFont, valueText.c_str());
      rowTextWidth -= valueTextWidth + hPaddingInSelection;
    }

    auto itemName = rowTitle(i);
    auto item = renderer.truncatedText(UI_10_FONT_ID, itemName.c_str(), rowTextWidth);
    renderer.drawText(UI_10_FONT_ID, textX, itemY + 7, item.c_str(), true);

    // Apply checkerboard dither to create gray text effect for dimmed items
    if (rowDimmed && rowDimmed(i) && i != cursorIndex) {
      const int titleWidth = renderer.getTextWidth(UI_10_FONT_ID, item.c_str());
      const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
      for (int py = itemY + 7; py < itemY + 7 + lineH; py++)
        for (int px = textX; px < textX + titleWidth; px++)
          if ((px + py) % 2 == 0) renderer.drawPixel(px, py, false);
    }

    if (rowIconValue != None) {
      const uint8_t* iconBitmap = iconForName(rowIconValue, iconSize);
      if (iconBitmap != nullptr) {
        renderer.drawIcon(iconBitmap, rect.x + listInset + hPaddingInSelection, itemY + iconY, iconSize);
      }
    }

    if (rowSubtitle != nullptr) {
      // Draw subtitle
      std::string subtitleText = rowSubtitle(i);
      const auto subFont = (rowSubtitleLarge && rowSubtitleLarge(i)) ? UI_10_FONT_ID : SMALL_FONT_ID;
      auto subtitle = renderer.truncatedText(subFont, subtitleText.c_str(), rowTextWidth);
      renderer.drawText(subFont, textX, itemY + 30, subtitle.c_str(), true);
    }

    // Draw value. Inset from the row's edge by listSidePadding, the same padding
    // the title gets on the left and FreeInkUI lists apply -- so both sides of a
    // row, and both renderers, agree.
    if (!valueText.empty()) {
      const int valueX = rect.x + contentWidth - listInset - textPad - valueTextWidth;
      if (i == cursorIndex && highlightValue) {
        renderer.fillRoundedRect(valueX - hPaddingInSelection, itemY, valueTextWidth + hPaddingInSelection * 2,
                                 rowHeight, cornerRadius, Color::Black);
      }

      int valueY = itemY + 6;
      if (rowSubtitle != nullptr) {
        valueY = itemY + 16;
      }
      renderer.drawText(valueFont, valueX, valueY, valueText.c_str(), !(i == cursorIndex && highlightValue));
    }
  }
}

void LyraTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                const char* btn4) const {
  if (gpio.hasTouch()) {
    return;
  }

  const GfxRenderer::Orientation orig_orientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  const int pageHeight = renderer.getScreenHeight();
  constexpr int buttonWidth = 80;
  constexpr int smallButtonHeight = 15;
  constexpr int buttonHeight = LyraMetrics::values.buttonHintsHeight;
  // Keyed to the portrait panel width: the 528-wide X3 gets more spacing than
  // the 480-wide boards (X4, X4 Pro, and the other 800x480 panels).
  constexpr int narrowButtonPositions[] = {58, 146, 254, 342};
  constexpr int wideButtonPositions[] = {65, 157, 291, 383};
  const int* buttonPositions = renderer.getScreenWidth() >= 528 ? wideButtonPositions : narrowButtonPositions;
  const char* labels[] = {btn1, btn2, btn3, btn4};

  // Boxes hug a one-line label; only a label that wraps to two lines needs the full height.
  // The reserved band (buttonHintsHeight) is unchanged, so no layout moves.
  constexpr int labelPadding = 4;  // drawHintLabel's side padding
  constexpr int compactVerticalPad = 6;
  const int textHeight = renderer.getTextHeight(SMALL_FONT_ID);
  bool anyWraps = false;
  for (const char* label : labels) {
    if (label != nullptr && label[0] != '\0' &&
        renderer.getTextWidth(SMALL_FONT_ID, label) > buttonWidth - labelPadding * 2) {
      anyWraps = true;
    }
  }
  const int boxHeight = anyWraps ? buttonHeight : std::min(buttonHeight, textHeight + compactVerticalPad * 2);
  const int boxTop = pageHeight - boxHeight;

  for (int i = 0; i < 4; i++) {
    const int x = buttonPositions[i];
    if (labels[i] != nullptr && labels[i][0] != '\0') {
      // Draw the filled background and border for a FULL-sized button
      renderer.fillRoundedRect(x, boxTop, buttonWidth, boxHeight, cornerRadius, Color::White);
      renderer.drawRoundedRect(x, boxTop, buttonWidth, boxHeight, 1, cornerRadius, true, true, false, false, true);
      drawHintLabel(renderer, SMALL_FONT_ID, labels[i], x, buttonWidth, boxTop, boxHeight);
    } else {
      // Draw the filled background and border for a SMALL-sized button
      renderer.fillRoundedRect(x, pageHeight - smallButtonHeight, buttonWidth, smallButtonHeight, cornerRadius,
                               Color::White);
      renderer.drawRoundedRect(x, pageHeight - smallButtonHeight, buttonWidth, smallButtonHeight, 1, cornerRadius, true,
                               true, false, false, true);
    }
  }

  renderer.setOrientation(orig_orientation);
}

int LyraTheme::getButtonHintSlotCenterX(GfxRenderer& renderer, int slot, const char* /*label*/) const {
  const GfxRenderer::Orientation orig_orientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  // Fixed boxes (see drawButtonHints above); center is independent of label.
  constexpr int buttonWidth = 80;
  constexpr int x4ButtonPositions[] = {58, 146, 254, 342};
  constexpr int x3ButtonPositions[] = {65, 157, 291, 383};
  const int* buttonPositions = gpio.deviceIsX3() ? x3ButtonPositions : x4ButtonPositions;
  const int s = (slot < 0) ? 0 : (slot > 3) ? 3 : slot;
  const int center = buttonPositions[s] + buttonWidth / 2;
  renderer.setOrientation(orig_orientation);
  return center;
}

void LyraTheme::drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const {
  if (gpio.hasTouch()) {
    return;
  }

  const int screenWidth = renderer.getScreenWidth();
  constexpr int buttonWidth = LyraMetrics::values.sideButtonHintsWidth;  // Width on screen (height when rotated)
  constexpr int buttonHeight = 78;                                       // Height on screen (width when rotated)
  constexpr int buttonMargin = 0;

  if (gpio.hasEdgeSideButtons()) {
    // Edge-button layout (X3, X4 Pro): Up on left side, Down on right side, positioned higher
    constexpr int x3ButtonY = 155;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawRoundedRect(buttonMargin, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, false, true, false,
                               true, true);
      const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, topBtn);
      renderer.drawTextRotated90CW(SMALL_FONT_ID, buttonMargin, x3ButtonY + (buttonHeight + textWidth) / 2, topBtn);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      const int rightX = screenWidth - buttonWidth;
      renderer.drawRoundedRect(rightX, x3ButtonY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false,
                               true);
      const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, bottomBtn);
      renderer.drawTextRotated90CW(SMALL_FONT_ID, rightX, x3ButtonY + (buttonHeight + textWidth) / 2, bottomBtn);
    }
  } else {
    // X4 layout: Both buttons stacked on right side
    const char* labels[] = {topBtn, bottomBtn};
    const int x = screenWidth - buttonWidth;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawRoundedRect(x, topHintButtonY, buttonWidth, buttonHeight, 1, cornerRadius, true, false, true, false,
                               true);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      renderer.drawRoundedRect(x, topHintButtonY + buttonHeight + 5, buttonWidth, buttonHeight, 1, cornerRadius, true,
                               false, true, false, true);
    }

    for (int i = 0; i < 2; i++) {
      if (labels[i] != nullptr && labels[i][0] != '\0') {
        const int y = topHintButtonY + (i * buttonHeight) + 5;
        const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, labels[i]);
        renderer.drawTextRotated90CW(SMALL_FONT_ID, x, y + (buttonHeight + textWidth) / 2, labels[i]);
      }
    }
  }
}

void LyraTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                    const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer, int progress) const {
  // The selection tile reaches hPaddingInSelection outside the content edge, so the cover
  // inside it lines up with the page text; never off-screen.
  const int tileX = std::max(0, rect.x + UITheme::getInstance().getMetrics().contentSidePadding - hPaddingInSelection);
  const int tileRight =
      std::min(renderer.getScreenWidth(),
               rect.x + rect.width - UITheme::getInstance().getMetrics().contentSidePadding + hPaddingInSelection);
  const int tileWidth = tileRight - tileX;
  const int tileHeight = rect.height;
  const int tileY = rect.y;
  const bool hasContinueReading = !recentBooks.empty();
  if (coverWidth == 0) {
    coverWidth = LyraMetrics::values.homeCoverHeight * 0.6;
  }

  // Draw book card regardless, fill with message based on `hasContinueReading`
  // Draw cover image as background if available (inside the box)
  // Only load from SD on first render, then use stored buffer
  if (hasContinueReading) {
    RecentBook book = recentBooks[0];
    if (!coverRendered) {
      std::string coverPath = book.coverBmpPath;
      bool hasCover = true;
      if (coverPath.empty()) {
        hasCover = false;
      } else {
        const std::string coverBmpPath = UITheme::getCoverThumbPath(coverPath, LyraMetrics::values.homeCoverHeight);

        // First time: load cover from SD and render
        HalFile file;
        if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
          Bitmap bitmap(file);
          if (bitmap.parseHeaders() == BmpReaderError::Ok) {
            coverWidth = bitmap.getWidth();
            // Narrow covers come out taller than the slot; fill 1:1 and crop
            // vertically instead of rescaling the dither.
            drawCoverThumbFill(renderer, bitmap,
                               Rect{tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                                    LyraMetrics::values.homeCoverHeight},
                               coverBmpPath);
            drawTranslationBadge(renderer, book.path, tileX + hPaddingInSelection, tileY + hPaddingInSelection,
                                 coverWidth, LyraMetrics::values.homeCoverHeight);
          } else {
            hasCover = false;
          }
          file.close();
        }
      }

      // Draw either way
      renderer.drawRect(tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                        LyraMetrics::values.homeCoverHeight, true);

      if (!hasCover) {
        drawCoverPlaceholder(renderer, Rect{tileX + hPaddingInSelection, tileY + hPaddingInSelection, coverWidth,
                                            LyraMetrics::values.homeCoverHeight});
      }

      coverBufferStored = storeCoverBuffer();
      coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer
    }

    bool bookSelected = (selectorIndex == 0);

    int textWidth = tileWidth - 2 * hPaddingInSelection - LyraMetrics::values.verticalSpacing - coverWidth;

    if (bookSelected) {
      // Draw selection box
      renderer.fillRoundedRect(tileX, tileY, tileWidth, hPaddingInSelection, cornerRadius, true, true, false, false,
                               Color::LightGray);
      renderer.fillRectDither(tileX, tileY + hPaddingInSelection, hPaddingInSelection,
                              LyraMetrics::values.homeCoverHeight, Color::LightGray);
      renderer.fillRectDither(tileX + hPaddingInSelection + coverWidth, tileY + hPaddingInSelection,
                              tileWidth - hPaddingInSelection - coverWidth, LyraMetrics::values.homeCoverHeight,
                              Color::LightGray);
      renderer.fillRoundedRect(tileX, tileY + LyraMetrics::values.homeCoverHeight + hPaddingInSelection, tileWidth,
                               hPaddingInSelection, cornerRadius, false, false, true, true, Color::LightGray);
    }

    auto titleLines = renderer.wrappedText(UI_12_FONT_ID, book.title.c_str(), textWidth, 3, EpdFontFamily::BOLD);

    auto author = renderer.truncatedText(UI_10_FONT_ID, book.author.c_str(), textWidth);
    const int titleLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int titleBlockHeight = titleLineHeight * static_cast<int>(titleLines.size());
    const int smallLineHeight = renderer.getLineHeight(UI_10_FONT_ID);
    const int authorHeight = book.author.empty() ? 0 : smallLineHeight * 3 / 2;
    constexpr int progressGap = 12;
    constexpr int barGap = 2;
    constexpr int barHeight = 4;
    const bool showProgress =
        progress >= 0 && textWidth >= renderer.getTextWidth(UI_10_FONT_ID, "100%", EpdFontFamily::BOLD);
    const int progressHeight = showProgress ? progressGap + smallLineHeight + barGap + barHeight : 0;
    const int totalBlockHeight = titleBlockHeight + authorHeight + progressHeight;
    int titleY = tileY + tileHeight / 2 - totalBlockHeight / 2;
    const int textX = tileX + hPaddingInSelection + coverWidth + LyraMetrics::values.verticalSpacing;
    for (const auto& line : titleLines) {
      renderer.drawText(UI_12_FONT_ID, textX, titleY, line.c_str(), true, EpdFontFamily::BOLD);
      titleY += titleLineHeight;
    }
    if (!book.author.empty()) {
      titleY += smallLineHeight / 2;
      renderer.drawText(UI_10_FONT_ID, textX, titleY, author.c_str(), true);
      titleY += smallLineHeight;
    }
    if (showProgress) {
      const int progressY = titleY + progressGap;
      char label[12];
      snprintf(label, sizeof(label), "%d%%", progress);
      renderer.drawText(UI_10_FONT_ID, textX, progressY, label, true, EpdFontFamily::BOLD);
      const int barY = progressY + smallLineHeight + barGap;
      renderer.drawRect(textX, barY, textWidth, barHeight);
      renderer.fillRect(textX + 1, barY + 1, textWidth - 2, barHeight - 2, false);
      renderer.fillRect(textX + 1, barY + 1, (textWidth - 2) * progress / 100, barHeight - 2);
    }
  } else {
    drawEmptyRecents(renderer, rect);
  }
}

void LyraTheme::drawEmptyRecents(const GfxRenderer& renderer, const Rect rect) const {
  constexpr int padding = 48;
  const int titleFontId = uiScaleSpec().titleFontId;
  renderer.drawText(titleFontId, rect.x + padding, rect.y + rect.height / 2 - renderer.getLineHeight(titleFontId) - 2,
                    tr(STR_NO_OPEN_BOOK), true, EpdFontFamily::BOLD);
  renderer.drawText(uiScaleSpec().smallFontId, rect.x + padding, rect.y + rect.height / 2 + 2, tr(STR_START_READING),
                    true);
}

void LyraTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                               const std::function<std::string(int index)>& buttonLabel,
                               const std::function<UIIcon(int index)>& rowIcon) const {
  for (int i = 0; i < buttonCount; ++i) {
    // Tile reaches hPaddingInSelection outside the content edge; the icon/label sit on it.
    const int tileX =
        std::max(0, rect.x + UITheme::getInstance().getMetrics().contentSidePadding - hPaddingInSelection);
    const int tileWidth =
        std::min(renderer.getScreenWidth(),
                 rect.x + rect.width - UITheme::getInstance().getMetrics().contentSidePadding + hPaddingInSelection) -
        tileX;
    Rect tileRect = Rect{tileX, rect.y + i * (LyraMetrics::values.menuRowHeight + LyraMetrics::values.menuSpacing),
                         tileWidth, LyraMetrics::values.menuRowHeight};

    const bool selected = selectedIndex == i;

    if (selected) {
      renderer.fillRoundedRect(tileRect.x, tileRect.y, tileRect.width, tileRect.height, cornerRadius, Color::LightGray);
    }

    std::string labelStr = buttonLabel(i);
    const char* label = labelStr.c_str();
    int textX = tileRect.x + hPaddingInSelection;
    // Menu rows read at the one UI size, like BaseTheme's tile labels.
    const int labelFontId = uiScaleSpec().bodyFontId;
    const int lineHeight = renderer.getLineHeight(labelFontId);
    const int textY = tileRect.y + (LyraMetrics::values.menuRowHeight - lineHeight) / 2;

    if (rowIcon != nullptr) {
      UIIcon icon = rowIcon(i);
      const uint8_t* iconBitmap = iconForName(icon, mainMenuIconSize);
      if (iconBitmap != nullptr) {
        renderer.drawIcon(iconBitmap, textX, textY, mainMenuIconSize);
        textX += mainMenuIconSize + hPaddingInSelection + 2;
      }
    }

    renderer.drawText(labelFontId, textX, textY, label, true);
  }
}
