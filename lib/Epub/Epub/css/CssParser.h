#pragma once

#include <HalStorage.h>

#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CssStyle.h"

/**
 * Lightweight CSS parser for EPUB stylesheets
 *
 * Parses CSS files and extracts styling information relevant for e-ink display.
 * Uses a two-phase approach: first tokenizes the CSS content, then builds
 * a rule database that can be queried during HTML parsing.
 *
 * Supported selectors:
 *   - Element selectors: p, div, h1, etc.
 *   - Class selectors: .classname
 *   - Combined: element.classname
 *   - Grouped: selector1, selector2 { }
 *
 * Not supported (silently ignored):
 *   - Descendant/child selectors
 *   - Pseudo-classes and pseudo-elements
 *   - Media queries (content is skipped)
 *   - @import and other at-rules
 *
 * @font-face rules are collected into fontFaces() (family, weight, style, source path) on
 * builds with vector fonts.
 */

// One @font-face rule. href is the src url joined to the stylesheet's directory inside the
// EPUB, not yet normalised (it may contain "../" or %-escapes).
struct CssFontFace {
  uint32_t family = 0;  // CssParser::hashFontFamily of the declared name
  bool bold = false;
  bool italic = false;
  std::string href;
};

class CssParser {
 public:
  // Bump when CSS cache format or rules change; section caches are invalidated when this changes
  // v7: drop rules whose style sets no e-ink-relevant property (heap saving on CSS-heavy books)
  // v8: interpretDecoration also detects line-through (upstream #2397 text-decoration)
  // v9: !important is stripped from every declaration value, not only display/direction, so a
  //     declaration written "margin: 0 !important" is no longer discarded (upstream #3221)
  // v10: list-style-type is parsed and serialized (defined bit 18), so the style wire record
  //      grew by one byte (upstream #3500)
  // v11: font-weight 600 is bold (the rule cache stores the interpreted weight)
  // v12: font-weight/font-style `inherit` is stored as its own value
  // v16: font-family (defined bit 27) and its hash end each style record. Vector-font builds use
  //      a different number, so a card moved between boards re-parses with or without families.
  // v18/118: text-transform byte ends each style record.
  // v19/119: then a font-variant byte; ::first-line rules are kept under their own key.
  // (BOARD_HAS_PSRAM is the gate VectorFontSupport.h derives CROSSPOINT_VECTOR_FONTS from; host
  // tests set CSS_PARSE_FONT_FAMILIES.)
#if defined(BOARD_HAS_PSRAM) || defined(CSS_PARSE_FONT_FAMILIES)
  static constexpr bool PARSES_FONT_FAMILIES = true;
  static constexpr uint8_t CSS_CACHE_VERSION = 119;
#else
  static constexpr bool PARSES_FONT_FAMILIES = false;
  static constexpr uint8_t CSS_CACHE_VERSION = 19;
#endif
  // Per-rule border record in the cache: width + style for 4 sides, declared masks, shade.
  static constexpr size_t BORDER_RECORD_BYTES = 10;

  // The tag names and class tokens one chapter uses, so loadFromCache() keeps only the rules
  // resolveStyle() can match there. Hashes are case-insensitive FNV-1a; a class hashes with its
  // leading '.', exactly as it appears in a ".class" selector. Fixed capacity, heap-allocated once.
  class SelectorSet {
   public:
    static constexpr uint16_t CAPACITY = 512;
    // Collects from the chapter's XHTML. False (set unusable: load every rule) on OOM, a read
    // error, or more than CAPACITY distinct names.
    bool scan(HalFile& html);
    // Whether a stored selector key ("tag", ".class" or "tag.class") can match in this chapter.
    [[nodiscard]] bool wants(const std::string& key) const;
    [[nodiscard]] uint16_t size() const { return count_; }

   private:
    bool insert(uint32_t hash);
    [[nodiscard]] bool contains(uint32_t hash) const;
    std::unique_ptr<uint32_t[]> hashes_;  // sorted, unique
    uint16_t count_ = 0;
  };

