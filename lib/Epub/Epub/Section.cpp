#include "Section.h"

#include <BufferedFile.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <LayoutProfile.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>  // build-time heap trajectory diagnostics (free + largest block)
#include <Serialization.h>
#include <Utf8.h>           // CJK-aware word joining in getTextFromSectionFile
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block for the contiguous-block trace
#include <esp_system.h>     // esp_get_free_heap_size() for the pre-parse heap-floor guard

#include <algorithm>

#include "Epub/css/CssParser.h"
#include "Page.h"
#include "hyphenation/Hyphenator.h"
#include "parsers/ChapterHtmlSlimParser.h"

namespace {
// v28: text decoration bits now include line-through in serialized wordStyles.
// v29: TextBlock word data stored as one flat arena (offset table + NUL-terminated
// text blob) instead of length-prefixed strings and per-field arrays.
// v34: merge bump. Combines upstream's v29 flat-arena layout, upstream's v30 Arabic
// shaping (getTextAdvanceX now measures the shaped visual text, so v29 word positions
// no longer match what drawText renders — #2541), and feat-dictionary's serialized
// wordStyle decoration semantics (line-through, #2397; NFC-composed words). Bumped past
// every lineage (upstream 30, feat-dictionary 33) so all pre-merge .bin auto-invalidate
// and regenerate cleanly.
// v35: CJK words split on MAX_WORD_SIZE now set nextWordContinues so the tail
// re-attaches to the head; cached word positions from v34 no longer match (#2652).
// v36: ImageBlock serializes the book-internal source href after the cache path
//      (lazy extraction: images are header-probed at build time and extracted on
//      first render — #2611).
// v37: TextBlock serializes a per-word ruby-annotation string; parser handles
//      <ruby>/<rt> (skips <rp>) for Chinese/Japanese furigana/pinyin (#2665).
// v38: parser starts a fresh text block with the parent style when a block-level
//      element closes, so bare text after it no longer inherits the closed block's
//      alignment/margins (#2679).
// v39: no structural change -- forces stale caches to rebuild so the build-time
//      image-inflate heap reclaim takes effect. Chapters whose image dimension
//      probe failed on a fragmented heap under older firmware had the image
//      dropped from the serialized layout (shown as its alt text); those .bin
//      files must regenerate to re-probe the image with the reclaim in place.
// v40: no structural change -- forces stale caches to rebuild so the lowered
//      MIN_FREE_HEAP_FOR_CSS gate (48KB -> 16KB) takes effect. Chapters built at
//      v39 while mid-build free heap grazed just under 48KB had resolveStyle()
//      return an empty style, baking CSS-less layout (missing alignment/margins)
//      into the .bin; those files must regenerate to re-apply local CSS.
// v41: <br> handling changed layout — a <br> after text is now a margin-stripped
//      line break (browser-like) and only a <br> whose block stays empty injects
//      the scene-break gap, so cached pages laid out by older versions no longer
//      match. Keeps <br>-per-paragraph books (common CJK formatting) from
//      re-adding container spacing at every paragraph (#2710).
// v42: Word-gap suppression at a CJK break opportunity now fires only for tokens glued in the
//      source (attachToPrevious); real whitespace between two words renders as a space again,
//      so the gaps between Hangul words survive instead of collapsing. Ruby base boundaries
//      carry the continuation flag explicitly to stay gap-less. v41 cached word positions had
//      the Korean spaces collapsed and no longer match (#2768).
// v43: Ruby overhang is charged to the neighbouring word rather than the group's own leader,
//      capped at half the neighbour's width instead of a flat ascender/2, and line breaking
//      now favours the longer line on equal cost. Both change where the breaks land, so v42
//      cached line/word positions no longer match (#2781).
// v44: Persist a uint32_t visible-text start offset for every page, so a reading
//      position can be expressed as a content offset rather than a page number
//      (#2805). Adds a fifth header offset slot and a per-page LUT.
// v45: no structural change -- forces stale caches to rebuild so the reworked CSS
//      cache-load gate takes effect (same situation as v40). The old gate reserved a
//      fixed 24KB largest contiguous block, which a fragmented X3 heap never has, so
//      loadFromCache() bailed before rule 0 and chapters were laid out with ZERO
//      stylesheet rules ("cache-load reserve bail: rules=0/52"). That unstyled layout
//      -- no italics, sizes, alignment or indents -- is baked into the .bin, so fixing
//      the gate alone changes nothing on screen until those files regenerate.
// v46: no structural change -- GfxRenderer::getTextWidth gained an SD advance-table fast
//      path, so text measured with an SD-card font no longer faults in each glyph to get its
//      ink extent. Like the getTextAdvanceX fast path it already sat beside, that path skips
//      kerning and ligatures (neither is resident during layout), so a measured width can
//      differ by a pixel or two from the v45 glyph-based one. Widths decide where lines break,
//      and v45 cached line/word positions were computed with the old ones.
// v47: Footnote href records grew from 96 to 256 bytes (#2722). Page serializes the
//      href field raw at sizeof(FootnoteEntry::href), so the record width in the file
//      changed — a v46 .bin read back at the new width desyncs every subsequent read.
//      Covers upstream's separate #2935 bump (their v37) as well; feat's numbering is
//      independently ahead, so this is one bump rather than two.
// v48: Focus Reading line breaking changed -- a visible hyphen or dash inside a word is now a
//      break opportunity, and Focus emphasis became a byte annotation on a whole token instead
//      of a two-token split, so the hyphenator sees the whole word and every legal break is
//      reachable. Both move where lines break, so v47 cached line/word positions no longer
//      match. Covers upstream's #2892 (their v38).
// v49: Ruby groups no longer break. setRubyGroupAt() clears noSpaceBefore on the group's
//      continuation words (the v48 boundary rework had left allowsBreak() true for them),
//      and a text-block soft flush is deferred while inside a <ruby> element. Both change
//      where lines and pages break around ruby. Covers upstream's #3102 (their v40).
// v50: Simple HTML table rows are laid out as positioned columns instead of
//      flattened paragraphs with synthetic row/cell labels, so v49 cached line
//      and word positions inside a table no longer match. Covers upstream's
//      #2654 (their v41).
// v51: !important is stripped from every CSS declaration value, so "margin: 0 !important"
//      now zeroes the margin instead of being discarded -- container spacing that used to
//      survive with extra paragraph spacing off is gone, and a block closing inside a
//      styled parent restarts without the parent's vertical margins. Both move where
//      lines and pages fall. Covers upstream's #3221 (their v51).
// v52: An inline element no longer resets text direction to the document default when it
//      carries no direction of its own -- it inherits the enclosing block's, so an <em> or
//      <a> inside an RTL paragraph stays RTL. Bidi reordering moves where the words on
//      those lines sit, so v51 cached positions no longer match. Covers upstream's #3198.
// v53: A superscript/subscript footnote link keeps its vertical-align styling. The link
//      handler used to overwrite the span style wholesale, dropping the sup/sub the
//      surrounding element had set, so the marker rendered on the baseline at full size.
//      Changes glyph size and baseline on those runs. Covers upstream's #3355.
// v54: Pages persist a link table -- href plus a tap rectangle per on-page link span -- so a
//      footnote or cross-reference can be followed by touch. New per-page section in the
//      serialized layout, so v53 files have nothing to read it from. Covers upstream's #3296.
// v55: No structural change -- forces stale caches to rebuild so page-alone image sizing
//      takes effect. A large image that starts its own page is now fitted to the VIEWPORT
//      rather than to the container the book's CSS shrank (an image width plus horizontal
//      margins on its wrapper commonly cost a quarter of the page). Image geometry is baked
//      into the .bin, so chapters laid out at v54 keep the squeezed size until they
//      regenerate. Same situation as v40 and v45.
// v56: Ordered lists number their items (1. 2. 3.), list-style-type: none suppresses the
//      marker entirely, and <ul>/<ol> containers contribute their own margins and padding to
//      their children's insets instead of being ignored. Marker text and indents both move
//      where lines wrap, so v55 cached line and word positions no longer match. Covers
//      upstream's #3500 (their v46).
// v57: Hangul no longer carries an implicit break opportunity on either side -- Korean words
//      wrap at spaces (CSS word-break: keep-all), and with hyphenation on a Hangul word may
//      still split at a line end wherever the CJK rules allow, with no hyphen drawn.
//      Justification stretches word spaces only, not the gaps between syllables. All three
//      move where lines break, so v56 cached line and word positions no longer match. Covers
//      upstream's #3700 (their v48).
// v58: Word and character spacing join the header (cache validation), and the cached
//      BlockStyle gains characterSpacing so a stored line renders at the tracking it was
//      laid out with. Covers upstream's #3528 (their v47).
// v59: Large images fill the page width regardless of the book's CSS size, and bleed into
//      the screen margin; the bleed joins the header (cache validation).
// v60: A one-column table row keeps the paragraph breaks inside its cell (they used to collapse
//      into one paragraph); multi-column rows are unchanged.
// v61: An image at least a quarter of the page tall fills the page like a wide one, so the
//      verdict no longer depends on the panel's width.
// v62: The paragraph-spacing header byte is a level (see paragraphGapPx()), not on/off.
// v63: A soft-flushed paragraph's continuation is no longer re-indented, and its top
//      margin/padding lands once, before the first line. Covers upstream's #3875.
// v64: A missing U+2588 FULL BLOCK / U+25A0 BLACK SQUARE is drawn as a solid rectangle with
//      font-sized metrics instead of advancing zero, so lines holding redaction blocks
//      break differently. Covers upstream's #3882 (their v52).
// v65: Header gains the paragraph-indent level after imageBleed.
// v69: <pre> keeps its line breaks and leading indentation, left-aligned and unindented,
//      inside a PageBox outline (page element tag 4).
// v70: An empty inline element with horizontal margin/padding (a spacer span) breaks the word.
// v71: Header gains furiganaEnabled after paragraphIndent; with it off, <rt> text is dropped.
// v72: A large image that starts its page drops its bottom margin when keeping it would shrink it.
// v74: PSRAM boards load the whole stylesheet (see CSS_CACHE_BYTE_BUDGET); rebuild truncated-CSS layouts.
// v75: Each build loads only the CSS rules its chapter's tags and classes can match, so a large
//      stylesheet no longer loses its late-sorting rules to the load budget on any board.
// v76: font-weight 600 is bold (CSS cache v11); rebuild layouts made with it as normal weight.
// v77: A left/center/right reader alignment replaces book justify in table cells.
// v78: The anchor map records empty <span id/> markers, places inline anchors on the page of
//      their word, and table-row anchors on the page the row's first line lands on.
// v79: A table row that falls back to stacked cells records its anchors on its first line's page.
// v80: A hanging indent (negative text-indent) never pulls a first line past its block's left inset.
// v81: A small image that is a link's only content (a note icon) becomes a "[n]" text marker.
// v82: Small images zoom with the reading font (line height over CSS's 19.2 px reference).
// v83: Text running into a block or heading stays in its own paragraph; CSS font-weight/style
//      `inherit` keeps the parent's emphasis.
// v84: Justified gaps count only stretchable literal spaces; TTF advances and SD-font layout
//      widths snap per glyph like drawText; lines may break after a glued hyphen or dash;
//      headings are not hyphenated.
// v85: Ruby layout follows Chromium's ruby-align: space-around and ruby-overhang: auto.
// v86: Line spacing multiplies font size instead of advanceY; rules, table separators and images
//      start below the previous line's glyphs.
// v87: Static GIF images are decoded and laid out instead of skipped.
// v91: A page's last line fits when its glyph box does, not its full line spacing.
// v92: Re-index for the PAGEFILL diagnostic (no format change).
// v93: (overhang, replaced by v94)
// v94: Paragraph gaps tighten to fit a page's last line, and widen on widow/orphan pages.
// v95: A lone first/last line moves only when the page's gaps can take up the room it leaves.
// v96: U+2000-U+200A and U+205F separate words like a space instead of drawing as a missing glyph.
// v105: Grid table cells keep their block breaks, size columns per language, and stack each
//       column's lines at their own heights, column by column; ™ composes from T and M.
// v106: Ruby sits a gap above its base (rubyGap), and ruby lines reserve that gap.
// v107: rubyGap widened from an eighth to a sixth of the ascender.
// v108: A middle dot (U+00B7, U+2027) beside a CJK character is no break opportunity.
// v109: Lines of a Japanese book with furigana on all reserve the ruby band (BlockStyle bit 2).
// v110: A paragraph's first line carries BlockStyle::paragraphStart (bit 4 of the same byte).
// v115: An ordered-list number in other-language text is bold.
// v116: That number is heavy (EpdFontFamily::HEAVY): struck twice, a pixel apart.
// v119: A <br> inside a <p>/<li>/heading adds no paragraph gap or indent; the reader alignment
//       leaves blocks the book centers, right-aligns or marks as verse alone.
// v120: A hyphen layout inserts at a line break is stored as U+00AD (drawn as '-'), so a
//       hyphen the author wrote is told apart.
// v121: Breaks after em dashes and ›/‹ follow upstream; CSS text-transform changes the stored text.
// v122: Optional per-word size array (small caps, inline font sizes; TextBlock flags bit 4).
// v123: Other-language letter spacing and paragraph spacing join the header.
// v124: Variation selectors and joiners have no advance, and no line breaks before them.
// v125: The furigana byte holds furiganaCacheByte (on/off and the Furigana Size).
constexpr uint8_t SECTION_FILE_VERSION = 125;
// Written into the version field while a build is in progress; patched to
// SECTION_FILE_VERSION only when the build is finalized. An abandoned /
// crash-interrupted .bin therefore carries version 0, which loadSectionFile rejects
// as unknown and clears -- so an incomplete file is never mistaken for a valid one.
constexpr uint8_t SECTION_FILE_INCOMPLETE_VERSION = 0;
// Written when a build is suspended partway (reader exited or device slept mid-build).
// The file carries valid pages 0..pageCount-1, all LUTs, and a trailer with the parse
// watermark (bytesConsumed, totalBytes) appended after the li LUT. loadSectionFile
// accepts it so a resume shows those pages instantly; the reader extends it by
// rebuilding in the background. Uses the same header layout as SECTION_FILE_VERSION,
// so finalized files are untouched by this feature; older firmware treats the sentinel
// as an unknown version and rebuilds, which is a safe downgrade.
// MUST change in lockstep with SECTION_FILE_VERSION: the sentinel IS the partial's
// format version, so a stale-format partial otherwise passes the header check and
// only fails (noisily, via the block-decode error path) when a page is loaded.
// Derived so the pairing can't be forgotten: 0xFE for v28, 0xFD for v29, ...
constexpr uint8_t SECTION_FILE_PARTIAL_VERSION = 0xFE - (SECTION_FILE_VERSION - 28);
// Embedded fonts used: family hash + point size each.
constexpr uint32_t EMBEDDED_USES_BYTES = EmbeddedFonts::MAX_SECTION_FONTS * (sizeof(uint32_t) + sizeof(uint8_t));
constexpr uint32_t HEADER_SIZE = sizeof(uint8_t) + sizeof(int) + sizeof(float) + sizeof(bool) + sizeof(uint8_t) +
                                 sizeof(uint16_t) + sizeof(uint16_t) + sizeof(uint16_t) + sizeof(bool) + sizeof(bool) +
                                 sizeof(uint8_t) + sizeof(bool) + sizeof(int8_t) + sizeof(uint8_t) + sizeof(uint8_t) +
                                 sizeof(uint8_t) + sizeof(bool) + sizeof(uint8_t) + sizeof(uint16_t) + sizeof(float) +
                                 sizeof(int8_t) + sizeof(uint8_t) + sizeof(uint8_t) + BookFontSizes::MAX_VECTOR_SIZES +
                                 EMBEDDED_USES_BYTES + sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint32_t) +
                                 sizeof(uint32_t) + sizeof(uint32_t);
