#include "PngToFramebufferConverter.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <InflateReader.h>
#include <Logging.h>
#include <Memory.h>
#include <PNGdec.h>
#include <SdDebugLog.h>
#include <esp_heap_caps.h>

#include <cstdlib>
#include <memory>
#include <new>

#include "DirectPixelWriter.h"
#include "DitherUtils.h"
#include "PixelCache.h"
#include "PortraitImageRows.h"

namespace {

// Context struct passed through PNGdec callbacks to avoid global mutable state.
// The draw callback receives this via pDraw->pUser (set by png.decode()).
// The file I/O callbacks receive the HalFile* via pFile->fHandle (set by pngOpen()).
struct PngContext {
  GfxRenderer* renderer{nullptr};
  const RenderConfig* config{nullptr};
  int screenWidth{0};
  int screenHeight{0};

  // Scaling state
  float scale{1.f};
  int srcWidth{0};
  int srcHeight{0};
  int dstWidth{0};
  int dstHeight{0};
  int lastDstY{-1};  // Track last rendered destination Y to avoid duplicates

  PixelCache cache;
  StreamingPixelCache* stream{nullptr};  // non-null => cache rows stream to SD instead of `cache`
  bool caching{false};

  uint8_t* grayLineBuffer{nullptr};
  uint32_t lastYieldMs{0};  // throttle state for yieldDuringDecode()

  // Per-image tone curve selection (see X4Tone in OrderedDither.h). Determined by
  // a sampled luminance probe before the real decode. Defaults to Brighten
  // (= mild lift, prior behaviour for dark images) so a probe failure is safe.
  X4Tone tone{X4Tone::Brighten};

  // Batches finished rows across callbacks into framebuffer bytes on the S3 boards.
  portraitImage::LevelBatch levels;

  // RenderConfig::cacheOnly for this decode.
  bool cacheOnly{false};
  // Set when config->shouldCancel asked for an abort.
  bool cancelled{false};
};

// File I/O callbacks use pFile->fHandle to access the HalFile*,
// avoiding the need for global file state.
void* pngOpenWithHandle(const char* filename, int32_t* size) {
  HalFile* f = new HalFile();
  if (!Storage.openFileForRead("PNG", std::string(filename), *f)) {
    delete f;
    return nullptr;
  }
  *size = f->size();
  return f;
}

void pngCloseWithHandle(void* handle) {
  HalFile* f = reinterpret_cast<HalFile*>(handle);
  if (f) {
    f->close();
    delete f;
  }
}

int32_t pngReadWithHandle(PNGFILE* pFile, uint8_t* pBuf, int32_t len) {
  HalFile* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f) return 0;
  return f->read(pBuf, len);
}

int32_t pngSeekWithHandle(PNGFILE* pFile, int32_t pos) {
  HalFile* f = reinterpret_cast<HalFile*>(pFile->fHandle);
  if (!f) return -1;
  return f->seek(pos);
}

// The PNG decoder is heap-allocated on demand, so its memory is only held while decoding.
// scripts/patch_pngdec.py moves its 32 KB zlib window out of the object (see PngZlibWindow),
// leaving ~26 KB here: mostly the PNG_MAX_BUFFERED_PIXELS row buffer and inflate state.
constexpr size_t PNG_ZLIB_WINDOW_BYTES = 32768;
constexpr size_t MIN_FREE_HEAP_FOR_PNG = sizeof(PNG) + 16 * 1024;  // decoder + 16 KB headroom

// PNGdec's inflate dictionary. Borrows the InflateReader window allocated on the pristine
// boot heap (idle during an image decode); allocates its own only if that one is busy or
// released. Keeps every PNG decode from needing one ~58 KB contiguous block, which the
// X3's fragmented reading heap stops having after a few page turns.
class PngZlibWindow {
 public:
  PngZlibWindow() : borrowed(InflateReader::acquireScratch(PNG_ZLIB_WINDOW_BYTES)) {
    if (!borrowed) owned = makeUniqueNoThrow<uint8_t[]>(PNG_ZLIB_WINDOW_BYTES);
  }
  ~PngZlibWindow() {
    if (borrowed) InflateReader::releaseScratch();
  }
  PngZlibWindow(const PngZlibWindow&) = delete;
  PngZlibWindow& operator=(const PngZlibWindow&) = delete;

