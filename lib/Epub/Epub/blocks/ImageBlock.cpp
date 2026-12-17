#include "ImageBlock.h"

#include <BitmapHelpers.h>
#include <GfxRenderer.h>
#include <ImageOpsConfig.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <Serialization.h>
#include <esp_heap_caps.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>

#include "Epub/converters/DirectPixelWriter.h"
#include "Epub/converters/ImageDecoderFactory.h"
#if CROSSPOINT_ACCELERATED_IMAGES
#include <ImagePackedBand.h>

#include "Epub/converters/PortraitImageWriter.h"
#endif

// Cache file format:
// - uint16_t width
// - uint16_t height
// - uint8_t pixels[...] - 2 bits per pixel, packed (4 pixels per byte), row-major order

ImageBlock::ImageBlock(const std::string& imagePath, const std::string& srcPath, int16_t width, int16_t height)
    : imagePath(imagePath), srcPath(srcPath), width(width), height(height) {}

void* ImageBlock::extractCtx = nullptr;
ImageBlock::ExtractFn ImageBlock::extractFn = nullptr;

void ImageBlock::setExtractor(void* ctx, ExtractFn fn) {
  extractCtx = ctx;
  extractFn = fn;
}

bool ImageBlock::imageExists() const { return Storage.exists(imagePath.c_str()); }

namespace {

std::string cachePathFromStem(std::string path, bool oneBit, bool blueNoise, const char* tag, int toneGammaX100);

std::string getCachePath(const std::string& imagePath, bool oneBit, bool blueNoise, const char* tag,
                         const int toneGammaX100) {
  // Replace extension with the pixel-cache suffix. Different render paths
  // produce different pixel data for the same image, so each uses a distinct
  // suffix to avoid reading another's cache. The number is bumped whenever the
  // dither/tone math changes so stale caches regenerate:
  //   .px13n = X4 4-level, blue-noise field  (bumped: grey-text-on-dark DarkText
  //   .px13b = X4 4-level, 8x8 Bayer field    tone curve + grey-text detection)
  //   .px7n  = X3 / X4-AA-off 1-bit, blue-noise halftone (JPEG box-average)
  //   .px7b  = X3 / X4-AA-off 1-bit, Bayer halftone
  // Switching the Display > Image Dither setting therefore swaps cache files
  // rather than serving stale pixels. (Orphaned older caches stay on the card;
  // clear .crosspoint/ to reclaim that space.)
  // A tagged block (the image viewer) draws the same source at another size, so it keeps its own
  // cache rather than evicting the page's.
  size_t dotPos = imagePath.rfind('.');
  std::string path = dotPos != std::string::npos ? imagePath.substr(0, dotPos) : imagePath;
  return cachePathFromStem(std::move(path), oneBit, blueNoise, tag, toneGammaX100);
}

std::string cachePathFromStem(std::string path, const bool oneBit, const bool blueNoise, const char* tag,
                              const int toneGammaX100) {
  const char* suffix = oneBit ? (blueNoise ? ".px7n" : ".px7b") : (blueNoise ? ".px13n" : ".px13b");
  if (tag) {
    path += '.';
    path += tag;
  }
  // Image Tone changes the pixels, so each tone keeps its own cache.
  if (toneGammaX100 != 100) {
    path += ".t";
    path += std::to_string(toneGammaX100);
  }
  return path + suffix;
}

bool readValidCacheHeader(HalFile& cacheFile, const int expectedWidth, const int expectedHeight, uint16_t& cachedWidth,
                          uint16_t& cachedHeight) {
  if (cacheFile.read(&cachedWidth, 2) != 2 || cacheFile.read(&cachedHeight, 2) != 2) {
    return false;
  }

  const int widthDiff = abs(cachedWidth - expectedWidth);
  const int heightDiff = abs(cachedHeight - expectedHeight);
  if (widthDiff > 1 || heightDiff > 1) {
    return false;
  }

  const size_t bytesPerRow = (cachedWidth + 3) / 4;
  const size_t expectedSize = 4 + bytesPerRow * cachedHeight;
  return cacheFile.size() >= expectedSize;
}

// Pages are deserialized afresh on each visit. Keep a bounded, allocation-free
// record so an image that failed renders its placeholder directly for the rest
// of the reader session instead of paying another placeholder refresh and
// decode. The reader clears this on entry so transient memory/storage failures
// are retried.
constexpr size_t MAX_SESSION_IMAGE_FAILURES = 16;
uint64_t failedImageHashes[MAX_SESSION_IMAGE_FAILURES];
size_t failedImageCount = 0;

uint64_t imagePathHash(const std::string& path) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

bool imageFailedThisSession(const std::string& path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < failedImageCount; i++) {
    if (failedImageHashes[i] == hash) return true;
  }
  return false;
}

