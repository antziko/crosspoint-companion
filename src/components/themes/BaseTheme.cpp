#include "BaseTheme.h"

#include <FreeInkUIGfxRenderer.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <WiFi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "CrossPointState.h"
#include "I18n.h"
#include "RecentBooksStore.h"
#include "components/HeaderBackTapTarget.h"
#include "components/ListCursor.h"
#include "components/TranslationBadge.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/UiAppHelpers.h"
#include "components/icons/bookmark.h"
#include "components/icons/cover.h"
#include "components/icons/headerIcons.h"
#include "fontIds.h"

freeink::ui::BitmapRef BaseTheme::checkboxIcon(const bool checked) {
  return freeink::ui::bitmapFromIcon(checked ? icon_checkbox_on_32 : icon_checkbox_off_32);
}

void BaseTheme::setCheckboxRow(freeink::ui::ListItem& item, const bool checked) {
  item.value = nullptr;
  item.toggle = true;
  item.toggleChecked = checked;
}

// Internal constants
namespace {
constexpr int homeMenuMargin = 20;
constexpr int homeMarginTop = 30;
constexpr int subtitleY = 738;

#if FREEINK_CAP_FRONTLIGHT
// Status-bar frontlight indicator: an 11px filled sun, shown only while the light
// is ON and omitted entirely when it is off -- at this size a filled-vs-outline
// pair (the frontlight panel's convention) is too subtle to read at a glance.
// Drawn from primitives rather than the icon bitmaps, whose smallest size (24px)
// is twice the height of the bar's battery.
constexpr int frontlightIconSize = 11;

// x is the icon's left edge, cy its centre row.
void drawFrontlightIcon(const GfxRenderer& renderer, const int x, const int cy) {
  const int cx = x + frontlightIconSize / 2;

  // Core: a filled 5x5 disc.
  renderer.fillRect(cx - 1, cy - 2, 3, 1, true);
  renderer.fillRect(cx - 1, cy + 2, 3, 1, true);
  renderer.fillRect(cx - 2, cy - 1, 1, 3, true);
  renderer.fillRect(cx + 2, cy - 1, 1, 3, true);
  renderer.fillRect(cx - 1, cy - 1, 3, 3, true);

  // Eight rays, each 2px long and each a clear pixel off the core: nothing in the
  // glyph is a lone pixel, which a FAST refresh can dither away.
  renderer.fillRect(cx, cy - 5, 1, 2, true);
  renderer.fillRect(cx, cy + 4, 1, 2, true);
  renderer.fillRect(cx - 5, cy, 2, 1, true);
  renderer.fillRect(cx + 4, cy, 2, 1, true);
  renderer.drawLine(cx - 3, cy - 3, cx - 4, cy - 4, true);
  renderer.drawLine(cx + 3, cy - 3, cx + 4, cy - 4, true);
  renderer.drawLine(cx - 3, cy + 3, cx - 4, cy + 4, true);
  renderer.drawLine(cx + 3, cy + 3, cx + 4, cy + 4, true);
}
#endif
}  // namespace

void BaseTheme::drawBatteryOutline(const GfxRenderer& renderer, int x, int y, int battWidth, int rectHeight) {
  // Top line
  renderer.drawLine(x + 1, y, x + battWidth - 3, y);
  // Bottom line
  renderer.drawLine(x + 1, y + rectHeight - 1, x + battWidth - 3, y + rectHeight - 1);
  // Left line
  renderer.drawLine(x, y + 1, x, y + rectHeight - 2);
  // Battery end
  renderer.drawLine(x + battWidth - 2, y + 1, x + battWidth - 2, y + rectHeight - 2);
  renderer.drawPixel(x + battWidth - 1, y + 3);
  renderer.drawPixel(x + battWidth - 1, y + rectHeight - 4);
  renderer.drawLine(x + battWidth - 0, y + 4, x + battWidth - 0, y + rectHeight - 5);
}

void BaseTheme::drawBatteryLightningBolt(const GfxRenderer& renderer, int boltX, int boltY) {
  // Draw lightning bolt (white/inverted on black fill for visibility)
  renderer.drawLine(boltX + 4, boltY + 0, boltX + 5, boltY + 0, false);
  renderer.drawLine(boltX + 3, boltY + 1, boltX + 4, boltY + 1, false);
  renderer.drawLine(boltX + 2, boltY + 2, boltX + 5, boltY + 2, false);
  renderer.drawLine(boltX + 3, boltY + 3, boltX + 4, boltY + 3, false);
  renderer.drawLine(boltX + 2, boltY + 4, boltX + 3, boltY + 4, false);
  renderer.drawLine(boltX + 1, boltY + 5, boltX + 4, boltY + 5, false);
  renderer.drawLine(boltX + 2, boltY + 6, boltX + 3, boltY + 6, false);
  renderer.drawLine(boltX + 1, boltY + 7, boltX + 2, boltY + 7, false);
}

void BaseTheme::fillBatteryIcon(const GfxRenderer& renderer, Rect rect, uint16_t percentage) const {
  const bool charging = gpio.isUsbConnected();

  const int maxFillWidth = rect.width - 5;
  const int fillHeight = rect.height - 4;
  if (maxFillWidth <= 0 || fillHeight <= 0) {
    return;
  }
  // +1 to round up so we always fill at least one pixel
  int filledWidth = percentage * maxFillWidth / 100 + 1;
  if (filledWidth > maxFillWidth) {
    filledWidth = maxFillWidth;
  }

  // When charging, ensure minimum fill so lightning bolt is fully visible
  constexpr int minFillForBolt = 8;
  if (charging && filledWidth < minFillForBolt) {
    filledWidth = std::min(minFillForBolt, maxFillWidth);
  }

  renderer.fillRect(rect.x + 2, rect.y + 2, filledWidth, fillHeight);

  if (charging) {
    drawBatteryLightningBolt(renderer, rect.x + 4, rect.y + 2);
  }
}

void BaseTheme::drawBatteryLeft(const GfxRenderer& renderer, Rect rect, const bool showPercentage) const {
  // Left aligned: icon on left, percentage on right (reader mode)
  const uint16_t percentage = powerManager.getBatteryPercentage();
  const int y = rect.y + 6;

  if (showPercentage) {
    const auto percentageText = std::to_string(percentage) + "%";
    renderer.drawText(SMALL_FONT_ID, rect.x + batteryPercentSpacing + rect.width, rect.y, percentageText.c_str());
  }

  const Rect iconRect{rect.x, y, rect.width, rect.height};
  drawBatteryOutline(renderer, rect.x, y, rect.width, rect.height);
  fillBatteryIcon(renderer, iconRect, percentage);
}

void BaseTheme::drawWifiBars(const GfxRenderer& renderer, const int rightX, const int bottomY) {
  constexpr int barWidth = 2;
  constexpr int barGap = 1;
  constexpr int barCount = 4;
  constexpr int barHeights[barCount] = {3, 5, 7, 9};  // rising left-to-right
  constexpr int totalWidth = barCount * barWidth + (barCount - 1) * barGap;
  constexpr int maxHeight = barHeights[barCount - 1];
  const int leftX = rightX - totalWidth;

  // Clear our own footprint first so a stale "connected" indicator can't linger
  // where a theme's header clear doesn't reach this far left (e.g. RoundedRaff).
  renderer.fillRect(leftX, bottomY - maxHeight, totalWidth, maxHeight, false);

  // Show only when associated to an AP. WiFi is torn down on exit from every
  // network activity, so on Home/menus this is correctly blank.
  if (WiFi.status() != WL_CONNECTED) return;

  for (int i = 0; i < barCount; i++) {
    const int barX = leftX + i * (barWidth + barGap);
    renderer.fillRect(barX, bottomY - barHeights[i], barWidth, barHeights[i], true);
  }
}

void BaseTheme::drawCoverPlaceholder(const GfxRenderer& renderer, Rect rect) {
  if (rect.width <= 0 || rect.height <= 0) return;
  const int topHeight = rect.height / 3;
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);
  renderer.fillRect(rect.x, rect.y + topHeight, rect.width, rect.height - topHeight, true);
  renderer.drawRect(rect.x, rect.y, rect.width, rect.height, true);
  constexpr int ICON_SIZE = 32;
  if (rect.width >= ICON_SIZE + 4 && topHeight >= ICON_SIZE + 4) {
    const int insetX = std::min(24, (rect.width - ICON_SIZE) / 2);
    const int insetY = std::min(24, (topHeight - ICON_SIZE) / 2);
    renderer.drawIcon(CoverIcon, rect.x + insetX, rect.y + insetY, ICON_SIZE);
  }
}

bool BaseTheme::drawCoverThumbFill(const GfxRenderer& renderer, const Bitmap& bitmap, Rect slot) {
  if (slot.width <= 0 || slot.height <= 0) return false;
  const int bw = bitmap.getWidth();
  const int bh = bitmap.getHeight();
  if (bw <= 0 || bh <= 0) return false;

  // 1:1, centred, overflow cropped -- rescaling a pre-dithered cover aliases badly.
  // Upstream crops with a renderer clip rect; this fork has none (the accessors that
  // commit adds have no backing members and nothing enforces them), so the crop is
  // expressed in the bitmap's own terms: the visible box is min(slot, bitmap) and the
  // centre-crop fractions make the cropped source exactly that size, which lands
  // drawBitmap's fitScale on 1.0 so it does not resample.
  const int visibleW = std::min(slot.width, bw);
  const int visibleH = std::min(slot.height, bh);
  const float cropX = bw > visibleW ? 1.0f - static_cast<float>(visibleW) / static_cast<float>(bw) : 0.0f;
  const float cropY = bh > visibleH ? 1.0f - static_cast<float>(visibleH) / static_cast<float>(bh) : 0.0f;
  renderer.drawBitmap(bitmap, slot.x + (slot.width - visibleW) / 2, slot.y + (slot.height - visibleH) / 2, visibleW,
                      visibleH, cropX, cropY);
  return true;
}

void BaseTheme::drawProgressBar(const GfxRenderer& renderer, Rect rect, const size_t current, const size_t total) {
  if (total == 0) {
    return;
  }

  // Use 64-bit arithmetic to avoid overflow for large files
  const int percent = static_cast<int>((static_cast<uint64_t>(current) * 100) / total);

  LOG_DBG("UI", "Drawing progress bar: current=%u, total=%u, percent=%d", current, total, percent);
  drawProgressTrack(renderer, rect, percent);

  // Draw percentage text centered below bar
  const std::string percentText = std::to_string(percent) + "%";
  renderer.drawCenteredText(UI_10_FONT_ID, rect.y + rect.height + 15, percentText.c_str());
}

