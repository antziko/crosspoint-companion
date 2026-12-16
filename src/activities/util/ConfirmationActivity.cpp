#include "ConfirmationActivity.h"

#include <I18n.h>

#include <algorithm>

#include "HalDisplay.h"
#include "components/UITheme.h"

ConfirmationActivity::ConfirmationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                           const std::string& heading, const std::string& body,
                                           const std::string& cancelLabel, const std::string& confirmLabel,
                                           const bool requireChoice)
    : Activity("Confirmation", renderer, mappedInput),
      heading(heading),
      body(body),
      cancelLabel(cancelLabel),
      confirmLabel(confirmLabel),
      requireChoice(requireChoice) {}

void ConfirmationActivity::onEnter() {
  Activity::onEnter();

  lineHeight = renderer.getLineHeight(fontId);
  // Wrapped and centred across the area the button hints leave free, which is a side column
  // in landscape.
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int maxWidth = safe.width - (margin * 2);

  // Touch boards hide the physical button-hint strip (BaseTheme::drawButtonHints
  // returns early there), so the prompt draws its own Cancel / Confirm pair. On the
  // X4 Pro, which wires no front buttons at all, that pair is the only way to answer.
  touchBar.layout(renderer, mappedInput.hasTouch(), fontId, 2);
  const int touchBarHeight = touchBar.reservedHeight();

  // Wrap heading + body to full text (no 1-line ellipsis). Line budget = screen
  // height minus top/bottom margins, the heading/body gap, and whichever bottom
  // strip is in use — so the wrapped block can't ride under the Cancel/Confirm
  // hints or the on-screen buttons.
  const int available = safe.height - (margin * 2) - touchBarHeight - spacing;
  const int maxLines = std::max(1, available / lineHeight);

  if (!heading.empty()) {
    headingLines = renderer.wrappedText(fontId, heading.c_str(), maxWidth, maxLines, EpdFontFamily::BOLD);
  }
  if (!body.empty()) {
    // Body shares the budget with whatever the heading already consumed.
    const int bodyBudget = std::max(1, maxLines - static_cast<int>(headingLines.size()));
    bodyLines = renderer.wrappedText(fontId, body.c_str(), maxWidth, bodyBudget, EpdFontFamily::REGULAR);
  }

  int totalHeight = static_cast<int>(headingLines.size() + bodyLines.size()) * lineHeight;
  if (!headingLines.empty() && !bodyLines.empty()) totalHeight += spacing;

  // Centre in the band above the on-screen buttons, so the text block cannot slide under
  // them. Without them (button boards) this is the plain screen centre, as before.
  const int layoutHeight = renderer.getScreenHeight() - (touchBar.active() ? touchBarHeight + spacing : 0);
  startY = std::max(margin, (layoutHeight - totalHeight) / 2);

  requestUpdate(true);
}

void ConfirmationActivity::finishWith(const bool cancelled) {
  ActivityResult res;
  res.isCancelled = cancelled;
  setResult(std::move(res));
  finish();
}

void ConfirmationActivity::render(RenderLock&& lock) {
  renderer.clearScreen();

  const Rect area = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  int currentY = startY;

  // Draw heading (wrapped, centered)
  for (const auto& line : headingLines) {
    UITheme::drawCenteredText(renderer, area, fontId, currentY, line.c_str(), true, EpdFontFamily::BOLD);
    currentY += lineHeight;
  }

  // Gap between heading and body
  if (!headingLines.empty() && !bodyLines.empty()) currentY += spacing;

  // Draw body (wrapped, centered)
  for (const auto& line : bodyLines) {
    UITheme::drawCenteredText(renderer, area, fontId, currentY, line.c_str(), true, EpdFontFamily::REGULAR);
    currentY += lineHeight;
  }

  // Draw UI Elements (label overrides fall back to Cancel / Confirm)
  const char* cancel = cancelLabel.empty() ? I18N.get(StrId::STR_CANCEL) : cancelLabel.c_str();
  const char* confirm = confirmLabel.empty() ? I18N.get(StrId::STR_CONFIRM) : confirmLabel.c_str();
  if (touchBar.active()) {
    const char* buttonLabels[] = {cancel, confirm};
    touchBar.draw(renderer, fontId, buttonLabels);
  }
  const auto labels = mappedInput.mapLabels("", "", cancel, confirm);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer(HalDisplay::RefreshMode::FAST_REFRESH);
}

void ConfirmationActivity::loop() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    finishWith(false);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    finishWith(true);
    return;
  }

  // Back — the front button, or the left-edge back gesture on touch boards — answers
  // no. Without it a board with no Left button has no way out of the prompt at all.
  if (!requireChoice && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finishWith(true);
    return;
  }

  if (touchBar.active()) {
    const int hit = touchBar.poll(renderer, mappedInput);
    if (hit == 1) {
      finishWith(false);
    } else if (hit == 0) {
      finishWith(true);
    }
  }
}
