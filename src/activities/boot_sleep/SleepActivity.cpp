#include "SleepActivity.h"

#include <BitmapRenderUtils.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <MangaPanel.h>
#include <SdDebugLog.h>
#include <Xtc.h>
#include <esp_random.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "SleepImageRender.h"
#include "SleepReviewFrame.h"
#include "activities/reader/ReaderUtils.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "images/Logo120.h"
#include "images/MoonIcon.h"

namespace freeink {
uint8_t ucVcomFromHistory(uint8_t fallback);  // SDK UcVcom.h (driver-private header)
}

namespace {

const char* refreshModeName(const HalDisplay::RefreshMode mode) {
  switch (mode) {
    case HalDisplay::FULL_REFRESH:
      return "FULL";
    case HalDisplay::HALF_REFRESH:
      return "HALF";
    case HalDisplay::SCRUB_REFRESH:
      return "SCRUB";
    default:
      return "FAST";
  }
}

// Every panel activation the sleep path makes goes through here, so the SD trace carries
// one line per activation: which waveform, and how long the controller actually held BUSY.
// The duration is the diagnostic -- a pass that returns far short of its waveform's cost
// never drove the panel, which is the difference between "the dose is too weak" and "the
// paint never reached the glass".
unsigned long timedPaint(const GfxRenderer& renderer, const HalDisplay::RefreshMode mode, const char* what) {
  const unsigned long startMs = millis();
  renderer.displayBuffer(mode);
  const unsigned long ms = millis() - startMs;
  SdDebugLog::log("SLP", "paint %s mode=%s ms=%lu", what, refreshModeName(mode), ms);
  return ms;
}

// Board and render-path identity, logged once per sleep. The controller is the load-bearing
// field: HALF is a charge scrub on the UltraChip parts and a single-pass absolute waveform on
// SSD1677, so the same firmware leaves a different amount of pigment packed on each, and the
// trace is unreadable without knowing which silicon produced it. The settings row matters for
// the same reason -- Wallpaper Image (with Images, for Same as Book Images) decides whether the
// wallpaper takes the grayscale pipeline or the 1-bit halftone one (SleepImageRender.h).
void logSleepEntry(const GfxRenderer& renderer, const bool fromTimeout, const bool quickResume) {
  SdDebugLog::log("SLP", "entry board=%s ctrl=%u var=%02X spiHz=%lu fromReader=%d fromTimeout=%d quickResume=%d",
                  BoardConfig::ACTIVE.name, static_cast<unsigned>(BoardConfig::ACTIVE.displayController),
                  BoardConfig::ACTIVE.displayControllerVariant,
                  static_cast<unsigned long>(BoardConfig::ACTIVE.displaySpiHz), APP_STATE.lastSleepFromReader ? 1 : 0,
                  fromTimeout ? 1 : 0, quickResume ? 1 : 0);
  // inverted is in here because night mode decides how much of the panel the reader held BLACK,
  // which is the load on the clean; it was absent for three rounds of this investigation and its
  // absence sent one of them down the wrong pipeline.
  //
  // fadingFix is the other settings row that changes the panel's electrical history rather than
  // its picture: it is the `turnOffScreen` argument threaded through displayBuffer
  // (GfxRenderer.cpp:2122 -> FreeInkDisplay.cpp:602 -> Uc8279X4Driver.cpp:509), and with it OFF
  // powerOnIfNeeded() never sees a POF, so the panel's DC-DC stays energised from the first paint
  // after boot until deepSleep() -- a whole reading session of rails on a static image. Without
  // this field the trace cannot say which of the two regimes produced a capture.
  SdDebugLog::log("SLP", "cfg screen=%u filter=%u tone=%u dither=%u coverMode=%u gray=%d inverted=%u fadingFix=%u",
                  SETTINGS.sleepScreen, SETTINGS.sleepScreenCoverFilter, SETTINGS.wallpaperTone, SETTINGS.imageDither,
                  SETTINGS.sleepScreenCoverMode, sleepImageUsesGrayscale(renderer) ? 1 : 0,
                  static_cast<unsigned>(SETTINGS.screenInverted), static_cast<unsigned>(SETTINGS.fadingFix));

  // The frame about to be cleaned, and what the panel has been through since the last clean.
  // These are the measurements the timing lines cannot make:
  //   heldMs   how long this image has been on the glass. Image sticking is set by DWELL, and the
  //            ghost that prompted this carried its own status-bar clock showing it came from a
  //            page held ~13 minutes, not from the page shown 40 s before sleep.
  //   ink      black coverage of the LOGICAL framebuffer; panelBlack folds in night mode, which
  //            is what the panel actually held. A night-mode page is ~85% black, and that is the
  //            load the clean has to lift.
  //   paints   differential history since the previous deep clean. A session of FAST page turns
  //            leaves a different residue than one that was fully repainted.
  // Logged from here, before drawPopup(): that call paints over the framebuffer, and in night mode
  // it repaints the whole page at flipped polarity, so anything measured after it describes the
  // popup's frame and not the one the reader actually held.
  //   railsMs  how long the panel's analog domain was energised over that same span, and parks
  //            how many times the idle park stood it down. This is the DC-stress integral: with
  //            no park and no fadingFix it equals the whole session, which is the condition
  //            image retention is set by. parks=0 with a large railsMs means the park never
  //            fired -- check it before reading anything else into a capture.
  const int ink = renderer.frameInkPercent();
  SdDebugLog::log("SLP", "frame heldMs=%lu ink=%d%% panelBlack=%d%% paints fast=%u half=%u full=%u scrub=%u win=%u",
                  renderer.msSinceLastPaint(), ink, SETTINGS.screenInverted ? 100 - ink : ink,
                  static_cast<unsigned>(renderer.paintCount(HalDisplay::FAST_REFRESH)),
                  static_cast<unsigned>(renderer.paintCount(HalDisplay::HALF_REFRESH)),
                  static_cast<unsigned>(renderer.paintCount(HalDisplay::FULL_REFRESH)),
                  static_cast<unsigned>(renderer.paintCount(HalDisplay::SCRUB_REFRESH)),
                  static_cast<unsigned>(renderer.windowPaintCount()));
  SdDebugLog::log("SLP", "rails ms=%lu parks=%u up=%d", renderer.railsMs(), static_cast<unsigned>(renderer.parkCount()),
                  renderer.panelRailsUp() ? 1 : 0);
  // Waveforms under-drive when cold, and USB keeps the board powered through sleep.
  int16_t tempDeciC = 0;
  const bool haveTemp = gpio.readBatteryTempDeciC(tempDeciC);
  SdDebugLog::log("SLP", "env tempC=%s%d.%d usb=%d", haveTemp ? "" : "na:", tempDeciC / 10, std::abs(tempDeciC % 10),
                  gpio.isUsbConnected() ? 1 : 0);
  // What each region of the outgoing frame sat through, before the negative and the clean add to it.
  renderer.logDoseTrace("sleep");
}

// X3 and X4: drive the outgoing frame's negative before the clean. A page held through many FAST
// and Half paints leaves a text-shaped bias the clean below cannot remove (its black and white
// phases push every pixel equally); on the X3 it shows as the page's text in WHITE on the next
// wallpaper. The negative pushes the text and the ground back the other way. X3 results, day mode:
// 0 passes left a strong ghost, 2 a legible one, 5 a lighter one; a session heavier than that gets
// 8. Light sessions take 2: the gloss box refreshes only its own window, so the page itself is
// barely driven and 5 passes would overshoot. The SSD1677 runs OTP waveforms whose balance cannot
// be read, so it gets one pass on trial: its Half is the full-strength OTP waveform (~1.9 s,
// against ~0.75 s on the X3). Runs before setInverted(false), so inverting the buffer under the
// driver's own inversion still puts the negative of whatever the glass shows, in either polarity.
void driveNegative(const GfxRenderer& renderer) {
  const auto ctrl = BoardConfig::ACTIVE.displayController;
  if (ctrl != BoardConfig::DisplayController::UC8253 && ctrl != BoardConfig::DisplayController::SSD1677) return;
  if (!renderer.hasFrameBuffer() || renderer.frameInkPercent() == 0) return;
  // A scrub re-drives held pixels ~12x a FAST's top-up.
  const uint32_t dose =
      renderer.paintCount(HalDisplay::FAST_REFRESH) + 12u * renderer.paintCount(HalDisplay::SCRUB_REFRESH);
  uint8_t passes = 1;
  if (ctrl == BoardConfig::DisplayController::UC8253) passes = dose < 100 ? 2 : dose < 200 ? 5 : 8;
  const unsigned long startMs = millis();
  renderer.invertScreen();
  for (uint8_t i = 0; i < passes; i++) renderer.displayBuffer(HalDisplay::SCRUB_REFRESH);
  SdDebugLog::log("SLP", "negative dose=%u passes=%u ms=%lu", static_cast<unsigned>(dose),
                  static_cast<unsigned>(passes), millis() - startMs);
}

}  // namespace

