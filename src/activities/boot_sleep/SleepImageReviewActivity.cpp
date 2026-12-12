#include "SleepImageReviewActivity.h"

#include <Bitmap.h>
#include <BitmapRenderUtils.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <SdDebugLog.h>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "SleepImageRender.h"
#include "SleepReviewFrame.h"
#include "components/UITheme.h"
#include "fontIds.h"

SleepImageReviewActivity::SleepImageReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                   std::string imagePath, bool resumeToReader, std::string readerPath)
    : Activity("SleepImageReview", renderer, mappedInput),
      imagePath(std::move(imagePath)),
      resumeToReader(resumeToReader),
      readerPath(std::move(readerPath)) {}

void SleepImageReviewActivity::onEnter() {
  // Sized to one line of the hint font. Laid out before the first render so the bar can
  // be drawn over the wallpaper and hit-tested against the same boxes.
  actionBar_.layout(renderer, mappedInput.hasTouch(), UI_10_FONT_ID, 3);
  Activity::onEnter();
  renderImage();
}

// Re-render path (manual refresh / requestUpdate): the framebuffer was cleared to
// white before this runs, so re-decode and redraw the current bitmap.
void SleepImageReviewActivity::render(RenderLock&&) { renderImage(); }

void SleepImageReviewActivity::renderImage() {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // Back = Skip, Confirm = Keep, Right = Remove. Keep/Skip both continue; only
  // Remove and Keep change the file (see loop()).
  const auto labels = mappedInput.mapLabels(tr(STR_SKIP), tr(STR_KEEP), "", tr(STR_REMOVE));
  // Skip / Keep / Remove, on top of the wallpaper. Both the hint boxes and the bar paint
  // their own ground, so they stay readable over a photo -- but the grayscale pass below
  // repaints the gray planes across the whole screen, so on a grayscale render the photo's
  // gray still tints them. That is the price of showing the wallpaper at its true scale.
  const auto drawControls = [&]() {
    if (actionBar_.active()) {
      const char* barLabels[] = {tr(STR_SKIP), tr(STR_KEEP), tr(STR_REMOVE)};
      actionBar_.draw(renderer, UI_10_FONT_ID, barLabels);
    }
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  };
  // Absolute gray planes carry the whole screen, so the controls are drawn into each one too.
  BitmapRenderUtils::PlaneHook controlsHook;
  controlsHook.ctx = const_cast<void*>(static_cast<const void*>(&drawControls));
  controlsHook.fn = [](void* ctx, const GfxRenderer&) { (*static_cast<decltype(drawControls)*>(ctx))(); };
  const auto logPaint = [](const char* source, const unsigned long prepMs, const unsigned long displayMs,
                           const bool gray) {
    // Runs during boot, before setup() turns the SD log on; the master switch still applies.
    const bool logWasEnabled = SdDebugLog::isEnabled();
    SdDebugLog::setEnabled(true);
    SdDebugLog::log("SLPR", "paint frame=%s prep=%lu display=%lu gray=%d", source, prepMs, displayMs, gray ? 1 : 0);
    SdDebugLog::setEnabled(logWasEnabled);
  };

  // SCRUB, not HALF: the same single half-scrub pass, without the X3 upgrade of HALF to a
  // three-pass full sync (~3.2 s vs ~0.75 s). That upgrade is for swapping one full-screen
  // image for another; here the panel still holds this wallpaper from sleep and the scrub
  // drives every pixel to its target. onExit() keeps the full HALF, so nothing this pass
  // leaves behind reaches the next screen. On X4 the two are the same refresh.
  //
  // Fast path: the frame the sleep screen drew, saved on the way into sleep. It loads in
  // a fraction of the decode, so no loading popup goes up over the wallpaper first. A
  // grayscale frame replays the sleep render's own sequence: BW base, then the two planes.
  const unsigned long loadStart = millis();
  {
    SleepReviewFrame::Reader saved;
    if (saved.open(renderer, imagePath) && saved.readPlane(renderer)) {
      drawControls();
      const unsigned long paintStart = millis();
      if (saved.planes() == SleepReviewFrame::PLANES_GRAY) {
        const bool absolute = beginSleepGray(renderer);
        const unsigned long baseMs = millis() - paintStart;
        shownGrayscale_ = saved.readPlane(renderer);
        if (shownGrayscale_) {
          if (absolute) drawControls();
          renderer.copyGrayscaleLsbBuffers();
        }
        shownGrayscale_ = shownGrayscale_ && saved.readPlane(renderer);
        if (shownGrayscale_) {
          if (absolute) drawControls();
          renderer.copyGrayscaleMsbBuffers();
          renderer.displayGrayBuffer();
        } else {
          LOG_ERR("SLPR", "Saved gray planes unreadable; showing the B/W base");
        }
        logPaint("saved", paintStart - loadStart, baseMs, shownGrayscale_);
      } else {
        renderer.displayBuffer(HalDisplay::SCRUB_REFRESH);
        shownGrayscale_ = false;
        logPaint("saved", paintStart - loadStart, millis() - paintStart, false);
      }
      return;
    }
  }

  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));

  HalFile file;
  if (!Storage.openFileForRead("SLPR", imagePath, file)) {
    // Image vanished between boot check and here — nothing to review, move on.
    finishToDestination();
    return;
  }

  Bitmap bitmap(file, true);
  configureSleepBitmap(bitmap, renderer);  // dither target + halftone tone

  if (bitmap.parseHeaders() != BmpReaderError::Ok) {
    file.close();
    finishToDestination();
    return;
  }

  // Full screen, with the action bar drawn OVER the image (the arrangement the BMP viewer
  // already uses). Reserving a strip for the bar instead would shrink the viewport, and any
  // scale the sleep render did not use wrecks the picture: the bitmap is dithered in SOURCE
  // pixels during decode (Bitmap.cpp packPixel) and drawBitmap resamples by nearest
  // neighbour, so a wallpaper authored at panel size goes from "not scaled at all" to a
  // ~0.92 decimation of the threshold field -- which prints as a grid. Same screen size as
  // the sleep render means the same scale, and therefore the same pixels.
  const auto place = BitmapRenderUtils::centeredPlacement(bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight,
                                                          sleepImageCrops(), sleepImageUpscales());
  const SleepUpscaleScope upscaleScope(renderer);
  const int x = place.x;
  const int y = place.y;

  // The same answer the sleep render used, so this screen shows the image the user actually
  // woke up to -- a dot Wallpaper Image suppresses the gray planes, and reviewing a filtered
  // wallpaper through the unfiltered pipeline would show a different picture. Crop and
  // inversion are matched below for the same reason.
  const bool hasGreyscale = bitmap.hasGreyscale() && sleepImageUsesGrayscale(renderer);

  // Same single-activation recipe as SleepActivity::renderBitmapSleepScreen. This screen
  // shows the very image the panel is still retaining from sleep, so the paint must use the
  // HALF waveform (SCRUB above), never FAST: FAST is the turbo differential driven off the
  // stale plane (Uc8253X3Driver.cpp:191-206), while HALF loads the `_half` scrub bank on X3
  // and seeds the OLD plane with the complement of the target on X4 -- either way every
  // pixel is driven to its target regardless of what the panel was holding. That is what
  // erases the retained frame, so no separate wipe pass is needed ahead of it.
  const unsigned long drawStart = millis();
  renderer.clearScreen();
  renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, place.cropX, place.cropY);
  // Before the controls below, not after: the inversion covers the whole framebuffer, so
  // running it over the bar and the hints would leave white-on-black labels. Both draw
  // their own ground, so they stay legible on the inverted image.
  if (sleepImageInverts()) {
    renderer.invertScreen();
  }
  drawControls();
  const unsigned long paintStart = millis();
  bool absolute = false;
  if (hasGreyscale) {
    // Must be displayGrayscaleBase, not displayBuffer: the gray nudge LUT applied by
    // applyGrayscaleOverlay below is calibrated against the pixel state this base leaves
    // behind (see the same call in SleepActivity).
    absolute = beginSleepGray(renderer);
  } else {
    renderer.displayBuffer(HalDisplay::SCRUB_REFRESH);
  }
  logPaint("decoded", paintStart - drawStart, millis() - paintStart, hasGreyscale);

  shownGrayscale_ = hasGreyscale;
  if (hasGreyscale) {
    // Same crop as the BW base above: an uncropped gray pass would land its planes on
    // different pixels than the image they are shading.
    BitmapRenderUtils::applyGrayscaleOverlay(renderer, bitmap, x, y, pageWidth, pageHeight, place.cropX, place.cropY,
                                             absolute ? controlsHook : BitmapRenderUtils::PlaneHook{});
  }

  file.close();
}

