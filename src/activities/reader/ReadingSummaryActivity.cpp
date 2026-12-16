#include "ReadingSummaryActivity.h"

#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <iterator>

#include "BookReadingStats.h"
#include "HalDisplay.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int kTitleFont = UI_12_FONT_ID;
constexpr int kRowFont = UI_10_FONT_ID;
constexpr int kMargin = 20;
constexpr int kMaxColumnWidth = 380;

constexpr unsigned long kSkipHoldMs = 1000;
constexpr MappedInputManager::Button kAnyButton[] = {
    MappedInputManager::Button::Back,     MappedInputManager::Button::Confirm,     MappedInputManager::Button::Left,
    MappedInputManager::Button::Right,    MappedInputManager::Button::Up,          MappedInputManager::Button::Down,
    MappedInputManager::Button::PageBack, MappedInputManager::Button::PageForward,
};
}  // namespace

void ReadingSummaryActivity::onEnter() {
  Activity::onEnter();
  actionBar_.layout(renderer, mappedInput.hasTouch(), kRowFont, 3);
  requestUpdate(true);
}

void ReadingSummaryActivity::cancel() {
  ActivityResult res;
  res.isCancelled = true;
  setResult(std::move(res));
  finish();
}

void ReadingSummaryActivity::skip() {
  MenuResult choice;
  choice.action = ACTION_SKIP;
  setResult(ActivityResult(choice));
  finish();
}

void ReadingSummaryActivity::promptSkip() {
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the summary, time kept
          return;
        }
        skip();
      },
      renderer, mappedInput, tr(STR_SUMMARY_SKIP_PROMPT), tr(STR_SUMMARY_SKIP_BODY), tr(STR_BACK), tr(STR_SKIP));
}

void ReadingSummaryActivity::loop() {
  bool held = false;
  const int hit = actionBar_.poll(renderer, mappedInput, &held);
  if (hit == 0) {
    cancel();
    return;
  }
  if (hit == 1) {
    if (held) {
      skip();
    } else {
      promptSkip();
    }
    return;
  }
  if (hit == 2) {
    finish();
    return;
  }
  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty) && !summary_.choiceOnly) {
    finish();
    return;
  }
  for (const auto button : kAnyButton) {
    const bool answers = button == MappedInputManager::Button::Back || button == MappedInputManager::Button::Confirm ||
                         button == MappedInputManager::Button::Left || button == MappedInputManager::Button::Right;
    if (summary_.choiceOnly && !answers) continue;
    if (mappedInput.wasPressed(button)) armed_ = true;
    const bool skipButton = button == MappedInputManager::Button::Left || button == MappedInputManager::Button::Right;
    // Deliberate tier (button-hold tiers): a mistaken hold drops the session's time.
    if (armed_ && skipButton && mappedInput.wasLongPressed(button, kSkipHoldMs)) {
      skip();
      return;
    }
    if (armed_ && mappedInput.wasReleased(button)) {
      if (button == MappedInputManager::Button::Back) {
        cancel();
      } else if (skipButton) {
        promptSkip();
      } else {
        finish();
      }
      return;
    }
  }
}

void ReadingSummaryActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int colW = std::min(kMaxColumnWidth, safe.width - kMargin * 2);
  const int colX = safe.x + (safe.width - colW) / 2;
  const int titleH = renderer.getLineHeight(kTitleFont);
  const int rowH = renderer.getLineHeight(kRowFont) + 12;

  struct Row {
    StrId label;
    char value[24];
  };
  Row rows[7];
  int count = 0;
  auto add = [&](const StrId label) -> char* {
    rows[count].label = label;
    return rows[count++].value;
  };
  BookReadingStats::formatDuration(summary_.seconds, add(StrId::STR_SUMMARY_TIME), sizeof(Row::value));
  snprintf(add(StrId::STR_SUMMARY_PAGES), sizeof(Row::value), "%u", summary_.pages);
  if (summary_.startBp >= 0 && summary_.endBp >= 0) {
    snprintf(add(StrId::STR_SUMMARY_PROGRESS), sizeof(Row::value), "%d%% \xe2\x80\x93 %d%%", summary_.startBp / 100,
             summary_.endBp / 100);
  }
  // Activity rows only when something happened: the card stays short.
  const struct {
    StrId label;
    uint16_t value;
  } extras[] = {{StrId::STR_SUMMARY_LOOKUPS, summary_.lookups},
                {StrId::STR_SUMMARY_CARDS, summary_.cardsAdded},
                {StrId::STR_SUMMARY_HIGHLIGHTS, summary_.highlights},
                {StrId::STR_SUMMARY_BOOKMARKS, summary_.bookmarks}};
  for (const auto& e : extras) {
    if (e.value > 0) snprintf(add(e.label), sizeof(Row::value), "%u", e.value);
  }

  const int contentH = titleH * 2 + kMargin + count * rowH;
  const int bottom = safe.y + safe.height - actionBar_.reservedHeight();
  int y = safe.y + std::max(kMargin, (bottom - safe.y - contentH) / 2);

  UITheme::drawCenteredText(renderer, safe, kTitleFont, y, tr(STR_SUMMARY_TITLE), true, EpdFontFamily::BOLD);
  y += titleH;
  const std::string title = renderer.truncatedText(kRowFont, summary_.title.c_str(), colW);
  UITheme::drawCenteredText(renderer, safe, kRowFont, y, title.c_str(), true, EpdFontFamily::REGULAR);
  y += titleH + kMargin;

  for (int i = 0; i < count; ++i) {
    const char* label = I18N.get(rows[i].label);
    const int valueW = renderer.getTextWidth(kRowFont, rows[i].value, EpdFontFamily::BOLD);
    const std::string shown = renderer.truncatedText(kRowFont, label, std::max(1, colW - valueW - 16));
    renderer.drawText(kRowFont, colX, y, shown.c_str(), true);
    renderer.drawText(kRowFont, colX + colW - valueW, y, rows[i].value, true, EpdFontFamily::BOLD);
    if (i + 1 < count) renderer.drawLine(colX, y + rowH - 6, colX + colW - 1, y + rowH - 6, true);
    y += rowH;
  }

  const char* save = tr(STR_SUMMARY_SAVE);
  const char* skipLabel = tr(STR_SKIP);
  if (actionBar_.active()) {
    const char* barLabels[] = {tr(STR_BACK), skipLabel, save};
    actionBar_.draw(renderer, kRowFont, barLabels);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), save, skipLabel, skipLabel);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::RefreshMode::FAST_REFRESH);
}
