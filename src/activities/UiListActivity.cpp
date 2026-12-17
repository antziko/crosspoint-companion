#include "UiListActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <SdDebugLog.h>

#include <algorithm>

#include "MappedInputManager.h"
#include "TouchFeedback.h"
#include "components/ListCursor.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ListSwipeScroll.h"
#include "util/PaintProbe.h"

namespace fui = freeink::ui;

namespace {
// Minimum air a row that grows for a subtitle keeps around the pair, when the
// row height it was laid out on cannot spare any of its own.
constexpr int SUBTITLE_ROW_PADDING = 8;

}  // namespace

UiListActivity::UiListActivity(const char* name, GfxRenderer& renderer, MappedInputManager& mappedInput,
                               const bool wantsTouchLongPress)
    : Activity(name, renderer, mappedInput), UiAppHost(renderer), wantsTouchLongPress(wantsTouchLongPress) {}

void UiListActivity::onEnter() {
  Activity::onEnter();
  activeNav().reset();
  resetUi();
  app.on(ACTION_ROW, &UiListActivity::rowActionTrampoline, this);
  app.setScreen(&UiListActivity::screenTrampoline, this);
  requestUpdate();
}

void UiListActivity::screenTrampoline(UiScreen& screen, void* user) {
  static_cast<UiListActivity*>(user)->buildScreen(screen);
}

void UiListActivity::rowActionTrampoline(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<UiListActivity*>(user);
  if (event.value < 0 || event.value >= self->listCount()) return;
  self->onRowAction(event);
}

bool UiListActivity::canSwipeDeleteTrampoline(void* user, const int index) {
  const auto* self = static_cast<const UiListActivity*>(user);
  return index >= 0 && index < self->listCount() && self->canSwipeDelete(index);
}

void UiListActivity::onRowAction(const fui::ActionEvent& event) {
  closeSwipeDelete();
  activeNav().selected = event.value;
  if (event.longPress) {
    onRowLongPress(event.value);
    return;
  }
  activateIndex(event.value);
}

bool UiListActivity::handleButtons() {
  // Act on the RELEASE, but only when the matching press landed in this activity.
  //
  // Acting on the press meant the release outlived the screen: a row that opens a
  // sub-activity handed it the still-pending release, which the sub-activity then read as
  // its own input. The scattered consume/swallow flags around the codebase all work
  // around that. Latching the press instead fixes it at the source and — unlike simply
  // moving to wasReleased — stays correct while other screens still act on press, so this
  // needs no lockstep change. Same shape as OpdsServerListActivity::handleButtons(), which
  // arrived at it independently for its hold-to-duplicate gesture.
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) backPressActive = true;
  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) confirmPressActive = true;

  // The latch is cleared before dispatching: onBackButton()/activateIndex() can finish()
  // this activity, and touching members afterwards would be a use-after-free.
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    const bool originatedHere = backPressActive;
    backPressActive = false;
    if (originatedHere) onBackButton();
    return true;  // swallow either way — a foreign release must not fall through to touch
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    const bool originatedHere = confirmPressActive;
    confirmPressActive = false;
    if (originatedHere) {
      const int selected = activeNav().selected;
      if (selected >= 0 && selected < listCount()) activateIndex(selected);
    }
    return true;
  }

  return false;
}

bool UiListActivity::routeListTouch() {
  // Touch goes through the FreeInkApp: render() registered the row hit rects;
  // route the snapshot and let the action trampoline dispatch.
  const auto route = UiAppHost::routeTouch(mappedInput, wantsTouchLongPress);
  // No pressed-state repaint: the render it triggers would drop a slow tap's
  // release inside the uiReady window (tap-to-activate needed two taps), and
  // it costs a second e-ink refresh per tap.
  if (route.routed && app.invalidated()) requestUpdate();
  return static_cast<bool>(route);  // dispatched to the action handler
}

void UiListActivity::moveSelectionTo(const int index) {
  pinEnd_ = -1;
  // No render lock: `selected` is written only here, on the main task, and the
  // viewport pull is deferred to the next build, where ListNav::syncToProps
  // consumes followOnBuild. Taking the lock parked the main loop for a whole
  // e-ink refresh, and the buttons are sampled once per loop pass from level
  // state with no queue, so a press that started and ended inside that window
  // was never seen at all.
  auto& n = activeNav();
  n.selected = index;
  n.followOnBuild = true;  // the next build pulls the viewport to it
  requestUpdate();
}