// The reader-font sizes and embedded fonts the section's lines use sit right before the page count,
// patched at commit.
constexpr uint32_t FONT_PTS_OFFSET =
    HEADER_SIZE - sizeof(uint32_t) * 5 - sizeof(uint16_t) - EMBEDDED_USES_BYTES - BookFontSizes::MAX_VECTOR_SIZES;
}  // namespace

// Out-of-line so the unique_ptr<ChapterHtmlSlimParser> in BuildContext can be
// constructed/destroyed where the parser's full definition is visible.
Section::Section(const std::shared_ptr<Epub>& epub, const int spineIndex, GfxRenderer& renderer)
    : epub(epub),
      spineIndex(spineIndex),
      renderer(renderer),
      filePath(epub->getCachePath() + "/sections/" + std::to_string(spineIndex) + ".bin") {}

// Suspend any in-progress build so every section.reset() / navigation / sleep path
// persists the pages already laid out as a partial .bin instead of discarding them
// (no-op once a build has completed or never started).
Section::~Section() { suspendBuild(); }

uint32_t Section::onPageComplete(std::unique_ptr<Page> page) {
  if (!file) {
    LOG_ERR("SCT", "File not open for writing page %d", builtPageCount_);
    return 0;
  }

  LayoutProfile::Scope profScope(LayoutProfile::totals.pageWriteUs);
  const uint32_t position = file.position();
  if (!page->serialize(file)) {
    LOG_ERR("SCT", "Failed to serialize page %d", builtPageCount_);
    return 0;
  }
  LOG_DBG("SCT", "Page %d processed", builtPageCount_);

  builtPageCount_++;
  // pageCount is the pages available to read: a rebuild over a partial only raises it
  // once it has laid out more pages than the partial already covers.
  if (builtPageCount_ > pageCount) {
    pageCount = builtPageCount_;
  }
  return position;
}

void Section::writeSectionFileHeader(const ReaderRenderSpec& spec) {
  if (!file) {
    LOG_DBG("SCT", "File not open for writing header");
    return;
  }
  static_assert(
      HEADER_SIZE == sizeof(SECTION_FILE_VERSION) + sizeof(spec.fontId) + sizeof(spec.lineCompression) +
                         sizeof(spec.paragraphSpacing) + sizeof(spec.paragraphAlignment) + sizeof(spec.viewportWidth) +
                         sizeof(spec.viewportHeight) + sizeof(pageCount) + sizeof(spec.hyphenationEnabled) +
                         sizeof(spec.embeddedStyle) + sizeof(spec.imageRendering) + sizeof(spec.focusReadingEnabled) +
                         sizeof(spec.characterSpacing) + sizeof(spec.wordSpacingPercent) + sizeof(spec.imageBleed) +
                         sizeof(spec.paragraphIndent) + sizeof(spec.furiganaEnabled) + sizeof(spec.otherLangPercent) +
                         sizeof(spec.bookLanguage) + sizeof(spec.otherLangLineCompression) +
                         sizeof(spec.otherLangCharSpacing) + sizeof(spec.otherLangParaSpacing) +
                         sizeof(spec.publisherFonts) + BookFontSizes::MAX_VECTOR_SIZES + EMBEDDED_USES_BYTES +
                         sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint32_t) + sizeof(uint32_t),
      "Header size mismatch");
  // Written as the incomplete sentinel; finalizeBuild() patches it to
  // SECTION_FILE_VERSION as the last step, committing the file.
  serialization::writePod(file, SECTION_FILE_INCOMPLETE_VERSION);
  serialization::writePod(file, spec.fontId);
  serialization::writePod(file, spec.lineCompression);
  serialization::writePod(file, spec.paragraphSpacing);
  serialization::writePod(file, spec.paragraphAlignment);
  serialization::writePod(file, spec.viewportWidth);
  serialization::writePod(file, spec.viewportHeight);
  serialization::writePod(file, spec.hyphenationEnabled);
  serialization::writePod(file, spec.embeddedStyle);
  serialization::writePod(file, spec.imageRendering);
  serialization::writePod(file, spec.focusReadingEnabled);
  serialization::writePod(file, spec.characterSpacing);
  serialization::writePod(file, spec.wordSpacingPercent);
  serialization::writePod(file, spec.imageBleed);
  serialization::writePod(file, spec.paragraphIndent);
  serialization::writePod(file, furiganaCacheByte(spec));
  serialization::writePod(file, spec.otherLangPercent);
  serialization::writePod(file, spec.bookLanguage);
  serialization::writePod(file, spec.otherLangLineCompression);
  serialization::writePod(file, spec.otherLangCharSpacing);
  serialization::writePod(file, spec.otherLangParaSpacing);
  serialization::writePod(file, spec.publisherFonts);
  for (int i = 0; i < BookFontSizes::MAX_VECTOR_SIZES; ++i) {
    serialization::writePod(file, static_cast<uint8_t>(0));  // font sizes used (patched at commit)
  }
  for (uint32_t i = 0; i < EMBEDDED_USES_BYTES; ++i) {
    serialization::writePod(file, static_cast<uint8_t>(0));  // embedded fonts used (patched at commit)
  }
  serialization::writePod(file, pageCount);  // Placeholder for page count (will be initially 0, patched later)
  serialization::writePod(file, static_cast<uint32_t>(0));  // Placeholder for LUT offset (patched later)
  serialization::writePod(file, static_cast<uint32_t>(0));  // Placeholder for anchor map offset (patched later)
  serialization::writePod(file, static_cast<uint32_t>(0));  // Placeholder for paragraph LUT offset (patched later)
  serialization::writePod(file, static_cast<uint32_t>(0));  // Placeholder for li LUT offset (patched later)
  serialization::writePod(file, static_cast<uint32_t>(0));  // Placeholder for visible-offset LUT (patched later)
}