void SleepActivity::onEnter() {
  Activity::onEnter();

  // Drop any wallpaper recorded for a previous sleep. Only renderCustomSleepScreen's
  // random folder pick re-sets it below; every other sleep screen (blank/cover/
  // quick-resume/fixed /sleep.bmp) leaves it empty so the on-wake review prompt does
  // not fire for an image that was never shown. Save only when it actually changes —
  // sleeps are infrequent, but SPIFFS erase cycles are finite.
  if (!APP_STATE.lastSleepImagePath.empty()) {
    APP_STATE.lastSleepImagePath.clear();
    APP_STATE.saveToFile();
  }
  SleepReviewFrame::discard();

  const bool renderQuickResume =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);

  logSleepEntry(renderer, fromTimeout, renderQuickResume);

  if (renderQuickResume) {
    // No deepclean line follows for this path -- quick resume keeps the last screen, which a
    // panel wipe cannot coexist with. Its absence in the trace is the expected shape, not a
    // missing write.
    SdDebugLog::log("SLP", "path=quick-resume (deepclean skipped)");
    return renderLastScreenSleepScreen();
  }

  // Every sleep screen below this point draws fresh content, which is authored in
  // normal polarity. This activity paints directly from onEnter, outside
  // ActivityManager's per-render polarity resolution, so clear any inversion left
  // over from a night-mode reader render.
  //
  // Deliberately AFTER the quick-resume return: that path keeps the frame the panel
  // is already showing, so it must keep the driver's inversion state too. A
  // night-mode page sleeps in night polarity and the moon inverts with it at
  // transfer, like any other draw. Clearing inversion first pushed a night page out
  // at normal polarity -- the whole screen flipped as the device went to sleep.
  // Read before driveNegative() repaints: how long the outgoing frame sat untouched.
  const unsigned long outgoingHeldMs = renderer.msSinceLastPaint();
  driveNegative(renderer);
  display.setInverted(false);

  // Blank the framebuffer before the popup, and never draw the popup over whatever was on it.
  //
  // drawPopup() pushes the WHOLE framebuffer, which at this point still holds the screen the user
  // was on -- and setInverted(false) above has just flipped the output polarity, so on a night-mode
  // reader this painted the entire page inverted: a full-page, page-shaped image written to the
  // glass seconds before the clean. The clean's black phase then drives everything to black, where
  // the already-dark text takes an impulse with nowhere to go optically while the light ground
  // takes a real transition. That asymmetry is text-shaped and relaxes back out over the minutes
  // the panel sits unpowered, which is the X4 Pro's "clean at sleep, ghost after a while" report
  // (photo: the ghost is dark-on-light, the NEGATIVE of what night mode shows).
  //
  // Clearing first costs nothing: deepCleanPanel below leaves the framebuffer blank by contract
  // anyway, and every sleep screen re-renders from scratch after it.
  //
  // Cleared to the polarity the panel is ALREADY in, not always to white. setInverted(false) above
  // means a white clear would swing a night-mode panel from ~90% black to full white for the two
  // seconds this popup is up, then straight back to black for the clean's first phase -- a whole
  // extra full-panel reversal, visible as an extra flash, immediately before the panel is parked.
  // Clearing to black there makes the popup frame continuous with both the page before it and the
  // clean after it. drawPopup paints its own framed box, so it reads on either ground.
  const uint8_t entryGround = SETTINGS.screenInverted ? 0x00 : 0xFF;
  if (APP_STATE.lastSleepFromReader) {
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    renderer.clearScreen(entryGround);
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  } else {
    renderer.clearScreen(entryGround);
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  }
  // Under the popup, before the sleep screen replaces it (see above). Quick
  // Resume keeps its frame, so it never measures.
  if (gpio.isUsbConnected() && (BoardConfig::isX4Pro() || BoardConfig::isEegoA4())) {
    const unsigned long vcomStart = millis();
    display.refreshVcom();
    // Median of the last three valid readings; 00 = fewer than three, the fixed value is in use.
    SdDebugLog::log("SLP", "vcom usb-sleep median=0x%02x ms=%lu", static_cast<unsigned>(freeink::ucVcomFromHistory(0)),
                    millis() - vcomStart);
  } else if (gpio.isUsbConnected()) {
    display.refreshVcom();
  }

  // Ghost clear before the sleep image goes down. Sleep is the one moment where a clean is
  // affordable: the panel is about to change completely, the user is not interacting, and every
  // sleep screen below re-renders from a cleared framebuffer anyway — which is what deepCleanPanel
  // leaves behind. Runs after the popup so the flashing has an explanation on screen before it
  // starts; the popup is wiped by the clean and replaced by the sleep screen.
  //
  // The quick-resume path never reaches here: it returned above precisely because it keeps the
  // last screen, which a panel wipe cannot coexist with.
  //
  // One cycle by default. Three on every sleep were tried for the X4 Pro's night-mode ghost and did
  // not help (that ghost was later traced to night-mode manual refreshes), and they cost ~6 s on
  // each sleep plus panel wear, so extra cycles are reserved for the cases below.
  //
  // Two exceptions, and the larger wins:
  // - A heavy session: hundreds of FAST paints since the last clean (a page held through a long
  //   word-select scan reached 201 on X3) leave residue one cycle did not clear on that panel.
  //   paintCount() counts since the last deepCleanPanel, i.e. since the previous sleep.
  // - A long hold: a screen left untouched for minutes sticks (X4: the button-hint bar burned in
  //   after a reader menu sat 5 min into an auto-sleep). Every auto-sleep is such a hold, since
  //   the frame sat for the whole timeout. These sleeps run unattended, so the time is free.
  static constexpr uint8_t kSleepDeepCleanCycles = 1;
  static constexpr uint16_t kHeavySessionFastPaints = 150;
  static constexpr unsigned long kLongHoldMs = 60UL * 1000;
  static constexpr unsigned long kVeryLongHoldMs = 3UL * 60 * 1000;
  uint8_t cycles = kSleepDeepCleanCycles;
  if (renderer.paintCount(HalDisplay::FAST_REFRESH) >= kHeavySessionFastPaints) {
    cycles = std::max<uint8_t>(cycles, kSleepDeepCleanCycles + 1);
  }
  if (fromTimeout || outgoingHeldMs >= kVeryLongHoldMs) {
    cycles = std::max<uint8_t>(cycles, 3);
  } else if (outgoingHeldMs >= kLongHoldMs) {
    cycles = std::max<uint8_t>(cycles, 2);
  }
  const unsigned long cleanMs = renderer.deepCleanPanel(cycles);
  // Not force-enabled like the manual refresh's line: this runs on every sleep, and forcing an
  // SD write each time would cost more than the diagnostic is worth. Visible with SD Card
  // Logging on, which is when we are measuring anyway.
  SdDebugLog::log("SLP", "sleep deepclean cycles=%u ms=%lu heldMs=%lu timeout=%d", static_cast<unsigned>(cycles),
                  cleanMs, outgoingHeldMs, fromTimeout ? 1 : 0);

  // Hand the SD glyph arenas and the decompressor cache back before the sleep screens
  // run. The image paths below (custom bitmap, PNG wallpaper, book cover) each want a
  // large contiguous block for the decode, and a reader session leaves tens of KB of
  // resident glyph data that nothing after this point needs -- the two label strings on
  // the default screen re-fetch from SD at a cost that is invisible on the way into
  // sleep. No RenderLock: SleepActivity does not override render(), so the render task
  // has no paint of its own that could be walking these arenas (cf. the OPDS teardown
  // race, where it did).
  if (auto* fcm = renderer.getFontCacheManager()) {
    LOG_DBG("SLP", "Free heap before SD font cache release: %d bytes", ESP.getFreeHeap());
    fcm->releaseCache();
    LOG_DBG("SLP", "Free heap before sleep screen render: %d bytes", ESP.getFreeHeap());
  }

  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::BLANK):
      return renderBlankSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM):
      return renderCustomSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER):
      return renderCoverSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      if (APP_STATE.lastSleepFromReader) {
        return renderCoverSleepScreen();
      } else {
        return renderCustomSleepScreen();
      }
    default:
      return renderDefaultSleepScreen();
  }
}