void UiListActivity::loop() {
  if (handleCustomInput()) return;
  // Ahead of the buttons: while the trash shows, Back and Confirm only hide it.
  const auto swipeDel =
      handleSwipeDelete(mappedInput, ACTION_ROW, wantsTouchLongPress, &UiListActivity::canSwipeDeleteTrampoline, this);
  if (swipeDel.kind != SwipeDelete::Kind::None) {
    requestUpdate();
    if (swipeDel.kind == SwipeDelete::Kind::Delete) {
      activeNav().selected = swipeDel.row;
      if (swipeDel.held) {
        swipeDeleteHeld(swipeDel.row);
      } else {
        swipeDelete(swipeDel.row);
      }
    }
    return;
  }
  if (handleButtons()) return;
  if (routeListTouch()) return;

  // Swipes page the viewport (wrapping at both ends); the selection stays put (it may
  // scroll off-screen) and button navigation pulls the view back to it.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    bool moved = false;
    {
      // Same nav-vs-render race as moveSelectionTo: the render task writes
      // top/drawnRows mid-build, so read and mutate under one lock.
      RenderLock lock(*this);
      auto& n = activeNav();
      const int topBefore = n.top;
      int pinEnd = -1;
      moved = listSwipeScroll(n, swipe == MappedInputManager::SwipeDir::Up, listCount(), &pinEnd);
      if (moved) pinEnd_ = pinEnd;
      SdDebugLog::log("ULA", "%s swipe %s top %d->%d drawn=%d visible=%d count=%d pin=%d", name.c_str(),
                      swipe == MappedInputManager::SwipeDir::Up ? "up" : "down", topBefore, n.top, n.drawnRows,
                      n.visibleRows, listCount(), pinEnd);
    }
    if (moved) requestUpdate();
    return;
  }

  navigateButtons();
}

void UiListActivity::navigateButtons() {
  buttonNavigator.onNextPress(
      [this] { moveSelectionTo(ButtonNavigator::nextIndex(activeNav().selected, listCount())); });
  buttonNavigator.onPreviousPress(
      [this] { moveSelectionTo(ButtonNavigator::previousIndex(activeNav().selected, listCount())); });
  // Page by the rows the last build actually drew (pageRows), not the
  // fixed-height visibleRows estimate: rows whose label wraps to a second line
  // grow, so the estimate overshoots and the rows between two pages would never
  // be shown. Every screen that sets maxLines = 2 (Settings, Status Bar, Text
  // Settings, Wi-Fi) is affected on the dense X3/X4 row heights, where the
  // two-line label always exceeds the theme row height.
  buttonNavigator.onNextContinuous([this] {
    const auto& n = activeNav();
    moveSelectionTo(ButtonNavigator::nextPageIndex(n.selected, listCount(), n.pageRows()));
  });
  buttonNavigator.onPreviousContinuous([this] {
    const auto& n = activeNav();
    moveSelectionTo(ButtonNavigator::previousPageIndex(n.selected, listCount(), n.pageRows()));
  });
}

int16_t UiListActivity::resolveRowHeight(fui::ListProps& props, const bool hasSubtitle) const {
  // The theme's own row height, which is the number BaseTheme::drawList lays
  // legacy lists out on -- so a FreeInkUI list and a legacy one (File Browser,
  // the bookmark lists) read identically on the same screen, on every board.
  // FreeInkUI's theme token is not used: it is sized for a label PLUS a
  // subtitle (lineHeight * 2 + 8), which is a second text line most rows never
  // draw. props.rowHeight must be written explicitly, or screen.list()
  // substitutes that token back instead of taking this value.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto rowHeight = static_cast<int16_t>(hasSubtitle ? metrics.listWithSubtitleRowHeight : metrics.listRowHeight);
  props.rowHeight = rowHeight;
  // A row is a MINIMUM, not a clip: list() sizes each row individually, so a row
  // that carries a subtitle in an otherwise single-line list, or whose label
  // wraps, grows past this on its own. Keep such a row off its neighbours.
  if (props.subtitleRowPadding <= 0) props.subtitleRowPadding = SUBTITLE_ROW_PADDING;
  return rowHeight;
}

void UiListActivity::syncListViewport(UiScreen& screen, fui::ListProps& props, const bool hasSubtitle,
                                      const int16_t minRowHeight) {
  props.toggleCheckbox = true;
  props.toggleWidth = 28;
  props.toggleHeight = 28;
  const int16_t rowHeight = std::max(resolveRowHeight(props, hasSubtitle), minRowHeight);
  props.rowHeight = rowHeight;
  const auto body = screen.body();
  const int16_t rowGap = screen.theme().listRowGap;
  listBand_ = Rect{body.x, body.y, body.width, body.height};
  activeNav().syncToProps(body, rowHeight, rowGap, listCount(), props);
  // Withhold the highlight on a list the user has not navigated yet. Applied after
  // syncToProps so the viewport it just computed is untouched -- only what list() DRAWS as
  // selected changes (-1 = no selected row).
  if (ListCursor::suppressed(props.selectedIndex)) props.selectedIndex = -1;
}

