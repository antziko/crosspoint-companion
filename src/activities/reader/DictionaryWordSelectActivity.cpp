#include "DictionaryWordSelectActivity.h"

#include <BoardConfig.h>
#include <Deinflector.h>
#include <DictIndex.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Memory.h>
#include <SdCardFont.h>  // getStats() on the reader font, for the render instrumentation
#include <SdDebugLog.h>
#include <Utf8.h>
#include <esp_heap_caps.h>  // heap_caps_get_largest_free_block: pre-flight for the word-array reserve
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "MappedInputManager.h"
#include "ReadingTimeHistory.h"  // readingHistoryDayIndex
#include "SdCardFontSystem.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookKatakanaWords.h"
#include "util/CjkCellSize.h"
#include "util/DictTabs.h"
#include "util/Dictionary.h"
#include "util/DictionaryActivityUtils.h"
#include "util/DictionaryRegistry.h"
#include "util/FlashcardDeck.h"
#include "util/HangTrace.h"
#include "util/LookupMarks.h"
#include "util/PageTokenScan.h"

// Per-move SD trace for the gloss peek. On for the first device pass — measuring what a probe
// actually costs on the card is the whole point of it — and off once the numbers are in, at
// which point the serial LOG_DBG line remains. This is the ONLY per-keypress SD write on the
// gloss path; nothing else about it touches the card except reading the dictionary.
#ifndef DICT_GLOSS_TRACE
#define DICT_GLOSS_TRACE 1
#endif

namespace {

// Gloss box chrome, in pixels: 2 px rounded frame, then padding before the text. Deliberately
// tight — the box costs page rows, so every pixel of chrome is a pixel of definition not shown.
// The weight and the corners set it apart from a book's own 1 px square table rules.
constexpr int kGlossFrame = 2;
constexpr int kGlossCornerRadius = 6;
constexpr int kGlossPad = 4;
// Above the first text row; the row's own leading adds 1-2 px of air over the ink. The box
// height counts kGlossPad here, so the spare pixel falls to the bottom.
constexpr int kGlossPadTop = 3;
// Below this the box cannot hold a useful row, so the feature declines instead.
constexpr int kGlossMinWidth = 80;
// Vertical clearance the box keeps from the highlight: 7 px covers HighlightSnapshot's outward
// byte-alignment (WordSelectNavigator.h:215-231), plus 3 because the box is anchored to the row's
// y and a word may sit up to 2 px off it (the row-grouping tolerance in
// WordSelectNavigator.cpp:41).
constexpr int kGlossClearance = 10;
// Group dictionaries a gloss miss may open (each open is an SD round trip per cursor move).
constexpr int kMaxGlossFallbacks = 3;

// Enlarged characters: the definition font's own glyph, rasterized at the size wanted where the
// face is TTF (GfxRenderer::drawTtfGlyphScaled), each pixel replicated a whole number of times
// otherwise (drawGlyphScaled). Sizes shared with the flashcard headword (CjkCellSize.h).
constexpr int kGlossCellInk = CjkCellSize::kInk;
constexpr int kGlossMinCellInk = CjkCellSize::kMinInk;
constexpr int kGlossCellInkStep = 2;
constexpr int kGlossMaxCellScale = CjkCellSize::kMaxScale;
constexpr int kGlossCellGap = 8;
// Air between the enlarged character's ink and the box's inner bottom edge (kGlossPad is outside it).
constexpr int kCellBottomGap = 3;
// What the text column must keep for the box to still be worth reading, whatever the cells want.
// Portrait is 480 logical px wide, so two 3x cells would leave ~12 Latin characters per row; the
// fraction is what pushes that case down to 2x while landscape keeps 3x, with no orientation
// branch anywhere. The absolute floor covers the smallest box the geometry gates allow.
constexpr int kGlossTextWidthNum = 3;
constexpr int kGlossTextWidthDen = 5;
constexpr int kGlossMinTextWidth = 120;
// Headword band spacing: pinyin to ink, ink to the rule under the band, and between columns.
constexpr int kBandInkGap = 2;
constexpr int kBandRuleGap = 4;
constexpr int kBandColGap = 6;
constexpr const char* kBandEllipsis = "\xe2\x80\xa6";  // …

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

// Screen-space vertical extent of one page element, used to decide which elements have to be
// re-rendered when the box moves off a strip. A PageLine is one line of text (TextBlock.h:12) and
// carries no height at all, and even an element that does know its height can draw outside it —
// ruby annotations sit above the line, descenders below. So every extent is padded by one reader
// line either side. Erring wide only repaints pixels that are already correct; erring narrow
// leaves a white gap where the box used to be. A line laid out at its own larger size (a heading)
// is taller than that padding by the difference.
void elementExtent(const GfxRenderer& renderer, const PageElement& el, int marginTop, int pad, int& outTop,
                   int& outBottom) {
  int top = el.yPos + marginTop;
  int bottom = top;
  if (el.getTag() == TAG_PageDropCap) {
    // yPos is the letter's baseline; its ink rises above it.
    top -= static_cast<const PageDropCap&>(el).getHeight();
  } else if (el.getTag() == TAG_PageLine) {
    const auto& block = static_cast<const PageLine&>(el).getBlock();
    if (block && block->getBlockStyle().fontPt != 0) {
      bottom = top + std::max(0, renderer.getLineHeight(block->blockFontId(SETTINGS.getReaderFontId())) - pad);
    }
  } else if (el.getTag() == TAG_PageImage) {
    bottom = top + static_cast<const PageImage&>(el).getImageBlock().getHeight();
  } else if (el.getTag() == TAG_PageBorderBox) {
    bottom = top + static_cast<const PageBorderBox&>(el).getHeight();
  } else if (el.getTag() == TAG_PageBox) {
    bottom = top + static_cast<const PageBox&>(el).getHeight();
  }
  outTop = top - pad;
  outBottom = bottom + pad;
}

// Single-style prewarm/advance-table bitmask: bit 0 = REGULAR, 1 = BOLD,
// 2 = ITALIC, 3 = BOLD_ITALIC. The `& 0x03` is defensive — Style enum
// is two bits, but UNDERLINE etc. live in higher bits if ever OR'd in.
constexpr uint8_t styleToBitMask(EpdFontFamily::Style style) {
  return static_cast<uint8_t>(1u << (static_cast<uint8_t>(style) & 0x03));
}

// Cached answer to initGloss()'s "is this dictionary plain-text?" probe.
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

// Codepoints in s[0, len), spaces left out: the count WordSelectionScan::initFromPage gives a word.
uint16_t scanCodepoints(const char* s, const size_t len) {
  uint16_t n = 0;
  for (size_t i = 0; i < len; i++) {
    const auto c = static_cast<unsigned char>(s[i]);
    if ((c & 0xC0) != 0x80 && c != ' ') n++;
  }
  return n;
}

}  // namespace

void DictionaryWordSelectActivity::onEnter() {
  Activity::onEnter();
  sdFontSystem.logFontMemory("word-select");
  // Instrumentation, not behaviour. This screen was the only stage of a lookup with no timing
  // line at all, which is why the ~2s between `MEM: enter DictionaryWordSelect` and
  // `DICT: lookup` could not be split into code time and the user finding their word. onEnter
  // and the first render() are the code half; whatever is left over is the user.
  const unsigned long tEnter0 = millis();
  // Remember the dictionary in force on the way in, before anything can install a per-word
  // one, so every fallback below and onExit() put back exactly this. See enterSessionDict_.
  enterSessionDict_ = Dictionary::sessionDictPath();
  enterSessionDictWasPromotion_ = Dictionary::sessionPathIsFallbackPromotion();
  // Quote selection looks nothing up, so it never needs the per-word dictionary.
  // Select mode's Look Up is a Dictionary lookup.
  if (mode_ != Mode::HighlightRange) controller.setPreLookupHook(&preLookupTrampoline, this);
  std::vector<WordSelectNavigator::WordInfo> words;
  std::vector<WordSelectNavigator::Row> rows;
  std::string textPool;  // sized exactly inside extractWords, from its counting pass
  if (verticalCellPx_ > 0) {
    // Built by the reader from its vertical page; columns have no hyphenated wraps to merge.
    words = std::move(verticalWords_);
    rows = std::move(verticalRows_);
    textPool = std::move(verticalPool_);
    navigator.setVertical(verticalCellPx_, std::move(verticalColumnWidths_));
    // Vertical glyphs carry no language, so the book's other language is told by script: with
    // the gloss box on and a dictionary for it, steps pass over its words and a tap still reaches
    // them, as over a horizontal other-language line.
    skipCharCount_ = 0;
    if (mode_ == Mode::Dictionary && SETTINGS.getReaderInlineGloss() && Dictionary::bookOtherDict()[0] != '\0') {
      for (size_t i = 0; i < words.size(); i++) {
        if (!Dictionary::isOtherLangWord(textPool.c_str() + words[i].lookupOffset)) continue;
        const auto at = static_cast<int16_t>(i);
        if (skipCharCount_ > 0 && skipChars_[skipCharCount_ - 1].hi == at) {
          skipChars_[skipCharCount_ - 1].hi = static_cast<int16_t>(at + 1);
        } else if (skipCharCount_ < WordSelectNavigator::kMaxSkipRanges) {
          skipChars_[skipCharCount_++] = {at, static_cast<int16_t>(at + 1)};
        }
      }
    }
  }
  const unsigned long tExtractStart = millis();
  if (verticalCellPx_ == 0) extractWords(words, rows, textPool);
  const unsigned long tExtract = millis();
  if (verticalCellPx_ == 0) mergeHyphenatedWords(words, rows, textPool);
  const unsigned long tMerge = millis();
  // Captured before load() moves the vector out. The navigator exposes only isEmpty(), and a
  // diagnostic is not a reason to widen its API.
  const unsigned wordCount = static_cast<unsigned>(words.size());
  // Only consume the initial Confirm release if Confirm is still held at onEnter — i.e.
  // we were opened mid hold-to-lookup. Other entry paths (e.g. reader menu → Lookup) have
  // already released Confirm by the time we open, so consuming would swallow the user's
  // first deliberate tap and force them to press twice.
  const bool consumeInitialConfirm = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  // Book text is all one font; no IPA runs here, so the second slot defaults to the first.
  navigator.setFonts(SETTINGS.getReaderFontId());
  // The page's blocks were laid out at this spacing (readerRenderSpec); the highlight redraws match.
  navigator.setTracking(SETTINGS.getReaderCharacterSpacing());
  {
    // Lines laid out at a size of their own (headings, the other language) get that size's band.
    const int bodyFont = SETTINGS.getReaderFontId();
    uint8_t sizedHeights[BookFontSizes::MAX_SIZE_INDEX] = {};
    for (uint8_t i = 0; i < BookFontSizes::MAX_SIZE_INDEX; ++i) {
      const int id = i + 1 >= WordSelectNavigator::FIRST_EMBEDDED_INDEX
                         ? embeddedFontIds_[i + 1 - WordSelectNavigator::FIRST_EMBEDDED_INDEX]
                         : BookFontSizes::fontIdForSizeIndex(bodyFont, static_cast<uint8_t>(i + 1));
      if (id != 0 && id != bodyFont) sizedHeights[i] = static_cast<uint8_t>(std::min(255, renderer.getLineHeight(id)));
    }
    navigator.setSizedLineHeights(sizedHeights);
    navigator.setEmbeddedFonts(embeddedFontIds_);
  }
  // A quote is saved verbatim, so highlight selection has to reach "the" and "of" like any
  // other word; a lookup never wants them, so there the cursor walks past them.
  navigator.setSkipStopwords(mode_ == Mode::Dictionary);
  navigator.setSkipRangesTappable(mode_ == Mode::Dictionary && SETTINGS.getReaderInlineGloss() &&
                                  Dictionary::bookOtherDict()[0] != '\0');
  navigator.load(std::move(words), std::move(rows), std::move(textPool), consumeInitialConfirm, initialMarker_);
  applyNavRanges();
  // Opened by pointing at a word (the reader's page long-press): start on that word rather
  // than on initialMarker_'s band. In HighlightRange it is also the range anchor, so the
  // user's next tap picks the other end and finishes. A point that hits no word (margin,
  // inter-word gap) leaves the band selection as it is.
  bool pointedAtWord = false;
  if (initialPointX_ >= 0 && initialPointY_ >= 0) {
    const int hit =
        navigator.wordIndexAtPoint(initialPointX_, initialPointY_, renderer.getLineHeight(SETTINGS.getReaderFontId()));
    if (hit >= 0) {
      pointedAtWord = true;
      if (mode_ == Mode::HighlightRange || mode_ == Mode::Select) {
        navigator.beginMultiSelectAt(hit);
      } else if (phraseStart_ && !hasPhraseMark_) {
        navigator.beginMultiSelectAt(hit);
        phraseTapRanging_ = true;
      } else {
        navigator.selectFlatIndex(hit, /*allowSkipped=*/true);
        autoLookupPending_ = true;
      }
    }
  }
  // Whole words: the scan maps the cursor's neighbourhood and the characters merge into words.
  startWordScan();
  const unsigned long tLoad = millis();
  // Opened via the reader's hold-Back gesture? Back is still held — swallow its release once.
  consumeInitialBackRelease_ = mappedInput.isPressed(MappedInputManager::Button::Back);
  // After the word array and its text pool, never before: they are the big contiguous
  // requests, and the gloss is the optional extra.
  initGloss();
  // With the gloss box up a pointed-at word is previewed in the box; a tap on it looks it up.
  if (gloss_ && !hasPhraseMark_) autoLookupPending_ = false;
  // With the gloss box up the cursor is read along the text rather than dropped where the eyes
  // were, so the dwell band is ignored: resume where this page's last session left off, else
  // start at its first paragraph. A pointed-at word still wins.
  // With the gloss box up a hold jumps to the row or page edge instead of repeating: each repeat
  // step would cost a full frame here.
  navigator.setHoldJumps(gloss_ != nullptr);
  // Past the first or last word the gloss box turns the page instead of wrapping.
  navigator.setStopAtPageEdges(gloss_ != nullptr);
  // A number is nothing to look up: the gloss walk passes over it ("8. 地图" starts on 地图).
  navigator.setSkipNumbers(gloss_ != nullptr);
  // A highlight range runs on past the last word instead of wrapping when a next page can take it:
  // the reader turns the page. Not on a vertical page, whose reader keeps highlights to one page.
  if ((mode_ == Mode::HighlightRange || mode_ == Mode::Select) && !navigator.isVertical()) {
    navigator.setRangeStopsAtPageEnd(highlightCanContinue_);
    if (continuingHighlight_) navigator.beginMultiSelectAt(0);
  }
  glossTracksCursor_ = gloss_ && glossCursorOut_;
  if (gloss_ && startEdge_ != 0 && !pointedAtWord) {
    HangTrace::mark(HangTrace::Loop, HangTrace::DwsEnterEdge);
    // A page turned forward starts on its first word, a title or section heading included.
    int start = startEdge_ > 0 ? navigator.firstInReadingOrder() : navigator.lastInReadingOrder();
    while (startEdge_ > 0 && start >= 0 && navigator.isSkippedAt(start)) start = navigator.readingNeighbor(start, true);
    while (startEdge_ < 0 && start >= 0 && navigator.isSkippedAt(start))
      start = navigator.readingNeighbor(start, false);
    start = skipCarriedWords(start, startEdge_ > 0);
    if (start >= 0) {
      navigator.selectFlatIndex(start);
    } else {
      // Nothing here the box stops on (a page of the other language): the reader turns on.
      passEmptyPage_ = true;
    }
  } else if (glossTracksCursor_ && !pointedAtWord) {
    // The memory is a character index, so it outlives a different merge of the same page.
    const int resume = glossResumeIdx_ >= 0 ? flatOfChar(glossResumeIdx_) : -1;
    const int start = resume >= 0 && navigator.getWordAt(resume) ? resume : findFirstBodyWord();
    if (start >= 0) navigator.selectFlatIndex(start);
  }
  if (gloss_) {
    SdDebugLog::log("DWS", "gloss start=%s point=(%d,%d) edge=%d memory=%d resumeChar=%d cursor=%d",
                    pointedAtWord                                              ? "pointed"
                    : startEdge_ != 0                                          ? "edge"
                    : !glossTracksCursor_                                      ? "band"
                    : glossResumeIdx_ >= 0 && flatOfChar(glossResumeIdx_) >= 0 ? "resume"
                                                                               : "first",
                    initialPointX_, initialPointY_, startEdge_, glossCursorOut_ != nullptr ? 1 : 0, glossResumeIdx_,
                    navigator.getCurrentFlatIndex());
  }
  maybeAutoSelectCardWord();
  // Pointed at a word of the book's other language: it has no gloss box, so its page opens at
  // once (from the first loop, once this screen is up) rather than on a second tap.
  pendingEnterLookup_ = gloss_ && pointedAtWord && mode_ == Mode::Dictionary && !navigator.isMultiSelecting() &&
                        isOtherLangWordAt(navigator.getCurrentFlatIndex());
  // words= is the page's selectable-token count, which is what extract/merge/load all scale
  // with — without it a slow entry cannot be told from a dense page.
  SdDebugLog::log("DWS",
                  "enter pre=%lums extract=%lums (count=%lu adv=%lu) merge=%lums load=%lums gloss=%lums total=%lums "
                  "words=%u free=%u minEver=%u",
                  tExtractStart - tEnter0, tExtract - tExtractStart, extractCountMs_, extractAdvanceMs_,
                  tMerge - tExtract, tLoad - tMerge, millis() - tLoad, millis() - tEnter0, wordCount,
                  static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMinFreeHeap()));
  if (passEmptyPage_) return;  // loop() hands the turn back before any paint
  if (mode_ == Mode::Select) {
    // The hold named no word (a margin, a gap): nothing to act on, back to the page.
    if (!pointedAtWord) {
      selectMissed_ = true;
      return;
    }
    selectHasDict_ = Dictionary::exists(cachePath.c_str());
    selectHoldCarried_ = true;
    selectFingerDown_.store(true);
    carriedWord_ = navigator.getCurrentFlatIndex();
    carriedSinceMs_ = millis() | 1;
    // A card's underline outranks a highlight under the same word: Remove then names the card.
    if (selectDeletable_) {
      entryCardWord_ = navigator.getCurrentFlatIndex();
      selectCardWord_ = entryCardWord_;
      cardMarkAt(selectCardWord_, &selectCardMark_, &selectCardHasMark_);
    } else {
      openSelectRangeAt(navigator.getCurrentFlatIndex());
    }
  }
  requestUpdate();
}

void DictionaryWordSelectActivity::onExit() {
  if (glossTracksCursor_) *glossCursorOut_ = charLoOf(navigator.getCurrentFlatIndex());
  controller.onExit();
  // Before the reader takes the heap back (~30 KB of dictionary caches). A scan that finished
  // has saved itself already; one cut short is simply not cached.
  scan_.reset();
  pendingScanWords_ = {};
  navigator.setKeptWords(nullptr, 0);
  grammarWords_ = {};
  grammarFlat_ = {};
  scanCompacted_ = false;
  dropNextPagePrescan();
  DictIndex::releaseCaches();
  DictIndex::setLowMemory(false);
  // Hand back the dictionary that was in force on entry, dropping any per-word one applied
  // here. After controller.onExit(), deliberately: that stops and joins the lookup task, which
  // is the condition setSessionDictPath requires (Dictionary.h:98-99).
  DictUtils::restoreSessionDict(enterSessionDict_, enterSessionDictWasPromotion_);
  // Hand the box's refresh residue to the screen that replaces us, where the collapse is hidden
  // inside a screen change instead of interrupting a scan.
  clearGlossGhostOnNextPaint();
  // The session's three dictionary handles (.idx, page index, .dict) live inside GlossState, so
  // this is their intended release point — DESTRUCTOR_CLOSES_FILE only covers locals at scope
  // exit, and HalFile's destructor takes the storage mutex before closing.
  gloss_.reset();
  // Definition-size font, released HERE rather than in DictionaryDefinitionActivity::onExit (see
  // its note). This screen outlives the definition viewer and its gloss box draws in that font,
  // so releasing it there meant re-loading it on every re-entry — 620ms steady state, 904ms
  // cold, about half the press-to-highlight wait. Releasing at this point keeps the reader
  // underneath free of the extra size, which is the invariant that regression was about.
  DictUtils::releaseDefinitionFont(renderer);
  Activity::onExit();
}

void DictionaryWordSelectActivity::prewarmHighlightGlyphs(int currIdx) {
  const auto* w = navigator.getWordAt(currIdx);
  if (!w) return;
  auto* fcm = renderer.getFontCacheManager();
  if (!fcm) return;
  fcm->prewarmCache(SETTINGS.getReaderFontId(), navigator.getDisplay(*w), styleToBitMask(w->style));
}

void DictionaryWordSelectActivity::prebuildAdvanceTable() {
  // Concatenate every word on the page and OR the style flags. ~2KB transient
  // string; freed on return. Matches the per-font scan buffers
  // FontCacheManager::PrewarmScope accumulates into.
  std::string pageText;
  pageText.reserve(2048);
  uint8_t pageStyleMask = 0;
  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* line = static_cast<const PageLine*>(element.get());
    const auto& block = line->getBlock();
    if (!block) continue;
    const uint16_t n = block->wordCount();
    for (uint16_t i = 0; i < n; i++) {
      pageText.append(block->wordText(i), block->wordTextLen(i));
      pageText.push_back(' ');
      pageStyleMask |= styleToBitMask(block->wordStyle(i));
    }
  }
  if (pageStyleMask == 0) pageStyleMask = styleToBitMask(EpdFontFamily::REGULAR);
  // The advance table persists across clearCache() (SdCardFont.h:201) so
  // this only pays the SD cost on the first entry; subsequent ones
  // amortize.
  renderer.ensureSdCardFontReady(SETTINGS.getReaderFontId(), pageText.c_str(), pageStyleMask);
}

void DictionaryWordSelectActivity::countTokens(size_t& outWords, size_t& outPoolBytes, size_t& outRows) const {
  outWords = 0;
  outPoolBytes = 0;
  outRows = 0;
  int16_t lastY = 0;
  bool haveRow = false;

  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* line = static_cast<const PageLine*>(element.get());
    const auto& block = line->getBlock();
    if (!block) continue;
    const uint16_t n = block->wordCount();
    for (uint16_t i = 0; i < n; i++) {
      const char* text = block->wordText(i);
      const size_t len = block->wordTextLen(i);
      bool isCjk = false;
      if (!PageTokens::isSelectable(text, len, isCjk)) continue;

      // Upper bound: a token with d dashes yields at most d + 1 parts, and their bytes sum
      // to at most len (the dash bytes themselves are dropped). Exact for the overwhelming
      // majority — the existing code notes dash-split words run ~0-2 per page — and erring
      // high only costs a few spare entries in a reservation, never a re-allocation.
      const size_t parts = PageTokens::countDashes(text, len) + 1;
      outWords += parts;
      outPoolBytes += len + parts;  // one NUL terminator per part

      // Mirrors organizeIntoRows' 2px Y tolerance so the row reserve is right too.
      const int16_t y = static_cast<int16_t>(line->yPos);
      if (!haveRow || std::abs(y - lastY) > 2) {
        outRows++;
        lastY = y;
        haveRow = true;
      }
    }
  }
}

uint8_t DictionaryWordSelectActivity::embeddedSizeIndex(const int fontId) {
  for (int i = 0; i < WordSelectNavigator::MAX_EMBEDDED; ++i) {
    if (embeddedFontIds_[i] == 0) embeddedFontIds_[i] = fontId;
    if (embeddedFontIds_[i] == fontId) return static_cast<uint8_t>(WordSelectNavigator::FIRST_EMBEDDED_INDEX + i);
  }
  return 0;  // more embedded fonts than indexes on one page: measured in the body font
}

