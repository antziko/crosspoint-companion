#include "MangaPageListActivity.h"

#include <GfxRenderer.h>

#include <algorithm>
#include <utility>

#include "MappedInputManager.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

MangaPageListActivity::MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const StrId title,
                                             const StrId emptyText, std::vector<Entry> entries, const int selected)
    : UiListActivity("MangaPageList", renderer, mappedInput),
      title(title),
      emptyText(emptyText),
      entries(std::move(entries)),
      initialSelected(selected) {}

void MangaPageListActivity::onEnter() {
  UiListActivity::onEnter();
  rowItems.clear();
  rowItems.reserve(entries.size());
  for (const auto& entry : entries) {
    fui::ListItem item;
    item.label = entry.label.c_str();
    item.actionValue = static_cast<int16_t>(rowItems.size());
    rowItems.push_back(item);
  }
  if (!entries.empty()) nav.selected = std::clamp(initialSelected, 0, static_cast<int>(entries.size()) - 1);
}

void MangaPageListActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (index < 0 || index >= static_cast<int>(entries.size())) return;
  nav.selected = index;
  setResult(PageResult{entries[index].page});
  finish();
}

bool MangaPageListActivity::handleButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }
  return false;
}

void MangaPageListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                                      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                                      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)),
                                      static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  if (rowItems.empty()) {
    screen.centeredText(I18N.get(emptyText), screen.theme().smallText);
    return;
  }
  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  syncListViewport(screen, props);
  screen.list(props);
}

void MangaPageListActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int titleFontId = uiScaleSpec().titleFontId;
  const char* text = I18N.get(title);
  const int titleWidth = renderer.getTextWidth(titleFontId, text, EpdFontFamily::BOLD);
  const int titleX = safe.x + (safe.width - titleWidth) / 2;
  const int titleY = safe.y + metrics.topPadding + (metrics.headerHeight - renderer.getLineHeight(titleFontId)) / 2;
  renderer.drawText(titleFontId, titleX, titleY, text, true, EpdFontFamily::BOLD);
}
