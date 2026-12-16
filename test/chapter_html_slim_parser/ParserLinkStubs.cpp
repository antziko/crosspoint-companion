#include <Epub/Page.h>
#include <Epub/TokenBoundary.h>
#include <Epub/blocks/ImageBlock.h>
#include <Epub/blocks/TextBlock.h>
#include <Epub/converters/ImageDecoderFactory.h>
#include <Epub/converters/ImageToFramebufferDecoder.h>
#include <Epub/hyphenation/Hyphenator.h>
#include <GfxRenderer.h>

const char* lookupHtmlEntity(const char*, size_t) { return nullptr; }

#include <BidiUtils.h>

bool isExplicitHyphen(uint32_t) { return false; }
bool isSoftHyphen(uint32_t) { return false; }

std::vector<Hyphenator::BreakInfo> Hyphenator::breakOffsets(const std::string&, bool) { return {}; }

namespace BidiUtils {
bool startsWithRtl(const char*, int) { return false; }
bool computeVisualWordOrder(const std::vector<std::string>& words, bool, std::vector<uint16_t>& order) {
  order.resize(words.size());
  for (size_t index = 0; index < words.size(); ++index) order[index] = static_cast<uint16_t>(index);
  return true;
}
}  // namespace BidiUtils

// Each line's word sizes, in build order (ChapterHtmlSlimParserTest reads them).
std::vector<std::vector<uint8_t>> g_stubLineWordSizes;

// Keeps only the word count (addLineToPage tracks footnote and anchor positions with it).
TextBlock::TextBlock(const std::vector<std::string>& words, const std::vector<int16_t>&,
                     const std::vector<EpdFontFamily::Style>&, const std::vector<uint8_t>&,
                     const std::vector<uint16_t>&, const BlockStyle& blockStyle, std::vector<std::string> rubyTexts,
                     std::vector<LinkSpan> linkSpans, const std::vector<uint8_t>& wordSizes)
    : blockStyle(blockStyle),
      numWords(static_cast<uint16_t>(words.size())),
      rubyTexts(std::move(rubyTexts)),
      linkSpans(std::move(linkSpans)) {
  std::vector<uint8_t> sizes(wordSizes);
  sizes.resize(words.size(), 0);
  g_stubLineWordSizes.push_back(std::move(sizes));
}

bool TextBlock::hasRuby() const { return false; }
void TextBlock::setInlineImages(std::vector<InlineImage> images) {
  inlineImages = std::make_unique<std::vector<InlineImage>>(std::move(images));
}

ImageBlock::ImageBlock(const std::string& imagePath, const std::string& srcPath, int16_t width, int16_t height)
    : imagePath(imagePath), srcPath(srcPath), width(width), height(height) {}

bool ImageDecoderFactory::isFormatSupported(const std::string&) { return false; }
ImageToFramebufferDecoder* ImageDecoderFactory::getDecoder(const std::string&) { return nullptr; }
bool ImageToFramebufferDecoder::validateAndStoreDimensions(int64_t, int64_t, ImageDimensions&, const char*) {
  return false;
}

void PageLine::render(GfxRenderer&, int, int, int) {}
bool PageLine::serialize(HalFile&) { return false; }

void PageImage::render(GfxRenderer&, int, int, int) {}
void PageImage::renderPlaceholder(GfxRenderer&, int, int) const {}
bool PageImage::serialize(HalFile&) { return false; }

void PageHorizontalRule::render(GfxRenderer&, int, int, int) {}
bool PageHorizontalRule::serialize(HalFile&) { return false; }
void PageBox::render(GfxRenderer&, int, int, int) {}
bool PageBox::serialize(HalFile&) { return false; }
void PageBorderBox::render(GfxRenderer&, int, int, int) {}
bool PageBorderBox::serialize(HalFile&) { return false; }
PageDropCap::PageDropCap(const int32_t fontId, const uint16_t scale256, const EpdFontFamily::Style style,
                         const char* utf8, const uint16_t width, const uint16_t height, const int16_t xPos,
                         const int16_t yPos)
    : PageElement(xPos, yPos), fontId(fontId), scale256(scale256), width(width), height(height), style(style) {
  strncpy(text, utf8, MAX_TEXT_BYTES);
}
void PageDropCap::render(GfxRenderer&, int, int, int) {}
bool PageDropCap::serialize(HalFile&) { return false; }
