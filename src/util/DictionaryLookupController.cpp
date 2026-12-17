#include "DictionaryLookupController.h"

#include <Deinflector.h>
#include <DictIndex.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <SdDebugLog.h>
#include <Utf8.h>
#include <WordLookup.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>

#include "../activities/Activity.h"
#include "../activities/reader/DictionarySuggestionsActivity.h"
#include "CrossPointSettings.h"
#include "DictLookupTask.h"
#include "MappedInputManager.h"
#include "Memory.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/CjkScript.h"
#include "util/DictGloss.h"
#include "util/DictTabs.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/OrientationScope.h"

DictionaryLookupController::DictionaryLookupController(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                       Activity& owner, std::string cachePath)
    : renderer(renderer), mappedInput(mappedInput), owner(owner), cachePath(std::move(cachePath)) {}

DictionaryLookupController::~DictionaryLookupController() = default;

// One SD line at every terminal exit of a lookup. Until now nothing in this controller was
// timed at all, so "the dictionary feels slower" was unanswerable from a device dump: every
// duration in the log came from DictionaryDefinitionActivity, and those are font and e-ink
// panel time (display alone is ~3.2s on open, ~438ms per page). Reading DICT: lookup beside
// DDA: render separates index cost from panel cost instead of leaving it to inference.
//
// To SD rather than serial-only because the sessions worth diagnosing are untethered. One
// line per lookup is the same order of traffic as the DDA: prewarm / wrap / render lines
// already written per definition open.
void DictionaryLookupController::logLookupOutcome(const char* outcome) const {
  SdDebugLog::log("DICT", "lookup '%s' %s %lums free=%u largest=%u", lookupWord.c_str(), outcome,
                  static_cast<unsigned long>(millis() - lookupStartMs_), static_cast<unsigned>(ESP.getFreeHeap()),
                  static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
}

void DictionaryLookupController::startLookup(const std::string& word, bool recordHistory) {
  lookupStartMs_ = millis();
  lookupWord = word;
  foundWord.clear();
  foundLocation = DictLocation{};
  // Per-lookup, not sticky: without this reset a later genuine miss would still be
  // reported with the previous lookup's "No dictionary set" / "Dictionary unreadable".
  notFoundMsg_ = StrId::STR_DICT_NOT_FOUND;
  lookupProgress = 0;
  lookupDone = false;
  lookupCancelled = false;
  lookupCancelRequested = false;
  recordHistory_ = recordHistory;
  historyWrite_ = {};
  // Per-word dictionary selection, BEFORE takeFallbackPromotion() below — the ordering is
  // load-bearing. The hook may call setSessionDictPath, which clears the promotion mark
  // (Dictionary.h:111), so running it first means an explicit per-word dictionary simply
  // outranks an automatic promotion and there is nothing left to suspend. Running it after
  // would leave setNotFound() re-promoting the fallback OVER the word's own dictionary.
  //
  // Safe against the setSessionDictPath threading rule: this is the UI task, and the lookup
  // task is not created until further down this function.
  if (preLookupFn_) preLookupFn_(preLookupCtx_, word);
  // A fallback promotion is scoped to the entry it answered: this lookup runs against the
  // dictionary the user actually configured (or explicitly switched to), not against
  // whatever a previous miss happened to land on. Held, not discarded — if this lookup
  // fails, the promoted entry stays on screen and setNotFound() puts its promotion back.
  suspendedPromotion_ = Dictionary::takeFallbackPromotion();
  fallbackDictPath_.clear();
  chooseBaseOverride(word);
  fallbackHops_ = 0;
  stemWord_.clear();
  altFormSearch_ = false;
  altFoundWord_.clear();
  altFormBase_.clear();
  state = LookupState::LookingUp;
  // CLEANUP: on Auto-only commit, delete only this line (gate below stays — it's the Auto check)
  const bool showPopup = shouldShowPopup();
  // Why the "Looking up" toast did or didn't appear: it is Auto-gated on the .cspt index
  // size (see shouldShowPopup), so a normally-indexed dictionary suppresses it on purpose.
  LOG_DBG("DICT", "startLookup: cspt entries=%u popup=%d free=%u", csptEntryCountCached, showPopup ? 1 : 0,
          static_cast<unsigned>(ESP.getFreeHeap()));
  // Task BEFORE the toast, deliberately. The toast's panel refresh is ~437ms of which almost all
  // is waiting on the panel's BUSY line, and the lookup is 500-800ms of SD reads on its own
  // FreeRTOS task — so drawing first made them serial for no reason. Started first, they overlap
  // and the toast becomes very nearly free. progressCallback() only stores an int and explicitly
  // does not requestUpdate(), so nothing the task does can race the draw below.
  //
  // (The SPI contention this might look like is not one: the framebuffer push is short and the
  // rest of the refresh is a BUSY wait with the bus idle, which is when the SD reads happen.)
  if (!startTask()) return;

  if (showPopup) {
    // Toast overlay: draw popup directly over whatever the user is currently viewing.
    // RenderLock serializes against the render task — without it, a prior requestUpdate()
    // (e.g. from navigation) may still be mid-refresh, and concurrent framebuffer / SPI
    // access from two tasks crashes the e-ink driver.
    RenderLock lock;
    OrientationScope turned(renderer, drawOrientation_);
    // No displayBuffer() after this: BaseTheme::drawPopup already ends with one
    // (BaseTheme.cpp:803) and no theme overrides it, so a second call here was a second
    // full-panel FAST refresh of pixels the panel had just been given.
    GUI.drawPopup(renderer, tr(STR_DICT_LOOKING_UP));
    lookupToastDrawn_ = true;
    // No forceCleanRefreshNextPaint() for this box: whatever replaces this frame — the
    // definition, the "not found" popup, the word-select repaint after a cancel — erases it with
    // an ordinary differential, the same as every other full-content change on those screens
    // (DictionaryDefinitionActivity.cpp:288-300). The scrub it used to ask for was the flash the
    // user saw on every dictionary switch, where the definition is already up and nothing else
    // in the transition needs a full waveform. Opening the definition from the reader is still
    // driven clean under night mode, by ActivityManager::armEntryScrub on the same paint.
  }
}

// A bilingual CJK book routes each word to its own language's dictionary. An English word goes to
// the book's other-language dictionary unless the user has switched to an English one on the
// definition page. A Chinese/Japanese word ignores a switch to an English dictionary: that choice
// was made for an English word and must not answer the book's own text. UI task, before the task.
void DictionaryLookupController::chooseBaseOverride(const std::string& word) {
  baseOverride_.clear();
  overrideIsOther_ = false;
  kanjiOverride_ = false;
  const uint8_t lang = Dictionary::bookLang();
  if (lang != static_cast<uint8_t>(DictLang::Chinese) && lang != static_cast<uint8_t>(DictLang::Japanese)) return;
  const char* session = Dictionary::sessionDictPath();
  // A dictionary switch looks the word up in exactly the dictionary just chosen.
  if (keepActiveDict_) {
    SdDebugLog::log("DICT", "route '%s' session=%s -> (active, switch)", word.c_str(), session);
    return;
  }
  const DictLang sessionLang = session[0] != '\0' ? DictionaryRegistry::langForBasePath(session) : DictLang::Other;
  const bool sessionOther = session[0] != '\0' && sessionLang == DictLang::Other;
  // The other CJK language's dictionary is in force (switched to after a kanji opened in Chinese):
  // it cannot answer this book's words, so they go to the book's own, as with sessionOther.
  const bool sessionOtherCjk = session[0] != '\0' && sessionLang != DictLang::Other && sessionLang != DictLang(lang);
  bool singleKanji = false;
  if (kanjiToChinese_ && lang == static_cast<uint8_t>(DictLang::Japanese)) {
    const auto* p = reinterpret_cast<const unsigned char*>(word.c_str());
    const uint32_t cp = *p ? utf8NextCodepoint(&p) : 0;
    singleKanji = *p == '\0' && cjk::isHan(cp);
  }
  if (Dictionary::isOtherLangWord(word.c_str())) {
    const char* other = Dictionary::otherDictFor(word.c_str());
    if (other && !sessionOther) {
      baseOverride_ = other;
      overrideIsOther_ = true;
    }
  } else if (singleKanji && !sessionOther) {
    // The Chinese dictionary the user switched to, if one is in force; else the Chinese default.
    std::string zh = sessionLang == DictLang::Chinese ? std::string(session)
                                                      : resolveLangDictPath(static_cast<uint8_t>(DictLang::Chinese));
    if (!zh.empty()) {
      baseOverride_ = std::move(zh);
      kanjiOverride_ = true;
    }
  } else if (sessionOther || sessionOtherCjk) {
    baseOverride_ = Dictionary::readDictPathFor(cachePath.c_str(), lang, Dictionary::bookLangDefault());
  }
  SdDebugLog::log("DICT", "route '%s' latin=%d other=%s session=%s%s -> %s", word.c_str(),
                  Dictionary::isOtherLangWord(word.c_str()) ? 1 : 0, Dictionary::bookOtherDict(), session,
                  Dictionary::sessionPathIsFallbackPromotion() ? "(promoted)" : "",
                  baseOverride_.empty() ? "(active)" : baseOverride_.c_str());
}

bool DictionaryLookupController::startTask() {
  bookLangSnap_ = Dictionary::bookLang();
  snprintf(bookDefaultSnap_, sizeof(bookDefaultSnap_), "%s", Dictionary::bookLangDefault());
  task = makeUniqueNoThrow<DictLookupTask>(*this);
  if (!task) {
    LOG_ERR("DICT", "OOM: DictLookupTask");
    showMemoryErrorAndReset();
    return false;
  }
  // 6 KB: matcha's DictIndex lookups (dictionary forms, tab probe) left ~0.5 KB of 4 KB.
  task->start("DictLookup", 6144, 1);
  return true;
}

void DictionaryLookupController::startLookupAsSuggestion(const std::string& word) {
  nextIsSuggestion = true;
  startLookup(word);
}

void DictionaryLookupController::restoreSuspendedPromotion() {
  if (suspendedPromotion_.empty()) return;
  Dictionary::promoteFallbackDictPath(suspendedPromotion_.c_str());
  suspendedPromotion_.clear();
}

void DictionaryLookupController::setNotFound() {
  // Nothing new reaches the screen, so the definition still on it is the promoted
  // dictionary's. Put that promotion back, or the header would name one dictionary while
  // the body shows another's entry — the disagreement the promotion exists to prevent.
  restoreSuspendedPromotion();
  state = LookupState::NotFound;
  // Only a genuine miss toasts; a fault waits for a press. notFoundMsg_ is set by the
  // caller before this runs, so it is the authority on which of the two this is.
  notFoundIsToast_ = (notFoundMsg_ == StrId::STR_DICT_NOT_FOUND);
  notFoundShownMs_ = millis();
  // A miss never opens the definition, so nothing else drives the "Looking up" box's
  // pixels again and its under-developed black is left to relax into the frame below.
  // Only when the box was actually drawn -- this cannot put the flash back on the
  // dictionary-switch path, which finds an entry and never lands here.
  if (lookupToastDrawn_ && SETTINGS.cleanOnScreenChange()) {
    renderer.promoteNextRefresh(HalDisplay::SCRUB_REFRESH, "dict-miss");
  }
  lookupToastDrawn_ = false;
  owner.requestUpdate();
}

void DictionaryLookupController::onExit() {
  if (task) {
    task->stop();
    // Task::wait() is an unbounded `while (handle) vTaskDelay(1)` (Task.h:31-33). Because it
    // YIELDS, the idle task keeps feeding the watchdog, so a lookup that never returns hangs the
    // UI silently and forever — no panic, no reboot, no crash report. That is the shape of the
    // stuck-needs-power-cycle report: opds_debug.txt ends at `MEM: enter DictionaryWordSelect`
    // and the next boot goes Boot -> Reader with no `enter Crash`.
    //
    // Not bounding the wait: on timeout the task is still live and would write lookupDone /
    // foundLocation into a destroyed controller. A use-after-free is worse than a hang. So log
    // the entry instead — if the hang recurs, this line is the last one written and names the
    // wait as the place it stopped, which is exactly what the capture was missing.
    if (task->isRunning()) {
      SdDebugLog::log("DICT", "onExit: joining lookup task for '%s'", lookupWord.c_str());
    }
    task->wait();
    task.reset();
  }
}

DictionaryLookupController::LookupEvent DictionaryLookupController::handleInput() {
  if (state == LookupState::LookingUp) {
    if (lookupDone) {
      state = LookupState::Idle;
      task.reset();

      const bool altFormSearch = altFormSearch_;
      altFormSearch_ = false;

      if (lookupCancelled) {
        nextIsSuggestion = false;
        restoreSuspendedPromotion();  // same reason as setNotFound(): the old entry stays on screen
        logLookupOutcome("cancelled");
        return LookupEvent::Cancelled;
      }

      if (altFormSearch) {
        if (!foundLocation.found) {
          handleLookupFailed();
          return LookupEvent::None;
        }
        foundWord = altFoundWord_;
        foundStatus = nextIsSuggestion ? FoundStatus::Suggestion : FoundStatus::AltForm;
        nextIsSuggestion = false;
        logLookupOutcome("altform");
        return LookupEvent::FoundDefinition;
      }

      if (foundLocation.found) {
        // stemWord_ is set only when the exact word missed and a stem variant answered — see
        // runLookup(). A suggestion the user picked from the list keeps its own status either
        // way: they chose that spelling, so reporting it as a stem would be wrong.
        const bool viaStem = !stemWord_.empty();
        foundWord = viaStem ? stemWord_ : lookupWord;
        foundStatus = nextIsSuggestion ? FoundStatus::Suggestion : (viaStem ? FoundStatus::Stem : FoundStatus::Direct);
        nextIsSuggestion = false;
        // A same-category fallback answered: promote that dictionary while its entry is on
        // screen. The definition itself streams from foundLocation.folderPath either way, but
        // the header name, the long-press cycle origin and the dictionary a flashcard records
        // each re-read activeDictPath() independently — without this they would all name the
        // configured dictionary while showing another one's entry.
        //
        // Scoped to THIS entry, not to the reading session: the next startLookup takes it back
        // so a search the user starts afterwards runs against the dictionary they configured.
        // A long-press switch is the opposite — an explicit choice, and it persists.
        //
        // UI task, and the lookup task is already joined by the task.reset() above: that is the
        // no-lookup-in-flight invariant the session-path setters require (Dictionary.h).
        if (!fallbackDictPath_.empty()) Dictionary::promoteFallbackDictPath(fallbackDictPath_.c_str());
        // A promotion suspended for this lookup belonged to the entry just replaced; the one
        // above (or no promotion at all) stands from here.
        suspendedPromotion_.clear();
        logLookupOutcome(!fallbackDictPath_.empty() ? "fallback" : (viaStem ? "stem" : "direct"));
        return LookupEvent::FoundDefinition;
      }

      // No usable dictionary: the search never ran, so stems, alt forms and fuzzy
      // suggestions would all re-fail against the same missing files. Say what is actually
      // wrong instead of "Not found", which reads as "you spelled it wrong".
      if (foundLocation.status == LookupStatus::NoDictionary || foundLocation.status == LookupStatus::ReadError) {
        notFoundMsg_ = foundLocation.status == LookupStatus::NoDictionary ? StrId::STR_DICT_NO_DICT_SET
                                                                          : StrId::STR_DICT_UNREADABLE;
        nextIsSuggestion = false;
        logLookupOutcome(foundLocation.status == LookupStatus::NoDictionary ? "nodict" : "unreadable");
        setNotFound();
        return LookupEvent::None;
      }

      // Stem variants ran on the lookup task, before the group sweep — see runLookup().

      // Try alt forms
      // Checked on the lookup task, against the dictionary it searched (see runLookup).
      if (!altFormBase_.empty()) {
        altFormWord = lookupWord;
        state = LookupState::AltFormPrompt;
        // The machine search stops here and waits for the user. Log what it cost so far;
        // the resume below re-stamps the clock so the user's think-time is never counted.
        logLookupOutcome("altprompt");
        owner.requestUpdate();
        return LookupEvent::None;
      }

      handleLookupFailed();
      return LookupEvent::None;
    }

    // Task still running — check for cancel
    if (!lookupCancelRequested && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      lookupCancelRequested = true;
      owner.requestUpdate();
    }
    return LookupEvent::None;
  }

  if (state == LookupState::AltFormPrompt) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      // Restart the clock: everything between "altprompt" and here was the user deciding,
      // and folding that into a duration would make the number useless for diagnosing speed.
      lookupStartMs_ = millis();
      // Back on the lookup task like the first search, so it is cancellable and the UI stays
      // live; the prompt stays on screen until the definition replaces it.
      foundLocation = DictLocation{};
      lookupProgress = 0;
      lookupDone = false;
      lookupCancelled = false;
      lookupCancelRequested = false;
      altFormSearch_ = true;
      state = LookupState::LookingUp;
      startTask();
      return LookupEvent::None;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      state = LookupState::Idle;
      nextIsSuggestion = false;
      return LookupEvent::Cancelled;
    }
    return LookupEvent::None;
  }

  if (state == LookupState::NotFound) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      state = LookupState::Idle;
      return LookupEvent::NotFoundDismissedDone;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      state = LookupState::Idle;
      return LookupEvent::NotFoundDismissedBack;
    }
    // Toast expiry. Reported as a Back dismissal, which every caller reads as "stay where
    // you are and repaint" -- the reader did not ask to leave, so Done would be wrong. The
    // dismissal must still travel as an event: callers do real cleanup on it (the definition
    // screen reverts a failed dictionary switch, word-select forces a full repaint).
    if (notFoundIsToast_ && (millis() - notFoundShownMs_) >= NOT_FOUND_TOAST_MS) {
      state = LookupState::Idle;
      return LookupEvent::NotFoundDismissedBack;
    }
    return LookupEvent::None;
  }

  return LookupEvent::None;
}