void rememberImageFailure(const std::string& path) {
  if (failedImageCount == MAX_SESSION_IMAGE_FAILURES || imageFailedThisSession(path)) return;
  failedImageHashes[failedImageCount++] = imagePathHash(path);
}

// An extraction or decode that failed for lack of heap (usually a chapter build holding it) is
// not remembered on its first failure: the reader frees memory and redraws. The second failure
// of the same image is. The flag is written by the render task and read by the reader's loop.
constexpr size_t MAX_HEAP_RETRIES = 8;
uint64_t retriedImageHashes[MAX_HEAP_RETRIES];
size_t retriedImageCount = 0;
std::atomic<bool> heapRetryPending{false};
// Below this largest block a failed decode is put down to the heap rather than the image.
constexpr size_t HEAP_RETRY_MAX_LARGEST = 32 * 1024;

// True when `path` gets its one retry now; false when it already had it (or no slot is left).
bool deferForHeapRetry(const std::string& path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < retriedImageCount; i++) {
    if (retriedImageHashes[i] == hash) return false;
  }
  if (retriedImageCount == MAX_HEAP_RETRIES) return false;
  retriedImageHashes[retriedImageCount++] = hash;
  heapRetryPending.store(true, std::memory_order_release);
  return true;
}

// --- Per-page-render RAM slot for the pixel cache ----------------------------
// The tiled grayscale flow re-renders an image page once for the BW
// double-refresh and again for every band of both gray planes, and each pass
// re-read the whole .pxc off SD (~100 ms for a full-page image, ~13 passes).
// Column clipping cannot reduce the SD traffic: the row stride (~100 B) is
// smaller than an SD sector, so every sector is touched regardless of the band
// window. Instead the first pass loads the payload into RAM and later passes
// render from it. Chunked allocation because a single full-image block (up to
// 96 KB) rarely fits the fragmented mid-render heap; each chunk is heap-gated
// and any failure falls back to the streaming path unchanged. The reader
// releases the slot when the page render completes, so nothing stays resident
// across page turns.
constexpr size_t PXC_CHUNK_SHIFT = 14;  // 16 KB chunks
constexpr size_t PXC_CHUNK_SIZE = 1u << PXC_CHUNK_SHIFT;
constexpr size_t PXC_MAX_CHUNKS = 6;  // 96 KB: a full-screen 2bpp image
constexpr size_t PXC_HEAP_RESERVE = 24 * 1024;
constexpr size_t PXC_MAX_ALLOC_RESERVE = 8 * 1024;
// Rows can straddle a chunk boundary; they are reassembled into a stack
// buffer. (screenWidth + 3) / 4 caps at 200 B for an 800px panel.
constexpr int PXC_MAX_BYTES_PER_ROW = 208;

std::unique_ptr<uint8_t[]> pxcChunks[PXC_MAX_CHUNKS];
uint64_t pxcSlotHash = 0;
uint16_t pxcSlotWidth = 0;
uint16_t pxcSlotHeight = 0;

void releasePxcSlot() {
  for (auto& chunk : pxcChunks) chunk.reset();
  pxcSlotHash = 0;
  pxcSlotWidth = 0;
  pxcSlotHeight = 0;
}

