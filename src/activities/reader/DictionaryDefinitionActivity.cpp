#include "DictionaryDefinitionActivity.h"

#include <DictHtmlRenderer.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdCardFont.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <numeric>
#include <utility>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReaderUtils.h"
#include "ReadingTimeHistory.h"  // readingHistoryDayIndex
#include "SdCardFontSystem.h"
#include "activities/TapFeedback.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"
#include "util/CjkScript.h"
#include "util/Dictionary.h"
#include "util/DictionaryActivityUtils.h"
#include "util/DictionaryRegistry.h"
#include "util/FlashcardDeck.h"
#include "util/IpaUtils.h"
#include "util/LookupHistory.h"
#include "util/PageTokenScan.h"
#include "util/TextPool.h"

static constexpr char kBullet[] = "- ";

namespace {

// Drawn box around the Set dict / Delete footer chips. Separate from the chips' TOUCH
// rectangle (kTouchPad), which is sized for a finger and stays larger: this is only how much
// air the outline keeps around the label. footerReserve() reserves kChipPadY below the footer
// baseline so the box bottom cannot fall off the panel.
constexpr int kChipPadX = 7;
constexpr int kChipPadY = 5;
constexpr int kTouchPad = 12;  // a small label; a finger is not

// The drawn box of a footer control, from its touch rectangle. Chips pad their touch area by
// kTouchPad on each side; tabs by half that horizontally (their boxes sit closer together).
struct Box {
  int x, y, w, h;
};
Box chipBox(const int x, const int y, const int w, const int h) {
  return {x + kTouchPad - kChipPadX, y + kTouchPad - kChipPadY, w - 2 * (kTouchPad - kChipPadX),
          h - 2 * (kTouchPad - kChipPadY)};
}
Box tabBox(const int x, const int y, const int w, const int h) {
  return {x + kTouchPad / 2, y + kTouchPad - kChipPadY, w - kTouchPad, h - 2 * (kTouchPad - kChipPadY)};
}
// Every footer control is the same rounded chip around its label; `filled` marks the active tab.
constexpr int kChipRadius = 6;

// Tap feedback in the chip's own shape: invert its box, then put the four corners outside the
// rounded outline back.
void flashBox(const GfxRenderer& renderer, const Box& b) {
  if (b.w <= 2 * kChipRadius || b.h <= 2 * kChipRadius) {
    flashTap(renderer, b.x, b.y, b.w, b.h);
    return;
  }
  RenderLock lock;
  renderer.invertRect(b.x, b.y, b.w, b.h);
  for (int dy = 0; dy < kChipRadius; dy++) {
    // Columns of this corner row that lie outside a circle of kChipRadius centred inside the box.
    const int fy = kChipRadius - dy;
    int outside = 0;
    while (outside < kChipRadius) {
      const int fx = kChipRadius - outside;
      if (fx * fx + fy * fy <= kChipRadius * kChipRadius) break;
      outside++;
    }
    if (outside == 0) continue;
    renderer.invertRect(b.x, b.y + dy, outside, 1);
    renderer.invertRect(b.x + b.w - outside, b.y + dy, outside, 1);
    renderer.invertRect(b.x, b.y + b.h - 1 - dy, outside, 1);
    renderer.invertRect(b.x + b.w - outside, b.y + b.h - 1 - dy, outside, 1);
  }
  renderer.displayWindowRegion(b.x, b.y, b.w, b.h);
}
void drawChip(const GfxRenderer& renderer, const int labelX, const int labelY, const int contentW, const int labelH,
              const bool filled) {
  const int x = labelX - kChipPadX;
  const int y = labelY - kChipPadY;
  const int w = contentW + 2 * kChipPadX;
  const int h = labelH + 2 * kChipPadY;
  if (filled) {
    renderer.fillRoundedRect(x, y, w, h, kChipRadius, Color::Black);
  } else {
    renderer.drawRoundedRect(x, y, w, h, 1, kChipRadius, true);
  }
}

// The dictionary chip's trailing caret: a small downward triangle drawn from lines, so it needs
// no glyph. kCaretSpan is the room it takes after the name, gap included.
constexpr int kCaretW = 9;
constexpr int kCaretSpan = kCaretW + 6;
void drawCaret(const GfxRenderer& renderer, const int x, const int midY) {
  const int top = midY - kCaretW / 4;
  for (int i = 0; i <= kCaretW / 2; i++) renderer.drawLine(x + i, top + i, x + kCaretW - 1 - i, top + i, true);
}

// A saved note is marked the way a saved quote is on a book page, so both use the same two
// numbers (PageMarks.cpp:20-25): a rule of this thickness under the span, or a dither band
// padded this far either side of it.
constexpr int kNoteUnderlineThickness = 2;
constexpr int kNoteBandPadX = 1;

// Scan-pass accumulator for prewarmDefinitionFont(): the deduped set of codepoints the
// definition uses, as UTF-8, plus the styles it uses them in. Heap-allocated by the caller
// — the tables exceed the 256-byte stack budget, same reason SdCardFont::prewarm()
// heap-allocates its own codepoint buffer (SdCardFont.cpp:757).
//
// Body and IPA codepoints are collected separately because they are drawn with different
// fonts (see the isIpa branches in render/wrap): feeding IPA codepoints to the body font's
// prewarm only produces "glyph not found" misses, and the IPA font needs a prewarm of its
// own — see prewarmDefinitionFont().
//
// Dedup is split ASCII / non-ASCII deliberately: a definition is mostly ASCII, and the
// direct-indexed table keeps that path O(1) instead of the O(n^2) linear scan a single
// flat array would cost over several KB of text.
// Builds "<folderPath>.dict" into a caller-supplied buffer. The three call sites used to
// write `foundLocation.folderPath + ".dict"`, which heap-allocates (paths run ~60 chars,
// far past the SSO threshold) and, with -fno-exceptions, abort()s rather than returning
// null. Every one of them is on the definition screen, which device logs show running
// under 8KB free. 128 bytes matches Dictionary's own path buffers (Dictionary.cpp:93).
void buildDictPath(char* buf, size_t bufSize, const std::string& folderPath) {
  snprintf(buf, bufSize, "%s.dict", folderPath.c_str());
}

struct PrewarmCollector {
  static constexpr uint16_t MAX_NON_ASCII = 192;
  static constexpr uint8_t MAX_IPA = 64;
  static constexpr int CHUNK_SIZE = 512;

  bool seenAscii[128] = {};
  uint32_t nonAscii[MAX_NON_ASCII] = {};
  uint16_t nonAsciiCount = 0;
  uint16_t uniqueCount = 0;
  uint32_t ipaSeen[MAX_IPA] = {};
  uint8_t ipaCount = 0;
  // ASCII drawn with the IPA font (letters inside a pronunciation), deduped apart from ipaSeen.
  bool ipaSeenAscii[128] = {};
  // Which font draws what; set by prewarmDefinitionFont() to the activity's own coverage.
  IpaFontCoverage cov;
  uint8_t styleMask = 0;
  // Body bytes seen per style (index = SdCardFont style index). Only used to order the
  // budgeted prewarm below, so that if the heap runs out it is the least-used style that
  // goes without — not whichever happened to be last in the bitmask.
  uint32_t styleBytes[4] = {};

  // Fixed buffers, not std::string. Both are bounded by the dedup tables above — a
  // codepoint only ever reaches them once, and only if it fit in seenAscii/nonAscii/ipaSeen
  // — so a growing container was never needed to hold them. It was actively harmful: with
  // -fno-exceptions both reserve() and append()-past-capacity abort() instead of failing,
  // which is how a 513-byte std::string::reserve rebooted the device three times in one
  // session while the heap gates further down were correctly refusing to warm anything.
  // Sizing them from the caps also drops two heap allocations from a path that runs when
  // the heap is at its worst.
  // Derived from the tables rather than chosen, so raising a cap resizes the buffer with it
  // and the two cannot drift apart: at most 128 distinct ASCII at 1 byte each, plus
  // MAX_NON_ASCII distinct non-ASCII at the 4-byte UTF-8 maximum.
  static constexpr uint16_t UTF8_CAP = 128 * 1 + MAX_NON_ASCII * 4;
  static constexpr uint16_t IPA_CAP = 128 * 1 + MAX_IPA * 4;

  char utf8[UTF8_CAP + 1] = {};
  char ipaUtf8[IPA_CAP + 1] = {};
  uint16_t utf8Len = 0;
  uint16_t ipaLen = 0;
  // Read buffer for the plain-text scan; lives here rather than on the stack.
  // +4 for the incomplete UTF-8 sequence carried over from the previous chunk.
  char chunk[CHUNK_SIZE + 4] = {};

  // Bounds-checked appends. The caps are derived from the dedup tables, so overflow is
  // unreachable; the guards are here so that if a table cap is ever raised without raising
  // these, the effect is a dropped glyph that loads on demand rather than a buffer overrun.
  void appendBody(const char* bytes, size_t len) {
    if (utf8Len + len > UTF8_CAP) return;
    memcpy(utf8 + utf8Len, bytes, len);
    utf8Len = static_cast<uint16_t>(utf8Len + len);
    utf8[utf8Len] = '\0';
  }
  void appendIpa(const char* bytes, size_t len) {
    if (ipaLen + len > IPA_CAP) return;
    memcpy(ipaUtf8 + ipaLen, bytes, len);
    ipaLen = static_cast<uint16_t>(ipaLen + len);
    ipaUtf8[ipaLen] = '\0';
  }

  // Append every not-yet-seen codepoint in `text` (null-terminated) to utf8 / ipaUtf8.
  // Returns true if the text contains any body (non-IPA) codepoint, i.e. whether the
  // caller's style will actually be drawn in the body font.
  //
  // Same word classification splitIpaRuns() applies at layout time, so both agree on which
  // font draws each codepoint. A word cut by a chunk boundary may be classified per half;
  // that costs an on-demand glyph load, never a wrong draw.
  bool addText(const char* text) {
    bool sawBody = false;
    const char* word = text;
    while (*word) {
      const char* wordEnd = word;
      while (*wordEnd && !isAsciiSpace(*wordEnd)) ++wordEnd;
      if (wordEnd == word) wordEnd++;  // a lone separator is a body codepoint of its own
      const bool wordIsIpa = wordNeedsIpaFont(word, wordEnd, cov);
      sawBody |= addWord(word, wordEnd, wordIsIpa);
      word = wordEnd;
    }
    return sawBody;
  }

  static bool isAsciiSpace(const char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }

  bool addWord(const char* begin, const char* end, const bool wordIsIpa) {
    const auto* p = reinterpret_cast<const unsigned char*>(begin);
    const auto* e = reinterpret_cast<const unsigned char*>(end);
    bool sawBody = false;
    bool prevIsIpa = false;
    bool first = true;
    while (p < e) {
      const unsigned char* seqStart = p;
      const uint32_t cp = utf8NextCodepoint(&p);
      if (cp == 0) break;
      const size_t seqLen = static_cast<size_t>(p - seqStart);
      const auto* seqBytes = reinterpret_cast<const char*>(seqStart);

      const bool isIpa = utf8IsCombiningMark(cp) && !first ? prevIsIpa : wordIsIpa && cov.has(true, cp);
      prevIsIpa = isIpa;
      first = false;

      if (isIpa) {
        if (cp < 128) {
          if (ipaSeenAscii[cp]) continue;
          ipaSeenAscii[cp] = true;
          appendIpa(seqBytes, seqLen);
          continue;
        }
        bool seen = false;
        for (uint8_t i = 0; i < ipaCount; i++) {
          if (ipaSeen[i] == cp) {
            seen = true;
            break;
          }
        }
        if (seen) continue;
        if (ipaCount >= MAX_IPA) continue;  // table full: let it load on demand
        ipaSeen[ipaCount++] = cp;
        appendIpa(seqBytes, seqLen);
        continue;
      }

      sawBody = true;
      // Cap matches SdCardFont's own per-prewarm limit: anything past it would be
      // dropped there anyway and is left to load on demand.
      if (uniqueCount >= SdCardFont::MAX_PAGE_GLYPHS) continue;
      if (cp < 128) {
        if (seenAscii[cp]) continue;
        seenAscii[cp] = true;
      } else {
        bool seen = false;
        for (uint16_t i = 0; i < nonAsciiCount; i++) {
          if (nonAscii[i] == cp) {
            seen = true;
            break;
          }
        }
        if (seen) continue;
        if (nonAsciiCount >= MAX_NON_ASCII) continue;  // table full: let it miss on demand
        nonAscii[nonAsciiCount++] = cp;
      }
      uniqueCount++;
      appendBody(seqBytes, seqLen);
    }
    return sawBody;
  }
};

// SdCardFont style index: 0 = REGULAR, 1 = BOLD, 2 = ITALIC, 3 = BOLD_ITALIC.
constexpr uint8_t spanStyleIndex(const bool bold, const bool italic) {
  return static_cast<uint8_t>((bold ? 1u : 0u) | (italic ? 2u : 0u));
}
constexpr uint8_t spanStyleBit(const bool bold, const bool italic) {
  return static_cast<uint8_t>(1u << spanStyleIndex(bold, italic));
}

// Mirror the dictionary's font-path timings into the SD debug log. LOG_DBG only reaches a
// serial monitor, but the reports that matter come from the device untethered, where
// opds_debug.txt is all there is — a "definition takes a minute to open" trace previously
// carried no timing data at all, only the Activity enter/exit markers.
//
// sd=0/1 is the key discriminator: the SD-font and built-in-font paths degrade through
// entirely different mechanisms. sd=1 with a high miss/missMs means the advance table or
// mini-data prewarm did not happen (overflow-ring thrash, one file open per glyph). sd=0
// with a high fdcOom/fdcMs means built-in group decompression is failing for contiguous
// heap instead. Stats are reset once per loadPage(), so wrap= is that phase alone and
// render= is cumulative over wrap+render — the same convention the LOG_DBG logStats lines
// already use.
// oom= counts glyph bitmaps that failed to allocate on the on-demand path; each one is a
// character drawText skipped, so a non-zero value here IS the "some fonts not rendering"
// report, rather than something to infer from a low largest= on the same line.
// displayMs/aaMs split the total for the "render" phase only; "wrap" leaves them 0. They exist
// because the X3 is USB-locked and the SD log is its only channel: the same numbers were already
// measured in render() but went to a serial-only LOG_DBG, so a 3461ms render could not be
// attributed. panel-bound (displayMs dominates) and compute-bound (neither does) call for
// completely different fixes, and the totals alone cannot tell them apart.
void logDictPhase(GfxRenderer& renderer, const int fontId, const char* phase, const unsigned long ms,
                  const unsigned long displayMs = 0, const unsigned long aaMs = 0) {
  uint32_t misses = 0, missMs = 0, bmpOom = 0, fdcSkips = 0, fdcMs = 0;
  const bool isSd = renderer.isSdCardFont(fontId);
  if (isSd) {
    const auto& fonts = renderer.getSdCardFonts();
    const auto it = fonts.find(fontId);
    if (it != fonts.end() && it->second) {
      misses = it->second->getStats().overflowMisses;
      missMs = it->second->getStats().overflowMissMs;
      bmpOom = it->second->getStats().bitmapOom;
    }
  }
  if (auto* fcm = renderer.getFontCacheManager()) {
    if (auto* fd = fcm->getDecompressor()) {
      fdcSkips = fd->getStats().hotGroupOomSkips;
      fdcMs = fd->getStats().decompressTimeMs;
    }
  }
  SdDebugLog::log(
      "DDA", "%s=%lums display=%lums aa=%lums sd=%d miss=%u missMs=%u oom=%u fdcOom=%u fdcMs=%u free=%u largest=%u",
      phase, ms, displayMs, aaMs, isSd ? 1 : 0, misses, missMs, bmpOom, fdcSkips, fdcMs,
      static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

}  // namespace

void DictionaryDefinitionActivity::onEnter() {
  Activity::onEnter();
  // Start of an open. Stamped before the font work below, which is part of what the user waits
  // through. See openStartMs_ / openMs_.
  openStartMs_ = millis();
  openMs_ = 0;
  // Remember the dictionary in force on the way in so onExit() can put it back — a dictionary
  // picked here belongs to the word on screen, not to the reading session.
  // The RAW override, not activeDictPath(): an empty capture must restore to "no override"
  // rather than pinning the configured dictionary in as an explicit one.
  enterSessionDict_ = Dictionary::sessionDictPath();
  enterSessionDictWasPromotion_ = Dictionary::sessionPathIsFallbackPromotion();
  // The card's recorded dictionary, read once here rather than per render — cardDict() streams
  // the deck off SD. Keyed on historyWord for the same reason the Set action is (see
  // setCardDictToActive): it is the word the reader enrolled, which a switch does not change.
  cardDictExists_ = false;
  cardDictHash_ = 0;
  if (!cachePath.empty() && !historyWord.empty()) {
    cardDictExists_ = FlashcardDeck::cardDict(cachePath, historyWord, cardDictHash_);
  }
  // On the way in the displayed word IS historyWord, so this second probe looks redundant -- it is
  // not, because the two diverge on the first chain-forward and only this one follows the screen.
  currentWord_ = historyWord;
  probeCurrentCard();
  // Heap reclaim: this activity is PUSHED on top of a still-resident reader
  // (ActivityManager keeps the backgrounded activity alive — no onExit). On the
  // tight X3 heap that leaves little headroom for the dictionary's own layout +
  // glyph decompress. Drop the reader's prewarmed font-cache page slots now; we
  // re-prewarm our own glyphs in wrapText() below, and the reader auto-re-prewarms
  // on its next render after this activity is popped. Self-healing, ~tens of KB.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->clearCache();
  }
  refreshTabs();
  wrapText();
  // No forceCleanRefreshNextPaint() here. The frame this replaces may be carrying the "Looking
  // up" toast, but the box is erased by this paint like any other full-content change: the
  // word-select highlight and a whole previous definition are already replaced with a plain FAST
  // refresh on the dictionary-switch path (device logs: display=437ms, no ghosting reported). A
  // scrub is ~730ms against that, and under night mode it is a visible full-panel flash, which is
  // the one thing this screen must not spend on a repaint. Opening the definition over the reader
  // still scrubs while night mode is on — ActivityManager::armEntryScrub promotes this very paint.
  //
  // immediate=true, and it matters. The default requestUpdate() only sets an atomic flag
  // (ActivityManager.cpp:330-334); the render task is not notified until ActivityManager::loop()
  // reaches :182-188, which happens after onEnter() RETURNS. So the history write below was not
  // overlapping the e-ink refresh as intended — it was running entirely in front of it. On the
  // slow LookupHistory path (a re-looked-up word, or history at cap: a full temp-file rewrite
  // with byte-at-a-time reads, LookupHistory.cpp:273-330) device logs measured ~2250ms of dead
  // time between the wrap finishing and render() starting, against ~255ms when the append fast
  // path was taken. That gap was the largest single component of a definition open.
  //
  // Safe to hand the render task the activity here: everything render() reads — layoutLines,
  // pagePool_, currentPage, totalPages, navigator — is settled by wrapText() above, and the only
  // state mutated after this point is chain_, which render() never touches. The history write and
  // any glyph-miss I/O the render issues both serialise on HalStorage's mutex by construction.
  requestUpdate(true);
  // Now genuinely concurrent with the refresh on the render task.
  const LookupHistory::WriteResult initialWrite =
      LookupHistory::addWordIf(cachePath, historyWord, historyStatus, recordHistory);

  // Seed the back-nav chain. The initial word is the newest history entry iff that write
  // actually landed — ask the write rather than re-deriving the conditions it applies
  // (history disabled, empty word, the stopword filter, an SD failure). A word with no
  // history slot cannot be referenced by an index, hence -1.
  chain_.reset(SETTINGS.getLookupHistoryCapValue());
  // A kanji picked on this page opens in the Chinese dictionary (falling back to the book's own).
  controller.setKanjiToChinese(kanjiToChinese());
  chain_.setCurrentHistIndex(initialWrite.wrote ? 0 : -1);
  // Not in the log (a flashcard flip records none, nor does a stopword): Back still returns to
  // it, by name (historyWord) rather than by history index.
  if (!initialWrite.wrote && !historyWord.empty()) chain_.setAtUnloggedRoot();
}

void DictionaryDefinitionActivity::onExit() {
  controller.onExit();  // stops+joins the lookup task first: nothing may free fonts under it
  // Undo onEnter()'s font residency. Symmetry here is the whole point: releaseExtraSizes()
  // used to run only from EpubReaderActivity::onExit(), so within one reading session the
  // dictionary's own .cpfont (interval + glyph-metadata tables), its four persistent advance
  // tables and its prewarmed mini bitmap arenas all stayed resident after the definition
  // closed — ~12KB sitting mid-heap, taken while the reader was still allocated.
  //
  // Device evidence (X3 opds_debug.txt, two lookups in one session): the reader's steady
  // state fell from `epub-page free=52112` to `free=40180`, and the second lookup entered at
  // free=16240/largest=11252 instead of 30768/24564. That was enough to make the body prewarm
  // decline every style (warmed=0x00), and since GfxRenderer::getTextWidth has no SD advance-
  // table fast path (GfxRenderer.cpp:538) the wrap then fetched every glyph individually
  // through onGlyphMiss — one file open + 2 seeks + 2 reads each, ~26ms apiece, 908 of them:
  // 25.3s to wrap what took 716ms the first time, with glyph bitmaps starting to fail to
  // allocate at largest=2036 (that is the "some fonts not rendering" report).
  //
  // Cost of releasing: the next lookup re-pays loadFile + the advance-table build, ~0.3s
  // (adv=137-162ms measured, plus one header/TOC read). Against 25s that is not a trade.
  // It also restores ensureFontSize()'s 28KB gate as a real per-lookup decision — once the
  // size is resident, getFontIdAtSize() returns early and the gate never runs again.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->clearCache();
  }
  // The size registration itself is NOT released here any more — the HOST activity that outlives
  // this one releases it on its own exit (DictionaryWordSelectActivity, LookedUpWordsActivity,
  // and the two flashcard screens, which already did). Two reasons the trailing comment above is
  // no longer sufficient:
  //
  //   - "word-select measures and renders through getReaderFontId() exclusively" stopped being
  //     true when the inline gloss box moved to the definition font (resolveGlossFont(), and its
  //     note at DictionaryWordSelectActivity.cpp:803-807). Releasing here forced word-select to
  //     re-run ensureFontSize on EVERY re-entry: gloss=620ms steady state, 904ms cold, i.e. half
  //     of the whole press-to-highlight wait.
  //   - The ~12KB regression this release was added to stop was dominated by the PREWARM
  //     products — four advance tables plus the mini bitmap arenas — and clearCache() above
  //     still frees those on every exit. What persists now is only the .cpfont size
  //     registration, and only for as long as a screen that needs it is on top.
  //
  // The invariant that actually matters is unchanged: the READER must never carry the extra size
  // (that is the free=52112 -> 40180 / warmed=0x00 / 25.3s wrap regression documented above), and
  // it still cannot, because every host releases before returning to it.
  //
  // Put back the dictionary that was in force on entry. Restoring the captured value rather
  // than clearing the override is what keeps a parent screen's per-card dictionary intact —
  // see enterSessionDict_. Safe here: the controller was stopped and joined at the top of this
  // function, so no lookup is in flight (Dictionary.h threading note).
  DictUtils::restoreSessionDict(enterSessionDict_, enterSessionDictWasPromotion_);
  // Drive the frame that REPLACES this one with the scrub. It is the other
  // half of ActivityManager::armEntryScrub, which cannot do it from here — the definition pops
  // through the word-select overlay, which finishes in its own result handler without ever
  // painting (DictionaryWordSelectActivity.cpp:655-658), so the paint that follows is the
  // reader's page and the manager has already written the overlay off as transient. Without this
  // a page of definition text is erased by a differential and left to relax under the book text
  // the user then sits on for minutes, which is the ghost the entry scrub exists to prevent.
  //
  // Armed for every exit, not just the reader: a card screen or the review session is the frame
  // underneath just as often, and each is read rather than passed through.
  if (SETTINGS.cleanOnScreenChange()) renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "dict-exit");
  Activity::onExit();
}

