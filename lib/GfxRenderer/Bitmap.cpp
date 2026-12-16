#include "Bitmap.h"

#include <ImageOpsConfig.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>  // std::nothrow

#include "OrderedDither.h"  // 1-bit blue-noise / Bayer ordered dither
#if CROSSPOINT_ACCELERATED_IMAGES
#include <ImageOps.h>

#include <algorithm>
#endif

// ============================================================================
// IMAGE PROCESSING OPTIONS
// ============================================================================
// Dithering is applied when converting high-color BMPs to the display's native
// 2-bit (4-level) grayscale. Images whose palette entries all map to native
// gray levels (0, 85, 170, 255 ±21) are mapped directly without dithering.
// For cover images, dithering is done in JpegToBmpConverter.cpp instead.
constexpr bool USE_ATKINSON = true;  // Use Atkinson dithering instead of Floyd-Steinberg
// ============================================================================

Bitmap::~Bitmap() {
  delete[] errorCurRow;
  delete[] errorNextRow;

  delete atkinsonDitherer;
  delete fsDitherer;
}

uint16_t Bitmap::readLE16(HalFile& f) {
  const int c0 = f.read();
  const int c1 = f.read();
  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  return static_cast<uint16_t>(b0) | (static_cast<uint16_t>(b1) << 8);
}

uint32_t Bitmap::readLE32(HalFile& f) {
  const int c0 = f.read();
  const int c1 = f.read();
  const int c2 = f.read();
  const int c3 = f.read();

  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  const auto b2 = static_cast<uint8_t>(c2 < 0 ? 0 : c2);
  const auto b3 = static_cast<uint8_t>(c3 < 0 ? 0 : c3);

  return static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) | (static_cast<uint32_t>(b2) << 16) |
         (static_cast<uint32_t>(b3) << 24);
}

const char* Bitmap::errorToString(BmpReaderError err) {
  switch (err) {
    case BmpReaderError::Ok:
      return "Ok";
    case BmpReaderError::FileInvalid:
      return "FileInvalid";
    case BmpReaderError::SeekStartFailed:
      return "SeekStartFailed";
    case BmpReaderError::NotBMP:
      return "NotBMP (missing 'BM')";
    case BmpReaderError::DIBTooSmall:
      return "DIBTooSmall (<40 bytes)";
    case BmpReaderError::BadPlanes:
      return "BadPlanes (!= 1)";
    case BmpReaderError::UnsupportedBpp:
      return "UnsupportedBpp (expected 1, 2, 4, 8, 24, or 32)";
    case BmpReaderError::UnsupportedCompression:
      return "UnsupportedCompression (expected BI_RGB or BI_BITFIELDS for 32bpp)";
    case BmpReaderError::BadDimensions:
      return "BadDimensions";
    case BmpReaderError::ImageTooLarge:
      return "ImageTooLarge (max 2048x3072)";
    case BmpReaderError::PaletteTooLarge:
      return "PaletteTooLarge";

    case BmpReaderError::SeekPixelDataFailed:
      return "SeekPixelDataFailed";
    case BmpReaderError::BufferTooSmall:
      return "BufferTooSmall";

    case BmpReaderError::OomRowBuffer:
      return "OomRowBuffer";
    case BmpReaderError::ShortReadRow:
      return "ShortReadRow";
  }
  return "Unknown";
}

