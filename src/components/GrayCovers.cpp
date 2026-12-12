#include "GrayCovers.h"

#include <BoardConfig.h>
#include <Epub.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SdDebugLog.h>

#include <array>
#include <cstring>

#include "CrossPointSettings.h"
#include "TranslationBadge.h"

namespace GrayCovers {
namespace {
enum class Kind : uint8_t { Bitmap, Badge };
struct Entry {
  Kind kind = Kind::Bitmap;
  std::string path;
  int16_t x = 0, y = 0, w = 0, h = 0;
  float cropX = 0.0f, cropY = 0.0f;
};
// Home shows at most a dozen covers and their badges; Library's shelf nine.
constexpr size_t kMaxEntries = 24;
std::array<Entry, kMaxEntries> entries;
size_t count = 0;
bool clearOnNote = true;
bool frameHasCovers = false;  // this frame drew, or kept, the noted covers
bool replaying = false;
// The gray now on the glass: the B/W frame it was built over and the paint serial after it. Any
// B/W paint since then (serial moved) ran the panel's gray-to-B/W transition and dropped it.
bool grayOnGlass = false;
uint32_t glassFrameHash = 0;
uint32_t glassPaintSerial = 0;

uint32_t frameHash(const GfxRenderer& renderer) {
  const uint8_t* fb = renderer.getFrameBuffer();
  const size_t n = renderer.getBufferSize();
  uint32_t h = 2166136261u;
  if (!fb) return h;
  // Word-wise FNV: ~0.1 ms over the X4 Pro frame, against the 2 s gray pass it can skip.
  for (size_t i = 0; i + 4 <= n; i += 4) {
    uint32_t w;
    memcpy(&w, fb + i, sizeof(w));
    h = (h ^ w) * 16777619u;
  }
  return h;
}

void note(const Kind kind, const std::string& path, const int x, const int y, const int w, const int h,
          const float cropX = 0.0f, const float cropY = 0.0f) {
  if (replaying || !Epub::grayThumbs()) return;
  if (clearOnNote) {
    count = 0;
    clearOnNote = false;
  }
  if (kind != Kind::Badge) frameHasCovers = true;
  if (count >= kMaxEntries) return;
  auto& e = entries[count++];
  e.kind = kind;
  e.path = path;
  e.x = static_cast<int16_t>(x);
  e.y = static_cast<int16_t>(y);
  e.w = static_cast<int16_t>(w);
  e.h = static_cast<int16_t>(h);
  e.cropX = cropX;
  e.cropY = cropY;
}

void replay(GfxRenderer& renderer) {
  replaying = true;
  for (size_t i = 0; i < count; ++i) {
    const auto& e = entries[i];
    if (e.kind == Kind::Badge) {
      drawTranslationBadge(renderer, e.path, e.x, e.y, e.w, e.h);
      continue;
    }
    HalFile file;
    if (!Storage.openFileForRead("GRAY", e.path, file)) continue;
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() != BmpReaderError::Ok) continue;
    renderer.drawBitmap(bitmap, e.x, e.y, e.w, e.h, e.cropX, e.cropY);
  }
  replaying = false;
}
}  // namespace

bool active(const GfxRenderer& renderer) {
  const bool gray = SETTINGS.grayCovers == CrossPointSettings::COVERS_GRAY ||
                    (SETTINGS.grayCovers == CrossPointSettings::COVERS_SAME_AS_IMAGES &&
                     SETTINGS.imageRendering != CrossPointSettings::IMAGES_DISPLAY_BW);
  return gray && (BoardConfig::isX4Pro() || BoardConfig::isEegoA4()) &&
         renderer.grayscaleCapabilities(renderer.imageGrayMode()).supported();
}

void syncThumbMode(const GfxRenderer& renderer) {
  const uint8_t step = SETTINGS.wallpaperTone < CrossPointSettings::WALLPAPER_TONE_COUNT
                           ? SETTINGS.wallpaperTone
                           : CrossPointSettings::WALLPAPER_TONE_NORMAL;
  // Image Tone and Image Dither, as every picture applies them.
  Epub::setGrayThumbs(active(renderer), step, SETTINGS.imageToneGammaX100(),
                      SETTINGS.imageDither < CrossPointSettings::IMAGE_DITHER_COUNT ? SETTINGS.imageDither : 0);
  count = 0;
  beginFrame();
}

void beginFrame() {
  clearOnNote = true;
  frameHasCovers = false;
}

void keepCovers() {
  if (count > 0) frameHasCovers = true;
}

void noteBitmap(const std::string& thumbPath, const int x, const int y, const int w, const int h, const float cropX,
                const float cropY) {
  note(Kind::Bitmap, thumbPath, x, y, w, h, cropX, cropY);
}

void noteBadge(const std::string& bookPath, const int x, const int y, const int w, const int h) {
  note(Kind::Badge, bookPath, x, y, w, h);
}

bool present(GfxRenderer& renderer, const HalDisplay::RefreshMode fallback) {
  if (!Epub::grayThumbs()) return false;
  const uint32_t hash = frameHash(renderer);
  // Same B/W frame over the same gray: the glass already shows it. Home paints its entry frame
  // twice; a B/W repaint here would run the 2 s gray-to-B/W transition and drop the covers.
  if (grayOnGlass && renderer.paintSerial() == glassPaintSerial && hash == glassFrameHash) return true;
  grayOnGlass = false;
  if (!frameHasCovers || count == 0) return false;
  const unsigned long start = millis();
  // The B/W frame comes back after the planes, exactly as drawn: later FAST refreshes diff
  // against it and leave the unchanged gray covers on the glass.
  if (!renderer.storeBwBuffer()) {
    LOG_ERR("GRAY", "no memory for the B/W frame; covers stay B/W");
    return false;
  }
  if (!renderer.displayGrayscaleBase(renderer.imageGrayMode(), fallback)) {
    renderer.discardStoredBwBuffer();
    return false;
  }
  // The framebuffer already holds every other pixel as an absolute plane wants it (black text
  // black in both); only the covers are redrawn per plane.
  for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
    renderer.setRenderMode(plane);
    replay(renderer);
    if (plane == GfxRenderer::GRAYSCALE_LSB) {
      renderer.copyGrayscaleLsbBuffers();
    } else {
      renderer.copyGrayscaleMsbBuffers();
    }
  }
  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  renderer.restoreBwBuffer();
  grayOnGlass = true;
  glassFrameHash = hash;
  glassPaintSerial = renderer.paintSerial();
  SdDebugLog::log("GRAY", "covers=%u ms=%lu", static_cast<unsigned>(count), millis() - start);
  return true;
}

}  // namespace GrayCovers
