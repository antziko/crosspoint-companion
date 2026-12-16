// Book-language, furigana and (later) vertical-text glue for EpubReaderActivity, ported from
// matcha-reader. Function names match matcha's EpubReaderActivity so its fixes can be carried
// across by name; see docs/matcha-sync.md.
#include <DictIndex.h>
#include <Epub/Kinsoku.h>
#include <Epub/OtherLanguage.h>
#include <Epub/Page.h>
#include <Epub/blocks/ImageBlock.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Print.h>
#include <ResidentFiles.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "EpubReaderActivity.h"
#include "ReaderFontSizes.h"
#include "ReaderSettingsIO.h"
#include "SdCardFontSystem.h"
#include "WordSelectionScan.h"
#include "activities/RenderLock.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"

namespace {
// Print sink for the language sniff: feeds the sample and stops the stream once it has enough.
class SniffSink : public Print {
 public:
  cjk::ScriptSniff sniff;
  size_t fed = 0;
  // A Latin chapter never reaches enough(): cap what one item costs instead of inflating it whole.
  static constexpr size_t kMaxBytesPerItem = 24 * 1024;
  size_t write(const uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* buffer, const size_t size) override {
    if (sniff.enough() || fed >= kMaxBytesPerItem) return 0;  // a short write ends the stream (allowEarlyStop)
    sniff.feed(buffer, size);
    fed += size;
    return size;
  }
};
}  // namespace

void EpubReaderActivity::loadLanguageChoice() {
  if (!epub) return;
  cjkPrefs.load(epub->getCachePath());
  // Saved translations read page by page in horizontal layout (vertical has no page breaks or
  // other-language size); vertical stays a choice.
  if (cjkPrefs.verticalOverride < 0 && FsHelpers::isTranslationSidecar(epub->getPath())) cjkPrefs.verticalOverride = 0;
}

void EpubReaderActivity::refreshBookScript() {
  effectiveLanguage_ = epub ? cjkPrefs.effectiveLanguage(epub->getLanguage()) : std::string();
  bookScript_ = cjk::scriptForLanguage(effectiveLanguage_);
  // Traditional Chinese centres its vertical punctuation; Japanese and Simplified sit it in the
  // corner. Process-wide, so settled here before any vertical layout runs.
  Kinsoku::setCentredPunctuation(bookScript_ == CjkScript::TraditionalChinese);
  // The converted /dictionaries/<folder> word-select segments with (also process-wide).
  // installedFolderFor: Cantonese falls back to the Mandarin dictionary when only that is installed.
  DictIndex::setLanguageFolder(DictIndex::installedFolderFor(cjk::dictFolderFor(effectiveLanguage_, bookScript_)));
  // StarDict dictionaries follow the same language: a Chinese book offers the Chinese group.
  const DictLang dictLang = bookScript_ == CjkScript::Japanese ? DictLang::Japanese
                            : bookScript_ == CjkScript::None   ? DictLang::Other
                                                               : DictLang::Chinese;
  applyBookDictLang(static_cast<uint8_t>(dictLang));
  // A bilingual book's dictionary for its other language (Latin-script words).
  Dictionary::setBookOtherDict(dictLang != DictLang::Other && epub
                                   ? Dictionary::readBookOtherDictPath(epub->getCachePath().c_str()).c_str()
                                   : "");
  SdDebugLog::log("DICT", "book lang=%u default=%s book=%s other=%s", static_cast<unsigned>(dictLang),
                  Dictionary::bookLangDefault(),
                  epub ? Dictionary::readDictPath(epub->getCachePath().c_str()).c_str() : "",
                  Dictionary::bookOtherDict());
}

void EpubReaderActivity::applyBookLanguageFont() {
  if (!epub) return;
  const uint8_t slot = bookScript_ == CjkScript::Japanese ? CrossPointSettings::BOOK_FONT_LANG_JA
                       : bookScript_ == CjkScript::None   ? CrossPointSettings::BOOK_FONT_LANG_OTHER
                                                          : CrossPointSettings::BOOK_FONT_LANG_ZH;
  const char* key = SETTINGS.bookLangFont[slot];
  if (key[0] == '\0') return;
  CrossPointSettings::ReaderOverride ov = SETTINGS.getReaderOverride();
  char sdName[sizeof(ov.sdFontFamilyName)] = "";
  if (strncmp(key, "@s", 2) == 0) {
    if (!sdFontSystem.registry().findFamily(key + 2)) {
      LOG_INF("ERS", "Book font %s not installed, keeping the default", key);
      return;
    }
    strncpy(sdName, key + 2, sizeof(sdName) - 1);
  } else if (strcmp(key, "@b1") != 0) {
    return;
  }
  if (strcmp(sdName, ov.sdFontFamilyName) == 0) return;  // already the seeded font (Noto Sans is the one built-in)
  ov.fontFamily = CrossPointSettings::NOTOSANS;
  memcpy(ov.sdFontFamilyName, sdName, sizeof(sdName));
  ov.fontPointSize = snapToNearestPointSize(readerFontPointSizes(&sdFontSystem.registry(), sdName), ov.fontPointSize);
  if (!ReaderSettingsIO::write(epub->getCachePath(), ov)) LOG_ERR("ERS", "Failed to save the book's language font");
  SETTINGS.setReaderOverride(ov);
  sdFontSystem.ensureLoaded(renderer);
  LOG_INF("ERS", "Book font for language slot %u: %s", slot, key);
}