void DictionaryWordSelectActivity::extractWords(std::vector<WordSelectNavigator::WordInfo>& words,
                                                std::vector<WordSelectNavigator::Row>& rows, std::string& textPool) {
  words.clear();
  rows.clear();
  std::fill(std::begin(embeddedFontIds_), std::end(embeddedFontIds_), 0);
  skipChars_[0] = {};
  skipCharCount_ = 0;
  orderCharCount_ = 0;
  rubyRowCount_ = 0;
  paraStartCount_ = 0;
  if (!punct_) punct_ = makeUniqueNoThrow<PunctGaps>();  // none on OOM: excerpts lose punctuation
  if (punct_) punct_->clear();
  if (ruby_) ruby_->clear();
  uint8_t gridCells[WordSelectNavigator::kMaxOrderRanges] = {};
  bool orderOverflow = false;
  bool anyGrid = false;
  // In a lookup the cursor passes over the lines a bilingual book sets in its other language,
  // unless the book names a dictionary for that language (Text panel, Other Language Dictionary)
  // and the gloss box is off.
  const bool lookupMode = mode_ == Mode::Dictionary;
  // The gloss walk passes over them either way; with that dictionary set a tap still reaches them.
  const bool skipOtherLang = lookupMode && (Dictionary::bookOtherDict()[0] == '\0' || SETTINGS.getReaderInlineGloss());

  // Count first, then make exactly one allocation each. The flat word array has to land in
  // ONE contiguous block, and CJK layout tokenises per *character* (ParsedText.cpp:399-423),
  // so a Chinese page produces ~400 entries where English produces ~60. Letting the vector
  // reach that by doubling asks for 8192 bytes at the 256-entry step — and std::vector's
  // growth routes to a THROWING operator new, which abort()s under -fno-exceptions instead
  // of returning null. That is the reported crash: 8192 wanted against a 7412-byte largest
  // free block, from a Chinese book's dictionary lookup.
  size_t wantWords = 0, wantPoolBytes = 0, wantRows = 0;
  const unsigned long tStart = millis();
  countTokens(wantWords, wantPoolBytes, wantRows);
  extractCountMs_ = millis() - tStart;

  if (wantWords > 0) {
    // Probe the block before reserving. reserve() itself cannot fail safely here, so the
    // check has to happen first — the same idiom, for the same reason, as
    // FontCacheManager.cpp:105-109 and KOReaderSyncClient.cpp:528-537. Headroom covers the
    // rows array, the pool, and the per-token std::string temporaries below.
    constexpr size_t kExtractHeadroom = 4096;
    const size_t wordBytes = wantWords * sizeof(WordSelectNavigator::WordInfo);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < wordBytes + kExtractHeadroom) {
      // Degrade rather than abort: onEnter() loads an empty navigator, render() draws the
      // empty state and loop() lets Back out (see the navigator.isEmpty() branch below).
      LOG_ERR("DWS", "Word list too large for heap: need %u+%u, largest %u - selection disabled", (unsigned)wordBytes,
              (unsigned)kExtractHeadroom, (unsigned)largest);
      return;
    }
    words.reserve(wantWords);
    rows.reserve(wantRows);
    // Reserve the pool exactly too, so TextPool::append's +256 linear growth — which also
    // routes to the aborting operator new — never fires. The slack absorbs the merged
    // lookup strings mergeHyphenatedWords appends afterwards (at most one per row).
    constexpr size_t kPoolSlack = 256;
    textPool.reserve(wantPoolBytes + kPoolSlack);
    if (scan_ && !reserveNoThrow(tokenCells_, wantWords)) {
      LOG_ERR("DWS", "OOM: token cells; per-character selection");
      scan_.reset();
    }
  }

  // Populate the SD font's advance table once so every getTextAdvanceX call
  // below takes the fast in-RAM path.
  const unsigned long tAdv = millis();
  prebuildAdvanceTable();
  extractAdvanceMs_ = millis() - tAdv;

  // Fallback used by blocks where we can't derive a per-line gap
  // (single-word blocks, degenerate first-word measurements).
  const int16_t naturalSpaceWidth =
      static_cast<int16_t>(renderer.getTextAdvanceX(SETTINGS.getReaderFontId(), " ", EpdFontFamily::REGULAR));

  // Line count and codepoint position, as WordSelectionScan::initFromPage numbers the page.
  uint16_t lineIndex = 0;
  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* line = static_cast<const PageLine*>(element.get());
    const auto& block = line->getBlock();
    if (!block) continue;
    const uint16_t scanLine = lineIndex++;
    uint16_t scanOrdinal = 0;
    const size_t lineFirstWord = words.size();
    const bool skipLine = skipOtherLang && block->getBlockStyle().otherLang;
    const int8_t tracking = block->getBlockStyle().characterSpacing;
    // A line the book sized apart (a heading) is measured in its own font.
    const int lineFont = block->blockFontId(SETTINGS.getReaderFontId());
    const bool sizedLine = lineFont != SETTINGS.getReaderFontId();
    const uint8_t lineFontPt = sizedLine ? block->getBlockStyle().fontPt : 0;
    const uint8_t lineSizeIndex = sizedLine && block->getBlockStyle().embeddedFamily != 0
                                      ? embeddedSizeIndex(lineFont)
                                      : WordSelectNavigator::sizeIndexForPt(SETTINGS.getReaderFontId(), lineFontPt);
    const int16_t lineSpaceWidth =
        sizedLine ? static_cast<int16_t>(renderer.getTextAdvanceX(lineFont, " ", EpdFontFamily::REGULAR))
                  : naturalSpaceWidth;

    // Flat per-word storage (TextBlock stores words back-to-back in a single
    // NUL-terminated arena; wordText(i) is a stable const char*, wordTextLen(i)
    // its byte length excluding the NUL).
    const uint16_t blockWordCount = block->wordCount();

    // Per-line gap = xPos[1] - xPos[0] - firstWordWidth. Justified blocks
    // stretch the gap (ParsedText.cpp:514-553 adds justifyExtra), so a
    // global space-width can't be reused — we measure per-block.
    int16_t lineGapWidth = lineSpaceWidth;
    if (blockWordCount >= 2 && block->wordTextLen(0) > 0) {
      const EpdFontFamily::Style firstStyle = block->wordStyle(0);
      const std::string firstWord(block->wordText(0), block->wordTextLen(0));
      const int16_t firstWidth = PageTokens::measureAdvance(renderer, lineFont, firstWord, firstStyle, tracking);
      const int16_t derivedGap = static_cast<int16_t>(block->wordXpos(1) - block->wordXpos(0) - firstWidth);
      // When wordList[1] is a continuation (attached punctuation etc., ParsedText.cpp:537-544)
      // the layout inserts no inter-word gap, so derivedGap collapses to the kerning offset
      // (~1-3 px). Real gaps are always >= getSpaceAdvance(...), so a half-space threshold
      // cleanly separates a real gap from a continuation kerning without needing Block to
      // expose continuesVec. Without the threshold, an undersized lineGapWidth propagates as
      // a per-word width overestimate (~4-6 px) — the highlight rectangle bleeds past the
      // word into the inter-word space.
      if (derivedGap > lineSpaceWidth / 2) lineGapWidth = derivedGap;
    }

    // Ruby-annotated lines shift their base text down by half an ascender (see
    // TextBlock::getRubyShift). Move the tap targets in lockstep so the selection
    // boxes stay aligned with the rendered word positions.
    const int rubyShift = block->getRubyShift(renderer.getFontAscenderSize(lineFont));
    if (rubyShift > 0 && rubyRowCount_ < kMaxRubyRows) {
      rubyRows_[rubyRowCount_++] = {static_cast<int16_t>(line->yPos + marginTop + rubyShift),
                                    static_cast<uint8_t>(std::min(rubyShift, 255))};
    }

    for (uint16_t wIdx = 0; wIdx < blockWordCount; wIdx++) {
      int16_t screenX = line->xPos + block->wordXpos(wIdx) + marginLeft;
      int16_t screenY = line->yPos + marginTop + rubyShift;
      const EpdFontFamily::Style wordStyle = block->wordStyle(wIdx);

      // Skip tokens with no letter or digit (bullets, punctuation, etc.).
      // This was a bare std::isalnum byte scan, which rejects every byte >= 0x80 and so
      // dropped wholly non-ASCII tokens ("中", "漢字") — leaving CJK pages with no
      // selectable words at all and no cursor. The CJK clause is strictly additive: a
      // Latin token carries no CJK codepoint, so its verdict — and therefore every
      // word's flat index, which the bookmark store persists as a highlight anchor —
      // is unchanged. Cf. Dictionary.cpp:22, the same byte-vs-codepoint fix on the
      // lookup side.
      //
      // Tested before the std::string is built, so rejected tokens cost no allocation —
      // and via the same helper countTokens() used, so the reserve above cannot drift
      // out of step with what actually gets pushed.
      const uint16_t wordOrdinal = scanOrdinal;
      scanOrdinal += scanCodepoints(block->wordText(wIdx), block->wordTextLen(wIdx));
      bool isCjkToken = false;
      if (!PageTokens::isSelectable(block->wordText(wIdx), block->wordTextLen(wIdx), isCjkToken)) {
        if (punct_) punct_->add(static_cast<int>(words.size()), block->wordText(wIdx), block->wordTextLen(wIdx));
        continue;
      }
      // Page composition, reported in the gloss timing lines: CJK pages are the expensive case
      // (one token per character, so the most cursor stops and the coldest glyphs), and the
      // numbers are unreadable without knowing which kind of page produced them. Free here —
      // the tokeniser has just decided both facts — where a separate pass would re-walk every
      // token's codepoints.
      selectableTokenCount_++;
      if (isCjkToken) cjkTokenCount_++;
      const std::string wordText(block->wordText(wIdx), block->wordTextLen(wIdx));

      // En/em-dash split. The rule lives in PageTokenScan.h because the reader's quote
      // underline has to resolve stored word indices against this same numbering. A stack
      // array, not a vector: this runs per token, and the reserve(4) it replaces was one heap
      // block per word on the page.
      PageTokens::Part parts[PageTokens::kMaxTokenParts];
      const size_t partCount =
          PageTokens::collectParts(wordText.data(), wordText.size(), parts, PageTokens::kMaxTokenParts);
      const bool unsplit = partCount == 1 && parts[0].start == 0 && parts[0].end == wordText.size();

      if (unsplit) {
        // width = (xPos[i+1] - xPos[i]) - lineGapWidth, which is the layout's
        // xpos diff with the trailing inter-word gap removed. Punctuation
        // tokens skipped above kept their xpos entries as boundary markers,
        // so this works regardless of what the next token is.
        // Last word per block has no next xpos; fall back to direct
        // measurement. Clamp to 1 to guard pathological cases (continuation
        // negative kerning, short words where the entire xpos diff is the
        // gap).
        int16_t wordWidth;
        if (isCjkToken) {
          // The xpos-diff derivation below assumes an inter-word gap that CJK does not
          // have: layout adds nothing to totalNaturalGaps for a noSpaceBefore token
          // (ParsedText.cpp:1207-1210), so lineGapWidth falls back to a full space width
          // and the highlight box comes out a space too narrow. A justified CJK line
          // additionally carries a variable justifyExtra in that diff, which must not
          // land inside the box either. Measuring is exact and costs nothing here — CJK
          // tokens are single characters and prebuildAdvanceTable() already made this an
          // in-RAM advance-table hit.
          wordWidth = PageTokens::measureAdvance(renderer, lineFont, wordText, wordStyle, tracking);
        } else if (wIdx + 1 < blockWordCount && block->focusBoundary(wIdx) > 0) {
          // A Focus Reading word draws a bold prefix that a plain measure undercounts, so it
          // keeps the layout's xpos diff with the trailing gap removed.
          const int16_t raw = static_cast<int16_t>(block->wordXpos(wIdx + 1) - block->wordXpos(wIdx));
          wordWidth = std::max(static_cast<int16_t>(1), static_cast<int16_t>(raw - lineGapWidth));
        } else {
          // Measured rather than xpos diff minus lineGapWidth: each layout gap carries the kerning
          // against both flanking letters and the left word's style, so the first pair's gap is a
          // pixel or two off for many words, which clipped the band's right edge. Capped at the
          // distance to the next token so the band never runs into it.
          wordWidth = PageTokens::measureAdvance(renderer, lineFont, wordText, wordStyle, tracking);
          if (wIdx + 1 < blockWordCount) {
            const int16_t raw = static_cast<int16_t>(block->wordXpos(wIdx + 1) - block->wordXpos(wIdx));
            wordWidth = std::max(static_cast<int16_t>(1), std::min(wordWidth, raw));
          }
        }
        // The book's furigana over this token, for a flashcard excerpt.
        if (const auto& rubies = block->getRubyTexts(); !rubies.empty()) {
          const bool continues = (static_cast<uint8_t>(wordStyle) & EpdFontFamily::RUBY_CONTINUE) != 0;
          const std::string_view reading = wIdx < rubies.size() ? std::string_view(rubies[wIdx]) : std::string_view{};
          if (continues || !reading.empty()) {
            if (!ruby_) ruby_ = makeUniqueNoThrow<RubyNotes>();  // none on OOM: no furigana on the card
            if (ruby_) ruby_->add(static_cast<int>(words.size()), reading.data(), reading.size(), continues);
          }
        }
        {
          uint16_t off = WordSelectNavigator::poolAppend(textPool, wordText.c_str(), wordText.size());
          WordSelectNavigator::WordInfo wi;
          wi.textOffset = off;
          wi.textLen = static_cast<uint16_t>(wordText.size());
          wi.lookupOffset = off;
          wi.lookupLen = wi.textLen;
          wi.screenX = screenX;
          wi.screenY = screenY;
          wi.width = wordWidth;
          wi.style = wordStyle;
          wi.sizeIndex = lineSizeIndex;
          if (!isCjkToken) {
            wi.padX = WordSelectNavigator::bandPadX(lineGapWidth);
            wi.inkCentred = true;
          }
          words.push_back(wi);
          if (scan_) {
            tokenCells_.push_back(
                {scanLine, wordOrdinal,
                 static_cast<uint8_t>(std::min<uint16_t>(255, scanCodepoints(wordText.data(), wordText.size())))});
          }
        }
      } else {
        for (size_t si = 0; si < partCount; si++) {
          const size_t start = parts[si].start;
          // The dash (or other text) between parts, for a flashcard excerpt.
          const size_t prevEnd = si == 0 ? 0 : parts[si - 1].end;
          if (punct_ && start > prevEnd) {
            punct_->add(static_cast<int>(words.size()), wordText.data() + prevEnd, start - prevEnd);
          }
          std::string part = wordText.substr(start, parts[si].end - start);
          std::string prefix = wordText.substr(0, start);
          // Dash-split words are rare (~0-2 per page); per-part measurement
          // is fine here. Soft-hyphen stripping matches the rest of
          // extractWords and matches layout's preprocessor.
          int16_t offsetX =
              prefix.empty() ? 0 : PageTokens::measureAdvance(renderer, lineFont, prefix, wordStyle, tracking);
          int16_t partWidth = PageTokens::measureAdvance(renderer, lineFont, part, wordStyle, tracking);
          {
            uint16_t off = WordSelectNavigator::poolAppend(textPool, part.c_str(), part.size());
            WordSelectNavigator::WordInfo wi;
            wi.textOffset = off;
            wi.textLen = static_cast<uint16_t>(part.size());
            wi.lookupOffset = off;
            wi.lookupLen = wi.textLen;
            wi.screenX = static_cast<int16_t>(screenX + offsetX);
            wi.screenY = screenY;
            wi.width = partWidth;
            wi.style = wordStyle;
            wi.sizeIndex = lineSizeIndex;
            wi.sizeIndex = lineSizeIndex;
            words.push_back(wi);
            if (scan_) {
              tokenCells_.push_back(
                  {scanLine, static_cast<uint16_t>(wordOrdinal + scanCodepoints(prefix.data(), prefix.size())),
                   static_cast<uint8_t>(std::min<uint16_t>(255, scanCodepoints(part.data(), part.size())))});
            }
          }
        }
        const size_t tail = partCount > 0 ? parts[partCount - 1].end : 0;
        if (punct_ && tail < wordText.size()) {
          punct_->add(static_cast<int>(words.size()), wordText.data() + tail, wordText.size() - tail);
        }
      }
    }
    if (block->isParagraphStart() && words.size() > lineFirstWord && paraStartCount_ < kMaxParaRows) {
      paraStarts_[paraStartCount_++] = {static_cast<int16_t>(lineFirstWord),
                                        block->isLangOther() || block->getBlockStyle().otherLang};
    }
    if (words.size() > lineFirstWord) {
      if (orderCharCount_ < WordSelectNavigator::kMaxOrderRanges) {
        gridCells[orderCharCount_] = block->getBlockStyle().gridCell;
        orderChars_[orderCharCount_++] = {static_cast<int16_t>(lineFirstWord), static_cast<int16_t>(words.size())};
        anyGrid = anyGrid || block->getBlockStyle().gridCell != 0;
      } else {
        orderOverflow = true;
      }
    }
    if (skipLine && words.size() > lineFirstWord) {
      const auto lo = static_cast<int16_t>(lineFirstWord);
      const auto hi = static_cast<int16_t>(words.size());
      if (skipCharCount_ > 0 && skipChars_[skipCharCount_ - 1].hi == lo) {
        skipChars_[skipCharCount_ - 1].hi = hi;  // the next line of the same run
      } else if (skipCharCount_ < WordSelectNavigator::kMaxSkipRanges) {
        skipChars_[skipCharCount_++] = {lo, hi};
      }
    }
  }

  // A grid table row's lines are stored line by line across its columns; a lookup reads each
  // column to its end first. Highlights keep the stored order their anchors count in.
  if (!lookupMode || !anyGrid || orderOverflow) {
    orderCharCount_ = 0;
  } else {
    for (uint8_t i = 0; i < orderCharCount_;) {
      uint8_t end = i + 1;
      const uint8_t rowBit = gridCells[i] & BlockStyle::GRID_ROW_BIT;
      while (gridCells[i] != 0 && end < orderCharCount_ && gridCells[end] != 0 &&
             (gridCells[end] & BlockStyle::GRID_ROW_BIT) == rowBit) {
        end++;
      }
      // Stable insertion sort of the row's lines by column.
      for (uint8_t j = i + 1; j < end; ++j) {
        const auto range = orderChars_[j];
        const uint8_t cell = gridCells[j];
        uint8_t k = j;
        while (k > i && (gridCells[k - 1] & ~BlockStyle::GRID_ROW_BIT) > (cell & ~BlockStyle::GRID_ROW_BIT)) {
          orderChars_[k] = orderChars_[k - 1];
          gridCells[k] = gridCells[k - 1];
          k--;
        }
        orderChars_[k] = range;
        gridCells[k] = cell;
      }
      i = end;
    }
  }

  WordSelectNavigator::organizeIntoRows(words, rows);
}

void DictionaryWordSelectActivity::applyNavRanges() {
  WordSelectNavigator::Range flat[WordSelectNavigator::kMaxSkipRanges];
  uint8_t count = 0;
  for (uint8_t i = 0; i < skipCharCount_; ++i) {
    const int lo = flatOfChar(skipChars_[i].lo);
    const int last = flatOfChar(skipChars_[i].hi - 1);
    if (lo < 0 || last < lo) continue;
    flat[count++] = {static_cast<int16_t>(lo), static_cast<int16_t>(last + 1)};
  }
  navigator.setSkipRanges(flat, count);

  // A word merged across a line break belongs to the line it starts on.
  WordSelectNavigator::Range order[WordSelectNavigator::kMaxOrderRanges];
  for (uint8_t i = 0; i < orderCharCount_; ++i) {
    int lo = flatOfChar(orderChars_[i].lo);
    if (lo >= 0 && charLoOf(lo) < orderChars_[i].lo) lo++;
    const int hi = flatOfChar(orderChars_[i].hi - 1) + 1;
    order[i] = lo >= 0 && hi > lo ? WordSelectNavigator::Range{static_cast<int16_t>(lo), static_cast<int16_t>(hi)}
                                  : WordSelectNavigator::Range{0, 0};
  }
  navigator.setReadingOrder(order, orderCharCount_);
}

int DictionaryWordSelectActivity::findFirstBodyWord() const {
  if (!page) return navigator.isEmpty() ? -1 : 0;  // vertical: the first column's head
  for (const auto& element : page->elements) {
    if (element->getTag() != TAG_PageLine) continue;
    const auto* line = static_cast<const PageLine*>(element.get());
    const auto& block = line->getBlock();
    if (!block) continue;
    const int rubyAscender = renderer.getFontAscenderSize(block->blockFontId(SETTINGS.getReaderFontId()));
    // A title is centred (the header default, ChapterHtmlSlimParser.cpp:1559) or wholly bold.
    bool anySelectable = false;
    bool allBold = true;
    for (uint16_t i = 0; i < block->wordCount(); i++) {
      bool isCjk = false;
      if (!PageTokens::isSelectable(block->wordText(i), block->wordTextLen(i), isCjk)) continue;
      anySelectable = true;
      if ((block->wordStyle(i) & EpdFontFamily::BOLD) == 0) allBold = false;
    }
    if (!anySelectable || allBold || block->getBlockStyle().alignment == CssTextAlign::Center) continue;
    if (mode_ == Mode::Dictionary && block->getBlockStyle().otherLang) continue;
    // Same screen-space y extractWords gives this line's words.
    const int y = line->yPos + marginTop + block->getRubyShift(rubyAscender);
    for (int i = 0;; i++) {
      const auto* w = navigator.getWordAt(i);
      if (!w) return -1;
      if (std::abs(w->screenY - y) <= 2 && !navigator.isSkippedAt(i)) return i;
    }
  }
  return -1;
}

void DictionaryWordSelectActivity::lookupSelectedWord() {
  // The page-end word the gloss box resolved with the next page's text looks that form up.
  if (pageEndIdx_ >= 0 && navigator.getCurrentFlatIndex() == pageEndIdx_ && !pageEndForm_.empty()) {
    controller.lookupOrPopup(pageEndForm_);
    return;
  }
  controller.lookupSelected(navigator);
}

namespace {
// は が を に へ の と も で や か on their own: a page opening on one is the particle, not the tail
// of the previous page's word (今日|は is "today" + topic, not 今日は "hello").
bool isLoneParticle(const std::string& token) {
  static constexpr const char* kParticles[] = {"\xE3\x81\xAF", "\xE3\x81\x8C", "\xE3\x82\x92", "\xE3\x81\xAB",
                                               "\xE3\x81\xB8", "\xE3\x81\xAE", "\xE3\x81\xA8", "\xE3\x82\x82",
                                               "\xE3\x81\xA7", "\xE3\x82\x84", "\xE3\x81\x8B"};
  for (const char* p : kParticles) {
    if (token == p) return true;
  }
  return false;
}

// A Chinese function character on its own (了 的 地 得 着 过 吗 呢 吧 啊 么 是 在 和 与 也 都 就 而): at
// a page edge it is the particle, not half a word (学会了|解决 is not 了解 "to understand").
bool isLoneChineseFunctionChar(const uint32_t cp) {
  static constexpr uint32_t kFunction[] = {0x4E86, 0x7684, 0x5730, 0x5F97, 0x7740, 0x8FC7, 0x5417,
                                           0x5462, 0x5427, 0x554A, 0x4E48, 0x662F, 0x5728, 0x548C,
                                           0x4E0E, 0x4E5F, 0x90FD, 0x5C31, 0x800C};
  for (const uint32_t f : kFunction) {
    if (cp == f) return true;
  }
  return false;
}

// A character a Japanese word is made of: kana, ー, 々, kanji. Punctuation and spaces end a run.
bool isJaWordCp(const uint32_t cp) {
  return (cp >= 0x3041 && cp <= 0x30FA) || cp == 0x30FC || cp == 0x3005 || (cp >= 0x3400 && cp <= 0x4DBF) ||
         (cp >= 0x4E00 && cp <= 0x9FFF);
}
}  // namespace

bool DictionaryWordSelectActivity::edgeJoinFirst(const bool atStart, const std::string& token) const {
  // Whether a page-edge word tries the join across the edge BEFORE its own entry, which a cut-off
  // half usually has too (流 "exile" of 流|れ星, た of 怒鳴っ|た). Otherwise the join is only the
  // fallback for a miss. Chinese: always (words are found by longest match). Japanese: where the
  // script says the word runs on -- kanji then kana (okurigana), katakana then katakana, kanji then
  // kanji -- and never onto a lone particle (今日|は).
  const uint8_t lang = Dictionary::bookLang();
  if (lang == static_cast<uint8_t>(DictLang::Chinese)) return true;
  if (lang != static_cast<uint8_t>(DictLang::Japanese) || token.empty()) return false;
  const auto isKanji = [](const uint32_t cp) {
    return cp == 0x3005 || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF);
  };
  const auto isKata = [](const uint32_t cp) { return (cp >= 0x30A1 && cp <= 0x30FA) || cp == 0x30FC; };
  const auto isHira = [](const uint32_t cp) { return cp >= 0x3041 && cp <= 0x3096; };
  // `before` ends the first half of the word, `after` opens the second.
  uint32_t before = 0;
  uint32_t after = 0;
  std::string afterText;
  if (atStart) {
    if (prevPageEnd_.empty()) return false;
    before = utf8LastCodepoint(prevPageEnd_);
    after = utf8FirstCodepoint(token.c_str());
    afterText = token;
  } else {
    if (nextPageTail_.empty()) return false;
    before = utf8LastCodepoint(token);
    after = utf8FirstCodepoint(nextPageTail_.c_str());
    const auto* p = reinterpret_cast<const unsigned char*>(nextPageTail_.c_str());
    utf8NextCodepoint(&p);
    afterText.assign(nextPageTail_.c_str(), reinterpret_cast<const char*>(p) - nextPageTail_.c_str());
  }
  if (isHira(after) && isLoneParticle(afterText)) return false;
  if (isKata(before)) return isKata(after);
  if (isKanji(before)) return isHira(after) || isKanji(after);
  // Kana then kana (っ|た, 思いっき|り): the page opens mid-word on kana.
  return isHira(before) && isHira(after) && atStart && !isLoneParticle(afterText);
}

std::string DictionaryWordSelectActivity::listedKatakanaJoin(const std::string& run, const int minChars) {
  if (!edgeKataLoaded_) {
    edgeKataLoaded_ = true;
    BookKatakanaWords::load(bookPath_, edgeKataKeys_);
  }
  if (edgeKataKeys_.empty() || run.empty()) return {};
  int chars = 0;
  for (const auto* p = reinterpret_cast<const unsigned char*>(run.c_str()); utf8NextCodepoint(&p) != 0;) chars++;
  // The run is katakana only, so a word ending inside it (ダーズ of ダーズリー) is not the word.
  for (int span = RubyGlossary::longestKeyAt(edgeKataKeys_, run, chars); span >= minChars && span >= 2;
       span = RubyGlossary::longestKeyAt(edgeKataKeys_, run, span - 1)) {
    if (span == chars) return run;
  }
  return {};
}

size_t DictionaryWordSelectActivity::readListedWord(const std::string& word) {
  size_t n = DictGloss::readEntry(glossCtx(), glossDictFile(), word.c_str(), gloss_->raw, sizeof(gloss_->raw));
  if (n == 0 && !gloss_->useAlt && SETTINGS.dictFallbackGroup) n = readGlossFallback(word);
  SdDebugLog::log("DWS", "edge listed word '%s' n=%u", word.c_str(), static_cast<unsigned>(n));
  return n;
}

bool DictionaryWordSelectActivity::isOtherLangWordAt(const int idx) const {
  if (Dictionary::bookOtherDict()[0] == '\0') return false;
  const auto* w = navigator.getWordAt(idx);
  return w && Dictionary::otherDictFor(Dictionary::cleanWord(navigator.getLookup(*w)).c_str()) != nullptr;
}

int DictionaryWordSelectActivity::skipCarriedWords(const int edgeIdx, const bool forward) const {
  if (edgeIdx < 0 || startSkip_ == 0) return edgeIdx;
  // Whole words only: a word the joined gloss covered in part is landed on, never passed.
  int covered = 0;
  int idx = edgeIdx;
  while (idx >= 0) {
    const auto* w = navigator.getWordAt(idx);
    if (!w) break;
    const int chars = utf8CodepointCount(navigator.getLookup(*w));
    if (chars == 0 || covered + chars > startSkip_) break;
    covered += chars;
    int next = navigator.readingNeighbor(idx, forward);
    while (next >= 0 && navigator.isSkippedAt(next)) next = navigator.readingNeighbor(next, forward);
    if (next < 0) return edgeIdx;  // the whole page was the carried word: stay on the edge
    idx = next;
    if (covered == startSkip_) return idx;
  }
  return idx;
}

size_t DictionaryWordSelectActivity::resolvePageStartWord(const int currIdx, const std::string& token,
                                                          std::string& form) {
  // The page's first word in READING order: on a vertical page or one with an out-of-order line
  // that is not necessarily flat index 0.
  edgeCarry_ = 0;
  if (!gloss_ || token.empty() || currIdx != navigator.firstInReadingOrder()) return 0;
  // Trace: what the join had to work with (the previous page's end arrives from the reader).
  SdDebugLog::log("DWS", "page-start join prev='%s' token='%s'", prevPageEnd_.c_str(), token.c_str());
  if (prevPageEnd_.empty()) return 0;
  if (!isJaWordCp(utf8FirstCodepoint(token.c_str()))) return 0;
  // Where on the previous page the word may start, as byte offsets into prevPageEnd_: the trailing
  // katakana run (ヒソ), the last kanji run with its kana tail (怒鳴っ, 通), and the kanji run before
  // that when only kana separate them (立ち止). Longest first. Every other start is a different
  // word, and each one tried is up to eight SD probes.
  constexpr int kMaxEnd = 12;
  uint32_t cps[kMaxEnd];
  size_t offs[kMaxEnd];
  int count = 0;
  for (const auto* p = reinterpret_cast<const unsigned char*>(prevPageEnd_.c_str()); count < kMaxEnd;) {
    const auto* before = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    offs[count] = static_cast<size_t>(reinterpret_cast<const char*>(before) - prevPageEnd_.c_str());
    cps[count++] = cp;
  }
  const auto isKanji = [](const uint32_t cp) {
    return cp == 0x3005 || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF);
  };
  const auto isKata = [](const uint32_t cp) { return (cp >= 0x30A1 && cp <= 0x30FA) || cp == 0x30FC; };
  const auto isHira = [](const uint32_t cp) { return cp >= 0x3041 && cp <= 0x3096; };
  size_t starts[4];
  int startCp[4] = {};  // index into cps of each start (Chinese only)
  int run = 0;
  if (Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Chinese)) {
    // Chinese: no kana to mark a word's start, so the last 3..1 hanzi, longest first.
    int i = count;
    while (i > 0 && isKanji(cps[i - 1]) && count - (i - 1) <= 3) i--;
    for (int j = i; j < count; j++) {
      if (j == count - 1 && isLoneChineseFunctionChar(cps[j])) continue;  // 的|人 is not a join
      startCp[run] = j;
      starts[run++] = offs[j];
    }
    // Nor a page opening on one: 了 of 了解 only rarely starts a page, the particle often does.
    const auto* tp = reinterpret_cast<const unsigned char*>(token.c_str());
    const uint32_t only = utf8NextCodepoint(&tp);
    if (*tp == '\0' && isLoneChineseFunctionChar(only)) run = 0;
  } else if (count > 0 && isJaWordCp(cps[count - 1])) {
    int i = count - 1;
    if (isKata(cps[i])) {
      while (i > 0 && isKata(cps[i - 1])) i--;
      starts[run++] = offs[i];
    } else {
      while (i >= 0 && isHira(cps[i])) i--;  // the kana tail (っ of 怒鳴っ)
      if (i >= 0 && isKanji(cps[i])) {
        while (i > 0 && isKanji(cps[i - 1])) i--;
        const int last = i;
        int j = i - 1;
        while (j >= 0 && isHira(cps[j])) j--;  // ち of 立ち止
        if (j >= 0 && j < last - 1 && isKanji(cps[j])) {
          while (j > 0 && isKanji(cps[j - 1])) j--;
          starts[run++] = offs[j];
        }
        starts[run++] = offs[last];
      }
    }
  }
  if (run == 0) return 0;
  // This page's opening run: the token, then the words after it, up to 8 characters (3 in Chinese,
  // whose words are short and whose misses cost a widened index scan each: 动 took 628 ms at 8).
  const bool chinese = Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Chinese);
  const int kMaxHead = chinese ? 3 : 8;
  std::string head;
  size_t headEnds[8];
  int headChars = 0;
  int tokenChars = 0;
  for (int wi = currIdx; wi >= 0 && headChars < kMaxHead; wi = navigator.readingNeighbor(wi, true)) {
    const auto* w = navigator.getWordAt(wi);
    if (!w) break;
    const std::string part = wi == currIdx ? token : std::string(navigator.getLookup(*w));
    const auto* p = reinterpret_cast<const unsigned char*>(part.c_str());
    bool stop = false;
    while (headChars < kMaxHead) {
      const auto* before = p;
      const uint32_t cp = utf8NextCodepoint(&p);
      if (cp == 0) break;
      if (!isJaWordCp(cp)) {
        stop = true;
        break;
      }
      head.append(reinterpret_cast<const char*>(before), static_cast<size_t>(p - before));
      headEnds[headChars++] = head.size();
    }
    if (wi == currIdx) tokenChars = headChars;
    if (stop || tokenChars == 0) break;
  }
  if (tokenChars == 0) return 0;
  // A katakana run across the edge that the book's list names (ダー|ズリー): the list knows names
  // the dictionary lacks, so it is asked first and settles the word even without an entry.
  if (!chinese && isKata(cps[count - 1]) && isKata(utf8FirstCodepoint(token.c_str()))) {
    std::string run = prevPageEnd_.substr(starts[0]);
    int prefixChars = 0;
    for (const auto* p = reinterpret_cast<const unsigned char*>(run.c_str()); utf8NextCodepoint(&p) != 0;) {
      prefixChars++;
    }
    for (const auto* p = reinterpret_cast<const unsigned char*>(head.c_str());;) {
      const auto* before = p;
      const uint32_t cp = utf8NextCodepoint(&p);
      if (cp == 0 || !isKata(cp)) break;
      run.append(reinterpret_cast<const char*>(before), static_cast<size_t>(p - before));
    }
    const std::string word = listedKatakanaJoin(run, prefixChars + 1);
    if (!word.empty()) {
      form = word;
      edgeCarryIdx_ = currIdx;
      edgeCarry_ = static_cast<uint8_t>(std::min(prefixChars, 255));
      return readListedWord(word);
    }
  }
  // Longest join first: previous k characters + this page's first m (m never short of the token).
  // Exact entries, then the dictionary forms of the join that ends on the token or the whole head.
  const int kMaxProbes = chinese ? 9 : 24;
  int probes = 0;
  std::string held;
  uint8_t heldCarry = 0;
  int prefixCarry = 0;
  const auto probe = [&](const std::string& text) -> size_t {
    probes++;
    size_t n = DictGloss::readEntry(glossCtx(), glossDictFile(), text.c_str(), gloss_->raw, sizeof(gloss_->raw));
    if (n > 0 && DictGloss::kanaTokenHitKanjiWord(text.c_str(), gloss_->raw)) {
      if (held.empty()) {
        held = text;
        heldCarry = static_cast<uint8_t>(prefixCarry);
      }
      n = 0;
    }
    return n;
  };
  // Chinese: a borrowed prefix that ends a word already whole on the previous page stays there
  // (时间|隔 is 时间 + 隔, not 间隔). Asked only once a join hit, so it costs one read; a miss puts the
  // join's entry back in the buffer the check borrowed.
  const auto ownedByPrevWord = [&](const int k, const std::string& joined, size_t& n) {
    const int idx = startCp[k];
    if (!chinese || idx <= 0 || !isKanji(cps[idx - 1])) return false;
    const std::string whole = prevPageEnd_.substr(offs[idx - 1]);
    probes++;
    if (DictGloss::readEntry(glossCtx(), glossDictFile(), whole.c_str(), gloss_->raw, sizeof(gloss_->raw)) > 0) {
      SdDebugLog::log("DWS", "page-start join '%s' refused: '%s' is a word", joined.c_str(), whole.c_str());
      return true;
    }
    n = DictGloss::readEntry(glossCtx(), glossDictFile(), joined.c_str(), gloss_->raw, sizeof(gloss_->raw));
    return false;
  };
  // Each join, longest first, exact and then its dictionary forms (通り過ぎよう -> 通り過ぎる before
  // the shorter 通り), a few forms each: the right one is nearly always among the first.
  constexpr int kFormsPerJoin = 4;
  for (int k = 0; k < run && probes < kMaxProbes; k++) {
    const std::string prefix = prevPageEnd_.substr(starts[k]);
    prefixCarry = std::min(utf8CodepointCount(prefix.c_str()), 255);
    for (int m = headChars; m >= tokenChars && probes < kMaxProbes; m--) {
      const std::string joined = prefix + head.substr(0, headEnds[m - 1]);
      size_t n = probe(joined);
      if (n > 0 && ownedByPrevWord(k, joined, n)) break;
      if (n > 0) {
        form = joined;
        edgeCarryIdx_ = currIdx;
        edgeCarry_ = static_cast<uint8_t>(prefixCarry);
        return n;
      }
      const uint32_t last = utf8LastCodepoint(joined);
      if (last < 0x3041 || last > 0x309F) continue;
      int tried = 0;
      for (const auto& c : Deinflector::deinflect(joined)) {
        if (c.text == joined) continue;
        if (probes >= kMaxProbes || tried++ >= kFormsPerJoin) break;
        n = probe(c.text);
        if (n > 0) {
          form = c.text;
          edgeCarryIdx_ = currIdx;
          edgeCarry_ = static_cast<uint8_t>(prefixCarry);
          return n;
        }
      }
    }
  }
  if (!held.empty()) {
    const size_t n = DictGloss::readEntry(glossCtx(), glossDictFile(), held.c_str(), gloss_->raw, sizeof(gloss_->raw));
    if (n > 0) {
      form = held;
      edgeCarryIdx_ = currIdx;
      edgeCarry_ = heldCarry;
    }
    return n;
  }
  return 0;
}

