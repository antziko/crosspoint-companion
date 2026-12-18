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
#include "components/GrayCovers.h"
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

void BaseTheme::drawBatteryLeft(const GfxRenderer& renderer, Rect rect, const bool showPercentage, const int fontId,
                                const int iconDrop) const {
  // Left aligned: icon on left, percentage on right (reader mode)
  const uint16_t percentage = powerManager.getBatteryPercentage();
  const int y = rect.y + iconDrop;

  if (showPercentage) {
    const auto percentageText = std::to_string(percentage) + "%";
    renderer.drawText(fontId, rect.x + batteryPercentSpacing + rect.width, rect.y, percentageText.c_str());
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

bool BaseTheme::drawCoverThumbFill(const GfxRenderer& renderer, const Bitmap& bitmap, Rect slot,
                                   const std::string& thumbPath) {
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
  const int drawX = slot.x + (slot.width - visibleW) / 2;
  const int drawY = slot.y + (slot.height - visibleH) / 2;
  renderer.drawBitmap(bitmap, drawX, drawY, visibleW, visibleH, cropX, cropY);
  if (!thumbPath.empty()) GrayCovers::noteBitmap(thumbPath, drawX, drawY, visibleW, visibleH, cropX, cropY);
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
                                  const bool shadedTrack, const bool whiteFill) {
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
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, BORDER, std::min(radius, rect.height / 2),
                             !whiteFill);
    ix += INSET;
    iy += INSET;
    iw -= 2 * INSET;
    ih -= 2 * INSET;
    if (iw <= 0 || ih <= 0) return;
  } else if (!shadedTrack || whiteFill) {
    // A thin pill with no shading still needs an edge to show its length.
    renderer.drawRoundedRect(ix, iy, iw, ih, 1, ih / 2, !whiteFill);
  }
  // The light-gray dither is mostly white: on a black popup it would swallow a white fill.
  if (shadedTrack && !whiteFill) renderer.fillRoundedRect(ix, iy, iw, ih, ih / 2, Color::LightGray);
  const int fw = iw * pct / 100;
  if (fw > 0)
    renderer.fillRoundedRect(ix, iy, fw, ih, std::min(ih / 2, fw / 2), whiteFill ? Color::White : Color::Black);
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
  // Lowered by the board's header offset like the full bar (compactHeaderHeight() includes it).
  const int offset = BoardConfig::ACTIVE.headerOffsetY;
  rect.y += offset;
  rect.height -= offset;
  const int y = rect.y + (rect.height - renderer.getLineHeight(titleFontId)) / 2;
  // The band sits in the panel's rounded top corners: each side clears the curve at the band's
  // top row (the worst one any glyph can reach), and never comes in less than the theme's padding.
  constexpr int kCornerGap = 6;
  const auto corner = cornerClearance(renderer, rect.y, rect.height);
  const int padLeft = std::max<int>(metrics.headerSidePadding, corner.left + kCornerGap - rect.x);
  const int padRight = std::max<int>(metrics.headerSidePadding,
                                     corner.right + kCornerGap - (renderer.getScreenWidth() - rect.x - rect.width));
  const int pad = std::max(padLeft, padRight);  // a centred title is flanked by both

  const bool centered = metrics.headerTitleAlign == 1;
  // A centred title stays on the screen's middle, so it keeps the wider side's clearance on both.
  const int content = centered ? rect.width - pad * 2 : rect.width - padLeft - padRight;
  if (content <= 0) return;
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
      renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - padRight - labelWidth, labelY, label.c_str());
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
  int x = rect.x + padLeft;  // 0 = left
  if (centered) {
    x = std::max(rect.x + pad, rect.x + (rect.width - textWidth) / 2);
  } else if (metrics.headerTitleAlign == 2) {
    x = rect.x + rect.width - padRight - reserved - textWidth;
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
  return std::max(
      {0, screenCornerRadius(renderer, true, true) - left, screenCornerRadius(renderer, true, false) - right});
}

