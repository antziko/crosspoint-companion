#include "ChapterHtmlSlimParser.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <LayoutProfile.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <XmlParserUtils.h>
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block: contiguous-block trace for LAYOUT-OOM
#include <esp_system.h>     // esp_get_free_heap_size: free-heap trace for LAYOUT-OOM/soft-flush logs
#include <expat.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <new>

#include "../../../../src/fontIds.h"
#include "Epub.h"
#include "Epub/OtherLanguage.h"
#include "Epub/Page.h"
#include "Epub/ReaderRenderSpec.h"
#include "Epub/VisibleTextUtils.h"
#include "Epub/blocks/WordFont.h"
#include "Epub/converters/ImageDecoderFactory.h"
#include "Epub/converters/ImageDimsProbe.h"
#include "Epub/converters/ImageToFramebufferDecoder.h"
#include "Epub/htmlEntities.h"

// Minimum file size (in bytes) to show indexing popup - smaller chapters don't benefit from it
constexpr size_t MIN_SIZE_FOR_POPUP = 10 * 1024;  // 10KB
constexpr size_t PARSE_BUFFER_SIZE = 1024;

// An image whose natural width or height reaches these fractions of the column / page is a
// "block" image and fills the page. Below both (inline icons, emoji) it keeps its natural size.
// The height test keeps the verdict from flipping with panel width: a 193 px picture is under
// 40% of the X3's ~500 px column but over 40% of the X4's ~460 px one.
constexpr float LARGE_IMAGE_WIDTH_FRAC = 0.4f;
constexpr float LARGE_IMAGE_HEIGHT_FRAC = 0.25f;

// Book images are drawn for CSS's reference text (16 px at a ~1.2 line height). Small images
// are zoomed by the reader's line height over this, as a browser zooms images with its text,
// so a scanned sum or an inline fraction keeps its size relative to the reading font.
constexpr float CSS_REFERENCE_LINE_PX = 19.2f;
constexpr float MAX_IMAGE_ZOOM = 3.0f;
// A percentage width resolving to at least this share of the natural width stands in for the
// natural size (converters write natural / reference width); below it, the book is shrinking
// the image on purpose and the percentage is kept.
constexpr float PERCENT_AS_NATURAL_FRAC = 0.5f;

// This number comes from PR #73
// If we have this many words buffered, lay them out and consume all but the last line, freeing a
// lot of memory. A buffered text block holds ~7 parallel std::vectors (words/styles/ruby) plus the
// reorder scratch copies allocated during line-breaking — the single biggest transient in a build,
// and each vector is a separate contiguous allocation. On a fragmented heap (largest free block can
// collapse to ~17KB mid-session on X3/X4) a high threshold makes that transient overflow the largest
// block and the build fails (graceful LAYOUT-OOM now, a hard reboot historically). Lowered from the
// upstream 750/320 to shrink the peak under the fragmentation wall so big chapters actually build.
// Output is identical: page boundaries come from viewport height, not the flush point, and the
// "exclude last line" logic preserves paragraph flow across flushes. (Was 750; upstream develop=750.)
constexpr size_t TEXT_BLOCK_SOFT_FLUSH_WORDS = 384;

// When CSS is enabled, flush even earlier — CSS fragments text into many tiny words, inflating the
// per-word vector overhead. 160 still lays out a full CJK page at font size 14. (Was 320; upstream=320.)
constexpr size_t TEXT_BLOCK_SOFT_FLUSH_WORDS_WITH_CSS = 160;

// Memory-adaptive early flush. The static caps above bound layout memory by word count, but they are
// blind to how little heap is actually free at layout time: after a dictionary lookup or a KOReader
// sync drains the heap, even a sub-cap block's layout scratch (wordWidths/lineBreakIndices/bidi
// reorder vectors, momentarily ~2x during std::vector reallocation) can hit the throwing operator new
// and abort() the device (upstream #2256 / observed X4 crash: 644 B alloc, largest block 500 B). So we
// also flush when the largest contiguous free block can no longer comfortably hold this block's layout
// transient — proactively shrinking the transient before the heap wall, routing big chapters onto more,
// smaller layout passes instead of one fatal one. Mirrors the ImageBlock.cpp decode-guard pattern.
// Conservative per-word estimate (bytes of contiguous scratch, incl. realloc doubling headroom).
constexpr size_t LAYOUT_BYTES_PER_WORD = 24;
// Headroom kept free for the rest of parsing + the allocation's transient 2x growth.
constexpr size_t LAYOUT_HEAP_RESERVE = 16 * 1024;
// Don't fragment small blocks: only the adaptive path considers flushing below the static cap, and
// only once a block is at least this large (a tiny block's layout can't meaningfully overflow).
constexpr size_t LAYOUT_MIN_ADAPTIVE_WORDS = 32;

// Hard cap on the number of anchor IDs recorded per chapter. Legitimate navigation
// anchors (TOC entries, footnotes, cross-references) rarely exceed a few hundred per
// chapter. A runaway count usually means a converter injected machine-generated IDs on
// every text fragment (e.g. Kobo KePub spans). The cap prevents unbounded heap growth
// on resource-constrained devices (~380KB heap). TOC anchors bypass this cap.
constexpr size_t MAX_ANCHORS_PER_CHAPTER = 1024;

// Reuse serializable PageLine/PageHorizontalRule elements for a small grid.
constexpr int16_t TABLE_CELL_HORIZONTAL_PADDING = 4;
constexpr int16_t TABLE_ROW_SEPARATOR_GAP = 4;
constexpr uint8_t TABLE_ROW_SEPARATOR_THICKNESS = 1;
constexpr int16_t TABLE_MIN_CELL_WIDTH_LINE_HEIGHTS = 3;

constexpr const char* HEADER_TAGS[] = {"h1", "h2", "h3", "h4", "h5", "h6"};
constexpr const char* BLOCK_TAGS[] = {"p", "li", "div", "br", "blockquote", "ul", "ol", "pre"};
constexpr const char* BOLD_TAGS[] = {"b", "strong"};
constexpr const char* ITALIC_TAGS[] = {"i", "em"};
constexpr const char* UNDERLINE_TAGS[] = {"u", "ins"};
constexpr const char* LINETHROUGH_TAGS[] = {"del", "s", "strike"};
constexpr const char* IMAGE_TAGS[] = {"img", "image"};

// <pre> outline. The book's own pre padding/margins are replaced: they are sized for a
// shaded browser box and leave large blank bands on a page with no background.
constexpr uint8_t PRE_BOX_THICKNESS = 1;

bool isWhitespace(const char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; }

// Byte length of a breakable Unicode space at s[i] (U+2000-U+2006, U+2008-U+200A, U+205F),
// or 0. These separate words like an ASCII space; fonts carry no glyph for them.
// U+2007 (figure space) is no-break and goes through the U+202F path instead.
int unicodeSpaceLen(const char* s, const int i, const int len) {
  if (i + 2 >= len || static_cast<uint8_t>(s[i]) != 0xE2) return 0;
  const auto b1 = static_cast<uint8_t>(s[i + 1]);
  const auto b2 = static_cast<uint8_t>(s[i + 2]);
  if (b1 == 0x80 && b2 >= 0x80 && b2 <= 0x8A && b2 != 0x87) return 3;
  if (b1 == 0x81 && b2 == 0x9F) return 3;
  return 0;
}

std::string trimAndNormalize(const std::string& str) {
  if (str.empty()) return "";
  size_t start = 0;
  while (start < str.size() && isWhitespace(str[start])) {
    start++;
  }
  if (start == str.size()) return "";
  size_t end = str.size() - 1;
  while (end > start && isWhitespace(str[end])) {
    end--;
  }
  std::string result;
  result.reserve(end - start + 1);
  bool inSpace = false;
  for (size_t i = start; i <= end; i++) {
    if (isWhitespace(str[i])) {
      if (!inSpace) {
        result.push_back(' ');
        inSpace = true;
      }
    } else {
      result.push_back(str[i]);
      inSpace = false;
    }
  }
  return result;
}

bool matches(const char* tag_name, const char* const* possible_tags, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (strcmp(tag_name, possible_tags[i]) == 0) {
      return true;
    }
  }
  return false;
}

bool isNonVisibleTextTag(const char* name) { return VisibleTextUtils::isNonVisibleElement(name); }

const char* getAttribute(const XML_Char** atts, const char* attrName) {
  if (!atts) return nullptr;
  for (int i = 0; atts[i]; i += 2) {
    if (strcmp(atts[i], attrName) == 0) return atts[i + 1];
  }
  return nullptr;
}

// True when the space-separated attribute value holds token (epub:type, role).
bool attributeHasToken(const char* value, const char* token) {
  if (!value) return false;
  const size_t len = strlen(token);
  for (const char* p = value; *p;) {
    while (*p == ' ') ++p;
    const char* end = p;
    while (*end && *end != ' ') ++end;
    if (static_cast<size_t>(end - p) == len && strncmp(p, token, len) == 0) return true;
    p = end;
  }
  return false;
}

// Verse, epigraph and subtitle markup keeps the book's alignment under a reader alignment.
bool isNonProseMarkup(const XML_Char** atts) {
  const char* type = getAttribute(atts, "epub:type");
  const char* role = getAttribute(atts, "role");
  return attributeHasToken(type, "verse") || attributeHasToken(type, "epigraph") ||
         attributeHasToken(type, "subtitle") || attributeHasToken(role, "doc-epigraph") ||
         attributeHasToken(role, "doc-subtitle");
}

uint16_t parseTableSpan(const char* value) {
  if (!value || value[0] == '\0') return 1;

  uint32_t span = 0;
  for (const char* current = value; *current != '\0'; ++current) {
    if (*current < '0' || *current > '9') return 1;
    const uint32_t digit = static_cast<uint32_t>(*current - '0');
    if (span > (UINT16_MAX - digit) / 10) return UINT16_MAX;
    span = span * 10 + digit;
  }
  return span == 0 ? UINT16_MAX : static_cast<uint16_t>(span);
}

// Returns true if the HTML element is a purely inline, non-navigable wrapper.
// IDs on these elements are never meaningful navigation targets in epub content.
// Reading-system converters (Kobo KePub, Calibre, etc.) frequently inject thousands
// of such IDs for progress tracking or internal bookkeeping, and recording each one
// as a navigation anchor exhausts the heap on memory-constrained devices.
// Block-level, sectioning, and structural elements are always considered navigable.
bool isNonNavigableInlineElement(const char* name) { return strcmp(name, "span") == 0; }

bool isInternalEpubLink(const char* href) {
  if (!href || href[0] == '\0') return false;
  if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) return false;
  if (strncmp(href, "mailto:", 7) == 0) return false;
  if (strncmp(href, "ftp://", 6) == 0) return false;
  if (strncmp(href, "tel:", 4) == 0) return false;
  if (strncmp(href, "javascript:", 11) == 0) return false;
  return true;
}

bool isHeaderOrBlock(const char* name) {
  return matches(name, HEADER_TAGS, std::size(HEADER_TAGS)) || matches(name, BLOCK_TAGS, std::size(BLOCK_TAGS));
}

bool isTableStructuralTag(const char* name) {
  return strcmp(name, "table") == 0 || strcmp(name, "tr") == 0 || strcmp(name, "td") == 0 || strcmp(name, "th") == 0;
}

namespace {
bool hasPositiveLength(const bool defined, const CssLength& length) { return defined && length.value > 0.0f; }
// The chapter's body font, from a scan of its first bytes before layout: the family on html/body,
// else the family carrying most plain paragraph text. "Ignore Body Font" keeps it in the reader font.
constexpr size_t BODY_FONT_SCAN_BYTES = 64 * 1024;

class BodyFontProbe {
  static constexpr size_t MAX_DEPTH = 24;
  static constexpr size_t MAX_FAMILIES = 16;
  struct Frame {
    uint32_t family = 0;
    uint32_t paragraphFamily = 0;
    bool centered = false;
    bool inBody = false;
    bool inParagraph = false;
    bool ignored = false;
  };
  struct Usage {
    uint32_t family = 0;
    uint32_t bytes = 0;
  };
  const CssParser& css;
  std::array<Frame, MAX_DEPTH> frames{};
  std::array<Usage, MAX_FAMILIES> usage{};
  size_t depth = 0;
  uint32_t rootFamily = 0;
  bool rootDefined = false;
  std::string classes;
  std::string inlineStyle;

  static void XMLCALL start(void* context, const XML_Char* name, const XML_Char** attrs) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    const size_t index = self.depth++;
    if (index >= MAX_DEPTH) return;
    self.classes.clear();
    self.inlineStyle.clear();
    bool hidden = false;
    for (size_t i = 0; attrs && attrs[i]; i += 2) {
      if (strcmp(attrs[i], "class") == 0) self.classes = attrs[i + 1];
      if (strcmp(attrs[i], "style") == 0) self.inlineStyle = attrs[i + 1];
      if (strcmp(attrs[i], "hidden") == 0) hidden = true;
    }
    CssStyle style = self.css.resolveStyle(name, self.classes);
    if (!self.inlineStyle.empty()) style.applyOver(CssParser::parseInlineStyle(self.inlineStyle));
    Frame& frame = self.frames[index];
    frame = index == 0 ? Frame{} : self.frames[index - 1];
    if (style.defined.fontFamily) frame.family = style.fontFamily;
    if (style.hasTextAlign()) {
      frame.centered = style.textAlign == CssTextAlign::Center || style.textAlign == CssTextAlign::Right;
    }
    const bool root = strcmp(name, "html") == 0 || strcmp(name, "body") == 0;
    if (root && style.defined.fontFamily) {
      self.rootFamily = style.fontFamily;
      self.rootDefined = true;
    }
    if (strcmp(name, "body") == 0) frame.inBody = true;
    frame.ignored = frame.ignored || hidden || style.display == CssDisplay::None ||
                    VisibleTextUtils::isNonVisibleElement(name) || matches(name, HEADER_TAGS, std::size(HEADER_TAGS)) ||
                    strcmp(name, "blockquote") == 0 || strcmp(name, "table") == 0 || strcmp(name, "pre") == 0 ||
                    strcmp(name, "rt") == 0;
    if (strcmp(name, "p") == 0) {
      frame.inParagraph = true;
      frame.paragraphFamily = frame.family;
      frame.ignored = frame.ignored || frame.centered;
    }
  }

  static void XMLCALL entity(void* context, const XML_Char* text, const int length) {
    if (length >= 3 && text[0] == '&' && text[length - 1] == ';') BodyFontProbe::text(context, "x", 1);
  }

  static void XMLCALL end(void* context, const XML_Char*) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    if (self.depth > 0) --self.depth;
  }

  static void XMLCALL text(void* context, const XML_Char* text, const int length) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    if (self.depth == 0 || self.depth > MAX_DEPTH) return;
    const Frame& frame = self.frames[self.depth - 1];
    if (!frame.inBody || !frame.inParagraph || frame.ignored) return;
    uint32_t bytes = 0;
    for (int i = 0; i < length; ++i) {
      if (!isWhitespace(text[i])) ++bytes;
    }
    if (bytes == 0) return;
    for (Usage& candidate : self.usage) {
      if (candidate.bytes == 0 || candidate.family == frame.paragraphFamily) {
        candidate.family = frame.paragraphFamily;
        candidate.bytes += bytes;
        return;
      }
    }
  }

 public:
  explicit BodyFontProbe(const CssParser& css) : css(css) {}

  void attach(XML_Parser parser) {
    XML_SetUserData(parser, this);
    XML_SetElementHandler(parser, start, end);
    XML_SetCharacterDataHandler(parser, text);
    // HTML entities (&nbsp;) a DTD-less chapter uses would otherwise end the scan.
    XML_SetDefaultHandlerExpand(parser, entity);
  }

  uint32_t family() const {
    if (rootDefined) return rootFamily;
    const auto best =
        std::max_element(usage.begin(), usage.end(), [](const Usage& a, const Usage& b) { return a.bytes < b.bytes; });
    return best->family;
  }
};

}  // namespace

void ChapterHtmlSlimParser::applyDirectionToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasDirection()) {
    entry.hasDirection = true;
    entry.direction = css.direction;
  }
}

EpdFontFamily::Style ChapterHtmlSlimParser::fontStyleForTextDecoration(const CssTextDecoration decoration) {
  EpdFontFamily::Style style = EpdFontFamily::REGULAR;
  if ((decoration & CssTextDecoration::Underline) != CssTextDecoration::None) {
    style = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::UNDERLINE);
  }
  if ((decoration & CssTextDecoration::LineThrough) != CssTextDecoration::None) {
    style = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::STRIKETHROUGH);
  }
  return style;
}

void ChapterHtmlSlimParser::applyTextDecorationToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasTextDecoration()) {
    entry.hasTextDecoration = true;
    entry.textDecoration = css.textDecoration;
  }
}

void ChapterHtmlSlimParser::applyVerticalAlignToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (!css.hasVerticalAlign()) return;
  if (css.verticalAlign == CssVerticalAlign::Super) {
    entry.hasSup = true;
    entry.sup = true;
  } else if (css.verticalAlign == CssVerticalAlign::Sub) {
    entry.hasSub = true;
    entry.sub = true;
  }
}

void ChapterHtmlSlimParser::pushTableTextStyleEntry(const CssStyle& cssStyle) {
  if (!cssStyle.hasFontWeight() && !cssStyle.hasFontStyle() && !cssStyle.hasTextDecoration() &&
      !cssStyle.hasDirection() && !cssStyle.hasTextAlign()) {
    return;
  }

  StyleStackEntry entry;
  entry.depth = depth;
  if (cssStyle.hasFontWeight()) {
    entry.hasBold = true;
    entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
  }
  if (cssStyle.hasFontStyle()) {
    entry.hasItalic = true;
    entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
  }
  applyTextDecorationToEntry(entry, cssStyle);
  applyDirectionToEntry(entry, cssStyle);
  entry.setsParagraphDirection = true;
  if (cssStyle.hasTextAlign()) {
    entry.hasTextAlign = true;
    entry.textAlign = cssStyle.textAlign;
  }
  inlineStyleStack.push_back(entry);
  updateEffectiveInlineStyle();
}

void ChapterHtmlSlimParser::pushDecorationStyleEntry(const CssTextDecoration defaultDecoration,
                                                     const CssStyle& cssStyle) {
  StyleStackEntry entry;
  entry.depth = depth;
  entry.hasTextDecoration = true;
  entry.textDecoration = cssStyle.hasTextDecoration() ? cssStyle.textDecoration : defaultDecoration;
  applyCaseAndSizeToEntry(entry, cssStyle, "");
  if (cssStyle.hasFontWeight()) {
    entry.hasBold = true;
    entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
  }
  if (cssStyle.hasFontStyle()) {
    entry.hasItalic = true;
    entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
  }
  applyDirectionToEntry(entry, cssStyle);
  inlineStyleStack.push_back(entry);
  updateEffectiveInlineStyle();
}

// Update effective bold/italic/decorations based on block style and inline style stack
void ChapterHtmlSlimParser::updateEffectiveInlineStyle() {
  // Start with block-level styles
  effectiveBold = currentCssStyle.hasFontWeight() && currentCssStyle.fontWeight == CssFontWeight::Bold;
  effectiveItalic = currentCssStyle.hasFontStyle() && currentCssStyle.fontStyle == CssFontStyle::Italic;
  effectiveTextDecoration =
      currentCssStyle.hasTextDecoration() ? currentCssStyle.textDecoration : CssTextDecoration::None;
  bool paragraphDirectionDefined = false;
  bool paragraphIsRtl = false;
  if (!blockStyleStack.empty()) {
    const auto& blockStyle = blockStyleStack.back();
    paragraphDirectionDefined = blockStyle.directionDefined;
    paragraphIsRtl = blockStyle.isRtl;
  }
  effectiveDirectionDefined = paragraphDirectionDefined;
  effectiveDirection = paragraphIsRtl ? CssTextDirection::Rtl : CssTextDirection::Ltr;
  effectiveTextAlignDefined = currentCssStyle.hasTextAlign();
  effectiveTextAlign = currentCssStyle.textAlign;
  effectiveSup = false;
  effectiveSub = false;
  effectiveTextTransform = currentCssStyle.hasTextTransform() ? currentCssStyle.textTransform : CssTextTransform::None;
  effectiveSmallCaps = embeddedStyle && currentCssStyle.fontVariant == CssFontVariant::SmallCaps;
  effectiveInlineScale = 1.0f;

  // Apply inline style stack in order
  for (const auto& entry : inlineStyleStack) {
    if (entry.hasTextTransform) effectiveTextTransform = entry.textTransform;
    if (entry.hasSmallCaps) effectiveSmallCaps = entry.smallCaps;
    if (entry.fontScale > 0.0f) effectiveInlineScale *= entry.fontScale;
    if (entry.hasBold) {
      effectiveBold = entry.bold;
    }
    if (entry.hasItalic) {
      effectiveItalic = entry.italic;
    }
    // CSS line decorations propagate through descendants; child entries add
    // their own lines but cannot cancel an ancestor's already active line.
    if (entry.hasTextDecoration) {
      effectiveTextDecoration = effectiveTextDecoration | entry.textDecoration;
    }
    if (entry.hasDirection) {
      effectiveDirectionDefined = true;
      effectiveDirection = entry.direction;
      if (entry.setsParagraphDirection) {
        paragraphDirectionDefined = true;
        paragraphIsRtl = entry.direction == CssTextDirection::Rtl;
      }
    }
    if (entry.hasTextAlign) {
      effectiveTextAlignDefined = true;
      effectiveTextAlign = entry.textAlign;
    }
    if (entry.hasSup) {
      effectiveSup = entry.sup;
      if (entry.sup) effectiveSub = false;
    }
    if (entry.hasSub) {
      effectiveSub = entry.sub;
      if (entry.sub) effectiveSup = false;
    }
  }

  // Keep flow direction in the active empty text block. Inline direction remains
  // available for CSS inheritance without replacing the paragraph's base direction.
  if (currentTextBlock && currentTextBlock->isEmpty()) {
    auto& style = currentTextBlock->getBlockStyle();
    style.directionDefined = paragraphDirectionDefined;
    style.isRtl = paragraphIsRtl;
  }
}

void ChapterHtmlSlimParser::flushPendingAnchor() {
  if (pendingAnchorId.empty()) return;

  // If the pending anchor is a TOC chapter boundary, force a page break after the previous
  // block is flushed so the chapter starts on a fresh page.
  if (std::find(tocAnchors.begin(), tocAnchors.end(), pendingAnchorId) != tocAnchors.end()) {
    if (currentPage && !currentPage->elements.empty()) {
      emitCurrentPage();
      completedPageCount++;
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        signalOutOfMemory("flushPendingAnchor: TOC page break");
        return;
      }
      currentPageNextY = 0;
      currentPageVisibleOffsetSet = false;
    }
  } else if (pendingWordAnchorCount < MAX_PENDING_WORD_ANCHORS) {
    // The block it starts is not laid out yet and may open the next page: land on the page of
    // its first line (or image) instead of the page the previous block ended on.
    auto& slot = pendingWordAnchors[pendingWordAnchorCount++];
    slot.id = std::move(pendingAnchorId);
    slot.wordIndex = 0;
    pendingAnchorId.clear();
    return;
  }

  // Record deferred anchor after previous block is flushed (and any TOC page break)
  anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
  pendingAnchorId.clear();
}

void ChapterHtmlSlimParser::placeWordAnchorsOnCurrentPage() {
  for (uint8_t i = 0; i < pendingWordAnchorCount; i++) {
    anchorData.push_back({std::move(pendingWordAnchors[i].id), static_cast<uint16_t>(completedPageCount)});
    pendingWordAnchors[i].id.clear();
  }
  pendingWordAnchorCount = 0;
}

bool ChapterHtmlSlimParser::isTocAnchor(const std::string& id) const {
  return std::find(tocAnchors.begin(), tocAnchors.end(), id) != tocAnchors.end();
}

// Glyphs of the page's last text line, which can reach below its spacing; 0 if no line ends the page.
// Non-text content placed after text starts at or below this, applied before its page-fit check.
int ChapterHtmlSlimParser::lastLineGlyphBottom() const {
  if (!currentPage || currentPage->elements.empty()) return 0;
  const PageElement& last = *currentPage->elements.back();
  if (last.getTag() != TAG_PageLine) return 0;
  const TextBlock& line = *static_cast<const PageLine&>(last).getBlock();
  const int lineFont = line.blockFontId(fontId);
  return last.yPos + renderer.getLineHeight(lineFont) + line.getRubyShift(renderer.getFontAscenderSize(lineFont));
}

bool ChapterHtmlSlimParser::anchorCapReached() const {
  return anchorData.size() + pendingWordAnchorCount + pendingRowAnchorCount >= MAX_ANCHORS_PER_CHAPTER;
}

void ChapterHtmlSlimParser::placeInlineAnchor(std::string id) {
  if (id.empty()) return;
  if (anchorCapReached()) {
    anchorStats.capped++;
    return;
  }
  if (tableDepth >= 1 && insideTableCell && !tableRowStacked) {
    queueRowAnchor(std::move(id));
    return;
  }
  if (!currentTextBlock || pendingWordAnchorCount >= MAX_PENDING_WORD_ANCHORS) {
    if (currentTextBlock) anchorStats.poolFull++;
    if (!pendingAnchorId.empty()) flushPendingAnchor();
    pendingAnchorId = std::move(id);
    return;
  }
  // The word in the part-word buffer (if any) becomes index size(), so this names the word the
  // marker sits in or before.
  auto& slot = pendingWordAnchors[pendingWordAnchorCount++];
  slot.id = std::move(id);
  slot.wordIndex = wordsExtractedInBlock + static_cast<int>(currentTextBlock->size());
  anchorStats.inlineAnchors++;
}

void ChapterHtmlSlimParser::queueRowAnchor(std::string id) {
  if (pendingRowAnchorCount >= MAX_PENDING_ROW_ANCHORS) {
    anchorStats.poolFull++;
    anchorData.push_back({std::move(id), static_cast<uint16_t>(completedPageCount)});
    return;
  }
  pendingRowAnchors[pendingRowAnchorCount++] = std::move(id);
  anchorStats.rowAnchors++;
}

