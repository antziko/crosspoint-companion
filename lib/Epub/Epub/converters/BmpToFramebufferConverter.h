#pragma once

#include "ImageToFramebufferDecoder.h"

// Renders BMP images (manga --mono pages and panel crops; not in ImageDecoderFactory, so EPUB BMPs stay
// unsupported) through Bitmap + GfxRenderer::drawBitmap,
// which handles every BMP bit depth, the fit and the current render mode. No pixel cache: BMP is
// uncompressed, so re-reading a plane is a plain row read.
class BmpToFramebufferConverter final : public ImageToFramebufferDecoder {
 public:
  struct Metadata {
    ImageDimensions dimensions{0, 0};
    bool monochrome = false;
  };

  // Dimensions and bit depth from one file open.
  static bool getMetadataStatic(const std::string& imagePath, Metadata& out);
  static bool getDimensionsStatic(const std::string& imagePath, ImageDimensions& out);

  bool decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer, const RenderConfig& config) override;

  bool getDimensions(const std::string& imagePath, ImageDimensions& dims) const override {
    return getDimensionsStatic(imagePath, dims);
  }

  static bool supportsFormat(const std::string& extension);
  const char* getFormatName() const override { return "BMP"; }
};