size_t DictionaryWordSelectActivity::resolvePageEndWord(const int currIdx, const std::string& token,
                                                        std::string& form) {
  edgeCarry_ = 0;
  if (!gloss_ || nextPageTail_.empty() || token.empty() || currIdx != navigator.lastInReadingOrder()) return 0;
  if (Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Chinese)) {
    const auto* tp = reinterpret_cast<const unsigned char*>(token.c_str());
    const uint32_t only = utf8NextCodepoint(&tp);
    if (*tp == '\0' && isLoneChineseFunctionChar(only)) return 0;
  }
  const auto isWordCp = isJaWordCp;
  const uint32_t tokenLast = utf8LastCodepoint(token);
  if (!isWordCp(tokenLast)) return 0;
  // A katakana word continues only in katakana (メ|ガネを -> メガネ): its run stops at the first
  // other character, which saves the hiragana joins that can only miss (each a widened scan).
  const auto isKataCp = [](const uint32_t cp) { return (cp >= 0x30A1 && cp <= 0x30FA) || cp == 0x30FC; };
  const bool kataToken = isKataCp(tokenLast);
  // The run of kana/kanji the next page opens with, up to 8 characters (3 in Chinese), as byte ends.
  constexpr int kMaxRunCap = 8;
  const int kMaxRun = Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Chinese) ? 3 : kMaxRunCap;
  size_t ends[kMaxRunCap];
  int run = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(nextPageTail_.c_str());
  while (run < kMaxRun) {
    const auto* before = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0 || !isWordCp(cp) || (kataToken && !isKataCp(cp))) {
      p = before;
      break;
    }
    ends[run++] = static_cast<size_t>(reinterpret_cast<const char*>(p) - nextPageTail_.c_str());
  }
  if (run == 0) return 0;
  // A katakana word the book's list names (メ|ガネ is in the dictionary; ダー|ズリー only in the list).
  if (kataToken) {
    int tokenChars = 0;
    bool allKata = true;
    for (const auto* tp = reinterpret_cast<const unsigned char*>(token.c_str());;) {
      const uint32_t cp = utf8NextCodepoint(&tp);
      if (cp == 0) break;
      allKata = allKata && isKataCp(cp);
      tokenChars++;
    }
    if (allKata) {
      const std::string word = listedKatakanaJoin(token + nextPageTail_.substr(0, ends[run - 1]), tokenChars + 1);
      if (!word.empty()) {
        form = word;
        edgeCarryIdx_ = currIdx;
        edgeCarry_ = static_cast<uint8_t>(std::clamp(utf8CodepointCount(word.c_str()) - tokenChars, 0, 255));
        return readListedWord(word);
      }
    }
  }
  // Longest first; each length exact, then its dictionary forms. Bounded: every miss is an SD probe.
  // A kana result on a 【kanji】 label (が|い + た -> いた -> 板) is held back while a dictionary form
  // (いる) may still turn up, as in the gloss box's own form search.
  constexpr int kMaxProbes = 16;
  int probes = 0;
  std::string held;
  uint8_t heldCarry = 0;
  const bool chinese = Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Chinese);
  for (int k = run; k >= 1 && probes < kMaxProbes; k--) {
    const std::string joined = token + nextPageTail_.substr(0, ends[k - 1]);
    size_t n = DictGloss::readEntry(glossCtx(), glossDictFile(), joined.c_str(), gloss_->raw, sizeof(gloss_->raw));
    probes++;
    // Chinese: borrowed characters that start a word whole on the next page stay there (移|动作 is
    // 移 + 动作). One read, only after a hit; a miss re-reads the join's entry.
    if (n > 0 && chinese && k < run) {
      const std::string whole = nextPageTail_.substr(0, ends[k]);
      probes++;
      if (DictGloss::readEntry(glossCtx(), glossDictFile(), whole.c_str(), gloss_->raw, sizeof(gloss_->raw)) > 0) {
        SdDebugLog::log("DWS", "page-end join '%s' refused: '%s' is a word", joined.c_str(), whole.c_str());
        continue;
      }
      n = DictGloss::readEntry(glossCtx(), glossDictFile(), joined.c_str(), gloss_->raw, sizeof(gloss_->raw));
    }
    if (n > 0 && DictGloss::kanaTokenHitKanjiWord(joined.c_str(), gloss_->raw)) {
      if (held.empty()) {
        held = joined;
        heldCarry = static_cast<uint8_t>(k);
      }
      n = 0;
    }
    if (n > 0) {
      form = joined;
      edgeCarryIdx_ = currIdx;
      edgeCarry_ = static_cast<uint8_t>(k);
      return n;
    }
    const uint32_t last = utf8LastCodepoint(joined);
    if (last < 0x3041 || last > 0x309F) continue;
    for (const auto& c : Deinflector::deinflect(joined)) {
      if (c.text == joined) continue;
      if (probes >= kMaxProbes) break;
      n = DictGloss::readEntry(glossCtx(), glossDictFile(), c.text.c_str(), gloss_->raw, sizeof(gloss_->raw));
      probes++;
      if (n > 0 && DictGloss::kanaTokenHitKanjiWord(c.text.c_str(), gloss_->raw)) {
        if (held.empty()) {
          held = c.text;
          heldCarry = static_cast<uint8_t>(k);
        }
        n = 0;
      }
      if (n > 0) {
        form = c.text;
        edgeCarryIdx_ = currIdx;
        edgeCarry_ = static_cast<uint8_t>(k);
        return n;
      }
    }
  }
  if (!held.empty()) {
    const size_t n = DictGloss::readEntry(glossCtx(), glossDictFile(), held.c_str(), gloss_->raw, sizeof(gloss_->raw));
    if (n > 0) {
      form = held;
      edgeCarryIdx_ = currIdx;
      edgeCarry_ = heldCarry;
    }
    return n;
  }
  return 0;
}

void DictionaryWordSelectActivity::mergeHyphenatedWords(std::vector<WordSelectNavigator::WordInfo>& words,
                                                        std::vector<WordSelectNavigator::Row>& rows,
                                                        std::string& textPool) {
  WordSelectNavigator::mergeHyphenatedPairs(words, rows, textPool);

  // Cross-page hyphenation: update lookup text when the last word on this page
  // ends with a hyphen and its continuation begins the next page.
  if (!nextPageFirstWord.empty() && !rows.empty()) {
    int lastWordIdx = rows.back().firstWord + rows.back().wordCount - 1;
    const char* lastWord = textPool.data() + words[lastWordIdx].textOffset;
    uint16_t lastLen = words[lastWordIdx].textLen;
    if (lastLen > 0 && utf8EndsWithHyphen(lastWord, lastLen) && lastWord[0] != '-') {
      std::string firstPart(lastWord, lastLen);
      if (utf8EndsWithSoftHyphen(lastWord, lastLen)) utf8RemoveTrailingHyphen(firstPart);
      std::string merged = firstPart + nextPageFirstWord;
      uint16_t off = WordSelectNavigator::poolAppend(textPool, merged.c_str(), merged.size());
      words[lastWordIdx].lookupOffset = off;
      words[lastWordIdx].lookupLen = static_cast<uint16_t>(merged.size());
    }
  }

  rows.erase(
      std::remove_if(rows.begin(), rows.end(), [](const WordSelectNavigator::Row& r) { return r.wordCount == 0; }),
      rows.end());

  // A drop cap's letter is not a token: the word beside it ("ARFARIN") looks up as the whole word
  // ("WARFARIN"). The word is the topmost one starting at the first spanned line's left edge.
  for (const auto& el : page->elements) {
    if (el->getTag() != TAG_PageDropCap) continue;
    const auto& cap = static_cast<const PageDropCap&>(*el);
    const char* letter = cap.getText();
    const auto* cursor = reinterpret_cast<const unsigned char*>(letter);
    uint32_t last = 0;
    while (const uint32_t cp = utf8NextCodepoint(&cursor)) {
      const bool punct = cp < 0x80 ? std::ispunct(static_cast<int>(cp)) != 0
                                   : (cp >= 0x2010 && cp <= 0x205E) || cp == 0xAB || cp == 0xBB;
      if (punct) {
        if (last == 0) letter = reinterpret_cast<const char*>(cursor);  // skip leading punctuation
        continue;
      }
      last = cp;
    }
    if (last == 0 || !(last < 0x80 ? std::isalpha(static_cast<int>(last)) != 0 : last >= 0xC0)) continue;
    const int lineX = cap.xPos + cap.getWidth() + marginLeft;
    const int capTop = cap.yPos + marginTop - cap.getHeight();
    const int capBottom = cap.yPos + marginTop;
    int best = -1;
    for (size_t i = 0; i < words.size(); ++i) {
      const auto& w = words[i];
      if (w.screenY < capTop - renderer.getLineHeight(SETTINGS.getReaderFontId()) || w.screenY > capBottom) continue;
      if (std::abs(w.screenX - lineX) > 2) continue;
      if (best < 0 || w.screenY < words[best].screenY) best = static_cast<int>(i);
    }
    if (best < 0) continue;
    auto& w = words[best];
    std::string merged(letter);
    merged.append(textPool.data() + w.lookupOffset, w.lookupLen);
    w.lookupOffset = WordSelectNavigator::poolAppend(textPool, merged.c_str(), merged.size());
    w.lookupLen = static_cast<uint16_t>(merged.size());
  }
}

int DictionaryWordSelectActivity::paraFlat(const int i) const {
  const int charIdx = paraStarts_[i].charIdx;
  int flat = flatOfChar(charIdx);
  if (flat >= 0 && charLoOf(flat) < charIdx) flat++;  // begins inside a merged word: the next one
  return flat;
}

int DictionaryWordSelectActivity::paragraphOf(const int flat) const {
  int found = -1;
  for (uint8_t i = 0; i < paraStartCount_ && paraFlat(i) <= flat; i++) found = i;
  return found;
}

bool DictionaryWordSelectActivity::startsParagraph(const int flat) const {
  if (flat <= 0) return false;
  for (uint8_t i = 0; i < paraStartCount_; i++) {
    const int f = paraFlat(i);
    if (f == flat) return true;
    if (f > flat) break;
  }
  return false;
}

bool DictionaryWordSelectActivity::mostlyCjk(const int lo, const int hi) const {
  int cjk = 0, total = 0;
  for (int i = lo; i <= hi; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w) break;
    const auto* p = reinterpret_cast<const unsigned char*>(navigator.getDisplay(*w));
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) continue;
    total++;
    if (utf8IsCjkCodepoint(cp)) cjk++;
  }
  return total > 0 && cjk * 2 > total;
}

namespace {
enum class Script : uint8_t { None, Alpha, Cjk };

// The token's script from its first letter or CJK character; digits and punctuation have none.
Script scriptOf(const char* s) {
  const auto* p = reinterpret_cast<const unsigned char*>(s);
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    if (utf8IsCjkCodepoint(cp)) return Script::Cjk;
    if ((cp < 0x80 && std::isalpha(static_cast<int>(cp))) || (cp >= 0xC0 && cp < 0x2000 && cp != 0xD7 && cp != 0xF7)) {
      return Script::Alpha;
    }
  }
  return Script::None;
}

// Pinyin tone marks no European language uses: macron and caron vowels, and the toned u-umlauts.
bool isPinyinToneMark(const uint32_t cp) {
  switch (cp) {
    case 0x101:
    case 0x113:
    case 0x11B:
    case 0x12B:
    case 0x14D:
    case 0x16B:
    case 0x1CE:
    case 0x1D0:
    case 0x1D2:
    case 0x1D4:
    case 0x1D6:
    case 0x1D8:
    case 0x1DA:
    case 0x1DC:
      return true;
    default:
      return false;
  }
}

// A pinyin syllable group: letters (u-umlaut and tone marks allowed) with a tone digit at the end
// ("hui2") or a tone mark ("huí" does not count: acute and grave are French and Spanish too).
bool isMarkedPinyin(const char* s) {
  const auto* p = reinterpret_cast<const unsigned char*>(s);
  uint32_t cp;
  bool letters = false, marked = false;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    if (cp >= '1' && cp <= '5' && letters && *p == 0) return true;  // trailing tone digit
    if (isPinyinToneMark(cp)) {
      marked = true;
    } else if (!((cp < 0x80 && std::isalpha(static_cast<int>(cp))) || cp == 0xFC)) {
      return false;
    }
    letters = true;
  }
  return marked;
}

// Shorten `text` to at most `maxBytes` on a word boundary (a whole codepoint for CJK).
void trimExcerpt(std::string& text, const size_t maxBytes) {
  if (text.size() <= maxBytes) return;
  text.resize(maxBytes);
  const size_t sp = text.find_last_of(' ');
  if (sp != std::string::npos && sp > 0) {
    text.resize(sp);
  } else {
    // CJK has no spaces, so there is no word boundary to fall back to and the resize above can
    // land mid-sequence; a partial sequence renders as a broken glyph on the card.
    text.resize(static_cast<size_t>(utf8SafeTruncateBuffer(text.data(), static_cast<int>(text.size()))));
  }
}

bool isOpener(const uint32_t cp) {
  return cp == '(' || cp == '[' || cp == 0x201C || cp == 0x2018 || cp == 0x300C || cp == 0x300E || cp == 0xFF08 ||
         cp == 0x3010 || cp == 0x3008 || cp == 0x300A;
}

// Punctuation that sits against the text before it, with no space ("word," "word)").
bool hugsLeft(const uint32_t cp) {
  return cp == ',' || cp == '.' || cp == ';' || cp == ':' || cp == '!' || cp == '?' || cp == ')' || cp == ']' ||
         cp == 0x201D || cp == 0x2019 || cp == 0x2026;
}

// Byte offset of the first opening bracket or quote in `gap`, or its size when none.
size_t openerAt(const std::string_view gap) {
  const auto* begin = reinterpret_cast<const unsigned char*>(gap.data());
  const auto* p = begin;
  const auto* end = begin + gap.size();
  while (p < end) {
    const auto* at = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (isOpener(cp)) return static_cast<size_t>(at - begin);
  }
  return gap.size();
}

// A sentence ends in `gap` (。 ！ ？ . ! ? …) before any opening bracket.
bool gapEndsSentence(const std::string_view gap) {
  const std::string_view closing = gap.substr(0, openerAt(gap));
  const auto* p = reinterpret_cast<const unsigned char*>(closing.data());
  const auto* end = p + closing.size();
  while (p < end) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == '.' || cp == '!' || cp == '?' || cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0x2026) {
      return true;
    }
    if (cp == 0) break;
  }
  return false;
}

// The last base codepoint of `out`: a closing annotation is read through to the text it annotates.
uint32_t baseTail(const std::string& out) {
  constexpr size_t kMark = FlashcardDeck::kRubyMarkLen;
  if (out.size() >= kMark && out.compare(out.size() - kMark, kMark, FlashcardDeck::kRubyClose) == 0) {
    const size_t sep = out.rfind(FlashcardDeck::kRubySep);
    if (sep != std::string::npos) return utf8LastCodepoint(out.substr(0, sep));
  }
  return utf8LastCodepoint(out);
}

// Append `piece` to an excerpt with the space the page would have between them.
void appendPiece(std::string& out, const std::string_view piece) {
  if (piece.empty()) return;
  const std::string text(piece);
  const auto* first = reinterpret_cast<const unsigned char*>(text.c_str());
  if (text.compare(0, FlashcardDeck::kRubyMarkLen, FlashcardDeck::kRubyOpen) == 0) first += FlashcardDeck::kRubyMarkLen;
  const uint32_t head = utf8NextCodepoint(&first);
  const uint32_t tail = out.empty() ? 0 : baseTail(out);
  if (!out.empty() && !hugsLeft(head) && !isOpener(tail) && !utf8IsCjkBreakable(tail) && !utf8IsCjkBreakable(head)) {
    out += ' ';
  }
  out += text;
}
}  // namespace

// A bilingual book's translation of the selection. First a run in the other script ending the
// selection's own paragraph ("张飞 Zhang Fei" in one table cell); otherwise a following paragraph
// the book tags in another language or sets in the other script, skipping pinyin lines. When the
// selection is the n-th of a run of paragraphs followed by a run of as many translations, it takes
// the n-th (a cell of <br> lines followed by its English lines); otherwise only a translation that
// directly follows the selection's paragraph.
bool DictionaryWordSelectActivity::findTranslation(const int lo, const int hi, int& tLo, int& tHi) const {
  if (paraStartCount_ == 0) return false;  // no paragraph marks (a vertical page)
  const int last = navigator.wordCount() - 1;
  const bool srcCjk = mostlyCjk(lo, hi);
  const auto scriptAt = [this](const int i) {
    const auto* w = navigator.getWordAt(i);
    return w ? scriptOf(navigator.getDisplay(*w)) : Script::None;
  };
  const auto paraEnd = [&](const int i) { return i + 1 < paraStartCount_ ? paraFlat(i + 1) - 1 : last; };
  // Most of the lettered words in [a, b] (at most 16) are pinyin.
  const auto pinyin = [&](const int a, const int b) {
    int letters = 0, marked = 0;
    for (int i = a; i <= b && i < a + 16; i++) {
      const auto* w = navigator.getWordAt(i);
      if (!w || scriptAt(i) != Script::Alpha) continue;
      letters++;
      if (isMarkedPinyin(navigator.getDisplay(*w))) marked++;
    }
    return marked > 0 && marked * 2 >= letters;
  };

  const int e = paragraphOf(hi);
  const int pEnd = e >= 0 ? paraEnd(e) : (paraStartCount_ > 0 ? paraFlat(0) - 1 : last);
  int k = -1, otherWords = 0;
  bool clean = true;
  for (int i = hi + 1; i <= pEnd && clean; i++) {
    const Script sc = scriptAt(i);
    if (sc == Script::None) continue;
    const bool other = (sc == Script::Cjk) != srcCjk;
    if (k < 0) {
      if (other) {
        k = i;
        otherWords = 1;
      }
    } else if (other) {
      otherWords++;
    } else {
      clean = false;  // the other script inside a sentence, not a translation after it
    }
  }
  if (k >= 0 && clean && otherWords >= 2 && !pinyin(k, pEnd)) {
    tLo = k;
    tHi = pEnd;
    return true;
  }

  enum class Kind : uint8_t { Same, Other, Pinyin };
  const bool srcTag = e >= 0 && paraStarts_[e].langOther;
  const auto kindOf = [&](const int i) {
    const int a = paraFlat(i);
    const int b = std::min(paraEnd(i), a + 15);
    if (pinyin(a, b)) return Kind::Pinyin;
    return paraStarts_[i].langOther != srcTag || mostlyCjk(a, b) != srcCjk ? Kind::Other : Kind::Same;
  };
  static constexpr int kMaxRun = 8;
  int between = 0, first = -1;  // source-language paragraphs after the selection's; first translation
  for (int i = e + 1; i < paraStartCount_ && between <= kMaxRun; i++) {
    const Kind kind = kindOf(i);
    if (kind == Kind::Pinyin) continue;
    if (kind == Kind::Other) {
      first = i;
      break;
    }
    between++;
  }
  if (first < 0) return false;
  int run[kMaxRun];
  int runLen = 0;
  for (int i = first; i < paraStartCount_ && runLen < kMaxRun; i++) {
    const Kind kind = kindOf(i);
    if (kind == Kind::Pinyin) continue;
    if (kind != Kind::Other) break;
    run[runLen++] = i;
  }
  // Source-language paragraphs before the selection's, back to the previous translation.
  int before = 0;
  bool bounded = false;
  for (int i = e - 1; i >= 0 && before <= kMaxRun; i--) {
    const Kind kind = kindOf(i);
    if (kind == Kind::Pinyin) continue;
    if (kind == Kind::Other) {
      bounded = true;
      break;
    }
    before++;
  }
  int pick = -1;
  if (e >= 0 && bounded && before + 1 + between == runLen) {
    pick = run[before];
  } else if (between == 0) {
    pick = first;
  }
  if (pick < 0) return false;
  tLo = paraFlat(pick);
  tHi = paraEnd(pick);
  return tHi >= tLo;
}

std::string_view DictionaryWordSelectActivity::gapBefore(const int flat) const {
  if (!punct_ || flat <= 0) return {};
  const int count = navigator.wordCount();
  if (flat > count) return {};
  const int charIdx = flat == count ? charHiOf(count - 1) + 1 : charLoOf(flat);
  return charIdx >= 0 ? punct_->before(charIdx) : std::string_view{};
}

// Words [a, b] as the page prints them: their punctuation put back, a hyphen-split pair joined,
// with the closing punctuation after b and the opening punctuation before a.
std::string DictionaryWordSelectActivity::joinWithPunct(const int a, const int b, int rubyBudget) const {
  std::string out;
  const bool withRuby = rubyBudget > 0 && ruby_ && !ruby_->empty() && ruby_->touches(charLoOf(a), charHiOf(b));
  const int lastChar = charHiOf(b);
  int open = -1;  // the annotation group open across words
  const std::string_view lead = gapBefore(a);
  appendPiece(out, lead.substr(openerAt(lead)));
  int skipIdx = -1;
  for (int i = a; i <= b; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w) break;
    if (i > a) appendPiece(out, gapBefore(i));
    if (i == skipIdx) continue;  // the hyphenated pair's second half, emitted with the first
    if (w->continuationIndex >= 0) {
      appendPiece(out, navigator.getLookup(*w));
      skipIdx = w->continuationIndex;
    } else if (withRuby) {
      appendWordRuby(out, i, navigator.getDisplay(*w), lastChar, rubyBudget, open);
    } else {
      appendPiece(out, navigator.getDisplay(*w));
    }
  }
  if (open >= 0) {  // not reached: a group opens only when it closes by b
    out += FlashcardDeck::kRubySep;
    out += ruby_->reading(open);
    out += FlashcardDeck::kRubyClose;
  }
  const std::string_view trail = gapBefore(b + 1);
  appendPiece(out, trail.substr(0, openerAt(trail)));
  return out;
}

// Word `flat` (`text`) into the excerpt with the book's furigana as annotations (see
// FlashcardDeck::kRubyOpen): a group opens at its first character only when it closes by
// `lastChar` and fits the bytes left in `budget`, so it is never cut. `open` carries a group across
// a word boundary (a reading over two merged words).
void DictionaryWordSelectActivity::appendWordRuby(std::string& out, const int flat, const std::string_view text,
                                                  const int lastChar, int& budget, int& open) const {
  const int lo = charLoOf(flat), hi = charHiOf(flat);
  // One token per character is what maps a codepoint to its character index; otherwise plain.
  int cps = 0;
  for (const char c : text) cps += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  if (lo < 0 || hi < lo || cps != hi - lo + 1 || !ruby_->touches(lo, hi)) {
    appendPiece(out, text);
    return;
  }
  constexpr int kMark = FlashcardDeck::kRubyMarkLen;
  std::string piece;
  piece.reserve(text.size() + 32);
  const auto* p = reinterpret_cast<const unsigned char*>(text.data());
  const auto* end = p + text.size();
  for (int c = lo; p < end; c++) {
    const auto* at = p;
    utf8NextCodepoint(&p);
    if (open < 0) {
      const int g = ruby_->startingAt(c);
      const int cost = g >= 0 ? 3 * kMark + static_cast<int>(ruby_->reading(g).size()) : 0;
      if (g >= 0 && ruby_->lastOf(g) <= lastChar && cost <= budget) {
        piece += FlashcardDeck::kRubyOpen;
        budget -= cost;
        open = g;
      }
    }
    piece.append(reinterpret_cast<const char*>(at), static_cast<size_t>(p - at));
    if (open >= 0 && c == ruby_->lastOf(open)) {
      piece += FlashcardDeck::kRubySep;
      piece += ruby_->reading(open);
      piece += FlashcardDeck::kRubyClose;
      open = -1;
    }
  }
  appendPiece(out, piece);
}

// The words [lo, hi] grown from [keepLo, keepHi] outward, alternating sides, while their text and
// punctuation fit `maxBytes` and `maxWords`, joined with joinWithPunct.
std::string DictionaryWordSelectActivity::excerptWindow(const int lo, const int hi, const int keepLo, const int keepHi,
                                                        const int maxBytes, const int maxWords,
                                                        const bool withRuby) const {
  const auto cost = [this](const int i) {
    const auto* w = navigator.getWordAt(i);
    return w ? static_cast<int>(w->textLen) + 1 + static_cast<int>(gapBefore(i).size()) : 0;
  };
  int wLo = keepLo, wHi = keepHi;
  int used = 0;
  for (int i = wLo; i <= wHi; i++) used += cost(i);
  int taken = wHi - wLo + 1, tookLeft = 0, tookRight = 0;
  bool leftOpen = true, rightOpen = true;
  while ((leftOpen || rightOpen) && taken < maxWords) {
    const bool canLeft = leftOpen && wLo > lo && used + cost(wLo - 1) <= maxBytes;
    const bool canRight = rightOpen && wHi < hi && used + cost(wHi + 1) <= maxBytes;
    if (!canLeft) leftOpen = false;
    if (!canRight) rightOpen = false;
    if (!canLeft && !canRight) break;
    if (canLeft && (!canRight || tookLeft <= tookRight)) {
      used += cost(--wLo);
      tookLeft++;
    } else {
      used += cost(++wHi);
      tookRight++;
    }
    taken++;
  }
  std::string plain = joinWithPunct(wLo, wHi);
  // The furigana takes what the text leaves of the cap.
  const int spare = maxBytes - static_cast<int>(plain.size());
  if (withRuby && ruby_ && !ruby_->empty() && spare > 3 * FlashcardDeck::kRubyMarkLen) {
    return joinWithPunct(wLo, wHi, spare);
  }
  return plain;
}

// Page-local sentence the current selection sits in, for the flashcard front face. Walks
// outward from the selected word (or the anchor..cursor span for a phrase) to the nearest
// sentence end, paragraph start or page edge, bounded by word count, then windows that span
// around the selection to fit the deck's excerpt cap. A bilingual book's translation on the page
// (findTranslation) follows after FlashcardDeck::kTranslationSep. Returns "" if there is no
// selection.
std::string DictionaryWordSelectActivity::buildLookupExcerpt() const {
  const int sel = navigator.getCurrentFlatIndex();
  if (sel < 0) return "";

  // Phrase lookups span anchor..cursor; single lookups are just the cursor word.
  const int anchor = navigator.getAnchorFlatIndex();
  int lo = sel, hi = sel;
  if (anchor >= 0) {
    lo = std::min(anchor, sel);
    hi = std::max(anchor, sel);
  }

  // Bounds the joined string; a CJK sentence is one token per word or character.
  static constexpr int MAX_EXCERPT_WORDS = 64;
  // Sentence bounds around the selection. Each side is scanned independently: sharing one
  // budget let the left side spend all of it and starve the right, which is how the
  // looked-up word ended up outside its own excerpt.
  // The translation first: one inside the selection's paragraph also ends the sentence.
  int tLo = -1, tHi = -1;
  if (!findTranslation(lo, hi, tLo, tHi)) tLo = tHi = -1;
  const int sentenceLimit = tLo > hi ? tLo - 1 : INT_MAX;

  int sLo = lo, sHi = hi;
  // Extend left until the previous token ends a sentence, this one opens a paragraph, or page start.
  while (sLo > 0 && (lo - sLo) < MAX_EXCERPT_WORDS && !startsParagraph(sLo)) {
    const auto* prev = navigator.getWordAt(sLo - 1);
    if (!prev || WordSelectNavigator::endsSentence(navigator.getDisplay(*prev)) || gapEndsSentence(gapBefore(sLo)))
      break;
    sLo--;
  }
  // Extend right until the current token ends a sentence, the next opens a paragraph, or page end.
  while ((sHi - hi) < MAX_EXCERPT_WORDS) {
    const auto* cur = navigator.getWordAt(sHi);
    if (!cur || WordSelectNavigator::endsSentence(navigator.getDisplay(*cur)) || gapEndsSentence(gapBefore(sHi + 1)))
      break;
    if (!navigator.getWordAt(sHi + 1) || startsParagraph(sHi + 1) || sHi + 1 > sentenceLimit) break;
    sHi++;
  }
  // The sentence keeps most of the cap; the translation gets what it leaves.
  static constexpr int kSourceMaxWithTranslation = 180;
  const int sourceMax = tLo >= 0 ? kSourceMaxWithTranslation : FlashcardDeck::EXCERPT_MAX;

  // Window the sentence around the selection rather than trimming its tail: the card face underlines
  // the word by finding it in the excerpt, so the word must survive the cap. trimExcerpt is the
  // backstop for the one case the window cannot fit: a multi-select phrase over the cap by itself.
  std::string excerpt = excerptWindow(sLo, sHi, lo, hi, sourceMax, MAX_EXCERPT_WORDS, /*withRuby=*/true);
  trimExcerpt(excerpt, static_cast<size_t>(sourceMax));

  if (tLo >= 0 && !excerpt.empty()) {
    static constexpr char kEllipsis[] = "\xe2\x80\xa6";  // U+2026
    const int room = FlashcardDeck::EXCERPT_MAX - static_cast<int>(excerpt.size()) - FlashcardDeck::kTranslationSepLen;
    if (room > 16) {
      // Windowed from the paragraph's first word, so it reads from its start.
      const std::string whole = joinWithPunct(tLo, tHi);
      std::string translation =
          static_cast<int>(whole.size()) <= room
              ? whole
              : excerptWindow(tLo, tHi, tLo, tLo, room, std::min(tHi - tLo + 1, 4 * MAX_EXCERPT_WORDS));
      // Shorter than the whole paragraph: it was cut, so say so.
      if (translation.size() < whole.size()) {
        trimExcerpt(translation, static_cast<size_t>(room - 3));
        translation += kEllipsis;
      }
      if (!translation.empty()) {
        excerpt += FlashcardDeck::kTranslationSep;
        excerpt += translation;
      }
    }
  }
  return excerpt;
}

void DictionaryWordSelectActivity::preLookupTrampoline(void* ctx, const std::string& cleanedWord) {
  static_cast<DictionaryWordSelectActivity*>(ctx)->applyCardDictForLookup(cleanedWord);
}