// A row laid out as stacked blocks: its anchors land on the page of the next line laid out (the
// row's first), after any page break that line takes.
void ChapterHtmlSlimParser::deferRowAnchorsToNextLine() {
  for (uint8_t i = 0; i < pendingRowAnchorCount; i++) {
    if (pendingWordAnchorCount < MAX_PENDING_WORD_ANCHORS) {
      auto& slot = pendingWordAnchors[pendingWordAnchorCount++];
      slot.id = std::move(pendingRowAnchors[i]);
      slot.wordIndex = 0;
    } else {
      anchorStats.poolFull++;
      anchorData.push_back({std::move(pendingRowAnchors[i]), static_cast<uint16_t>(completedPageCount)});
    }
    pendingRowAnchors[i].clear();
  }
  pendingRowAnchorCount = 0;
}

void ChapterHtmlSlimParser::flushRowAnchors() {
  for (uint8_t i = 0; i < pendingRowAnchorCount; i++) {
    anchorData.push_back({std::move(pendingRowAnchors[i]), static_cast<uint16_t>(completedPageCount)});
    pendingRowAnchors[i].clear();
  }
  pendingRowAnchorCount = 0;
}

// Called by addLineToPage once the line is on currentPage and counted in wordsExtractedInBlock.
void ChapterHtmlSlimParser::resolveWordAnchors() {
  uint8_t kept = 0;
  for (uint8_t i = 0; i < pendingWordAnchorCount; i++) {
    auto& slot = pendingWordAnchors[i];
    if (slot.wordIndex < wordsExtractedInBlock) {
      anchorData.push_back({std::move(slot.id), static_cast<uint16_t>(completedPageCount)});
      slot.id.clear();
    } else {
      if (kept != i) pendingWordAnchors[kept] = std::move(slot);
      kept++;
    }
  }
  pendingWordAnchorCount = kept;
}

// A marker after its block's last word belongs to whatever comes next: index 0 resolves on the
// next laid-out line, after any page break that line takes.
void ChapterHtmlSlimParser::carryWordAnchorsToNextBlock() {
  if (splittingTableCell) return;
  for (uint8_t i = 0; i < pendingWordAnchorCount; i++) {
    if (pendingWordAnchors[i].wordIndex != 0) anchorStats.carried++;
    pendingWordAnchors[i].wordIndex = 0;
  }
}

void ChapterHtmlSlimParser::flushAllPendingAnchors(const uint16_t page) {
  for (uint8_t i = 0; i < pendingWordAnchorCount; i++) {
    anchorData.push_back({std::move(pendingWordAnchors[i].id), page});
    pendingWordAnchors[i].id.clear();
  }
  pendingWordAnchorCount = 0;
  for (uint8_t i = 0; i < pendingRowAnchorCount; i++) {
    anchorData.push_back({std::move(pendingRowAnchors[i]), page});
    pendingRowAnchors[i].clear();
  }
  pendingRowAnchorCount = 0;
  if (!pendingAnchorId.empty()) {
    anchorData.push_back({std::move(pendingAnchorId), page});
    pendingAnchorId.clear();
  }
}

void ChapterHtmlSlimParser::setCurrentPageVisibleOffset(const uint32_t offset) {
  if (currentPageVisibleOffsetSet) return;
  // The first page always begins at the start of the body, even when the XHTML
  // contains leading formatting whitespace before its first rendered word.
  currentPageVisibleOffset = completedPageCount == 0 ? 0 : offset;
  currentPageVisibleOffsetSet = true;
}

void ChapterHtmlSlimParser::breakInlineWord() {
  if (partWordBufferIndex > 0) flushPartWordBuffer();
  nextWordContinues = false;
}

// flush the contents of partWordBuffer to currentTextBlock
namespace {
bool isDropCapPunctuation(uint32_t cp);

bool endsCapitalizePending(const uint32_t cp) {
  return cp != ' ' && !isDropCapPunctuation(cp) && !utf8IsCombiningMark(cp);
}

// text-transform on a NUL-terminated word, in place; returns its new length. Each codepoint maps
// to one codepoint no longer in UTF-8, so the word never grows and codepoint offsets hold.
// capitalizePending is set at whitespace and block starts and carries across the pieces of one
// word: the first non-punctuation character ends it.
int applyTextTransform(char* word, const CssTextTransform transform, bool& capitalizePending) {
  const auto* in = reinterpret_cast<const unsigned char*>(word);
  char* out = word;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&in))) {
    uint32_t mapped = cp;
    if (transform == CssTextTransform::Uppercase || (transform == CssTextTransform::Capitalize && capitalizePending)) {
      mapped = utf8ToUpper(cp);
    } else if (transform == CssTextTransform::Lowercase) {
      mapped = utf8ToLower(cp);
    }
    if (endsCapitalizePending(cp)) capitalizePending = false;
    // Writing never overtakes reading: mapped encodes no longer than cp.
    char enc[4];
    int n;
    if (mapped < 0x80) {
      enc[0] = static_cast<char>(mapped);
      n = 1;
    } else if (mapped < 0x800) {
      enc[0] = static_cast<char>(0xC0 | (mapped >> 6));
      enc[1] = static_cast<char>(0x80 | (mapped & 0x3F));
      n = 2;
    } else if (mapped < 0x10000) {
      enc[0] = static_cast<char>(0xE0 | (mapped >> 12));
      enc[1] = static_cast<char>(0x80 | ((mapped >> 6) & 0x3F));
      enc[2] = static_cast<char>(0x80 | (mapped & 0x3F));
      n = 3;
    } else {
      enc[0] = static_cast<char>(0xF0 | (mapped >> 18));
      enc[1] = static_cast<char>(0x80 | ((mapped >> 12) & 0x3F));
      enc[2] = static_cast<char>(0x80 | ((mapped >> 6) & 0x3F));
      enc[3] = static_cast<char>(0x80 | (mapped & 0x3F));
      n = 4;
    }
    memcpy(out, enc, static_cast<size_t>(n));
    out += n;
  }
  *out = '\0';
  return static_cast<int>(out - word);
}

void advanceCapitalizePending(const char* word, bool& capitalizePending) {
  const auto* in = reinterpret_cast<const unsigned char*>(word);
  uint32_t cp;
  while (capitalizePending && (cp = utf8NextCodepoint(&in))) {
    if (endsCapitalizePending(cp)) capitalizePending = false;
  }
}
}  // namespace

void ChapterHtmlSlimParser::flushPartWordBuffer() {
  // A table cell can flush with no block open; drop the pending part-word rather
  // than carry it into the next cell. Ordered before the soft flush, which is
  // itself a no-op without a block, so nothing is lost by guarding first.
  if (!currentTextBlock) {
    partWordBufferIndex = 0;
    nextWordContinues = false;
    return;
  }

  flushLongTextBlockIfNeeded();

  // Determine font style from depth-based tracking and CSS effective style
  const bool isBold = boldUntilDepth < depth || effectiveBold;
  const bool isItalic = italicUntilDepth < depth || effectiveItalic;

  // Combine style flags using bitwise OR
  EpdFontFamily::Style fontStyle = EpdFontFamily::REGULAR;
  if (isBold) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::BOLD);
  }
  if (isItalic) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::ITALIC);
  }
  fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | fontStyleForTextDecoration(effectiveTextDecoration));
  if (effectiveSup) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUP);
  } else if (effectiveSub) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUB);
  }

  // flush the buffer
  partWordBuffer[partWordBufferIndex] = '\0';
  if (effectiveTextTransform != CssTextTransform::None) {
    partWordBufferIndex = applyTextTransform(partWordBuffer, effectiveTextTransform, capitalizePending);
  } else if (capitalizePending) {
    advanceCapitalizePending(partWordBuffer, capitalizePending);
  }
  const size_t wordBytes = static_cast<size_t>(partWordBufferIndex);
  if (insideTableCell && !tableRowStacked && tableCellTextBytes + wordBytes > MAX_GRID_TABLE_CELL_BYTES) {
    fallbackTableRowToStacked();
  }

  uint8_t linkId = 0;
  if (insideFootnoteLink) {
    if (!currentTextBlock->linkTargetMatches(currentFootnoteLinkId, currentFootnote.href)) {
      currentFootnoteLinkId = currentTextBlock->addLinkTarget(currentFootnote.href);
    }
    linkId = currentFootnoteLinkId;
  }
  const uint8_t wordSize = inlineWordSize();
  if (wordSize != 0) currentTextBlock->setSectionFontId(fontId);
  currentTextBlock->addWord(partWordBuffer, fontStyle, false, nextWordContinues, partWordVisibleOffset, linkId,
                            wordSize);
  if (insideTableCell && !tableRowStacked) {
    tableCellTextBytes += wordBytes;
    if (currentTextBlock->size() > MAX_GRID_TABLE_CELL_WORDS) {
      fallbackTableRowToStacked();
    }
  }
  partWordBufferIndex = 0;
  nextWordContinues = false;
  listItemBulletOnly = false;
}

bool ChapterHtmlSlimParser::replaceLinkIconWithMarker(void* userData) {
  // Only a link with nothing in it yet: an icon beside the link's text is decoration.
  if (!insideFootnoteLink || currentFootnoteLinkId == 0 || currentFootnoteLinkTextLen > 0 || partWordBufferIndex > 0) {
    return false;
  }
  char marker[12];
  const int len = snprintf(marker, sizeof(marker), "[%d]", ++imageNoteCounter);
  if (len <= 0) return false;
  // As if the book had written it: characterData lays it out and records it as the link's label.
  syntheticCharacterData = true;
  characterData(userData, marker, len);
  syntheticCharacterData = false;
  SdDebugLog::log("EHP", "link icon -> marker %s href=%.48s", marker, currentFootnote.href);
  return true;
}

void ChapterHtmlSlimParser::flushLongTextBlockIfNeeded() {
  if (!currentTextBlock) {
    return;
  }
  // Never split a ruby group across a flush: setRubyGroupAt() marks the base run with
  // RUBY_CONTINUE relative to the group's first word, and a flush ends the block between
  // them, stranding the continuation with no base. Gates BOTH triggers below (the static
  // cap and the low-heap probe) — a ruby group is a handful of words, so deferring the
  // heap-adaptive flush until </ruby> is bounded.
  if (inRuby) {
    return;
  }
  // Keep token growth bounded: CSS-heavy spans can fragment text into many tiny words, so flush
  // earlier when embedded CSS is active. The "exclude last line" behavior preserves paragraph flow
  // across chunks. Thresholds lowered from upstream (750 / 320): words/rubyTexts are std::deque
  // (chunked ~512 B nodes, no large contiguous realloc, so peak memory is bounded), but a smaller
  // per-block transient still keeps the layout scratch light on a tight heap.
  const size_t blockWordCount = currentTextBlock->size();
  const size_t softFlushThreshold = embeddedStyle ? TEXT_BLOCK_SOFT_FLUSH_WORDS_WITH_CSS : TEXT_BLOCK_SOFT_FLUSH_WORDS;
  // Memory-adaptive early flush (see constants above): below the static cap, flush anyway when the
  // largest contiguous free block can't comfortably hold this block's estimated layout transient.
  // Cheap check — one heap query, only when the block is already non-trivial.
  bool lowHeapFlush = false;
  if (blockWordCount > softFlushThreshold) {
    lowHeapFlush = false;  // over the static cap: normal flush below, no need to probe the heap
  } else if (blockWordCount >= LAYOUT_MIN_ADAPTIVE_WORDS) {
    const size_t estLayoutBytes = blockWordCount * LAYOUT_BYTES_PER_WORD;
    const size_t largest8 = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    lowHeapFlush = largest8 < estLayoutBytes + LAYOUT_HEAP_RESERVE;
  }
  if (blockWordCount <= softFlushThreshold && !lowHeapFlush) {
    return;
  }

  LOG_DBG("EHP", "Text block soft flush (%u words, lowHeap=%d)", static_cast<unsigned>(blockWordCount), lowHeapFlush);
  // Untethered: log the layout peak (word count at flush) against the current largest block. This is
  // the transient that overflows the heap wall on big chapters; watching words vs largest8 across
  // builds shows how much headroom the soft-flush cap is buying.
  SdDebugLog::log("EHP", "soft-flush words=%u free=%u largest8=%u", (unsigned)blockWordCount,
                  (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  const int horizontalInset = currentTextBlock->getBlockStyle().totalHorizontalInset();
  const uint16_t effectiveWidth =
      (horizontalInset < viewportWidth) ? static_cast<uint16_t>(viewportWidth - horizontalInset) : viewportWidth;
  const size_t wordsBeforeFlush = currentTextBlock->size();
  // The flush keeps the paragraph's last line back, so nothing here can be its lone last line.
  if (!currentTextBlock->firstLineEmitted()) applyPendingPageBreak();
  layoutParagraph = insideTableCell ? nullptr : currentTextBlock.get();
  layoutBlockLines(effectiveWidth, false);
  layoutParagraph = nullptr;
  if (insideTableCell) shiftTableCellBreaks(wordsBeforeFlush - currentTextBlock->size());
  // A dropped word means the arena could not allocate. Route it through the existing
  // out-of-heap path so the build is abandoned rather than committing a cache whose text
  // has holes in it.
  if (currentTextBlock->hadDroppedWords()) signalOutOfMemory("layout: word arena");
}

// start a new text block if needed
void ChapterHtmlSlimParser::startNewTextBlock(const BlockStyle& blockStyle) {
  nextWordContinues = false;  // New block = new paragraph, no continuation
  capitalizePending = true;
  const bool deferredBrGap = brGapDeferred;
  brGapDeferred = false;
  if (currentTextBlock) {
    // already have a text block running and it is empty - just reuse it
    if (currentTextBlock->isEmpty()) {
      // The reused block may have been created on the other side of a heading boundary.
      currentTextBlock->setHyphenationEnabled(blockHyphenationEnabled());
      // The stack accumulates horizontal margins and text properties from ancestors.
      // Vertical margins are per-element and not inherited through the stack, but
      // container elements deposit their vertical margins on the empty block when they
      // open. Merge those into the new style so the first child in a container inherits
      // the container's vertical spacing.
      const auto style = currentTextBlock->getBlockStyle();
      BlockStyle incoming = blockStyle;
      if (style.fromBrElement) {
        // The empty block was created by a <br> section separator. Inject a full line of
        // blank space before the following paragraph so the scene/section break is visible.
        // This only fires when the <br> block stayed empty (i.e. no inline text was added).
        const int16_t lineHeight = static_cast<int16_t>(renderer.getLineHeight(fontId, lineCompression));
        incoming.marginTop = static_cast<int16_t>(incoming.marginTop + lineHeight);
        if (deferredBrGap) {
          incoming.marginTop = static_cast<int16_t>(incoming.marginTop + paragraphGapPx(lineHeight, paragraphSpacing));
        }
      }

      currentTextBlock->setBlockStyle(style.getCombinedBlockStyle(incoming, BlockStyle::CombineAxis::Vertical));
      if (insidePre()) currentTextBlock->setPreformatted(0);

      flushPendingAnchor();
      return;
    }

    // <li> added a bullet as the first word, making the block non-empty. When a nested
    // block-level child (<p>, <div>, etc.) opens, reuse the block instead of flushing
    // the bullet to its own line. The bullet stays inline with the child's text.
    if (listItemBulletOnly) {
      const auto style = currentTextBlock->getBlockStyle();
      currentTextBlock->setBlockStyle(style.getCombinedBlockStyle(blockStyle, BlockStyle::CombineAxis::Vertical));
      listItemBulletOnly = false;
      flushPendingAnchor();
      return;
    }

    makePages();
  }
  // If the pending anchor is a TOC chapter boundary, force a page break after the previous
  // block is flushed so the chapter starts on a fresh page.
  flushPendingAnchor();
  dropCap.firstLetterPending = false;
  currentTextBlock.reset(
      new (std::nothrow) ParsedText(paragraphSpacing != 0, blockHyphenationEnabled(), focusReadingEnabled, blockStyle));
  if (!currentTextBlock) {
    signalOutOfMemory("startNewTextBlock: ParsedText");
    return;
  }
  if (insidePre()) currentTextBlock->setPreformatted(0);
  wordsExtractedInBlock = 0;
  listItemBulletOnly = false;
}

// A newline inside <pre> ends the line: the next line is a new block with no container
// margins and no paragraph gap. Extra newlines become blank lines.
void ChapterHtmlSlimParser::breakPreLine() {
  if (partWordBufferIndex > 0) flushPartWordBuffer();
  BlockStyle lineStyle = blockStyleStack.back().withoutTop().withoutBottom();
  if (prePendingNewlines > 1) {
    const int lineHeight = renderer.getLineHeight(fontId, lineCompression);
    lineStyle.marginTop = static_cast<int16_t>(lineHeight * (prePendingNewlines - 1));
  }
  prePendingNewlines = 0;
  suppressParagraphGap = true;
  startNewTextBlock(lineStyle);
  suppressParagraphGap = false;
}

// Outline the <pre> lines placed on the current page.
void ChapterHtmlSlimParser::emitPreBox() {
  if (preBoxTop < 0 || !currentPage) return;
  const int bottom = std::min<int>(preBoxBottom + preBoxPadV, viewportHeight);
  const int height = bottom - preBoxTop;
  const int16_t top = preBoxTop;
  preBoxTop = -1;
  if (height <= 0 || preBoxWidth <= 0) return;
  auto box = std::shared_ptr<PageBox>(new (std::nothrow) PageBox(
      static_cast<uint16_t>(preBoxWidth), static_cast<uint16_t>(height), PRE_BOX_THICKNESS, preBoxX, top));
  if (!box) {
    LOG_ERR("EHP", "OOM: pre box");
    return;
  }
  currentPage->elements.push_back(box);
}

void ChapterHtmlSlimParser::emitHorizontalRule(const BlockStyle& blockStyle) {
  if (partWordBufferIndex > 0) {
    flushPartWordBuffer();
  }

  if (currentTextBlock) {
    const BlockStyle parentBlockStyle = currentTextBlock->getBlockStyle();
    startNewTextBlock(parentBlockStyle);
  }

  if (!currentPage) {
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      LOG_ERR("EHP", "Failed to create page for horizontal rule");
      return;
    }
    currentPageNextY = 0;
  }

  const int16_t lineHeight = static_cast<int16_t>(renderer.getLineHeight(fontId, lineCompression));
  const int16_t defaultVerticalSpacing = static_cast<int16_t>(lineHeight / 2);
  const int16_t topSpacing =
      static_cast<int16_t>((blockStyle.marginTop > 0 ? blockStyle.marginTop : defaultVerticalSpacing) +
                           (blockStyle.paddingTop > 0 ? blockStyle.paddingTop : 0));
  const int16_t bottomSpacing =
      static_cast<int16_t>((blockStyle.marginBottom > 0 ? blockStyle.marginBottom : defaultVerticalSpacing) +
                           (blockStyle.paddingBottom > 0 ? blockStyle.paddingBottom : 0));
  constexpr uint8_t ruleThickness = 2;
  const int16_t availableWidth =
      std::max<int16_t>(1, static_cast<int16_t>(viewportWidth - blockStyle.totalHorizontalInset()));
  const int16_t width = std::max<int16_t>(1, static_cast<int16_t>(availableWidth / 4));
  const int16_t xPos = static_cast<int16_t>(blockStyle.leftInset() + ((availableWidth - width) / 2));
  const int clearTopSpacing = std::max<int>(topSpacing, lastLineGlyphBottom() - currentPageNextY);
  const int16_t totalHeight = static_cast<int16_t>(clearTopSpacing + ruleThickness + bottomSpacing);

  if (!currentPage->elements.empty() && currentPageNextY + totalHeight > viewportHeight) {
    setCurrentPageVisibleOffset(visibleTextOffset);
    emitCurrentPage();
    completedPageCount++;
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      LOG_ERR("EHP", "Failed to create page after horizontal-rule page break");
      return;
    }
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }

  // The rule starts below the previous line's glyphs; its top spacing can cover them.
  currentPageNextY += std::max<int>(topSpacing, lastLineGlyphBottom() - currentPageNextY);

  auto pageRule = std::shared_ptr<PageHorizontalRule>(
      new (std::nothrow) PageHorizontalRule(width, ruleThickness, xPos, currentPageNextY));
  if (!pageRule) {
    LOG_ERR("EHP", "Failed to create PageHorizontalRule");
    return;
  }
  currentPage->elements.push_back(pageRule);
  noteContent(currentPageNextY, currentPageNextY + ruleThickness);
  setCurrentPageVisibleOffset(visibleTextOffset);
  currentPageNextY = static_cast<int16_t>(currentPageNextY + ruleThickness + bottomSpacing);
  if (!currentTextBlock || currentTextBlock->isEmpty()) placeWordAnchorsOnCurrentPage();

  if (!pendingAnchorId.empty()) {
    anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
    pendingAnchorId.clear();
  }
}

void ChapterHtmlSlimParser::fallbackTableRowToStacked() {
  if (tableRowStacked) {
    return;
  }

  auto activeCell = std::move(currentTextBlock);
  tableRowStacked = true;
  deferRowAnchorsToNextLine();  // onto the first stacked cell's first line

  for (size_t column = 0; column < tableRowCells.size(); ++column) {
    auto& cell = tableRowCells[column];
    if (cell && !cell->isEmpty()) makeCellPages(std::move(cell), tableRowCellLangs[column]);
  }
  tableRowCells.clear();
  currentTextBlock = std::move(activeCell);
  wordsExtractedInBlock = 0;
}

void ChapterHtmlSlimParser::noteTableCellBreak() {
  if (!currentTextBlock) return;
  const size_t at = currentTextBlock->size();
  if (at == 0 || at > UINT16_MAX) return;
  if (cellBreaks.count < CellBreaks::MAX_BREAKS &&
      (cellBreaks.count == 0 || cellBreaks.at[cellBreaks.count - 1] < at)) {
    cellBreaks.at[cellBreaks.count++] = static_cast<uint16_t>(at);
  }
  if (tableRowCellIndex != 1 || tableCellBreakCount >= MAX_TABLE_CELL_BREAKS) return;
  if (tableCellBreakCount > 0 && tableCellBreaks[tableCellBreakCount - 1] >= at) return;
  tableCellBreaks[tableCellBreakCount++] = static_cast<uint16_t>(at);
}

// A soft flush laid out (and consumed) the cell's first words: keep the breaks pointing at the
// same words, dropping the ones already behind the flushed lines.
void ChapterHtmlSlimParser::shiftTableCellBreaks(const size_t consumed) {
  if (consumed != 0 && cellLang.any()) {
    // The flushed words were laid out in the language they had; the rest keep theirs.
    CellLangRuns shifted;
    shifted.startsOther = cellLang.otherAt(consumed);
    for (uint8_t i = 0; i < cellLang.count; i++) {
      if (cellLang.at[i] > consumed) shifted.at[shifted.count++] = static_cast<uint16_t>(cellLang.at[i] - consumed);
    }
    cellLang = shifted;
  }
  if (consumed != 0) {
    uint8_t keptBreaks = 0;
    for (uint8_t i = 0; i < cellBreaks.count; i++) {
      if (cellBreaks.at[i] > consumed) cellBreaks.at[keptBreaks++] = static_cast<uint16_t>(cellBreaks.at[i] - consumed);
    }
    cellBreaks.count = keptBreaks;
  }
  if (consumed == 0 || tableCellBreakCount == 0) return;
  uint8_t kept = 0;
  for (uint8_t i = 0; i < tableCellBreakCount; i++) {
    if (tableCellBreaks[i] > consumed) tableCellBreaks[kept++] = static_cast<uint16_t>(tableCellBreaks[i] - consumed);
  }
  tableCellBreakCount = kept;
}

// A second cell opened: the row is multi-column after all, so the held first cell renders as one
// block, exactly as it did before cell breaks existed.
void ChapterHtmlSlimParser::emitPendingFirstCellJoined() {
  tableCellBreakCount = 0;
  if (!pendingFirstCell) return;
  makeCellPages(std::move(pendingFirstCell), pendingFirstCellLang);
  currentTextBlock.reset();
}

// The row ended with only this cell: lay it out one paragraph per recorded break. Each piece is
// cut off the front just before it is laid out, so at most one extra word chunk is alive. On OOM
// the remainder stays one block.
void ChapterHtmlSlimParser::emitTableCellParagraphs(std::unique_ptr<ParsedText> cell, const CellLangRuns& runs) {
  auto outer = std::move(currentTextBlock);  // e.g. a caption block still open around the row
  currentTextBlock = std::move(cell);
  wordsExtractedInBlock = 0;  // cumulative across the pieces, so footnote word indices still match
  size_t taken = 0;
  splittingTableCell = true;  // anchors past a piece belong to a later piece, not the next block
  for (uint8_t i = 0; i < tableCellBreakCount && currentTextBlock; i++) {
    const size_t at = tableCellBreaks[i];
    if (at <= taken) continue;
    auto piece = currentTextBlock->takePrefix(at - taken);
    if (!piece) break;
    if (runs.any()) applyPieceLanguage(*piece, runs.otherAt(taken));
    auto rest = std::move(currentTextBlock);
    currentTextBlock = std::move(piece);
    makePages();
    currentTextBlock = std::move(rest);
    taken = at;
  }
  splittingTableCell = false;
  tableCellBreakCount = 0;
  if (currentTextBlock && !currentTextBlock->isEmpty()) {
    if (runs.any()) applyPieceLanguage(*currentTextBlock, runs.otherAt(taken));
    makePages();
  }
  currentTextBlock = std::move(outer);
}

void ChapterHtmlSlimParser::beginCellLanguage(const char* cellLangAttr) {
  cellLang = CellLangRuns{};
  cellLangDepth = 0;
  cellLangOverflow = 0;
  if (!cellLanguagesOn()) return;
  const uint16_t code = OtherLanguage::code(cellLangAttr);
  const bool other = code != 0 ? code != bookLanguage : (!blockStyleStack.empty() && blockStyleStack.back().otherLang);
  cellLangStack[0] = other;
  cellLangDepth = 1;
  cellLang.startsOther = other;
}

void ChapterHtmlSlimParser::noteCellLanguage(const bool other) {
  const size_t at = currentTextBlock ? currentTextBlock->size() : 0;
  const bool current = cellLang.otherAt(at);
  if (other == current) return;
  if (at == 0) {
    cellLang.startsOther = other;  // nothing laid down yet in the old language
    return;
  }
  if (cellLang.count > 0 && cellLang.at[cellLang.count - 1] == at) {
    cellLang.count--;  // flipped back before any word: the earlier flip never happened
    return;
  }
  if (cellLang.count < CellLangRuns::MAX_FLIPS && at <= UINT16_MAX) {
    cellLang.at[cellLang.count++] = static_cast<uint16_t>(at);
  }
}

