#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include "../Memory/Memory.h"
#include "OrderedDither.h"  // X4Tone

struct BmpHeader;

// Helper functions
uint8_t quantize(int gray, int x, int y);

// How light the panel's four image gray levels look (black, dark, light, white;
// 0 = black, 255 = white), as its display driver measured them. Once set, the
// 4-level ditherers quantize to these, splitting at the midpoints, instead of
// the X4 tuning. Left unset on panels whose driver reports only even spacing.
inline uint8_t g_panelGrayLevels[4] = {0, 85, 170, 255};
inline bool g_panelGrayLevelsSet = false;
inline void setPanelGrayLevels(const uint8_t levels[4]) {
  memcpy(g_panelGrayLevels, levels, sizeof(g_panelGrayLevels));
  g_panelGrayLevelsSet = true;
}
inline uint8_t quantizePanelLevel(const int value, int& levelValue) {
  const uint8_t* levels = g_panelGrayLevels;
  uint8_t level = 0;
  while (level < 3 && value * 2 >= levels[level] + levels[level + 1]) ++level;
  levelValue = levels[level];
  return level;
}
uint8_t quantizeSimple(int gray);
uint8_t quantize1bit(int gray, int x, int y);
int adjustPixel(int gray);
// Image Tone alone (the active setPixelToneGamma / ScopedPixelTone curve), 0-255 in and out.
uint8_t applyPixelTone(uint8_t gray);
class AtkinsonDitherer;
// Gray thumbnails converted the way every picture is drawn: Image Tone, the image's own X4
// curve (classifyImageTone), then the Image Dither pattern (IMG_DITHER_*). Process-wide while set: hold a
// ScopedWallpaperGray around one conversion only.
void setWallpaperGrayDither(int ditherMode, X4Tone curve = X4Tone::Brighten);  // ditherMode -1 = off
// The 2-bit level for a raw 0-255 pixel, or -1 when no ScopedWallpaperGray is active. `atkinson`
// serves Error Diffusion; the caller still advances its rows.
int wallpaperGrayLevel(int rawGray, int x, int y, AtkinsonDitherer* atkinson);
struct ScopedWallpaperGray {
  ScopedWallpaperGray(int ditherMode, X4Tone curve) { setWallpaperGrayDither(ditherMode, curve); }
  ~ScopedWallpaperGray() { setWallpaperGrayDither(-1); }
  ScopedWallpaperGray(const ScopedWallpaperGray&) = delete;
  ScopedWallpaperGray& operator=(const ScopedWallpaperGray&) = delete;
};
// Tone curve adjustPixel applies on top (gamma x100; 100 = none). Process-wide while set: hold a
// ScopedPixelTone around one conversion only.
void setPixelToneGamma(int gammaX100);
struct ScopedPixelTone {
  explicit ScopedPixelTone(int gammaX100) { setPixelToneGamma(gammaX100); }
  ~ScopedPixelTone() { setPixelToneGamma(100); }
  ScopedPixelTone(const ScopedPixelTone&) = delete;
  ScopedPixelTone& operator=(const ScopedPixelTone&) = delete;
};

struct GrayPlanePixel {
  bool write;
  bool black;
};

// level: 0=black, 1=dark, 2=light, 3=white. drawPixel(true) clears a bit. Overlay masks set
// dark in both planes and light in MSB; absolute planes are dark=01, light=10 (MSB/LSB).
constexpr GrayPlanePixel grayPlanePixel(uint8_t level, bool msb, bool absolute) {
  if (absolute) return {true, !(level == 3 || level == (msb ? 2 : 1))};
  return {msb ? (level == 1 || level == 2) : level == 1, false};
}

enum class BmpRowOrder { BottomUp, TopDown };

// Populates a 1-bit BMP header in the provided memory.
void createBmpHeader(BmpHeader* bmpHeader, int width, int height, BmpRowOrder rowOrder);

// 1-bit Atkinson dithering - better quality than noise dithering for thumbnails
// Error distribution pattern (same as 2-bit but quantizes to 2 levels):
//     X  1/8 1/8
// 1/8 1/8 1/8
//     1/8
class Atkinson1BitDitherer {
 public:
  explicit Atkinson1BitDitherer(int width) {
    if (width <= 0) return;
    const size_t candidateRowSize = static_cast<size_t>(width) + 4;
    if (candidateRowSize > SIZE_MAX / (3 * sizeof(int16_t))) return;
    rowSize = candidateRowSize;
    errorRows = makeUniqueNoThrow<int16_t[]>(rowSize * 3);
    if (!errorRows) return;
    errorRow0 = errorRows.get();
    errorRow1 = errorRow0 + rowSize;
    errorRow2 = errorRow1 + rowSize;
  }