  uint8_t* get() const { return borrowed ? borrowed : owned.get(); }

 private:
  uint8_t* borrowed;
  std::unique_ptr<uint8_t[]> owned;
};

// Mirror heap-related decode failures to SD: on an untethered X3 (no serial) these
// lines are the only trace of why an image silently failed to render. `largest`
// distinguishes exhaustion (free low) from fragmentation (free OK but no
// contiguous block for the decoder).
void logHeapFailureToSd(const char* what) {
  SdDebugLog::log("PNG", "%s free=%u largest=%u", what, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

// PNGdec keeps TWO scanlines in its internal ucPixels buffer (current + previous)
// and each scanline includes a leading filter byte.
// Required storage is therefore approximately: 2 * (pitch + 1) + alignment slack.
// If PNG_MAX_BUFFERED_PIXELS is smaller than this requirement for a given image,
// PNGdec can overrun its internal buffer before our draw callback executes.
int bytesPerPixelFromType(int pixelType) {
  switch (pixelType) {
    case PNG_PIXEL_TRUECOLOR:
      return 3;
    case PNG_PIXEL_GRAY_ALPHA:
      return 2;
    case PNG_PIXEL_TRUECOLOR_ALPHA:
      return 4;
    case PNG_PIXEL_GRAYSCALE:
    case PNG_PIXEL_INDEXED:
    default:
      return 1;
  }
}

int packedRowBytes(int srcWidth, int bitsPerSample) { return (srcWidth * bitsPerSample + 7) / 8; }

int requiredPngInternalBufferBytes(int srcWidth, int pixelType, int bitsPerSample) {
  // +1 filter byte per scanline, *2 for current+previous lines, +32 for alignment margin.
  int pitch = srcWidth * bytesPerPixelFromType(pixelType);
  if ((pixelType == PNG_PIXEL_GRAYSCALE || pixelType == PNG_PIXEL_INDEXED) && bitsPerSample < 8) {
    pitch = packedRowBytes(srcWidth, bitsPerSample);
  }
  return ((pitch + 1) * 2) + 32;
}

bool isSupportedBitDepth(int pixelType, int bitsPerSample) {
  if (bitsPerSample == 8) return true;
  if (bitsPerSample != 1 && bitsPerSample != 2 && bitsPerSample != 4) return false;
  return pixelType == PNG_PIXEL_GRAYSCALE || pixelType == PNG_PIXEL_INDEXED;
}

uint8_t readPackedSample(const uint8_t* pixels, int x, int bitsPerSample) {
  if (bitsPerSample == 8) return pixels[x];

  const int bitOffset = x * bitsPerSample;
  const int shift = 8 - bitsPerSample - (bitOffset & 7);
  const uint8_t mask = (1U << bitsPerSample) - 1;
  return (pixels[bitOffset >> 3] >> shift) & mask;
}

uint8_t expandSampleToByte(uint8_t sample, int bitsPerSample) {
  if (bitsPerSample == 8) return sample;
  const uint8_t maxSample = (1U << bitsPerSample) - 1;
  return static_cast<uint8_t>((sample * 255U) / maxSample);
}

// Convert entire source line to grayscale with alpha blending to white background.
// Low-bit-depth grayscale/indexed scanlines are packed most-significant sample first.
// For indexed PNGs with tRNS chunk, alpha values are stored at palette[768] onwards.
// Processing the whole line at once improves cache locality and reduces per-pixel overhead.
void convertLineToGray(const uint8_t* pPixels, uint8_t* grayLine, int width, int pixelType, int bitsPerSample,
                       uint8_t* palette, int hasAlpha) {
  switch (pixelType) {
    case PNG_PIXEL_GRAYSCALE:
      if (bitsPerSample == 8) {
        memcpy(grayLine, pPixels, width);
      } else {
        for (int x = 0; x < width; x++) {
          grayLine[x] = expandSampleToByte(readPackedSample(pPixels, x, bitsPerSample), bitsPerSample);
        }
      }
      break;

    case PNG_PIXEL_TRUECOLOR:
      for (int x = 0; x < width; x++) {
        const uint8_t* p = &pPixels[x * 3];
        grayLine[x] = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
      }
      break;

    case PNG_PIXEL_INDEXED:
      if (palette) {
        if (hasAlpha) {
          for (int x = 0; x < width; x++) {
            uint8_t idx = readPackedSample(pPixels, x, bitsPerSample);
            uint8_t* p = &palette[idx * 3];
            uint8_t gray = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
            uint8_t alpha = palette[768 + idx];
            grayLine[x] = (uint8_t)((gray * alpha + 255 * (255 - alpha)) / 255);
          }
        } else {
          for (int x = 0; x < width; x++) {
            uint8_t idx = readPackedSample(pPixels, x, bitsPerSample);
            uint8_t* p = &palette[idx * 3];
            grayLine[x] = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
          }
        }
      } else {
        for (int x = 0; x < width; x++) {
          grayLine[x] = expandSampleToByte(readPackedSample(pPixels, x, bitsPerSample), bitsPerSample);
        }
      }
      break;

    case PNG_PIXEL_GRAY_ALPHA:
      for (int x = 0; x < width; x++) {
        uint8_t gray = pPixels[x * 2];
        uint8_t alpha = pPixels[x * 2 + 1];
        grayLine[x] = (uint8_t)((gray * alpha + 255 * (255 - alpha)) / 255);
      }
      break;

    case PNG_PIXEL_TRUECOLOR_ALPHA:
      for (int x = 0; x < width; x++) {
        const uint8_t* p = &pPixels[x * 4];
        uint8_t gray = (uint8_t)((p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8);
        uint8_t alpha = p[3];
        grayLine[x] = (uint8_t)((gray * alpha + 255 * (255 - alpha)) / 255);
      }
      break;

    default:
      memset(grayLine, 128, width);
      break;
  }
}

int pngDrawCallback(PNGDRAW* pDraw) {
  PngContext* ctx = reinterpret_cast<PngContext*>(pDraw->pUser);
  if (!ctx || !ctx->config || !ctx->renderer || !ctx->grayLineBuffer) return 0;

  // Polled once per scanline; returning 0 makes PNGdec stop with PNG_QUIT_EARLY.
  if (ctx->config->shouldCancel && ctx->config->shouldCancel(ctx->config->cancelCtx)) {
    ctx->cancelled = true;
    return 0;
  }

  ImageToFramebufferDecoder::yieldDuringDecode(ctx->lastYieldMs);

  int srcY = pDraw->y;
  int srcWidth = ctx->srcWidth;

  // Map source rows with the exact output-height ratio. During downscaling,
  // multiple source rows can select the same output row; during upscaling, one
  // source row must be repeated across every output row in its range. Emitting
  // only the first row of an upscale leaves zero-filled (black) gaps in the
  // streamed pixel cache.
  int firstDstY = (srcY * ctx->dstHeight) / ctx->srcHeight;
  int endDstY = firstDstY + 1;
  if (ctx->dstHeight > ctx->srcHeight) {
    endDstY = ((srcY + 1) * ctx->dstHeight) / ctx->srcHeight;
  }

  if (firstDstY <= ctx->lastDstY) firstDstY = ctx->lastDstY + 1;
  if (firstDstY >= endDstY || firstDstY >= ctx->dstHeight) return 1;
  if (endDstY > ctx->dstHeight) endDstY = ctx->dstHeight;

  // Convert entire source line to grayscale (improves cache locality)
  convertLineToGray(pDraw->pPixels, ctx->grayLineBuffer, srcWidth, pDraw->iPixelType, pDraw->iBpp, pDraw->pPalette,
                    pDraw->iHasAlpha);

  // Render scaled rows using Bresenham-style integer stepping (no floating-point division)
  int dstWidth = ctx->dstWidth;
  int outXBase = ctx->config->x;
  int screenWidth = ctx->screenWidth;
  bool useDithering = ctx->config->useDithering;
  bool oneBit = ctx->config->oneBitDither;
  bool blueNoise = ctx->config->ditherBlueNoise;
  X4Tone tone = ctx->tone;
  bool caching = ctx->caching;
  // Cache-only decodes never touch the framebuffer: pw stays uninitialised and every use is guarded.
  const bool cacheOnly = ctx->cacheOnly;
  const bool whiten = ctx->config->whitenPaper;

  // Pre-compute orientation and render-mode state once per callback.
  DirectPixelWriter pw{};
  if (!cacheOnly) pw.init(*ctx->renderer);

  DirectCacheWriter cw;
  if (caching) {
    if (ctx->stream) {
      cw.initStreaming(ctx->stream);
    } else {
      cw.init(ctx->cache.buffer, ctx->cache.bytesPerRow, ctx->cache.originX);
    }
  }

  // One source scanline can map to several output rows when upscaling; replicate
  // it across [firstDstY, endDstY) so neither the framebuffer nor the pixel cache
  // is left with zero-filled (black) gaps between rows.
  for (int dstY = firstDstY; dstY < endDstY; dstY++) {
    ctx->lastDstY = dstY;
    int outY = ctx->config->y + dstY;
    if (outY >= ctx->screenHeight) continue;

    if (!cacheOnly) pw.beginRow(outY);
    if (caching) cw.beginRow(outY, ctx->config->y);
    uint8_t* const levels = ctx->levels.beginRow(pw, outXBase, std::min(dstWidth, screenWidth - outXBase), outY);

    int srcX = 0;
    int error = 0;

    for (int dstX = 0; dstX < dstWidth; dstX++) {
      int outX = outXBase + dstX;
      if (outX < screenWidth) {
        uint8_t gray = ctx->grayLineBuffer[srcX];
        if (whiten) gray = whitenPaper(gray);

        uint8_t ditheredGray = ditherPixel(gray, outX, outY, useDithering, oneBit, blueNoise, tone);
        if (levels)
          levels[outX - outXBase] = ditheredGray;
        else if (!cacheOnly)
          pw.writePixel(outX, ditheredGray);
        if (caching) cw.writePixel(outX, ditheredGray);
      }

      // Bresenham-style stepping: advance srcX based on ratio srcWidth/dstWidth
      error += srcWidth;
      while (error >= dstWidth) {
        error -= dstWidth;
        srcX++;
      }
    }
  }
  // Rows are final once written: later source rows only map to later output rows.
  if (caching) cw.flushBelow(endDstY);

  return 1;
}

// Accumulator + scratch for the measure pass. `gray` is a srcWidth-byte scratch
// buffer reused across rows so convertLineToGray can handle every PNG pixel type.
// Counts dark, bright, and mid-grey sampled pixels (see OrderedDither.h).
struct PngLumProbe {
  uint32_t dark{0};
  uint32_t bright{0};
  uint32_t mid{0};  // pixels in [X4_TEXT_PIXEL_CUTOFF, X4_BRIGHT_PIXEL_CUTOFF)
  uint32_t count{0};
  int srcWidth{0};
  uint8_t* gray{nullptr};
};

// Measure-pass draw callback: counts dark, bright, and mid-grey pixels over a
// sampled subset of rows/columns (PNGdec has no cheap downscale, so we sample
// to keep it light). pUser is a PngLumProbe*.
int pngMeasureCallback(PNGDRAW* pDraw) {
  auto* probe = reinterpret_cast<PngLumProbe*>(pDraw->pUser);
  if (!probe || !probe->gray) return 0;
  if (pDraw->y & 3) return 1;  // sample every 4th source row
  convertLineToGray(pDraw->pPixels, probe->gray, probe->srcWidth, pDraw->iPixelType, pDraw->iBpp, pDraw->pPalette,
                    pDraw->iHasAlpha);
  for (int x = 0; x < probe->srcWidth; x += 2) {  // sample every other column
    if (probe->gray[x] <= X4_DARK_PIXEL_CUTOFF) probe->dark++;
    if (probe->gray[x] >= X4_BRIGHT_PIXEL_CUTOFF) probe->bright++;
    if (probe->gray[x] >= X4_TEXT_PIXEL_CUTOFF && probe->gray[x] < X4_BRIGHT_PIXEL_CUTOFF) probe->mid++;
    probe->count++;
  }
  return 1;
}

// Sampled luminance probe: decodes the PNG once and classifies the image into
// one of four tonal classes (see jpegImageIsDark for the full classification
// rationale). Returns the X4 tone curve to apply; returns X4Tone::Brighten on
// any probe failure so a decode error never regresses a dark image.
X4Tone pngImageIsDark(const std::string& imagePath) {
  if (ESP.getFreeHeap() < MIN_FREE_HEAP_FOR_PNG) return X4Tone::Brighten;

  std::unique_ptr<PNG> png(new (std::nothrow) PNG());
  if (!png) return X4Tone::Brighten;

  int rc = png->open(imagePath.c_str(), pngOpenWithHandle, pngCloseWithHandle, pngReadWithHandle, pngSeekWithHandle,
                     pngMeasureCallback);
  const ScopedCleanup cleanup{[&png]() { png->close(); }};
  if (rc != PNG_SUCCESS) return X4Tone::Brighten;
  PngZlibWindow window;
  if (!window.get()) return X4Tone::Brighten;
  png->setZlibWindow(window.get());

  const int srcWidth = png->getWidth();
  if (srcWidth <= 0) return X4Tone::Brighten;
  if (requiredPngInternalBufferBytes(srcWidth, png->getPixelType(), png->getBpp()) > PNG_MAX_BUFFERED_PIXELS)
    return X4Tone::Brighten;

  PngLumProbe probe;
  probe.srcWidth = srcWidth;
  auto grayBuf = makeUniqueNoThrow<uint8_t[]>(srcWidth);
  if (!grayBuf) return X4Tone::Brighten;
  probe.gray = grayBuf.get();

  if (png->decode(&probe, 0) != PNG_SUCCESS || probe.count == 0) return X4Tone::Brighten;

  const uint32_t darkPct = probe.dark * 100u / probe.count;
  const uint32_t brightPct = probe.bright * 100u / probe.count;
  const uint32_t midPct = probe.mid * 100u / probe.count;

  const X4Tone tone = classifyImageTone(darkPct, brightPct, midPct);
  const char* label = (tone == X4Tone::DarkText)                                  ? "grey-on-dark/darktext"
                      : (tone == X4Tone::None && darkPct >= X4_DARK_FRACTION_PCT) ? "white-on-dark/skip"
                      : (tone == X4Tone::Brighten)                                ? "dark/brighten"
                                                                                  : "light/skip";
  LOG_DBG("PNG", "Dark %u%% Bright %u%% Mid %u%% (%s)", darkPct, brightPct, midPct, label);
  return tone;
}

}  // namespace

X4Tone PngToFramebufferConverter::probeTone(const std::string& imagePath) { return pngImageIsDark(imagePath); }

bool PngToFramebufferConverter::getDimensionsStatic(const std::string& imagePath, ImageDimensions& out) {
  // The default heap: with PSRAM, malloc places the decoder there.
  const size_t freeHeap = HalMemory::getDefaultHeap().freeBytes;
  if (freeHeap < MIN_FREE_HEAP_FOR_PNG) {
    LOG_ERR("PNG", "Not enough heap for PNG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_PNG);
    logHeapFailureToSd("dims heap-guard fail");
    return false;
  }

  std::unique_ptr<PNG> png(new (std::nothrow) PNG());
  if (!png) {
    LOG_ERR("PNG", "Failed to allocate PNG decoder for dimensions");
    logHeapFailureToSd("dims decoder OOM");
    return false;
  }

  int rc = png->open(imagePath.c_str(), pngOpenWithHandle, pngCloseWithHandle, pngReadWithHandle, pngSeekWithHandle,
                     nullptr);
  const ScopedCleanup cleanup{[&png]() { png->close(); }};

  if (rc != 0) {
    LOG_ERR("PNG", "Failed to open PNG for dimensions: %d", rc);
    return false;
  }

  return validateAndStoreDimensions(png->getWidth(), png->getHeight(), out, "PNG");
}

bool PngToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                    const RenderConfig& config) {
  LOG_DBG("PNG", "Decoding PNG: %s", imagePath.c_str());

  // The default heap: with PSRAM, malloc places the decoder there.
  const size_t freeHeap = HalMemory::getDefaultHeap().freeBytes;
  if (freeHeap < MIN_FREE_HEAP_FOR_PNG) {
    LOG_ERR("PNG", "Not enough heap for PNG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_PNG);
    logHeapFailureToSd("decode heap-guard fail");
    return false;
  }

  // Only the 4-level X4 path applies a tone curve. For that path, probe luminance
  // to classify the image and select the right curve. Done before allocating the
  // real decoder so only one PNG decoder is ever live at a time. The
  // 1-bit (X3) and no-dither paths don't use the curve, so skip the probe entirely.
  const X4Tone tone = (!config.oneBitDither && config.useDithering) ? pngImageIsDark(imagePath) : X4Tone::None;

  // Heap-allocate PNG decoder - freed at end of function
  std::unique_ptr<PNG> png(new (std::nothrow) PNG());
  if (!png) {
    LOG_ERR("PNG", "Failed to allocate PNG decoder");
    logHeapFailureToSd("decode decoder OOM");
    return false;
  }

  PngContext ctx;
  ctx.renderer = &renderer;
  ctx.config = &config;
  ctx.cacheOnly = config.cacheOnly;
  if (ctx.cacheOnly) {
    // The cache is the only output, and renderer state must not be read: screen bounds are set to
    // exact no-clip values once the destination size is known.
    if (config.cachePath.empty()) {
      LOG_ERR("PNG", "cacheOnly decode without cachePath: %s", imagePath.c_str());
      return false;
    }
  } else {
    ctx.screenWidth = renderer.getScreenWidth();
    ctx.screenHeight = renderer.getScreenHeight();
  }
  ctx.tone = tone;

  int rc = png->open(imagePath.c_str(), pngOpenWithHandle, pngCloseWithHandle, pngReadWithHandle, pngSeekWithHandle,
                     pngDrawCallback);
  const ScopedCleanup cleanup{[&png]() { png->close(); }};
  if (rc != PNG_SUCCESS) {
    LOG_ERR("PNG", "Failed to open PNG: %d", rc);
    SdDebugLog::log("PNG", "decode open fail rc=%d %s", rc, imagePath.c_str());
    return false;
  }
  // Acquired before the cache band below, which may otherwise borrow the same window.
  PngZlibWindow window;
  if (!window.get()) {
    LOG_ERR("PNG", "Failed to allocate zlib window");
    logHeapFailureToSd("decode zlib window OOM");
    return false;
  }
  png->setZlibWindow(window.get());

  ImageDimensions sourceDimensions;
  if (!validateAndStoreDimensions(png->getWidth(), png->getHeight(), sourceDimensions, "PNG")) {
    SdDebugLog::log("PNG", "bad dims %dx%d %s", png->getWidth(), png->getHeight(), imagePath.c_str());
    return false;
  }

  // Calculate output dimensions
  ctx.srcWidth = sourceDimensions.width;
  ctx.srcHeight = sourceDimensions.height;

  if (config.useExactDimensions && config.maxWidth > 0 && config.maxHeight > 0) {
    // Use exact dimensions as specified (avoids rounding mismatches with pre-calculated sizes)
    ctx.dstWidth = config.maxWidth;
    ctx.dstHeight = config.maxHeight;
    ctx.scale = (float)ctx.dstWidth / ctx.srcWidth;
  } else {
    // Calculate scale factor to fit within maxWidth/maxHeight
    float scaleX = (float)config.maxWidth / ctx.srcWidth;
    float scaleY = (float)config.maxHeight / ctx.srcHeight;
    ctx.scale = (scaleX < scaleY) ? scaleX : scaleY;
    if (ctx.scale > 1.0f) ctx.scale = 1.0f;  // Don't upscale

    ctx.dstWidth = (int)(ctx.srcWidth * ctx.scale);
    ctx.dstHeight = (int)(ctx.srcHeight * ctx.scale);
  }
  ctx.lastDstY = -1;  // Reset row tracking
  if (ctx.cacheOnly) {
    ctx.screenWidth = config.x + ctx.dstWidth;
    ctx.screenHeight = config.y + ctx.dstHeight;
  }

  const int pixelType = png->getPixelType();
  const int bitsPerSample = png->getBpp();
  LOG_DBG("PNG", "PNG %dx%d -> %dx%d (scale %.2f), type: %d, bpp: %d", ctx.srcWidth, ctx.srcHeight, ctx.dstWidth,
          ctx.dstHeight, ctx.scale, pixelType, bitsPerSample);

  const int requiredInternal = requiredPngInternalBufferBytes(ctx.srcWidth, pixelType, bitsPerSample);
  if (requiredInternal > PNG_MAX_BUFFERED_PIXELS) {
    LOG_ERR(
        "PNG",
        "PNG row buffer too small: need %d bytes for width=%d type=%d bpp=%d, configured PNG_MAX_BUFFERED_PIXELS=%d",
        requiredInternal, ctx.srcWidth, pixelType, bitsPerSample, PNG_MAX_BUFFERED_PIXELS);
    LOG_ERR("PNG", "Aborting decode to avoid PNGdec internal buffer overflow");
    SdDebugLog::log("PNG", "row buf overflow need=%d width=%d type=%d max=%d %s", requiredInternal, ctx.srcWidth,
                    pixelType, PNG_MAX_BUFFERED_PIXELS, imagePath.c_str());
    return false;
  }

  if (!isSupportedBitDepth(pixelType, bitsPerSample)) {
    warnUnsupportedFeature(
        "bit depth (" + std::to_string(bitsPerSample) + "bpp) for pixel type " + std::to_string(pixelType), imagePath);
    return false;
  }

  // The converter expands each source row to 8-bit grayscale before dithering,
  // so this scratch buffer is sized by source pixels even when PNGdec reads a
  // packed 1/2/4-bit row internally.
  constexpr size_t MAX_GRAY_LINE_BUFFER_BYTES = PNG_MAX_BUFFERED_PIXELS / 2;
  const size_t grayBufSize = static_cast<size_t>(ctx.srcWidth);
  if (grayBufSize > MAX_GRAY_LINE_BUFFER_BYTES) {
    LOG_ERR("PNG", "Expanded gray row too wide: need %u bytes for width=%d, max=%u", static_cast<unsigned>(grayBufSize),
            ctx.srcWidth, static_cast<unsigned>(MAX_GRAY_LINE_BUFFER_BYTES));
    return false;
  }

  auto grayLineBuffer = makeUniqueNoThrow<uint8_t[]>(grayBufSize);
  if (!grayLineBuffer) {
    LOG_ERR("PNG", "Failed to allocate gray line buffer");
    logHeapFailureToSd("gray line buffer OOM");
    return false;
  }
  ctx.grayLineBuffer = grayLineBuffer.get();

  // Cache the dithered output so later renders of this image skip the decoder. Small
  // images use one RAM buffer written at the end; larger ones stream rows to SD as they
  // are decoded (PNGdec rejects interlaced files, so rows always arrive top to bottom).
  // The band holds the output rows of one source row, which upscaling can repeat.
  static constexpr size_t PNG_MAX_FULL_BUFFER_BYTES = 16 * 1024;
  StreamingPixelCache streamCache;
  ctx.caching = !config.cachePath.empty();
  if (ctx.caching) {
    const size_t cacheSize = (size_t)((ctx.dstWidth + 3) / 4) * ctx.dstHeight;
    const int bandRows = 2 + (ctx.dstHeight + ctx.srcHeight - 1) / ctx.srcHeight;
    // A cache-only decode always streams: it runs beside the page render.
    if (!ctx.cacheOnly && cacheSize <= PNG_MAX_FULL_BUFFER_BYTES &&
        ctx.cache.allocate(ctx.dstWidth, ctx.dstHeight, config.x, config.y)) {
      // full-buffer path
    } else if (streamCache.begin(config.cachePath, ctx.dstWidth, ctx.dstHeight, config.x, bandRows)) {
      ctx.stream = &streamCache;
    } else {
      LOG_ERR("PNG", "Cache init failed, continuing without caching");
      ctx.caching = false;
    }
  }
  if (ctx.cacheOnly && !ctx.caching) {
    LOG_ERR("PNG", "cacheOnly: cache stream failed to start, skipping decode");
    return false;
  }

  unsigned long decodeStart = millis();
  ctx.lastYieldMs = decodeStart;
  // After the cache: that allocation comes first, and this one can fail safely.
  if (!ctx.cacheOnly) ctx.levels.allocate(std::min(ctx.dstWidth, ctx.screenWidth - config.x), "PNG");
  rc = png->decode(&ctx, 0);
  ctx.levels.flush();  // rows still pending when the decode ended, also on failure
  unsigned long decodeTime = millis() - decodeStart;

  ctx.grayLineBuffer = nullptr;

  if (rc != PNG_SUCCESS || ctx.cancelled) {
    if (ctx.cancelled) {
      LOG_DBG("PNG", "Decode cancelled: %s", imagePath.c_str());
      if (ctx.stream) {
        streamCache.finish();
        Storage.remove(config.cachePath.c_str());
      }
      return false;
    }
    LOG_ERR("PNG", "Decode failed: %d", rc);
    SdDebugLog::log("PNG", "decode fail rc=%d %dx%d->%dx%d %s", rc, ctx.srcWidth, ctx.srcHeight, ctx.dstWidth,
                    ctx.dstHeight, imagePath.c_str());
    if (ctx.stream) {
      streamCache.finish();                      // close the file before removing it
      Storage.remove(config.cachePath.c_str());  // drop the partial cache
    }
    return false;
  }

  LOG_DBG("PNG", "PNG decoding complete - render time: %lu ms", decodeTime);

  if (ctx.caching) {
    if (ctx.stream) {
      if (!streamCache.finish()) {
        LOG_ERR("PNG", "Streaming cache incomplete; removing partial file");
        SdDebugLog::log("PNG", "stream cache incomplete %s", config.cachePath.c_str());
        Storage.remove(config.cachePath.c_str());
      }
    } else {
      ctx.cache.writeToFile(config.cachePath);
    }
  }

  return true;
}

bool PngToFramebufferConverter::supportsFormat(const std::string& extension) {
  return FsHelpers::hasPngExtension(extension);
}