BmpReaderError Bitmap::parseHeaders() {
  // Any ditherer left from a previous file must go before this parse decides
  // anything: the read path keys off the raw pointers, and a row buffer sized
  // for the old width would overflow on this one.
  delete atkinsonDitherer;
  atkinsonDitherer = nullptr;
  delete fsDitherer;
  fsDitherer = nullptr;
  ditherWidth_ = 0;
#ifdef BOARD_HAS_PSRAM
  rowWindow_.invalidate();  // this parse seeks the file; the window no longer matches it
  rowWindowFailed = false;
#endif
  if (!file) return BmpReaderError::FileInvalid;
  if (!file.seek(0)) return BmpReaderError::SeekStartFailed;

  // --- BMP FILE HEADER ---
  const uint16_t bfType = readLE16(file);
  if (bfType != 0x4D42) return BmpReaderError::NotBMP;

  file.seekCur(8);
  bfOffBits = readLE32(file);

  // --- DIB HEADER ---
  const uint32_t biSize = readLE32(file);
  if (biSize < 40) return BmpReaderError::DIBTooSmall;

  width = static_cast<int32_t>(readLE32(file));
  const auto rawHeight = static_cast<int32_t>(readLE32(file));
  topDown = rawHeight < 0;
  height = topDown ? -rawHeight : rawHeight;

  const uint16_t planes = readLE16(file);
  bpp = readLE16(file);
  const uint32_t comp = readLE32(file);
  const bool validBpp = bpp == 1 || bpp == 2 || bpp == 4 || bpp == 8 || bpp == 24 || bpp == 32;

  if (planes != 1) return BmpReaderError::BadPlanes;
  if (!validBpp) return BmpReaderError::UnsupportedBpp;
  // Allow BI_RGB (0) for all, and BI_BITFIELDS (3) for 32bpp which is common for BGRA masks.
  if (!(comp == 0 || (bpp == 32 && comp == 3))) return BmpReaderError::UnsupportedCompression;

  file.seekCur(12);  // biSizeImage, biXPelsPerMeter, biYPelsPerMeter
  colorsUsed = readLE32(file);
  // BMP spec: colorsUsed==0 means default (2^bpp for paletted formats)
  if (colorsUsed == 0 && bpp <= 8) colorsUsed = 1u << bpp;
  if (colorsUsed > 256u) return BmpReaderError::PaletteTooLarge;
  file.seekCur(4);  // biClrImportant

  if (width <= 0 || height <= 0) return BmpReaderError::BadDimensions;

  // Safety limits to prevent memory issues on ESP32
  constexpr int MAX_IMAGE_WIDTH = 2048;
  constexpr int MAX_IMAGE_HEIGHT = 3072;
  if (width > MAX_IMAGE_WIDTH || height > MAX_IMAGE_HEIGHT) {
    return BmpReaderError::ImageTooLarge;
  }

  // Pre-calculate Row Bytes to avoid doing this every row
  rowBytes = (width * bpp + 31) / 32 * 4;

  for (int i = 0; i < 256; i++) paletteLum[i] = static_cast<uint8_t>(i);
  // The palette follows the DIB header, which is longer than 40 bytes for V4/V5 files.
  if (colorsUsed > 0 && !file.seek(14 + biSize)) return BmpReaderError::SeekPixelDataFailed;
  if (colorsUsed > 0) {
    for (uint32_t i = 0; i < colorsUsed; i++) {
      uint8_t rgb[4];
      file.read(rgb, 4);  // Read B, G, R, Reserved in one go
      paletteLum[i] = (77u * rgb[2] + 150u * rgb[1] + 29u * rgb[0]) >> 8;
    }
  }

  if (!file.seek(bfOffBits)) {
    return BmpReaderError::SeekPixelDataFailed;
  }

  // Check if palette luminances map cleanly to the display's 4 native gray levels.
  // Native levels are 0, 85, 170, 255 — i.e. values where (lum >> 6) is lossless.
  // If all palette entries are near a native level, we can skip dithering entirely.
  preDithered = false;
  nativePalette = bpp <= 2;  // 1-bit and 2-bit are always native
  // A 24/32-bit file may still list colors; its pixels are not palette indices.
  if (!nativePalette && bpp <= 8 && colorsUsed > 0) {
    nativePalette = true;
    for (uint32_t i = 0; i < colorsUsed; i++) {
      const uint8_t lum = paletteLum[i];
      const uint8_t level = lum >> 6;            // quantize to 0-3
      const uint8_t reconstructed = level * 85;  // back to 0, 85, 170, 255
      if (lum > reconstructed + 21 || lum + 21 < reconstructed) {
        nativePalette = false;  // luminance is too far from any native level
        break;
      }
    }
  }

  // Decide pixel processing strategy:
  //  - Native palette → direct mapping, no processing needed
  //  - High-color + dithering enabled → error-diffusion dithering (Atkinson or Floyd-Steinberg)
  //  - High-color + dithering disabled → simple quantization (no error diffusion)
  const bool highColor = !nativePalette;
  if (highColor && dithering) {
    if (oneBitDither) {
      // X3: pure 1-bit halftone via stateless ordered dither (blue noise or
      // Bayer) — no ditherer object needed; handled inline in packPixel.
    } else if (ditherMode == IMG_DITHER_ERROR_DIFFUSION) {
      // X4 error-diffusion (best photo quality; row-streamed BMP allows it).
      // On OOM (nothrow alloc fails) fall back to the stateless ordered 4-level
      // path, which needs no buffers — degrades dither quality but never crashes.
      if (USE_ATKINSON) {
        atkinsonDitherer = new (std::nothrow) AtkinsonDitherer(width);
        if (!atkinsonDitherer || !atkinsonDitherer->ok()) {
          delete atkinsonDitherer;
          atkinsonDitherer = nullptr;
          fourLevelOrdered = true;
        }
      } else {
        fsDitherer = new (std::nothrow) FloydSteinbergDitherer(width);
        if (!fsDitherer || !fsDitherer->ok()) {
          delete fsDitherer;
          fsDitherer = nullptr;
          fourLevelOrdered = true;
        }
      }
    } else {
      // X4 ordered 4-level (blue noise or Bayer) — stateless, inline in packPixel.
      fourLevelOrdered = true;
    }
    // The error-diffusion ditherers correct against the value each level RENDERS at, so
    // the 3-tone target has to reach them too -- otherwise they keep diffusing against
    // two mid levels the panel shows as one.
    if (threeLevelGray > 0) {
      if (atkinsonDitherer) atkinsonDitherer->setThreeLevel(threeLevelGray);
      if (fsDitherer) fsDitherer->setThreeLevel(threeLevelGray);
    }
  }

  grayToneLut.reset();
  // Not on a native palette: its pixels already sit on the panel's four levels, and a curve
  // would push them onto neighbouring ones (dark gray to black, light gray to white).
  if (grayGammaX100 != 100 && !oneBitDither && !nativePalette) {
    // A table rather than powf per pixel: a wallpaper is ~400k pixels.
    grayToneLut = makeUniqueNoThrow<uint8_t[]>(256);
    if (grayToneLut) {
      const float g = static_cast<float>(grayGammaX100) / 100.0f;
      for (int i = 0; i < 256; ++i) {
        grayToneLut[i] = static_cast<uint8_t>(std::lround(255.0f * std::pow(static_cast<float>(i) / 255.0f, g)));
      }
    } else {
      LOG_ERR("BMP", "OOM: gray tone table, drawing without it");
    }
  }

  if (autoToneCurve && highColor && dithering && !oneBitDither) toneCurve_ = probeToneCurve();

  return BmpReaderError::Ok;
}