int DictionaryDefinitionActivity::getLineHeight() const {
  return renderer.getLineHeight(defFontId_, SETTINGS.getDefinitionLineCompression(otherDictStyle_));
}

// ---------------------------------------------------------------------------
// Layout helpers — shared setup
// ---------------------------------------------------------------------------

int DictionaryDefinitionActivity::footerReserve() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  if (metrics.buttonHintsHeight > 0) return metrics.buttonHintsHeight;
  // No hints strip (touch board): one line of the footer font, plus the chip outline below it.
  return renderer.getLineHeight(SMALL_FONT_ID) + kChipPadY;
}

void DictionaryDefinitionActivity::wrapText() {
  isWordSelectMode = false;
  navigator.reset();
  currentPage = 0;  // new definition always starts at page 0

  // Resolve the per-definition invariants once (see defFontId_ / defIsMarkup_). An entry from the
  // other-language dictionary of a zh/ja book takes that dictionary's style.
  const uint8_t bookLang = Dictionary::bookLang();
  otherDictStyle_ =
      (bookLang == static_cast<uint8_t>(DictLang::Chinese) || bookLang == static_cast<uint8_t>(DictLang::Japanese)) &&
      DictionaryRegistry::langForBasePath(foundLocation.folderPath) == DictLang::Other;
  // "Same as book" follows the reader's FAMILY but keeps the dictionary's own size, so
  // that family has to be resident at the dictionary's point size before getDefinitionFontId()
  // can resolve to it. Declines itself when the size is already resident, the family ships no
  // such file, or the heap is too tight — the definition then renders at the book's size.
  if (SETTINGS.dictionaryFontFamily == CrossPointSettings::DICT_FONT_MATCH_READER) {
    sdFontSystem.ensureFontSize(SETTINGS.getReaderSdFontFamilyName(), SETTINGS.getDefinitionPointSize(otherDictStyle_),
                                renderer);
  }
  defFontId_ = SETTINGS.getDefinitionFontId(otherDictStyle_);
  tracking_ = SETTINGS.getDefinitionCharacterSpacing(otherDictStyle_);
  const DictInfo info = Dictionary::readInfo(foundLocation.folderPath.c_str());
  // 'h' is HTML, 'x' is XDXF. Both go to DictHtmlRenderer, which registers the two tag
  // vocabularies in one table (DictHtmlRenderer::classify). XDXF used to miss this test and
  // fall to wrapPlain(), which drew its markup on screen verbatim — tags, attributes and
  // undecoded &lt;/&gt; entities included.
  defIsMarkup_ = info.valid && (info.sametypesequence[0] == 'h' || info.sametypesequence[0] == 'x');

  const auto orient = renderer.getOrientation();
  const auto metrics = UITheme::getInstance().getMetrics();
  const bool isLandscapeCw = orient == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orient == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isInverted = orient == GfxRenderer::Orientation::PortraitInverted;
  hintGutterWidth = (isLandscapeCw || isLandscapeCcw) ? metrics.sideButtonHintsWidth : 0;
  hintGutterHeight = isInverted ? (metrics.buttonHintsHeight + metrics.verticalSpacing) : 0;
  // Screen margin, composed the way the reader composes it (EpubReaderActivity.cpp:1896-1901):
  // the panel's physical viewable area first, then a constant inset on top. Before this the
  // definition viewer applied neither — a flat 5px on the sides only — which left ~2px actually
  // visible past the 3px side bezel and put the header band's top edge under the 9px top bezel,
  // while the screen it is opened from (DictionaryWordSelectActivity.cpp:521) already honoured
  // the bezel. The two disagreed.
  //
  // X3 (792x528) and X4 (800x480) share one binary and pick the panel at runtime
  // (FreeInkDisplay.h:9-10), so nothing here may assume a screen size: getOrientedViewableTRBL()
  // rotates the bezel per orientation, every value below is an inset measured from an edge, and
  // the two absolute dimensions come from getScreenWidth()/getScreenHeight(), which read the
  // runtime panel. Identical code path on both devices.
  //
  // The book's own margin, so a definition opened over a page keeps that page's gutters
  // instead of running out to the bezel beside it. getReaderScreenMargin() resolves the
  // per-book override before the global setting, which is what makes it the margin of the
  // book actually being read. Its minimum is 5, so a default configuration lays out exactly
  // as the fixed inset this replaced did; only a reader with widened margins sees a change.
  int bezelTop, bezelRight, bezelBottom, bezelLeft;
  renderer.getOrientedViewableTRBL(&bezelTop, &bezelRight, &bezelBottom, &bezelLeft);
  const int screenMargin = SETTINGS.getReaderScreenMargin();

  // The landscape hint gutters stay inside these, so the side button hints are never overrun.
  contentX = bezelLeft + screenMargin + (isLandscapeCw ? hintGutterWidth : 0);
  leftPadding = contentX;
  rightPadding = bezelRight + screenMargin + (isLandscapeCcw ? hintGutterWidth : 0);
  contentTop = hintGutterHeight + bezelTop + screenMargin + metrics.topPadding;
  bodyStartY = contentTop + metrics.headerHeight + metrics.verticalSpacing;

  // Button hints are theme-owned chrome drawn at the panel edge on every screen in the app, so
  // they are not inset here; the margin instead keeps the last body line off them and off the
  // bottom bezel. footerReserve(), not buttonHintsHeight: on a touch board the hints strip is
  // zero-height and the footer line needs the space instead.
  const int bottomArea = footerReserve() + metrics.verticalSpacing + bezelBottom + screenMargin;

  linesPerPage = (renderer.getScreenHeight() - bodyStartY - bottomArea) / getLineHeight();
  if (linesPerPage < 1) linesPerPage = 1;

  LOG_DBG("DDA", "wrapText: font=%d sd=%d dictFamily=%u markup=%d linesPerPage=%d", defFontId_,
          renderer.isSdCardFont(defFontId_) ? 1 : 0, SETTINGS.dictionaryFontFamily, defIsMarkup_ ? 1 : 0, linesPerPage);

  // Must precede every measuring pass: loadPage() below measures the whole definition,
  // and so does every subsequent page turn (they call loadPage directly, so the glyphs
  // this warms have to stay resident for the life of the definition).
  selectIpaFont();
  prewarmDefinitionFont();
  planHeadBand();

  loadPage(currentPage);
}

// The headword at its full width of 1-8 characters, all of them CJK or a name's middle dot
// (弗农·德思礼, ジョン・スミス). Longer words and any Latin headword keep the plain header.
bool DictionaryDefinitionActivity::kanjiToChinese() {
  return Dictionary::bookLang() == static_cast<uint8_t>(DictLang::Japanese);
}

bool DictionaryDefinitionActivity::headwordIsCjk() const {
  const auto* p = reinterpret_cast<const unsigned char*>(headword.c_str());
  int count = 0;
  int cjk = 0;
  while (*p) {
    const uint32_t cp = utf8NextCodepoint(&p);
    const bool dot = cp == 0x00B7 || cp == 0x30FB || cp == 0x2027;
    if ((!dot && !utf8IsCjkCodepoint(cp)) || ++count > kMaxHeadBandChars) return false;
    if (!dot) cjk++;
  }
  return cjk > 0;
}

void DictionaryDefinitionActivity::planHeadBand() {
  // A TTF glyph is rasterized at the band's size (GfxRenderer::drawTtfGlyphScaled); any other font
  // is drawn with each pixel replicated (drawGlyphScaled). Neither loads another font size.
  constexpr int kMaxHeadBandScale = 3;
  headBandScale_ = 0;
  headBandLines_ = 0;
  headBandPx_ = 0;
  headCharCount_ = 0;
  if (!headwordIsCjk()) return;
  const int lineHeight = getLineHeight();
  const int ascender = renderer.getFontAscenderSize(defFontId_);
  const int advance = renderer.getTextAdvanceX(defFontId_, headword.c_str(), EpdFontFamily::REGULAR);
  const int width = renderer.getScreenWidth() - leftPadding - rightPadding;
  if (lineHeight <= 0 || ascender <= 0 || advance <= 0) return;

  // The ink's own extent above and below the baseline, so the band hugs the characters rather than
  // the font's ascender box. A glyph with no metrics here (drawn from a fallback font) falls back
  // to that box.
  int inkAbove = 0;
  int inkBelow = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(headword.c_str());
  while (*p) {
    int left, w, top, h;
    if (!renderer.getGlyphMetrics(defFontId_, utf8NextCodepoint(&p), EpdFontFamily::REGULAR, &left, &w, &top, &h)) {
      inkAbove = ascender;
      inkBelow = 0;
      break;
    }
    inkAbove = std::max(inkAbove, top);
    inkBelow = std::max(inkBelow, h - top);
  }
  if (inkAbove <= 0) return;

  for (int scale = kMaxHeadBandScale; scale >= 2; scale--) {
    if (advance * scale > width) continue;
    // The ink plus a third of a line before the definition starts.
    const int px = (inkAbove + inkBelow) * scale + lineHeight / 3;
    const int lines = (px + lineHeight - 1) / lineHeight;
    // The band must leave page 1 most of its text.
    if (lines * 2 > linesPerPage) continue;
    headBandScale_ = scale;
    headBandLines_ = lines;
    headBandPx_ = px;
    headInkAbove_ = inkAbove;
    headInkPx_ = (inkAbove + inkBelow) * scale;
    return;
  }
}

void DictionaryDefinitionActivity::drawHeadBand() const {
  if (headBandScale_ == 0 || currentPage != 0) return;
  // drawGlyphScaled puts the baseline at yTop + ascender * scale; this lands the tallest ink on
  // the body's first pixel row.
  const int yTop = bodyStartY + (headInkAbove_ - renderer.getFontAscenderSize(defFontId_)) * headBandScale_;
  int x = leftPadding;
  uint8_t count = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(headword.c_str());
  while (*p) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (count < kMaxHeadBandChars) headCharX_[count++] = static_cast<int16_t>(x);
    const int drawn = renderer.drawTtfGlyphScaled(defFontId_, cp, x, yTop, headBandScale_, true);
    x += drawn > 0 ? drawn : renderer.drawGlyphScaled(defFontId_, cp, x, yTop, headBandScale_, true);
  }
  headCharX_[count] = static_cast<int16_t>(x);
  headCharCount_ = count;
}

// ---------------------------------------------------------------------------
// Glyph prewarm (scan pass -> unique codepoints -> one batched load per font)
// ---------------------------------------------------------------------------

void DictionaryDefinitionActivity::collectSpanForPrewarm(void* ctx, const StyledSpan& span) {
  auto* collector = static_cast<PrewarmCollector*>(ctx);
  if (!span.text) return;
  // Only claim the style if the span contributes body text — a purely-IPA span is drawn
  // in the IPA font, and claiming its style here would prewarm a whole extra style's
  // bitmaps in the body font for nothing.
  if (!collector->addText(span.text)) return;
  collector->styleMask |= spanStyleBit(span.bold, span.italic);
  collector->styleBytes[spanStyleIndex(span.bold, span.italic)] += strlen(span.text);
}

bool DictionaryDefinitionActivity::ipaCoverageThunk(void* ctx, const bool ipaFont, const uint32_t cp) {
  const auto* self = static_cast<const DictionaryDefinitionActivity*>(ctx);
  const auto& fonts = self->renderer.getFontMap();
  const auto it = fonts.find(ipaFont ? self->ipaFontId_ : self->defFontId_);
  return it != fonts.end() && it->second.hasCodepoint(cp);
}

namespace {
// Height of the 'x' glyph, or 0 when the font has none.
int xHeightOf(const EpdFontFamily& family) {
  if (!family.hasCodepoint('x')) return 0;
  EpdGlyph glyphScratch;
  const EpdGlyph* glyph = family.getGlyph('x', glyphScratch);
  return glyph ? glyph->height : 0;
}
}  // namespace

void DictionaryDefinitionActivity::selectIpaFont() {
  // Matched on x-height, not point size: a pronunciation is mostly lowercase, and Doulos SIL's
  // lowercase is shorter than a typical sans at the same size.
  static constexpr int kIpaFontIds[] = {IPA_12_FONT_ID, IPA_14_FONT_ID, IPA_FONT_ID, IPA_18_FONT_ID};
  ipaFontId_ = IPA_FONT_ID;
  const auto& fonts = renderer.getFontMap();
  const auto bodyIt = fonts.find(defFontId_);
  if (bodyIt == fonts.end()) return;
  const int bodyX = xHeightOf(bodyIt->second);
  if (bodyX <= 0) return;
  int bestDiff = INT32_MAX;
  for (const int id : kIpaFontIds) {
    const auto it = fonts.find(id);
    if (it == fonts.end()) continue;
    const int diff = std::abs(xHeightOf(it->second) - bodyX);
    if (diff < bestDiff) {
      bestDiff = diff;
      ipaFontId_ = id;
    }
  }
}

int DictionaryDefinitionActivity::ipaPointSize() const {
  switch (ipaFontId_) {
    case IPA_12_FONT_ID:
      return 12;
    case IPA_14_FONT_ID:
      return 14;
    case IPA_18_FONT_ID:
      return 18;
    default:
      return 16;
  }
}

size_t DictionaryDefinitionActivity::ipaMaxGroupBytes() const {
  const auto& fonts = renderer.getFontMap();
  const auto it = fonts.find(ipaFontId_);
  if (it == fonts.end()) return 0;
  const EpdFontData* data = it->second.getData();
  size_t largest = 0;
  for (uint16_t g = 0; data && data->groups && g < data->groupCount; g++) {
    largest = std::max<size_t>(largest, data->groups[g].uncompressedSize);
  }
  return largest;
}

