#include "HomeTopBarSettingsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "StatusBarItemNames.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

// The seven slot rows come first, in HeaderStatusBarConfig slot order.
constexpr int ITEM_SLOT_LAST = HeaderStatusBarConfig::SLOT_COUNT - 1;
enum MenuItem { ITEM_DATE_FORMAT = HeaderStatusBarConfig::SLOT_COUNT, ITEM_OTHER_SCREENS, ITEM_COUNT };

const StrId menuNames[ITEM_COUNT] = {
    StrId::STR_SLOT_LEFT_1,  StrId::STR_SLOT_LEFT_2,  StrId::STR_SLOT_LEFT_3,
    StrId::STR_CENTER,       StrId::STR_SLOT_RIGHT_1, StrId::STR_SLOT_RIGHT_2,
    StrId::STR_SLOT_RIGHT_3, StrId::STR_DATE_FORMAT,  StrId::STR_TOP_BAR_OTHER_SCREENS,
};

// What a header slot cycles through: device state only.
constexpr ReaderStatusBarItem headerItems[] = {
    ReaderStatusBarItem::Empty,   ReaderStatusBarItem::Clock, ReaderStatusBarItem::Date, ReaderStatusBarItem::DateTime,
    ReaderStatusBarItem::Battery, ReaderStatusBarItem::Light, ReaderStatusBarItem::Wifi};
constexpr int HEADER_ITEM_COUNT = sizeof(headerItems) / sizeof(headerItems[0]);

ReaderStatusBarItem nextHeaderItem(const ReaderStatusBarItem item) {
  for (int i = 0; i < HEADER_ITEM_COUNT; ++i) {
    if (headerItems[i] == item) return headerItems[(i + 1) % HEADER_ITEM_COUNT];
  }
  return headerItems[0];
}

constexpr int DATE_FORMAT_ITEMS = 4;
const StrId dateFormatNames[DATE_FORMAT_ITEMS] = {
    StrId::STR_DATE_FMT_0,
    StrId::STR_DATE_FMT_1,
    StrId::STR_DATE_FMT_2,
    StrId::STR_DATE_FMT_3,
};

}  // namespace

void HomeTopBarSettingsActivity::onEnter() {
  Activity::onEnter();
  selectedIndex = 0;
  if (SETTINGS.homeTopBarDateFormat >= DATE_FORMAT_ITEMS) {
    SETTINGS.homeTopBarDateFormat = 0;
  }
  requestUpdate();
}

void HomeTopBarSettingsActivity::onExit() { Activity::onExit(); }

void HomeTopBarSettingsActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  // A tap on a row selects and activates it in one go, like the FUI list screens.
  int tapX = 0;
  int tapY = 0;
  const int tappedRow = mappedInput.wasScreenTapped(tapX, tapY) ? listTouch_.touchRow(renderer, tapX, tapY) : -1;
  if (tappedRow >= 0) selectedIndex = tappedRow;

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm) || tappedRow >= 0) {
    handleSelection();
    requestUpdate();
    return;
  }

  buttonNavigator.onNextRelease([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });

  buttonNavigator.onPreviousRelease([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });

  buttonNavigator.onNextContinuous([this] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });

  buttonNavigator.onPreviousContinuous([this] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, ITEM_COUNT);
    requestUpdate();
  });
}

void HomeTopBarSettingsActivity::handleSelection() {
  switch (selectedIndex) {
    case 0 ... ITEM_SLOT_LAST: {
      auto& slot = SETTINGS.headerStatusBar.slots[selectedIndex];
      slot = nextHeaderItem(slot);
      break;
    }
    case ITEM_DATE_FORMAT:
      SETTINGS.homeTopBarDateFormat = (SETTINGS.homeTopBarDateFormat + 1) % DATE_FORMAT_ITEMS;
      break;
    case ITEM_OTHER_SCREENS:
      SETTINGS.topBarOtherScreens = (SETTINGS.topBarOtherScreens + 1) % 2;
      break;
    default:
      return;
  }
  SETTINGS.saveToFile();
}

void HomeTopBarSettingsActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer), tr(STR_CUSTOMISE_TOP_BAR));

  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  const int contentTop = safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentHeight = safe.y + safe.height - contentTop - metrics.verticalSpacing;

  listTouch_.record(Rect{safe.x, contentTop, safe.width, contentHeight}, ITEM_COUNT, selectedIndex);
  GUI.drawList(
      renderer, Rect{safe.x, contentTop, safe.width, contentHeight}, ITEM_COUNT, selectedIndex,
      [](int index) { return std::string(I18N.get(menuNames[index])); }, nullptr, nullptr,
      [](int index) -> std::string {
        switch (index) {
          case 0 ... ITEM_SLOT_LAST:
            return statusBarItemName(SETTINGS.headerStatusBar.slots[index]);
          case ITEM_DATE_FORMAT: {
            const uint8_t fmt = SETTINGS.homeTopBarDateFormat < DATE_FORMAT_ITEMS ? SETTINGS.homeTopBarDateFormat : 0;
            return std::string(I18N.get(dateFormatNames[fmt]));
          }
          case ITEM_OTHER_SCREENS:
            return SETTINGS.topBarOtherScreens ? tr(STR_SHOW) : tr(STR_HIDE);
          default:
            return tr(STR_HIDE);
        }
      },
      true);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_TOGGLE), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