void EpubReaderActivity::sniffLanguageIfNeeded() {
  if (!epub || cjkPrefs.languageOverride != cjk::LANG_AUTO || cjkPrefs.detectedLanguage != 0) return;
  // The tag is enough -- unless it is Chinese without a script, where it is only a default, or
  // Hong Kong Chinese, which may be Cantonese.
  const std::string& tag = epub->getLanguage();
  if (cjk::scriptForLanguage(tag) != CjkScript::None && !cjk::isUnscriptedChinese(tag) &&
      !cjk::isHongKongChinese(tag)) {
    return;
  }
  const int spineCount = epub->getSpineItemsCount();
  if (currentSpineIndex < 0 || currentSpineIndex >= spineCount) return;
  // Up to three items are read, each judged on its own: an English copyright page ahead of the
  // first chapter must not outvote the chapter, and a cover page with no text decides nothing.
  // Nothing is written down when no item could be judged, so the next open looks again.
  auto sink = makeUniqueNoThrow<SniffSink>();
  if (!sink) return;
  constexpr uint32_t kTextEnoughToJudge = 300;  // letters and CJK characters
  CjkScript found = CjkScript::None;
  int itemsWithText = 0;
  int latinItems = 0;
  for (int spine = currentSpineIndex; spine < spineCount && spine < currentSpineIndex + 3; spine++) {
    sink->sniff = cjk::ScriptSniff{};
    sink->fed = 0;
    epub->readItemContentsToStream(epub->getSpineItem(spine).href, *sink, 1024, /*allowEarlyStop=*/true);
    const cjk::ScriptSniff& sn = sink->sniff;
    found = sn.verdict();
    if (found != CjkScript::None) break;
    if (sn.han + sn.kana + sn.latin >= kTextEnoughToJudge) {
      itemsWithText++;
      latinItems++;
    }
  }
  const bool judged = found != CjkScript::None || (latinItems > 0 && latinItems == itemsWithText);
  switch (found) {
    case CjkScript::Japanese:
      cjkPrefs.detectedLanguage = cjk::LANG_JA;
      break;
    // Cantonese particles decide it before the script does: a short sample may hold none of the
    // traditional-only characters the script count looks for.
    case CjkScript::SimplifiedChinese:
      cjkPrefs.detectedLanguage = sink->sniff.isCantonese() ? cjk::LANG_YUE : cjk::LANG_ZH_HANS;
      break;
    case CjkScript::TraditionalChinese:
      cjkPrefs.detectedLanguage = sink->sniff.isCantonese() ? cjk::LANG_YUE : cjk::LANG_ZH_HANT;
      break;
    default:
      cjkPrefs.detectedLanguage = CjkBookPrefs::SNIFFED_NONE;
      break;
  }
  LOG_INF("ERS", "Language sniff: tag '%s' -> %u%s", tag.c_str(), cjkPrefs.detectedLanguage,
          judged ? "" : " (not saved)");
  if (judged) cjkPrefs.save(epub->getCachePath());
}

ReaderRenderSpec EpubReaderActivity::readerSpec(const uint16_t viewportWidth, const uint16_t viewportHeight) const {
  ReaderRenderSpec spec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight);
  spec.furiganaEnabled = useFurigana();
  spec.rubyScale = ruby::scaleForSize(cjkPrefs.effectiveFuriganaSize());
  // Ruby measures and draws read the renderer's scale; every layout and page starts from a spec.
  renderer.setRubyScale(spec.rubyScale);
  ruby::activeScale = spec.rubyScale;
  spec.otherLangPercent = cjkPrefs.effectiveOtherLangPercent();
  spec.otherLangLineCompression = cjkPrefs.otherLangLineCompression();
  spec.otherLangLineSpacing = cjkPrefs.effectiveOtherLangLineSpacing();
  spec.otherLangCharSpacing = cjkPrefs.otherLangCharSpacingPx();
  spec.otherLangParaSpacing = cjkPrefs.otherLangParaLevel();
  // Judged against the language the book is read as (Book Language override included).
  spec.bookLanguage = OtherLanguage::code(effectiveLanguage_.c_str());
  return spec;
}