void BaseTheme::drawProgressTrack(const GfxRenderer& renderer, const Rect rect, const int percent,
                                  const bool shadedTrack) {
  if (rect.width <= 0 || rect.height <= 0) return;
  const int pct = std::clamp(percent, 0, 100);
  const int radius = UITheme::getInstance().getMetrics().controlRadius;
  constexpr int OUTLINED_MIN_HEIGHT = 12;

  if (radius <= 0) {
    renderer.drawRect(rect.x, rect.y, rect.width, rect.height);
    const int inset = rect.height >= OUTLINED_MIN_HEIGHT ? 2 : 0;
    const int fw = (rect.width - 2 * inset) * pct / 100;
    if (fw > 0) renderer.fillRect(rect.x + inset, rect.y + inset, fw, rect.height - 2 * inset);
    return;
  }

  int ix = rect.x;
  int iy = rect.y;
  int iw = rect.width;
  int ih = rect.height;
  if (rect.height >= OUTLINED_MIN_HEIGHT) {
    constexpr int BORDER = 2;
    constexpr int INSET = 4;  // border to track
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, BORDER, std::min(radius, rect.height / 2), true);
    ix += INSET;
    iy += INSET;
    iw -= 2 * INSET;
    ih -= 2 * INSET;
    if (iw <= 0 || ih <= 0) return;
  } else if (!shadedTrack) {
    // A thin pill with no shading still needs an edge to show its length.
    renderer.drawRoundedRect(ix, iy, iw, ih, 1, ih / 2, true);
  }
  if (shadedTrack) renderer.fillRoundedRect(ix, iy, iw, ih, ih / 2, Color::LightGray);
  const int fw = iw * pct / 100;
  if (fw > 0) renderer.fillRoundedRect(ix, iy, fw, ih, std::min(ih / 2, fw / 2), Color::Black);
}

void BaseTheme::fillChartBar(const GfxRenderer& renderer, const int x, const int y, const int width, const int height) {
  if (width <= 0 || height <= 0) return;
  const int radius = std::min({UITheme::getInstance().getMetrics().controlRadius, width / 2, height});
  if (radius > 0) {
    renderer.fillRoundedRect(x, y, width, height, radius, true, true, false, false, Color::Black);
  } else {
    renderer.fillRect(x, y, width, height, true);
  }
}

// Centre a button-hint label inside its box, by text height. A label too wide to fit
// wraps to at most two centred lines (wrappedText ellipsises anything that still does not fit).
void BaseTheme::drawHintLabel(GfxRenderer& renderer, const int fontId, const char* label, const int x,
                              const int boxWidth, const int boxTop, const int boxHeight) {
  constexpr int textPadding = 4;  // keeps a wrapped label off the button's border
  const int maxTextWidth = boxWidth - (textPadding * 2);

  const int textHeight = renderer.getTextHeight(fontId);  // the ascender: drawText's y to the baseline
  // Centred on the ink of a capital, not on the ascender: the ascender includes the room above
  // the caps (accents), which left every label sitting low in its box.
  int capHeight = textHeight;
  int gl = 0, gw = 0, gt = 0, gh = 0;
  if (renderer.getGlyphMetrics(fontId, 'H', EpdFontFamily::REGULAR, &gl, &gw, &gt, &gh) && gt > 0 && gt <= textHeight) {
    capHeight = gt;
  }
  const int aboveCaps = textHeight - capHeight;
  const int textWidth = renderer.getTextWidth(fontId, label);
  if (textWidth <= maxTextWidth) {
    const int textY = boxTop + std::max(1, (boxHeight - capHeight) / 2) - aboveCaps;
    renderer.drawText(fontId, x + (boxWidth - 1 - textWidth) / 2, textY, label);
    return;
  }

  // Spaced by the glyph height, not getLineHeight() — that returns the font's full
  // advanceY (leading included), which stacks two lines taller than the button and
  // clips the second one.
  constexpr int lineGap = 2;
  const int step = textHeight + lineGap;
  const auto lines = renderer.wrappedText(fontId, label, maxTextWidth, 2);
  // First cap top to last baseline: the ink the block is centred on.
  const int block = (static_cast<int>(lines.size()) - 1) * step + capHeight;
  // wrappedText breaks only at spaces, so a single over-wide word (Lyra gives a hint
  // just 72px of text room) comes back as ONE ellipsised line. Centring that in the box
  // would drop it several pixels below every neighbouring label that took the fast path
  // above — so a one-line result shares their baseline whichever branch produced it.
  int lineY = boxTop + std::max(1, (boxHeight - block) / 2) - aboveCaps;
  for (const auto& line : lines) {
    const int lineWidth = renderer.getTextWidth(fontId, line.c_str());
    renderer.drawText(fontId, x + (boxWidth - 1 - lineWidth) / 2, lineY, line.c_str());
    lineY += step;
  }
}

void BaseTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                const char* btn4) const {
  if (gpio.hasTouch()) {
    return;
  }

  const GfxRenderer::Orientation orig_orientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  const int pageHeight = renderer.getScreenHeight();
  constexpr int buttonWidth = 106;
  constexpr int buttonHeight = BaseMetrics::values.buttonHintsHeight;
  constexpr int buttonY = BaseMetrics::values.buttonHintsHeight;  // Distance from bottom
  // Keyed to the portrait panel width: the 528-wide X3 gets more spacing than
  // the 480-wide boards (X4, X4 Pro, and the other 800x480 panels).
  constexpr int narrowButtonPositions[] = {25, 130, 245, 350};
  constexpr int wideButtonPositions[] = {38, 154, 268, 384};
  const int* buttonPositions = renderer.getScreenWidth() >= 528 ? wideButtonPositions : narrowButtonPositions;
  const char* labels[] = {btn1, btn2, btn3, btn4};

  for (int i = 0; i < 4; i++) {
    // Only draw if the label is non-empty
    if (labels[i] != nullptr && labels[i][0] != '\0') {
      const int x = buttonPositions[i];
      renderer.fillRect(x, pageHeight - buttonY, buttonWidth, buttonHeight, false);
      renderer.drawRect(x, pageHeight - buttonY, buttonWidth, buttonHeight);
      drawHintLabel(renderer, UI_10_FONT_ID, labels[i], x, buttonWidth, pageHeight - buttonY, buttonHeight);
    }
  }

  renderer.setOrientation(orig_orientation);
}

int BaseTheme::getButtonHintSlotCenterX(GfxRenderer& renderer, int slot, const char* /*label*/) const {
  const GfxRenderer::Orientation orig_orientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  // Fixed boxes (see drawButtonHints above); center is independent of label.
  constexpr int buttonWidth = 106;
  constexpr int x4ButtonPositions[] = {25, 130, 245, 350};
  constexpr int x3ButtonPositions[] = {38, 154, 268, 384};
  const int* buttonPositions = gpio.deviceIsX3() ? x3ButtonPositions : x4ButtonPositions;
  const int s = (slot < 0) ? 0 : (slot > 3) ? 3 : slot;
  const int center = buttonPositions[s] + buttonWidth / 2;
  renderer.setOrientation(orig_orientation);
  return center;
}

void BaseTheme::drawSideButtonHints(const GfxRenderer& renderer, const char* topBtn, const char* bottomBtn) const {
  if (gpio.hasTouch()) {
    return;
  }

  const int screenWidth = renderer.getScreenWidth();
  constexpr int buttonWidth = BaseMetrics::values.sideButtonHintsWidth;  // Width on screen (height when rotated)
  constexpr int buttonHeight = 80;                                       // Height on screen (width when rotated)
  constexpr int buttonMargin = 4;

  if (gpio.hasEdgeSideButtons()) {
    // Edge-button layout (X3, X4 Pro): Up on left side, Down on right side, positioned higher
    constexpr int x3ButtonY = 155;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      const int leftX = buttonMargin;
      renderer.drawRect(leftX, x3ButtonY, buttonWidth, buttonHeight);
      const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, topBtn);
      const int textHeight = renderer.getTextHeight(SMALL_FONT_ID);
      const int textX = leftX + (buttonWidth - textHeight) / 2;
      const int textY = x3ButtonY + (buttonHeight + textWidth) / 2;
      renderer.drawTextRotated90CW(SMALL_FONT_ID, textX, textY, topBtn);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      const int rightX = screenWidth - buttonMargin - buttonWidth;
      renderer.drawRect(rightX, x3ButtonY, buttonWidth, buttonHeight);
      const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, bottomBtn);
      const int textHeight = renderer.getTextHeight(SMALL_FONT_ID);
      const int textX = rightX + (buttonWidth - textHeight) / 2;
      const int textY = x3ButtonY + (buttonHeight + textWidth) / 2;
      renderer.drawTextRotated90CW(SMALL_FONT_ID, textX, textY, bottomBtn);
    }
  } else {
    // X4 layout: Both buttons stacked on right side
    constexpr int topButtonY = 345;
    const char* labels[] = {topBtn, bottomBtn};
    const int x = screenWidth - buttonMargin - buttonWidth;

    if (topBtn != nullptr && topBtn[0] != '\0') {
      renderer.drawLine(x, topButtonY, x + buttonWidth - 1, topButtonY);
      renderer.drawLine(x, topButtonY, x, topButtonY + buttonHeight - 1);
      renderer.drawLine(x + buttonWidth - 1, topButtonY, x + buttonWidth - 1, topButtonY + buttonHeight - 1);
    }

    if ((topBtn != nullptr && topBtn[0] != '\0') || (bottomBtn != nullptr && bottomBtn[0] != '\0')) {
      renderer.drawLine(x, topButtonY + buttonHeight, x + buttonWidth - 1, topButtonY + buttonHeight);
    }

    if (bottomBtn != nullptr && bottomBtn[0] != '\0') {
      renderer.drawLine(x, topButtonY + buttonHeight, x, topButtonY + 2 * buttonHeight - 1);
      renderer.drawLine(x + buttonWidth - 1, topButtonY + buttonHeight, x + buttonWidth - 1,
                        topButtonY + 2 * buttonHeight - 1);
      renderer.drawLine(x, topButtonY + 2 * buttonHeight - 1, x + buttonWidth - 1, topButtonY + 2 * buttonHeight - 1);
    }

    for (int i = 0; i < 2; i++) {
      if (labels[i] != nullptr && labels[i][0] != '\0') {
        const int y = topButtonY + i * buttonHeight;
        const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, labels[i]);
        const int textHeight = renderer.getTextHeight(SMALL_FONT_ID);
        const int textX = x + (buttonWidth - textHeight) / 2;
        const int textY = y + (buttonHeight + textWidth) / 2;
        renderer.drawTextRotated90CW(SMALL_FONT_ID, textX, textY, labels[i]);
      }
    }
  }
}

int BaseTheme::getListRowStep(bool hasSubtitle) const {
  int rowHeight = (hasSubtitle) ? BaseMetrics::values.listWithSubtitleRowHeight : BaseMetrics::values.listRowHeight;
  return rowHeight;
}

int BaseTheme::getListPageItems(int contentHeight, bool hasSubtitle) const {
  const int rowStep = getListRowStep(hasSubtitle);
  if (rowStep <= 0) return 1;
  return std::max(1, contentHeight / rowStep);
}