bool Section::loadSectionFile(const ReaderRenderSpec& spec) {
  if (!Storage.openFileForRead("SCT", filePath, file)) {
    return false;
  }

  // Match parameters
  bool filePartial = false;
  {
    uint8_t version;
    serialization::readPod(file, version);
    if (version != SECTION_FILE_VERSION && version != SECTION_FILE_PARTIAL_VERSION) {
      // Explicit close() required: member variable persists beyond function scope
      file.close();
      LOG_ERR("SCT", "Deserialization failed: Unknown version %u", version);
      clearCache();
      return false;
    }
    filePartial = (version == SECTION_FILE_PARTIAL_VERSION);

    int fileFontId;
    uint16_t fileViewportWidth, fileViewportHeight;
    float fileLineCompression;
    uint8_t fileParagraphSpacing;
    uint8_t fileParagraphAlignment;
    bool fileHyphenationEnabled;
    bool fileEmbeddedStyle;
    uint8_t fileImageRendering;
    bool fileFocusReadingEnabled;
    int8_t fileCharacterSpacing;
    uint8_t fileWordSpacingPercent;
    uint8_t fileImageBleed;
    uint8_t fileParagraphIndent;
    uint8_t fileFurigana;
    uint8_t fileOtherLangPercent;
    uint16_t fileBookLanguage;
    float fileOtherLangLineCompression;
    int8_t fileOtherLangCharSpacing;
    uint8_t fileOtherLangParaSpacing;
    uint8_t filePublisherFonts;
    serialization::readPod(file, fileFontId);
    serialization::readPod(file, fileLineCompression);
    serialization::readPod(file, fileParagraphSpacing);
    serialization::readPod(file, fileParagraphAlignment);
    serialization::readPod(file, fileViewportWidth);
    serialization::readPod(file, fileViewportHeight);
    serialization::readPod(file, fileHyphenationEnabled);
    serialization::readPod(file, fileEmbeddedStyle);
    serialization::readPod(file, fileImageRendering);
    serialization::readPod(file, fileFocusReadingEnabled);
    serialization::readPod(file, fileCharacterSpacing);
    serialization::readPod(file, fileWordSpacingPercent);
    serialization::readPod(file, fileImageBleed);
    serialization::readPod(file, fileParagraphIndent);
    serialization::readPod(file, fileFurigana);
    serialization::readPod(file, fileOtherLangPercent);
    serialization::readPod(file, fileBookLanguage);
    serialization::readPod(file, fileOtherLangLineCompression);
    serialization::readPod(file, fileOtherLangCharSpacing);
    serialization::readPod(file, fileOtherLangParaSpacing);
    serialization::readPod(file, filePublisherFonts);
    for (uint8_t& pt : fontPts_) serialization::readPod(file, pt);
    for (EmbeddedFonts::Use& use : embeddedUses_) {
      serialization::readPod(file, use.family);
      serialization::readPod(file, use.pt);
    }

    if (spec.fontId != fileFontId || spec.lineCompression != fileLineCompression ||
        spec.paragraphSpacing != fileParagraphSpacing || spec.paragraphAlignment != fileParagraphAlignment ||
        spec.viewportWidth != fileViewportWidth || spec.viewportHeight != fileViewportHeight ||
        spec.hyphenationEnabled != fileHyphenationEnabled || spec.embeddedStyle != fileEmbeddedStyle ||
        spec.imageRendering != fileImageRendering || spec.focusReadingEnabled != fileFocusReadingEnabled ||
        spec.characterSpacing != fileCharacterSpacing || spec.wordSpacingPercent != fileWordSpacingPercent ||
        spec.imageBleed != fileImageBleed || spec.paragraphIndent != fileParagraphIndent ||
        furiganaCacheByte(spec) != fileFurigana || spec.otherLangPercent != fileOtherLangPercent ||
        spec.bookLanguage != fileBookLanguage || spec.otherLangLineCompression != fileOtherLangLineCompression ||
        spec.otherLangCharSpacing != fileOtherLangCharSpacing ||
        spec.otherLangParaSpacing != fileOtherLangParaSpacing || spec.publisherFonts != filePublisherFonts) {
      file.close();
      LOG_ERR("SCT", "Deserialization failed: Parameters do not match");
      clearCache();
      return false;
    }
  }

  serialization::readPod(file, pageCount);

  if (filePartial) {
    // A partial's pageCount is the watermark of a suspended build. Read the watermark
    // trailer (appended after the visible-offset LUT) so estimatedTotalPages can extrapolate.
    uint32_t liLutOffset = 0;
    file.seek(HEADER_SIZE - sizeof(uint32_t) * 2);
    serialization::readPod(file, liLutOffset);
    uint32_t visibleLutOffset = 0;
    file.seek(HEADER_SIZE - sizeof(uint32_t));
    serialization::readPod(file, visibleLutOffset);
    const uint32_t trailerOffset = visibleLutOffset + static_cast<uint32_t>(pageCount) * sizeof(uint32_t);
    const bool trailerValid = pageCount > 0 && liLutOffset >= HEADER_SIZE && visibleLutOffset > liLutOffset &&
                              trailerOffset + 2 * sizeof(uint32_t) <= file.size();
    if (!trailerValid) {
      file.close();
      LOG_ERR("SCT", "Deserialization failed: malformed partial section");
      clearCache();
      pageCount = 0;
      return false;
    }
    file.seek(trailerOffset);
    serialization::readPod(file, partialBytesConsumed_);
    serialization::readPod(file, partialTotalBytes_);
    partial_ = true;
    partialPageCount_ = pageCount;
  }

  // Explicit close() required: member variable persists beyond function scope
  file.close();
  LOG_DBG("SCT", "Deserialization succeeded: %d pages%s", pageCount, filePartial ? " (partial)" : "");
  return true;
}

const uint8_t* Section::fontPts() const {
  if (build_ && build_->parser) return build_->parser->usedFontPts();
  return fontPts_;
}

const EmbeddedFonts::Use* Section::embeddedFonts() const {
  if (build_ && build_->parser) return build_->parser->usedEmbeddedFonts();
  return embeddedUses_;
}

// Your updated class method (assuming you are using the 'SD' object, which is a wrapper for a specific filesystem)
bool Section::clearCache() const {
  const std::string tmpBin = binTmpPath();
  if (Storage.exists(tmpBin.c_str())) {
    Storage.remove(tmpBin.c_str());
  }
  if (!Storage.exists(filePath.c_str())) {
    LOG_DBG("SCT", "Cache does not exist, no action needed");
    return true;
  }

  if (!Storage.remove(filePath.c_str())) {
    LOG_ERR("SCT", "Failed to clear cache");
    return false;
  }

  LOG_DBG("SCT", "Cache cleared successfully");
  return true;
}

const char* Section::buildFailureTag(BuildFailure::Reason r) {
  switch (r) {
    case BuildFailure::Reason::Stream:
      return "STREAM";
    case BuildFailure::Reason::LowHeap:
      return "LOWHEAP";
    case BuildFailure::Reason::OpenWrite:
      return "OPENW";
    case BuildFailure::Reason::Parse:
      return "PARSE";
    case BuildFailure::Reason::Lut:
      return "LUT";
    case BuildFailure::Reason::None:
      return "NONE";
  }
  return "?";
}

void Section::recordBuildFailure(const BuildFailure::Reason reason, const uint32_t floor, const uint32_t htmlSize,
                                 const uint8_t streamSub) {
  // Capture free heap BEFORE any cleanup (Storage.remove / cssParser->clear / file.close
  // recover heap, so sampling after them hides the real failure-point number).
  buildFailure_.reason = reason;
  buildFailure_.failHeap = esp_get_free_heap_size();
  buildFailure_.floor = floor;
  buildFailure_.htmlSize = htmlSize;
  buildFailure_.streamSub = streamSub;
}

bool Section::createSectionFile(const ReaderRenderSpec& spec, const std::function<void()>& popupFn,
                                BuildFailure* outFailure) {
  buildFailure_ = BuildFailure{};  // reset before this attempt
  // One-shot build: start, then lay out the whole section in a single pass.
  const bool ok = startBuild(spec, popupFn) && buildSomeMore(0) &&  // 0 = build to completion
                  buildComplete_;
  if (!ok && outFailure) *outFailure = buildFailure_;
  return ok;
}