const uint8_t* pxcRowPtr(size_t rowStart, int bytesPerRow, uint8_t* tempRow) {
  const size_t chunk = rowStart >> PXC_CHUNK_SHIFT;
  const size_t offset = rowStart & (PXC_CHUNK_SIZE - 1);
  if (offset + bytesPerRow <= PXC_CHUNK_SIZE) {
    return pxcChunks[chunk].get() + offset;
  }
  const size_t firstPart = PXC_CHUNK_SIZE - offset;
  memcpy(tempRow, pxcChunks[chunk].get() + offset, firstPart);
  memcpy(tempRow + firstPart, pxcChunks[chunk + 1].get(), bytesPerRow - firstPart);
  return tempRow;
}

// cacheFile is positioned just past the header. True when the slot holds the
// full pixel payload for this cache path afterward.
bool loadPxcSlot(uint64_t cacheHash, HalFile& cacheFile, uint16_t cachedWidth, uint16_t cachedHeight, int bytesPerRow) {
  releasePxcSlot();
  if (bytesPerRow > PXC_MAX_BYTES_PER_ROW) {
    return false;
  }
  size_t remaining = (size_t)bytesPerRow * cachedHeight;
  const size_t chunkCount = (remaining + PXC_CHUNK_SIZE - 1) >> PXC_CHUNK_SHIFT;
  if (chunkCount == 0 || chunkCount > PXC_MAX_CHUNKS) {
    return false;
  }
  for (size_t i = 0; i < chunkCount; i++) {
    const size_t want = remaining < PXC_CHUNK_SIZE ? remaining : PXC_CHUNK_SIZE;
    if (ESP.getFreeHeap() < remaining + PXC_HEAP_RESERVE || ESP.getMaxAllocHeap() < want + PXC_MAX_ALLOC_RESERVE) {
      releasePxcSlot();
      return false;
    }
    pxcChunks[i] = makeUniqueNoThrow<uint8_t[]>(want);
    if (!pxcChunks[i] || cacheFile.read(pxcChunks[i].get(), want) != static_cast<int>(want)) {
      releasePxcSlot();
      return false;
    }
    remaining -= want;
  }
  pxcSlotHash = cacheHash;
  pxcSlotWidth = cachedWidth;
  pxcSlotHeight = cachedHeight;
  return true;
}

#if CROSSPOINT_ACCELERATED_IMAGES
// Cached rows are final 2bpp levels: in portrait, the rows that share one framebuffer byte
// are written together. The image must lie fully on screen (the cached size can differ from
// the laid-out size by a pixel).
bool canReplayPackedRows(const GfxRenderer& renderer, const DirectPixelWriter& pixels, int x, int y, int width,
                         int height) {
  const bool planeMode = pixels.mode == GfxRenderer::BW || pixels.mode == GfxRenderer::GRAYSCALE_LSB ||
                         pixels.mode == GfxRenderer::GRAYSCALE_MSB;
  return planeMode && pixels.fb && pixels.phyXStepX == 0 && (pixels.phyYStepX == 1 || pixels.phyYStepX == -1) &&
         (pixels.phyXStepY == 1 || pixels.phyXStepY == -1) && x >= 0 && y >= 0 && width > 0 && height > 0 &&
         x + width <= renderer.getScreenWidth() && y + height <= renderer.getScreenHeight();
}

// rows holds stable row pointers in physical bit-lane order.
void replayPackedRows(DirectPixelWriter& pixels, const imagePacked::BandRows& rows, int width, int x, int y) {
  pixels.beginRow(y);
  int start, end;
  pixels.bandColRange(x, width, start, end);
  if (start >= end) return;
  const int byte = pixels.rowPhyXBase / 8;
  const int localY = pixels.phyYBase + (x + start) * pixels.phyYStepX - pixels.originY;
  imagePacked::drawBand(
      rows, {width, start, end},
      {pixels.fb + localY * pixels.displayWidthBytes + byte, pixels.displayWidthBytes * pixels.phyYStepX,
       portraitImage::planeFor(pixels.mode), pixels.absolute},
      imagePacked::WhitePixels::Draw);
}