bool DictionaryLookupController::render() {
  const auto& metrics = UITheme::getInstance().getMetrics();

  if (state == LookupState::LookingUp) {
    // Popup is drawn inline as a toast in startLookup(); nothing to do from the render task.
    // Returning false lets the activity's normal render run (e.g. on cancel, the page repaints
    // which naturally wipes the toast overlay).
    return false;
  }

  OrientationScope turned(renderer, drawOrientation_);
  if (state == LookupState::AltFormPrompt) {
    const int pageWidth = renderer.getScreenWidth();
    GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight},
                   tr(STR_DICT_SEARCH_ALT_FORMS));
    const int y =
        metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + renderer.getLineHeight(UI_10_FONT_ID);
    renderer.drawCenteredText(UI_10_FONT_ID, y, altFormWord.c_str());
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_CONFIRM), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return true;
  }

  if (state == LookupState::NotFound) {
    GUI.drawPopup(renderer, I18n::getInstance().get(notFoundMsg_));
    // A toast dismisses itself, so hints promising Back/Done would be noise on a popup
    // that is gone before they can be read. A fault still needs them.
    if (!notFoundIsToast_) {
      const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_DONE), "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    }
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return true;
  }

  return false;
}

bool DictionaryLookupController::handleMultiSelect(WordSelectNavigator& navigator) {
  std::string msPhrase;
  const auto msAction = navigator.handleMultiSelectInput(mappedInput, msPhrase);
  if (msAction == WordSelectNavigator::MultiSelectAction::None) return false;
  switch (msAction) {
    case WordSelectNavigator::MultiSelectAction::PhraseReady:
      lookupOrPopup(msPhrase);
      return true;
    case WordSelectNavigator::MultiSelectAction::ExitedMultiSelect:
    case WordSelectNavigator::MultiSelectAction::EnteredMultiSelect:
      owner.requestUpdate();
      return true;
    default:
      return true;
  }
}