void BaseTheme::drawList(const GfxRenderer& renderer, Rect rect, int itemCount, int selectedIndex,
                         const std::function<std::string(int index)>& rowTitle,
                         const std::function<std::string(int index)>& rowSubtitle,
                         const std::function<UIIcon(int index)>& rowIcon,
                         const std::function<std::string(int index)>& rowValue, bool highlightValue,
                         const std::function<bool(int index)>& rowDimmed, bool valueSmallFont,
                         const std::function<bool(int index)>& rowSubtitleLarge) const {
  const auto valueFont = valueSmallFont ? SMALL_FONT_ID : UI_10_FONT_ID;
  int rowHeight =
      (rowSubtitle != nullptr) ? BaseMetrics::values.listWithSubtitleRowHeight : BaseMetrics::values.listRowHeight;
  int pageItems = rowHeight > 0 ? std::max(1, rect.height / rowHeight) : 1;

  const int totalPages = (itemCount + pageItems - 1) / pageItems;
  if (totalPages > 1) {
    constexpr int indicatorWidth = 20;
    constexpr int arrowSize = 6;
    constexpr int margin = 15;  // Offset from right edge

    const int centerX = rect.x + rect.width - indicatorWidth / 2 - margin;
    const int indicatorTop = rect.y;  // Offset to avoid overlapping side button hints
    const int indicatorBottom = rect.y + rect.height - arrowSize;

    // Draw up arrow at top (^) - narrow point at top, wide base at bottom
    for (int i = 0; i < arrowSize; ++i) {
      const int lineWidth = 1 + i * 2;
      const int startX = centerX - i;
      renderer.drawLine(startX, indicatorTop + i, startX + lineWidth - 1, indicatorTop + i);
    }

    // Draw down arrow at bottom (v) - wide base at top, narrow point at bottom
    for (int i = 0; i < arrowSize; ++i) {
      const int lineWidth = 1 + (arrowSize - 1 - i) * 2;
      const int startX = centerX - (arrowSize - 1 - i);
      renderer.drawLine(startX, indicatorBottom - arrowSize + 1 + i, startX + lineWidth - 1,
                        indicatorBottom - arrowSize + 1 + i);
    }
  }

  // Draw selection. cursorIndex, not selectedIndex: a list the user has not navigated yet
  // withholds the highlight (ListCursor), while every paging calculation below still uses
  // the real selection.
  const int cursorIndex = ListCursor::suppressed(selectedIndex) ? -1 : selectedIndex;
  int contentWidth = rect.width - 5;
  if (cursorIndex >= 0) {
    renderer.fillRect(rect.x, rect.y + cursorIndex % pageItems * rowHeight - 2, rect.width, rowHeight);
  }
  constexpr int minValueGap = 10;

  // Draw all items
  const auto pageStartIndex = selectedIndex / pageItems * pageItems;
  for (int i = pageStartIndex; i < itemCount && i < pageStartIndex + pageItems; i++) {
    const int itemY = rect.y + (i % pageItems) * rowHeight;

    int rowTextWidth = contentWidth - UITheme::getInstance().getMetrics().contentSidePadding * 2;
    std::string valueText;
    if (rowValue != nullptr) {
      valueText = rowValue(i);
      if (!valueText.empty()) {
        int maxValW = std::max(0, rowTextWidth - 40 - minValueGap);
        valueText = renderer.truncatedText(valueFont, valueText.c_str(), maxValW);
        int valueWidth = renderer.getTextWidth(valueFont, valueText.c_str()) + minValueGap;
        rowTextWidth -= valueWidth;
      }
    }

    auto itemName = rowTitle(i);
    auto font = UI_10_FONT_ID;
    auto item = renderer.truncatedText(font, itemName.c_str(), rowTextWidth);
    renderer.drawText(font, rect.x + UITheme::getInstance().getMetrics().contentSidePadding, itemY, item.c_str(),
                      i != cursorIndex);

    // Apply checkerboard dither to create gray text effect for dimmed items
    if (rowDimmed && rowDimmed(i) && i != cursorIndex) {
      const int titleWidth = renderer.getTextWidth(font, item.c_str());
      const int lineH = renderer.getLineHeight(font);
      const int tx = rect.x + UITheme::getInstance().getMetrics().contentSidePadding;
      renderer.dimRegionCheckerboard(tx, itemY, titleWidth, lineH);
    }

    if (rowSubtitle != nullptr) {
      std::string subtitleText = rowSubtitle(i);
      if (!subtitleText.empty()) {
        const auto subFont = (rowSubtitleLarge && rowSubtitleLarge(i)) ? UI_10_FONT_ID : SMALL_FONT_ID;
        auto subtitle = renderer.truncatedText(subFont, subtitleText.c_str(), rowTextWidth);
        renderer.drawText(subFont, rect.x + UITheme::getInstance().getMetrics().contentSidePadding, itemY + 22,
                          subtitle.c_str(), i != cursorIndex);
      }
    }

    if (!valueText.empty()) {
      const auto valueTextWidth = renderer.getTextWidth(valueFont, valueText.c_str());
      int valueY = itemY;
      if (rowSubtitle != nullptr) {
        valueY = itemY + 10;
      }
      renderer.drawText(valueFont,
                        rect.x + contentWidth - UITheme::getInstance().getMetrics().contentSidePadding - valueTextWidth,
                        valueY, valueText.c_str(), i != cursorIndex);
    }
  }
}

void BaseTheme::drawCompactHeader(const GfxRenderer& renderer, Rect rect, const char* title,
                                  const char* subtitle) const {
  const ThemeMetrics& metrics = UITheme::getInstance().getMetrics();
  const int titleFontId = uiScaleSpec().titleFontId;
  const int pad = metrics.headerSidePadding;
  const int y = rect.y + (rect.height - renderer.getLineHeight(titleFontId)) / 2;

  const int content = rect.width - pad * 2;
  if (content <= 0) return;
  const bool centered = metrics.headerTitleAlign == 1;
  const bool hasTitle = title != nullptr && *title != '\0';

  // The screen's own title is claimed first: it is short by nature ("Book Stats",
  // "Bookmarks") and the band is the only place a screen names itself. Whatever it leaves
  // is what the right label gets, truncated to fit — a full-length one (the book title on
  // the stats screen) otherwise spans the band and prints itself over the title. A centred
  // title is flanked on both sides, so the label only gets half of what is left.
  constexpr int kLabelGap = 8;
  const int titleNeed =
      hasTitle ? std::min(renderer.getTextWidth(titleFontId, title, EpdFontFamily::BOLD), content) : 0;
  const int labelAvail = (centered ? (content - titleNeed) / 2 : content - titleNeed) - kLabelGap;

  // Right label (the version on Settings, a book title or count elsewhere) keeps its corner
  // in the small font.
  int reserved = 0;
  if (subtitle != nullptr && *subtitle != '\0' && labelAvail > 0) {
    const std::string label = renderer.truncatedText(SMALL_FONT_ID, subtitle, labelAvail);
    // truncatedText falls back to a bare ellipsis when not even one character fits; a lone
    // "…" in the corner says nothing, so drop the label instead.
    if (!label.empty() && label != "\xe2\x80\xa6") {
      const int labelWidth = renderer.getTextWidth(SMALL_FONT_ID, label.c_str());
      const int labelY = rect.y + (rect.height - renderer.getLineHeight(SMALL_FONT_ID)) / 2;
      renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - pad - labelWidth, labelY, label.c_str());
      reserved = labelWidth + kLabelGap;
    }
  }
  if (!hasTitle) return;

  // A centred title has to clear the right label on BOTH sides or it grows into it; a
  // left/right-aligned one only loses the reserve once.
  const int available = content - (centered ? reserved * 2 : reserved);
  if (available <= 0) return;
  const std::string fitted = renderer.truncatedText(titleFontId, title, available, EpdFontFamily::BOLD);
  const int textWidth = renderer.getTextWidth(titleFontId, fitted.c_str(), EpdFontFamily::BOLD);
  int x = rect.x + pad;  // 0 = left
  if (centered) {
    x = rect.x + (rect.width - textWidth) / 2;
  } else if (metrics.headerTitleAlign == 2) {
    x = rect.x + rect.width - pad - reserved - textWidth;
  }
  renderer.drawText(titleFontId, x, y, fitted.c_str(), true, EpdFontFamily::BOLD);
}