void ChapterHtmlSlimParser::openCellBlockLanguage(const char* lang) {
  if (cellLangDepth == 0) return;  // off, or no cell
  if (cellLangDepth >= MAX_CELL_LANG_DEPTH) {
    cellLangOverflow++;
    return;
  }
  const uint16_t code = OtherLanguage::code(lang);
  const bool other = code != 0 ? code != bookLanguage : cellLangStack[cellLangDepth - 1];
  cellLangStack[cellLangDepth++] = other;
  noteCellLanguage(other);
}

void ChapterHtmlSlimParser::closeCellBlockLanguage() {
  if (cellLangOverflow > 0) {
    cellLangOverflow--;
    return;
  }
  if (cellLangDepth <= 1) return;  // the cell's own level closes with the cell
  cellLangDepth--;
  noteCellLanguage(cellLangStack[cellLangDepth - 1]);
}

void ChapterHtmlSlimParser::applyPieceLanguage(ParsedText& piece, const bool other) const {
  BlockStyle& style = piece.getBlockStyle();
  style.otherLang = other;
  style.otherLangDefined = true;
  style.langOther = other;  // a piece cut from a cell that layoutFontFor already marked
  // Table cells take no CSS size, so the other language is the setting's share of the reader size.
  style.fontScale = other ? static_cast<float>(otherLangPercent) / 100.0f : 1.0f;
  style.fontScaleDefined = other;
}

void ChapterHtmlSlimParser::makeCellPages(std::unique_ptr<ParsedText> cell, const CellLangRuns& runs) {
  auto outer = std::move(currentTextBlock);
  currentTextBlock = std::move(cell);
  wordsExtractedInBlock = 0;  // cumulative across the pieces, as in emitTableCellParagraphs
  size_t taken = 0;
  splittingTableCell = true;
  for (uint8_t i = 0; i < runs.count && currentTextBlock; i++) {
    const size_t at = runs.at[i];
    if (at <= taken) continue;
    auto piece = currentTextBlock->takePrefix(at - taken);
    if (!piece) break;
    applyPieceLanguage(*piece, runs.otherAt(taken));
    auto rest = std::move(currentTextBlock);
    currentTextBlock = std::move(piece);
    makePages();
    currentTextBlock = std::move(rest);
    taken = at;
  }
  splittingTableCell = false;
  if (currentTextBlock && !currentTextBlock->isEmpty()) {
    if (runs.any()) applyPieceLanguage(*currentTextBlock, runs.otherAt(taken));
    makePages();
  }
  currentTextBlock = std::move(outer);
}

void ChapterHtmlSlimParser::closeTableCell() {
  if (!insideTableCell) {
    return;
  }
  insideTableCell = false;

  if (!currentTextBlock) {
    return;
  }

  if (!tableRowStacked &&
      (tableRowCells.size() >= MAX_GRID_TABLE_COLUMNS || currentTextBlock->size() > MAX_GRID_TABLE_CELL_WORDS)) {
    fallbackTableRowToStacked();
  }

  if (tableRowStacked) {
    if (tableRowCellIndex == 1 && tableCellBreakCount > 0 && !currentTextBlock->isEmpty()) {
      pendingFirstCell = std::move(currentTextBlock);  // resolved by the next cell or the row end
      pendingFirstCellLang = cellLang;
      return;
    }
    wordsExtractedInBlock = 0;
    if (!currentTextBlock->isEmpty()) {
      makeCellPages(std::move(currentTextBlock), cellLang);
    }
    currentTextBlock.reset();
    return;
  }

  tableRowCellLangs[tableRowCells.size()] = cellLang;
  tableRowCellBreaks[tableRowCells.size()] = cellBreaks;
  tableRowCells.push_back(std::move(currentTextBlock));
}

void ChapterHtmlSlimParser::addTableRowSeparator() {
  // The rule starts below the row's last glyphs.
  const int top = std::max<int>(currentPageNextY, lastLineGlyphBottom());
  if (!currentPage || currentPage->elements.empty() || viewportWidth == 0 ||
      top + TABLE_ROW_SEPARATOR_GAP > viewportHeight) {
    return;
  }

  auto separator = std::shared_ptr<PageHorizontalRule>(
      new (std::nothrow) PageHorizontalRule(viewportWidth, TABLE_ROW_SEPARATOR_THICKNESS, 0, currentPageNextY + 1));
  if (!separator) {
    LOG_ERR("EHP", "OOM: table row separator");
    return;
  }
  if (currentPage->elements.capacity() == currentPage->elements.size()) {
    currentPage->elements.reserve(currentPage->elements.size() + 1);
  }
  currentPage->elements.push_back(std::move(separator));
  currentPageNextY = static_cast<int16_t>(top + TABLE_ROW_SEPARATOR_GAP);
}

// Browser-style auto layout: columns that fit on one line get their natural width, otherwise each
// keeps its widest word and the rest of the row goes to the columns with the most text to wrap.
// A row whose words cannot all fit keeps the equal split. The first grid row's widths are reused
// by later rows with as many columns whose words fit them, so the column edges line up.
// Returns false, locking nothing, when the words cannot fit and the equal split is not allowed.
bool ChapterHtmlSlimParser::sizeTableColumns(const size_t columnCount, const uint16_t equalWidth,
                                             const bool equalSplitAllowed,
                                             std::array<uint16_t, MAX_GRID_TABLE_COLUMNS>& widths) {
  constexpr int padding = TABLE_CELL_HORIZONTAL_PADDING * 2;
  std::array<int, MAX_GRID_TABLE_COLUMNS> minWidths{};
  std::array<int, MAX_GRID_TABLE_COLUMNS> maxWidths{};
  int minTotal = 0;
  int maxTotal = 0;
  for (size_t column = 0; column < columnCount; ++column) {
    widths[column] = equalWidth;
    uint16_t minW = 0;
    uint16_t maxW = 0;
    // Measured as laid out: the other language in its own size, each run on its own lines.
    ParsedText& cell = *tableRowCells[column];
    const CellLangRuns& runs = tableRowCellLangs[column];
    int otherFont = 0;
    if (runs.any()) {
      const BlockStyle saved = cell.getBlockStyle();
      applyPieceLanguage(cell, true);
      otherFont = layoutFontFor(cell);
      cell.getBlockStyle() = saved;
    }
    const CellPieces pieces{&runs, &tableRowCellBreaks[column]};
    cell.measureNaturalWidths(renderer, fontId, characterSpacing, wordSpacingPercent, paragraphIndent, minW, maxW,
                              otherFont, &CellPieces::runAt, &pieces);
    minWidths[column] = std::min<int>(minW + padding, viewportWidth);
    maxWidths[column] = std::min<int>(maxW + padding, viewportWidth);
    minTotal += minWidths[column];
    maxTotal += maxWidths[column];
  }
  if (tableColumnCount == columnCount) {
    bool fits = true;
    for (size_t column = 0; column < columnCount && fits; ++column) {
      fits = minWidths[column] <= tableColumnWidths[column];
    }
    if (fits) {
      std::copy_n(tableColumnWidths.begin(), columnCount, widths.begin());
      return true;
    }
  }
  if ((minTotal > viewportWidth || maxTotal == 0) && !equalSplitAllowed) return false;
  const bool lock = tableColumnCount == 0;
  if (lock) tableColumnCount = static_cast<uint8_t>(columnCount);
  if (minTotal > viewportWidth || maxTotal == 0) {
    if (lock) tableColumnWidths = widths;
    return true;
  }

  const bool allFit = maxTotal <= viewportWidth;
  const int base = allFit ? maxTotal : minTotal;
  const int spread = allFit ? maxTotal : maxTotal - minTotal;
  const int extra = viewportWidth - base;
  int used = 0;
  for (size_t column = 0; column < columnCount; ++column) {
    const int weight = allFit ? maxWidths[column] : maxWidths[column] - minWidths[column];
    const int share = spread > 0 ? static_cast<int>(static_cast<int64_t>(extra) * weight / spread) : 0;
    widths[column] = static_cast<uint16_t>((allFit ? maxWidths[column] : minWidths[column]) + share);
    used += widths[column];
  }
  widths[columnCount - 1] = static_cast<uint16_t>(widths[columnCount - 1] + viewportWidth - used);  // rounding
  if (lock) tableColumnWidths = widths;
  return true;
}

void ChapterHtmlSlimParser::finishTableRow() {
  closeTableCell();

  if (pendingFirstCell) {
    deferRowAnchorsToNextLine();
    emitTableCellParagraphs(std::move(pendingFirstCell), pendingFirstCellLang);
  } else if (tableRowCells.size() == 1 && tableCellBreakCount > 0) {
    deferRowAnchorsToNextLine();
    // A one-column grid row stacks anyway (columnCount < 2 below); this keeps its paragraphs.
    auto cell = std::move(tableRowCells.front());
    tableRowCells.clear();
    tableRowStacked = true;
    if (cell && !cell->isEmpty()) emitTableCellParagraphs(std::move(cell), tableRowCellLangs[0]);
  }
  tableCellBreakCount = 0;
  tableRowCellIndex = 0;

  if (tableRowCells.empty()) {
    deferRowAnchorsToNextLine();
    if (tableRowStacked) {
      addTableRowSeparator();
    }
    tableRowStacked = false;
    return;
  }

  const int16_t lineHeight =
      std::max<int16_t>(1, static_cast<int16_t>(renderer.getLineHeight(fontId, lineCompression)));
  const size_t columnCount = tableRowCells.size();
  const uint16_t cellWidth = static_cast<uint16_t>(viewportWidth / columnCount);

  // Keep enough width for a few glyphs while allowing ordinary three-column
  // tables to remain tabular at the default font size in portrait.
  // A narrower split still stays a grid when every column's widest word fits.
  std::array<uint16_t, MAX_GRID_TABLE_COLUMNS> columnWidths{};
  if (columnCount < 2 || cellWidth <= TABLE_CELL_HORIZONTAL_PADDING * 2 ||
      !sizeTableColumns(columnCount, cellWidth, cellWidth >= lineHeight * TABLE_MIN_CELL_WIDTH_LINE_HEIGHTS,
                        columnWidths)) {
    fallbackTableRowToStacked();
    addTableRowSeparator();
    tableRowStacked = false;
    return;
  }
  gridRowBit ^= BlockStyle::GRID_ROW_BIT;
  for (auto& lines : tableCellLines) {
    lines.clear();
  }
  tableLineVisibleOffsets.clear();
  // One offset per line of every column: a line holds at least one word, bar hyphenated halves.
  if (tableLineVisibleOffsets.capacity() < MAX_GRID_TABLE_CELL_WORDS * MAX_GRID_TABLE_COLUMNS) {
    tableLineVisibleOffsets.reserve(MAX_GRID_TABLE_CELL_WORDS * MAX_GRID_TABLE_COLUMNS);
  }
  const bool rowRtl = tableRowRtl;
  // Where each column's line offsets begin in tableLineVisibleOffsets (columns are laid out in turn).
  std::array<size_t, MAX_GRID_TABLE_COLUMNS> offsetBase{};

  for (size_t column = 0; column < columnCount; ++column) {
    auto& lines = tableCellLines[column];
    offsetBase[column] = tableLineVisibleOffsets.size();
    // Two wrapped lines per buffered word avoids normal vector growth (max 64).
    if (lines.capacity() < MAX_GRID_TABLE_CELL_WORDS * 2) {
      lines.reserve(MAX_GRID_TABLE_CELL_WORDS * 2);
    }
    const uint16_t textWidth = static_cast<uint16_t>(columnWidths[column] - TABLE_CELL_HORIZONTAL_PADDING * 2);
    // Each piece (a block or language run inside the cell) starts a paragraph of its own.
    bool pieceStart = false;
    const auto collect = [this, &lines, &pieceStart](const std::shared_ptr<TextBlock>& line, const uint32_t offset) {
      if (pieceStart) line->setParagraphStart(true);
      pieceStart = false;
      lines.push_back(line);
      tableLineVisibleOffsets.push_back(offset);
    };
    // One piece per language run, each in its own size (the column was sized at the reader size,
    // which a smaller other language always fits).
    const CellLangRuns& runs = tableRowCellLangs[column];
    const auto layOut = [&](ParsedText& piece, const size_t firstWord) {
      if (runs.any()) applyPieceLanguage(piece, runs.otherAt(firstWord));
      pieceStart = true;
      piece.layoutAndExtractLines(renderer, layoutFontFor(piece), textWidth, collect, true, characterSpacing,
                                  wordSpacingPercent, paragraphIndent);
      if (piece.hadDroppedWords()) signalOutOfMemory("layout: word arena (table cell)");
    };
    auto& cell = tableRowCells[column];
    const CellPieces pieces{&runs, &tableRowCellBreaks[column]};
    size_t taken = 0;
    for (size_t cut = pieces.nextCut(taken); cut != SIZE_MAX && cell; cut = pieces.nextCut(taken)) {
      auto piece = cell->takePrefix(cut - taken);
      if (!piece) break;
      layOut(*piece, taken);
      taken = cut;
    }
    if (cell && !cell->isEmpty()) layOut(*cell, taken);
  }
  tableRowCells.clear();
  const auto clearLayoutLines = [this]() {
    for (auto& lines : tableCellLines) {
      lines.clear();
    }
    tableLineVisibleOffsets.clear();
  };

  // Each column stacks its own lines at their own heights, and the row ends below its tallest
  // column. A page takes the columns one after another, so a column's lines sit together in the
  // page's order and a CJK word wrapped inside a column still selects as one. A column that runs
  // out of room continues at the top of the next page, as does every other unfinished column.
  std::array<size_t, MAX_GRID_TABLE_COLUMNS> nextLine{};
  const auto heightOf = [this, lineHeight](TextBlock& line) {
    reserveRubyBand(line);
    const int lineFont = line.blockFontId(fontId);
    const int height = renderer.getLineHeight(lineFont, lineCompressionFor(line)) +
                       line.getRubyShift(renderer.getFontAscenderSize(lineFont));
    return static_cast<int16_t>(height > 0 ? height : lineHeight);
  };
  const auto offsetOf = [&](const size_t c, const size_t i) {
    const size_t at = offsetBase[c] + i;
    return at < tableLineVisibleOffsets.size() ? tableLineVisibleOffsets[at] : visibleTextOffset;
  };
  size_t remaining = 0;
  for (size_t column = 0; column < columnCount; ++column) remaining += tableCellLines[column].size();
  // The row starts on a new page when any column's first line misses this one.
  bool rowFits = true;
  if (currentPage && !currentPage->elements.empty()) {
    for (size_t column = 0; column < columnCount && rowFits; ++column) {
      if (tableCellLines[column].empty()) continue;
      rowFits = currentPageNextY + heightOf(*tableCellLines[column][0]) <= viewportHeight;
    }
  }
  int16_t rowTop = currentPage && rowFits ? currentPageNextY : 0;
  int16_t rowBottom = rowTop;
  bool rowStarted = false;
  bool newPage = !currentPage || !rowFits;
  while (remaining > 0) {
    if (newPage) {
      if (currentPage && !currentPage->elements.empty()) {
        // The new page starts at the earliest text still to place, in whichever column it is.
        uint32_t pageStart = UINT32_MAX;
        for (size_t c = 0; c < columnCount; ++c) {
          if (nextLine[c] < tableCellLines[c].size()) pageStart = std::min(pageStart, offsetOf(c, nextLine[c]));
        }
        setCurrentPageVisibleOffset(pageStart);
        emitCurrentPage();
        completedPageCount++;
        currentPage = makeUniqueNoThrow<Page>();
        if (!currentPage) {
          LOG_ERR("EHP", "OOM: page for table row");
          clearLayoutLines();
          return;
        }
        currentPageNextY = 0;
        currentPageVisibleOffsetSet = false;
        setCurrentPageVisibleOffset(pageStart);
      } else if (!currentPage) {
        currentPage = makeUniqueNoThrow<Page>();
        if (!currentPage) {
          LOG_ERR("EHP", "OOM: page for table row");
          clearLayoutLines();
          return;
        }
        currentPageNextY = 0;
        currentPageVisibleOffsetSet = false;
      }
      rowTop = 0;
      rowBottom = 0;
      newPage = false;
    }
    if (!rowStarted) flushRowAnchors();  // after any page break the row's first line takes
    rowStarted = true;
    if (currentPage->elements.capacity() < currentPage->elements.size() + remaining) {
      currentPage->elements.reserve(currentPage->elements.size() + std::min<size_t>(remaining, 64));
    }

    for (size_t column = 0; column < columnCount; ++column) {
      int columnX = 0;
      for (size_t c = 0; c < column; ++c) columnX += columnWidths[c];
      if (rowRtl) columnX = viewportWidth - columnX - columnWidths[column];
      int16_t y = rowTop;
      auto& lines = tableCellLines[column];
      while (nextLine[column] < lines.size()) {
        const size_t lineIndex = nextLine[column];
        auto& line = lines[lineIndex];
        const int16_t height = heightOf(*line);
        // A page always takes at least one line, so even a line taller than the page moves on.
        if (!currentPage->elements.empty() && y + height > viewportHeight) {
          newPage = true;
          break;
        }
        auto style = line->getBlockStyle();
        style.marginLeft = static_cast<int16_t>(columnX + TABLE_CELL_HORIZONTAL_PADDING);
        style.paddingLeft = 0;
        style.gridCell = static_cast<uint8_t>(gridRowBit | (column + 1));
        line->setBlockStyle(style);
        currentPageNextY = y;
        addLineToPage(line, offsetOf(column, lineIndex));
        y = static_cast<int16_t>(y + height);
        rowBottom = std::max(rowBottom, y);
        ++nextLine[column];
        --remaining;
      }
    }
    if (!newPage) break;
  }
  if (rowStarted) currentPageNextY = rowBottom;
  flushRowAnchors();  // a row with no lines

  addTableRowSeparator();
  tableRowStacked = false;
  clearLayoutLines();
}

