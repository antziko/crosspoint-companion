#pragma once

#include <BoardConfig.h>
#include <HalGPIO.h>

#include "util/HomeButtonInput.h"

class GfxRenderer;

class MappedInputManager {
 public:
  enum class Button { Back, Confirm, Left, Right, Up, Down, Power, PageBack, PageForward, NavNext, NavPrevious };
  enum class SwipeDir { None, Left, Right, Up, Down };

  struct Labels {
    const char* btn1;
    const char* btn2;
    const char* btn3;
    const char* btn4;
  };

  MappedInputManager(HalGPIO& gpio, const GfxRenderer& renderer) : gpio(gpio), renderer(renderer) {}

  // Blocking transfer loops pump physical input themselves. Defer configured
  // Home-key actions so the next main-loop pass can dispatch them, while the
  // current action remains available for immediate Home cancellation.
  void update(bool deferHomeButtonAction = false) const;
  // applySwap=false reads the raw logical button without the orient-front-buttons
  // Left/Right swap, for callers (e.g. WordSelectNavigator) that do their own
  // orientation mapping.
  bool wasPressed(Button button, bool applySwap = true) const;
  bool wasReleased(Button button, bool applySwap = true) const;
  bool isPressed(Button button, bool applySwap = true) const;
  // Fires ONCE while the button is still down, as soon as it has been held for
  // thresholdMs, and marks the button's eventual release to be swallowed. Without
  // it a release-triggered action (page turn) would fire again on the way up.
  bool wasLongPressed(Button button, unsigned long thresholdMs) const;
  // True on the frame a suppressed release actually arrives; ActivityManager
  // consumes it ahead of activity input.
  bool consumeSuppressedRelease() const;
  // True when `button` resolves to a physical button that exists on this board. False on a
  // touch-only board (X4 Pro wires none of Back/Confirm/Left/Right), where an action bound
  // only to that button is unreachable and needs an on-screen target drawn for it instead.
  bool isAvailable(Button button) const;
  bool hasTouch() const;
  // True on boards with a capacitive Home key (X4 Pro), which frees the bottom
  // screen edge for a gesture of its own.
  bool hasHomeKey() const;
  bool wasScreenTapped(int& x, int& y) const;
  // Hands a tap the caller held back (logical coordinates) to the next frame's
  // wasScreenTapped, so it acts as if it had just landed.
  void replayTap(const int x, const int y) const {
    replayX_ = x;
    replayY_ = y;
    replayPending_ = true;
  }
  // A level, not an edge: true on EVERY frame a still contact has been held past the select delay,
  // at the point it landed (the keyboard's hold timer relies on that). Act on it idempotently
  // (move a highlight only when it changes), and judge "was this already selected?" once per
  // contact, before this contact's own selection move.
  bool wasScreenTouchDown(int& x, int& y) const;
  // The same, once the contact has rested at least `minHeldMs`.
  bool wasScreenTouchDownFor(int& x, int& y, unsigned long minHeldMs) const;
  // One-shot long-press from the SDK touch classifier, fired WHILE the finger
  // is still down (stationary contact held past the SDK threshold). Consuming
  // it suppresses the remainder of the contact — its continued hold and its
  // release edge — so the ensuing finger lift can't also tap-dismiss the popup
  // the long-press opened. The SDK owns that latch and self-clears it once the
  // contact ends.
  bool wasScreenLongPress(int& x, int& y) const;
  // The same hold, looked at without taking it: an on-screen button checks it lands on itself
  // before takeScreenLongPress(). A taken hold is no longer reported this frame, by either call.
  bool peekScreenLongPress(int& x, int& y) const;
  void takeScreenLongPress() const;
  bool isScreenTouchHeld(int& x, int& y) const;
  // Also follows the finger of a long-press already consumed (its contact is suppressed).
  bool isScreenContactAt(int& x, int& y) const;
  // Raw release edge, also true when the contact ended in a swipe or drag-off
  // (which wasScreenTapped never reports). InputSnapshot builders forward it
  // off-target so FreeInkUI routing clears its pressed-element state.
  bool wasScreenTouchReleased() const;
  bool wasTapInRect(int x, int y, int width, int height) const;
  bool wasListItemTapped(int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                         bool hasSubtitle) const;
  bool wasListItemTouchedDown(int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                              bool hasSubtitle) const;

