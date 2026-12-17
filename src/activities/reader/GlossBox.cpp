#include "GlossBox.h"

#include <Deinflector.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"
#include "fontIds.h"
#include "util/BookKatakanaWords.h"
#include "util/DictTabs.h"
#include "util/DictionaryActivityUtils.h"
#include "util/DictionaryLookupController.h"
#include "util/DictionaryRegistry.h"
#include "util/HangTrace.h"

using namespace GlossLayout;  // NOLINT: the box chrome constants

namespace {

// Height of the band above its rows: a pinyin line (ascent plus a descender allowance), the
// enlarged ink, and the rule with a gap either side.
// The pinyin line above enlarged characters: its ascent, a descender (q, g, j, y reach ~30% of the
// ascent below the baseline; no font exposes the metric) and a gap to the ink.
int readingLineHeight(const int ascender) { return ascender + (ascender * 3 + 9) / 10 + kBandInkGap; }

int bandStripHeight(const int ascender, const int inkPx) {
  return readingLineHeight(ascender) + inkPx + kBandRuleGap + 1 + kBandRuleGap;
}

// The next smaller enlarged size after inkPx, or 0 when none is left: kGlossCellInkStep at a time
// for a TTF face, the next whole multiple of hanInk (down to 2x) for a replicated one.
int nextCellInk(const int inkPx, const int hanInk, const bool ttf) {
  if (ttf) return inkPx - kGlossCellInkStep >= kGlossMinCellInk ? inkPx - kGlossCellInkStep : 0;
  const int scale = inkPx / hanInk - 1;
  return scale >= 2 ? scale * hanInk : 0;
}

// The text as a single CJK codepoint, or 0 when it is anything else — a Latin word, a multi-
// character token, punctuation.
uint32_t singleCjkCodepoint(const char* text) {
  if (text == nullptr || *text == '\0') return 0;
  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  const uint32_t cp = utf8NextCodepoint(&cursor);
  if (*cursor != '\0') return 0;  // more than one codepoint
  if (!utf8IsCjkBreakable(cp) || utf8IsCjkPunctuation(cp)) return 0;
  return cp;
}

bool isKanaCodepoint(const uint32_t cp) { return cp >= 0x3041 && cp <= 0x30FF; }

// The token as one or two CJK characters (a 2-character word fits a cell too), writing them to
// out[]; returns how many, or 0 for anything else. With kanjiOnly (a Japanese book) kana are
// skipped and the first two kanji are taken from a longer word (気持ち -> 気持); *kanjiTotal then
// counts every kanji, so the caller can tell the cell shows only part of the word.
int cellCjkCodepoints(const char* text, uint32_t out[2], const bool kanjiOnly, int* kanjiTotal) {
  if (kanjiTotal != nullptr) *kanjiTotal = 0;
  if (text == nullptr || *text == '\0') return 0;
  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  int n = 0;
  int total = 0;
  while (*cursor != '\0') {
    const uint32_t cp = utf8NextCodepoint(&cursor);
    if (kanjiOnly && isKanaCodepoint(cp)) continue;
    // A name's joiner (弗农·德思礼, 敏西－波平顿) is neither enlarged nor counted.
    if (n > 0 && BookKatakanaWords::nameJoinerOf(cp) != 0) continue;
    constexpr uint32_t kIterationMark = 0x3005;  // 々 (人々): a kanji, though it sits in the punctuation block
    if (!(kanjiOnly && cp == kIterationMark) && (!utf8IsCjkBreakable(cp) || utf8IsCjkPunctuation(cp))) return 0;
    total++;
    if (n < 2) {
      out[n++] = cp;
    } else if (!kanjiOnly) {
      return 0;
    }
  }
  if (kanjiTotal != nullptr) *kanjiTotal = total;
  return n;
}

// Single-style prewarm/advance-table bitmask: bit 0 = REGULAR, 1 = BOLD, 2 = ITALIC, 3 = BOLD_ITALIC.
constexpr uint8_t styleToBitMask(EpdFontFamily::Style style) {
  return static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
}

// Cached answer to open()'s "is this dictionary plain-text?" probe.
//
// The probe reads the dictionary's .ifo off the SD card, and device instrumentation measured it
// at 331ms — a third of the 1226ms it costs to open word-select. It ran on EVERY entry because
// the activity, and therefore any member cache, is destroyed when the screen closes; the comment
// at the call site said "once per session", but a session is one entry. For a markup dictionary
// (the common case, where the answer is "no") that is 331ms spent re-learning the same fact
// every time the user picks a word.
//
// File scope so it outlives the activity, keyed by path so switching dictionaries re-probes.
// A fixed buffer rather than std::string: it holds at most one path and this is the heap-poorest
// screen in the app. Paths are built into char[128] elsewhere (buildDictPath), so the width
// matches; a path that does not fit is simply never cached rather than risking a prefix collision.
char g_plainProbePath[128] = "";
bool g_plainProbeIsPlain = false;

// Returns true when `path` has a cached answer, writing it to `out`.
bool plainDictProbeCached(const char* path, bool& out) {
  if (g_plainProbePath[0] == '\0' || strcmp(g_plainProbePath, path) != 0) return false;
  out = g_plainProbeIsPlain;
  return true;
}

void rememberPlainDictProbe(const char* path, bool isPlain) {
  if (strlen(path) >= sizeof(g_plainProbePath)) return;  // would truncate: skip rather than alias
  snprintf(g_plainProbePath, sizeof(g_plainProbePath), "%s", path);
  g_plainProbeIsPlain = isPlain;
}

}  // namespace

std::unique_ptr<GlossBox> GlossBox::open(GfxRenderer& renderer, const std::string& dictPath) {
  const int regIdx = dictionaryRegistry.indexOf(dictPath);
  bool plainDict = regIdx >= 0 && dictionaryRegistry.getEntries()[regIdx].nameIsSt;
  if (!plainDict && !plainDictProbeCached(dictPath.c_str(), plainDict)) {
    // 608 bytes, so heap rather than the 256-byte stack budget (Dictionary.h:130-138). Once per
    // session, never per cursor move.
    auto info = makeUniqueNoThrow<DictInfo>();
    if (!info) {
      LOG_ERR("DGL", "OOM: DictInfo");
      return nullptr;
    }
    if (!Dictionary::readInfoInto(dictPath.c_str(), *info)) return nullptr;  // unreadable: do not cache
    plainDict = info->sametypesequence[0] == 'm';
    rememberPlainDictProbe(dictPath.c_str(), plainDict);
  }
  if (!plainDict) {
    LOG_DBG("DGL", "off: not a plain-text dictionary");
    return nullptr;
  }

  // Heap floor. First estimates, same standing as the other gates on this screen
  // (DictionaryDefinitionActivity.cpp:388): GlossBox is ~1.2 KB and the peek allocates only
  // the transient strings DictLayout's wrapper makes. Tune from the logged values.
  constexpr size_t kMinFreeForGloss = 8 * 1024;
  constexpr size_t kMinBlockForGloss = 4 * 1024;
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (freeHeap < kMinFreeForGloss || largestBlock < kMinBlockForGloss) {
    LOG_ERR("DGL", "off: free=%u largest=%u (need %u/%u)", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(largestBlock), static_cast<unsigned>(kMinFreeForGloss),
            static_cast<unsigned>(kMinBlockForGloss));
    return nullptr;
  }

  auto state = makeUniqueNoThrow<GlossBox>(renderer);
  if (!state) {
    LOG_ERR("DGL", "OOM: GlossBox (%u bytes)", static_cast<unsigned>(sizeof(GlossBox)));
    return nullptr;
  }

  // One ctx for the whole session: .idx and the page index stay open, so a cursor move costs
  // one seek+scan instead of the four SD opens a fresh locate() pays (Dictionary.h:140-155).
  if (!Dictionary::openLookupCtxAt(state->ctx, dictPath.c_str())) {
    LOG_DBG("DGL", "off: dictionary unreadable");
    return nullptr;
  }
  // Without a page index, locate() degrades to a full .idx scan. On this synchronous
  // per-keypress path that is a watchdog risk, not just slow, so decline instead.
  if (!state->ctx.hasPageIndex) {
    LOG_DBG("DGL", "off: no page index (.idx.oft/.cspt) — run Prepare on this dictionary");
    return nullptr;
  }
  char dictFilePath[160];
  snprintf(dictFilePath, sizeof(dictFilePath), "%s.dict", state->ctx.base);
  if (!Storage.openFileForRead("DGL", dictFilePath, state->dict)) {
    LOG_DBG("DGL", "off: %s will not open", dictFilePath);
    return nullptr;
  }

  state->bookDictHash = DictUtils::dictHashOfPath(dictPath);
  return state;
}

