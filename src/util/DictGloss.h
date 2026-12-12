#pragma once

#include <Deinflector.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "DictLayout.h"
#include "Dictionary.h"

// A bounded "peek" at a dictionary entry: enough of it to fill a small on-page gloss box, and
// never more. The reader's word-select overlay repeats this on every cursor move, so it cannot
// use the full definition path — DictionaryLookupController spawns a task, may draw a popup,
// then walks stems -> alt-form prompt -> suggestions, and its caller enrolls a flashcard
// (DictionaryWordSelectActivity.cpp:497-531). Per keypress that is an SD write per keypress.
// Nothing here writes, allocates a task, or falls back past the exact word.
//
// Deliberately split in two. readEntry() does the SD work and hands back raw bytes; fit()
// measures and wraps them. The caller MUST prewarm the font from those raw bytes BETWEEN the
// two calls: a codepoint that reaches SdCardFont's per-glyph fallback costs ~50 ms, and one
// CJK gloss is 30-60 glyphs, so measuring before prewarming turns a ~0.5 s frame into ~3 s.
// A single peek+fit call would hide that ordering constraint and it would rot.
//
// No Arduino APIs in this file: src/util is compiled by the host test suite, so millis() would
// break test/dict-gloss. Timing instrumentation lives in the calling activity for that reason.
namespace DictGloss {

// Bytes of one entry the peek ever reads. This cap is what bounds the per-move cost
// independent of entry length — a StarDict entry can be tens of KB while three rows need a few
// hundred bytes. 512 covers more than three rows in either script (~170 CJK characters, ~90
// ASCII words), so the wrap always has enough to fill the box.
constexpr size_t kPeekBytes = 512;

struct GlossResult {
  // Rows the box fills by default; a taller box (CJK cell) may ask for up to kMaxRows.
  static constexpr int kDefaultRows = 3;
  static constexpr int kMaxRows = 5;
  // Widest row this can be asked to hold: the X3's 792 px landscape width less margins, at the
  // smallest reader font (~16 px per CJK character, ~7 px per ASCII one) is ~46 CJK characters
  // (138 bytes) or ~105 ASCII ones. 160 clears both with margin. Rows are fixed char arrays
  // rather than std::string because this struct is refilled on every cursor move, on the
  // heap that WordSelectNavigator.h:28-63 documents as the tightest in the firmware.
  static constexpr size_t kRowBytes = 160;

  char rows[kMaxRows][kRowBytes] = {};
  // The one bold run on each row, as a byte offset and length into rows[i] — the bracketed
  // reading (see findReading), which sits after the headword rather than at the start, so an
  // offset is needed as well as a length. Two bytes per row rather than a per-segment style list,
  // which would cost a vector per row on the tightest heap in the firmware for a case that cannot
  // arise: a plain-text entry carries exactly one styled run. boldLen == 0 means the whole row is
  // regular. Both fit a uint8_t because kRowBytes does.
  uint8_t boldStart[kMaxRows] = {};
  uint8_t boldLen[kMaxRows] = {};
  int rowCount = 0;
  // Rows fit() may fill, at most kMaxRows; set by fit() from FitOptions::maxRows.
  int rowLimit = kMaxRows;
  // The entry had more rows, or a wider row, than fitted. The last row carries an ellipsis.
  bool truncated = false;
  // A row was produced. False for a miss, so the caller can say so rather than drawing blank.
  bool found = false;