// "<dir>/<name>" -> "<dir>/.<name>". The leading dot excludes it from the sleep picker
// (SleepActivity skips name[0]=='.') without deleting anything — reversible.
std::string SleepImageReviewActivity::hiddenPathFor(const std::string& path) {
  const std::string dir = FsHelpers::extractFolderPath(path);
  const size_t lastSlash = path.find_last_of('/');
  const std::string name = (lastSlash != std::string::npos) ? path.substr(lastSlash + 1) : path;
  std::string hidden = dir;
  if (!hidden.empty() && hidden.back() != '/') hidden += "/";
  hidden += "." + name;
  return hidden;
}

namespace {
// Moves `from` to `to`. When `to` already exists, `from` is a copy of it put back on the card,
// so it is deleted instead: the image the user chose survives as `to`.
bool moveOrDropDuplicate(const std::string& from, const std::string& to) {
  if (Storage.exists(to.c_str())) return Storage.remove(from.c_str());
  return Storage.rename(from.c_str(), to.c_str());
}
// The pressed action's name, so a tap shows it landed (no tap flash over the photo).
void drawActionPopup(const GfxRenderer& renderer, const char* label) {
  char text[48];
  snprintf(text, sizeof(text), "%s...", label);
  GUI.drawPopup(renderer, text);
}
}  // namespace