int GlossBox::measureWidth(void* ctx, const char* text, EpdFontFamily::Style style, bool) {
  auto* self = static_cast<GlossBox*>(ctx);
  return self->renderer.getTextAdvanceX(self->fontId, text, style, self->tracking);
}

void GlossBox::resolveFont() {
  // "Same as book" follows the reader's FAMILY at the dictionary's own SIZE, and getDefinitionFontId
  // can only resolve to that size once the family is resident at it — the resolver allocates
  // nothing itself (CrossPointSettings.cpp:495-499). Same call the definition viewer makes
  // (DictionaryDefinitionActivity.cpp:257); it declines itself when the size is already resident,
  // when the family ships no such size, or when the heap is too tight, and we then render at the
  // reader's size exactly as the definition screen does.
  if (SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER) {
    sdFontSystem.ensureFontSize(SETTINGS.getReaderSdFontFamilyName(), SETTINGS.getDefinitionPointSize(), renderer);
  }

  // Re-resolved on every peek rather than cached once, because the id can go stale underneath
  // us: DictionaryDefinitionActivity::onExit releases the extra size (its :321), on the
  // documented assumption that word-select renders through getReaderFontId() only — which stopped
  // being true when the box moved to the definition font. So after Confirm → definition → Back,
  // this is what re-establishes the size and picks up whatever id is actually live now.
  const int fontId = SETTINGS.getDefinitionFontId();
  // Same row pitch as the definition page (DictionaryDefinitionActivity::getLineHeight).
  const int lineHeight = renderer.getLineHeight(fontId, SETTINGS.getDefinitionLineCompression());
  const int8_t tracking = SETTINGS.getDefinitionCharacterSpacing();
  if (fontId == this->fontId && lineHeight == this->lineHeight && tracking == this->tracking) return;

  this->fontId = fontId;
  this->tracking = tracking;
  this->lineHeight = lineHeight;
  this->hanInkHeight = 0;  // re-measured for the new font by measureHanInk
  this->bandHeight = 0;
  this->cellHeight = 0;
  this->rowsHeight = DictGloss::GlossResult::kDefaultRows * this->lineHeight;
  this->baseHeight = this->rowsHeight + 2 * (kGlossPad + kGlossFrame);
  this->height = this->baseHeight;
  // Height budget for an enlarged cell: the rows it spans, over the font's own ascender, which is
  // what a Han glyph fills. Width is settled per token in planCells.
  this->ascender = renderer.getFontAscenderSize(fontId);
  // A dictionary size well above the reader's can make the box too tall for the page to be worth
  // reading around; when it is, the box is simply not drawn (see drawGloss). The worst case is
  // the box plus its clearance plus the selected row and one more row of context still visible —
  // which is what minTextRoom holds. Per-selection placement is stricter still (placeGloss).
  this->fits = this->bottomLimit - this->topY >= this->baseHeight + kGlossClearance + this->minTextRoom;
  // Metrics changed, so the rows wrapped at the old ones are wrong. Forcing a re-peek is cheaper
  // to reason about than re-wrapping from a buffer fit() has already compacted in place.
  this->forFlatIdx = -1;
  LOG_DBG("DGL", "font=%d lh=%d h=%d fits=%d", fontId, this->lineHeight, this->height, this->fits ? 1 : 0);
}

