#include "ScreenCalibrationActivity.h"

#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
// Controls stay clear of the largest border the edges can reach.
constexpr int SAFE_INSET = screencal::MAX_EDGE + 16;
constexpr int ROW_GAP = 8;
constexpr int SECTION_GAP = 12;
constexpr int PADDING = 12;
constexpr int VALUE_WIDTH = 44;
constexpr int BUTTON_GAP = 12;
constexpr int RADIUS = 4;
constexpr StrId CONTROL_LABELS[] = {StrId::STR_TOP, StrId::STR_ALIGN_RIGHT, StrId::STR_BOTTOM, StrId::STR_ALIGN_LEFT,
                                    StrId::STR_CALIBRATION_CORNERS, StrId::STR_CALIBRATION_BOTTOM_CORNERS};
constexpr StrId ACTION_LABELS[] = {StrId::STR_CALIBRATION_RESET, StrId::STR_CALIBRATION_SAVE, StrId::STR_CANCEL};

bool contains(const Rect& r, const int x, const int y) {
  return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

// Selected rows get a light fill and a heavier outline; a row being edited is heavier still.
void drawFrame(const GfxRenderer& renderer, const Rect& r, const bool selected, const bool editing) {
  if (selected) renderer.fillRoundedRect(r.x, r.y, r.width, r.height, RADIUS, Color::LightGray);
  renderer.drawRoundedRect(r.x, r.y, r.width, r.height, editing ? 3 : (selected ? 2 : 1), RADIUS, true);
}

// Drawn with bars rather than "-"/"+" glyphs so both marks share a centre.
void drawStep(const GfxRenderer& renderer, const Rect& r, const bool plus, const bool active) {
  renderer.fillRoundedRect(r.x, r.y, r.width, r.height, RADIUS, active ? Color::Black : Color::White);
  if (!active) renderer.drawRoundedRect(r.x, r.y, r.width, r.height, 1, RADIUS, true);
  const int mark = std::max(12, r.width / 3);
  const int cx = r.x + r.width / 2;
  const int cy = r.y + r.height / 2;
  renderer.fillRect(cx - mark / 2, cy - 1, mark, 2, !active);
  if (plus) renderer.fillRect(cx - 1, cy - mark / 2, 2, mark, !active);
}
}  // namespace

void ScreenCalibrationActivity::onEnter() {
  Activity::onEnter();
  draft = screencal::current();
  // The values are in the panel's portrait frame, so the edges are named for portrait.
  previousOrientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  requestUpdate();
}

void ScreenCalibrationActivity::onExit() {
  renderer.setOrientation(previousOrientation);  // the caller holds RenderLock
  Activity::onExit();
}

uint8_t& ScreenCalibrationActivity::field(const int row) {
  switch (row) {
    case 0:
      return draft.top;
    case 1:
      return draft.right;
    case 2:
      return draft.bottom;
    case 3:
      return draft.left;
    case 4:
      return draft.corner;
    default:
      return draft.bottomCorner;
  }
}

void ScreenCalibrationActivity::step(const int row, const int delta) {
  uint8_t& value = field(row);
  const int maximum = row >= ROW_TOP_CORNERS ? screencal::MAX_CORNER : screencal::MAX_EDGE;
  value = static_cast<uint8_t>(std::clamp(static_cast<int>(value) + delta, 0, maximum));
  saveFailed = false;
}

void ScreenCalibrationActivity::activate() {
  if (selected < CONTROL_COUNT) {
    editing = !editing;
  } else if (selected == ROW_RESET) {
    draft = screencal::boardDefaults();
    saveFailed = false;
  } else if (selected == ROW_SAVE) {
    if (draft == screencal::current() || screencal::save(draft)) {
      screencal::apply(draft);
      finish();
      return;
    }
    saveFailed = true;
  } else {
    finish();  // the draft is discarded
    return;
  }
  requestUpdate();
}

void ScreenCalibrationActivity::navigate(const int delta) {
  if (editing && selected < CONTROL_COUNT) {
    step(selected, delta);
  } else {
    selected = (selected + delta + ROW_COUNT) % ROW_COUNT;
  }
  requestUpdate();
}

bool ScreenCalibrationActivity::handleTap(const int x, const int y) {
  if (!rectsReady) return false;
  for (int row = 0; row < CONTROL_COUNT; ++row) {
    if (contains(minusRects[row], x, y) || contains(plusRects[row], x, y)) {
      selected = row;
      editing = true;
      step(row, contains(plusRects[row], x, y) ? 1 : -1);
      requestUpdate();
      return true;
    }
  }
  for (int row = 0; row < ROW_COUNT; ++row) {
    if (!contains(rowRects[row], x, y)) continue;
    selected = row;
    editing = false;
    activate();
    return true;
  }
  return false;
}

