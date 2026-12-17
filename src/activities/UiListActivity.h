#pragma once

#include <atomic>

#include "activities/Activity.h"
#include "components/UITheme.h"  // Rect
#include "components/UiAppHost.h"
#include "util/ButtonNavigator.h"

// Base for activities hosting a single FreeInkUI list screen. UiAppHost owns
// the app-hosting protocol (render target, FreeInkApp, uiReady handshake);
// this base layers the list protocol on top: the touch-routing / swipe-scroll
// / button-navigation loop (swipes scroll the viewport without moving the
// selection; buttons move the selection and pull the viewport along via
// fui::ListNav), and the render skeleton (chrome, app, footer). Subclasses
// supply the data: item count, screen content, and what activating a row does.
//
// Screens that are not a single list (sliders, tab layouts, state machines)
// should NOT derive from this — they use UiAppHost directly.
class UiListActivity : public Activity, protected UiAppHost {
 public:
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 protected:
  // Base-owned row action; subclass-registered actions start at ACTION_USER.
  static constexpr freeink::ui::ActionId ACTION_ROW = 1;
  static constexpr freeink::ui::ActionId ACTION_USER = 2;

  UiListActivity(const char* name, GfxRenderer& renderer, MappedInputManager& mappedInput,
                 bool wantsTouchLongPress = false);

  // --- subclass contract -----------------------------------------------------
  // Current number of list rows (re-read every loop pass; may change).
  virtual int listCount() const = 0;
  // Build the screen: content margin, items, ListProps (call syncListViewport
  // right before screen.list). Runs on the render task via the base trampoline.
  virtual void buildScreen(UiScreen& screen) = 0;
  // Activate a row (touch tap or Confirm on the selection). Handlers that
  // leave this screen should call app.clearTapFlash() so a lingering flash
  // can't gray an unrelated element on the next render.
  virtual void activateIndex(int index) = 0;
  // Touch long-press on a row; only fires when the subclass opted in via the
  // wantsTouchLongPress constructor flag (rows must also carry InputLongPress).
  virtual void onRowLongPress(int index) {}
  // Swipe to delete (touch boards): whether a left swipe may reveal the trash on row `index`,
  // and what tapping that trash does. The base keeps the row selected first; the override
  // normally opens the screen's existing delete confirmation. A list opts in by also calling
  // configureSwipeDelete(screen, props) right before screen.list(props).
  virtual bool canSwipeDelete(int index) const { return false; }
  virtual void swipeDelete(int index) {}
  // A held trash: a screen whose single-item delete is cheap to lose deletes without its prompt.
  virtual void swipeDeleteHeld(int index) { swipeDelete(index); }
  // The selection/viewport state the loop, sync, and row dispatch operate on.
  // Default is the single `nav` member; UiTabListActivity redirects it to the
  // active tab's per-tab state.
  virtual freeink::ui::ListNav& activeNav() { return nav; }
  // Bounds-checked ACTION_ROW dispatch. Default: selection follows the tapped
  // row, then long-press/activate. UiTabListActivity remaps row -> ring.
  virtual void onRowAction(const freeink::ui::ActionEvent& event);
  // The button-navigation tail of loop(): press steps the selection, hold
  // jumps by page. UiTabListActivity replaces it with the ring walk.
  virtual void navigateButtons();
  // First hook in loop(); return true when the pass is consumed (popups, extra
  // buttons, gestures). Runs before the base button handling.
  virtual bool handleCustomInput() { return false; }
  // Back/Confirm handling; override wholesale for press/release or hold
  // variants. Return true when a button consumed the pass.
  virtual bool handleButtons();
  virtual void onBackButton() { finish(); }
  // Header band, drawn before the app renders. Default paints GUI.drawHeader
  // with headerTitle(); override either for custom chrome.
  virtual const char* headerTitle() const { return nullptr; }
  virtual void drawChrome();
  // Button hints, drawn after the app renders. Default: Back/Select/Up/Down.
  virtual void drawFooter();
  // Puts the drawn list frame on the panel.
  virtual void presentListFrame() { renderer.displayBuffer(); }

  // --- helpers ---------------------------------------------------------------
  // Measure visibleRows for the screen band, apply follow-on-build, clamp the
  // viewport, and write selection/viewport into props. Call from buildScreen
  // right before screen.list(props).
  // hasSubtitle: rows carry a second (subtitle) text line, so the theme's
  // *-with-subtitle row height applies instead of its single-line one (see
  // resolveRowHeight()).
  // minRowHeight: a floor for rows taller than the theme's (a list of pictures).
  void syncListViewport(UiScreen& screen, freeink::ui::ListProps& props, bool hasSubtitle = false,
                        int16_t minRowHeight = 0);
  // The row height every list in the app is laid out on, and the one place it is
  // decided. Also writes props.rowHeight (screen.list() would otherwise fall
  // back to the FreeInkUI theme token, not this value) and the minimum padding a
  // row that grows for a subtitle keeps.
  int16_t resolveRowHeight(freeink::ui::ListProps& props, bool hasSubtitle) const;
  // Move the selection to index and pull the viewport to it.
  void moveSelectionTo(int index);
  // Draw a list frame, repeating it while the list's layout feedback keeps
  // moving the viewport. Rows whose label wraps are taller than the
  // fixed-height estimate ListNav plans with, so a followed selection can land
  // past the rows list() actually drew; ListNav::onListRendered then advances
  // the viewport and asks for another build. Without this the corrected
  // viewport would only appear on the NEXT repaint — one visibly wrong e-ink
  // frame per navigation.
  //
  // `drawFrame` must repaint the whole frame (clear included), since each pass
  // redraws over the last. Function pointer + context rather than
  // std::function: no heap, no per-signature binary growth (CLAUDE.md).
  // render() uses it directly; subclasses that override render() should route
  // their clear/chrome/renderUi sequence through it.
  void renderListFrame(void (*drawFrame)(void*), void* ctx);

  // --- shared state ----------------------------------------------------------
  // Selection + viewport (selected/top/visibleRows/followOnBuild). Access via
  // activeNav() in shared code; `nav` is the single-list default storage.
  freeink::ui::ListNav nav;
  // Band the last build drew the list in, so the touch acknowledgment in onBeforeRoute()
  // can clamp a hit rect that ensureMinTouchRect grew past its row. Written by
  // syncListViewport on the render task and read by the loop task.
  Rect listBand_{};
  ButtonNavigator buttonNavigator;

 private:
  static void screenTrampoline(UiScreen& screen, void* user);
  static void rowActionTrampoline(const freeink::ui::ActionEvent& event, void* user);
  static bool canSwipeDeleteTrampoline(void* user, int index);
  // Named apart from UiAppHost::routeTouch so the host overload stays visible
  // (not name-hidden) to subclasses with extra touch surfaces.
  bool routeListTouch();
  // Tint the row a tap landed on before the dispatch that may leave this screen.
  void onBeforeRoute(const freeink::ui::InputSnapshot& snap) override;

  const bool wantsTouchLongPress;
  // Row (exclusive) the next frame's viewport must reach after a backward swipe; -1 for
  // none. Set by the loop task, consumed by renderListFrame() on the render task.
  std::atomic<int> pinEnd_{-1};
  // Press-origin latches for the default handleButtons(): a release only acts when its
  // press landed in this activity, so a screen opened mid-hold ignores the stale release
  // that ends the launching gesture instead of self-activating.
  bool backPressActive = false;
  bool confirmPressActive = false;
};