void SleepImageReviewActivity::doSkip() {
  drawActionPopup(renderer, tr(STR_SKIP));
  finishToDestination();
}

void SleepImageReviewActivity::doKeep() {
  const unsigned long t0 = millis();
  drawActionPopup(renderer, tr(STR_KEEP));
  const unsigned long tPopup = millis();

  // "<dir>/<name>.bmp" -> "<dir>/<name>.keep.bmp". hasBmpExtension still matches, so
  // the image stays in the sleep rotation; isKeptSleepImage() skips it on future wakes.
  std::string kept = imagePath;
  if (FsHelpers::hasBmpExtension(imagePath)) {
    kept = imagePath.substr(0, imagePath.length() - 4) + ".keep.bmp";
  }
  const bool duplicate = Storage.exists(kept.c_str());
  const bool ok = (kept != imagePath) && moveOrDropDuplicate(imagePath, kept);
  SdDebugLog::log("SLPR", "keep %s ok=%d duplicate=%d", imagePath.c_str(), ok ? 1 : 0, duplicate ? 1 : 0);
  // The sleep deck is indexed by directory position; a rename can reorder iteration and
  // desync the "already shown" bitset. Invalidate it so the next sleep starts a fresh
  // cycle. Zero allocation — resetSleepDeck() only clears the existing 64-byte bitset.
  if (ok) APP_STATE.resetSleepDeck(0);
  const unsigned long tFile = millis();
  // Success needs no second popup: the next screen is the confirmation. Only a failure holds.
  if (!ok) GUI.drawPopup(renderer, tr(STR_FAILED_LOWER));
  const unsigned long tDone = millis();
  if (!ok) activityManager.holdForReading(800);
  SdDebugLog::log("SLPR", "%s timing loadingPopup=%lu file=%lu donePopup=%lu hold=%lu", "keep", tPopup - t0,
                  tFile - tPopup, tDone - tFile, millis() - tDone);
  finishToDestination();
}

