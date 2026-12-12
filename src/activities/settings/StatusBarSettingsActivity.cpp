#include "StatusBarSettingsActivity.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>

#include <cstdio>
#include <iterator>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"
#include "StatusBarItemNames.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
// Root view rows. The last two show only when the device can have a clock.
enum RootItem {
  ROOT_TOP_BAR = 0,
  ROOT_BOTTOM_BAR,
  ROOT_XTC_STATUS_BAR,
  ROOT_CLOCK_RESYNC,
  ROOT_DATE_FORMAT,
  ROOT_COUNT
};
constexpr int ROOT_BASE_ITEMS = ROOT_CLOCK_RESYNC;
const StrId rootNames[ROOT_COUNT] = {StrId::STR_TOP_STATUS_BAR, StrId::STR_BOTTOM_STATUS_BAR, StrId::STR_XTC_STATUS_BAR,
                                     StrId::STR_CLOCK_RESYNC_EVERY, StrId::STR_DATE_FORMAT};

// Bar view rows: the seven slots in screen order, then the bar's own options.
enum BarItem {
  BAR_SLOT_FIRST = 0,
  BAR_PROGRESS = ReaderStatusBarConfig::SLOT_COUNT,
  BAR_THICKNESS,
  BAR_TEXT_SIZE,
  BAR_HIDE,
  BAR_FONT,  // last, so boards without a UI Font simply show one row fewer
  BAR_COUNT
};
static_assert(BAR_COUNT == StatusBarSettingsActivity::MAX_STATUS_BAR_ITEMS,
              "keep StatusBarSettingsActivity::MAX_STATUS_BAR_ITEMS in sync with BAR_COUNT");
static_assert(static_cast<int>(ROOT_COUNT) <= static_cast<int>(BAR_COUNT), "rows are sized for the bar view");
const StrId barNames[BAR_COUNT] = {
    StrId::STR_SLOT_LEFT_1,
    StrId::STR_SLOT_LEFT_2,
    StrId::STR_SLOT_LEFT_3,
    StrId::STR_CENTER,
    StrId::STR_SLOT_RIGHT_1,
    StrId::STR_SLOT_RIGHT_2,
    StrId::STR_SLOT_RIGHT_3,
    StrId::STR_PROGRESS_BAR,
    StrId::STR_PROGRESS_BAR_THICKNESS,
    StrId::STR_STATUS_BAR_TEXT_SIZE,
    StrId::STR_HIDE_BAR,
    StrId::STR_STATUS_BAR_FONT,
};

// Text sizes offered: below 8 pt only where a UI Font can draw it (PSRAM boards).
int textSizeChoices(uint8_t* out) {
  int n = 0;
  for (const uint8_t pt : ReaderStatusBarConfig::TEXT_SIZES) {
    if (pt < ReaderStatusBarConfig::DEFAULT_TEXT_SIZE && !SdCardFontSystem::uiFontSupported()) continue;
    out[n++] = pt;
  }
  return n;
}
constexpr int TEXT_SIZE_MAX = static_cast<int>(std::size(ReaderStatusBarConfig::TEXT_SIZES));

constexpr int CLOCK_RESYNC_ITEMS = CrossPointSettings::CLOCK_RESYNC_COUNT;
const StrId clockResyncNames[CLOCK_RESYNC_ITEMS] = {StrId::STR_CLOCK_RESYNC_1D, StrId::STR_CLOCK_RESYNC_3D,
                                                    StrId::STR_CLOCK_RESYNC_7D, StrId::STR_CLOCK_RESYNC_15D};

constexpr int DATE_FORMAT_ITEMS = 4;
const StrId dateFormatNames[DATE_FORMAT_ITEMS] = {
    StrId::STR_DATE_FMT_0,
    StrId::STR_DATE_FMT_1,
    StrId::STR_DATE_FMT_2,
    StrId::STR_DATE_FMT_3,
};