void DictionaryDefinitionActivity::prewarmDefinitionFont() {
  auto* fcm = renderer.getFontCacheManager();
  if (!fcm) return;

  // Built-in body fonts decompress into a RAM cache on first use, so they never pay per-glyph
  // SD I/O and the BODY half of this function is pure overhead for them.
  //
  // The IPA half is not: an unwarmed IPA glyph comes off the per-glyph hot-group path, which
  // inflates its whole group into the one slot body glyphs also use, and silently returns
  // nullptr when the contiguous block is not there ("OOM hot group ... glyph skipped",
  // FontDecompressor.cpp:195). The IPA faces are built with 4 KB groups to keep that small.
  const bool bodyIsSd = renderer.isSdCardFont(defFontId_);

  ipaWarm_ = false;

  const unsigned long t0 = millis();
  auto collector = makeUniqueNoThrow<PrewarmCollector>();
  if (!collector) {
    LOG_ERR("DDA", "OOM: prewarm collector (%u bytes)", static_cast<unsigned>(sizeof(PrewarmCollector)));
    return;  // not fatal: glyphs still load on demand, just slowly
  }
  collector->cov = ipaCoverage();
  // No reserve here: collector->utf8 is a fixed buffer sized from the dedup caps, so there
  // is nothing to grow and nothing that can abort. See PrewarmCollector's UTF8_CAP.
  char dictPath[128];
  buildDictPath(dictPath, sizeof(dictPath), foundLocation.folderPath);
  if (defIsMarkup_) {
    // Same streaming producer the wrap uses, with a collecting sink instead of the
    // measuring Wrapper — so the styles seen here are exactly the styles drawn later.
    const DictHtmlRenderer::SpanSink sink{collector.get(), &DictionaryDefinitionActivity::collectSpanForPrewarm};
    streamMarkupEntries(dictPath, sink);
  } else {
    HalFile dictFile;
    if (!Storage.openFileForRead("DICT", dictPath, dictFile)) return;
    for (uint8_t e = 0; e < foundLocation.entryCount(); e++) {
      const DictLocation::Range range = foundLocation.entry(e);
      if (foundLocation.entryCount() > 1 && collector->addText(entryLabel(e))) {
        collector->styleMask |= spanStyleBit(true, false);
      }
      dictFile.seekSet(range.offset);

      uint32_t remaining = range.size;
      int carry = 0;  // bytes of an incomplete UTF-8 sequence held back from the last chunk
      while (remaining > 0) {
        const uint32_t space = static_cast<uint32_t>(PrewarmCollector::CHUNK_SIZE - carry);
        const uint32_t toRead = remaining < space ? remaining : space;
        const int n = dictFile.read(reinterpret_cast<uint8_t*>(collector->chunk) + carry, static_cast<int>(toRead));
        if (n <= 0) break;
        remaining -= static_cast<uint32_t>(n);

        const int total = carry + n;
        const int safe = utf8SafeTruncateBuffer(collector->chunk, total);
        // Save the straddling tail before the null terminator overwrites it, then move it
        // to the front for the next chunk.
        char tail[4] = {};
        const int tailLen = total - safe;
        memcpy(tail, collector->chunk + safe, static_cast<size_t>(tailLen));
        collector->chunk[safe] = '\0';
        // Plain text is all REGULAR; the IPA runs inside it still route to the IPA font.
        if (collector->addText(collector->chunk)) {
          collector->styleMask |= spanStyleBit(false, false);
          collector->styleBytes[spanStyleIndex(false, false)] += static_cast<uint32_t>(safe);
        }
        memcpy(collector->chunk, tail, static_cast<size_t>(tailLen));
        carry = tailLen;
      }
    }
  }

  // The enlarged headword is drawn from the body font, and a cedict-style entry does not repeat it.
  if (headwordIsCjk() && collector->addText(headword.c_str())) {
    collector->styleMask |= spanStyleBit(false, false);
  }

  const unsigned long tScan = millis();
  if (collector->styleMask == 0) collector->styleMask = spanStyleBit(false, false);

  // Release the previous definition's glyph cache before allocating this one's. Two
  // reasons: FontDecompressor::prewarmCache() consumes a fresh page slot per call and
  // there are only MAX_PAGE_SLOTS of them, and freeing first gives the allocations
  // below the largest contiguous blocks on an already-fragmented heap.
  fcm->clearCache();

  // Heap floors for the body prewarm below, declared up here because the IPA gate that
  // follows has to reason about the same budget. Two tiers: a uniform 16KB floor was
  // all-or-nothing (at 13.3KB free the loop broke before warming ANYTHING and the render then
  // paid 552 glyph-bitmap misses / 11.4s), so the most-used style — which by the sort below
  // covers the most text — is worth taking at a lower floor. One style is ~5KB; see the
  // 4-style figure in the loop comment.
  //
  // TRIED AND REVERTED (13KB/7KB): once the mini-bitmap budget stopped under-granting, lowering
  // this floor to admit more styles did nothing — device capture still showed warmed=0x04/0x05
  // with miss=58/78, because the loop then stopped on kMinBlockForStyle instead (post-prewarm
  // largest=6132-6900). It only cost 2KB of heap floor: minEver fell 10204 -> 8208. Style count
  // does correlate with misses, but it is not reachable by relaxing this gate.
  constexpr size_t kMinFreeForFirstStyle = 10 * 1024;
  constexpr size_t kMinBlockForFirstStyle = 6 * 1024;
  constexpr size_t kMinFreeForStyle = 16 * 1024;
  constexpr size_t kMinBlockForStyle = 8 * 1024;

  // IPA before the body font, deliberately. IPA runs are drawn with a built-in font whose
  // non-prewarmed path decompresses a whole group per glyph (FontDecompressor.cpp:182);
  // once the body prewarm below has taken its share, that contiguous block no longer exists
  // and every IPA glyph is silently skipped ("OOM hot group ... glyph skipped"). Prewarming
  // it first, while the heap is least fragmented, both fixes that and drops the per-glyph
  // decompress. The IPA family is single-style (main.cpp:113), so 0x01 covers every style
  // the segments are drawn in.
  //
  // But first claim is not unconditional claim. A definition carries a handful of IPA
  // codepoints against dozens of body ones, and prewarmCache inflates a whole group
  // regardless, so on a tight heap the IPA font can outbid the body font and leave it with
  // nothing: the X3 log shows a 7-codepoint IPA prewarm followed by warmed=0x00 for 68 body
  // codepoints, which then cost 25.3s of per-glyph SD I/O. Only take IPA first if doing so
  // still leaves the top body style affordable. Declined IPA falls back to per-glyph
  // decompress — exactly what already happens whenever this prewarm fails.
  //
  // That gate tests the largest free BLOCK as well as total free heap, because what it is
  // authorising is a single contiguous malloc of group.uncompressedSize (FontDecompressor.cpp:487). On this activity's
  // heap the two numbers diverge badly — device logs routinely show free=15492 largest=9716 and free=9964 largest=4084
  // — so a free-total gate happily passes an allocation that cannot succeed, and the failure then resurfaces at draw
  // time as dropped glyphs. Same rule as the body-style gates below and as FontCacheManager.cpp:93-98. The IPA font's
  // largest group, read from the font rather than chosen: a round number above the real need declines prewarms that
  // would have fitted (the heap settles just below any constant).
  const size_t kIpaGroupReserve = ipaMaxGroupBytes() + 512;
  const char* ipaOutcome = "none";
  if (collector->ipaLen != 0) {
    // Gate only when there is a body prewarm to protect this from. With a BUILT-IN body font
    // the loop below never runs, so nothing competes for the block and there is no threshold
    // worth setting: any number above the font's real group size declines a prewarm that would
    // have succeeded, and declining is what drops the glyphs. Attempting costs one small malloc
    // at worst — prewarmCache fails per group and keeps the glyphs it did extract, resets a
    // page slot it could not fill before claiming it, and leaves the rest on the same per-glyph
    // hot-group path that declining would have.
    bool attempt = true;
    if (bodyIsSd) {
      const size_t freeHeap = ESP.getFreeHeap();
      const size_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      attempt = freeHeap >= kIpaGroupReserve + kMinFreeForFirstStyle && largestBlock >= kIpaGroupReserve;
      if (!attempt) {
        ipaOutcome = "skip";
        LOG_DBG("DDA", "prewarm: skipping IPA (%u cp), free %u largest %u vs %u needed", collector->ipaCount,
                static_cast<unsigned>(freeHeap), static_cast<unsigned>(largestBlock),
                static_cast<unsigned>(kIpaGroupReserve));
      }
    }
    if (attempt) {
      // A prewarm that reports missed groups leaves those glyphs on the same failing
      // hot-group path, so only a clean 0 counts as warm.
      const int missed = fcm->prewarmCache(ipaFontId_, collector->ipaUtf8, 0x01);
      ipaWarm_ = (missed == 0);
      ipaOutcome = ipaWarm_ ? "ok" : "miss";
    }
  }
  const unsigned long tIpa = millis();

  // Advance table for the body font, ALWAYS — it is the cheap half of font preparation
  // (8 B/codepoint, batched: one file open per style with glyph-index-sorted reads, and the
  // codepoint buffer borrows the inflate scratch window, SdCardFont.cpp:1351). Deliberately
  // ungated: affordable at any heap this activity can reach. No-op for built-in body fonts.
  // Runs after the IPA prewarm so that still gets first claim on a contiguous block.
  //
  // Scope: it feeds BOTH measuring fast paths, which is why the wrap no longer tracks
  // warmedMask. getTextAdvanceX (GfxRenderer.cpp:2023) takes pen advances from it, and
  // getSdInkWidth — the getTextWidth fast path — takes the bearing and width that
  // AdvanceEntry now carries in its padding, so an ink extent no longer needs a loaded
  // glyph either. Before that existed, every codepoint in a cold style fell into
  // SdCardFont::onGlyphMiss at ~26ms each and a 43-codepoint definition spent 2179ms of a
  // 2229ms wrap on SD I/O. Both fast paths skip kerning and ligatures; the styles the loop
  // below leaves cold now cost render time only, not measure time.
  if (bodyIsSd && collector->utf8Len != 0) {
    renderer.ensureSdCardFontReady(defFontId_, collector->utf8, collector->styleMask);
  }
  const unsigned long tAdv = millis();

  // Body font, one style at a time, most-used style first, stopping when the heap can no
  // longer afford the next one. Each style costs its own intervals, glyph array, bitmap
  // arena and mini kern matrix; prewarming all four of a 60-glyph definition took the X4
  // down to 5.9KB free / 2.1KB largest block, at which point the last style failed to
  // allocate anyway ("Failed to allocate mini bitmap") and everything downstream — the
  // wrap, pagePool_, the anti-aliasing pass — was running on fumes. A style left out here
  // still renders correctly; its glyphs just load on demand through the overflow ring.
  //
  // The two heap tiers are declared above the IPA gate, which budgets against them.
  // prewarmStyle fails gracefully at every allocation site (freeStyleMiniData + return, e.g.
  // SdCardFont.cpp:1015), so a floor set too low costs some wasted SD reads and lands back on
  // the on-demand path.
  uint8_t order[4] = {0, 1, 2, 3};
  for (uint8_t i = 1; i < 4; i++) {  // insertion sort by descending body bytes
    for (uint8_t j = i; j > 0 && collector->styleBytes[order[j - 1]] < collector->styleBytes[order[j]]; j--) {
      std::swap(order[j - 1], order[j]);
    }
  }

  uint8_t warmedMask = 0;
  // Built-in body fonts are deliberately left out: they cache on first use anyway, and each
  // prewarmCache call consumes one of the decompressor's few page slots — which the IPA
  // prewarm above needs more than they do.
  if (bodyIsSd && collector->utf8Len != 0) {
    for (const uint8_t styleIdx : order) {
      const uint8_t bit = static_cast<uint8_t>(1u << styleIdx);
      if (!(collector->styleMask & bit)) continue;
      const bool isFirst = warmedMask == 0;
      const size_t minFree = isFirst ? kMinFreeForFirstStyle : kMinFreeForStyle;
      const size_t minBlock = isFirst ? kMinBlockForFirstStyle : kMinBlockForStyle;
      if (ESP.getFreeHeap() < minFree || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < minBlock) {
        LOG_DBG("DDA", "prewarm: %s heap floor reached, styles 0x%02X left on demand", isFirst ? "first" : "next",
                static_cast<uint8_t>(collector->styleMask & ~warmedMask));
        break;
      }
      fcm->prewarmCache(defFontId_, collector->utf8, bit);
      warmedMask |= bit;
    }
  }

  LOG_DBG("DDA",
          "prewarm: body=%u ipa=%u mask=0x%02X warmed=0x%02X scan=%lums ipa=%lums adv=%lums body=%lums free=%u "
          "largest=%u",
          collector->uniqueCount, collector->ipaCount, collector->styleMask, warmedMask, tScan - t0, tIpa - tScan,
          tAdv - tIpa, millis() - tAdv, static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  // warmed=0x00 here is the signature of a slow open: nothing prewarmed means every glyph
  // is fetched individually downstream. ipaWarm= is the phonetics equivalent: anything but "ok"
  // means those glyphs are on the hot-group path -- watch fdcOom= on the render line for dropped
  // ones. ipaFont= is the IPA face's point size.
  SdDebugLog::log(
      "DDA",
      "prewarm sd=%d body=%u ipa=%u ipaWarm=%s ipaFont=%d mask=0x%02X warmed=0x%02X adv=%lums body=%lums free=%u "
      "largest=%u",
      bodyIsSd ? 1 : 0, collector->uniqueCount, collector->ipaCount, ipaOutcome, ipaPointSize(), collector->styleMask,
      warmedMask, tAdv - tIpa, millis() - tAdv, static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

// Re-parse the definition and lay out ONLY `page` into layoutLines. The wrap
// produces every line, but collectLineSink keeps only this page's lines (the
// rest are produced then dropped, so peak RAM is one page, not the whole
// definition) and counts all lines to recompute totalPages. Called on entry and
// on every page turn (Stage 2a: re-parse every turn, both directions).
void DictionaryDefinitionActivity::loadPage(int page) {
  layoutLines.clear();
  pagePool_.clear();
  collectTargetPage_ = page;
  // The band's lines come first in the stream, so page 1 holds that many fewer text lines.
  collectLineCount_ = headBandLines_;
  collectLineHeight_ = getLineHeight();
  collectGapPx_ = collectLineHeight_ * SETTINGS.getDefinitionParagraphQuarters(otherDictStyle_) / 4;
  collectBandPx_ = headBandLines_ * collectLineHeight_;
  collectPage_ = 0;
  collectUsedPx_ = collectBandPx_;
  rowOffsetPx_ = page == 0 ? headBandPx_ : 0;
  collectOom_ = false;

  // One reserve for the page's whole line budget, sized exactly. collectLineSink keeps only
  // indices in [start, start+linesPerPage), so with this capacity in hand its push_back can
  // never reallocate — which is what makes that push_back abort-free rather than merely
  // unlikely to abort. If even this fails, the wrap still runs (pagination needs the line
  // count) but pools nothing.
  if (!reserveNoThrow(layoutLines, static_cast<size_t>(linesPerPage) + 1)) {
    LOG_ERR("DDA", "OOM: page line budget (%d lines), page will render empty", linesPerPage);
    collectOom_ = true;
  }

  const unsigned long t0 = millis();
  auto* fcm = renderer.getFontCacheManager();
  if (fcm) fcm->resetStats();  // attribute SD glyph I/O below to layout, not to the render

  // Choose rendering path based on dictionary content type (resolved in wrapText)
  if (defIsMarkup_) {
    wrapHtml();
  } else {
    wrapPlain();
  }

  totalPages = collectPage_ + 1;

  LOG_DBG("DDA", "loadPage %d: wrap=%lums lines=%d pages=%d", page, millis() - t0, collectLineCount_, totalPages);
  if (collectOom_) {
    LOG_ERR("DDA", "page %d truncated: %d of %d line(s) pooled", page, static_cast<int>(layoutLines.size()),
            linesPerPage);
    SdDebugLog::log("DDA", "page %d TRUNCATED (OOM): pooled=%u/%d free=%u largest=%u", page,
                    static_cast<unsigned>(layoutLines.size()), linesPerPage, static_cast<unsigned>(ESP.getFreeHeap()),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  }
  // The parser is live only for the wrap above — nothing between page turns touches it — so
  // holding it past this point is dead weight for as long as the definition is on screen.
  // ~7 KB on the markup path, which is what turned entering word-select into an abort():
  // extractWordsFromLayout()'s vector doubling asks for 4096 contiguous bytes and the largest
  // free block had fallen to 3444. Recreating on the next page turn costs ~1,952 B, noise
  // against the ~3.2 s that turn already spends in the panel refresh.
  htmlRenderer_.releaseParser();

  // Where this page's saved notes sit. Here rather than in render(): this runs once per page
  // turn, where the wrap above has already cost seconds, while render() runs on every cursor
  // move in word-select mode.
  computeNoteSpans();

  if (fcm) fcm->logStats("dict-wrap");
  logDictPhase(renderer, defFontId_, "wrap", millis() - t0);
}

void DictionaryDefinitionActivity::computeNoteSpans() {
  noteSpanCount_ = 0;
  if (currentWord_.empty() || layoutLines.empty()) return;
  if (SETTINGS.quoteHighlightStyle == CrossPointSettings::QUOTE_STYLE_OFF) return;

  // A mark is an adornment: skipping one costs a band, not a page, so this declines on a tight
  // heap instead of competing with the wrap that just finished. Lower than the word-select gate
  // (extractWordsFromLayout) because the allocations below are two small fixed arrays, not a
  // page's worth of words.
  constexpr size_t kMinFreeForMarks = 8 * 1024;
  constexpr size_t kMinBlockForMarks = 3 * 1024;
  if (ESP.getFreeHeap() < kMinFreeForMarks || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < kMinBlockForMarks) {
    LOG_DBG("DDA", "note marks skipped: free=%u largest=%u", static_cast<unsigned>(ESP.getFreeHeap()),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
    return;
  }

  auto marks = makeUniqueNoThrow<DictNotes::Mark[]>(DictNotes::MAX_MARKS);
  if (!marks) {
    LOG_ERR("DDA", "OOM: note marks");
    return;
  }
  const uint32_t dictHash = DictUtils::activeDictHash(cachePath.empty() ? nullptr : cachePath.c_str());
  const int markCount = DictNotes::loadMarksForWord(currentWord_, dictHash, marks.get(), DictNotes::MAX_MARKS);
  if (markCount == 0) return;  // the common case: this word has no notes, so nothing is scanned

  // Segment view of the page in the order renderBody draws it -- that order IS the index the
  // spans carry back, so the two walks must be bounded identically.
  const int lineCount = std::min(linesPerPage, static_cast<int>(layoutLines.size()));
  int segCount = 0;
  for (int i = 0; i < lineCount; i++) segCount += static_cast<int>(layoutLines[i].segments.size());
  if (segCount <= 0) return;
  auto segs = makeUniqueNoThrow<DictNotes::Segment[]>(segCount);
  if (!segs) {
    LOG_ERR("DDA", "OOM: note segments (%d)", segCount);
    return;
  }
  int n = 0;
  for (int i = 0; i < lineCount; i++) {
    for (const auto& seg : layoutLines[i].segments) {
      segs[n].text = pagePool_.data() + seg.offset;
      segs[n].len = seg.len;
      n++;
    }
  }

  for (int i = 0; i < markCount && noteSpanCount_ < MAX_NOTE_SPANS; i++) {
    noteSpanCount_ += DictNotes::findSpans(segs.get(), segCount, marks[i].text, noteSpans_ + noteSpanCount_,
                                           MAX_NOTE_SPANS - noteSpanCount_);
  }
  LOG_DBG("DDA", "note marks: %d note(s) -> %d span(s)", markCount, noteSpanCount_);
}

void DictionaryDefinitionActivity::collectLineSink(void* ctx, DictLayout::LayoutLine&& line) {
  auto* self = static_cast<DictionaryDefinitionActivity*>(ctx);
  self->collectLineCount_++;
  // Fill by height: the page holds linesPerPage plain lines, less what paragraph gaps take. A gap
  // never opens a page.
  const int lh = self->collectLineHeight_;
  int gap = line.paraStart && self->collectUsedPx_ > 0 ? self->collectGapPx_ : 0;
  if (self->collectUsedPx_ + gap + lh > self->linesPerPage * lh) {
    self->collectPage_++;
    self->collectUsedPx_ = 0;
    gap = 0;
  }
  const int top = self->collectUsedPx_ + gap - (self->collectPage_ == 0 ? self->collectBandPx_ : 0);
  self->collectUsedPx_ += gap + lh;
  if (self->collectPage_ != self->collectTargetPage_) return;  // not on this page — discard

  // Every allocation below is on the definition-open path, which the device logs show
  // running at a few KB of free heap (largest block down to ~2KB). Under -fno-exceptions a
  // failed std::vector/std::string growth calls abort(), so the plain forms here would turn
  // a tight heap into a reboot mid-lookup. Each one now reports instead, and a line that
  // cannot be pooled in full is dropped whole — never pushed half-built, which would render
  // as a line with missing segments.
  //
  // collectLineCount_ was already incremented above, so pagination stays correct no matter
  // how many lines get dropped here; the page just renders short.
  if (self->collectOom_) return;  // page budget already blown — stop pooling, keep counting

  PooledLine pooled;
  pooled.indentLevel = line.indentLevel;
  pooled.isListItem = line.isListItem;
  pooled.y = static_cast<int16_t>(top);
  if (!reserveNoThrow(pooled.segments, line.segments.size())) {
    self->collectOom_ = true;
    return;
  }
  for (const auto& seg : line.segments) {
    PooledSegment ps;
    if (!TextPool::appendNoThrow(self->pagePool_, seg.text.c_str(), seg.text.size(), ps.offset)) {
      self->collectOom_ = true;
      return;  // pagePool_ keeps whatever earlier segments wrote; this line is not recorded
    }
    ps.len = static_cast<uint16_t>(seg.text.size());
    ps.style = seg.style;
    ps.isIpa = seg.isIpa;
    pooled.segments.push_back(ps);  // exact-size reserve above: cannot reallocate
  }
  // Guard rather than trust: the range check above bounds this to linesPerPage entries and
  // loadPage() reserved that many, so capacity is there — but an explicit check is what makes
  // "no reallocation" a property of this code instead of an invariant two functions apart.
  if (self->layoutLines.size() >= self->layoutLines.capacity()) {
    self->collectOom_ = true;
    return;
  }
  self->layoutLines.push_back(std::move(pooled));
}

// ---------------------------------------------------------------------------
// Shared helper: measure text width accounting for mixed IPA/non-IPA runs
// ---------------------------------------------------------------------------

int DictionaryDefinitionActivity::getMixedWidth(std::vector<IpaTextSpan>& ipaRuns, const char* text,
                                                EpdFontFamily::Style style) {
  // Mirrors DictLayout::Wrapper::getMixedWidth: text without IPA is one non-IPA run, so
  // measure it directly rather than copying it onto a heap that has a few KB left.
  if (!text || !text[0]) return 0;
  const IpaFontCoverage cov = ipaCoverage();
  if (!textHasIpa(text, cov)) return renderer.getTextAdvanceX(defFontId_, text, style, tracking_);
  ipaRuns.clear();
  if (!splitIpaRuns(text, ipaRuns, cov)) {
    collectOom_ = true;
    return 0;
  }
  return std::accumulate(ipaRuns.begin(), ipaRuns.end(), 0, [&](int sum, const IpaTextSpan& run) {
    return sum + renderer.getTextAdvanceX(run.isIpa ? ipaFontId() : defFontId_, run.text.c_str(), style, tracking_);
  });
}

// ---------------------------------------------------------------------------
// HTML path: run DictHtmlRenderer, lay out spans into LayoutLines
// ---------------------------------------------------------------------------

// Pen advance, NOT getTextWidth's ink extent -- renderBody() advances x by getTextAdvanceX, so
// measuring anything else lets the drawn line outrun the width it was wrapped to. Ink extent
// stops at the last inked pixel and drops the final glyph's right side bearing; the wrapper
// measures token by token, so a line accumulates one dropped bearing per token and its last
// word ends up hard against the right bezel. That also retires the single-space special case
// this used to carry: a space has no ink at all (getTextWidth returns 0 for " "), while its
// advance is exactly the gap the draw will step over.
int DictionaryDefinitionActivity::measureWidthAdapter(void* ctx, const char* text, EpdFontFamily::Style style,
                                                      bool isIpa) {
  auto* self = static_cast<DictionaryDefinitionActivity*>(ctx);
  const int fontId = isIpa ? self->ipaFontId() : self->defFontId_;
  return self->renderer.getTextAdvanceX(fontId, text, style, self->tracking_);
}

int DictionaryDefinitionActivity::trackedInkWidth(const int fontId, const char* text,
                                                  const EpdFontFamily::Style style) const {
  const int ink = renderer.getTextWidth(fontId, text, style);
  if (tracking_ == 0) return ink;
  int gaps = 0;
  uint32_t prev = 0;
  const auto* p = reinterpret_cast<const uint8_t*>(text);
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&p))) {
    if (prev != 0 && prev != ' ' && cp != ' ') gaps++;
    prev = cp;
  }
  return std::max(0, ink + gaps * tracking_);
}

void DictionaryDefinitionActivity::wrapHtml() {
  const int maxWidth = renderer.getScreenWidth() - leftPadding - rightPadding;
  // Indent step: 3 spaces worth of pixels at regular weight. Advance, not ink extent, for the
  // reason measureWidthAdapter gives -- and spaces have no ink at all, so the ink form measured
  // two space advances instead of three.
  const int indentStep = renderer.getTextAdvanceX(defFontId_, "   ", EpdFontFamily::REGULAR);
  const int bulletWidth = renderer.getTextAdvanceX(defFontId_, kBullet, EpdFontFamily::REGULAR);

  // Fully streamed: the renderer delivers spans one at a time to the Wrapper, the
  // Wrapper emits completed lines to the page collector, and the collector keeps
  // only the current page. Neither the whole-definition span/textBuf (renderer)
  // nor all pages of lines (here) is ever materialized.
  DictLayout::Measurer measure{this, &DictionaryDefinitionActivity::measureWidthAdapter};
  DictLayout::LineSink lineSink{this, &DictionaryDefinitionActivity::collectLineSink};
  DictLayout::Wrapper wrapper(DictLayout::WrapMetrics{maxWidth, indentStep, bulletWidth, tracking_}, measure, lineSink,
                              ipaCoverage());

  // Renderer is a reused activity member (3.1-A): renderFromFileStreaming resets
  // it each call (XML_ParserReset, not free+create), so no per-turn object/parser
  // churn. Streaming means it never materializes the whole-definition buffers.
  char dictPath[128];
  buildDictPath(dictPath, sizeof(dictPath), foundLocation.folderPath);
  const DictHtmlRenderer::SpanSink spanSink{&wrapper, &DictionaryDefinitionActivity::feedSpanToWrapper};
  streamMarkupEntries(dictPath, spanSink);
  wrapper.finish();
  // The wrapper's own transient strings are allocated on the same starved heap as everything
  // else here, and it stops rather than aborting when one fails. Folding its flag into
  // collectOom_ routes that into the truncation report loadPage() already emits — this is the
  // path that used to reboot the device (splitIpaRuns -> operator new(241) -> abort at 1220
  // bytes free).
  if (wrapper.oom()) collectOom_ = true;
  // Only the kept page's span text was ever copied into layoutLines.
}

void DictionaryDefinitionActivity::feedSpanToWrapper(void* ctx, const StyledSpan& span) {
  static_cast<DictLayout::Wrapper*>(ctx)->onSpan(span);
}

const char* DictionaryDefinitionActivity::entryLabel(const uint8_t entry) const {
  const char* label = foundLocation.label(entry);
  return label[0] ? label : headword.c_str();
}

namespace {
// Starts the next span on a new line: an entry's first span follows its label line.
struct EntryBreakSink {
  DictHtmlRenderer::SpanSink inner;
  bool breakNext = false;
  static void feed(void* ctx, const StyledSpan& span) {
    auto* self = static_cast<EntryBreakSink*>(ctx);
    if (!self->breakNext) return self->inner(span);
    self->breakNext = false;
    StyledSpan broken = span;
    broken.newlineBefore = true;
    self->inner(broken);
  }
};
}  // namespace

// Every entry of the lookup in turn. With several, each one opens with a bold line naming its
// headword.
void DictionaryDefinitionActivity::streamMarkupEntries(const char* dictPath, const DictHtmlRenderer::SpanSink& sink) {
  const uint8_t count = foundLocation.entryCount();
  if (count <= 1) {
    htmlRenderer_.renderFromFileStreaming(dictPath, foundLocation.offset, foundLocation.size, sink);
    return;
  }
  EntryBreakSink breaker{sink};
  const DictHtmlRenderer::SpanSink entrySink{&breaker, &EntryBreakSink::feed};
  for (uint8_t e = 0; e < count; e++) {
    StyledSpan label;
    label.text = entryLabel(e);
    label.bold = true;
    label.newlineBefore = e > 0;
    sink(label);
    breaker.breakNext = true;
    const DictLocation::Range range = foundLocation.entry(e);
    htmlRenderer_.renderFromFileStreaming(dictPath, range.offset, range.size, entrySink);
  }
}

// ---------------------------------------------------------------------------
// Plain text path: word-wrap into single-segment REGULAR lines
// ---------------------------------------------------------------------------

void DictionaryDefinitionActivity::wrapPlain() {
  std::vector<IpaTextSpan> ipaRuns;
  const int screenWidth = renderer.getScreenWidth();
  const int maxWidth = screenWidth - leftPadding - rightPadding;
  const int spaceWidth = renderer.getSpaceWidth(defFontId_, EpdFontFamily::REGULAR);

  std::string currentWord;
  std::string currentLineText;
  int currentLineWidth = 0;

  // Blank source lines are dropped, except before a line that is only one U+3010..U+3011 run after
  // a blank one: a further reading of a multi-reading entry, which gets one empty line above it.
  // Both brackets are 3-byte UTF-8, tracked as the line's first and last three bytes.
  static constexpr uint32_t kOpenBracket = 0xE38090;   // U+3010
  static constexpr uint32_t kCloseBracket = 0xE38091;  // U+3011
  struct SourceLine {
    bool wrapped = false;
    uint8_t bytes = 0;  // saturates; only "empty" and "at least three" matter
    uint32_t head = 0;
    uint32_t tail = 0;
    uint8_t opens = 0;
    uint8_t closes = 0;
    bool started = false;
    bool leadSpace = false;
  } srcLine;
  bool prevSrcBlank = false;
  // A Tatoeba example (one leading space, then Japanese) is followed by its English translation;
  // an empty line after the translation separates one pair from the next.
  // Same rule as DictGloss isExampleLine (DictGloss.cpp); keep the two in step.
  static constexpr uint32_t kArrow = 0xE28692;  // U+2192, "→ Note:" lines are not examples
  bool prevSrcExample = false;

  DictLayout::LineSink sink{this, &DictionaryDefinitionActivity::collectLineSink};
  bool paraNext = false;  // the next line starts a source line (a paragraph)
  auto flushLine = [&]() {
    if (currentLineText.empty()) return;
    DictLayout::LayoutLine line;
    line.paraStart = paraNext;
    paraNext = false;
    ipaRuns.clear();
    // A failed split leaves partial runs, which would render the line with text missing —
    // drop the segments and let the truncation report stand instead.
    if (!splitIpaRuns(currentLineText.c_str(), ipaRuns, ipaCoverage())) {
      collectOom_ = true;
      ipaRuns.clear();
    }
    // Sized exactly, so the push_back below cannot reallocate. Same reasoning as the sink:
    // an unguarded growth here aborts under -fno-exceptions, and this producer runs one
    // frame above collectLineSink — guarding only the sink would leave the reboot in place.
    if (!reserveNoThrow(line.segments, ipaRuns.size())) {
      collectOom_ = true;
    } else {
      // Move rather than copy: every consumer of ipaRuns clears it before use (here and in
      // getMixedWidth), so the runs are dead after this loop. Copying them allocated a second
      // std::string per segment — an unguarded growth, i.e. another abort site — for text that
      // was about to be discarded.
      for (auto& run : ipaRuns) {
        line.segments.push_back({std::move(run.text), EpdFontFamily::REGULAR, run.isIpa});
      }
    }
    // Emit even when empty: the sink increments collectLineCount_ before it inspects
    // anything, so pagination stays correct and the page renders a blank line rather than
    // silently renumbering itself.
    sink(std::move(line));
    currentLineText.clear();
    currentLineWidth = 0;
  };

  auto tryAppendWord = [&]() {
    if (currentWord.empty()) return;
    const int wordWidth = getMixedWidth(ipaRuns, currentWord.c_str(), EpdFontFamily::REGULAR);
    if (currentLineText.empty()) {
      currentLineText = currentWord;
      currentLineWidth = wordWidth;
    } else {
      const int testWidth = currentLineWidth + spaceWidth + wordWidth;
      if (testWidth <= maxWidth) {
        currentLineText += ' ';
        currentLineText += currentWord;
        currentLineWidth = testWidth;
      } else {
        flushLine();
        srcLine.wrapped = true;
        currentLineText = currentWord;
        currentLineWidth = wordWidth;
      }
    }
    currentWord.clear();
  };

  // Stream from .dict file — the full definition is never held in RAM.
  char dictPath[128];
  buildDictPath(dictPath, sizeof(dictPath), foundLocation.folderPath);
  HalFile dictFile;
  if (!Storage.openFileForRead("DICT", dictPath, dictFile)) return;
  char chunk[512];

  for (uint8_t e = 0; e < foundLocation.entryCount(); e++) {
    const DictLocation::Range range = foundLocation.entry(e);
    if (foundLocation.entryCount() > 1) {
      tryAppendWord();
      flushLine();
      DictLayout::LayoutLine labelLine;
      if (reserveNoThrow(labelLine.segments, 1)) {
        labelLine.segments.push_back({entryLabel(e), EpdFontFamily::BOLD, false});
      } else {
        collectOom_ = true;
      }
      sink(std::move(labelLine));
    }
    dictFile.seekSet(range.offset);
    uint32_t remaining = range.size;
    srcLine = SourceLine{};
    prevSrcBlank = false;
    prevSrcExample = false;
    paraNext = false;

    while (remaining > 0) {
      uint32_t toRead = remaining < sizeof(chunk) ? remaining : static_cast<uint32_t>(sizeof(chunk));
      int n = dictFile.read(reinterpret_cast<uint8_t*>(chunk), static_cast<int>(toRead));
      if (n <= 0) break;
      remaining -= static_cast<uint32_t>(n);

      for (int ci = 0; ci < n; ci++) {
        char c = chunk[ci];
        if (c == '\n') {
          tryAppendWord();
          if (prevSrcBlank && !srcLine.wrapped && srcLine.head == kOpenBracket && srcLine.tail == kCloseBracket &&
              srcLine.opens == 1 && srcLine.closes == 1) {
            sink(DictLayout::LayoutLine{});
          }
          flushLine();
          const uint32_t lead = srcLine.head >> 16;
          const bool full = srcLine.bytes >= 3;
          if (prevSrcExample && full && !srcLine.leadSpace && lead < 0x80 && lead != '[') {
            sink(DictLayout::LayoutLine{});
          }
          prevSrcExample = full && srcLine.leadSpace && lead >= 0x80 && srcLine.head != kArrow;
          prevSrcBlank = srcLine.bytes == 0;
          srcLine = SourceLine{};
          paraNext = true;
        } else if (c == ' ') {
          if (!srcLine.started) srcLine.leadSpace = true;
          srcLine.started = true;
          tryAppendWord();
        } else {
          srcLine.started = true;
          currentWord += c;
          srcLine.tail = ((srcLine.tail << 8) | static_cast<uint8_t>(c)) & 0xFFFFFF;
          if (srcLine.bytes < 3) {
            srcLine.bytes++;
            if (srcLine.bytes == 3) srcLine.head = srcLine.tail;
          }
          if (srcLine.tail == kOpenBracket && srcLine.opens < UINT8_MAX) srcLine.opens++;
          if (srcLine.tail == kCloseBracket && srcLine.closes < UINT8_MAX) srcLine.closes++;
        }
      }
    }
  }

  tryAppendWord();
  flushLine();
  dictFile.close();
}

// ---------------------------------------------------------------------------
// Word-select: extract words from the currently visible page
// ---------------------------------------------------------------------------

void DictionaryDefinitionActivity::extractWordsFromLayout() {
  const unsigned long t0 = millis();

  // Pre-flight gate. Everything below allocates through std::vector / std::string, i.e. through
  // the THROWING operator new (HalSystem.cpp:100), which abort()s on failure under
  // -fno-exceptions — there is no nullptr to check and no way to unwind. A device crash landed
  // exactly here: the words vector doubled 64 -> 128 (32 B/entry = 4096 B) against
  // free=7012 largest=3444.
  //
  // A larger reserve is NOT the fix and would make it worse: a whole page is roughly
  // linesPerPage x ~14 words x 32 B, so reserving the worst case is a single ~8 KB block —
  // bigger than the allocation that already failed. Declining is the only safe answer.
  //
  // First estimates, same standing as kMinFreeForStyle above: sized to clear one 4096 B
  // doubling plus the text pool with margin. Tune from the logged values.
  constexpr size_t kMinFreeForWordSelect = 12 * 1024;
  constexpr size_t kMinBlockForWordSelect = 6 * 1024;
  const size_t freeHeap = ESP.getFreeHeap();
  const size_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (freeHeap < kMinFreeForWordSelect || largestBlock < kMinBlockForWordSelect) {
    LOG_ERR("DDA", "word-select declined: free=%u largest=%u (need %u/%u)", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(largestBlock), static_cast<unsigned>(kMinFreeForWordSelect),
            static_cast<unsigned>(kMinBlockForWordSelect));
    SdDebugLog::log("DDA", "word-select declined: free=%u largest=%u", static_cast<unsigned>(freeHeap),
                    static_cast<unsigned>(largestBlock));
    // Tell the user, rather than making Confirm look dead. Same shape as the other toast sites
    // (EpubReaderActivity's mark-limit): drawPopup refreshes internally, hold it long enough to
    // read, then repaint the definition. The clean refresh stops the popup box ghosting under
    // the restored page. navigator stays empty, so loop() simply does not enter word-select.
    GUI.drawPopup(renderer, tr(STR_MEMORY_ERROR));
    activityManager.holdForReading(900);
    renderer.forceCleanRefreshNextPaint();
    requestUpdate();
    return;
  }

  const int indentStep = renderer.getTextAdvanceX(defFontId_, "   ", EpdFontFamily::REGULAR);

  std::vector<WordSelectNavigator::WordInfo> words;
  // Sized from the real page shape rather than a flat 64, because reaching 128 entries by
  // DOUBLING is the worst way to get there: it holds the old 2048 B buffer and the new 4096 B
  // one at the same time, needing 6 KB across two blocks. Reserving 128 up front is the same
  // end state through a single 4096 B allocation — and the gate above has already established
  // there is a 6 KB block to serve it. The cap keeps that first allocation at 4 KB; a page
  // needing more still grows, just from a base that covers the common case.
  words.reserve(std::min<size_t>(static_cast<size_t>(linesPerPage) * 12, 128));
  // CJK runs split into one stop per character only while the page stays under this many stops
  // (256 x 32 B = 8 KB at most, one growth past the reserve); a run that would cross it stays whole.
  constexpr size_t kMaxDefSelectStops = 256;
  // Which characters take a stop of their own, by the language of the page: its dictionary's, else
  // the book's. Chinese: every CJK character. Japanese: kanji only, since a single kana names
  // nothing (食べる -> 食 + べる). Anything else: none.
  DictLang pageLang =
      DictionaryRegistry::langForBasePath(Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str()));
  if (pageLang == DictLang::Other) {
    const uint8_t book = Dictionary::bookLang();
    if (book == static_cast<uint8_t>(DictLang::Chinese) || book == static_cast<uint8_t>(DictLang::Japanese)) {
      pageLang = static_cast<DictLang>(book);
    }
  }
  const bool splitHan = pageLang != DictLang::Other;
  const bool kanjiOnly = pageLang == DictLang::Japanese;
  // A name's middle dot (哈利·波特) and 々 split with the characters around them, then are no stop.
  const auto isNameDot = [](const uint32_t cp) { return cp == 0x00B7 || cp == 0x30FB || cp == 0x2027 || cp == 0x3005; };
  const auto takesOwnStop = [kanjiOnly](const uint32_t cp) {
    return kanjiOnly ? cjk::isHan(cp) : utf8IsCjkCodepoint(cp);
  };
  std::vector<WordSelectNavigator::Row> rows;
  rows.reserve(16);
  std::string textPool;
  textPool.reserve(512);

  // One stop per text run, at x on the line at lineY: its display text, the lookup key cleaned
  // from it, and its ink width. Returns false when cleaning leaves nothing to look up.
  const auto addStop = [&](const char* text, const size_t len, const int stopX, const int16_t stopY, const int fontId,
                           const EpdFontFamily::Style style, const bool isIpa) {
    const std::string run(text, len);
    const std::string cleaned = Dictionary::cleanWord(run);
    if (cleaned.empty()) return false;
    WordSelectNavigator::WordInfo wi;
    wi.textOffset = WordSelectNavigator::poolAppend(textPool, run.c_str(), run.size());
    wi.textLen = static_cast<uint16_t>(run.size());
    wi.lookupOffset = WordSelectNavigator::poolAppend(textPool, cleaned.c_str(), cleaned.size());
    wi.lookupLen = static_cast<uint16_t>(cleaned.size());
    wi.screenX = static_cast<int16_t>(stopX);
    wi.screenY = stopY;
    wi.width = static_cast<int16_t>(trackedInkWidth(fontId, run.c_str(), style));
    wi.style = style;
    wi.isIpa = isIpa;
    words.push_back(wi);
    return true;
  };
  // One stop for a single CJK character, without addStop's two temporary strings: cleanWord leaves
  // a lone character unchanged, so it is its own lookup key. Punctuation and a name's middle dot
  // (cleanWord keeps ·) are not stops. `charBuf` also serves the caller's advance measurement.
  char charBuf[5];
  const auto addCharStop = [&](const unsigned char* start, const size_t len, const uint32_t cp, const int stopX,
                               const int16_t stopY, const EpdFontFamily::Style style) {
    std::memcpy(charBuf, start, len);
    charBuf[len] = '\0';
    if (utf8IsCjkPunctuation(cp) || isNameDot(cp)) return false;
    WordSelectNavigator::WordInfo wi;
    wi.textOffset = WordSelectNavigator::poolAppend(textPool, charBuf, len);
    wi.textLen = static_cast<uint16_t>(len);
    wi.lookupOffset = wi.textOffset;
    wi.lookupLen = wi.textLen;
    wi.screenX = static_cast<int16_t>(stopX);
    wi.screenY = stopY;
    wi.width = static_cast<int16_t>(trackedInkWidth(defFontId_, charBuf, style));
    wi.style = style;
    words.push_back(wi);
    return true;
  };

  // The enlarged headword's characters, each its own stop at the place drawHeadBand() drew it.
  // They come first, so the band is flat indices [0, bandCount).
  int bandCount = 0;
  if (splitHan && currentPage == 0 && headBandScale_ > 0 && headCharCount_ > 0) {
    const auto* hp = reinterpret_cast<const unsigned char*>(headword.c_str());
    for (int c = 0; *hp && c < headCharCount_; c++) {
      const auto* charStart = hp;
      const uint32_t cp = utf8NextCodepoint(&hp);
      // Kana in a Japanese headword is not a stop of its own; nor is a name's middle dot.
      if (!takesOwnStop(cp) ||
          !addCharStop(charStart, static_cast<size_t>(hp - charStart), cp, headCharX_[c], 0, EpdFontFamily::REGULAR)) {
        continue;
      }
      // The band's own box: flush between the drawn advances, the ink's height with 2 px to spare.
      auto& wi = words.back();
      wi.screenY = static_cast<int16_t>(bodyStartY - 2);
      wi.width = static_cast<int16_t>(headCharX_[c + 1] - headCharX_[c]);
      bandCount++;
    }
  }

  for (int i = 0; i < linesPerPage && i < static_cast<int>(layoutLines.size()); i++) {
    const PooledLine& line = layoutLines[i];
    const int16_t lineY = static_cast<int16_t>(bodyStartY + rowOffsetPx_ + line.y);
    int x = leftPadding + line.indentLevel * indentStep;

    if (line.isListItem) {
      x += renderer.getTextAdvanceX(defFontId_, kBullet, EpdFontFamily::REGULAR);
    }

    for (const auto& seg : line.segments) {
      const int segFontId = seg.isIpa ? ipaFontId() : defFontId_;
      const int spaceWidth = renderer.getSpaceWidth(segFontId, seg.style);
      const char* p = pagePool_.data() + seg.offset;
      while (*p) {
        while (*p == ' ') {
          x += spaceWidth;
          ++p;
        }
        if (!*p) break;

        const char* tokStart = p;
        while (*p && *p != ' ') ++p;
        const size_t tokLen = static_cast<size_t>(p - tokStart);
        std::string tok(tokStart, tokLen);

        const int tokAdvanceX = renderer.getTextAdvanceX(segFontId, tok.c_str(), seg.style, tracking_);

        // One cursor stop per part, on the same dash rule the reading page uses, so
        // "word--word" is two selectable words here too. Unlike the reading page these
        // indices are not persisted anywhere, so the split is free of anchor concerns.
        PageTokens::Part parts[PageTokens::kMaxTokenParts];
        const size_t partCount = PageTokens::collectParts(tok.data(), tok.size(), parts, PageTokens::kMaxTokenParts);

        for (size_t pi = 0; pi < partCount; pi++) {
          const size_t partStart = parts[pi].start;
          const char* part = tok.data() + partStart;
          const size_t partLen = parts[pi].end - partStart;
          // Only a split token needs its prefix measured to place the part; the common case
          // is one part at offset 0, where that measurement would be wasted work.
          const int partX = x + (partStart == 0 ? 0
                                                : renderer.getTextAdvanceX(segFontId, tok.substr(0, partStart).c_str(),
                                                                           seg.style, tracking_) +
                                                      tracking_);

          // A run of CJK has no spaces, so it is one part: give each character its own stop (each
          // kanji, on a Japanese page), so a single character can be looked up. The text between
          // (Latin, or kana) stays one stop. Past kMaxDefSelectStops the run stays whole, which
          // bounds the word array.
          const auto splitsAlone = [&](const uint32_t cp) { return takesOwnStop(cp) || isNameDot(cp); };
          int runs = 0;
          bool hasOwnStop = false;  // a dot alone (pinyin fú·nóng) does not split the part
          {
            const auto* q = reinterpret_cast<const unsigned char*>(part);
            const auto* end = q + partLen;
            bool prevLatin = false;
            while (q < end) {
              const uint32_t cp = utf8NextCodepoint(&q);
              const bool alone = splitsAlone(cp);
              hasOwnStop |= takesOwnStop(cp);
              if (alone || !prevLatin) runs++;
              prevLatin = !alone;
            }
          }
          if (!splitHan || seg.isIpa || !hasOwnStop || words.size() + runs > kMaxDefSelectStops) {
            addStop(part, partLen, partX, lineY, segFontId, seg.style, seg.isIpa);
            continue;
          }
          int runX = partX;
          const auto* q = reinterpret_cast<const unsigned char*>(part);
          const auto* end = q + partLen;
          while (q < end) {
            const auto* runStart = q;
            const uint32_t cp = utf8NextCodepoint(&q);
            if (splitsAlone(cp)) {
              addCharStop(runStart, static_cast<size_t>(q - runStart), cp, runX, lineY, seg.style);
              runX += renderer.getTextAdvanceX(segFontId, charBuf, seg.style, tracking_) + tracking_;
              continue;
            }
            // The run between: up to the next character that splits alone.
            while (q < end) {
              const auto* next = q;
              if (splitsAlone(utf8NextCodepoint(&next))) break;
              q = next;
            }
            const std::string run(reinterpret_cast<const char*>(runStart), static_cast<size_t>(q - runStart));
            addStop(run.data(), run.size(), runX, lineY, segFontId, seg.style, false);
            runX += renderer.getTextAdvanceX(segFontId, run.c_str(), seg.style, tracking_) + tracking_;
          }
        }
        x += tokAdvanceX;
      }
    }
  }

  WordSelectNavigator::organizeIntoRows(words, rows);
  LOG_DBG("DDA", "extractWords: %u words in %lums", static_cast<unsigned>(words.size()), millis() - t0);
  // WordInfo carries only the isIpa flag; the navigator resolves it against these two.
  navigator.setFonts(defFontId_, ipaFontId(), ipaBaselineOffset());
  navigator.setTracking(tracking_);
  navigator.load(std::move(words), std::move(rows), std::move(textPool));
  navigator.setInvertBand(0, bandCount, headInkPx_ + 4);
}

// ---------------------------------------------------------------------------
// Input loop
// ---------------------------------------------------------------------------

void DictionaryDefinitionActivity::exitAllToBook() {
  setResult(ActivityResult{});
  finish();
}

bool DictionaryDefinitionActivity::handleLongPressExitAll(bool enabled) {
  if (enabled && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
    exitAllToBook();
    return true;
  }
  return false;
}

void DictionaryDefinitionActivity::revertDictSwitchIfPending() {
  // Gated on the flag: a plain in-definition word lookup can also be cancelled or come
  // back not-found, and must not undo an override the user set earlier and is happy with.
  if (!dictSwitchInProgress_) return;
  if (prevSessionDictWasPromotion_) {
    Dictionary::promoteFallbackDictPath(prevSessionDict_.c_str());
  } else {
    Dictionary::setSessionDictPath(prevSessionDict_.c_str());
  }
  dictSwitchInProgress_ = false;
  prevSessionDictWasPromotion_ = false;
  prevSessionDict_.clear();
}

void DictionaryDefinitionActivity::restoreChainBackIfPending() {
  if (!chainBackNavInProgress) return;
  chainBackNavInProgress = false;
  // Puts the level back. The current history index needs no repair: pop() leaves it
  // alone, and the word on screen never changed.
  chain_.unpop(pendingBack_);
  pendingBack_ = {};
}

bool DictionaryDefinitionActivity::consumeDictSwitchRelease() {
  // Swallow the Confirm release left over from the press that fired the switch, so it
  // doesn't also fall through and open word-select -- or, once the select mode is open,
  // get read as the Confirm that accepts and closes it on the very same lift.
  //
  // Clearing is driven by the isPressed LEVEL, not the wasReleased EDGE. The edge is
  // unreliable here: startLookup() makes the controller active, so loop() returns at its
  // isActive() branch for the next several frames and never reaches this function — the
  // user's release lands inside that window and is gone by the time we look. Waiting for
  // an edge that already fired left the flag stuck true, and this function then returned
  // true forever, swallowing every input including Back. Same shape as
  // DictionaryWordSelectActivity's consumeInitialBackRelease_ (line 392).
  if (dictSwitchReleaseConsumed_) {
    const bool released = mappedInput.wasReleased(MappedInputManager::Button::Confirm);
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      dictSwitchReleaseConsumed_ = false;
      // Only consume the frame if the release actually landed on it; otherwise fall
      // through so this frame's other input (Back, page turns) is still handled.
      return released;
    }
    return true;  // still physically held — keep swallowing
  }
  return false;
}