int BaseTheme::screenCornerRadius(const GfxRenderer& renderer, const bool top, const bool left) {
  const int topRadius = BoardConfig::ACTIVE.cornerRadius;
  const int bottomRadius =
      BoardConfig::ACTIVE.bottomCornerRadius != 0 ? BoardConfig::ACTIVE.bottomCornerRadius : topRadius;
  // Which screen edges lie on the panel's physical bottom edge (getOrientedViewableTRBL's
  // rotation): a screen corner touching it is one of the panel's bottom corners.
  bool topIsBottom = false, rightIsBottom = false, bottomIsBottom = false, leftIsBottom = false;
  switch (renderer.getOrientation()) {
    case GfxRenderer::Portrait:
      bottomIsBottom = true;
      break;
    case GfxRenderer::LandscapeClockwise:
      leftIsBottom = true;
      break;
    case GfxRenderer::PortraitInverted:
      topIsBottom = true;
      break;
    case GfxRenderer::LandscapeCounterClockwise:
      rightIsBottom = true;
      break;
  }
  const bool physicalBottom = (top ? topIsBottom : bottomIsBottom) || (left ? leftIsBottom : rightIsBottom);
  return physicalBottom ? bottomRadius : topRadius;
}

int BaseTheme::cornerIntrusion(const int r, const int d) {
  if (r <= 0 || d >= r) return 0;
  const int dy = r - std::max(0, d);
  return static_cast<int>(std::ceil(r - std::sqrt(static_cast<float>(r * r - dy * dy))));
}