  // Cheaper than assigning a default-constructed temporary: this struct is ~820 bytes, well
  // past the 256-byte budget CLAUDE.md sets for locals.
  void reset() {
    for (int i = 0; i < kMaxRows; i++) {
      rows[i][0] = '\0';
      boldStart[i] = 0;
      boldLen[i] = 0;
    }
    rowCount = 0;
    truncated = false;
    found = false;
  }
};

// Byte range of the entry's pronunciation, brackets included, or found=false when it has none.
struct ReadingSpan {
  size_t start = 0;
  size_t len = 0;
  bool found = false;
};

// The reading in a plain-text ('m') Chinese entry is the first bracketed run on its FIRST line —
// "拼音 [pin1 yin1] /pinyin/" — so that is what this looks for, brackets included, because the
// brackets are what make the run legible as a reading once it is bold.
//
// Deliberately narrow. An earlier version took "everything before the first Han character",
// which is structural and notation-independent but wrong on the real card: it swallowed the
// headword and any Latin definition text ahead of the first Han character. The bracket is the
// actual marker.
//
// A run is rejected — leaving the row unbolded — when the '[' is further in than
// kMaxReadingOffset, when no ']' follows within kMaxReadingBytes, when the brackets are empty, or
// when a second '[' arrives first. Every failure mode is "no bold", never "the wrong text
// bolded". Scanning by byte is safe: '[' and ']' are ASCII, and no UTF-8 continuation byte can
// equal them.
//
// The first-line limit only bites on the RAW entry: fit() collapses newlines to spaces before it
// wraps, so it makes the check twice (see the note there).
ReadingSpan findReading(const char* s);

// A JMdict furigana run 【...】 right after the reading (spaces between allowed), brackets
// included, on the same line. Bolded with the reading so the two read as one header. Same
// "no bold, never the wrong bold" rules: a newline or a missing closer within kMaxReadingBytes
// rejects it.
ReadingSpan findFurigana(const char* s, const ReadingSpan& reading);

// True when an all-kana `token` matched an entry that opens on a 【kanji】 label — the dictionary
// script's mark for a kanji word read in kana (はいた -> 【排他】), put after every kana-written
// word (particles, [kana]-tagged). Written in kana on a page such a token is more likely a
// conjugated form (履いた), so callers try its dictionary forms before settling for the label.
bool kanaTokenHitKanjiWord(const char* token, const char* entry);

// A token that is one small kana (っ ッ ゃ ャ ぁ ァ ...) or the long-vowel mark ー on its own: a
// segmentation leftover (ブル|ッ), never a word. Each such miss cost 116-139 ms of index scans
// and fallback hops on device, so the gloss box does not look it up.
bool isLoneSmallKana(const char* token);

// True when a token containing kanji hit an entry whose first sense is only an interjection:
// 来た is JMdict's "all right!", but in running text it is almost always 来る's past. Kana
// interjections (はい, ええ) are left alone -- they really are interjections.
bool kanjiWordHitIsInterjection(const char* token, const char* entry, size_t len);

// Whether a JMdict entry carries the conjugation tag a Deinflector candidate of `cond` needs:
// V1 "1-dan", V5 "5-dan", ADJ_I "adjective", VS "suru", VK "kuru" (raw or gloss-compacted text).
// Other conditions name no class and always fit. Guards the kanji-label path above, where a
// guessed form is otherwise accepted on any hit (はく -> はい "yes", はいた -> 入る).
bool entryFitsCondition(const char* entry, size_t len, WordCondition cond);

// A conjugated Japanese word ends in hiragana; a word without that tail has no other form.
bool endsInHiragana(const std::string& word);

// The Deinflector's dictionary forms of `word`, best first, the word itself left out, at most
// `maxForms`. A する verb's noun follows its form (キスして -> キスする -> キス) with mustFit set:
// JMdict lists the noun tagged +する, so its entry must pass entryFitsCondition(VS).
void deinflectedForms(const std::string& word, std::vector<std::string>& forms, std::vector<WordCondition>& classes,
                      std::vector<uint8_t>& mustFit, size_t maxForms = 6);

// Probe `token` and read up to bufSize-1 bytes of its entry into buf, NUL-terminated.
// Returns the byte count; 0 when the word is absent or the read failed. No stemming, no alt
// forms, no fuzzy suggestions — a miss is a miss, because every fallback is another SD probe
// on a path that runs per keypress.
//
// The returned buffer is what the caller hands to ensureSdCardFontReady/prewarmCache before
// calling fit() (see the ordering note above), which is why it is NUL-terminated.
//
// A read cut short by bufSize is trimmed back to a whole UTF-8 codepoint, so a split sequence
// can never reach the renderer — a bad codepoint draws as U+FFFD, which these fonts render as
// a bare '?'.
//
// dictFile must be an already-open handle on ctx's ".dict". Opening it once per session is the
// point: a per-move open is the SD round trip this whole path exists to avoid.
//
// Note on raw content: a StarDict entry whose .ifo omits sametypesequence carries a one-byte
// field-type prefix. That byte is NOT stripped here, matching
// DictionaryDefinitionActivity::wrapPlain (which also reads raw from the offset), so the gloss
// and the full definition screen always show the same thing.
size_t readEntry(Dictionary::LookupCtx& ctx, HalFile& dictFile, const char* token, char* buf, size_t bufSize);

// readEntry's read half, for a caller that already holds the entry's .dict location. The text
// comes back through stripMarkup and compactEntry.
size_t readEntryAt(HalFile& dictFile, uint32_t offset, uint32_t size, char* buf, size_t bufSize);

// Removes the markup some "plain text" dictionaries carry (st-xhzd: `1`word`2`reading<br>...), in
// place: an HTML tag (< then a letter or /, closed within 64 bytes) and a `<digits>` marker
// become a space, &nbsp; &lt; &gt; &amp; &quot; their character; a tag the peek cut off at the
// end is dropped. A bare '<' ("a < b") stays. Returns the new length; buf stays NUL-terminated.
size_t stripMarkup(char* buf, size_t len);

// Trims a JMdict-style 'm' entry for the gloss box, in place, keeping a header first line:
// drops "JMdict | Tatoeba" footers, example sentence pairs, Antonym and "= " cross-reference lines;
// " → Note: " becomes "※ "; a tag line "[noun] [suru]" becomes "n. +する". Returns the new
// length; buf stays NUL-terminated. Applied by readEntryAt, so the reading search, font prewarm
// and fit() all see the compacted text.
size_t compactEntry(char* buf, size_t len);

// Puts `note` ("(negative · past)", "Grammar") at the start of the entry's body: the first
// non-empty line after the header line, followed by a space; on its own line when the entry is
// one line. buf holds len bytes in a cap-byte buffer; text pushed past the end is cut at a
// character boundary. Returns the new length; buf stays NUL-terminated.
size_t insertNote(char* buf, size_t len, size_t cap, const char* note);

// How the entry's fields are distributed across the rows. Both flags exist for the enlarged-
// character layout, where the headword field is drawn as its own column and the reading can be
// drawn above the character. A default-constructed FitOptions reproduces the flowed layout
// exactly, which is what a Latin token or a too-narrow box still gets.
//
// Both are ignored when findReading() finds nothing: with no reading there is no field boundary to
// split on, so the whole entry flows as before.
struct FitOptions {
  // Drop everything before the reading — the script variant, which the caller draws as a column.
  bool dropLeadingField = false;
  // Leave the reading out of the rows: the caller draws it above the enlarged character. The
  // definition body starts on row 0, and `found` holds even when the reading was all there was.
  bool omitReading = false;
  // Rows to fill, 1..kMaxRows: the headword band leaves the definition two, a tall cell box more.
  int maxRows = GlossResult::kDefaultRows;
};

// Wrap NUL-terminated buf into at most kMaxRows rows of metrics.maxWidth pixels.
//
// buf is MODIFIED IN PLACE — control bytes become spaces and whitespace runs are collapsed —
// so no copy of the entry is ever made. Pass the buffer readEntry filled and treat it as
// consumed afterwards.
//
// Wrapping goes through DictLayout::Wrapper rather than a local loop because its breakToken
// (DictLayout.cpp:65-91) breaks per codepoint when a token overflows, which is the only reason
// a CJK run — one token with no spaces in it — wraps at all instead of running off the row.
void fit(char* buf, const DictLayout::WrapMetrics& metrics, const DictLayout::Measurer& measure, GlossResult& out,
         FitOptions opts = {});

// The reading drawn above enlarged characters, in place: each syllable lowercased (CEDICT writes
// proper nouns "Zhōng1") and given its tone digit when the dictionary wrote marks only (xhzd "kǒu"
// -> "kǒu3", no mark -> 5). Separators (·  ,) and numerals pass through. False, and buf unchanged,
// when the result would not fit cap bytes.
bool normalizeCellPinyin(char* buf, size_t cap);

// Headword band: a word split into the characters drawn across the top of the gloss box, each
// kanji paired with its syllable of the entry's reading. Pure (no font, no SD), so both book
// languages are host-tested; the caller measures widths and drops columns that do not fit.
struct BandPlan {
  static constexpr int kMaxChars = 8;
  uint32_t cps[kMaxChars] = {};
  // The character's syllable as a byte range of `reading`; sylLen 0 = none (kana, or not paired).
  uint8_t sylStart[kMaxChars] = {};
  uint8_t sylLen[kMaxChars] = {};
  int count = 0;        // characters kept, at most kMaxChars
  int kanjiTotal = 0;   // characters that take a syllable, across the WHOLE word
  int syllables = 0;    // space-separated syllables in `reading`
  bool more = false;    // the word had more than kMaxChars characters
  bool paired = false;  // syllables == kanjiTotal, so each kanji has its own
};
// `reading` is the text between the brackets (NUL-terminated, may be empty or null). In a Japanese
// book kana take no syllable. Returns false for an empty token.
bool planBand(const char* token, bool japanese, const char* reading, BandPlan& out);

}  // namespace DictGloss