void DictionaryDefinitionActivity::refreshTabs() {
  tabCount_ = tabHits_ ? DictTabs::collect(dictionaryRegistry.indexOf(foundLocation.folderPath), tabHits_, tabs_) : 0;
}

bool DictionaryDefinitionActivity::selectTab(const int i) {
  if (i < 0 || i >= tabCount_ || controller.isActive()) return false;
  const std::string current = Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str());
  const int curIdx = dictionaryRegistry.indexOf(current);
  if (curIdx < 0 || tabs_[i].registryIdx == curIdx) return false;
  applyDictSwitch(curIdx, tabs_[i].registryIdx, current);
  return true;
}

bool DictionaryDefinitionActivity::cycleDictionary() {
  // With tabs up, the hop walks the tabs -- the dictionaries that hold this word -- instead of
  // every dictionary in the group.
  if (tabCount_ >= 2 && !controller.isActive()) {
    const int curIdx =
        dictionaryRegistry.indexOf(Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str()));
    int at = 0;
    for (int i = 0; i < tabCount_; i++) {
      if (tabs_[i].registryIdx == curIdx) at = i;
    }
    return selectTab((at + 1) % tabCount_);
  }
  // Nothing to cycle to with 0 or 1 dictionaries installed.
  if (dictionaryRegistry.count() < 2) return false;

  // Only mutate the session path while no lookup task is running — see the threading
  // note on Dictionary::setSessionDictPath.
  if (controller.isActive()) return false;

  const std::string current = Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str());
  const int curIdx = dictionaryRegistry.indexOf(current);
  // Partitioned by language group (DictionaryRegistry::langForName): a Chinese dictionary
  // cycles only to another Chinese one, and so on. Returns -1 when
  // this is the only dictionary in its group, and the guard below then leaves the screen
  // untouched.
  //
  // curIdx < 0 means the active dictionary is not in the registry (dictionary.bin empty, or
  // pointing at a folder discover() skipped as ambiguous). nextIndexInGroup has no group to
  // match then and falls back to index 0 — which is the ONE path that can cross the
  // partition. Decline instead: crossing it is exactly what this gesture prevents.
  const int nextIdx = curIdx < 0 ? -1 : dictionaryRegistry.nextEntryIndexInGroup(curIdx);
  if (nextIdx < 0) {
    SdDebugLog::log("DDA", "dict switch declined: cur=%d lang=%d count=%d", curIdx,
                    curIdx < 0 ? -1 : static_cast<int>(dictionaryRegistry.getEntries()[curIdx].lang),
                    dictionaryRegistry.count());
    return false;
  }

  applyDictSwitch(curIdx, nextIdx, current);
  return true;
}