bool DictionaryLookupController::handleConfirmLookup(const WordSelectNavigator& navigator) {
  if (!mappedInput.wasReleased(MappedInputManager::Button::Confirm)) return false;
  lookupSelected(navigator);
  return true;  // consumed the input even if nothing was selected
}

void DictionaryLookupController::lookupSelected(const WordSelectNavigator& navigator) {
  const auto* sel = navigator.getSelected();
  if (!sel) return;
  lookupOrPopup(navigator.getLookup(*sel));
}

void DictionaryLookupController::lookupOrPopup(const std::string& rawWord) {
  std::string cleaned = Dictionary::cleanWord(rawWord);
  if (cleaned.empty()) {
    showNoWordPopup();
  } else {
    startLookup(cleaned);
  }
}

void DictionaryLookupController::showMemoryErrorAndReset() {
  {
    RenderLock lock;
    OrientationScope turned(renderer, drawOrientation_);
    GUI.drawPopup(renderer, tr(STR_MEMORY_ERROR));  // refreshes internally — see startLookup()
  }
  vTaskDelay(1000 / portTICK_PERIOD_MS);
  state = LookupState::Idle;
  owner.requestUpdate();
}

void DictionaryLookupController::showNoWordPopup() {
  {
    // Serialize with render task — see comment in startLookup() for the race this prevents.
    RenderLock lock;
    OrientationScope turned(renderer, drawOrientation_);
    GUI.drawPopup(renderer, tr(STR_DICT_NO_WORD));  // refreshes internally — see startLookup()
  }
  vTaskDelay(1000 / portTICK_PERIOD_MS);
  owner.requestUpdate();
}

