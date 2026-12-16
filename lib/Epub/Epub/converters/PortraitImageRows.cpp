#include "PortraitImageRows.h"

#if CROSSPOINT_ACCELERATED_IMAGES
#include <Logging.h>

#include <limits>

#include "PortraitImageWriter.h"

namespace portraitImage {
void LevelRows::allocate(int width, [[maybe_unused]] const char* logTag) {
  if (width <= 0 || storage) return;
  constexpr size_t ALIGNMENT_SLACK = 15;
  constexpr size_t MAX_ROWS = 8;
  constexpr size_t MAX_SIZE = std::numeric_limits<size_t>::max();
  const size_t rowWidth = static_cast<size_t>(width);
  if (rowWidth > MAX_SIZE - ALIGNMENT_SLACK) return;
  const size_t stride = (rowWidth + ALIGNMENT_SLACK) & ~ALIGNMENT_SLACK;
  if (stride > (MAX_SIZE - ALIGNMENT_SLACK) / MAX_ROWS) return;
  const size_t bytes = stride * MAX_ROWS + ALIGNMENT_SLACK;
  storage = makeUniqueNoThrow<uint8_t[]>(bytes);
  if (!storage) {
    LOG_ERR(logTag, "Failed to allocate portrait levels (%u bytes), using scalar output", static_cast<unsigned>(bytes));
    return;
  }
  aligned = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(storage.get()) + ALIGNMENT_SLACK) &
                                       ~uintptr_t{ALIGNMENT_SLACK});
  rowStride = stride;
  visibleWidth = width;
}

namespace {
bool canBatch(const DirectPixelWriter& p) {
  const bool planeMode = p.mode == GfxRenderer::BW || p.mode == GfxRenderer::GRAYSCALE_LSB ||
                         p.mode == GfxRenderer::GRAYSCALE_MSB;
  return p.fb && planeMode && p.phyXStepX == 0 && (p.phyYStepX == 1 || p.phyYStepX == -1) &&
         (p.phyXStepY == 1 || p.phyXStepY == -1);
}

bool sameTarget(const DirectPixelWriter& a, const DirectPixelWriter& b) {
  return a.fb == b.fb && a.mode == b.mode && a.absolute == b.absolute && a.displayWidthBytes == b.displayWidthBytes &&
         a.originY == b.originY && a.clipRows == b.clipRows && a.phyXBase == b.phyXBase && a.phyYBase == b.phyYBase &&
         a.phyXStepX == b.phyXStepX && a.phyYStepX == b.phyYStepX && a.phyXStepY == b.phyXStepY &&
         a.phyYStepY == b.phyYStepY;
}
}  // namespace

uint8_t* LevelBatch::beginRow(const DirectPixelWriter& target, const int rowX, const int rowWidth, const int outY) {
  closeRow();
  if (!rows.data() || rowWidth <= 0 || rowWidth > rows.width() || rowX < 0 || outY < 0 || !canBatch(target)) {
    flush();
    return nullptr;
  }
  if (count != 0 && (outY != y + count || rowX != x || rowWidth != width || !sameTarget(pixels, target))) flush();
  if (count == 0) {
    pixels = target;
    x = rowX;
    width = rowWidth;
    y = outY;
  }
  open = true;
  return rows.row(count);
}

void LevelBatch::closeRow() {
  if (!open) return;
  open = false;
  ++count;
  if (count == batchRows(pixels, y, 8)) flush();
}

void LevelBatch::flush() {
  closeRow();
  if (count == 0) return;
  writeLevels(pixels, rows.data(), rows.stride(), count, width, x, y);
  count = 0;
}
}  // namespace portraitImage
#endif