bool Section::startBuild(const ReaderRenderSpec& spec, const std::function<void()>& popupFn) {
  if (build_) {
    LOG_ERR("SCT", "startBuild called while a build is already active");
    return false;
  }
  buildFailure_ = BuildFailure{};  // reset so lastBuildFailure() reflects this attempt
  LayoutProfile::reset();
  buildStartMs_ = millis();
  // Reclaim rebuildable font caches before the CSS and layout allocations. Both want large
  // contiguous blocks and the mini glyph/kern arenas sit right where they need them; a CSS
  // parse that loses that race bails and bakes an unstyled chapter into section.bin.
  // Everything here faults back in from SD on the next prewarm.
  if (auto* fontCache = renderer.getFontCacheManager()) {
    fontCache->releaseCache();
  }
  buildComplete_ = false;
  builtPageCount_ = 0;
  // Pages from a loaded partial stay readable (from filePath) while this build writes
  // to the tmp .bin, so availability never drops below the partial's watermark.
  pageCount = partial_ ? partialPageCount_ : 0;

  // Remove a stale tmp .bin from a crash-interrupted build; this build recreates it.
  {
    const std::string staleTmp = binTmpPath();
    if (Storage.exists(staleTmp.c_str())) {
      Storage.remove(staleTmp.c_str());
    }
  }

  const auto localPath = epub->getSpineItem(spineIndex).href;
  const auto htmlDir = epub->getCachePath() + "/html";
  const auto htmlPath = htmlDir + "/" + std::to_string(spineIndex) + ".html";
  const auto tmpHtmlPath = htmlDir + "/.tmp_" + std::to_string(spineIndex) + ".html";

  // Create cache directory if it doesn't exist
  {
    const auto sectionsDir = epub->getCachePath() + "/sections";
    Storage.mkdir(sectionsDir.c_str());
  }

  // Reuse the previously unzipped HTML if we already have it. The unzipped HTML is keyed only on the
  // book (it lives in the per-book cache dir), not on render settings, so it survives the invalidation
  // that wipes the layout (.bin) caches when font/margin/orientation change -- rebuilds then skip zip
  // inflation entirely. It's promoted by an atomic rename as soon as the inflate succeeds (below), so
  // even a window-only giant spine -- whose .bin never finalizes -- still caches its HTML, letting a
  // reopen skip the multi-second inflate. If htmlPath exists it is known-complete.
  // Inflated (uncompressed) HTML size + last stream sub-reason, hoisted to function scope so
  // the heap-floor guard and the Phase-A failure records below can see them on every path.
  uint32_t inflatedHtmlSize = 0;
  uint8_t streamReason = 0;  // last attempt's ZipFile::StreamResult (Reason::Stream sub-code)
  const bool reusedHtml = Storage.exists(htmlPath.c_str());
  bool htmlCached = reusedHtml;
  if (reusedHtml) {
    LOG_DBG("SCT", "Reusing cached HTML %s", htmlPath.c_str());
    HalFile hf;
    if (Storage.openFileForRead("SCT", htmlPath, hf)) inflatedHtmlSize = hf.size();
  } else {
    Storage.mkdir(htmlDir.c_str());

    // Retry logic for SD card timing issues
    bool streamed = false;
    uint32_t fileSize = 0;
    for (int attempt = 0; attempt < 3 && !streamed; attempt++) {
      if (attempt > 0) {
        LOG_DBG("SCT", "Retrying stream (attempt %d)...", attempt + 1);
        delay(50);  // Brief delay before retry
      }

      // Remove any incomplete file from previous attempt before retrying
      if (Storage.exists(tmpHtmlPath.c_str())) {
        Storage.remove(tmpHtmlPath.c_str());
      }

      HalFile tmpHtml;
      if (!Storage.openFileForWrite("SCT", tmpHtmlPath, tmpHtml)) {
        continue;
      }
      // Larger chunks mean far fewer SD writes inflating the HTML; a 1KB chunk turned a 584KB
      // single-spine novel into ~570 tiny writes (multi-second). 8KB keeps the transient buffers
      // small while cutting the write count 8x.
      streamed = epub->readItemContentsToStream(localPath, tmpHtml, 8192, /*allowEarlyStop=*/false, &streamReason);
      fileSize = tmpHtml.size();
      // Explicitly close() file before calling Storage.remove()
      tmpHtml.close();

      // If streaming failed, remove the incomplete file immediately
      if (!streamed && Storage.exists(tmpHtmlPath.c_str())) {
        Storage.remove(tmpHtmlPath.c_str());
        LOG_DBG("SCT", "Removed incomplete temp file after failed attempt");
      }
    }

    if (!streamed) {
      recordBuildFailure(BuildFailure::Reason::Stream, 0, 0, streamReason);
      LOG_ERR("SCT", "Failed to stream item contents to temp file after retries");
      return false;
    }
    inflatedHtmlSize = fileSize;

    LOG_DBG("SCT", "Streamed temp HTML to %s (%d bytes)", tmpHtmlPath.c_str(), fileSize);

    // Promote to the persistent HTML cache immediately -- the inflate is complete and the bytes are
    // valid regardless of whether the layout build finishes, so reopening (even a window-only spine
    // that never finalizes its .bin) skips re-inflation. If the rename fails we just parse the temp.
    if (Storage.rename(tmpHtmlPath.c_str(), htmlPath.c_str())) {
      htmlCached = true;
    } else {
      LOG_DBG("SCT", "Failed to promote HTML cache; parsing from temp");
    }
  }

  if (!Storage.openFileForWrite("SCT", binTmpPath(), file)) {
    recordBuildFailure(BuildFailure::Reason::OpenWrite, 0, inflatedHtmlSize);
    if (!reusedHtml) Storage.remove(tmpHtmlPath.c_str());
    return false;
  }

  // Remember the inflated HTML size so Parse/Lut failures in later build phases can report it.
  buildHtmlSize_ = inflatedHtmlSize;

  // Heap-floor guard. This is now only a "don't bother starting" heuristic, NOT crash protection:
  // the layout allocations are nothrow-hardened (ChapterHtmlSlimParser::signalOutOfMemory), so a
  // mid-build shortfall fails gracefully into the [E2 ... heap=N] overlay rather than aborting the
  // firmware. Because the finish path is safe, the floor is deliberately LENIENT — a build that runs
  // out mid-way costs only the abandoned attempt, whereas a too-high floor pre-rejects chapters that
  // would have built fine (observed: X4 spine 61 rejected at 46KB free though it could layout). The
  // floor was 36-48KB when it had to guarantee a crash-free finish; lowered to 18-28KB now that it
  // doesn't. It still scales mildly with inflated HTML as a proxy for transient density. NOTE: pages
  // stream to SD as they complete (onPageComplete), so the working set does NOT grow with total
  // chapter size — the real ceiling is the fragmented largest block, traced as largest8 below.
  {
    constexpr size_t PARSE_FLOOR_MIN = 18 * 1024;
    constexpr size_t PARSE_FLOOR_MAX = 28 * 1024;
    size_t requiredHeap = PARSE_FLOOR_MIN + inflatedHtmlSize;
    if (requiredHeap > PARSE_FLOOR_MAX) requiredHeap = PARSE_FLOOR_MAX;
    const size_t freeHeap = esp_get_free_heap_size();
    // DIAG: capture BOTH free and largest-contiguous at the gate. The floor tests free heap,
    // but on X3 the binding limit is often the largest block. Comparing the gate's largest8
    // against successful builds' largest8 (BUILD-START/DONE below) tells us whether lowering
    // the *free* floor would actually help this spine, without having to run the parse blind.
    const size_t largest8 = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (freeHeap < requiredHeap) {
      LOG_ERR("SCT", "Low heap (%u < %u, html=%u) before parse — skip to avoid OOM crash", (unsigned)freeHeap,
              (unsigned)requiredHeap, (unsigned)inflatedHtmlSize);
      SdDebugLog::log("SCT", "BUILD-GATE REJECT spine=%d free=%u largest8=%u required=%u html=%u", spineIndex,
                      (unsigned)freeHeap, (unsigned)largest8, (unsigned)requiredHeap, (unsigned)inflatedHtmlSize);
      recordBuildFailure(BuildFailure::Reason::LowHeap, requiredHeap, inflatedHtmlSize);
      file.close();
      Storage.remove(binTmpPath().c_str());
      if (!reusedHtml) Storage.remove(tmpHtmlPath.c_str());
      return false;
    }
    SdDebugLog::log("SCT", "BUILD-START spine=%d free=%u largest8=%u required=%u html=%u", spineIndex,
                    (unsigned)freeHeap, (unsigned)largest8, (unsigned)requiredHeap, (unsigned)inflatedHtmlSize);
  }
  ParsedText::takeDroppedLinkLines();  // count this build only
  // Header is written with the incomplete-version sentinel; finalizeBuild() commits it.
  writeSectionFileHeader(spec);

  auto ctx = makeUniqueNoThrow<BuildContext>();
  if (!ctx) {
    LOG_ERR("SCT", "OOM: BuildContext");
    file.close();
    Storage.remove(binTmpPath().c_str());
    if (!reusedHtml) Storage.remove(tmpHtmlPath.c_str());
    return false;
  }
  // htmlCached == "htmlPath is the live cache" (reused, or just promoted). finalizeBuild/abandonBuild
  // then leave the cached HTML alone; only an un-promoted temp (rename failed) is theirs to clean up.
  ctx->reusedHtml = htmlCached;
  ctx->htmlPath = htmlPath;
  ctx->tmpHtmlPath = tmpHtmlPath;
  ctx->parsePath = htmlCached ? htmlPath : tmpHtmlPath;

  // Derive the content base directory and image cache path prefix for the parser
  const size_t lastSlash = localPath.find_last_of('/');
  ctx->contentBase = (lastSlash != std::string::npos) ? localPath.substr(0, lastSlash + 1) : "";
  ctx->imageBasePath = epub->getCachePath() + "/img_" + std::to_string(spineIndex) + "_";

  if (spec.embeddedStyle) {
    ctx->cssParser = epub->getCssParser();
    // Load the book's CSS for this build, and clear it when the build finishes (finalize/suspend/
    // abandon). Keeping it resident across chapter builds pins the rule deque's scattered nodes for
    // the whole reading session, which caps the largest free block (~8KB observed) and starves every
    // subsequent build — so it is loaded per build and freed after, letting the heap recover between
    // chapters. The rules are pooled/deduplicated in RAM (CssParser) to keep this load small.
    // Only the rules this chapter's tags and classes can match, so a large book-wide stylesheet
    // fits the load budget. The set (~2KB) is freed at the end of this block, before the parse.
    unsigned chapterNames = 0;
    if (ctx->cssParser) {
      CssParser::SelectorSet used;
      HalFile html;
      const bool scanned = Storage.openFileForRead("SCT", ctx->parsePath, html) && used.scan(html);
      chapterNames = used.size();
      if (!ctx->cssParser->loadFromCache(scanned ? &used : nullptr)) {
        LOG_ERR("SCT", "Failed to load CSS from cache");
      }
    }
    // The one number that says whether this chapter will be styled at all. Every other signal on
    // this path is LOG_DBG/LOG_ERR, which the X3 cannot show — leaving "no CSS" undiagnosable.
    // names=0 means the chapter scan failed and every rule was offered.
    SdDebugLog::log("SCT", "css spine=%u parser=%d rules=%u names=%u free=%u", (unsigned)spineIndex,
                    ctx->cssParser ? 1 : 0, ctx->cssParser ? (unsigned)ctx->cssParser->ruleCount() : 0u, chapterNames,
                    (unsigned)ESP.getFreeHeap());
  } else {
    SdDebugLog::log("SCT", "css spine=%u DISABLED (embeddedStyle=0)", (unsigned)spineIndex);
  }

  // Collect TOC anchors for this spine so the parser can insert page breaks at chapter boundaries
  std::vector<std::string> tocAnchors;
  const int startTocIndex = epub->getTocIndexForSpineIndex(spineIndex);
  if (startTocIndex >= 0) {
    for (int i = startTocIndex; i < epub->getTocItemsCount(); i++) {
      auto entry = epub->getTocItem(i);
      if (entry.spineIndex != spineIndex) break;
      if (!entry.anchor.empty()) {
        tocAnchors.push_back(std::move(entry.anchor));
      }
    }
  }

  // The parser stores the path/contentBase/imageBasePath by reference, so they must
  // live in the BuildContext (which outlives the parser). The page-complete callback
  // captures the BuildContext pointer to append to its in-RAM LUT; build_ owns the
  // context for the parser's whole lifetime.
  BuildContext* ctxPtr = ctx.get();
  ctx->parser = makeUniqueNoThrow<ChapterHtmlSlimParser>(
      epub, ctxPtr->parsePath, renderer, spec.fontId, spec.lineCompression, spec.paragraphSpacing,
      spec.paragraphAlignment, spec.viewportWidth, spec.viewportHeight, spec.hyphenationEnabled,
      spec.focusReadingEnabled,
      [this, ctxPtr](std::unique_ptr<Page> page, const uint16_t paragraphIndex, const uint16_t listItemIndex,
                     const uint32_t visibleTextOffset) {
        ctxPtr->lut.push_back(
            {this->onPageComplete(std::move(page)), paragraphIndex, listItemIndex, visibleTextOffset});
      },
      spec.embeddedStyle, ctxPtr->contentBase, ctxPtr->imageBasePath, spec.imageRendering, std::move(tocAnchors),
      popupFn, ctxPtr->cssParser);
  if (!ctx->parser) {
    LOG_ERR("SCT", "OOM: ChapterHtmlSlimParser");
    if (ctx->cssParser) ctx->cssParser->clear();
    file.close();
    Storage.remove(binTmpPath().c_str());
    if (!reusedHtml) Storage.remove(tmpHtmlPath.c_str());
    return false;
  }

  ctx->parser->setTextSpacing(spec.characterSpacing, spec.wordSpacingPercent);
  ctx->parser->setParagraphIndent(spec.paragraphIndent);
  ctx->parser->setImageBleed(spec.imageBleed);
  ctx->parser->setFuriganaEnabled(spec.furiganaEnabled);
  ctx->parser->setOtherLanguageSize(spec.otherLangPercent, spec.bookLanguage);
  ctx->parser->setOtherLanguageLineCompression(spec.otherLangLineCompression);
  ctx->parser->setOtherLanguageSpacing(spec.otherLangCharSpacing, spec.otherLangParaSpacing);
  ctx->parser->setPublisherFonts(spec.publisherFonts);
  SdDebugLog::log("SCT", "other-lang spine=%d pct=%u bookLang=%u lang='%s' vector=%d readerPt=%u reserved=%u sizes=%d",
                  spineIndex, spec.otherLangPercent, spec.bookLanguage, epub->getLanguage().c_str(),
                  BookFontSizes::vectorActive(spec.fontId) ? 1 : 0, BookFontSizes::vectorReaderPt(),
                  BookFontSizes::reservedPt(), BookFontSizes::vectorSizeCount());
  Hyphenator::setPreferredLanguage(epub->getLanguage());
  build_ = std::move(ctx);

  if (!build_->parser->beginParse()) {
    LOG_ERR("SCT", "Failed to begin parse");
    abandonBuild();
    return false;
  }
  build_->totalBytes = build_->parser->parseTotalBytes();
  return true;
}

