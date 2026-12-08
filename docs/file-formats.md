# File Formats

These formats describe the SD-card cache files under `/.crosspoint/epub_<hash>/`.
All POD fields are written in the ESP32 little-endian representation used by
`Serialization.h`; strings are length-prefixed UTF-8.

## `book.bin`

### Version 10

`book.bin` stores EPUB metadata plus lookup tables for spine and TOC entries.
The current firmware writes this version from `BookMetadataCache`.

ImHex pattern:

```c++
import std.mem;
import std.string;
import std.core;

#define EXPECTED_VERSION 10
#define MAX_STRING_LENGTH 65535

struct String {
    u32 length [[hidden, comment("String byte length")]];
    if (length > MAX_STRING_LENGTH) {
        std::warning(std::format("Unusually large string length: {} bytes", length));
    }
    char data[length] [[comment("UTF-8 string data")]];
} [[sealed, format("format_string"), comment("Length-prefixed UTF-8 string")]];

fn format_string(String s) {
    return s.data;
};

struct Metadata {
    String title [[comment("Book title")]];
    String author [[comment("Book author")]];
    String language [[comment("Book language code")]];
    String coverItemHref [[comment("Path to cover image")]];
    String textReferenceHref [[comment("Path to guided first text reference")]];
};

struct SpineEntry {
    String href [[comment("Resource path")]];
    u32 cumulativeSize [[comment("Cumulative uncompressed spine size through this entry")]];
    s16 tocIndex [[comment("Index into TOC, or inherited/previous TOC index when no direct entry exists")]];
};

struct TocEntry {
    String title [[comment("Chapter/section title")]];
    String href [[comment("Resource path")]];
    String anchor [[comment("Fragment identifier")]];
    u8 level [[comment("Nesting level")]];
    s16 spineIndex [[comment("Index into spine (-1 if none)")]];
};

struct BookBin {
    u8 version;
    if (version != EXPECTED_VERSION) {
        std::error(std::format("Unsupported version: {} (expected {})", version, EXPECTED_VERSION));
    }

    u32 lutOffset [[comment("Offset to lookup tables")]];
    u16 spineCount;
    u16 tocCount;

    Metadata metadata;

    u32 currentOffset = $;
    if (currentOffset != lutOffset) {
        std::warning(std::format("LUT offset mismatch: expected 0x{:X}, got 0x{:X}", lutOffset, currentOffset));
    }

    u32 spineLut[spineCount] [[comment("Spine entry offsets")]];
    u32 tocLut[tocCount] [[comment("TOC entry offsets")]];

    SpineEntry spines[spineCount];
    TocEntry toc[tocCount];
};

BookBin book @ 0x00;

u32 fileSize = std::mem::size();
u32 parsedSize = $;
if (parsedSize != fileSize) {
    std::warning(std::format("Unparsed data detected: {} bytes remaining at offset 0x{:X}", fileSize - parsedSize, parsedSize));
}
```

## Text books (`.txt` / `.md`)

Plain-text and Markdown books are read through the EPUB pipeline and share its
`epub_<hash>` cache directory. On first open `lib/TextBook` converts the source
into XHTML parts, and `book.bin` is built with one spine entry per part:

- `parts/pNNNN.xhtml` — the converted text. A part closes at the first top-level
  block boundary after ~32 KB of source (and before each Markdown H1/H2), so a
  large file never becomes one giant section.
- `text.stamp` — 5 bytes: converter version (`textbook::CONVERTER_VERSION`),
  then the source file size (uint32 LE). A mismatch on open rebuilds `book.bin`,
  `parts/` and `sections/`; `progress.bin` is kept.

Item hrefs other than `pNNNN.xhtml` (images, the companion cover) are
root-relative SD paths.

## `section.bin`

### Version 117

