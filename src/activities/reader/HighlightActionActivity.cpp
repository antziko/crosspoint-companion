#include "HighlightActionActivity.h"

#include <I18n.h>

#include <algorithm>

#include "HalDisplay.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"

HighlightActionActivity::HighlightActionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                 std::string quoteText)
    : Activity("HighlightAction", renderer, mappedInput), quoteText(std::move(quoteText)) {}

void HighlightActionActivity::onEnter() {
  Activity::onEnter();

  // Back is still held from the launching hold-Back gesture; swallow its release once.
  swallowBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);

  lineHeight = renderer.getLineHeight(fontId);
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int maxWidth = safe.width - (margin * 2);

  // Line budget = the hint-safe area minus top/bottom margins and the heading/body gap,
  // so the wrapped quote cannot ride under the hints in any orientation.
  actionBar_.layout(renderer, mappedInput.hasTouch(), fontId, 2);
  const int available = safe.height - (margin * 2) - actionBar_.reservedHeight() - spacing;
  const int maxLines = std::max(1, available / lineHeight);

  headingLines = renderer.wrappedText(fontId, tr(STR_HIGHLIGHT_EXISTS), maxWidth, maxLines, EpdFontFamily::BOLD);

  if (!quoteText.empty()) {
    const int bodyBudget = std::max(1, maxLines - static_cast<int>(headingLines.size()));
    bodyLines = renderer.wrappedText(fontId, quoteText.c_str(), maxWidth, bodyBudget, EpdFontFamily::REGULAR);
  }

  int totalHeight = static_cast<int>(headingLines.size() + bodyLines.size()) * lineHeight;
  if (!headingLines.empty() && !bodyLines.empty()) totalHeight += spacing;

  startY = safe.y + std::max(margin, (safe.height - totalHeight) / 2);

  requestUpdate(true);
}

void HighlightActionActivity::render(RenderLock&& lock) {
  renderer.clearScreen();

  const Rect area = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  int currentY = startY;
  for (const auto& line : headingLines) {
    UITheme::drawCenteredText(renderer, area, fontId, currentY, line.c_str(), true, EpdFontFamily::BOLD);
    currentY += lineHeight;
  }
  if (!headingLines.empty() && !bodyLines.empty()) currentY += spacing;
  for (const auto& line : bodyLines) {
    UITheme::drawCenteredText(renderer, area, fontId, currentY, line.c_str(), true, EpdFontFamily::REGULAR);
    currentY += lineHeight;
  }

  // Back = Cancel, Left = Delete, Right = Add new highlight.
  const auto labels = mappedInput.mapLabels(I18N.get(StrId::STR_CANCEL), "", I18N.get(StrId::STR_DELETE),
                                            I18N.get(StrId::STR_ADD_HIGHLIGHT));
  if (actionBar_.active()) {
    const char* barLabels[] = {I18N.get(StrId::STR_DELETE), I18N.get(StrId::STR_ADD_HIGHLIGHT)};
    actionBar_.draw(renderer, fontId, barLabels);
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer(HalDisplay::RefreshMode::FAST_REFRESH);
}

void HighlightActionActivity::promptDelete() {
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the choice, highlight kept
          return;
        }
        finishWith(ACTION_DELETE);
      },
      renderer, mappedInput, tr(STR_DELETE), quoteText);
}

void HighlightActionActivity::finishWith(int action) {
  setResult(MenuResult{action});
  finish();
}

void HighlightActionActivity::loop() {
  // Consume the launching hold's Back release without cancelling.
  if (swallowBackRelease) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Back)) swallowBackRelease = false;
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult res;
    res.isCancelled = true;
    setResult(std::move(res));
    finish();
    return;
  }
  {
    bool held = false;
    const int hit = actionBar_.poll(renderer, mappedInput, &held);
    if (hit == 0) {
      // A held Delete deletes at once; a tap asks first.
      if (held) {
        finishWith(ACTION_DELETE);
      } else {
        promptDelete();
      }
      return;
    }
    if (hit == 1) {
      finishWith(ACTION_ADD_NEW);
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    promptDelete();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    finishWith(ACTION_ADD_NEW);
    return;
  }
}
