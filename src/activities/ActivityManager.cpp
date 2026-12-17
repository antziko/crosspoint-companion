#include "ActivityManager.h"

#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <SdDebugLog.h>
#include <VectorFontSupport.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "OpdsServerStore.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "components/UITheme.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "home/RecentBooksActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "reader/ReaderActivity.h"
#include "reader/ReadingStatsActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsListActivity.h"
#include "util/HangTrace.h"
#include "util/TouchDiag.h"
#if FREEINK_CAP_FRONTLIGHT
#include "util/FrontlightPanelActivity.h"
#endif
#include "util/FullScreenMessageActivity.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

void ActivityManager::begin() {
  mainTaskHandle = xTaskGetCurrentTaskHandle();
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS
  // FreeType rasterization also runs on this task, and the deepest observed chain is a glyph
  // fault DURING LAYOUT: expat + parser + line-layout frames (~3.5KB on Xtensa) with the scan
  // converter's FT_RENDER_POOL_SIZE (4KB) stack-resident band pool on top — a measured ~8KB
  // peak on top of the indexing depth below. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 20480;
#else
  constexpr uint32_t renderTaskStackBytes = 12288;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          // EPUB section indexing (createSectionFile: expat parse + block
                          // layout + hyphenation + text measurement) runs on this task and
                          // is a deep call chain. 8192 left almost no margin and could
                          // corrupt/crash on complex chapters; 12288 gives headroom.
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available

  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  // Quiet spell after a render before renderIdleWork(): rapid page flips skip it.
  // Later slices of the same idle work follow after a short gap, so a page turn still preempts it.
  constexpr TickType_t kIdleWorkDelay = pdMS_TO_TICKS(400);
  constexpr TickType_t kIdleWorkNextDelay = pdMS_TO_TICKS(30);
  bool idleWorkDue = false;
  bool idleWorkMore = false;
  while (true) {
    HangTrace::mark(HangTrace::Render, HangTrace::RenderWait);
    const TickType_t wait = !idleWorkDue ? portMAX_DELAY : idleWorkMore ? kIdleWorkNextDelay : kIdleWorkDelay;
    if (ulTaskNotifyTake(pdTRUE, wait) == 0) {
      HangTrace::mark(HangTrace::Render, HangTrace::RenderRun);
      RenderLock lock;
      if (currentActivity) {
        HalPowerManager::Lock powerLock;
        idleWorkMore = currentActivity->renderIdleWork();
      } else {
        idleWorkMore = false;
      }
      idleWorkDue = idleWorkMore;
      continue;
    }
    idleWorkDue = true;
    idleWorkMore = false;
    HangTrace::mark(HangTrace::Render, HangTrace::RenderRun);
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      // Night mode inverts the whole UI. Resolving the output polarity here, once
      // per render, means no activity manages the flag itself; SleepActivity is the
      // one exception (it paints from onEnter, outside this resolution) and clears
      // it explicitly.
      display.setInverted(SETTINGS.screenInverted != 0);
      syncCleanGapScrub();
      renderInProgress_ = true;
      currentActivity->render(std::move(lock));
      renderInProgress_ = false;
    }
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  // A release pre-empted by a long press must not reach the activity, or the
  // page would turn again on the way up. Only page buttons arm this today.
  if (mappedInput.consumeSuppressedRelease()) return;

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    homeRequested_ = false;
    // USB Drive owns the raw SD card. Run only its loop: every branch below can
    // reach a filesystem user (home gesture, frontlight sheet, pending activity
    // transitions), and the volume they would touch is detached.
    currentActivity->loop();
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  if (currentActivity) {
    if (homeRequested_) {
      homeRequested_ = false;
      if (!currentActivity->isHomeActivity()) {
        goHome();
        return;
      }
    }
    mappedInput.setSwipeOrientation(currentActivity->swipeOrientation());
    if (!currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

#if FREEINK_CAP_FRONTLIGHT
    // Tap-first control-center entry: a tap on the header band of the top-level
    // tab screens opens it, mirroring the top-edge swipe (which some panels'
    // etched glass makes unreliable). The reader keeps its clean page — there is
    // no header there to tap. Touch boards only, like the swipe itself.
    // The band height comes from the theme rather than a literal, because it
    // varies per theme here and the top bar can be turned off outside Home.
    // A screen whose own header band is a control keeps it and stays off this
    // list: this runs BEFORE currentActivity->loop(), so claiming the tap here
    // means the activity never sees it. The File Browser's header is its
    // show-hidden-files toggle (FileBrowserActivity::loop), so the panel is
    // reached from there by the top-edge swipe below.
    bool headerTap = false;
    if (mappedInput.hasTouch() && (currentActivity->name == "Home" || currentActivity->name == "Settings" ||
                                   currentActivity->name == "NetworkModeSelection")) {
      const auto& metrics = UITheme::getInstance().getMetrics();
      const int bandBottom = metrics.topPadding + metrics.headerHeight;
      int tx = 0;
      int ty = 0;
      // The header back button shares this band on Settings / NetworkModeSelection; its taps
      // stay Back rather than opening the frontlight panel.
      headerTap = mappedInput.wasScreenTapped(tx, ty) && ty < bandBottom && !HeaderBackTapTarget::contains(tx, ty);
    }
    // Top-edge down-swipe opens the frontlight panel, ahead of activity input so
    // it works from every screen. Suppressed while the panel itself is up, where
    // the same edge would immediately reopen it.
    if (currentActivity->name != "FrontlightPanel" && (headerTap || mappedInput.wasLightPanelGesture())) {
      // Over a turned picture (a manga panel) the push turns the sheet with it.
      pushActivity(std::make_unique<FrontlightPanelActivity>(renderer, mappedInput));
      return;
    }
#endif

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    TouchDiag::Scope diagScope("loop");
    currentActivity->loop();
  }

  while (pendingAction != PendingAction::None) {
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);
      // Read before exitActivity() destroys it: on a pop, the screen being left is what the
      // panel is actually showing, so it decides whether the frame underneath needs driving.
      const bool leftTransient = currentActivity->isTransientScreen();

      // A missing book can pop the reader before it paints over the A4 splash.
      const bool cleanHome = BoardConfig::isEegoA4() && stackActivities.empty() && currentActivity->isReaderActivity();
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome(HomeMenuItem::NONE, cleanHome);
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        restoreStackOrientation();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Resume before the handler so a handler that immediately pushes again re-pauses cleanly.
        currentActivity->onResume();
        // One-shot: the resumed screen has had its chance to adopt a control-center
        // orientation change, so it must not reach the screen after it.
        APP_STATE.pendingOrientation = CrossPointState::NO_ORIENTATION_REQUEST;
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          armEntryScrub(*currentActivity, leftTransient);
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      if (pendingAction == PendingAction::Replace) {
        // Replace needs lock because it calls onExit() which may render
        RenderLock lock;
        exitActivity(lock);
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
          restoreStackOrientation();
        }
        pendingAction = PendingAction::None;
        currentActivity = std::move(pendingActivity);
        lock.unlock();  // onEnter may acquire its own lock
        armEntryScrub(*currentActivity, /*leftTransient=*/false);
        currentActivity->onEnter();
      } else if (pendingAction == PendingAction::Push) {
        // Push MUST hold RenderLock across the pause/swap. Without it, the
        // render task can be mid-render() on the outgoing activity while the
        // main task runs the incoming activity's onEnter() — both touch the
        // shared GfxRenderer + SdCardFont state (overflow ring, advance table,
        // fullIntervals) with no mutex, causing a use-after-free in
        // onGlyphMiss (intermittent blank-panic reboot). render(std::move(lock))
        // holds this mutex, so acquiring it here blocks until any in-flight
        // render completes (up to ~1s e-ink refresh) — the correctness cost
        // of the previous lock-free fast path.
        RenderLock lock;
        if (renderInProgress_) {
          // Tripwire: with the lock held the render task cannot be rendering.
          // If this ever fires the race window has reopened.
          LOG_ERR("ACT", "PUSH while renderInProgress=1 task=%p", xTaskGetCurrentTaskHandle());
        }
        // A screen opened over a turned picture (a manga panel) opens in that picture's frame.
        const int turned = currentActivity->swipeOrientation();
        currentActivity->onPause();
        stackOrientations.push_back(turned >= 0 ? static_cast<int8_t>(renderer.getOrientation()) : int8_t{-1});
        if (turned >= 0) renderer.setOrientation(static_cast<GfxRenderer::Orientation>(turned));
        stackActivities.push_back(std::move(currentActivity));
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
        pendingAction = PendingAction::None;
        currentActivity = std::move(pendingActivity);
        lock.unlock();  // onEnter may acquire its own lock / call requestUpdateAndWait
        armEntryScrub(*currentActivity, /*leftTransient=*/false);
        currentActivity->onEnter();
      }

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

// The default FAST is a partial differential: a screen change drives the changed pixels too briefly
// to erase the previous screen completely, and what is left surfaces under the screen the user then
// sits on (the Home screen readable through a book's first page). So the frame that OPENS a screen
// is driven with the scrub instead, when Clean on Screen Change asks for it. Repaints within the screen stay FAST:
// moving a highlight must not cost a full waveform.
//
// SCRUB rather than HALF for the X3 reason in GfxRenderer::applyDwellScrub: same panel waveform,
// without the three-pass resync HALF forces there. A screen whose first paint asks for more than
// FAST keeps it (GfxRenderer::applyPromotedRefresh).
//
// Transient screens are exempt (Activity::isTransientScreen): a modal prompt, the control-centre
// sheet and the word-select overlay are passed through in seconds, far short of the dwell that
// makes the under-drive visible, so scrubbing into them was pure flash. leftTransient is the same
// exemption for the way out, and is set on a POP only -- there the screen being dropped is the
// frame on the glass, so dismissing a prompt or the sheet restores what it covered rather than
// changing the screen. On a push the outgoing screen merely pauses underneath and says nothing
// about the incoming frame; reading it there would have swallowed the scrub that opens a
// definition from the word-select overlay.
//
// One dictionary lookup cost six full-panel waveforms; it now costs two -- the definition opening
// (here) and the page coming back (DictionaryDefinitionActivity::onExit, which arms the paint
// that replaces the definition, because the overlay it pops through never repaints).
void ActivityManager::armEntryScrub(const Activity& incoming, const bool leftTransient) const {
  if (!SETTINGS.cleanOnScreenChange()) return;
  if (leftTransient || incoming.isTransientScreen()) return;
  // EEGO A4 and X4 Pro: light Settings screens are mostly white and leave no ghost worth a full
  // clean per menu. Dark ones keep it: their black field greys and ghosts within a few menus.
  if ((BoardConfig::isEegoA4() || BoardConfig::isX4Pro()) && incoming.name == "Settings" && !renderer.isInverted()) {
    SdDebugLog::log("GFX", "entry scrub skipped screen=Settings");
    return;
  }
  renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, incoming.name.c_str());
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  // The outgoing screen's header back rect must not eat taps on the next screen; the next
  // header draw re-records it.
  HeaderBackTapTarget::clear();
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  mappedInput.resetHomeButtonInput();
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    armEntryScrub(*currentActivity, /*leftTransient=*/false);
    currentActivity->onEnter();
  }
}