int replayLane(const DirectPixelWriter& pixels, int y) { return (pixels.phyXBase + y * pixels.phyXStepY) & 7; }

int replayStablePxcRows(DirectPixelWriter& pixels, int row, int bytesPerRow, int x, int y) {
  int count = portraitImage::batchRows(pixels, y + row, pxcSlotHeight - row);
  imagePacked::BandRows rows{};
  for (int r = 0; r < count; ++r) {
    const size_t start = static_cast<size_t>(row + r) * bytesPerRow;
    const size_t offset = start & (PXC_CHUNK_SIZE - 1);
    // A row split across chunks needs the scalar path's scratch; stop the batch before it.
    if (offset + bytesPerRow > PXC_CHUNK_SIZE) {
      count = r;
      break;
    }
    rows[replayLane(pixels, y + row + r)] = pxcChunks[start >> PXC_CHUNK_SHIFT].get() + offset;
  }
  if (count != 0) replayPackedRows(pixels, rows, pxcSlotWidth, x, y + row);
  return count;
}

void replayStreamedRows(DirectPixelWriter& pixels, const uint8_t* input, int bytesPerRow, int count, int width, int x,
                        int y) {
  imagePacked::BandRows rows{};
  for (int r = 0; r < count; ++r) rows[replayLane(pixels, y + r)] = input + static_cast<size_t>(r) * bytesPerRow;
  replayPackedRows(pixels, rows, width, x, y);
}
#endif

void renderRowsFromPxcSlot(GfxRenderer& renderer, int x, int y) {
  const int bytesPerRow = (pxcSlotWidth + 3) / 4;
  uint8_t tempRow[PXC_MAX_BYTES_PER_ROW];

  DirectPixelWriter pw;
  pw.init(renderer);
#if CROSSPOINT_ACCELERATED_IMAGES
  const bool packed = canReplayPackedRows(renderer, pw, x, y, pxcSlotWidth, pxcSlotHeight);
#endif

  for (int row = 0; row < pxcSlotHeight; row++) {
#if CROSSPOINT_ACCELERATED_IMAGES
    if (packed) {
      const int count = replayStablePxcRows(pw, row, bytesPerRow, x, y);
      if (count != 0) {
        row += count - 1;
        continue;
      }
    }
#endif
    const uint8_t* rowBuffer = pxcRowPtr((size_t)row * bytesPerRow, bytesPerRow, tempRow);
    pw.beginRow(y + row);
    // writePixel clips off-band pixels on grayscale strip passes (see beginRow /
    // clipRows), so a full-width walk is correct on every pass.
    for (int col = 0; col < pxcSlotWidth; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      const uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;
      pw.writePixel(x + col, pixelValue);
    }
  }
}