void XMLCALL ChapterHtmlSlimParser::startElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (strcmp(name, "body") == 0) {
    self->insideBody = true;
  }
  if (self->insideBody && (self->nonVisibleTextDepth > 0 || isNonVisibleTextTag(name))) {
    self->nonVisibleTextDepth++;
  }

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    self->depth += 1;
    return;
  }

  if (strcmp(name, "p") == 0) {
    self->xpathParagraphIndex++;
  }
  if (strcmp(name, "li") == 0) {
    self->xpathListItemIndex++;
  }

  // Extract class, style, id, dir and hidden attributes for CSS/RTL processing
  std::string classAttr;
  std::string styleAttr;
  std::string dirAttr;
  // Points into atts, which outlives this call. lang wins over xml:lang when both are set.
  const char* langAttr = nullptr;
  bool hasHiddenAttr = false;
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "lang") == 0) {
        langAttr = atts[i + 1];
      } else if (!langAttr && strcmp(atts[i], "xml:lang") == 0) {
        langAttr = atts[i + 1];
      } else if (strcmp(atts[i], "class") == 0) {
        classAttr = atts[i + 1];
      } else if (strcmp(atts[i], "style") == 0) {
        styleAttr = atts[i + 1];
      } else if (strcmp(atts[i], "id") == 0) {
        // Defer both anchor recording and TOC page breaks until startNewTextBlock,
        // after the previous block is flushed to pages via makePages().
        //
        // Skip IDs on non-navigable inline elements (e.g. <span>): these are never
        // link targets in epub content, but reading-system converters can inject tens
        // of thousands of them per chapter, exhausting the heap. TOC anchors are
        // always recorded regardless of element type, since they drive page breaks.
        const char* idValue = atts[i + 1];
        const bool isTocAnchor =
            std::find(self->tocAnchors.begin(), self->tocAnchors.end(), idValue) != self->tocAnchors.end();
        if (!isTocAnchor && isNonNavigableInlineElement(name)) {
          // An empty <span id="x"/> is a deliberate marker (index entries, footnote back-links);
          // endElement records it if no text arrived. One candidate at a time: an id'd span
          // nested in another is a wrapper, not a marker.
          if (self->spanAnchorDepth < 0) {
            self->spanAnchorId = idValue;
            self->spanAnchorDepth = self->depth;
          }
        } else if (!isTocAnchor && strcmp(name, "a") == 0) {
          self->placeInlineAnchor(idValue);
        } else if (!isTocAnchor && self->tableDepth >= 1 && self->insideTableCell && !self->tableRowStacked &&
                   !isTableStructuralTag(name)) {
          // A block id inside a grid cell: the cell's block markup never starts a new text block.
          if (!self->anchorCapReached()) self->queueRowAnchor(idValue);
        } else if (isTocAnchor || (!isNonNavigableInlineElement(name) && !self->anchorCapReached())) {
          // Flush a displaced anchor before overwriting. Consecutive non-block elements
          // (e.g. <aside id="fn1">text</aside><aside id="fn2">) with no intervening block
          // never trigger startNewTextBlock, so fn1 gets silently overwritten. That leaves
          // fn1 missing from the anchor map -> getPageForAnchor returns nullopt -> reader
          // lands at page 0 (section start) instead of the footnote.
          if (!self->pendingAnchorId.empty()) {
            self->flushPendingAnchor();
          }
          self->pendingAnchorId = idValue;
        }
      } else if (strcmp(atts[i], "dir") == 0) {
        dirAttr = atts[i + 1];
      } else if (strcmp(atts[i], "hidden") == 0) {
        hasHiddenAttr = true;
      }
    }
  }

  auto centeredBlockStyle = BlockStyle();
  centeredBlockStyle.textAlignDefined = true;
  centeredBlockStyle.alignment = CssTextAlign::Center;

  // Compute CSS style for this element early so display:none can short-circuit
  // before tag-specific branches emit any content or metadata.
  CssStyle cssStyle;
  if (self->cssParser) {
    cssStyle = self->cssParser->resolveStyle(name, classAttr);
    if (!styleAttr.empty()) {
      CssStyle inlineStyle = CssParser::parseInlineStyle(styleAttr);
      cssStyle.applyOver(inlineStyle);
    }
  }

  // HTML hidden attribute overrides CSS display.
  if (hasHiddenAttr) {
    cssStyle.display = CssDisplay::None;
    cssStyle.defined.display = 1;
  }

  // HTML dir attribute overrides CSS direction (case-insensitive per HTML spec)
  if (!dirAttr.empty()) {
    if (strcasecmp(dirAttr.c_str(), "rtl") == 0) {
      cssStyle.direction = CssTextDirection::Rtl;
      cssStyle.defined.direction = 1;
    } else if (strcasecmp(dirAttr.c_str(), "ltr") == 0) {
      cssStyle.direction = CssTextDirection::Ltr;
      cssStyle.defined.direction = 1;
    }
  }

  // Direction is inherited in HTML/CSS. If this element does not define one, carry
  // the currently active inherited direction into its computed style.
  if (!cssStyle.hasDirection() && self->effectiveDirectionDefined) {
    cssStyle.direction = self->effectiveDirection;
    cssStyle.defined.direction = 1;
  }

  // Resolve explicit inheritance after the cascade, before this element changes the active style.
  switch (cssStyle.fontWeight) {
    case CssFontWeight::Normal:
    case CssFontWeight::Bold:
      break;
    case CssFontWeight::Inherit:
      cssStyle.fontWeight =
          (self->effectiveBold || self->boldUntilDepth < self->depth) ? CssFontWeight::Bold : CssFontWeight::Normal;
      break;
  }
  switch (cssStyle.fontStyle) {
    case CssFontStyle::Normal:
    case CssFontStyle::Italic:
      break;
    case CssFontStyle::Inherit:
      cssStyle.fontStyle =
          (self->effectiveItalic || self->italicUntilDepth < self->depth) ? CssFontStyle::Italic : CssFontStyle::Normal;
      break;
  }

  // Skip elements with display:none before all fast paths (tables, links, etc.).
  if (cssStyle.hasDisplay() && cssStyle.display == CssDisplay::None) {
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Buffer one simple row; oversized rows fall back to full-width flow.
  if (strcmp(name, "table") == 0) {
    // Flatten nested content without allocating a recursive row buffer.
    if (self->tableDepth > 0) {
      if (self->tableDepth == 1 && self->insideTableCell && self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->nextWordContinues = false;
      self->tableDepth += 1;
      self->depth += 1;
      return;
    }

    if (self->dropCap.length > 0) self->cancelDropCapToWord();
    self->dropCap.firstLetterPending = false;
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
      self->currentTextBlock.reset();
    }
    self->flushPendingAnchor();
    self->pushTableTextStyleEntry(cssStyle);
    self->tableDepth = 1;
    self->insideTableCell = false;
    self->tableRowStacked = false;
    self->tableRowRtl = cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl;
    self->tableRowsSpannedRemaining = 0;
    self->tableColumnCount = 0;
    self->tableCellBreakCount = 0;
    self->tableRowCellIndex = 0;
    self->pendingFirstCell.reset();
    self->tableCellTextBytes = 0;
    self->tableRowCells.clear();
    self->tableRowCells.reserve(MAX_GRID_TABLE_COLUMNS);
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && strcmp(name, "tr") == 0) {
    self->finishTableRow();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      // Text before the first row is typically a <caption>.
      self->makePages();
    }
    self->currentTextBlock.reset();
    self->tableRowStacked = self->tableRowsSpannedRemaining > 0;
    self->tableRowRtl = cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl;
    if (self->tableRowsSpannedRemaining != UINT16_MAX && self->tableRowsSpannedRemaining > 0) {
      self->tableRowsSpannedRemaining--;
    }
    self->pushTableTextStyleEntry(cssStyle);
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->closeTableCell();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
    }
    self->currentTextBlock.reset();
    if (self->tableRowCellIndex < UINT8_MAX) self->tableRowCellIndex++;
    if (self->tableRowCellIndex == 2) self->emitPendingFirstCellJoined();

    const uint16_t columnSpan = parseTableSpan(getAttribute(atts, "colspan"));
    const uint16_t rowSpan = parseTableSpan(getAttribute(atts, "rowspan"));
    if (columnSpan > 1 || rowSpan > 1) {
      self->fallbackTableRowToStacked();
    }
    if (rowSpan > 1) {
      const uint16_t remaining = rowSpan == UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(rowSpan - 1);
      self->tableRowsSpannedRemaining = std::max(self->tableRowsSpannedRemaining, remaining);
    }

    auto tableCellBlockStyle = BlockStyle();
    tableCellBlockStyle.textAlignDefined = true;
    tableCellBlockStyle.alignment =
        cssStyle.hasTextAlign()
            ? cssStyle.textAlign
            : (self->effectiveTextAlignDefined
                   ? self->effectiveTextAlign
                   : (cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl ? CssTextAlign::Right
                                                                                             : CssTextAlign::Left));
    // A non-justify reader alignment replaces book justify, which leaves wide gaps in narrow columns.
    // Explicit left/center/right stays, as for headings.
    const auto readerAlign = static_cast<CssTextAlign>(self->paragraphAlignment);
    if (tableCellBlockStyle.alignment == CssTextAlign::Justify && readerAlign != CssTextAlign::Justify &&
        readerAlign != CssTextAlign::None) {
      tableCellBlockStyle.alignment = readerAlign;
      tableCellBlockStyle.textAlignDefined = false;
    }
    if (cssStyle.hasDirection()) {
      tableCellBlockStyle.directionDefined = true;
      tableCellBlockStyle.isRtl = cssStyle.direction == CssTextDirection::Rtl;
    }

    self->currentTextBlock = makeUniqueNoThrow<ParsedText>(self->paragraphSpacing != 0, self->hyphenationEnabled,
                                                           self->focusReadingEnabled, tableCellBlockStyle);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: table cell");
      self->skipUntilDepth = self->depth;
      self->depth += 1;
      return;
    }
    self->insideTableCell = true;
    self->beginCellLanguage(langAttr);
    self->cellBreaks = CellBreaks{};
    self->tableCellTextBytes = 0;
    self->wordsExtractedInBlock = 0;
    if (!self->tableRowStacked && !self->pendingAnchorId.empty() && !self->isTocAnchor(self->pendingAnchorId)) {
      // The cell's (or its row's) id: a grid row may still move to the next page when laid out.
      self->queueRowAnchor(std::move(self->pendingAnchorId));
      self->pendingAnchorId.clear();
    } else {
      self->flushPendingAnchor();
    }
    self->pushTableTextStyleEntry(cssStyle);

    if (strcmp(name, "th") == 0 && (!cssStyle.hasFontWeight() || cssStyle.fontWeight == CssFontWeight::Bold)) {
      self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    }

    self->depth += 1;
    return;
  }

  if (self->tableDepth >= 1 && strcmp(name, "hr") == 0) {
    self->depth += 1;
    return;
  }

  if (self->tableDepth >= 1 && self->insideTableCell && isHeaderOrBlock(name)) {
    // Collapse block markup inside a cell to a word boundary; a one-cell row restores it as a
    // paragraph break at the row end (see tableCellBreaks).
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->noteTableCellBreak();
    self->openCellBlockLanguage(langAttr);
    self->nextWordContinues = false;
    self->depth += 1;
    return;
  }

  if (self->tableDepth >= 1 && self->insideTableCell && matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {
    // Preserve alt text without allocating an image framebuffer in the row.
    const char* alt = getAttribute(atts, "alt");
    if (alt && alt[0] != '\0') {
      self->syntheticCharacterData = true;
      self->characterData(userData, alt, strlen(alt));
      self->syntheticCharacterData = false;
    }
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  if (matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {
    std::string src;
    std::string alt;
    if (atts != nullptr) {
      for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "src") == 0) {
          src = atts[i + 1];
        } else if (src.empty() && (strcmp(atts[i], "href") == 0 || strcmp(atts[i], "xlink:href") == 0)) {
          src = atts[i + 1];
        } else if (strcmp(atts[i], "alt") == 0) {
          alt = atts[i + 1];
        }
      }

      const size_t fragmentPos = src.find('#');
      if (fragmentPos != std::string::npos) {
        src.resize(fragmentPos);
      }

      // imageRendering: 0=display, 1=placeholder (alt text only), 2=suppress entirely
      if (self->imageRendering == 2) {
        self->replaceLinkIconWithMarker(userData);
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }

      if (!src.empty() && self->imageRendering != 1) {
        LOG_DBG("EHP", "Found image: src=%s", src.c_str());

        {
          // Resolve the image path relative to the HTML file
          std::string resolvedPath = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(self->contentBase + src));

          if (!ImageDecoderFactory::isFormatSupported(resolvedPath)) {
            // Inline data: URIs can be kilobytes long; log the scheme and size only.
            if (src.compare(0, 5, "data:") == 0) {
              SdDebugLog::log("EHP", "img skip data-uri %.24s len=%u in %s", src.c_str(), (unsigned)src.size(),
                              self->contentBase.c_str());
            } else {
              SdDebugLog::log("EHP", "img skip unsupported %s", resolvedPath.c_str());
            }
          } else {
            // Create a unique filename for the cached image
            std::string ext;
            size_t extPos = resolvedPath.rfind('.');
            if (extPos != std::string::npos) {
              ext = resolvedPath.substr(extPos);
            }
            std::string cachedImagePath = self->imageBasePath + std::to_string(self->imageCounter++) + ext;

            {
              // Probe the dimensions from the entry's first bytes (early-aborted
              // inflate, a few KB) instead of extracting the whole image now —
              // extraction is deferred to the first render of the page (see
              // ImageBlock's lazy extractor). This is what keeps first-open of an
              // image-heavy chapter from stalling for seconds per image.
              ImageDimensions dims = {0, 0};
              ImageDimsProbe headerProbe;
              bool gotDimensions;
              {
                LayoutProfile::Scope profScope(LayoutProfile::totals.imageUs);
                self->epub->readItemContentsToStream(resolvedPath, headerProbe, 1024, /*allowEarlyStop=*/true);
                gotDimensions = headerProbe.getDimensions(dims);
              }

              if (!gotDimensions) {
                // Retry with framebuffer scratch when the heap cannot fit the inflate window.
                GfxRenderer::FrameBufferLoan probeLoan(self->renderer);
                ImageDimsProbe retryProbe;
                self->epub->readItemContentsToStream(resolvedPath, retryProbe, 1024, /*allowEarlyStop=*/true);
                gotDimensions = retryProbe.getDimensions(dims);
              }

              if (!gotDimensions) {
                // No header within the stream (rare) — fall back to extracting the
                // whole image and probing the file. That can take seconds, so
                // surface the indexing popup first (single-shot per parser).
                if (self->popupFn && !self->imagePopupFired) {
                  self->imagePopupFired = true;
                  self->popupFn();
                }
                HalFile cachedImageFile;
                bool extractSuccess = false;
                if (Storage.openFileForWrite("EHP", cachedImagePath, cachedImageFile)) {
                  {
                    // Same 32 KB inflate window as the probe; the popup is already up.
                    GfxRenderer::FrameBufferLoan extractLoan(self->renderer);
                    extractSuccess = self->epub->readItemContentsToStream(resolvedPath, cachedImageFile, 4096);
                  }
                  cachedImageFile.flush();
                  cachedImageFile.close();
                }
                if (extractSuccess) {
                  // Retry to absorb SD-card sync latency on slow cards, and to close
                  // the silent-drop bug where a single getDimensions failure was fatal.
                  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(cachedImagePath);
                  for (int attempt = 0; attempt < 3 && !gotDimensions; attempt++) {
                    if (attempt > 0) {
                      delay(50);  // Give a slow SD card time to finish syncing before retrying
                    }
                    gotDimensions = decoder && decoder->getDimensions(cachedImagePath, dims);
                  }
                } else {
                  LOG_ERR("EHP", "Failed to extract image");
                  SdDebugLog::log("EHP", "img extract fail %s free=%u largest=%u", resolvedPath.c_str(),
                                  (unsigned)esp_get_free_heap_size(),
                                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
                }
              }

              if (gotDimensions) {
                LOG_DBG("EHP", "Image dimensions: %dx%d", dims.width, dims.height);

                // A note icon as a link's only content (Duokan-style footnotes): a text marker in
                // its place, inline, tappable and listed. Only an icon -- no taller than two lines
                // of text -- so a linked figure or cover stays a picture.
                const int iconMaxPx = 2 * self->renderer.getLineHeight(self->fontId);
                if (dims.height > 0 && dims.height <= iconMaxPx && dims.width <= 2 * iconMaxPx &&
                    self->replaceLinkIconWithMarker(userData)) {
                  self->skipUntilDepth = self->depth;
                  self->depth += 1;
                  return;
                }

                int displayWidth = 0;
                int displayHeight = 0;
                const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
                const CssStyle& imgStyle = cssStyle;
                const bool hasCssHeight = imgStyle.hasImageHeight();
                const bool hasCssWidth = imgStyle.hasImageWidth();
                const float imageZoom =
                    std::clamp(static_cast<float>(self->renderer.getLineHeight(self->fontId)) / CSS_REFERENCE_LINE_PX,
                               1.0f, MAX_IMAGE_ZOOM);
                // Absolute CSS lengths are reference pixels and zoom with the text; em already
                // follows the font and a percentage follows the column.
                const auto imageLengthPx = [&](const CssLength& len, const float reference) {
                  const float px = len.toPixels(emSize, reference);
                  return len.unit == CssUnit::Pixels || len.unit == CssUnit::Points ? px * imageZoom : px;
                };

                // Compute effective container width for percentage-based image sizes.
                // If the image is inside a block with horizontal margins/padding (e.g.
                // <div style="margin: 1em 40%">), percentage widths like width:100%
                // should resolve against the container width, not the full viewport.
                int containerWidth = self->viewportWidth;
                if (self->currentTextBlock) {
                  const int inset = self->currentTextBlock->getBlockStyle().totalHorizontalInset();
                  if (inset > 0 && inset < self->viewportWidth) {
                    containerWidth = self->viewportWidth - inset;
                  }
                }

                const bool largeImage =
                    dims.width > 0 && dims.height > 0 &&
                    (dims.width >= static_cast<int>(LARGE_IMAGE_WIDTH_FRAC * containerWidth) ||
                     dims.height >= static_cast<int>(LARGE_IMAGE_HEIGHT_FRAC * self->viewportHeight));

                if (hasCssHeight && hasCssWidth && dims.width > 0 && dims.height > 0) {
                  // Both CSS height and width set: fit the image, at its own ratio, inside that box
                  displayHeight = static_cast<int>(
                      imageLengthPx(imgStyle.imageHeight, static_cast<float>(self->viewportHeight)) + 0.5f);
                  displayWidth =
                      static_cast<int>(imageLengthPx(imgStyle.imageWidth, static_cast<float>(containerWidth)) + 0.5f);
                  if (displayHeight < 1) displayHeight = 1;
                  if (displayWidth < 1) displayWidth = 1;
                  // The two CSS dimensions are a box to fit in, not a stretch target: a cover
                  // rule can add a height to width-only chapter art.
                  displayWidth = std::min(displayWidth, static_cast<int>(containerWidth));
                  displayHeight = std::min(displayHeight, static_cast<int>(self->viewportHeight));
                  if (static_cast<int64_t>(displayWidth) * dims.height <=
                      static_cast<int64_t>(displayHeight) * dims.width) {
                    displayHeight = std::max(
                        1, static_cast<int>((static_cast<int64_t>(displayWidth) * dims.height + dims.width / 2) /
                                            dims.width));
                  } else {
                    displayWidth = std::max(
                        1, static_cast<int>((static_cast<int64_t>(displayHeight) * dims.width + dims.height / 2) /
                                            dims.height));
                  }
                  LOG_DBG("EHP", "Display size from CSS height+width: %dx%d", displayWidth, displayHeight);
                } else if (hasCssHeight && !hasCssWidth && dims.width > 0 && dims.height > 0) {
                  // Use CSS height (resolve % against viewport height) and derive width from aspect ratio
                  displayHeight = static_cast<int>(
                      imageLengthPx(imgStyle.imageHeight, static_cast<float>(self->viewportHeight)) + 0.5f);
                  if (displayHeight < 1) displayHeight = 1;
                  displayWidth =
                      static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    // Rescale width to preserve aspect ratio when height is clamped
                    displayWidth =
                        static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                  }
                  if (displayWidth > containerWidth) {
                    displayWidth = containerWidth;
                    // Rescale height to preserve aspect ratio when width is clamped
                    displayHeight =
                        static_cast<int>(displayWidth * (static_cast<float>(dims.height) / dims.width) + 0.5f);
                    if (displayHeight < 1) displayHeight = 1;
                  }
                  if (displayWidth < 1) displayWidth = 1;
                  LOG_DBG("EHP", "Display size from CSS height: %dx%d", displayWidth, displayHeight);
                } else if (hasCssWidth && !hasCssHeight && dims.width > 0 && dims.height > 0) {
                  // Use CSS width (resolve % against container width) and derive height from aspect ratio
                  displayWidth =
                      static_cast<int>(imageLengthPx(imgStyle.imageWidth, static_cast<float>(containerWidth)) + 0.5f);
                  if (!largeImage && imgStyle.imageWidth.unit == CssUnit::Percent &&
                      displayWidth >= static_cast<int>(PERCENT_AS_NATURAL_FRAC * dims.width)) {
                    displayWidth = std::max(displayWidth, static_cast<int>(dims.width * imageZoom + 0.5f));
                  }
                  if (displayWidth > containerWidth) displayWidth = containerWidth;
                  if (displayWidth < 1) displayWidth = 1;
                  displayHeight =
                      static_cast<int>(displayWidth * (static_cast<float>(dims.height) / dims.width) + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    // Rescale width to preserve aspect ratio when height is clamped
                    displayWidth =
                        static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                  }
                  if (displayHeight < 1) displayHeight = 1;
                  LOG_DBG("EHP", "Display size from CSS width: %dx%d", displayWidth, displayHeight);
                } else if (largeImage) {
                  // No explicit CSS size and the image is "large" (see LARGE_IMAGE_*_FRAC):
                  // blow it up to the full container width, deriving height from
                  // the aspect ratio. If that makes it taller than the page,
                  // clamp the height to the page and shrink width to match (so an
                  // image never splits across pages). Small inline images (icons,
                  // emoji, dividers) skip this branch and keep their natural size.
                  displayWidth = containerWidth;
                  displayHeight =
                      static_cast<int>(displayWidth * (static_cast<float>(dims.height) / dims.width) + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    displayWidth =
                        static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                  }
                  if (displayWidth < 1) displayWidth = 1;
                  if (displayHeight < 1) displayHeight = 1;
                  LOG_DBG("EHP", "Display size (full width): %dx%d", displayWidth, displayHeight);
                } else {
                  // Small image, no CSS size: its natural size zoomed with the text, scaled
                  // down to the container/page.
                  const int maxWidth = containerWidth;
                  const int maxHeight = self->viewportHeight;
                  float scale = imageZoom;
                  if (dims.width * scale > maxWidth) scale = static_cast<float>(maxWidth) / dims.width;
                  if (dims.height * scale > maxHeight) scale = static_cast<float>(maxHeight) / dims.height;

                  displayWidth = (int)(dims.width * scale);
                  displayHeight = (int)(dims.height * scale);
                  LOG_DBG("EHP", "Display size: %dx%d (scale %.2f)", displayWidth, displayHeight, scale);
                }

                // A large image fills the page width whatever size the book asked for: a CSS
                // width, or insets on the wrapper around it, throw away width a 6" panel cannot
                // spare. It bleeds into the screen margin, and is capped by the page height so
                // it never splits. Small images (icons, emoji, rules) keep the size above.
                const int fullImageWidth = self->viewportWidth + 2 * self->imageBleed;
                if (largeImage) {
                  const float aspect = static_cast<float>(dims.height) / dims.width;
                  displayWidth = fullImageWidth;
                  displayHeight = static_cast<int>(fullImageWidth * aspect + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    displayWidth = std::min(fullImageWidth, static_cast<int>(displayHeight / aspect + 0.5f));
                  }
                  if (displayWidth < 1) displayWidth = 1;
                  if (displayHeight < 1) displayHeight = 1;
                  LOG_DBG("EHP", "Display size (fill): %dx%d", displayWidth, displayHeight);
                }

                // A small image in running text (an icon, a letter drawn as a picture) sits in the
                // line like a word, no taller than the line, instead of breaking the paragraph.
                const int textLineHeight = self->renderer.getLineHeight(self->fontId, self->lineCompression);
                const bool inText =
                    self->currentTextBlock && (self->partWordBufferIndex > 0 || !self->currentTextBlock->isEmpty() ||
                                               self->lineBreakParaDepth != INT_MAX);
                if (!largeImage && inText && self->tableDepth == 0 && !self->insidePre() && displayHeight > 0 &&
                    displayHeight * 2 <= textLineHeight * 3 && displayWidth * 3 <= self->viewportWidth) {
                  int inlineW = displayWidth;
                  int inlineH = displayHeight;
                  if (inlineH > textLineHeight) {
                    inlineW = std::max(1, inlineW * textLineHeight / inlineH);
                    inlineH = textLineHeight;
                  }
                  const bool attach = self->partWordBufferIndex > 0 || self->nextWordContinues;
                  if (self->partWordBufferIndex > 0) self->flushPartWordBuffer();
                  auto inlineImage = std::shared_ptr<ImageBlock>(new (std::nothrow) ImageBlock(
                      cachedImagePath, resolvedPath, static_cast<int16_t>(inlineW), static_cast<int16_t>(inlineH)));
                  if (!inlineImage) {
                    self->signalOutOfMemory("inline ImageBlock");
                    self->depth += 1;
                    return;
                  }
                  // Bottom on the baseline; one taller than the ascender starts at the line top.
                  const int ascender = self->renderer.getFontAscenderSize(self->fontId);
                  const auto yOffset = static_cast<int16_t>(std::max(0, ascender - inlineH));
                  self->currentTextBlock->addInlineImage(std::move(inlineImage), yOffset, attach,
                                                         self->visibleTextOffset);
                  self->nextWordContinues = true;  // text straight after the image glues to it
                  LOG_DBG("EHP", "Inline image %dx%d", inlineW, inlineH);
                  self->depth += 1;
                  return;
                }

                // Flush any pending text block so it appears before the image
                if (self->partWordBufferIndex > 0) {
                  self->flushPartWordBuffer();
                }
                if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
                  const BlockStyle parentBlockStyle = self->currentTextBlock->getBlockStyle();
                  self->startNewTextBlock(parentBlockStyle);
                }

                // Apply vertical margins from the container to the image.
                // Top margin lives on the empty text block (deposited via vertical merge
                // in startNewTextBlock). Bottom margin was stripped by withoutBottom() for
                // deferred application at element close, so read it from the stack.
                int16_t imageMarginTop = 0;
                int16_t imageMarginBottom = 0;
                int16_t dbgMarginTopPx = 0;
                int16_t dbgPaddingTopPx = 0;
                if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
                  const auto& bs = self->currentTextBlock->getBlockStyle();
                  imageMarginTop = bs.topInset();
                  dbgMarginTopPx = bs.marginTop;
                  dbgPaddingTopPx = bs.paddingTop;
                  if (self->blockStyleStack.size() > 1) {
                    imageMarginBottom = self->blockStyleStack.back().bottomInset();
                  }
                }

                // Cap figure margins. Some books set a large margin (~3em) on figure
                // images; on a small e-ink page that wastes ~13% of the height per
                // image. Clamp to IMAGE_MAX_MARGIN_PX so figures stay visibly
                // separated from text without the oversized gap. Small inline images
                // (margin <= cap) are unaffected.
                static constexpr int16_t IMAGE_MAX_MARGIN_PX = 50;
                if (imageMarginTop > IMAGE_MAX_MARGIN_PX) imageMarginTop = IMAGE_MAX_MARGIN_PX;
                if (imageMarginBottom > IMAGE_MAX_MARGIN_PX) imageMarginBottom = IMAGE_MAX_MARGIN_PX;
                // The image starts below the previous line's glyphs; its top margin can cover them.
                const int clearMarginTop =
                    std::max<int>(imageMarginTop, self->lastLineGlyphBottom() - self->currentPageNextY);

                self->applyPendingPageBreak();  // page-break-after / -before ahead of the image
                if (self->outOfMemory_) return;
                // Create page for image - only break if image won't fit remaining space. A heading
                // at the page foot moves with the image it introduces.
                if (self->currentPage && !self->currentPage->elements.empty() &&
                    (self->currentPageNextY + clearMarginTop + displayHeight + imageMarginBottom >
                     self->viewportHeight)) {
                  self->breakPageCarryingLines(self->keepWithNextCarry(), 0, self->visibleTextOffset);
                  if (self->outOfMemory_) return;
                } else if (!self->currentPage) {
                  self->currentPage.reset(new (std::nothrow) Page());
                  if (!self->currentPage) {
                    self->signalOutOfMemory("image: initial page");
                    return;
                  }
                  self->currentPageNextY = 0;
                  self->currentPageVisibleOffsetSet = false;
                }

                // When the image is the FIRST element on its page, drop everything
                // above it: blank leading accumulated from preceding empty blocks
                // (orphan paragraph spacing) AND the image's own top margin. Both
                // would otherwise strand the image with a gap above it and, for a
                // full-height image, force the fit-clamp below to shrink it. A
                // page-starting image should sit flush at the content top.
                const bool imageStartsPage = self->currentPage && self->currentPage->elements.empty();
                if (imageStartsPage) {
                  self->currentPageNextY = 0;
                  imageMarginTop = 0;
                }

                // Apply top margin from container block
                if (!imageStartsPage) imageMarginTop = static_cast<int16_t>(clearMarginTop);
                self->currentPageNextY += imageMarginTop;

                // Final fit clamp against the ACTUAL remaining page space below the
                // image's top y. The page-break above only fires when the page
                // already has elements; a full-height image sized to viewportHeight
                // but placed at a non-zero currentPageNextY (top margin, or leading
                // on an otherwise-empty page) still spills past the page bottom. The
                // EpubReader bounds-check then rejects the WHOLE image (blank page) —
                // observed on X3 (528x792): a 464x751 image at y=47 hit 798 > 792.
                // Clamp here, where currentPageNextY is the final image top, so the
                // image always fits regardless of how it was positioned.
                // A large image alone at the top of its page loses its bottom margin when keeping it
                // would shrink the image: nothing can follow it on this page anyway, so the margin
                // would only be blank space taken out of the photo.
                if (imageStartsPage && largeImage && imageMarginBottom > 0 &&
                    displayHeight > self->viewportHeight - self->currentPageNextY - imageMarginBottom) {
                  imageMarginBottom = 0;
                }
                const int availHeight = self->viewportHeight - self->currentPageNextY - imageMarginBottom;
                if (availHeight > 0 && displayHeight > availHeight) {
                  if (dims.width > 0 && dims.height > 0) {
                    displayWidth =
                        static_cast<int>(availHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                    if (displayWidth > fullImageWidth) displayWidth = fullImageWidth;
                  }
                  displayHeight = availHeight;
                  LOG_DBG("EHP", "Clamped image to remaining page space: %dx%d", displayWidth, displayHeight);
                }

                // Create ImageBlock and add to page
                // nothrow: make_shared uses bare new, which aborts on OOM under
                // -fno-exceptions; images arrive mid-parse when the heap is at its
                // most loaded, so this must fail soft into the null-check below.
                auto imageBlock = std::shared_ptr<ImageBlock>(
                    new (std::nothrow) ImageBlock(cachedImagePath, resolvedPath, displayWidth, displayHeight));
                if (!imageBlock) {
                  LOG_ERR("EHP", "Failed to create ImageBlock");
                  self->signalOutOfMemory("ImageBlock");
                  self->depth += 1;  // endElement still runs for this element
                  return;
                }
                int xPos = (self->viewportWidth - displayWidth) / 2;
                // X3 untethered: capture the image's page placement so a vertical-gap
                // complaint can be diagnosed without serial. topY is the image's top
                // within the page content area (before the page's bezel margin).
                SdDebugLog::log("EHP", "img place topY=%d mT=%d(mar=%d pad=%d) mB=%d %dx%d firstOnPage=%d vpH=%d",
                                self->currentPageNextY, (int)imageMarginTop, (int)dbgMarginTopPx, (int)dbgPaddingTopPx,
                                (int)imageMarginBottom, displayWidth, displayHeight, imageStartsPage ? 1 : 0,
                                self->viewportHeight);
                auto pageImage =
                    std::shared_ptr<PageImage>(new (std::nothrow) PageImage(imageBlock, xPos, self->currentPageNextY));
                if (!pageImage) {
                  LOG_ERR("EHP", "Failed to create PageImage");
                  self->signalOutOfMemory("PageImage");
                  self->depth += 1;  // endElement still runs for this element
                  return;
                }
                self->currentPage->elements.push_back(pageImage);
                self->noteContent(self->currentPageNextY, self->currentPageNextY + displayHeight);
                self->placeWordAnchorsOnCurrentPage();  // preceding text was flushed above
                self->setCurrentPageVisibleOffset(self->visibleTextOffset);
                self->currentPageNextY += displayHeight + imageMarginBottom;

                // The image consumed the empty block's accumulated vertical spacing.
                // Reset the block so the Vertical merge in startNewTextBlock doesn't
                // re-apply the same margins to the next text paragraph.
                if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
                  BlockStyle resetStyle;
                  resetStyle.alignment = (self->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                                             ? CssTextAlign::Justify
                                             : static_cast<CssTextAlign>(self->paragraphAlignment);
                  self->currentTextBlock->setBlockStyle(resetStyle);
                }

                self->depth += 1;
                return;
              } else {
                LOG_ERR("EHP", "Failed to get image dimensions");
                SdDebugLog::log("EHP", "img dims fail %s", resolvedPath.c_str());
                Storage.remove(cachedImagePath.c_str());
              }
            }
          }  // isFormatSupported
        }
      }

      // Fallback to alt text if image processing fails
      if (!alt.empty()) {
        alt = "[Image: " + alt + "]";
        self->startNewTextBlock(self->blockStyleStack.back()
                                    .getCombinedBlockStyle(centeredBlockStyle, BlockStyle::CombineAxis::Horizontal)
                                    .withoutBottom());
        self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
        self->depth += 1;
        self->syntheticCharacterData = true;
        self->characterData(userData, alt.c_str(), alt.length());
        self->syntheticCharacterData = false;
        // Skip any child content (skip until parent as we pre-advanced depth above)
        self->skipUntilDepth = self->depth - 1;
        return;
      }

      // No alt text, skip. As a link's only content, still leave the link something to tap.
      self->replaceLinkIconWithMarker(userData);
      self->skipUntilDepth = self->depth;
      self->depth += 1;
      return;
    }
  }

  // Ruby tag handling
  if (strcmp(name, "ruby") == 0) {
    // <ruby> is an inline element: a base that follows text with no whitespace between them
    // continues the same visual word, exactly like the <b>/<i> handling above. Glue it so the
    // CJK-break guard in ParsedText::addWord keeps the gap closed (#2768).
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->inRuby = true;
    self->rubyStartWordIndex = self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0;
    if (self->currentTextBlock) {
      self->currentTextBlock->ensureRubyCapacity();
    }
    self->rubyTextBuffer.clear();
    self->depth += 1;
    return;
  }
  if (strcmp(name, "rt") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->collectingRubyText = true;
    self->depth += 1;
    return;
  }

  if (VisibleTextUtils::isNonVisibleElement(name)) {
    // start skip
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Skip blocks with role="doc-pagebreak" and epub:type="pagebreak"
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (VisibleTextUtils::isPageBreakAttribute(atts[i], atts[i + 1])) {
        // Its id is where the printed page starts (the page list links to it). The marker's own
        // text is skipped, so place it now: the empty-span path would drop it on that text.
        if (self->spanAnchorDepth == self->depth) {
          std::string id = std::move(self->spanAnchorId);
          self->spanAnchorId.clear();
          self->spanAnchorDepth = -1;
          self->placeInlineAnchor(std::move(id));
        }
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }
    }
  }

  // Detect internal <a href="..."> links (footnotes, cross-references)
  // Note: <aside epub:type="footnote"> elements are rendered as normal content
  // without special handling. Links pointing to them are collected as footnotes.
  if (strcmp(name, "a") == 0) {
    const char* href = getAttribute(atts, "href");

    bool isInternalLink = isInternalEpubLink(href);

    // Special case: javascript:void(0) links with data attributes
    // Example: <a href="javascript:void(0)"
    // data-xyz="{&quot;name&quot;:&quot;OPS/ch2.xhtml&quot;,&quot;frag&quot;:&quot;id46&quot;}">
    if (href && strncmp(href, "javascript:", 11) == 0) {
      isInternalLink = false;
      // TODO: Parse data-* attributes to extract actual href
    }

    if (isInternalLink) {
      // Footnote indices are block-relative, so linked rows use ordinary flow.
      if (self->tableDepth >= 1 && self->insideTableCell && !self->tableRowStacked) {
        self->fallbackTableRowToStacked();
      }

      // Flush buffer before style change
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      self->insideFootnoteLink = true;
      self->footnoteLinkDepth = self->depth;
      self->currentFootnoteLinkId = self->currentTextBlock ? self->currentTextBlock->addLinkTarget(href) : 0;
      self->currentFootnote.href[0] = '\0';
      if (self->currentFootnoteLinkId != 0) strcpy(self->currentFootnote.href, href);
      self->currentFootnote.number[0] = '\0';
      self->currentFootnoteLinkTextLen = 0;

      // Apply underline style to visually indicate the link.
      StyleStackEntry entry;
      entry.depth = self->depth;
      entry.hasTextDecoration = true;
      entry.textDecoration = CssTextDecoration::Underline;
      applyDirectionToEntry(entry, cssStyle);
      applyVerticalAlignToEntry(entry, cssStyle);
      self->applyCaseAndSizeToEntry(entry, cssStyle, name);
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();

      // Skip CSS resolution — we already handled styling for this <a> tag
      self->depth += 1;
      return;
    }
  }

  const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
  auto userAlignmentBlockStyle = BlockStyle::fromCssStyle(
      cssStyle, emSize, static_cast<CssTextAlign>(self->paragraphAlignment), self->viewportWidth);
  // The reader alignment is for prose. A block the book centers or right-aligns itself, or marks
  // as verse/epigraph/subtitle, keeps the book's alignment; see BlockStyle::bookAlign.
  if (self->embeddedStyle && self->paragraphAlignment != static_cast<uint8_t>(CssTextAlign::None)) {
    const bool rtl = cssStyle.hasDirection() ? cssStyle.direction == CssTextDirection::Rtl
                                             : (!self->blockStyleStack.empty() && self->blockStyleStack.back().isRtl);
    const CssTextAlign trailing = rtl ? CssTextAlign::Left : CssTextAlign::Right;
    if (isNonProseMarkup(atts)) {
      userAlignmentBlockStyle.alignment =
          cssStyle.hasTextAlign() ? cssStyle.textAlign : (rtl ? CssTextAlign::Right : CssTextAlign::Left);
      userAlignmentBlockStyle.textAlignDefined = true;
      userAlignmentBlockStyle.bookAlign = 2;
      LOG_DBG("EHP", "align: <%s> keeps book alignment (semantic)", name);
    } else if (cssStyle.hasTextAlign() &&
               (cssStyle.textAlign == CssTextAlign::Center || cssStyle.textAlign == trailing)) {
      userAlignmentBlockStyle.alignment = cssStyle.textAlign;
      userAlignmentBlockStyle.bookAlign = 1;
      LOG_DBG("EHP", "align: <%s> keeps book alignment (own-css)", name);
    }
  }
  if (strcmp(name, "blockquote") == 0) {
    // An unstyled quote gets a visible inset, capped so nested quotes can't eat the text column.
    const int parentInset = self->blockStyleStack.empty() ? 0 : self->blockStyleStack.back().totalHorizontalInset();
    const int existingInset = parentInset + userAlignmentBlockStyle.totalHorizontalInset();
    const auto quoteMargin =
        static_cast<int16_t>(std::clamp((self->viewportWidth / 2 - existingInset) / 2, 0, static_cast<int>(emSize)));
    if (!self->embeddedStyle || !cssStyle.hasMarginLeft()) userAlignmentBlockStyle.marginLeft = quoteMargin;
    if (!self->embeddedStyle || !cssStyle.hasMarginRight()) userAlignmentBlockStyle.marginRight = quoteMargin;
  }

  if (strcmp(name, "hr") == 0) {
    auto hrBlockStyle = BlockStyle::fromCssStyle(cssStyle, emSize, CssTextAlign::Left, self->viewportWidth);
    if (!self->embeddedStyle) {
      hrBlockStyle.marginLeft = 0;
      hrBlockStyle.marginRight = 0;
      hrBlockStyle.marginTop = 0;
      hrBlockStyle.marginBottom = 0;
      hrBlockStyle.paddingLeft = 0;
      hrBlockStyle.paddingRight = 0;
      hrBlockStyle.paddingTop = 0;
      hrBlockStyle.paddingBottom = 0;
      hrBlockStyle.textIndentDefined = false;
      hrBlockStyle.textIndent = 0;
    }
    self->emitHorizontalRule(hrBlockStyle);
    self->depth += 1;
    return;
  }

  if (matches(name, HEADER_TAGS, std::size(HEADER_TAGS))) {
    // Text running straight into a block ("text<h3>…") is still in the part-word
    // buffer; flush it into the block it belongs to before that block is replaced.
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->currentCssStyle = cssStyle;
    auto headerBlockStyle = BlockStyle::fromCssStyle(cssStyle, emSize, CssTextAlign::Center, self->viewportWidth);
    headerBlockStyle.textAlignDefined = true;
    if (self->embeddedStyle && cssStyle.hasTextAlign()) {
      headerBlockStyle.alignment = cssStyle.textAlign;
    }
    self->headingDepth = std::min(self->headingDepth, self->depth);
    headerBlockStyle.keepWithNext = true;
    self->applyBlockFontScale(headerBlockStyle, cssStyle, name, langAttr);
    self->applyBlockFontFamily(headerBlockStyle, cssStyle, name);
    if (self->embeddedStyle) self->openBoxScope(headerBlockStyle, cssStyle);
    const auto accumulated =
        self->blockStyleStack.back().getCombinedBlockStyle(headerBlockStyle, BlockStyle::CombineAxis::Horizontal);
    self->blockStyleStack.push_back(accumulated);
    self->startNewTextBlock(accumulated.withoutBottom());
    // The break belongs to the element's first block; blocks restarted from the stack after a
    // child closes must not break again.
    self->blockStyleStack.back().pageBreakBefore = false;
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    self->updateEffectiveInlineStyle();
    self->armFirstLetterDropCap(name, classAttr);
    self->armFirstLineStyle(name, classAttr);
  } else if (matches(name, BLOCK_TAGS, std::size(BLOCK_TAGS))) {
    if (strcmp(name, "br") == 0) {
      if (self->partWordBufferIndex > 0) {
        // flush word preceding <br/> to currentTextBlock before calling startNewTextBlock
        self->flushPartWordBuffer();
      }
      // A <br> after text is a line break: start the next block with the container's
      // vertical margins stripped, matching browsers, which never apply paragraph
      // margins at a <br>. This is what keeps <br>-per-paragraph books (common CJK
      // web-novel formatting) from re-adding container spacing at every paragraph
      // and collapsing page capacity.
      // A <br> on an empty block (consecutive <br>s, or a standalone <br> between
      // blocks) is a scene-break separator: keep the container margins so deposited
      // vertical spacing survives. Either way the block is tagged so that if it
      // stays empty, startNewTextBlock injects a full line-height gap when the next
      // block opens; once text follows the tag is inert.
      // Style comes from the block style stack, not the current block, so a closed
      // element's style can't leak through (#2679).
      BlockStyle brStyle = self->blockStyleStack.back();
      const bool afterText = self->currentTextBlock && !self->currentTextBlock->isEmpty();
      if (afterText) {
        brStyle = brStyle.withoutTop().withoutBottom();
      }
      brStyle.fromBrElement = true;
      const bool lineBreak = afterText && self->tableDepth == 0 && !self->insidePre() &&
                             (self->lineBreakParaDepth != INT_MAX || self->headingDepth != INT_MAX);
      self->suppressParagraphGap = lineBreak;
      self->startNewTextBlock(brStyle);
      self->suppressParagraphGap = false;
      if (lineBreak && self->currentTextBlock) {
        self->currentTextBlock->suppressIndent();
        self->brGapDeferred = true;
      }
    } else {
      // Flush pending text before the new block, as the header and <br/> branches do.
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->currentCssStyle = cssStyle;
      if (strcmp(name, "p") == 0 || strcmp(name, "li") == 0) {
        self->lineBreakParaDepth = std::min(self->lineBreakParaDepth, self->depth);
      }
      auto ownBlockStyle = userAlignmentBlockStyle;
      self->applyBlockFontScale(ownBlockStyle, cssStyle, name, langAttr);
      self->applyBlockFontFamily(ownBlockStyle, cssStyle, name);
      if (self->embeddedStyle && strcmp(name, "pre") != 0) self->openBoxScope(ownBlockStyle, cssStyle);
      const auto accumulated =
          self->blockStyleStack.back().getCombinedBlockStyle(ownBlockStyle, BlockStyle::CombineAxis::Horizontal);
      self->blockStyleStack.push_back(accumulated);
      const bool opensPre = strcmp(name, "pre") == 0 && self->preDepth == INT_MAX && self->tableDepth == 0;
      if (opensPre) {
        const BlockStyle& parent = self->blockStyleStack[self->blockStyleStack.size() - 2];
        BlockStyle& pre = self->blockStyleStack.back();
        const int lineHeight = self->renderer.getLineHeight(self->fontId, self->lineCompression);
        const auto margin = static_cast<int16_t>(lineHeight / 4);
        const auto padV = static_cast<int16_t>(lineHeight / 4);
        const auto padH = static_cast<int16_t>(lineHeight / 3 + PRE_BOX_THICKNESS);
        // Code lines are never justified: a long line that wraps would get stretched gaps.
        pre.alignment = pre.isRtl ? CssTextAlign::Right : CssTextAlign::Left;
        pre.textAlignDefined = true;
        pre.marginTop = margin;
        pre.marginBottom = 0;  // the closing margin is placed by endElement, see there
        pre.paddingTop = padV;
        pre.paddingBottom = 0;  // added by emitPreBox, inside the outline
        pre.marginLeft = parent.marginLeft;
        pre.marginRight = parent.marginRight;
        pre.paddingLeft = static_cast<int16_t>(parent.paddingLeft + padH);
        pre.paddingRight = static_cast<int16_t>(parent.paddingRight + padH);
        self->preDepth = self->depth;
        self->preSawText = false;
        self->preAtLineStart = true;
        self->prePendingNewlines = 0;
        self->preIndentSpaces = 0;
        self->preBoxX = parent.leftInset();
        self->preBoxWidth = static_cast<int16_t>(self->viewportWidth - parent.totalHorizontalInset());
        self->preBoxPadV = padV;
      }
      self->startNewTextBlock(self->blockStyleStack.back().withoutBottom());
      self->blockStyleStack.back().pageBreakBefore = false;  // the element's first block only
      // Set after startNewTextBlock, which may still be laying out the preceding paragraph.
      if (opensPre) {
        // Replace, don't merge, spacing deposited by what came before (a trailing <br>'s blank
        // line, the previous paragraph's bottom margin): the box sits close under the text.
        if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
          self->currentTextBlock->setBlockStyle(self->blockStyleStack.back().withoutBottom());
        }
        self->preBoxActive = true;
        self->preBoxTop = -1;
      }
      self->updateEffectiveInlineStyle();
      if (strcmp(name, "li") != 0) self->armFirstLetterDropCap(name, classAttr);
      self->armFirstLineStyle(name, classAttr);

      if (strcmp(name, "li") == 0) {
        // Innermost open <ul>/<ol> (if any) decides whether this item gets a bullet,
        // a number, or no marker at all (list-style-type: none). A malformed <li>
        // with no enclosing list falls back to the plain bullet.
        if (!self->listStack.empty() && self->listStack.back().styleNone) {
          // No marker: leave the block empty so it behaves like a normal paragraph.
        } else if (!self->listStack.empty() && self->listStack.back().ordered) {
          self->listStack.back().counter += 1;
          char marker[16];
          snprintf(marker, sizeof(marker), "%d.", self->listStack.back().counter);
          // Heavy bold in other-language text, as vertical draws it: a translation's sentence numbers.
          const BlockStyle& bs = self->currentTextBlock->getBlockStyle();
          self->currentTextBlock->addWord(marker,
                                          bs.otherLang || bs.langOther ? static_cast<EpdFontFamily::Style>(
                                                                             EpdFontFamily::BOLD | EpdFontFamily::HEAVY)
                                                                       : EpdFontFamily::REGULAR,
                                          false, false, self->visibleTextOffset);
          self->listItemBulletOnly = true;
        } else {
          self->currentTextBlock->addWord("\xe2\x80\xa2", EpdFontFamily::REGULAR, false, false,
                                          self->visibleTextOffset);
          self->listItemBulletOnly = true;
        }
      } else if (strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0) {
        // <ul>/<ol> container accumulation: pushing the block-style stack here includes
        // the container's own margin/padding in the inset children combine with, so a
        // hanging text-indent on <li><p> children keeps the first line on the page.
        ChapterHtmlSlimParser::ListContext ctx;
        ctx.ordered = strcmp(name, "ol") == 0;
        ctx.styleNone = cssStyle.hasListStyleType() && cssStyle.listStyleType == CssListStyleType::None;
        ctx.depth = self->depth;
        if (ctx.ordered) {
          const char* start = getAttribute(atts, "start");
          if (start && *start) ctx.counter = atoi(start) - 1;
        }
        self->listStack.push_back(ctx);
      }
    }
  } else if (matches(name, UNDERLINE_TAGS, std::size(UNDERLINE_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->pushDecorationStyleEntry(CssTextDecoration::Underline, cssStyle);
  } else if (matches(name, LINETHROUGH_TAGS, std::size(LINETHROUGH_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->pushDecorationStyleEntry(CssTextDecoration::LineThrough, cssStyle);
  } else if (matches(name, BOLD_TAGS, std::size(BOLD_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    // Push inline style entry for bold tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasBold = true;
    entry.bold = true;
    if (cssStyle.hasFontStyle()) {
      entry.hasItalic = true;
      entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
    }
    applyTextDecorationToEntry(entry, cssStyle);
    applyDirectionToEntry(entry, cssStyle);
    self->applyCaseAndSizeToEntry(entry, cssStyle, name);
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (matches(name, ITALIC_TAGS, std::size(ITALIC_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
    // Push inline style entry for italic tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasItalic = true;
    entry.italic = true;
    if (cssStyle.hasFontWeight()) {
      entry.hasBold = true;
      entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
    }
    applyTextDecorationToEntry(entry, cssStyle);
    applyDirectionToEntry(entry, cssStyle);
    self->applyCaseAndSizeToEntry(entry, cssStyle, name);
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "sup") == 0 || strcmp(name, "sub") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    StyleStackEntry entry;
    entry.depth = self->depth;
    if (strcmp(name, "sup") == 0) {
      entry.hasSup = true;
      entry.sup = true;
    } else {
      entry.hasSub = true;
      entry.sub = true;
    }
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "span") == 0 || !isHeaderOrBlock(name)) {
    // Inline box geometry is not modelled, but an EMPTY inline element with horizontal margin or
    // padding exists only to make a gap (a spacer span between a run-in "Q:" label and its
    // text). Without one the inline boundary glues the neighbouring words, so its end becomes a
    // word break. Elements with text (drop caps, small caps) are left alone: characterData
    // cancels the gap.
    if (self->spacerGapDepth < 0 && (hasPositiveLength(cssStyle.hasMarginLeft(), cssStyle.marginLeft) ||
                                     hasPositiveLength(cssStyle.hasMarginRight(), cssStyle.marginRight) ||
                                     hasPositiveLength(cssStyle.hasPaddingLeft(), cssStyle.paddingLeft) ||
                                     hasPositiveLength(cssStyle.hasPaddingRight(), cssStyle.paddingRight))) {
      self->spacerGapDepth = self->depth;
    }
    // A floated or oversized span opening a paragraph is a hand-made drop cap.
    if (self->tableDepth == 0 && !self->insidePre() && self->dropCap.length == 0 && self->dropCap.spanDepth < 0 &&
        self->partWordBufferIndex == 0 && self->currentTextBlock && self->currentTextBlock->isEmpty()) {
      const uint8_t lines = dropCapLines(cssStyle);
      if (lines > 0) {
        self->dropCap.spanDepth = self->depth;
        self->dropCap.lines = lines;
        self->dropCap.firstLetterPending = false;
        self->dropCap.bold = self->effectiveBold || self->boldUntilDepth < self->depth ||
                             (cssStyle.hasFontWeight() && cssStyle.fontWeight == CssFontWeight::Bold);
      }
    }
    // Handle span and other inline elements for CSS styling.
    const bool inheritedTableTextAlign = self->tableDepth >= 1 && cssStyle.hasTextAlign();
    StyleStackEntry caseAndSize;
    self->applyCaseAndSizeToEntry(caseAndSize, cssStyle, name);
    if (cssStyle.hasFontWeight() || cssStyle.hasFontStyle() || cssStyle.hasTextDecoration() ||
        cssStyle.hasDirection() || cssStyle.hasVerticalAlign() || cssStyle.hasTextTransform() ||
        caseAndSize.hasSmallCaps || caseAndSize.fontScale > 0.0f || inheritedTableTextAlign) {
      // Flush buffer before style change so preceding text gets current style
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      StyleStackEntry entry;
      entry.depth = self->depth;  // Track depth for matching pop
      if (cssStyle.hasFontWeight()) {
        entry.hasBold = true;
        entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
      }
      if (cssStyle.hasFontStyle()) {
        entry.hasItalic = true;
        entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
      }
      applyTextDecorationToEntry(entry, cssStyle);
      applyDirectionToEntry(entry, cssStyle);
      entry.setsParagraphDirection = strcmp(name, "html") == 0 || strcmp(name, "body") == 0;
      if (inheritedTableTextAlign) {
        entry.hasTextAlign = true;
        entry.textAlign = cssStyle.textAlign;
      }
      applyVerticalAlignToEntry(entry, cssStyle);
      if (cssStyle.hasTextTransform()) {
        entry.hasTextTransform = true;
        entry.textTransform = cssStyle.textTransform;
      }
      entry.hasSmallCaps = caseAndSize.hasSmallCaps;
      entry.smallCaps = caseAndSize.smallCaps;
      entry.fontScale = caseAndSize.fontScale;
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();
    }
  }

  // Unprocessed tag, just increasing depth and continue forward
  self->depth += 1;
}

void XMLCALL ChapterHtmlSlimParser::characterData(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  const bool countVisibleOffsets = self->insideBody && self->nonVisibleTextDepth == 0 && !self->syntheticCharacterData;
  const uint32_t callbackVisibleOffset = self->visibleTextOffset;
  if (self->spacerGapDepth >= 0 || self->spanAnchorDepth >= 0) {
    for (int i = 0; i < len; i++) {
      if (!isspace(static_cast<unsigned char>(s[i]))) {
        self->spacerGapDepth = -1;   // has text: not a spacer
        self->spanAnchorDepth = -1;  // has text: a wrapper span, not a marker
        self->spanAnchorId.clear();
        break;
      }
    }
  }
  if (countVisibleOffsets) {
    const unsigned char* ptr = reinterpret_cast<const unsigned char*>(s);
    const unsigned char* end = ptr + len;
    while (ptr < end) {
      utf8NextCodepoint(&ptr);
      self->visibleTextOffset++;
    }
  }

  // Nested content needs an enclosing bounded cell collector.
  if (self->tableDepth > 1 && !self->insideTableCell) {
    return;
  }

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    return;
  }

  // Collect ruby text instead of normal word processing.
  if (self->collectingRubyText) {
    self->rubyTextBuffer.append(s, len);
    return;
  }

  if (self->tableDepth == 1 && !self->insideTableCell) {
    bool onlyWhitespace = true;
    for (int i = 0; i < len; ++i) {
      if (!isWhitespace(s[i])) {
        onlyWhitespace = false;
        break;
      }
    }
    if (onlyWhitespace) {
      return;
    }
  }

  // Recreate flow storage for valid text (for example a caption) after a row.
  if (!self->currentTextBlock) {
    const BlockStyle flowStyle =
        self->blockStyleStack.empty() ? BlockStyle() : self->blockStyleStack.back().withoutBottom();
    self->currentTextBlock = makeUniqueNoThrow<ParsedText>(self->paragraphSpacing != 0, self->hyphenationEnabled,
                                                           self->focusReadingEnabled, flowStyle);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: text block for character data");
      return;
    }
    self->wordsExtractedInBlock = 0;
  }

  // Collect footnote link display text (for the number label)
  // Skip whitespace and brackets to normalize noterefs like "[1]" → "1"
  if (self->insideFootnoteLink) {
    int start = 0;
    int end = len - 1;

    // Example input and output texts:
    // "     [  12  ]   " => "12"
    // "   turn to 256  " => "turn to 256"

    // Ignore leading whitespaces and left square brackets
    while (start < len && (isWhitespace(s[start]) || (s[start] == '['))) {
      ++start;
    }

    // Ignore trailing whitespaces and right square brackets
    while (end >= start && (isWhitespace(s[end]) || (s[end] == ']'))) {
      --end;
    }

    // Extract footnote link text
    for (int i = start; (self->currentFootnoteLinkTextLen < sizeof(self->currentFootnote.number) - 1) && (i <= end);
         ++i) {
      self->currentFootnote.number[self->currentFootnoteLinkTextLen++] = s[i];
    }
    self->currentFootnote.number[self->currentFootnoteLinkTextLen] = '\0';
  }

  uint32_t nextCodepointOffset = callbackVisibleOffset;
  for (int i = 0; i < len; i++) {
    const uint32_t codepointOffset = nextCodepointOffset;
    if (countVisibleOffsets && (static_cast<uint8_t>(s[i]) & 0xC0) != 0x80) {
      nextCodepointOffset++;
    }

    if (self->insidePre()) {
      if (s[i] == '\r') continue;
      if (s[i] == '\n') {
        if (self->partWordBufferIndex > 0) self->flushPartWordBuffer();
        if (self->preSawText && self->prePendingNewlines < 8) self->prePendingNewlines++;
        self->preAtLineStart = true;
        self->preIndentSpaces = 0;
        self->nextWordContinues = false;
        continue;
      }
      if (self->prePendingNewlines > 0) self->breakPreLine();
      self->preSawText = true;
      if (s[i] == ' ' || s[i] == '\t') {
        if (self->preAtLineStart) {
          // Indentation becomes the line's first-line indent: as glued space tokens it would
          // make an unbreakable run with a long first word and push blank lines out.
          constexpr uint8_t MAX_PRE_INDENT_SPACES = 32;
          self->preIndentSpaces = static_cast<uint8_t>(
              std::min<int>(self->preIndentSpaces + (s[i] == '\t' ? 4 : 1), MAX_PRE_INDENT_SPACES));
          continue;
        }
      } else if (self->preAtLineStart) {
        self->preAtLineStart = false;
        if (self->currentTextBlock && self->preIndentSpaces > 0) {
          self->currentTextBlock->setPreformatted(self->preIndentSpaces);
        }
        self->preIndentSpaces = 0;
      }
    }

    // Initial-letter capture: a drop-cap span takes all of its text; ::first-letter takes
    // leading punctuation plus the block's first letter.
    const bool capturingSpan = self->dropCap.spanDepth >= 0;
    if (capturingSpan || (self->dropCap.firstLetterPending && !isWhitespace(s[i]) && self->partWordBufferIndex == 0 &&
                          !self->insideFootnoteLink && self->currentTextBlock && self->currentTextBlock->isEmpty())) {
      if (isWhitespace(s[i]) || unicodeSpaceLen(s, i, len) > 0) {
        // Several words: not an initial letter after all.
        if (self->dropCap.length > 0) self->cancelDropCapToWord();
      } else {
        const auto lead = static_cast<uint8_t>(s[i]);
        const int codepointLength = std::min(len - i, lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4)));
        // Where the word starts if the capture is cancelled back into it.
        if (self->dropCap.length == 0) self->partWordVisibleOffset = codepointOffset;
        if (self->captureDropCapCodepoint(s + i, codepointLength)) {
          i += codepointLength - 1;
          continue;
        }
      }
    }

    const int uspace = unicodeSpaceLen(s, i, len);
    if (isWhitespace(s[i]) || uspace > 0) {
      // Currently looking at whitespace, if there's anything in the partWordBuffer, flush it
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      // Whitespace is a real word boundary — reset continuation state
      self->nextWordContinues = false;
      self->capitalizePending = true;
      // Skip the whitespace char (continuation bytes add nothing to the visible offset)
      if (uspace > 0) i += uspace - 1;
      continue;
    }

    // Detect U+00A0 (non-breaking space, UTF-8: 0xC2 0xA0) or
    //        U+202F (narrow no-break space, UTF-8: 0xE2 0x80 0xAF).
    //
    // Both are rendered as a visible space but must never allow a line break around them.
    // We split the no-break space into its own word token and link the surrounding words
    // with continuation flags so the layout engine treats them as an indivisible group.
    //
    // Example: "200&#xA0;Quadratkilometer" or "200&#x202F;Quadratkilometer"
    //   Input bytes:  "200\xC2\xA0Quadratkilometer"  (or 0xE2 0x80 0xAF for U+202F)
    //   Tokens produced:
    //     [0] "200"               continues=false
    //     [1] " "                 continues=true   (attaches to "200", no gap)
    //     [2] "Quadratkilometer"  continues=true   (attaches to " ", no gap)
    //
    //   The continuation flags prevent the line-breaker from inserting a line break
    //   between "200" and "Quadratkilometer". However, "Quadratkilometer" is now a
    //   standalone word for hyphenation purposes, so Liang patterns can produce
    //   "200 Quadrat-" / "kilometer" instead of the unusable "200" / "Quadratkilometer".
    if (static_cast<uint8_t>(s[i]) == 0xC2 && i + 1 < len && static_cast<uint8_t>(s[i + 1]) == 0xA0) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->partWordVisibleOffset = codepointOffset;
      self->nextWordContinues = true;  // Attach space to previous word (no break).
      self->flushPartWordBuffer();

      self->nextWordContinues = true;  // Next real word attaches to this space (no break).
      self->capitalizePending = true;

      i++;  // Skip the second byte (0xA0)
      continue;
    }

    // U+202F (narrow no-break space) and U+2007 (figure space) — identical logic to U+00A0 above.
    if (static_cast<uint8_t>(s[i]) == 0xE2 && i + 2 < len && static_cast<uint8_t>(s[i + 1]) == 0x80 &&
        (static_cast<uint8_t>(s[i + 2]) == 0xAF || static_cast<uint8_t>(s[i + 2]) == 0x87)) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->partWordVisibleOffset = codepointOffset;
      self->nextWordContinues = true;
      self->flushPartWordBuffer();

      self->nextWordContinues = true;
      self->capitalizePending = true;

      i += 2;  // Skip the remaining two bytes
      continue;
    }

    // Skip Zero Width No-Break Space / BOM (U+FEFF) = 0xEF 0xBB 0xBF
    const XML_Char FEFF_BYTE_1 = static_cast<XML_Char>(0xEF);
    const XML_Char FEFF_BYTE_2 = static_cast<XML_Char>(0xBB);
    const XML_Char FEFF_BYTE_3 = static_cast<XML_Char>(0xBF);

    if (s[i] == FEFF_BYTE_1) {
      // Check if the next two bytes complete the 3-byte sequence
      if ((i + 2 < len) && (s[i + 1] == FEFF_BYTE_2) && (s[i + 2] == FEFF_BYTE_3)) {
        // Sequence 0xEF 0xBB 0xBF found!
        i += 2;    // Skip the next two bytes
        continue;  // Move to the next iteration
      }
    }

    // If we're about to run out of space, then cut the word off and start a new one.
    // For CJK text (no spaces), this is the primary word-breaking mechanism.
    // We must avoid splitting multi-byte UTF-8 sequences across word boundaries,
    // otherwise the trailing bytes become orphaned continuation bytes that the
    // decoder can't interpret.
    if (self->partWordBufferIndex >= MAX_WORD_SIZE) {
      int safeLen = utf8SafeTruncateBuffer(self->partWordBuffer, self->partWordBufferIndex);

      if (safeLen < self->partWordBufferIndex && safeLen > 0) {
        // Incomplete UTF-8 sequence at the end — save it before flushing
        int overflow = self->partWordBufferIndex - safeLen;
        uint32_t overflowVisibleOffset = self->partWordVisibleOffset;
        const unsigned char* offsetPtr = reinterpret_cast<const unsigned char*>(self->partWordBuffer);
        const unsigned char* const safeEnd = offsetPtr + safeLen;
        while (offsetPtr < safeEnd) {
          utf8NextCodepoint(&offsetPtr);
          overflowVisibleOffset++;
        }
        char saved[4];
        for (int j = 0; j < overflow; j++) {
          saved[j] = self->partWordBuffer[safeLen + j];
        }
        self->partWordBufferIndex = safeLen;
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
        for (int j = 0; j < overflow; j++) {
          self->partWordBuffer[j] = saved[j];
        }
        self->partWordBufferIndex = overflow;
        self->partWordVisibleOffset = overflowVisibleOffset;
      } else {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
    }

    if (self->partWordBufferIndex == 0) {
      self->partWordVisibleOffset = codepointOffset;
    }
    self->partWordBuffer[self->partWordBufferIndex++] = s[i];
  }

  // If we have a large number of words buffered up, perform the layout and consume out all but the last line.
  // Spotted when reading Intermezzo, there are some really long text blocks in there.
  self->flushLongTextBlockIfNeeded();
}

void XMLCALL ChapterHtmlSlimParser::defaultHandlerExpand(void* userData, const XML_Char* s, const int len) {
  // Check if this looks like an entity reference (&...;)
  if (len >= 3 && s[0] == '&' && s[len - 1] == ';') {
    const char* utf8Value = lookupHtmlEntity(s, static_cast<size_t>(len));
    if (utf8Value != nullptr) {
      // Known entity: expand to its UTF-8 value
      characterData(userData, utf8Value, strlen(utf8Value));
      return;
    }
    // Unknown entity: preserve original &...; sequence
    characterData(userData, s, len);
    return;
  }
  // Not an entity we recognize - skip it
}

void XMLCALL ChapterHtmlSlimParser::endElement(void* userData, const XML_Char* name) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->nonVisibleTextDepth > 0) {
    self->nonVisibleTextDepth--;
  }

  // Ruby text: </rt> distributes ruby to base words, </ruby> resets ruby state
  if (strcmp(name, "rt") == 0) {
    self->collectingRubyText = false;
    // Furigana off: the annotation is collected (so it never reaches the page) and dropped here.
    if (self->inRuby && self->currentTextBlock && self->furiganaEnabled) {
      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      const int baseWordCount = currentWordCount - self->rubyStartWordIndex;
      std::string cleanRuby = trimAndNormalize(self->rubyTextBuffer);
      if (!cleanRuby.empty()) {
        if (baseWordCount > 0) {
          self->currentTextBlock->setRubyGroupAt(self->rubyStartWordIndex, baseWordCount, cleanRuby);
          self->rubyStartWordIndex = currentWordCount;
        } else if (self->rubyStartWordIndex > 0) {
          int leaderIdx = self->rubyStartWordIndex - 1;
          while (leaderIdx >= 0 &&
                 (self->currentTextBlock->getWordStyleAt(leaderIdx) & EpdFontFamily::RUBY_CONTINUE) != 0) {
            leaderIdx--;
          }
          if (leaderIdx >= 0) {
            std::string prevRuby = self->currentTextBlock->getRubyTextAt(leaderIdx);
            self->currentTextBlock->setRubyForWordAt(leaderIdx, prevRuby + cleanRuby);
          }
        }
      }
    }
    self->rubyTextBuffer.clear();
    // Inline close: the next base (e.g. 字 in <ruby>漢<rt>かん</rt>字<rt>じ</rt></ruby>) joins the
    // preceding base with no space. Real whitespace in the source resets this in characterData().
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->nextWordContinues = true;
    }
    self->depth -= 1;
    return;
  }
  if (strcmp(name, "ruby") == 0 && self->inRuby) {
    self->inRuby = false;
    self->rubyStartWordIndex = -1;
    self->rubyTextBuffer.clear();
    // Inline close: text following </ruby> joins the annotated base with no space. Real
    // whitespace in the source resets this in characterData() (#2768).
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->nextWordContinues = true;
    }
    self->depth -= 1;
    return;
  }

  // Check if any style state will change after we decrement depth
  // If so, we MUST flush the partWordBuffer with the CURRENT style first
  // Note: depth hasn't been decremented yet, so we check against (depth - 1)
  const bool willPopStyleStack =
      !self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth - 1;
  const bool willClearBold = self->boldUntilDepth == self->depth - 1;
  const bool willClearItalic = self->italicUntilDepth == self->depth - 1;

  const bool styleWillChange = willPopStyleStack || willClearBold || willClearItalic;
  const bool headerOrBlockTag = isHeaderOrBlock(name);
  const bool tableStructuralTag = isTableStructuralTag(name);
  const bool insideSkippedSubtree = self->depth - 1 >= self->skipUntilDepth;

  if (!insideSkippedSubtree && self->tableDepth > 1 && strcmp(name, "table") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->nextWordContinues = false;
    self->tableDepth -= 1;
    self->depth -= 1;
    LOG_DBG("EHP", "nested table flattened into enclosing cell");
    return;
  }

  if (!insideSkippedSubtree && self->tableDepth >= 1 && self->insideTableCell && headerOrBlockTag) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->noteTableCellBreak();
    self->closeCellBlockLanguage();
    self->nextWordContinues = false;
    self->depth -= 1;
    return;
  }

  // Flush buffer with current style BEFORE any style changes
  if (self->partWordBufferIndex > 0) {
    // Flush if style will change OR if we're closing a block/structural element
    const bool isInlineTag = !headerOrBlockTag && !tableStructuralTag &&
                             !matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS)) && self->depth != 1;
    const bool shouldFlush = styleWillChange || headerOrBlockTag || matches(name, BOLD_TAGS, std::size(BOLD_TAGS)) ||
                             matches(name, ITALIC_TAGS, std::size(ITALIC_TAGS)) ||
                             matches(name, UNDERLINE_TAGS, std::size(UNDERLINE_TAGS)) ||
                             matches(name, LINETHROUGH_TAGS, std::size(LINETHROUGH_TAGS)) || tableStructuralTag ||
                             matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS)) || self->depth == 1;

    if (shouldFlush) {
      self->flushPartWordBuffer();
      // If closing an inline element, the next word fragment continues the same visual word
      if (isInlineTag) {
        self->nextWordContinues = true;
      }
    }
  }

  // A captured letter without body text is ordinary block content.
  if (headerOrBlockTag && strcmp(name, "br") != 0 && !insideSkippedSubtree && self->currentTextBlock &&
      self->currentTextBlock->isEmpty() && self->dropCap.length > 0) {
    self->cancelDropCapToWord();
    self->flushPartWordBuffer();
  }

  self->depth -= 1;

  // The captured drop-cap letter waits for its block's layout.
  if (self->dropCap.spanDepth == self->depth) {
    self->dropCap.spanDepth = -1;
  }

  // Closing a footnote link — create entry from collected text and href
  if (self->insideFootnoteLink && self->depth == self->footnoteLinkDepth) {
    if (self->currentFootnote.number[0] != '\0' && self->currentFootnote.href[0] != '\0') {
      FootnoteEntry entry;
      strncpy(entry.number, self->currentFootnote.number, sizeof(entry.number) - 1);
      entry.number[sizeof(entry.number) - 1] = '\0';
      strncpy(entry.href, self->currentFootnote.href, sizeof(entry.href) - 1);
      entry.href[sizeof(entry.href) - 1] = '\0';
      int wordIndex =
          self->wordsExtractedInBlock + (self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0);
      self->pendingFootnotes.push_back({wordIndex, entry});
    }
    self->insideFootnoteLink = false;
    self->currentFootnoteLinkId = 0;
  }

  // Leaving skip
  if (self->skipUntilDepth == self->depth) {
    self->skipUntilDepth = INT_MAX;
  }

  // Leaving <pre>: trailing newlines before </pre> are dropped.
  if (self->preDepth == self->depth) {
    self->preDepth = INT_MAX;
    self->prePendingNewlines = 0;
    if (self->preBoxActive) {
      // Lay out the last line now, while the box is still open, without a paragraph gap.
      self->suppressParagraphGap = true;
      self->startNewTextBlock(self->blockStyleStack.back().withoutTop().withoutBottom());
      self->suppressParagraphGap = false;
      if (self->preBoxTop >= 0) self->currentPageNextY += self->preBoxPadV;
      self->emitPreBox();
      self->preBoxActive = false;
      // The last line is already laid out, so the closing margin goes on top of the next block,
      // where it collapses with that block's own top margin.
      if (self->currentTextBlock) {
        BlockStyle next = self->currentTextBlock->getBlockStyle();
        next.marginTop = std::max<int16_t>(next.marginTop, self->blockStyleStack.back().marginTop);
        self->currentTextBlock->setBlockStyle(next);
      }
    }
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    self->closeTableCell();
    self->nextWordContinues = false;
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && (strcmp(name, "tr") == 0)) {
    self->finishTableRow();
    self->nextWordContinues = false;
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && strcmp(name, "table") == 0) {
    self->finishTableRow();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
    }
    self->currentTextBlock.reset();
    self->tableDepth = 0;
    self->insideTableCell = false;
    self->tableRowStacked = false;
    self->tableRowsSpannedRemaining = 0;
    self->tableCellBreakCount = 0;
    self->tableRowCellIndex = 0;
    self->pendingFirstCell.reset();
    self->tableCellTextBytes = 0;
    self->tableRowCells.clear();
    self->nextWordContinues = false;

    const BlockStyle flowStyle =
        self->blockStyleStack.empty() ? BlockStyle() : self->blockStyleStack.back().withoutBottom();
    self->currentTextBlock = makeUniqueNoThrow<ParsedText>(self->paragraphSpacing != 0, self->hyphenationEnabled,
                                                           self->focusReadingEnabled, flowStyle);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: text block after table");
    }
    self->wordsExtractedInBlock = 0;
  }

  // Leaving bold tag
  if (self->boldUntilDepth == self->depth) {
    self->boldUntilDepth = INT_MAX;
  }

  // Leaving heading: the block opened after it hyphenates again
  if (self->headingDepth == self->depth) {
    self->headingDepth = INT_MAX;
  }

  if (self->lineBreakParaDepth == self->depth) {
    self->lineBreakParaDepth = INT_MAX;
  }

  // Leaving italic tag
  if (self->italicUntilDepth == self->depth) {
    self->italicUntilDepth = INT_MAX;
  }

  if (self->spacerGapDepth >= 0 && self->spacerGapDepth >= self->depth) {
    self->spacerGapDepth = -1;
    self->breakInlineWord();
  }

  if (self->spanAnchorDepth >= 0 && self->spanAnchorDepth >= self->depth) {
    self->spanAnchorDepth = -1;
    self->placeInlineAnchor(std::move(self->spanAnchorId));
    self->spanAnchorId.clear();
  }

  // Pop from inline style stack if we pushed an entry at this depth
  // This handles all inline elements: b, i, u, span, etc.
  if (!self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth) {
    self->inlineStyleStack.pop_back();
    self->updateEffectiveInlineStyle();
  }

  // Clear block style when leaving header or block elements
  if (headerOrBlockTag && !insideSkippedSubtree) {
    self->currentCssStyle.reset();
    self->updateEffectiveInlineStyle();

    // br is self-closing and not a container — it doesn't push/pop the stack.
    if (strcmp(name, "br") != 0 && self->blockStyleStack.size() > 1) {
      // Apply closing element's bottom margin to the current text block so
      // container spacing appears after the element's content (on the last child),
      // not on the first child via the empty-block merge in startNewTextBlock.
      if (self->currentTextBlock) {
        const auto style = self->currentTextBlock->getBlockStyle();
        self->currentTextBlock->setBlockStyle(style.addBottom(self->blockStyleStack.back()));
      }
      const bool breakAfter = self->blockStyleStack.back().pageBreakAfter;
      self->blockStyleStack.pop_back();
      // Start a new text block with the parent style to prevent subsequent bare text
      // from inheriting the closed block style (e.g. alignment or margins).
      // Vertical margins and paddings are stripped
      self->startNewTextBlock(self->blockStyleStack.back().withoutTop().withoutBottom());
      // A closed element's ::first-line must not reach the next paragraph through a reused block.
      if (self->currentTextBlock) self->currentTextBlock->setFirstLineSize(0);
      self->updateEffectiveInlineStyle();
      if (self->boxScopeCount > 0 && self->boxScopes[self->boxScopeCount - 1].depth == self->depth) {
        self->closeBoxScope();
      }
      // Set after the closing element's own text was laid out above.
      if (breakAfter) self->pendingPageBreak = true;
    }

    // </li> closes: if the bullet never got inline text (empty <li> or <li> with only
    // block children that were flushed), clear the flag so the next sibling doesn't
    // merge into this block.
    if (strcmp(name, "li") == 0) {
      self->listItemBulletOnly = false;
    }
  }

  // </ul> or </ol> closes: pop its list context so a following sibling list at the
  // same nesting level starts its own counter/style instead of inheriting this one's.
  // Guarded by depth (not just tag name + non-empty stack): a display:none <ul>/<ol>
  // returns early in startElement without ever pushing a context (see the
  // hasDisplay()/CssDisplay::None branch above), so its closing tag must not pop
  // the *parent* list's context out from under still-unprocessed siblings.
  if ((strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0) && !self->listStack.empty() &&
      self->listStack.back().depth == self->depth) {
    self->listStack.pop_back();
  }
  if (strcmp(name, "body") == 0) {
    self->insideBody = false;
  }
  if (strcmp(name, "html") == 0) {
    self->htmlEnded_ = true;
  }
}