void EpubReaderActivity::applyCjkPrefsChange(const bool languageChanged) {
  if (!epub) return;
  cjkPrefs.save(epub->getCachePath());
  {
    RenderLock lock(*this);
    rememberPositionForReflow();
    resetSections();
    // The other-language size may have changed: free the old sizes so the relayout loads its own.
    sdFontSystem.releaseBookSizes(renderer);
    showRelayoutPopup();
    // Vertical caches bake in the language's punctuation and are keyed by font and viewport
    // only, so a re-tagged book must lay out afresh.
    if (languageChanged) Storage.removeDir((epub->getCachePath() + "/vsections").c_str());
    refreshBookScript();
    // A book re-tagged as Latin loses the Vertical Text and Furigana rows.
    panelIndex = std::min(panelIndex, textPanelRowCount() - 1);
  }
  // The stored page is the old layout; renderBook() redraws the page with the panel on top.
  discardOverlayPage();
  holdOverlayInputUntilRedrawn();
  requestUpdate();
}

std::unique_ptr<WordSelectionScan> EpubReaderActivity::newWordScan() const {
  if (!epub || !isCjkBook() || !DictIndex::isAvailable()) return nullptr;
  // The scan's glyph list (~8 KB on a dense page) plus the dictionary caches (~30 KB, in small
  // blocks) live only while word-select is up. Below this the page keeps per-character selection.
  constexpr size_t kMinFree = 40 * 1024;
  constexpr size_t kMinBlock = 12 * 1024;
  size_t freeHeap = ESP.getFreeHeap();
  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (freeHeap < kMinFree || largest < kMinBlock) {
    // The page's glyph and image caches reload on demand, and word-select redraws the page
    // anyway: give them up before falling back to per-character selection.
    if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
    ImageBlock::releaseRenderCache();
    const size_t freeBefore = freeHeap;
    const size_t largestBefore = largest;
    freeHeap = ESP.getFreeHeap();
    largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (freeHeap < kMinFree || largest < kMinBlock) {
      SdDebugLog::log("ERS", "word scan skipped: free=%u->%u largest=%u->%u", static_cast<unsigned>(freeBefore),
                      static_cast<unsigned>(freeHeap), static_cast<unsigned>(largestBefore),
                      static_cast<unsigned>(largest));
      return nullptr;
    }
  }
  auto scan = makeUniqueNoThrow<WordSelectionScan>();
  if (!scan) LOG_ERR("ERS", "OOM: WordSelectionScan");
  return scan;
}

std::string EpubReaderActivity::wordScanPageEnd(const Page& prev) {
  // The last text line's words, then the line before if it is short: enough for a word's start.
  constexpr int kWantChars = 8;
  const TextBlock* lines[2] = {nullptr, nullptr};
  for (const auto& el : prev.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    if (!line.getBlock()) continue;
    lines[0] = lines[1];
    lines[1] = line.getBlock().get();
  }
  std::string text;
  for (const TextBlock* block : lines) {
    if (!block) continue;
    for (uint16_t wi = 0; wi < block->wordCount(); wi++) text.append(block->wordText(wi), block->wordTextLen(wi));
  }
  // Keep the last kWantChars codepoints.
  size_t start = text.size();
  for (int n = 0; n < kWantChars && start > 0; n++) {
    do {
      start--;
    } while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80);
  }
  return text.substr(start);
}

std::string EpubReaderActivity::wordScanCachePath() const { return epub->getCachePath() + "/wlscan.bin"; }

void EpubReaderActivity::PrescanDeleter::operator()(WordSelectionScan* scan) const { delete scan; }

void EpubReaderActivity::dropLookupPrescan() {
  if (!prescan_) return;
  prescan_.reset();
  DictIndex::releaseCaches();
}