// Every goTo* below replaces the current screen, so a failed allocation must not abort: with
// -fno-exceptions `std::make_unique` calls abort() on OOM and the device reboots mid-navigation.
// Constructing through this instead leaves the user on the screen they were already on, which is
// always a better outcome than a reboot and is usually recoverable (back out, free some heap,
// retry). The template adds nothing over the std::make_unique<T> it replaces — that was already
// instantiated per activity type here.
template <typename T, typename... Args>
bool ActivityManager::replaceActivityNoThrow(const char* what, Args&&... args) {
  auto activity = makeUniqueNoThrow<T>(std::forward<Args>(args)...);
  if (!activity) {
    LOG_ERR("ACT", "OOM allocating %s; staying on the current screen", what);
    return false;
  }
  replaceActivity(std::move(activity));
  return true;
}

void ActivityManager::goToFileTransfer() {
  replaceActivityNoThrow<CrossPointWebServerActivity>("CrossPointWebServer", renderer, mappedInput);
}

void ActivityManager::goToJoinNetwork() {
  // Post heap-defrag reboot: enter the web-server activity straight in Join
  // Network mode (skips mode selection, does not reboot again).
  replaceActivityNoThrow<CrossPointWebServerActivity>("CrossPointWebServer", renderer, mappedInput,
                                                      /*startInJoinNetwork=*/true);
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  replaceActivityNoThrow<UsbDriveActivity>("UsbDrive", renderer, mappedInput);
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

void ActivityManager::goToSettings(const SettingsSection openSection) {
  replaceActivityNoThrow<SettingsListActivity>("Settings", renderer, mappedInput, openSection);
}

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivityNoThrow<FileBrowserActivity>("FileBrowser", renderer, mappedInput, std::move(path));
}