ChapterHtmlSlimParser::~ChapterHtmlSlimParser() { abortParse(); }

bool ChapterHtmlSlimParser::detectBodyFont() {
  // The probe's frame table is too big for the build task's stack.
  auto probe = makeUniqueNoThrow<BodyFontProbe>(*cssParser);
  if (!probe) {
    LOG_ERR("EHP", "OOM: body font probe");
    return false;
  }
  probe->attach(xmlParser_);
  size_t consumed = 0;
  while (parseFile_.available() > 0 && consumed < BODY_FONT_SCAN_BYTES) {
    void* const buffer = XML_GetBuffer(xmlParser_, PARSE_BUFFER_SIZE);
    if (!buffer) {
      LOG_ERR("EHP", "OOM: body font scan buffer");
      return false;
    }
    const int got = parseFile_.read(buffer, PARSE_BUFFER_SIZE);
    if (got <= 0) break;  // end of file, or a read error the layout pass reports
    const size_t length = static_cast<size_t>(got);
    consumed += length;
    // Malformed XML is reported by the layout pass.
    if (XML_ParseBuffer(xmlParser_, static_cast<int>(length), parseFile_.available() == 0) == XML_STATUS_ERROR) break;
  }
  bodyFontFamily = probe->family();
  LOG_DBG("EHP", "Body font %08x from %u bytes", static_cast<unsigned>(bodyFontFamily),
          static_cast<unsigned>(consumed));
  if (!XML_ParserReset(xmlParser_, nullptr) || !parseFile_.seek(0)) {
    LOG_ERR("EHP", "Failed to rewind after body font scan");
    return false;
  }
  bodyFontDetected = true;
  return true;
}

