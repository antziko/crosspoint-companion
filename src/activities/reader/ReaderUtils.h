#pragma once

#include <BoardConfig.h>
#include <CrossPointSettings.h>
#include <CrossPointState.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <components/bars/tap-zones.h>

#include <cctype>
#include <string_view>

#include "MappedInputManager.h"
#include "activities/ActivityManager.h"

namespace ReaderUtils {

constexpr unsigned long GO_HOME_MS = 1000;
constexpr unsigned long GO_BACK_OR_HOME_MS = GO_HOME_MS;
constexpr unsigned long SKIP_HOLD_MS = 700;
constexpr unsigned long BOOKMARK_HOLD_MS = 400;
constexpr unsigned long BOOKMARK_MESSAGE_DURATION_MS = 2500;
constexpr unsigned long DICTIONARY_MESSAGE_DURATION_MS = 1500;
// Inline flashcard-review tally toast. Longer than the others: it reports a result the
// user may want to actually read, not just an acknowledgement of their own action.
constexpr unsigned long INLINE_REVIEW_MESSAGE_DURATION_MS = 2500;

// A direction's gesture setting decides which inputs may turn the page that way.
// INVERTED_TAP is a tap mode that also mirrors the shared zones.
inline bool gestureAllowsSwipe(const uint8_t gesture) {
  return gesture == CrossPointSettings::TAP_AND_SWIPE || gesture == CrossPointSettings::SWIPE_ONLY;
}

inline bool gestureAllowsTap(const uint8_t gesture) {
  return gesture == CrossPointSettings::TAP_AND_SWIPE || gesture == CrossPointSettings::TAP_ONLY ||
         gesture == CrossPointSettings::INVERTED_TAP;
}

enum ReaderTouchAction : freeink::ui::ActionId {
  READER_TOUCH_PREV = 1,
  READER_TOUCH_NEXT = 3,
};

// Page progression follows the book's script, not the UI language: an RTL book
// pages the other way round, so its touch zones and swipe senses mirror. Matches
// the language tag's leading subtag only (he/iw/ar/fa), so "ar-EG" counts and
// "arn" (Mapudungun) does not.
inline bool isRtlBookLanguage(std::string_view tag) {
  if (tag.size() < 2 || (tag.size() > 2 && tag[2] != '-' && tag[2] != '_')) return false;
  const auto first = std::tolower(static_cast<unsigned char>(tag[0]));
  const auto second = std::tolower(static_cast<unsigned char>(tag[1]));
  return (first == 'h' && second == 'e') || (first == 'i' && second == 'w') || (first == 'a' && second == 'r') ||
         (first == 'f' && second == 'a');
}

inline void applyOrientation(GfxRenderer& renderer, const uint8_t orientation) {
  switch (orientation) {
    case CrossPointSettings::ORIENTATION::PORTRAIT:
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      break;
    case CrossPointSettings::ORIENTATION::INVERTED:
      renderer.setOrientation(GfxRenderer::Orientation::PortraitInverted);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CCW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
      break;
    default:
      break;
  }
}

// Outcome of resolveSideNavAction — what a non-reader screen should do in
// response to its physical side Up/Down button this frame.
enum class SideNavAction { NONE, STEP, ROTATE };

// Side Up/Down double as list navigation AND (when the user has opted in via
// SETTINGS.sideLongPressButtonBehavior == ORIENTATION_CHANGE) a hold gesture
// that cycles the non-reader display orientation -- mirroring the reader's
// hold-to-rotate. A single press can't safely fire both, so when the gesture
// is enabled a short press steps on release and the hold rotates the moment it
// crosses SKIP_HOLD_MS (wasLongPressed swallows that hold's release, as in
// detectPageTurn); otherwise we keep the snappier press-based single step.
inline SideNavAction resolveSideNavAction(const MappedInputManager& input, const MappedInputManager::Button button) {
  if (SETTINGS.sideLongPressButtonBehavior != SETTINGS.ORIENTATION_CHANGE) {
    return input.wasPressed(button) ? SideNavAction::STEP : SideNavAction::NONE;
  }

  if (input.wasLongPressed(button, SKIP_HOLD_MS)) return SideNavAction::ROTATE;
  return input.wasReleased(button) ? SideNavAction::STEP : SideNavAction::NONE;
}

// Cycles SETTINGS.displayOrientation by `step` (+1/-1, wrapping) and applies it
// immediately. Mirrors EpubReaderActivity's hold-to-rotate persistence.
inline void cycleDisplayOrientation(GfxRenderer& renderer, const int8_t step) {
  SETTINGS.displayOrientation =
      (SETTINGS.displayOrientation + step + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT;
  applyOrientation(renderer, SETTINGS.displayOrientation);
  SETTINGS.saveToFile();
}

struct PageTurnResult {
  bool prev;
  bool next;
  bool fromTilt;
  // True when the turn was triggered by a SIDE button (PageBack/PageForward)
  // rather than a FRONT button (Left/Right) / tilt / power. Lets the reader pick
  // a separate long-press behavior for side vs front buttons.
  bool fromSide;
};

inline PageTurnResult detectPageTurn(const MappedInputManager& input) {
  // Page turns fire on RELEASE when ANY long-press behavior is enabled (so the
  // hold can be measured first); otherwise on PRESS for snappier turns.
  const bool usePress =
      SETTINGS.longPressButtonBehavior == SETTINGS.OFF && SETTINGS.sideLongPressButtonBehavior == SETTINGS.OFF;
  const bool tiltNext = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedForward();
  const bool tiltPrev = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedBack();
  // The orient-front-buttons Left/Right swap is handled centrally in
  // MappedInputManager::mapButton, so read the logical buttons plainly here.
  const auto prevButton = MappedInputManager::Button::Left;
  const auto nextButton = MappedInputManager::Button::Right;

  // On the release path, also fire the moment the hold crosses SKIP_HOLD_MS
  // instead of waiting for the button to come up: the chapter skip is what that
  // hold is for, and holding with no feedback until release reads as a dead
  // button. wasLongPressed() swallows the release it pre-empts, so the page
  // does not also turn on the way up.
  const auto triggered = [&](const MappedInputManager::Button button) {
    if (usePress) return input.wasPressed(button);
    return input.wasLongPressed(button, SKIP_HOLD_MS) || input.wasReleased(button);
  };
  const bool sidePrev = triggered(MappedInputManager::Button::PageBack);
  const bool sideNext = triggered(MappedInputManager::Button::PageForward);
  const bool frontPrev = triggered(prevButton);
  const bool frontNext = triggered(nextButton);
  const bool powerTurn =
      SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN && input.wasPowerShortPress();

  const bool prev = tiltPrev || sidePrev || frontPrev;
  const bool next =
      tiltNext || sideNext || frontNext || powerTurn || input.homeButtonAction() == HomeButtonAction::NextPage;
  const bool fromSide = sidePrev || sideNext;
  return {prev, next, tiltPrev || tiltNext, fromSide};
}

// The reader-menu gesture actually in force on this board. Swipe Up is only
// offered where the Home key frees the bottom edge; settings.json is
// board-independent here, so a file written on an X4 Pro can carry SWIPE_UP
// onto a board where that swipe is already Home. Resolving it back to Tap
// keeps the menu reachable instead of silently stranding it.
inline uint8_t resolveShowReaderMenu(const MappedInputManager& input) {
  const uint8_t mode = SETTINGS.showReaderMenu;
  if (mode == CrossPointSettings::READER_MENU_SWIPE_UP && !input.hasHomeKey()) {
    return CrossPointSettings::READER_MENU_TAP;
  }
  return mode;
}

struct TouchPageTurn {
  bool prev;
  bool next;
  unsigned long heldMs;
};

inline TouchPageTurn detectTouchPageTurn(const GfxRenderer& /*renderer*/, const MappedInputManager& input,
                                         const bool rtlBook = false) {
  TouchPageTurn result{false, false, 0};
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) {
    return result;
  }

  const bool nextSwipes = gestureAllowsSwipe(SETTINGS.pageTurnGesture);
  const bool prevSwipes = gestureAllowsSwipe(SETTINGS.previousPageGesture);
  if (nextSwipes || prevSwipes) {
    // Swipes turn pages on either axis -- left or up = next, right or down = previous,
    // the same sense the lists page in. Taps stay free for the middle-third reader-menu
    // zone. A slow swipe never becomes a long-press chapter skip.
    const auto dir = input.wasSwipe();
    switch (dir) {
      case MappedInputManager::SwipeDir::Left:
        // Horizontal only: an RTL book pages the other way. The vertical cases
        // below follow the scroll sense, which reading direction does not flip.
        (rtlBook ? result.prev : result.next) = rtlBook ? prevSwipes : nextSwipes;
        break;
      case MappedInputManager::SwipeDir::Right:
        (rtlBook ? result.next : result.prev) = rtlBook ? nextSwipes : prevSwipes;
        break;
      case MappedInputManager::SwipeDir::Up:
        // A bottom-edge up-swipe is the board's own gesture wherever one is live: Home on
        // boards without a Home key, the reader menu where that variant is selected. The
        // rest of the screen pages. (The left-edge Back gesture is the horizontal
        // counterpart and is resolved the other way -- see backGestureIsPageTurn -- because
        // it is the page turn that has no alternative there.)
        if (!input.wasHomeGesture() && !(resolveShowReaderMenu(input) == CrossPointSettings::READER_MENU_SWIPE_UP &&
                                         input.wasReaderMenuSwipeUp())) {
          result.next = nextSwipes;
        }
        break;
      case MappedInputManager::SwipeDir::Down:
        // Top edge pulls the light panel (or the reader menu on a lightless touch board)
        // down; ActivityManager takes that one before the reader ever sees it on a
        // frontlight board, and this keeps the two apart on every other.
        if (!input.wasMenuGesture()) result.prev = prevSwipes;
        break;
      default:
        break;
    }
    // Only a swipe that actually paged ends the lookup. A swipe this direction pair
    // does not accept must fall through untouched, so the reader's own swipe handlers
    // (menu, panel paging) still see it -- wasSwipe() reads state, it consumes nothing.
    if (result.next || result.prev) return result;
  }

  const bool nextTaps = gestureAllowsTap(SETTINGS.pageTurnGesture);
  const bool prevTaps = gestureAllowsTap(SETTINGS.previousPageGesture);
  if (!nextTaps && !prevTaps) return result;

  int x = 0;
  int y = 0;
  if (!input.wasScreenTapped(x, y)) {
    return result;
  }
  // A left-edge swipe the panel lost after two frames arrives as a brief tap there. Where that
  // swipe pages back anyway (backGestureIsPageTurn), the tap does the same; where it means Back,
  // paging would be the wrong action, so the tap does nothing.
  if (input.wasBackEdgeBrush(x) &&
      !gestureAllowsSwipe(rtlBook ? SETTINGS.pageTurnGesture : SETTINGS.previousPageGesture)) {
    return result;
  }

  // The touch frame: a turned manga panel reads its zones across the glass as drawn.
  const int16_t width = static_cast<int16_t>(input.swipeWidth());
  const int16_t height = static_cast<int16_t>(input.swipeHeight());
  const int16_t zoneWidth = width / 3;
  // Either direction set to Inverted Tap mirrors the shared zones; RTL mirrors them
  // too, so both together cancel out.
  const bool invertedSetting = SETTINGS.pageTurnGesture == CrossPointSettings::INVERTED_TAP ||
                               SETTINGS.previousPageGesture == CrossPointSettings::INVERTED_TAP;
  const bool inverted = invertedSetting != rtlBook;

  if (nextTaps && prevTaps) {
    // Outer thirds only: the middle third is the reader-menu tap (isTouchMenuTap
    // below), so it must not double as a page turn.
    const freeink::ui::TapZone zones[] = {
        {freeink::ui::Rect{0, 0, zoneWidth, height}, inverted ? READER_TOUCH_NEXT : READER_TOUCH_PREV},
        {freeink::ui::Rect{static_cast<int16_t>(width - zoneWidth), 0, zoneWidth, height},
         inverted ? READER_TOUCH_PREV : READER_TOUCH_NEXT},
    };
    for (const auto& zone : zones) {
      if (!zone.enabled || !zone.rect.contains(static_cast<int16_t>(x), static_cast<int16_t>(y))) continue;
      result.prev = zone.action == READER_TOUCH_PREV;
      result.next = zone.action == READER_TOUCH_NEXT;
      break;
    }
  } else {
    // One direction only: give it both outer thirds rather than stranding half the
    // screen on a gesture nothing listens for. The middle third stays the menu's.
    const bool outerThird = x < zoneWidth || x >= width - zoneWidth;
    result.next = nextTaps && outerThird;
    result.prev = prevTaps && outerThird;
  }
  result.heldMs = gpio.lastTouchHeldMs();
  return result;
}

// A left-edge left-to-right swipe is the Back gesture (MappedInputManager::
// wasBackGesture) AND, where that direction accepts swipes, a page turn --
// and wasReleased(Button::Back) reports the gesture, so without this the
// gesture would close the book instead of paging. On the reading surface
// the page turn wins; the physical Back button and the bottom-edge up-swipe
// still exit. handleBackNavigation() drops the gesture unconditionally, so
// only the Epub reader (which does not use it) needs this.
//
// The swipe travels left-to-right, which pages back in an LTR book and forward
// in an RTL one -- so it is that direction's gesture setting that decides, and
// Back keeps working when only the other direction is on swipes.
inline bool backGestureIsPageTurn(const MappedInputManager& input, const bool rtlBook = false) {
  if (!SETTINGS.touchReaderControls) return false;
  return gestureAllowsSwipe(rtlBook ? SETTINGS.pageTurnGesture : SETTINGS.previousPageGesture) &&
         input.wasBackGesture();
}

// Tap in the middle third of the screen: the tap path into the reader menu on
// every touch board. The page-turn tap zones are the outer thirds, so the
// middle is free in tap mode. The Off/Swipe Up alternatives are only surfaced
// on home-key boards (SettingsList), where the menu stays reachable through
// the key's hold.
// A vertical swipe scrolls a panel's text: +1 for up (next), -1 for down (previous), 0 for
// anything else. Edge-anchored swipes stay with their own gestures (Home, menu, light panel).
inline int definitionScrollSwipe(const MappedInputManager& input) {
  if (!input.hasTouch()) return 0;
  if (input.wasHomeGesture() || input.wasMenuGesture() || input.wasLightPanelGesture()) return 0;
  switch (input.wasSwipe()) {
    case MappedInputManager::SwipeDir::Up:
      return 1;
    case MappedInputManager::SwipeDir::Down:
      return -1;
    default:
      return 0;
  }
}

// Touch off disables the tap like other page taps; Confirm, the Home key and the
// menu swipe still open the menu.
inline bool isTouchMenuTap(const GfxRenderer& /*renderer*/, const MappedInputManager& input) {
  if (!input.hasTouch()) return false;
  if (!SETTINGS.touchReaderControls) return false;
  if (resolveShowReaderMenu(input) != CrossPointSettings::READER_MENU_TAP) return false;
  int x = 0;
  int y = 0;
  if (!input.wasScreenTapped(x, y)) return false;
  const int width = input.swipeWidth();
  // Same boundary math as detectTouchPageTurn's outer zones, so the middle
  // band meets them with no dead column when width % 3 != 0.
  const int zoneWidth = width / 3;
  return x >= zoneWidth && x < width - zoneWidth;
}

// Reader menu opens on the menu edge-swipe or a middle-third tap. On home-key
// boards the key's own gestures are configured separately (Settings > Controls >
// Home Button); wasHomeKeyHold() is true only while the hold resolves to the menu,
// and the reader dispatches every other action itself.
// Menu gestures honor showReaderMenu independently of touchReaderControls,
// which only gates page-turn touch zones in detectTouchPageTurn().
inline bool isTouchMenuGesture(const GfxRenderer& renderer, const MappedInputManager& input) {
  // A Home-key hold is board input, not a touch-reader control. On a frontlight board the
  // top-edge swipe belongs to the light panel, which makes this the reliable way in.
  if (input.wasHomeKeyHold() && (SETTINGS.holdConfirmAction == CrossPointSettings::HOLD_CONFIRM_OFF ||
                                 SETTINGS.holdConfirmAction == CrossPointSettings::HOLD_CONFIRM_READER_MENU)) {
    return true;
  }
  if (!input.hasTouch()) return false;
  if (input.wasMenuGesture()) return true;
  // Bottom-edge up-swipe variant. wasReaderMenuSwipeUp() is already false
  // without a Home key, so this cannot steal the Home gesture.
  if (resolveShowReaderMenu(input) == CrossPointSettings::READER_MENU_SWIPE_UP && input.wasReaderMenuSwipeUp()) {
    return true;
  }
  return isTouchMenuTap(renderer, input);
}

// One helper, blocking or deferred: the async form starts the refresh and
// returns so the caller can overlap CPU work with the panel's refresh time.
// Async callers must not touch the framebuffer until
// renderer.waitRefreshComplete() and must rebuild the differential baseline
// before the next page turn (the tiled grayscale cleanup does).
inline void displayWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh, bool async = false,
                                    bool grayscaleFollows = false) {
  // On a panel whose grayscale planes need the controller's own base waveform
  // (X3: supportsAsyncGrayscaleBase() is false), an ordinary B/W refresh is not
  // a valid base — the gray pass that follows fades or speckles. Upstream #3439.
  const bool needsGrayscaleBase = grayscaleFollows && !renderer.supportsAsyncGrayscaleBase();
  // "Never": getRefreshFrequency() returns the DISABLED sentinel, parking the
  // counter negative. Guard it so a negative counter is never read as "due".
  const bool disabled = (pagesUntilFullRefresh == CrossPointSettings::REFRESH_COUNTDOWN_DISABLED);
  const bool maintenanceDue = !disabled && pagesUntilFullRefresh <= 1;

  if (maintenanceDue) {
    // One line per maintenance page (enable "SD Card Logging"), so the cadence can be
    // confirmed untethered. countdown=-2 is a forced scrub (residue, popup, first paint).
    SdDebugLog::log("RFRSH", "maint x3=%d countdown=%d", (int)renderer.isX3(), pagesUntilFullRefresh);
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    // The cleanup settles correctly only when the grayscale preconditioning
    // waveform runs after it and before the planes are written.
    if (needsGrayscaleBase) renderer.preconditionGrayscale();
    pagesUntilFullRefresh = SETTINGS.getEffectiveRefreshFrequency();
  } else {
    if (needsGrayscaleBase) {
      // Synchronous by design: displayGrayscaleBase has no async form.
      renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
    } else if (async) {
      renderer.displayBufferAsync(HalDisplay::FAST_REFRESH);
    } else {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    if (!disabled) pagesUntilFullRefresh--;
  }
}

// The combined-base form of displayWithRefreshCycle: stashes the B/W base without activating
// it, so the displayGrayBuffer() that follows commits base and grays as one waveform. The caller
// checks display.combinedGrayscaleBase() first, inside a ReaderRefreshScope.
inline void displayBaseWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  const bool disabled = (pagesUntilFullRefresh == CrossPointSettings::REFRESH_COUNTDOWN_DISABLED);
  const bool maintenanceDue = !disabled && pagesUntilFullRefresh <= 1;
  if (maintenanceDue) {
    SdDebugLog::log("RFRSH", "maint x3=%d countdown=%d", (int)renderer.isX3(), pagesUntilFullRefresh);
    renderer.displayCombinedGrayscaleBase(HalDisplay::HALF_REFRESH);
    pagesUntilFullRefresh = SETTINGS.getEffectiveRefreshFrequency();
  } else {
    renderer.displayCombinedGrayscaleBase(HalDisplay::FAST_REFRESH);
    if (!disabled) pagesUntilFullRefresh--;
  }
}

