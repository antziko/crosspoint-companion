#pragma once

#include <OrderedDither.h>
#include <stdint.h>

#include <string>

#include "ImageToFramebufferDecoder.h"

class JpegToFramebufferConverter final : public ImageToFramebufferDecoder {
 public:
  static bool getDimensionsStatic(const std::string& imagePath, ImageDimensions& out);

  bool decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer, const RenderConfig& config) override;

  bool getDimensions(const std::string& imagePath, ImageDimensions& dims) const override {
    return getDimensionsStatic(imagePath, dims);
  }

  static bool supportsFormat(const std::string& extension);
  // The X4 tone curve this image is drawn with (classifyImageTone), from a quick sample.
  static X4Tone probeTone(const std::string& imagePath);
  const char* getFormatName() const override { return "JPEG"; }
};