bool renderFromCache(GfxRenderer& renderer, const std::string& cachePath, int x, int y, int expectedWidth,
                     int expectedHeight) {
  // A later pass of the same page render: the payload is already in RAM, skip
  // the file entirely.
  const uint64_t cacheHash = imagePathHash(cachePath);
  if (pxcSlotHash == cacheHash && pxcSlotWidth != 0) {
    renderRowsFromPxcSlot(renderer, x, y);
    return true;
  }

  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  if (!readValidCacheHeader(cacheFile, expectedWidth, expectedHeight, cachedWidth, cachedHeight)) {
    LOG_ERR("IMG", "Invalid image cache: %s", cachePath.c_str());
    return false;
  }

  // Use cached dimensions for rendering (they're the actual decoded size)
  expectedWidth = cachedWidth;
  expectedHeight = cachedHeight;

  LOG_DBG("IMG", "Loading from cache: %s (%dx%d)", cachePath.c_str(), cachedWidth, cachedHeight);

  const int bytesPerRow = (cachedWidth + 3) / 4;  // 2 bits per pixel, 4 pixels per byte

  // First pass of a page render: try to pull the payload into the RAM slot so
  // the remaining ~12 passes skip SD entirely. Only an EMPTY slot is claimed:
  // the slot lives until the page render completes, so a populated slot with a
  // different hash means another image on this same page owns it. Evicting it
  // here would make 2+ image pages reload each other from SD on every pass
  // (all the SD traffic of streaming plus the slot alloc churn); instead later
  // images take the streaming path below, unchanged from pre-cache behavior.
  if (pxcSlotHash == 0 && loadPxcSlot(cacheHash, cacheFile, cachedWidth, cachedHeight, bytesPerRow)) {
    renderRowsFromPxcSlot(renderer, x, y);
    LOG_DBG("IMG", "Cache render complete (payload now in RAM)");
    return true;
  }

  // Streaming fallback (slot didn't fit). A failed slot load may have consumed
  // part of the payload; rewind to just past the header.
  cacheFile.seek(4);

  // Read several rows per SD access. A one-row-per-read loop here means
  // cachedHeight (~728) tiny reads through the storage mutex + SdFat; batching
  // rows into a ~4KB buffer cuts that to ~20 reads per pass without holding the
  // whole image.
  int rowsPerRead = 4096 / bytesPerRow;
  if (rowsPerRead < 1) rowsPerRead = 1;
  if (rowsPerRead > cachedHeight) rowsPerRead = cachedHeight;
  uint8_t* readBuffer = (uint8_t*)malloc((size_t)rowsPerRead * bytesPerRow);
  if (!readBuffer) {
    // Fall back to a single-row buffer under memory pressure.
    rowsPerRead = 1;
    readBuffer = (uint8_t*)malloc(bytesPerRow);
  }
  if (!readBuffer) {
    LOG_ERR("IMG", "Failed to allocate row buffer");
    return false;
  }

  DirectPixelWriter pw;
  pw.init(renderer);
#if CROSSPOINT_ACCELERATED_IMAGES
  const bool packed = canReplayPackedRows(renderer, pw, x, y, cachedWidth, cachedHeight);
#endif

  int rowsInBuffer = 0;
  int bufferRow = 0;
  for (int row = 0; row < cachedHeight; row++) {
    if (bufferRow >= rowsInBuffer) {
      int toRead = (cachedHeight - row < rowsPerRead) ? (cachedHeight - row) : rowsPerRead;
#if CROSSPOINT_ACCELERATED_IMAGES
      if (packed && toRead >= 8 && toRead < cachedHeight - row) {
        // End refills on a physical byte boundary so no byte is written twice.
        const int first = portraitImage::batchRows(pw, y + row, 8);
        toRead = first + ((toRead - first) & ~7);
      }
#endif
      const size_t bytes = (size_t)toRead * bytesPerRow;
      if (cacheFile.read(readBuffer, bytes) != static_cast<int>(bytes)) {
        LOG_ERR("IMG", "Cache read error at row %d", row);
        free(readBuffer);
        return false;
      }
      rowsInBuffer = toRead;
      bufferRow = 0;
    }

    const uint8_t* rowBuffer = readBuffer + (size_t)bufferRow * bytesPerRow;
    bufferRow++;

    const int destY = y + row;
    pw.beginRow(destY);
    // writePixel clips off-band pixels on grayscale strip passes (see beginRow /
    // clipRows), so a full-width walk is correct on every pass.
    for (int col = 0; col < cachedWidth; col++) {
      const int byteIdx = col >> 2;            // col / 4
      const int bitShift = 6 - (col & 3) * 2;  // MSB first within byte
      uint8_t pixelValue = (rowBuffer[byteIdx] >> bitShift) & 0x03;

      pw.writePixel(x + col, pixelValue);
    }
  }

  free(readBuffer);
  LOG_DBG("IMG", "Cache render complete");
  return true;
}

}  // namespace