// Grayscale anti-aliasing pass. Renders content twice (LSB + MSB) to build
// the grayscale buffer. Only the content callback is re-rendered — status bars
// and other overlays should be drawn before calling this.
// Kept as a template to avoid std::function overhead; instantiated once per reader type.
template <typename RenderFn>
void renderAntiAliased(GfxRenderer& renderer, RenderFn&& renderFn) {
  if (!renderer.storeBwBuffer()) {
    LOG_ERR("READER", "Failed to store BW buffer for anti-aliasing");
    return;
  }

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
  renderFn();
  renderer.copyGrayscaleLsbBuffers();

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
  renderFn();
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);

  renderer.restoreBwBuffer();
}

// Book page presentation: lets the panel use its reading waveform.
struct ReaderRefreshScope {
  ReaderRefreshScope() { display.setReaderRefresh(true); }
  ~ReaderRefreshScope() { display.setReaderRefresh(false); }
  ReaderRefreshScope(const ReaderRefreshScope&) = delete;
  ReaderRefreshScope& operator=(const ReaderRefreshScope&) = delete;
};

struct BackNavCallback {
  void* ctx;
  void (*fn)(void*);
};

// Returns true if the back button was consumed (caller should return).
// Long press (>= GO_BACK_OR_HOME_MS):
// - default: go to file browser
// - with backShortToFileBrowser: go home
// Short press (< GO_BACK_OR_HOME_MS):
// - default: go home
// - with backShortToFileBrowser: go to file browser.
inline bool handleBackNavigation(const MappedInputManager& mappedInput, ActivityManager& activityManager,
                                 const char* filePath, BackNavCallback goHome) {
  // The reading surface deliberately has no swipe-to-exit path on any touch
  // board: the bottom-edge up-swipe already exits, and in swipe page-turn
  // mode a right swipe must page back instead. Back swipes stay available in menus and other activities; only
  // this reader-surface handler ignores them. Physical Back buttons are
  // unaffected: isPressed() is button-only, and this guard skips just the
  // gesture's own release frame.
  if (mappedInput.wasBackGesture()) {
    return false;
  }

  if (mappedInput.isPressed(MappedInputManager::Button::Back) && mappedInput.getHeldTime() >= GO_BACK_OR_HOME_MS) {
    if (SETTINGS.backShortToFileBrowser) {
      goHome.fn(goHome.ctx);
    } else {
      activityManager.goToFileBrowser(filePath);
    }
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && mappedInput.getHeldTime() < GO_BACK_OR_HOME_MS) {
    if (SETTINGS.backShortToFileBrowser) {
      activityManager.goToFileBrowser(filePath);
    } else {
      goHome.fn(goHome.ctx);
    }
    return true;
  }
  return false;
}