X4Tone Bitmap::probeToneCurve() {
  const auto out = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>((width + 3) / 4));
  const auto row = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(rowBytes));
  if (!out || !row) {
    LOG_ERR("BMP", "OOM: tone probe rows, keeping the default curve");
    return X4Tone::Brighten;
  }
  LumTally tally;
  lumTally = &tally;
  if (rewindToData() == BmpReaderError::Ok) {
    for (int y = 0; y < height; y++) {
      if (readNextRow(out.get(), row.get()) != BmpReaderError::Ok) break;
    }
  }
  lumTally = nullptr;
  rewindToData();
  if (tally.count == 0) return X4Tone::Brighten;
  const uint32_t darkPct = tally.dark * 100u / tally.count;
  const uint32_t brightPct = tally.bright * 100u / tally.count;
  const uint32_t midPct = tally.mid * 100u / tally.count;
  const X4Tone curve = classifyImageTone(darkPct, brightPct, midPct);
  const uint32_t jumpPct = tally.jumps * 100u / tally.count;
  preDithered = jumpPct >= PRE_DITHERED_JUMP_PCT;
  SdDebugLog::log("BMP", "tone probe dark=%u bright=%u mid=%u curve=%d jumps=%u dithered=%d",
                  static_cast<unsigned>(darkPct), static_cast<unsigned>(brightPct), static_cast<unsigned>(midPct),
                  static_cast<int>(curve), static_cast<unsigned>(jumpPct), preDithered ? 1 : 0);
  return curve;
}