  // Combined touch interaction for a band of equal rows with caller-supplied
  // geometry — the shared hit-test for lists the theme helpers above do not
  // cover (custom row heights, option prompts, menus). Down = a held
  // tap-candidate is on a row, every frame it is held (update the selection highlight
  // idempotently); Tap = a tap
  // released on one (activate). rowHeight limits the hit to the top rowHeight
  // px of each step (0 = the full step, no gap band).
  enum class RowTouch : uint8_t { None, Down, Tap };
  RowTouch rowTouch(int& row, int top, int rowStep, int rowCount, int xStart = 0, int xEnd = INT32_MAX,
                    int rowHeight = 0) const;
  // Horizontal variant for side-by-side button pairs (confirmation prompts).
  RowTouch colTouch(int& col, int left, int colStep, int colCount, int yStart, int yEnd, int colWidth = 0) const;

  // startX/startY, when given, receive where the swipe began (logical coordinates).
  SwipeDir wasSwipe(int* startX = nullptr, int* startY = nullptr) const;
  // Back = left-to-right swipe anchored at the left edge. Public so the reader
  // surface can exclude it from a plain SwipeDir::Right (see
  // ReaderUtils::handleBackNavigation).
  bool wasBackGesture() const;
  // The tap wasScreenTapped just reported at x was a Back swipe the panel caught only as a
  // brief, motionless contact in the swipe's start band. Not for a replayed tap.
  bool wasBackEdgeBrush(int x) const;
  bool wasHomeGesture() const;
  // A Home-key hold, for surfaces that want a second action from the key. Reads the
  // resolved action, so it stays true only while the hold is still mapped to a menu.
  bool wasHomeKeyHold() const;
  // Configured one-frame action, independent of the gesture that triggered it.
  HomeButtonAction homeButtonAction() const { return homeAction; }

  // Power double click (boards without a Home key; see powerDoubleClickAction). main.cpp
  // tracks the clicks and reports through the two setters, once per frame after update().
  bool powerDoubleClickEnabled() const;
  // Double click of POWER toggles the frontlight (X4 Pro, EEGO A4 with a light fitted).
  static bool powerLightDoubleClickEnabled();
  // A short power press for the Short Power Button action. With a double-click action set it
  // is the one-frame event main.cpp raises once the window passes without a second click;
  // otherwise it is the plain release.
  bool wasPowerShortPress() const;
  void setPowerShortPressFrame(const bool on) const { powerShortPressFrame = on; }
  // Back double click in the reader (boards without a Home key; see backDoubleClickAction).
  // main.cpp tracks the clicks: while a first click waits out the window its release is hidden,
  // and once the window passes it is handed on as a one-frame Back release.
  bool backDoubleClickEnabled() const;
  void setBackClickFrame(const bool hideRelease, const bool deliverRelease) const {
    backReleaseHidden = hideRelease;
    backReleaseFrame = deliverRelease;
  }
  // Runs `action` this frame as if the Home key had produced it, through the same dispatch.
  void raiseHomeButtonAction(const HomeButtonAction action) const { homeAction = action; }
  // Runs `action` on the next frame instead, for a screen that has to close first.
  void queueHomeButtonAction(const HomeButtonAction action) const { deferredHomeAction = action; }
  void resetHomeButtonInput() const {
    homeButtonInput.reset();
    deferredHomeAction = HomeButtonAction::Ignore;
  }
  bool wasMenuGesture() const;
  // Upward swipe starting at the bottom edge. On boards with no Home key this
  // IS the Home gesture; on home-key boards the edge is free and it can serve
  // as the reader-menu gesture instead.
  bool wasBottomEdgeUpSwipe() const;
  // The bottom-edge up-swipe as the reader-menu gesture (SHOW_READER_MENU's
  // Swipe Up option). Only meaningful on home-key boards; elsewhere the same
  // swipe is Home and this returns false.
  bool wasReaderMenuSwipeUp() const;
  // Top-edge down-swipe opens the light panel when the board has a frontlight.
  // ActivityManager consumes it before activity input.
  bool wasLightPanelGesture() const;
#if FREEINK_CAP_TOUCH
  // Power short-click acting as Confirm. On boards with no front buttons this
  // is the only Confirm there is, so wasPressed/wasReleased fold it in.
  bool wasPowerConfirmClick() const;
  // X4 Pro delays a single power click until its frontlight double-click window
  // expires. The main loop supplies that one-frame event here.
  void setPowerConfirmClickFrame(const bool clicked) { powerConfirmClickFrame = clicked; }
#endif
  bool wasAnyPressed() const;
  bool wasAnyReleased() const;
  unsigned long getHeldTime() const;