void DictionaryWordSelectActivity::applyCardDictForLookup(const std::string& cleanedWord) {
  // The lookup task starts right after this hook. A render already inside updateGloss would
  // probe the dictionary alongside it, so let that frame finish first; the flag keeps the next
  // one from starting a peek before the controller reports active.
  lookupStarting_ = true;
  {
    RenderLock lock;
  }
  if (cachePath.empty()) return;
  const unsigned long t0 = millis();
  uint32_t recorded = 0;
  // Keyed on the CLEANED word because that is what enroll() files the card under (see the
  // FoundDefinition case below, which passes controller.getLookupWord()).
  const bool hasCard = FlashcardDeck::cardDict(cachePath, cleanedWord, recorded);
  // recorded != 0 short-circuits before applyCardDict so the common no-card case does not log
  // a "-> none" line on every lookup. A card naming a dictionary that is NOT installed here
  // still reaches applyCardDict and still logs, because that is the case worth diagnosing.
  bool applied = hasCard && recorded != 0 && DictUtils::applyCardDict(recorded);
  // A grammar stop opens on the grammar dictionary's full entry; the Words tab stays a tap away.
  if (!applied && !navigator.isMultiSelecting() && isGrammarStopAt(navigator.getCurrentFlatIndex())) {
    const int idx = DictTabs::grammarDictIndex();
    applied = idx >= 0 &&
              DictUtils::applyCardDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
    SdDebugLog::log("DWS", "grammar stop lookup '%s' applied=%d", cleanedWord.c_str(), applied ? 1 : 0);
  }
  if (!applied) {
    // No card, a card recording nothing (legacy line, or a peer that sent no 'D' line), or one
    // naming a dictionary this device does not have -> the screen's entry dictionary, NOT a
    // blanket clear. Restoring is also what stops the previous word's dictionary bleeding onto
    // this one: the hook runs before EVERY lookup, so each starts from a known state.
    DictUtils::restoreSessionDict(enterSessionDict_, enterSessionDictWasPromotion_);
  }
  // This probe adds an SD pass to every lookup (FlashcardDeck::forEachLine reads in 64-byte
  // chunks, each taking the storage mutex), and it is a SECOND read of the same field —
  // DictionaryDefinitionActivity::onEnter reads it again. Logged so the cost is measured
  // against DICT: lookup rather than assumed.
  SdDebugLog::log("DWS", "card dict probe: ms=%lu card=%d hash=%lu applied=%d", millis() - t0, hasCard ? 1 : 0,
                  static_cast<unsigned long>(recorded), applied ? 1 : 0);
}

void DictionaryWordSelectActivity::loop() {
  if (selectMissed_) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
  if (passEmptyPage_) {
    passEmptyPage_ = false;
    SdDebugLog::log("DWS", "gloss page has no stop: turning on dir=%d", startEdge_);
    GlossPageTurnResult turn{startEdge_ > 0, 0};
    turn.passedEmpty = true;
    setResult(ActivityResult{turn});
    finish();
    return;
  }
  if (!controller.isActive()) lookupStarting_ = false;
  if (pendingEnterLookup_ && !controller.isActive()) {
    pendingEnterLookup_ = false;
    if (autoRangeActive()) {
      // The card word under the point, whole: as a tap inside it would.
      const int lo = autoLo_;
      const int hi = autoHi_;
      navigator.endMultiSelect();
      autoLo_ = autoHi_ = -1;
      navigator.selectFlatIndex(hi);
      controller.lookupOrPopup(navigator.buildPhrase(lo, hi));
      return;
    }
    lookupSelectedWord();
    return;
  }
  if (controller.isActive()) {
    switch (controller.handleInput()) {
      case DictionaryLookupController::LookupEvent::FoundDefinition: {
        // Auto-enroll the looked-up word as a flashcard. This is the sole site
        // with live page context for the excerpt; the navigator still holds the
        // page words + current selection here (it is reset on activity exit).
        // A word of a CJK book's other language (English in a bilingual book) is looked up but not
        // enrolled; the definition page's Add offer still makes a card of it.
        const bool otherLang = Dictionary::isOtherLangWord(controller.getLookupWord().c_str());
        if (!cachePath.empty() && !otherLang) {
          // Record WHICH dictionary answered, so the card's back face is later rendered from
          // that one rather than whatever happens to be active at review time — the whole point
          // being that a word saved from a Chinese dictionary must not flip to an English
          // definition after a switch. activeDictPath() resolves the session override too, so a
          // dictionary chosen BEFORE this lookup is captured, not just the configured selection.
          // A dictionary chosen AFTER it — in the definition screen's select mode — is written
          // over this value there, by FlashcardDeck::setCardDict.
          // The last two arguments are the re-count window: the same word looked up again
          // within it leaves its card untouched (no count bump, no deck rewrite). This is the
          // only enroll call site with a clock, and the only one that passes a window. `today`
          // lets a lookup of a Familiar or Mastered word count as forgetting it.
          const std::string excerpt = buildLookupExcerpt();
          uint8_t dow = 0, day = 0, month = 0, hour = 0, minute = 0;
          uint16_t year = 0;
          const uint32_t today =
              halClock.isAvailable() && halClock.getLocalDateTime(dow, day, month, year, hour, minute)
                  ? readingHistoryDayIndex(year, month, day)
                  : 0;
          FlashcardDeck::enroll(cachePath, controller.getLookupWord(), excerpt, chapterTitle_,
                                DictUtils::activeDictHash(cachePath.c_str()), millis(),
                                static_cast<uint32_t>(SETTINGS.flashcardRecountMins) * 60000UL, today);
          addLookupMark(controller.getLookupWord(), excerpt);
        }
        // Nothrow because this push runs on the most stressed heap in the firmware: the popup
        // render's glyph prewarm has just taken its arena, and this object is ~4.8 KB. A bare
        // new here aborts the device (it did — DictionaryWordSelectActivity.cpp:506 in the X3
        // crash trace); failing back to the word list is a far better outcome than a reboot.
        // The definition screen repaints everything anyway, so let its first paint also collapse
        // the residue the box left in its band.
        clearGlossGhostOnNextPaint();
        // The definition screen needs the heap more than the paused scan needs its caches; they
        // rebuild on the next slice.
        DictIndex::releaseCaches();
        scanCachesHeld_ = false;
        auto definition = makeUniqueNoThrow<DictionaryDefinitionActivity>(
            renderer, mappedInput, controller.getFoundWord(), controller.getFoundLocation(), true, cachePath,
            controller.getRecordHistory(), controller.getLookupWord(),
            DictionaryLookupController::toHistStatus(controller.getFoundStatus()),
            // The only entry point that may delete the card: this is the lookup that created it,
            // and the reader page behind us is where its underline is drawn.
            /*allowCardDelete=*/true);
        if (definition) definition->setDictTabHits(controller.foundSlots());
        // The page this lookup came from: an Add offer anchors a new card to it, and a word that
        // already has a card may save it as another place.
        if (definition && !cachePath.empty()) {
          definition->setPageCardContext(controller.getLookupWord(), buildLookupExcerpt(), chapterTitle_);
        }
        if (!definition) {
          LOG_ERR("DWS", "OOM: DictionaryDefinitionActivity");
          forceFullRepaintOnNextRender();
          requestUpdate();
          break;
        }
        // Closing the definition ends the whole lookup, however it was closed: one Back on
        // the definition puts the reader's page back rather than dropping the user onto the
        // word-select overlay they have to dismiss a second time. It also saves the
        // full-page repaint that returning to the overlay would cost, since the reader
        // repaints on the way out anyway.
        // With the gloss box up, a plain Back (isCancelled) comes back here instead, box open on
        // the same word, so the reading scan carries on from it. An explicit exit-to-book from
        // the definition (Done, the declined Back hold) is not cancelled and still closes both.
        startActivityForResult(std::move(definition), [this](const ActivityResult& result) {
          if (result.isCancelled && gloss_) {
            // The lookup is over, and loop() -- which otherwise clears this -- has not run since
            // the definition opened: left set, the repaint below would draw no box.
            lookupStarting_ = false;
            // The definition screen can re-file the card under another dictionary; re-read the
            // table and re-peek, so the box follows the choice just made.
            loadGlossCards();
            if (marksReload_) marksReload_(marksReloadCtx_);  // a deleted card drops its underline
            gloss_->forFlatIdx = -1;
            // A phrase lookup ends the range it looked up; put a card word back (the one just
            // enrolled included).
            maybeAutoSelectCardWord();
            forceFullRepaintOnNextRender();
            requestUpdate();
            return;
          }
          setResult(ActivityResult{});
          finish();
        });
        break;
      }
      case DictionaryLookupController::LookupEvent::NotFoundDismissedBack:
        lookupStarting_ = false;    // ended: the repaint below must draw the gloss box again
        maybeAutoSelectCardWord();  // a phrase lookup ended the card word's range
        forceFullRepaintOnNextRender();
        requestUpdate();
        break;
      case DictionaryLookupController::LookupEvent::NotFoundDismissedDone:
        setResult(ActivityResult{});
        finish();
        break;
      case DictionaryLookupController::LookupEvent::Cancelled:
        lookupStarting_ = false;  // ended: the repaint below must draw the gloss box again
        maybeAutoSelectCardWord();
        forceFullRepaintOnNextRender();
        requestUpdate();
        break;
      default:
        break;
    }
    return;
  }

  // Background scan, on the loop task and only while no lookup runs: the lookup task reads the
  // same DictIndex caches, which are not thread-safe.
  stepWordScan();
  stepNextPagePrescan();

  // Swallow the Back release that ended the launching hold-Back gesture (see onEnter), so it
  // doesn't fall through to the cancel handlers below on the first tick.
  if (consumeInitialBackRelease_) {
    const bool released = mappedInput.wasReleased(MappedInputManager::Button::Back);
    if (!mappedInput.isPressed(MappedInputManager::Button::Back)) {
      consumeInitialBackRelease_ = false;
      if (released) return;
    }
  }

  if (navigator.isEmpty()) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      DictUtils::cancelAndFinish(*this);
    }
    return;
  }

  // Pointed at a word and asked for a lookup in one gesture: run it. Fired here rather than
  // from onEnter so it starts on the loop task, the same task every other lookup starts on,
  // and after the controller gate above -- which means the controller owns the frame from
  // this tick, and its overlay is what renders, so the word-select screen never flashes past.
  if (autoLookupPending_) {
    autoLookupPending_ = false;
    if (hasPhraseMark_) {
      // Resolved here, after the entry scan's merge has renumbered the page; only the cursor is
      // carried across that.
      const int cur = navigator.getCurrentFlatIndex();
      int lo = 0;
      int hi = 0;
      if (findMarkedRun(cur, lo, hi)) {
        navigator.selectFlatIndex(hi);
        controller.lookupOrPopup(navigator.buildPhrase(lo, hi));
      } else {
        // The page no longer shows the underline under the finger: pick the end word by tap.
        navigator.beginMultiSelectAt(cur);
        phraseTapRanging_ = true;
        requestUpdate();
      }
      return;
    }
    lookupSelectedWord();
    return;
  }

  if (mode_ == Mode::Select) {
    handleSelectInput();
    return;
  }

  HangTrace::mark(HangTrace::Loop, HangTrace::DwsLoopNav);
  const bool wasAuto = autoRangeActive();
  const int anchorBefore = navigator.isMultiSelecting() ? navigator.getAnchorFlatIndex() : -1;
  const int cursorBefore = navigator.getCurrentFlatIndex();
  // Button boards (X3/X4) always step one frame at a time; a touch board only with the gloss box.
  const bool gateSteps = gloss_ || !mappedInput.hasTouch();
  const bool stepAllowed = !gateSteps || !stepFramePending_.load();
  // A board with no front buttons walks the gloss box word by word on its side pair; rows are a touch away.
  const bool swapAxes = SETTINGS.getReaderSwapWordSelectAxes() || (gloss_ && !mappedInput.hasFrontButtons());
  // With the gloss box up a vertical swipe anywhere steps one word like the side buttons: down is
  // the next word, up the previous. Only the Home swipe (boards without a Home key) is kept.
  int swipeStep = 0;
  if (gloss_ && mode_ == Mode::Dictionary && mappedInput.hasTouch() && !mappedInput.wasHomeGesture()) {
    const auto dir = mappedInput.wasSwipe();
    swipeStep = dir == MappedInputManager::SwipeDir::Down ? 1 : (dir == MappedInputManager::SwipeDir::Up ? -1 : 0);
    // A swipe is never a tap: its lift must not look the word up.
    if (swipeStep != 0) touchDownSeen_ = false;
  }
  if (stepAllowed && navigator.handleNavigation(mappedInput, renderer, swapAxes, swipeStep)) {
    if (gateSteps) stepFramePending_.store(true);
    lastStepMs_ = std::max<unsigned long>(1, millis());
    stepAcceptedMs_.store(lastStepMs_);
    if (scanCachesHeld_) {
      // The scan is quiet while the user steps, and the gloss box reads StarDict, not DictIndex:
      // hand the scan's caches to the glyph prewarm. Its next idle slice reloads them.
      scanCachesHeld_ = false;
      const uint32_t freeBefore = ESP.getFreeHeap();
      const uint32_t largestBefore = ESP.getMaxAllocHeap();
      DictIndex::releaseCaches();
      SdDebugLog::log("DWS", "scan caches released (step) free=%u->%u largest=%u->%u", freeBefore, ESP.getFreeHeap(),
                      largestBefore, ESP.getMaxAllocHeap());
    }
    HangTrace::mark(HangTrace::Loop, HangTrace::DwsLoopAuto);
    if (wasAuto) {
      // The step moved the cursor of a range the user did not build: settle it as a plain
      // single-token step instead of growing the range.
      leaveAutoRange();
    } else {
      // With the gloss box up, a CJK range stops growing at kMaxGlossRangeChars. A refused step
      // puts the cursor back; the repaint still runs so the box can say why.
      const int cursor = navigator.getCurrentFlatIndex();
      const bool grows = anchorBefore >= 0 && (std::min(anchorBefore, cursor) < std::min(anchorBefore, cursorBefore) ||
                                               std::max(anchorBefore, cursor) > std::max(anchorBefore, cursorBefore));
      if (grows && !glossRangeAllowed(anchorBefore, cursor)) navigator.selectFlatIndex(cursorBefore);
    }
    maybeAutoSelectCardWord();
    aimScanAtCursor();
    requestUpdate();
  }
  // The gloss box ran off the page: the reader turns it and opens this screen again there.
  if (const int edge = navigator.takePageEdge(); edge != 0) {
    HangTrace::mark(HangTrace::Loop, HangTrace::DwsLoopEdge);
    if (mode_ == Mode::HighlightRange) {
      if (edge > 0 && navigator.isMultiSelecting()) emitContinueResult();
      return;
    }
    // The joined gloss on the edge word already showed the other page's first (or last) characters:
    // the next page opens past them.
    const uint8_t skip = edgeCarryIdx_ == navigator.getCurrentFlatIndex() ? edgeCarry_ : 0;
    SdDebugLog::log("DWS", "gloss page edge dir=%d skip=%u", edge, static_cast<unsigned>(skip));
    setResult(ActivityResult{GlossPageTurnResult{edge > 0, skip}});
    finish();
    return;
  }

  // Touch: a touch-down walks the cursor to the word under the finger (differential
  // repaint, the same path a button step takes), and a tap on a word acts on it. On a
  // board with no Confirm button this is the ONLY way to select anything.
  //
  // Dictionary mode stops at the multi-select boundary: there the two ends are walked with
  // the cursor and a stray tap would silently move the anchor's far end. HighlightRange
  // instead RANGES by tapping -- first tap anchors, second tap ends and saves -- because a
  // touch-only board has no Confirm to long-press into multi-select with.
  //
  // With the gloss box up, Dictionary mode ranges too: a screen hold anchors a range the side
  // buttons then grow, a tap inside it looks the phrase up, a tap outside drops it. Without the
  // box a screen hold anchors a phrase the next tapped word ends and looks up, as Look Up Phrase
  // does.
  HangTrace::mark(HangTrace::Loop, HangTrace::DwsLoopRest);
  if (!navigator.isMultiSelecting()) phraseTapRanging_ = false;
  const bool tapRanging = mode_ == Mode::HighlightRange;
  const bool autoRange = autoRangeActive();  // a card word picks like a single word
  const bool glossRanging = gloss_ && mode_ == Mode::Dictionary;
  // A forward swipe while a highlight range is open carries it on to the next page.
  if (tapRanging && highlightCanContinue_ && navigator.isMultiSelecting() && !navigator.isVertical() &&
      mappedInput.hasTouch() && mappedInput.wasSwipe() == MappedInputManager::SwipeDir::Left) {
    emitContinueResult();
    return;
  }
  if (mappedInput.hasTouch() &&
      (tapRanging || autoRange || glossRanging || phraseTapRanging_ || !navigator.isMultiSelecting())) {
    const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId());
    int tx = 0;
    int ty = 0;
    // wasScreenLongPress swallows the rest of the contact, so the lift cannot also tap.
    if (mode_ == Mode::Dictionary && mappedInput.wasScreenLongPress(tx, ty)) {
      touchDownSeen_ = false;
      if (glossBoxHit(tx, ty)) return;  // a hold on the box anchors nothing
      const int hit = navigator.wordIndexAtPoint(tx, ty, lineHeight);
      if (hit >= 0) {
        // Dropping any auto card word makes this range manual, so the side buttons grow it.
        if (navigator.isMultiSelecting()) navigator.endMultiSelect();
        autoLo_ = autoHi_ = -1;
        navigator.beginMultiSelectAt(hit);
        phraseTapRanging_ = !gloss_;
        requestUpdate();
      }
      return;
    }
    // Only before a range is open. renderHighlightDifferential declines in multi-select
    // (WordSelectNavigator.cpp), so a touch-down preview there would cost a full page
    // repaint for pixels the tap that follows is about to replace anyway.
    if ((autoRange || !navigator.isMultiSelecting()) && mappedInput.wasScreenTouchDown(tx, ty)) {
      // wasScreenTouchDown holds for the whole contact: judge it once, before this contact's own
      // cursor move makes the word under the finger look already selected.
      if (touchDownSeen_) return;
      // On the box: the cursor stays, and the tap that follows acts on the selection.
      touchDownOnBox_ = glossBoxHit(tx, ty);
      if (touchDownOnBox_) {
        touchDownSeen_ = true;
        touchDownWasSelected_ = true;
        return;
      }
      const int hit = navigator.wordIndexAtPoint(tx, ty, lineHeight);
      touchDownSeen_ = true;
      touchDownWasSelected_ = hit >= 0 && isSelectedHit(hit);
      if (hit >= 0 && autoRange && (hit < autoLo_ || hit > autoHi_)) {
        navigator.endMultiSelect();
        autoLo_ = autoHi_ = -1;
      }
      if (!autoRangeActive() && navigator.selectFlatIndex(hit)) {
        maybeAutoSelectCardWord();
        aimScanAtCursor();
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasScreenTapped(tx, ty)) {
      // A tap on the box is a tap on the selected word: it looks up the selection (the range,
      // or the card word, when one is open) rather than moving to the word underneath.
      const bool onBox = touchDownSeen_ ? touchDownOnBox_ : glossBoxHit(tx, ty);
      if (onBox || touchDownSeen_) {
        SdDebugLog::log("DWS", "tap at (%d,%d) onBox=%d downSeen=%d downSelected=%d", tx, ty, onBox ? 1 : 0,
                        touchDownSeen_ ? 1 : 0, touchDownWasSelected_ ? 1 : 0);
      }
      // With a range open the box is no stand-in for the selection: the tap ends the range on the
      // character the box covers, and nothing is looked up until a tap inside the range.
      if (onBox && glossRanging && manualRangeActive()) {
        touchDownSeen_ = false;
        const int under = navigator.wordIndexAtPoint(tx, ty, lineHeight);
        if (under >= 0 && navigator.selectFlatIndex(under)) requestUpdate();
        return;
      }
      const int hit = onBox ? navigator.getCurrentFlatIndex() : navigator.wordIndexAtPoint(tx, ty, lineHeight);
      // A quick tap can arrive with no touch-down edge, in which case the cursor never moved.
      const bool wasSelected = onBox || (touchDownSeen_ ? touchDownWasSelected_ : (hit >= 0 && isSelectedHit(hit)));
      touchDownSeen_ = false;
      if (hit >= 0) {
        if (phraseTapRanging_) {
          const int anchor = navigator.getAnchorFlatIndex();
          navigator.endMultiSelect();
          phraseTapRanging_ = false;
          navigator.selectFlatIndex(hit);
          controller.lookupOrPopup(navigator.buildPhrase(anchor, hit));
          return;
        }
        if (glossRanging && manualRangeActive()) {
          const int anchor = navigator.getAnchorFlatIndex();
          const int cursor = navigator.getCurrentFlatIndex();
          const int lo = std::min(anchor, cursor);
          const int hi = std::max(anchor, cursor);
          navigator.endMultiSelect();
          if (hit >= lo && hit <= hi) {
            navigator.selectFlatIndex(hi);
            controller.lookupOrPopup(navigator.buildPhrase(lo, hi));
          } else {
            navigator.selectFlatIndex(hit);
            maybeAutoSelectCardWord();
            requestUpdate();
          }
          return;
        }
        // A word of the book's other language has no gloss box: one tap opens its definition page.
        if (glossRanging && !autoRangeActive() && isOtherLangWordAt(hit)) {
          navigator.selectFlatIndex(hit, /*allowSkipped=*/true);
          lookupSelectedWord();
          return;
        }
        if (glossRanging && !wasSelected) {
          // The touch-down edge has usually moved the cursor already; repaint only if this did.
          bool moved = false;
          if (autoRangeActive() && (hit < autoLo_ || hit > autoHi_)) {
            navigator.endMultiSelect();
            autoLo_ = autoHi_ = -1;
            moved = true;
          }
          if (!autoRangeActive() && navigator.selectFlatIndex(hit)) {
            maybeAutoSelectCardWord();
            moved = true;
          }
          if (moved) requestUpdate();
          return;
        }
        if (mode_ == Mode::Dictionary) {
          // A tap inside the auto-selected card word looks the whole word up.
          if (autoRangeActive() && hit >= autoLo_ && hit <= autoHi_) {
            const int lo = autoLo_;
            const int hi = autoHi_;
            navigator.endMultiSelect();
            autoLo_ = autoHi_ = -1;
            navigator.selectFlatIndex(hi);
            controller.lookupOrPopup(navigator.buildPhrase(lo, hi));
            return;
          }
          navigator.selectFlatIndex(hit);
          lookupSelectedWord();
          return;
        }
        if (navigator.isMultiSelecting()) {
          // Second tap: the range is [anchor, this word]. Tapping the anchor again is a
          // legitimate one-word highlight, so no minimum length is enforced.
          const int anchor = navigator.getAnchorFlatIndex();
          navigator.selectFlatIndex(hit);
          emitQuoteResult(anchor, hit, navigator.buildPhrase(anchor, hit));
          return;
        }
        // First tap: anchor here and show it highlighted while the user picks the end.
        navigator.beginMultiSelectAt(hit);
        requestUpdate();
        return;
      }
    }
    // A contact that ended in a swipe or drag-off is not a tap: forget its touch-down verdict.
    if (mappedInput.wasScreenTouchReleased()) touchDownSeen_ = false;
  }

  // An auto-selected card word is not a range the user opened, so Back leaves the screen as it
  // would from a single word rather than first dropping the range.
  if (autoRangeActive() && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }

  // Check Back early when not in multi-select mode. This allows exit even when
  // confirmReleaseConsumed is stuck true (menu-triggered entry has no Confirm release).
  if (!navigator.isMultiSelecting() && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }

  // HighlightRange mode: reuse the same single-word + long-press-range selection gesture,
  // but emit a quote result instead of a dictionary lookup.
  if (mode_ == Mode::HighlightRange) {
    handleHighlightInput();
    return;
  }

  if (controller.handleMultiSelect(navigator)) return;

  if (navigator.isMultiSelecting()) return;

  if (controller.handleConfirmLookup(navigator)) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
}

const char* DictionaryWordSelectActivity::confirmHintLabel() const {
  if (mode_ == Mode::Select) return tr(STR_SELECT);
  return mode_ == Mode::HighlightRange ? tr(STR_ADD_HIGHLIGHT) : tr(STR_LOOKUP_SHORT);
}

const char* DictionaryWordSelectActivity::backHintLabel() const {
  // Back only has a job to label while a range is open: it drops back to single-word select.
  // Outside one it leaves the screen, which needs no hint.
  return navigator.isMultiSelecting() ? tr(STR_BACK) : "";
}

void DictionaryWordSelectActivity::handleHighlightInput() {
  std::string phrase;
  const auto act = navigator.handleMultiSelectInput(mappedInput, phrase);
  if (act != WordSelectNavigator::MultiSelectAction::None) {
    if (act == WordSelectNavigator::MultiSelectAction::PhraseReady) {
      emitQuoteResult(navigator.getAnchorFlatIndex(), navigator.getCurrentFlatIndex(), std::move(phrase));
    } else if (act == WordSelectNavigator::MultiSelectAction::ExitedMultiSelect && continuingHighlight_) {
      // The range began on an earlier page, so there is no single-word selection to drop back to.
      DictUtils::cancelAndFinish(*this);
    } else {
      // Entered/Exited multi-select, or a consumed long-press carryover — just repaint
      // so the highlight reflects the new selection state.
      requestUpdate();
    }
    return;
  }

  // A plain Confirm tap (no long-press, not in multi-select) saves a single-word quote.
  if (!navigator.isMultiSelecting() && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    const auto* sel = navigator.getSelected();
    if (sel) {
      const int idx = navigator.getCurrentFlatIndex();
      // A word split over two lines shows half of itself; its lookup text is the whole word.
      const bool split = sel->continuationIndex >= 0 || sel->continuationOf >= 0;
      emitQuoteResult(idx, idx, split ? navigator.getLookup(*sel) : navigator.getDisplay(*sel));
    }
  }
}

void DictionaryWordSelectActivity::emitQuoteResult(int fromFlatIdx, int toFlatIdx, std::string previewText,
                                                   const uint8_t* replaced, const int replacedCount) {
  if (fromFlatIdx < 0 || toFlatIdx < 0) {
    DictUtils::cancelAndFinish(*this);  // selection went stale; treat as cancel
    return;
  }
  // Saved highlights anchor to character tokens (the PageTokenScan numbering the reader's
  // underline resolves), whatever this screen merged them into. A word split over two lines
  // brings its other half along.
  int lo = std::min(fromFlatIdx, toFlatIdx);
  int hi = std::max(fromFlatIdx, toFlatIdx);
  if (const auto* w = navigator.getWordAt(lo); w && w->continuationOf >= 0) lo = w->continuationOf;
  if (const auto* w = navigator.getWordAt(hi); w && w->continuationIndex >= 0) hi = w->continuationIndex;
  HighlightRangeResult result;
  result.startWordIndex = charLoOf(lo);
  result.endWordIndex = charHiOf(hi);
  result.previewText = std::move(previewText);
  result.editCount =
      static_cast<uint8_t>(std::clamp(replacedCount, 0, static_cast<int>(HighlightRangeResult::kMaxEdits)));
  for (int i = 0; i < result.editCount; i++) result.editMarks[i] = replaced[i];
  result.marksClock = marksClock_;
  setResult(ActivityResult{std::move(result)});
  finish();
}

void DictionaryWordSelectActivity::emitContinueResult() {
  const int last = static_cast<int>(navigator.wordCount()) - 1;
  const int anchor = navigator.getAnchorFlatIndex();
  if (last < 0 || anchor < 0) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
  // The range runs from its anchor to the page end; the cursor's own position no longer matters.
  int lo = std::min(anchor, last);
  if (const auto* w = navigator.getWordAt(lo); w && w->continuationOf >= 0) lo = w->continuationOf;
  HighlightContinueResult result;
  result.startWordIndex = charLoOf(lo);
  result.pageTokenCount = charHiOf(last) + 1;
  result.previewText = navigator.buildPhrase(lo, last);
  SdDebugLog::log("DWS", "highlight continues sw=%d tokens=%d", result.startWordIndex, result.pageTokenCount);
  navigator.endMultiSelect();
  setResult(ActivityResult{std::move(result)});
  finish();
}

// ---------------------------------------------------------------------------
// Inline gloss box
// ---------------------------------------------------------------------------

int DictionaryWordSelectActivity::measureGlossWidth(void* ctx, const char* text, EpdFontFamily::Style style, bool) {
  auto* self = static_cast<DictionaryWordSelectActivity*>(ctx);
  // Only ever called from inside DictGloss::fit, which only runs with a gloss allocated.
  return self->renderer.getTextAdvanceX(self->gloss_->fontId, text, style, self->gloss_->tracking);
}

void DictionaryWordSelectActivity::resolveGlossFont() {
  if (!gloss_) return;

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
  if (fontId == gloss_->fontId && lineHeight == gloss_->lineHeight && tracking == gloss_->tracking) return;

  gloss_->fontId = fontId;
  gloss_->tracking = tracking;
  gloss_->lineHeight = lineHeight;
  gloss_->hanInkHeight = 0;  // re-measured for the new font by measureHanInk
  gloss_->bandHeight = 0;
  gloss_->cellHeight = 0;
  gloss_->rowsHeight = DictGloss::GlossResult::kDefaultRows * gloss_->lineHeight;
  gloss_->baseHeight = gloss_->rowsHeight + 2 * (kGlossPad + kGlossFrame);
  gloss_->height = gloss_->baseHeight;
  // Height budget for an enlarged cell: the rows it spans, over the font's own ascender, which is
  // what a Han glyph fills. Width is settled per token in planGlossCells.
  gloss_->ascender = renderer.getFontAscenderSize(fontId);
  // A dictionary size well above the reader's can make the box too tall for the page to be worth
  // reading around; when it is, the box is simply not drawn (see drawGloss). The worst case is
  // the box plus its clearance plus the selected row and one more row of context still visible —
  // which is what minTextRoom holds. Per-selection placement is stricter still (placeGloss).
  gloss_->fits = gloss_->bottomLimit - gloss_->topY >= gloss_->baseHeight + kGlossClearance + gloss_->minTextRoom;
  // Metrics changed, so the rows wrapped at the old ones are wrong. Forcing a re-peek is cheaper
  // to reason about than re-wrapping from a buffer fit() has already compacted in place.
  gloss_->forFlatIdx = -1;
  LOG_DBG("DGL", "font=%d lh=%d h=%d fits=%d", fontId, gloss_->lineHeight, gloss_->height, gloss_->fits ? 1 : 0);
}