// Boards that render images as a 1-bit halftone instead of 4-level grayscale.
//
// X3: its 4-level grayscale waveform is too weak to carry an image.
//
// X4 Pro: grouped here on MEASURED BEHAVIOUR, not on a known hardware limit. A tone
// ramp photographed on device came back with source grays 0..170 all flat black and
// only 255 white -- levels 1 and 2 move no charge, so two thirds of the tone range is
// spent on levels that never reach the panel. Note this board shares the X4's
// controller, panel and grayscale LUT, so the root cause is more likely an X4 Pro
// init/waveform defect than a panel property; SettingsActivity drops fadingFix here
// for a related reason ("plain OTP waveform, no custom grayscale LUT"). Revisit this
// entry if the grayscale planes are ever made to drive on this board -- 4 working
// levels would beat the halftone. Pages with a picture can take the panel's own
// 4-gray image waveform instead (absoluteGrayImagePage).
inline bool oneBitImagePanel(const GfxRenderer& renderer) {
  return renderer.isX3() || BoardConfig::isX4Pro() || BoardConfig::isEegoA4();
}

// EEGO A4 and X4 Pro with Images = Gray: a page holding a picture is painted with the
// panel's 4-gray image waveform (full planes, renderer.imageGrayMode()) instead of the 1-bit
// halftone; their text-overlay gray crushes the middle levels. In night mode the renderer flips
// each plane and keeps the pictures in their own tones (invertAbsolutePlaneForNight).
inline bool absoluteGrayImagePage(const GfxRenderer& renderer, const bool hasLargeImage) {
  return hasLargeImage && (BoardConfig::isEegoA4() || BoardConfig::isX4Pro()) &&
         SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY &&
         renderer.grayscaleCapabilities(renderer.imageGrayMode()).supported();
}