bool Section::buildSomeMore(const int maxPages, bool (*yieldNow)()) {
  if (!build_ || !build_->parser) {
    LOG_ERR("SCT", "buildSomeMore with no active build");
    return false;
  }
  // Pace on pages laid out by THIS build, not pageCount: during a rebuild over a partial,
  // pageCount stays pinned at the partial's watermark until the build passes it, which
  // would otherwise turn one "small" chunk into a blocking rebuild of the whole watermark.
  const int startCount = builtPageCount_;
  struct ProfileActive {
    ProfileActive() { LayoutProfile::active = true; }
    ~ProfileActive() { LayoutProfile::active = false; }
  } profileActive;
  for (;;) {
    ChapterHtmlSlimParser::ParseStatus status;
    {
      LayoutProfile::Scope profScope(LayoutProfile::totals.parseUs);
      // A yielding (background) build reads 256 B at a time so a touch is seen within ~one
      // paragraph's layout rather than after a whole 1 KB chunk of new CJK glyphs.
      status = build_->parser->parseStep(yieldNow ? 256 : 0);
    }
    if (status == ChapterHtmlSlimParser::ParseStatus::Error) {
      // Distinguish a graceful out-of-contiguous-heap stop (word vectors could not grow)
      // from a genuine markup parse error, so the reader shows the low-memory overlay
      // rather than a misleading "parse error" — and neither aborts the firmware.
      if (build_->parser->outOfMemory()) {
        recordBuildFailure(BuildFailure::Reason::LowHeap, 0, buildHtmlSize_);
        LOG_ERR("SCT", "Out of contiguous heap during layout — abandoning build");
        SdDebugLog::log("SCT", "BUILD-OOM spine=%d pages=%d free=%u largest8=%u html=%u", spineIndex, builtPageCount_,
                        (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                        (unsigned)buildHtmlSize_);
      } else {
        recordBuildFailure(BuildFailure::Reason::Parse, 0, buildHtmlSize_);
        LOG_ERR("SCT", "Parse error during incremental build");
        // A cached HTML is reused on every open without re-checking it, so one damaged by an
        // interrupted SD write would fail the same way forever. Drop it: the next open
        // re-inflates from the EPUB, which either heals it or proves the book itself is bad.
        if (build_->reusedHtml) {
          build_->parser->abortParse();  // closes the HTML before it is removed
          const bool dropped = Storage.remove(build_->htmlPath.c_str());
          SdDebugLog::log("SCT", "PARSE-FAIL spine=%d dropped cached html=%u removed=%d", spineIndex,
                          (unsigned)buildHtmlSize_, dropped ? 1 : 0);
        }
      }
      // Out of memory is not the chapter's fault: keep the pages laid out so far as a partial,
      // so the reader still has them while the heap recovers. A parse error would recur, so it
      // drops everything.
      if (buildFailure_.reason == BuildFailure::Reason::LowHeap) {
        suspendBuild();
      } else {
        abandonBuild();
      }
      return false;
    }
    if (status == ChapterHtmlSlimParser::ParseStatus::Done) {
      return finalizeBuild();
    }
    // ParseStatus::More: yield once we've laid out the requested number of pages, or as soon
    // as the caller has something more urgent to do.
    if ((maxPages > 0 && (builtPageCount_ - startCount) >= maxPages) || (yieldNow && yieldNow())) {
      build_->bytesConsumed = build_->parser->parseBytesConsumed();
      return true;
    }
  }
}

bool Section::hasHtmlCache() const {
  const std::string htmlPath = epub->getCachePath() + "/html/" + std::to_string(spineIndex) + ".html";
  return Storage.exists(htmlPath.c_str());
}

std::optional<uint16_t> Section::findAnchorDuringBuild(const std::string& anchor) const {
  if (!build_ || !build_->parser) return std::nullopt;
  for (const auto& [key, page] : build_->parser->getAnchors()) {
    if (key == anchor) return page;
  }
  return std::nullopt;
}

std::optional<uint16_t> Section::findAnchor(const std::string& anchor) const {
  if (const auto page = findAnchorDuringBuild(anchor)) {
    return page;
  }
  // Fall back to the on-disk anchor map: a finalized section, or a partial whose map
  // covers everything up to its watermark (nullopt past it -- build further and retry).
  return getPageForAnchor(anchor);
}

int Section::getTocIndexForPage(const int page) const {
  int selected = epub->getTocIndexForSpineIndex(spineIndex);
  int latestPage = -1;
  struct TocAnchor {
    size_t hash;
    int index;
  };
  // Bound scratch space to 512 bytes on C3; anchor text stays in the existing caches.
  constexpr size_t BATCH_SIZE = 64;
  auto targets = makeUniqueNoThrow<TocAnchor[]>(BATCH_SIZE);
  if (!targets) {
    LOG_ERR("SCT", "OOM: TOC anchor lookup");
    return selected;
  }
  HalFile anchorFile;
  uint16_t anchorCount = 0;
  std::optional<serialization::BufferedFileReader> anchorReader;
  uint32_t anchorStart = 0;
  if (openAnchorMap(anchorFile, anchorCount)) {
    anchorStart = anchorFile.position();
    // Reuse one 1 KB buffer across batches and interleaved TOC metadata reads.
    anchorReader.emplace(anchorFile, 1024);
  }
  std::string cachedAnchor;
  size_t count = 0;
  const auto considerAnchor = [&](const std::string& anchor, const uint16_t anchorPage, const bool fromDisk) {
    const size_t hash = std::hash<std::string>{}(anchor);
    for (size_t i = 0; i < count; ++i) {
      if (targets[i].hash != hash || epub->getTocItem(targets[i].index).anchor != anchor) continue;
      const int resolvedPage = fromDisk ? findAnchorDuringBuild(anchor).value_or(anchorPage) : anchorPage;
      if (resolvedPage <= page &&
          (resolvedPage > latestPage || (resolvedPage == latestPage && targets[i].index > selected))) {
        selected = targets[i].index;
        latestPage = resolvedPage;
      }
    }
  };
  const auto resolveBatch = [&]() {
    if (build_ && build_->parser) {
      for (const auto& [anchor, anchorPage] : build_->parser->getAnchors()) {
        considerAnchor(anchor, anchorPage, false);
      }
    }
    if (anchorReader && anchorReader->seek(anchorStart)) {
      for (uint16_t i = 0; i < anchorCount; ++i) {
        uint16_t anchorPage;
        serialization::readString(*anchorReader, cachedAnchor);
        serialization::readPod(*anchorReader, anchorPage);
        considerAnchor(cachedAnchor, anchorPage, true);
      }
    }
    count = 0;
  };
  const int first = std::max(0, selected);
  for (int i = first; i < epub->getTocItemsCount(); ++i) {
    const auto item = epub->getTocItem(i);
    if (item.spineIndex != spineIndex) continue;
    if (item.anchor.empty()) {
      if (page >= 0 && latestPage <= 0) {
        selected = i;
        latestPage = 0;
      }
    } else {
      targets[count++] = {std::hash<std::string>{}(item.anchor), i};
      if (count == BATCH_SIZE) resolveBatch();
    }
  }
  if (count > 0) resolveBatch();
  return selected;
}

uint16_t Section::estimatedTotalPages() const {
  // Extrapolation from a suspended session's watermark trailer. A static snapshot, so no EMA
  // damping is needed. Also the best guess while a rebuild is running but hasn't laid out
  // enough pages yet to extrapolate from its own progress.
  const auto partialEstimate = [this]() -> uint16_t {
    if (!partial_ || partialBytesConsumed_ == 0 || partialTotalBytes_ <= partialBytesConsumed_) {
      return pageCount;
    }
    const uint64_t est = static_cast<uint64_t>(partialPageCount_) * partialTotalBytes_ / partialBytesConsumed_;
    if (est <= pageCount) return pageCount;
    return est > 60000 ? 60000 : static_cast<uint16_t>(est);
  };

  if (!build_) {
    return partial_ ? partialEstimate() : pageCount;  // partial -> extrapolate, finalized -> exact
  }
  const uint32_t consumed = build_->bytesConsumed;
  const uint32_t total = build_->totalBytes;
  if (builtPageCount_ == 0 || consumed == 0 || total <= consumed) return partialEstimate();

  // Raw extrapolation: scale the pages built so far by the fraction of HTML still unparsed. This
  // re-derives from a growing, non-uniform sample, so it jitters up and down as the build crosses
  // dense vs sparse regions of the chapter.
  const uint64_t raw = static_cast<uint64_t>(builtPageCount_) * total / consumed;

  // Damp that jitter with an exponential moving average. Step it once per build advance (keyed on
  // bytesConsumed) rather than per status-bar redraw, so the smoothing rate doesn't depend on how
  // often we repaint. As the build nears the end, consumed -> total and raw -> the built count, so
  // the average settles onto the true count (and finalizeBuild then returns the exact pageCount).
  constexpr float ALPHA = 0.25f;  // weight of each new sample; lower = steadier but slower to settle
  if (build_->smoothedEstimate <= 0) {
    build_->smoothedEstimate = static_cast<float>(raw);  // seed on the first estimate
  } else if (consumed != build_->smoothedAtConsumed) {
    build_->smoothedEstimate += ALPHA * (static_cast<float>(raw) - build_->smoothedEstimate);
  }
  build_->smoothedAtConsumed = consumed;

  const uint64_t est = static_cast<uint64_t>(build_->smoothedEstimate + 0.5f);
  if (est <= pageCount) return pageCount;  // never fewer than the pages already available
  return est > 60000 ? 60000 : static_cast<uint16_t>(est);
}

int Section::buildProgressPercent() const {
  if (!build_ || build_->totalBytes == 0) return -1;
  const uint32_t consumed = build_->bytesConsumed;
  const uint32_t total = build_->totalBytes;
  if (consumed >= total) return 100;
  return static_cast<int>((static_cast<uint64_t>(consumed) * 100) / total);
}

// Write the LUTs and anchor map into the open tmp .bin, patch the header with the built
// page count and table offsets, stamp `version` as the commit point, then swap the tmp
// file over filePath. For SECTION_FILE_PARTIAL_VERSION a watermark trailer
// (bytesConsumed, totalBytes) is appended after the li LUT so a later open can estimate
// the total page count. The parser must still be alive (anchors are read from it).
// On failure the tmp is removed and any pre-existing file at filePath is left intact.
bool Section::commitBuildFile(const uint8_t version, const uint32_t bytesConsumed, const uint32_t totalBytes) {
  const bool asPartial = (version == SECTION_FILE_PARTIAL_VERSION);
  if (build_ && build_->parser) {
    const uint8_t* used = build_->parser->usedFontPts();
    std::copy(used, used + BookFontSizes::MAX_VECTOR_SIZES, fontPts_);
    const EmbeddedFonts::Use* embedded = build_->parser->usedEmbeddedFonts();
    std::copy(embedded, embedded + EmbeddedFonts::MAX_SECTION_FONTS, embeddedUses_);
  }

  const auto failCommit = [this]() {
    // Explicit close() required before remove (member variable, O_RDWR handle).
    file.close();
    Storage.remove(binTmpPath().c_str());
    return false;
  };

  const uint32_t lutOffset = file.position();
  for (const auto& entry : build_->lut) {
    if (entry.fileOffset == 0) {
      recordBuildFailure(BuildFailure::Reason::Lut, 0, buildHtmlSize_);
      LOG_ERR("SCT", "Failed to write LUT due to invalid page positions");
      return failCommit();
    }
    serialization::writePod(file, entry.fileOffset);
  }

  // Write anchor-to-page map for fragment navigation (e.g. footnote targets). For a
  // partial, skip anchors that landed on the incomplete trailing page the suspend drops.
  const uint32_t anchorMapOffset = file.position();
  const auto& anchors = build_->parser->getAnchors();
  uint16_t anchorCount = 0;
  for (const auto& [anchor, page] : anchors) {
    if (!asPartial || page < builtPageCount_) anchorCount++;
  }
  serialization::writePod(file, anchorCount);
  for (const auto& [anchor, page] : anchors) {
    if (asPartial && page >= builtPageCount_) continue;
    serialization::writeString(file, anchor);
    serialization::writePod(file, page);
  }
  if (!asPartial) {
    // inline = placed by word position (<a id>, empty <span id/>), row = on their table row's
    // page, carried = marker ended its paragraph, capped/poolFull = fell back or dropped.
    const auto& stats = build_->parser->getAnchorStats();
    SdDebugLog::log("SCT", "anchors spine=%d total=%u inline=%u row=%u carried=%u capped=%u poolFull=%u", spineIndex,
                    (unsigned)anchorCount, (unsigned)stats.inlineAnchors, (unsigned)stats.rowAnchors,
                    (unsigned)stats.carried, (unsigned)stats.capped, (unsigned)stats.poolFull);
  }

  const uint32_t paragraphLutOffset = file.position();
  serialization::writePod(file, static_cast<uint16_t>(build_->lut.size()));
  for (const auto& entry : build_->lut) {
    serialization::writePod(file, entry.paragraphIndex);
  }

  const uint32_t liLutFileOffset = static_cast<uint32_t>(file.position());
  for (const auto& entry : build_->lut) {
    serialization::writePod(file, entry.listItemIndex);
  }

  const uint32_t visibleLutFileOffset = static_cast<uint32_t>(file.position());
  for (const auto& entry : build_->lut) {
    serialization::writePod(file, entry.visibleTextOffset);
  }

  if (asPartial) {
    // Watermark trailer, located on load immediately after the visible-offset LUT.
    serialization::writePod(file, bytesConsumed);
    serialization::writePod(file, totalBytes);
  }

  // Patch header with the font sizes, the built page count and section offsets...
  file.seek(FONT_PTS_OFFSET);
  for (int i = 0; i < BookFontSizes::MAX_VECTOR_SIZES; ++i) {
    serialization::writePod(file, fontPts_[i]);
  }
  for (const EmbeddedFonts::Use& use : embeddedUses_) {
    serialization::writePod(file, use.family);
    serialization::writePod(file, use.pt);
  }
  file.seek(HEADER_SIZE - sizeof(uint32_t) * 5 - sizeof(builtPageCount_));
  serialization::writePod(file, builtPageCount_);
  serialization::writePod(file, lutOffset);
  serialization::writePod(file, anchorMapOffset);
  serialization::writePod(file, paragraphLutOffset);
  serialization::writePod(file, liLutFileOffset);
  serialization::writePod(file, visibleLutFileOffset);
  // ...then commit by overwriting the sentinel version with the real one. Writing the
  // version last makes it the commit point: a crash before here leaves version 0.
  file.seek(0);
  serialization::writePod(file, version);
  // Explicit close() required: member variable persists beyond function scope
  file.close();

  // Swap into place. A crash between remove and rename loses the old file but keeps a
  // fully-committed tmp; the next build just removes it and rebuilds.
  if (Storage.exists(filePath.c_str())) {
    Storage.remove(filePath.c_str());
  }
  if (!Storage.rename(binTmpPath().c_str(), filePath.c_str())) {
    LOG_ERR("SCT", "Failed to move built section into place");
    Storage.remove(binTmpPath().c_str());
    return false;
  }
  return true;
}

bool Section::finalizeBuild() {
  // Flush the trailing page (emits the last page via the completePageFn into the LUT).
  // A false return means layout dropped content (OOM); committing would persist a section
  // cache with holes in the text, so abandon the build instead.
  if (!build_->parser->finishParse()) {
    recordBuildFailure(BuildFailure::Reason::LowHeap, 0, buildHtmlSize_);
    LOG_ERR("SCT", "Out of heap while flushing the last page — abandoning build");
    abandonBuild();
    return false;
  }

  if (!build_->reusedHtml) {
    // Parse succeeded: promote the freshly unzipped HTML to the persistent cache so future
    // rebuilds skip zip inflation. If promotion fails, drop the temp -- the build still succeeded.
    if (!Storage.rename(build_->tmpHtmlPath.c_str(), build_->htmlPath.c_str())) {
      LOG_DBG("SCT", "Failed to promote HTML cache, removing temp");
      Storage.remove(build_->tmpHtmlPath.c_str());
    }
  }

  const bool committed = commitBuildFile(SECTION_FILE_VERSION, 0, 0);
  if (build_->cssParser) build_->cssParser->clear();
  build_.reset();
  if (!committed) {
    // commitBuildFile removed filePath before the failed swap, so nothing valid remains.
    partial_ = false;
    partialPageCount_ = 0;
    pageCount = 0;
    builtPageCount_ = 0;
    return false;
  }
  buildComplete_ = true;
  partial_ = false;
  partialPageCount_ = 0;
  pageCount = builtPageCount_;
  // linkDrops = lines whose link tap targets were dropped for lack of heap (text kept).
  SdDebugLog::log("SCT", "BUILD-DONE spine=%d pages=%d free=%u largest8=%u linkDrops=%u", spineIndex, (int)pageCount,
                  (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                  (unsigned)ParsedText::takeDroppedLinkLines());
  // Times in ms. lines includes pageWrite; glyph includes raster; ensure/widths/breaks/lines/img include
  // the glyph and kern faults they trigger. wall = start to done, ticks and page draws between included.
  const auto& t = LayoutProfile::totals;
  SdDebugLog::log("SCT",
                  "BUILD-PROF spine=%d wall=%lu parse=%u ensure=%u widths=%u breaks=%u lines=%u pageWrite=%u img=%u "
                  "glyph=%u/%u raster=%u sd=%u/%u kern=%u/%u flush=%u paras=%u words=%u",
                  spineIndex, static_cast<unsigned long>(millis() - buildStartMs_), (unsigned)(t.parseUs / 1000),
                  (unsigned)(t.ensureUs / 1000), (unsigned)(t.widthsUs / 1000), (unsigned)(t.breaksUs / 1000),
                  (unsigned)(t.linesUs / 1000), (unsigned)(t.pageWriteUs / 1000), (unsigned)(t.imageUs / 1000),
                  (unsigned)t.glyphFaults, (unsigned)(t.glyphUs / 1000), (unsigned)(t.rasterUs / 1000),
                  (unsigned)t.sdReads, (unsigned)(t.sdReadUs / 1000), (unsigned)t.kernFaults,
                  (unsigned)(t.kernUs / 1000), (unsigned)t.glyphFlushes, (unsigned)t.paragraphs, (unsigned)t.words);
  return true;
}

void Section::suspendBuild() {
  if (!build_) return;

  // Only worth persisting if this build produced pages a pre-existing partial doesn't
  // already cover; otherwise keep the older (bigger) partial and just drop the tmp.
  const bool worthKeeping = builtPageCount_ > 0 && (!partial_ || builtPageCount_ > partialPageCount_);

  bool committed = false;
  if (worthKeeping) {
    // Capture the parse watermark and commit before tearing the parser down (the anchor
    // map is read from it). The incomplete trailing page is intentionally not flushed:
    // only fully laid-out pages are persisted, and the rebuild re-derives the rest.
    const uint32_t consumed = static_cast<uint32_t>(build_->parser->parseBytesConsumed());
    committed = commitBuildFile(SECTION_FILE_PARTIAL_VERSION, consumed, build_->totalBytes);
    if (committed) {
      partial_ = true;
      partialPageCount_ = builtPageCount_;
      partialBytesConsumed_ = consumed;
      partialTotalBytes_ = build_->totalBytes;
      LOG_INF("SCT", "Suspended build: %u pages persisted", builtPageCount_);
    }
  }

  if (build_->parser) build_->parser->abortParse();
  if (build_->cssParser) build_->cssParser->clear();
  if (!committed && file) {
    // Explicit close() required before remove (member variable, O_RDWR handle).
    file.close();
    Storage.remove(binTmpPath().c_str());
  }
  if (!build_->reusedHtml && Storage.exists(build_->tmpHtmlPath.c_str())) {
    Storage.remove(build_->tmpHtmlPath.c_str());
  }
  build_.reset();
  buildComplete_ = false;
  pageCount = partial_ ? partialPageCount_ : 0;
  builtPageCount_ = 0;
}

void Section::abandonBuild() {
  if (!build_) return;
  if (build_->parser) build_->parser->abortParse();
  if (build_->cssParser) build_->cssParser->clear();
  if (file) {
    // Explicit close() required before remove (member variable, O_RDWR handle).
    file.close();
    Storage.remove(binTmpPath().c_str());
  }
  // A parse error would recur against the same HTML, so drop any partial too -- resuming
  // from it would just re-enter the failing build every open.
  if (Storage.exists(filePath.c_str())) {
    Storage.remove(filePath.c_str());
  }
  if (!build_->reusedHtml && Storage.exists(build_->tmpHtmlPath.c_str())) {
    Storage.remove(build_->tmpHtmlPath.c_str());
  }
  build_.reset();
  buildComplete_ = false;
  partial_ = false;
  partialPageCount_ = 0;
  pageCount = 0;
  builtPageCount_ = 0;
}

std::unique_ptr<Page> Section::loadPageDuringBuild(const int page) {
  if (!build_ || page < 0 || page >= static_cast<int>(build_->lut.size()) || !file) {
    return nullptr;
  }
  const uint32_t pos = build_->lut[page].fileOffset;
  if (pos == 0) {
    return nullptr;
  }
  // The .bin is open O_RDWR for the build. Read the already-written page, then restore
  // the write cursor so the next onPageComplete keeps appending where it left off.
  const uint32_t writePos = file.position();
  file.seek(pos);
  auto p = Page::deserialize(file);
  file.seek(writePos);
  return p;
}

// Read a page from the committed file at filePath (finalized section or partial from a
// previous session). Uses a local handle so it is safe while a build holds the member
// `file` open on the tmp .bin.
std::unique_ptr<Page> Section::loadPageAt(const int page) const {
  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return nullptr;
  }

  f.seek(HEADER_SIZE - sizeof(uint32_t) * 5);
  uint32_t lutOffset;
  serialization::readPod(f, lutOffset);
  // A truncated or damaged file can point anywhere: keep both reads inside the file.
  const size_t fileSize = f.size();
  const size_t lutEntry = static_cast<size_t>(lutOffset) + sizeof(uint32_t) * page;
  if (lutOffset < HEADER_SIZE || lutEntry + sizeof(uint32_t) > fileSize || !f.seek(lutEntry)) {
    LOG_ERR("SCT", "Page %d: LUT entry outside section file", page);
    return nullptr;
  }
  uint32_t pagePos;
  serialization::readPod(f, pagePos);
  if (pagePos < HEADER_SIZE || pagePos >= fileSize || !f.seek(pagePos)) {
    LOG_ERR("SCT", "Page %d: page offset outside section file", page);
    return nullptr;
  }

  return Page::deserialize(f);
  // No f.close() needed -- DESTRUCTOR_CLOSES_FILE=1 handles it at scope exit
}

std::unique_ptr<Page> Section::loadPage(const int page) {
  if (page < 0) {
    return nullptr;
  }
  if (build_ && page < static_cast<int>(build_->lut.size())) {
    return loadPageDuringBuild(page);
  }
  // Not (yet) in the active build: serve from the file on disk -- a finalized section,
  // or a partial from a previous session whose pages the rebuild hasn't reached again.
  const int onDisk = partial_ ? partialPageCount_ : (build_ ? 0 : pageCount);
  if (page >= onDisk) {
    return nullptr;
  }
  return loadPageAt(page);
}

std::string Section::getTextFromSectionFile() {
  std::string fullText;
  auto p = loadPage(currentPage);
  if (p) {
    for (const auto& el : p->elements) {
      if (el->getTag() == TAG_PageLine) {
        const auto& line = static_cast<const PageLine&>(*el);
        if (line.getBlock()) {
          const auto& block = *line.getBlock();
          for (uint16_t i = 0; i < block.wordCount(); i++) {
            const char* word = block.wordText(i);
            // A space is the ONLY delimiter this flattened form has, so callers that split it
            // back apart (TextSettingsPreview::relayout) cannot tell a real space from a mere
            // word boundary. Layout knows the difference — noSpaceBefore per word — but that
            // is exactly what flattening discards, so the join has to reconstruct the rule.
            // Without this, CJK reaches the Reader Options preview and the QR text as
            // "中 国 人 民".
            if (utf8NeedsSpaceBetween(fullText, word)) fullText += " ";
            fullText += word;
          }
        }
      }
    }
  }
  return fullText;
}

std::optional<uint16_t> Section::getCachedPageCount() const {
  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return std::nullopt;
  }

  const uint32_t fileSize = f.size();
  if (fileSize < HEADER_SIZE) {
    return std::nullopt;
  }

  // Only a finalized section's count is the chapter total; a partial's count is just the
  // suspended build's watermark, which would skew progress mapping. Callers fall back to
  // their own estimates.
  uint8_t version;
  serialization::readPod(f, version);
  if (version != SECTION_FILE_VERSION) {
    return std::nullopt;
  }

  f.seek(HEADER_SIZE - sizeof(uint32_t) * 5 - sizeof(uint16_t));
  uint16_t count;
  serialization::readPod(f, count);
  return count;
}