  // True when the ACTIVE SCREEN has already consulted a hold this frame -- it called
  // getHeldTime(), wasScreenLongPress() or wasHomeKeyHold(). Cleared by update(), so it
  // describes one input frame.
  //
  // Exists so main.cpp's global "hold = Refresh Screen" can stand down on a screen that owns
  // the gesture for something else, without every such screen having to remember to declare
  // it. Roughly a dozen do -- hold-to-delete on both bookmark lists, hold-to-pin in Font
  // Family and Text Settings, hold-for-info in Dictionary Select, duplicate-entry holds in the
  // OPDS and KOSync server lists, Home and Recent Books -- and a flag they each had to set
  // would fail by silently turning one of those into a screen refresh. Derived from the query
  // instead, it fails the safe way: a screen that looks at holds simply doesn't get the
  // global refresh.
  bool holdWasQueried() const { return holdQueried; }
  const GfxRenderer& getRenderer() const { return renderer; }
  Labels mapLabels(const char* back, const char* confirm, const char* previous, const char* next) const;
  // Returns the raw front button index that was pressed this frame (or -1 if none).
  int getPressedFrontButton() const;
  // True when the board wires any of the four raw front buttons -- the exact set
  // getPressedFrontButton() scans, so it answers for the remap screen rather than
  // for the remapped roles. False on a touch-only board (X4 Pro), where anything
  // that asks the user to press a front button can never complete.
  bool hasFrontButtons() const;

  // True when the given logical button currently resolves to the physical UP side
  // button (BTN_UP). Meaningful for Up / Down / PageBack / PageForward (it folds in
  // the Side Button Layout and the CW side-swap); false for any other button.
  // Callers that draw side-button clues by physical position use this to pick the
  // corner each label sits in. Returns false for PageBack/PageForward when the side
  // buttons are disabled.
  bool usesUpButton(Button button) const;

  // Swallow the release that ends a hold this code has already acted on, so the screen
  // underneath does not also read it as a tap. Public for the global hold handler in
  // main.cpp's loop, which acts outside any activity and so has no other way to say the
  // gesture was consumed; the touch path calls it internally from wasScreenLongPress().
  void suppressNextRelease(Button button) const;
  // Touch (taps, holds, swipes) read in this orientation (-1: the renderer's), for a screen whose
  // picture is drawn turned while the renderer keeps the reading orientation. Set each tick by
  // ActivityManager.
  void setSwipeOrientation(const int orientation) { swipeOrientation = static_cast<int8_t>(orientation); }
  // The screen size in the frame touch is read in.
  int swipeWidth() const;
  int swipeHeight() const;

 private:
  HalGPIO& gpio;
  const GfxRenderer& renderer;
#if FREEINK_CAP_TOUCH
  // One-frame latch set by the main loop; see setPowerConfirmClickFrame().
  bool powerConfirmClickFrame = false;
#endif

  bool mapButton(Button button, bool (HalGPIO::*fn)(uint8_t) const, bool applySwap = true) const;
  // Fetch the pending swipe (if any) and map both endpoints to logical screen coords
  bool decodeSwipe(int& sx, int& sy, int& ex, int& ey) const;
  int8_t swipeOrientation = -1;
  void toLogical(float nx, float ny, int& x, int& y) const;
  bool listItemFromPoint(int x, int y, int& index, int itemCount, int selectedIndex, int listTop, int listHeight,
                         bool hasSubtitle) const;
  void rememberTouchHeldTime() const;

  mutable HomeButtonInput homeButtonInput;
  // replayTap: pending until the next update(), then active for that one frame.
  mutable bool replayPending_ = false;
  mutable bool replayActive_ = false;
  mutable int replayX_ = 0;
  mutable int replayY_ = 0;
  mutable HomeButtonAction homeAction = HomeButtonAction::Ignore;
  mutable HomeButtonAction deferredHomeAction = HomeButtonAction::Ignore;
  mutable bool touchHeldOverrideValid = false;
  mutable unsigned long touchHeldOverrideMs = 0;
  mutable unsigned long touchHeldOverrideAt = 0;
  // One bit per Button. `fired` stops a long press repeating while still held and
  // is cleared on release; `suppressed` marks releases still owed a swallow.
  mutable uint16_t longPressFiredButtons = 0;
  mutable uint16_t suppressedReleaseButtons = 0;
  mutable bool powerShortPressFrame = false;
  mutable bool backReleaseHidden = false;
  mutable bool backReleaseFrame = false;
  // A Home-key Home action turned into Back for this frame (ActivityManager::homeKeyActsAsBack).
  mutable bool homeBackFrame = false;
  mutable bool holdQueried = false;     // see holdWasQueried(); cleared every update()
  mutable bool longPressTaken = false;  // a button acted on this frame's hold; cleared every update()
};
