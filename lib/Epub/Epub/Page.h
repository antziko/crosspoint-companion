#pragma once
#include <HalStorage.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "FootnoteEntry.h"
#include "PageLink.h"
#include "blocks/ImageBlock.h"
#include "blocks/TextBlock.h"
#include "css/CssStyle.h"

enum PageElementTag : uint8_t {
  TAG_PageLine = 1,
  TAG_PageImage = 2,
  TAG_PageHorizontalRule = 3,
  TAG_PageBox = 4,
  TAG_PageBorderBox = 5,
  TAG_PageDropCap = 6,
};

// represents something that has been added to a page
class PageElement {
 public:
  int16_t xPos;
  int16_t yPos;
  explicit PageElement(const int16_t xPos, const int16_t yPos) : xPos(xPos), yPos(yPos) {}
  virtual ~PageElement() = default;
  virtual void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) = 0;
  virtual bool serialize(HalFile& file) = 0;
  virtual PageElementTag getTag() const = 0;  // Add type identification
};

// a line from a block element
class PageLine final : public PageElement {
  std::shared_ptr<TextBlock> block;

 public:
  PageLine(std::shared_ptr<TextBlock> block, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), block(std::move(block)) {}
  const std::shared_ptr<TextBlock>& getBlock() const { return block; }
  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageLine; }
  static std::unique_ptr<PageLine> deserialize(HalFile& file);
};

// New PageImage class
class PageImage final : public PageElement {
  std::shared_ptr<ImageBlock> imageBlock;

 public:
  PageImage(std::shared_ptr<ImageBlock> block, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), imageBlock(std::move(block)) {}
  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  void renderPlaceholder(GfxRenderer& renderer, int xOffset, int yOffset) const;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageImage; }
  static std::unique_ptr<PageImage> deserialize(HalFile& file);
  const ImageBlock& getImageBlock() const { return *imageBlock; }
};

class PageHorizontalRule final : public PageElement {
  uint16_t width;
  uint8_t thickness;

 public:
  PageHorizontalRule(uint16_t width, uint8_t thickness, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), width(width), thickness(thickness) {}

  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageHorizontalRule; }
  static std::unique_ptr<PageHorizontalRule> deserialize(HalFile& file);
};

// Outline drawn around a preformatted (<pre>) block; one per page the block spans.
class PageBox final : public PageElement {
  uint16_t width;
  uint16_t height;
  uint8_t thickness;

 public:
  PageBox(uint16_t width, uint16_t height, uint8_t thickness, const int16_t xPos, const int16_t yPos)
      : PageElement(xPos, yPos), width(width), height(height), thickness(thickness) {}
  uint16_t getHeight() const { return height; }

  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageBox; }
  static std::unique_ptr<PageBox> deserialize(HalFile& file);
};

// A CSS border and/or light shade around a block's content; one per page the block spans, with
// the edges a page break cuts left open. Kept ahead of the page's text in `elements`, so the
// shade is painted before (under) the words.
class PageBorderBox final : public PageElement {
  uint16_t width;
  uint16_t height;
  CssBorderSide sides[4];  // top, right, bottom, left
  bool shaded;

 public:
  PageBorderBox(uint16_t width, uint16_t height, const CssBorderSide (&sides)[4], bool shaded, int16_t xPos,
                int16_t yPos)
      : PageElement(xPos, yPos),
        width(width),
        height(height),
        sides{sides[0], sides[1], sides[2], sides[3]},
        shaded(shaded) {}
  uint16_t getHeight() const { return height; }
  const CssBorderSide& side(const int i) const { return sides[i]; }  // 0 top, 1 right, 2 bottom, 3 left
  bool isShaded() const { return shaded; }

  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageBorderBox; }
  static std::unique_ptr<PageBorderBox> deserialize(HalFile& file);
};

// An initial letter spanning several lines, drawn scaled up from a font's glyph. yPos is the
// baseline of the last spanned line; the ink spans width x height up from it.
class PageDropCap final : public PageElement {
 public:
  static constexpr size_t MAX_TEXT_BYTES = 12;  // leading punctuation plus the letter

 private:
  int32_t fontId;
  uint16_t scale256;
  uint16_t width;
  uint16_t height;
  EpdFontFamily::Style style;
  char text[MAX_TEXT_BYTES + 1] = {};

 public:
  PageDropCap(int32_t fontId, uint16_t scale256, EpdFontFamily::Style style, const char* utf8, uint16_t width,
              uint16_t height, int16_t xPos, int16_t yPos);
  const char* getText() const { return text; }
  uint16_t getWidth() const { return width; }
  uint16_t getHeight() const { return height; }
  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) override;
  bool serialize(HalFile& file) override;
  PageElementTag getTag() const override { return TAG_PageDropCap; }
  static std::unique_ptr<PageDropCap> deserialize(HalFile& file);
};

class Page {
 public:
  // the list of block index and line numbers on this page
  std::vector<std::shared_ptr<PageElement>> elements;
  std::vector<FootnoteEntry> footnotes;
  static constexpr uint16_t MAX_FOOTNOTES_PER_PAGE = 16;
  std::vector<PageLink> links;
  static constexpr uint16_t MAX_LINKS_PER_PAGE = 32;