bool BaseTheme::listIndexFromPoint(const GfxRenderer&, const Rect rect, const int itemCount, const int selectedIndex,
                                   const bool hasSubtitle, const int x, const int y, int& index, Rect* rowRect) const {
  if (itemCount <= 0) return false;
  const int rowHeight = hasSubtitle ? BaseMetrics::values.listWithSubtitleRowHeight : BaseMetrics::values.listRowHeight;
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

freeink::ui::Rect BaseTheme::headerBand(const GfxRenderer& renderer, const freeink::ui::Rect rect,
                                        freeink::ui::HeaderProps& props) {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const auto l = static_cast<int16_t>(left);
  const auto r = static_cast<int16_t>(right);
  const int16_t offset = BoardConfig::ACTIVE.headerOffsetY;
  props.bleed = freeink::ui::Insets{0, r, 0, l};
  return freeink::ui::Rect{static_cast<int16_t>(rect.x + l), static_cast<int16_t>(rect.y + offset),
                           static_cast<int16_t>(rect.width - l - r), static_cast<int16_t>(rect.height - offset)};
}

int BaseTheme::headerCornerClearance(const GfxRenderer& renderer) {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  return std::max(0, BoardConfig::ACTIVE.cornerRadius - std::min(left, right));
}

int BaseTheme::headerStatusInset() {
  const ThemeMetrics& metrics = UITheme::getInstance().getMetrics();
  return metrics.headerBatteryDetached ? 12 : metrics.headerSidePadding;
}

void BaseTheme::drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle,
                           const bool backButton) const {
  if (rect.height <= 0) return;
  // Top bar off outside Home: the screen keeps its title, loses the bar around it. The
  // compact band draws no back button, so drop any rect a previous screen recorded.
  if (UITheme::isTopBarHidden()) {
    HeaderBackTapTarget::clear();
    drawCompactHeader(renderer, rect, title, subtitle);
    return;
  }
  // Every activity header renders through the FreeInkUI header + battery
  // indicator components, styled by the active theme's tokens (padding,
  // centering, underline). Non-interactive frame: no hit rects registered.
  namespace fui = freeink::ui;
  const auto spec = uiScaleSpec();
  fui::GfxRendererFrame<1> ui(renderer, spec.smallFontId, spec.bodyFontId, spec.titleFontId);
  // Refresh the app-wide shared tokens instead of copying ~1.5KB of
  // ThemeTokens onto this render-path stack frame; the values derived here
  // are identical to what every FreeInkApp screen derives. Goes through the
  // same publish-a-fresh-slot path applySharedUiTheme() uses (see
  // UiAppHelpers.h) rather than overwriting the previously-published
  // instance in place, since some other FreeInkApp could be mid-read of it.
  const fui::ThemeTokens& tokens = refreshSharedUiThemeTokens(ui.target);
  // Header status text (battery percent, right label) stays at the fixed
  // small font like the legacy headers; the uiScale small font is for list
  // subtitles.
  ui.target.setFont(fui::GfxRendererTarget::FONT_SMALL, SMALL_FONT_ID);
  const ThemeMetrics& metrics = UITheme::getInstance().getMetrics();
  fui::HeaderProps props;
  // Callers pass a full-width header rect; headerBand fits it to the board's bezel.
  const fui::Rect band = headerBand(renderer,
                                    fui::Rect{static_cast<int16_t>(rect.x), static_cast<int16_t>(rect.y),
                                              static_cast<int16_t>(rect.width), static_cast<int16_t>(rect.height)},
                                    props);

  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS;
  const uint16_t percentage = powerManager.getBatteryPercentage();
  char percentText[8];
  snprintf(percentText, sizeof(percentText), "%u%%", static_cast<unsigned>(percentage));
  // The icon glyph extends 2px past glyphWidth (terminal nub); reserve it or
  // the percent label's rect comes up short and the text truncates.
  constexpr int16_t batteryNubWidth = 2;
  int16_t batteryReserve = static_cast<int16_t>(metrics.batteryWidth + batteryNubWidth);
  if (showBatteryPercentage) {
    batteryReserve = static_cast<int16_t>(
        batteryReserve + batteryPercentSpacing +
        ui.target.measureText(fui::GfxRendererTarget::FONT_SMALL, percentText, tokens.smallText).width);
  }
  // Frontlight indicator, immediately before the percentage — the same sun the reader's status
  // bar draws (drawStatusBar below), so the light reads the same wherever it is shown. Folded
  // into the battery reserve so the title's clearance and the group's own x both account for it,
  // and reserved only while the light is lit: off, or on a board with no light, the header lays
  // out exactly as it did.
#if FREEINK_CAP_FRONTLIGHT
  const int16_t lightReserve = (Frontlight.present() && Frontlight.isOn())
                                   ? static_cast<int16_t>(frontlightIconSize + batteryPercentSpacing)
                                   : 0;
#else
  constexpr int16_t lightReserve = 0;
#endif
  batteryReserve = static_cast<int16_t>(batteryReserve + lightReserve);

  // Header clock, opposite the battery, on every screen that draws this
  // header band (SETTINGS.clockShowInHeader).
  char clockText[10] = {0};
  int16_t clockWidth = 0;
  if (SETTINGS.clockShowInHeader && halClock.isAvailable() &&
      halClock.formatTime(clockText, sizeof(clockText), SETTINGS.clockFormat == 1)) {
    clockWidth = ui.target.measureText(fui::GfxRendererTarget::FONT_SMALL, clockText, tokens.smallText).width;
  } else {
    clockText[0] = '\0';
  }

  props.title = title;
  props.rightLabel = subtitle;  // firmware headers right-align the secondary text
  const bool batteryLeft = metrics.headerBatterySide == 1;
  const bool batteryDetached = metrics.headerBatteryDetached;
  // Shared-line headers with the battery on the right: the header component
  // places rightLabel inside the battery reserve, so it sits mid-band next to
  // the icon and shifts with the percent label's width. Draw it manually below
  // instead, pinned at the fixed side inset in the band's lower half — the
  // same corner the detached (Lyra) layout puts it — so the label holds one
  // position across themes and battery states.
  const bool manualRightLabel = subtitle != nullptr && !batteryDetached && !batteryLeft;
  if (manualRightLabel) {
    props.rightLabel = nullptr;
  }
  // Tappable back button on touch boards. The header's FUI frame registers no hit rects, so
  // the geometry is mirrored into HeaderBackTapTarget and MappedInputManager folds taps on it
  // into Button::Back -- every screen with a titled header gets it without its own routing.
  // Sized to the title line rather than the band: a tall (detached-battery) header would
  // otherwise get a 76px arrow. Capped at the icon's own 32px plus a touch margin.
  const bool showBackButton = backButton && title != nullptr && gpio.hasTouch();
  const int16_t backBtnSize = std::min<int16_t>(static_cast<int16_t>(band.height - 8), 40);
  if (showBackButton) {
    props.leadingIcon = fui::bitmapFromIcon(icon_header_back_32);
    props.leadingAction = 1;  // any non-NO_ACTION id: paints the button; routing is by tap rect
    props.leadingSize = backBtnSize;
    // props.minTouchSize keeps the SDK default (44): it only grows the BUTTON's own hit rect,
    // which this fork does not consume -- routing is the recorded rect below.
  }
  props.borderEdges = fui::EdgeBottom;
  props.titleText = tokens.titleText;
  props.titleText.align = tokens.headerTitleAlign;
  props.subtitleText = tokens.smallText;
  props.styles = tokens.popup;
  props.sidePadding = static_cast<int16_t>(tokens.headerSidePadding + headerCornerClearance(renderer));
  if (batteryDetached) {
    // Battery in its own corner strip; the title owns the full width of the
    // lower sub-band, so long book titles span the header (Lyra layout).
    // Anchor the title with explicit clearance above the band's bottom rule
    // instead of naive sub-band centering, which left the glyphs nearly
    // touching it.
    const int titleLineHeight = ui.target.lineHeight(fui::GfxRendererTarget::FONT_TITLE);
    const int titleTop = static_cast<int>(band.height) - tokens.headerUnderline - tokens.spaceMd - titleLineHeight;
    props.titleOffsetY = static_cast<int16_t>(titleTop - (static_cast<int>(band.height) - titleLineHeight) / 2);
  } else {
    const int16_t reserve = static_cast<int16_t>(batteryReserve + tokens.spaceMd);
    if (batteryLeft) {
      props.leftReserve = reserve;
    } else {
      props.rightReserve = reserve;
    }
    // The clock sits opposite the battery on the shared line; keep the title
    // clear of it too.
    if (clockText[0] != '\0') {
      const int16_t clockReserve = static_cast<int16_t>(clockWidth + tokens.spaceMd);
      if (batteryLeft) {
        props.rightReserve = static_cast<int16_t>(props.rightReserve + clockReserve);
      } else {
        props.leftReserve = static_cast<int16_t>(props.leftReserve + clockReserve);
      }
    }
  }
  // Underline only under a titled header: an untitled band (Lyra home screen)
  // historically drew no rule, and the old themes keyed the line on the title.
  if (title != nullptr && props.styles.normal.border.kind == fui::PaintKind::None && tokens.headerUnderline > 0) {
    props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
    props.styles.normal.borderWidth = tokens.headerUnderline;
  }
  if (showBackButton) {
    // Detached layouts put the title on the lower sub-band; the arrow follows it so the two
    // read as one line. Shared-line layouts already sit on the title's own line.
    if (batteryDetached) {
      const int titleLineHeight = ui.target.lineHeight(fui::GfxRendererTarget::FONT_TITLE);
      const int titleTop = static_cast<int>(band.height) - tokens.headerUnderline - tokens.spaceMd - titleLineHeight;
      const int centred = titleTop + titleLineHeight / 2 - backBtnSize / 2 - 4;
      props.actionOffsetY = static_cast<int16_t>(centred < 0 ? 0 : centred);
    }
    // Same geometry the FUI header uses for the leading slot, so the recorded rect matches
    // the drawn button exactly.
    HeaderBackTapTarget::set(band.x + 4, band.y + 4 + props.actionOffsetY, backBtnSize, backBtnSize);
  } else {
    HeaderBackTapTarget::clear();
  }
  fui::header(ui.frame, band, props);

  fui::BatteryIndicatorProps battery;
  battery.percent = static_cast<uint8_t>(percentage > 100 ? 100 : percentage);
  battery.charging = gpio.isUsbConnected();
  battery.label = showBatteryPercentage ? percentText : nullptr;
  battery.text = tokens.smallText;
  battery.glyphWidth = static_cast<int16_t>(metrics.batteryWidth);
  battery.glyphHeight = static_cast<int16_t>(metrics.batteryHeight);
  battery.gap = batteryPercentSpacing;
  // Detached: hug the corner (12px, the legacy inset) within the battery
  // strip; shared line: sit on the content grid. Both anchor to the band's top
  // strip (batteryBarHeight) — the legacy shared-line headers drew the battery
  // at the top edge, and it keeps the lower-right corner free for the manual
  // right label below.
  const int16_t batteryEdgeInset = static_cast<int16_t>(headerStatusInset());
  const int16_t batteryX = batteryLeft ? static_cast<int16_t>(band.x + batteryEdgeInset)
                                       : static_cast<int16_t>(band.right() - batteryEdgeInset - batteryReserve);
  const int16_t batteryH = static_cast<int16_t>(metrics.batteryBarHeight);
  // The right-hand part of the reserve: batteryIndicator right-aligns its glyph in the rect it is
  // given and puts the percentage left of it, so handing it everything past the sun keeps the
  // battery group where it has always been and the sun lands in the gap that opened to its left.
  fui::batteryIndicator(ui.frame,
                        fui::Rect{static_cast<int16_t>(batteryX + lightReserve), band.y,
                                  static_cast<int16_t>(batteryReserve - lightReserve), batteryH},
                        battery);
#if FREEINK_CAP_FRONTLIGHT
  if (lightReserve > 0) {
    // Centred on the strip batteryIndicator centres the battery glyph in, so the two sit on one
    // line; the gap of the reserve is trailing, which is what separates the sun from the percent.
    drawFrontlightIcon(renderer, batteryX, band.y + batteryH / 2);
  }
#endif

  // LOCAL(feat): WiFi signal bars immediately left of the battery group. This is
  // a feat-only header element — upstream has no drawWifiBars and its FUI header
  // rewrite would have silently dropped it. Bottom-aligned to the battery glyph
  // (which batteryIndicator centres in the strip) so the two read as one status
  // cluster, matching the pre-FUI placement. Only drawn for a right-side battery:
  // no feat theme sets headerBatterySide=1, and the bars would collide with the
  // title if placed on the left.
  if (!batteryLeft) {
    const int16_t batteryGlyphBottom =
        static_cast<int16_t>(band.y + (batteryH + static_cast<int16_t>(metrics.batteryHeight)) / 2);
    drawWifiBars(renderer, batteryX - wifiBatterySpacing, batteryGlyphBottom);
  }

  // LOCAL(feat): centred top-bar clock/date, the other feat-only header element
  // upstream's rewrite has no equivalent for (self-gates on the homeTopBar*
  // settings and RTC availability). Sits on the line box batteryIndicator
  // centres its percent label in -- same strip, same font -- so the clock and
  // the battery group share one baseline instead of the clock riding high.
  drawTopBarClockDate(renderer, band.y + (batteryH - renderer.getLineHeight(SMALL_FONT_ID)) / 2);

  if (clockText[0] != '\0') {
    // Same top strip and edge inset as the battery, mirrored to the other
    // side, so the two read as one balanced status line.
    const int16_t clockX = batteryLeft ? static_cast<int16_t>(band.right() - batteryEdgeInset - clockWidth)
                                       : static_cast<int16_t>(band.x + batteryEdgeInset);
    ui.target.text(fui::Rect{clockX, band.y, clockWidth, batteryH}, clockText, tokens.smallText);
  }

  if (manualRightLabel) {
    const fui::Size labelSize = ui.target.measureText(fui::GfxRendererTarget::FONT_SMALL, subtitle, tokens.smallText);
    const int16_t labelH = ui.target.lineHeight(fui::GfxRendererTarget::FONT_SMALL);
    const fui::Rect labelRect{static_cast<int16_t>(band.right() - tokens.headerSidePadding - labelSize.width),
                              static_cast<int16_t>(band.bottom() - tokens.headerUnderline - tokens.spaceSm - labelH),
                              labelSize.width, labelH};
    ui.target.text(labelRect, subtitle, tokens.smallText);
  }
}