void ActivityManager::goToRecentBooks() {
  replaceActivityNoThrow<RecentBooksActivity>("RecentBooks", renderer, mappedInput);
}

void ActivityManager::goToReadingStats() {
  replaceActivityNoThrow<ReadingStatsActivity>("ReadingStats", renderer, mappedInput);
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivityNoThrow<OpdsBookBrowserActivity>("OpdsBookBrowser", renderer, mappedInput, servers[0]);
  } else {
    replaceActivityNoThrow<OpdsServerListActivity>("OpdsServerList", renderer, mappedInput, true);
  }
}

void ActivityManager::goToPlugins(const bool showOpds) {
  replaceActivityNoThrow<PluginCatalogActivity>("PluginCatalog", renderer, mappedInput, showOpds, /*rootMode=*/true);
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  replaceActivityNoThrow<ReaderActivity>("Reader", renderer, mappedInput, std::move(path), allowFastInitialRefresh);
}

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivityNoThrow<SleepActivity>("Sleep", renderer, mappedInput, fromTimeout);
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivityNoThrow<BootActivity>("Boot", renderer, mappedInput); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivityNoThrow<FullScreenMessageActivity>("FullScreenMessage", renderer, mappedInput, std::move(message),
                                                    style);
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem, bool cleanInitialRefresh) {
  // EEGO A4: after a gray reader page, a fast refresh leaves the page ghosting in Home's
  // dithered areas.
  if (BoardConfig::isEegoA4() && isReaderActivity()) cleanInitialRefresh = true;
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "RecentBooks") {
      initialMenuItem = HomeMenuItem::RECENTS;
    } else if (activityName == "OpdsBookBrowser" || activityName == "PluginCatalog") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "ReadingStats") {
      initialMenuItem = HomeMenuItem::READING_STATS;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  replaceActivityNoThrow<HomeActivity>("Home", renderer, mappedInput, initialMenuItem, cleanInitialRefresh);
}
void ActivityManager::goToCrashReport() { replaceActivityNoThrow<CrashActivity>("Crash", renderer, mappedInput); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  // The parent's header back rect must not route taps on the pushed screen, which may draw
  // no header of its own.
  HeaderBackTapTarget::clear();
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

bool ActivityManager::manualSleepBlocked() const {
  if (currentActivity && currentActivity->blocksManualSleep()) return true;
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->blocksManualSleep(); });
}

