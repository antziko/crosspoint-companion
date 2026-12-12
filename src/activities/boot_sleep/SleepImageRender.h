#pragma once

#include <Bitmap.h>
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <SdDebugLog.h>

#include <algorithm>

#include "CrossPointSettings.h"

// The wallpaper pipeline's one branch, shared by the sleep render and the on-wake review
// so both draw the SAME image for the same file.
//
// It decides two things that MUST agree, because Bitmap dithers for a target depth that
// only this answer defines:
//   * true  -> 4-level dither (0=black, 1=dark gray, 2=light gray, 3=white), B/W base plus
//              the AA gray planes. All four levels reach the panel.
//   * false -> 1-bit halftone. The B/W pass alone is drawn, and it maps `val < 3` to black,
//              so a 4-level dither here would crush black, dark gray AND light gray into
//              solid black and keep only pure white.
//
// Wallpaper Image is part of the answer, not just the board: Gray, or Same as Book Images with
// Images not on B&W Dots, keeps the gray planes; the dot options leave the B/W pass as the whole render.
inline bool sleepImageUsesGrayscale(const GfxRenderer& renderer) {
  if (renderer.isX3()) return false;
  switch (SETTINGS.sleepScreenCoverFilter) {
    case CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER:
      return true;
    case CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::SAME_AS_IMAGES:
      return SETTINGS.imageRendering != CrossPointSettings::IMAGES_DISPLAY_BW;
    default:
      return false;
  }
}

// EEGO A4 and X4 Pro: the panel's 4-gray image waveform takes absolute planes and keeps all four
// levels (the EEGO overlay draws the dark level black). Other panels keep the overlay on a B/W base.
inline bool sleepGrayIsAbsolute(const GfxRenderer& renderer) {
  return (BoardConfig::isEegoA4() || BoardConfig::isX4Pro()) &&
         renderer.grayscaleCapabilities(renderer.imageGrayMode()).supported();
}

// Starts a wallpaper's gray pass. Absolute paints nothing yet: the planes that follow must carry
// everything on screen, controls included. Otherwise the framebuffer is painted as the HALF B/W
// base the overlay is calibrated against. Returns true for absolute planes.
inline bool beginSleepGray(GfxRenderer& renderer) {
  if (sleepGrayIsAbsolute(renderer) && renderer.displayGrayscaleBase(renderer.imageGrayMode())) {
    SdDebugLog::log("SLP", "gray mode=absolute night=%d", renderer.isInverted() ? 1 : 0);
    return true;
  }
  renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  return false;
}

// Fill the screen and trim the overflowing axis (Sleep Screen Cover Mode = Fill, stored as CROP)
// instead of letterboxing the whole image.
inline bool sleepImageCrops() {
  return SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;
}

// Fill also enlarges an image smaller than the screen, so it leaves no gap either. Fit only shrinks.
inline bool sleepImageUpscales() { return sleepImageCrops(); }

// Turns on the renderer's bitmap enlarging for one wallpaper draw when Fill asks for it.
struct SleepUpscaleScope {
  GfxRenderer& renderer;
  explicit SleepUpscaleScope(GfxRenderer& r) : renderer(r) { renderer.setBitmapUpscale(sleepImageUpscales()); }
  ~SleepUpscaleScope() { renderer.setBitmapUpscale(false); }
  SleepUpscaleScope(const SleepUpscaleScope&) = delete;
  SleepUpscaleScope& operator=(const SleepUpscaleScope&) = delete;
};

// Invert the painted framebuffer (Wallpaper Image = Inverted Dots). Only ever
// true alongside a 1-bit render: sleepImageUsesGrayscale() is false for every filter, so
// this never has to invert the gray planes.
inline bool sleepImageInverts() {
  return SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE;
}

// Dither target + tone for a wallpaper bitmap. Call before parseHeaders(), which is
// why it takes none of the header-derived state: the decision above needs only the
// board and the filter, both known upfront.
inline void configureSleepBitmap(Bitmap& bitmap, const GfxRenderer& renderer) {
  const bool grayscale = sleepImageUsesGrayscale(renderer);
  bitmap.setOneBitDither(!grayscale);
  bitmap.setImageDitherMode(SETTINGS.imageDither);

  // Wallpaper Tone means the same thing on both paths -- how bright the midtones sit: the
  // halftone shifts its own curve, the gray path a brightness curve ahead of the dither.
  const uint8_t step = SETTINGS.wallpaperTone < CrossPointSettings::WALLPAPER_TONE_COUNT
                           ? SETTINGS.wallpaperTone
                           : CrossPointSettings::WALLPAPER_TONE_NORMAL;

  if (grayscale) {
    // Tone is a brightness curve here, ahead of the dither, so every dither mode honours it.
    // Darkest..Lightest = gamma 1.32..0.68.
    const int gammaX100 = 100 + CrossPointSettings::WALLPAPER_TONE_GAMMA_OFFSET[step] * 2;
    bitmap.setGrayGamma(static_cast<uint8_t>(gammaX100));
    // The image's own curve, as a book picture of it would get.
    bitmap.setAutoToneCurve(true);
    // The X4's gray waveform drives both mid buckets identically, so it shows three tones, not
    // four: dither to three, or tone lands between two levels that render the same. The X4 Pro
    // and EEGO draw wallpapers with the 4-gray image waveform, which shows all four (panel test).
    // kAssumedGray is not measured; it is the luminance the 3-tone dither credits that gray.
    const bool fourLevels = sleepGrayIsAbsolute(renderer);
    constexpr int kAssumedGray = 95;
    if (!fourLevels) bitmap.setThreeLevelGray(kAssumedGray);
    SdDebugLog::log("SLP", "wallpaper gray levels=%d tone=%u gamma=%d dither=%u", fourLevels ? 4 : 3,
                    static_cast<unsigned>(step), gammaX100, static_cast<unsigned>(SETTINGS.imageDither));
    return;
  }

  // Panel baseline, shifted by the user's Wallpaper Tone step. Applying the step as an
  // OFFSET keeps one setting meaning one thing on every board: Normal is always "this
  // panel's own curve", so the row needs no board-conditional bound.
  HalftoneTone tone = renderer.isX3() ? kHalftoneToneX3 : kHalftoneToneX4;
  const int gamma = tone.gammaX100 + CrossPointSettings::WALLPAPER_TONE_GAMMA_OFFSET[step];
  // 30..100: below ~0.30 the lift is degenerate, and 100 is "no correction at all".
  tone.gammaX100 = static_cast<uint8_t>(std::clamp(gamma, 30, 100));
  bitmap.setHalftoneTone(tone);
}