void DictionaryLookupController::handleLookupFailed() {
  auto similar = Dictionary::findSimilar(lookupWord, 6, cachePath.c_str());
  // Logged after findSimilar, not before: its PAGE_RADIUS sweep is part of what a miss
  // costs, and a miss is the expensive case — it is the only one that runs the widened
  // retry in locateIn AND this sweep. If dictionary lookups ever get slower, this is the
  // line that will show it.
  logLookupOutcome(similar.empty() ? "miss" : "miss+sug");
  if (!similar.empty()) {
    auto sugActivity = makeUniqueNoThrow<DictionarySuggestionsActivity>(renderer, mappedInput, std::move(similar));
    if (!sugActivity) {
      LOG_ERR("DICT", "OOM: DictionarySuggestionsActivity");
      nextIsSuggestion = false;
      showMemoryErrorAndReset();
      return;
    }
    owner.startActivityForResult(std::move(sugActivity), [this](const ActivityResult& result) {
      if (result.isCancelled) {
        setNotFound();
        return;
      }
      const auto& wr = std::get<WordResult>(result.data);
      startLookupAsSuggestion(wr.word);
    });
    return;
  }
  nextIsSuggestion = false;
  setNotFound();
  // Record after setNotFound() so the popup's requestUpdate() has kicked the render task —
  // the SD write below overlaps the e-ink refresh on the main task.
  // Captured, not discarded: this write moves every position in the log, and the owner's
  // back-navigation chain addresses the log by position (see takeHistoryWrite).
  historyWrite_ = LookupHistory::addWordIf(cachePath, lookupWord, LookupHistory::Status::NotFound, recordHistory_);
}

void DictionaryLookupController::progressCallback(void* ctx, int percent) {
  auto* self = static_cast<DictionaryLookupController*>(ctx);
  self->lookupProgress = percent;
  // Intentionally no requestUpdate() here — popup is a single static frame.
}

bool DictionaryLookupController::cancelCallback(void* ctx) {
  return static_cast<DictionaryLookupController*>(ctx)->lookupCancelRequested;
}

// One fallback hop: open dictionary `idx` in the caller's ctx and look the word up. False when it
// is skipped (no page index) or misses.
bool DictionaryLookupController::probeFallback(Dictionary::LookupCtx& ctx, const int idx,
                                               const DictLookupCallbacks& cbs, int& skipped, DictLocation& out) {
  const auto& entries = dictionaryRegistry.getEntries();
  // Reuses the caller's ctx: openLookupCtxAt resets it first, so the previous hop's handles are
  // released before this one opens and only ever one dictionary is open at a time.
  if (!Dictionary::openLookupCtxAt(ctx, entries[idx].basePath.c_str())) return false;
  // openLookupCtxAt tries .idx.oft.cspt then .idx.oft, so no page index here proves neither
  // sidecar exists — and without one, locateIn's bounds stay at 0..idxFileSize
  // (Dictionary.cpp: resolveScanBoundsIn returns immediately) and it scans the entire index.
  // That measured 7.5-10.2s per lookup on a ~1.4MB .idx, on the critical path of every miss.
  //
  // A fallback hop is opportunistic, so decline it rather than pay that. The active
  // dictionary is deliberately NOT protected this way: scanning the one the user configured
  // is correct behaviour. The fix for the skipped dictionary is Prepare, which builds both
  // sidecars — hence naming it in the summary.
  if (!ctx.hasPageIndex) {
    skipped++;
    return false;
  }
  const uint32_t hopStartMs = millis();
  out = Dictionary::locateIn(ctx, lookupWord, cbs, /*collectAll=*/true);
  const uint32_t hopMs = millis() - hopStartMs;
  // Only slow hops, so this stays quiet in normal use. An indexed dictionary answers a probe
  // in tens of milliseconds; anything near a second means that dictionary is the reason a
  // lookup felt slow, and naming it is what turns "the dictionary is slow" into one line.
  if (hopMs >= SLOW_HOP_LOG_MS) {
    SdDebugLog::log("DICT", "sweep: slow hop %s %lums", entries[idx].name.c_str(), static_cast<unsigned long>(hopMs));
  }
  return out.found;
}

