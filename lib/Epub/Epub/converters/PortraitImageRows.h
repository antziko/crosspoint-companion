#pragma once

#include <ImageOpsConfig.h>

#if CROSSPOINT_ACCELERATED_IMAGES
#include <ImageOps.h>
#include <Memory.h>

#include "DirectPixelWriter.h"

namespace portraitImage {

// One optional, decode-owned buffer for up to eight 16-byte-aligned rows.
class LevelRows {
 public:
  LevelRows() = default;
  LevelRows(const LevelRows&) = delete;
  LevelRows& operator=(const LevelRows&) = delete;

  // Called once, after decoder and cache setup.
  void allocate(int width, const char* logTag);

  uint8_t* data() const { return aligned; }
  uint8_t* row(int index) const { return aligned + index * rowStride; }
  size_t stride() const { return rowStride; }
  int width() const { return visibleWidth; }

 private:
  std::unique_ptr<uint8_t[]> storage;
  uint8_t* aligned{nullptr};
  size_t rowStride{0};
  int visibleWidth{0};
};

// Collects already-dithered 2bpp levels (0..3) for consecutive output rows and writes the rows
// that share one physical framebuffer byte together, in place of one writePixel per pixel.
// The decoder keeps its own dither; only the framebuffer write changes, so the result is
// identical. Portrait orientations only: there, eight consecutive rows share one byte.
class LevelBatch {
 public:
  LevelBatch() = default;
  LevelBatch(const LevelBatch&) = delete;
  LevelBatch& operator=(const LevelBatch&) = delete;
  ~LevelBatch() { flush(); }  // a decode that stops early still shows the rows it finished
  // Optional: without it (or on OOM) beginRow returns null and the decoder writes pixels.
  void allocate(int maxWidth, const char* logTag) { rows.allocate(maxWidth, logTag); }
  // Row to fill with columns [x, x + width) of output row outY, all on screen; null when the
  // decoder must write this row pixel by pixel. The previous row counts as filled.
  uint8_t* beginRow(const DirectPixelWriter& pixels, int x, int width, int outY);
  // Writes the pending rows. Call before the decode returns.
  void flush();

 private:
  void closeRow();
  LevelRows rows;
  DirectPixelWriter pixels{};
  int x{0}, width{0}, y{0}, count{0};
  bool open{false};
};

}  // namespace portraitImage
#else
#include "DirectPixelWriter.h"

namespace portraitImage {
// Without accelerated images every row is written pixel by pixel.
class LevelBatch {
 public:
  void allocate(int, const char*) {}
  uint8_t* beginRow(const DirectPixelWriter&, int, int, int) { return nullptr; }
  void flush() {}
};
}  // namespace portraitImage
#endif