bool ChapterHtmlSlimParser::beginParse() {
  htmlEnded_ = false;
  // Initialize block style stack with a root entry representing "no ancestor block elements".
  // The user's paragraph alignment is set as the default so child elements without explicit
  // text-align inherit it correctly through getCombinedBlockStyle.
  BlockStyle rootBlockStyle;
  rootBlockStyle.alignment = (this->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                                 ? CssTextAlign::Justify
                                 : static_cast<CssTextAlign>(this->paragraphAlignment);
  blockStyleStack.clear();
  blockStyleStack.reserve(8);
  blockStyleStack.push_back(rootBlockStyle);

  listStack.clear();
  listStack.reserve(4);
  tableDepth = 0;
  insideTableCell = false;
  tableRowStacked = false;
  tableRowsSpannedRemaining = 0;
  tableCellBreakCount = 0;
  tableRowCellIndex = 0;
  pendingFirstCell.reset();
  tableCellTextBytes = 0;
  tableRowCells.clear();
  for (auto& lines : tableCellLines) {
    lines.clear();
  }
  tableLineVisibleOffsets.clear();

  auto paragraphAlignmentBlockStyle = BlockStyle();
  paragraphAlignmentBlockStyle.textAlignDefined = true;
  const auto align = rootBlockStyle.alignment;
  paragraphAlignmentBlockStyle.alignment = align;
  startNewTextBlock(paragraphAlignmentBlockStyle);

  xmlParser_ = XML_ParserCreate(nullptr);
  if (!xmlParser_) {
    LOG_ERR("EHP", "Couldn't allocate memory for parser");
    return false;
  }

  // Handle HTML entities (like &nbsp;) that aren't in XML spec or DTD
  // Using DefaultHandlerExpand preserves normal entity expansion from DOCTYPE
  XML_SetDefaultHandlerExpand(xmlParser_, defaultHandlerExpand);

  if (!Storage.openFileForRead("EHP", filepath, parseFile_)) {
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
    return false;
  }

  // Get file size to decide whether to show indexing popup.
  if (popupFn && parseFile_.size() >= MIN_SIZE_FOR_POPUP) {
    popupFn();
  }

  bodyFontFamily = 0;
  bodyFontDetected = false;
  usedEmbeddedCount = 0;
  std::fill(std::begin(usedEmbedded), std::end(usedEmbedded), EmbeddedFonts::Use{});
  if (publisherFonts == 1 && embeddedStyle && cssParser && EmbeddedFonts::active()) {
    if (!detectBodyFont()) {
      parseFile_.close();
      destroyXmlParser(xmlParser_);
      xmlParser_ = nullptr;
      return false;
    }
    // XML_ParserReset dropped the handlers.
    XML_SetDefaultHandlerExpand(xmlParser_, defaultHandlerExpand);
  }

  XML_SetUserData(xmlParser_, this);
  XML_SetElementHandler(xmlParser_, startElement, endElement);
  XML_SetCharacterDataHandler(xmlParser_, characterData);

  parseStartTime_ = millis();
  return true;
}

ChapterHtmlSlimParser::ParseStatus ChapterHtmlSlimParser::parseStep(const size_t chunkBytes) {
  const size_t want = chunkBytes == 0 || chunkBytes > PARSE_BUFFER_SIZE ? PARSE_BUFFER_SIZE : chunkBytes;
  void* const buf = XML_GetBuffer(xmlParser_, static_cast<int>(want));
  if (!buf) {
    LOG_ERR("EHP", "Couldn't allocate memory for buffer");
    SdDebugLog::log("EHP", "PARSE-FAIL buffer OOM at=%lu free=%u largest8=%u",
                    static_cast<unsigned long>(parseBytesConsumed()), (unsigned)esp_get_free_heap_size(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    outOfMemory_ = true;
    return ParseStatus::Error;
  }

  const int got = parseFile_.read(buf, want);

  if (got < 0 || (got == 0 && parseFile_.available() > 0)) {
    LOG_ERR("EHP", "File read error");
    SdDebugLog::log("EHP", "PARSE-FAIL SD read error at=%lu left=%lu", static_cast<unsigned long>(parseBytesConsumed()),
                    static_cast<unsigned long>(parseFile_.available()));
    return ParseStatus::Error;
  }
  const size_t len = static_cast<size_t>(got);

  const int done = parseFile_.available() == 0;

  if (XML_ParseBuffer(xmlParser_, static_cast<int>(len), done) == XML_STATUS_ERROR) {
    if (htmlEnded_) {
      LOG_DBG("EHP", "Ignoring trailing data after </html>: %s", XML_ErrorString(XML_GetErrorCode(xmlParser_)));
      return ParseStatus::Done;
    }
    const XML_Error code = XML_GetErrorCode(xmlParser_);
    LOG_ERR("EHP", "Parse error at line %lu:\n%s", XML_GetCurrentLineNumber(xmlParser_), XML_ErrorString(code));
    // The X3 has no serial, so the cause goes to the SD log too. Expat running out of memory is
    // a low-heap stop, not bad markup, and is reported as one.
    SdDebugLog::log("EHP", "PARSE-FAIL xml code=%d \"%s\" line=%lu col=%lu byte=%ld free=%u largest8=%u",
                    static_cast<int>(code), XML_ErrorString(code),
                    static_cast<unsigned long>(XML_GetCurrentLineNumber(xmlParser_)),
                    static_cast<unsigned long>(XML_GetCurrentColumnNumber(xmlParser_)),
                    static_cast<long>(XML_GetCurrentByteIndex(xmlParser_)), (unsigned)esp_get_free_heap_size(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (code == XML_ERROR_NO_MEMORY) outOfMemory_ = true;
    return ParseStatus::Error;
  }

  return done ? ParseStatus::Done : ParseStatus::More;
}

void ChapterHtmlSlimParser::abortParse() {
  if (xmlParser_) {
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
  }
  // Only close the file if it was successfully opened in beginParse()
  if (parseFile_.isOpen()) {
    parseFile_.close();
  }
}

bool ChapterHtmlSlimParser::finishParse() {
  if (xmlParser_) {
    LOG_DBG("EHP", "Time to parse and build pages: %lu ms", millis() - parseStartTime_);
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
  }
  parseFile_.close();

  // An unclosed table can leave its first cell held: hand it to the last-page flush as one block.
  if (pendingFirstCell) {
    if (currentTextBlock) {
      emitTableCellParagraphs(std::move(pendingFirstCell), pendingFirstCellLang);
    } else {
      currentTextBlock = std::move(pendingFirstCell);
    }
  }

  // Process last page if there is still text
  if (currentTextBlock) {
    makePages();
    flushAllPendingAnchors(static_cast<uint16_t>(completedPageCount));  // the trailing page
    setCurrentPageVisibleOffset(visibleTextOffset);
    emitCurrentPage();
    completedPageCount++;
    currentPage.reset();
    currentTextBlock.reset();
  }
  // No trailing block: anything still pending goes on the last emitted page.
  flushAllPendingAnchors(static_cast<uint16_t>(completedPageCount > 0 ? completedPageCount - 1 : 0));

  // makePages() above can latch outOfMemory_ for the trailing block. Report it: the XML
  // parser is already torn down here, so parseStep() will never see this one.
  return !outOfMemory_;
}

bool ChapterHtmlSlimParser::parseAndBuildPages() {
  if (!beginParse()) {
    return false;
  }
  for (;;) {
    const ParseStatus status = parseStep();
    if (status == ParseStatus::Error) {
      abortParse();
      return false;
    }
    if (status == ParseStatus::Done) {
      break;
    }
  }
  return finishParse();
}

void ChapterHtmlSlimParser::signalOutOfMemory(const char* where) {
  LOG_ERR("EHP", "OOM during layout: %s", where);
  // Untethered diagnostics: record WHICH allocation site could not be satisfied and the heap state
  // at that instant. Comparing free vs largest8 tells us whether the wall was total heap or (the
  // usual case) a fragmented largest-block — the actionable signal for tuning the soft-flush cap.
  SdDebugLog::log("EHP", "LAYOUT-OOM at=%s free=%u largest8=%u", where, (unsigned)esp_get_free_heap_size(),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  outOfMemory_ = true;
  if (xmlParser_) {
    XML_StopParser(xmlParser_, XML_FALSE);
  }
}

void ChapterHtmlSlimParser::reserveRubyBand(TextBlock& line) const {
  static const uint16_t kJapanese = OtherLanguage::code("ja");
  if (furiganaEnabled && bookLanguage == kJapanese) line.setReserveRuby(true);
}

void ChapterHtmlSlimParser::addLineToPage(std::shared_ptr<TextBlock> line, const uint32_t visibleOffset) {
  reserveRubyBand(*line);
  const int lineFont = line->blockFontId(fontId);
  const int lineHeight = renderer.getLineHeight(lineFont, lineCompressionFor(*line)) +
                         line->getRubyShift(renderer.getFontAscenderSize(lineFont));

  if (!currentPage) {
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      signalOutOfMemory("addLineToPage: initial page");
      return;
    }
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }

  // The lines tracked for carrying are this page's; a page any other path completed has none.
  if (recentLinesPage != completedPageCount) {
    recentLineCount = 0;
    paragraphLinesOnPage = 0;
    keepWithNextLines = 0;
    recentLinesPage = completedPageCount;
  }

  // An open <pre> keeps room for its bottom padding and restarts its outline on the next page.
  const int boxPad = preBoxActive ? preBoxPadV : 0;
  // The line fits when its glyphs do: the line spacing below them is only needed when another
  // line follows, so the page's last line may end its glyph box at the viewport's foot.
  const int fitHeight = std::min(
      lineHeight, line->getRubyShift(renderer.getFontAscenderSize(lineFont)) + renderer.getFontInkHeight(lineFont));
  notePageGap();
  bool fits = currentPageNextY + fitHeight + boxPad <= viewportHeight;
  // A line that misses by a little goes on this page with the page's paragraph gaps tightened.
  if (!fits) fits = shrinkGapsToFit(currentPageNextY + fitHeight + boxPad - viewportHeight);
  size_t paragraphLines = 0;
  size_t carry = !fits && !preBoxActive && tableDepth == 0 ? linesToCarry(paragraphLines) : 0;
  // A paragraph's lone first or last line moves only when the page's gaps can take up the room it
  // leaves; otherwise the page fills and the line stands alone. A heading still always moves.
  if (carry > 0 && carry == paragraphLines && !gapsCanAbsorbCarry(carry)) {
    carry = 0;
    paragraphLines = 0;
  }
  if (carry > 0) {
    pageLostCarriedLines = true;
    breakPageCarryingLines(carry, paragraphLines, visibleOffset);
    if (outOfMemory_) return;
  } else if (!fits) {
    if (preBoxActive) emitPreBox();
    setCurrentPageVisibleOffset(visibleOffset);
    emitCurrentPage();
    completedPageCount++;
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      signalOutOfMemory("addLineToPage: page break");
      return;
    }
    currentPageNextY = static_cast<int16_t>(boxPad);
    currentPageVisibleOffsetSet = false;
    recentLineCount = 0;
    paragraphLinesOnPage = 0;
    keepWithNextLines = 0;
    recentLinesPage = completedPageCount;
  }
  setCurrentPageVisibleOffset(visibleOffset);
  if (preBoxActive) {
    if (preBoxTop < 0) preBoxTop = static_cast<int16_t>(std::max(0, currentPageNextY - boxPad));
    preBoxBottom = static_cast<int16_t>(currentPageNextY + lineHeight);
  }

  // Track cumulative words to assign footnotes to the page containing their anchor
  wordsExtractedInBlock += line->wordCount();
  auto footnoteIt = pendingFootnotes.begin();
  while (footnoteIt != pendingFootnotes.end() && footnoteIt->first <= wordsExtractedInBlock) {
    currentPage->addFootnote(footnoteIt->second.number, footnoteIt->second.href);
    ++footnoteIt;
  }
  pendingFootnotes.erase(pendingFootnotes.begin(), footnoteIt);
  const auto anchorsBefore = static_cast<uint32_t>(anchorData.size());
  if (pendingWordAnchorCount > 0) resolveWordAnchors();

  // Apply horizontal left inset (margin + padding) as x position offset
  const int16_t xOffset = line->getBlockStyle().leftInset();
  // nothrow: make_shared uses bare new, which aborts on OOM under -fno-exceptions. Lines
  // arrive mid-parse when the heap is most loaded, so fail soft into a graceful stop.
  // Allocated BEFORE the link spans are drained: takeLinkSpans() is destructive, and on the
  // OOM path this returns without placing the line, so harvesting first would register tap
  // targets for a line that never made it onto the page.
  auto pageLine = std::shared_ptr<PageLine>(new (std::nothrow) PageLine(line, xOffset, currentPageNextY));
  if (!pageLine) {
    signalOutOfMemory("addLineToPage: PageLine");
    return;
  }
  const int rubyShift = line->getRubyShift(renderer.getFontAscenderSize(lineFont));
  const int baseLineHeight = renderer.getLineHeight(lineFont, lineCompressionFor(*line));
  for (const auto& link : line->takeLinkSpans()) {
    if (!currentPage->addLink(link.href, static_cast<int16_t>(xOffset + link.x),
                              static_cast<int16_t>(currentPageNextY + rubyShift - link.topLift), link.width,
                              static_cast<int16_t>(baseLineHeight + link.topLift))) {
      LOG_DBG("EHP", "Dropped page link: %.48s", link.href);
    }
  }
  currentPage->elements.push_back(pageLine);
  noteContent(currentPageNextY, currentPageNextY + lineHeight);
  currentPageNextY += lineHeight;
  if (layoutParagraph && paragraphLinesOnPage < UINT8_MAX) paragraphLinesOnPage++;
  if (recentLineCount == MAX_CARRIED_LINES) {
    memmove(recentLineOffsets, recentLineOffsets + 1, sizeof(recentLineOffsets[0]) * (MAX_CARRIED_LINES - 1));
    memmove(recentLineAnchors, recentLineAnchors + 1, sizeof(recentLineAnchors[0]) * (MAX_CARRIED_LINES - 1));
    recentLineCount--;
  }
  recentLineOffsets[recentLineCount] = visibleOffset;
  recentLineAnchors[recentLineCount] = anchorsBefore;
  recentLineCount++;
}

// How many trailing lines the line that no longer fits takes to the next page with it. A
// paragraph's single first line would sit alone at the page foot; its last line would open the
// next page alone, so one line goes with it (two when that would leave one behind). A heading
// whose following text would all move goes too.
size_t ChapterHtmlSlimParser::linesToCarry(size_t& paragraphLines) const {
  paragraphLines = 0;
  if (layoutParagraph && !layoutParagraphHasDropCap) {
    if (paragraphLinesOnPage == 1) {
      paragraphLines = 1;
    } else if (paragraphLinesOnPage >= 2 && layoutParagraph->extractingLastLine()) {
      paragraphLines = paragraphLinesOnPage >= 3 ? 1 : 2;
    }
  }
  size_t carry = paragraphLines;
  if (keepWithNextLines > 0 && paragraphLines == paragraphLinesOnPage) carry += keepWithNextLines;
  if (canCarry(carry)) return carry;
  if (canCarry(paragraphLines)) return paragraphLines;
  paragraphLines = 0;
  return 0;
}

size_t ChapterHtmlSlimParser::keepWithNextCarry() const {
  if (recentLinesPage != completedPageCount) return 0;
  return canCarry(keepWithNextLines) ? keepWithNextLines : 0;
}

// Only the page's trailing text lines move, and never everything on the page.
bool ChapterHtmlSlimParser::canCarry(const size_t carry) const {
  if (carry == 0) return true;
  if (!currentPage || recentLinesPage != completedPageCount || carry > recentLineCount || carry > MAX_CARRIED_LINES) {
    return false;
  }
  const auto& elements = currentPage->elements;
  const auto boxes = static_cast<size_t>(std::count_if(
      elements.begin(), elements.end(), [](const auto& el) { return el->getTag() == TAG_PageBorderBox; }));
  if (elements.size() <= carry + boxes) return false;  // the page keeps some of its content
  for (size_t i = 0; i < carry; ++i) {
    if (elements[elements.size() - 1 - i]->getTag() != TAG_PageLine) return false;
  }
  return true;
}

// Completes the page, moving its last `carry` lines (validated by canCarry) with their links,
// footnotes and anchors to the top of the next page, their spacing intact.
void ChapterHtmlSlimParser::breakPageCarryingLines(const size_t carry, const size_t paragraphLines,
                                                   const uint32_t visibleOffset) {
  auto nextPage = std::unique_ptr<Page>(new (std::nothrow) Page());
  if (!nextPage) {
    signalOutOfMemory("carry: page break");
    return;
  }
  std::shared_ptr<PageElement> carried[MAX_CARRIED_LINES];
  uint32_t carriedOffsets[MAX_CARRIED_LINES] = {};
  uint32_t carriedAnchors[MAX_CARRIED_LINES] = {};
  for (size_t i = 0; i < carry; ++i) {
    carried[carry - 1 - i] = std::move(currentPage->elements.back());
    currentPage->elements.pop_back();
    carriedOffsets[carry - 1 - i] = recentLineOffsets[recentLineCount - 1 - i];
    carriedAnchors[carry - 1 - i] = recentLineAnchors[recentLineCount - 1 - i];
  }
  const int16_t carriedTop = carry > 0 ? carried[0]->yPos : 0;
  if (carry > 0) carriedTopY = carriedTop;
  const int16_t carriedBottom = currentPageNextY;
  // Rare (a link on a page-foot line), and bounded by MAX_LINKS_PER_PAGE.
  std::vector<PageLink> carriedLinks;
  if (carry > 0) {
    auto& links = currentPage->links;
    for (auto it = links.begin(); it != links.end();) {
      if (it->y + it->height > carriedTop) {
        if (carriedLinks.empty()) carriedLinks.reserve(links.size());
        carriedLinks.push_back(*it);
        it = links.erase(it);
      } else {
        ++it;
      }
    }
    auto& footnotes = currentPage->footnotes;
    for (auto it = footnotes.begin(); it != footnotes.end();) {
      const auto refersToNote = [&it](const PageLink& link) { return strcmp(link.href, it->href) == 0; };
      if (std::any_of(carriedLinks.begin(), carriedLinks.end(), refersToNote)) {
        nextPage->addFootnote(it->number, it->href);
        if (std::none_of(links.begin(), links.end(), refersToNote)) {
          it = footnotes.erase(it);
          continue;
        }
      }
      ++it;
    }
  }

  // Boxes that hold only carried lines move with them, frame and all; the carried block lands
  // `shiftTop` lower on the next page than it sat, so their top edge still fits above it.
  if (closedBoxesPage != completedPageCount) closedBoxCount = 0;
  int16_t shiftTop = carriedTop;
  bool moveClosed[MAX_CLOSED_BOXES] = {};
  for (uint8_t c = 0; c < closedBoxCount && carry > 0; ++c) {
    if (closedBoxes[c].contentTop < carriedTop) continue;
    moveClosed[c] = true;
    shiftTop = std::min(shiftTop, std::max<int16_t>(0, closedBoxes[c].element->yPos));
  }
  for (uint8_t b = 0; b < boxScopeCount && carry > 0; ++b) {
    const BoxScope& box = boxScopes[b];
    if (box.top >= carriedTop) shiftTop = std::min(shiftTop, std::max<int16_t>(0, box.top - box.padTop));
  }
  // Moved closed boxes keep their order, ahead of the next page's text.
  uint8_t movedClosed = 0;
  for (uint8_t c = 0; c < closedBoxCount; ++c) {
    if (!moveClosed[c]) continue;
    auto& elements = currentPage->elements;
    const auto it = std::find_if(elements.begin(), elements.end(),
                                 [&](const auto& el) { return el.get() == closedBoxes[c].element; });
    if (it == elements.end()) continue;
    std::shared_ptr<PageElement> box = std::move(*it);
    elements.erase(it);
    box->yPos = static_cast<int16_t>(box->yPos - shiftTop);
    nextPage->elements.insert(nextPage->elements.begin() + movedClosed, std::move(box));
    closedBoxes[movedClosed++] = {closedBoxes[c].element, static_cast<int16_t>(closedBoxes[c].contentTop - shiftTop)};
  }
  closedBoxCount = movedClosed;

  // An open box around the carried lines ends this page at their top and goes on with them; one
  // that holds only carried lines moves to the next page whole.
  int16_t movedTop[MAX_BOX_SCOPES];
  int16_t movedBottom[MAX_BOX_SCOPES];
  for (uint8_t b = 0; b < boxScopeCount; ++b) {
    BoxScope& box = boxScopes[b];
    movedTop[b] = movedBottom[b] = -1;
    if (carry == 0 || box.top < 0 || box.bottom <= carriedTop) continue;
    movedBottom[b] = static_cast<int16_t>(box.bottom - shiftTop);
    if (box.top >= carriedTop) {
      movedTop[b] = static_cast<int16_t>(box.top - shiftTop);
      box.top = box.bottom = -1;
    } else {
      movedTop[b] = 0;
      box.bottom = carriedTop;
    }
  }
  setCurrentPageVisibleOffset(visibleOffset);
  emitCurrentPage();
  for (uint8_t b = 0; b < boxScopeCount; ++b) {
    if (movedTop[b] < 0) continue;
    boxScopes[b].top = movedTop[b];
    boxScopes[b].bottom = movedBottom[b];
  }
  const auto leftPage = static_cast<uint16_t>(completedPageCount);
  completedPageCount++;
  // Anchors resolved on the carried lines name the page those lines now open.
  if (carry > 0) {
    for (size_t a = carriedAnchors[0]; a < anchorData.size(); ++a) {
      if (anchorData[a].second == leftPage) anchorData[a].second = static_cast<uint16_t>(completedPageCount);
    }
  }
  currentPage = std::move(nextPage);
  currentPageNextY = 0;
  currentPageVisibleOffsetSet = false;
  recentLinesPage = completedPageCount;
  recentLineCount = 0;

  for (size_t i = 0; i < carry; ++i) {
    carried[i]->yPos = static_cast<int16_t>(carried[i]->yPos - shiftTop);
    setCurrentPageVisibleOffset(carriedOffsets[i]);
    currentPage->elements.push_back(std::move(carried[i]));
    recentLineOffsets[recentLineCount] = carriedOffsets[i];
    recentLineAnchors[recentLineCount] = carriedAnchors[i];
    recentLineCount++;
  }
  if (carry > 0) currentPageNextY = static_cast<int16_t>(carriedBottom - shiftTop);
  closedBoxesPage = completedPageCount;
  for (const PageLink& link : carriedLinks) {
    currentPage->addLink(link.href, link.x, static_cast<int16_t>(link.y - shiftTop), link.width, link.height);
  }
  paragraphLinesOnPage = static_cast<uint8_t>(paragraphLines);
  keepWithNextLines = 0;  // what moved is now at the top of its page
}

void ChapterHtmlSlimParser::applyBlockFontScale(BlockStyle& ownStyle, const CssStyle& cssStyle, const char* tagName,
                                                const char* lang) const {
  if (blockStyleStack.empty()) return;
  // The reader's chosen size is the user's: the root elements and absolute sizes never move it.
  if (strcmp(tagName, "html") == 0 || strcmp(tagName, "body") == 0) return;
  const BlockStyle& parentStyle = blockStyleStack.back();
  const float parent = parentStyle.fontScale;
  float scale = parent;
  bool defined = false;
  if (embeddedStyle && cssStyle.hasFontSize()) {
    const CssLength& size = cssStyle.fontSize;
    if (size.unit == CssUnit::Em) {
      scale = parent * size.value;
      defined = true;
    } else if (size.unit == CssUnit::Percent) {
      scale = parent * size.value / 100.0f;
      defined = true;
    } else if (size.unit == CssUnit::Rem) {
      scale = size.value;
      defined = true;
    }
  }
  if (embeddedStyle && !defined && tagName[0] == 'h' && tagName[1] >= '1' && tagName[1] <= '6' && tagName[2] == '\0') {
    // Browser defaults: h1 2em down to h6 0.67em.
    static constexpr float HEADING_SCALES[] = {2.0f, 1.5f, 1.17f, 1.0f, 0.83f, 0.67f};
    scale = parent * HEADING_SCALES[tagName[1] - '1'];
    defined = true;
  }
  // A lang attribute starts or ends a run in the other language. The run takes the setting's
  // size of its container instead of its own CSS size, once: a nested element in the same
  // language keeps it rather than shrinking again.
  // The language itself is tracked with the size off too (layoutFontFor keeps it as langOther).
  const uint16_t langCode = OtherLanguage::code(lang);
  if (bookLanguage != 0 && langCode != 0) {
    ownStyle.otherLang = langCode != bookLanguage;
    ownStyle.otherLangDefined = true;
  }
  if (otherLangPercent != 0 && bookLanguage != 0) {
    const float share = static_cast<float>(otherLangPercent) / 100.0f;
    const bool other = langCode != 0 ? langCode != bookLanguage : parentStyle.otherLang;
    if (other) {
      // One size per run: CSS sizes nested in the run (small print, notes) would compound with
      // the setting and each take a face of its own.
      scale = parentStyle.otherLang ? parent : parent * share;
      defined = true;
    } else if (parentStyle.otherLang) {
      // Back to the book's language inside a run: undo the run's share, then the element's CSS.
      const float base = parent / share;
      scale = defined ? scale / share : base;
      defined = true;
    }
  }
  if (!defined) return;
  ownStyle.fontScale = std::clamp(scale, 0.5f, 3.0f);
  ownStyle.fontScaleDefined = true;
}

void ChapterHtmlSlimParser::applyBlockFontFamily(BlockStyle& ownStyle, const CssStyle& cssStyle, const char* tagName) {
  if (publisherFonts == 0 || !embeddedStyle || !cssStyle.defined.fontFamily) return;
  ownStyle.fontFamily = cssStyle.fontFamily;
  ownStyle.fontFamilyDefined = true;
  // A family on the root elements is the book's body font.
  if (!bodyFontDetected && (strcmp(tagName, "html") == 0 || strcmp(tagName, "body") == 0)) {
    bodyFontFamily = cssStyle.fontFamily;
  }
}

int ChapterHtmlSlimParser::embeddedFontFor(ParsedText& block, BlockStyle& style, const bool eligible) {
  style.embeddedFamily = 0;
  style.embeddedPt = 0;
  const uint32_t family = style.fontFamily;
  if (!eligible || family == 0 || publisherFonts == 0 || !EmbeddedFonts::active()) return 0;
  if (publisherFonts == 1 && family == bodyFontFamily) return 0;
  const uint8_t pt = EmbeddedFonts::targetPt(style.fontScale);
  bool listed = false;
  for (uint8_t i = 0; i < usedEmbeddedCount; ++i) {
    listed = listed || (usedEmbedded[i].family == family && usedEmbedded[i].pt == pt);
  }
  // The section header lists every font its lines need.
  if (!listed && usedEmbeddedCount >= EmbeddedFonts::MAX_SECTION_FONTS) return 0;
  const int id = EmbeddedFonts::ensure(family, pt);
  if (id == 0) return 0;
  // Subset fonts hold only the publisher's own text: a block they cannot draw keeps the reader font.
  for (size_t i = 0; i < block.size(); ++i) {
    const std::string_view word = block.wordAt(i);
    const auto* p = reinterpret_cast<const unsigned char*>(word.data());
    const auto* end = p + word.size();
    while (p < end && *p) {
      const uint32_t cp = utf8NextCodepoint(&p);
      if (cp > 0x20 && cp != 0xA0 && cp != 0xAD && cp != 0x200B && !EmbeddedFonts::covers(id, cp)) return 0;
    }
  }
  if (!listed) usedEmbedded[usedEmbeddedCount++] = {family, pt};
  style.embeddedFamily = family;
  style.embeddedPt = pt;
  return id;
}

int ChapterHtmlSlimParser::layoutFontFor(ParsedText& block) {
  BlockStyle& style = block.getBlockStyle();
  // Tables and <pre> keep the section font, and so does everything when neither book styles nor
  // the other-language size give a block a size of its own.
  // Table cells take only the other-language size (applyPieceLanguage), never the book's CSS.
  const bool langSized = style.otherLang && otherLangPercent != 0;
  // Kept across calls: a soft-flushed block comes back here with otherLang already cleared.
  style.langOther = style.langOther || style.otherLang;
  // Saved with the line: word select skips the other language's lines in a lookup.
  style.otherLang = langSized;
  const bool inTable = tableDepth > 0 || insideTableCell;
  // The other-language size keeps the reader font: it is the user's, sized for their font.
  if (const int embedded = embeddedFontFor(block, style, !inTable && !insidePre() && !langSized)) {
    style.fontPt = 0;
    block.stripWordSizePoints();  // the reader font's sizes do not fit an embedded line
    return embedded;
  }
  style.fontPt = (embeddedStyle || otherLangPercent != 0) && (!inTable || langSized) && !insidePre()
                     ? BookFontSizes::layoutPt(fontId, style.fontScale, /*fromCss=*/!langSized)
                     : 0;
  noteUsedPt(style.fontPt);
  const int sized = BookFontSizes::fontIdForPt(fontId, style.fontPt);
  return sized ? sized : fontId;
}

void ChapterHtmlSlimParser::noteUsedPt(const uint8_t pt) {
  if (pt == 0 || !BookFontSizes::vectorActive(fontId)) return;
  bool seen = false;
  for (uint8_t i = 0; i < usedPtCount; ++i) seen = seen || usedPts[i] == pt;
  if (!seen && usedPtCount < BookFontSizes::MAX_VECTOR_SIZES) usedPts[usedPtCount++] = pt;
}

void ChapterHtmlSlimParser::applyCaseAndSizeToEntry(StyleStackEntry& entry, const CssStyle& css,
                                                    const char* tagName) const {
  // Both come from the book's CSS: off with book styles.
  if (!embeddedStyle) return;
  if (css.hasFontVariant()) {
    entry.hasSmallCaps = true;
    entry.smallCaps = css.fontVariant == CssFontVariant::SmallCaps;
  }
  if (css.hasFontSize()) {
    const CssLength& size = css.fontSize;
    if (size.unit == CssUnit::Em || size.unit == CssUnit::Rem) {
      entry.fontScale = size.value;
    } else if (size.unit == CssUnit::Percent) {
      entry.fontScale = size.value / 100.0f;
    }
  } else if (strcmp(tagName, "small") == 0) {
    entry.fontScale = 0.83f;  // the browser default
  }
  // Inline text only ever shrinks: a larger size would grow its line past the line height.
  if (entry.fontScale >= 1.0f || !(entry.fontScale > 0.0f)) entry.fontScale = 0.0f;
}

uint8_t ChapterHtmlSlimParser::smallCapsSize(const BlockStyle& style) {
  uint8_t pt = 0;
  if (tableDepth == 0 && !insideTableCell && !insidePre() && !style.otherLang) {
    const float inlineScale = std::min(effectiveInlineScale, 1.0f);
    pt = BookFontSizes::layoutPt(fontId, style.fontScale * inlineScale * WordFont::SMALL_CAPS_SCALE,
                                 /*fromCss=*/false);
  }
  if (pt > WordFont::PT_MASK) pt = 0;
  noteUsedPt(pt);
  return static_cast<uint8_t>(WordFont::SMALL_CAPS | pt);
}

uint8_t ChapterHtmlSlimParser::inlineWordSize() {
  if (!currentTextBlock) return 0;
  const BlockStyle& style = currentTextBlock->getBlockStyle();
  if (effectiveSmallCaps) return smallCapsSize(style);
  if (effectiveInlineScale >= 1.0f - BookFontSizes::MIN_CSS_CHANGE) return 0;
  if (tableDepth > 0 || insideTableCell || insidePre() || style.otherLang) return 0;
  const uint8_t pt = BookFontSizes::layoutPt(fontId, style.fontScale * effectiveInlineScale);
  if (pt == 0 || pt > WordFont::PT_MASK) return 0;
  noteUsedPt(pt);
  return pt;
}

void ChapterHtmlSlimParser::armFirstLineStyle(const char* tagName, const std::string& classAttr) {
  if (!embeddedStyle || !cssParser || !cssParser->hasPseudoRules(CssPseudo::FirstLine) || !currentTextBlock ||
      tableDepth > 0 || insideTableCell || insidePre()) {
    return;
  }
  const CssStyle firstLine = cssParser->resolveStyle(tagName, classAttr, CssPseudo::FirstLine);
  if (firstLine.fontVariant != CssFontVariant::SmallCaps) return;
  currentTextBlock->setSectionFontId(fontId);
  currentTextBlock->setFirstLineSize(smallCapsSize(currentTextBlock->getBlockStyle()));
}

// Pages whose content is plain flow: lines, images and rules. Boxes, tables and <pre> frames track
// their own outline heights while the page builds, so their pages keep the spacing as laid out.
bool ChapterHtmlSlimParser::pageAdjustable() const {
  if (!currentPage || preBoxActive || tableDepth > 0 || insideTableCell || boxScopeCount > 0) return false;
  if (closedBoxesPage == completedPageCount && closedBoxCount > 0) return false;
  return std::all_of(currentPage->elements.begin(), currentPage->elements.end(), [](const auto& el) {
    const auto tag = el->getTag();
    return tag == TAG_PageLine || tag == TAG_PageImage || tag == TAG_PageHorizontalRule;
  });
}

// Records the blank between the page's last text line and the line about to be placed: the
// paragraph gap and block margins that adjustPageGaps may tighten or widen.
void ChapterHtmlSlimParser::notePageGap() {
  if (pageGapsPage != completedPageCount) {
    pageGapCount = 0;
    pageGapsPage = completedPageCount;
  }
  if (!currentPage || currentPage->elements.empty() || pageGapCount >= MAX_PAGE_GAPS) return;
  const PageElement& last = *currentPage->elements.back();
  if (last.getTag() != TAG_PageLine) return;
  const TextBlock& prev = *static_cast<const PageLine&>(last).getBlock();
  const int prevFont = prev.blockFontId(fontId);
  const int bottom = last.yPos + renderer.getLineHeight(prevFont, lineCompressionFor(prev)) +
                     prev.getRubyShift(renderer.getFontAscenderSize(prevFont));
  const int gap = currentPageNextY - bottom;
  if (gap < MIN_ADJUSTABLE_GAP) return;
  pageGaps[pageGapCount++] = {static_cast<int16_t>(bottom), static_cast<int16_t>(gap), static_cast<int16_t>(gap)};
}

// Moves everything at or below `y` (elements, tap targets, later gaps) by `delta`.
void ChapterHtmlSlimParser::shiftPageBelow(const int y, const int delta) {
  for (auto& el : currentPage->elements) {
    if (el->yPos >= y) el->yPos = static_cast<int16_t>(el->yPos + delta);
  }
  for (auto& link : currentPage->links) {
    if (link.y + link.height > y) link.y = static_cast<int16_t>(link.y + delta);
  }
  for (uint8_t i = 0; i < pageGapCount; ++i) {
    if (pageGaps[i].y >= y) pageGaps[i].y = static_cast<int16_t>(pageGaps[i].y + delta);
  }
}

// Spreads `amount` over the gaps by their room (room[i] each), top to bottom; returns what moved.
// `sign` is -1 to tighten, +1 to widen.
int ChapterHtmlSlimParser::spreadOverGaps(const int amount, const int (&room)[MAX_PAGE_GAPS], const int totalRoom,
                                          const int sign) {
  int left = amount;
  for (uint8_t i = 0; i < pageGapCount && left > 0; ++i) {
    if (room[i] <= 0) continue;
    int part = static_cast<int>((static_cast<int64_t>(amount) * room[i] + totalRoom - 1) / totalRoom);
    part = std::min({part, room[i], left});
    PageGap& g = pageGaps[i];
    shiftPageBelow(g.y + g.cur, sign * part);
    g.cur = static_cast<int16_t>(g.cur + sign * part);
    left -= part;
  }
  return amount - left;
}

// The line about to be placed misses the page foot by `deficit` px: tighten the page's gaps (each
// to no less than two thirds of its laid-out size) so it fits. The pending gap above the line counts.
bool ChapterHtmlSlimParser::shrinkGapsToFit(const int deficit) {
  if (deficit <= 0 || pageGapsPage != completedPageCount || pageGapCount == 0 || !pageAdjustable()) return false;
  int room[MAX_PAGE_GAPS] = {};
  int totalRoom = 0;
  for (uint8_t i = 0; i < pageGapCount; ++i) {
    room[i] = std::max(0, pageGaps[i].cur - (pageGaps[i].base * 2 + 2) / 3);
    totalRoom += room[i];
  }
  if (totalRoom < deficit) return false;
  const int moved = spreadOverGaps(deficit, room, totalRoom, -1);
  currentPageNextY = static_cast<int16_t>(currentPageNextY - moved);
  return moved == deficit;
}

// Whether expandGaps could take up the height of the page's last `carry` lines (validated by
// canCarry): the gaps that would still have text below them, each widened to at most twice its size.
bool ChapterHtmlSlimParser::gapsCanAbsorbCarry(const size_t carry) const {
  if (pageGapsPage != completedPageCount || pageGapCount == 0 || !pageAdjustable()) return false;
  const auto& elements = currentPage->elements;
  if (elements.size() <= carry) return false;
  const int carriedTop = elements[elements.size() - carry]->yPos;
  const int lastTop = elements[elements.size() - carry - 1]->yPos;
  int capacity = 0;
  for (uint8_t i = 0; i < pageGapCount; ++i) {
    const PageGap& g = pageGaps[i];
    if (g.y + g.cur <= lastTop) capacity += std::max(0, g.base * 2 - g.cur);
  }
  return capacity >= currentPageNextY - carriedTop;
}

// The page lost lines to the next page (widow, orphan, heading): spread the room they leave over
// the page's gaps that have text below them, each to at most twice its laid-out size.
int ChapterHtmlSlimParser::expandGaps(const int roomAtFoot) {
  if (roomAtFoot <= 0 || pageGapsPage != completedPageCount || pageGapCount == 0 || !pageAdjustable() ||
      currentPage->elements.empty()) {
    return 0;
  }
  const int lastTop = currentPage->elements.back()->yPos;
  int room[MAX_PAGE_GAPS] = {};
  int totalRoom = 0;
  for (uint8_t i = 0; i < pageGapCount; ++i) {
    const PageGap& g = pageGaps[i];
    if (g.y + g.cur > lastTop) continue;  // nothing on this page below it
    room[i] = std::max(0, g.base * 2 - g.cur);
    totalRoom += room[i];
  }
  if (totalRoom == 0) return 0;
  return spreadOverGaps(std::min(roomAtFoot, totalRoom), room, totalRoom, +1);
}

void ChapterHtmlSlimParser::emitCurrentPage() {
  if (pageLostCarriedLines && carriedTopY >= 0) expandGaps(static_cast<int>(viewportHeight) - carriedTopY);
  pageLostCarriedLines = false;
  carriedTopY = -1;
  // Open boxes are sliced at the page break and continue on the next page.
  for (uint8_t b = 0; b < boxScopeCount; ++b) {
    BoxScope& box = boxScopes[b];
    emitBoxSegment(box, false);
    if (box.top >= 0) box.continued = true;
    box.top = box.bottom = -1;
  }
  completePageFn(std::move(currentPage), xpathParagraphIndex, xpathListItemIndex, currentPageVisibleOffset);
}

void ChapterHtmlSlimParser::noteContent(const int top, const int bottom) {
  for (uint8_t b = 0; b < boxScopeCount; ++b) {
    BoxScope& box = boxScopes[b];
    if (box.top < 0) box.top = static_cast<int16_t>(top);
    box.bottom = static_cast<int16_t>(std::max<int>(box.bottom, bottom));
  }
}

// Called with the element's own style before it joins the stack: the border and a small gap
// join its padding, so its text sits inside the frame.
void ChapterHtmlSlimParser::openBoxScope(BlockStyle& ownStyle, const CssStyle& cssStyle) {
  const bool shaded = cssStyle.isShaded();
  if (tableDepth > 0 || preDepth != INT_MAX || boxScopeCount >= MAX_BOX_SCOPES ||
      (!cssStyle.hasVisibleBorder() && !shaded)) {
    return;
  }
  BoxScope box;
  box.depth = depth;
  box.shaded = shaded;
  const CssBorderSide* sides[4] = {&cssStyle.borderTop, &cssStyle.borderRight, &cssStyle.borderBottom,
                                   &cssStyle.borderLeft};
  for (size_t i = 0; i < 4; ++i) {
    if (sides[i]->visible()) box.sides[i] = *sides[i];
    // Rendered 1-3 px: a book's 5px rule would read as a black bar on e-ink.
    box.sides[i].width = std::min<uint8_t>(box.sides[i].width, 3);
  }
  const BlockStyle& parent = blockStyleStack.back();
  box.left = static_cast<int16_t>(parent.leftInset() + std::max<int16_t>(0, ownStyle.marginLeft));
  box.right = static_cast<int16_t>(viewportWidth - parent.rightInset() - std::max<int16_t>(0, ownStyle.marginRight));
  if (box.right - box.left < 8) return;

  // The border sits between margin and padding, so it joins the padding. Text also keeps a
  // small gap from the frame even when the book sets no padding.
  constexpr int16_t MIN_FRAME_GAP = 4;
  const auto pad = [&](int16_t& padding, const CssBorderSide& side) {
    if (side.width == 0 && !box.shaded) return;
    padding = static_cast<int16_t>(std::max(padding, MIN_FRAME_GAP) + side.width);
  };
  pad(ownStyle.paddingTop, box.sides[0]);
  pad(ownStyle.paddingRight, box.sides[1]);
  pad(ownStyle.paddingBottom, box.sides[2]);
  pad(ownStyle.paddingLeft, box.sides[3]);
  box.padTop = ownStyle.paddingTop;
  box.padBottom = ownStyle.paddingBottom;
  boxScopes[boxScopeCount++] = box;
}

void ChapterHtmlSlimParser::closeBoxScope() {
  BoxScope box = boxScopes[--boxScopeCount];
  if (box.top < 0 && !box.continued) {
    // An element without content (a rule drawn with borders) gets its own height. Its spacing
    // still sits on the empty text block; consume it here instead.
    const int height = box.padTop + box.padBottom;
    if (height <= 0) return;
    int above = 0;
    int below = 0;
    if (currentTextBlock && currentTextBlock->isEmpty()) {
      BlockStyle& pending = currentTextBlock->getBlockStyle();
      above = std::max<int>(0, pending.marginTop);
      below = std::max<int>(0, pending.marginBottom);
      pending.marginTop = pending.paddingTop = pending.marginBottom = pending.paddingBottom = 0;
    }
    if (!currentPage) {
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        signalOutOfMemory("closeBoxScope: page");
        return;
      }
      currentPageNextY = 0;
      currentPageVisibleOffsetSet = false;
    }
    if (!currentPage->elements.empty() && currentPageNextY + above + height > viewportHeight) {
      setCurrentPageVisibleOffset(visibleTextOffset);
      emitCurrentPage();
      completedPageCount++;
      currentPage.reset(new (std::nothrow) Page());
      if (!currentPage) {
        signalOutOfMemory("closeBoxScope: page break");
        return;
      }
      currentPageNextY = 0;
      currentPageVisibleOffsetSet = false;
      above = 0;
    }
    const int top = currentPageNextY + above;
    box.top = static_cast<int16_t>(top + box.padTop);
    box.bottom = box.top;
    currentPageNextY = static_cast<int16_t>(top + height + below);
    noteContent(top, top + height);  // the enclosing boxes hold it too
  }
  emitBoxSegment(box, true);
}

void ChapterHtmlSlimParser::emitBoxSegment(const BoxScope& box, const bool closing) {
  if (box.top < 0 || !currentPage) return;
  const int top = std::max(0, box.top - box.padTop);
  const int bottom = std::min<int>(viewportHeight, box.bottom + (closing ? box.padBottom : 0));
  if (bottom <= top) return;
  // A page break slices the box: the continuing edges are left open.
  const CssBorderSide sides[4] = {box.continued ? CssBorderSide{} : box.sides[0], box.sides[1],
                                  closing ? box.sides[2] : CssBorderSide{}, box.sides[3]};
  auto element = std::shared_ptr<PageBorderBox>(
      new (std::nothrow) PageBorderBox(static_cast<uint16_t>(box.right - box.left), static_cast<uint16_t>(bottom - top),
                                       sides, box.shaded, box.left, static_cast<int16_t>(top)));
  if (!element) {
    LOG_ERR("EHP", "OOM: PageBorderBox");
    return;
  }
  if (closing) {
    if (closedBoxesPage != completedPageCount) {
      closedBoxCount = 0;
      closedBoxesPage = completedPageCount;
    }
    if (closedBoxCount == MAX_CLOSED_BOXES) {
      std::move(closedBoxes + 1, closedBoxes + MAX_CLOSED_BOXES, closedBoxes);
      closedBoxCount--;
    }
    closedBoxes[closedBoxCount++] = {element.get(), box.top};
  }
  // Ahead of the page's text, so its shade is painted first; an enclosing box closes later and
  // goes ahead of this one.
  currentPage->elements.insert(currentPage->elements.begin(), std::move(element));
}

// Honours a pending page-break-after and the current block's page-break-before, once, before
// the block (or an image) places its first content. A heading at the page foot comes along.
void ChapterHtmlSlimParser::applyPendingPageBreak() {
  bool requested = pendingPageBreak;
  pendingPageBreak = false;
  if (currentTextBlock) {
    BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
    requested = requested || blockStyle.pageBreakBefore;
    blockStyle.pageBreakBefore = false;
  }
  if (!requested || !currentPage || currentPage->elements.empty()) return;
  if (preBoxActive) emitPreBox();
  breakPageCarryingLines(keepWithNextCarry(), 0, visibleTextOffset);
}

void ChapterHtmlSlimParser::applyBlockTopSpacing() {
  const BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
  // With the other-language size on, a translation sits right under the text it follows: the
  // gap the original left after itself and the translation's own top margin are dropped, on
  // the same page only.
  const bool tuckUnder = otherLangPercent != 0 && blockStyle.otherLang && !lastBlockGap.otherLang &&
                         lastBlockGap.page == completedPageCount && currentPage && !currentPage->elements.empty();
  if (tuckUnder) {
    currentPageNextY -= lastBlockGap.px;
    lastBlockGap.px = 0;
  } else if (blockStyle.marginTop > 0) {
    currentPageNextY += blockStyle.marginTop;
  }
  if (blockStyle.paddingTop > 0) {
    currentPageNextY += blockStyle.paddingTop;
  }
}

// Top spacing goes before the paragraph's first line, which a soft flush may already have
// emitted -- the lines laid out here are then its continuation.
bool ChapterHtmlSlimParser::layoutBlockLines(const uint16_t effectiveWidth, const bool includeLastLine) {
  bool topPending = !currentTextBlock->firstLineEmitted();
  bool spacingPending = topPending;
  const int blockFont = layoutFontFor(*currentTextBlock);
  const std::function<void(std::shared_ptr<TextBlock>, uint32_t)> emitLine =
      [this, &topPending, &spacingPending](const std::shared_ptr<TextBlock>& textBlock, const uint32_t offset) {
        if (spacingPending) applyBlockTopSpacing();
        spacingPending = false;
        if (topPending) textBlock->setParagraphStart(true);
        topPending = false;
        addLineToPage(textBlock, offset);
      };
  if (dropCap.length > 0 && dropCap.spanDepth < 0 && topPending && !insideTableCell && !currentTextBlock->isEmpty()) {
    // Lines beside the letter must stay on its page.
    layoutParagraphHasDropCap = true;
    applyBlockTopSpacing();
    spacingPending = false;
    layoutDropCapLines(blockFont, effectiveWidth, emitLine, includeLastLine);
    if (outOfMemory_) return false;
  }
  currentTextBlock->layoutAndExtractLines(renderer, blockFont, effectiveWidth, emitLine, includeLastLine,
                                          characterSpacingFor(currentTextBlock->getBlockStyle()), wordSpacingPercent,
                                          paragraphIndent);
  return spacingPending;
}

uint8_t ChapterHtmlSlimParser::dropCapLines(const CssStyle& style) {
  static_assert(MAX_DROP_CAP_BYTES == PageDropCap::MAX_TEXT_BYTES, "captured drop-cap text must fit a PageDropCap");
  if (style.defined.initialLetter && style.initialLetter > 0) {
    return style.initialLetter >= 2 ? std::min<uint8_t>(style.initialLetter, 4) : 0;
  }
  // em, or a keyword (stored as its em scale); a % size is a percentage of the parent.
  float em = 0;
  if (style.hasFontSize()) {
    em = style.fontSize.unit == CssUnit::Percent ? style.fontSize.value / 100.0f : style.fontSize.value;
    if (style.fontSize.unit != CssUnit::Em && style.fontSize.unit != CssUnit::Rem &&
        style.fontSize.unit != CssUnit::Percent) {
      em = 0;
    }
  }
  const bool large = em >= 1.5f;
  if (!large && !(style.defined.floatLeft && style.floatLeft)) return 0;
  // A floated letter without a size spans three lines; a sized one about its size in ems.
  return large ? static_cast<uint8_t>(std::clamp(static_cast<int>(em + 0.5f), 2, 4)) : 3;
}

void ChapterHtmlSlimParser::armFirstLetterDropCap(const char* tagName, const std::string& classAttr) {
  if (!cssParser || !cssParser->hasFirstLetterRules() || tableDepth > 0 || insidePre() || dropCap.length > 0) return;
  const CssStyle firstLetter = cssParser->resolveStyle(tagName, classAttr, CssPseudo::FirstLetter);
  const uint8_t lines = dropCapLines(firstLetter);
  if (lines == 0) return;
  dropCap.firstLetterPending = true;
  dropCap.lines = lines;
  dropCap.bold = firstLetter.hasFontWeight() && firstLetter.fontWeight == CssFontWeight::Bold;
}

namespace {
// Opening quotes and other punctuation that lead into a drop cap letter.
bool isDropCapPunctuation(const uint32_t cp) {
  if (cp < 0x80) return std::ispunct(static_cast<int>(cp)) != 0;
  return cp == 0xA1 || cp == 0xAB || cp == 0xBB || cp == 0xBF || (cp >= 0x2010 && cp <= 0x205E) ||
         (cp >= 0x3008 && cp <= 0x3011);
}

// Scripts whose letters join or reorder: drawn codepoint by codepoint they would come apart.
bool dropCapNeedsShaping(const uint32_t cp) {
  return (cp >= 0x0590 && cp <= 0x08FF) || (cp >= 0x0900 && cp <= 0x0DFF) || (cp >= 0x0E00 && cp <= 0x0FFF) ||
         (cp >= 0x1000 && cp <= 0x109F) || (cp >= 0x1780 && cp <= 0x17FF) || utf8IsCombiningMark(cp);
}
}  // namespace

// Returns false (and restores the captured text to the word buffer) once the capture is too
// long to be an initial letter, or reaches text that must be shaped.
bool ChapterHtmlSlimParser::captureDropCapCodepoint(const char* bytes, const int length) {
  constexpr uint8_t MAX_DROP_CAP_CODEPOINTS = 3;
  char encoded[5] = {};
  memcpy(encoded, bytes, static_cast<size_t>(length));
  const uint32_t cp = utf8FirstCodepoint(encoded);
  if (dropCapNeedsShaping(cp) || dropCap.length + length > static_cast<int>(MAX_DROP_CAP_BYTES) ||
      dropCap.codepoints >= MAX_DROP_CAP_CODEPOINTS) {
    cancelDropCapToWord();
    return false;
  }
  int encodedLength = length;
  if (effectiveTextTransform != CssTextTransform::None) {
    encodedLength = applyTextTransform(encoded, effectiveTextTransform, capitalizePending);
  } else if (capitalizePending) {
    advanceCapitalizePending(encoded, capitalizePending);
  }
  memcpy(dropCap.text + dropCap.length, encoded, static_cast<size_t>(encodedLength));
  dropCap.length = static_cast<uint8_t>(dropCap.length + encodedLength);
  dropCap.text[dropCap.length] = '\0';
  dropCap.codepoints++;
  // ::first-letter takes leading punctuation plus the first letter.
  if (dropCap.spanDepth < 0 && !isDropCapPunctuation(cp)) dropCap.firstLetterPending = false;
  return true;
}

void ChapterHtmlSlimParser::cancelDropCapToWord() {
  memcpy(partWordBuffer + partWordBufferIndex, dropCap.text, dropCap.length);
  partWordBufferIndex += dropCap.length;
  dropCap = DropCapState{};
}

void ChapterHtmlSlimParser::layoutDropCapLines(
    const int layoutFontId, const uint16_t effectiveWidth,
    const std::function<void(std::shared_ptr<TextBlock>, uint32_t)>& emitLine, const bool includeLastLine) {
  const uint8_t lines = dropCap.lines;
  char text[MAX_DROP_CAP_BYTES + 1];
  memcpy(text, dropCap.text, sizeof(text));
  const EpdFontFamily::Style capStyle = dropCap.bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  dropCap = DropCapState{};

  BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
  const float compression =
      otherLangLineCompression > 0.0f && blockStyle.otherLang ? otherLangLineCompression : lineCompression;
  const int lineHeight = renderer.getLineHeight(layoutFontId, compression);
  const int ascender = renderer.getFontAscenderSize(layoutFontId);
  int32_t advanceFP = 0;
  int bodyCapTop = 0;
  int sourceCapTop = 0;
  if (!renderer.getCodepointMetrics(layoutFontId, 'H', EpdFontFamily::REGULAR, advanceFP, bodyCapTop) ||
      bodyCapTop <= 0) {
    bodyCapTop = ascender * 7 / 10;
  }
  if (!renderer.getCodepointMetrics(layoutFontId, 'H', capStyle, advanceFP, sourceCapTop) || sourceCapTop <= 0) {
    sourceCapTop = bodyCapTop > 0 ? bodyCapTop : 1;
  }
  // The letter's top aligns with the first line's capitals, its baseline with the last spanned line.
  const int capHeight = (lines - 1) * lineHeight + bodyCapTop;
  const int scale256 = std::clamp(capHeight * 256 / sourceCapTop, 256, 4096);

  int capWidth = renderer.getSpaceWidth(layoutFontId, EpdFontFamily::REGULAR);
  int inkHeight = capHeight;
  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  while (const uint32_t cp = utf8NextCodepoint(&cursor)) {
    int top = 0;
    if (renderer.getCodepointMetrics(layoutFontId, cp, capStyle, advanceFP, top)) {
      capWidth += fp4::toPixel(advanceFP * scale256 / 256);
      inkHeight = std::max(inkHeight, top * scale256 / 256);
    }
  }
  capWidth = std::min(capWidth, effectiveWidth / 2);

  // Keep every spanned line on the letter's page.
  const int contentHeight = lines * lineHeight + std::max(0, renderer.getLineHeight(layoutFontId) - lineHeight);
  if (!currentPage) {
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      signalOutOfMemory("drop cap: page");
      return;
    }
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }
  if (!currentPage->elements.empty() && currentPageNextY + contentHeight > viewportHeight) {
    breakPageCarryingLines(keepWithNextCarry(), 0, visibleTextOffset);
    if (outOfMemory_) return;
  }
  const int top = currentPageNextY;
  auto element = std::shared_ptr<PageDropCap>(new (std::nothrow) PageDropCap(
      layoutFontId, static_cast<uint16_t>(scale256), capStyle, text, static_cast<uint16_t>(capWidth),
      static_cast<uint16_t>(inkHeight), blockStyle.leftInset(),
      static_cast<int16_t>(top + (lines - 1) * lineHeight + ascender)));
  if (element) {
    currentPage->elements.push_back(std::move(element));
    noteContent(top, top + contentHeight);
  } else {
    LOG_ERR("EHP", "OOM: PageDropCap");
  }

  // The spanned lines wrap beside the letter; a drop-cap paragraph has no first-line indent.
  currentTextBlock->suppressFirstLineIndent();
  blockStyle.textIndent = 0;
  blockStyle.textIndentDefined = true;
  blockStyle.marginLeft = static_cast<int16_t>(blockStyle.marginLeft + capWidth);
  currentTextBlock->layoutAndExtractLines(
      renderer, layoutFontId, static_cast<uint16_t>(effectiveWidth - capWidth), emitLine, includeLastLine,
      characterSpacingFor(currentTextBlock->getBlockStyle()), wordSpacingPercent, paragraphIndent, lines);
  blockStyle.marginLeft = static_cast<int16_t>(blockStyle.marginLeft - capWidth);
  currentPageNextY = static_cast<int16_t>(std::max(static_cast<int>(currentPageNextY), top + lines * lineHeight));
}

void ChapterHtmlSlimParser::makePages() {
  if (!currentTextBlock) {
    LOG_ERR("EHP", "!! No text block to make pages for !!");
    return;
  }

  if (!currentPage) {
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      signalOutOfMemory("makePages: initial page");
      return;
    }
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }
  if (!currentTextBlock->isEmpty()) applyPendingPageBreak();
  if (outOfMemory_) return;

  const int lineHeight = renderer.getLineHeight(fontId, lineCompression);

  const BlockStyle& blockStyle = currentTextBlock->getBlockStyle();

  // Calculate effective width accounting for horizontal margins/padding
  const int horizontalInset = blockStyle.totalHorizontalInset();
  const uint16_t effectiveWidth =
      (horizontalInset < viewportWidth) ? static_cast<uint16_t>(viewportWidth - horizontalInset) : viewportWidth;

  if (recentLinesPage != completedPageCount) paragraphLinesOnPage = 0;
  layoutParagraph = currentTextBlock.get();
  const bool topPending = layoutBlockLines(effectiveWidth, true);
  layoutParagraph = nullptr;
  layoutParagraphHasDropCap = false;
  // A heading's lines at the page foot wait to move with what follows it.
  keepWithNextLines =
      blockStyle.keepWithNext && recentLinesPage == completedPageCount
          ? static_cast<uint8_t>(std::min<size_t>(MAX_CARRIED_LINES, keepWithNextLines + paragraphLinesOnPage))
          : 0;
  paragraphLinesOnPage = 0;
  // An empty block still takes its top spacing, as before.
  if (topPending) applyBlockTopSpacing();
  if (currentTextBlock->hadDroppedWords()) signalOutOfMemory("layout: word arena");

  // Fallback: transfer any remaining pending footnotes to current page.
  // Normally addLineToPage handles this via word-index tracking, but this catches
  // edge cases where a footnote's word index equals the exact block size.
  if (!pendingFootnotes.empty() && currentPage) {
    for (const auto& [idx, fn] : pendingFootnotes) {
      currentPage->addFootnote(fn.number, fn.href);
    }
    pendingFootnotes.clear();
  }
  carryWordAnchorsToNextBlock();

  // Apply bottom spacing after the paragraph (stored in pixels)
  int trailingGap = 0;
  if (blockStyle.marginBottom > 0) {
    currentPageNextY += blockStyle.marginBottom;
    trailingGap += blockStyle.marginBottom;
  }
  if (blockStyle.paddingBottom > 0) {
    currentPageNextY += blockStyle.paddingBottom;
  }

  if (!suppressParagraphGap) {
    const int gap = paragraphGapPx(lineHeight, paragraphSpacingFor(blockStyle));
    currentPageNextY += gap;
    trailingGap += gap;
  }
  lastBlockGap = {trailingGap, completedPageCount, blockStyle.otherLang};
}