// Ported from matcha's stepSpxBuild: one ~20 ms slice per idle tick, on every board (the sidecar
// writes stream through small buffers; 20 KB of largest block is the floor).
bool EpubReaderActivity::backgroundDictWorkAllowed(const uint32_t minAlloc) const {
  constexpr unsigned long kRestMs = 1500;  // after the page is up: past a run of turns
  if (!epub) return false;
  // The next chapter's lookahead build goes first: dictionary work can take many idle ticks.
  if (lookahead_ || (section && !verticalSection && currentSpineIndex + 1 < epub->getSpineItemsCount() &&
                     currentSpineIndex + 1 != lookaheadDoneSpine_ &&
                     section->currentPage + LOOKAHEAD_START_PAGES >= static_cast<int>(section->pageCount))) {
    return false;
  }
  const bool building = (section && section->isBuilding()) || (verticalSection && verticalSection->isBuilding());
  return !prescan_ && !building && overlay == Overlay::None && lastRenderCompleteMs != 0 &&
         millis() - lastRenderCompleteMs >= kRestMs && !anyButtonPressed() && !RenderLock::peek() &&
         ESP.getMaxAllocHeap() >= minAlloc;
}

bool EpubReaderActivity::stepSpxBuild() {
  constexpr uint32_t kSpxSliceMs = 20;
  constexpr uint32_t kSpxMinAlloc = 20 * 1024;
  if (spxChecked_ && !spxBuilder_) return false;
  if (!isCjkBook() || !DictIndex::isAvailable() || !backgroundDictWorkAllowed(kSpxMinAlloc)) return false;
  if (!spxBuilder_) {
    spxChecked_ = true;
    auto builder = makeUniqueNoThrow<DictIndex::SpxBuilder>();
    if (!builder || !builder->startNext()) return false;
    SdDebugLog::log("SPX", "building a missing .spx sidecar");
    spxBuilder_ = std::move(builder);
  }
  const auto result = spxBuilder_->step(kSpxSliceMs);
  if (result == DictIndex::SpxBuilder::Step::Running) return true;
  SdDebugLog::log("SPX", "sidecar %s", result == DictIndex::SpxBuilder::Step::Done ? "done" : "failed");
  // Done or failed: go on with the next dictionary that needs one. A failure is not recorded, so
  // the next time the book opens tries again.
  if (!spxBuilder_->startNext()) spxBuilder_.reset();
  return true;
}

bool EpubReaderActivity::stepDictIndexBuild() {
  constexpr uint32_t kSliceMs = 20;
  constexpr uint32_t kMinAlloc = 16 * 1024;
  if (dictIndexChecked_ && !dictIndexBuilder_ && dictIndexQueue_.empty()) return false;
  if (!backgroundDictWorkAllowed(kMinAlloc)) return false;
  if (!dictIndexChecked_) {
    dictIndexChecked_ = true;
    // The book's dictionary, then the group a missed lookup sweeps (sweepGroup's order).
    const std::string active = Dictionary::activeDictPath(epub->getCachePath().c_str());
    if (active.empty()) return false;
    dictIndexQueue_.reserve(std::min<size_t>(dictionaryRegistry.count(), 8));
    dictIndexQueue_.push_back(active);
    const int startIdx = dictionaryRegistry.indexOf(active);
    if (SETTINGS.dictFallbackGroup && startIdx >= 0) {
      const auto& entries = dictionaryRegistry.getEntries();
      for (int idx = dictionaryRegistry.nextEntryIndexInGroup(startIdx); idx >= 0 && idx != startIdx;
           idx = dictionaryRegistry.nextEntryIndexInGroup(idx)) {
        dictIndexQueue_.push_back(entries[idx].basePath);
      }
    }
    return true;  // the checks above cost SD reads: start building next tick
  }
  if (!dictIndexBuilder_) {
    dictIndexBuilder_ = makeUniqueNoThrow<DictIndexBuilder>();
    if (!dictIndexBuilder_) {
      dictIndexQueue_.clear();
      return false;
    }
  }
  if (!dictIndexBuilder_->active()) {
    // The next index the queue's head lacks; a dictionary with none missing leaves the queue.
    if (dictIndexQueue_.empty() || !dictIndexBuilder_->beginNextMissing(dictIndexQueue_.front())) {
      if (!dictIndexQueue_.empty()) dictIndexQueue_.erase(dictIndexQueue_.begin());
      if (dictIndexQueue_.empty()) dictIndexBuilder_.reset();
      return true;
    }
    SdDebugLog::log("DIDX", "start %s", dictIndexBuilder_->outputPath());
  }
  const auto result = dictIndexBuilder_->step(kSliceMs);
  if (result == DictIndexBuilder::Step::Running) return true;
  SdDebugLog::log("DIDX", "%s %s", result == DictIndexBuilder::Step::Done ? "done" : "failed",
                  dictIndexBuilder_->outputPath());
  // A failure drops this dictionary for the session; the next book open tries again.
  if (result == DictIndexBuilder::Step::Failed) dictIndexQueue_.erase(dictIndexQueue_.begin());
  return true;
}

