#pragma once

#include <algorithm>
#include <cstdint>

#include "Epub/css/CssStyle.h"

/**
 * BlockStyle - Block-level styling properties
 */
struct BlockStyle {
  // Upper bound (in em) for any single side's horizontal margin or padding.
  // Some EPUBs apply huge em-based insets to chapter-opener classes; without a
  // cap, effectiveWidth collapses to 1-2 words per line and justification dumps
  // the remaining space into a single gap.
  static constexpr float MAX_HORIZONTAL_INSET_EM = 2.0f;

  CssTextAlign alignment = CssTextAlign::Justify;

  // Spacing (in pixels)
  int16_t marginTop = 0;
  int16_t marginBottom = 0;
  int16_t marginLeft = 0;
  int16_t marginRight = 0;
  int16_t paddingTop = 0;     // treated same as margin for rendering
  int16_t paddingBottom = 0;  // treated same as margin for rendering
  int16_t paddingLeft = 0;    // treated same as margin for rendering
  int16_t paddingRight = 0;   // treated same as margin for rendering
  int16_t textIndent = 0;
  bool textIndentDefined = false;  // true if text-indent was explicitly set in CSS
  bool textAlignDefined = false;   // true if text-align was explicitly set in CSS
  bool isRtl = false;              // true if resolved direction is RTL
  bool directionDefined = false;   // true if direction was explicitly set in CSS/HTML
  // Extra pixels between glyphs during layout and drawing. Not a CSS property: stamped from
  // the reader setting by ParsedText::layoutAndExtractLines, and serialized with the block so
  // a cached line renders with the tracking it was laid out at.
  int8_t characterSpacing = 0;

  // Set when this block was created by a <br> element. Used by startNewTextBlock to inject
  // a full line-height gap when the <br> block stays empty (section-break use case).
  // NOT propagated through getCombinedBlockStyle so it can't leak into sibling blocks.
  bool fromBrElement = false;

  // Prose-only reader alignment, layout only. bookAlign: this element keeps the book's
  // alignment over the reader's (1 = its own centered/right CSS, 2 = verse/epigraph/subtitle
  // markup). A block that inherits a bookAlign 1 alignment keeps it only if it lays out as one
  // line (an ornament inside a centered wrapper), else it takes proseAlignment.
  uint8_t bookAlign = 0;
  bool alignIfSingleLine = false;
  CssTextAlign proseAlignment = CssTextAlign::Justify;

  // Pagination hints, read while the chapter is laid out and never serialized: a heading keeps
  // its lines with what follows it, and CSS page-break-before/after start a fresh page.
  bool keepWithNext = false;
  bool pageBreakBefore = false;
  bool pageBreakAfter = false;
  // Text size against the reader font (CSS font-size, heading defaults), resolved down the block
  // stack; layout only. fontPt is the built-in size the lines were laid out at, 0 = the reader
  // font, and is the part a cached line keeps.
  float fontScale = 1.0f;
  bool fontScaleDefined = false;
  uint8_t fontPt = 0;
  // CSS font-family hash (CssParser::hashFontFamily) resolved down the block stack, 0 = the reader
  // font; layout only. embeddedFamily/embeddedPt are the book-embedded font a cached line was laid
  // out in (EmbeddedFonts), 0 = none.
  uint32_t fontFamily = 0;
  bool fontFamilyDefined = false;
  uint32_t embeddedFamily = 0;
  uint8_t embeddedPt = 0;
  // The block is in a language other than the book's (its own or an ancestor's lang attribute),
  // so it takes the other-language size. Defined = this element set it. A cached line keeps
  // otherLang, set only while the other-language size is on.
  bool otherLang = false;
  bool otherLangDefined = false;
  // The line keeps the ruby band above it though it has no ruby (a horizontal Japanese book with
  // furigana on), so every line of the book is the same height. Saved in otherLang's byte.
  bool reserveRuby = false;
  // The first line of its paragraph (the line the block's top spacing went above). Serialized,
  // not inherited: word select reads it to keep a flashcard excerpt inside one paragraph.
  bool paragraphStart = false;
  // The line's lang attribute differs from the book's, whatever the other-language size. Set at
  // layout, serialized: a flashcard takes the next paragraph so marked as the translation.
  bool langOther = false;
  // A line of a grid table row: its column (1-based, low bits) and GRID_ROW_BIT, which flips from
  // one table row to the next; 0 = not in a grid. Word select reads a row column by column.
  static constexpr uint8_t GRID_ROW_BIT = 0x80;
  uint8_t gridCell = 0;

  // Combined insets (margin + padding)
  [[nodiscard]] int16_t leftInset() const { return marginLeft + paddingLeft; }
  [[nodiscard]] int16_t rightInset() const { return marginRight + paddingRight; }
  [[nodiscard]] int16_t totalHorizontalInset() const { return leftInset() + rightInset(); }
  [[nodiscard]] int16_t topInset() const { return marginTop + paddingTop; }
  [[nodiscard]] int16_t bottomInset() const { return marginBottom + paddingBottom; }

  // Return a copy with bottom margins/padding zeroed out.
  [[nodiscard]] BlockStyle withoutBottom() const {
    BlockStyle result = *this;
    result.marginBottom = 0;
    result.paddingBottom = 0;
    return result;
  }

  // Return a copy with top margins/padding zeroed out.
  [[nodiscard]] BlockStyle withoutTop() const {
    BlockStyle result = *this;
    result.marginTop = 0;
    result.paddingTop = 0;
    return result;
  }

  // Return a copy with bottom margins/padding collapsed (max) with the source's.
  // Uses CSS margin collapsing: adjacent parent-child margins resolve to the larger value.
  [[nodiscard]] BlockStyle addBottom(const BlockStyle& source) const {
    BlockStyle result = *this;
    result.marginBottom = std::max(marginBottom, source.marginBottom);
    result.paddingBottom = static_cast<int16_t>(paddingBottom + source.paddingBottom);
    return result;
  }