void SleepActivity::renderCustomSleepScreen() const {
  // Look for sleep.bmp on the root of the sd card to determine if we should
  // render a custom sleep screen instead of the default.
  // This takes priority over both sleep folders.
  HalFile file;
  if (Storage.openFileForRead("SLP", "/sleep.bmp", file)) {
    Bitmap bitmap(file, true);
    configureSleepBitmap(bitmap, renderer);  // dither target + halftone tone
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Loading: /sleep.bmp");
      SdDebugLog::log("SLP", "wallpaper=/sleep.bmp");
      renderBitmapSleepScreen(bitmap);
      file.close();
      return;
    }
    file.close();
  }

  // /.sleep and /sleep form one pool: candidates are numbered through /.sleep first, then
  // /sleep, so the deck and the remembered count cover both folders.
  static constexpr const char* SLEEP_DIRS[] = {"/.sleep", "/sleep"};
  static constexpr size_t SLEEP_DIR_COUNT = sizeof(SLEEP_DIRS) / sizeof(SLEEP_DIRS[0]);
  HalFile dirs[SLEEP_DIR_COUNT];
  const char* dirPaths[SLEEP_DIR_COUNT] = {};
  size_t dirCount = 0;
  for (const char* path : SLEEP_DIRS) {
    auto dir = Storage.open(path);
    if (!dir || !dir.isDirectory()) continue;
    dirs[dirCount] = std::move(dir);
    dirPaths[dirCount++] = path;
  }

  if (dirCount > 0) {
    // Pick a wallpaper without materialising the file list — a 1000+ image folder of
    // hash-named BMPs would exhaust the heap (vector<string>) and abort with bad_alloc
    // when sleep is entered from a low-memory reader state. Instead, two cheap directory
    // passes: count candidates, then walk to the chosen index. O(1) heap.
    //
    // Index == position in directory iteration order, which is stable for an unchanged
    // folder. Candidates are filtered by extension only; the single chosen file is the
    // only one actually opened and BMP-parsed (a corrupt pick falls through to default).
    char name[500];

    // Pass 1: count BMP candidates. A folder too large for the deck skips it: the count from an
    // earlier sleep picks the index and pass 2 confirms it (a stale count that runs out re-picks
    // from the true one). Recounted every SLEEP_RECOUNT_EVERY sleeps so added images get picked.
    static constexpr uint8_t SLEEP_RECOUNT_EVERY = 8;
    uint16_t numFiles = 0;
    bool countKnown = false;
    if (APP_STATE.sleepFolderFiles > CrossPointState::SLEEP_DECK_MAX &&
        APP_STATE.sleepFolderAge < SLEEP_RECOUNT_EVERY) {
      numFiles = APP_STATE.sleepFolderFiles;
      APP_STATE.sleepFolderAge++;
    } else {
      for (size_t d = 0; d < dirCount && numFiles < UINT16_MAX; d++) {
        for (auto dirFile = dirs[d].openNextFile(); dirFile; dirFile = dirs[d].openNextFile()) {
          if (dirFile.isDirectory()) {
            dirFile.close();
            continue;
          }
          dirFile.getName(name, sizeof(name));
          dirFile.close();
          if (name[0] == '.' || !FsHelpers::hasBmpExtension(std::string(name))) continue;
          if (++numFiles == UINT16_MAX) break;  // guard the counter
        }
      }
      countKnown = true;
      APP_STATE.sleepFolderFiles = numFiles;
      APP_STATE.sleepFolderAge = 0;
    }
    SdDebugLog::log("SLP", "pick files=%u counted=%d", static_cast<unsigned>(numFiles), countKnown ? 1 : 0);

    if (numFiles > 0) {
      // Hybrid selection:
      //  - Folder fits the shuffle-bag deck (<= SLEEP_DECK_MAX): exhaustive no-repeat
      //    pick over the persistent bitset — every image shown once before any repeat.
      //  - Larger: uniform random over ALL files (the fixed 512-bit deck cannot track
      //    them), accepting occasional repeats to cover every image without RAM cost.
      uint16_t pickIndex = 0;
      if (numFiles <= CrossPointState::SLEEP_DECK_MAX) {
        const uint16_t fileCount = numFiles;
        const uint16_t prevDeckSize = APP_STATE.sleepDeckSize;
        const uint16_t prevShownCount = APP_STATE.sleepDeckShownCount;
        const bool didReset = (prevDeckSize != fileCount || prevShownCount >= fileCount);
        if (didReset) APP_STATE.resetSleepDeck(fileCount);

        // Count images not yet shown this cycle, then pick the target-th of them.
        // Hardware TRNG (esp_random); Arduino random() is never seeded here.
        uint16_t eligible = 0;
        for (uint16_t i = 0; i < fileCount; i++) {
          if (!APP_STATE.isSleepShown(i)) eligible++;
        }
        if (eligible == 0) {
          pickIndex = static_cast<uint16_t>(esp_random() % fileCount);  // shouldn't happen; stay safe
        } else {
          const uint16_t target = static_cast<uint16_t>(esp_random() % eligible);
          for (uint16_t i = 0, seen = 0; i < fileCount; i++) {
            if (APP_STATE.isSleepShown(i)) continue;
            if (seen == target) {
              pickIndex = i;
              break;
            }
            seen++;
          }
        }
        APP_STATE.markSleepShown(pickIndex);
        APP_STATE.saveToFile();
        LOG_DBG("SLP", "deck files=%u prevSize=%u prevShown=%u reset=%d eligible=%u pick=%u", fileCount, prevDeckSize,
                prevShownCount, didReset ? 1 : 0, eligible, pickIndex);
      } else {
        // Too many for the deck — uniform random over the whole folder.
        pickIndex = static_cast<uint16_t>(esp_random() % numFiles);
        LOG_DBG("SLP", "deck bypass (files=%u > %u): uniform pick=%u", numFiles,
                (unsigned)CrossPointState::SLEEP_DECK_MAX, pickIndex);
      }

      // Pass 2: walk to the chosen candidate and render it. A second attempt only follows a
      // remembered count that ran out before the pick.
      for (int attempt = 0; attempt < 2; attempt++) {
        uint16_t idx = 0;
        bool pickFailed = false;
        for (size_t d = 0; d < dirCount && !pickFailed; d++) {
          dirs[d].rewindDirectory();
          for (auto dirFile = dirs[d].openNextFile(); dirFile; dirFile = dirs[d].openNextFile()) {
            if (dirFile.isDirectory()) {
              dirFile.close();
              continue;
            }
            dirFile.getName(name, sizeof(name));
            if (name[0] == '.' || !FsHelpers::hasBmpExtension(std::string(name))) {
              dirFile.close();
              continue;
            }
            if (idx != pickIndex) {
              idx++;
              dirFile.close();
              continue;
            }
            // This is the pick. Build the path, then open+parse it specifically.
            const auto filename = std::string(dirPaths[d]) + "/" + name;
            dirFile.close();
            HalFile randFile;
            if (Storage.openFileForRead("SLP", filename, randFile)) {
              LOG_DBG("SLP", "Randomly loading: %s", filename.c_str());
              Bitmap bitmap(randFile, true);
              configureSleepBitmap(bitmap, renderer);  // dither target + halftone tone
              if (bitmap.parseHeaders() == BmpReaderError::Ok) {
                // Record the shown wallpaper so the on-wake review prompt can offer
                // keep/remove for it. Skipped implicitly for already-kept images (the
                // prompt ignores ".keep.bmp" picks on wake).
                APP_STATE.lastSleepImagePath = filename;
                APP_STATE.saveToFile();
                SdDebugLog::log("SLP", "wallpaper=%s", filename.c_str());
                // The on-wake review will show this same frame: save its planes as they are drawn
                // so the review need not decode the BMP again. Only when that review will run.
                SleepReviewFrame::Writer frame;
                if (SETTINGS.reviewSleepImageOnWake && !FsHelpers::isKeptSleepImage(filename)) {
                  const bool gray = bitmap.hasGreyscale() && sleepImageUsesGrayscale(renderer);
                  frame.begin(renderer, filename, gray ? SleepReviewFrame::PLANES_GRAY : SleepReviewFrame::PLANES_BW);
                }
                renderBitmapSleepScreen(bitmap, frame.active() ? &frame : nullptr);
                if (frame.active()) {
                  const unsigned long finishStart = millis();
                  const bool saved = frame.finish();
                  SdDebugLog::log("SLP", "review frame %s finishMs=%lu", saved ? "saved" : "failed",
                                  millis() - finishStart);
                }
                randFile.close();
                return;
              }
              randFile.close();
            }
            pickFailed = true;
            break;  // open/parse failed → fall through to the default screen
          }
        }
        if (pickFailed || countKnown || idx == 0) break;
        // Images were removed since the count: idx is the true count now.
        SdDebugLog::log("SLP", "pick stale count=%u actual=%u", static_cast<unsigned>(numFiles),
                        static_cast<unsigned>(idx));
        numFiles = idx;
        countKnown = true;
        APP_STATE.sleepFolderFiles = numFiles;
        APP_STATE.sleepFolderAge = 0;
        pickIndex = static_cast<uint16_t>(esp_random() % numFiles);
      }
    }
  }

  renderDefaultSleepScreen();
}