Fonts a book embeds through `@font-face` (PSRAM builds, Text Settings > Publisher Fonts).
The header gains `u8 publisherFonts` (0 Off, 1 Ignore Body Font, 2 All) after
`otherLangLineCompression`, and four `{u32 family, u8 pt}` records after the three
reader-font sizes, before `pageCount`: the embedded fonts the section's lines use, family as
`CssParser::hashFontFamily` of the declared name, zero when unused. They are patched at
commit like the sizes. Each text block appends `u32 embeddedFamily, u8 embeddedPt` after
`fontPt`; zero = the reader font.

## CSS caches

`css_rules.cache` style records end with a `u32` font-family hash (defined bit 27).
`CSS_CACHE_VERSION` is 16 on builds without PSRAM and 116 with it, so a card moved between
boards re-parses. `css_fonts.cache` holds the book's `@font-face` table: `u8 version` (the
same number), `u8 count`, then per face `u32 family, u8 flags (bit 0 bold, bit 1 italic),
u8 hrefLength, href bytes` (container path, unresolved).

### Version 69

`<pre>` content lays out as one block per source line (newlines are hard breaks, leading
indentation kept, left-aligned, no paragraph gap between lines) inside an outline. Adds page
element tag 4, `PageBox`: `i16 xPos, i16 yPos, u16 width, u16 height, u8 thickness`, one per
page a `<pre>` spans.

### Version 65

Version 65 adds one `u8 paragraphIndent` to the header, after `imageBleed` and before
`pageCount`: 0 = Book (the paragraph-spacing level and the book's CSS decide the first-line
indent), 1 = Off, n >= 2 = n - 1 spaces. Off and the space counts replace the book's own
indent except a negative (hanging) one.

### Version 59

Version 59 adds one `u8 imageBleed` to the header, after `wordSpacingPercent` and before
`pageCount`: the px a large image may extend past each side of the viewport (the reader's
screen margin). Large images now fill the page width whatever CSS size the book gives
them, capped by the page height, so cached image sizes and page breaks from version 58
no longer match. Version 58 (word and character spacing in the header) is not documented
here.

### Version 57

Version 57 keeps the version 56 serialized layout unchanged. It was bumped because
Hangul no longer carries an implicit line-break opportunity on either side: Korean
words wrap at spaces (CSS `word-break: keep-all`), and with hyphenation enabled a
Hangul word may still split at a line end wherever the CJK rules allow, without an
inserted hyphen. Justification stretches word spaces only. Cached line breaks and word
positions from version 56 no longer match.

### Version 54

Version 54 appends a link table to each serialized page: an href plus a tap
rectangle for every on-page link span. The reader uses those rectangles for
touch navigation, so a footnote or cross-reference can be followed by tapping
it. Older caches carry no link geometry and are rebuilt.

### Version 53

Version 53 keeps the version 52 serialized layout unchanged. It was bumped
because a superscript/subscript footnote link now keeps its vertical-align
styling, changing those runs' cached word-style flags and page layout.

### Version 52

Version 52 keeps the version 51 serialized layout unchanged. It was bumped
because an inline element with no direction of its own now inherits the
enclosing block's instead of resetting to the document default, so bidi
reordering moves the words on those lines.

### Version 51

Version 51 keeps the version 50 serialized layout unchanged. It was bumped
because `!important` is now stripped from every CSS declaration value rather
than only `display` and `direction`, so declarations such as
`margin: 0 !important` take effect and change where lines and pages fall.

### Version 50

Each file in `sections/*.bin` stores one laid-out spine section. The header is
also the cache-busting key: if any layout-affecting setting differs from the
current reader settings, the section is discarded and rebuilt.

> This document lags the code. `SECTION_FILE_VERSION` in
> `lib/Epub/Epub/Section.cpp` is the source of truth; versions 31-43 are
> described only by the changelog comment above that constant.

Versions 48, 49 and 50 make no structural change; each exists only to force
stale caches to rebuild after a layout-affecting change. v48 made a visible
hyphen or dash inside a word a break opportunity and turned Focus Reading
emphasis into a byte annotation on a whole token. v49 stopped ruby groups
breaking across a line or a soft flush. v50 lays simple HTML table rows out as
positioned columns instead of flattened paragraphs with synthetic row and cell
labels. All three move where lines and pages break, so cached line and word
positions from the previous version no longer match.