void GlossBox::planCells(const char* token, const char* entry) {
  const int innerW = this->width - 2 * (kGlossFrame + kGlossPad);

  // Flowed layout is the default and the fallback for every decline below: the whole box is text,
  // exactly as it was before the columns existed.
  this->tokenCp = 0;
  this->tokenCp2 = 0;
  this->variantCp = 0;
  this->dropField = false;
  this->cellInk = 0;
  this->cellCount = 0;
  this->cellW = 0;
  this->textX = this->x + kGlossFrame + kGlossPad;
  this->wrapWidth = innerW;
  this->readingInCell = false;
  this->readingPartial = false;
  this->cellReading[0] = '\0';
  this->tokenCellW = 0;
  this->height = this->baseHeight;
  this->bandCount = 0;
  this->bandMore = false;
  this->bandWholeReading = false;
  // A grammar pattern (前に) is read as a phrase, not as characters to enlarge.
  if (this->grammarStop) return;

  uint32_t tokenCps[2] = {};
  int kanjiTotal = 0;
  // Both CJK books enlarge at most the word's first two characters (kana skipped): a longer word
  // keeps its cell instead of losing it, and Chinese text has no kana for the skip to touch.
  const uint8_t bookLang = Dictionary::bookLang();
  const bool cjkBook =
      bookLang == static_cast<uint8_t>(DictLang::Japanese) || bookLang == static_cast<uint8_t>(DictLang::Chinese);
  const int tokenLen = cellCjkCodepoints(token, tokenCps, cjkBook, &kanjiTotal);
  if (tokenLen == 0) return;
  const uint32_t cp = tokenCps[0];
  if (this->ascender <= 0 || !measureHanInk()) return;
  const int hanInk = this->hanInkHeight;

  // Only the characters the cell draws, which may be fewer than the token (kana dropped). Measured
  // off the advance table, which the prewarm has already made resident for this token — no glyph
  // load, so this costs nothing on the per-keypress path.
  char cellText[9];
  int cellBytes = utf8EncodeCodepoint(cp, cellText);
  if (tokenLen > 1) cellBytes += utf8EncodeCodepoint(tokenCps[1], cellText + cellBytes);
  cellText[cellBytes] = '\0';
  const int advance = renderer.getTextAdvanceX(this->fontId, cellText, EpdFontFamily::REGULAR);
  if (advance <= 0) return;

  // The entry's own headword field — the bytes before the reading — is the script variant. Worth a
  // column only when it is a single character that differs from the one on the page; when
  // traditional and simplified coincide, which is most characters, a second cell would just show
  // the same glyph twice. Anything longer stays in the flowed text (DictGloss::FitOptions).
  // A 2-character word gets no variant cell (four large glyphs would starve the text); its field
  // only leaves the text when it repeats the word.
  uint32_t fieldCp = 0;
  bool fieldIsToken = false;
  if (entry != nullptr) {
    const DictGloss::ReadingSpan reading = DictGloss::findReading(entry);
    size_t len = reading.found ? reading.start : 0;
    while (len > 0 && static_cast<unsigned char>(entry[len - 1]) <= 0x20) len--;
    char field[16];
    if (len > 0 && len < sizeof(field)) {
      memcpy(field, entry, len);
      field[len] = '\0';
      if (tokenLen == 1) {
        fieldCp = singleCjkCodepoint(field);
        fieldIsToken = fieldCp != 0 && fieldCp == cp;
      } else {
        fieldIsToken = strcmp(field, token) == 0;
      }
    }
  }
  const uint32_t variantCp = fieldCp != cp ? fieldCp : 0;

  // 3+ characters: the whole word across the top, when a box that tall fits beside the selection.
  if (kanjiTotal >= 3 && this->bandPlaceable &&
      planBand(token, entry, bookLang == static_cast<uint8_t>(DictLang::Japanese))) {
    this->dropField = fieldIsToken;
    return;
  }
  // A field that merely repeats the character on the page carries nothing, so it comes out of the
  // text as well as staying out of a cell. A field this could not read as a single character — a
  // multi-character or Latin headword — is left in the text, where it is the only place it would
  // appear at all.

  // A cell showing only part of the word (図書館 -> 図書) takes the reading of what it shows: one
  // syllable per character, in both the pinyin JMdict and CC-CEDICT. The full reading stays in the
  // text too (readingPartial).
  const bool partial = kanjiTotal > tokenLen;
  const int readingW = prepareCellReading(entry, partial ? tokenLen : 0);
  this->readingPartial = partial && readingW > 0;
  // The cell spans the box's whole inside, which may be taller than the rows (cellHeight).
  const int areaHeight = this->baseHeight - 2 * (kGlossPad + kGlossFrame);

  // Widest arrangement that still leaves a definition worth reading, preferring to keep both
  // characters over keeping them large — a variant shown small beats a variant not shown. The
  // reading above the character outranks both: the first pass only takes arrangements with room
  // for it, so a font whose Han ink fills the rows (a GB Kaiti) drops to 2x rather than pushing the
  // pinyin into the text. The token cell widens to the reading if it needs to.
  for (int pass = readingW > 0 ? 1 : 0; pass >= 0; pass--) {
    for (int cells = variantCp != 0 ? 2 : 1; cells >= 1; cells--) {
      for (int px = this->cellInkMax; px > 0; px = nextCellInk(px, hanInk, this->ttfInk)) {
        const int cellW = advance * px / hanInk;
        // Headroom above the ink once the glyph is bottom-aligned in the box: room for the
        // reading's ascent plus a descender allowance, so a j/g/y cannot touch the character.
        const bool readingFitsAbove =
            readingW > 0 && areaHeight - kCellBottomGap - px >= readingLineHeight(this->ascender);
        if (pass == 1 && !readingFitsAbove) continue;
        // Without the reading the glyph's whole em (its ascender, scaled) is centred in the box.
        if (pass == 0 && this->ascender * px / hanInk > areaHeight) continue;
        for (int withReading = pass; withReading == pass; withReading--) {
          const int tokenCellW = withReading ? std::max(cellW, readingW) : cellW;
          const int used = tokenCellW + kGlossCellGap + (cells - 1) * (cellW + kGlossCellGap);
          const int textW = innerW - used;
          if (textW < kGlossMinTextWidth) continue;
          if (textW * kGlossTextWidthDen < innerW * kGlossTextWidthNum) continue;

          this->tokenCp = cp;
          this->tokenCp2 = tokenLen > 1 ? tokenCps[1] : 0;
          this->variantCp = cells > 1 ? variantCp : 0;
          this->dropField = cells > 1 || fieldIsToken;
          this->cellInk = px;
          this->cellCount = cells;
          this->cellW = cellW;
          this->tokenCellW = tokenCellW;
          this->readingInCell = withReading != 0;
          this->textX = this->x + kGlossFrame + kGlossPad + used;
          this->wrapWidth = textW;
          return;
        }
      }
    }
  }
}

bool GlossBox::planBand(const char* token, const char* entry, const bool japanese) {
  constexpr int kMax = GlossBox::kMaxBandChars;
  if (this->ascender <= 0 || !measureHanInk()) return false;
  const int hanInk = this->hanInkHeight;
  const int innerW = this->width - 2 * (kGlossFrame + kGlossPad);

  // Characters and their syllables (host-tested in DictGloss::planBand), then widths here.
  const int readingW = prepareCellReading(entry, 0);
  DictGloss::BandPlan plan;
  if (!DictGloss::planBand(token, japanese, readingW > 0 ? this->cellReading : "", plan)) return false;
  static_assert(DictGloss::BandPlan::kMaxChars == kMax, "band arrays share one size");
  int count = plan.count;
  bool more = plan.more;
  const bool paired = plan.paired;
  const int kanjiTotal = plan.kanjiTotal;
  const int syllables = plan.syllables;
  int advance[kMax] = {};  // each character at the font's own size
  int sylW[kMax] = {};
  for (int i = 0; i < count; i++) {
    this->bandCps[i] = plan.cps[i];
    this->sylStart[i] = plan.sylStart[i];
    this->sylLen[i] = plan.sylLen[i];
    char one[5];
    one[utf8EncodeCodepoint(plan.cps[i], one)] = '\0';
    advance[i] = renderer.getTextAdvanceX(this->fontId, one, EpdFontFamily::REGULAR);
    if (advance[i] <= 0) return false;
    if (plan.sylLen[i] > 0) {
      char* const s = this->cellReading + plan.sylStart[i];
      const char saved = s[plan.sylLen[i]];
      s[plan.sylLen[i]] = '\0';
      sylW[i] = renderer.getTextAdvanceX(this->fontId, s, EpdFontFamily::REGULAR, this->tracking);
      s[plan.sylLen[i]] = saved;
    }
  }
  const auto setWidths = [&](const int px) {
    for (int i = 0; i < count; i++) {
      this->bandColW[i] = static_cast<int16_t>(std::max(advance[i] * px / hanInk, sylW[i]));
    }
  };
  const int ellipsisW = renderer.getTextAdvanceX(this->fontId, kBandEllipsis, EpdFontFamily::REGULAR);
  const auto widthOf = [&](const int n) {
    int w = 0;
    for (int i = 0; i < n; i++) w += this->bandColW[i] + (i > 0 ? kBandColGap : 0);
    return w;
  };
  // The largest size the whole word fits at; at the smallest, columns that do not fit come off
  // the end, leaving room for an ellipsis.
  int px = this->cellInkMax;
  for (int next = px; next > 0; next = nextCellInk(next, hanInk, this->ttfInk)) {
    px = next;
    setWidths(px);
    if (!more && widthOf(count) <= innerW) break;
  }
  setWidths(px);
  while (count > 0 && widthOf(count) + (more ? kBandColGap + ellipsisW : 0) > innerW) {
    count--;
    more = true;
  }
  if (count < 2) return false;
  this->bandInk = px;

  this->bandCount = count;
  this->bandMore = more;
  this->bandWholeReading = !paired && readingW > 0 && readingW <= innerW;
  this->readingInCell = paired || this->bandWholeReading;
  this->readingPartial = false;
  this->height = this->bandHeight;
  SdDebugLog::log("DGL", "band n=%d px=%d more=%d syl=%s kanji=%d/%d w=%d h=%d", count, px, more ? 1 : 0,
                  paired ? "paired" : (this->bandWholeReading ? "whole" : "none"), kanjiTotal, syllables,
                  widthOf(count), this->height);
  return true;
}