std::string ImageBlock::cachePathFor(const bool oneBit, const bool blueNoise, const int toneGammaX100) const {
  return cacheStem.empty() ? getCachePath(imagePath, oneBit, blueNoise, cacheTag, toneGammaX100)
                           : cachePathFromStem(cacheStem, oneBit, blueNoise, cacheTag, toneGammaX100);
}

std::string ImageBlock::stemCachePath(const std::string& stem, const bool oneBit, const bool blueNoise,
                                      const int toneGammaX100) {
  return cachePathFromStem(stem, oneBit, blueNoise, nullptr, toneGammaX100);
}

bool ImageBlock::hasValidCache(const GfxRenderer& renderer) const {
  const auto cachePath =
      cachePathFor(renderer.oneBitImages(), renderer.imageDitherBlueNoise(), renderer.imageToneGamma());
  HalFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  return readValidCacheHeader(cacheFile, width, height, cachedWidth, cachedHeight);
}

bool ImageBlock::needsDecode(const GfxRenderer& renderer) const {
  return !imageFailedThisSession(imagePath) && !hasValidCache(renderer);
}

void ImageBlock::clearSessionRenderFailures() {
  failedImageCount = 0;
  retriedImageCount = 0;
}

uint16_t ImageBlock::chapterImageIndex() const {
  const size_t slash = imagePath.rfind('/');
  const size_t underscore = imagePath.rfind('_');
  if (underscore == std::string::npos || (slash != std::string::npos && underscore < slash)) return UINT16_MAX;
  uint32_t n = 0;
  size_t i = underscore + 1;
  for (; i < imagePath.size() && imagePath[i] >= '0' && imagePath[i] <= '9'; i++) {
    n = n * 10 + static_cast<uint32_t>(imagePath[i] - '0');
    if (n >= UINT16_MAX) return UINT16_MAX;
  }
  if (i == underscore + 1) return UINT16_MAX;
  return static_cast<uint16_t>(n);
}

bool ImageBlock::takeHeapRetry() { return heapRetryPending.exchange(false, std::memory_order_acq_rel); }

bool ImageBlock::heapRetryQueued() { return heapRetryPending.load(std::memory_order_acquire); }

void ImageBlock::releaseRenderCache() { releasePxcSlot(); }

bool ImageBlock::readCachedImageSize(const std::string& cachePath, int& width, int& height) {
  HalFile file;
  if (!Storage.openFileForRead("IMG", cachePath, file)) return false;
  uint16_t w = 0, h = 0;
  if (file.read(&w, 2) != 2 || file.read(&h, 2) != 2 || w == 0 || h == 0) return false;
  if (file.size() < 4 + (size_t)((w + 3) / 4) * h) return false;
  width = w;
  height = h;
  return true;
}

bool ImageBlock::drawCachedImage(GfxRenderer& renderer, const std::string& cachePath, const int x, const int y) {
  if (pxcSlotHash == imagePathHash(cachePath) && pxcSlotWidth != 0) {
    renderRowsFromPxcSlot(renderer, x, y);
    return true;
  }
  int w = 0, h = 0;
  if (!readCachedImageSize(cachePath, w, h)) return false;
  return renderFromCache(renderer, cachePath, x, y, w, h);
}

void ImageBlock::renderPlaceholder(GfxRenderer& renderer, const int x, const int y) const {
  renderer.fillRect(x, y, width, height, true);
  if (width > 2 && height > 2) {
    renderer.fillRect(x + 1, y + 1, width - 2, height - 2, false);
  }
}