#ifdef BOARD_HAS_PSRAM
// Both full gray planes, allocated on first use and kept: PSRAM only, never internal RAM.
inline HalMemory::PsramBuffer& grayPairPlanes() {
  static HalMemory::PsramBuffer planes;
  return planes;
}
#endif

// Adds the 4-level gray of a frame whose B/W base is already on the panel: `draw` repaints the
// frame's content once per plane. A strip panel streams each plane in bands and keeps the B/W
// framebuffer; any other parks it and restores it. False when the memory for either is not there,
// leaving the frame B/W. textOnly: no images in the frame, so a PSRAM board can draw both planes
// in one pass (image writers decode per plane and are not paired).
inline bool paintGrayPlanes(GfxRenderer& renderer, void (*draw)(void*), void* ctx, const bool textOnly = false) {
  if (renderer.supportsStripGrayscale()) {
    constexpr int kStripRows = 80;
    const int gh = renderer.getDisplayHeight();
    const int gwBytes = renderer.getDisplayWidthBytes();
#ifdef BOARD_HAS_PSRAM
    if (textOnly) {
      const size_t planeBytes = static_cast<size_t>(gwBytes) * gh;
      auto& planes = grayPairPlanes();
      if (!planes) planes = HalMemory::allocatePsram(2 * planeBytes);
      if (planes) {
        uint8_t* lsb = planes.get();
        uint8_t* msb = planes.get() + planeBytes;
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        renderer.beginGrayPairTarget(lsb, msb, gh);
        renderer.clearScreen(0x00);
        draw(ctx);
        renderer.endStripTarget();
        renderer.writeGrayscalePlaneStrip(true, lsb, 0, gh);
        renderer.writeGrayscalePlaneStrip(false, msb, 0, gh);
        renderer.setRenderMode(GfxRenderer::BW);
        renderer.displayGrayBuffer();
        renderer.cleanupGrayscaleWithFrameBuffer();
        return true;
      }
    }
#endif
    auto scratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(gwBytes) * kStripRows);
    if (!scratch) {
      LOG_ERR("RDR", "OOM: grayscale strip scratch (%d bytes)", gwBytes * kStripRows);
      return false;
    }
    for (int plane = 0; plane < 2; plane++) {
      const bool lsb = plane == 0;
      renderer.setRenderMode(lsb ? GfxRenderer::GRAYSCALE_LSB : GfxRenderer::GRAYSCALE_MSB);
      for (int y = 0; y < gh; y += kStripRows) {
        const int rows = gh - y < kStripRows ? gh - y : kStripRows;
        renderer.beginStripTarget(scratch.get(), y, rows);
        renderer.clearScreen(0x00);
        draw(ctx);
        renderer.endStripTarget();
        renderer.writeGrayscalePlaneStrip(lsb, scratch.get(), y, rows);
      }
    }
    renderer.setRenderMode(GfxRenderer::BW);
    renderer.displayGrayBuffer();
    renderer.cleanupGrayscaleWithFrameBuffer();
    return true;
  }
  if (!renderer.storeBwBuffer()) {
    LOG_ERR("RDR", "Gray pass skipped: B/W frame could not be parked");
    return false;
  }
  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
  draw(ctx);
  renderer.copyGrayscaleLsbBuffers();
  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
  draw(ctx);
  renderer.copyGrayscaleMsbBuffers();
  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  renderer.restoreBwBuffer();
  return true;
}

}  // namespace ReaderUtils