bool Section::openAnchorMap(HalFile& f, uint16_t& count) const {
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return false;
  }

  const uint32_t fileSize = f.size();
  f.seek(HEADER_SIZE - sizeof(uint32_t) * 4);
  uint32_t anchorMapOffset;
  serialization::readPod(f, anchorMapOffset);
  if (anchorMapOffset == 0 || anchorMapOffset >= fileSize) {
    return false;
  }

  f.seek(anchorMapOffset);
  serialization::readPod(f, count);
  return true;
}

std::optional<uint16_t> Section::getPageForAnchor(const std::string& anchor) const {
  HalFile f;
  uint16_t count;
  if (!openAnchorMap(f, count)) return std::nullopt;
  for (uint16_t i = 0; i < count; i++) {
    std::string key;
    uint16_t page;
    serialization::readString(f, key);
    serialization::readPod(f, page);
    if (key == anchor) {
      return page;
    }
  }

  return std::nullopt;
}

size_t Section::findAnchors(const char* const* ids, const size_t count, uint16_t* pages) const {
  size_t found = 0;
  for (size_t i = 0; i < count; i++) pages[i] = UINT16_MAX;
  if (build_ && build_->parser) {
    for (const auto& [key, page] : build_->parser->getAnchors()) {
      for (size_t i = 0; i < count; i++) {
        if (pages[i] == UINT16_MAX && key == ids[i]) {
          pages[i] = page;
          found++;
        }
      }
    }
  }
  if (found == count) return found;
  HalFile f;
  uint16_t mapCount = 0;
  if (!openAnchorMap(f, mapCount)) return found;
  const uint32_t start = f.position();
  serialization::BufferedFileReader reader(f, 512);
  if (!reader.seek(start)) return found;
  std::string key;
  for (uint16_t a = 0; a < mapCount && found < count; a++) {
    uint16_t page = 0;
    serialization::readString(reader, key);
    serialization::readPod(reader, page);
    for (size_t i = 0; i < count; i++) {
      if (pages[i] == UINT16_MAX && key == ids[i]) {
        pages[i] = page;
        found++;
      }
    }
  }
  return found;
}