bool GlossBox::measureHanInk() {
  if (this->hanInkHeight > 0) return true;
  constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
  // 中, not 漢: a simplified-Chinese font may lack the traditional 漢, and the fallback glyph's ink
  // box then placed the enlarged character outside the box (pinyin drawn, no character).
  renderer.ensureSdCardFontReady(this->fontId, "\xe4\xb8\xad", kRegularOnly);  // 中
  int left = 0;
  int width = 0;
  int top = 0;
  int height = 0;
  if (!renderer.getGlyphMetrics(this->fontId, 0x4E2D, EpdFontFamily::REGULAR, &left, &width, &top, &height) ||
      height <= 0) {
    return false;
  }
  this->hanInkTop = top;
  this->hanInkHeight = height;
  this->ttfInk = renderer.isTtfGlyph(this->fontId, 0x4E2D);
  this->cellInkMax = this->ttfInk ? kGlossCellInk : std::clamp(kGlossCellInk / height, 2, kGlossMaxCellScale) * height;
  this->bandHeight = bandStripHeight(this->ascender, this->cellInkMax) + GlossBox::kBandRows * this->lineHeight +
                     2 * (kGlossPad + kGlossFrame);
  // The cell's ink sits on the box's bottom with the reading above it (see planCells).
  this->cellHeight = std::max(this->rowsHeight, this->cellInkMax + readingLineHeight(this->ascender) + kCellBottomGap) +
                     2 * (kGlossPad + kGlossFrame);
  SdDebugLog::log("DGL", "han ink=%d+%d ttf=%d px=%d cell h=%d band h=%d rows h=%d", top, height, this->ttfInk ? 1 : 0,
                  this->cellInkMax, this->cellHeight, this->bandHeight, this->baseHeight);
  return true;
}

int GlossBox::prepareCellReading(const char* entry, const int maxSyllables) {
  if (entry == nullptr) return 0;
  const DictGloss::ReadingSpan reading = DictGloss::findReading(entry);
  if (!reading.found || reading.len < 3) return 0;
  const size_t len = reading.len - 2;  // between the brackets
  if (len >= sizeof(this->cellReading)) return 0;

  if (!measureHanInk()) return 0;

  memcpy(this->cellReading, entry + reading.start + 1, len);
  this->cellReading[len] = '\0';
  // Only the first maxSyllables space-separated syllables (the characters the cell shows).
  if (maxSyllables > 0) {
    int seen = 0;
    for (size_t i = 0; i < len; i++) {
      if (this->cellReading[i] != ' ') continue;
      if (++seen == maxSyllables) {
        this->cellReading[i] = '\0';
        break;
      }
    }
  }
  // As the pinyin JMdict and st-zh-cedict write it, whatever the dictionary: "zhōng1", not "Zhōng1" or "zhōng".
  DictGloss::normalizeCellPinyin(this->cellReading, sizeof(this->cellReading));
  const int width = renderer.getTextAdvanceX(this->fontId, this->cellReading, EpdFontFamily::REGULAR, this->tracking);
  if (width > 0) return width;
  this->cellReading[0] = '\0';
  return 0;
}

void GlossBox::selectDict(const std::string& token) {
  this->useAlt = false;
  if (token.empty()) return;
  if (this->cardDictCount > 0) {
    uint16_t len = 0;
    const uint32_t h = LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, token.c_str(), token.size(), &len);
    for (int i = 0; i < this->cardDictCount; i++) {
      const GlossCardDict& e = this->cardDicts[i];
      if (e.wordHash != h || e.byteLen != len) continue;
      this->useAlt = openAltDict(e.dictHash);
      return;
    }
  }
  // A word of a bilingual book's other language reads from that language's dictionary.
  if (const char* other = Dictionary::otherDictFor(token.c_str())) {
    const int idx = dictionaryRegistry.indexOf(other);
    if (idx >= 0) {
      this->useAlt = openAltDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
    }
  }
}

bool GlossBox::useGrammarDict() {
  const int idx = DictTabs::grammarDictIndex();
  if (idx < 0) return false;
  this->useAlt = openAltDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
  return this->useAlt;
}

bool GlossBox::openAltDict(const uint32_t dictHash) {
  if (this->alt && this->alt->hash == dictHash) return this->alt->ok;
  if (!this->alt) {
    this->alt = makeUniqueNoThrow<GlossAltDict>();
    if (!this->alt) {
      LOG_ERR("DGL", "OOM: GlossAltDict (%u bytes)", static_cast<unsigned>(sizeof(GlossAltDict)));
      return false;
    }
  }
  GlossAltDict& alt = *this->alt;
  alt.dict.close();  // a member handle being replaced: close before reopening
  alt.hash = dictHash;
  alt.ok = false;
  const int idx = dictionaryRegistry.indexOfHash(dictHash);
  if (idx < 0) return false;  // the card's dictionary is not installed here
  const DictionaryEntry& entry = dictionaryRegistry.getEntries()[idx];
  // The same plain-text gate initGloss applies to the book's dictionary. Not through the
  // one-entry probe cache, which holds the book's answer for the next session.
  if (!entry.nameIsSt) {
    auto info = makeUniqueNoThrow<DictInfo>();
    if (!info || !Dictionary::readInfoInto(entry.basePath.c_str(), *info) || info->sametypesequence[0] != 'm') {
      SdDebugLog::log("DGL", "card dict %s: not plain text", entry.name.c_str());
      return false;
    }
  }
  if (!Dictionary::openLookupCtxAt(alt.ctx, entry.basePath.c_str()) || !alt.ctx.hasPageIndex) return false;
  char dictFilePath[160];
  snprintf(dictFilePath, sizeof(dictFilePath), "%s.dict", alt.ctx.base);
  if (!Storage.openFileForRead("DGL", dictFilePath, alt.dict)) return false;
  alt.ok = true;
  SdDebugLog::log("DGL", "card dict %s: open free=%u", entry.name.c_str(), static_cast<unsigned>(ESP.getFreeHeap()));
  return true;
}