// packed 2bpp output, 0 = black, 1 = dark gray, 2 = light gray, 3 = white
BmpReaderError Bitmap::readRawRow(uint8_t* rowBuffer) const {
  // Note: rowBuffer should be pre-allocated by the caller to size 'rowBytes'
#ifdef BOARD_HAS_PSRAM
  const size_t rowBytesSz = static_cast<size_t>(rowBytes);
  // ~128 rows per refill, clamped so tiny rows stay cheap and huge rows
  // (wider than the clamp) get one row per read, no worse than unbuffered.
  const size_t window = rowBytesSz * 128 < 8192 ? rowBytesSz * 128 : 8192;
  const size_t cap = rowBytesSz > window ? rowBytesSz : window;
  if (!rowWindowFailed && rowWindow_.capacity() < cap && !rowWindow_.allocate(cap)) {
    LOG_ERR("BMP", "OOM: row window (%u bytes), falling back to per-row reads", static_cast<unsigned>(cap));
    rowWindowFailed = true;
  }
  if (rowWindowFailed) {
    if (file.read(rowBuffer, rowBytes) != rowBytes) return BmpReaderError::ShortReadRow;
  } else if (!rowWindow_.serveRow(rowBuffer, rowBytesSz, [this](uint8_t* dst, size_t want) {
               return static_cast<int>(file.read(dst, want));
             })) {
    return BmpReaderError::ShortReadRow;
  }
#else
  if (file.read(rowBuffer, rowBytes) != rowBytes) return BmpReaderError::ShortReadRow;
#endif

  return BmpReaderError::Ok;
}

// Luminance of each pixel of one raw row, in order, through sink(lum).
template <typename Sink>
BmpReaderError Bitmap::forEachRowLum(const uint8_t* rowBuffer, Sink&& sink) const {
  uint8_t lum;

#if CROSSPOINT_ACCELERATED_IMAGES
  // Same luminance as the loops below, decoded a block at a time by the S3 vector kernels.
  if (bpp == 24 || bpp == 8 || bpp == 4 || bpp == 2 || bpp == 1) {
    constexpr int CHUNK_PIXELS = 128;
    alignas(16) uint8_t pixels[CHUNK_PIXELS];
    for (int first = 0; first < width; first += CHUNK_PIXELS) {
      const int count = std::min(CHUNK_PIXELS, width - first);
      if (bpp == 24) {
        imageops::bgr24ToGraySpan(rowBuffer + first * 3, pixels, count);
        for (int i = 0; i < count; ++i) sink(pixels[i]);
      } else {
        imageops::unpackIndexSpan(rowBuffer, pixels, count, static_cast<imageops::IndexDepth>(bpp), first);
        for (int i = 0; i < count; ++i) sink(paletteLum[pixels[i]]);
      }
    }
    return BmpReaderError::Ok;
  }
#endif

  switch (bpp) {
    case 32: {
      const uint8_t* p = rowBuffer;
      for (int x = 0; x < width; x++) {
        lum = (77u * p[2] + 150u * p[1] + 29u * p[0]) >> 8;
        sink(lum);
        p += 4;
      }
      break;
    }
    case 24: {
      const uint8_t* p = rowBuffer;
      for (int x = 0; x < width; x++) {
        lum = (77u * p[2] + 150u * p[1] + 29u * p[0]) >> 8;
        sink(lum);
        p += 3;
      }
      break;
    }
    case 8: {
      for (int x = 0; x < width; x++) {
        sink(paletteLum[rowBuffer[x]]);
      }
      break;
    }
    case 4: {
      for (int x = 0; x < width; x++) {
        const uint8_t nibble = (x & 1) ? (rowBuffer[x >> 1] & 0x0F) : (rowBuffer[x >> 1] >> 4);
        sink(paletteLum[nibble]);
      }
      break;
    }
    case 2: {
      for (int x = 0; x < width; x++) {
        lum = paletteLum[(rowBuffer[x >> 2] >> (6 - ((x & 3) * 2))) & 0x03];
        sink(lum);
      }
      break;
    }
    case 1: {
      for (int x = 0; x < width; x++) {
        // Get palette index (0 or 1) from bit at position x
        const uint8_t palIndex = (rowBuffer[x >> 3] & (0x80 >> (x & 7))) ? 1 : 0;
        // Use palette lookup for proper black/white mapping
        lum = paletteLum[palIndex];
        sink(lum);
      }
      break;
    }
    default:
      return BmpReaderError::UnsupportedBpp;
  }

  return BmpReaderError::Ok;
}