void ImageBlock::render(GfxRenderer& renderer, const int x, const int y) {
  // The scan/prewarm pass only measures text to warm the font cache — it draws
  // nothing to the framebuffer. Decoding the image here is pure waste, and for a
  // large JPEG it costs seconds. The real BW + grayscale passes draw the image.
  if (renderer.isFontCacheScanning()) {
    return;
  }

  // A prior pass already failed to decode this image (too large / OOM). Don't
  // re-attempt it on every BW + grayscale-strip pass — that re-fails each time,
  // hanging the page for tens of seconds and fragmenting the heap.
  if (decodeFailed) {
    return;
  }

  LOG_DBG("IMG", "Rendering image at %d,%d: %s (%dx%d)", x, y, imagePath.c_str(), width, height);

  // X3 renders images as a 1-bit halftone written during the BW pass. The
  // grayscale (text-AA) passes re-render the page in GRAYSCALE_LSB/MSB modes;
  // a 1-bit image contributes nothing to those planes and the gc bb cell
  // preserves the halftone, so skip the (costly) image redraw entirely there.
  const bool oneBit = renderer.oneBitImages();  // X3 always; X4 when text AA is off
  const bool blueNoise = renderer.imageDitherBlueNoise();
  if (oneBit && renderer.getRenderMode() != GfxRenderer::BW) {
    return;
  }

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();

  // Bounds check render position using logical screen dimensions
  if (x < 0 || y < 0 || x + width > screenWidth || y + height > screenHeight) {
    LOG_ERR("IMG", "Invalid render position: (%d,%d) size (%dx%d) screen (%dx%d)", x, y, width, height, screenWidth,
            screenHeight);
    SdDebugLog::log("IMG", "bad pos (%d,%d) %dx%d screen %dx%d %s", x, y, width, height, screenWidth, screenHeight,
                    imagePath.c_str());
    return;
  }

  // Tiled grayscale (#2190): skip the whole image when it doesn't touch the
  // active band. The per-pixel writer already clips off-band pixels, but without
  // this each of the ~7 bands per plane re-ran the full cache load / pixel walk
  // and discarded the result — the dominant cost of AA on image pages. The check
  // is orientation-aware and returns true when no strip is active, so the BW
  // pass and non-tiled controllers render the image exactly as before.
  if (!renderer.glyphIntersectsStrip(x, y, x + width - 1, y + height - 1)) {
    return;
  }

  if (imageFailedThisSession(imagePath)) {
    renderPlaceholder(renderer, x, y);
    return;
  }

  // Try to render from cache first
  std::string cachePath = cachePathFor(oneBit, blueNoise, renderer.imageToneGamma());
  if (renderFromCache(renderer, cachePath, x, y, width, height)) {
    renderer.preserveImagePolarity(x, y, width, height);
    return;  // Successfully rendered from cache
  }

  // The build only header-probed the image for dimensions; pull the actual
  // file out of the book now, on first visit to the page.
  if (!srcPath.empty() && extractFn && !Storage.exists(imagePath.c_str())) {
    LOG_DBG("IMG", "Lazy-extracting %s -> %s", srcPath.c_str(), imagePath.c_str());
    if (!extractFn(extractCtx, srcPath.c_str(), imagePath.c_str())) {
      LOG_ERR("IMG", "Lazy extraction failed: %s", srcPath.c_str());
      SdDebugLog::log("IMG", "extract fail %s free=%u largest=%u", srcPath.c_str(), (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      if (deferForHeapRetry(imagePath)) {
        renderPlaceholder(renderer, x, y);
        return;
      }
    }
  }

  // No cache - need to decode the image
  // Check if image file exists
  HalFile file;
  if (!Storage.openFileForRead("IMG", imagePath, file)) {
    LOG_ERR("IMG", "Image file not found: %s", imagePath.c_str());
    SdDebugLog::log("IMG", "file not found %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }
  size_t fileSize = file.size();
  file.close();

  if (fileSize == 0) {
    LOG_ERR("IMG", "Image file is empty: %s", imagePath.c_str());
    SdDebugLog::log("IMG", "file empty %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }

  LOG_DBG("IMG", "Decoding and caching: %s", imagePath.c_str());
  // X3 untethered: capture the decode attempt + heap shape so a silent image
  // failure leaves a trace. `largest` separates fragmentation from exhaustion.
  SdDebugLog::log("IMG", "decode start %s %dx%d 1bit=%d size=%u free=%u largest=%u", imagePath.c_str(), width, height,
                  oneBit ? 1 : 0, (unsigned)fileSize, (unsigned)ESP.getFreeHeap(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

  RenderConfig config;
  config.x = x;
  config.y = y;
  config.maxWidth = width;
  config.maxHeight = height;
  config.useGrayscale = true;
  config.useDithering = true;
  config.oneBitDither = oneBit;        // X3: 1-bit halftone instead of 4-level grayscale
  config.ditherBlueNoise = blueNoise;  // blue noise vs Bayer (Display > Image Dither)
  config.performanceMode = false;
  config.useExactDimensions = true;  // Use pre-calculated dimensions to avoid rounding mismatches
  config.cachePath = cachePath;      // Enable caching during decode
  config.whitenPaper = whitenPaper;

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
  if (!decoder) {
    LOG_ERR("IMG", "No decoder found for image: %s", imagePath.c_str());
    SdDebugLog::log("IMG", "no decoder %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y);
    return;
  }

  LOG_DBG("IMG", "Using %s decoder", decoder->getFormatName());

  bool success;
  {
    const ScopedPixelTone tone(renderer.imageToneGamma());  // read by ditherPixel
    success = decoder->decodeToFramebuffer(imagePath, renderer, config);
  }
  if (!success) {
    LOG_ERR("IMG", "Failed to decode image: %s", imagePath.c_str());
    SdDebugLog::log("IMG", "decode FAILED %s decoder=%s free=%u largest=%u", imagePath.c_str(),
                    decoder->getFormatName(), (unsigned)ESP.getFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    decodeFailed = true;  // don't retry on the remaining render passes for this view
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= HEAP_RETRY_MAX_LARGEST || !deferForHeapRetry(imagePath)) {
      rememberImageFailure(imagePath);
    }
    renderPlaceholder(renderer, x, y);
    return;
  }

  renderer.preserveImagePolarity(x, y, width, height);
  LOG_DBG("IMG", "Decode successful");
  SdDebugLog::log("IMG", "decode OK %s", imagePath.c_str());
}

bool ImageBlock::serialize(HalFile& file) {
  serialization::writeString(file, imagePath);
  serialization::writeString(file, srcPath);
  serialization::writePod(file, width);
  serialization::writePod(file, height);
  return true;
}

std::unique_ptr<ImageBlock> ImageBlock::deserialize(HalFile& file) {
  std::string path;
  std::string src;
  serialization::readString(file, path);
  serialization::readString(file, src);
  int16_t w, h;
  serialization::readPod(file, w);
  serialization::readPod(file, h);
  return std::unique_ptr<ImageBlock>(new (std::nothrow) ImageBlock(path, src, w, h));
}

void ImageBlock::fillWithin(const int availW, const int availH, int& w, int& h) {
  if (w > 0 && h > 0) {
    // Integer cross-multiplication: whichever side reaches its edge first sets the size.
    if (static_cast<int64_t>(availW) * h <= static_cast<int64_t>(availH) * w) {
      h = static_cast<int>((static_cast<int64_t>(h) * availW + w / 2) / w);
      w = availW;
    } else {
      w = static_cast<int>((static_cast<int64_t>(w) * availH + h / 2) / h);
      h = availH;
    }
  }
  if (w < 1) w = 1;
  if (h < 1) h = 1;
}

void ImageBlock::fitWithin(const int availW, const int availH, int& w, int& h) {
  if (w > availW || h > availH) {
    const float sx = static_cast<float>(availW) / w;
    const float sy = static_cast<float>(availH) / h;
    const float s = (sx < sy) ? sx : sy;
    w = static_cast<int>(w * s + 0.5f);
    h = static_cast<int>(h * s + 0.5f);
  }
  if (w < 1) w = 1;
  if (h < 1) h = 1;
}