int DictionaryDefinitionActivity::collectDictGroup(const int curIdx, const char** names, int* registryIdx,
                                                   const int cap) const {
  if (curIdx < 0) return 0;
  const auto& entries = dictionaryRegistry.getEntries();
  if (curIdx >= static_cast<int>(entries.size())) return 0;
  const DictLang wantLang = entries[curIdx].lang;
  int count = 0;
  for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
    if (entries[i].lang != wantLang) continue;
    if (count < cap) {
      // Borrowed, not copied: the registry outlives this screen, and building a
      // vector<string> here would allocate a list OptionPopup::show is about to copy anyway.
      names[count] = entries[i].name.c_str();
      registryIdx[count] = i;
    }
    ++count;
  }
  return count;
}

bool DictionaryDefinitionActivity::openDictPicker() {
  // Same gate as cycleDictionary: the session path may only be mutated with no lookup task
  // running (see Dictionary::setSessionDictPath).
  if (controller.isActive()) return false;
  if (dictPicker_ && dictPicker_->isActive()) return true;

  const std::string current = Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str());
  const int curIdx = dictionaryRegistry.indexOf(current);

  const char* names[OptionPopup::MAX_OPTIONS];
  int registryIdx[OptionPopup::MAX_OPTIONS];
  // Returns the FULL group size even when it overruns the arrays, so the two rejections below
  // can be told apart.
  const int count = collectDictGroup(curIdx, names, registryIdx, OptionPopup::MAX_OPTIONS);
  if (count > OptionPopup::MAX_OPTIONS) {
    // The dialog does not scroll, so rows past the cap would be silently unreachable
    // (OptionPopup.h). Keep the cycle for such a group: slower, but it reaches every member.
    return cycleDictionary();
  }
  if (count < 2) {
    // curIdx < 0, or the sole member of its group. cycleDictionary declines on exactly these
    // terms -- crossing the st-/other partition is what both gestures exist to prevent -- so
    // take the gesture and do nothing rather than fall through to word-select.
    SdDebugLog::log("DDA", "dict picker declined: cur=%d group=%d installed=%d", curIdx, count,
                    dictionaryRegistry.count());
    return true;
  }

  // Allocated per use rather than held as a member the way every other OptionPopup host does
  // (EpubReaderActivity, SettingsActivity, ...). An OptionPopup measures 636 bytes here, most of
  // it the double-buffered InteractionBuffer<17>, and this is the object whose push has aborted
  // the device on a stressed heap (SdCardFont.cpp:126) -- by value it would carry that on every
  // definition ever opened, 5060 -> 5692 bytes. The gesture instead fires with the definition
  // already painted and no lookup or glyph prewarm in flight, the calmest moment this screen
  // has. On OOM fall back to the cycle -- the behaviour this replaces, so nothing is lost but
  // the choice.
  dictPicker_ = makeUniqueNoThrow<OptionPopup>();
  if (!dictPicker_) {
    LOG_ERR("DDA", "OOM: dict picker");
    return cycleDictionary();
  }

  int selected = 0;
  for (int i = 0; i < count; ++i)
    if (registryIdx[i] == curIdx) selected = i;

  dictPicker_->show(tr(STR_DICTIONARY), names, count, selected, [this](const int chosen) {
    // Re-derive the list rather than capturing it: the row index only means anything against
    // the same enumeration that drew it, and collectDictGroup is the one place that exists.
    const std::string now = Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str());
    const int nowIdx = dictionaryRegistry.indexOf(now);
    const char* pickNames[OptionPopup::MAX_OPTIONS];
    int pickIdx[OptionPopup::MAX_OPTIONS];
    const int n = collectDictGroup(nowIdx, pickNames, pickIdx, OptionPopup::MAX_OPTIONS);
    if (chosen < 0 || chosen >= n || chosen >= OptionPopup::MAX_OPTIONS) return;
    if (pickIdx[chosen] == nowIdx) {
      requestUpdate();  // already in force: repaint over the dialog, change nothing
      return;
    }
    applyDictSwitch(nowIdx, pickIdx[chosen], now);
  });
  requestUpdate();
  return true;
}

bool DictionaryDefinitionActivity::handleDictSwitch() {
  if (dictSwitchReleaseConsumed_ && consumeDictSwitchRelease()) return true;

  // Fire at the threshold rather than on release, so the gesture is distinguishable
  // from the short Confirm that opens word-select.
  if (!mappedInput.isPressed(MappedInputManager::Button::Confirm) ||
      mappedInput.getHeldTime() < Dictionary::LONG_PRESS_MS) {
    return false;
  }
  if (dictionaryRegistry.count() < 2 || controller.isActive()) return false;

  // Swallow the trailing release either way. Falling through on a DECLINED hop left
  // `wasReleased(Confirm)` to open word-select below — no heldTime check there — so a
  // declined long press acted like a short one instead of doing nothing, which is what
  // the gesture documents.
  //
  // Still fired at the THRESHOLD rather than on release, so the gesture stays distinguishable
  // from the short Confirm that opens word-select. The picker opens under a Confirm that is
  // still physically down, but it selects on wasPressed — an EDGE — so the opening hold cannot
  // pick a row, and the release that follows lands inside the controller-active window that
  // consumeDictSwitchRelease (above) is built to swallow.
  dictSwitchReleaseConsumed_ = true;
  openDictPicker();
  return true;
}

void DictionaryDefinitionActivity::applyDictSwitch(const int curIdx, const int nextIdx, const std::string& current) {
  prevSessionDict_ = current;
  // A fallback promotion is scoped to the entry on screen; restoring it as an explicit
  // path would make it outlive that entry, which is exactly what the scoping prevents.
  prevSessionDictWasPromotion_ = Dictionary::sessionPathIsFallbackPromotion();
  dictSwitchInProgress_ = true;
  Dictionary::setSessionDictPath(dictionaryRegistry.getEntries()[nextIdx].basePath.c_str());
  LOG_DBG("DDA", "dict switch -> %s", dictionaryRegistry.getEntries()[nextIdx].name.c_str());
  // To SD as well as serial: a wrong-group hop is only diagnosable from the pair of group
  // flags, and the SD log is what actually comes back from a device session.
  SdDebugLog::log("DDA", "dict switch: %s(lang=%d) -> %s(lang=%d)",
                  dictionaryRegistry.getEntries()[curIdx].name.c_str(),
                  static_cast<int>(dictionaryRegistry.getEntries()[curIdx].lang),
                  dictionaryRegistry.getEntries()[nextIdx].name.c_str(),
                  static_cast<int>(dictionaryRegistry.getEntries()[nextIdx].lang));
  // The word the user looked up, not `headword`: after a stem hit headword holds the stem, and
  // re-resolving that would skip the next dictionary's exact match ("interloper" -> "interlope").
  // recordHistory=false: the word is already in history from the original lookup.
  // A switch names its dictionary: no per-word routing may send the word elsewhere.
  controller.setKeepActiveDict(true);
  controller.startLookup(currentWord_.empty() ? headword : currentWord_, false);
  controller.setKeepActiveDict(false);
}

bool DictionaryDefinitionActivity::cardActionable() const {
  // No card to act on, or no book to hold one.
  if (!cardDictExists_ || cachePath.empty() || historyWord.empty()) return false;
  // historyWord names the word the reader enrolled. It goes stale the moment the user chains
  // forward to another word from inside a definition, and chained words were never enrolled
  // (enrollment only happens at the reader's word-select gesture) — so acting here would hit
  // the ORIGINAL card. pop()/unpop() bring depth back to 0, which re-arms both offers.
  return chain_.depth() == 0;
}

void DictionaryDefinitionActivity::probeCurrentCard() {
  currentHasCard_ = false;
  currentCount_ = 1;
  placeOffer_ = false;
  if (cachePath.empty() || currentWord_.empty()) return;
  uint32_t ignoredHash = 0;
  currentHasCard_ = FlashcardDeck::cardDict(cachePath, currentWord_, ignoredHash, &currentCount_);
  placeOffer_ = currentHasCard_ && !pageCardWord_.empty() && currentWord_ == pageCardWord_ &&
                !FlashcardDeck::hasPlace(cachePath, currentWord_, pageCardExcerpt_, pageCardChapter_);
}

bool DictionaryDefinitionActivity::addOfferStands() const {
  if (cachePath.empty() || currentWord_.empty() || controller.isActive()) return false;
  if (!currentHasCard_) return true;
  return placeOffer_ && !setOfferStands(DictUtils::activeDictHash(cachePath.c_str()));
}

const char* DictionaryDefinitionActivity::addOfferLabel() const {
  return currentHasCard_ ? tr(STR_ADD_PLACE) : tr(STR_ADD_CARD);
}