// The 2bpp level of one pixel at column x of the current output row (prevRowY).
uint8_t Bitmap::quantizeLum(uint8_t lum, const int x) const {
  if (grayToneLut) lum = grayToneLut[lum];
  uint8_t color;
  if (oneBitDither) {
    // Stateless 1-bit ordered dither. Map true(white)/false(black) to the
    // 2bpp domain (3 / 0) so the BW render path's `val < 3` test draws black
    // for 0 and white for 3. prevRowY is the current output row. The X3 tone
    // curve is applied inside orderedDither1Bit (halftoneTone picks which), so
    // pass raw luminance.
    // Error-diffusion maps to blue noise on X3 (no 4-level path).
    color = orderedDither1Bit(lum, x, prevRowY, ditherMode != IMG_DITHER_BAYER, halftoneTone) ? 3 : 0;
  } else if (fourLevelOrdered) {
    // X4 ordered: X4 tone curve + blue-noise or 8x8 Bayer field. Three tones where the
    // panel only has three -- dithering to four would place tone between two levels that
    // render identically, and lose it.
    color = threeLevelGray > 0 ? orderedDither3Level(lum, x, prevRowY, ditherMode == IMG_DITHER_BLUE_NOISE, toneCurve_)
                               : orderedDither4Level(lum, x, prevRowY, ditherMode == IMG_DITHER_BLUE_NOISE, toneCurve_);
  } else if (atkinsonDitherer) {
    // X4 (4-level error diffusion): lift midtones with the X4 tone curve first
    // so e-ink dot gain doesn't leave grays muddy. Error diffusion then
    // preserves that corrected tone.
    color = atkinsonDitherer->processPixel(applyX4Tone(adjustPixel(lum), toneCurve_), x);
  } else if (fsDitherer) {
    color = fsDitherer->processPixel(applyX4Tone(adjustPixel(lum), toneCurve_), x);
  } else {
    if (nativePalette) {
      // Palette matches native gray levels: direct mapping (still apply brightness/contrast/gamma)
      color = static_cast<uint8_t>(adjustPixel(lum) >> 6);
    } else {
      // Non-native palette with dithering disabled: simple quantization
      color = quantize(adjustPixel(lum), x, prevRowY);
    }
  }
  return color;
}

void Bitmap::tallyLum(const uint8_t lum) const {
  if (!lumTally) return;
  // Sampled before any tone, as the book-picture probes sample the decoded image.
  if (lumTally->count > 0 && (lum > lumTally->prev ? lum - lumTally->prev : lumTally->prev - lum) >= 64) {
    lumTally->jumps++;
  }
  lumTally->prev = lum;
  lumTally->count++;
  if (lum <= X4_DARK_PIXEL_CUTOFF) lumTally->dark++;
  if (lum >= X4_BRIGHT_PIXEL_CUTOFF) lumTally->bright++;
  if (lum >= X4_TEXT_PIXEL_CUTOFF && lum < X4_BRIGHT_PIXEL_CUTOFF) lumTally->mid++;
}

BmpReaderError Bitmap::ditherLumRow(const uint8_t* lum, const int count, uint8_t* data) const {
  prevRowY += 1;
  uint8_t* outPtr = data;
  uint8_t currentOutByte = 0;
  int bitShift = 6;
  for (int x = 0; x < count; x++) {
    currentOutByte |= static_cast<uint8_t>(quantizeLum(lum[x], x) << bitShift);
    if (bitShift == 0) {
      *outPtr++ = currentOutByte;
      currentOutByte = 0;
      bitShift = 6;
    } else {
      bitShift -= 2;
    }
  }
  if (atkinsonDitherer)
    atkinsonDitherer->nextRow();
  else if (fsDitherer)
    fsDitherer->nextRow();
  if (bitShift != 6) *outPtr = currentOutByte;
  return BmpReaderError::Ok;
}