// Paint the finished sleep frame, then settle it with a second identical pass.
//
// The sleep frame is the one frame that has to hold for hours with the panel unpowered.
// A single pass parks the pigment short of fully packed, and across that hold it relaxes
// far enough for the previous screen's history to surface through it -- which is why the
// wallpaper is clean when it appears and the ghost grows afterwards. That timing is the
// tell: an under-cleaned panel would show the ghost immediately, and the deepCleanPanel in
// onEnter has already wiped it. Driving the same target a second time packs the pigment
// deeper, the same reason stock e-readers flash a screensaver more than once.
//
// A repeat, not a heavier waveform, because HALF is not the same primitive on every
// controller this board ships with: on the UltraChip batches it is the charge SCRUB (OLD
// plane = complement of the target, so every pixel transitions, Uc8279X4Driver.cpp:404-413)
// and a FULL there would white-seed and leave the white background parked untouched, while
// on SSD1677 both are absolute and FULL merely flashes longer. Repeating HALF is the one
// dose that is correct on all of them.
//
// X3 opts out: its HALF is already a forced three-pass resync (~3.2s), so it scrubs harder
// per pass and costs far too much to repeat.
void SleepActivity::paintSleepFrame() const {
  timedPaint(renderer, HalDisplay::HALF_REFRESH, "sleep-frame-1");
  if (!gpio.deviceIsX3()) timedPaint(renderer, HalDisplay::HALF_REFRESH, "sleep-frame-2");
}