void BaseTheme::drawTopBarClockDate(const GfxRenderer& renderer, int y) const {
  if (!halClock.isAvailable() || (!SETTINGS.homeTopBarDate && !SETTINGS.homeTopBarClock)) return;
  char dateBuf[12] = {};
  char timeBuf[9] = {};
  const bool hasDate =
      SETTINGS.homeTopBarDate && halClock.formatDate(dateBuf, sizeof(dateBuf), SETTINGS.homeTopBarDateFormat);
  const bool hasTime =
      SETTINGS.homeTopBarClock && halClock.formatTime(timeBuf, sizeof(timeBuf), SETTINGS.clockFormat == 1);
  if (!hasDate && !hasTime) return;
  char dtBuf[24] = {};
  if (hasDate && hasTime)
    snprintf(dtBuf, sizeof(dtBuf), "%s  %s", dateBuf, timeBuf);
  else if (hasDate)
    snprintf(dtBuf, sizeof(dtBuf), "%s", dateBuf);
  else
    snprintf(dtBuf, sizeof(dtBuf), "%s", timeBuf);
  renderer.drawCenteredText(SMALL_FONT_ID, y, dtBuf, true);
}

void BaseTheme::drawSubHeader(const GfxRenderer& renderer, Rect rect, const char* label, const char* rightLabel) const {
  constexpr int labelGap = 10;
  const int contentWidth = std::max(0, rect.width - UITheme::getInstance().getMetrics().contentSidePadding * 2);

  int labelWidth = contentWidth;
  if (rightLabel) {
    auto truncatedRightLabel = renderer.truncatedText(SMALL_FONT_ID, rightLabel, contentWidth, EpdFontFamily::REGULAR);
    const int rightLabelWidth = renderer.getTextWidth(SMALL_FONT_ID, truncatedRightLabel.c_str());
    renderer.drawText(SMALL_FONT_ID,
                      rect.x + rect.width - UITheme::getInstance().getMetrics().contentSidePadding - rightLabelWidth,
                      rect.y + 7, truncatedRightLabel.c_str());
    labelWidth = std::max(0, contentWidth - rightLabelWidth - labelGap);
  }

  if (labelWidth > 0) {
    const int labelFontId = uiScaleSpec().titleFontId;
    auto truncatedLabel = renderer.truncatedText(labelFontId, label, labelWidth, EpdFontFamily::REGULAR);
    renderer.drawText(labelFontId, rect.x + UITheme::getInstance().getMetrics().contentSidePadding, rect.y,
                      truncatedLabel.c_str(), true, EpdFontFamily::REGULAR);
  }
}

void BaseTheme::drawTabBar(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                           bool selected) const {
  constexpr int underlineHeight = 2;  // Height of selection underline
  constexpr int underlineGap = 4;     // Gap between text and underline

  // Must stay the same font tabIndexFromPoint() measures with, or the tap
  // targets drift off the drawn labels.
  const int tabFontId = uiScaleSpec().titleFontId;
  const int lineHeight = renderer.getLineHeight(tabFontId);

  int currentX = rect.x + UITheme::getInstance().getMetrics().contentSidePadding;

  for (const auto& tab : tabs) {
    const int textWidth =
        renderer.getTextWidth(tabFontId, tab.label, tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

    // Draw underline for selected tab
    if (tab.selected) {
      if (selected) {
        renderer.fillRect(currentX - 3, rect.y, textWidth + 6, lineHeight + underlineGap);
      } else {
        renderer.fillRect(currentX, rect.y + lineHeight + underlineGap, textWidth, underlineHeight);
      }
    }

    // Draw tab label
    renderer.drawText(tabFontId, currentX, rect.y, tab.label, !(tab.selected && selected),
                      tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

    currentX += textWidth + BaseMetrics::values.tabSpacing;
  }
}

bool BaseTheme::tabIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const std::vector<TabInfo>& tabs,
                                  const int x, const int y, int& index) const {
  if (tabs.empty() || y < rect.y || y >= rect.y + rect.height) {
    return false;
  }

  const int tabFontId = uiScaleSpec().titleFontId;  // same tier drawTabBar() lays the labels out with
  int currentX = rect.x + UITheme::getInstance().getMetrics().contentSidePadding;
  for (size_t i = 0; i < tabs.size(); i++) {
    const auto& tab = tabs[i];
    const int textWidth =
        renderer.getTextWidth(tabFontId, tab.label, tab.selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    const int left = (i == 0) ? rect.x : currentX - BaseMetrics::values.tabSpacing / 2;
    const int right = currentX + textWidth + BaseMetrics::values.tabSpacing / 2;
    if (x >= left && x < right) {
      index = static_cast<int>(i);
      return true;
    }
    currentX += textWidth + BaseMetrics::values.tabSpacing;
  }

  return false;
}

bool BaseTheme::recentBookIndexFromPoint(const GfxRenderer&, const Rect rect, const int recentCount, const int x,
                                         const int y, int& index) const {
  if (recentCount <= 0) return false;
  const auto& metrics = UITheme::getInstance().getMetrics();
  if (y < rect.y || y >= rect.y + rect.height) return false;

  // Equal-width columns across the tile band, laid out like Lyra-3-Covers'
  // tiles (Lyra3CoversTheme.cpp:24,37). A single-cover theme is the same
  // formula with one column.
  const int columns = std::max(1, metrics.homeRecentBooksCount);
  const int columnWidth = (rect.width - 2 * metrics.contentSidePadding) / columns;
  const int left = rect.x + metrics.contentSidePadding;
  if (columnWidth <= 0 || x < left) return false;

  const int column = (x - left) / columnWidth;
  if (column >= recentCount) return false;
  index = column;
  return true;
}

bool BaseTheme::menuIndexFromPoint(const GfxRenderer& renderer, const Rect rect, const int buttonCount, int,
                                   const int y, int& index) const {
  if (buttonCount <= 0) return false;
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Row height as DRAWN, not the metrics value: RoundedRaff derives it from
  // the font (RoundedRaffTheme.cpp:181) and its gap happens to equal
  // menuSpacing, so one formula covers both.
  const int rowHeight = getMenuRowHeight(renderer);
  const int rowStep = rowHeight + metrics.menuSpacing;
  if (rowStep <= 0 || y < rect.y) return false;

  const int row = (y - rect.y) / rowStep;
  if (row >= buttonCount) return false;
  // The inter-row gap is dead space, not the row above it.
  if ((y - rect.y) % rowStep >= rowHeight) return false;
  index = row;
  return true;
}

// Draw the "Recent Book" cover card on the home screen
// TODO: Refactor method to make it cleaner, split into smaller methods
void BaseTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                    const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer) const {
  const bool hasContinueReading = !recentBooks.empty();
  const bool bookSelected = hasContinueReading && selectorIndex == 0;

  // --- Top "book" card for the current title (selectorIndex == 0) ---
  // When there's no cover image, use fixed size (half screen)
  // When there's cover image, adapt width to image aspect ratio, keep height fixed at 400px
  const int baseHeight = rect.height;  // Fixed height (400px)

  int bookWidth, bookX;
  bool hasCoverImage = false;

  if (hasContinueReading && !recentBooks[0].coverBmpPath.empty()) {
    // Try to get actual image dimensions from BMP header
    const std::string coverBmpPath =
        UITheme::getCoverThumbPath(recentBooks[0].coverBmpPath, BaseMetrics::values.homeCoverHeight);

    HalFile file;
    if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok) {
        hasCoverImage = true;
        const int imgWidth = bitmap.getWidth();
        const int imgHeight = bitmap.getHeight();

        // Calculate width based on aspect ratio, maintaining baseHeight
        if (imgWidth > 0 && imgHeight > 0) {
          const float aspectRatio = static_cast<float>(imgWidth) / static_cast<float>(imgHeight);
          bookWidth = static_cast<int>(baseHeight * aspectRatio);

          // Ensure width doesn't exceed reasonable limits (max 90% of screen width)
          const int maxWidth = static_cast<int>(rect.width * 0.9f);
          if (bookWidth > maxWidth) {
            bookWidth = maxWidth;
          }
        } else {
          bookWidth = rect.width / 2;  // Fallback
        }
      }
    }
  }

  if (!hasCoverImage) {
    // No cover: use half screen size
    bookWidth = rect.width / 2;
  }

  bookX = rect.x + (rect.width - bookWidth) / 2;
  const int bookY = rect.y;
  const int bookHeight = baseHeight;

  // Bookmark dimensions (used in multiple places)
  const int bookmarkWidth = bookWidth / 8;
  const int bookmarkHeight = bookHeight / 5;
  const int bookmarkX = bookX + bookWidth - bookmarkWidth - 10;
  const int bookmarkY = bookY + 5;

  // Draw book card regardless, fill with message based on `hasContinueReading`
  {
    // Draw cover image as background if available (inside the box)
    // Only load from SD on first render, then use stored buffer

    if (hasContinueReading && !recentBooks[0].coverBmpPath.empty() && !coverRendered) {
      const std::string coverBmpPath =
          UITheme::getCoverThumbPath(recentBooks[0].coverBmpPath, BaseMetrics::values.homeCoverHeight);

      // First time: load cover from SD and render
      HalFile file;
      if (Storage.openFileForRead("HOME", coverBmpPath, file)) {
        Bitmap bitmap(file);
        if (bitmap.parseHeaders() == BmpReaderError::Ok) {
          LOG_DBG("THEME", "Rendering bmp");

          // The card matches the cover aspect except when width-capped; fill
          // the card 1:1 and crop the overflow rather than rescale the dither.
          drawCoverThumbFill(renderer, bitmap, Rect{bookX, bookY, bookWidth, bookHeight});
          drawTranslationBadge(renderer, recentBooks[0].path, bookX, bookY, bookWidth, bookHeight);

          // Draw border around the card
          renderer.drawRect(bookX, bookY, bookWidth, bookHeight);

          // No bookmark ribbon when cover is shown - it would just cover the art

          // Store the buffer with cover image for fast navigation
          coverBufferStored = storeCoverBuffer();
          coverRendered = coverBufferStored;  // Only consider it rendered if we successfully stored the buffer

          // First render: if selected, draw selection indicators now
          if (bookSelected) {
            LOG_DBG("THEME", "Drawing selection");
            renderer.drawRect(bookX + 1, bookY + 1, bookWidth - 2, bookHeight - 2);
            renderer.drawRect(bookX + 2, bookY + 2, bookWidth - 4, bookHeight - 4);
          }
        }
      }
    }

    if (!bufferRestored && !coverRendered) {
      // No cover image: draw border or fill, plus bookmark as visual flair
      if (bookSelected) {
        renderer.fillRect(bookX, bookY, bookWidth, bookHeight);
      } else {
        renderer.drawRect(bookX, bookY, bookWidth, bookHeight);
      }

      // Draw bookmark ribbon when no cover image (visual decoration)
      if (hasContinueReading) {
        const int notchDepth = bookmarkHeight / 3;
        const int centerX = bookmarkX + bookmarkWidth / 2;

        const int xPoints[5] = {
            bookmarkX,                  // top-left
            bookmarkX + bookmarkWidth,  // top-right
            bookmarkX + bookmarkWidth,  // bottom-right
            centerX,                    // center notch point
            bookmarkX                   // bottom-left
        };
        const int yPoints[5] = {
            bookmarkY,                                // top-left
            bookmarkY,                                // top-right
            bookmarkY + bookmarkHeight,               // bottom-right
            bookmarkY + bookmarkHeight - notchDepth,  // center notch point
            bookmarkY + bookmarkHeight                // bottom-left
        };

        // Draw bookmark ribbon (inverted if selected)
        renderer.fillPolygon(xPoints, yPoints, 5, !bookSelected);
      }
    }

    // If buffer was restored, draw selection indicators if needed
    if (bufferRestored && bookSelected && coverRendered) {
      // Draw selection border (no bookmark inversion needed since cover has no bookmark)
      renderer.drawRect(bookX + 1, bookY + 1, bookWidth - 2, bookHeight - 2);
      renderer.drawRect(bookX + 2, bookY + 2, bookWidth - 4, bookHeight - 4);
    } else if (!coverRendered && !bufferRestored) {
      // Selection border already handled above in the no-cover case
    }
  }

  if (hasContinueReading) {
    const std::string& lastBookTitle = recentBooks[0].title;
    const std::string& lastBookAuthor = recentBooks[0].author;

    // Invert text colors based on selection state:
    // - With cover: selected = white text on black box, unselected = black text on white box
    // - Without cover: selected = white text on black card, unselected = black text on white card

    auto lines = renderer.wrappedText(UI_12_FONT_ID, lastBookTitle.c_str(), bookWidth - 40, 3);

    // Book title text
    int totalTextHeight = renderer.getLineHeight(UI_12_FONT_ID) * static_cast<int>(lines.size());
    if (!lastBookAuthor.empty()) {
      totalTextHeight += renderer.getLineHeight(UI_10_FONT_ID) * 3 / 2;
    }

    // Vertically center the title block within the card
    int titleYStart = bookY + (bookHeight - totalTextHeight) / 2;

    const auto truncatedAuthor = lastBookAuthor.empty()
                                     ? std::string{}
                                     : renderer.truncatedText(UI_10_FONT_ID, lastBookAuthor.c_str(), bookWidth - 40);

    // If cover image was rendered, draw box behind title and author
    if (coverRendered) {
      constexpr int boxPadding = 8;
      // Calculate the max text width for the box
      int maxTextWidth = 0;
      for (const auto& line : lines) {
        const int lineWidth = renderer.getTextWidth(UI_12_FONT_ID, line.c_str());
        if (lineWidth > maxTextWidth) {
          maxTextWidth = lineWidth;
        }
      }
      if (!truncatedAuthor.empty()) {
        const int authorWidth = renderer.getTextWidth(UI_10_FONT_ID, truncatedAuthor.c_str());
        if (authorWidth > maxTextWidth) {
          maxTextWidth = authorWidth;
        }
      }

      const int boxWidth = maxTextWidth + boxPadding * 2;
      const int boxHeight = totalTextHeight + boxPadding * 2;
      const int boxX = rect.x + (rect.width - boxWidth) / 2;
      const int boxY = titleYStart - boxPadding;

      // Draw box (inverted when selected: black box instead of white)
      renderer.fillRect(boxX, boxY, boxWidth, boxHeight, bookSelected);
      // Draw border around the box (inverted when selected: white border instead of black)
      renderer.drawRect(boxX, boxY, boxWidth, boxHeight, !bookSelected);
    }

    for (const auto& line : lines) {
      renderer.drawCenteredText(UI_12_FONT_ID, titleYStart, line.c_str(), !bookSelected);
      titleYStart += renderer.getLineHeight(UI_12_FONT_ID);
    }

    if (!truncatedAuthor.empty()) {
      titleYStart += renderer.getLineHeight(UI_10_FONT_ID) / 2;
      renderer.drawCenteredText(UI_10_FONT_ID, titleYStart, truncatedAuthor.c_str(), !bookSelected);
    }

    // "Continue Reading" label at the bottom
    const int continueY = bookY + bookHeight - renderer.getLineHeight(UI_10_FONT_ID) * 3 / 2;
    if (coverRendered) {
      // Draw box behind "Continue Reading" text (inverted when selected: black box instead of white)
      const char* continueText = tr(STR_CONTINUE_READING);
      const int continueTextWidth = renderer.getTextWidth(UI_10_FONT_ID, continueText);
      constexpr int continuePadding = 6;
      const int continueBoxWidth = continueTextWidth + continuePadding * 2;
      const int continueBoxHeight = renderer.getLineHeight(UI_10_FONT_ID) + continuePadding;
      const int continueBoxX = rect.x + (rect.width - continueBoxWidth) / 2;
      const int continueBoxY = continueY - continuePadding / 2;
      renderer.fillRect(continueBoxX, continueBoxY, continueBoxWidth, continueBoxHeight, bookSelected);
      renderer.drawRect(continueBoxX, continueBoxY, continueBoxWidth, continueBoxHeight, !bookSelected);
      renderer.drawCenteredText(UI_10_FONT_ID, continueY, continueText, !bookSelected);
    } else {
      renderer.drawCenteredText(UI_10_FONT_ID, continueY, tr(STR_CONTINUE_READING), !bookSelected);
    }
  } else {
    // No book to continue reading. Keep each line inside the empty cover frame: a longer translation
    // steps the title down to the small font; wrapping is only the last resort.
    const int titleFontId = uiScaleSpec().titleFontId;
    const int smallFontId = uiScaleSpec().smallFontId;
    const int textWidth = std::max(1, bookWidth - 16);
    const int titleFont =
        renderer.getTextWidth(titleFontId, tr(STR_NO_OPEN_BOOK)) <= textWidth ? titleFontId : smallFontId;
    const auto title = renderer.wrappedText(titleFont, tr(STR_NO_OPEN_BOOK), textWidth, 3);
    const auto hint = renderer.wrappedText(smallFontId, tr(STR_START_READING), textWidth, 3);
    const int titleLine = renderer.getLineHeight(titleFont);
    const int hintLine = renderer.getLineHeight(smallFontId);
    int y = bookY +
            (bookHeight - static_cast<int>(title.size()) * titleLine - static_cast<int>(hint.size()) * hintLine) / 2;
    for (const auto& line : title) {
      renderer.drawCenteredText(titleFont, y, line.c_str());
      y += titleLine;
    }
    for (const auto& line : hint) {
      renderer.drawCenteredText(smallFontId, y, line.c_str());
      y += hintLine;
    }
  }
}