bool DictionaryDefinitionActivity::addCurrentCard() {
  if (!addOfferStands()) return false;
  if (currentHasCard_) {
    const auto r = FlashcardDeck::addPlace(cachePath, currentWord_, pageCardExcerpt_, pageCardChapter_);
    SdDebugLog::log("DDA", "card place add: %s result=%d chapterBytes=%u", currentWord_.c_str(), static_cast<int>(r),
                    static_cast<unsigned>(pageCardChapter_.size()));
    if (r == FlashcardDeck::AddPlaceResult::Failed) return false;  // offer stays up to be retried
    probeCurrentCard();
    requestUpdate();
    return true;
  }
  // No re-count window, unlike the automatic enrol at the reader's word-select
  // (DictionaryWordSelectActivity.cpp:630): that throttle exists to stop a re-LOOKUP of the same
  // word inflating its tally, and swallowing a button the user deliberately pressed would look
  // exactly like the press doing nothing.
  // `today` only dates the new card: this path never re-enrolls, so it never counts as forgetting.
  uint8_t dow = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  const uint32_t today = halClock.isAvailable() && halClock.getLocalDateTime(dow, day, month, year, hour, minute)
                             ? readingHistoryDayIndex(year, month, day)
                             : 0;
  const bool fromPage = !pageCardWord_.empty() && currentWord_ == pageCardWord_;
  const bool fromChain = !fromPage && !chainCardWord_.empty() && currentWord_ == chainCardWord_;
  if (!FlashcardDeck::enroll(
          cachePath, currentWord_, fromPage ? pageCardExcerpt_ : (fromChain ? chainCardExcerpt_ : std::string()),
          fromPage ? pageCardChapter_ : std::string(), DictUtils::activeDictHash(cachePath.c_str()), 0, 0, today)) {
    LOG_ERR("DDA", "add card failed for '%s'", currentWord_.c_str());
    SdDebugLog::log("DDA", "card add FAILED: %s", currentWord_.c_str());
    return false;  // offer stays up to be retried
  }
  SdDebugLog::log("DDA", "card added: %s fromPage=%d fromChain=%d excerptBytes=%u chapterBytes=%u",
                  currentWord_.c_str(), fromPage ? 1 : 0, fromChain ? 1 : 0,
                  static_cast<unsigned>(fromPage    ? pageCardExcerpt_.size()
                                        : fromChain ? chainCardExcerpt_.size()
                                                    : 0),
                  fromPage ? static_cast<unsigned>(pageCardChapter_.size()) : 0u);
  probeCurrentCard();
  // The offer disappearing and the "x1" badge arriving ARE the confirmation, drawn from the state
  // this just changed -- the same argument setCardDictToActive() makes.
  requestUpdate();
  return true;
}

bool DictionaryDefinitionActivity::setOfferStands(const uint32_t activeHash) const {
  if (!cardActionable()) return false;
  // Nothing to commit when the card already names this dictionary. A card recording 0 (a
  // legacy card, or one enrolled before the association existed) DOES stand: that is the only
  // way those cards ever get stamped.
  return activeHash != 0 && activeHash != cardDictHash_;
}

const std::string& DictionaryDefinitionActivity::deleteTargetWord() const {
  static const std::string kNone;
  if (cardActionable()) return historyWord;
  if (!cachePath.empty() && currentHasCard_ && !controller.isActive()) return currentWord_;
  return kNone;
}

void DictionaryDefinitionActivity::promptDeleteCard(const bool confirm) {
  // Captured by value: the callback runs after this frame, and a deck rewrite or a chain
  // navigation in between could leave historyWord naming something else by then. Same reason
  // FlashcardReviewActivity::promptDelete copies the word out before prompting.
  const std::string word = deleteTargetWord();
  if (word.empty()) return;
  SdDebugLog::log("DDA", "delete prompt: %s free=%u largest=%u", word.c_str(), static_cast<unsigned>(ESP.getFreeHeap()),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  if (!confirm) {
    deleteCardNow(word);
    return;
  }
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the definition, card untouched
          return;
        }
        deleteCardNow(word);
      },
      renderer, mappedInput, tr(STR_FLASHCARD_DELETE_TITLE), word);
}

void DictionaryDefinitionActivity::deleteCardNow(const std::string& word) {
  FlashcardDeck::remove(cachePath, word);
  // The re-count throttle keys on the word, not the card, so without this a lookup of the
  // same word inside the window would be suppressed against a card that no longer exists
  // and the underline would not come back.
  FlashcardDeck::clearEnrollCooldown();
  if (word != historyWord) {
    // A card added on this screen: the word-select card and its offers are untouched, so
    // stay on the definition with Add Card offered again.
    SdDebugLog::log("DDA", "card deleted (this screen): %s", word.c_str());
    probeCurrentCard();
    requestUpdate();
    return;
  }
  // Read once in onEnter() and never refreshed, so it has to be corrected here or both
  // offers keep standing over a card that is gone. Retiring the Set offer too is right:
  // there is nothing left to point at a dictionary.
  cardDictExists_ = false;
  cardDictHash_ = 0;
  SdDebugLog::log("DDA", "card deleted: %s", word.c_str());
  // Close the definition: the delete is the last thing the user came here to do, and the
  // screen it would return to still describes a card that no longer exists. Exiting is
  // also what repairs the callers -- word-select finishes with us and lets the reader
  // repaint its underlines (openWordSelect's result handler calls reloadLookupMarks), and
  // the review session re-probes the deck and drops the card it was about to grade
  // (FlashcardReviewActivity.cpp:346-362). Both already run on the ordinary Back.
  DictUtils::cancelAndFinish(*this);
}

bool DictionaryDefinitionActivity::setCardDictToActive() {
  const uint32_t activeHash = DictUtils::activeDictHash(cachePath.empty() ? nullptr : cachePath.c_str());
  if (!setOfferStands(activeHash)) return false;
  // Keyed on historyWord, NOT controller.getLookupWord(): the two diverge on a chain-forward,
  // and the card is filed under the word enrolled at word-select.
  if (!FlashcardDeck::setCardDict(cachePath, historyWord, activeHash)) {
    // Two different failures share that false: the card went away underneath us (deleted from
    // the list, or by a sync), or the deck rewrite itself failed. Ask which. Retiring the offer
    // on an I/O failure would look exactly like success -- the offer disappearing IS the
    // confirmation -- so leave it standing to be retried, and only drop it when the card is
    // genuinely gone.
    uint32_t stillRecorded = 0;
    cardDictExists_ = FlashcardDeck::cardDict(cachePath, historyWord, stillRecorded);
    LOG_ERR("DDA", "set card dict failed for '%s' (card %s)", historyWord.c_str(),
            cardDictExists_ ? "present" : "gone");
    SdDebugLog::log("DDA", "card dict set FAILED: %s (card %s)", historyWord.c_str(),
                    cardDictExists_ ? "present" : "gone");
    requestUpdate();
    return true;  // the offer stood when pressed, so the press was still ours
  }
  cardDictHash_ = activeHash;
  SdDebugLog::log("DDA", "card dict set: %s -> %lu", historyWord.c_str(), static_cast<unsigned long>(activeHash));
  // The offer disappearing IS the confirmation — it is drawn from the state this just changed.
  requestUpdate();
  return true;
}

bool DictionaryDefinitionActivity::openWordMenu(const int x, const int y) {
  // The hold is the only route into a second lookup on a board with no Confirm button --
  // word-select mode is driven by handleNavigation/handleConfirmLookup, so entering it there
  // would be a dead end -- and for the same reason it is the only route into a note.
  //
  // Extracted per hold rather than cached: the navigator is built from the page currently laid
  // out, and paging or a dictionary switch replaces it. Rebuilding is what keeps it honest.
  extractWordsFromLayout();
  // Empty means the heap gate declined, and it has already drawn the memory toast -- saying
  // anything more here would talk over it.
  if (navigator.isEmpty()) return false;

  const int hit = navigator.wordIndexAtPoint(x, y, getLineHeight());
  if (hit < 0 || !navigator.selectFlatIndex(hit)) {
    // A hold on a margin or an inter-word gap means nothing; do not guess at the nearest word.
    navigator.reset();
    return false;
  }
  // Show which word the hold grabbed before offering to act on it -- the reading page's gesture,
  // beat for beat (EpubReaderActivity.cpp:1489-1493): invert the word's band, then push just that
  // rectangle. On a tightly-spaced definition this is the difference between trusting the choice
  // and guessing at it. Nothing has to erase the band: the menu, the lookup popup and the new
  // definition all repaint over it.
  {
    RenderLock lock;  // the band lands in the framebuffer the render task also paints into
    navigator.renderHighlight(renderer, getLineHeight());
    const WordSelectNavigator::Rect dirty = navigator.computeDirtyRect(/*prevWordIdx=*/-1, hit, getLineHeight());
    renderer.displayWindowRegion(dirty.x, dirty.y, dirty.width, dirty.height);
  }
  // The framebuffer no longer matches any differential snapshot, so make the next render repaint
  // in full rather than restoring stale pixels over the band.
  nextRenderMode_ = RenderMode::FullPage;
  prevHighlightIdx_ = -1;

  openPhraseMenu(hit, hit, /*rangeSettled=*/false);
  return true;
}

void DictionaryDefinitionActivity::openPhraseMenu(const int fromIdx, const int toIdx, const bool rangeSettled) {
  // Allocated per use, exactly as dictPicker_ is and for the same reason -- see the note at
  // openDictPicker(). On OOM do what the gesture did before this menu existed rather than eating
  // it: look the selection up.
  wordMenu_ = makeUniqueNoThrow<OptionPopup>();
  if (!wordMenu_) {
    LOG_ERR("DDA", "OOM: word menu");
    isWordSelectMode = false;
    chainExcerptPending_ =
        navigator.buildSentenceExcerpt(fromIdx, toIdx, FlashcardDeck::EXCERPT_MAX, kChainExcerptWords);
    controller.lookupOrPopup(navigator.buildPhrase(fromIdx, toIdx));
    return;
  }

  // The dialog covers the middle of the page, so the band it is asking about may well be behind
  // it; naming the selection in the title keeps it readable. Same reason the reading page's hold
  // menu quotes its word (EpubReaderActivity.cpp:1594-1599).
  std::string shown = navigator.buildDisplayPhrase(fromIdx, toIdx);
  constexpr size_t kTitleTextMax = 36;
  if (shown.size() > kTitleTextMax) {
    size_t n = kTitleTextMax;
    while (n > 0 && (static_cast<unsigned char>(shown[n]) & 0xC0) == 0x80) n--;  // never split a codepoint
    shown.resize(n);
    shown += "...";
  }
  char title[64];
  snprintf(title, sizeof(title), "\"%s\"", shown.c_str());
  const char* actions[] = {tr(STR_LOOKUP_SHORT), tr(STR_ADD_HIGHLIGHT)};

  wordMenu_->show(title, actions, static_cast<int>(std::size(actions)), 0,
                  [this, fromIdx, toIdx, rangeSettled](const int chosen) {
                    if (chosen == 1) {
                      if (rangeSettled) {
                        saveNoteFromSelection(fromIdx, toIdx);
                        return;
                      }
                      // Anchor here and let the next tap pick the other end. The band already
                      // drawn over this word becomes the start of the range.
                      selectPurpose_ = SelectPurpose::Note;
                      isWordSelectMode = navigator.beginMultiSelectAt(fromIdx);
                      requestUpdate();
                      return;
                    }
                    if (chosen != 0) {
                      // Dismissed. The words extracted to open this menu are a page's worth of
                      // heap on the screen with least of it, so they go back now rather than
                      // living until the next page turn.
                      if (!isWordSelectMode) navigator.reset();
                      requestUpdate();  // repaint over the dialog, change nothing else
                      return;
                    }
                    // buildPhrase, not buildDisplayPhrase: a lookup wants the cleaned text, which
                    // for a single word is exactly what lookupSelected would have used.
                    isWordSelectMode = false;
                    const std::string phrase = navigator.buildPhrase(fromIdx, toIdx);
                    chainExcerptPending_ =
                        navigator.buildSentenceExcerpt(fromIdx, toIdx, FlashcardDeck::EXCERPT_MAX, kChainExcerptWords);
                    // The words + rows + text pool go back to the heap before the chained
                    // definition wraps, which is the allocation that matters on the X3;
                    // lookupOrPopup has copied what it needs by then.
                    controller.lookupOrPopup(phrase);
                    navigator.reset();
                  });
  requestUpdate();
}

void DictionaryDefinitionActivity::saveNoteFromSelection(const int fromIdx, const int toIdx) {
  isWordSelectMode = false;
  selectPurpose_ = SelectPurpose::Lookup;

  // currentWord_, NOT historyWord: a note belongs to the definition ON SCREEN, and those two
  // diverge on the first chain-forward. The opposite of the flashcard key, which has to stay on
  // the word the reader enrolled (see cardActionable()).
  //
  // Filed under the DICTIONARY, not the book: the note marks this entry in whatever book it is
  // opened from next. activeDictHash honours the session override, so a note taken after a
  // long-press switch is filed under the dictionary actually on screen.
  const std::string text = navigator.buildDisplayPhrase(fromIdx, toIdx);
  const uint32_t dictHash = DictUtils::activeDictHash(cachePath.empty() ? nullptr : cachePath.c_str());
  const bool saved = !text.empty() && DictNotes::add(currentWord_, dictHash, text);
  if (!saved) LOG_ERR("DDA", "note save failed for '%s'", currentWord_.c_str());

  navigator.reset();
  {
    RenderLock lock;
    GUI.drawPopup(renderer, saved ? tr(STR_NOTE_SAVED) : tr(STR_MEMORY_ERROR));  // refreshes internally
  }
  activityManager.holdForReading(700);
  // The popup was drawn over the page, and the mark this note leaves only appears on the repaint.
  renderer.forceCleanRefreshNextPaint();
  nextRenderMode_ = RenderMode::FullPage;
  prevHighlightIdx_ = -1;
  computeNoteSpans();
  requestUpdate();
}

