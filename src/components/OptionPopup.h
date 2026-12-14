#pragma once
#include <I18n.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"

// Modal option picker drawn over the current screen (no clear) via
// fui::optionDialog. Touch hit-testing is the SDK's InteractionBuffer: each
// render registers the option buttons (plus a chrome guard rect) on the render
// task, and handleInput routes touch snapshots against that table on the loop
// task, gated by the uiReady handshake (same pattern as UiListActivity).
// render() builds into InteractionBuffer's non-published generation
// (beginPublishCycle()) and publishes it only once every hit() call for the
// frame is done (publish()), so handleInput()'s routePublished()/
// publishedData() reads on the loop task always see a complete table, never
// one render is mid-rebuilding. uiReady closes when show() replaces the
// popup's data, then stays open across ordinary repaints after the first
// publication so a release cannot be dropped during a highlight repaint.
class OptionPopup {
 public:
  void show(StrId titleId, const StrId* optionIds, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = I18N.get(optionIds[i]);
    }
    activate(currentIndex, std::move(onSelect));
  }

  void show(const char* titleStr, const char* const* options, int optionCount, int currentIndex,
            std::function<void(int)> onSelect) {
    title = titleStr;
    ownedStrings.resize(optionCount);
    for (int i = 0; i < optionCount; i++) {
      ownedStrings[i] = options[i];
    }
    activate(currentIndex, std::move(onSelect));
  }

  void show(StrId titleId, const std::vector<std::string>& options, int currentIndex,
            std::function<void(int)> onSelect) {
    title = I18N.get(titleId);
    ownedStrings = options;
    activate(currentIndex, std::move(onSelect));
  }

  bool handleInput(MappedInputManager& input, const std::function<void()>& requestUpdate) {
    if (!active) return false;

    // Match the render cap: only the first MAX_OPTIONS rows exist on screen,
    // so button wrap-around must not select an invisible option.
    const int total = static_cast<int>(ownedStrings.size());
    const int count = total > MAX_OPTIONS ? MAX_OPTIONS : total;
    if (holdFires && uiReady) {
      // A hold on an option fires it at once, flagged so a destructive one can skip its prompt.
      int hx = 0;
      int hy = 0;
      if (input.peekScreenLongPress(hx, hy)) {
        const freeink::ui::Interaction* hit = interactions.publishedHitAt(hx, hy);
        if (hit && hit->action == ACTION_OPTION) {
          input.takeScreenLongPress();
          pressRouted = false;
          selectedIndex = hit->value;
          active = false;
          selectionHeld = true;
          if (onSelectCallback) onSelectCallback(selectedIndex.load());
          selectionHeld = false;
          requestUpdate();
          return true;
        }
      }
    }
    const freeink::ui::InputSnapshot snap = touchSnapshotFrom(input);
    if (snap.touchPressed || snap.touchReleased || snap.touchHeld) {
      // Interactions are registered on the render task; only route once the
      // first render after show() has populated the table (uiReady handshake).
      if (uiReady) {
        if (readySeenMs == 0) readySeenMs = millis() | 1;
        if (snap.touchPressed) pressRouted = true;
        const freeink::ui::ActionEvent event = interactions.routePublished(snap);
        if (event && event.action == ACTION_OPTION) {
          // Tap released on an option: select it, fire, dismiss.
          pressRouted = false;
          selectedIndex = event.value;
          active = false;
          if (onSelectCallback) onSelectCallback(selectedIndex.load());
          requestUpdate();
          return true;
        }
        if (event && event.action == ACTION_CHROME) {
          // Taps on the dialog chrome (title, padding) keep the popup open.
          return true;
        }
        if (snap.touchReleased && snap.touchX >= 0 && !pressRouted) {
          // A lift whose touch-down was not routed here: either the host passes only lifts, or the
          // touch went down before the buttons were published. Judge it by where it landed. An
          // option fires. Elsewhere it dismisses, unless the buttons appeared only just now: then
          // the touch began before the popup could be seen and was not aimed at it.
          const freeink::ui::Interaction* hit = interactions.publishedHitAt(snap.touchX, snap.touchY);
          const bool justShown = millis() - readySeenMs < kFreshPopupMs;
          SdDebugLog::log("POP", "release without press at (%d,%d) hit=%d fresh=%d", snap.touchX, snap.touchY,
                          hit ? static_cast<int>(hit->action) : -1, justShown ? 1 : 0);
          if (hit && hit->action == ACTION_OPTION) {
            selectedIndex = hit->value;
            active = false;
            if (onSelectCallback) onSelectCallback(selectedIndex.load());
            requestUpdate();
          } else if (!(hit && hit->action == ACTION_CHROME) && !justShown) {
            active = false;
            requestUpdate();
          }
          return true;
        }
        if (snap.touchReleased && snap.touchX >= 0) {
          // Tap released outside the dialog: dismiss without firing. Swipe-end
          // releases arrive with -1,-1 coords and fall through (no dismiss).
          pressRouted = false;
          active = false;
          requestUpdate();
          return true;
        }
        if (snap.touchPressed) {
          // Touch-down on an option moves the highlight (route() latched the
          // hit as the active interaction; read it back, no re-hit-testing).
          const int16_t idx = interactions.activeIndex();
          if (idx >= 0) {
            const freeink::ui::Interaction& hit = interactions.publishedData()[idx];
            if (hit.action == ACTION_OPTION && selectedIndex != hit.value) {
              selectedIndex = hit.value;
              requestUpdate();
            }
          }
        }
      }
      if (snap.touchReleased) pressRouted = false;
      if (!snap.touchReleased || snap.touchX >= 0) return true;
    }

    const auto swipe = input.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const int rows = visibleOptions.load();
      pendingScroll.fetch_add(swipe == MappedInputManager::SwipeDir::Up ? rows : -rows);
      requestUpdate();
      return true;
    }

    if (input.wasPressed(MappedInputManager::Button::NavPrevious)) {
      selectedIndex = (selectedIndex - 1 + count) % count;
      pendingScroll = 0;
      followSelection = true;
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::NavNext)) {
      selectedIndex = (selectedIndex + 1) % count;
      pendingScroll = 0;
      followSelection = true;
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Confirm)) {
      active = false;
      swallowClosingRelease(input, MappedInputManager::Button::Confirm);
      if (onSelectCallback) onSelectCallback(selectedIndex.load());
      requestUpdate();
      return true;
    } else if (input.wasPressed(MappedInputManager::Button::Back)) {
      active = false;
      swallowClosingRelease(input, MappedInputManager::Button::Back);
      requestUpdate();
      return true;
    }
    return true;
  }

  bool processRender(GfxRenderer& renderer, const MappedInputManager& input) const {
    if (!active) return false;
    const auto popupLabels = input.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, popupLabels.btn1, popupLabels.btn2, popupLabels.btn3, popupLabels.btn4);
    render(renderer);
    renderer.displayBuffer();
    return true;
  }

  void render(const GfxRenderer& renderer) const {
    if (!active) return;
    namespace fui = freeink::ui;

    // Per-render target: a GfxRendererTarget is a renderer reference plus
    // three font ids, so rebuilding it here is trivially cheap and always
    // tracks the live orientation and uiScale fonts; a target held across
    // show() would stale-bind both after a rotation or scale change.
    fui::GfxRendererTarget target = makeUiTarget(renderer);
    // Frame stores a const DeviceContext&; keep it in a local that outlives
    // the frame (a deviceContext() temporary would dangle).
    const fui::DeviceContext device = target.deviceContext();
    // Routing happens on the loop task against the member buffer; the frame
    // itself never dispatches, so it gets an empty snapshot.
    const fui::InputSnapshot noInput{};

    // Builds into the generation handleInput()'s routePublished()/
    // publishedData() aren't currently reading, so the loop task never sees
    // this table mid-rebuild — see publish() below and
    // InteractionBuffer::beginPublishCycle().
    interactions.beginPublishCycle();
    fui::Frame<INTERACTION_CAPACITY> frame(target, device, noInput, interactions);

    const auto& metrics = UITheme::getInstance().getMetrics();
    const int totalOptions = static_cast<int>(ownedStrings.size());
    const uint8_t count = static_cast<uint8_t>(totalOptions > MAX_OPTIONS ? MAX_OPTIONS : totalOptions);

    const bool follow = followSelection.exchange(false);
    const int selected = selectedIndex.load();
    fui::DialogOption options[MAX_OPTIONS];
    for (uint8_t i = 0; i < count; ++i) {
      options[i].label = ownedStrings[i].c_str();
      options[i].action = ACTION_OPTION;
      options[i].value = static_cast<int16_t>(i);
      options[i].state = (i == selected) ? fui::StateFocused : fui::StateNormal;
    }

    fui::OptionDialogProps props;
    props.title = title.c_str();
    props.options = options;
    props.optionCount = count;
    props.verticalOptions = true;
    // Touch only: physical buttons stay on the legacy wrap/confirm path above,
    // so the buffer never competes with it for focus/confirm dispatch.
    props.inputMask = fui::InputTouch;
    props.titleText.font = fui::GfxRendererTarget::FONT_BODY;
    props.titleText.bold = true;
    props.titleText.align = fui::TextAlign::Center;
    // Option labels at the tier the theme asked for: base/Lyra/Vega put them at
    // the Settings row size (FONT_SMALL), RoundedRaff keeps them at body size.
    // The flag predates the FreeInkUI port, which drew every label at body size
    // and left the picker one tier above the list that opened it.
    props.buttonText.font =
        metrics.optionPopupUseSmallFont ? fui::GfxRendererTarget::FONT_SMALL : fui::GfxRendererTarget::FONT_BODY;
    const int16_t innerPadding = static_cast<int16_t>(metrics.optionPopupInnerPadding);
    props.padding = fui::Insets{innerPadding, innerPadding, innerPadding, innerPadding};
    props.gap = static_cast<int16_t>(metrics.optionPopupItemSpacing);
    // defaultPopupStyles() (the fallback fui::optionDialog uses when styles is
    // left unset) has no border, so the dialog frame drawn by the old
    // BaseTheme::drawOptionPopup outline is opted back in explicitly here,
    // reusing the same per-theme frame metrics that code used.
    props.styles = fui::defaultPopupStyles();
    props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
    props.styles.normal.borderWidth = static_cast<uint8_t>(metrics.popupFrameThickness);
    props.styles.normal.radius = static_cast<uint8_t>(metrics.popupCornerRadius);
    props.styles.selected = props.styles.normal;
    props.styles.focused = props.styles.normal;
    props.styles.active = props.styles.normal;
    props.styles.disabled = props.styles.normal;
    // Height stays on the body font regardless of the label tier: the rows are
    // tap targets, and shrinking them with the text would cost touch accuracy.
    props.buttonHeight =
        fui::clampI16(target.lineHeight(fui::GfxRendererTarget::FONT_BODY) + metrics.optionPopupSelectionVPadding * 2);

    // Fixed fraction of the screen, clamped by the theme's side margins; the
    // old max-text-width sizing is gone, long labels wrap inside the buttons.
    const auto safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
    const fui::Rect screen{fui::clampI16(safe.x), fui::clampI16(safe.y), fui::clampI16(safe.width),
                           fui::clampI16(safe.height)};
    const int16_t width =
        fui::clampI16(std::min<int>(screen.width * 3 / 4, screen.width - metrics.optionPopupDialogSideMargin * 2));
    props.visibleOptions = 1;
    const int singleOptionHeight = fui::optionDialogHeight(target, props, width);
    const int maxHeight = screen.height - metrics.optionPopupDialogSideMargin * 2;
    const int visibleCount =
        std::clamp(1 + (maxHeight - singleOptionHeight) / (props.buttonHeight + props.gap), 1, static_cast<int>(count));
    if (follow) {
      firstOption = fui::listTopIndexFor(selected, firstOption, visibleCount, count);
    }
    const int scroll = std::clamp(pendingScroll.exchange(0), -static_cast<int>(count), static_cast<int>(count));
    firstOption = std::clamp(firstOption + scroll, 0, count - visibleCount);
    visibleOptions = visibleCount;
    props.firstOption = static_cast<uint8_t>(firstOption);
    props.visibleOptions = static_cast<uint8_t>(visibleCount);
    const int16_t height = fui::optionDialogHeight(target, props, width);
    const fui::Rect dialogRect = fui::centeredRect(screen, fui::Size{width, height});

    // Chrome guard first, options after: route() scans newest-first, so the
    // option buttons win inside the dialog and the guard absorbs the rest.
    frame.hit(dialogRect, ACTION_CHROME, 0, fui::InputTouch);
    fui::optionDialog(frame, dialogRect, props);
    // Atomically make this generation the one handleInput() reads, now that
    // every hit() call for this frame is done.
    interactions.publish();
    uiReady = true;
  }

  bool isActive() const { return active; }
  // After show(): a hold on an option fires it too. Inside onSelect, selectionWasHeld() tells which.
  void enableHoldSelect() { holdFires = true; }
  bool selectionWasHeld() const { return selectionHeld; }

  // Close without firing the callback (the surface under the popup is going
  // away, e.g. its host screen closes from outside the popup's own input).
  void dismiss() {
    active = false;
    onSelectCallback = nullptr;
  }

  // A fixed cap keeps the DialogOption array on the stack and the interaction table
  // small; the dialog scrolls when they do not all fit. +1 slot for the chrome guard rect.
  // Public because callers that GENERATE their option list (rather than passing a
  // fixed enum) must check the count fits first -- past this cap the extra rows are
  // silently unreachable, so such a setting has to keep its cycle-in-place fallback.
  // 17: a per-book dictionary size row offers Global, Same as Main and the 15 vector sizes.
  static constexpr int MAX_OPTIONS = 17;

 private:
  static constexpr size_t INTERACTION_CAPACITY = MAX_OPTIONS + 1;
  static constexpr freeink::ui::ActionId ACTION_OPTION = 1;
  static constexpr freeink::ui::ActionId ACTION_CHROME = 2;

  // The popup closes on the button PRESS, so the matching release is still owed when the
  // screen underneath resumes reading input on the next frame. Hosts that act on a release
  // (Back exits, Confirm activates a row) would take it as their own -- dismissing the
  // dictionary picker on the definition screen also left the reader. Hand the release to
  // MappedInputManager's swallow list, which ActivityManager drains ahead of activity input.
  //
  // Only for a release that will actually arrive: Back is also aliased onto the left-edge
  // touch gesture, which has no physical button behind it and so would never clear the bit.
  // isPressed carries no such alias, which makes it the test for "a real button is down".
  static void swallowClosingRelease(const MappedInputManager& input, MappedInputManager::Button button) {
    if (input.isPressed(button)) input.suppressNextRelease(button);
  }

  void activate(int currentIndex, std::function<void(int)> onSelect) {
    const int count = std::min<int>(ownedStrings.size(), MAX_OPTIONS);
    selectedIndex = currentIndex >= 0 && currentIndex < count ? currentIndex : 0;
    firstOption = 0;
    visibleOptions = 1;
    pendingScroll = 0;
    followSelection = true;
    onSelectCallback = std::move(onSelect);
    uiReady = false;
    pressRouted = false;
    readySeenMs = 0;
    holdFires = false;
    selectionHeld = false;
    active = count > 0;
  }

  bool active = false;
  bool holdFires = false;
  bool selectionHeld = false;  // only true while onSelect runs for a hold
  std::string title;
  std::vector<std::string> ownedStrings;
  std::atomic<int> selectedIndex{0};
  // Only rendering moves the viewport; input queues scroll/follow requests.
  mutable int firstOption = 0;
  mutable std::atomic<int> visibleOptions{1};
  mutable std::atomic<int> pendingScroll{0};
  mutable std::atomic<bool> followSelection{true};
  std::function<void(int)> onSelectCallback;
  // Written by the render task (frame registration), routed by the loop task;
  // uiReady closes the rebuild window exactly like UiListActivity::uiReady.
  mutable freeink::ui::InteractionBuffer<INTERACTION_CAPACITY> interactions;
  mutable std::atomic<bool> uiReady{false};
  // A touch-down was routed while the buttons were published (loop task only). A lift without
  // one belongs to a touch that began before the popup could take it.
  bool pressRouted = false;
  // millis() when the loop first saw the buttons published (0 = not yet), and how long after that
  // a stray lift still counts as belonging to a touch that began before the popup showed.
  uint32_t readySeenMs = 0;
  static constexpr uint32_t kFreshPopupMs = 300;
};