// Sleep screens paint with the HALF refresh (stock parity): the OEM X4 firmware's only
// clean refresh in normal operation is the single-pass 0xD7 sequence, used for the sleep
// image. It never runs the multi-flash GC waveform (0xF7) that FULL_REFRESH selects
// (#2471's blinking complaint). paintSleepFrame() repeats it -- see there for why the dose
// is a second pass rather than a heavier waveform.
void SleepActivity::renderDefaultSleepScreen() const {
  SdDebugLog::log("SLP", "path=default");
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  renderer.drawImage(Logo120, (pageWidth - 120) / 2, (pageHeight - 120) / 2, 120, 120);
  renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 + 70, tr(STR_CROSSPOINT), true, EpdFontFamily::BOLD);
  renderer.drawCenteredText(SMALL_FONT_ID, pageHeight / 2 + 95, tr(STR_SLEEPING));

  // Make sleep screen dark unless light is selected in settings.
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::LIGHT) {
    renderer.invertScreen();
  }

  paintSleepFrame();
}

void SleepActivity::renderBitmapSleepScreen(const Bitmap& bitmap, SleepReviewFrame::Writer* frameOut) const {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  LOG_DBG("SLP", "bitmap %d x %d, screen %d x %d", bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight);
  const auto place = BitmapRenderUtils::centeredPlacement(bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight,
                                                          sleepImageCrops(), sleepImageUpscales());
  const SleepUpscaleScope upscaleScope(renderer);
  const int x = place.x;
  const int y = place.y;
  const float cropX = place.cropX;
  const float cropY = place.cropY;

  LOG_DBG("SLP", "drawing to %d x %d, crop %f x %f", x, y, cropX, cropY);

  // ONE panel activation, not two. There is no separate wipe pass: the paint below is
  // Half, and Half drives EVERY pixel to its target ignoring the previous frame -- it
  // seeds the OLD plane with the complement of the target on X4
  // (Uc8279X4Driver.cpp:289) and loads the WW==BW / WB==BB scrub bank on X3
  // (Uc8253X3Driver.cpp:188). Prior content cannot survive it, so a wipe before it only
  // adds a second flash.
  //
  // A Full wipe was in fact the WEAKER of the two: it seeds the OLD plane white, which
  // redraws only black-target pixels and leaves background ghost parked in WW (the
  // driver names this as the residual ghosting a white-seed Half once caused). Half is
  // also what the reader uses as its periodic ghost purge and its manual force-refresh.
  renderer.clearScreen();

  // X3's 4-level grayscale (gc) waveform washes out mid-tones a few seconds after the clean
  // BW frame is shown, so it keeps the dithered BW render instead. Same answer the dither
  // target above was chosen from -- the two cannot be decided separately.
  const bool hasGreyscale = bitmap.hasGreyscale() && sleepImageUsesGrayscale(renderer);
  SdDebugLog::log("SLP", "path=bitmap %dx%d at %d,%d crop=%d,%d bmpGray=%d gray=%d coverMode=%d", bitmap.getWidth(),
                  bitmap.getHeight(), x, y, static_cast<int>(cropX * 100), static_cast<int>(cropY * 100),
                  bitmap.hasGreyscale() ? 1 : 0, hasGreyscale ? 1 : 0, SETTINGS.sleepScreenCoverMode);

  renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY);

  if (sleepImageInverts()) {
    renderer.invertScreen();
  }
  if (frameOut) {
    const unsigned long t = millis();
    frameOut->addPlane(renderer);
    SdDebugLog::log("SLP", "review frame plane=bw ms=%lu", millis() - t);
  }

  if (hasGreyscale) {
    // OEM grayscale pipeline base. Must stay HALF: the gray nudge LUT is
    // calibrated against the pixel state the single-pass HALF waveform leaves
    // behind. A FULL (GC) base parks pixels in a different charge state and
    // the differential nudge then lands unevenly (blotchy noise in gray areas).
    // EEGO A4 starts absolute planes instead (see beginSleepGray).
    const unsigned long baseStartMs = millis();
    const bool absolute = beginSleepGray(renderer);
    SdDebugLog::log("SLP", "paint gray-base mode=%s ms=%lu", absolute ? "absolute" : "HALF", millis() - baseStartMs);
  } else {
    paintSleepFrame();
  }

  if (hasGreyscale) {
    const unsigned long overlayStartMs = millis();
    BitmapRenderUtils::PlaneHook hook;
    if (frameOut) {
      hook.ctx = frameOut;
      hook.fn = [](void* ctx, const GfxRenderer& r) { static_cast<SleepReviewFrame::Writer*>(ctx)->addPlane(r); };
    }
    BitmapRenderUtils::applyGrayscaleOverlay(renderer, bitmap, x, y, pageWidth, pageHeight, cropX, cropY, hook);
    SdDebugLog::log("SLP", "paint gray-overlay ms=%lu", millis() - overlayStartMs);
  }
}