  // Vertical-text interface, named as in matcha-reader so its VerticalSection compiles unchanged.
  // Our cache does not record which stylesheet a rule came from, so the filter admits everything.
  struct StylesheetFilter {
    [[nodiscard]] bool allows(uint8_t) const { return true; }
  };
  // VerticalBlockStyle::blockAlign values. Our CssUnit has no `auto`, so blockAlign stays 0.
  static constexpr uint8_t VERTICAL_BLOCK_CENTER = 1;
  static constexpr uint8_t VERTICAL_BLOCK_END = 2;
  // Distilled per-block layout parameters the VERTICAL engine consumes, in em units.
  struct VerticalBlockStyle {
    float startEm = 0;             // margin-top: every column of the block starts this many cells down
    float beforeEm = 0;            // margin-right: extra gap before the block's first column
    float afterEm = 0;             // margin-left: extra gap after the block's last column
    float hangEm = 0;              // padding-top + negative text-indent: hanging indent for wrapped lines
    float indentEm = -1;           // text-indent: a paragraph's first column starts this far down; -1 = not set
    bool alignCenter : 1 = false;  // text-align: center -> column content vertically centered
    bool alignEnd : 1 = false;     // text-align: right/end -> each column ends at the foot
    // font-size relative to the parent's size (em, %) rather than the body's (rem, px, pt).
    bool fontScaleOfParent : 1 = false;
    // font-family as a bookfonts slot; publisher fonts are not loaded here, so always 0.
    uint8_t fontSlot : 2 = 0;
    uint8_t blockAlign = 0;   // VERTICAL_BLOCK_*
    uint8_t borderEdges = 0;  // TOP/RIGHT/BOTTOM/LEFT bits of the visible border sides
    // font-size as a multiple of the parent or body size, in 32nds; always 0 here (see
    // verticalBlockStyleOf), so vertical text keeps the body size.
    uint8_t fontScale32 = 0;
    [[nodiscard]] float fontScale() const { return fontScale32 / 32.0f; }
    [[nodiscard]] bool any() const {
      return startEm > 0 || beforeEm > 0 || afterEm > 0 || hangEm > 0 || alignCenter || alignEnd || blockAlign != 0 ||
             borderEdges != 0 || indentEm >= 0 || fontScale32 != 0 || fontSlot != 0;
    }
  };
  // One styled-block rule keyed by hashes: the vertical engine matches "tag", ".class" and
  // "tag.class" only. tagHash 0 = any tag, classHash 0 = no class.
  struct VerticalBlockRule {
    uint32_t tagHash = 0;
    uint32_t classHash = 0;
    VerticalBlockStyle style;
  };
  // What the vertical engine takes from a style; the cache records and a style="" attribute map
  // the same way.
  [[nodiscard]] static VerticalBlockStyle verticalBlockStyleOf(const CssStyle& css);
  // Case-insensitive FNV-1a over a selector piece (tag name or class token). Never 0.
  static uint32_t blockSelectorHash(const char* s, size_t len);
  // Stream the on-disk rules cache and collect a VerticalBlockRule for every simple selector with
  // a vertical-relevant property, without materializing the rule map. Returns the count (<= maxOut).
  size_t collectVerticalStyles(std::vector<VerticalBlockRule>& out, size_t maxOut = 256,
                               const StylesheetFilter* stylesheets = nullptr) const;
  // A chapter's own <style> blocks, which the book's CSS cache does not hold. Capped, so one
  // chapter cannot take the heap.
  static constexpr size_t MAX_CHAPTER_STYLE_BYTES = 16 * 1024;
  // The rules of htmlPath's <style> blocks, merged into `out` within its reserved capacity. Uses
  // and then clears this parser's rule table. Returns how many were added.
  size_t appendChapterVerticalStyles(const std::string& htmlPath, std::vector<VerticalBlockRule>& out);

  explicit CssParser(std::string cachePath) : cachePath(std::move(cachePath)) {}
  ~CssParser() = default;