void UiListActivity::onBeforeRoute(const fui::InputSnapshot& snap) {
  // Acknowledge the tap on the row the finger landed on, before the dispatch this hook
  // precedes can leave the screen. FreeInkApp's own tap flash already covers a row that
  // STAYS put — it repaints that row with the focused style in the refresh that shows the
  // tap's result, at no extra panel cost — but a row that opens something never gets that
  // repaint, and that is the case this covers.
  if (!snap.touchReleased || snap.longPress) {
    if (snap.touchReleased) SdDebugLog::log("LST", "row flash skip: long press");
    return;
  }
  // The row comes from the interaction table the dispatch itself hit-tests, never from a
  // uniform grid laid out over the band: rows are variable height (a wrapped label, a
  // subtitle row in an otherwise single-line list), so any grid drifts from the visuals
  // row by row and tints one the finger never touched.
  const auto* hit = app.publishedHitAt(snap.touchX, snap.touchY);
  if (!hit || hit->action != ACTION_ROW) {
    SdDebugLog::log("LST", "row flash skip: hit=%d action=%d at (%d,%d)", hit ? 1 : 0, hit ? (int)hit->action : -1,
                    snap.touchX, snap.touchY);
    return;
  }
  // The table holds hit rects, which ensureMinTouchRect may have grown past the row's
  // visual bounds (a row shorter than the board's minimum touch size, an edge snap).
  // Clamp to the band the list was drawn in so the tint stays inside the list.
  if (listBand_.width <= 0 || listBand_.height <= 0) {
    SdDebugLog::log("LST", "row flash skip: no list band");
    return;
  }
  const int left = std::max<int>(hit->rect.x, listBand_.x);
  const int top = std::max<int>(hit->rect.y, listBand_.y);
  const int right = std::min<int>(hit->rect.x + hit->rect.width, listBand_.x + listBand_.width);
  const int bottom = std::min<int>(hit->rect.y + hit->rect.height, listBand_.y + listBand_.height);
  if (right <= left || bottom <= top) {
    SdDebugLog::log("LST", "row flash skip: row (%d,%d %dx%d) outside band", hit->rect.x, hit->rect.y, hit->rect.width,
                    hit->rect.height);
    return;
  }
  const unsigned long t0 = millis();
  flashTouchedRow(renderer, Rect{left, top, right - left, bottom - top});
  SdDebugLog::log("LST", "row flash (%d,%d %dx%d) ms=%lu", left, top, right - left, bottom - top, millis() - t0);
}

void UiListActivity::drawChrome() {
  const char* title = headerTitle();
  if (!title) return;
  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer), title);
}

void UiListActivity::drawFooter() {
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void UiListActivity::renderListFrame(void (*drawFrame)(void*), void* ctx) {
  drawFrame(ctx);
  // A backward swipe sized its step by the page it left; when the rows above are taller,
  // the drawn viewport ends before the row it must reach (the old top, or the last row
  // after wrapping). Advance by the rows that fell short until it is drawn. Each pass
  // moves top strictly forward, so the cap only guards unstable row heights.
  const int pinEnd = pinEnd_.exchange(-1);
  if (pinEnd > 0) {
    auto& n = activeNav();
    const int end = std::min(pinEnd, listCount());
    for (int pass = 0; pass < 8 && n.drawnRows > 0 && n.top + n.drawnRows < end; ++pass) {
      n.top = end - n.drawnRows;
      drawFrame(ctx);
    }
  }
  // Bounded: onListRendered() moves top strictly forward toward the selection
  // each pass, and a viewport starting at the selection always draws it, so
  // this converges well inside the cap. The cap is belt-and-braces against a
  // subclass whose row heights are not stable across builds.
  for (int pass = 0; activeNav().consumeRebuildNeeded() && pass < 8; ++pass) {
    drawFrame(ctx);
  }
}

void UiListActivity::render(RenderLock&&) {
  PaintProbe probe(renderer);
  renderListFrame(
      [](void* ctx) {
        auto* self = static_cast<UiListActivity*>(ctx);
        self->renderer.clearScreen();
        self->drawChrome();
        self->renderUi();
      },
      this);
  drawFooter();
  probe.markDrawn();
  presentListFrame();
  probe.log("ULA", name.c_str());
}