void DictionaryWordSelectActivity::planGlossCells(const char* token, const char* entry) {
  const int innerW = gloss_->width - 2 * (kGlossFrame + kGlossPad);

  // Flowed layout is the default and the fallback for every decline below: the whole box is text,
  // exactly as it was before the columns existed.
  gloss_->tokenCp = 0;
  gloss_->tokenCp2 = 0;
  gloss_->variantCp = 0;
  gloss_->dropField = false;
  gloss_->cellInk = 0;
  gloss_->cellCount = 0;
  gloss_->cellW = 0;
  gloss_->textX = gloss_->x + kGlossFrame + kGlossPad;
  gloss_->wrapWidth = innerW;
  gloss_->readingInCell = false;
  gloss_->readingPartial = false;
  gloss_->cellReading[0] = '\0';
  gloss_->tokenCellW = 0;
  gloss_->height = gloss_->baseHeight;
  gloss_->bandCount = 0;
  gloss_->bandMore = false;
  gloss_->bandWholeReading = false;
  // A grammar pattern (前に) is read as a phrase, not as characters to enlarge.
  if (gloss_->grammarStop) return;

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
  if (gloss_->ascender <= 0 || !measureHanInk()) return;
  const int hanInk = gloss_->hanInkHeight;

  // Only the characters the cell draws, which may be fewer than the token (kana dropped). Measured
  // off the advance table, which the prewarm has already made resident for this token — no glyph
  // load, so this costs nothing on the per-keypress path.
  char cellText[9];
  int cellBytes = utf8EncodeCodepoint(cp, cellText);
  if (tokenLen > 1) cellBytes += utf8EncodeCodepoint(tokenCps[1], cellText + cellBytes);
  cellText[cellBytes] = '\0';
  const int advance = renderer.getTextAdvanceX(gloss_->fontId, cellText, EpdFontFamily::REGULAR);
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
  if (kanjiTotal >= 3 && gloss_->bandPlaceable &&
      planGlossBand(token, entry, bookLang == static_cast<uint8_t>(DictLang::Japanese))) {
    gloss_->dropField = fieldIsToken;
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
  gloss_->readingPartial = partial && readingW > 0;
  // The cell spans the box's whole inside, which may be taller than the rows (cellHeight).
  const int areaHeight = gloss_->baseHeight - 2 * (kGlossPad + kGlossFrame);

  // Widest arrangement that still leaves a definition worth reading, preferring to keep both
  // characters over keeping them large — a variant shown small beats a variant not shown. The
  // reading above the character outranks both: the first pass only takes arrangements with room
  // for it, so a font whose Han ink fills the rows (a GB Kaiti) drops to 2x rather than pushing the
  // pinyin into the text. The token cell widens to the reading if it needs to.
  for (int pass = readingW > 0 ? 1 : 0; pass >= 0; pass--) {
    for (int cells = variantCp != 0 ? 2 : 1; cells >= 1; cells--) {
      for (int px = gloss_->cellInkMax; px > 0; px = nextCellInk(px, hanInk, gloss_->ttfInk)) {
        const int cellW = advance * px / hanInk;
        // Headroom above the ink once the glyph is bottom-aligned in the box: room for the
        // reading's ascent plus a descender allowance, so a j/g/y cannot touch the character.
        const bool readingFitsAbove =
            readingW > 0 && areaHeight - kCellBottomGap - px >= readingLineHeight(gloss_->ascender);
        if (pass == 1 && !readingFitsAbove) continue;
        // Without the reading the glyph's whole em (its ascender, scaled) is centred in the box.
        if (pass == 0 && gloss_->ascender * px / hanInk > areaHeight) continue;
        for (int withReading = pass; withReading == pass; withReading--) {
          const int tokenCellW = withReading ? std::max(cellW, readingW) : cellW;
          const int used = tokenCellW + kGlossCellGap + (cells - 1) * (cellW + kGlossCellGap);
          const int textW = innerW - used;
          if (textW < kGlossMinTextWidth) continue;
          if (textW * kGlossTextWidthDen < innerW * kGlossTextWidthNum) continue;

          gloss_->tokenCp = cp;
          gloss_->tokenCp2 = tokenLen > 1 ? tokenCps[1] : 0;
          gloss_->variantCp = cells > 1 ? variantCp : 0;
          gloss_->dropField = cells > 1 || fieldIsToken;
          gloss_->cellInk = px;
          gloss_->cellCount = cells;
          gloss_->cellW = cellW;
          gloss_->tokenCellW = tokenCellW;
          gloss_->readingInCell = withReading != 0;
          gloss_->textX = gloss_->x + kGlossFrame + kGlossPad + used;
          gloss_->wrapWidth = textW;
          return;
        }
      }
    }
  }
}

bool DictionaryWordSelectActivity::planGlossBand(const char* token, const char* entry, const bool japanese) {
  constexpr int kMax = GlossState::kMaxBandChars;
  if (gloss_->ascender <= 0 || !measureHanInk()) return false;
  const int hanInk = gloss_->hanInkHeight;
  const int innerW = gloss_->width - 2 * (kGlossFrame + kGlossPad);

  // Characters and their syllables (host-tested in DictGloss::planBand), then widths here.
  const int readingW = prepareCellReading(entry, 0);
  DictGloss::BandPlan plan;
  if (!DictGloss::planBand(token, japanese, readingW > 0 ? gloss_->cellReading : "", plan)) return false;
  static_assert(DictGloss::BandPlan::kMaxChars == kMax, "band arrays share one size");
  int count = plan.count;
  bool more = plan.more;
  const bool paired = plan.paired;
  const int kanjiTotal = plan.kanjiTotal;
  const int syllables = plan.syllables;
  int advance[kMax] = {};  // each character at the font's own size
  int sylW[kMax] = {};
  for (int i = 0; i < count; i++) {
    gloss_->bandCps[i] = plan.cps[i];
    gloss_->sylStart[i] = plan.sylStart[i];
    gloss_->sylLen[i] = plan.sylLen[i];
    char one[5];
    one[utf8EncodeCodepoint(plan.cps[i], one)] = '\0';
    advance[i] = renderer.getTextAdvanceX(gloss_->fontId, one, EpdFontFamily::REGULAR);
    if (advance[i] <= 0) return false;
    if (plan.sylLen[i] > 0) {
      char* const s = gloss_->cellReading + plan.sylStart[i];
      const char saved = s[plan.sylLen[i]];
      s[plan.sylLen[i]] = '\0';
      sylW[i] = renderer.getTextAdvanceX(gloss_->fontId, s, EpdFontFamily::REGULAR, gloss_->tracking);
      s[plan.sylLen[i]] = saved;
    }
  }
  const auto setWidths = [&](const int px) {
    for (int i = 0; i < count; i++) {
      gloss_->bandColW[i] = static_cast<int16_t>(std::max(advance[i] * px / hanInk, sylW[i]));
    }
  };
  const int ellipsisW = renderer.getTextAdvanceX(gloss_->fontId, kBandEllipsis, EpdFontFamily::REGULAR);
  const auto widthOf = [&](const int n) {
    int w = 0;
    for (int i = 0; i < n; i++) w += gloss_->bandColW[i] + (i > 0 ? kBandColGap : 0);
    return w;
  };
  // The largest size the whole word fits at; at the smallest, columns that do not fit come off
  // the end, leaving room for an ellipsis.
  int px = gloss_->cellInkMax;
  for (int next = px; next > 0; next = nextCellInk(next, hanInk, gloss_->ttfInk)) {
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
  gloss_->bandInk = px;

  gloss_->bandCount = count;
  gloss_->bandMore = more;
  gloss_->bandWholeReading = !paired && readingW > 0 && readingW <= innerW;
  gloss_->readingInCell = paired || gloss_->bandWholeReading;
  gloss_->readingPartial = false;
  gloss_->height = gloss_->bandHeight;
  SdDebugLog::log("DGL", "band n=%d px=%d more=%d syl=%s kanji=%d/%d w=%d h=%d", count, px, more ? 1 : 0,
                  paired ? "paired" : (gloss_->bandWholeReading ? "whole" : "none"), kanjiTotal, syllables,
                  widthOf(count), gloss_->height);
  return true;
}

bool DictionaryWordSelectActivity::measureHanInk() {
  if (gloss_->hanInkHeight > 0) return true;
  constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
  // 中, not 漢: a simplified-Chinese font may lack the traditional 漢, and the fallback glyph's ink
  // box then placed the enlarged character outside the box (pinyin drawn, no character).
  renderer.ensureSdCardFontReady(gloss_->fontId, "\xe4\xb8\xad", kRegularOnly);  // 中
  int left = 0;
  int width = 0;
  int top = 0;
  int height = 0;
  if (!renderer.getGlyphMetrics(gloss_->fontId, 0x4E2D, EpdFontFamily::REGULAR, &left, &width, &top, &height) ||
      height <= 0) {
    return false;
  }
  gloss_->hanInkTop = top;
  gloss_->hanInkHeight = height;
  gloss_->ttfInk = renderer.isTtfGlyph(gloss_->fontId, 0x4E2D);
  gloss_->cellInkMax =
      gloss_->ttfInk ? kGlossCellInk : std::clamp(kGlossCellInk / height, 2, kGlossMaxCellScale) * height;
  gloss_->bandHeight = bandStripHeight(gloss_->ascender, gloss_->cellInkMax) +
                       GlossState::kBandRows * gloss_->lineHeight + 2 * (kGlossPad + kGlossFrame);
  // The cell's ink sits on the box's bottom with the reading above it (see planGlossCells).
  gloss_->cellHeight =
      std::max(gloss_->rowsHeight, gloss_->cellInkMax + readingLineHeight(gloss_->ascender) + kCellBottomGap) +
      2 * (kGlossPad + kGlossFrame);
  SdDebugLog::log("DGL", "han ink=%d+%d ttf=%d px=%d cell h=%d band h=%d rows h=%d", top, height,
                  gloss_->ttfInk ? 1 : 0, gloss_->cellInkMax, gloss_->cellHeight, gloss_->bandHeight,
                  gloss_->baseHeight);
  return true;
}

int DictionaryWordSelectActivity::prepareCellReading(const char* entry, const int maxSyllables) {
  if (entry == nullptr) return 0;
  const DictGloss::ReadingSpan reading = DictGloss::findReading(entry);
  if (!reading.found || reading.len < 3) return 0;
  const size_t len = reading.len - 2;  // between the brackets
  if (len >= sizeof(gloss_->cellReading)) return 0;

  if (!measureHanInk()) return 0;

  memcpy(gloss_->cellReading, entry + reading.start + 1, len);
  gloss_->cellReading[len] = '\0';
  // Only the first maxSyllables space-separated syllables (the characters the cell shows).
  if (maxSyllables > 0) {
    int seen = 0;
    for (size_t i = 0; i < len; i++) {
      if (gloss_->cellReading[i] != ' ') continue;
      if (++seen == maxSyllables) {
        gloss_->cellReading[i] = '\0';
        break;
      }
    }
  }
  // As the pinyin JMdict and st-zh-cedict write it, whatever the dictionary: "zhōng1", not "Zhōng1" or "zhōng".
  DictGloss::normalizeCellPinyin(gloss_->cellReading, sizeof(gloss_->cellReading));
  const int width =
      renderer.getTextAdvanceX(gloss_->fontId, gloss_->cellReading, EpdFontFamily::REGULAR, gloss_->tracking);
  if (width > 0) return width;
  gloss_->cellReading[0] = '\0';
  return 0;
}

void DictionaryWordSelectActivity::initGloss() {
  if (mode_ != Mode::Dictionary) return;  // quote selection looks nothing up
  if (!SETTINGS.getReaderInlineGloss()) return;
  if (navigator.isEmpty()) return;

  // Gate: plain-text dictionaries only. A folder named "st-" is that group by convention
  // (DictionaryRegistry.h:49); a declared sametypesequence of 'm' says the same thing, and is
  // checked second because the .ifo field is optional and often absent or wrong — which is why
  // the folder-name rule replaced it for grouping in the first place. Markup dictionaries need
  // DictHtmlRenderer's expat arena (~6.9 KB retained, DictHtmlRenderer.h:47-56) on the heap this
  // screen has least of, so they stay out until that headroom is measured.
  //
  // Note the book's script is deliberately NOT part of this gate: a CJK page read with a markup
  // dictionary still could not be rendered here, so the script decides nothing on its own.
  std::string dictPath = Dictionary::activeDictPath(cachePath.c_str());
  // The gloss reads the book's own dictionary. A fallback promotion belongs to the definition it
  // answered (an English word's, in a bilingual book), and in a Chinese or Japanese book a
  // Latin-script dictionary answers only the other language's words, which have no box.
  const uint8_t lang = Dictionary::bookLang();
  const bool cjkBook =
      lang == static_cast<uint8_t>(DictLang::Chinese) || lang == static_cast<uint8_t>(DictLang::Japanese);
  if (Dictionary::sessionPathIsFallbackPromotion() ||
      (cjkBook && DictionaryRegistry::langForBasePath(dictPath) == DictLang::Other)) {
    std::string own = Dictionary::readDictPath(cachePath.c_str());
    SdDebugLog::log("DGL", "gloss dict %s -> %s (promotion=%d)", dictPath.c_str(), own.c_str(),
                    Dictionary::sessionPathIsFallbackPromotion() ? 1 : 0);
    if (!own.empty()) dictPath = std::move(own);
  }
  SdDebugLog::log("DGL", "gloss dict=%s other=%s", dictPath.c_str(), Dictionary::bookOtherDict());
  if (dictPath.empty()) return;
  const int regIdx = dictionaryRegistry.indexOf(dictPath);
  bool plainDict = regIdx >= 0 && dictionaryRegistry.getEntries()[regIdx].nameIsSt;
  if (!plainDict && !plainDictProbeCached(dictPath.c_str(), plainDict)) {
    // 608 bytes, so heap rather than the 256-byte stack budget (Dictionary.h:130-138). Once per
    // session, never per cursor move.
    auto info = makeUniqueNoThrow<DictInfo>();
    if (!info) {
      LOG_ERR("DGL", "OOM: DictInfo");
      return;
    }
    if (!Dictionary::readInfoInto(dictPath.c_str(), *info)) return;  // unreadable: do not cache
    plainDict = info->sametypesequence[0] == 'm';
    rememberPlainDictProbe(dictPath.c_str(), plainDict);
  }
  if (!plainDict) {
    LOG_DBG("DGL", "off: not a plain-text dictionary");
    return;
  }

  // Heap floor. First estimates, same standing as the other gates on this screen
  // (DictionaryDefinitionActivity.cpp:388): GlossState is ~1.2 KB and the peek allocates only
  // the transient strings DictLayout's wrapper makes. Tune from the logged values.
  constexpr size_t kMinFreeForGloss = 8 * 1024;
  constexpr size_t kMinBlockForGloss = 4 * 1024;
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (freeHeap < kMinFreeForGloss || largestBlock < kMinBlockForGloss) {
    LOG_ERR("DGL", "off: free=%u largest=%u (need %u/%u)", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(largestBlock), static_cast<unsigned>(kMinFreeForGloss),
            static_cast<unsigned>(kMinBlockForGloss));
    return;
  }

  // Geometry. Orientation-aware exactly as the definition viewer composes it
  // (DictionaryDefinitionActivity.cpp:347-385): the panel's physical viewable area first, then
  // the reader's own margin, then the button-hint chrome — which is a bottom band in Portrait,
  // also a top band when Inverted, and a side column in both Landscapes. Nothing here assumes
  // a screen size: X3 (792x528) and X4 (800x480) share one binary.
  //
  // Only the horizontal extents and the vertical limits the box may not cross are settled here.
  // Everything that depends on the box's own line height belongs to resolveGlossFont(), because
  // that height follows the definition font and the definition font can change mid-session.
  const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId());
  int bezelTop, bezelRight, bezelBottom, bezelLeft;
  renderer.getOrientedViewableTRBL(&bezelTop, &bezelRight, &bezelBottom, &bezelLeft);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto orient = renderer.getOrientation();
  const bool isLandscapeCw = orient == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orient == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isInverted = orient == GfxRenderer::Orientation::PortraitInverted;
  const int sideGutter = (isLandscapeCw || isLandscapeCcw) ? metrics.sideButtonHintsWidth : 0;
  const int hintBand = metrics.buttonHintsHeight + metrics.verticalSpacing;

  const int x = marginLeft + (isLandscapeCw ? sideGutter : 0);
  const int rightInset = bezelRight + SETTINGS.getReaderScreenMargin() + (isLandscapeCcw ? sideGutter : 0);
  const int width = renderer.getScreenWidth() - x - rightInset;
  const int topY = std::max(marginTop, bezelTop + (isInverted ? hintBand : 0));
  // The box stays clear of the status bar when that is kept on screen.
  const int bottomLimit =
      renderer.getScreenHeight() - bezelBottom - std::max(hintBand, statusBarPainter_.fn ? reservedBottomHeight_ : 0);

  if (width < kGlossMinWidth) {
    LOG_DBG("DGL", "off: no room (w=%d)", width);
    return;
  }

  auto state = makeUniqueNoThrow<GlossState>();
  if (!state) {
    LOG_ERR("DGL", "OOM: GlossState (%u bytes)", static_cast<unsigned>(sizeof(GlossState)));
    return;
  }

  // One ctx for the whole session: .idx and the page index stay open, so a cursor move costs
  // one seek+scan instead of the four SD opens a fresh locate() pays (Dictionary.h:140-155).
  if (!Dictionary::openLookupCtxAt(state->ctx, dictPath.c_str())) {
    LOG_DBG("DGL", "off: dictionary unreadable");
    return;
  }
  // Without a page index, locate() degrades to a full .idx scan. On this synchronous
  // per-keypress path that is a watchdog risk, not just slow, so decline instead.
  if (!state->ctx.hasPageIndex) {
    LOG_DBG("DGL", "off: no page index (.idx.oft/.cspt) — run Prepare on this dictionary");
    return;
  }
  char dictFilePath[160];
  snprintf(dictFilePath, sizeof(dictFilePath), "%s.dict", state->ctx.base);
  if (!Storage.openFileForRead("DGL", dictFilePath, state->dict)) {
    LOG_DBG("DGL", "off: %s will not open", dictFilePath);
    return;
  }

  state->bookDictHash = DictUtils::dictHashOfPath(dictPath);
  state->x = x;
  state->width = width;
  state->topY = topY;
  state->bottomLimit = bottomLimit;
  // Two rows of the reader's own text, since that is what the box is measured against covering.
  state->minTextRoom = 2 * lineHeight;

  gloss_ = std::move(state);
  loadGlossCards();
  resolveGlossFont();

  // A page that cannot show the box plus two rows of text outside it gets no box at all, rather
  // than one covering everything there is to read.
  if (!gloss_->fits) {
    LOG_DBG("DGL", "off: no room (h=%d page=%d)", gloss_->height, bottomLimit - topY);
    gloss_.reset();
    return;
  }

  // On a C3 board the box leaves the page scan too little heap for every dictionary's caches;
  // without them a scan is slower but never starves (see DictIndex::setLowMemory).
  if (FREEINK_MCU_C3) DictIndex::setLowMemory(true);

  // The miss label is constant, so warm it once here instead of on the first miss — where it
  // would land in the middle of a frame the user is waiting on.
  constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
  renderer.ensureSdCardFontReady(gloss_->fontId, tr(STR_DICT_NOT_FOUND), kRegularOnly);
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->prewarmCache(gloss_->fontId, tr(STR_DICT_NOT_FOUND), kRegularOnly);
  }

  LOG_DBG("DGL", "on: w=%d h=%d top=%d bottom=%d cjk=%d/%d", width, gloss_->height, topY, bottomLimit, cjkTokenCount_,
          selectableTokenCount_);
}

bool DictionaryWordSelectActivity::rangeIsCjk(const int lo, const int hi) const {
  for (int i = lo; i <= hi; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w) return false;
    bool isCjk = false;
    if (!PageTokens::isSelectable(navigator.getLookup(*w), w->lookupLen, isCjk) || !isCjk) return false;
  }
  return true;
}

bool DictionaryWordSelectActivity::glossRangeAllowed(const int anchor, const int cursor) {
  if (!gloss_ || anchor == cursor) return true;
  const int lo = std::min(anchor, cursor);
  const int hi = std::max(anchor, cursor);
  if (!rangeIsCjk(lo, hi)) {
    SdDebugLog::log("DGL", "range lo=%d hi=%d ok (not cjk)", lo, hi);
    return true;
  }
  const std::string phrase = Dictionary::cleanWord(navigator.buildPhrase(lo, hi));
  // Characters, not tokens: a merged token is a whole word.
  int chars = 0;
  for (const char c : phrase) chars += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  if (chars > kMaxGlossRangeChars || phrase.empty()) {
    SdDebugLog::log("DGL", "range lo=%d hi=%d refused why=%s", lo, hi, phrase.empty() ? "empty" : "cap");
    return false;
  }
  // Every step within the cap stands; a phrase no headword starts with is reported by the box
  // as not found. Probed here for the trace — the peek that follows reads the cached answer.
  const auto& probe = probeGlossRange(lo, hi, phrase);
  SdDebugLog::log("DGL", "range '%s' why=%s page=%lu-%lu scanned=%u stop=%c at='%s'", phrase.c_str(),
                  probe.isPrefix ? (probe.exact ? "word" : "prefix") : "none",
                  static_cast<unsigned long>(probe.startByte), static_cast<unsigned long>(probe.endByte),
                  static_cast<unsigned>(probe.scanned), probe.stop, probe.stopWord);
  return true;
}

const Dictionary::PrefixProbe& DictionaryWordSelectActivity::probeGlossRange(const int lo, const int hi,
                                                                             const std::string& phrase) {
  if (lo != gloss_->probeLo || hi != gloss_->probeHi || gloss_->useAlt != gloss_->probeAlt) {
    gloss_->probe = Dictionary::probePrefixIn(glossCtx(), phrase.c_str());
    gloss_->probeLo = lo;
    gloss_->probeHi = hi;
    gloss_->probeAlt = gloss_->useAlt;
  }
  return gloss_->probe;
}

size_t DictionaryWordSelectActivity::readGlossPhraseEntry(const int lo, const int hi, const std::string& phrase,
                                                          const bool cjk) {
  // A partial match is marked by this prefix on the entry text itself, so fit() wraps it with the
  // rest and no layout changes. ASCII: the definition fonts draw a missing glyph as a bare '?'.
  static constexpr char kPartialMark[] = "~ ";
  static constexpr size_t kPartialMarkLen = sizeof(kPartialMark) - 1;
  // SSO-sized for up to five CJK characters; a longer range costs one short allocation per step.
  std::string probe = phrase;
  bool partial = false;
  while (!probe.empty()) {
    // The whole range was just probed by the step check; only the shorter fallbacks read SD.
    const auto hit = partial ? Dictionary::probePrefixIn(glossCtx(), probe.c_str()) : probeGlossRange(lo, hi, probe);
    // Nothing starts with the whole phrase: that is a miss, not a partial of a shorter word.
    if (!partial && !hit.isPrefix) return 0;
    if (hit.exact) {
      const size_t lead = partial ? kPartialMarkLen : 0;
      if (partial) memcpy(gloss_->raw, kPartialMark, kPartialMarkLen);
      const size_t n =
          DictGloss::readEntryAt(glossDictFile(), hit.offset, hit.size, gloss_->raw + lead, sizeof(gloss_->raw) - lead);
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

void DictionaryWordSelectActivity::loadGlossCards() {
  gloss_->cardDictCount = 0;
  cardRangeCount_ = 0;
  if (cachePath.empty()) return;

  // Each page token's normalised hash and kept length, so a card word is matched against the
  // page by hash alone: open on a token equal to the word's first character, then chain the
  // following tokens' bytes into the same FNV (the LookupMarks rule, punctuation skipped).
  // 8 bytes a token, freed on return; without it the feature is simply off for this page.
  struct TokenHash {
    uint32_t hash;
    uint16_t len;
  };
  const int n = navigator.wordCount();
  auto tokens = makeUniqueNoThrow<TokenHash[]>(static_cast<size_t>(n > 0 ? n : 1));
  if (!tokens) LOG_ERR("DGL", "OOM: token hashes (%d)", n);
  for (int i = 0; tokens && i < n; i++) {
    const auto* w = navigator.getWordAt(i);
    tokens[i].len = 0;
    tokens[i].hash =
        LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, navigator.getLookup(*w), w->lookupLen, &tokens[i].len);
  }

  struct Ctx {
    DictionaryWordSelectActivity* self;
    const TokenHash* tokens;
    int n;
    int next;  // ring cursor: past the cap, later cards replace earlier ones
  } c{this, tokens.get(), tokens ? n : 0, 0};
  FlashcardDeck::forEachCardDict(
      cachePath,
      [](void* raw, const char* word, const int wordLen, const uint32_t dictHash) {
        auto* cc = static_cast<Ctx*>(raw);
        auto* self = cc->self;
        GlossState* g = self->gloss_.get();
        if (wordLen <= 0) return true;
        uint16_t byteLen = 0;
        const uint32_t wordHash =
            LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, word, static_cast<size_t>(wordLen), &byteLen);
        if (dictHash != 0 && dictHash != g->bookDictHash) {
          GlossCardDict& e = g->cardDicts[cc->next];
          e.wordHash = wordHash;
          e.byteLen = byteLen;
          e.dictHash = dictHash;
          cc->next = (cc->next + 1) % kMaxGlossCardDicts;
          if (g->cardDictCount < kMaxGlossCardDicts) g->cardDictCount++;
        }

        // Every place this word is printed on the page, as a flat token range of two or more.
        const auto lead = static_cast<unsigned char>(word[0]);
        const size_t headLen = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
        const uint32_t headHash = LookupMarks::hashWord(word, std::min(headLen, static_cast<size_t>(wordLen)));
        for (int i = 0; i < cc->n && self->cardRangeCount_ < kMaxCardRanges; i++) {
          if (cc->tokens[i].hash != headHash) continue;
          uint32_t h = cc->tokens[i].hash;
          uint16_t len = cc->tokens[i].len;
          int j = i;
          while (len < byteLen && j + 1 < cc->n) {
            j++;
            const auto* w = self->navigator.getWordAt(j);
            h = LookupMarks::hashAppend(h, self->navigator.getLookup(*w), w->lookupLen, &len);
          }
          if (j == i || len != byteLen || h != wordHash) continue;
          self->cardRanges_[self->cardRangeCount_++] = {static_cast<int16_t>(i), static_cast<int16_t>(j)};
          i = j;
        }
        return true;
      },
      &c);
  SdDebugLog::log("DGL", "cards: dicts=%d ranges=%d", gloss_->cardDictCount, cardRangeCount_);
}

bool DictionaryWordSelectActivity::maybeAutoSelectCardWord() {
  if (!gloss_ || cardRangeCount_ == 0 || navigator.isMultiSelecting()) return false;
  const int cur = navigator.getCurrentFlatIndex();
  if (cur < 0) return false;
  if (suppressLo_ >= 0 && (cur < suppressLo_ || cur > suppressHi_)) suppressLo_ = suppressHi_ = -1;
  if (suppressLo_ >= 0) return false;
  int lo = -1;
  int hi = -1;
  for (int i = 0; i < cardRangeCount_; i++) {
    const CardRange& r = cardRanges_[i];
    if (cur < r.lo || cur > r.hi) continue;
    if (lo < 0 || r.hi - r.lo > hi - lo) {  // the longest card word wins: 神秘古怪 over 神秘
      lo = r.lo;
      hi = r.hi;
    }
  }
  if (lo < 0) return false;
  navigator.beginMultiSelectAt(lo);
  navigator.selectFlatIndex(hi);
  autoLo_ = lo;
  autoHi_ = hi;
  return true;
}

void DictionaryWordSelectActivity::leaveAutoRange() {
  const int cur = navigator.getCurrentFlatIndex();
  const int lo = autoLo_;
  const int hi = autoHi_;
  navigator.endMultiSelect();
  autoLo_ = autoHi_ = -1;
  // A step that stayed inside the word -- the word axis backwards, or a row step landing on
  // another line of the same wrapped word -- cancels the whole-word selection: its last token,
  // alone, and no re-selecting it until the cursor leaves.
  if (cur >= lo && cur < hi) {
    navigator.selectFlatIndex(hi);
    suppressLo_ = lo;
    suppressHi_ = hi;
  }
}

void DictionaryWordSelectActivity::selectGlossDict(const std::string& token) {
  gloss_->useAlt = false;
  if (token.empty()) return;
  if (gloss_->cardDictCount > 0) {
    uint16_t len = 0;
    const uint32_t h = LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, token.c_str(), token.size(), &len);
    for (int i = 0; i < gloss_->cardDictCount; i++) {
      const GlossCardDict& e = gloss_->cardDicts[i];
      if (e.wordHash != h || e.byteLen != len) continue;
      gloss_->useAlt = openGlossAltDict(e.dictHash);
      return;
    }
  }
  // A word of a bilingual book's other language reads from that language's dictionary.
  if (const char* other = Dictionary::otherDictFor(token.c_str())) {
    const int idx = dictionaryRegistry.indexOf(other);
    if (idx >= 0) {
      gloss_->useAlt =
          openGlossAltDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
    }
  }
}

bool DictionaryWordSelectActivity::useGrammarGlossDict() {
  const int idx = DictTabs::grammarDictIndex();
  if (idx < 0) return false;
  gloss_->useAlt = openGlossAltDict(DictionaryRegistry::nameHash(dictionaryRegistry.getEntries()[idx].name.c_str()));
  return gloss_->useAlt;
}