  // Non-copyable
  CssParser(const CssParser&) = delete;
  CssParser& operator=(const CssParser&) = delete;

  /**
   * Load and parse CSS from a file stream.
   * Can be called multiple times to accumulate rules from multiple stylesheets.
   * @param source Open file handle to read from
   * @return true if parsing completed (even if no rules found)
   */
  bool loadFromStream(HalFile& source, std::string_view baseDir = {});

  /** @font-face rules collected by loadFromStream, in source order. */
  [[nodiscard]] const std::vector<CssFontFace>& fontFaces() const { return fontFaces_; }

  /** Case-insensitive font-family identity; never 0. */
  [[nodiscard]] static uint32_t hashFontFamily(std::string_view name) {
    return blockSelectorHash(name.data(), name.size());
  }

  /** Clear font-family from rules whose family the book does not embed; drop rules left empty. */
  void dropUnembeddedFamilies();

  /** Write fontFaces() next to the rule cache. An empty list removes the file. */
  bool saveFontFaces() const;

  /** Read the faces saveFontFaces() wrote for the book cached at cachePath. */
  static bool loadFontFaces(const std::string& cachePath, std::vector<CssFontFace>& out);

  /**
   * Look up the style for an HTML element, considering tag name and class attributes.
   * Applies CSS cascade: element style < class style < element.class style
   *
   * @param tagName The HTML element name (e.g., "p", "div")
   * @param classAttr The class attribute value (may contain multiple space-separated classes)
   * @param pseudo Resolve the element's ::first-letter or ::first-line rules instead of its own
   * @return Combined style with all applicable rules merged
   */
  [[nodiscard]] CssStyle resolveStyle(const std::string& tagName, const std::string& classAttr,
                                      CssPseudo pseudo = CssPseudo::None) const;

  // Stored ::first-letter / ::first-line rules carry this suffix on their selector key.
  static constexpr const char* FIRST_LETTER_SUFFIX = "::first-letter";
  static constexpr const char* FIRST_LINE_SUFFIX = "::first-line";
  /** True when any rule for `pseudo` is stored, so callers can skip that lookup. */
  [[nodiscard]] bool hasPseudoRules(const CssPseudo pseudo) const {
    return (pseudoRules_ & (1u << static_cast<uint8_t>(pseudo))) != 0;
  }
  [[nodiscard]] bool hasFirstLetterRules() const { return hasPseudoRules(CssPseudo::FirstLetter); }

  /**
   * Parse an inline style attribute string.
   * @param styleValue The value of a style="" attribute
   * @return Parsed style properties
   */
  [[nodiscard]] static CssStyle parseInlineStyle(const std::string& styleValue);

  /**
   * Check if any rules have been loaded
   */
  [[nodiscard]] bool empty() const { return rulesBySelector_.empty(); }

  /**
   * Get count of loaded rule sets
   */
  [[nodiscard]] size_t ruleCount() const { return rulesBySelector_.size(); }

  /**
   * Clear all loaded rules
   */
  void clear() {
    rulesBySelector_.clear();
    pseudoRules_ = 0;
    stylePool_.clear();
    fontFaces_.clear();
    // Reset the bail latch with the store it guards. Without this a low-heap bail on one section
    // permanently silenced processRuleBlockWithStyle(), so every later inline <style> block was
    // discarded too -- loadFromCache() calls clear() at entry, so the latch outlived its cause.
    cssHeapBail_ = false;
    styleGateBail_ = false;
  }

  /**
   * Check if CSS rules cache file exists
   */
  bool hasCache() const;

  /**
   * Delete CSS rules cache file exists
   */
  void deleteCache() const;

  /**
   * Save parsed CSS rules to a cache file.
   * @return true if cache was written successfully
   */
  bool saveToCache() const;

  /**
   * Load CSS rules from a cache file.
   * Clears any existing rules before loading.
   * @param only If set, rules that cannot match any element in it are skipped.
   * @return true if cache was loaded successfully
   */
  bool loadFromCache(const SelectorSet* only = nullptr);