int BaseTheme::getMenuRowHeight(const GfxRenderer&) const { return UITheme::getInstance().getMetrics().menuRowHeight; }

void BaseTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                               const std::function<std::string(int index)>& buttonLabel,
                               const std::function<UIIcon(int index)>& rowIcon) const {
  for (int i = 0; i < buttonCount; ++i) {
    const int tileY = BaseMetrics::values.verticalSpacing + rect.y +
                      static_cast<int>(i) * (BaseMetrics::values.menuRowHeight + BaseMetrics::values.menuSpacing);

    const bool selected = selectedIndex == i;

    if (selected) {
      renderer.fillRect(rect.x + UITheme::getInstance().getMetrics().contentSidePadding, tileY,
                        rect.width - UITheme::getInstance().getMetrics().contentSidePadding * 2,
                        BaseMetrics::values.menuRowHeight);
    } else {
      renderer.drawRect(rect.x + UITheme::getInstance().getMetrics().contentSidePadding, tileY,
                        rect.width - UITheme::getInstance().getMetrics().contentSidePadding * 2,
                        BaseMetrics::values.menuRowHeight);
    }

    std::string labelStr = buttonLabel(i);
    const char* label = labelStr.c_str();
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, label);
    const int textX = rect.x + (rect.width - textWidth) / 2;
    const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
    const int textY =
        tileY + (BaseMetrics::values.menuRowHeight - lineHeight) / 2;  // vertically centered assuming y is top of text
    // Invert text when the tile is selected, to contrast with the filled background
    renderer.drawText(UI_10_FONT_ID, textX, textY, label, selectedIndex != i);
  }
}

Rect BaseTheme::drawPopup(const GfxRenderer& renderer, const char* message) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int marginX = metrics.popupMarginX;
  const int marginY = metrics.popupMarginY;
  const int frameThickness = metrics.popupFrameThickness;
  const EpdFontFamily::Style popupFontFamily = metrics.popupTextBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  // The UI-spec small font: the tier Settings rows, option rows and the confirmation
  // prompts draw at, so a toast reads at the same size as the screen behind it rather
  // than at header size.
  const int popupFontId = uiScaleSpec().smallFontId;
  // Scale y position proportionally to screen height
  const int y = static_cast<int>(renderer.getScreenHeight() * metrics.popupTopOffsetRatio);
  const int textWidth = renderer.getTextWidth(popupFontId, message, popupFontFamily);
  const int textHeight = renderer.getLineHeight(popupFontId);
  const int w = textWidth + marginX * 2;
  const int h = textHeight + marginY * 2;
  const int x = (renderer.getScreenWidth() - w) / 2;

  const bool useRoundedPopup = metrics.popupCornerRadius > 0;
  if (useRoundedPopup) {
    renderer.fillRoundedRect(x - frameThickness, y - frameThickness, w + frameThickness * 2, h + frameThickness * 2,
                             metrics.popupCornerRadius + frameThickness, Color::White);
    renderer.fillRoundedRect(x, y, w, h, metrics.popupCornerRadius, Color::Black);
  } else {
    renderer.fillRect(x - frameThickness, y - frameThickness, w + frameThickness * 2, h + frameThickness * 2, true);
    renderer.fillRect(x, y, w, h, false);
  }

  const int textX = x + (w - textWidth) / 2;
  const int textY = y + marginY + metrics.popupTextBaselineOffsetY;
  renderer.drawText(popupFontId, textX, textY, message, metrics.popupTextInverted, popupFontFamily);
  renderer.displayBuffer();
  return Rect{x, y, w, h};
}

void BaseTheme::fillPopupProgress(const GfxRenderer& renderer, const Rect& layout, const int progress) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int barHeight = metrics.popupProgressBarHeight;
  const int barWidth =
      std::max(0, layout.width - metrics.popupMarginX * 2);  // twice the margin in drawPopup to match text width
  const int barX = layout.x + (layout.width - barWidth) / 2;
  const int barY = layout.y + layout.height - metrics.popupMarginY / 2 - barHeight / 2 - 1;
  if (barWidth <= 0 || barHeight <= 0) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  const int scaledProgress = metrics.popupProgressClampPercent ? std::clamp(progress, 0, 100) : progress;
  const int fillWidth = barWidth * scaledProgress / 100;

  if (metrics.controlRadius > 0 && !metrics.popupProgressFillInverted) {
    // Rounded themes share the pill bar; the square theme keeps its inverted strip.
    drawProgressTrack(renderer, Rect{barX, barY, barWidth, barHeight}, scaledProgress);
  } else {
    if (metrics.popupProgressDrawOutline) {
      renderer.drawRect(barX, barY, barWidth, barHeight, 1, metrics.popupProgressOutlineInverted);
    }
    if (fillWidth > 0) {
      renderer.fillRect(barX, barY, fillWidth, barHeight, metrics.popupProgressFillInverted);
    }
  }

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

namespace {
constexpr int kBackLabelGap = 10;  // px between the status bar's "« Back" and what follows it
}  // namespace