  void addFootnote(const char* number, const char* href) {
    if (footnotes.size() >= MAX_FOOTNOTES_PER_PAGE) return;  // Cap per-page footnotes
    // Entries are ~290 B, so a growth step needs several KB contiguous mid-parse; drop the
    // footnote rather than abort when the heap cannot supply it.
    if (!growForAppend(footnotes, MAX_FOOTNOTES_PER_PAGE)) return;
    FootnoteEntry entry;
    strncpy(entry.number, number, sizeof(entry.number) - 1);
    entry.number[sizeof(entry.number) - 1] = '\0';
    strncpy(entry.href, href, sizeof(entry.href) - 1);
    entry.href[sizeof(entry.href) - 1] = '\0';
    footnotes.push_back(entry);
  }

  bool addLink(const char* href, int16_t x, int16_t y, int16_t width, int16_t height) {
    if (!href || width <= 0 || height <= 0 || links.size() >= MAX_LINKS_PER_PAGE) {
      return false;
    }
    const size_t hrefLen = strnlen(href, sizeof(PageLink::href));
    if (hrefLen == 0 || hrefLen == sizeof(PageLink::href)) {
      return false;
    }
    // Entries are ~264 B (16 -> 32 is an 8.4 KB block); dropping a tap target beats aborting.
    if (!growForAppend(links, MAX_LINKS_PER_PAGE)) return false;
    links.emplace_back();
    auto& link = links.back();
    memcpy(link.href, href, hrefLen + 1);
    link.x = x;
    link.y = y;
    link.width = width;
    link.height = height;
    return true;
  }

  // Ensures room for one more element without vector's aborting reallocation.
  template <typename T>
  static bool growForAppend(std::vector<T>& v, const size_t cap) {
    if (v.size() < v.capacity()) return true;
    return reserveNoThrow(v, std::min(cap, v.capacity() ? v.capacity() * 2 : size_t{4}));
  }

  void render(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) const;
  void renderImages(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) const;
  void renderWithImagePlaceholders(GfxRenderer& renderer, int fontId, int xOffset, int yOffset) const;
  bool serialize(HalFile& file) const;
  static std::unique_ptr<Page> deserialize(HalFile& file);

  // Check if page contains any images (used to force full refresh)
  bool hasImages() const {
    return std::any_of(elements.begin(), elements.end(), [](const std::shared_ptr<PageElement>& el) {
      return el->getTag() == TAG_PageImage ||
             (el->getTag() == TAG_PageLine && static_cast<const PageLine&>(*el).getBlock()->hasInlineImages());
    });
  }

  // Check if page contains a "large" image: both dimensions >= minPx. Small
  // inline icons/emoji and thin dividers/rules-as-images fall below the
  // threshold and are excluded. Used to gate the next-page ghost-clear refresh
  // (and the bookmark full-page light refresh) so tiny icons don't force a
  // HALF_REFRESH on the following page.
  bool hasLargeImages(int16_t minPx) const {
    return std::any_of(elements.begin(), elements.end(), [minPx](const std::shared_ptr<PageElement>& el) {
      if (el->getTag() != TAG_PageImage) return false;
      const auto& img = static_cast<const PageImage&>(*el).getImageBlock();
      return img.getWidth() >= minPx && img.getHeight() >= minPx;
    });
  }

  // True if any image on the page still needs decoding (upstream #1003: gates the
  // placeholder pre-pass so the reader shows text immediately, then decodes images).
  bool hasImagesNeedingDecode(const GfxRenderer& renderer) const {
    return std::any_of(elements.begin(), elements.end(), [&renderer](const std::shared_ptr<PageElement>& element) {
      if (element->getTag() == TAG_PageLine) {
        return static_cast<const PageLine&>(*element).getBlock()->inlineImagesNeedDecode(renderer);
      }
      return element->getTag() == TAG_PageImage &&
             static_cast<const PageImage&>(*element).getImageBlock().needsDecode(renderer);
    });
  }

  // Get bounding box of all images on the page (union of image rects)
  // Returns false if no images. Coordinates are relative to page origin.
  bool getImageBoundingBox(int16_t& outX, int16_t& outY, int16_t& outW, int16_t& outH) const {
    bool found = false;
    int16_t minX = INT16_MAX, minY = INT16_MAX, maxX = INT16_MIN, maxY = INT16_MIN;
    for (const auto& el : elements) {
      if (el->getTag() == TAG_PageImage) {
        const auto& img = static_cast<const PageImage&>(*el);
        int16_t x = img.xPos;
        int16_t y = img.yPos;
        int16_t right = x + img.getImageBlock().getWidth();
        int16_t bottom = y + img.getImageBlock().getHeight();
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, right);
        maxY = std::max(maxY, bottom);
        found = true;
      }
    }
    if (found) {
      outX = minX;
      outY = minY;
      outW = maxX - minX;
      outH = maxY - minY;
    }
    return found;
  }
};
