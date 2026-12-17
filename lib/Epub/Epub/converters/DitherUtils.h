#pragma once

#include <BitmapHelpers.h>  // applyPixelTone (Image Tone)
#include <OrderedDither.h>  // shared blue-noise / Bayer 1-bit dither (lib/GfxRenderer)
#include <stdint.h>

// Single quantization entry point used by the image converters' hot loops.
// Returns a 2-bit pixel value (0=black .. 3=white):
//   oneBit       -> 1-bit halftone, value is 0 or 3 only (X3 path). `blueNoise`
//                   selects the ordered dither field (blue noise vs Bayer).
//   useDithering -> 4-level ordered dither with tone curve selected by `tone`.
//   else         -> plain 4-level quantization (no dither, no curve).
// `tone` selects the X4 tone curve: None / Brighten (mild, default) / DarkText
// (strong lift for grey text on dark bg). Ignored on X3 and plain-quantize paths.
// See RenderConfig::whitenPaper. 1088/1024 approximates 255/240 without a divide.
inline uint8_t whitenPaper(uint8_t gray) {
  if (gray >= 240) return 255;
  return static_cast<uint8_t>((gray * 1088) >> 10);
}

inline uint8_t ditherPixel(uint8_t gray, int x, int y, bool useDithering, bool oneBit, bool blueNoise,
                           X4Tone tone = X4Tone::Brighten) {
  gray = applyPixelTone(gray);  // Image Tone, ahead of the per-image curve
  if (oneBit) return orderedDither1Bit(gray, x, y, blueNoise) ? 3 : 0;
  if (useDithering) return orderedDither4Level(gray, x, y, blueNoise, tone);
  uint8_t q = gray / 85;
  return q > 3 ? 3 : q;
}