Version 47 widens the fixed-size footnote href field from 96 to 256 bytes, so
each serialized footnote record grows from 128 to 288 bytes. `Page::serialize`
writes the href raw at `sizeof(FootnoteEntry::href)`, so a v46 file read back at
the new width desyncs every subsequent read — older section caches must be
discarded and rebuilt.

Versions 45 and 46 make no structural change; both exist only to force stale
caches to rebuild after layout-affecting changes elsewhere (the reworked CSS
cache-load gate, and the SD advance-table fast path in
`GfxRenderer::getTextWidth`). See the changelog comment above
`SECTION_FILE_VERSION`.

Version 44 adds a fifth header offset slot and a `uint32_t` entry per page for
the visible-text offset LUT, so a reading position can be expressed as a content
offset rather than a page number. The other section LUTs are unchanged. The
partial-build watermark trailer now follows the visible-text LUT rather than the
list-item LUT.

Version 30 is binary-identical to version 29. The version was bumped because
Arabic contextual shaping changed text measurement (`getTextAdvanceX` now
measures the shaped visual text), so word positions cached by v29 no longer
match what `drawText` renders.

Version 28 introduced serialized word style bits for underline, strikethrough,
superscript, and subscript. The format also includes:

- cache-busting fields for paragraph alignment, hyphenation, embedded CSS,
  image rendering mode, and Focus Reading
- page offset LUT
- per-page visible-text offset LUT (zero-based Unicode codepoints in `<body>`)
- anchor-to-page map for fragment and footnote navigation
- paragraph and list-item LUTs retained for navigation and legacy sync fallback
- optional per-word Focus Reading split metadata
- per-page footnote entries
- serialized word style bits for underline, strikethrough, superscript, and
  subscript
- flat TextBlock word storage (v29): per-word arrays plus one shared
  NUL-terminated text blob, replacing v28's length-prefixed word strings. The
  on-disk order mirrors the in-RAM arena so the firmware reads a whole block
  payload with a single allocation and a single SD read

ImHex pattern:

```c++
import std.mem;
import std.string;
import std.core;

#define EXPECTED_VERSION 50
#define MAX_STRING_LENGTH 65535
#define FOOTNOTE_NUMBER_LEN 32
#define FOOTNOTE_HREF_LEN 256

struct String {
    u32 length [[hidden, comment("String byte length")]];
    if (length > MAX_STRING_LENGTH) {
        std::warning(std::format("Unusually large string length: {} bytes", length));
    }
    char data[length] [[comment("UTF-8 string data")]];
} [[sealed, format("format_string"), comment("Length-prefixed UTF-8 string")]];

fn format_string(String s) {
    return s.data;
};

enum PageElementTag : u8 {
    TAG_PageLine = 1,
    TAG_PageImage = 2,
    TAG_PageHorizontalRule = 3
};

enum WordStyle : u8 {
    REGULAR = 0,
    BOLD = 1,
    ITALIC = 2,
    BOLD_ITALIC = 3,
    UNDERLINE = 4,
    STRIKETHROUGH = 8,
    SUP = 16,
    SUB = 32
};

enum TextAlign : u8 {
    JUSTIFIED = 0,
    LEFT_ALIGN = 1,
    CENTER_ALIGN = 2,
    RIGHT_ALIGN = 3,
    NONE = 4
};

struct BlockStyle {
    TextAlign alignment;
    bool textAlignDefined;
    s16 marginTop;
    s16 marginBottom;
    s16 marginLeft;
    s16 marginRight;
    s16 paddingTop;
    s16 paddingBottom;
    s16 paddingLeft;
    s16 paddingRight;
    s16 textIndent;
    bool textIndentDefined;
    bool isRtl;
    bool directionDefined;
};

struct TextBlock {
    u16 wordCount;
    u8 hasFocus;
    u16 textBytes [[comment("Total size of text[], including one NUL per word")]];

    if (wordCount > 0) {
        u16 textOff[wordCount] [[comment("Byte offset of word i's text within text[]")]];
        s16 wordXPos[wordCount];
        if (hasFocus != 0) {
            u16 wordFocusSuffixX[wordCount] [[comment("Suffix x offset from word start")]];
        }
        WordStyle wordStyle[wordCount];
        if (hasFocus != 0) {
            u8 wordFocusBoundary[wordCount] [[comment("UTF-8 byte boundary between bold prefix and suffix")]];
        }
        char text[textBytes] [[comment("All words back to back, each NUL-terminated")]];
    }

    BlockStyle blockStyle;
};

struct ImageBlock {
    String imagePath;
    s16 width;
    s16 height;
};

struct PageLine {
    s16 xPos;
    s16 yPos;
    TextBlock block;
};

struct PageImage {
    s16 xPos;
    s16 yPos;
    ImageBlock image;
};

struct PageHorizontalRule {
    s16 xPos;
    s16 yPos;
    u16 width;
    u8 thickness;
};

struct PageElement {
    PageElementTag pageElementType;
    if (pageElementType == TAG_PageLine) {
        PageLine pageLine [[inline]];
    } else if (pageElementType == TAG_PageImage) {
        PageImage pageImage [[inline]];
    } else if (pageElementType == TAG_PageHorizontalRule) {
        PageHorizontalRule horizontalRule [[inline]];
    } else {
        std::error(std::format("Unknown page element type: {}", pageElementType));
    }
};

struct FootnoteEntry {
    char number[FOOTNOTE_NUMBER_LEN];
    char href[FOOTNOTE_HREF_LEN];
};

struct Page {
    u16 elementCount;
    PageElement elements[elementCount] [[inline]];

    u16 footnoteCount;
    FootnoteEntry footnotes[footnoteCount];
};

struct AnchorEntry {
    String anchor;
    u16 page;
};

struct AnchorMap {
    u16 count;
    AnchorEntry entries[count];
};

struct ParagraphLut {
    u16 count;
    u16 paragraphIndex[count];
};

struct SectionBin {
    u8 version;
    if (version != EXPECTED_VERSION) {
        std::error(std::format("Unsupported version: {} (expected {})", version, EXPECTED_VERSION));
    }

    s32 fontId;
    float lineCompression;
    u8 paragraphSpacing;           // level: 0 indent, 1 none, n>=2 = (n-1) quarter-lines after a paragraph
    u8 paragraphAlignment;
    u16 viewportWidth;
    u16 viewportHeight;
    bool hyphenationEnabled;
    bool embeddedStyle;
    u8 imageRendering;
    bool focusReadingEnabled;

    u16 pageCount;
    u32 pageLutOffset;
    u32 anchorMapOffset;
    u32 paragraphLutOffset;
    u32 listItemLutOffset;
    u32 visibleTextLutOffset;

    Page pages[pageCount];

    u32 currentOffset = $;
    if (currentOffset != pageLutOffset) {
        std::warning(std::format("Page LUT offset mismatch: expected 0x{:X}, got 0x{:X}", pageLutOffset, currentOffset));
    }

    u32 pageLut[pageCount] [[comment("Page data offsets")]];

    if (anchorMapOffset != 0) {
        AnchorMap anchorMap @ anchorMapOffset;
    }

    if (paragraphLutOffset != 0) {
        ParagraphLut paragraphLut @ paragraphLutOffset;
    }

    if (listItemLutOffset != 0 && paragraphLutOffset != 0) {
        u16 listItemIndex[paragraphLut.count] @ listItemLutOffset;
    }

    if (visibleTextLutOffset != 0) {
        u32 visibleTextOffset[pageCount] @ visibleTextLutOffset;
    }
};

SectionBin section @ 0x00;

u32 fileSize = std::mem::size();
u32 parsedSize = $;
if (parsedSize != fileSize) {
    std::warning(std::format("Unparsed data detected: {} bytes remaining at offset 0x{:X}", fileSize - parsedSize, parsedSize));
}
```