// Ported from matcha's stepLookupPrescan (horizontal pages only here). The scan is built exactly
// as word-select builds its own -- same page, next-page tail, glossary and katakana list -- or
// the cache it saves would not match the fingerprint word-select checks on open.
bool EpubReaderActivity::stepLookupPrescan() {
  const ResidentFiles::LoadLimit oneLoad(1);      // one index load per slice, not a long stall
  constexpr unsigned long kPrescanRestMs = 1500;  // after the page is up: past a run of turns
  constexpr uint32_t kPrescanSliceMs = 25;
  constexpr uint32_t kPrescanMinAlloc = 40 * 1024;
  const int page = section ? static_cast<int>(section->currentPage) : -1;
  if (prescan_ && (prescanSpine_ != currentSpineIndex || prescanPage_ != page)) dropLookupPrescan();
  // Only where it is cheap to hold: the scan and the dictionary caches need internal heap the
  // X3/X4 cannot spare in the background, and a lookup there still scans on open.
  // Without a current .spx a page's scan takes tens of seconds: check for it first.
  if (page < 0 || !epub || !spxChecked_ || spxBuilder_ || verticalSection ||
      HalMemory::getPsramHeap().totalBytes == 0 || !isCjkBook() || !DictIndex::isAvailable() || section->isBuilding() ||
      overlay != Overlay::None || lastRenderCompleteMs == 0 || millis() - lastRenderCompleteMs < kPrescanRestMs) {
    return false;
  }
  const std::string cachePath = wordScanCachePath();
  if (!prescan_) {
    if (prescanSpine_ == currentSpineIndex && prescanPage_ == page) return false;  // done (or tried) here
    if (ESP.getMaxAllocHeap() < kPrescanMinAlloc) return false;
    RenderLock lock{RenderLock::Mode::Try};
    if (!lock.ownsLock()) return false;
    auto scan = makeUniqueNoThrow<WordSelectionScan>();
    if (!scan) return false;
    const auto hpage = section->loadPage(page);
    if (!hpage) return false;
    scan->initFromPage(*hpage);
    if (page < static_cast<int>(section->pageCount) - 1) {
      if (const auto next = section->loadPage(page + 1)) {
        const std::string tail = wordScanLookupTail(*next);
        if (!tail.empty()) scan->appendLookupContext(tail, 0);
      }
    }
    prescanSpine_ = currentSpineIndex;
    prescanPage_ = page;
    scan->setBookGlossary(epub->getCachePath());
    scan->setBookKatakana(epub->getPath());
    if (scan->tryLoadCache(cachePath, static_cast<uint16_t>(currentSpineIndex), static_cast<uint16_t>(page))) {
      return false;
    }
    prescan_.reset(scan.release());
    prescanStartMs_ = millis();
    return true;
  }
  if (!prescan_->step(kPrescanSliceMs)) return true;
  // A truncated scan is refused by saveCache() itself; word-select then scans on open as before.
  prescan_->saveCache(cachePath, static_cast<uint16_t>(currentSpineIndex), static_cast<uint16_t>(page),
                      WordSelectionScan::kNoRestoredCursor);
  SdDebugLog::log("ERS", "prescan spine=%d page=%d done in %lu ms found=%u", currentSpineIndex, page,
                  millis() - prescanStartMs_, static_cast<unsigned>(prescan_->selectableGlyphs.size()));
  dropLookupPrescan();
  return true;
}

std::string EpubReaderActivity::wordScanLookupTail(const Page& next) {
  auto isAsciiWord = [](const unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  };
  std::string tail;
  int taken = 0;
  for (const auto& el : next.elements) {
    if (taken >= WordSelectionScan::kLookupContextChars) break;
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    if (!line.getBlock()) continue;
    const TextBlock& block = *line.getBlock();
    for (uint16_t wi = 0; wi < block.wordCount() && taken < WordSelectionScan::kLookupContextChars; wi++) {
      const char* w = block.wordText(wi);
      const size_t len = block.wordTextLen(wi);
      if (len == 0) continue;
      if (!tail.empty() && isAsciiWord(static_cast<unsigned char>(tail.back())) &&
          isAsciiWord(static_cast<unsigned char>(w[0]))) {
        tail += ' ';
        taken++;
      }
      // wordText is NUL-terminated, so the decoder stops at the word's end.
      const auto* p = reinterpret_cast<const unsigned char*>(w);
      while (taken < WordSelectionScan::kLookupContextChars) {
        const uint32_t cp = utf8NextCodepoint(&p);
        if (cp == 0) break;
        utf8AppendCodepoint(cp, tail);
        taken++;
      }
    }
  }
  return tail;
}