 private:
  // Distinct style values, referenced by index from rulesBySelector_. Real stylesheets have many
  // selectors that resolve to identical property sets (calibre emits hundreds of class rules
  // sharing a handful of styles), so pooling the CssStyle (104 B each) and keeping only a 2-byte
  // index per selector cuts the resident CSS heap ~2-4x — the peak that starved layout on
  // CSS-heavy books. Deduplicated in-RAM only; the on-disk cache format is unchanged (no version
  // bump, no re-parse). std::deque: element references stay valid across push_back, so the
  // indices findRule() dereferences are stable, and no single large contiguous block is needed.
  std::deque<CssStyle> stylePool_;

  // Storage: normalized selector -> index into stylePool_, kept sorted by selector.
  // std::deque, NOT std::vector: a CSS-heavy EPUB's 200-256 rules made a flat vector reallocate
  // to a single large contiguous block whose 2x doubling churn collapsed the largest free block
  // for the whole reading session. A deque stores entries in small (~0.5 KB) chunks: no giant
  // block, no doubling copy. It still supports the sorted-vector algorithm — random-access
  // iterators for findRule()'s std::lower_bound binary search and the cache-load std::sort.
  std::deque<std::pair<std::string, uint16_t>> rulesBySelector_;
  uint8_t pseudoRules_ = 0;  // bit (1 << CssPseudo) per pseudo-element with stored rules

  // Vertical-rule helpers: see collectVerticalStyles / appendChapterVerticalStyles.
  static void addVerticalRule(std::vector<VerticalBlockRule>& out, std::string_view selector, const CssStyle& css);
  static bool extractStyleBlocks(const std::string& htmlPath, const std::string& cssPath);

  // Find-or-append `style` in stylePool_, returning its index. Linear scan (the pool is small:
  // bounded by the count of DISTINCT styles). Never mutates an existing entry, so indices already
  // handed out stay valid (copy-on-write for the stream path's applyOver merges).
  uint16_t internStyle(const CssStyle& style);

  // Set when a rule insert was skipped because free heap ran genuinely low (a deque node's
  // bare-`new` would abort() under -fno-exceptions). Once set, the rest of the parse stops storing
  // rules so the book renders with partial CSS instead of crashing. Persists across the book's CSS
  // files (heap stays tight once exhausted).
  bool cssHeapBail_ = false;

  // Set the first time resolveStyle() refused to resolve because free heap was under
  // MIN_FREE_HEAP_FOR_CSS. Latched per load (cleared in clear()) purely so the log line fires
  // once per chapter build rather than once per element -- see resolveStyle().
  mutable bool styleGateBail_ = false;

  // Binary-search lookup into the sorted rules vector. Returns nullptr if absent.
  [[nodiscard]] const CssStyle* findRule(const std::string& key) const;

  std::string cachePath;
  std::vector<CssFontFace> fontFaces_;

  // Internal parsing helpers
  void parseFontFace(const std::string& declBlock, std::string_view baseDir);
  void processRuleBlockWithStyle(const std::string& selectorGroup, const CssStyle& style);
  static CssStyle parseDeclarations(const std::string& declBlock);
  static void parseDeclarationIntoStyle(const std::string& decl, CssStyle& style, std::string& propNameBuf,
                                        std::string& propValueBuf);

  // Individual property value parsers
  static CssTextAlign interpretAlignment(const std::string& val);
  static CssFontStyle interpretFontStyle(const std::string& val);
  static CssFontWeight interpretFontWeight(const std::string& val);
  static CssTextDecoration interpretDecoration(const std::string& val);
  static CssLength interpretLength(const std::string& val);
  /** Returns true only when a numeric length was parsed (e.g. 2em, 50%). False for auto/inherit/initial. */
  static bool tryInterpretLength(const std::string& val, CssLength& out);

  // String utilities
  static std::string normalized(const std::string& s);
  static void normalizedInto(const std::string& s, std::string& out);
  static std::vector<std::string> splitOnChar(const std::string& s, char delimiter);
  static std::vector<std::string> splitWhitespace(const std::string& s);
};