size_t GlossBox::readFallback(const std::string& token) {
  const int start = dictionaryRegistry.indexOfHash(this->bookDictHash);
  if (start < 0) return 0;
  const unsigned long t0 = millis();
  const auto& entries = dictionaryRegistry.getEntries();
  // A conjugated Japanese token (気が滅入ってきた) is also tried in its dictionary forms (気が滅入る),
  // with the checks the definition page's sweep applies. Built once, on the first miss.
  std::vector<std::string> forms;
  std::vector<WordCondition> classes;
  std::vector<uint8_t> mustFit;
  bool formsBuilt = !DictGloss::endsInHiragana(token);
  const auto probe = [&](const uint32_t hash) -> size_t {
    if (hash == this->bookDictHash || !openAltDict(hash)) return 0;
    const size_t got =
        DictGloss::readEntry(this->alt->ctx, this->alt->dict, token.c_str(), this->raw, sizeof(this->raw));
    if (got > 0) return got;
    if (!formsBuilt) {
      DictGloss::deinflectedForms(token, forms, classes, mustFit);
      formsBuilt = true;
    }
    for (size_t i = 0; i < forms.size(); i++) {
      const size_t n =
          DictGloss::readEntry(this->alt->ctx, this->alt->dict, forms[i].c_str(), this->raw, sizeof(this->raw));
      if (n == 0 || (mustFit[i] && !DictGloss::entryFitsCondition(this->raw, n, classes[i])) ||
          DictGloss::kanaTokenHitKanjiWord(forms[i].c_str(), this->raw)) {
        continue;
      }
      return n;
    }
    return 0;
  };
  // The last dictionary that answered first: its files are still open, so it costs one probe. Not
  // a names dictionary: after ハリー it would answer 親子 with name readings ahead of JMdict.
  const int stickyIdx = this->fallbackHash != 0 ? dictionaryRegistry.indexOfHash(this->fallbackHash) : -1;
  const bool stickyIsNames = stickyIdx >= 0 && entries[stickyIdx].name.find("names") != std::string::npos;
  if (this->fallbackHash != 0 && !stickyIsNames) {
    if (const size_t n = probe(this->fallbackHash)) {
      this->useAlt = true;
      return n;
    }
  }
  // Book notes first: they hold the book's own names, which the general dictionaries lack, and a
  // notes dictionary is small, so the probe is cheap. They do not count against the hop limit.
  for (int idx = dictionaryRegistry.nextEntryIndexInGroup(start); idx >= 0 && idx != start;
       idx = dictionaryRegistry.nextEntryIndexInGroup(idx)) {
    if (entries[idx].name.find("booknotes") == std::string::npos) continue;
    const uint32_t hash = DictionaryRegistry::nameHash(entries[idx].name.c_str());
    if (hash == this->fallbackHash && !stickyIsNames) continue;  // tried above
    if (const size_t n = probe(hash)) {
      this->fallbackHash = hash;
      this->useAlt = true;
      SdDebugLog::log("DGL", "fallback %s (notes) %lums", entries[idx].name.c_str(), millis() - t0);
      return n;
    }
  }
  int tried = 0;
  for (int idx = start; tried < kMaxGlossFallbacks;) {
    idx = dictionaryRegistry.nextEntryIndexInGroup(idx);
    if (idx < 0 || idx == start) break;
    const uint32_t hash = DictionaryRegistry::nameHash(entries[idx].name.c_str());
    if ((hash == this->fallbackHash && !stickyIsNames) || entries[idx].name.find("booknotes") != std::string::npos) {
      continue;
    }
    tried++;
    if (const size_t n = probe(hash)) {
      this->fallbackHash = hash;
      this->useAlt = true;
      SdDebugLog::log("DGL", "fallback %s hop=%d %lums", entries[idx].name.c_str(), tried, millis() - t0);
      return n;
    }
  }
  SdDebugLog::log("DGL", "fallback miss tried=%d %lums", tried, millis() - t0);
  return 0;
}

size_t GlossBox::readWord(const std::string& token, const char*& via, std::string& viaForm, char* formNote,
                          const size_t formNoteSize) {
  size_t n = 0;
  n = DictGloss::readEntry(lookupCtx(), dictFile(), token.c_str(), this->raw, sizeof(this->raw));
  // A conjugated Japanese word (認めない): its dictionary form, as the full lookup tries it.
  // Deinflector only -- DictIndex belongs to the page scan here. Also when the exact hit is a
  // weak one -- a kana token on a kanji word (はいた -> 排他), or a kanji token on a bare
  // interjection (来た "all right!") -- its form (履く, 来る) wins if there is one.
  const bool kanjiWordHit = n > 0 && (DictGloss::kanaTokenHitKanjiWord(token.c_str(), this->raw) ||
                                      DictGloss::kanjiWordHitIsInterjection(token.c_str(), this->raw, n));
  const uint32_t lastCp = n == 0 || kanjiWordHit ? utf8LastCodepoint(token) : 0;
  if (lastCp >= 0x3041 && lastCp <= 0x309F) {
    constexpr size_t kMaxFormProbes = 6;
    size_t probes = 0;
    n = 0;
    // A kana guess that lands on a 【kanji】-labelled entry (とした -> とす -> 賭す) is held back
    // while a kana-written one (とする) may still turn up.
    std::string heldForm;
    // One probe. mustFit: the entry has to carry the class the guess was made as.
    const auto tryForm = [&](const std::string& form, const WordCondition cond, const bool mustFit) {
      size_t got = DictGloss::readEntry(lookupCtx(), dictFile(), form.c_str(), this->raw, sizeof(this->raw));
      if (got > 0 && mustFit && !DictGloss::entryFitsCondition(this->raw, got, cond)) got = 0;
      if (got > 0 && DictGloss::kanaTokenHitKanjiWord(form.c_str(), this->raw)) {
        if (heldForm.empty()) heldForm = form;
        got = 0;
      }
      return got;
    };
    static constexpr char kSuru[] = "\xE3\x81\x99\xE3\x82\x8B";  // する
    // Already a する verb (咳払いする): the deinflector hands back the token itself, which the
    // loop skips, so its noun (咳払い, tagged +する) is tried here.
    if (token.size() > 6 && token.compare(token.size() - 6, 6, kSuru) == 0) {
      const std::string noun = token.substr(0, token.size() - 6);
      n = tryForm(noun, WordCondition::VS, /*mustFit=*/true);
      probes++;
      if (n > 0) {
        via = "form";
        viaForm = noun;
      }
    }
    const auto cands = Deinflector::deinflect(token);
    for (size_t ci = 0; ci < cands.size(); ci++) {
      const auto& c = cands[ci];
      if (n > 0) break;
      if (c.text == token) continue;
      // On the label path a guess must be the class it was guessed as (はいる is godan).
      n = tryForm(c.text, c.condition, kanjiWordHit);
      if (n == 0 && c.condition == WordCondition::VS && c.text.size() > 6 &&
          c.text.compare(c.text.size() - 6, 6, kSuru) == 0 && ++probes < kMaxFormProbes) {
        // A する noun (キスして -> キスする -> キス): JMdict lists the noun, tagged +する.
        const std::string noun = c.text.substr(0, c.text.size() - 6);
        n = tryForm(noun, WordCondition::VS, /*mustFit=*/true);
        if (n > 0) {
          via = "form";
          viaForm = noun;
          break;
        }
      }
      if (n > 0) {
        via = "form";
        viaForm = c.text;
        Deinflector::describe(cands, ci, formNote, formNoteSize);
        break;
      }
      if (++probes >= kMaxFormProbes) break;
    }
    // Honorific お/ご + stem + になる and humble お/ご + stem + する are the verb itself
    // (お帰りになる -> 帰る, お待ちしております -> 待つ).
    static constexpr char kNiNaru[] = "\xE3\x81\xAB\xE3\x81\xAA\xE3\x82\x8B";  // になる
    const bool honorificPrefix =
        token.size() > 3 && (token.compare(0, 3, "\xE3\x81\x8A") == 0 || token.compare(0, 3, "\xE3\x81\x94") == 0);
    size_t verbProbes = 0;
    for (size_t ci = 0; n == 0 && honorificPrefix && !kanjiWordHit && ci < cands.size() && verbProbes < 8; ci++) {
      const std::string& text = cands[ci].text;
      const bool naru = text.size() > 9 && text.compare(text.size() - 9, 9, kNiNaru) == 0;
      const bool suru = !naru && text.size() > 6 && text.compare(text.size() - 6, 6, kSuru) == 0;
      if (!naru && !suru) continue;
      const std::string stem = text.substr(3, text.size() - 3 - (naru ? 9 : 6));
      if (stem.empty()) continue;
      const auto verbs = Deinflector::deinflect(stem + "\xE3\x81\xBE\xE3\x81\x99");  // ます
      for (size_t vi = 1; n == 0 && vi < verbs.size() && verbProbes < 8; vi++) {
        const WordCondition vc = verbs[vi].condition;
        if (vc != WordCondition::V1 && vc != WordCondition::V5 && vc != WordCondition::VK) continue;
        verbProbes++;
        n = tryForm(verbs[vi].text, vc, /*mustFit=*/true);
        if (n == 0) continue;
        via = "form";
        viaForm = verbs[vi].text;
        char inner[64];
        Deinflector::describe(cands, ci, inner, sizeof(inner));
        const char* kind = naru ? "honorific" : "humble";
        if (std::strncmp(inner, kind, std::strlen(kind)) == 0) {
          snprintf(formNote, formNoteSize, "%s", inner);
        } else {
          snprintf(formNote, formNoteSize, "%s%s%s", kind, inner[0] ? " \xC2\xB7 " : "", inner);
        }
      }
    }
    if (n == 0 && !heldForm.empty()) {
      n = DictGloss::readEntry(lookupCtx(), dictFile(), heldForm.c_str(), this->raw, sizeof(this->raw));
      via = "form-label";
      viaForm = heldForm;
    }
    // A rejected guess may have overwritten the buffer: read the exact hit back.
    if (n == 0 && kanjiWordHit) {
      n = DictGloss::readEntry(lookupCtx(), dictFile(), token.c_str(), this->raw, sizeof(this->raw));
      via = "weak-kept";
    }
  }
  if (n == 0 && !this->useAlt && SETTINGS.dictFallbackGroup) {
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossFallback);
    n = readFallback(token);
  }
  // A joined name no dictionary holds whole (ハリー・ポッター, 弗农·德思礼): its first part with an
  // entry, as the full lookup falls back to its parts -- after the group, where book notes may
  // hold the name.
  const char* joiner = n == 0 ? DictionaryLookupController::nameSeparator(token) : nullptr;
  const size_t joinerLen = joiner ? strlen(joiner) : 0;
  for (size_t from = 0; n == 0 && joiner && from < token.size();) {
    const size_t sep = token.find(joiner, from);
    const size_t end = sep == std::string::npos ? token.size() : sep;
    const std::string part = token.substr(from, end - from);
    from = sep == std::string::npos ? token.size() : sep + joinerLen;
    if (part.size() < 6) continue;  // a CJK part is 3 bytes a character: two at least
    n = DictGloss::readEntry(lookupCtx(), dictFile(), part.c_str(), this->raw, sizeof(this->raw));
  }
  return n;
}