std::optional<uint16_t> Section::getPageForParagraphIndex(const uint16_t pIndex) const {
  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return std::nullopt;
  }

  const uint32_t fileSize = f.size();
  f.seek(HEADER_SIZE - sizeof(uint32_t) * 3);
  uint32_t paragraphLutOffset;
  serialization::readPod(f, paragraphLutOffset);
  if (paragraphLutOffset == 0 || paragraphLutOffset >= fileSize) {
    return std::nullopt;
  }

  f.seek(paragraphLutOffset);
  uint16_t count;
  serialization::readPod(f, count);
  if (count == 0) {
    return std::nullopt;
  }

  const uint32_t lutEnd = paragraphLutOffset + sizeof(uint16_t) + count * sizeof(uint16_t);
  if (lutEnd > fileSize) {
    return std::nullopt;
  }

  uint16_t resultPage = count - 1;
  for (uint16_t i = 0; i < count; i++) {
    uint16_t pagePIdx;
    serialization::readPod(f, pagePIdx);
    if (pagePIdx >= pIndex) {
      resultPage = i;
      break;
    }
  }

  return resultPage;
}

std::optional<uint16_t> Section::getParagraphIndexForPage(const uint16_t page) const {
  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return std::nullopt;
  }

  const uint32_t fileSize = f.size();
  f.seek(HEADER_SIZE - sizeof(uint32_t) * 3);
  uint32_t paragraphLutOffset;
  serialization::readPod(f, paragraphLutOffset);
  if (paragraphLutOffset == 0 || paragraphLutOffset >= fileSize) {
    return std::nullopt;
  }

  f.seek(paragraphLutOffset);
  uint16_t count;
  serialization::readPod(f, count);
  if (count == 0 || page >= count) {
    return std::nullopt;
  }

  const uint32_t entryEnd = paragraphLutOffset + sizeof(uint16_t) + (page + 1) * sizeof(uint16_t);
  if (entryEnd > fileSize) {
    return std::nullopt;
  }

  f.seek(paragraphLutOffset + sizeof(uint16_t) + page * sizeof(uint16_t));
  uint16_t pIdx;
  serialization::readPod(f, pIdx);
  return pIdx;
}