void BaseTheme::drawStatusBar(GfxRenderer& renderer, const float bookProgress, const int currentPage,
                              const int pageCount, std::string title, const int paddingBottom, const int textYOffset,
                              const bool fillMargin, const bool isPageBookmarked, const bool isReturnMark,
                              const bool isPageQuoted, const bool pageCountEstimated, const int insetLeft,
                              const int insetRight, const char* backLabel, const uint8_t translatedMark) const {
  // The UI fonts carry no ™; spelled out, a product name in a chapter title still reads.
  for (size_t at = title.find("\xE2\x84\xA2"); at != std::string::npos; at = title.find("\xE2\x84\xA2", at)) {
    title.replace(at, 3, "TM");
  }
  // Hidden by the Home-key "Toggle Status Bar" gesture. The progress bar is exempt (see the
  // return below); everything else in the band is skipped, and getStatusBarHeight() hands the
  // band's strip to the page. The callers all clearScreen() before rendering the page, so no
  // stale band ink survives.
  const bool hidden = APP_STATE.statusBarHidden;

  auto metrics = UITheme::getInstance().getMetrics();
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  // Extra side room a caller reserves, e.g. the settings preview clearing a column of button hints.
  orientedMarginLeft += insetLeft;
  orientedMarginRight += insetRight;

  // Draw Progress Text
  const auto screenHeight = renderer.getScreenHeight();
  const int statusBarHeight =
      fillMargin ? UITheme::getReaderStatusBarHeight() : UITheme::getInstance().getStatusBarHeight();
  auto textY =
      screenHeight - statusBarHeight - orientedMarginBottom - paddingBottom - 4 + UITheme::getStatusBarOffsetY(renderer);
  int progressTextWidth = 0;

  if (!hidden && (SETTINGS.statusBarBookProgressPercentage || SETTINGS.statusBarChapterPageCount)) {
    // Right aligned text for progress counter
    char progressStr[32];

    // Mark the *total* with "~" while a still-building spine only yields an estimated total.
    // The tilde qualifies the total, not the current page, so it goes on the total ("4/~27").
    // Prefixing the current page ("~4/27") reads as a negative page in the pixel status-bar font.
    const char* estimatePrefix = pageCountEstimated ? "~" : "";

    if (SETTINGS.statusBarBookProgressPercentage && SETTINGS.statusBarChapterPageCount) {
      snprintf(progressStr, sizeof(progressStr), "%d/%s%d  %.0f%%", currentPage, estimatePrefix, pageCount,
               bookProgress);
    } else if (SETTINGS.statusBarBookProgressPercentage) {
      snprintf(progressStr, sizeof(progressStr), "%.0f%%", bookProgress);
    } else {
      snprintf(progressStr, sizeof(progressStr), "%d/%s%d", currentPage, estimatePrefix, pageCount);
    }

    progressTextWidth = renderer.getTextWidth(SMALL_FONT_ID, progressStr);
    renderer.drawText(
        SMALL_FONT_ID,
        renderer.getScreenWidth() - metrics.statusBarHorizontalMargin - orientedMarginRight - progressTextWidth, textY,
        progressStr);
  }

  // Draw Progress Bar
  if (SETTINGS.statusBarProgressBar != CrossPointSettings::STATUS_BAR_PROGRESS_BAR::HIDE_PROGRESS) {
    const int progressBarThicknessPx = (SETTINGS.statusBarProgressBarThickness + 1) * 2;
    size_t progress;
    if (SETTINGS.statusBarProgressBar == CrossPointSettings::STATUS_BAR_PROGRESS_BAR::BOOK_PROGRESS) {
      progress = static_cast<size_t>(bookProgress);
    } else {
      // Chapter progress
      progress = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) * 100 : 0;
    }
    if (BoardConfig::isEegoA4() && fillMargin) {
      // EEGO A4: a slim line hugging the bottom bezel instead of a slab filling
      // the bottom inset. Its top row sits edgeGap px above the panel edge and
      // it fills down to the edge, so no gap shows under it at any viewing
      // angle. Both ends stop where the rounded corners start to cut in.
      constexpr int edgeGap = 7;
      const int barY = renderer.getScreenHeight() - edgeGap - progressBarThicknessPx - paddingBottom;
      const int radius = BoardConfig::ACTIVE.cornerRadius;
      const int d = std::max(0, radius - edgeGap);
      const int intrusion =
          radius > 0 ? static_cast<int>(std::ceil(radius - std::sqrt(static_cast<float>(radius * radius - d * d)))) : 0;
      const int barLeft = std::max(orientedMarginLeft, intrusion + 1);
      const int barRight = renderer.getScreenWidth() - std::max(orientedMarginRight, intrusion + 1);
      const int barWidth = std::max(0, barRight - barLeft) * static_cast<int>(std::min<size_t>(progress, 100)) / 100;
      renderer.fillRect(barLeft, barY, barWidth, progressBarThicknessPx + edgeGap, true);
    } else {
      const int barMarginLeft = fillMargin ? 0 : orientedMarginLeft;
      const int barMarginRight = fillMargin ? 0 : orientedMarginRight;
      const int progressBarMaxWidth = renderer.getScreenWidth() - barMarginLeft - barMarginRight;
      const int progressBarY = renderer.getScreenHeight() - orientedMarginBottom - progressBarThicknessPx -
                               paddingBottom + (fillMargin ? 1 : 0);
      const int barWidth = progressBarMaxWidth * progress / 100;
      const int barHeight = progressBarThicknessPx + (fillMargin ? orientedMarginBottom - 1 : 0);
      renderer.fillRect(barMarginLeft, progressBarY, barWidth, barHeight, true);
    }
  }

  // The progress bar above survives the hide gesture: it reads as page furniture rather than
  // chrome, and it is what keeps a sense of position once the band is gone. It still honours
  // Customise Status Bar > Progress Bar, so it draws nothing when that is set to Hide.
  if (hidden) return;

  // Left-cluster indicators: bookmark tab and/or quote (highlight) glyph. Both can show
  // when a page holds a point bookmark AND a quote.
  static constexpr int bmIconW = 9;
  static constexpr int bmIconH = 14;
  static constexpr int bmIconGap = 4;
  static constexpr int bmNotchDepth = 5;
  static constexpr int quoteIconW = 9;
  // The side clusters sit in the bottom corners: clear the panel's rounded corners too.
  const int corner = BoardConfig::ACTIVE.cornerRadius;
  int leftClusterX = metrics.statusBarHorizontalMargin + std::max(orientedMarginLeft, corner) + 1;
  // A way back from a followed link leads the left cluster: "« Back", full ink (it is an action,
  // not page furniture), then the indicators and battery after it.
  int backWidth = 0;
  if (backLabel && *backLabel) {
    renderer.drawText(SMALL_FONT_ID, leftClusterX, textY, backLabel);
    backWidth = renderer.getTextWidth(SMALL_FONT_ID, backLabel) + kBackLabelGap;
    leftClusterX += backWidth;
  }
  const int bmPart = isPageBookmarked ? (bmIconW + bmIconGap) : 0;
  const int quotePart = isPageQuoted ? (quoteIconW + bmIconGap) : 0;
  // A saved translation of the page: a disc for the whole page, a half disc for part of it, a ring
  // for an incomplete one. Shapes, not text: two letters blur at this size.
  static constexpr int xlatRadius = 6;
  const int xlatPart = translatedMark != 0 ? (2 * xlatRadius + 1 + bmIconGap) : 0;
  const int bmTotalWidth = bmPart + quotePart + xlatPart;  // reserved width for battery/title layout
  // Every indicator is centred on the battery icon's middle (drawBatteryLeft draws it 6 px down).
  const int iconCy = textY + 6 + metrics.batteryHeight / 2;

  if (isPageBookmarked) {
    const int bmX = leftClusterX;
    const int bmY = iconCy - bmIconH / 2;
    if (isReturnMark) {
      // Auto "return here" mark: hollow tab so it reads differently from a normal (solid)
      // bookmark at a glance. Outline the tab, then carve the V-notch — white out the
      // straight bottom edge and draw the two diagonals up to the centre point.
      renderer.drawRect(bmX, bmY, bmIconW, bmIconH, true);
      const int bottomY = bmY + bmIconH - 1;
      renderer.drawLine(bmX, bottomY, bmX + bmIconW - 1, bottomY, false);
      renderer.drawLine(bmX, bottomY, bmX + bmIconW / 2, bottomY - bmNotchDepth, true);
      renderer.drawLine(bmX + bmIconW - 1, bottomY, bmX + bmIconW / 2, bottomY - bmNotchDepth, true);
    } else {
      renderer.fillRect(bmX, bmY, bmIconW, bmIconH, true);
      const int xNotch[3] = {bmX, bmX + bmIconW, bmX + bmIconW / 2};
      const int yNotch[3] = {bmY + bmIconH, bmY + bmIconH, bmY + bmIconH - bmNotchDepth};
      renderer.fillPolygon(xNotch, yNotch, 3, false);
    }
  }

  if (isPageQuoted) {
    // Two short "66"-style quote ticks, drawn after the bookmark tab when present.
    const int qX = leftClusterX + bmPart;
    static constexpr int tickW = 3, tickH = 6, tickGap = 3, tailDrop = 3;
    const int qY = iconCy - (tickH + tailDrop) / 2;
    renderer.fillRect(qX, qY, tickW, tickH, true);
    renderer.fillRect(qX + tickW + tickGap, qY, tickW, tickH, true);
    renderer.drawLine(qX + tickW - 1, qY + tickH, qX, qY + tickH + tailDrop, true);
    renderer.drawLine(qX + tickW + tickGap + tickW - 1, qY + tickH, qX + tickW + tickGap, qY + tickH + tailDrop, true);
  }

  if (translatedMark != 0) {
    const int cx = leftClusterX + bmPart + quotePart + xlatRadius;
    const int cy = iconCy;
    constexpr int ring = 2;
    const int inner = xlatRadius - ring;
    // Half-width of a disc's row dy rows from its centre.
    const auto halfWidth = [](const int r, const int dy) {
      const float rr = static_cast<float>(r) + 0.5f;
      const float w2 = rr * rr - static_cast<float>(dy * dy);
      return w2 > 0 ? static_cast<int>(std::sqrt(w2)) : -1;
    };
    for (int dy = -xlatRadius; dy <= xlatRadius; dy++) {
      const int outerW = halfWidth(xlatRadius, dy);
      if (outerW < 0) continue;
      renderer.drawLine(cx - outerW, cy + dy, cx + outerW, cy + dy, true);
      if (translatedMark == 2) continue;  // whole page: solid
      const int innerW = std::abs(dy) <= inner ? halfWidth(inner, dy) : -1;
      if (innerW < 0) continue;
      // Part of the page keeps its left half filled; incomplete is an empty ring.
      const int whiteFrom = translatedMark == 1 ? cx + 1 : cx - innerW;
      if (whiteFrom <= cx + innerW) renderer.drawLine(whiteFrom, cy + dy, cx + innerW, cy + dy, false);
    }
  }

  // Draw Battery
  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage == CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_NEVER;
  if (SETTINGS.statusBarBattery) {
    GUI.drawBatteryLeft(renderer, Rect{leftClusterX + bmTotalWidth, textY, metrics.batteryWidth, metrics.batteryHeight},
                        showBatteryPercentage);
  }

  // Draw Date, frontlight state and Clock. Layout: [date] [light] [clock] [progress%]
  char dateBuf[12] = {};
  int dateTextWidth = 0;
  char timeBuf[9] = {};
  int clockTextWidth = 0;

  if (halClock.isAvailable()) {
    if (SETTINGS.statusBarDate) {
      if (halClock.formatDate(dateBuf, sizeof(dateBuf), SETTINGS.dateFormat)) {
        dateTextWidth = renderer.getTextWidth(SMALL_FONT_ID, dateBuf);
      }
    }
    if (SETTINGS.statusBarClock) {
      if (halClock.formatTime(timeBuf, sizeof(timeBuf), SETTINGS.clockFormat == 1)) {
        clockTextWidth = renderer.getTextWidth(SMALL_FONT_ID, timeBuf);
      }
    }
  }

  // The frontlight indicator sits immediately left of the clock, and takes the
  // clock's slot when the clock is hidden or has no time yet (on every board but
  // X3 the clock needs an NTP sync in this power cycle). It reserves width only
  // while the light is lit, so the cluster closes up when it goes out; boards
  // without a frontlight never reserve any, leaving their layout unchanged.