size_t GlossBox::addNote(size_t n, const char* via, const char* formNote, const std::string& token) {
  if (n > 0) {
    const bool viaForms = std::strcmp(via, "form") == 0 && formNote[0];
    char note[112] = "";
    if (this->grammarStop) {
      snprintf(note, sizeof(note), viaForms ? "%s (%s)" : "%s", tr(STR_GLOSS_GRAMMAR), formNote);
    } else if (viaForms) {
      snprintf(note, sizeof(note), "(%s)", formNote);
    }
    if (note[0]) n = DictGloss::insertNote(this->raw, n, sizeof(this->raw), note);
    if (this->grammarStop) SdDebugLog::log("DGL", "grammar stop '%s' note='%s'", token.c_str(), note);
  } else if (this->grammarStop) {
    SdDebugLog::log("DGL", "grammar stop '%s' not in the grammar dictionary", token.c_str());
  }
  return n;
}

unsigned long GlossBox::fill(const std::string& token, const std::string& cellWord, const bool warmCell,
                             const size_t n) {
  unsigned long tWarm = 0;
  constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
  HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmToken);
  if (!token.empty()) {
    renderer.ensureSdCardFontReady(this->fontId, token.c_str(), kRegularOnly);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(this->fontId, token.c_str(), kRegularOnly);
  }
  // A word joined across the page edge (业 -> 商业区) shows the whole word's characters in the cell,
  // so the cell and the reading above it describe the same word.
  if (warmCell) {
    renderer.ensureSdCardFontReady(this->fontId, cellWord.c_str(), kRegularOnly);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(this->fontId, cellWord.c_str(), kRegularOnly);
  }

  if (n == 0) {
    this->result.reset();
    // nullptr, not this->raw: readEntry leaves the buffer holding the PREVIOUS word's entry.
    planCells(token.c_str(), nullptr);
    tWarm = millis();
  } else {
    // Before any measuring, never after: a codepoint that misses here falls through to
    // SdCardFont's per-glyph path at ~50 ms each, and one CJK gloss is 30-60 glyphs. Same
    // ordering, and the same two calls, as prebuildAdvanceTable + prewarmHighlightGlyphs
    // above — advance table first (measurement), bitmaps second (drawing). Against the gloss
    // font, which is a different size from the page's, so none of the page's warm glyphs count.
    // This also covers the variant character, which is part of the entry by definition.
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmEntry);
    renderer.ensureSdCardFontReady(this->fontId, this->raw, kRegularOnly);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(this->fontId, this->raw, kRegularOnly);

    // The reading renders bold, which is a separate glyph set. Warmed over the bracketed run
    // ALONE, never the whole entry: bold Han would double the glyph work on the one path that
    // runs per keypress, for characters that are never drawn bold. The run is ASCII and its
    // alphabet is tiny, so after the first few words it is permanently warm. Found on the raw
    // bytes, which is also where fit() decides whether the run is on the first line.
    const DictGloss::ReadingSpan reading = DictGloss::findReading(this->raw);
    if (reading.found) {
      HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmBold);
      constexpr uint8_t kBoldOnly = styleToBitMask(EpdFontFamily::BOLD);
      // JMdict's 【furigana】 after the pinyin is bold too: a few kana, warmed with it.
      const DictGloss::ReadingSpan furigana = DictGloss::findFurigana(this->raw, reading);
      const size_t runLen = furigana.found ? furigana.start + furigana.len - reading.start : reading.len;
      char* const run = this->raw + reading.start;
      const char saved = run[runLen];
      run[runLen] = '\0';
      renderer.ensureSdCardFontReady(this->fontId, run, kBoldOnly);
      if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(this->fontId, run, kBoldOnly);
      run[runLen] = saved;
    }
    tWarm = millis();

    // Before fit(), which compacts the buffer in place and moves every offset in it. The wrap
    // width it settles is what the entry is then wrapped to.
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossCells);
    planCells(cellWord.c_str(), this->raw);

    const DictLayout::Measurer measure{this, &GlossBox::measureWidth};
    const DictLayout::WrapMetrics wrapMetrics{this->wrapWidth, 0, 0, this->tracking};
    // The reading leaves the rows when it is drawn above the cell, and flows inline otherwise. The
    // variant is dropped from the text exactly when it is being drawn as a cell instead.
    DictGloss::FitOptions opts;
    opts.dropLeadingField = this->dropField;
    opts.omitReading = this->readingInCell && !this->readingPartial;
    // The box may be taller than the default rows (grown for a cell): fill what fits.
    opts.maxRows = this->bandCount > 0 ? GlossBox::kBandRows
                                       : std::clamp((this->baseHeight - 2 * kGlossFrame - kGlossPadTop - kGlossPad) /
                                                        std::max(1, this->lineHeight),
                                                    1, static_cast<int>(DictGloss::GlossResult::kMaxRows));
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossFit);
    DictGloss::fit(this->raw, wrapMetrics, measure, this->result, opts);
  }
  return tWarm;
}