std::optional<uint16_t> Section::getPageForListItemIndex(const uint16_t liIndex) const {
  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f)) {
    return std::nullopt;
  }

  const uint32_t fileSize = f.size();
  f.seek(HEADER_SIZE - sizeof(uint32_t) * 2);
  uint32_t liLutOffset;
  serialization::readPod(f, liLutOffset);
  if (liLutOffset == 0 || liLutOffset >= fileSize) {
    return std::nullopt;
  }

  // The li LUT shares count with the paragraph LUT; read count from paragraphLutOffset
  f.seek(HEADER_SIZE - sizeof(uint32_t) * 3);
  uint32_t paragraphLutOffset;
  serialization::readPod(f, paragraphLutOffset);
  if (paragraphLutOffset == 0 || paragraphLutOffset >= fileSize) {
    return std::nullopt;
  }

  f.seek(paragraphLutOffset);
  uint16_t count;
  serialization::readPod(f, count);
  if (count == 0) {
    return std::nullopt;
  }

  const uint32_t lutEnd = liLutOffset + count * sizeof(uint16_t);
  if (lutEnd > fileSize) {
    return std::nullopt;
  }

  f.seek(liLutOffset);
  uint16_t resultPage = count - 1;
  for (uint16_t i = 0; i < count; i++) {
    uint16_t pageLiIdx;
    serialization::readPod(f, pageLiIdx);
    if (pageLiIdx >= liIndex) {
      resultPage = i;
      break;
    }
  }

  return resultPage;
}

std::optional<uint32_t> Section::getVisibleTextOffsetForPage(const uint16_t page) const {
  if (build_ && page < build_->lut.size()) {
    return build_->lut[page].visibleTextOffset;
  }

  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f) || f.size() < HEADER_SIZE) {
    return std::nullopt;
  }

  uint8_t version;
  serialization::readPod(f, version);
  if (version != SECTION_FILE_VERSION && version != SECTION_FILE_PARTIAL_VERSION) {
    return std::nullopt;
  }

  f.seek(HEADER_SIZE - sizeof(uint32_t) * 5 - sizeof(uint16_t));
  uint16_t count;
  serialization::readPod(f, count);
  if (page >= count) {
    return std::nullopt;
  }

  f.seek(HEADER_SIZE - sizeof(uint32_t));
  uint32_t visibleLutOffset;
  serialization::readPod(f, visibleLutOffset);
  const uint32_t entryOffset = visibleLutOffset + static_cast<uint32_t>(page) * sizeof(uint32_t);
  if (visibleLutOffset < HEADER_SIZE || entryOffset + sizeof(uint32_t) > f.size()) {
    return std::nullopt;
  }

  f.seek(entryOffset);
  uint32_t result;
  serialization::readPod(f, result);
  return result;
}

std::optional<uint16_t> Section::getPageForVisibleTextOffset(const uint32_t offset,
                                                             const bool preferFirstAtOffset) const {
  const auto findInEntries = [offset, preferFirstAtOffset](const auto& entries) -> std::optional<uint16_t> {
    if (entries.empty()) return std::nullopt;
    uint16_t result = 0;
    for (size_t i = 0; i < entries.size(); i++) {
      const uint32_t pageStart = entries[i].visibleTextOffset;
      if (preferFirstAtOffset && pageStart == offset) {
        return static_cast<uint16_t>(i);
      }
      if (pageStart > offset) break;
      result = static_cast<uint16_t>(i);
    }
    return result;
  };

  if (build_ && !build_->lut.empty()) {
    // Resolve within the active build's known range. Later offsets may still be
    // covered by an on-disk partial that the resumed build has not reached yet.
    if (offset <= build_->lut.back().visibleTextOffset) {
      return findInEntries(build_->lut);
    }
  }

  HalFile f;
  if (!Storage.openFileForRead("SCT", filePath, f) || f.size() < HEADER_SIZE) {
    return std::nullopt;
  }

  uint8_t version;
  serialization::readPod(f, version);
  if (version != SECTION_FILE_VERSION && version != SECTION_FILE_PARTIAL_VERSION) {
    return std::nullopt;
  }
  const bool partial = version == SECTION_FILE_PARTIAL_VERSION;

  f.seek(HEADER_SIZE - sizeof(uint32_t) * 5 - sizeof(uint16_t));
  uint16_t count;
  serialization::readPod(f, count);
  if (count == 0) {
    return std::nullopt;
  }

  f.seek(HEADER_SIZE - sizeof(uint32_t));
  uint32_t visibleLutOffset;
  serialization::readPod(f, visibleLutOffset);
  if (visibleLutOffset < HEADER_SIZE || visibleLutOffset + static_cast<uint32_t>(count) * sizeof(uint32_t) > f.size()) {
    return std::nullopt;
  }

  if (!f.seek(visibleLutOffset)) {
    LOG_ERR("SCT", "Failed to seek visible-text LUT");
    return std::nullopt;
  }
  uint16_t result = 0;
  uint32_t lastPageStart = 0;
  constexpr uint32_t BATCH_PAGE_COUNT = 32;
  uint32_t starts[BATCH_PAGE_COUNT];  // 128-byte stack buffer; offsets stay in file order for ties.
  for (uint32_t base = 0; base < count; base += BATCH_PAGE_COUNT) {
    const uint32_t batch = std::min<uint32_t>(BATCH_PAGE_COUNT, count - base);
    const size_t bytes = batch * sizeof(uint32_t);
    if (f.read(starts, bytes) != static_cast<int>(bytes)) {
      LOG_ERR("SCT", "Failed to read visible-text LUT batch");
      return std::nullopt;
    }
    for (uint32_t i = 0; i < batch; ++i) {
      lastPageStart = starts[i];
      if (lastPageStart > offset) return result;
      result = static_cast<uint16_t>(base + i);
      if (preferFirstAtOffset && lastPageStart == offset) return result;
    }
  }
  if (partial && offset > lastPageStart) {
    return std::nullopt;
  }
  return result;
}