bool SleepActivity::coverFillsScreen(const std::string& path) const {
  HalFile file;
  if (!Storage.openFileForRead("SLP", path, file)) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  // The converter scales the cropped cover to cover the panel's portrait size (the same swap as its
  // target), give or take the rounding of its scale.
  const int w = renderer.getDisplayHeight();
  const int h = renderer.getDisplayWidth();
  return bitmap.getWidth() >= w - 1 && bitmap.getHeight() >= h - 1;
}

void SleepActivity::renderCoverSleepScreen() const {
  void (SleepActivity::*renderNoCoverSleepScreen)() const;
  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      renderNoCoverSleepScreen = &SleepActivity::renderCustomSleepScreen;
      break;
    default:
      renderNoCoverSleepScreen = &SleepActivity::renderDefaultSleepScreen;
      break;
  }

  if (APP_STATE.openEpubPath.empty()) {
    return (this->*renderNoCoverSleepScreen)();
  }

  std::string coverBmpPath;
  bool cropped = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;

  // Check if the current book is XTC, TXT, or EPUB
  if (FsHelpers::hasXtcExtension(APP_STATE.openEpubPath)) {
    // Handle XTC file
    Xtc lastXtc(APP_STATE.openEpubPath, "/.crosspoint");
    if (!lastXtc.load()) {
      LOG_ERR("SLP", "Failed to load last XTC");
      return (this->*renderNoCoverSleepScreen)();
    }

    if (!lastXtc.generateCoverBmp()) {
      LOG_ERR("SLP", "Failed to generate XTC cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastXtc.getCoverBmpPath();
  } else if (FsHelpers::hasReflowableBookExtension(APP_STATE.openEpubPath)) {
    // Handle EPUB file
    Epub lastEpub(APP_STATE.openEpubPath, "/.crosspoint");
    // Skip loading css since we only need metadata here
    if (!lastEpub.load(true, true)) {
      LOG_ERR("SLP", "Failed to load last epub");
      return (this->*renderNoCoverSleepScreen)();
    }

    if (!lastEpub.generateCoverBmp(cropped)) {
      LOG_ERR("SLP", "Failed to generate cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }

    coverBmpPath = lastEpub.getCoverBmpPath(cropped);
    // Fill: a cover cached at another screen's size (the SD card moved between devices) would be
    // enlarged pixel by pixel; one converted for this screen already covers it.
    if (sleepImageUpscales() && !coverFillsScreen(coverBmpPath)) {
      SdDebugLog::log("SLP", "cover regenerate: cached size does not fit %dx%d", renderer.getDisplayHeight(),
                      renderer.getDisplayWidth());
      Storage.remove(coverBmpPath.c_str());
      if (!lastEpub.generateCoverBmp(cropped)) {
        LOG_ERR("SLP", "Failed to regenerate cover bmp");
        return (this->*renderNoCoverSleepScreen)();
      }
    }
  } else if (manga::MangaBook::isMangaBook(APP_STATE.openEpubPath)) {
    const manga::MangaBook lastManga(APP_STATE.openEpubPath);
    if (!lastManga.generateCoverBmp(cropped)) {
      LOG_ERR("SLP", "Failed to generate manga cover bmp");
      return (this->*renderNoCoverSleepScreen)();
    }
    coverBmpPath = lastManga.getCoverBmpPath(cropped);
  } else {
    return (this->*renderNoCoverSleepScreen)();
  }

  HalFile file;
  if (Storage.openFileForRead("SLP", coverBmpPath, file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Rendering sleep cover: %s", coverBmpPath.c_str());
      SdDebugLog::log("SLP", "wallpaper=cover %s", coverBmpPath.c_str());
      renderBitmapSleepScreen(bitmap);
      return;
    }
  }

  return (this->*renderNoCoverSleepScreen)();
}

void SleepActivity::renderLastScreenSleepScreen() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  // Clear the rounded bottom corner too: how far its arc cuts in at the icon's bottom row.
  const int radius = BoardConfig::ACTIVE.bottomCornerRadius != 0 ? BoardConfig::ACTIVE.bottomCornerRadius
                                                                 : BoardConfig::ACTIVE.cornerRadius;
  const int d = std::max(0, radius - bottom);
  const int intrusion =
      radius > 0 ? static_cast<int>(std::ceil(radius - std::sqrt(static_cast<float>(radius * radius - d * d)))) : 0;
  renderer.drawImage(MoonIcon, std::max(left, intrusion), renderer.getScreenHeight() - bottom - MOONICON_HEIGHT,
                     MOONICON_WIDTH, MOONICON_HEIGHT);
  // Only the moon differs from the frame already on the glass, so a differential
  // update adds it without a clean pass. HALF sweeps the panel through the inverse
  // first, which on a night-mode page is a full white flash as the device sleeps --
  // and this path now keeps night polarity rather than clearing it.
  if (gpio.deviceIsX3()) {
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
  } else {
    timedPaint(renderer, HalDisplay::FAST_REFRESH, "quick-resume");
  }
}

void SleepActivity::renderBlankSleepScreen() const {
  SdDebugLog::log("SLP", "path=blank");
  renderer.clearScreen();
  paintSleepFrame();
}