void GlossBox::draw(const int frame, const char* tag) {
  // Nothing to show for this selection: no room on either side, or no selection at
  // all. Whatever was on screen has already been dealt with — the differential path calls
  // restoreVacatedGlossStrip first, and the full-repaint path has just redrawn the page over it.
  if (!this->place) return;
  const int y = this->y;

  renderer.clearRect(this->x, y, this->width, this->height);
  renderer.drawRoundedRect(this->x, y, this->width, this->height, frame, kGlossCornerRadius, true);

  const int textX = this->textX;
  int textY = y + kGlossFrame + kGlossPadTop;
  // The enlarged cell keeps the full pad, so it does not move with the text.
  const int cellTop = y + kGlossFrame + kGlossPad;

  // Enlarged character column(s), each closed by a rule so the eye reads them as cells rather
  // than as oversized text that happens to precede the definition. Centred on the rows they span:
  // the scale was chosen to fit that height, so it always leaves a little slack. With the reading
  // above, the ink sits on the rows' bottom instead and the reading takes the headroom.
  if (this->bandCount > 0) {
    // Headword band: syllables on the first line, the enlarged word under them, a rule, then the
    // definition rows at full width.
    // The strip is sized for cellInkMax; a word drawn smaller sits at the strip's middle.
    const int px = this->bandInk;
    const int hanInk = this->hanInkHeight;
    const int asc = this->ascender;
    const int stripTopY = textY + readingLineHeight(asc);
    const int stripBottomY = stripTopY + this->cellInkMax;
    const int inkTopY = stripTopY + (this->cellInkMax - px) / 2;
    const int glyphTop = inkTopY - (asc - this->hanInkTop) * px / hanInk;
    const int inkBottomY = inkTopY + px;
    const int x0 = this->x + kGlossFrame + kGlossPad;
    int bandW = 0;
    for (int i = 0; i < this->bandCount; i++) bandW += this->bandColW[i] + (i > 0 ? kBandColGap : 0);
    if (this->bandWholeReading) {
      const int w = renderer.getTextAdvanceX(this->fontId, this->cellReading, EpdFontFamily::REGULAR, this->tracking);
      renderer.drawText(this->fontId, x0 + std::max(0, (bandW - w) / 2), textY, this->cellReading, true,
                        EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO, this->tracking);
    }
    const unsigned long tBand = millis();
    int colX = x0;
    for (int i = 0; i < this->bandCount; i++) {
      const int colW = this->bandColW[i];
      if (this->sylLen[i] > 0) {
        char* const syl = this->cellReading + this->sylStart[i];
        const char saved = syl[this->sylLen[i]];
        syl[this->sylLen[i]] = '\0';
        const int w = renderer.getTextAdvanceX(this->fontId, syl, EpdFontFamily::REGULAR, this->tracking);
        renderer.drawText(this->fontId, colX + std::max(0, (colW - w) / 2), textY, syl, true, EpdFontFamily::REGULAR,
                          BidiUtils::BidiBaseDir::AUTO, this->tracking);
        syl[this->sylLen[i]] = saved;
      }
      char one[5];
      one[utf8EncodeCodepoint(this->bandCps[i], one)] = '\0';
      const int adv = renderer.getTextAdvanceX(this->fontId, one, EpdFontFamily::REGULAR) * px / hanInk;
      const int gx = colX + std::max(0, (colW - adv) / 2);
      if (renderer.drawTtfGlyphScaled(this->fontId, this->bandCps[i], gx, glyphTop, px, true, hanInk) <= 0) {
        renderer.drawGlyphScaled(this->fontId, this->bandCps[i], gx, glyphTop, px / hanInk, true);
      }
      colX += colW + kBandColGap;
    }
    if (this->bandMore) {
      constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
      renderer.ensureSdCardFontReady(this->fontId, kBandEllipsis, kRegularOnly);
      renderer.drawText(this->fontId, colX, (inkTopY + inkBottomY) / 2 - asc, kBandEllipsis, true);
    }
    const int ruleY = stripBottomY + kBandRuleGap;
    renderer.drawLine(this->x + kGlossFrame, ruleY, this->x + this->width - kGlossFrame - 1, ruleY, true);
    textY = ruleY + 1 + kBandRuleGap;
    const unsigned long bandMs = millis() - tBand;
    if (!this->bandPathLogged || bandMs > 150) {
      this->bandPathLogged = true;
      SdDebugLog::log("DGL", "band draw n=%d px=%d ms=%lu ink=%d+%d asc=%d top=%d rule=%d box=%d+%d", this->bandCount,
                      px, bandMs, this->hanInkTop, hanInk, asc, glyphTop, ruleY, y, this->height);
    }
  } else if (this->cellInk > 0 && this->tokenCp != 0) {
    const int areaHeight = this->baseHeight - 2 * (kGlossPad + kGlossFrame);
    const int px = this->cellInk;
    const int hanInk = this->hanInkHeight;
    const int glyphTop = this->readingInCell ? cellTop + areaHeight - kCellBottomGap - px -
                                                   (this->ascender - this->hanInkTop) * px / hanInk
                                             : cellTop + (areaHeight - this->ascender * px / hanInk) / 2;
    const unsigned long tCells = millis();
    int ttfCells = 0;
    int cellX = this->x + kGlossFrame + kGlossPad;
    if (this->readingInCell) {
      const int w = renderer.getTextAdvanceX(this->fontId, this->cellReading, EpdFontFamily::REGULAR, this->tracking);
      renderer.drawText(this->fontId, cellX + std::max(0, (this->tokenCellW - w) / 2), textY, this->cellReading, true,
                        EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO, this->tracking);
    }

    const uint32_t cells[2] = {this->tokenCp, this->variantCp};
    for (int i = 0; i < this->cellCount; i++) {
      if (cells[i] == 0) break;
      // cellW is the token's own scaled advance and Han advances are uniform, so the glyphs line
      // up without measuring the second one. A 2-character word shares the first cell (cellW is
      // the whole word's advance). The token cell can be wider than its glyph, to hold a long
      // reading; the glyph is centred under it.
      const int boxW = i == 0 ? this->tokenCellW : this->cellW;
      const int gx = cellX + (boxW - this->cellW) / 2;
      const uint32_t second = i == 0 ? this->tokenCp2 : 0;
      // The TTF face rasterized at the cell's size where the glyph is vector; pixel replication
      // of the cached glyph otherwise.
      int drawn = renderer.drawTtfGlyphScaled(this->fontId, cells[i], gx, glyphTop, px, true, hanInk);
      if (drawn > 0) {
        ttfCells++;
        if (second != 0) renderer.drawTtfGlyphScaled(this->fontId, second, gx + drawn, glyphTop, px, true, hanInk);
      } else {
        drawn = renderer.drawGlyphScaled(this->fontId, cells[i], gx, glyphTop, px / hanInk, true);
        if (second != 0) {
          renderer.drawGlyphScaled(this->fontId, second, gx + (drawn > 0 ? drawn : this->cellW / 2), glyphTop,
                                   px / hanInk, true);
        }
      }
      cellX += boxW + kGlossCellGap;
      renderer.drawLine(cellX - kGlossCellGap / 2, y + kGlossFrame, cellX - kGlossCellGap / 2,
                        y + this->height - kGlossFrame - 1, true);
    }
    const unsigned long cellMs = millis() - tCells;
    const auto* fcm = renderer.getFontCacheManager();
    const bool scanning = fcm != nullptr && fcm->isScanning();
    if (!scanning && (!this->cellPathLogged || cellMs > 150)) {
      if (!this->cellPathLogged) sdFontSystem.logFontMemory("gloss-cell");
      this->cellPathLogged = true;
      // ink/asc/top/box place the enlarged character: a glyphTop outside [box, box+h] draws it unseen.
      SdDebugLog::log("DGL", "cell %s px=%d cells=%d two=%d rc=%d ms=%lu ink=%d+%d asc=%d top=%d box=%d+%d",
                      ttfCells > 0 ? "ttf" : "scaled", px, this->cellCount, this->tokenCp2 != 0 ? 1 : 0,
                      this->readingInCell ? 1 : 0, cellMs, this->hanInkTop, this->hanInkHeight, this->ascender,
                      glyphTop, y, this->height);
    }
  }

  if (this->result.found) {
    for (int i = 0; i < this->result.rowCount; i++) {
      char* row = this->result.rows[i];
      const uint8_t boldStart = this->result.boldStart[i];
      const uint8_t boldLen = this->result.boldLen[i];
      if (boldLen > 0) {
        // Head, reading, tail. drawText takes a NUL-terminated C string and one style, so each
        // piece is drawn with the terminator moved onto its end byte and put straight back — no
        // second buffer on a path that runs per cursor move. x advances by the measured width of
        // what was just drawn, so the row still reads as one continuous line.
        // No tracking across the style joins: the wrapper measured each style's run on its own.
        const int8_t tr = this->tracking;
        int x = textX;
        if (boldStart > 0) {
          const char saved = row[boldStart];
          row[boldStart] = '\0';
          renderer.drawText(this->fontId, x, textY, row, true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO,
                            tr);
          x += renderer.getTextAdvanceX(this->fontId, row, EpdFontFamily::REGULAR, tr);
          row[boldStart] = saved;
        }
        char* const run = row + boldStart;
        const char saved = run[boldLen];
        run[boldLen] = '\0';
        renderer.drawText(this->fontId, x, textY, run, true, EpdFontFamily::BOLD, BidiUtils::BidiBaseDir::AUTO, tr);
        x += renderer.getTextAdvanceX(this->fontId, run, EpdFontFamily::BOLD, tr);
        run[boldLen] = saved;
        renderer.drawText(this->fontId, x, textY, run + boldLen, true, EpdFontFamily::REGULAR,
                          BidiUtils::BidiBaseDir::AUTO, tr);
      } else {
        renderer.drawText(this->fontId, textX, textY, row, true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO,
                          this->tracking);
      }
      textY += this->lineHeight;
    }
  } else if (this->missPhrase[0] != '\0') {
    // A range names the phrase that missed: its characters are not in the box otherwise.
    char line[96];
    snprintf(line, sizeof(line), "%s: %s", this->missPhrase, tr(STR_DICT_NOT_FOUND));
    constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
    renderer.ensureSdCardFontReady(this->fontId, line, kRegularOnly);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(this->fontId, line, kRegularOnly);
    renderer.drawText(this->fontId, textX, textY, line, true);
  } else {
    // Say so rather than showing an empty frame: while scanning, "looked up, absent" is
    // information, and a blank box reads as a bug.
    renderer.drawText(this->fontId, textX, textY, tr(STR_DICT_NOT_FOUND), true);
  }

  // Word grouping still running, or ended short of the page: a black tag in the box's top-right
  // corner, inside the frame so the box's refresh always covers it. A miss or a lone character
  // then is not yet the final answer.
  if (tag != nullptr) {
    const char* text = tag;
    const int w = renderer.getTextWidth(SMALL_FONT_ID, text);
    const int tagW = w + 2 * kGlossPad;
    const int tagH = renderer.getLineHeight(SMALL_FONT_ID);
    const int tagX = this->x + this->width - kGlossFrame - tagW;
    const int tagY = y + kGlossFrame;
    // Its top-right corner follows the frame's inner curve.
    renderer.fillRoundedRect(tagX, tagY, tagW, tagH, kGlossCornerRadius - kGlossFrame, false, true, false, false,
                             Color::Black);
    renderer.drawText(SMALL_FONT_ID, tagX + kGlossPad, tagY, text, false);
  }
  this->drawnY = y;
  this->drawnHeight = this->height;
}