bool DictionaryWordSelectActivity::openGlossAltDict(const uint32_t dictHash) {
  if (gloss_->alt && gloss_->alt->hash == dictHash) return gloss_->alt->ok;
  if (!gloss_->alt) {
    gloss_->alt = makeUniqueNoThrow<GlossAltDict>();
    if (!gloss_->alt) {
      LOG_ERR("DGL", "OOM: GlossAltDict (%u bytes)", static_cast<unsigned>(sizeof(GlossAltDict)));
      return false;
    }
  }
  GlossAltDict& alt = *gloss_->alt;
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

size_t DictionaryWordSelectActivity::readGlossFallback(const std::string& token) {
  const int start = dictionaryRegistry.indexOfHash(gloss_->bookDictHash);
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
    if (hash == gloss_->bookDictHash || !openGlossAltDict(hash)) return 0;
    const size_t got =
        DictGloss::readEntry(gloss_->alt->ctx, gloss_->alt->dict, token.c_str(), gloss_->raw, sizeof(gloss_->raw));
    if (got > 0) return got;
    if (!formsBuilt) {
      DictGloss::deinflectedForms(token, forms, classes, mustFit);
      formsBuilt = true;
    }
    for (size_t i = 0; i < forms.size(); i++) {
      const size_t n =
          DictGloss::readEntry(gloss_->alt->ctx, gloss_->alt->dict, forms[i].c_str(), gloss_->raw, sizeof(gloss_->raw));
      if (n == 0 || (mustFit[i] && !DictGloss::entryFitsCondition(gloss_->raw, n, classes[i])) ||
          DictGloss::kanaTokenHitKanjiWord(forms[i].c_str(), gloss_->raw)) {
        continue;
      }
      return n;
    }
    return 0;
  };
  // The last dictionary that answered first: its files are still open, so it costs one probe. Not
  // a names dictionary: after ハリー it would answer 親子 with name readings ahead of JMdict.
  const int stickyIdx = gloss_->fallbackHash != 0 ? dictionaryRegistry.indexOfHash(gloss_->fallbackHash) : -1;
  const bool stickyIsNames = stickyIdx >= 0 && entries[stickyIdx].name.find("names") != std::string::npos;
  if (gloss_->fallbackHash != 0 && !stickyIsNames) {
    if (const size_t n = probe(gloss_->fallbackHash)) {
      gloss_->useAlt = true;
      return n;
    }
  }
  // Book notes first: they hold the book's own names, which the general dictionaries lack, and a
  // notes dictionary is small, so the probe is cheap. They do not count against the hop limit.
  for (int idx = dictionaryRegistry.nextEntryIndexInGroup(start); idx >= 0 && idx != start;
       idx = dictionaryRegistry.nextEntryIndexInGroup(idx)) {
    if (entries[idx].name.find("booknotes") == std::string::npos) continue;
    const uint32_t hash = DictionaryRegistry::nameHash(entries[idx].name.c_str());
    if (hash == gloss_->fallbackHash && !stickyIsNames) continue;  // tried above
    if (const size_t n = probe(hash)) {
      gloss_->fallbackHash = hash;
      gloss_->useAlt = true;
      SdDebugLog::log("DGL", "fallback %s (notes) %lums", entries[idx].name.c_str(), millis() - t0);
      return n;
    }
  }
  int tried = 0;
  for (int idx = start; tried < kMaxGlossFallbacks;) {
    idx = dictionaryRegistry.nextEntryIndexInGroup(idx);
    if (idx < 0 || idx == start) break;
    const uint32_t hash = DictionaryRegistry::nameHash(entries[idx].name.c_str());
    if ((hash == gloss_->fallbackHash && !stickyIsNames) || entries[idx].name.find("booknotes") != std::string::npos) {
      continue;
    }
    tried++;
    if (const size_t n = probe(hash)) {
      gloss_->fallbackHash = hash;
      gloss_->useAlt = true;
      SdDebugLog::log("DGL", "fallback %s hop=%d %lums", entries[idx].name.c_str(), tried, millis() - t0);
      return n;
    }
  }
  SdDebugLog::log("DGL", "fallback miss tried=%d %lums", tried, millis() - t0);
  return 0;
}

bool DictionaryWordSelectActivity::updateGloss(int currIdx, int selectionLineHeight) {
  if (!gloss_) return false;
  if (currIdx < 0 || controller.isActive() || lookupStarting_) {
    gloss_->place = false;
    return false;
  }
  const auto* w = navigator.getWordAt(currIdx);
  if (!w) {
    gloss_->place = false;
    return false;
  }

  // Before the peek: it decides the wrap width's line count and can force a re-peek.
  resolveGlossFont();

  // Placement. Directly above the selected row by preference — that covers rows already read —
  // and directly below when the selection sits too near the top for the box to fit above.
  // kGlossClearance is not cosmetic: HighlightSnapshot::capture snaps its rectangle outward to
  // byte boundaries along the panel-memory x-axis, which is the screen VERTICAL axis in Portrait,
  // so a box within ~7 px of the highlight can be captured with it and pasted back stale later
  // (WordSelectNavigator.h:215-231). Keeping the gap here makes that unreachable by construction.
  //
  // Anchored to the ROW, not to the word: words are grouped into a row with a 2 px tolerance
  // (WordSelectNavigator.cpp:41), so anchoring to the word's own screenY would shift the box a
  // pixel or two on a plain left/right step — and every shift is a strip restore and a clean
  // refresh. Anchored to the row, a scan along one row leaves the box perfectly still.
  // A range places against its whole extent — above its first row or below its last — so the
  // box can never sit inside the highlight.
  const int anchor = navigator.isMultiSelecting() ? navigator.getAnchorFlatIndex() : -1;
  const bool ranged = anchor >= 0 && anchor != currIdx && navigator.getWordAt(anchor) != nullptr;
  // No box for a single word of the book's other language: Confirm or a tap opens its page.
  if (!ranged && isOtherLangWordAt(currIdx)) {
    gloss_->place = false;
    return false;
  }
  // A long word's headword band makes the box taller, so whether one fits here is decided now,
  // before the peek that chooses between band and side cell.
  const uint8_t bookLang = Dictionary::bookLang();
  const bool cjkBook =
      bookLang == static_cast<uint8_t>(DictLang::Japanese) || bookLang == static_cast<uint8_t>(DictLang::Chinese);
  gloss_->bandPlaceable = false;
  if (cjkBook && gloss_->fits && measureHanInk()) {
    // A side cell is drawn at the same size in every book: the box grows to hold it, where the
    // page leaves the room (the same test as fits).
    if (gloss_->baseHeight < gloss_->cellHeight &&
        gloss_->bottomLimit - gloss_->topY >= gloss_->cellHeight + kGlossClearance + gloss_->minTextRoom) {
      if (gloss_->height == gloss_->baseHeight) gloss_->height = gloss_->cellHeight;
      gloss_->baseHeight = gloss_->cellHeight;
    }
    placeGlossBox(currIdx, selectionLineHeight, gloss_->bandHeight);
    gloss_->bandPlaceable = gloss_->place;
  }
  // The word on screen has a band that no longer fits beside the selection: plan it again.
  if (gloss_->height == gloss_->bandHeight && !gloss_->bandPlaceable) gloss_->forFlatIdx = -1;
  placeGlossBox(currIdx, selectionLineHeight, gloss_->height);
  const int placedHeight = gloss_->height;

  const int keyAnchor = ranged ? anchor : -1;
  if (currIdx != gloss_->forFlatIdx || keyAnchor != gloss_->forAnchorIdx) {
    gloss_->forFlatIdx = currIdx;
    gloss_->forAnchorIdx = keyAnchor;
    const unsigned long t0 = millis();
    // Through cleanWord, exactly as the Confirm path does (DictionaryLookupController's
    // lookupOrPopup). Skipping it would make the box disagree with the screen Confirm opens on
    // the very tokens cleanWord exists for — attached CJK punctuation, quotes, trailing commas —
    // reporting "not found" for a word the full lookup then finds. Short tokens stay inside the
    // std::string SSO buffer, so a CJK character or an ordinary word costs no allocation.
    const std::string token =
        Dictionary::cleanWord(ranged ? navigator.buildPhrase(anchor, currIdx) : navigator.getLookup(*w));
    size_t n = 0;
    // A range that misses is reported by name, so the user can see which phrase has no entry.
    snprintf(gloss_->missPhrase, sizeof(gloss_->missPhrase), "%s", ranged ? token.c_str() : "");
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossProbe);
    selectGlossDict(token);
    // A grammar stop (前に after 食べる) reads the grammar dictionary, unless a card chose one.
    gloss_->grammarStop = !ranged && !gloss_->useAlt && isGrammarStopAt(currIdx) && useGrammarGlossDict();
    // How the box settled, for the segmentation trace below.
    const char* via = "exact";
    std::string viaForm;
    std::string edgeForm;
    // The forms that led from the token to its entry ("negative · past"), when via is "form".
    char formNote[80] = "";
    if (token.empty() || (!ranged && DictGloss::isLoneSmallKana(token.c_str()))) {
      // nothing to look up (a lone っ/ー is a segmentation leftover, see isLoneSmallKana)
      via = "skip";
    } else if (!ranged && currIdx == navigator.firstInReadingOrder() && edgeJoinFirst(/*atStart=*/true, token) &&
               ((n = resolvePageStartWord(currIdx, token, edgeForm)) > 0 || !edgeForm.empty())) {
      // A page opening on kana is often a word's second half (た of 怒鳴った): with the previous
      // page's end it is the whole word, even where the half alone has an entry (た, the auxiliary).
      // Chinese takes the longest join at either edge outright: its words are found by longest
      // match, and a hanzi cut off a word nearly always has an entry of its own.
      // A form with no entry is a listed katakana name no dictionary holds: named in the box.
      via = "page-start";
      viaForm = edgeForm;
      if (n == 0) snprintf(gloss_->missPhrase, sizeof(gloss_->missPhrase), "%s", edgeForm.c_str());
      pageEndForm_ = edgeForm;
      pageEndIdx_ = currIdx;
    } else if (!ranged && currIdx == navigator.lastInReadingOrder() && edgeJoinFirst(/*atStart=*/false, token) &&
               ((n = resolvePageEndWord(currIdx, token, edgeForm)) > 0 || !edgeForm.empty())) {
      via = "page-end";
      viaForm = edgeForm;
      if (n == 0) snprintf(gloss_->missPhrase, sizeof(gloss_->missPhrase), "%s", edgeForm.c_str());
      pageEndForm_ = edgeForm;
      pageEndIdx_ = currIdx;
    } else if (ranged) {
      const int lo = std::min(anchor, currIdx);
      const int hi = std::max(anchor, currIdx);
      n = readGlossPhraseEntry(lo, hi, token, rangeIsCjk(lo, hi));
    } else {
      n = DictGloss::readEntry(glossCtx(), glossDictFile(), token.c_str(), gloss_->raw, sizeof(gloss_->raw));
      // A conjugated Japanese word (認めない): its dictionary form, as the full lookup tries it.
      // Deinflector only -- DictIndex belongs to the page scan here. Also when the exact hit is a
      // weak one -- a kana token on a kanji word (はいた -> 排他), or a kanji token on a bare
      // interjection (来た "all right!") -- its form (履く, 来る) wins if there is one.
      const bool kanjiWordHit = n > 0 && (DictGloss::kanaTokenHitKanjiWord(token.c_str(), gloss_->raw) ||
                                          DictGloss::kanjiWordHitIsInterjection(token.c_str(), gloss_->raw, n));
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
          size_t got =
              DictGloss::readEntry(glossCtx(), glossDictFile(), form.c_str(), gloss_->raw, sizeof(gloss_->raw));
          if (got > 0 && mustFit && !DictGloss::entryFitsCondition(gloss_->raw, got, cond)) got = 0;
          if (got > 0 && DictGloss::kanaTokenHitKanjiWord(form.c_str(), gloss_->raw)) {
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
            Deinflector::describe(cands, ci, formNote, sizeof(formNote));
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
              snprintf(formNote, sizeof(formNote), "%s", inner);
            } else {
              snprintf(formNote, sizeof(formNote), "%s%s%s", kind, inner[0] ? " \xC2\xB7 " : "", inner);
            }
          }
        }
        if (n == 0 && !heldForm.empty()) {
          n = DictGloss::readEntry(glossCtx(), glossDictFile(), heldForm.c_str(), gloss_->raw, sizeof(gloss_->raw));
          via = "form-label";
          viaForm = heldForm;
        }
        // A rejected guess may have overwritten the buffer: read the exact hit back.
        if (n == 0 && kanjiWordHit) {
          n = DictGloss::readEntry(glossCtx(), glossDictFile(), token.c_str(), gloss_->raw, sizeof(gloss_->raw));
          via = "weak-kept";
        }
      }
      if (n == 0 && !gloss_->useAlt && SETTINGS.dictFallbackGroup) {
        HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossFallback);
        n = readGlossFallback(token);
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
        n = DictGloss::readEntry(glossCtx(), glossDictFile(), part.c_str(), gloss_->raw, sizeof(gloss_->raw));
      }
      // The page's last word cut by the page end (立ち止|まっていた): with the next page's text.
      // The first word, when nothing else found it, with the previous page's end.
      if (n == 0) {
        std::string form;
        n = resolvePageEndWord(currIdx, token, form);
        via = "page-end";
        if (n == 0 && form.empty()) {
          n = resolvePageStartWord(currIdx, token, form);
          via = "page-start";
        }
        if (n > 0 || !form.empty()) {
          viaForm = form;
          if (n == 0) snprintf(gloss_->missPhrase, sizeof(gloss_->missPhrase), "%s", form.c_str());
          pageEndForm_ = std::move(form);
          pageEndIdx_ = currIdx;
        } else {
          via = "exact";
        }
      }
    }
    // The forms and the grammar mark go at the start of the body, before the warm and the fit
    // read it: "(negative · past) v1 vt. to eat", "Grammar · before ~ing".
    if (n > 0 && !ranged) {
      const bool viaForms = std::strcmp(via, "form") == 0 && formNote[0];
      char note[112] = "";
      if (gloss_->grammarStop) {
        snprintf(note, sizeof(note), viaForms ? "%s (%s)" : "%s", tr(STR_GLOSS_GRAMMAR), formNote);
      } else if (viaForms) {
        snprintf(note, sizeof(note), "(%s)", formNote);
      }
      if (note[0]) n = DictGloss::insertNote(gloss_->raw, n, sizeof(gloss_->raw), note);
      if (gloss_->grammarStop) SdDebugLog::log("DGL", "grammar stop '%s' note='%s'", token.c_str(), note);
    } else if (gloss_->grammarStop && n == 0) {
      SdDebugLog::log("DGL", "grammar stop '%s' not in the grammar dictionary", token.c_str());
    }
    const unsigned long tProbe = millis();
    unsigned long tWarm = tProbe;

    // Segmentation trace: the word list is the likeliest cause of a wrong gloss in Japanese
    // (立ち止|まっていた, に|なった read as one word, ブル|ッ), so log what the cursor sat on and its
    // neighbours whenever the result is suspect -- a miss, a lone kana, or a guessed form.
    if (!ranged && !token.empty()) {
      const bool singleKana = token.size() == 3 && utf8FirstCodepoint(token.c_str()) >= 0x3041 &&
                              utf8FirstCodepoint(token.c_str()) <= 0x30FF;
      if (n == 0 || singleKana || strcmp(via, "exact") != 0) {
        const auto* prevW = navigator.getWordAt(currIdx - 1);
        const auto* nextW = navigator.getWordAt(currIdx + 1);
        SdDebugLog::log("DWS", "seg idx=%d prev='%s' cur='%s' next='%s' via=%s%s%s hit=%d", currIdx,
                        prevW ? navigator.getLookup(*prevW) : "", token.c_str(),
                        nextW ? navigator.getLookup(*nextW) : "", via, viaForm.empty() ? "" : ":", viaForm.c_str(),
                        n > 0 ? 1 : 0);
      }
    }

    // The selected character warmed on its own, on the hit path as well as the miss one. It is
    // drawn enlarged from this same font, and it is NOT reliably part of the entry below: a
    // simplified page against an entry whose headword field is the traditional form shares no
    // glyph at all. On a miss nothing else is warmed, so without this the enlarged character
    // would take SdCardFont's ~50 ms per-glyph path on the very frame that reports the miss.
    constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmToken);
    if (!token.empty()) {
      renderer.ensureSdCardFontReady(gloss_->fontId, token.c_str(), kRegularOnly);
      if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(gloss_->fontId, token.c_str(), kRegularOnly);
    }
    // A word joined across the page edge (业 -> 商业区) shows the whole word's characters in the cell,
    // so the cell and the reading above it describe the same word.
    const bool edgeWord = std::strncmp(via, "page-", 5) == 0 && !viaForm.empty();
    const std::string& cellWord = edgeWord ? viaForm : token;
    if (edgeWord) {
      renderer.ensureSdCardFontReady(gloss_->fontId, cellWord.c_str(), kRegularOnly);
      if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(gloss_->fontId, cellWord.c_str(), kRegularOnly);
    }

    if (n == 0) {
      gloss_->result.reset();
      // nullptr, not gloss_->raw: readEntry leaves the buffer holding the PREVIOUS word's entry.
      planGlossCells(token.c_str(), nullptr);
      tWarm = millis();
    } else {
      // Before any measuring, never after: a codepoint that misses here falls through to
      // SdCardFont's per-glyph path at ~50 ms each, and one CJK gloss is 30-60 glyphs. Same
      // ordering, and the same two calls, as prebuildAdvanceTable + prewarmHighlightGlyphs
      // above — advance table first (measurement), bitmaps second (drawing). Against the gloss
      // font, which is a different size from the page's, so none of the page's warm glyphs count.
      // This also covers the variant character, which is part of the entry by definition.
      HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmEntry);
      renderer.ensureSdCardFontReady(gloss_->fontId, gloss_->raw, kRegularOnly);
      if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(gloss_->fontId, gloss_->raw, kRegularOnly);

      // The reading renders bold, which is a separate glyph set. Warmed over the bracketed run
      // ALONE, never the whole entry: bold Han would double the glyph work on the one path that
      // runs per keypress, for characters that are never drawn bold. The run is ASCII and its
      // alphabet is tiny, so after the first few words it is permanently warm. Found on the raw
      // bytes, which is also where fit() decides whether the run is on the first line.
      const DictGloss::ReadingSpan reading = DictGloss::findReading(gloss_->raw);
      if (reading.found) {
        HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossWarmBold);
        constexpr uint8_t kBoldOnly = styleToBitMask(EpdFontFamily::BOLD);
        // JMdict's 【furigana】 after the pinyin is bold too: a few kana, warmed with it.
        const DictGloss::ReadingSpan furigana = DictGloss::findFurigana(gloss_->raw, reading);
        const size_t runLen = furigana.found ? furigana.start + furigana.len - reading.start : reading.len;
        char* const run = gloss_->raw + reading.start;
        const char saved = run[runLen];
        run[runLen] = '\0';
        renderer.ensureSdCardFontReady(gloss_->fontId, run, kBoldOnly);
        if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(gloss_->fontId, run, kBoldOnly);
        run[runLen] = saved;
      }
      tWarm = millis();

      // Before fit(), which compacts the buffer in place and moves every offset in it. The wrap
      // width it settles is what the entry is then wrapped to.
      HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossCells);
      planGlossCells(cellWord.c_str(), gloss_->raw);

      const DictLayout::Measurer measure{this, &DictionaryWordSelectActivity::measureGlossWidth};
      const DictLayout::WrapMetrics wrapMetrics{gloss_->wrapWidth, 0, 0, gloss_->tracking};
      // The reading leaves the rows when it is drawn above the cell, and flows inline otherwise. The
      // variant is dropped from the text exactly when it is being drawn as a cell instead.
      DictGloss::FitOptions opts;
      opts.dropLeadingField = gloss_->dropField;
      opts.omitReading = gloss_->readingInCell && !gloss_->readingPartial;
      // The box may be taller than the default rows (grown for a cell): fill what fits.
      opts.maxRows = gloss_->bandCount > 0
                         ? GlossState::kBandRows
                         : std::clamp((gloss_->baseHeight - 2 * kGlossFrame - kGlossPadTop - kGlossPad) /
                                          std::max(1, gloss_->lineHeight),
                                      1, static_cast<int>(DictGloss::GlossResult::kMaxRows));
      HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossFit);
      DictGloss::fit(gloss_->raw, wrapMetrics, measure, gloss_->result, opts);
    }
    const unsigned long tFit = millis();
    HangTrace::mark(HangTrace::Render, HangTrace::DwsGloss);
#if !DICT_GLOSS_TRACE
    // The per-move trace below is the full record; without it, only a peek slow enough to feel
    // like a hang is written to SD.
    if (tFit - t0 > 1000) {
      SdDebugLog::log("DGL", "slow peek '%s' alt=%d probe=%lu warm=%lu fit=%lu free=%u largest=%u", token.c_str(),
                      static_cast<int>(gloss_->useAlt), tProbe - t0, tWarm - tProbe, tFit - tWarm,
                      static_cast<unsigned>(ESP.getFreeHeap()),
                      static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    }
#endif
    LOG_DBG("DGL", "peek '%s' %s rows=%d probe=%lums warm=%lums fit=%lums", token.c_str(),
            gloss_->result.found ? "hit" : "miss", gloss_->result.rowCount, tProbe - t0, tWarm - tProbe, tFit - tWarm);
#if DICT_GLOSS_TRACE
    // Per-move SD write, and the only one on this path — it is what phase 0 is for. Turn
    // DICT_GLOSS_TRACE off once the timings are known; the serial line above stays.
    //
    // row0 and bold= are here to answer a question no fixture in the repo can: what a real 'm'
    // entry actually looks like on the card. bold= is offset+length of the bracketed reading in
    // row 0, so a wrong split shows up as numbers that do not bracket "[...]" in row0.
    SdDebugLog::log(
        "DGL",
        "peek '%s' alt=%d %s pin=%s read='%s' bytes=%u rows=%d bold=%u+%u probe=%lu warm=%lu fit=%lu cjk=%d/%d "
        "free=%u largest=%u row0='%s'",
        token.c_str(), static_cast<int>(gloss_->useAlt), gloss_->result.found ? "hit" : "miss",
        gloss_->bandCount > 0                          ? (gloss_->readingInCell ? "band" : "band-noread")
        : gloss_->cellInk > 0 && gloss_->readingInCell ? "cell"
        : gloss_->cellInk > 0                          ? "cell-noread"
                                                       : "none",
        gloss_->cellReading, static_cast<unsigned>(n), gloss_->result.rowCount,
        static_cast<unsigned>(gloss_->result.boldStart[0]), static_cast<unsigned>(gloss_->result.boldLen[0]),
        tProbe - t0, tWarm - tProbe, tFit - tWarm, cjkTokenCount_, selectableTokenCount_,
        static_cast<unsigned>(ESP.getFreeHeap()),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
        gloss_->result.rowCount > 0 ? gloss_->result.rows[0] : "");
#endif
  }

  // The peek switched between band and side cell: place the box at its new height.
  if (gloss_->height != placedHeight) placeGlossBox(currIdx, selectionLineHeight, gloss_->height);

  // A move matters only when the framebuffer actually holds a box somewhere else. Giving that
  // strip back to the page is normally a handful of text lines (restoreVacatedGlossStrip), which
  // keeps a row change on the differential path. An image (it may need decoding) or a box that
  // runs past the strip cannot be put back cheaply, so those fall to the full repaint, which
  // redraws the page anyway.
  const bool moving = gloss_->drawnY != kGlossNotDrawn &&
                      (!gloss_->place || gloss_->drawnY != gloss_->y || gloss_->drawnHeight != gloss_->height);
  // A band of columns cannot be re-rendered on its own: the vertical page is redrawn whole.
  if (navigator.isVertical()) return moving;
  return moving && stripNeedsFullRepaint(gloss_->drawnY, gloss_->drawnHeight);
}

int DictionaryWordSelectActivity::rubyBandAbove(const int textTop) const {
  for (uint8_t i = 0; i < rubyRowCount_; i++) {
    if (rubyRows_[i].textTop == textTop) return rubyRows_[i].band;
  }
  return 0;
}

void DictionaryWordSelectActivity::placeGlossBox(const int currIdx, const int selectionLineHeight, const int h) {
  gloss_->place = false;
  const auto* w = navigator.getWordAt(currIdx);
  if (!w) return;
  const int anchor = navigator.isMultiSelecting() ? navigator.getAnchorFlatIndex() : -1;
  const bool ranged = anchor >= 0 && anchor != currIdx && navigator.getWordAt(anchor) != nullptr;
  const auto* first = ranged ? navigator.getWordAt(std::min(anchor, currIdx)) : w;
  const auto* last = ranged ? navigator.getWordAt(std::max(anchor, currIdx)) : w;
  // The other half of a word split over two rows or columns counts as selected too: the box
  // must not cover it.
  const auto partnerOf = [&](const WordSelectNavigator::WordInfo* x) -> const WordSelectNavigator::WordInfo* {
    if (x->continuationIndex >= 0) return navigator.getWordAt(x->continuationIndex);
    if (x->continuationOf >= 0) return navigator.getWordAt(x->continuationOf);
    return nullptr;
  };
  if (gloss_->fits && navigator.isVertical()) {
    // Across the page just below the selection, or just above it near the page foot. Every move
    // of the box repaints the whole vertical page, so it stays where it is while it is still
    // clear of the selection and no more than its own height away from it. "Clear" also keeps one
    // cell free either side of the selection: the navigation skips particles, so the cell after it
    // is where one sits, and the cell before it gives the box the same spacing when it sits above.
    struct Span {
      int top;
      int bottom;
    };
    Span spans[4];
    int spanCount = 0;
    int selTop = INT_MAX;
    int selBottom = 0;
    for (int i = std::min(anchor >= 0 ? anchor : currIdx, currIdx); i <= std::max(anchor, currIdx); i++) {
      if (const auto* sw = navigator.getWordAt(i)) {
        selTop = std::min(selTop, static_cast<int>(sw->screenY));
        selBottom = std::max(selBottom, sw->screenY + sw->width);
      }
    }
    if (selTop == INT_MAX) selTop = selBottom;
    const int nextCell = verticalCellPx_ > 0 ? verticalCellPx_ : selectionLineHeight;
    spans[spanCount++] = {selTop - nextCell, selBottom + nextCell};
    for (const auto* end : {first, last}) {
      if (const auto* p = partnerOf(end); p && spanCount < 4) {
        spans[spanCount++] = {p->screenY - nextCell, p->screenY + p->width + nextCell};
      }
    }
    const auto clear = [&](const int y) {
      if (y < gloss_->topY || y + h > gloss_->bottomLimit) return false;
      for (int i = 0; i < spanCount; i++) {
        if (y < spans[i].bottom + kGlossClearance && y + h + kGlossClearance > spans[i].top) return false;
      }
      return true;
    };
    const int held = gloss_->drawnY;
    const int below = selBottom + nextCell + kGlossClearance;
    const int above = selTop - nextCell - kGlossClearance - h;
    const bool heldNear = held >= selBottom ? held - selBottom <= h + nextCell : selTop - (held + h) <= h;
    if (held != kGlossNotDrawn && clear(held) && heldNear) {
      gloss_->y = held;
    } else if (clear(below)) {
      gloss_->y = below;
    } else if (clear(above)) {
      gloss_->y = above;
    } else if (clear(gloss_->bottomLimit - h)) {
      gloss_->y = gloss_->bottomLimit - h;
    } else if (clear(gloss_->topY)) {
      gloss_->y = gloss_->topY;
    } else {
      gloss_->y = selBottom + kGlossClearance <= gloss_->bottomLimit - h ? gloss_->bottomLimit - h : gloss_->topY;
    }
    gloss_->place = true;
  } else if (gloss_->fits) {
    int firstRow = std::min(first->row, last->row);
    int lastRow = std::max(first->row, last->row);
    for (const auto* end : {first, last}) {
      if (const auto* p = partnerOf(end)) {
        firstRow = std::min<int>(firstRow, p->row);
        lastRow = std::max<int>(lastRow, p->row);
      }
    }
    // A heading laid out at its own size is taller than a body line: clear all of it.
    int lastRowHeight = selectionLineHeight;
    for (const auto* end : {first, last, partnerOf(first), partnerOf(last)}) {
      if (end && end->row == lastRow)
        lastRowHeight = std::max(lastRowHeight, navigator.lineHeightFor(*end, selectionLineHeight));
    }
    const int above = navigator.rowY(firstRow) - rubyBandAbove(navigator.rowY(firstRow)) - kGlossClearance - h;
    const int below = navigator.rowY(lastRow) + lastRowHeight + kGlossClearance;
    if (above >= gloss_->topY) {
      gloss_->y = above;
      gloss_->place = true;
    } else if (below + h <= gloss_->bottomLimit) {
      gloss_->y = below;
      gloss_->place = true;
    }
  }
}

void DictionaryWordSelectActivity::drawPage() const {
  if (page) {
    page->render(renderer, SETTINGS.getReaderFontId(), marginLeft, marginTop);
  } else if (painter_.draw) {
    painter_.draw(painter_.ctx);
  }
}

void DictionaryWordSelectActivity::renderPageStrip(int y, int height) {
  if (!page) return;
  renderer.clearRect(gloss_->x, y, gloss_->width, height);

  const int fontId = SETTINGS.getReaderFontId();
  const int pad = renderer.getLineHeight(fontId);

  // Scan pass then real pass, exactly as the full repaint below does. Not optional here: the gloss
  // prewarm loads the DEFINITION font's glyphs into the same cache, so the reader-font glyphs in
  // this strip may well have been evicted since the page was drawn. Every cold one would otherwise
  // fall to SdCardFont's per-glyph path at ~50 ms each; the scan pass collapses the whole strip
  // into one batched SD read. The scan pass draws nothing (GfxRenderer::isFontCacheScanning).
  if (auto* fcm = renderer.getFontCacheManager()) {
    auto scope = fcm->createPrewarmScope();
    for (const auto& el : page->elements) {
      int top, bottom;
      elementExtent(renderer, *el, marginTop, pad, top, bottom);
      if (bottom <= y || top >= y + height) continue;
      el->render(renderer, fontId, marginLeft, marginTop);
    }
    scope.endScanAndPrewarm();
  }

  for (const auto& el : page->elements) {
    int top, bottom;
    elementExtent(renderer, *el, marginTop, pad, top, bottom);
    if (bottom <= y || top >= y + height) continue;
    el->render(renderer, fontId, marginLeft, marginTop);
  }
  drawPageMarks(y, y + height);
}

bool DictionaryWordSelectActivity::findMarkedRun(const int cur, int& lo, int& hi) const {
  LookupMarks::RunState state;
  int start = -1;
  const int count = navigator.wordCount();
  for (int i = 0; i < count; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w) continue;
    const char* text = navigator.getDisplay(*w);
    uint16_t tokenLen = 0;
    const uint32_t tokenHash = LookupMarks::hashAppend(LookupMarks::FNV_OFFSET, text, w->textLen, &tokenLen);
    switch (LookupMarks::step(phraseMark_, state, /*isCjk=*/false, tokenHash, tokenLen, text, w->textLen, w->row)) {
      case LookupMarks::Step::Opened:
        start = i;
        break;
      case LookupMarks::Step::MatchedRun:
        if (start >= 0 && cur >= start && cur <= i) {
          lo = start;
          hi = i;
          return true;
        }
        break;
      default:
        break;
    }
  }
  return false;
}

void DictionaryWordSelectActivity::addLookupMark(const std::string& word, const std::string& excerpt) const {
  // The reader reloads the whole table from the deck once this screen closes; this only makes
  // the word just looked up show while it is still open. Same derivation as that reload: the
  // surface form the page prints, and the card's chapter field (enroll caps it, cutting the page
  // token off a long title, so a capped one gets no mark there either).
  if (!markKey_.valid || !SETTINGS.lookupUnderline || chapterTitle_.size() > FlashcardDeck::CHAPTER_MAX) return;
  int titleLen = 0, pageNo = 0, pageCount = 0;
  if (!FlashcardDeck::parseChapterPage(chapterTitle_.c_str(), static_cast<int>(chapterTitle_.size()), &titleLen,
                                       &pageNo, &pageCount)) {
    return;
  }
  int surfaceLen = 0;
  const char* surface = FlashcardDeck::findSurfaceForm(word.c_str(), static_cast<int>(word.size()), excerpt.c_str(),
                                                       static_cast<int>(excerpt.size()), &surfaceLen);
  if (!surface || surfaceLen <= 0) {
    surface = word.c_str();
    surfaceLen = static_cast<int>(word.size());
  }
  LookupMarks::getInstance().add(surface, surfaceLen, chapterTitle_.c_str(), titleLen, pageNo, pageCount);
}