void DictionaryDefinitionActivity::loop() {
  // --- Dictionary picker (modal over whatever is on screen) ---
  // First, so nothing underneath can read the same frame. Released as soon as it closes: the
  // popup is only allocated for as long as it is up (see openDictPicker).
  if (dictPicker_) {
    const bool took = dictPicker_->handleInput(mappedInput, [this] { requestUpdate(); });
    if (!dictPicker_->isActive()) dictPicker_.reset();
    if (took) return;
  }

  // --- Look Up / Highlight menu (modal, same lifecycle as the picker above) ---
  if (wordMenu_) {
    const bool took = wordMenu_->handleInput(mappedInput, [this] { requestUpdate(); });
    if (!wordMenu_->isActive()) wordMenu_.reset();
    if (took) return;
  }

  // --- Controller active (LookingUp / AltFormPrompt / NotFound) ---
  if (controller.isActive()) {
    const DictionaryLookupController::LookupEvent event = controller.handleInput();
    // A miss the controller recorded (DictionaryLookupController::handleLookupFailed) grew the
    // history log without any navigation, so every chain index moved. Re-index before
    // anything reads them, or the next Back resolves one slot too new.
    if (const LookupHistory::WriteResult missWrite = controller.takeHistoryWrite(); missWrite.wrote) {
      chain_.onHistoryWrite(missWrite.prevIndex);
    }
    switch (event) {
      case DictionaryLookupController::LookupEvent::FoundDefinition: {
        const bool wasBackNav = chainBackNavInProgress;
        // A dictionary switch re-resolves the SAME word, so it is not navigation:
        // no chain entry, no history write, no page restore. It only re-wraps.
        const bool wasDictSwitch = dictSwitchInProgress_;
        // The page the word being left is on, captured before wrapText() below resets it.
        // The chain entry for it is pushed after the history write, which is what decides
        // how the indices move.
        const uint16_t leftOnPage = static_cast<uint16_t>(currentPage);
        chainBackNavInProgress = false;
        dictSwitchInProgress_ = false;
        prevSessionDict_.clear();
        prevSessionDictWasPromotion_ = false;
        headword = controller.getFoundWord();
        foundLocation = controller.getFoundLocation();
        tabHits_ = controller.foundSlots();
        refreshTabs();
        // A chained lookup is a new definition, so it re-measures. The other stamp site is
        // onEnter(); a page turn is deliberately neither. See openStartMs_ / openMs_.
        openStartMs_ = millis();
        openMs_ = 0;
        wrapText();  // resets currentPage to 0 and loads page 0
        if (wasBackNav) {
          // Re-derive the now-current word's history position and restore its page.
          if (pendingBack_.root) {
            chain_.setAtUnloggedRoot();
          } else {
            chain_.setCurrentHistIndex(pendingBack_.histIndex);
          }
          currentPage = (pendingBack_.page < totalPages) ? pendingBack_.page : (totalPages - 1);
          if (currentPage < 0) currentPage = 0;
          if (currentPage > 0) loadPage(currentPage);
        }
        isWordSelectMode = false;
        // Follow the word now on screen. NOT on a dictionary switch: that re-resolves the SAME
        // word (currentWord_ itself), so there is nothing to follow. Chain-forward and chain-back
        // both arrive here with getLookupWord() equal to the word being displayed.
        if (!wasDictSwitch) {
          currentWord_ = controller.getLookupWord();
          // A chained word's card takes the definition sentence it was chosen in.
          if (!wasBackNav && !chainExcerptPending_.empty()) {
            chainCardWord_ = currentWord_;
            chainCardExcerpt_ = std::move(chainExcerptPending_);
            SdDebugLog::log("DDA", "chain excerpt word=%s text=%.160s", chainCardWord_.c_str(),
                            chainCardExcerpt_.c_str());
          }
          chainExcerptPending_.clear();
          probeCurrentCard();
          // wrapText() above marked the page while currentWord_ still named the word being left,
          // so the spans it found belong to the wrong definition. A switch needs no second pass:
          // it keeps the word and only changes which dictionary answered, which computeNoteSpans
          // reads for itself.
          computeNoteSpans();
        }
        // immediate=true for the same reason as onEnter(): the history write below would
        // otherwise run in front of the render rather than beside it. Same safety argument —
        // every field render() reads is settled by wrapText()/loadPage() above, and the switch
        // returns straight after this case with nothing else touched.
        requestUpdate(true);
        // Chain-forward records; chain-back-nav and dictionary switches do not (both
        // re-resolve a word that is already in history).
        const LookupHistory::WriteResult write =
            LookupHistory::addWordIf(cachePath, controller.getLookupWord(),
                                     DictionaryLookupController::toHistStatus(controller.getFoundStatus()),
                                     !wasBackNav && !wasDictSwitch && controller.getRecordHistory());
        // Forward: push a back-entry for the word being left, referencing its history
        // position. Driven by what the write actually did rather than by a re-derived
        // "will this be logged?" — the log skips stopwords and MOVES a word it already
        // holds, and each of those shifts the indices differently.
        if (!wasBackNav && !wasDictSwitch) chain_.onForward(leftOnPage, write.wrote, write.prevIndex);
        break;
      }
      case DictionaryLookupController::LookupEvent::NotFoundDismissedBack:
        // The previous definition is still on screen. If a dictionary switch is what
        // failed, put the old dictionary back so the footer label and the body agree.
        revertDictSwitchIfPending();
        restoreChainBackIfPending();
        requestUpdate();
        break;
      case DictionaryLookupController::LookupEvent::NotFoundDismissedDone:
        // Done closes the screen, so there is no stale body to disagree with the override.
        // No need to revert either: onExit() restores the dictionary that was in force when
        // this screen opened, so the choice cannot outlive the word it was made for.
        dictSwitchInProgress_ = false;
        prevSessionDict_.clear();
        prevSessionDictWasPromotion_ = false;
        setResult(ActivityResult{});
        finish();
        break;
      case DictionaryLookupController::LookupEvent::Cancelled:
        revertDictSwitchIfPending();
        restoreChainBackIfPending();
        isWordSelectMode = false;
        navigator.reset();
        requestUpdate();
        break;
      default:
        break;
    }
    return;
  }

  // --- Word-select mode ---
  if (isWordSelectMode) {
    if (navigator.handleNavigation(mappedInput, renderer, SETTINGS.getReaderSwapWordSelectAxes())) {
      requestUpdate();
    }

    // Touch closes a note range on the second tap -- the first being the hold that opened the
    // menu. The reading page's own highlight selection works exactly this way
    // (DictionaryWordSelectActivity.cpp:745-752), and on a board with no Confirm it is the only
    // way to finish one.
    //
    // BEFORE handleMultiSelectInput, not after: a board with touch.synthConfirm turns this very
    // tap into a Confirm release as well, and that would be read there as "end the range" while
    // the cursor is still on the anchor -- saving one word instead of the range the finger just
    // drew.
    if (selectPurpose_ == SelectPurpose::Note && navigator.isMultiSelecting()) {
      int tx = 0;
      int ty = 0;
      if (mappedInput.wasScreenTapped(tx, ty)) {
        const int hit = navigator.wordIndexAtPoint(tx, ty, getLineHeight());
        if (hit >= 0) {
          // Tapping the anchor again is a legitimate one-word note, so no minimum length.
          const int anchor = navigator.getAnchorFlatIndex();
          navigator.selectFlatIndex(hit);
          saveNoteFromSelection(anchor, hit);
          // Swallow the synthetic Confirm this tap may leave behind, or it falls through to view
          // mode and re-opens word-select the moment the note is saved. Same latch the dictionary
          // switch uses for the same reason (consumeDictSwitchRelease).
          dictSwitchReleaseConsumed_ = true;
        }
        return;
      }
    }

    // Driven here rather than through DictionaryLookupController::handleMultiSelect, which looks
    // a finished phrase up unconditionally. That is still right for the reading page's
    // word-select; on this screen a finished range is a choice between two outcomes, and in Note
    // mode it is never a lookup.
    {
      // Read before handleMultiSelectInput: it clears the mode on PhraseReady, and the anchor is
      // half of the range both outcomes need.
      const int anchor = navigator.getAnchorFlatIndex();
      std::string phrase;  // rebuilt from the range instead: a note keeps the text as drawn
      switch (navigator.handleMultiSelectInput(mappedInput, phrase)) {
        case WordSelectNavigator::MultiSelectAction::PhraseReady:
          if (selectPurpose_ == SelectPurpose::Note) {
            saveNoteFromSelection(anchor, navigator.getCurrentFlatIndex());
          } else {
            openPhraseMenu(anchor, navigator.getCurrentFlatIndex(), /*rangeSettled=*/true);
          }
          return;
        case WordSelectNavigator::MultiSelectAction::ExitedMultiSelect:
          // Backing out of a note range leaves the mode nothing to select for, so it goes too.
          if (selectPurpose_ == SelectPurpose::Note) {
            isWordSelectMode = false;
            selectPurpose_ = SelectPurpose::Lookup;
            navigator.reset();
          }
          requestUpdate();
          return;
        case WordSelectNavigator::MultiSelectAction::EnteredMultiSelect:
          requestUpdate();
          return;
        case WordSelectNavigator::MultiSelectAction::Consumed:
          return;
        case WordSelectNavigator::MultiSelectAction::None:
          break;
      }
    }

    if (!navigator.isMultiSelecting()) {
      if (controller.handleConfirmLookup(navigator)) return;

      if (handleLongPressExitAll(true)) return;

      // Short press Back: exit word-select mode.
      if (mappedInput.wasReleased(MappedInputManager::Button::Back) &&
          mappedInput.getHeldTime() < Dictionary::LONG_PRESS_MS) {
        isWordSelectMode = false;
        navigator.reset();
        requestUpdate();
      }
    }
    return;
  }

  // --- View mode ---
  // Right doubles as "set this dictionary on the card" while the offer stands, so it is
  // tested before the paging block below — otherwise the same release would also turn the
  // page. Only the Right ALIAS is taken: the PageForward side button and the right-two-thirds
  // tap still page, which is what keeps a multi-page definition navigable after a switch.
  //
  // Gated on the release FIRST: setCardDictToActive() resolves the active dictionary path,
  // which allocates, and this runs on every frame of the input loop. It returns false when the
  // offer does not stand — the common case, since a freshly looked-up word's card already names
  // the dictionary on screen — and the press then falls through to page forward as usual.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) && cardDictExists_ && chain_.depth() == 0 &&
      setCardDictToActive()) {
    return;
  }

  // Right's other job, on the same terms: with no card for the word on screen it adds one. Set and
  // Add can never both stand -- one needs a card, the other needs none -- so the two tests above
  // and below share the button without ambiguity, and neither takes the release unless its offer
  // is up, which is what keeps page-forward working.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) && addCurrentCard()) {
    return;
  }

  // Left is the mirror of that trade: it deletes this word's card while the offer stands, and
  // otherwise falls through to page back below. Only the Left ALIAS is taken — the PageBack side
  // button and the left-third tap still page, so a multi-page definition stays navigable either
  // way. Tested before the paging block for the same reason as Right: one release must not both
  // open the prompt and turn the page.
  //
  // Orientation needs nothing here. wasReleased defaults to applySwap=true, and mapButton()
  // already trades the two front buttons in the orientations that flip them, so "Left" is always
  // the button under the hint label render() drew.
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) && deleteOfferStands()) {
    promptDeleteCard();
    return;
  }

  const bool prevPage = mappedInput.wasReleased(MappedInputManager::Button::PageBack) ||
                        mappedInput.wasReleased(MappedInputManager::Button::Left);
  const bool nextPage = mappedInput.wasReleased(MappedInputManager::Button::PageForward) ||
                        mappedInput.wasReleased(MappedInputManager::Button::Right);

  // else-if, where the clamped version used two independent ifs: with wrapping neither branch
  // is a no-op any more, so a frame that somehow saw both releases would re-parse the
  // definition twice to land back where it started.
  if (prevPage) {
    turnPage(false);
  } else if (nextPage) {
    turnPage(true);
  }

  // Swipe page-turn (view mode). Up = forward, Down = back, matching every other paged screen
  // (UiListActivity::loop, EpubReaderActivity's panel list). This is the ONLY gesture that
  // pages a definition on a board with no PageBack/PageForward and no Left/Right
  // (BoardConfig.h, XTEINK_X4_PRO), where the tap thirds below were previously the only route.
  //
  // Placed after the Right/Left card-dictionary offers above so it cannot pre-empt them, and it
  // collides with nothing else on this screen: the Back gesture aliased onto Button::Back is
  // horizontal (wasBackGesture requires |dx| > |dy|), and a contact that travels past the 60px
  // swipe slop is rejected by wasTouchTap, so a gesture is either a tap or a swipe, never both.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    turnPage(swipe == MappedInputManager::SwipeDir::Up);
    return;
  }

  // Hold the footer dictionary name to pick one, the touch counterpart of the Confirm hold
  // below. The X4 Pro has no Confirm pin at all (BoardConfig.h, XTEINK_X4_PRO), so without this
  // the picker would be unreachable there and the tap-to-cycle its only switch.
  //
  // Resolved before the tap block: wasScreenLongPress suppresses the rest of the contact, so the
  // finger lift cannot also cycle the dictionary out from under the dialog. That suppression
  // applies wherever the hold landed, so a long hold on the body no longer turns the page on its
  // lift -- the same trade the reading page already makes for its own hold gesture
  // (EpubReaderActivity.cpp:941-947).
  int hx = 0;
  int hy = 0;
  // A hold on the Delete chip deletes without asking.
  if (footerPress_.pressed() == FOOTER_DEL && mappedInput.peekScreenLongPress(hx, hy) &&
      footerHit(this, hx, hy) == FOOTER_DEL) {
    mappedInput.takeScreenLongPress();
    footerPress_.reset();
    promptDeleteCard(/*confirm=*/false);
    return;
  }
  if (mappedInput.wasScreenLongPress(hx, hy)) {
    // The footer label first: a hold there opens the dictionary picker, and letting the body
    // branch see it would look the dictionary's own NAME up instead.
    if (dictLabelW_ > 0 && hx >= dictLabelX_ && hx < dictLabelX_ + dictLabelW_ && hy >= dictLabelY_ &&
        hy < dictLabelY_ + dictLabelH_) {
      openDictPicker();
      return;
    }
    // The tabs stand where the name was, so a hold there opens the picker too.
    if (tabsDrawn_ && tabCount_ > 0 && hy >= tabY_ && hy < tabY_ + tabH_ && hx >= tabX_[0] &&
        hx < tabX_[tabCount_ - 1] + tabW_[tabCount_ - 1]) {
      openDictPicker();
      return;
    }
    if (showLookupButton) openWordMenu(hx, hy);
    return;
  }

  // The footer controls: pressed while a finger rests on one, acted on when it lifts there.
  // They are tested before the page-turn thirds below, which would otherwise swallow them: they
  // sit bottom-left, inside the "previous page" third. These are the ONLY way the card actions
  // are reachable on a board with no Confirm button to hold and no Right button to press
  // (BoardConfig.h, XTEINK_X4_PRO).
  const ButtonPress::Result press = footerPress_.poll(mappedInput, &DictionaryDefinitionActivity::footerHit, this);
  if (press.event == ButtonPress::Event::Pressed || press.event == ButtonPress::Event::Released) {
    if (press.previous >= 0) invertFooterControl(press.previous);
    invertFooterControl(press.index);
    if (press.event == ButtonPress::Event::Pressed) return;
  }
  if (press.event == ButtonPress::Event::Tapped) {
    if (press.previous >= 0) invertFooterControl(press.previous);
    if (!press.shownPressed) invertFooterControl(press.index);
    // Each action repaints (or opens a screen that does), which puts the control back.
    if (press.index == FOOTER_DEL) {
      promptDeleteCard();
      return;
    }
    if (press.index == FOOTER_SET) {
      setCardDictToActive();
      requestUpdate();
      return;
    }
    if (press.index == FOOTER_ADD) {
      addCurrentCard();
      requestUpdate();
      return;
    }
    if (press.index >= FOOTER_TAB) {
      const int i = press.index - FOOTER_TAB;
      // The active tab empties as the tapped one fills, as the repaint will show them.
      const int j = activeTab_;
      if (i != j && j >= 0 && j < tabCount_) {
        RenderLock lock;
        const Box was = tabBox(tabX_[j], tabY_, tabW_[j], tabH_);
        renderer.invertRect(was.x, was.y, was.w, was.h);
        renderer.displayWindowRegion(was.x, was.y, was.w, was.h);
      }
      // Same synthetic-Confirm swallow as the name tap below.
      if (selectTab(i)) {
        dictSwitchReleaseConsumed_ = true;
      } else {
        requestUpdate();
      }
      return;
    }
    // FOOTER_NAME
    if (!cycleDictionary()) {  // sole member of its group: consume the tap, do nothing
      requestUpdate();
      return;
    }
    // Boards with touch.synthConfirm turn a tap into a Confirm as well. Swallow that one the
    // same way the long-press gesture does, so the tap that cycles cannot also fall through
    // and open word-select. Harmless where no synthetic Confirm follows: the latch clears on
    // the first frame with none pending.
    dictSwitchReleaseConsumed_ = true;
    return;
  }

  // Touch page-turn (view mode): tap left third = previous page, the rest = next.
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    // A Back swipe the panel lost after its first frames: paging back would wrap page 1 to the last.
    if (mappedInput.wasBackEdgeBrush(tx)) {
      SdDebugLog::log("DDA", "edge brush tap at (%d,%d) ignored", tx, ty);
      return;
    }
    turnPage(tx >= renderer.getScreenWidth() / 3);
    return;
  }

  // Long-press Confirm: open the dictionary picker. Checked before the release
  // handler below so the switch wins over word-select on a held Confirm.
  if (handleDictSwitch()) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (showLookupButton) {
      extractWordsFromLayout();
      if (!navigator.isEmpty()) {
        isWordSelectMode = true;
        selectPurpose_ = SelectPurpose::Lookup;
        requestUpdate();
      }
    } else {
      DictUtils::cancelAndFinish(*this);
    }
    return;
  }

  // Long-press Back: hop to the next dictionary in the group — the one-gesture switch, since the
  // Confirm hold opens the picker and the footer label tap that also cycles exists only on a
  // touch board (X3 and X4 are DigitalButtons + NO_TOUCH).
  //
  // wasLongPressed, NOT the isPressed + getHeldTime pair handleLongPressExitAll uses: it latches
  // per hold AND marks the trailing release to be swallowed, which ActivityManager::loop drains
  // ahead of activity input. Without that the lift would fall through to the chain-back handler
  // below and pop a level out from under the switch. Same reasoning as
  // RecentBooksActivity.cpp:506-511.
  //
  // Falls back to Done when cycleDictionary() declines — one dictionary installed, the sole
  // member of its group, or a lookup already in flight — so the gesture is never dead and a
  // single-dictionary device keeps the exit it had.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Back, Dictionary::LONG_PRESS_MS)) {
    if (cycleDictionary()) return;
    if (showLookupButton) exitAllToBook();
    return;  // consumed either way: a declined hop must not act like a short Back
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      (!showLookupButton || mappedInput.getHeldTime() < Dictionary::LONG_PRESS_MS)) {
    if (!cachePath.empty() && !chain_.empty()) {
      pendingBack_ = chain_.pop();
      // Resolve the prior headword from the persisted history by distance-from-newest.
      // Streaming single-word fetch: the reader is still resident underneath us and
      // the heap is at its most fragmented here -- materializing the whole history
      // (the old LookupHistory::load call) could OOM-abort.
      const std::string priorWord =
          pendingBack_.root ? historyWord : LookupHistory::getWordNewestFirst(cachePath, pendingBack_.histIndex);
      if (!priorWord.empty()) {
        chainBackNavInProgress = true;
        // The page's opening word reopens in the dictionary it opened in; a kanji picked since
        // went to the Chinese one and goes back there.
        controller.setKanjiToChinese(kanjiToChinese() && priorWord != historyWord);
        controller.startLookup(priorWord, false);
        controller.setKanjiToChinese(kanjiToChinese());
        return;
      }
      // Unresolvable (should not happen under the depth cap) — fall through to exit.
    }
    DictUtils::cancelAndFinish(*this);
    return;
  }
}

bool DictionaryDefinitionActivity::turnPage(const bool forward) {
  if (totalPages <= 1) return false;  // nothing to wrap to; see the header for why this matters
  currentPage = forward ? ButtonNavigator::nextIndex(currentPage, totalPages)
                        : ButtonNavigator::previousIndex(currentPage, totalPages);
  loadPage(currentPage);
  requestUpdate();
  return true;
}

// ---------------------------------------------------------------------------
// Render
// ---------------------------------------------------------------------------

int DictionaryDefinitionActivity::footerHit(const void* ctx, const int x, const int y) {
  const auto* self = static_cast<const DictionaryDefinitionActivity*>(ctx);
  const auto in = [&](const int bx, const int by, const int bw, const int bh) {
    return bw > 0 && x >= bx && x < bx + bw && y >= by && y < by + bh;
  };
  if (self->controller.isActive()) return -1;
  // The Set chip is tested before the name: it is drawn to its right, padded to abut it.
  if (in(self->delChipX_, self->delChipY_, self->delChipW_, self->delChipH_)) return FOOTER_DEL;
  if (in(self->setChipX_, self->setChipY_, self->setChipW_, self->setChipH_)) return FOOTER_SET;
  if (in(self->addChipX_, self->addChipY_, self->addChipW_, self->addChipH_)) return FOOTER_ADD;
  if (self->tabsDrawn_) {
    for (int i = 0; i < self->tabCount_; i++) {
      if (in(self->tabX_[i], self->tabY_, self->tabW_[i], self->tabH_)) return FOOTER_TAB + i;
    }
  }
  if (in(self->dictLabelX_, self->dictLabelY_, self->dictLabelW_, self->dictLabelH_)) return FOOTER_NAME;
  return -1;
}

void DictionaryDefinitionActivity::invertFooterControl(const int index) const {
  if (index >= FOOTER_TAB) {
    const int i = index - FOOTER_TAB;
    if (i == activeTab_ || i < 0 || i >= tabCount_) return;
    const Box b = tabBox(tabX_[i], tabY_, tabW_[i], tabH_);
    RenderLock lock;
    renderer.invertRect(b.x, b.y, b.w, b.h);
    renderer.displayWindowRegion(b.x, b.y, b.w, b.h);
    return;
  }
  Box b{};
  switch (index) {
    case FOOTER_DEL:
      b = chipBox(delChipX_, delChipY_, delChipW_, delChipH_);
      break;
    case FOOTER_SET:
      b = chipBox(setChipX_, setChipY_, setChipW_, setChipH_);
      break;
    case FOOTER_ADD:
      b = chipBox(addChipX_, addChipY_, addChipW_, addChipH_);
      break;
    case FOOTER_NAME:
      b = chipBox(dictLabelX_, dictLabelY_, dictLabelW_, dictLabelH_);
      break;
    default:
      return;
  }
  flashBox(renderer, b);  // an inversion: a second call puts the chip back
}

