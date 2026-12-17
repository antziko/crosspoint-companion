#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "settings/SettingsSection.h"
#include "util/ScreenshotInfo.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration

enum class HomeMenuItem { NONE, FILE_BROWSER, RECENTS, OPDS_BROWSER, READING_STATS, FILE_TRANSFER, SETTINGS_MENU };

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  // Drive the frame that OPENS a screen with the GC scrub while night mode is on. See the
  // definition for why only night mode, only on entry, and not across a transient screen.
  // leftTransient describes the screen being dropped on a pop, which the caller must read before
  // it destroys it; it is false everywhere else.
  void armEntryScrub(const Activity& incoming, bool leftTransient) const;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  // One per stack entry: the orientation to restore when that entry resumes, or -1. Set when the
  // entry pushed a screen while drawing turned (swipeOrientation()), which opens in that frame.
  std::vector<int8_t> stackOrientations;
  std::unique_ptr<Activity> currentActivity;

  void exitActivity(const RenderLock& lock);
  void restoreStackOrientation();

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace };
  PendingAction pendingAction = PendingAction::None;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // The Arduino loop task, captured in begin(). Only this task samples input, so only
  // its blocking RenderLock waits keep pumping the buttons.
  TaskHandle_t mainTaskHandle = nullptr;

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  std::atomic<bool> requestedUpdate{false};
  // Set by the main loop's Power + side-key combo; the next loop() goes Home (see requestHome).
  bool homeRequested_ = false;

  // Set true by the render task only while currentActivity->render() runs.
  // Read by the Push path as a race tripwire (must be false there now that
  // Push holds RenderLock). volatile: written by render task, read by main.
  volatile bool renderInProgress_ = false;

 public:
  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
    assert(renderingMutex != nullptr && "Failed to create rendering mutex");
    stackActivities.reserve(10);
    stackOrientations.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin();
  void loop();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // Allocating form of the above that degrades instead of aborting on OOM; every goTo* below
  // uses it. Definition (and the reasoning) live beside those in ActivityManager.cpp — it is
  // only ever instantiated there, so it does not need to be visible to other translation units.
  template <typename T, typename... Args>
  bool replaceActivityNoThrow(const char* what, Args&&... args);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer();
  void goToJoinNetwork();  // File Transfer straight into Join Network (post heap-defrag reboot)
  void goToUsbDrive();
  // openSection jumps straight into one group (End = the section list).
  void goToSettings(SettingsSection openSection = SettingsSection::End);
  void goToFileBrowser(std::string path = {});
  void goToRecentBooks();
  void goToReadingStats();
  void goToBrowser();
  void goToPlugins(bool showOpds);
  // allowFastInitialRefresh defaults true: an ordinary reader entry (book open
  // from the browser/home, end-of-book "open next") repaints over UI that a
  // fast/normal first paint clears well enough, so it must NOT flash on every
  // open. Callers that land the reader over a full-screen frame a fast diff can't
  // clear -- wake-from-sleep and KOReader sync return -- pass false to force the
  // initial HALF scrub (see ReaderActivity::initialRefreshCountdown). Cold boot is
  // handled explicitly in main.cpp via allowFastInitialReaderRefresh.
  void goToReader(std::string path, bool allowFastInitialRefresh = true);
  void goToSleep(bool fromTimeout = false);
  void goToBoot();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  void goToCrashReport();
  // cleanInitialRefresh forces Home's first paint to HALF instead of the FAST default, for
  // the one caller that lands Home over a retained sleep image (splashless wake, no frame
  // file). The reader equivalent is goToReader's allowFastInitialRefresh=false.
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE, bool cleanInitialRefresh = false);
  // Go Home on the next loop(), from wherever the user is: the Power + side-key combo, which has
  // to work even when the Home key or gesture has been remapped. Ignored while USB Drive owns
  // the SD card, since Home reads it.
  void requestHome() { homeRequested_ = true; }

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  bool requiresExclusiveStorageLoop() const;
  // Offer a *manual* sleep gesture to the active activity. Returns true if the activity
  // took it over (e.g. the reader showed a "sync before sleep" prompt), meaning the main
  // loop must NOT deep-sleep this iteration. Default activities return false → sleep proceeds.
  bool onManualSleepRequested();
  bool wantsManualSleepPrompt() const;
  bool manualSleepBlocked() const;
  // Tell the active activity that the framebuffer no longer holds what it drew. Call between
  // wiping the framebuffer outside a render and asking for the re-render, so activities that
  // repaint differentially drop their stale state first.
  void notifyFramebufferInvalidated();
  bool isReaderActivity() const;
  // Whether a direct jump to Home may replace the open screens: not already on Home alone, and
  // none of them busy (a transfer, update or USB drive holds preventAutoSleep).
  bool canJumpHome() const;
  // Turns GfxRenderer's clean-gap scrub on for X4 menus only (see CLEAN_GAP_SCRUB_MS). Run before
  // every render and once per main loop, so a screen change never paints under the old policy.
  void syncCleanGapScrub() const;
  // Whether the foreground screen keeps its header band; see Activity::keepsTopBar().
  bool foregroundKeepsTopBar() const;
  bool isInReaderContext() const;
  // The screen directly under the foreground one follows SETTINGS.displayOrientation.
  bool belowFollowsDisplayOrientation() const;
  // The reader itself is the active screen, not a child pushed over it.
  bool isReaderInForeground() const;
  // TouchDiag (temporary): the foreground screen's name.
  const char* foregroundName() const;
  // The Home key should close the top screen (as Back) instead of going Home: something is
  // open over a book. See Activity::homeKeyLeavesBook().
  bool homeKeyActsAsBack() const;
  bool foregroundHasFootnoteAction() const;
  bool skipLoopDelay() const;
  ScreenshotInfo getScreenshotInfo() const;
  void prepareForSleep();

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  void requestUpdateAndWait();
  // delay() for a message the user is reading (toast, confirmation flash). On the main
  // task the buttons are still sampled, so a click during the pause reaches the next frame.
  void holdForReading(unsigned long ms);
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
