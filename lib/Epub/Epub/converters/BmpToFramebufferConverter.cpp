#include "BmpToFramebufferConverter.h"

#include <Bitmap.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>

bool BmpToFramebufferConverter::supportsFormat(const std::string& extension) {
  return FsHelpers::hasBmpExtension(extension);
}

bool BmpToFramebufferConverter::getMetadataStatic(const std::string& imagePath, Metadata& out) {
  HalFile file;
  if (!Storage.openFileForRead("BMP", imagePath, file)) return false;
  Bitmap bmp(file);
  if (bmp.parseHeaders() != BmpReaderError::Ok) return false;
  out.dimensions.width = static_cast<int16_t>(bmp.getWidth());
  out.dimensions.height = static_cast<int16_t>(bmp.getHeight());
  out.monochrome = bmp.is1Bit();
  return out.dimensions.width > 0 && out.dimensions.height > 0;
}

bool BmpToFramebufferConverter::getDimensionsStatic(const std::string& imagePath, ImageDimensions& out) {
  Metadata metadata;
  if (!getMetadataStatic(imagePath, metadata)) return false;
  out = metadata.dimensions;
  return true;
}

bool BmpToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                    const RenderConfig& config) {
  // This converter writes no pixel cache, so a cache-only decode would draw into the framebuffer
  // without the render lock.
  if (config.cacheOnly) {
    LOG_ERR("BMP", "cacheOnly decode not supported: %s", imagePath.c_str());
    return false;
  }
  HalFile file;
  if (!Storage.openFileForRead("BMP", imagePath, file)) return false;
  Bitmap bmp(file, config.useDithering);
  if (bmp.parseHeaders() != BmpReaderError::Ok) {
    LOG_ERR("BMP", "Header parse failed: %s", imagePath.c_str());
    return false;
  }
  // allowUpscale lets a crop smaller than the box fill it (panel zoom); otherwise the fit only shrinks.
  renderer.setBitmapUpscale(config.allowUpscale);
  renderer.drawBitmap(bmp, config.x, config.y, config.maxWidth, config.maxHeight);
  renderer.setBitmapUpscale(false);
  return true;
}