  // True only if all error-row buffers allocated. Callers must check before use;
  // on false the ditherer must not be used (deref would crash on a null row).
  bool ok() const { return errorRows != nullptr; }

  // EXPLICITLY DELETE THE COPY CONSTRUCTOR
  Atkinson1BitDitherer(const Atkinson1BitDitherer& other) = delete;

  // EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR
  Atkinson1BitDitherer& operator=(const Atkinson1BitDitherer& other) = delete;

  uint8_t processPixel(int gray, int x) {
    if (!ok()) return adjustPixel(gray) < 128 ? 0 : 1;

    // Apply brightness/contrast/gamma adjustments
    gray = adjustPixel(gray);

    // Add accumulated error
    int adjusted = gray + errorRow0[x + 2];
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    // Quantize to 2 levels (1-bit): 0 = black, 1 = white
    uint8_t quantized;
    int quantizedValue;
    if (adjusted < 128) {
      quantized = 0;
      quantizedValue = 0;
    } else {
      quantized = 1;
      quantizedValue = 255;
    }

    // Calculate error (only distribute 6/8 = 75%)
    int error = (adjusted - quantizedValue) >> 3;  // error/8

    // Distribute 1/8 to each of 6 neighbors
    errorRow0[x + 3] += error;  // Right
    errorRow0[x + 4] += error;  // Right+1
    errorRow1[x + 1] += error;  // Bottom-left
    errorRow1[x + 2] += error;  // Bottom
    errorRow1[x + 3] += error;  // Bottom-right
    errorRow2[x + 2] += error;  // Two rows down

    return quantized;
  }

  void nextRow() {
    if (!ok()) return;
    int16_t* temp = errorRow0;
    errorRow0 = errorRow1;
    errorRow1 = errorRow2;
    errorRow2 = temp;
    memset(errorRow2, 0, rowSize * sizeof(int16_t));
  }

  void reset() {
    if (!ok()) return;
    memset(errorRow0, 0, rowSize * sizeof(int16_t));
    memset(errorRow1, 0, rowSize * sizeof(int16_t));
    memset(errorRow2, 0, rowSize * sizeof(int16_t));
  }

 private:
  size_t rowSize{0};
  std::unique_ptr<int16_t[]> errorRows;
  int16_t* errorRow0 = nullptr;
  int16_t* errorRow1 = nullptr;
  int16_t* errorRow2 = nullptr;
};

// Atkinson dithering - distributes only 6/8 (75%) of error for cleaner results
// Error distribution pattern:
//     X  1/8 1/8
// 1/8 1/8 1/8
//     1/8
// Less error buildup = fewer artifacts than Floyd-Steinberg
// --- 3-level quantization for panels whose two mid buckets are one tone --------
// Black / the single gray / white, with the value each level ACTUALLY renders at
// so error diffusion corrects against reality. The 4-level table below assumes
// levels 1 and 2 land at 30 and 80; on a panel that drives both mid buckets with
// the same waveform they both land on `grayValue`, and the diffusion never
// notices -- which lifts every shadow and low midtone onto that one flat tone.
//
// grayValue is the assumed rendered luminance of that gray. It is not measured
// (no reference exists for it), so it is a caller-supplied tuning knob: raising
// it darkens the image (each gray dot is credited with more light, so fewer are
// spent), lowering it brightens.
struct ThreeLevelQuant {
  uint8_t level;
  int16_t value;
};
inline ThreeLevelQuant quantizeThreeLevel(int adjusted, int grayValue) {
  // Midpoints between the three rendered values, so a pixel goes to whichever
  // tone it is actually closest to.
  const int loCut = (15 + grayValue) / 2;
  const int hiCut = (grayValue + 210) / 2;
  if (adjusted < loCut) return {0, 15};
  if (adjusted < hiCut) return {1, static_cast<int16_t>(grayValue)};
  return {3, 210};
}

class AtkinsonDitherer {
 public:
  explicit AtkinsonDitherer(int width) {
    if (width <= 0) return;
    const size_t candidateRowSize = static_cast<size_t>(width) + 4;
    if (candidateRowSize > SIZE_MAX / (3 * sizeof(int16_t))) return;
    rowSize = candidateRowSize;
    errorRows = makeUniqueNoThrow<int16_t[]>(rowSize * 3);
    if (!errorRows) return;
    errorRow0 = errorRows.get();
    errorRow1 = errorRow0 + rowSize;
    errorRow2 = errorRow1 + rowSize;
  }