#if FREEINK_CAP_FRONTLIGHT
  const int lightIconWidth = (Frontlight.present() && Frontlight.isOn()) ? frontlightIconSize : 0;
#else
  constexpr int lightIconWidth = 0;
#endif

  constexpr int clusterGap = 6;
  const int clusterParts = (dateTextWidth > 0 ? 1 : 0) + (lightIconWidth > 0 ? 1 : 0) + (clockTextWidth > 0 ? 1 : 0);
  const int totalDateClockWidth =
      dateTextWidth + lightIconWidth + clockTextWidth + (clusterParts > 1 ? clusterGap * (clusterParts - 1) : 0);

  if (totalDateClockWidth > 0) {
    const int rightEdge = renderer.getScreenWidth() - metrics.statusBarHorizontalMargin -
                          std::max(orientedMarginRight, corner) - progressTextWidth - (progressTextWidth > 0 ? 10 : 0);
    int x = rightEdge - totalDateClockWidth;
    if (dateTextWidth > 0) {
      renderer.drawText(SMALL_FONT_ID, x, textY, dateBuf);
      x += dateTextWidth + clusterGap;
    }
#if FREEINK_CAP_FRONTLIGHT
    if (lightIconWidth > 0) {
      // Centred on the band drawBatteryLeft() uses (it drops its icon 6px below
      // the text origin), so the light and the battery share a centre line.
      drawFrontlightIcon(renderer, x, textY + 6 + metrics.batteryHeight / 2);
      x += lightIconWidth + clusterGap;
    }
#endif
    if (clockTextWidth > 0) {
      renderer.drawText(SMALL_FONT_ID, x, textY, timeBuf);
    }
  }

  // Draw Title
  if (!title.empty()) {
    textY -= textYOffset;
    // Centered chapter title text
    // Page width minus existing content with 30px padding on each side
    const int rendererableScreenWidth =
        renderer.getScreenWidth() - (metrics.statusBarHorizontalMargin * 2) - orientedMarginLeft - orientedMarginRight;

    const int batterySize = SETTINGS.statusBarBattery ? (showBatteryPercentage ? 50 : 20) : 0;
    const int titleMarginLeft = backWidth + bmTotalWidth + batterySize + 30;
    const int clockReserve = totalDateClockWidth > 0 ? (totalDateClockWidth + 10) : 0;
    const int titleMarginRight = progressTextWidth + clockReserve + 30;

    // Attempt to center title on the screen, but if title is too wide then later we will center it within the
    // available space.
    int titleMarginLeftAdjusted = std::max(titleMarginLeft, titleMarginRight);
    int availableTitleSpace = rendererableScreenWidth - 2 * titleMarginLeftAdjusted;

    int titleWidth;
    titleWidth = renderer.getTextWidth(SMALL_FONT_ID, title.c_str());
    if (titleWidth > availableTitleSpace) {
      // Not enough space to center on the screen, center it within the remaining space instead
      availableTitleSpace = rendererableScreenWidth - titleMarginLeft - titleMarginRight;
      titleMarginLeftAdjusted = titleMarginLeft;
    }
    if (titleWidth > availableTitleSpace) {
      title = renderer.truncatedText(SMALL_FONT_ID, title.c_str(), availableTitleSpace);
      titleWidth = renderer.getTextWidth(SMALL_FONT_ID, title.c_str());
    }

    const int titleX = titleMarginLeftAdjusted + metrics.statusBarHorizontalMargin + orientedMarginLeft +
                       (availableTitleSpace - titleWidth) / 2;
    renderer.drawText(SMALL_FONT_ID, titleX, textY, title.c_str());

    // Dim the title/chapter to a grey stipple so it recedes from the body text
    // instead of competing with it. Surrounding pixels are white (title is
    // centered within reserved margins), so the checkerboard only thins the
    // glyphs. Night mode keeps it solid: thinned white-on-black reads as a grey smudge.
    if (!renderer.isInverted()) {
      renderer.dimRegionCheckerboard(titleX, textY, titleWidth, renderer.getLineHeight(SMALL_FONT_ID));
    }
  }
}

void BaseTheme::drawHelpText(const GfxRenderer& renderer, Rect rect, const char* label) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  auto truncatedLabel =
      renderer.truncatedText(SMALL_FONT_ID, label, rect.width - metrics.contentSidePadding * 2, EpdFontFamily::REGULAR);
  renderer.drawCenteredText(SMALL_FONT_ID, rect.y, truncatedLabel.c_str());
}

void BaseTheme::drawTextField(const GfxRenderer& renderer, Rect rect, const int textWidth, bool cursorMode,
                              int contentStartX, int contentWidth) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineY = rect.y + rect.height + lineHeight + metrics.verticalSpacing;
  const int thickness = cursorMode ? metrics.textFieldCursorThickness : metrics.textFieldNormalThickness;
  if (contentWidth > 0) {
    renderer.drawLine(rect.x + contentStartX, lineY,
                      rect.x + contentStartX + contentWidth + metrics.textFieldLineEndOffset, lineY, thickness, true);
  } else {
    const int lineW = textWidth + metrics.textFieldHorizontalPadding * 2;
    const int lineStart = rect.x + (rect.width - lineW) / 2;
    renderer.drawLine(lineStart, lineY, lineStart + lineW + metrics.textFieldLineEndOffset, lineY, thickness, true);
  }
}

void BaseTheme::drawOptionPopup(const GfxRenderer& renderer, const char* title, const std::vector<std::string>& options,
                                int selectedIndex) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  const int optionFontId = metrics.optionPopupUseSmallFont ? UI_10_FONT_ID : UI_12_FONT_ID;
  const EpdFontFamily::Style optionStyle =
      metrics.optionPopupOptionFontBold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;

  const int itemSpacing = metrics.optionPopupItemSpacing;
  const int innerPadding = metrics.optionPopupInnerPadding;
  const int selectionHPadding = metrics.optionPopupSelectionHPadding;
  const int selectionVPadding = metrics.optionPopupSelectionVPadding;

  const int optionLineHeight = renderer.getLineHeight(optionFontId);
  const int titleLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int rowHeight = optionLineHeight + selectionVPadding * 2;

  int maxTextWidth = renderer.getTextWidth(UI_12_FONT_ID, title, EpdFontFamily::BOLD);
  for (const auto& opt : options) {
    int w = renderer.getTextWidth(optionFontId, opt.c_str(), optionStyle);
    if (w > maxTextWidth) maxTextWidth = w;
  }

  const int optionCount = static_cast<int>(options.size());
  const int listHeight = rowHeight * optionCount + itemSpacing * (optionCount - 1);
  const int dialogW = std::min((maxTextWidth + innerPadding * 2 + selectionHPadding * 2) * 12 / 10,
                               pageWidth - metrics.optionPopupDialogSideMargin * 2);
  const int contentHeight = titleLineHeight + metrics.optionPopupTitleGap + listHeight;
  const int dialogH = contentHeight + innerPadding * 2;
  const int dialogX = (pageWidth - dialogW) / 2;
  const int dialogY = (pageHeight - dialogH) / 2;

  const int frameThickness = metrics.popupFrameThickness;
  const int frameRadius = metrics.popupCornerRadius;

  if (frameRadius > 0) {
    renderer.fillRoundedRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                             dialogH + frameThickness * 2, frameRadius + frameThickness, Color::White);
    renderer.fillRoundedRect(dialogX, dialogY, dialogW, dialogH, frameRadius, Color::Black);
    renderer.fillRoundedRect(dialogX + frameThickness, dialogY + frameThickness, dialogW - frameThickness * 2,
                             dialogH - frameThickness * 2,
                             frameRadius - frameThickness > 0 ? frameRadius - frameThickness : 0, Color::White);
  } else {
    renderer.fillRect(dialogX - frameThickness, dialogY - frameThickness, dialogW + frameThickness * 2,
                      dialogH + frameThickness * 2, true);
    renderer.fillRect(dialogX, dialogY, dialogW, dialogH, false);
  }

  int y = dialogY + innerPadding;

  renderer.drawCenteredText(UI_12_FONT_ID, y, title, true, EpdFontFamily::BOLD);
  y += titleLineHeight;

  if (metrics.optionPopupTitleSeparator) {
    const int sepY = y + metrics.optionPopupTitleGap / 2;
    renderer.drawLine(dialogX + innerPadding, sepY, dialogX + dialogW - innerPadding, sepY, true);
  }

  y += metrics.optionPopupTitleGap;

  const int itemRectX = dialogX + innerPadding;
  const int itemRectW = dialogW - innerPadding * 2;
  const int selectionRadius = metrics.optionPopupSelectionRadius;

  for (int i = 0; i < optionCount; i++) {
    const int itemY = y + i * (rowHeight + itemSpacing);
    const bool selected = (i == selectedIndex);
    const char* labelText = options[i].c_str();

    if (metrics.optionPopupDrawAllRows || selected) {
      Color rowColor;
      if (selected) {
        rowColor = metrics.optionPopupSelectionLight ? Color::LightGray : Color::Black;
      } else {
        rowColor = Color::White;
      }
      if (selectionRadius > 0) {
        renderer.fillRoundedRect(itemRectX, itemY, itemRectW, rowHeight, selectionRadius, rowColor);
      } else {
        renderer.fillRect(itemRectX, itemY, itemRectW, rowHeight, rowColor == Color::Black);
      }
    }

    const int textW = renderer.getTextWidth(optionFontId, labelText, optionStyle);
    const int textY = itemY + (rowHeight - optionLineHeight) / 2;
    const int textX = itemRectX + (itemRectW - textW) / 2;
    // Unselected items: text is dark (invert=true means draw on white bg).
    // Selected on dark bg: text must be white (invert=false).
    // Selected on light bg: text stays dark (invert=true).
    const bool invertText = selected ? metrics.optionPopupSelectionLight : true;
    renderer.drawText(optionFontId, textX, textY, labelText, invertText, optionStyle);
  }
}