constexpr int PROGRESS_BAR_ITEMS = 3;
const StrId progressBarNames[PROGRESS_BAR_ITEMS] = {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE};

constexpr int PROGRESS_BAR_THICKNESS_ITEMS = 3;
const StrId progressBarThicknessNames[PROGRESS_BAR_THICKNESS_ITEMS] = {
    StrId::STR_PROGRESS_BAR_THIN, StrId::STR_PROGRESS_BAR_MEDIUM, StrId::STR_PROGRESS_BAR_THICK};

constexpr int XTC_STATUS_BAR_ITEMS = 3;
const StrId xtcStatusBarNames[XTC_STATUS_BAR_ITEMS] = {StrId::STR_HIDE, StrId::STR_BOTTOM, StrId::STR_TOP};

constexpr int SLOT_ITEM_COUNT = static_cast<int>(ReaderStatusBarItem::Count);

// The items a slot may hold on this device, in menu order.
int slotChoices(const bool clockCapable, ReaderStatusBarItem* out) {
  int count = 0;
  for (int i = 0; i < SLOT_ITEM_COUNT; ++i) {
    const auto item = static_cast<ReaderStatusBarItem>(i);
    if (!clockCapable && readerStatusBarItemNeedsClock(item)) continue;
    if (item == ReaderStatusBarItem::Wifi) continue;  // the reader never has WiFi up
#if !FREEINK_CAP_FRONTLIGHT
    if (item == ReaderStatusBarItem::Light) continue;
#endif
    out[count++] = item;
  }
  return count;
}

const int verticalPreviewTextPadding = 40;
}  // namespace

StatusBarSettingsActivity::StatusBarSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("StatusBarSettings", renderer, mappedInput) {}

void StatusBarSettingsActivity::onEnter() {
  UiListActivity::onEnter();

  // LOCAL(feat): the X4 has no RTC but gets the time over NTP, so gate the clock rows on
  // capability, not on isAvailable(), which stays false there until the first sync.
  clockCapable = halClock.isAvailable() || !halClock.hasHardwareRtc();

  if (SETTINGS.xtcStatusBarMode >= XTC_STATUS_BAR_ITEMS) {
    SETTINGS.xtcStatusBarMode = CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_HIDE;
  }
  if (SETTINGS.clockResyncDays >= CLOCK_RESYNC_ITEMS) {
    SETTINGS.clockResyncDays = 2;  // 7 days
  }
  if (SETTINGS.dateFormat >= DATE_FORMAT_ITEMS) {
    SETTINGS.dateFormat = 0;
  }
  setView(View::Root, 0);
}

void StatusBarSettingsActivity::setView(const View next, const int selected) {
  view = next;
  const StrId* names = view == View::Root ? rootNames : barNames;
  visibleItemCount = view == View::Root ? (clockCapable ? ROOT_COUNT : ROOT_BASE_ITEMS)
                                        : (SdCardFontSystem::uiFontSupported() ? BAR_COUNT : BAR_FONT);
  // Labels never change within a view, so they're set here rather than every buildScreen().
  for (int i = 0; i < visibleItemCount; i++) {
    rowItems_[i] = fui::ListItem{};
    rowItems_[i].label = I18N.get(names[i]);
    rowItems_[i].actionValue = static_cast<int16_t>(i);
  }
  nav.selected = selected;
  nav.followOnBuild = true;  // scroll so the restored row shows
  requestUpdate();
}

ReaderStatusBarConfig& StatusBarSettingsActivity::editedBar() const {
  return view == View::Top ? SETTINGS.topStatusBar : SETTINGS.bottomStatusBar;
}

void StatusBarSettingsActivity::onBackButton() {
  if (optionPopup.isActive()) return;
  if (view == View::Root) {
    finish();
    return;
  }
  setView(View::Root, view == View::Top ? ROOT_TOP_BAR : ROOT_BOTTOM_BAR);
}