void DictionaryDefinitionActivity::render(RenderLock&&) {
  footerPress_.reset();  // every control is drawn released
  // The picker draws over the current framebuffer without clearing it, so the next paint has to
  // be a whole one to erase the dialog -- same treatment the controller's overlay gets below.
  if (dictPicker_ && dictPicker_->processRender(renderer, mappedInput)) {
    nextRenderMode_ = RenderMode::FullPage;
    prevHighlightIdx_ = -1;
    return;
  }
  if (wordMenu_ && wordMenu_->processRender(renderer, mappedInput)) {
    nextRenderMode_ = RenderMode::FullPage;
    prevHighlightIdx_ = -1;
    return;
  }

  // Differential fast path: only when we're already in word-select mode AND
  // we set it up on the previous frame AND the controller has nothing pending.
  if (isWordSelectMode && nextRenderMode_ == RenderMode::Differential && !controller.isActive()) {
    const int currIdx = navigator.getCurrentFlatIndex();
    if (currIdx >= 0) {
      const int lineHeight = getLineHeight();
      auto dirty = navigator.renderHighlightDifferential(renderer, lineHeight, prevHighlightIdx_, currIdx);
      if (dirty.has_value()) {
        // Full panel push — matches DictionaryWordSelectActivity. Windowed refresh is not
        // wired up because the SDK's experimental path produces alternating black→white
        // failures on consecutive partial refreshes. Savings come from skipping page->render.
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
        prevHighlightIdx_ = currIdx;
        return;
      }
      // fall through to full repaint path
    }
  }

  // Full repaint path.
  const unsigned long t0 = millis();
  renderer.clearScreen();
  if (controller.render()) {
    // Controller drew an overlay; framebuffer state is unknown.
    nextRenderMode_ = RenderMode::FullPage;
    prevHighlightIdx_ = -1;
    return;
  }

  const auto metrics = UITheme::getInstance().getMetrics();
  const int indentStep = renderer.getTextAdvanceX(defFontId_, "   ", EpdFontFamily::REGULAR);

  // Header
  // Width spans between the two insets rather than the full screen, so the header band carries
  // the same margin as the body. In portrait both insets are equal, which keeps the band
  // symmetric about the screen-centred clock BaseTheme::drawTopBarClockDate draws into it.
  const char* headerText = headword.c_str();
  // "x3" beside the headword: how many times this word has been looked up, the same badge the
  // deck list row and the card face draw, so one number reads the same wherever the word appears.
  // Keyed on currentWord_, so it follows the definition on screen: a chained word that already
  // has a card shows its own tally, and one that has none shows nothing. That is why this does not
  // use cardActionable(), which is deliberately pinned to the word the reader enrolled.
  // Composed here and used by both branches below; snprintf must never take headerBuf as both
  // destination and source.
  char badge[16] = "";
  char headerBuf[96];
  if (currentCount_ > 1 && currentHasCard_) {
    snprintf(badge, sizeof(badge), "  x%lu", static_cast<unsigned long>(currentCount_));
    snprintf(headerBuf, sizeof(headerBuf), "%s%s", headword.c_str(), badge);
    headerText = headerBuf;
  }
#if LOG_LEVEL >= 2
  // Diagnostic: annotate the searched word with what opening this definition cost. Pinned to the
  // open (see openStartMs_), so paging up/down does not overwrite it with a page turn's ~0.5 s.
  //
  // The figure the user waits through cannot be known here: everything below this line — the body
  // draw, the panel refresh, the AA pass — is still ahead, and the panel refresh alone is the
  // dominant term (device: display=3196ms of a 3439ms total). Redrawing the header after the fact
  // would cost a second full-panel refresh. So the FIRST render of a definition shows an estimate,
  // marked `~`: elapsed-so-far plus what the same tail cost on the previous definition's first
  // frame. That tail is panel time, i.e. a property of the display rather than of the entry, so it
  // carries across definitions well; one static unsigned long in dev builds pays for it. From the
  // second render onwards the exact measured openMs_ replaces the estimate.
  //
  // Seconds to HUNDREDTHS, rounded — "4.06s". Tenths were tried and are useless here: the panel
  // refresh dominates and barely varies, so every open quantised to the same "4.0s". Two decimals
  // keep the ~250 ms that does vary between words visible while still reading as a duration.
  //
  // Stack buffer, not std::string: this is a render path. No tr() — a bare "(4.06s)" carries
  // no language. Dev builds only; release is LOG_LEVEL=1 and drops the whole thing.
  static unsigned long sPostHeaderMs = 0;
  const unsigned long tHeader = millis();
  if (openMs_ > 0 || sPostHeaderMs > 0) {
    const bool measured = openMs_ > 0;
    const unsigned long ms = measured ? openMs_ : (tHeader - openStartMs_) + sPostHeaderMs;
    const unsigned long cs = (ms + 5) / 10;  // hundredths, rounded: 4056ms -> 406 -> "4.06"
    snprintf(headerBuf, sizeof(headerBuf), "%s%s (%s%lu.%02lus)", headword.c_str(), badge, measured ? "" : "~",
             cs / 100, cs % 100);
    headerText = headerBuf;
  }
#endif
  GUI.drawHeader(renderer,
                 Rect{contentX, contentTop, renderer.getScreenWidth() - contentX - rightPadding, metrics.headerHeight},
                 headerText);

  // Body: draw layout lines for the current page (BW pass). layoutLines holds
  // only the current page (Stage 2a streaming), so it is indexed from 0.
  const int lineHeight = getLineHeight();  // cached for loop + renderHighlight
  const int ipaDy = ipaBaselineOffset();   // cached for loop; shares the body font's baseline
  auto renderBody = [&]() {
    // Counts every segment drawn, in the order computeNoteSpans walked them: a span's segIndex
    // is meaningless against any other numbering, so the two loops are bounded the same way.
    int segIndex = 0;
    for (int i = 0; i < linesPerPage && i < static_cast<int>(layoutLines.size()); i++) {
      const PooledLine& line = layoutLines[i];
      const int y = bodyStartY + rowOffsetPx_ + line.y;
      int x = leftPadding + line.indentLevel * indentStep;

      if (line.isListItem) {
        renderer.drawText(defFontId_, x, y, kBullet);
        x += renderer.getTextAdvanceX(defFontId_, kBullet, EpdFontFamily::REGULAR);
      }

      for (const auto& seg : line.segments) {
        const int segFontId = seg.isIpa ? ipaFontId() : defFontId_;
        const int segY = seg.isIpa ? y + ipaDy : y;
        const char* segText = pagePool_.data() + seg.offset;
        renderer.drawText(segFontId, x, segY, segText, true, seg.style, BidiUtils::BidiBaseDir::AUTO, tracking_);
        if ((seg.style & EpdFontFamily::UNDERLINE) != 0) {
          const int segWidth = trackedInkWidth(segFontId, segText, seg.style);
          const int underlineY = segY + renderer.getFontAscenderSize(segFontId) + 2;
          renderer.drawLine(x, underlineY, x + segWidth, underlineY, true);
        }
        // Saved notes, marked AFTER the glyphs they cover, in the style the book's own quotes
        // use. The band is drawn per segment because that is where x is known; a note spanning a
        // line break arrives here as one span per segment (DictNotes::findSpans).
        for (int m = 0; m < noteSpanCount_; m++) {
          const DictNotes::Span& sp = noteSpans_[m];
          if (sp.segIndex != segIndex) continue;
          const int preW = sp.byteStart == 0
                               ? 0
                               : renderer.getTextAdvanceX(segFontId, std::string(segText, sp.byteStart).c_str(),
                                                          seg.style, tracking_) +
                                     (segText[sp.byteStart - 1] == ' ' || segText[sp.byteStart] == ' ' ? 0 : tracking_);
          const int spanW = renderer.getTextAdvanceX(segFontId, std::string(segText + sp.byteStart, sp.byteLen).c_str(),
                                                     seg.style, tracking_);
          if (spanW <= 0) continue;
          if (SETTINGS.quoteHighlightStyle == CrossPointSettings::QUOTE_STYLE_UNDERLINE) {
            renderer.fillRect(x + preW, y + lineHeight - kNoteUnderlineThickness, spanW, kNoteUnderlineThickness, true);
          } else {
            // washRectDither, not fillRectDither: the text is already drawn here, and the plain
            // dither fill writes both inks and would wipe the glyphs out from under the band
            // (PageMarks.cpp:140-141).
            renderer.washRectDither(x + preW - kNoteBandPadX, y, spanW + 2 * kNoteBandPadX, lineHeight,
                                    Color::LightGray);
          }
        }
        segIndex++;
        x += renderer.getTextAdvanceX(segFontId, segText, seg.style, tracking_);
      }
    }

    // Truncation notice. Without it a definition that ran out of heap mid-layout is
    // indistinguishable from a genuinely short entry — the reader has no way to tell that text
    // is missing, or that backing out and reopening on a calmer heap would show more. Drawn
    // outside layoutLines, so it is not word-selectable and the highlight navigator's indices
    // are unaffected.
    //
    // REGULAR deliberately, not italic: on an SD-card font only the styles prewarmDefinitionFont
    // could afford are resident, and by the time this notice is drawn the heap is by definition
    // too small to load a cold style's glyphs on demand — an italic notice would render as a row
    // of missing-glyph marks, which is worse than no notice at all.
    if (collectOom_) {
      const int noticeY = layoutLines.empty() ? 0 : layoutLines.back().y + lineHeight;
      const int roomPx = (linesPerPage - (currentPage == 0 ? headBandLines_ : 0)) * lineHeight;
      if (noticeY + lineHeight <= roomPx) {
        renderer.drawText(defFontId_, leftPadding, bodyStartY + rowOffsetPx_ + noticeY, tr(STR_ERROR_LOW_MEMORY), true,
                          EpdFontFamily::REGULAR);
      }
    }
  };
  renderBody();
  // BW pass only, outside renderBody: the anti-aliasing pass re-runs renderBody into the gray
  // planes, and the scaled glyphs are ink-only.
  drawHeadBand();
  const unsigned long tBody = millis();

  // Word-select mode: overlay highlighted word(s) and prime snapshot for next frame.
  // The -1 prevWordIdx literal is load-bearing: renderHighlightDifferential uses
  // prevWordIdx < 0 as the signal "framebuffer was just redrawn from scratch,
  // discard any stale snapshot rather than restoring it on top of fresh pixels."
  // This is the only path that disturbs the framebuffer outside the differential
  // cycle, so it's also the only call site that must pass -1.
  if (isWordSelectMode) {
    const int currIdx = navigator.getCurrentFlatIndex();
    bool snapshotPrimed = false;
    if (currIdx >= 0) {
      auto setup = navigator.renderHighlightDifferential(renderer, lineHeight, /*prevWordIdx=*/-1, currIdx);
      snapshotPrimed = setup.has_value();
    }
    if (!snapshotPrimed) {
      navigator.renderHighlight(renderer, lineHeight);
    }

    // Empty button hints in word-select mode (same convention as EPUB word-select) -- except
    // while a note range is open, which is a mode the user cannot otherwise tell they are in:
    // the highlight looks the same as the lookup cursor, and the next press decides between
    // keeping the text and throwing it away.
    const auto labels =
        selectPurpose_ == SelectPurpose::Note
            ? mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_ADD_HIGHLIGHT), tr(STR_DIR_UP), tr(STR_DIR_DOWN))
            : mappedInput.mapLabels("", "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);

    LOG_DBG("DDA", "render(select): body=%lums total=%lums", tBody - t0, millis() - t0);
    if (auto* fcm = renderer.getFontCacheManager()) fcm->logStats("dict-render");

    prevHighlightIdx_ = currIdx;
    nextRenderMode_ = snapshotPrimed ? RenderMode::Differential : RenderMode::FullPage;
    return;
  }

  // View mode: differential state is irrelevant — reset so that the next entry
  // into word-select starts cleanly with a full repaint.
  nextRenderMode_ = RenderMode::FullPage;
  prevHighlightIdx_ = -1;

  // Pagination indicator and button hints
  const int footerY = renderer.getScreenHeight() - footerReserve() - metrics.verticalSpacing;
  if (totalPages > 1) {
    char pageInfo[16];
    snprintf(pageInfo, sizeof(pageInfo), "%d/%d", currentPage + 1, totalPages);
    int textWidth = renderer.getTextWidth(SMALL_FONT_ID, pageInfo);
    renderer.drawText(SMALL_FONT_ID, renderer.getScreenWidth() - rightPadding - textWidth, footerY, pageInfo);
  }

  // Active dictionary, bottom-left, mirroring the pagination indicator opposite it. Shown
  // only when there is something to switch between: it is both the feedback for the switch and
  // the touch control for it -- a tap cycles within the group, a hold opens the picker.
  const std::string activePath = Dictionary::activeDictPath(cachePath.empty() ? nullptr : cachePath.c_str());
  // Hash the path already resolved above rather than calling activeDictHash(), which would
  // resolve and allocate a second copy of it on every paint.
  const bool offerSet = setOfferStands(DictUtils::dictHashOfPath(activePath));
  const int labelH = renderer.getTextHeight(SMALL_FONT_ID);
  // A chip's label sits with its capitals centred in the box. The box spans the font's ascender,
  // which rises well above the capitals, so a label drawn at footerY reads low.
  int capH = labelH;
  if (const auto font = renderer.getFontMap().find(SMALL_FONT_ID); font != renderer.getFontMap().end()) {
    EpdGlyph hScratch;
    if (const EpdGlyph* h = font->second.getGlyph('H', hScratch)) capH = std::clamp<int>(h->top, 1, labelH);
  }
  const int chipTextY = footerY - (labelH - capH) / 2;
  int cursorX = leftPadding;
  dictLabelW_ = 0;
  setChipW_ = 0;
  addChipW_ = 0;
  delChipW_ = 0;

  // Both chips are drawn only where their button does not exist, so their slot in the hint
  // strip cannot name the action.
  const bool drawSetChip = offerSet && !mappedInput.isAvailable(MappedInputManager::Button::Right);
  // Same rule, same button, and mutually exclusive with the Set chip -- so the footer never grows a
  // fourth control and the name budget below is unchanged.
  const bool drawAddChip = addOfferStands() && !mappedInput.isAvailable(MappedInputManager::Button::Right);
  const bool drawDelChip = deleteOfferStands() && !mappedInput.isAvailable(MappedInputManager::Button::Left);

  // The footer shares its line with the pagination indicator opposite. Reserve the chips'
  // width first and let the dictionary NAME give way: the chips are controls, the name is
  // feedback, and a name long enough to crowd them out would otherwise make Delete
  // unreachable on a board where the chip is the only way to reach it.
  const char* setLabel = tr(STR_SET_CARD_DICT);
  const char* addLabel = addOfferLabel();
  const char* delLabel = tr(STR_DELETE);
  const int setChipSpan = drawSetChip ? renderer.getTextWidth(SMALL_FONT_ID, setLabel) + 2 * kTouchPad : 0;
  const int addChipSpan = drawAddChip ? renderer.getTextWidth(SMALL_FONT_ID, addLabel) + 2 * kTouchPad : 0;
  const int delChipSpan = drawDelChip ? renderer.getTextWidth(SMALL_FONT_ID, delLabel) + 2 * kTouchPad : 0;
  int footerRight = renderer.getScreenWidth() - rightPadding;
  if (totalPages > 1) {
    char pageInfo[16];
    snprintf(pageInfo, sizeof(pageInfo), "%d/%d", currentPage + 1, totalPages);
    footerRight -= renderer.getTextWidth(SMALL_FONT_ID, pageInfo) + kTouchPad;
  }
  const int nameBudget = footerRight - setChipSpan - addChipSpan - delChipSpan - leftPadding;

  // Tabs in place of the name, when they fit the same budget.
  tabsDrawn_ = false;
  activeTab_ = -1;
  if (tabCount_ >= 2) {
    static constexpr StrId kTabNames[] = {StrId::STR_DICT_TAB_WORDS, StrId::STR_DICT_TAB_GRAMMAR,
                                          StrId::STR_DICT_TAB_NAMES};
    const auto labelOf = [](const uint8_t slot) {
      return I18N.get(slot == DictTabs::kNames     ? kTabNames[2]
                      : slot == DictTabs::kGrammar ? kTabNames[1]
                                                   : kTabNames[0]);
    };
    int need = 0;
    for (int i = 0; i < tabCount_; i++)
      need += renderer.getTextWidth(SMALL_FONT_ID, labelOf(tabs_[i].slot)) + 2 * kChipPadX + kTouchPad;
    if (need <= nameBudget) {
      const int activeIdx = dictionaryRegistry.indexOf(activePath);
      tabY_ = footerY - kTouchPad;
      tabH_ = labelH + 2 * kTouchPad;
      for (int i = 0; i < tabCount_; i++) {
        const char* label = labelOf(tabs_[i].slot);
        const int w = renderer.getTextWidth(SMALL_FONT_ID, label);
        const bool active = tabs_[i].registryIdx == activeIdx;
        if (active) activeTab_ = i;
        const int boxX = cursorX - kChipPadX;
        const int boxW = w + 2 * kChipPadX;
        drawChip(renderer, cursorX, footerY, w, labelH, active);
        renderer.drawText(SMALL_FONT_ID, cursorX, chipTextY, label, !active);
        tabX_[i] = boxX - kTouchPad / 2;
        tabW_[i] = boxW + kTouchPad;
        cursorX += w + 2 * kChipPadX + kTouchPad;
      }
      tabsDrawn_ = true;
    }
  }
  if (!tabsDrawn_ && dictionaryRegistry.count() > 1) {
    std::string dictName = DictUtils::dictDisplayName(activePath);
    // A touch control only on touch boards; a button board shows the name as plain feedback.
    const bool nameChip = mappedInput.hasTouch();
    const int caretSpan = nameChip ? kCaretSpan : 0;
    // Trim to the budget a character at a time; these names are short and this runs once a
    // paint, so the linear walk costs nothing worth a binary search.
    if (nameBudget > 0) {
      while (!dictName.empty() &&
             renderer.getTextWidth(SMALL_FONT_ID, dictName.c_str()) + caretSpan + 2 * kTouchPad > nameBudget) {
        dictName.pop_back();
      }
    } else {
      dictName.clear();
    }
    renderer.drawText(SMALL_FONT_ID, cursorX, nameChip ? chipTextY : footerY, dictName.c_str());
    // Remember where it landed so a tap can cycle and a hold can open the picker. Padded
    // generously: nothing else is drawn along that edge.
    const int labelW = renderer.getTextWidth(SMALL_FONT_ID, dictName.c_str()) + caretSpan;
    // A chip with a caret, like the controls beside it: a tap cycles, a hold opens the list.
    if (nameChip) {
      drawChip(renderer, cursorX, footerY, labelW, labelH, false);
      drawCaret(renderer, cursorX + labelW - kCaretW, footerY + labelH / 2);
    }
    dictLabelX_ = cursorX - kTouchPad;
    dictLabelY_ = footerY - kTouchPad;
    dictLabelW_ = labelW + 2 * kTouchPad;
    dictLabelH_ = labelH + 2 * kTouchPad;
    cursorX += labelW + 2 * kTouchPad;
  }

  // The Set chip, drawn only on a board with no Right button to press: there it is the sole
  // way to reach the action. Where Right exists (X3, X4) the button-hint slot below already
  // names it, and a second on-screen label for the same action is just clutter.
  //
  // Outside the count() > 1 block deliberately: with a single dictionary installed there is
  // nothing to cycle to, but a legacy card recording no dictionary still needs a way to be
  // stamped with the one in use.
  if (drawSetChip) {
    const int chipW = renderer.getTextWidth(SMALL_FONT_ID, setLabel);
    renderer.drawText(SMALL_FONT_ID, cursorX, chipTextY, setLabel);
    drawChip(renderer, cursorX, footerY, chipW, labelH, false);
    setChipX_ = cursorX - kTouchPad;
    setChipY_ = footerY - kTouchPad;
    setChipW_ = chipW + 2 * kTouchPad;
    setChipH_ = labelH + 2 * kTouchPad;
    cursorX += chipW + 2 * kTouchPad;
  }

  // Add takes the Set chip's slot -- the two are mutually exclusive, so this is the same position
  // on screen, reading as "this word is not saved" where Set reads "this card's dictionary".
  if (drawAddChip) {
    const int chipW = renderer.getTextWidth(SMALL_FONT_ID, addLabel);
    renderer.drawText(SMALL_FONT_ID, cursorX, chipTextY, addLabel);
    drawChip(renderer, cursorX, footerY, chipW, labelH, false);
    addChipX_ = cursorX - kTouchPad;
    addChipY_ = footerY - kTouchPad;
    addChipW_ = chipW + 2 * kTouchPad;
    addChipH_ = labelH + 2 * kTouchPad;
    cursorX += chipW + 2 * kTouchPad;
  }

  // Delete last, so the destructive control sits furthest from the dictionary name a tap
  // aims at most often.
  if (drawDelChip) {
    const int chipW = renderer.getTextWidth(SMALL_FONT_ID, delLabel);
    renderer.drawText(SMALL_FONT_ID, cursorX, chipTextY, delLabel);
    drawChip(renderer, cursorX, footerY, chipW, labelH, false);
    delChipX_ = cursorX - kTouchPad;
    delChipY_ = footerY - kTouchPad;
    delChipW_ = chipW + 2 * kTouchPad;
    delChipH_ = labelH + 2 * kTouchPad;
  }

  // Confirm label only — Back and the Up/Down page labels are left empty so this
  // matches the word-select screen that precedes it, which draws hints the same way
  // (DictionaryWordSelectActivity.cpp:587). The buttons themselves are unaffected:
  // Back still exits/chains back and Up/Down still page. Paging stays discoverable
  // via the "n/m" indicator drawn opposite the dictionary name above.
  // While the Set offer stands, Right performs it instead of paging, so name it in the "next"
  // slot — that slot is free in view mode precisely because paging is left unlabelled. The
  // "previous" slot carries Delete on the same terms: labelled means Left deletes, blank means
  // Left pages, so the two states are told apart without the user having to try one.
  const char* btn2 = showLookupButton ? tr(STR_LOOKUP_SHORT) : "";
  // The "next" slot names whichever of the two card actions Right is currently bound to, so the
  // button and its label can never disagree about what a press will do.
  const char* btn4 = offerSet ? tr(STR_SET_CARD_DICT) : (addOfferStands() ? addOfferLabel() : "");
  const auto labels = mappedInput.mapLabels("", btn2, deleteOfferStands() ? tr(STR_DELETE) : "", btn4);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  const unsigned long tDisplay = millis();

  // Anti-aliasing pass: overlay grayscale body text on top of the BW display
  if (SETTINGS.getReaderTextAntiAliasing() == CrossPointSettings::TEXT_AA_ANTIALIASED) {
    ReaderUtils::renderAntiAliased(renderer, renderBody);
  }

  LOG_DBG("DDA", "render: body=%lums display=%lums aa=%lums total=%lums", tBody - t0, tDisplay - tBody,
          millis() - tDisplay, millis() - t0);
  if (auto* fcm = renderer.getFontCacheManager()) fcm->logStats("dict-render");
  // First completed render since the definition opened: everything the user waited through,
  // panel refresh and AA pass included. Page turns leave it alone — that is the point.
  if (openMs_ == 0) {
    openMs_ = millis() - openStartMs_;
#if LOG_LEVEL >= 2
    // Sample the post-header tail from a FIRST frame only, so the estimate drawn on the next
    // definition's first frame predicts like for like (a page turn's tail carries no glyph misses).
    sPostHeaderMs = millis() - tHeader;
#endif
  }
  logDictPhase(renderer, defFontId_, "render", millis() - t0, tDisplay - tBody, millis() - tDisplay);
}