  // True only if the error rows allocated. Callers must check before use; on false the
  // ditherer still answers processPixel(), but with a plain threshold and no diffusion.
  bool ok() const { return errorRows != nullptr; }

  // **1. EXPLICITLY DELETE THE COPY CONSTRUCTOR**
  AtkinsonDitherer(const AtkinsonDitherer& other) = delete;

  // **2. EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR**
  AtkinsonDitherer& operator=(const AtkinsonDitherer& other) = delete;

  // Quantize to three real tones instead of four nominal ones. See
  // quantizeThreeLevel: `grayValue` is the assumed rendered luminance of the
  // panel's single gray. 0 (the default) keeps the 4-level behaviour.
  void setThreeLevel(int grayValue) { threeLevelGray_ = grayValue; }

  uint8_t processPixel(int gray, int x) {
    // Add accumulated error
    int adjusted = gray + (ok() ? errorRow0[x + 2] : 0);
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    if (threeLevelGray_ > 0) {
      const ThreeLevelQuant q = quantizeThreeLevel(adjusted, threeLevelGray_);
      distributeError((adjusted - q.value) >> 3, x);
      return q.level;
    }

    // Quantize to 4 levels
    uint8_t quantized;
    int quantizedValue;
    if (g_panelGrayLevelsSet) {  // measured panel levels (setPanelGrayLevels)
      quantized = quantizePanelLevel(adjusted, quantizedValue);
    } else if (false) {  // original thresholds
      if (adjusted < 43) {
        quantized = 0;
        quantizedValue = 0;
      } else if (adjusted < 128) {
        quantized = 1;
        quantizedValue = 85;
      } else if (adjusted < 213) {
        quantized = 2;
        quantizedValue = 170;
      } else {
        quantized = 3;
        quantizedValue = 255;
      }
    } else {  // fine-tuned to X4 eink display
      if (adjusted < 30) {
        quantized = 0;
        quantizedValue = 15;
      } else if (adjusted < 50) {
        quantized = 1;
        quantizedValue = 30;
      } else if (adjusted < 140) {
        quantized = 2;
        quantizedValue = 80;
      } else {
        quantized = 3;
        quantizedValue = 210;
      }
    }

    if (!ok()) return quantized;

    // Calculate error (only distribute 6/8 = 75%)
    distributeError((adjusted - quantizedValue) >> 3, x);  // error/8

    return quantized;
  }

  // Distribute 1/8 of the error to each of 6 neighbors (Atkinson's 6/8 = 75%).
  void distributeError(int error, int x) {
    errorRow0[x + 3] += error;  // Right
    errorRow0[x + 4] += error;  // Right+1
    errorRow1[x + 1] += error;  // Bottom-left
    errorRow1[x + 2] += error;  // Bottom
    errorRow1[x + 3] += error;  // Bottom-right
    errorRow2[x + 2] += error;  // Two rows down
  }

  void nextRow() {
    if (!ok()) return;
    int16_t* temp = errorRow0;
    errorRow0 = errorRow1;
    errorRow1 = errorRow2;
    errorRow2 = temp;
    memset(errorRow2, 0, rowSize * sizeof(int16_t));
  }

  void reset() {
    if (!ok()) return;
    memset(errorRow0, 0, rowSize * sizeof(int16_t));
    memset(errorRow1, 0, rowSize * sizeof(int16_t));
    memset(errorRow2, 0, rowSize * sizeof(int16_t));
  }

 private:
  size_t rowSize{0};
  std::unique_ptr<int16_t[]> errorRows;
  int16_t* errorRow0 = nullptr;
  int16_t* errorRow1 = nullptr;
  int16_t* errorRow2 = nullptr;
  int threeLevelGray_ = 0;  // >0 = quantize to 3 real tones (see setThreeLevel)
};

// Floyd-Steinberg error diffusion dithering with serpentine scanning
// Serpentine scanning alternates direction each row to reduce "worm" artifacts
// Error distribution pattern (left-to-right):
//       X   7/16
// 3/16 5/16 1/16
// Error distribution pattern (right-to-left, mirrored):
// 1/16 5/16 3/16
//      7/16  X
class FloydSteinbergDitherer {
 public:
  explicit FloydSteinbergDitherer(int width) : rowCount(0) {
    if (width <= 0) return;
    const size_t candidateRowSize = static_cast<size_t>(width) + 2;
    if (candidateRowSize > SIZE_MAX / (2 * sizeof(int16_t))) return;
    rowSize = candidateRowSize;
    errorRows = makeUniqueNoThrow<int16_t[]>(rowSize * 2);
    if (!errorRows) return;
    errorCurRow = errorRows.get();
    errorNextRow = errorCurRow + rowSize;
  }