bool StatusBarSettingsActivity::handleCustomInput() {
  return optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void StatusBarSettingsActivity::activateIndex(const int index) {
  if (optionPopup.isActive()) return;
  nav.selected = index;
  // Activation opens a popup/sub-view or repaints a new value; a lingering
  // flash would gray an unrelated row.
  app.clearTapFlash();
  handleSelection();
  requestUpdate();
}

void StatusBarSettingsActivity::handleSelection() {
  const int index = nav.selected;
  if (view == View::Root) {
    switch (index) {
      case ROOT_TOP_BAR:
        setView(View::Top, 0);
        return;
      case ROOT_BOTTOM_BAR:
        setView(View::Bottom, 0);
        return;
      case ROOT_XTC_STATUS_BAR:
        optionPopup.show(StrId::STR_XTC_STATUS_BAR, xtcStatusBarNames, XTC_STATUS_BAR_ITEMS, SETTINGS.xtcStatusBarMode,
                         [](int idx) {
                           SETTINGS.xtcStatusBarMode = idx;
                           SETTINGS.saveToFile();
                         });
        return;
      case ROOT_CLOCK_RESYNC:
        optionPopup.show(StrId::STR_CLOCK_RESYNC_EVERY, clockResyncNames, CLOCK_RESYNC_ITEMS, SETTINGS.clockResyncDays,
                         [](int idx) {
                           SETTINGS.clockResyncDays = idx;
                           SETTINGS.saveToFile();
                         });
        return;
      case ROOT_DATE_FORMAT:
        SETTINGS.dateFormat = (SETTINGS.dateFormat + 1) % DATE_FORMAT_ITEMS;
        SETTINGS.saveToFile();
        return;
      default:
        return;
    }
  }

  ReaderStatusBarConfig& bar = editedBar();
  if (index < BAR_PROGRESS) {
    ReaderStatusBarItem choices[SLOT_ITEM_COUNT];
    StrId names[SLOT_ITEM_COUNT];
    const int count = slotChoices(clockCapable, choices);
    int current = 0;
    for (int i = 0; i < count; ++i) {
      names[i] = kStatusBarItemNames[static_cast<int>(choices[i])];
      if (choices[i] == bar.slots[index]) current = i;
    }
    // The popup keeps only the chosen index; map it back through the same filtered list.
    const bool clock = clockCapable;
    optionPopup.show(barNames[index], names, count, current, [this, index, clock](int idx) {
      ReaderStatusBarItem picks[SLOT_ITEM_COUNT];
      const int n = slotChoices(clock, picks);
      if (idx < 0 || idx >= n) return;
      editedBar().slots[index] = picks[idx];
      SETTINGS.saveToFile();
    });
    return;
  }
  switch (index) {
    case BAR_PROGRESS:
      optionPopup.show(StrId::STR_PROGRESS_BAR, progressBarNames, PROGRESS_BAR_ITEMS, bar.progressBar, [this](int idx) {
        editedBar().progressBar = idx;
        SETTINGS.saveToFile();
      });
      return;
    case BAR_THICKNESS:
      optionPopup.show(StrId::STR_PROGRESS_BAR_THICKNESS, progressBarThicknessNames, PROGRESS_BAR_THICKNESS_ITEMS,
                       bar.progressBarThickness, [this](int idx) {
                         editedBar().progressBarThickness = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case BAR_TEXT_SIZE: {
      uint8_t sizes[TEXT_SIZE_MAX];
      const int n = textSizeChoices(sizes);
      char labels[TEXT_SIZE_MAX][12];  // the popup copies them
      const char* labelPtrs[TEXT_SIZE_MAX];
      int current = 0;
      for (int i = 0; i < n; ++i) {
        snprintf(labels[i], sizeof(labels[i]), tr(STR_POINT_SIZE_VALUE_FORMAT), static_cast<unsigned>(sizes[i]));
        labelPtrs[i] = labels[i];
        if (sizes[i] == bar.textSize) current = i;
      }
      optionPopup.show(tr(STR_STATUS_BAR_TEXT_SIZE), labelPtrs, n, current, [this](int idx) {
        uint8_t picks[TEXT_SIZE_MAX];
        const int count = textSizeChoices(picks);
        if (idx < 0 || idx >= count) return;
        editedBar().textSize = picks[idx];
        {
          RenderLock lock;
          sdFontSystem.syncStatusBarFonts(renderer);
        }
        SETTINGS.saveToFile();
      });
      return;
    }
    case BAR_HIDE:
      bar.hidden = !bar.hidden;
      SETTINGS.saveToFile();
      return;
    case BAR_FONT:
      bar.font = bar.font == ReaderStatusBarConfig::FONT_BOOK ? ReaderStatusBarConfig::FONT_UI
                                                              : ReaderStatusBarConfig::FONT_BOOK;
      {
        RenderLock lock;
        sdFontSystem.syncStatusBarFonts(renderer);
      }
      SETTINGS.saveToFile();
      return;
    default:
      return;
  }
}

std::string StatusBarSettingsActivity::rowValueText(const int index) {
  if (view == View::Root) {
    switch (index) {
      case ROOT_XTC_STATUS_BAR:
        return I18N.get(xtcStatusBarNames[SETTINGS.xtcStatusBarMode]);
      case ROOT_CLOCK_RESYNC:
        return I18N.get(clockResyncNames[SETTINGS.clockResyncDays < CLOCK_RESYNC_ITEMS ? SETTINGS.clockResyncDays : 0]);
      case ROOT_DATE_FORMAT:
        return I18N.get(dateFormatNames[SETTINGS.dateFormat < DATE_FORMAT_ITEMS ? SETTINGS.dateFormat : 0]);
      default:
        return "";
    }
  }
  const ReaderStatusBarConfig& bar = editedBar();
  if (index < BAR_PROGRESS) return statusBarItemName(bar.slots[index]);
  switch (index) {
    case BAR_PROGRESS:
      return I18N.get(progressBarNames[bar.progressBar < PROGRESS_BAR_ITEMS ? bar.progressBar : 0]);
    case BAR_THICKNESS:
      return I18N.get(
          progressBarThicknessNames[bar.progressBarThickness < PROGRESS_BAR_THICKNESS_ITEMS ? bar.progressBarThickness
                                                                                            : 0]);
    case BAR_TEXT_SIZE: {
      char text[12];
      snprintf(text, sizeof(text), tr(STR_POINT_SIZE_VALUE_FORMAT), static_cast<unsigned>(bar.textSize));
      return text;
    }
    case BAR_FONT:
      return I18N.get(bar.font == ReaderStatusBarConfig::FONT_BOOK ? StrId::STR_BAR_FONT_BOOK : StrId::STR_UI_FONT);
    default:
      return "";
  }
}

void StatusBarSettingsActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Reserve the bottom band for the live preview footer (label + bar) so the list never runs
  // underneath it. The preview is pinned directly above the button hints (see render()).
  // Only a bar's own page previews it; the root list has no footer.
  fui::Insets margin = safeContentInsets(renderer, metrics.topPadding + metrics.headerHeight);
  if (view != View::Root) {
    ReaderStatusBarConfig shown = editedBar();
    shown.hidden = false;
    const auto previewFooter = static_cast<int16_t>(UITheme::getStatusBarHeight(shown, view == View::Top) +
                                                    verticalPreviewTextPadding + metrics.verticalSpacing);
    margin.bottom = static_cast<int16_t>(margin.bottom + previewFooter);
  }
  screen.setContentMargin(margin);
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  for (int i = 0; i < visibleItemCount; i++) {
    rowValues_[i] = rowValueText(i);
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
  }
  if (view != View::Root) GUI.setCheckboxRow(rowItems_[BAR_HIDE], editedBar().hidden);

  fui::ListProps props;
  props.items = rowItems_;
  props.count = static_cast<uint16_t>(visibleItemCount);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;  // also the explicitly-set marker, see SettingsActivity
  syncListViewport(screen, props);
  screen.list(props);
}

void StatusBarSettingsActivity::render(RenderLock&&) {
  if (optionPopup.processRender(renderer, mappedInput)) return;

  const StrId title = view == View::Top      ? StrId::STR_TOP_STATUS_BAR
                      : view == View::Bottom ? StrId::STR_BOTTOM_STATUS_BAR
                                             : StrId::STR_CUSTOMISE_STATUS_BAR;
  struct Ctx {
    StatusBarSettingsActivity* self;
    const char* title;
  } ctx{this, I18N.get(title)};
  // Through renderListFrame: rows set labelText.maxLines = 2, so a wrapped row is taller than
  // the estimate and the list's layout feedback can move the viewport mid-build.
  renderListFrame(
      [](void* p) {
        auto* c = static_cast<Ctx*>(p);
        c->self->renderer.clearScreen();
        GUI.drawHeader(c->self->renderer, UITheme::getInstance().getSafeHeaderRect(c->self->renderer), c->title);
        c->self->renderUi();
      },
      &ctx);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  if (view != View::Root) drawPreview();

  renderer.displayBuffer();
}

// The edited bar as the reader draws it, pinned to the bottom of the area the button hints leave
// free. With no hints below (touch boards, landscape) the bottom bar is the reader's own call, so
// the bezel line and corner clearances match the page; the top bar hangs from the same footer.
void StatusBarSettingsActivity::drawPreview() {
  ReaderStatusBarConfig shown = editedBar();
  shown.hidden = false;  // preview the slots even while the bar is switched off
  const bool topBar = view == View::Top;
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int hintsBelow = renderer.getScreenHeight() - (safe.y + safe.height);
  int marginTop, marginRight, marginBottom, marginLeft;
  renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);

  ReaderStatusBarContent content;
  content.bookProgress = 75;
  content.currentPage = 8;
  content.pageCount = 32;
  content.bookTitle = tr(STR_EXAMPLE_BOOK);
  content.chapterTitle = tr(STR_EXAMPLE_CHAPTER);
  content.printedPage = "112";
  content.bookmarked = true;  // show the Page Marks item
  content.quoted = true;
  content.config = &shown;
  // Hints beside the screen (landscape) take side room; the reader's bar never meets them.
  content.insetLeft = std::max(0, safe.x - marginLeft);
  content.insetRight = std::max(0, renderer.getScreenWidth() - (safe.x + safe.width) - marginRight);

  const int barHeight = UITheme::getStatusBarHeight(shown, topBar);
  int barTop;
  if (topBar) {
    // A top bar hangs from its top edge: set that edge just above the footer's bottom.
    const int bottom = renderer.getScreenHeight() - std::max(hintsBelow, marginBottom);
    barTop = bottom - barHeight - 4;
    content.edgePadding = barTop - marginTop;
  } else {
    content.edgePadding = hintsBelow > marginBottom ? hintsBelow - marginBottom : 0;
    // Above the hints there is no bezel to reach into: the plain bar, as on a board without one.
    content.fillMargin = content.edgePadding == 0;
    barTop = renderer.getScreenHeight() - marginBottom - content.edgePadding - barHeight - 4 +
             UITheme::getStatusBarOffsetY(renderer);
  }
  GUI.drawReaderStatusBar(renderer, topBar ? ReaderStatusBarPosition::Top : ReaderStatusBarPosition::Bottom, content);

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int labelY = barTop - renderer.getLineHeight(UI_10_FONT_ID) - metrics.verticalSpacing;
  UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, labelY, tr(STR_PREVIEW));
}