bool ActivityManager::onManualSleepRequested() {
  if (manualSleepBlocked()) return true;  // swallowed: the prompt stays up
  return currentActivity && currentActivity->onManualSleepRequested();
}

bool ActivityManager::wantsManualSleepPrompt() const {
  return manualSleepBlocked() || (currentActivity && currentActivity->wantsManualSleepPrompt());
}

void ActivityManager::notifyFramebufferInvalidated() {
  if (currentActivity) currentActivity->onFramebufferInvalidated();
}

bool ActivityManager::foregroundKeepsTopBar() const {
  // Nothing in the foreground yet (boot): keep the band rather than briefly collapsing it.
  return !currentActivity || currentActivity->keepsTopBar();
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::canJumpHome() const {
  if (!currentActivity) return false;
  if (stackActivities.empty() && currentActivity->isHomeActivity()) return false;
  if (currentActivity->preventAutoSleep()) return false;
  return std::none_of(stackActivities.begin(), stackActivities.end(),
                      [](const auto& activity) { return activity->preventAutoSleep(); });
}

void ActivityManager::syncCleanGapScrub() const {
  // The menu chrome burn-in it relieves was seen on the X4 only; elsewhere it would only add
  // flashes. Not deviceIsX4(): every S3 board reports X4 there (X4 Pro, EEGO A4).
  static const bool boardWants = BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4;
  renderer.setCleanGapScrub(boardWants && !isInReaderContext());
  // EEGO A4 night mode: each fast paint pushes the held-black background further, and outside
  // the reader nothing else cleans it (a progress screen repaints for minutes).
  static constexpr uint8_t kEegoNightFastScrubEvery = 15;
  renderer.setNightFastScrubEvery(BoardConfig::isEegoA4() && !isInReaderContext() ? kEegoNightFastScrubEvery : 0);
}

bool ActivityManager::isInReaderContext() const {
  if (currentActivity && currentActivity->isReaderActivity()) {
    return true;
  }
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity && activity->isReaderActivity(); });
}

