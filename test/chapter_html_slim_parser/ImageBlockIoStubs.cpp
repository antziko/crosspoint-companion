// ImageBlock entry points TextBlock reaches for inline images; the host suites draw no pixels.
#include <Epub/blocks/ImageBlock.h>

std::unique_ptr<ImageBlock> ImageBlock::deserialize(HalFile&) { return nullptr; }
bool ImageBlock::serialize(HalFile&) { return false; }
bool ImageBlock::needsDecode(const GfxRenderer&) const { return false; }
void ImageBlock::render(GfxRenderer&, int, int) {}
void ImageBlock::renderPlaceholder(GfxRenderer&, int, int) const {}

ImageBlock::ImageBlock(const std::string& imagePath, const std::string& srcPath, int16_t width, int16_t height)
    : imagePath(imagePath), srcPath(srcPath), width(width), height(height) {}