void ScreenCalibrationActivity::loop() {
  RenderLock lock(*this);  // the draft and the touch targets are shared with the render task
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    if (editing) {
      editing = false;
      requestUpdate();
    } else {
      finish();
    }
    return;
  }
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && handleTap(tx, ty)) return;
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    // The screen underneath must not see this click's release.
    mappedInput.suppressNextRelease(MappedInputManager::Button::Confirm);
    activate();
    return;
  }
  navigator.onNextRelease([this] { navigate(1); });
  navigator.onPreviousRelease([this] { navigate(-1); });
  navigator.onNextContinuous([this] { navigate(1); });
  navigator.onPreviousContinuous([this] { navigate(-1); });
}

// Edge rows: the border at the draft edges, the selected edge drawn heavy. Corners: the border
// rounded at the draft radius, with a clock and a battery reading set inside each corner the way
// the header and status bar place them.
void ScreenCalibrationActivity::drawPreview() const {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const int left = draft.left;
  const int top = draft.top;
  const int right = w - draft.right - 1;
  const int bottom = h - draft.bottom - 1;
  if (selected >= ROW_TOP_CORNERS && selected < CONTROL_COUNT) {
    // The outline and label placement the firmware uses: top corners at the corner radius,
    // bottom corners at the board's bottom radius, labels cleared by BaseTheme's corner rule.
    const int maxR = std::min(right - left + 1, bottom - top + 1) / 2;
    const int rT = std::min<int>(draft.corner, maxR);
    const int rB = std::min<int>(draft.bottomCorner, maxR);
    renderer.fillRect(left + rT, top, right - left + 1 - 2 * rT, 1);
    renderer.fillRect(left + rB, bottom, right - left + 1 - 2 * rB, 1);
    renderer.fillRect(left, top + rT, 1, bottom - top + 1 - rT - rB);
    renderer.fillRect(right, top + rT, 1, bottom - top + 1 - rT - rB);
    if (rT > 0) {
      renderer.drawArc(rT, left + rT, top + rT, -1, -1, 1, true);
      renderer.drawArc(rT, right - rT, top + rT, 1, -1, 1, true);
    }
    if (rB > 0) {
      renderer.drawArc(rB, left + rB, bottom - rB, -1, 1, 1, true);
      renderer.drawArc(rB, right - rB, bottom - rB, 1, 1, 1, true);
    }
    constexpr int kCornerGap = 6;  // BaseTheme::drawCompactHeader's gap
    const int textH = renderer.getLineHeight(SMALL_FONT_ID);
    // The sample clock uses the chosen Time Separator, as the real one does.
    static constexpr const char* kSampleClock[] = {"12:34", "12\xE2\x80\x89:\xE2\x80\x8934", "12 : 34"};
    const char* clock = kSampleClock[SETTINGS.clockSeparator < 3 ? SETTINGS.clockSeparator : 0];
    const char* battery = "75%";
    const int batteryW = renderer.getTextWidth(SMALL_FONT_ID, battery);
    const int topY = top + 2;
    const int bottomY = bottom - textH - 1;
    const int topIn = BaseTheme::cornerIntrusion(rT, topY - top) + kCornerGap;
    const int bottomIn = BaseTheme::cornerIntrusion(rB, bottom + 1 - (bottomY + textH)) + kCornerGap;
    renderer.drawText(SMALL_FONT_ID, left + topIn, topY, clock);
    renderer.drawText(SMALL_FONT_ID, right + 1 - topIn - batteryW, topY, battery);
    renderer.drawText(SMALL_FONT_ID, left + bottomIn, bottomY, clock);
    renderer.drawText(SMALL_FONT_ID, right + 1 - bottomIn - batteryW, bottomY, battery);
    return;
  }
  renderer.drawRect(left, top, right - left + 1, bottom - top + 1);
  switch (selected) {
    case 0:
      renderer.fillRect(left, top, right - left + 1, 3);
      break;
    case 1:
      renderer.fillRect(right - 2, top, 3, bottom - top + 1);
      break;
    case 2:
      renderer.fillRect(left, bottom - 2, right - left + 1, 3);
      break;
    case 3:
      renderer.fillRect(left, top, 3, bottom - top + 1);
      break;
    default:
      break;
  }
}