void DictionaryWordSelectActivity::drawPageMarks(const int bandTop, const int bandBottom) const {
  if (!markKey_.valid || !page) return;
  PageMarks::drawForPage(renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, markKey_.spineIndex,
                         markKey_.pageProgress, markKey_.pageCount, markKey_.chapterHash, markKey_.pageNumber,
                         markKey_.markPageCount, bandTop, bandBottom);
}

// An image may need decoding; a border box, <pre> outline or drop cap would be redrawn whole over text
// outside the strip (a shade fill writes both inks), or lose its edges inside it.
bool DictionaryWordSelectActivity::stripNeedsFullRepaint(int y, int height) const {
  if (!page) return false;
  const int pad = renderer.getLineHeight(SETTINGS.getReaderFontId());
  for (const auto& el : page->elements) {
    const PageElementTag tag = el->getTag();
    const bool inlineImages = tag == TAG_PageLine && static_cast<const PageLine&>(*el).getBlock()->hasInlineImages();
    if (!inlineImages && tag != TAG_PageImage && tag != TAG_PageBorderBox && tag != TAG_PageBox &&
        tag != TAG_PageDropCap) {
      continue;
    }
    int top, bottom;
    elementExtent(renderer, *el, marginTop, pad, top, bottom);
    if (bottom > y && top < y + height) return true;
  }
  return false;
}

// Every word-select repaint is FAST and the page itself stays on the glass, so a long scan over one
// page stacks FAST residue that the reader's page-turn cadence never counts. Collapse it once every
// Word Select Clean repaints; a relocation scrub already did, so it restarts the count.
void DictionaryWordSelectActivity::countRepaint(const bool scrubbed) {
  const uint8_t every = SETTINGS.wordSelectCleanEvery();
  if (!scrubbed && (every == 0 || ++repaintsSinceClean_ < every)) return;
  if (!scrubbed) renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "dws-repaints");
  repaintsSinceClean_ = 0;
  relocationsSinceScrub_ = 0;
}

DictionaryWordSelectActivity::StripRestore DictionaryWordSelectActivity::restoreVacatedGlossStrip() {
  if (!gloss_ || gloss_->drawnY == kGlossNotDrawn) return {};
  if (gloss_->place && gloss_->y == gloss_->drawnY && gloss_->height == gloss_->drawnHeight) return {};  // parked

  // The whole old rectangle, not just the part the new box will leave uncovered: the new box is
  // drawn on top straight afterwards, so re-rendering a line or two underneath it costs almost
  // nothing and removes a class of off-by-one from the overlap arithmetic.
  renderPageStrip(gloss_->drawnY, gloss_->drawnHeight);
  gloss_->drawnY = kGlossNotDrawn;

  // The box has moved, so this frame already shows a visibly different layout — the moment where
  // collapsing the accumulated FAST-refresh residue costs least perceptually. It is what keeps a
  // box that walks down the page from leaving a trail behind it. A scrub roughly doubles the
  // frame, so only every kRelocationsPerScrub-th move pays it; the trail it clears is at most
  // that many boxes old. A left/right step along one row never reaches here.
  if (++relocationsSinceScrub_ < kRelocationsPerScrub) return {true, false};
  renderer.forceCleanRefreshNextPaint();
  relocationsSinceScrub_ = 0;
  return {true, true};
}

// The box's rows advance by gloss_->lineHeight, which is the DEFINITION font's and is generally a
// different size from the reader's. Placement (updateGloss) has already decided where it goes and
// whether it goes anywhere at all.
void DictionaryWordSelectActivity::drawGloss() {
  // Nothing to show for this selection: no room on either side, or no selection at
  // all. Whatever was on screen has already been dealt with — the differential path calls
  // restoreVacatedGlossStrip first, and the full-repaint path has just redrawn the page over it.
  if (!gloss_ || !gloss_->place) return;
  const int y = gloss_->y;

  renderer.clearRect(gloss_->x, y, gloss_->width, gloss_->height);
  // A 4 px frame says a range is open. It eats into kGlossPad only, so the layout is unchanged.
  const int frame = manualRangeActive() ? 4 : kGlossFrame;
  renderer.drawRoundedRect(gloss_->x, y, gloss_->width, gloss_->height, frame, kGlossCornerRadius, true);

  const int textX = gloss_->textX;
  int textY = y + kGlossFrame + kGlossPadTop;
  // The enlarged cell keeps the full pad, so it does not move with the text.
  const int cellTop = y + kGlossFrame + kGlossPad;

  // Enlarged character column(s), each closed by a rule so the eye reads them as cells rather
  // than as oversized text that happens to precede the definition. Centred on the rows they span:
  // the scale was chosen to fit that height, so it always leaves a little slack. With the reading
  // above, the ink sits on the rows' bottom instead and the reading takes the headroom.
  if (gloss_->bandCount > 0) {
    // Headword band: syllables on the first line, the enlarged word under them, a rule, then the
    // definition rows at full width.
    // The strip is sized for cellInkMax; a word drawn smaller sits at the strip's middle.
    const int px = gloss_->bandInk;
    const int hanInk = gloss_->hanInkHeight;
    const int asc = gloss_->ascender;
    const int stripTopY = textY + readingLineHeight(asc);
    const int stripBottomY = stripTopY + gloss_->cellInkMax;
    const int inkTopY = stripTopY + (gloss_->cellInkMax - px) / 2;
    const int glyphTop = inkTopY - (asc - gloss_->hanInkTop) * px / hanInk;
    const int inkBottomY = inkTopY + px;
    const int x0 = gloss_->x + kGlossFrame + kGlossPad;
    int bandW = 0;
    for (int i = 0; i < gloss_->bandCount; i++) bandW += gloss_->bandColW[i] + (i > 0 ? kBandColGap : 0);
    if (gloss_->bandWholeReading) {
      const int w =
          renderer.getTextAdvanceX(gloss_->fontId, gloss_->cellReading, EpdFontFamily::REGULAR, gloss_->tracking);
      renderer.drawText(gloss_->fontId, x0 + std::max(0, (bandW - w) / 2), textY, gloss_->cellReading, true,
                        EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO, gloss_->tracking);
    }
    const unsigned long tBand = millis();
    int colX = x0;
    for (int i = 0; i < gloss_->bandCount; i++) {
      const int colW = gloss_->bandColW[i];
      if (gloss_->sylLen[i] > 0) {
        char* const syl = gloss_->cellReading + gloss_->sylStart[i];
        const char saved = syl[gloss_->sylLen[i]];
        syl[gloss_->sylLen[i]] = '\0';
        const int w = renderer.getTextAdvanceX(gloss_->fontId, syl, EpdFontFamily::REGULAR, gloss_->tracking);
        renderer.drawText(gloss_->fontId, colX + std::max(0, (colW - w) / 2), textY, syl, true, EpdFontFamily::REGULAR,
                          BidiUtils::BidiBaseDir::AUTO, gloss_->tracking);
        syl[gloss_->sylLen[i]] = saved;
      }
      char one[5];
      one[utf8EncodeCodepoint(gloss_->bandCps[i], one)] = '\0';
      const int adv = renderer.getTextAdvanceX(gloss_->fontId, one, EpdFontFamily::REGULAR) * px / hanInk;
      const int gx = colX + std::max(0, (colW - adv) / 2);
      if (renderer.drawTtfGlyphScaled(gloss_->fontId, gloss_->bandCps[i], gx, glyphTop, px, true, hanInk) <= 0) {
        renderer.drawGlyphScaled(gloss_->fontId, gloss_->bandCps[i], gx, glyphTop, px / hanInk, true);
      }
      colX += colW + kBandColGap;
    }
    if (gloss_->bandMore) {
      constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
      renderer.ensureSdCardFontReady(gloss_->fontId, kBandEllipsis, kRegularOnly);
      renderer.drawText(gloss_->fontId, colX, (inkTopY + inkBottomY) / 2 - asc, kBandEllipsis, true);
    }
    const int ruleY = stripBottomY + kBandRuleGap;
    renderer.drawLine(gloss_->x + kGlossFrame, ruleY, gloss_->x + gloss_->width - kGlossFrame - 1, ruleY, true);
    textY = ruleY + 1 + kBandRuleGap;
    const unsigned long bandMs = millis() - tBand;
    if (!gloss_->bandPathLogged || bandMs > 150) {
      gloss_->bandPathLogged = true;
      SdDebugLog::log("DGL", "band draw n=%d px=%d ms=%lu ink=%d+%d asc=%d top=%d rule=%d box=%d+%d", gloss_->bandCount,
                      px, bandMs, gloss_->hanInkTop, hanInk, asc, glyphTop, ruleY, y, gloss_->height);
    }
  } else if (gloss_->cellInk > 0 && gloss_->tokenCp != 0) {
    const int areaHeight = gloss_->baseHeight - 2 * (kGlossPad + kGlossFrame);
    const int px = gloss_->cellInk;
    const int hanInk = gloss_->hanInkHeight;
    const int glyphTop = gloss_->readingInCell ? cellTop + areaHeight - kCellBottomGap - px -
                                                     (gloss_->ascender - gloss_->hanInkTop) * px / hanInk
                                               : cellTop + (areaHeight - gloss_->ascender * px / hanInk) / 2;
    const unsigned long tCells = millis();
    int ttfCells = 0;
    int cellX = gloss_->x + kGlossFrame + kGlossPad;
    if (gloss_->readingInCell) {
      const int w =
          renderer.getTextAdvanceX(gloss_->fontId, gloss_->cellReading, EpdFontFamily::REGULAR, gloss_->tracking);
      renderer.drawText(gloss_->fontId, cellX + std::max(0, (gloss_->tokenCellW - w) / 2), textY, gloss_->cellReading,
                        true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO, gloss_->tracking);
    }

    const uint32_t cells[2] = {gloss_->tokenCp, gloss_->variantCp};
    for (int i = 0; i < gloss_->cellCount; i++) {
      if (cells[i] == 0) break;
      // cellW is the token's own scaled advance and Han advances are uniform, so the glyphs line
      // up without measuring the second one. A 2-character word shares the first cell (cellW is
      // the whole word's advance). The token cell can be wider than its glyph, to hold a long
      // reading; the glyph is centred under it.
      const int boxW = i == 0 ? gloss_->tokenCellW : gloss_->cellW;
      const int gx = cellX + (boxW - gloss_->cellW) / 2;
      const uint32_t second = i == 0 ? gloss_->tokenCp2 : 0;
      // The TTF face rasterized at the cell's size where the glyph is vector; pixel replication
      // of the cached glyph otherwise.
      int drawn = renderer.drawTtfGlyphScaled(gloss_->fontId, cells[i], gx, glyphTop, px, true, hanInk);
      if (drawn > 0) {
        ttfCells++;
        if (second != 0) renderer.drawTtfGlyphScaled(gloss_->fontId, second, gx + drawn, glyphTop, px, true, hanInk);
      } else {
        drawn = renderer.drawGlyphScaled(gloss_->fontId, cells[i], gx, glyphTop, px / hanInk, true);
        if (second != 0) {
          renderer.drawGlyphScaled(gloss_->fontId, second, gx + (drawn > 0 ? drawn : gloss_->cellW / 2), glyphTop,
                                   px / hanInk, true);
        }
      }
      cellX += boxW + kGlossCellGap;
      renderer.drawLine(cellX - kGlossCellGap / 2, y + kGlossFrame, cellX - kGlossCellGap / 2,
                        y + gloss_->height - kGlossFrame - 1, true);
    }
    const unsigned long cellMs = millis() - tCells;
    const auto* fcm = renderer.getFontCacheManager();
    const bool scanning = fcm != nullptr && fcm->isScanning();
    if (!scanning && (!gloss_->cellPathLogged || cellMs > 150)) {
      if (!gloss_->cellPathLogged) sdFontSystem.logFontMemory("gloss-cell");
      gloss_->cellPathLogged = true;
      // ink/asc/top/box place the enlarged character: a glyphTop outside [box, box+h] draws it unseen.
      SdDebugLog::log("DGL", "cell %s px=%d cells=%d two=%d rc=%d ms=%lu ink=%d+%d asc=%d top=%d box=%d+%d",
                      ttfCells > 0 ? "ttf" : "scaled", px, gloss_->cellCount, gloss_->tokenCp2 != 0 ? 1 : 0,
                      gloss_->readingInCell ? 1 : 0, cellMs, gloss_->hanInkTop, gloss_->hanInkHeight, gloss_->ascender,
                      glyphTop, y, gloss_->height);
    }
  }

  if (gloss_->result.found) {
    for (int i = 0; i < gloss_->result.rowCount; i++) {
      char* row = gloss_->result.rows[i];
      const uint8_t boldStart = gloss_->result.boldStart[i];
      const uint8_t boldLen = gloss_->result.boldLen[i];
      if (boldLen > 0) {
        // Head, reading, tail. drawText takes a NUL-terminated C string and one style, so each
        // piece is drawn with the terminator moved onto its end byte and put straight back — no
        // second buffer on a path that runs per cursor move. x advances by the measured width of
        // what was just drawn, so the row still reads as one continuous line.
        // No tracking across the style joins: the wrapper measured each style's run on its own.
        const int8_t tr = gloss_->tracking;
        int x = textX;
        if (boldStart > 0) {
          const char saved = row[boldStart];
          row[boldStart] = '\0';
          renderer.drawText(gloss_->fontId, x, textY, row, true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO,
                            tr);
          x += renderer.getTextAdvanceX(gloss_->fontId, row, EpdFontFamily::REGULAR, tr);
          row[boldStart] = saved;
        }
        char* const run = row + boldStart;
        const char saved = run[boldLen];
        run[boldLen] = '\0';
        renderer.drawText(gloss_->fontId, x, textY, run, true, EpdFontFamily::BOLD, BidiUtils::BidiBaseDir::AUTO, tr);
        x += renderer.getTextAdvanceX(gloss_->fontId, run, EpdFontFamily::BOLD, tr);
        run[boldLen] = saved;
        renderer.drawText(gloss_->fontId, x, textY, run + boldLen, true, EpdFontFamily::REGULAR,
                          BidiUtils::BidiBaseDir::AUTO, tr);
      } else {
        renderer.drawText(gloss_->fontId, textX, textY, row, true, EpdFontFamily::REGULAR, BidiUtils::BidiBaseDir::AUTO,
                          gloss_->tracking);
      }
      textY += gloss_->lineHeight;
    }
  } else if (gloss_->missPhrase[0] != '\0') {
    // A range names the phrase that missed: its characters are not in the box otherwise.
    char line[96];
    snprintf(line, sizeof(line), "%s: %s", gloss_->missPhrase, tr(STR_DICT_NOT_FOUND));
    constexpr uint8_t kRegularOnly = styleToBitMask(EpdFontFamily::REGULAR);
    renderer.ensureSdCardFontReady(gloss_->fontId, line, kRegularOnly);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->prewarmCache(gloss_->fontId, line, kRegularOnly);
    renderer.drawText(gloss_->fontId, textX, textY, line, true);
  } else {
    // Say so rather than showing an empty frame: while scanning, "looked up, absent" is
    // information, and a blank box reads as a bug.
    renderer.drawText(gloss_->fontId, textX, textY, tr(STR_DICT_NOT_FOUND), true);
  }

  // Word grouping still running, or ended short of the page: a black tag in the box's top-right
  // corner, inside the frame so the box's refresh always covers it. A miss or a lone character
  // then is not yet the final answer.
  const uint8_t note = glossNote_.load();
  if (note != kNoteNone) {
    const char* text = note == kNoteReopen ? tr(STR_GLOSS_REOPEN) : "...";
    const int w = renderer.getTextWidth(SMALL_FONT_ID, text);
    const int tagW = w + 2 * kGlossPad;
    const int tagH = renderer.getLineHeight(SMALL_FONT_ID);
    const int tagX = gloss_->x + gloss_->width - kGlossFrame - tagW;
    const int tagY = y + kGlossFrame;
    // Its top-right corner follows the frame's inner curve.
    renderer.fillRoundedRect(tagX, tagY, tagW, tagH, kGlossCornerRadius - kGlossFrame, false, true, false, false,
                             Color::Black);
    renderer.drawText(SMALL_FONT_ID, tagX + kGlossPad, tagY, text, false);
  }
  glossNoteDrawn_.store(note);
  gloss_->drawnY = y;
  gloss_->drawnHeight = gloss_->height;
}

void DictionaryWordSelectActivity::clearGlossGhostOnNextPaint() {
  if (!gloss_ || gloss_->drawnY == kGlossNotDrawn) return;
  // Repainting the same strip over and over with FAST refreshes leaves residue behind, and only a
  // state-collapsing refresh removes it. Two moments qualify: when the box relocates (handled in
  // restoreVacatedGlossStrip) and the transitions out of it — leaving word-select, and opening the
  // full definition — which is what this call covers. Both are screen changes, so the refresh is
  // invisible inside them, and the residue never outlives the box that caused it.
  renderer.forceCleanRefreshNextPaint();
}

namespace {
// Bounding box of two rectangles; an empty one (zero width or height) adds nothing.
WordSelectNavigator::Rect unionRect(const WordSelectNavigator::Rect& a, const WordSelectNavigator::Rect& b) {
  if (a.width <= 0 || a.height <= 0) return b;
  if (b.width <= 0 || b.height <= 0) return a;
  const int x0 = std::min(a.x, b.x);
  const int y0 = std::min(a.y, b.y);
  const int x1 = std::max(a.x + a.width, b.x + b.width);
  const int y1 = std::max(a.y + a.height, b.y + b.height);
  return {x0, y0, x1 - x0, y1 - y0};
}
}  // namespace

bool DictionaryWordSelectActivity::currentMarksRect(const int currIdx, const int lineHeight,
                                                    WordSelectNavigator::Rect& out) const {
  // Every band the selection draws: each word of a range, and both halves of a split word.
  if (currIdx < 0 || !navigator.getWordAt(currIdx)) return false;
  int lo = currIdx;
  int hi = currIdx;
  if (navigator.isMultiSelecting()) {
    lo = std::min(navigator.getAnchorFlatIndex(), currIdx);
    hi = std::max(navigator.getAnchorFlatIndex(), currIdx);
  }
  out = {};
  for (int i = std::max(0, lo); i <= hi; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w) continue;
    out = unionRect(out, navigator.computeDirtyRect(-1, i, lineHeight, &renderer));
    const int partner = w->continuationIndex >= 0 ? w->continuationIndex : w->continuationOf;
    if (partner >= 0 && navigator.getWordAt(partner)) {
      out = unionRect(out, navigator.computeDirtyRect(-1, partner, lineHeight, &renderer));
    }
  }
  if (gloss_ && gloss_->place) out = unionRect(out, {gloss_->x, gloss_->y, gloss_->width, gloss_->height});
  if (mode_ == Mode::Select) out = unionRect(out, selectChrome_);  // handles and bar (drawSelectChrome)
  return out.width > 0 && out.height > 0;
}

void DictionaryWordSelectActivity::render(RenderLock&&) {
  struct FrameShown {
    std::atomic<bool>& flag;
    ~FrameShown() { flag.store(true); }
  } frameShown{firstFrameShown_};
  // Every return below ends the frame a gloss-box step is waiting on.
  struct StepFrameDone {
    std::atomic<bool>& pending;
    ~StepFrameDone() { pending.store(false); }
  } stepFrameDone{stepFramePending_};
  const unsigned long tRender0 = millis();
  const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId());
  const int currIdx = navigator.getCurrentFlatIndex();

  // Peek the selection and place its box before either repaint path runs. Placement is relative
  // to the selected row, so it changes on a row change, not on every keypress.
  HangTrace::mark(HangTrace::Render, HangTrace::DwsGloss);
  const bool glossNeedsFullRepaint = updateGloss(currIdx, lineHeight);

  // Differential fast path. Only valid when:
  //   - we set it up on the previous frame (RenderMode::Differential),
  //   - the controller has nothing pending to draw,
  //   - we have a current selection,
  //   - the strip the gloss box is vacating can be re-rendered without the page (no image in it).
  if (nextRenderMode_ == RenderMode::Differential && !controller.isActive() && currIdx >= 0 && !glossNeedsFullRepaint) {
    HangTrace::mark(HangTrace::Render, HangTrace::DwsDiff);
    prewarmHighlightGlyphs(currIdx);
    // Before the highlight, never after: this re-renders page lines, and one redrawn over a
    // freshly drawn highlight would print black text across the inverted rectangle. It is also
    // clear of the PREVIOUS highlight — the box kept kGlossClearance from the selection it was
    // placed against — so the snapshot the call below is about to restore stays untouched.
    const int vacatedY = gloss_ ? gloss_->drawnY : kGlossNotDrawn;
    const int vacatedH = gloss_ ? gloss_->drawnHeight : 0;
    const StripRestore restored = restoreVacatedGlossStrip();
    auto dirty = navigator.renderHighlightDifferential(renderer, lineHeight, prevHighlightIdx_, currIdx);
    if (dirty.has_value()) {
      // Drawn after the highlight, never before: renderHighlightDifferential captures the pixels
      // under the new highlight first, and the box must not be inside that capture. Placement
      // keeps them kGlossClearance apart by construction, and the box region is fully overwritten
      // every time, so it needs no snapshot of its own.
      drawGloss();
      // Push full panel — the SDK's windowed-refresh path produces alternating black→white
      // transition failures on consecutive fast partial refreshes, so it's intentionally not
      // wired up here. The savings come from skipping page->render, which dominates the
      // pre-optimization cost; the full push at the end is a hardware floor (~444ms).
      HangTrace::mark(HangTrace::Render, HangTrace::DwsDiffDisplay);
      countRepaint(restored.scrubbed);
      // Only the highlight (old and new word) and the box (where it was and where it is) changed,
      // so only they are refreshed: the rest of the page takes no drive this frame.
      WordSelectNavigator::Rect changed = *dirty;
      if (restored.relocated && vacatedY != kGlossNotDrawn) {
        changed = unionRect(changed, {gloss_->x, vacatedY, gloss_->width, vacatedH});
      }
      if (gloss_ && gloss_->place) changed = unionRect(changed, {gloss_->x, gloss_->y, gloss_->width, gloss_->height});
      renderer.displayFastWindow(changed.x, changed.y, changed.width, changed.height);
      glassKnown_ = true;
      lastMarksValid_ = currentMarksRect(currIdx, lineHeight, lastMarks_);
      HangTrace::mark(HangTrace::Render, HangTrace::DwsDone);
      // One line per cursor move. This is the path that decides how long "the user finding
      // their word" really takes: every move ends in a full-panel push, so N moves to reach a
      // word cost N x this. If that product is most of the pre-lookup gap, the fix is here and
      // not in the entry render. reloc=1 marks a frame that re-rendered the strip the box left;
      // scrub=1 one that also collapsed its residue — measured at roughly twice a plain move.
      const unsigned long stepAt = stepAcceptedMs_.exchange(0);
      SdDebugLog::log("DWS", "render diff total=%lums step=%lums reloc=%d scrub=%d win=%dx%d free=%u largest=%u",
                      millis() - tRender0, stepAt != 0 ? millis() - stepAt : 0UL, (int)restored.relocated,
                      (int)restored.scrubbed, changed.width, changed.height, static_cast<unsigned>(ESP.getFreeHeap()),
                      static_cast<unsigned>(ESP.getMaxAllocHeap()));
      prevHighlightIdx_ = currIdx;
      return;
    }
    // Fall through to full repaint.
  }

  // Skip-initial-render fast path. Fires at most once per activity instance,
  // when the caller signalled the framebuffer already contains the page at
  // our margins (currently only EpubReaderActivity's hold-to-lookup path).
  // Conditions:
  //   - flag still set (one-shot),
  //   - controller has nothing to draw (an active controller would mean we
  //     re-entered render() after a sub-activity returned without the
  //     framebuffer being reset by forceFullRepaintOnNextRender()),
  //   - we have a current selection (currIdx >= 0); otherwise there is
  //     nothing to overlay and we fall through to a normal repaint.
  // We consume the flag unconditionally on first entry so any later
  // full-repaint goes through the normal clearScreen + page->render path.
  if (framebufferContainsPage_) {
    framebufferContainsPage_ = false;
    if (!controller.isActive() && currIdx >= 0) {
      // Clear the bottom strip the caller reserved (status bar OR auto-turn
      // label). Match the menu→lookup path, which wipes via clearScreen() +
      // page->render(); we skipped both, so clear that one region instead.
      if (reservedBottomHeight_ > 0 && !statusBarPainter_.fn) {
        int bezelTop, bezelRight, bezelBottom, bezelLeft;
        renderer.getOrientedViewableTRBL(&bezelTop, &bezelRight, &bezelBottom, &bezelLeft);
        const int clearY = renderer.getScreenHeight() - bezelBottom - reservedBottomHeight_;
        const int clearW = renderer.getScreenWidth() - bezelLeft - bezelRight;
        renderer.clearRect(bezelLeft, clearY, clearW, reservedBottomHeight_);
      }

      prewarmHighlightGlyphs(currIdx);
      if (mode_ == Mode::Select) {
        // Pairs with "ERS: hold band": the reader inverted the held word before this screen drew.
        const auto band = navigator.computeDirtyRect(-1, currIdx, lineHeight, &renderer);
        SdDebugLog::log("DWS", "select entry band=(%d,%d %dx%d) idx=%d multi=%d", band.x, band.y, band.width,
                        band.height, currIdx, navigator.isMultiSelecting() ? 1 : 0);
      }

      auto setup = navigator.renderHighlightDifferential(renderer, lineHeight, /*prevWordIdx=*/-1, currIdx);
      bool snapshotPrimed = setup.has_value();
      if (!snapshotPrimed) {
        // Hyphenated wrap or oversize capture. The framebuffer still holds
        // the page, but we cannot prime the snapshot for the differential
        // path. Draw the multi-word highlight (which overwrites pixels under
        // each highlight rect) and force the next render to do a full
        // repaint so the renderer state is consistent. The user just pays
        // for one regular page render on the next cursor move instead of
        // on entry.
        navigator.renderHighlight(renderer, lineHeight);
      }
      drawGloss();
      if (mode_ == Mode::Select) drawSelectChrome(lineHeight);
      const auto labels = mappedInput.mapLabels(backHintLabel(), confirmHintLabel(), "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      countRepaint(false);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      glassKnown_ = true;
      lastMarksValid_ = currentMarksRect(currIdx, lineHeight, lastMarks_);
      // The cheap entry: the caller left the page in the framebuffer, so this skips BOTH page
      // renders. Seeing this line instead of "render full" means entry cost is already near the
      // panel floor and the double render is not what the first lookup is paying for.
      SdDebugLog::log("DWS", "render skip-initial total=%lums free=%u minEver=%u", millis() - tRender0,
                      static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMinFreeHeap()));
      prevHighlightIdx_ = currIdx;
      nextRenderMode_ = snapshotPrimed ? RenderMode::Differential : RenderMode::FullPage;
      return;
    }
    // Flag was set but conditions weren't met (controller active or no
    // current selection). Fall through to the normal full-repaint path.
  }

  // Full repaint path.
  const unsigned long tFull0 = millis();
  HangTrace::mark(HangTrace::Render, HangTrace::DwsClear);
  renderer.clearScreen();
  if (controller.render()) {
    // Controller drew an overlay; framebuffer state is unknown.
    nextRenderMode_ = RenderMode::FullPage;
    prevHighlightIdx_ = -1;
    glassKnown_ = false;
    if (gloss_) gloss_->drawnY = kGlossNotDrawn;
    return;
  }

  // Font prewarm: scan pass accumulates text, then prewarm, then real render.
  // Without this, every cold codepoint cold-misses the 8-slot SD glyph
  // overflow ring and the page render serializes ~100+ individual SD reads.
  // Same pattern as EpubReaderActivity::renderContents().
  auto* fcm = renderer.getFontCacheManager();
  HangTrace::mark(HangTrace::Render, HangTrace::DwsPrewarm);
  auto scope = fcm->createPrewarmScope();
  // A vertical page's painter prewarms its own glyphs; the scan pass is a Page operation.
  if (page) page->render(renderer, SETTINGS.getReaderFontId(), marginLeft, marginTop);  // scan pass
  paintStatusBar();  // in the scan too: a CJK chapter title may come from the SD fallback font
  const unsigned long tScan = millis();
  scope.endScanAndPrewarm();
  const unsigned long tPrewarm = millis();
  HangTrace::mark(HangTrace::Render, HangTrace::DwsPage);
  drawPage();
  paintStatusBar();
  HangTrace::mark(HangTrace::Render, HangTrace::DwsMarks);
  drawPageMarks();  // before the highlight, which snapshots the pixels under it
  const unsigned long tDraw = millis();

  // Set up snapshot AND draw the highlight via the differential entry point with
  // prevWordIdx = -1 (no previous highlight to wipe). This both draws the highlight
  // for this frame and primes snapshot_ so the next frame can run the fast path.
  // If the navigator declines (multi-select, hyphenated, oversize), fall back to
  // the multi-word renderHighlight and stay on the full path next frame.
  //
  // The -1 literal is load-bearing: renderHighlightDifferential uses prevWordIdx
  // < 0 as the signal "framebuffer was just redrawn from scratch, discard any
  // stale snapshot rather than restoring it on top of fresh pixels." This is the
  // only path that disturbs the framebuffer outside the differential cycle, so
  // it's also the only call site that must pass -1.
  HangTrace::mark(HangTrace::Render, HangTrace::DwsHighlight);
  bool snapshotPrimed = false;
  if (currIdx >= 0) {
    auto setup = navigator.renderHighlightDifferential(renderer, lineHeight, /*prevWordIdx=*/-1, currIdx);
    snapshotPrimed = setup.has_value();
  }
  if (!snapshotPrimed) {
    // A range's fixed end is drawn hollow, so even a one-word range reads differently from a
    // selection. A range always takes this path: the differential one declines it.
    navigator.renderHighlight(renderer, lineHeight, gloss_ && manualRangeActive());
  }
  const unsigned long tHighlight = millis();

  // The page has just been redrawn, so wherever the box was is page text again — no strip to
  // give back, and this is the frame that resolves a move the differential path declined.
  if (gloss_) gloss_->drawnY = kGlossNotDrawn;
  HangTrace::mark(HangTrace::Render, HangTrace::DwsGlossDraw);
  drawGloss();
  if (mode_ == Mode::Select) drawSelectChrome(lineHeight);
  const unsigned long tGloss = millis();

  const auto labels = mappedInput.mapLabels(backHintLabel(), confirmHintLabel(), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  HangTrace::mark(HangTrace::Render, HangTrace::DwsDisplay);
  countRepaint(false);
  // The page was re-rendered exactly as the glass already shows it, so when the last frame was
  // ours, only its marks and these changed. This is the vertical page's every step, and a
  // horizontal step the differential path declined (a range, a split word).
  WordSelectNavigator::Rect marks{};
  const bool marksValid = currentMarksRect(currIdx, lineHeight, marks);
  WordSelectNavigator::Rect changed{};
  if (glassKnown_ && lastMarksValid_ && marksValid) {
    changed = unionRect(lastMarks_, marks);
    renderer.displayFastWindow(changed.x, changed.y, changed.width, changed.height);
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
  glassKnown_ = true;
  lastMarksValid_ = marksValid;
  lastMarks_ = marks;
  HangTrace::mark(HangTrace::Render, HangTrace::DwsDone);
  const unsigned long tDisplay = millis();

  // The page is rendered TWICE here — a scan pass to collect glyphs, then the real draw — so
  // scan= and draw= are logged apart: if they are both large the double render is the cost, if
  // only scan= is, the prewarm is not paying for itself. scan= also carries clearScreen() and
  // PrewarmScope's clearCache(), which is where the total starts. display= is the panel floor
  // (~437ms) and is not fixable from here.
  //
  // Miss counters need no reset: PrewarmScope's constructor calls resetStats()
  // (FontCacheManager.cpp:98), so these are scoped to this render. Same counters the DDA lines
  // read, so a word-select miss count is directly comparable to a definition one.
  const unsigned long stepAtFull = stepAcceptedMs_.exchange(0);
  uint32_t misses = 0, missMs = 0;
  const int readerFontId = SETTINGS.getReaderFontId();
  if (renderer.isSdCardFont(readerFontId)) {
    const auto& fonts = renderer.getSdCardFonts();
    const auto it = fonts.find(readerFontId);
    if (it != fonts.end() && it->second) {
      misses = it->second->getStats().overflowMisses;
      missMs = it->second->getStats().overflowMissMs;
    }
  }
  SdDebugLog::log("DWS",
                  "render full scan=%lums prewarm=%lums draw=%lums hl=%lums gloss=%lums display=%lums total=%lums "
                  "win=%dx%d miss=%u missMs=%u free=%u largest=%u minEver=%u step=%lums",
                  tScan - tFull0, tPrewarm - tScan, tDraw - tPrewarm, tHighlight - tDraw, tGloss - tHighlight,
                  tDisplay - tGloss, tDisplay - tFull0, changed.width, changed.height, misses, missMs,
                  static_cast<unsigned>(ESP.getFreeHeap()),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)),
                  static_cast<unsigned>(ESP.getMinFreeHeap()),
                  stepAtFull != 0 && tDisplay > stepAtFull ? tDisplay - stepAtFull : 0UL);

  prevHighlightIdx_ = currIdx;
  nextRenderMode_ = snapshotPrimed ? RenderMode::Differential : RenderMode::FullPage;
}