BaseTheme::CornerClearance BaseTheme::cornerClearance(const GfxRenderer& renderer, const int y, const int height) {
  const auto intrusion = cornerIntrusion;
  // The radius rounds the viewable area, not the panel (Screen Calibration draws it that way):
  // rows are measured from the viewable edges, and the result counts from the screen edge.
  int insetT = 0, insetR = 0, insetB = 0, insetL = 0;
  renderer.getOrientedViewableTRBL(&insetT, &insetR, &insetB, &insetL);
  // Each corner's worst row is the band's row nearest that corner's edge.
  const int fromTop = y - insetT;
  const int fromBottom = renderer.getScreenHeight() - insetB - (y + std::max(1, height));
  const int left = std::max(intrusion(screenCornerRadius(renderer, true, true), fromTop),
                            intrusion(screenCornerRadius(renderer, false, true), fromBottom));
  const int right = std::max(intrusion(screenCornerRadius(renderer, true, false), fromTop),
                             intrusion(screenCornerRadius(renderer, false, false), fromBottom));
  return {left > 0 ? insetL + left : 0, right > 0 ? insetR + right : 0};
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
  // The status line's seven slots (Customise Top Bar): Left 1-3, Centre, Right 1-3. An icon that
  // has nothing to show (light off, WiFi down) takes no room, so its neighbours close up.
#if FREEINK_CAP_FRONTLIGHT
  const bool lightOn = Frontlight.present() && Frontlight.isOn();
#else
  constexpr bool lightOn = false;
#endif
  const bool wifiUp = WiFi.status() == WL_CONNECTED;
  const auto& slotItems = SETTINGS.headerStatusBar.slots;
  // Fits date + two spaces + the longest time (HalClock::TIME_BUFFER_SIZE).
  char slotText[HeaderStatusBarConfig::SLOT_COUNT][40] = {};
  std::array<int, HeaderStatusBarConfig::SLOT_COUNT> slotWidth{};
  for (unsigned i = 0; i < HeaderStatusBarConfig::SLOT_COUNT; ++i) {
    switch (slotItems[i]) {
      case ReaderStatusBarItem::Battery:
        slotWidth[i] = batteryReserve;
        break;
      case ReaderStatusBarItem::Light:
#if FREEINK_CAP_FRONTLIGHT
        slotWidth[i] = lightOn ? frontlightIconSize : 0;
#endif
        break;
      case ReaderStatusBarItem::Wifi:
        slotWidth[i] = wifiUp ? kWifiBarsWidth : 0;
        break;
      default:
        if (headerSlotText(slotItems[i], slotText[i], sizeof(slotText[i]))) {
          slotWidth[i] = ui.target.measureText(fui::GfxRendererTarget::FONT_SMALL, slotText[i], tokens.smallText).width;
        }
        break;
    }
  }
  constexpr int kSlotGap = wifiBatterySpacing;
  const auto clusterWidth = [&](const unsigned first, const unsigned last) {
    int width = 0;
    for (unsigned i = first; i <= last; ++i) {
      if (slotWidth[i] > 0) width += (width > 0 ? kSlotGap : 0) + slotWidth[i];
    }
    return width;
  };
  const int leftCluster = clusterWidth(HeaderStatusBarConfig::LEFT_FIRST, HeaderStatusBarConfig::LEFT_THIRD);
  const int rightCluster = clusterWidth(HeaderStatusBarConfig::RIGHT_FIRST, HeaderStatusBarConfig::RIGHT_THIRD);

  props.title = title;
  props.rightLabel = subtitle;  // firmware headers right-align the secondary text
  const bool batteryDetached = metrics.headerBatteryDetached;
  // Shared-line headers with the battery on the right: the header component
  // places rightLabel inside the battery reserve, so it sits mid-band next to
  // the icon and shifts with the percent label's width. Draw it manually below
  // instead, pinned at the fixed side inset in the band's lower half — the
  // same corner the detached (Lyra) layout puts it — so the label holds one
  // position across themes and battery states.
  const bool manualRightLabel = subtitle != nullptr && !batteryDetached && rightCluster > 0;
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
    // The side slots share the title's line: keep the title clear of them.
    if (leftCluster > 0) props.leftReserve = static_cast<int16_t>(leftCluster + tokens.spaceMd);
    if (rightCluster > 0) props.rightReserve = static_cast<int16_t>(rightCluster + tokens.spaceMd);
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
  const int16_t batteryH = static_cast<int16_t>(metrics.batteryBarHeight);
  // The status strip runs into the panel's rounded top corners: each side starts at least where
  // the curve leaves the strip's top row.
  constexpr int kCornerGap = 2;
  const auto statusCorner = cornerClearance(renderer, band.y, batteryH);
  const int16_t statusInsetLeft =
      static_cast<int16_t>(std::max<int>(headerStatusInset(), statusCorner.left + kCornerGap - band.x));
  const int16_t statusInsetRight = static_cast<int16_t>(
      std::max<int>(headerStatusInset(), statusCorner.right + kCornerGap - (renderer.getScreenWidth() - band.right())));
  const int16_t batteryGlyphBottom =
      static_cast<int16_t>(band.y + (batteryH + static_cast<int16_t>(metrics.batteryHeight)) / 2);
  const int leftEdge = band.x + statusInsetLeft;
  const int rightEdge = band.right() - statusInsetRight;
  const auto placement = layoutReaderStatusBarItems(leftEdge, rightEdge, slotWidth, kSlotGap);
  for (unsigned i = 0; i < HeaderStatusBarConfig::SLOT_COUNT; ++i) {
    if (slotWidth[i] <= 0) continue;
    // The sides pack from their corners; the centre sits on the band's middle when it fits there.
    const int16_t x =
        static_cast<int16_t>(i == HeaderStatusBarConfig::CENTER
                                 ? std::clamp(band.x + (band.width - slotWidth[i]) / 2, placement.centerLeft,
                                              std::max(placement.centerLeft, placement.centerRight - slotWidth[i]))
                                 : placement.x[i]);
    const int16_t width = static_cast<int16_t>(slotWidth[i]);
    switch (slotItems[i]) {
      case ReaderStatusBarItem::Battery:
        fui::batteryIndicator(ui.frame, fui::Rect{x, band.y, width, batteryH}, battery);
        break;
#if FREEINK_CAP_FRONTLIGHT
      case ReaderStatusBarItem::Light:
        // Centred on the strip batteryIndicator centres the battery glyph in.
        drawFrontlightIcon(renderer, x, band.y + batteryH / 2);
        break;
#endif
      case ReaderStatusBarItem::Wifi:
        // LOCAL(feat): bottom-aligned to the battery glyph so the icons share a baseline.
        drawWifiBars(renderer, x + width, batteryGlyphBottom);
        break;
      default:
        ui.target.text(fui::Rect{x, band.y, width, batteryH}, slotText[i], tokens.smallText);
        break;
    }
  }

  if (manualRightLabel) {
    const fui::Size labelSize = ui.target.measureText(fui::GfxRendererTarget::FONT_SMALL, subtitle, tokens.smallText);
    const int16_t labelH = ui.target.lineHeight(fui::GfxRendererTarget::FONT_SMALL);
    const int16_t labelY = static_cast<int16_t>(band.bottom() - tokens.headerUnderline - tokens.spaceSm - labelH);
    const int labelInset =
        std::max<int>(tokens.headerSidePadding, cornerClearance(renderer, labelY, labelH).right + kCornerGap -
                                                    (renderer.getScreenWidth() - band.right()));
    const fui::Rect labelRect{static_cast<int16_t>(band.right() - labelInset - labelSize.width), labelY,
                              labelSize.width, labelH};
    ui.target.text(labelRect, subtitle, tokens.smallText);
  }
}