// A Latin-script word in a Chinese or Japanese book: after the book's own dictionaries miss,
// try the English / other group too. Not gated on dictFallbackGroup — without it, every English
// word in such a book is "not found". Only on a miss, so found lookups cost nothing.
DictLocation DictionaryLookupController::sweepOtherLang(Dictionary::LookupCtx& ctx, const std::string& activeBase,
                                                        const DictLocation& primary, const DictLookupCallbacks& cbs) {
  const uint8_t bookLang = bookLangSnap_;
  if (bookLang != static_cast<uint8_t>(DictLang::Chinese) && bookLang != static_cast<uint8_t>(DictLang::Japanese)) {
    return primary;
  }
  if (primary.status == LookupStatus::NoDictionary) return primary;
  const uint32_t first = utf8FirstCodepoint(lookupWord.c_str());
  const bool latin =
      (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || (first >= 0xC0 && first < 0x250);
  if (!latin) return primary;
  // The active dictionary already being English means the user chose it; sweepGroup owns that case.
  if (DictionaryRegistry::langForBasePath(activeBase) == DictLang::Other) return primary;

  const auto& entries = dictionaryRegistry.getEntries();
  const uint32_t sweepStartMs = millis();
  int hops = 0;
  int skipped = 0;
  // The user's English choice first (Settings), then the rest of the group in folder order.
  const int preferred = dictionaryRegistry.indexOf(Dictionary::readLangDictPath(static_cast<uint8_t>(DictLang::Other)));
  for (int pass = 0; pass < 2; pass++) {
    for (int idx = 0; idx < dictionaryRegistry.count(); idx++) {
      if (cbs.shouldCancel && cbs.shouldCancel(cbs.ctx)) return primary;
      if (entries[idx].lang != DictLang::Other) continue;
      if ((pass == 0) != (idx == preferred)) continue;
      hops++;
      DictLocation loc;
      if (!probeFallback(ctx, idx, cbs, skipped, loc)) continue;
      fallbackDictPath_ = entries[idx].basePath;
      fallbackHops_ = hops;
      SdDebugLog::log("DICT", "fallback (latin word): -> %s after %d, %lums", entries[idx].name.c_str(), hops,
                      static_cast<unsigned long>(millis() - sweepStartMs));
      return loc;
    }
  }
  SdDebugLog::log("DICT", "latin sweep: miss hops=%d skipped=%d %lums", hops, skipped,
                  static_cast<unsigned long>(millis() - sweepStartMs));
  return primary;
}

namespace {
using DictGloss::endsInHiragana;
void dictionaryForms(const std::string& word, std::vector<std::string>& out, std::vector<WordCondition>& classes,
                     std::vector<uint8_t>& mustFit);
bool formFitsEntry(const DictLocation& loc, WordCondition cond);
bool exactHitIsWeak(const DictLocation& loc, const std::string& word);
}  // namespace

// Try the word in each OTHER dictionary of the active one's category before giving up.
// Category is the language group (DictionaryRegistry::langForName): a Chinese dictionary only ever
// falls back to another Chinese one. The exact word, then a conjugated Japanese word's dictionary
// forms (気が滅入ってきた -> 気が滅入る); stems, alt forms and suggestions stay with the active
// dictionary, which keeps every hop on this task (cancellable, with the toast already on glass) and
// never multiplies the user-blocking alt-form prompt.
DictLocation DictionaryLookupController::sweepGroup(Dictionary::LookupCtx& ctx, const std::string& activeBase,
                                                    const DictLocation& primary, const DictLookupCallbacks& cbs) {
  if (!SETTINGS.dictFallbackGroup) return primary;
  // Nothing configured at all has no group to sweep, and "No dictionary set" is the honest
  // message — silently answering out of some other dictionary would hide the real problem.
  if (primary.status == LookupStatus::NoDictionary) return primary;
  if (dictionaryRegistry.count() < 2) return primary;

  // Reading entries_ from the lookup task needs no lock: discover() runs at boot (main.cpp) and
  // from DictionarySelectActivity, and refreshIfDirty() only from SettingsActivity::onEnter —
  // none of which can run while a reader lookup is in flight.
  const int startIdx = dictionaryRegistry.indexOf(activeBase);
  // Not in the registry (dictionary.bin empty, or pointing at a folder discover() skipped as
  // ambiguous): it has no group to match, and nextIndexInGroup would fall back to index 0 — the
  // one path that crosses the partition. Decline, exactly as the long-press switch does.
  if (startIdx < 0) return primary;

  const auto& entries = dictionaryRegistry.getEntries();
  const uint32_t sweepStartMs = millis();
  // Built once for the whole sweep; empty for a word with no conjugated tail.
  std::vector<std::string> forms;
  std::vector<WordCondition> classes;
  std::vector<uint8_t> mustFit;
  if (endsInHiragana(lookupWord)) dictionaryForms(lookupWord, forms, classes, mustFit);
  int idx = startIdx;
  int hops = 0;
  int skipped = 0;
  while (true) {
    if (cbs.shouldCancel && cbs.shouldCancel(cbs.ctx)) return primary;
    idx = dictionaryRegistry.nextEntryIndexInGroup(idx);
    if (idx < 0 || idx == startIdx) break;  // sole member of its group, or wrapped back to the start
    hops++;
    DictLocation loc;
    const int skippedBefore = skipped;
    const char* form = nullptr;
    if (!probeFallback(ctx, idx, cbs, skipped, loc)) {
      // An exact miss leaves this dictionary open in ctx; a skipped one is not open.
      if (skipped != skippedBefore || !ctx.hasPageIndex) continue;
      for (size_t i = 0; i < forms.size() && !form; i++) {
        if (cbs.shouldCancel && cbs.shouldCancel(cbs.ctx)) return primary;
        loc = Dictionary::locateIn(ctx, forms[i], cbs, /*collectAll=*/true);
        if (!loc.found || (mustFit[i] && !formFitsEntry(loc, classes[i])) || exactHitIsWeak(loc, forms[i])) continue;
        form = forms[i].c_str();
      }
      if (!form) continue;
      stemWord_ = form;
    }
    fallbackDictPath_ = entries[idx].basePath;
    fallbackHops_ = hops;
    // To SD as well as serial: which dictionary answered, and whether it stayed in the right
    // group, is only diagnosable from a device session — same reason the long-press logs here.
    SdDebugLog::log("DICT", "fallback: %s(lang=%d) -> %s(lang=%d) after %d, %lums form=%s",
                    entries[startIdx].name.c_str(), static_cast<int>(entries[startIdx].lang), entries[idx].name.c_str(),
                    static_cast<int>(entries[idx].lang), hops, static_cast<unsigned long>(millis() - sweepStartMs),
                    form ? form : "-");
    return loc;
  }
  // The sweep is the expensive half of a missed lookup and until now said nothing when it
  // failed. skipped>0 is the actionable part: those dictionaries need Prepare run on them.
  SdDebugLog::log("DICT", "sweep: miss hops=%d skipped=%d %lums", hops, skipped,
                  static_cast<unsigned long>(millis() - sweepStartMs));
  return primary;
}

namespace {

// Dictionary forms of a conjugated word, best first. With a converted dictionary in
// /dictionaries/<language> (DictIndex) this is the one form matcha-reader's lookup settles on,
// checked against the word classes it records; without one, the Deinflector's first few
// candidates, each costing a StarDict probe. Runs on the lookup task, which word-select's page
// scan never overlaps (it steps only while no lookup is active), so DictIndex is not shared.
void dictionaryForms(const std::string& word, std::vector<std::string>& out, std::vector<WordCondition>& classes,
                     std::vector<uint8_t>& mustFit) {
  if (DictIndex::isAvailable()) {
    WordLookupResult r;
    if (WordLookup::lookup(word, 0, r, /*needDefinition=*/false) && r.matchLength == word.size() &&
        r.entry.headword != word) {
      out.push_back(r.entry.headword);
      classes.push_back(WordCondition::DICT);  // checked against DictIndex's own word classes
      mustFit.push_back(0);
    }
    // The definition screen opens next and wants this heap.
    DictIndex::releaseCaches();
    return;
  }
  DictGloss::deinflectedForms(word, out, classes, mustFit);
}

// Whether the entry at `loc` carries the conjugation tag for `cond` (DictGloss::entryFitsCondition),
// scanned in small overlapping chunks so no buffer larger than the stack budget is needed.
bool formFitsEntry(const DictLocation& loc, const WordCondition cond) {
  if (DictGloss::entryFitsCondition("", 0, cond)) return true;  // no class to check
  char path[160];
  snprintf(path, sizeof(path), "%s.dict", loc.folderPath.c_str());
  HalFile dict;
  if (!Storage.openFileForRead("DICT", path, dict) || !dict.seekSet(loc.offset)) return false;
  constexpr uint32_t kScanLimit = 4096;
  constexpr size_t kOverlap = 16;  // longer than any tag, so one cut across a chunk edge still matches
  char buf[240];
  size_t kept = 0;
  uint32_t left = std::min(loc.size, kScanLimit);
  while (left > 0) {
    const int want = static_cast<int>(std::min<uint32_t>(left, sizeof(buf) - kept));
    const int got = dict.read(reinterpret_cast<uint8_t*>(buf + kept), want);
    if (got <= 0) return false;
    left -= static_cast<uint32_t>(got);
    const size_t len = kept + static_cast<size_t>(got);
    if (DictGloss::entryFitsCondition(buf, len, cond)) return true;
    kept = std::min(kOverlap, len);
    memmove(buf, buf + len - kept, kept);
  }
  return false;
}

// The exact hit at `loc` is a weak one for `word`: a kana word on a 【kanji】 label (はいた -> 排他) or
// a kanji word on a bare interjection (来た). See DictGloss. One small read, only for words that
// end in hiragana and hit.
bool exactHitIsWeak(const DictLocation& loc, const std::string& word) {
  char path[160];
  snprintf(path, sizeof(path), "%s.dict", loc.folderPath.c_str());
  HalFile dict;
  if (!Storage.openFileForRead("DICT", path, dict) || !dict.seekSet(loc.offset)) return false;
  char head[128] = {};  // the header and first tag line: enough for both checks
  const int want = static_cast<int>(std::min<uint32_t>(loc.size, sizeof(head) - 1));
  const int got = dict.read(reinterpret_cast<uint8_t*>(head), want);
  if (got <= 0) return false;
  return DictGloss::kanaTokenHitKanjiWord(word.c_str(), head) ||
         DictGloss::kanjiWordHitIsInterjection(word.c_str(), head, static_cast<size_t>(got));
}

}  // namespace

void DictionaryLookupController::probeTabs() {
  const std::string& word = stemWord_.empty() ? lookupWord : stemWord_;
  if (utf8FirstCodepoint(word.c_str()) < 0x3000) return;  // tabs are for CJK words
  const int foundIdx = dictionaryRegistry.indexOf(foundLocation.folderPath);
  const uint8_t installed = DictTabs::installedSlots(foundIdx);
  // One tagged dictionary is just the footer's name: nothing to probe.
  if ((installed & (installed - 1)) == 0 || !DictIndex::isAvailable()) return;
  const unsigned long t0 = millis();
  for (const uint8_t slot : {DictTabs::kWords, DictTabs::kNames, DictTabs::kGrammar}) {
    if (!(installed & slot)) continue;
    DictEntry entry;
    if (DictIndex::lookupExact(word.c_str(), entry, slot, /*needDefinition=*/false)) foundSlots_ |= slot;
  }
  DictIndex::releaseCaches();  // the definition screen opens next and wants this heap
  SdDebugLog::log("DICT", "tabs mask=%x installed=%x %lums", foundSlots_, installed, millis() - t0);
}

void DictionaryLookupController::runAltFormLookup() {
  // A form can point at several headwords (よんで -> 読む and 呼ぶ). One reads as before;
  // several are shown together under the form looked up, each entry labelled.
  // One ctx for the .syn search and every headword probe: .idx and its page index open once,
  // and no dictionary.bin read, since runLookup already resolved the dictionary.
  DictLookupCallbacks probeCbs;
  probeCbs.ctx = this;
  probeCbs.shouldCancel = &DictionaryLookupController::cancelCallback;
  Dictionary::LookupCtx ctx;
  std::vector<std::string> canonicals;
  if (Dictionary::openLookupCtxAt(ctx, altFormBase_.c_str())) {
    Dictionary::resolveAltForms(ctx, altFormWord, canonicals, DictLocation::MAX_EXTRA + 1, probeCbs);
  }
  DictLocation merged;
  std::string firstFound;
  size_t headwordsFound = 0;
  for (const auto& canonical : canonicals) {
    if (lookupCancelRequested) break;
    const DictLocation loc = Dictionary::locateIn(ctx, canonical, probeCbs, /*collectAll=*/true);
    if (!loc.found) continue;
    if (headwordsFound++ == 0) {
      merged.folderPath = loc.folderPath;
      firstFound = canonical;
    }
    bool room = true;
    for (uint8_t i = 0; i < loc.entryCount() && room; i++) {
      const DictLocation::Range range = loc.entry(i);
      room = merged.addEntry(range.offset, range.size, canonical.c_str());
    }
    if (!room) break;
  }
  if (merged.found) {
    // Several headwords found: the form is the title and each entry names its headword.
    // Just one: that headword is the title, so its entries need no label of their own.
    if (headwordsFound == 1) memset(merged.labels, 0, sizeof(merged.labels));
    altFoundWord_ = headwordsFound > 1 ? altFormWord : firstFound;
  }
  foundLocation = std::move(merged);
}

const char* DictionaryLookupController::nameSeparator(const std::string& word) {
  static constexpr const char* kSeparators[] = {
      "\xE3\x83\xBB",  // ・
      "\xC2\xB7",      // ·
      "\xEF\xBC\x8D",  // －
      "\xE2\x80\xA2",  // •
      "\xE2\x80\xA7",  // ‧
  };
  for (const char* sep : kSeparators) {
    if (word.find(sep) != std::string::npos) return sep;
  }
  return nullptr;
}

void DictionaryLookupController::lookupNakaguroParts(Dictionary::LookupCtx& ctx, const DictLookupCallbacks& cbs) {
  // ・ joins katakana name parts; ·, － and - join hanzi ones (阿不思·邓布利多, 敏西－波平顿).
  const char* sep = nameSeparator(lookupWord);
  if (sep == nullptr) return;
  const size_t sepLen = std::strlen(sep);
  DictLocation merged;
  std::string firstFound;
  size_t partsFound = 0;
  size_t from = 0;
  bool room = true;
  while (room && from <= lookupWord.size() && !lookupCancelRequested) {
    const size_t at = lookupWord.find(sep, from);
    const size_t end = at == std::string::npos ? lookupWord.size() : at;
    const std::string part = lookupWord.substr(from, end - from);
    from = at == std::string::npos ? lookupWord.size() + 1 : at + sepLen;
    size_t chars = 0;
    for (const char ch : part) chars += (static_cast<unsigned char>(ch) & 0xC0) != 0x80;
    if (chars < 2) continue;
    const DictLocation loc = Dictionary::locateIn(ctx, part, cbs, /*collectAll=*/true);
    if (!loc.found) continue;
    if (partsFound++ == 0) {
      merged.folderPath = loc.folderPath;
      firstFound = part;
    }
    for (uint8_t i = 0; i < loc.entryCount() && room; i++) {
      const DictLocation::Range range = loc.entry(i);
      room = merged.addEntry(range.offset, range.size, part.c_str());
    }
  }
  if (!merged.found) return;
  SdDebugLog::log("DICT", "parts: '%s' -> %u found", lookupWord.c_str(), static_cast<unsigned>(partsFound));
  // One part found reads like a stem hit under that part's title; several stay under the whole
  // word, each entry naming its part.
  if (partsFound == 1) {
    memset(merged.labels, 0, sizeof(merged.labels));
    stemWord_ = firstFound;
  }
  foundLocation = std::move(merged);
}

void DictionaryLookupController::runLookup() {
  if (altFormSearch_) {
    runAltFormLookup();
    lookupCancelled = lookupCancelRequested;
    lookupDone = true;
    return;
  }

  DictLookupCallbacks cbs;
  cbs.ctx = this;
  cbs.onProgress = &DictionaryLookupController::progressCallback;
  cbs.shouldCancel = &DictionaryLookupController::cancelCallback;

  // Resolved once and handed to sweepGroup for its registry lookup: activeDictPath() reads
  // dictionary.bin off SD whenever no session override is set, so re-deriving it on the miss
  // path would cost a second open.
  const std::string activeBase =
      !baseOverride_.empty() ? baseOverride_
                             : Dictionary::activeDictPathFor(cachePath.c_str(), bookLangSnap_, bookDefaultSnap_);

  // Stem probes get cancellation but not progress: onProgress would drive the bar back to 70
  // on every extra probe, so a word with six variants would appear to restart six times.
  DictLookupCallbacks probeCbs;
  probeCbs.ctx = this;
  probeCbs.shouldCancel = &DictionaryLookupController::cancelCallback;

  // One ctx for the active dictionary and every fallback hop — see sweepGroup.
  Dictionary::LookupCtx ctx;
  if (Dictionary::openLookupCtxAt(ctx, activeBase.c_str())) {
    // collectAll: a headword listed several times (one entry per part of speech) shows them all.
    foundLocation = Dictionary::locateIn(ctx, lookupWord, cbs, /*collectAll=*/true);

    // Stems BEFORE the group sweep, and against the ctx that is already open.
    //
    // The other order cost 8.5-11.1s per inflected word on device: "tarps" missed in all six
    // dictionaries of the group — including one with no page index, whose locateIn degrades to
    // a full linear scan — and only then found "tarp" on the first stem probe here, a probe the
    // log prices at ~440ms. Trying the user's own dictionary's stems first answers those words
    // in under a second.
    //
    // It also changes which answer wins: a stem hit in the configured dictionary now outranks
    // an exact hit in a sibling. That is the better answer as well as the faster one — the
    // sibling is a fallback, not a peer.
    //
    // Reusing ctx means zero extra SD opens (the old UI-task loop opened its own), and running
    // here rather than in handleInput() makes the probes cancellable and stops them blocking
    // the UI task.
    // A conjugated Japanese word: its dictionary form (使った -> 使う), found the way matcha's
    // lookup finds it, then probed here like a stem.
    // Also when the exact hit is weak (はいた -> 排他, 来た -> "all right!"): its form wins if found.
    const bool kanjiWordHit = foundLocation.found && !lookupCancelRequested && endsInHiragana(lookupWord) &&
                              exactHitIsWeak(foundLocation, lookupWord);
    if ((!foundLocation.found || kanjiWordHit) && !lookupCancelRequested && endsInHiragana(lookupWord)) {
      std::vector<std::string> forms;
      std::vector<WordCondition> classes;
      std::vector<uint8_t> mustFit;
      dictionaryForms(lookupWord, forms, classes, mustFit);
      // A kana guess on a 【kanji】-labelled entry (とした -> とす -> 賭す) is held back while a
      // kana-written one (とする) may still turn up. Only its index is kept -- the lookup task's
      // stack is tight -- and it is located again in the rare case it is used.
      int held = -1;
      for (size_t i = 0; i < forms.size(); i++) {
        const std::string& form = forms[i];
        if (lookupCancelRequested) break;
        DictLocation loc = Dictionary::locateIn(ctx, form, probeCbs, /*collectAll=*/true);
        if (!loc.found) continue;
        // On the label path a guess must be the class it was guessed as (はいる is godan).
        if ((kanjiWordHit || mustFit[i]) && !formFitsEntry(loc, classes[i])) continue;
        if (exactHitIsWeak(loc, form)) {
          if (held < 0) held = static_cast<int>(i);
          continue;
        }
        stemWord_ = form;
        foundLocation = std::move(loc);
        held = -1;
        break;
      }
      if (held >= 0 && (!foundLocation.found || kanjiWordHit) && !lookupCancelRequested) {
        DictLocation loc = Dictionary::locateIn(ctx, forms[held], probeCbs, /*collectAll=*/true);
        if (loc.found) {
          stemWord_ = forms[held];
          foundLocation = std::move(loc);
        }
      }
    }
    // The index compare folds ASCII only, so a capitalized Greek, Cyrillic or accented Latin word
    // (the first word of a sentence) is retried in lowercase.
    if (!foundLocation.found && !lookupCancelRequested) {
      std::string lowered;
      lowered.reserve(lookupWord.size());
      const auto* p = reinterpret_cast<const unsigned char*>(lookupWord.c_str());
      while (*p) utf8AppendCodepoint(utf8ToLower(utf8NextCodepoint(&p)), lowered);
      if (lowered != lookupWord) {
        DictLocation loc = Dictionary::locateIn(ctx, lowered, probeCbs, /*collectAll=*/true);
        if (loc.found) {
          stemWord_ = lowered;
          foundLocation = std::move(loc);
        }
      }
    }
    if (!foundLocation.found && !lookupCancelRequested) {
      for (const auto& stem : Dictionary::getStemVariants(lookupWord)) {
        DictLocation loc = Dictionary::locateIn(ctx, stem, probeCbs, /*collectAll=*/true);
        if (!loc.found) continue;
        stemWord_ = stem;
        foundLocation = std::move(loc);
        break;
      }
    }
  } else {
    foundLocation = DictLocation{};
    // base is filled only when the dictionary resolved but its .idx would not open, which is what
    // separates "nothing configured" from "configured but broken" for the popup wording above.
    foundLocation.status = ctx.base[0] == '\0' ? LookupStatus::NoDictionary : LookupStatus::ReadError;
    foundLocation.folderPath = ctx.base;
  }
  if (!foundLocation.found) foundLocation = sweepGroup(ctx, activeBase, foundLocation, cbs);
  // A kanji no Chinese dictionary knows (a Japanese form such as 駅): the book's own dictionary.
  bool foundInOwn = false;
  if (!foundLocation.found && kanjiOverride_ && !lookupCancelRequested) {
    // The book's dictionary, not the active one: that may be the Chinese one the user switched to.
    const std::string own = Dictionary::readDictPathFor(cachePath.c_str(), bookLangSnap_, bookDefaultSnap_);
    if (!own.empty() && own != activeBase && Dictionary::openLookupCtxAt(ctx, own.c_str())) {
      DictLocation loc = Dictionary::locateIn(ctx, lookupWord, cbs, /*collectAll=*/true);
      if (loc.found) {
        foundLocation = std::move(loc);
        foundInOwn = true;
      }
    }
  }
  // Parts of a ・ name only after the group missed it whole: a book-notes dictionary there holds
  // マダム・ポンフリー, which its part マダム ("madam") must not pre-empt. The sweep left ctx on
  // another dictionary, so the active one is reopened.
  if (!foundLocation.found && !lookupCancelRequested && foundLocation.status != LookupStatus::NoDictionary &&
      foundLocation.status != LookupStatus::ReadError && nameSeparator(lookupWord) != nullptr &&
      Dictionary::openLookupCtxAt(ctx, activeBase.c_str())) {
    lookupNakaguroParts(ctx, probeCbs);
  }
  if (!foundLocation.found && !lookupCancelRequested)
    foundLocation = sweepOtherLang(ctx, activeBase, foundLocation, cbs);
  // An override answered: promote it for this entry, as a fallback is, so the definition page
  // names the dictionary it shows and a flashcard records it.
  if (foundLocation.found && !baseOverride_.empty() && fallbackDictPath_.empty() && !foundInOwn) {
    fallbackDictPath_ = activeBase;
  }
  // Whether the miss can offer the alt-form prompt, decided here so the UI task reads no SD.
  if (!foundLocation.found && !lookupCancelRequested && foundLocation.status != LookupStatus::NoDictionary &&
      foundLocation.status != LookupStatus::ReadError && Dictionary::hasAltFormsAt(activeBase.c_str())) {
    altFormBase_ = activeBase;
  }
  foundSlots_ = 0;
  if (foundLocation.found && !lookupCancelRequested) probeTabs();

  lookupCancelled = lookupCancelRequested;
  lookupDone = true;
  // Don't call requestUpdate(true) here - it triggers an unnecessary e-ink refresh
  // of the word select activity before transitioning to the definition activity.
  // The main loop polls lookupDone every ~10ms, so response time is still fast.
}

bool DictionaryLookupController::shouldShowPopup() {
  if (csptEntryCountCached == UINT32_MAX) {
    csptEntryCountCached = Dictionary::readCsptEntryCount(cachePath.c_str());
  }
  // Two independent costs, and the popup has to cover both because nothing repaints the panel
  // between here and the definition's first displayBuffer (DictionaryDefinitionActivity.cpp:1147)
  // — e-ink holds the last frame, so this toast stays on glass through the whole open.
  //
  // 1. Lookup: the .cspt entry count predicts how long Dictionary::locate() scans. 0 means no
  //    optimized index at all (full scan).
  // 2. Render: an SD-card definition font. Built-ins decompress into a RAM cache and never pay
  //    per-glyph SD I/O, which is why prewarmDefinitionFont() returns early for them
  //    (DictionaryDefinitionActivity.cpp:352). The prewarm scan, the extra style loads and the
  //    glyph-miss path exist only on the SD path. The .cspt count cannot see any of that, so a
  //    well-indexed dictionary used to suppress the toast and then render for seconds against a
  //    frozen word-select page.
  //
  //    This term is deliberately KEPT even though that render is now ~950ms rather than the
  //    ~4470ms it was: the toast is the only signal that a lookup fired at all, and a lookup that
  //    silently does nothing for a second and a half reads as a dropped keypress. Its cost is
  //    what changed — startLookup() now starts the lookup task BEFORE drawing it, so the toast's
  //    panel refresh overlaps the SD scan instead of preceding it.
  //
  // Not also testing whether the definition is markup: markup costs extra only when it forces
  // extra font styles, and extra styles cost real time only on the SD path already covered here.
  // It would buy no discrimination and cost a second Dictionary::readInfo() SD read per lookup.
  return csptEntryCountCached == 0 || csptEntryCountCached > AUTO_POPUP_CSPT_ENTRY_THRESHOLD ||
         renderer.isSdCardFont(SETTINGS.getDefinitionFontId());
}