// ---------------------------------------------------------------------------
// Select mode: the page hold's range with drag handles and an action bar
// ---------------------------------------------------------------------------

namespace {
// Handle drawing: a bar down the range's outer edge, ending in a knob below the line.
constexpr int kHandleBarW = 2;
constexpr int kKnobR = 6;
// Space between the bar row and the range (past the knob on the lower side).
constexpr int kSelectBarGap = 6;

bool inRect(const WordSelectNavigator::Rect& r, const int x, const int y) {
  return r.width > 0 && x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}
}  // namespace

bool DictionaryWordSelectActivity::selectRange(int& lo, int& hi) const {
  if (!navigator.isMultiSelecting()) return false;
  const int anchor = navigator.getAnchorFlatIndex();
  const int cursor = navigator.getCurrentFlatIndex();
  if (anchor < 0 || cursor < 0) return false;
  lo = std::min(anchor, cursor);
  hi = std::max(anchor, cursor);
  return true;
}

void DictionaryWordSelectActivity::setPageHighlights(const PageHighlight* highlights, const int count,
                                                     const uint32_t marksClock) {
  pageHighlightCount_ = std::clamp(count, 0, kMaxPageHighlights);
  for (int i = 0; i < pageHighlightCount_; i++) pageHighlights_[i] = highlights[i];
  marksClock_ = marksClock;
}

bool DictionaryWordSelectActivity::heldHighlightRange(int& lo, int& hi) const {
  if (heldHighlight_ < 0 || heldHighlight_ >= pageHighlightCount_ || navigator.wordCount() <= 0) return false;
  const PageHighlight& h = pageHighlights_[heldHighlight_];
  const int lastTok = charHiOf(navigator.wordCount() - 1);
  lo = flatOfChar(h.lo);
  hi = flatOfChar(std::min<int>(h.hi, lastTok));
  return lo >= 0 && hi >= lo;
}

void DictionaryWordSelectActivity::openSelectRangeAt(const int flat) {
  selectHighlightAt(flat);
  const int from = heldHighlight_ >= 0 ? selectRestoreLo_ : flat;
  const int to = heldHighlight_ >= 0 ? selectRestoreHi_ : flat;
  selectRestoreLo_ = selectRestoreHi_ = -1;
  navigator.endMultiSelect();
  if (from < 0 || !navigator.beginMultiSelectAt(from)) return;
  if (to != from) navigator.selectFlatIndex(to, /*allowSkipped=*/true);
}

bool DictionaryWordSelectActivity::cardMarkAt(const int flat, LookupMarks::Mark* out, bool* found) const {
  if (found) *found = false;
  if (flat < 0) return false;
  // The centre of the word's band, as the reader's hold probes it: unambiguously inside its underline.
  const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId());
  const auto band = navigator.computeDirtyRect(-1, flat, lineHeight, &renderer);
  if (band.width <= 0 || band.height <= 0) return false;
  const int cx = band.x + band.width / 2;
  const int cy = band.y + band.height / 2;
  LookupMarks::Mark mark{};
  bool hit = false;
  if (page && markKey_.valid) {
    RenderLock lock;  // measures text with the fonts the render task draws with
    const LookupMarks::Mark* m =
        PageMarks::lookupMarkAtPoint(renderer, *page, SETTINGS.getReaderFontId(), marginLeft, marginTop, cx, cy,
                                     markKey_.chapterHash, markKey_.pageNumber, markKey_.markPageCount);
    if (m) mark = *m;
    hit = m != nullptr;
  } else if (cardProbe_.find) {
    // A column page has no Page here: the reader, which lays the columns out, answers.
    hit = cardProbe_.find(cardProbe_.ctx, cx, cy, mark);
  } else {
    return flat == entryCardWord_;  // nothing to ask: only the reader's answer for the held word
  }
  if (hit && out) *out = mark;
  if (found) *found = hit;
  return hit;
}

void DictionaryWordSelectActivity::selectMarkAt(const int flat) {
  // A card word stands alone, as at entry: its card outranks a highlight under it.
  LookupMarks::Mark mark{};
  bool found = false;
  if (cardMarkAt(flat, &mark, &found)) {
    selectCardWord_ = flat;
    selectCardMark_ = mark;
    selectCardHasMark_ = found;
    SdDebugLog::log("DWS", "select card word=%d", flat);
    heldHighlight_ = -1;
    navigator.endMultiSelect();
    navigator.beginMultiSelectAt(flat);
    return;
  }
  openSelectRangeAt(flat);
}

void DictionaryWordSelectActivity::selectHighlightAt(const int flat) {
  heldHighlight_ = -1;
  if (flat < 0 || navigator.wordCount() <= 0) return;
  const int tokLo = charLoOf(flat);
  const int tokHi = charHiOf(flat);
  for (int i = 0; i < pageHighlightCount_; i++) {
    const PageHighlight& h = pageHighlights_[i];
    if (h.lo > tokHi || h.hi < tokLo) continue;
    heldHighlight_ = i;
    int lo = 0;
    int hi = 0;
    if (!heldHighlightRange(lo, hi)) {
      heldHighlight_ = -1;
      return;
    }
    selectRestoreLo_ = lo;
    selectRestoreHi_ = hi;
    SdDebugLog::log("DWS", "select held highlight bm=%u tokens=%u..%u words=%d..%d crosses=%d", h.bmIndex, h.lo, h.hi,
                    lo, hi, h.crossesPage ? 1 : 0);
    return;
  }
}

bool DictionaryWordSelectActivity::lookupSizedRange(const int lo, const int hi) const {
  int words = 0;
  bool cjkCells = true;
  for (int i = lo; i <= hi; i++) {
    const auto* w = navigator.getWordAt(i);
    if (!w || w->continuationOf >= 0) continue;  // a hyphenated word's second half is the same word
    ++words;
    // One CJK character is 3 UTF-8 bytes, so a word that long or shorter is a single cell.
    if (w->textLen > 4 || static_cast<unsigned char>(navigator.getDisplay(*w)[0]) < 0xE0) cjkCells = false;
  }
  return words <= 4 || (cjkCells && words <= 8);
}

void DictionaryWordSelectActivity::buildSelectBar(const int lo, const int hi) {
  int heldLo = 0;
  int heldHi = 0;
  const bool onHeld = heldHighlightRange(heldLo, heldHi) && heldLo == lo && heldHi == hi;
  int count = 0;
  const auto add = [this, &count](const SelectAct act, const char* label) {
    selectActs_[count] = act;
    selectLabels_[count] = label;
    ++count;
  };
  // On touch a tap on the selection looks it up, so the bar carries no Look Up.
  if (!mappedInput.hasTouch() && selectHasDict_ && lookupSizedRange(lo, hi)) {
    add(SelectAct::LookUp, tr(STR_LOOKUP_SHORT));
  }
  if (!onHeld) add(SelectAct::Highlight, tr(STR_ADD_HIGHLIGHT));
  // The card belongs to the word first held: once the range moves off it, Remove would delete
  // a card the selection no longer shows.
  const bool onCard = selectCardWord_ >= 0 && lo == hi && lo == selectCardWord_;
  if (onHeld || onCard) add(SelectAct::Remove, tr(STR_REMOVE));
  if (count != selectActCount_) {
    SdDebugLog::log("DWS", "select bar acts=%d range=%d..%d held=%d card=%d", count, lo, hi, onHeld ? 1 : 0,
                    onCard ? 1 : 0);
    if (selectFocus_ >= count) selectFocus_ = count - 1;
  }
  selectActCount_ = count;
}

WordSelectNavigator::Rect DictionaryWordSelectActivity::selectHandleRect(const bool start, const int lineHeight) const {
  int lo = 0;
  int hi = 0;
  if (!selectRange(lo, hi)) return {};
  const auto band = navigator.computeDirtyRect(-1, start ? lo : hi, lineHeight, &renderer);
  if (band.width <= 0) return {};
  const int half = std::max(lineHeight / 2, kKnobR * 2);
  if (navigator.isVertical()) {
    // Columns: a cell high, from past the knob (left of the cell) to the cell's right edge.
    const int y = start ? band.y : band.y + band.height;
    return {band.x - kKnobR * 2 - half, y - half, band.width + kKnobR * 2 + half, half * 2};
  }
  // Finger-sized: a line height wide, from the band's top to past the knob.
  const int x = start ? band.x : band.x + band.width;
  return {x - half, band.y, half * 2, band.height + kKnobR * 2 + half};
}

void DictionaryWordSelectActivity::grabSelectEnd(const DragEnd end) {
  int lo = 0;
  int hi = 0;
  if (!selectRange(lo, hi)) return;
  // The cursor is the end that moves: anchor the range at the other end.
  const int fixed = end == DragEnd::Start ? hi : lo;
  const int moving = end == DragEnd::Start ? lo : hi;
  navigator.endMultiSelect();
  navigator.beginMultiSelectAt(fixed);
  navigator.selectFlatIndex(moving, /*allowSkipped=*/true);
}

void DictionaryWordSelectActivity::drawSelectChrome(const int lineHeight) {
  selectChrome_ = {};
  int lo = 0;
  int hi = 0;
  if (!selectRange(lo, hi)) return;
  const auto first = navigator.computeDirtyRect(-1, lo, lineHeight, &renderer);
  const auto last = navigator.computeDirtyRect(-1, hi, lineHeight, &renderer);
  if (first.width <= 0 || last.width <= 0) return;

  const bool vertical = navigator.isVertical();
  // On touch the handles show only while a finger holds or drags the range; their grab areas stay
  // live, so touching an end still picks it up.
  const bool handles = !mappedInput.hasTouch() || selectFingerDown_.load() || selectDragging_.load();
  if (handles && vertical) {
    // Columns: the row layout turned a quarter. Start across the first cell's top, end across the
    // last cell's bottom, each knob on the left: the side the next column lies on.
    const auto drawHandle = [&](const int y, const auto& band) {
      renderer.fillRect(band.x - kKnobR, y - kHandleBarW / 2, band.width + kKnobR, kHandleBarW, true);
      renderer.fillRoundedRect(band.x - kKnobR * 2, y - kKnobR, kKnobR * 2, kKnobR * 2, kKnobR, Color::Black);
      selectChrome_ = unionRect(selectChrome_,
                                {band.x - kKnobR * 2 - 1, y - kKnobR - 1, band.width + kKnobR * 2 + 1, kKnobR * 2 + 2});
    };
    drawHandle(first.y, first);
    drawHandle(last.y + last.height, last);
  } else if (handles) {
    // Handles: start on the first word's left edge, end on the last word's right edge.
    const auto drawHandle = [&](const int x, const auto& band) {
      renderer.fillRect(x - kHandleBarW / 2, band.y, kHandleBarW, band.height + kKnobR, true);
      renderer.fillRoundedRect(x - kKnobR, band.y + band.height, kKnobR * 2, kKnobR * 2, kKnobR, Color::Black);
      selectChrome_ = unionRect(selectChrome_, {x - kKnobR - 1, band.y, kKnobR * 2 + 2, band.height + kKnobR * 2 + 1});
    };
    drawHandle(first.x, first);
    drawHandle(last.x + last.width, last);
  }

  buildSelectBar(lo, hi);
  if (selectDragging_.load() || selectActCount_ == 0) return;
  // The bar: above the range's first line, else below its last, inside the safe area.
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer);
  const int rowH = TouchActionBar::rowHeight(renderer, UI_10_FONT_ID);
  const int knobBelow = vertical ? kKnobR : kKnobR * 2;
  int y = first.y - kSelectBarGap - rowH - (vertical ? kKnobR : 0);
  if (y < safe.y) {
    y = last.y + last.height + knobBelow + kSelectBarGap;
    if (y + rowH > safe.y + safe.height) {
      // A column range from top to bottom: the edge farther from the range's middle.
      const int mid = (first.y + last.y + last.height) / 2;
      y = vertical && mid < safe.y + safe.height / 2 ? safe.y + safe.height - rowH : safe.y;
    }
  }
  // A column range centres on its first column; a range on one line on itself.
  const int centerX = vertical            ? first.x + first.width / 2
                      : first.y == last.y ? (first.x + last.x + last.width) / 2
                                          : safe.x + safe.width / 2;
  if (vertical) {
    SdDebugLog::log("DWS", "select vertical lo=%d hi=%d first=(%d,%d) last=(%d,%d) bar=(%d,%d) deletable=%d", lo, hi,
                    first.x, first.y, last.x, last.y + last.height, centerX, y, selectDeletable_ ? 1 : 0);
  }
  selectBar_.layoutRow(renderer, UI_10_FONT_ID, selectLabels_, selectActCount_, y, centerX, safe.x,
                       safe.x + safe.width);
  selectBar_.draw(renderer, UI_10_FONT_ID, selectLabels_, selectFocus_);
  int bx = 0, by = 0, bw = 0, bh = 0;
  selectBar_.bounds(bx, by, bw, bh);
  selectChrome_ = unionRect(selectChrome_, {bx, by, bw, bh});
}

void DictionaryWordSelectActivity::runSelectAction(const SelectAct act, const bool held) {
  int lo = 0;
  int hi = 0;
  if (!selectRange(lo, hi)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
  selectFocus_ = -1;
  switch (act) {
    case SelectAct::LookUp: {
      // Kept to put back if the lookup returns here (nothing found, cancelled).
      selectRestoreLo_ = lo;
      selectRestoreHi_ = hi;
      // One word with the gloss box on: the box previews it, as a Look Up from the page menu does.
      if (lo == hi && SETTINGS.getReaderInlineGloss()) {
        const auto band =
            navigator.computeDirtyRect(-1, lo, renderer.getLineHeight(SETTINGS.getReaderFontId()), &renderer);
        if (band.width > 0) {
          SelectionActionResult result;
          result.action = SelectionActionResult::Action::LookUpGloss;
          result.x = static_cast<int16_t>(band.x + band.width / 2);
          result.y = static_cast<int16_t>(band.y + band.height / 2);
          setResult(ActivityResult{result});
          finish();
          return;
        }
      }
      const std::string phrase = lo == hi ? std::string() : navigator.buildPhrase(lo, hi);
      navigator.endMultiSelect();
      if (lo == hi) {
        navigator.selectFlatIndex(lo, /*allowSkipped=*/true);
        lookupSelectedWord();
      } else {
        navigator.selectFlatIndex(hi, /*allowSkipped=*/true);
        controller.lookupOrPopup(phrase);
      }
      return;
    }
    case SelectAct::Highlight: {
      // Saved highlights it overlaps that stay on this page merge into it. One that runs onto
      // another page is left as it is: replacing it with this page's part would cut it short.
      uint8_t replaced[HighlightRangeResult::kMaxEdits];
      int replacedCount = 0;
      if (pageHighlightCount_ > 0) {
        const int lastTok = charHiOf(navigator.wordCount() - 1);
        int tokLo = charLoOf(lo);
        int tokHi = charHiOf(hi);
        bool grew = true;
        uint32_t taken = 0;
        while (grew) {  // a merged highlight can reach one more
          grew = false;
          for (int i = 0; i < pageHighlightCount_; i++) {
            const PageHighlight& h = pageHighlights_[i];
            if ((taken >> i) & 1u || h.crossesPage || h.hi > lastTok || h.lo > tokHi || h.hi < tokLo) continue;
            taken |= 1u << i;
            replaced[replacedCount++] = h.bmIndex;
            tokLo = std::min<int>(tokLo, h.lo);
            tokHi = std::max<int>(tokHi, h.hi);
            grew = true;
          }
        }
        if (replacedCount > 0) {
          lo = std::min(lo, flatOfChar(tokLo));
          hi = std::max(hi, flatOfChar(tokHi));
          SdDebugLog::log("DWS", "select highlight merges=%d words=%d..%d", replacedCount, lo, hi);
        }
      }
      std::string text;
      const auto* w = navigator.getWordAt(lo);
      if (lo == hi && w) {
        // A word split over two lines shows half of itself; its lookup text is the whole word.
        const bool split = w->continuationIndex >= 0 || w->continuationOf >= 0;
        text = split ? navigator.getLookup(*w) : navigator.getDisplay(*w);
      } else {
        text = navigator.buildPhrase(lo, hi);
      }
      emitQuoteResult(lo, hi, std::move(text), replaced, replacedCount);
      return;
    }
    case SelectAct::Remove: {
      int heldLo = 0;
      int heldHi = 0;
      if (heldHighlightRange(heldLo, heldHi) && heldLo == lo && heldHi == hi) {
        const uint8_t bmIndex = pageHighlights_[heldHighlight_].bmIndex;
        auto removeHighlight = [this, bmIndex] {
          HighlightRangeResult result;
          result.remove = true;
          result.editCount = 1;
          result.editMarks[0] = bmIndex;
          result.marksClock = marksClock_;
          setResult(ActivityResult{std::move(result)});
          finish();
        };
        if (held) {
          removeHighlight();
          return;
        }
        // A tap asks first; a held Remove deletes at once.
        startActivityForResultNoThrow<ConfirmationActivity>(
            [this, removeHighlight](const ActivityResult& res) {
              if (res.isCancelled) {
                forceFullRepaintOnNextRender();  // the prompt covered the page
                requestUpdate();
                return;
              }
              removeHighlight();
            },
            renderer, mappedInput, tr(STR_DELETE), navigator.buildPhrase(lo, hi));
        return;
      }
      if (selectCardWord_ < 0 || lo != hi || lo != selectCardWord_) return;  // range moved off the card
      SelectionActionResult result;
      result.action = SelectionActionResult::Action::DeleteMark;
      result.skipConfirm = held;
      if (selectCardHasMark_) {
        // A card found here, not necessarily the held word's: the reader deletes this one.
        result.hasMark = true;
        result.mark = selectCardMark_;
        if (const auto* w = navigator.getWordAt(lo)) {
          size_t len = std::min<size_t>(w->textLen, sizeof(result.word) - 1);
          const char* text = navigator.getDisplay(*w);
          while (len > 0 && len < w->textLen && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) len--;
          memcpy(result.word, text, len);
          result.word[len] = '\0';
        }
      }
      const char* title =
          !held && cardTitle_ ? cardTitle_(cardTitleCtx_, selectCardHasMark_ ? &selectCardMark_ : nullptr) : nullptr;
      if (title) {
        // Asked here rather than by the reader, so Cancel comes back to the selection. The
        // capture outgrows std::function's inline buffer; one small allocation per prompt.
        result.skipConfirm = true;
        startActivityForResultNoThrow<ConfirmationActivity>(
            [this, result](const ActivityResult& res) {
              if (res.isCancelled) {
                forceFullRepaintOnNextRender();  // the prompt covered the page
                requestUpdate();
                return;
              }
              setResult(ActivityResult{result});
              finish();
            },
            renderer, mappedInput, title, navigator.buildPhrase(lo, hi));
        return;
      }
      setResult(ActivityResult{result});
      finish();
      return;
    }
  }
}

void DictionaryWordSelectActivity::handleSelectInput() {
  const int lineHeight = renderer.getLineHeight(SETTINGS.getReaderFontId());

  // A lookup that came back here (nothing found, cancelled) closed the range: put it back.
  if (!navigator.isMultiSelecting()) {
    const int cur = navigator.getCurrentFlatIndex();
    const bool restore =
        selectRestoreLo_ >= 0 && navigator.getWordAt(selectRestoreLo_) && navigator.getWordAt(selectRestoreHi_);
    const int from = restore ? selectRestoreLo_ : cur;
    const int to = restore ? selectRestoreHi_ : cur;
    selectRestoreLo_ = selectRestoreHi_ = -1;
    if (from < 0 || !navigator.beginMultiSelectAt(from)) {
      DictUtils::cancelAndFinish(*this);
      return;
    }
    if (to != from) navigator.selectFlatIndex(to, /*allowSkipped=*/true);
    forceFullRepaintOnNextRender();
    requestUpdate();
    return;
  }

  // Ran past the page's last word (side buttons): the highlight carries on to the next page.
  if (const int edge = navigator.takePageEdge(); edge != 0) {
    if (edge > 0 && highlightCanContinue_) emitContinueResult();
    return;
  }

  if (mappedInput.hasTouch()) {
    // The bar first: a finger on a button fills it, and its lift there runs the action.
    if (!selectDragging_.load()) {
      bool held = false;
      const int tapped = selectBar_.poll(renderer, mappedInput, &held);
      if (tapped >= 0 && tapped < selectActCount_) {
        runSelectAction(selectActs_[tapped], held);
        return;
      }
    }

    int tx = 0;
    int ty = 0;
    // The hold that opened the range was consumed as a long-press, so its contact is suppressed:
    // follow it through the raw contact. Lifted before this first look, the next touch is fresh.
    const bool followCarried = selectHoldCarried_ || carriedContact_;
    const bool held = followCarried ? mappedInput.isScreenContactAt(tx, ty) : mappedInput.isScreenTouchHeld(tx, ty);
    if (selectHoldCarried_ && !held) {
      selectHoldCarried_ = false;
      selectFingerDown_.store(false);
      requestUpdate();  // the handles go with the finger
    }
    if (held && !contactJudged_) {
      contactJudged_ = true;
      int bx = 0, by = 0, bw = 0, bh = 0;
      selectBar_.bounds(bx, by, bw, bh);
      const bool carried = selectHoldCarried_;
      selectHoldCarried_ = false;
      const bool onBar = !carried && selectBar_.active() && !selectDragging_.load() && inRect({bx, by, bw, bh}, tx, ty);
      // The end handle wins where both overlap (a one-word range): extending forward is the common drag.
      const auto endRect = selectHandleRect(false, lineHeight);
      const auto startRect = selectHandleRect(true, lineHeight);
      dragEnd_ = onBar                       ? DragEnd::None
                 : carried                   ? DragEnd::End
                 : inRect(endRect, tx, ty)   ? DragEnd::End
                 : inRect(startRect, tx, ty) ? DragEnd::Start
                                             : DragEnd::None;
      if (dragEnd_ != DragEnd::None) {
        int lo = 0;
        int hi = 0;
        selectRange(lo, hi);
        const auto band = navigator.computeDirtyRect(-1, dragEnd_ == DragEnd::Start ? lo : hi, lineHeight, &renderer);
        dragOffsetX_ = carried ? 0 : tx - (band.x + band.width / 2);
        dragOffsetY_ = carried ? 0 : ty - (band.y + band.height / 2);
        if (!carried) carriedWord_ = -1;
        carriedMoved_ = !carried;
        carriedContact_ = carried;
        dragPastEnd_ = false;
        grabSelectEnd(dragEnd_);
        selectBar_.resetPress();
        selectFingerDown_.store(true);
        if (!carried) {
          selectDragging_.store(true);
          requestUpdate();  // hides the bar while the handle moves
        }
      }
    }
    if (dragEnd_ != DragEnd::None) {
      if (held) {
        const int px = tx - dragOffsetX_;
        const int py = ty - dragOffsetY_;
        const int hit = navigator.wordIndexAtPoint(px, py, lineHeight);
        // A carried hold keeps the opened range (a whole saved highlight) until the finger leaves
        // the word it held.
        if (!carriedMoved_) {
          if (hit == carriedWord_ || hit < 0) {
            // Still held on the word: past the select hold, it looks the selection up.
            int lo = 0;
            int hi = 0;
            if (carriedSinceMs_ != 0 && millis() - carriedSinceMs_ >= SELECT_HOLD_LOOKUP_MS && selectHasDict_ &&
                selectRange(lo, hi) && lookupSizedRange(lo, hi)) {
              carriedSinceMs_ = 0;
              dragEnd_ = DragEnd::None;
              carriedContact_ = false;
              contactJudged_ = false;
              selectFingerDown_.store(false);
              SdDebugLog::log("DWS", "select hold-lookup word=%d", carriedWord_);
              runSelectAction(SelectAct::LookUp);
            }
            return;
          }
          carriedSinceMs_ = 0;
          carriedMoved_ = true;
          SdDebugLog::log("DWS", "select hold-drag from=%d to=%d", carriedWord_, hit);
          selectDragging_.store(true);  // the bar hides while the end moves
        }
        const int last = static_cast<int>(navigator.wordCount()) - 1;
        int target = hit;
        dragPastEnd_ = false;
        // Not on a column page: blank space below a short column is not past the page's end.
        if (hit < 0 && dragEnd_ == DragEnd::End && last >= 0 && !navigator.isVertical()) {
          // Below the last line: hold the end on the page's last word, and carry on at the lift.
          const auto lastBand = navigator.computeDirtyRect(-1, last, lineHeight, &renderer);
          if (py > lastBand.y + lastBand.height + lineHeight / 2) {
            target = last;
            dragPastEnd_ = highlightCanContinue_;
          }
        }
        if (target >= 0 && target != navigator.getCurrentFlatIndex() &&
            navigator.selectFlatIndex(target, /*allowSkipped=*/true)) {
          requestUpdate();
        }
        return;
      }
      // The lift ends the drag; it is no tap.
      dragEnd_ = DragEnd::None;
      carriedContact_ = false;
      contactJudged_ = false;
      selectDragging_.store(false);
      selectFingerDown_.store(false);
      if (dragPastEnd_) {
        dragPastEnd_ = false;
        emitContinueResult();
        return;
      }
      requestUpdate();  // the handles go and the bar comes back beside the range
      return;
    }
    if (!held) contactJudged_ = false;

    // A hold on another word starts a new range there.
    if (mappedInput.wasScreenLongPress(tx, ty)) {
      const int hit = navigator.wordIndexAtPoint(tx, ty, lineHeight);
      if (hit >= 0) {
        selectMarkAt(hit);
        selectHoldCarried_ = true;
        selectFingerDown_.store(true);
        carriedWord_ = hit;
        carriedSinceMs_ = millis() | 1;
        contactJudged_ = false;
        selectFocus_ = -1;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasScreenTapped(tx, ty)) {
      int bx = 0, by = 0, bw = 0, bh = 0;
      selectBar_.bounds(bx, by, bw, bh);
      if (selectBar_.active() && inRect({bx, by, bw, bh}, tx, ty)) return;  // a gap between buttons
      const int hit = navigator.wordIndexAtPoint(tx, ty, lineHeight);
      if (hit < 0) {
        DictUtils::cancelAndFinish(*this);  // blank page: back to reading
        return;
      }
      int lo = 0;
      int hi = 0;
      // A tap on the selection looks it up, except a card word inside a longer range: the range
      // shrinks back to it so Remove can name its card.
      const bool inRange = selectRange(lo, hi) && hit >= lo && hit <= hi;
      const bool toCard = inRange && lo != hi && cardMarkAt(hit, nullptr);
      if (inRange && !toCard) {
        if (selectHasDict_ && lookupSizedRange(lo, hi)) runSelectAction(SelectAct::LookUp);
        return;
      }
      selectMarkAt(hit);
      selectFocus_ = -1;
      requestUpdate();
      return;
    }
    if (mappedInput.wasSwipe() != MappedInputManager::SwipeDir::None && !mappedInput.wasHomeGesture()) {
      DictUtils::cancelAndFinish(*this);
      return;
    }
  }

  // Front and side buttons. While the bar has no focus they move the range's end, as in highlight
  // select; Confirm focuses the bar, whose buttons they then step through.
  using Button = MappedInputManager::Button;
  if (selectFocus_ >= 0) {
    if (mappedInput.wasReleased(Button::Back)) {
      selectFocus_ = -1;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(Button::Confirm)) {
      runSelectAction(selectActs_[std::clamp(selectFocus_, 0, selectActCount_ - 1)]);
      return;
    }
    int step = 0;
    if (mappedInput.wasPressed(Button::Right) || mappedInput.wasPressed(Button::Down)) step = 1;
    if (mappedInput.wasPressed(Button::Left) || mappedInput.wasPressed(Button::Up)) step = -1;
    if (step != 0 && selectActCount_ > 0) {
      selectFocus_ = (selectFocus_ + step + selectActCount_) % selectActCount_;
      requestUpdate();
    }
    return;
  }
  if (mappedInput.wasReleased(Button::Back)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
  if (mappedInput.wasReleased(Button::Confirm) && selectActCount_ > 0) {
    selectFocus_ = 0;
    requestUpdate();
    return;
  }
  // One step per frame shown, as on the other button paths (see stepFramePending_).
  if (!stepFramePending_.load() && navigator.handleNavigation(mappedInput, renderer)) {
    stepFramePending_.store(true);
    requestUpdate();
  }
}