  enum class CombineAxis : uint8_t {
    Horizontal = 1,  // margins left/right, padding left/right, text-align, text-indent
    Vertical = 2,    // margins top/bottom, padding top/bottom
  };

  // Combine this style's properties with a child style along the specified axis.
  // Properties on the other axis are kept from the child unchanged.
  [[nodiscard]] BlockStyle getCombinedBlockStyle(const BlockStyle& child, CombineAxis axis) const {
    BlockStyle result = child;

    if (axis == CombineAxis::Horizontal) {
      result.marginLeft = static_cast<int16_t>(child.marginLeft + marginLeft);
      result.marginRight = static_cast<int16_t>(child.marginRight + marginRight);
      result.paddingLeft = static_cast<int16_t>(child.paddingLeft + paddingLeft);
      result.paddingRight = static_cast<int16_t>(child.paddingRight + paddingRight);
      if (!child.textIndentDefined && textIndentDefined) {
        result.textIndent = textIndent;
        result.textIndentDefined = true;
      }
      if (!child.textAlignDefined && textAlignDefined) {
        result.alignment = alignment;
        result.textAlignDefined = true;
        if (bookAlign == 1 || alignIfSingleLine) {
          result.alignIfSingleLine = true;
          result.proseAlignment = alignIfSingleLine ? proseAlignment : child.alignment;
        }
      }
      if (!child.fontScaleDefined) {
        result.fontScale = fontScale;
        result.fontScaleDefined = fontScaleDefined;
      }
      if (!child.fontFamilyDefined) {
        result.fontFamily = fontFamily;
        result.fontFamilyDefined = fontFamilyDefined;
      }
      if (!child.otherLangDefined) {
        result.otherLang = otherLang;
        result.otherLangDefined = otherLangDefined;
      }
    } else {
      result.marginTop = std::max(child.marginTop, marginTop);
      result.marginBottom = std::max(child.marginBottom, marginBottom);
      result.paddingTop = static_cast<int16_t>(child.paddingTop + paddingTop);
      result.paddingBottom = static_cast<int16_t>(child.paddingBottom + paddingBottom);
      // A container's page-break-before still applies when its first child takes the block over.
      result.pageBreakBefore = child.pageBreakBefore || pageBreakBefore;
    }

    // Direction is not axis-specific. Inherit from parent when child doesn't define it.
    if (!child.directionDefined && directionDefined) {
      result.isRtl = isRtl;
      result.directionDefined = true;
    }

    // fromBrElement is consumed by startNewTextBlock when an empty <br> block
    // is merged with the following paragraph; never propagate it further.
    result.fromBrElement = false;
    return result;
  }

  // Create a BlockStyle from CSS style properties, resolving CssLength values to pixels
  // emSize is the current font line height, used for em/rem unit conversion
  // paragraphAlignment is the user's paragraphAlignment setting preference
  static BlockStyle fromCssStyle(const CssStyle& cssStyle, const float emSize, const CssTextAlign paragraphAlignment,
                                 const uint16_t viewportWidth = 0) {
    BlockStyle blockStyle;
    const float vw = viewportWidth;
    const auto maxHorizontalInsetPx = static_cast<int16_t>(emSize * MAX_HORIZONTAL_INSET_EM);
    // Resolve all CssLength values to pixels using the current font's em size and viewport width
    blockStyle.marginTop = cssStyle.marginTop.toPixelsInt16(emSize, vw);
    blockStyle.marginBottom = cssStyle.marginBottom.toPixelsInt16(emSize, vw);
    blockStyle.marginLeft = std::min(cssStyle.marginLeft.toPixelsInt16(emSize, vw), maxHorizontalInsetPx);
    blockStyle.marginRight = std::min(cssStyle.marginRight.toPixelsInt16(emSize, vw), maxHorizontalInsetPx);

    blockStyle.paddingTop = cssStyle.paddingTop.toPixelsInt16(emSize, vw);
    blockStyle.paddingBottom = cssStyle.paddingBottom.toPixelsInt16(emSize, vw);
    blockStyle.paddingLeft = std::min(cssStyle.paddingLeft.toPixelsInt16(emSize, vw), maxHorizontalInsetPx);
    blockStyle.paddingRight = std::min(cssStyle.paddingRight.toPixelsInt16(emSize, vw), maxHorizontalInsetPx);

    // For textIndent: if it's a percentage we can't resolve (no viewport width),
    // leave textIndentDefined=false so the space-width fallback in resolveFirstLineIndent() is used
    if (cssStyle.hasTextIndent() && cssStyle.textIndent.isResolvable(vw)) {
      blockStyle.textIndent = cssStyle.textIndent.toPixelsInt16(emSize, vw);
      blockStyle.textIndentDefined = true;
    }
    blockStyle.textAlignDefined = cssStyle.hasTextAlign();
    // User setting overrides CSS, unless "Book's Style" alignment setting is selected
    if (paragraphAlignment == CssTextAlign::None) {
      blockStyle.alignment = blockStyle.textAlignDefined ? cssStyle.textAlign : CssTextAlign::Justify;
    } else {
      blockStyle.alignment = paragraphAlignment;
    }
    // RTL direction from CSS/HTML
    if (cssStyle.hasDirection()) {
      blockStyle.isRtl = (cssStyle.direction == CssTextDirection::Rtl);
      blockStyle.directionDefined = true;
    }
    blockStyle.pageBreakBefore = cssStyle.hasPageBreakBefore();
    blockStyle.pageBreakAfter = cssStyle.hasPageBreakAfter();
    return blockStyle;
  }
};