  // True only if both error-row buffers allocated; callers must check before use.
  bool ok() const { return errorRows != nullptr; }

  // **1. EXPLICITLY DELETE THE COPY CONSTRUCTOR**
  FloydSteinbergDitherer(const FloydSteinbergDitherer& other) = delete;

  // **2. EXPLICITLY DELETE THE COPY ASSIGNMENT OPERATOR**
  FloydSteinbergDitherer& operator=(const FloydSteinbergDitherer& other) = delete;

  // Quantize to three real tones instead of four nominal ones (see
  // quantizeThreeLevel). 0 (the default) keeps the 4-level behaviour.
  void setThreeLevel(int grayValue) { threeLevelGray_ = grayValue; }

  // Process a single pixel and return quantized 2-bit value
  // x is the logical x position (0 to width-1), direction handled internally
  uint8_t processPixel(int gray, int x) {
    // Add accumulated error to this pixel
    int adjusted = gray + (ok() ? errorCurRow[x + 1] : 0);

    // Clamp to valid range
    if (adjusted < 0) adjusted = 0;
    if (adjusted > 255) adjusted = 255;

    if (threeLevelGray_ > 0) {
      const ThreeLevelQuant q = quantizeThreeLevel(adjusted, threeLevelGray_);
      distributeError(adjusted - q.value, x);
      return q.level;
    }

    // Quantize to 4 levels (0, 85, 170, 255)
    uint8_t quantized;
    int quantizedValue;
    if (g_panelGrayLevelsSet) {  // measured panel levels (setPanelGrayLevels)
      quantized = quantizePanelLevel(adjusted, quantizedValue);
    } else if (false) {  // original thresholds
      if (adjusted < 43) {
        quantized = 0;
        quantizedValue = 0;
      } else if (adjusted < 128) {
        quantized = 1;
        quantizedValue = 85;
      } else if (adjusted < 213) {
        quantized = 2;
        quantizedValue = 170;
      } else {
        quantized = 3;
        quantizedValue = 255;
      }
    } else {  // fine-tuned to X4 eink display
      if (adjusted < 30) {
        quantized = 0;
        quantizedValue = 15;
      } else if (adjusted < 50) {
        quantized = 1;
        quantizedValue = 30;
      } else if (adjusted < 140) {
        quantized = 2;
        quantizedValue = 80;
      } else {
        quantized = 3;
        quantizedValue = 210;
      }
    }

    if (!ok()) return quantized;

    // Calculate error
    distributeError(adjusted - quantizedValue, x);

    return quantized;
  }

  // Distribute the error to neighbors (serpentine: direction-aware).
  void distributeError(int error, int x) {
    // Distribute error to neighbors (serpentine: direction-aware)
    if (!isReverseRow()) {
      // Left to right: standard distribution
      // Right: 7/16
      errorCurRow[x + 2] += (error * 7) >> 4;
      // Bottom-left: 3/16
      errorNextRow[x] += (error * 3) >> 4;
      // Bottom: 5/16
      errorNextRow[x + 1] += (error * 5) >> 4;
      // Bottom-right: 1/16
      errorNextRow[x + 2] += (error) >> 4;
    } else {
      // Right to left: mirrored distribution
      // Left: 7/16
      errorCurRow[x] += (error * 7) >> 4;
      // Bottom-right: 3/16
      errorNextRow[x + 2] += (error * 3) >> 4;
      // Bottom: 5/16
      errorNextRow[x + 1] += (error * 5) >> 4;
      // Bottom-left: 1/16
      errorNextRow[x] += (error) >> 4;
    }
  }

  // Call at the end of each row to swap buffers
  void nextRow() {
    if (!ok()) return;
    // Swap buffers
    int16_t* temp = errorCurRow;
    errorCurRow = errorNextRow;
    errorNextRow = temp;
    // Clear the next row buffer
    memset(errorNextRow, 0, rowSize * sizeof(int16_t));
    rowCount++;
  }

  // Check if current row should be processed in reverse
  bool isReverseRow() const { return (rowCount & 1) != 0; }

  // Reset for a new image or MCU block
  void reset() {
    if (!ok()) return;
    memset(errorCurRow, 0, rowSize * sizeof(int16_t));
    memset(errorNextRow, 0, rowSize * sizeof(int16_t));
    rowCount = 0;
  }

 private:
  int rowCount;
  size_t rowSize{0};
  std::unique_ptr<int16_t[]> errorRows;
  int16_t* errorCurRow = nullptr;
  int16_t* errorNextRow = nullptr;
  int threeLevelGray_ = 0;  // >0 = quantize to 3 real tones (see setThreeLevel)
};