// Called under RenderLock as an entry leaves the stack: puts back the orientation its push turned.
void ActivityManager::restoreStackOrientation() {
  if (stackOrientations.empty()) return;
  const int8_t saved = stackOrientations.back();
  stackOrientations.pop_back();
  if (saved >= 0) renderer.setOrientation(static_cast<GfxRenderer::Orientation>(saved));
}

bool ActivityManager::belowFollowsDisplayOrientation() const {
  return !stackActivities.empty() && stackActivities.back() && stackActivities.back()->followsDisplayOrientation();
}

const char* ActivityManager::foregroundName() const { return currentActivity ? currentActivity->name.c_str() : "-"; }

bool ActivityManager::homeKeyActsAsBack() const {
  return currentActivity && !currentActivity->homeKeyLeavesBook() && !currentActivity->isHomeActivity() &&
         isInReaderContext();
}

bool ActivityManager::isReaderInForeground() const { return currentActivity && currentActivity->isReaderActivity(); }

bool ActivityManager::foregroundHasFootnoteAction() const {
  return currentActivity && currentActivity->hasFootnoteAction();
}

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  // Tell the power manager the loop is parked here: it cannot poll input until the
  // render finishes, so the BUSY-wait slice hook should not yield to it meanwhile.
  powerManager.noteRenderWaitBegin();
  if (xTaskGetCurrentTaskHandle() == mainTaskHandle) {
    TouchDiag::Scope diagScope("renderWait");
    // Same 10 ms button sampling as a blocking RenderLock: the wait spans a whole refresh.
    while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10)) == 0) {
      gpio.pumpButtons();
    }
  } else {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  }
  powerManager.noteRenderWaitEnd();
}

void ActivityManager::holdForReading(const unsigned long ms) {
  if (xTaskGetCurrentTaskHandle() != mainTaskHandle) {
    delay(ms);
    return;
  }
  const unsigned long start = millis();
  while (millis() - start < ms) {
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio.pumpButtons();
  }
}

// RenderLock

// The rendering mutex is a plain (non-recursive) FreeRTOS mutex: a second take from the
// task that already holds it blocks forever, which surfaces as a silent hang rather than
// a crash — so both constructors assert on it, the same guard requestUpdateAndWait()
// carries. A reboot is recoverable; a hung main task is not. Code reached from a path that may already hold the lock
// (ActivityManager calls onExit()/onResume() with it held) must park the work for a
// context that does not, not lock again.
#define ASSERT_RENDER_LOCK_NOT_HELD()                                                               \
  assert(xSemaphoreGetMutexHolder(activityManager.renderingMutex) != xTaskGetCurrentTaskHandle() && \
         "RenderLock is not recursive: this task already holds it")

RenderLock::RenderLock(const Mode mode) {
  ASSERT_RENDER_LOCK_NOT_HELD();
  if (mode == Mode::Blocking && xTaskGetCurrentTaskHandle() == activityManager.mainTaskHandle) {
    // The render task holds this lock through a whole e-ink refresh (up to ~3 s on X3),
    // and the main loop samples no buttons while parked here. Keep sampling at the
    // loop's 100 Hz cadence so a click inside the wait still reaches the next frame.
    TouchDiag::Scope diagScope("lockWait");
    while (xSemaphoreTake(activityManager.renderingMutex, pdMS_TO_TICKS(10)) != pdTRUE) {
      gpio.pumpButtons();
    }
    isLocked = true;
    return;
  }
  isLocked = xSemaphoreTake(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock([[maybe_unused]] Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