void BaseTheme::drawTopBarClockDate(const GfxRenderer& renderer, int y) const {
  char text[40];
  if (!headerSlotText(SETTINGS.headerStatusBar.slots[HeaderStatusBarConfig::CENTER], text, sizeof(text))) return;
  renderer.drawCenteredText(SMALL_FONT_ID, y, text, true);
}

bool BaseTheme::headerSlotText(const ReaderStatusBarItem item, char* buf, const size_t len) {
  if (!readerStatusBarItemNeedsClock(item) || !halClock.isAvailable()) return false;
  char dateBuf[16];
  char timeBuf[HalClock::TIME_BUFFER_SIZE];
  const bool wantDate = item != ReaderStatusBarItem::Clock;
  const bool wantTime = item != ReaderStatusBarItem::Date;
  if (wantDate && !halClock.formatDate(dateBuf, sizeof(dateBuf), SETTINGS.homeTopBarDateFormat)) return false;
  if (wantTime && !halClock.formatTime(timeBuf, sizeof(timeBuf), SETTINGS.clockFormat == 1,
                                       static_cast<HalClock::TimeSeparator>(SETTINGS.clockSeparator)))
    return false;
  if (wantDate && wantTime) {
    snprintf(buf, len, "%s  %s", dateBuf, timeBuf);
  } else {
    snprintf(buf, len, "%s", wantDate ? dateBuf : timeBuf);
  }
  return true;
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
                                    bool& bufferRestored, std::function<bool()> storeCoverBuffer, int) const {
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
          drawCoverThumbFill(renderer, bitmap, Rect{bookX, bookY, bookWidth, bookHeight}, coverBmpPath);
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
    // The rounded popup is a black card with text in white (popupTextInverted false): the
    // progress fills in the text's colour, so it grows white on black (black at night).
    drawProgressTrack(renderer, Rect{barX, barY, barWidth, barHeight}, scaledProgress, true,
                      !metrics.popupTextInverted);
  } else {
    if (metrics.popupProgressDrawOutline) {
      renderer.drawRect(barX, barY, barWidth, barHeight, 1, metrics.popupProgressOutlineInverted);
    }
    if (fillWidth > 0) {
      renderer.fillRect(barX, barY, fillWidth, barHeight, metrics.popupProgressFillInverted);
    }
  }

  // Only the bar changed since the popup's own paint.
  renderer.displayWindowRegion(barX, barY, barWidth, barHeight);
}

namespace {
constexpr int kBackLabelGap = 10;  // px between the status bar's "« Back" and what follows it
}  // namespace