void ScreenCalibrationActivity::render(RenderLock&&) {
  renderer.clearScreen();
  drawPreview();

  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const int lineH = renderer.getLineHeight(UI_10_FONT_ID);
  const int titleH = renderer.getLineHeight(UI_12_FONT_ID);
  const Rect hintSafe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int x = SAFE_INSET;
  const int width = w - 2 * SAFE_INSET;
  const int bottomLimit = std::min(h - SAFE_INSET, hintSafe.y + hintSafe.height - 8);

  int y = SAFE_INSET;
  renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SCREEN_CALIBRATION), true, EpdFontFamily::BOLD);
  y += titleH + 6;
  const char* help = saveFailed                      ? tr(STR_CALIBRATION_SAVE_FAILED)
                     : selected >= ROW_TOP_CORNERS && selected < CONTROL_COUNT ? tr(STR_CALIBRATION_CORNER_HELP)
                                                     : tr(STR_CALIBRATION_HELP);
  const auto lines = renderer.wrappedText(UI_10_FONT_ID, help, width, 3);
  for (const auto& line : lines) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, line.c_str());
    y += lineH;
  }
  y += SECTION_GAP;

  // Five adjustment rows and two action rows share the height that is left.
  const int rowH = std::clamp((bottomLimit - y - 6 * ROW_GAP - SECTION_GAP) / 7, lineH + 8, 72);
  const int stepSize = std::max(lineH, std::min(rowH - 8, 56));

  const uint8_t values[CONTROL_COUNT] = {draft.top,  draft.right,  draft.bottom,
                                         draft.left, draft.corner, draft.bottomCorner};
  for (int row = 0; row < CONTROL_COUNT; ++row) {
    const Rect bounds(x, y, width, rowH);
    const bool isSelected = selected == row;
    const bool isEditing = isSelected && editing;
    drawFrame(renderer, bounds, isSelected, isEditing);
    const int textY = y + (rowH - lineH) / 2;
    const int stepY = y + (rowH - stepSize) / 2;
    const int plusX = bounds.x + bounds.width - PADDING / 2 - stepSize;
    const int valueX = plusX - VALUE_WIDTH;
    const int minusX = valueX - stepSize;
    const auto style = isSelected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    const auto label =
        renderer.truncatedText(UI_10_FONT_ID, I18N.get(CONTROL_LABELS[row]), minusX - x - 2 * PADDING, style);
    renderer.drawText(UI_10_FONT_ID, x + PADDING, textY, label.c_str(), true, style);
    drawStep(renderer, Rect(minusX, stepY, stepSize, stepSize), false, isEditing);
    drawStep(renderer, Rect(plusX, stepY, stepSize, stepSize), true, isEditing);
    char value[8];
    snprintf(value, sizeof(value), "%u", static_cast<unsigned>(values[row]));
    const auto valueStyle = isEditing ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    renderer.drawText(UI_10_FONT_ID,
                      valueX + (VALUE_WIDTH - renderer.getTextWidth(UI_10_FONT_ID, value, valueStyle)) / 2, textY,
                      value, true, valueStyle);
    // Each half of the stepper takes the full row height as its touch target.
    const int valueCenter = valueX + VALUE_WIDTH / 2;
    minusRects[row] = Rect(minusX - PADDING / 2, y, valueCenter - minusX + PADDING / 2, rowH);
    plusRects[row] = Rect(valueCenter, y, bounds.x + bounds.width - valueCenter, rowH);
    rowRects[row] = Rect(x, y, minusRects[row].x - x, rowH);
    y += rowH + ROW_GAP;
  }

  // Reset spans the width; Save and Cancel share the row below it.
  y += SECTION_GAP - ROW_GAP;
  const int half = (width - BUTTON_GAP) / 2;
  rowRects[ROW_RESET] = Rect(x, y, width, rowH);
  rowRects[ROW_SAVE] = Rect(x, y + rowH + ROW_GAP, half, rowH);
  rowRects[ROW_CANCEL] = Rect(x + width - half, y + rowH + ROW_GAP, half, rowH);
  for (int i = 0; i < 3; ++i) {
    const int row = ROW_RESET + i;
    const Rect& r = rowRects[row];
    const bool isSelected = selected == row;
    drawFrame(renderer, r, isSelected, false);
    const auto style = isSelected || row == ROW_SAVE ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    const auto label = renderer.truncatedText(UI_10_FONT_ID, I18N.get(ACTION_LABELS[i]), r.width - PADDING, style);
    renderer.drawText(UI_10_FONT_ID, r.x + (r.width - renderer.getTextWidth(UI_10_FONT_ID, label.c_str(), style)) / 2,
                      r.y + (rowH - lineH) / 2, label.c_str(), true, style);
  }
  rectsReady = true;

  const auto labels =
      mappedInput.mapLabels(editing ? tr(STR_BACK) : tr(STR_CANCEL),
                            editing ? tr(STR_DONE) : (selected < CONTROL_COUNT ? tr(STR_CALIBRATION_ADJUST) : tr(STR_SELECT)),
                            editing ? "-" : tr(STR_DIR_UP), editing ? "+" : tr(STR_DIR_DOWN));
  // The hints sit on the bottom edge: they would hide the outline being fitted there.
  if (selected != 2 && !(selected >= ROW_TOP_CORNERS && selected < CONTROL_COUNT)) {
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  renderer.displayBuffer();
}