BmpReaderError Bitmap::readNextRow(uint8_t* data, uint8_t* rowBuffer) const {
  const BmpReaderError readResult = readRawRow(rowBuffer);
  if (readResult != BmpReaderError::Ok) return readResult;

  prevRowY += 1;

#if CROSSPOINT_ACCELERATED_IMAGES
  // A native 1- or 2-bit row that quantizeLum would map level for level: whole bytes at a time.
  if (nativePalette && bpp <= 2 && !oneBitDither && !fourLevelOrdered && !atkinsonDitherer && !fsDitherer &&
      !lumTally) {
    const auto level = [&](const int index) {
      const uint8_t lum = grayToneLut ? grayToneLut[paletteLum[index]] : paletteLum[index];
      return static_cast<unsigned>(adjustPixel(lum) >> 6);
    };
    const uint8_t tailMask = static_cast<uint8_t>(0xffu << (8 - (width & 3) * 2));
    if (bpp == 2 && level(0) == 0 && level(1) == 1 && level(2) == 2 && level(3) == 3) {
      const int bytes = (width + 3) / 4;
      memcpy(data, rowBuffer, bytes);
      if (width & 3) data[bytes - 1] &= tailMask;
      return BmpReaderError::Ok;
    }
    if (bpp == 1) {
      // Spread four source bits into the low bit of four 2bpp lanes.
      static constexpr uint8_t SPREAD[16] = {0, 1, 4, 5, 16, 17, 20, 21, 64, 65, 68, 69, 80, 81, 84, 85};
      const unsigned zero = level(0);
      const unsigned one = level(1);
      for (int x = 0; x < width; x += 4) {
        const uint8_t packed = rowBuffer[x >> 3];
        const uint8_t lanes = SPREAD[(x & 4) ? packed & 0x0f : packed >> 4];
        data[x >> 2] = static_cast<uint8_t>(lanes * one | (lanes ^ 0x55u) * zero);
      }
      if (width & 3) data[(width - 1) / 4] &= tailMask;
      return BmpReaderError::Ok;
    }
  }
#endif

  uint8_t* outPtr = data;
  uint8_t currentOutByte = 0;
  int bitShift = 6;
  int currentX = 0;
  const BmpReaderError result = forEachRowLum(rowBuffer, [&](const uint8_t lum) {
    tallyLum(lum);
    currentOutByte |= static_cast<uint8_t>(quantizeLum(lum, currentX) << bitShift);
    if (bitShift == 0) {
      *outPtr++ = currentOutByte;
      currentOutByte = 0;
      bitShift = 6;
    } else {
      bitShift -= 2;
    }
    currentX++;
  });
  if (result != BmpReaderError::Ok) return result;

  if (atkinsonDitherer)
    atkinsonDitherer->nextRow();
  else if (fsDitherer)
    fsDitherer->nextRow();

  // Flush remaining bits if width is not a multiple of 4
  if (bitShift != 6) *outPtr = currentOutByte;

  return BmpReaderError::Ok;
}

BmpReaderError Bitmap::readRowLum(uint8_t* lumOut, uint8_t* rowBuffer) const {
  const BmpReaderError readResult = readRawRow(rowBuffer);
  if (readResult != BmpReaderError::Ok) return readResult;
  int x = 0;
  return forEachRowLum(rowBuffer, [&](const uint8_t lum) {
    tallyLum(lum);
    lumOut[x++] = lum;
  });
}

bool Bitmap::setDitherWidth(const int ditherWidth) const {
  if (ditherWidth <= width || ditherWidth <= ditherWidth_) return true;
  if (atkinsonDitherer) {
    auto* wider = new (std::nothrow) AtkinsonDitherer(ditherWidth);
    if (!wider || !wider->ok()) {
      delete wider;
      return false;
    }
    if (threeLevelGray > 0) wider->setThreeLevel(threeLevelGray);
    delete atkinsonDitherer;
    atkinsonDitherer = wider;
  }
  if (fsDitherer) {
    auto* wider = new (std::nothrow) FloydSteinbergDitherer(ditherWidth);
    if (!wider || !wider->ok()) {
      delete wider;
      return false;
    }
    if (threeLevelGray > 0) wider->setThreeLevel(threeLevelGray);
    delete fsDitherer;
    fsDitherer = wider;
  }
  ditherWidth_ = ditherWidth;
  return true;
}

BmpReaderError Bitmap::rewindToData() const {
#ifdef BOARD_HAS_PSRAM
  rowWindow_.invalidate();  // the seek below moves the file; drop the window first
#endif
  if (!file.seek(bfOffBits)) {
    return BmpReaderError::SeekPixelDataFailed;
  }

  // Reset dithering when rewinding
  if (fsDitherer) fsDitherer->reset();
  if (atkinsonDitherer) atkinsonDitherer->reset();
  // Reset the row counter so the stateless ordered dither (1-bit and 4-level)
  // uses the same y per row across the BW/LSB/MSB grayscale passes; otherwise
  // each pass samples a different threshold row and the planes mismatch.
  prevRowY = -1;

  return BmpReaderError::Ok;
}