void BaseTheme::drawReaderStatusBar(GfxRenderer& renderer, const ReaderStatusBarPosition position,
                                    const ReaderStatusBarContent& c) const {
  const ReaderStatusBarConfig& config = c.config ? *c.config : UITheme::readerStatusBar(position);
  if (config.hidden) return;
  const bool top = position == ReaderStatusBarPosition::Top;
  // Hidden by the Home-key "Toggle Status Bar" gesture. The progress bar is exempt (see the
  // return below); everything else in the band is skipped, and getStatusBarHeight() hands the
  // band's strip to the page. The callers all clearScreen() before rendering the page, so no
  // stale band ink survives.
  const bool hidden = top ? APP_STATE.topBarHidden : APP_STATE.statusBarHidden;

  const auto& metrics = UITheme::getInstance().getMetrics();
  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  // Extra side room a caller reserves, e.g. the settings preview clearing a column of button hints.
  orientedMarginLeft += c.insetLeft;
  orientedMarginRight += c.insetRight;
  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();
  const int barFont = UITheme::getStatusBarFontId(config);
  const int iconDrop = UITheme::getStatusBarIconDrop(config);
  const int lineHeight = renderer.getLineHeight(barFont);

  const int progressBarThicknessPx = config.progressBar != CrossPointSettings::STATUS_BAR_PROGRESS_BAR::HIDE_PROGRESS
                                         ? (config.progressBarThickness + 1) * 2
                                         : 0;
  const int progressSpace = progressBarThicknessPx > 0 ? progressBarThicknessPx + metrics.progressBarMarginTop : 0;

  // The top bar hangs from the top inset: progress bar on the outer edge, then the text lane.
  // The bottom bar keeps its text lane above the progress bar.
  const int topEdge = orientedMarginTop + c.edgePadding;
  int textY;
  if (top) {
    textY = topEdge + progressSpace + 2;
  } else {
    const bool insetBar = c.fillMargin && BoardConfig::isEegoA4();
    const int statusBarHeight =
        UITheme::getStatusBarHeight(config) - (insetBar ? UITheme::getProgressBarHeight(config) : 0);
    textY = screenHeight - statusBarHeight - orientedMarginBottom - c.edgePadding - 4 +
            UITheme::getStatusBarOffsetY(renderer) - (insetBar ? UITheme::getBottomBarTextLift(renderer) : 0);
  }
  // The readouts may sit in the panel's rounded corners: each side clears the curve over the
  // rows they cover (the text line, and the battery glyph drawn 6 px below the text origin).
  const auto statusCorner =
      cornerClearance(renderer, textY, std::max(lineHeight, iconDrop + static_cast<int>(metrics.batteryHeight)));
  const int statusInsetLeft = std::max(orientedMarginLeft, statusCorner.left + 1);
  const int statusInsetRight = std::max(orientedMarginRight, statusCorner.right + 1);

  const float chapterProgress =
      c.pageCount > 0 ? 100.0f * static_cast<float>(c.currentPage) / static_cast<float>(c.pageCount) : 0.0f;

  // Draw Progress Bar
  if (progressBarThicknessPx > 0) {
    const float percent = config.progressBar == CrossPointSettings::STATUS_BAR_PROGRESS_BAR::BOOK_PROGRESS
                              ? c.bookProgress
                              : chapterProgress;
    const int progress = static_cast<int>(std::clamp(percent, 0.0f, 100.0f));
    if (top) {
      // Edge to edge in the reader, as the bottom bar below; inside the margins otherwise. The
      // EEGO A4's ends stop where its rounded corners cut in, as its bottom line does.
      int barLeft = c.fillMargin ? 0 : orientedMarginLeft;
      int barRight = screenWidth - (c.fillMargin ? 0 : orientedMarginRight);
      if (BoardConfig::isEegoA4()) {
        const auto barCorner = cornerClearance(renderer, topEdge, progressBarThicknessPx);
        barLeft = std::max(barLeft, barCorner.left + 1);
        barRight = std::min(barRight, screenWidth - barCorner.right - 1);
      }
      renderer.fillRect(barLeft, topEdge, std::max(0, barRight - barLeft) * progress / 100, progressBarThicknessPx,
                        true);
    } else if (BoardConfig::isEegoA4() && c.fillMargin) {
      // EEGO A4: a slim line hugging the bottom bezel instead of a slab filling
      // the bottom inset. Its top row sits edgeGap px above the panel edge and
      // it fills down to the edge, so no gap shows under it at any viewing
      // angle. Both ends stop where the rounded corners start to cut in.
      constexpr int edgeGap = 7;  // UITheme::getBottomBarTextLift assumes this
      const int barY = screenHeight - edgeGap - progressBarThicknessPx - c.edgePadding;
      const int radius = BoardConfig::ACTIVE.cornerRadius;
      const int d = std::max(0, radius - edgeGap);
      const int intrusion =
          radius > 0 ? static_cast<int>(std::ceil(radius - std::sqrt(static_cast<float>(radius * radius - d * d)))) : 0;
      const int barLeft = std::max(orientedMarginLeft, intrusion + 1);
      const int barRight = screenWidth - std::max(orientedMarginRight, intrusion + 1);
      const int barWidth = std::max(0, barRight - barLeft) * progress / 100;
      renderer.fillRect(barLeft, barY, barWidth, progressBarThicknessPx + edgeGap, true);
    } else {
      const int barMarginLeft = c.fillMargin ? 0 : orientedMarginLeft;
      const int barMarginRight = c.fillMargin ? 0 : orientedMarginRight;
      const int progressBarMaxWidth = screenWidth - barMarginLeft - barMarginRight;
      const int progressBarY =
          screenHeight - orientedMarginBottom - progressBarThicknessPx - c.edgePadding + (c.fillMargin ? 1 : 0);
      const int barWidth = progressBarMaxWidth * progress / 100;
      const int barHeight = progressBarThicknessPx + (c.fillMargin ? orientedMarginBottom - 1 : 0);
      renderer.fillRect(barMarginLeft, progressBarY, barWidth, barHeight, true);
    }
  }

  // The progress bar above survives the hide gesture: it reads as page furniture rather than
  // chrome, and it is what keeps a sense of position once the band is gone. It still honours
  // the bar's own Progress Bar choice, so it draws nothing when that is set to Hide.
  if (hidden) return;

  int leftClusterX = metrics.statusBarHorizontalMargin + statusInsetLeft + 1;
  const int rightEdge = screenWidth - metrics.statusBarHorizontalMargin - statusInsetRight;
  // Every indicator is centred on the battery icon's middle (drawBatteryLeft draws it iconDrop px down).
  const int iconCy = textY + iconDrop + metrics.batteryHeight / 2;

  // A way back from a followed link leads the bottom bar's left cluster: "« Back", full ink (it is
  // an action, not page furniture), then the slots after it.
  if (!top && c.backLabel && *c.backLabel) {
    renderer.drawText(barFont, leftClusterX, textY, c.backLabel);
    leftClusterX += renderer.getTextWidth(barFont, c.backLabel) + kBackLabelGap;
  }

  // The Page Marks item: bookmark tab, quote glyph and saved-translation disc, in that order.
  // A page can carry a point bookmark AND a quote, so both can show.
  static constexpr int bmIconW = 9;
  static constexpr int bmIconH = 14;
  static constexpr int bmIconGap = 4;
  static constexpr int bmNotchDepth = 5;
  static constexpr int quoteIconW = 9;
  // A saved translation of the page: a disc for the whole page, a half disc for part of it, a ring
  // for an incomplete one. Shapes, not text: two letters blur at this size.
  static constexpr int xlatRadius = 6;
  const int bmPart = c.bookmarked ? (bmIconW + bmIconGap) : 0;
  const int quotePart = c.quoted ? (quoteIconW + bmIconGap) : 0;
  const int xlatPart = c.translatedMark != 0 ? (2 * xlatRadius + 1 + bmIconGap) : 0;
  // Each part carries a trailing gap; the slot layout adds its own between items.
  const int marksWidth = std::max(0, bmPart + quotePart + xlatPart - bmIconGap);
  const auto drawMarks = [&](const int x) {
    if (c.bookmarked) {
      const int bmX = x;
      const int bmY = iconCy - bmIconH / 2;
      if (c.returnMark) {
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

    if (c.quoted) {
      // Two short "66"-style quote ticks, drawn after the bookmark tab when present.
      const int qX = x + bmPart;
      static constexpr int tickW = 3, tickH = 6, tickGap = 3, tailDrop = 3;
      const int qY = iconCy - (tickH + tailDrop) / 2;
      renderer.fillRect(qX, qY, tickW, tickH, true);
      renderer.fillRect(qX + tickW + tickGap, qY, tickW, tickH, true);
      renderer.drawLine(qX + tickW - 1, qY + tickH, qX, qY + tickH + tailDrop, true);
      renderer.drawLine(qX + tickW + tickGap + tickW - 1, qY + tickH, qX + tickW + tickGap, qY + tickH + tailDrop,
                        true);
    }

    if (c.translatedMark != 0) {
      const int cx = x + bmPart + quotePart + xlatRadius;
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
        if (c.translatedMark == 2) continue;  // whole page: solid
        const int innerW = std::abs(dy) <= inner ? halfWidth(inner, dy) : -1;
        if (innerW < 0) continue;
        // Part of the page keeps its left half filled; incomplete is an empty ring.
        const int whiteFrom = c.translatedMark == 1 ? cx + 1 : cx - innerW;
        if (whiteFrom <= cx + innerW) renderer.drawLine(whiteFrom, cy + dy, cx + innerW, cy + dy, false);
      }
    }
  };

  // Slot items.
  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage == CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_NEVER;
#if FREEINK_CAP_FRONTLIGHT
  const bool lightOn = Frontlight.present() && Frontlight.isOn();
#endif
  const auto itemText = [&](const ReaderStatusBarItem item, char* scratch, const size_t len) -> const char* {
    switch (item) {
      case ReaderStatusBarItem::Clock:
        return halClock.isAvailable() &&
                       halClock.formatTime(scratch, len, SETTINGS.clockFormat == 1,
                                           static_cast<HalClock::TimeSeparator>(SETTINGS.clockSeparator))
                   ? scratch
                   : nullptr;
      case ReaderStatusBarItem::Date:
        return halClock.isAvailable() && halClock.formatDate(scratch, len, SETTINGS.dateFormat) ? scratch : nullptr;
      case ReaderStatusBarItem::DateTime: {
        if (!halClock.isAvailable()) return nullptr;
        char dateBuf[16];
        char timeBuf[HalClock::TIME_BUFFER_SIZE];
        if (!halClock.formatDate(dateBuf, sizeof(dateBuf), SETTINGS.dateFormat) ||
            !halClock.formatTime(timeBuf, sizeof(timeBuf), SETTINGS.clockFormat == 1,
                                 static_cast<HalClock::TimeSeparator>(SETTINGS.clockSeparator))) {
          return nullptr;
        }
        snprintf(scratch, len, "%s  %s", dateBuf, timeBuf);
        return scratch;
      }
      case ReaderStatusBarItem::ChapterPageCount:
        if (c.pageCount <= 0) return nullptr;
        // "~" qualifies the total, not the current page: "~4/27" reads as a negative page in the
        // pixel status-bar font.
        if (c.pagePrefix && *c.pagePrefix) {
          snprintf(scratch, len, "%s \xC2\xB7 %d/%s%d", c.pagePrefix, c.currentPage, c.pageCountEstimated ? "~" : "",
                   c.pageCount);
        } else {
          snprintf(scratch, len, "%d/%s%d", c.currentPage, c.pageCountEstimated ? "~" : "", c.pageCount);
        }
        return scratch;
      case ReaderStatusBarItem::BookProgress:
        snprintf(scratch, len, "%.0f%%", c.bookProgress);
        return scratch;
      case ReaderStatusBarItem::ChapterProgress:
        if (c.pageCount <= 0) return nullptr;
        snprintf(scratch, len, "%.0f%%", chapterProgress);
        return scratch;
      case ReaderStatusBarItem::PrintedPage:
        if (!c.printedPage || !*c.printedPage) return nullptr;
        snprintf(scratch, len, tr(STR_PRINTED_PAGE_FMT), c.printedPage);
        return scratch;
      case ReaderStatusBarItem::BookTitle:
        return c.bookTitle && *c.bookTitle ? c.bookTitle : nullptr;
      case ReaderStatusBarItem::ChapterTitle:
        return c.chapterTitle && *c.chapterTitle ? c.chapterTitle : nullptr;
      default:
        return nullptr;
    }
  };
  const auto measureItem = [&](const ReaderStatusBarItem item, const int maxWidth) {
    if (item == ReaderStatusBarItem::Battery) {
      int width = metrics.batteryWidth;
      if (showBatteryPercentage) {
        char percent[8];
        snprintf(percent, sizeof(percent), "%u%%", static_cast<unsigned>(powerManager.getBatteryPercentage()));
        width += batteryPercentSpacing + renderer.getTextWidth(barFont, percent);
      }
      return std::min(width, maxWidth);
    }
    if (item == ReaderStatusBarItem::PageMarks) return marksWidth <= maxWidth ? marksWidth : 0;
    if (item == ReaderStatusBarItem::Light) {
#if FREEINK_CAP_FRONTLIGHT
      return lightOn ? std::min(frontlightIconSize, maxWidth) : 0;
#else
      return 0;
#endif
    }
    char scratch[64];
    const char* value = itemText(item, scratch, sizeof(scratch));
    return value && *value ? std::min(maxWidth, renderer.getTextWidth(barFont, value)) : 0;
  };
  const auto drawItem = [&](const ReaderStatusBarItem item, const int x, const int allowedWidth, const int y) {
    if (allowedWidth <= 0) return;
    if (item == ReaderStatusBarItem::Battery) {
      if (allowedWidth < metrics.batteryWidth) return;
      GUI.drawBatteryLeft(renderer, Rect{x, y, metrics.batteryWidth, metrics.batteryHeight},
                          showBatteryPercentage && allowedWidth > metrics.batteryWidth, barFont, iconDrop);
      return;
    }
    if (item == ReaderStatusBarItem::PageMarks) {
      if (allowedWidth >= marksWidth) drawMarks(x);
      return;
    }
    if (item == ReaderStatusBarItem::Light) {
#if FREEINK_CAP_FRONTLIGHT
      // Centred on the band drawBatteryLeft() uses, so the light and the battery share a centre line.
      if (lightOn) drawFrontlightIcon(renderer, x, y + iconDrop + metrics.batteryHeight / 2);
#endif
      return;
    }
    char scratch[64];
    const char* value = itemText(item, scratch, sizeof(scratch));
    if (!value || !*value) return;
    std::string text(value);
    // The UI fonts carry no ™; spelled out, a product name in a chapter title still reads.
    for (size_t at = text.find("\xE2\x84\xA2"); at != std::string::npos; at = text.find("\xE2\x84\xA2", at)) {
      text.replace(at, 3, "TM");
    }
    if (renderer.getTextWidth(barFont, text.c_str()) > allowedWidth) {
      text = renderer.truncatedText(barFont, text.c_str(), allowedWidth);
    }
    renderer.drawText(barFont, x, y, text.c_str());
    // Words and the time (titles, clock, date) dim to a light stipple in either bar, so they recede
    // from the body text; numbers and icons stay solid. One pixel in four keeps the strokes joined,
    // so the small font stays readable, in night mode too.
    const bool dims = item == ReaderStatusBarItem::BookTitle || item == ReaderStatusBarItem::ChapterTitle ||
                      readerStatusBarItemNeedsClock(item);
    if (dims) renderer.dimRegionSparse(x, y, renderer.getTextWidth(barFont, text.c_str()), lineHeight);
  };

  constexpr int itemGap = 10;
  const int available = std::max(0, rightEdge - leftClusterX);
  std::array<int, ReaderStatusBarConfig::SLOT_COUNT> widths{};
  for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
    if (i != ReaderStatusBarConfig::CENTER) widths[i] = measureItem(config.slots[i], available);
  }
  fitReaderStatusBarSideWidths(widths, available, itemGap);
  const auto placement = layoutReaderStatusBarItems(leftClusterX, rightEdge, widths, itemGap);
  for (unsigned i = 0; i < ReaderStatusBarConfig::SLOT_COUNT; ++i) {
    if (i != ReaderStatusBarConfig::CENTER && widths[i] > 0)
      drawItem(config.slots[i], placement.x[i], widths[i], textY);
  }

  // The centre item sits on the screen's middle when it fits there, else within the gap the side
  // clusters leave. A running automatic page turn names itself here instead.
  const int centerSpace = placement.centerRight - placement.centerLeft;
  if (centerSpace <= 0) return;
  if (!top && c.autoTurnLabel && *c.autoTurnLabel) {
    std::string label = renderer.truncatedText(barFont, c.autoTurnLabel, centerSpace);
    const int width = renderer.getTextWidth(barFont, label.c_str());
    const int x = std::clamp((screenWidth - width) / 2, placement.centerLeft, placement.centerRight - width);
    renderer.drawText(barFont, x, textY - c.textYOffset, label.c_str());
    return;
  }
  if (!top && c.swipeHint >= 0 && c.swipeHint <= 3) {
    // The way to swipe for the next view: a solid triangle pointing that way, about a text line tall.
    const int len = std::min(lineHeight - 4, centerSpace);
    if (len < 6) return;
    const int cx = std::clamp(screenWidth / 2, placement.centerLeft + len / 2, placement.centerRight - len / 2);
    const int cy = iconCy;          // level with the marks and the battery, on the digits' middle
    const int depth = len * 2 / 5;  // tip to base, each side of the centre
    const int half = len / 2;       // half the base
    // Unit direction (dx, dy) and its normal (nx, ny).
    static constexpr int kDx[] = {0, 1, 0, -1};
    static constexpr int kDy[] = {-1, 0, 1, 0};
    const int dx = kDx[c.swipeHint];
    const int dy = kDy[c.swipeHint];
    const int nx = -dy;
    const int ny = dx;
    const int xs[] = {cx + dx * depth, cx - dx * depth + nx * half, cx - dx * depth - nx * half};
    const int ys[] = {cy + dy * depth, cy - dy * depth + ny * half, cy - dy * depth - ny * half};
    renderer.fillPolygon(xs, ys, 3, true);
    return;
  }
  const auto centerItem = config.slots[ReaderStatusBarConfig::CENTER];
  const int width = measureItem(centerItem, centerSpace);
  if (width <= 0) return;
  const int x = std::clamp((screenWidth - width) / 2, placement.centerLeft, placement.centerRight - width);
  drawItem(centerItem, x, width, textY);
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