const Dictionary::PrefixProbe& GlossBox::probeRange(const int lo, const int hi, const std::string& phrase) {
  if (lo != this->probeLo || hi != this->probeHi || this->useAlt != this->probeAlt) {
    this->probe = Dictionary::probePrefixIn(lookupCtx(), phrase.c_str());
    this->probeLo = lo;
    this->probeHi = hi;
    this->probeAlt = this->useAlt;
  }
  return this->probe;
}

size_t GlossBox::readPhrase(const int lo, const int hi, const std::string& phrase, const bool cjk) {
  // A partial match is marked by this prefix on the entry text itself, so fit() wraps it with the
  // rest and no layout changes. ASCII: the definition fonts draw a missing glyph as a bare '?'.
  static constexpr char kPartialMark[] = "~ ";
  static constexpr size_t kPartialMarkLen = sizeof(kPartialMark) - 1;
  // SSO-sized for up to five CJK characters; a longer range costs one short allocation per step.
  std::string probe = phrase;
  bool partial = false;
  while (!probe.empty()) {
    // The whole range was just probed by the step check; only the shorter fallbacks read SD.
    const auto hit = partial ? Dictionary::probePrefixIn(lookupCtx(), probe.c_str()) : probeRange(lo, hi, probe);
    // Nothing starts with the whole phrase: that is a miss, not a partial of a shorter word.
    if (!partial && !hit.isPrefix) return 0;
    if (hit.exact) {
      const size_t lead = partial ? kPartialMarkLen : 0;
      if (partial) memcpy(this->raw, kPartialMark, kPartialMarkLen);
      const size_t n =
          DictGloss::readEntryAt(dictFile(), hit.offset, hit.size, this->raw + lead, sizeof(this->raw) - lead);
      return n > 0 ? n + lead : 0;
    }
    // A Latin phrase that misses is simply a miss: trimming "ice cream" a letter at a time
    // would only find unrelated words.
    if (!cjk) return 0;
    size_t cut = probe.size() - 1;
    while (cut > 0 && (static_cast<unsigned char>(probe[cut]) & 0xC0) == 0x80) cut--;
    probe.resize(cut);
    partial = true;
  }
  return 0;
}