void SleepImageReviewActivity::doRemove() {
  const unsigned long t0 = millis();
  drawActionPopup(renderer, tr(STR_REMOVE));
  const unsigned long tPopup = millis();

  const std::string hidden = hiddenPathFor(imagePath);
  const bool duplicate = Storage.exists(hidden.c_str());
  const bool ok = moveOrDropDuplicate(imagePath, hidden);
  SdDebugLog::log("SLPR", "remove %s ok=%d duplicate=%d", imagePath.c_str(), ok ? 1 : 0, duplicate ? 1 : 0);
  // Removal drops a file from the rotation; the next sleep would reset the deck anyway
  // (file count changed), but invalidate explicitly so the positional bitset never maps
  // to the wrong files in between. Zero allocation (clears the existing bitset).
  if (ok) APP_STATE.resetSleepDeck(0);
  const unsigned long tFile = millis();
  // Success needs no second popup: the next screen is the confirmation. Only a failure holds.
  if (!ok) GUI.drawPopup(renderer, tr(STR_FAILED_LOWER));
  const unsigned long tDone = millis();
  if (!ok) activityManager.holdForReading(800);
  SdDebugLog::log("SLPR", "%s timing loadingPopup=%lu file=%lu donePopup=%lu hold=%lu", "remove", tPopup - t0,
                  tFile - tPopup, tDone - tFile, millis() - tDone);
  finishToDestination();
}

void SleepImageReviewActivity::finishToDestination() {
  // One-shot: clear the recorded image so the prompt never re-fires for it.
  APP_STATE.lastSleepImagePath.clear();
  APP_STATE.saveToFile();

  if (resumeToReader && !readerPath.empty()) {
    // Wake-from-sleep: the panel still holds the sleep image, which a fast first
    // paint can't clear. Force the initial HALF scrub (see
    // ReaderActivity::initialRefreshCountdown).
    activityManager.goToReader(readerPath, /*allowFastInitialRefresh=*/false);
  } else {
    activityManager.goHome();
  }
}

void SleepImageReviewActivity::onExit() {
  Activity::onExit();
  // Night mode with Clean on Screen Change: the next screen's opening frame is a scrub
  // anyway (ActivityManager::armEntryScrub), so a clean here is the same waveform twice
  // (~1.5 s on X4 Pro). Arm that scrub ourselves so it holds whatever screen comes next.
  // X3 keeps its clean (HALF there is the three-pass sync), and so does a grayscale render
  // (its mid-grays need two passes).
  if (SETTINGS.screenInverted && SETTINGS.cleanOnScreenChange() && !gpio.deviceIsX3() && !shownGrayscale_) {
    renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "review-exit");
    SdDebugLog::log("SLPR", "exit clean skipped: next screen scrubs");
    return;
  }
  const unsigned long cleanStart = millis();
  renderer.clearScreen();
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  // One HALF leaves the grayscale overlay's mid-grays speckled on X4, and every paint after
  // it is FAST, which never drives a pixel that is white in both frames. A second pass is
  // what a manual refresh does, and it clears them.
  if (shownGrayscale_) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    SdDebugLog::log("SLPR", "exit grayscale clean passes=2");
  }
  // Read against the next screen's first paint: in night mode that paint may scrub again.
  SdDebugLog::log("SLPR", "exit clean ms=%lu", millis() - cleanStart);
}

void SleepImageReviewActivity::loop() {
  Activity::loop();

  if (gpio.wasAnyPressed() || gpio.wasAnyReleased()) {
    // Diagnostics: when each click reached this screen, against the MEM enter/exit lines.
    uint8_t down = 0;
    uint8_t up = 0;
    for (uint8_t i = 0; i <= HalGPIO::BTN_POWER; i++) {
      if (gpio.wasPressed(i)) down |= 1 << i;
      if (gpio.wasReleased(i)) up |= 1 << i;
    }
    SdDebugLog::log("SLPR", "input down=%02x up=%02x", down, up);
  }

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    // No tap flash: a windowed fast refresh over the grayscale photo smears the bar. Each
    // action's popup names it instead.
    switch (actionBar_.hitIndex(tapX, tapY)) {
      case 0:
        doSkip();
        return;
      case 1:
        doKeep();
        return;
      case 2:
        doRemove();
        return;
      default:
        break;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    doSkip();  // leave the image unchanged
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    doKeep();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) ||
      mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    doRemove();
    return;
  }
}
