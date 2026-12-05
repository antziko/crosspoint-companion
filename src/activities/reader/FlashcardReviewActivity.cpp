#include "FlashcardReviewActivity.h"

#include <Arduino.h>  // millis()
#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

#include "DictionaryDefinitionActivity.h"
#include "MappedInputManager.h"
#include "ReadingTimeHistory.h"  // readingHistoryDayIndex
#include "activities/TouchActionBar.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/DictionaryActivityUtils.h"
#include "util/FlashcardCardFace.h"

namespace {
// TapBarRect carries the hint-safe area too (the header does not pull in the theme's Rect).
Rect asRect(const auto& r) { return Rect{r.x, r.y, r.width, r.height}; }
}  // namespace

namespace {

// Small, dependency-free PRNG for the session shuffle (avoids <random> bloat).
uint32_t xorshift32(uint32_t& s) {
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return s;
}

}  // namespace

void FlashcardReviewActivity::onEnter() {
  Activity::onEnter();

  // Card faces render through getDefinitionFontId() (FlashcardCardFace.cpp:198), so the
  // dictionary's size needs the same font residency the definition viewer arranges.
  DictUtils::ensureCardFontResident(renderer);

  // Resolve today in the user's local calendar day (same convention as reading
  // stats); if the RTC is unavailable, today stays 0 and the scope falls back to
  // all-shuffled inside buildSession.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  clockOk = halClock.isAvailable() && halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute);
  today = clockOk ? readingHistoryDayIndex(year, month, day) : 0;

  stats = FlashcardDeck::computeStats(cachePath, today);
  // Touch boards draw no button-hint strip (BaseTheme::drawButtonHints returns early), so
  // the card's actions get on-screen buttons of their own.
  tapBar = mappedInput.hasTouch();
  cardStyle = SETTINGS.flashcardCardStyle;  // start from the remembered default
  phase = Phase::Overview;                  // pre-session deck stats; the user picks style + scope here

  if (isInline()) {
    // Inline mode interrupts a page turn, so the overview would be a wasted refresh on a
    // screen the user did not ask for: go straight to the first card in the remembered
    // style + scope. startSession leaves phase at Overview if the scope yields no cards,
    // which the reader's hasDueCards() gate makes unreachable in practice; bail out to the
    // book rather than stranding the user on an overview they never navigated to.
    const uint8_t scope =
        SETTINGS.flashcardSessionScope < static_cast<uint8_t>(CrossPointSettings::FLASHCARD_SESSION_SCOPE_COUNT)
            ? SETTINGS.flashcardSessionScope
            : static_cast<uint8_t>(CrossPointSettings::FLASHCARD_SCOPE_DUE_FIRST);
    startSession(static_cast<FlashcardDeck::SessionScope>(scope));
    if (phase == Phase::Overview) finishInline(/*skipped=*/false);
    return;
  }
  requestUpdate();
}

void FlashcardReviewActivity::finishInline(bool skipped) {
  if (!isInline()) return;
  ActivityResult result;
  result.data = FlashcardReviewResult{skipped, static_cast<uint8_t>(reviewed), static_cast<uint8_t>(correct),
                                      static_cast<uint8_t>(mastered)};
  setResult(std::move(result));
  finish();
}

void FlashcardReviewActivity::startSession(FlashcardDeck::SessionScope scope) {
  // A suspended-review pass is a transient mode, never the remembered default.
  suspendedMode = (scope == FlashcardDeck::SessionScope::Suspended);

  // Persist the picked style + scope as the new defaults (value-change guarded so
  // a single SPIFFS write happens only when something actually changed -- rule 8).
  // The Suspended scope is excluded -- it must not become the startup default.
  if (!suspendedMode) {
    const uint8_t scopeV = static_cast<uint8_t>(scope);
    if (SETTINGS.flashcardSessionScope != scopeV || SETTINGS.flashcardCardStyle != cardStyle) {
      SETTINGS.flashcardSessionScope = scopeV;
      SETTINGS.flashcardCardStyle = cardStyle;
      SETTINGS.saveToFile();
    }
  }
  buildAndShuffleSession(scope);
  if (!session.empty() && loadCurrentCard()) {
    phase = Phase::Front;
  }
  requestUpdate();
}

void FlashcardReviewActivity::buildAndShuffleSession(FlashcardDeck::SessionScope scope) {
  uint16_t buf[SESSION_CAP];
  // Always select the full SESSION_CAP window, even inline. buildSession's selection is
  // deterministic (newest-first within each tier), so asking it for just `inlineCap` cards
  // would hand back the SAME few cards every review until they were graded -- and a skipped
  // review grades nothing, so the identical cards would come round again. Selecting the wide
  // window and shuffling BEFORE truncating means each inline review draws a different sample
  // from everything currently eligible.
  const int n = FlashcardDeck::buildSession(cachePath, scope, today, SESSION_CAP, buf);

  session.clear();
  session.reserve(n);
  session.assign(buf, buf + n);

  // Fisher-Yates shuffle for presentation order (selection above is
  // deterministic). Seed from millis so each session differs.
  uint32_t s = static_cast<uint32_t>(millis()) | 1u;
  for (int i = n - 1; i > 0; i--) {
    const int j = static_cast<int>(xorshift32(s) % static_cast<uint32_t>(i + 1));
    std::swap(session[i], session[j]);
  }

  // Inline only: keep the first `inlineCap` of the shuffled window. Truncating after the
  // shuffle is what makes the sample random rather than "the newest N".
  if (isInline() && session.size() > inlineCap) {
    session.resize(inlineCap);
  }
}

bool FlashcardReviewActivity::loadCurrentCard() {
  if (cursor >= session.size()) return false;
  return FlashcardDeck::loadWindow(cachePath, session[cursor], 1, &card) == 1;
}

void FlashcardReviewActivity::gradeAndAdvance(bool correctRecall) {
  // grade() is a no-op without a clock, so this pass is drill-only: the cards are still
  // shown and the session tally still reflects what the user answered, but no schedule is
  // written and nothing can graduate. renderOverview says so up front.
  const bool recorded = FlashcardDeck::grade(cachePath, card.word, correctRecall, today);
  reviewed++;
  if (correctRecall) correct++;

  // Recompute the post-grade box locally to count graduations this session
  // (mirrors what grade() persisted). Only meaningful when the grade was actually recorded.
  if (recorded) {
    uint8_t box = card.box;
    uint32_t due = card.dueDay;
    FlashcardDeck::applyGrade(box, due, correctRecall, today);
    if (FlashcardDeck::isMastered(box)) mastered++;
  }

  // A miss re-queues the card to the session tail for another pass. Never inline: the
  // user was promised a fixed number of cards before they get their page back, and a
  // re-queue would silently stretch that. A missed card is reset to box 0 by grade()
  // above, so it comes back tomorrow regardless -- nothing is lost by not repeating it.
  if (!correctRecall && !isInline() && session.size() < static_cast<size_t>(SESSION_CAP) * 2) {
    session.push_back(session[cursor]);
  }

  advanceCard();
}

void FlashcardReviewActivity::advanceCard() {
  cursor++;
  if (cursor >= session.size() || !loadCurrentCard()) {
    // Inline: no summary page. Hand the tally to the reader, which draws it as a toast over
    // the page it is already repainting -- one refresh and no keypress, instead of a whole
    // screen the user has to dismiss before getting back to the book.
    if (isInline()) {
      finishInline(/*skipped=*/false);
      return;
    }
    phase = Phase::Summary;
  } else {
    phase = Phase::Front;
  }
  requestUpdate();
}

void FlashcardReviewActivity::navigateCard(int delta) {
  const int next = static_cast<int>(cursor) + delta;
  if (next < 0 || next >= static_cast<int>(session.size())) return;  // clamp at the ends
  cursor = static_cast<size_t>(next);
  if (!loadCurrentCard()) return;
  phase = Phase::Front;  // always return to the front context when browsing
  requestUpdate();
}

void FlashcardReviewActivity::returnToOverview() {
  // Abandon the in-progress session and return to the deck overview. Reset the
  // session vector + cursor + tallies so a fresh session can be started, and
  // recompute deck stats so any grading/suspending done this session is reflected.
  // cardStyle is kept (it is the overview's picker state).
  session.clear();
  cursor = 0;
  reviewed = correct = mastered = suspended = 0;
  suspendedMode = false;
  stats = FlashcardDeck::computeStats(cachePath, today);
  phase = Phase::Overview;
  requestUpdate();
}

void FlashcardReviewActivity::promptLeaveReview() {
  // Back is the same button that leaves every other screen, so it is easy to hit by reflex --
  // and leaving is not free, because a skip stretches every later review this session. Confirm
  // first, and name the resulting gap so the choice is informed.
  // Grading even one card makes this a PARTIAL review, not a skip: the work was done, the
  // grades are already committed to the deck, and the schedule should not be penalised for it.
  const bool partial = reviewed > 0;
  char body[64];
  snprintf(body, sizeof(body), tr(STR_FC_LEAVE_REVIEW_BODY),
           static_cast<int>(partial ? inlineNextMinutes : inlineSkipMinutes));
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, partial](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // stay in the review, on the same card
          return;
        }
        finishInline(/*skipped=*/!partial);
      },
      renderer, mappedInput, partial ? tr(STR_FC_END_REVIEW_TITLE) : tr(STR_FC_SKIP_REVIEW_TITLE), body,
      /*cancelLabel=*/"", partial ? tr(STR_FC_END_REVIEW_CONFIRM) : tr(STR_SKIP));
}

void FlashcardReviewActivity::promptSuspendToggle() {
  // Capture the word now -- `card` is overwritten as soon as we advance.
  const std::string word = card.word;
  const bool unsuspending = suspendedMode;
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word, unsuspending](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the card, unchanged
          return;
        }
        if (unsuspending) {
          FlashcardDeck::unsuspend(cachePath, word);
        } else {
          FlashcardDeck::suspend(cachePath, word);
        }
        suspended++;
        advanceCard();
      },
      renderer, mappedInput, unsuspending ? tr(STR_FLASHCARD_UNSUSPEND_TITLE) : tr(STR_FLASHCARD_SUSPEND_TITLE), word);
}

void FlashcardReviewActivity::flipToBackFace() {
  // Re-read the association from the deck first. `card` is a resident copy taken by
  // loadCurrentCard(), so it goes stale the moment the definition screen writes a new
  // dictionary onto this card: without this, backing out to the grade prompt and flipping the
  // SAME card again would re-install the old one, and the user would have to leave the card
  // and come back. Also picks up a change that arrived by sync mid-session. One streaming pass,
  // against a startLookup() that already costs far more.
  uint32_t recorded = 0;
  if (FlashcardDeck::cardDict(cachePath, card.word, recorded)) card.dictHash = recorded;
  // Returns false when the card records no dictionary (legacy card, or one synced from a device
  // whose dictionary set differs) or when the recorded one is not installed. Either way we leave
  // the active dictionary in place and look up there — a definition from the wrong dictionary
  // beats no definition at all.
  DictUtils::applyCardDict(card.dictHash);
  controller.startLookup(card.word, /*recordHistory=*/false);
}

void FlashcardReviewActivity::promptDelete() {
  // Capture the word now -- `card` is overwritten as soon as we advance. Delete is
  // irreversible (the deck has no tombstone), so it is gated by a confirmation,
  // matching promptSuspendToggle.
  const std::string word = card.word;
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();  // back to the card, unchanged
          return;
        }
        if (cursor < session.size()) FlashcardDeck::remove(cachePath, word);
        dropCurrentCardFromSession();
      },
      renderer, mappedInput, tr(STR_FLASHCARD_DELETE_TITLE), word);
}

void FlashcardReviewActivity::dropCurrentCardFromSession() {
  if (cursor < session.size()) {
    // Removing the deck row renumbers the newest-first indices held in `session`: every card
    // OLDER than the removed one (a larger newest-first index) shifts down by one. Drop the
    // current entry and fix the survivors so the header count (session.size()) and subsequent
    // loads stay correct -- do NOT advance the cursor; the next card slides into this slot.
    const uint16_t removed = session[cursor];
    session.erase(session.begin() + cursor);
    for (uint16_t& idx : session)
      if (idx > removed) idx--;
  }
  if (cursor >= session.size() || !loadCurrentCard()) {
    // Inline sessions have no summary page -- advanceCard hands the tally to the reader instead
    // (see its isInline() branch), and deleting the last card has to take the same exit or the
    // user is left on a screen this mode never draws.
    if (isInline()) {
      finishInline(/*skipped=*/false);
      return;
    }
    phase = Phase::Summary;
  } else {
    phase = Phase::Front;
  }
  requestUpdate();
}

void FlashcardReviewActivity::onExit() {
  controller.onExit();  // stops+joins the lookup task first: nothing may free fonts under it
  DictUtils::releaseDefinitionFont(renderer);
  Activity::onExit();
}

void FlashcardReviewActivity::onResume() {
  // A definition opened from a card face releases the extra size on its way out, so the
  // next card would draw at the reader's size again. Re-take it (no-op if still resident).
  DictUtils::ensureCardFontResident(renderer);
}

void FlashcardReviewActivity::loop() {
  if (controller.isActive()) {
    switch (controller.handleInput()) {
      case DictionaryLookupController::LookupEvent::FoundDefinition: {
        // Back face = the live definition (never re-recorded into history).
        // Nothrow: ~4.8 KB pushed straight after the lookup's glyph prewarm. See the note at
        // the matching site in DictionaryWordSelectActivity — a bare new aborts the device.
        // On failure fall through to the grade prompt, exactly as the not-found cases below do,
        // so the review session stays usable.
        auto definition = makeUniqueNoThrow<DictionaryDefinitionActivity>(
            renderer, mappedInput, controller.getFoundWord(), controller.getFoundLocation(), true, cachePath,
            controller.getRecordHistory(), controller.getLookupWord(),
            DictionaryLookupController::toHistStatus(controller.getFoundStatus()),
            // The back face is where a card gets thrown away mid-review: it is the one place the
            // definition is in front of the user, so it is where "I don't need this word" lands.
            // The result handler below repairs the session afterwards.
            /*allowCardDelete=*/true);
        if (!definition) {
          LOG_ERR("FCR", "OOM: DictionaryDefinitionActivity");
          phase = Phase::AwaitingGrade;
          requestUpdate();
          break;
        }
        DictUtils::releaseCardFontForDefinition(renderer);
        startActivityForResult(std::move(definition), [this](const ActivityResult&) {
          // The back face may have deleted this card, and FlashcardDeck::remove renumbers the
          // newest-first deck indices held in `session`. This activity was suspended while that
          // happened, so the survivors have to be fixed up here or the next card loaded -- and
          // graded -- would not be the one on screen. cardDict() returns false exactly when the
          // deck holds no line for the word (FlashcardDeck.cpp:1540); a card recording no
          // dictionary still reads as present. flipToBackFace() probes with the same call on the
          // way in, so this costs one more streaming pass of a file we already stream per flip.
          //
          // An unreadable deck file also reads as "gone". Nothing is destroyed by that -- the
          // session just skips a card -- and a deck that cannot be opened has already ended the
          // session in every other respect.
          uint32_t ignored = 0;
          if (!FlashcardDeck::cardDict(cachePath, card.word, ignored)) {
            dropCurrentCardFromSession();
            return;
          }
          phase = Phase::AwaitingGrade;  // definition viewed -> prompt for grade
          requestUpdate();
        });
        break;
      }
      case DictionaryLookupController::LookupEvent::NotFoundDismissedBack:
      case DictionaryLookupController::LookupEvent::NotFoundDismissedDone:
        // No definition to show, but the user has "flipped" -> let them grade.
        phase = Phase::AwaitingGrade;
        requestUpdate();
        break;
      case DictionaryLookupController::LookupEvent::Cancelled:
        requestUpdate();  // flip aborted; stay on the front
        break;
      default:
        break;
    }
    return;
  }

  // The on-screen buttons first: on a touch-only board they are the only route to flip and
  // grade, and they are drawn over the card face this phase is showing.
  if (handleTapBar() || handleStyleTap()) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Inline: Back is the "I'm in a rush" escape hatch -- it drops straight back to the
    // book from any phase, after a confirmation. Cards already graded this session keep
    // their grades and the tally still rides along, so the toast reports the partial pass
    // honestly -- and having graded any card makes this a partial review rather than a skip.
    // (Phase::Summary is unreachable inline -- advanceCard finishes the session instead.)
    if (isInline()) {
      promptLeaveReview();
      return;
    }
    // Back from a card abandons the in-progress session and returns to the deck
    // overview (the flashcard "home" page) rather than exiting to the reader; from
    // the overview/summary Back exits the activity.
    if (phase == Phase::Front || phase == Phase::Revealed || phase == Phase::AwaitingGrade) {
      returnToOverview();
    } else {
      DictUtils::cancelAndFinish(*this);
    }
    return;
  }

  switch (phase) {
    case Phase::Overview:
      // Up/Down toggle the card style (cloze <-> word+context); Left/Right start
      // the session in that style with due-first / shuffled order respectively.
      if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
          mappedInput.wasReleased(MappedInputManager::Button::Down)) {
        cardStyle = (cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE)
                        ? CrossPointSettings::FLASHCARD_STYLE_WORD_CONTEXT
                        : CrossPointSettings::FLASHCARD_STYLE_CLOZE;
        requestUpdate();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        startSession(FlashcardDeck::SessionScope::DueFirst);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        startSession(FlashcardDeck::SessionScope::AllShuffled);
      } else if (stats.suspended > 0 && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        startSession(FlashcardDeck::SessionScope::Suspended);  // review/unsuspend set-aside cards
      }
      break;
    case Phase::Summary:
      // Menu-launched only: an inline session never reaches this phase.
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        setResult(ActivityResult{});
        finish();
      }
      break;
    case Phase::Front:
      // The "prev" side button (PageBack -- follows Side Button Layout + CW swap)
      // sets the card aside (or restores it, in a suspended-review session), after
      // a confirmation prompt. Available on every card face.
      if (mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
        promptSuspendToggle();
      } else if (suspendedMode) {
        // Suspended review: no grading. "next" side button (PageForward) deletes
        // the card, Left/Right page through the set-aside cards, Confirm flips to
        // the definition, "prev" (PageBack, handled above) resumes.
        if (mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
          promptDelete();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
          navigateCard(-1);
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
          navigateCard(+1);
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
          flipToBackFace();
        }
      } else if (cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE) {
        // Cloze hides the word: a front grade first REVEALS the answer (word
        // filled into the excerpt) where the grade can still be re-picked.
        if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
          pendingCorrect = true;
          phase = Phase::Revealed;
          requestUpdate();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
          pendingCorrect = false;
          phase = Phase::Revealed;
          requestUpdate();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
          flipToBackFace();
        }
      } else {
        // Word+context already shows the word: grade directly, no reveal step.
        if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
          gradeAndAdvance(/*correctRecall=*/true);
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
          gradeAndAdvance(/*correctRecall=*/false);
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
          flipToBackFace();
        }
      }
      break;
    case Phase::Revealed:
      // Answer is visible. Confirm is reserved for flip (back-face definition). The
      // two side buttons follow the Side Button Layout + CW swap: "prev" (PageBack)
      // suspends, "next" (PageForward) commits the picked grade and advances.
      // Left/Right re-pick the grade.
      // (suspendedMode never reaches this phase -- it skips the cloze reveal.)
      if (mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
        promptSuspendToggle();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
        gradeAndAdvance(pendingCorrect);  // "next": commit the grade + advance
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        pendingCorrect = true;
        requestUpdate();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        pendingCorrect = false;
        requestUpdate();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        flipToBackFace();
      }
      break;
    case Phase::AwaitingGrade:
      // Back face viewed. The "prev" side button (PageBack) suspends/unsuspends;
      // Confirm re-flips to the definition. In suspendedMode grading is disabled
      // (Left/Right ignored).
      if (mappedInput.wasReleased(MappedInputManager::Button::PageBack)) {
        promptSuspendToggle();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        flipToBackFace();
      } else if (suspendedMode) {
        // Suspended review: "next" (PageForward) deletes; Left/Right page through
        // cards instead of grading.
        if (mappedInput.wasReleased(MappedInputManager::Button::PageForward)) {
          promptDelete();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
          navigateCard(-1);
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
          navigateCard(+1);
        }
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        gradeAndAdvance(/*correctRecall=*/true);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        gradeAndAdvance(/*correctRecall=*/false);
      }
      break;
  }
}

void FlashcardReviewActivity::displayList() {
  const auto o = renderer.getOrientation();
  const bool landscape =
      o == GfxRenderer::Orientation::LandscapeClockwise || o == GfxRenderer::Orientation::LandscapeCounterClockwise;
  HalDisplay::RefreshMode mode = HalDisplay::FAST_REFRESH;
  if (landscape && --pagesUntilFullRefresh <= 0) {
    mode = HalDisplay::HALF_REFRESH;
    pagesUntilFullRefresh = std::max(1, SETTINGS.getRefreshFrequency());
  }
  renderer.displayBuffer(mode);
}

void FlashcardReviewActivity::render(RenderLock&&) {
  renderer.clearScreen();
  if (controller.render()) return;

  const auto& metrics = UITheme::getInstance().getMetrics();

  const int sessionTotal = static_cast<int>(session.size());
  const int pos = std::min(static_cast<int>(cursor) + 1, std::max(1, sessionTotal));
  char titleBuf[64];
  if (phase == Phase::Front || phase == Phase::Revealed || phase == Phase::AwaitingGrade) {
    snprintf(titleBuf, sizeof(titleBuf), "%s  %d/%d", tr(STR_FLASHCARDS_REVIEW), pos, sessionTotal);
  } else if (phase == Phase::Summary) {
    snprintf(titleBuf, sizeof(titleBuf), "%s (%d)", tr(STR_FLASHCARDS_REVIEW), stats.total);
  } else {
    // The overview's status pill carries the deck size.
    snprintf(titleBuf, sizeof(titleBuf), "%s", tr(STR_FLASHCARDS_REVIEW));
  }
  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer), titleBuf);

  // Everything below lays out across the area the button hints leave free, which is a side
  // column in landscape; the render* helpers read it from here.
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  contentArea_ = TapBarRect{safeArea.x, safeArea.y, safeArea.width, safeArea.height};
  const int contentTop = contentTopY();
  // The card face stops above the on-screen buttons where there are any; with none (button
  // boards) this is the hint strip's top edge, exactly as before.
  const TapBarRect bar = tapBarRect();
  const int contentBottom = bar.height > 0 ? bar.y - metrics.verticalSpacing : contentArea_.y + contentArea_.height;

  if (stats.total == 0) {
    const int midY = contentTop + (contentBottom - contentTop) / 2;
    UITheme::drawCenteredText(renderer, asRect(contentArea_), UI_10_FONT_ID, midY, tr(STR_FLASHCARDS_EMPTY));
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    displayList();
    return;
  }

  switch (phase) {
    case Phase::Overview:
      renderOverview(contentTop, contentBottom, contentArea_.width);
      break;
    case Phase::Front:
      renderFront(contentTop, contentBottom, contentArea_.width);
      break;
    case Phase::Revealed:
      renderRevealed(contentTop, contentBottom, contentArea_.width);
      break;
    case Phase::AwaitingGrade:
      renderAwaitingGrade(contentTop, contentBottom, contentArea_.width);
      break;
    case Phase::Summary:
      renderSummary(contentTop, contentBottom, contentArea_.width);
      break;
  }
  drawTapBar(tapPress_.pressed());
  displayList();
}

int FlashcardReviewActivity::contentTopY() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  return UITheme::getInstance().getScreenSafeArea(renderer, true, false).y + metrics.topPadding + metrics.headerHeight +
         metrics.verticalSpacing;
}

int FlashcardReviewActivity::styleRowHeight() const { return renderer.getLineHeight(UI_10_FONT_ID) + 16; }

int FlashcardReviewActivity::buildTapActions(Tap* actions, const char** labels) {
  if (!tapBar || stats.total == 0) return 0;
  int count = 0;
  const auto add = [&](const Tap action, const char* label) {
    if (count >= MAX_TAP_ACTIONS) return;
    actions[count] = action;
    labels[count] = label;
    ++count;
  };
  switch (phase) {
    case Phase::Overview:
      // Hint-strip order again: the set-aside pass is the Confirm slot, ahead of the two
      // scope choices on Left and Right.
      if (stats.suspended > 0) {
        snprintf(tapSuspendLabel, sizeof(tapSuspendLabel), "%s (%d)", tr(STR_FLASHCARD_SCOPE_SUSPENDED),
                 stats.suspended);
        add(Tap::StartSuspended, tapSuspendLabel);
      }
      add(Tap::StartDue, tr(STR_FLASHCARD_SCOPE_DUE_FIRST));
      add(Tap::StartShuffled, tr(STR_FLASHCARD_SCOPE_ALL_SHUFFLED));
      break;
    case Phase::Summary:
      add(Tap::Done, tr(STR_DONE));
      break;
    case Phase::Revealed:
      // The answer is up and the grade is picked: Got it / Missed re-pick it. "Next" commits
      // and advances -- on the X3 that is the "next" side button, clued in the corner by
      // drawSuspendHint; touch gets a button for it because a finger has nothing else to
      // press. It goes last, after the three the hint strip carries.
      add(Tap::Flip, tr(STR_FLASHCARD_FLIP));
      add(Tap::Pass, tr(STR_FLASHCARD_PASS));
      add(Tap::Fail, tr(STR_FLASHCARD_FAIL));
      add(Tap::Commit, tr(STR_FLASHCARD_NEXT));
      break;
    case Phase::Front:
    case Phase::AwaitingGrade:
      add(Tap::Flip, tr(STR_FLASHCARD_FLIP));
      if (suspendedMode) {
        // No grading in a set-aside pass: the pair browses it instead. Restore and delete
        // stay on the side buttons, which every touch board has (drawSuspendHint clues them).
        add(Tap::Prev, tr(STR_FLASHCARD_PREV));
        add(Tap::Next, tr(STR_FLASHCARD_NEXT));
      } else {
        add(Tap::Pass, tr(STR_FLASHCARD_PASS));
        add(Tap::Fail, tr(STR_FLASHCARD_FAIL));
      }
      break;
  }
  return count;
}

FlashcardReviewActivity::TapBarRect FlashcardReviewActivity::tapBarRect() const {
  if (!tapBar) return TapBarRect{};
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int height = renderer.getLineHeight(UI_10_FONT_ID) + TAP_BUTTON_PADDING_Y * 2;
  const int inset = metrics.contentSidePadding;
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int y = safe.y + safe.height - metrics.verticalSpacing - height;
  return TapBarRect{safe.x + inset, y, safe.width - inset * 2, height};
}

void FlashcardReviewActivity::drawTapBar(const int filledIdx) {
  Tap actions[MAX_TAP_ACTIONS];
  const char* labels[MAX_TAP_ACTIONS];
  const int count = buildTapActions(actions, labels);
  if (count <= 0) return;
  const TapBarRect bar = tapBarRect();
  const int step = bar.width / count;
  const int width = step - TAP_BUTTON_GAP;
  // With cards due, Due 1st is the expected tap: a heavier outline marks it. Fill stays
  // reserved for press feedback.
  const bool markDue = phase == Phase::Overview && clockOk && stats.due > 0;
  const int radius = UITheme::getInstance().getMetrics().controlRadius;
  for (int i = 0; i < count; ++i) {
    const int x = bar.x + step * i;
    TouchActionBar::drawButton(renderer, UI_10_FONT_ID, x, bar.y, width, bar.height, labels[i], i == filledIdx);
    if (markDue && actions[i] == Tap::StartDue && i != filledIdx) {
      if (radius > 0) {
        renderer.drawRoundedRect(x, bar.y, width, bar.height, 3, radius, true);
      } else {
        renderer.drawRect(x, bar.y, width, bar.height, 3, true);
      }
    }
  }
}

void FlashcardReviewActivity::paintTapBar(const int filledIdx) {
  const TapBarRect bar = tapBarRect();
  RenderLock lock;
  drawTapBar(filledIdx);
  renderer.displayWindowRegion(bar.x, bar.y, bar.width, bar.height);
}

bool FlashcardReviewActivity::handleTapBar() {
  Tap actions[MAX_TAP_ACTIONS];
  const char* labels[MAX_TAP_ACTIONS];
  const int count = buildTapActions(actions, labels);
  if (count <= 0) return false;
  const TapBarRect bar = tapBarRect();
  // The gap between two buttons belongs to neither, so a tap there does nothing rather than
  // grading a card.
  const ButtonRow row{bar.x, bar.y, bar.width, bar.height, count, TAP_BUTTON_GAP};
  const ButtonPress::Result r = tapPress_.poll(mappedInput, &ButtonRow::hit, &row);
  switch (r.event) {
    case ButtonPress::Event::Pressed:
      paintTapBar(r.index);
      return true;
    case ButtonPress::Event::Released:
      paintTapBar(-1);
      return false;
    case ButtonPress::Event::None:
      return false;
    case ButtonPress::Event::Tapped:
      break;
  }
  if (!r.shownPressed) paintTapBar(r.index);
  const size_t cursorBefore = cursor;
  runTapAction(actions[r.index]);
  // Prev/Next at the session's ends change nothing and paint nothing: repaint to clear the fill.
  if ((actions[r.index] == Tap::Prev || actions[r.index] == Tap::Next) && cursor == cursorBefore) requestUpdate();
  return true;
}

bool FlashcardReviewActivity::handleStyleTap() {
  if (!tapBar || phase != Phase::Overview || stats.total == 0) return false;
  // The style toggle renderOverview draws at the top of the content band, grown a little
  // toward a finger; the status pill below is two spacings away.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int left = safe.x + metrics.contentSidePadding;
  const int halfWidth = (safe.width - 2 * metrics.contentSidePadding) / 2;
  const int boxTop = contentTopY();
  const int boxHeight = styleRowHeight();
  constexpr int GROW = 4;
  int column = 0;
  if (mappedInput.colTouch(column, left, halfWidth, 2, boxTop - GROW, boxTop + boxHeight + GROW) !=
      MappedInputManager::RowTouch::Tap) {
    return false;
  }
  const uint8_t picked = column == 0 ? static_cast<uint8_t>(CrossPointSettings::FLASHCARD_STYLE_CLOZE)
                                     : static_cast<uint8_t>(CrossPointSettings::FLASHCARD_STYLE_WORD_CONTEXT);
  if (picked != cardStyle) {
    cardStyle = picked;
    requestUpdate();
  }
  return true;
}

void FlashcardReviewActivity::runTapAction(const Tap action) {
  switch (action) {
    case Tap::StartDue:
      startSession(FlashcardDeck::SessionScope::DueFirst);
      break;
    case Tap::StartShuffled:
      startSession(FlashcardDeck::SessionScope::AllShuffled);
      break;
    case Tap::StartSuspended:
      startSession(FlashcardDeck::SessionScope::Suspended);
      break;
    case Tap::Done:
      setResult(ActivityResult{});
      finish();
      break;
    case Tap::Flip:
      flipToBackFace();
      break;
    case Tap::Prev:
      navigateCard(-1);
      break;
    case Tap::Next:
      navigateCard(+1);
      break;
    case Tap::Commit:
      gradeAndAdvance(pendingCorrect);
      break;
    case Tap::Pass:
    case Tap::Fail: {
      const bool correct = action == Tap::Pass;
      if (phase == Phase::Revealed) {
        // Re-pick, exactly like Left/Right here: the commit is the separate "Next" button.
        pendingCorrect = correct;
        requestUpdate();
      } else if (phase == Phase::Front && cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE) {
        // Cloze hides the word, so a front grade reveals the answer first and stays re-pickable.
        pendingCorrect = correct;
        phase = Phase::Revealed;
        requestUpdate();
      } else {
        gradeAndAdvance(correct);
      }
      break;
    }
    case Tap::None:
      break;
  }
}

void FlashcardReviewActivity::renderOverview(int contentTop, int contentBottom, int pageWidth) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int left = contentArea_.x + metrics.contentSidePadding;
  const int right = contentArea_.x + pageWidth - metrics.contentSidePadding;
  const int innerW = right - left;
  const int radius = metrics.controlRadius;
  const int gap = metrics.verticalSpacing;
  const int lh = renderer.getLineHeight(UI_10_FONT_ID);
  const int smallLh = renderer.getLineHeight(SMALL_FONT_ID);

  int y = contentTop;

  // Card-style toggle: one rounded outline, the active half filled. Up/Down or a tap toggles it.
  {
    const bool clozeSel = cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE;
    const int segH = styleRowHeight();
    const int halfW = innerW / 2;
    const int selX = clozeSel ? left : left + halfW;
    const int selW = clozeSel ? halfW : innerW - halfW;
    if (radius > 0) {
      renderer.fillRoundedRect(selX, y, selW, segH, radius, clozeSel, !clozeSel, clozeSel, !clozeSel, Color::Black);
      renderer.drawRoundedRect(left, y, innerW, segH, 1, radius, true);
    } else {
      renderer.fillRect(selX, y, selW, segH, true);
      renderer.drawRect(left, y, innerW, segH, true);
    }
    const int textY = y + (segH - lh) / 2;
    const char* opts[2] = {tr(STR_FLASHCARD_STYLE_CLOZE), tr(STR_FLASHCARD_STYLE_WORD_CONTEXT)};
    for (int i = 0; i < 2; i++) {
      const int bx = i == 0 ? left : left + halfW;
      const int bw = i == 0 ? halfW : innerW - halfW;
      const bool sel = (i == 0) == clozeSel;
      renderer.drawText(UI_10_FONT_ID, bx + (bw - renderer.getTextWidth(UI_10_FONT_ID, opts[i])) / 2, textY, opts[i],
                        !sel);
    }
    y += segH + gap * 2;
  }

  // Status pill: filled when there is something to do now, outlined otherwise. Without a
  // clock there is no schedule (grade() refuses to write, buildSession drops the due
  // filter), so the pill says that instead of a due count that would mean nothing.
  {
    char main[72];
    char pill[96];
    bool filled = false;
    if (!clockOk) {
      snprintf(main, sizeof(main), "%s", tr(STR_FLASHCARD_NO_CLOCK));
    } else if (stats.due > 0) {
      snprintf(main, sizeof(main), tr(STR_FC_PILL_DUE), stats.due, stats.total);
      filled = true;
    } else if (stats.nextDueDay > today) {
      const int days = static_cast<int>(stats.nextDueDay - today);
      if (days == 1) {
        snprintf(main, sizeof(main), tr(STR_FC_PILL_NEXT_TOMORROW), stats.total);
      } else {
        snprintf(main, sizeof(main), tr(STR_FC_PILL_NEXT_DAYS), days, stats.total);
      }
    } else {
      snprintf(main, sizeof(main), tr(STR_FC_PILL_NONE), stats.total);
    }
    if (stats.suspended > 0) {
      snprintf(pill, sizeof(pill), tr(STR_FC_PILL_ASIDE), main, stats.suspended);
    } else {
      snprintf(pill, sizeof(pill), "%s", main);
    }

    constexpr int PILL_PAD_X = 16;
    constexpr int PILL_PAD_Y = 6;
    const int pillH = lh + PILL_PAD_Y * 2;
    const int textW = renderer.getTextWidth(UI_10_FONT_ID, pill);
    const int pillW = std::min(innerW, textW + PILL_PAD_X * 2);
    const int pillX = left + (innerW - pillW) / 2;
    const int pillR = radius > 0 ? pillH / 2 : 0;
    if (filled) {
      if (pillR > 0) {
        renderer.fillRoundedRect(pillX, y, pillW, pillH, pillR, Color::Black);
      } else {
        renderer.fillRect(pillX, y, pillW, pillH, true);
      }
    } else if (pillR > 0) {
      renderer.drawRoundedRect(pillX, y, pillW, pillH, 1, pillR, true);
    } else {
      renderer.drawRect(pillX, y, pillW, pillH, true);
    }
    const int textX = pillX + std::max(PILL_PAD_X, (pillW - textW) / 2);
    renderer.drawText(UI_10_FONT_ID, textX, y + PILL_PAD_Y, pill, !filled);
    y += pillH + gap;
    if (!clockOk) {
      UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, tr(STR_FLASHCARD_NO_CLOCK_HINT));
      y += smallLh;
    }
    y += gap;
  }

  // Bottom-up: the progress row sits on contentBottom, the bar labels above it, and the
  // bar chart takes whatever height is left between the pill and the labels.
  const int progY = contentBottom - lh - gap;
  const int labY = progY - gap * 2 - smallLh;
  const int baseY = labY - 4;

  // Leitner distribution: one bar per stage -- New (box 0), the boxes up to TOP_BOX, then
  // Mastered. Cards march rightward as they are promoted, so progress shows long before
  // anything graduates. Square-root scaling keeps a 500-card New bar from flattening a
  // 3-card neighbour to nothing; any non-zero bar is at least one text line tall.
  constexpr int CELLS = FlashcardDeck::TOP_BOX + 2;
  static_assert(CELLS == 4, "bar labels assume New, two boxes, Mastered");
  int counts[CELLS] = {};
  for (int b = 0; b <= FlashcardDeck::TOP_BOX; b++) counts[b] = stats.boxHist[b];
  counts[CELLS - 1] = stats.mastered;
  int maxCount = 0;
  for (const int c : counts) maxCount = std::max(maxCount, c);

  const int cellW = innerW / CELLS;
  const int barW = cellW * 3 / 5;
  const int maxBarH = std::max(lh, baseY - y - lh - 4);
  const int minBarH = std::min(lh, maxBarH);
  const float maxRoot = maxCount > 0 ? sqrtf(static_cast<float>(maxCount)) : 1.0f;
  const char* labels[CELLS] = {tr(STR_FLASHCARD_STAT_NEW), tr(STR_FC_BOX_LEARNING), tr(STR_FC_BOX_FAMILIAR),
                               tr(STR_FLASHCARD_SUMMARY_MASTERED)};
  for (int i = 0; i < CELLS; i++) {
    const int cellX = left + i * cellW;
    int h = 0;
    if (counts[i] > 0) {
      h = minBarH + static_cast<int>((maxBarH - minBarH) * sqrtf(static_cast<float>(counts[i])) / maxRoot);
      BaseTheme::fillChartBar(renderer, cellX + (cellW - barW) / 2, baseY - h, barW, h);
    }
    char c[8];
    snprintf(c, sizeof(c), "%d", counts[i]);
    renderer.drawText(UI_10_FONT_ID, cellX + (cellW - renderer.getTextWidth(UI_10_FONT_ID, c)) / 2, baseY - h - lh - 2,
                      c, true);

    const char* label = labels[i];
    if (renderer.getTextWidth(SMALL_FONT_ID, label) > cellW - 4) {
      // Only a long translation lands here; the std::string is a one-off per render.
      const std::string cut = renderer.truncatedText(SMALL_FONT_ID, label, cellW - 4);
      renderer.drawText(SMALL_FONT_ID, cellX + (cellW - renderer.getTextWidth(SMALL_FONT_ID, cut.c_str())) / 2, labY,
                        cut.c_str(), true);
    } else {
      renderer.drawText(SMALL_FONT_ID, cellX + (cellW - renderer.getTextWidth(SMALL_FONT_ID, label)) / 2, labY, label,
                        true);
    }
  }
  renderer.fillRect(left, baseY, innerW, 2, true);

  // Weighted learning progress: every card contributes its box position (box b of
  // TOP_BOX+1, Mastered = full), so it advances on each promotion rather than only on
  // graduation. The denominator is the active deck (suspended cards excluded).
  constexpr long FULL = FlashcardDeck::TOP_BOX + 1L;
  int active = stats.mastered;
  long weighted = stats.mastered * FULL;
  for (int b = 0; b <= FlashcardDeck::TOP_BOX; b++) {
    active += stats.boxHist[b];
    weighted += static_cast<long>(stats.boxHist[b]) * b;
  }
  const int pct = active > 0 ? static_cast<int>(weighted * 100 / (active * FULL)) : 0;
  char pctBuf[40];
  snprintf(pctBuf, sizeof(pctBuf), tr(STR_FC_LEARNED_PCT), pct);
  const int pctW = renderer.getTextWidth(UI_10_FONT_ID, pctBuf);
  renderer.drawText(UI_10_FONT_ID, right - pctW, progY, pctBuf, true);
  const int barMaxW = std::max(1, right - pctW - 12 - left);
  const int barH = std::max(6, lh / 2);
  const int barY = progY + (lh - barH) / 2;
  BaseTheme::drawProgressTrack(renderer, Rect{left, barY, barMaxW, barH}, pct);

  // Session order: Left = due-first, Right = shuffled. When cards are set aside, Confirm
  // enters the suspended-review (unsuspend) pass; the pill carries their count.
  const auto hints = mappedInput.mapLabels(tr(STR_BACK), stats.suspended > 0 ? tr(STR_FLASHCARD_SCOPE_SUSPENDED) : "",
                                           tr(STR_FLASHCARD_SCOPE_DUE_FIRST), tr(STR_FLASHCARD_SCOPE_ALL_SHUFFLED));
  GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
}

void FlashcardReviewActivity::renderFront(int contentTop, int contentBottom, int pageWidth) {
  // Word+context shows the word; cloze hides it (masked excerpt + blank header).
  // Suspended review always shows the word (recall isn't being tested).
  const bool showWord = suspendedMode || cardStyle != CrossPointSettings::FLASHCARD_STYLE_CLOZE;
  FlashcardCardFace::render(renderer, contentTop, contentBottom, contentArea_.x, pageWidth, card.word, card.excerpt,
                            card.chapter, showWord, card.count);
  drawSuspendHint(contentTop, contentBottom);

  // Suspended review: flip (read definition) + Prev/Next browsing + resume (Up).
  // Normal review: flip on Confirm; pass/fail always available without flipping.
  const auto labels =
      suspendedMode
          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), tr(STR_FLASHCARD_PREV), tr(STR_FLASHCARD_NEXT))
          : mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), tr(STR_FLASHCARD_PASS), tr(STR_FLASHCARD_FAIL));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FlashcardReviewActivity::renderRevealed(int contentTop, int contentBottom, int pageWidth) {
  const auto& metrics = UITheme::getInstance().getMetrics();

  // Reveal in place: same layout as the cloze front, but the word now shows (bold
  // header + filled, underlined in the excerpt) -- the only change is the blank
  // resolving, no vertical jump.
  FlashcardCardFace::render(renderer, contentTop, contentBottom, contentArea_.x, pageWidth, card.word, card.excerpt,
                            card.chapter,
                            /*showWord=*/true, card.count);
  drawSuspendHint(contentTop, contentBottom, /*showNextHint=*/true);

  // Live grade pick as a small footer line (above the chapter footer / hints) so it
  // never displaces the excerpt.
  char pick[48];
  snprintf(pick, sizeof(pick), "%s", pendingCorrect ? tr(STR_FLASHCARD_PASS) : tr(STR_FLASHCARD_FAIL));
  // Same size as the "next" side-button clue (SMALL_FONT_ID) drawn by drawSuspendHint.
  UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, contentBottom - metrics.listRowHeight * 2,
                            pick, true, EpdFontFamily::ITALIC);

  // Left/Right re-pick the grade; Confirm flips to the definition. "Next" (commit +
  // advance) is the Down side button, clued top-right by drawSuspendHint above.
  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), tr(STR_FLASHCARD_PASS), tr(STR_FLASHCARD_FAIL));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FlashcardReviewActivity::drawSuspendHint(int contentTop, int contentBottom, bool showNextHint) {
  // Small, plain side-button clues placed at the physical position of the button
  // they label, so each clue sits next to the button that triggers it. Suspend is
  // the "prev" (PageBack) button, Next the "next" (PageForward) button; which
  // physical button is which folds in the Side Button Layout + CW swap via
  // usesUpButton(). Boards arrange their side buttons differently:
  //   edge buttons (X3, X4 Pro): one per screen edge -> UP=top-left, DOWN=top-right
  //   off-screen rocker (X4):    stacked on the right -> UP=top-right, DOWN=bottom-right
  // hasEdgeSideButtons(), NOT deviceIsX4(): that is a RUNTIME X3/X4 probe which reports X4
  // on every non-C3 board, the X4 Pro included (HalGPIO::begin) -- so the X4 Pro was being
  // clued as a rocker. It has the X3's layout, and BaseTheme::drawSideButtonHints already
  // splits on exactly this predicate.
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int leftX = contentArea_.x + metrics.contentSidePadding;
  const bool stackedSideButtons = !gpio.hasEdgeSideButtons();
  // On a rocker board the DOWN-button clue sits at the bottom-right, aligned to the centered
  // "Missed / Got it" grade line (renderRevealed draws it at this same row). That
  // row is one above the chapter footer (contentBottom - listRowHeight), so the clue
  // never overlaps / cuts the chapter title.
  const int bottomY = contentBottom - metrics.listRowHeight * 2;
  auto place = [&](const char* text, bool isUpButton) {
    int x, ypos;
    if (stackedSideButtons) {
      x = contentArea_.x + contentArea_.width - metrics.contentSidePadding - renderer.getTextWidth(SMALL_FONT_ID, text);
      ypos = isUpButton ? contentTop : bottomY;
    } else {
      ypos = contentTop;
      x = isUpButton ? leftX
                     : contentArea_.x + contentArea_.width - metrics.contentSidePadding -
                           renderer.getTextWidth(SMALL_FONT_ID, text);
    }
    renderer.drawText(SMALL_FONT_ID, x, ypos, text, true);
  };
  const char* hint = suspendedMode ? tr(STR_FLASHCARD_UNSUSPEND_HINT) : tr(STR_FLASHCARD_SUSPEND_HINT);
  place(hint, mappedInput.usesUpButton(MappedInputManager::Button::PageBack));
  if (suspendedMode) {
    // "next" side button deletes in suspended review (it never advances/grades).
    place(tr(STR_FLASHCARD_DELETE_HINT), mappedInput.usesUpButton(MappedInputManager::Button::PageForward));
  } else if (showNextHint) {
    place(tr(STR_FLASHCARD_NEXT_HINT), mappedInput.usesUpButton(MappedInputManager::Button::PageForward));
  }
}

void FlashcardReviewActivity::renderAwaitingGrade(int contentTop, int contentBottom, int pageWidth) {
  // Back face viewed: same revealed card face (word shown, underlined in context).
  FlashcardCardFace::render(renderer, contentTop, contentBottom, contentArea_.x, pageWidth, card.word, card.excerpt,
                            card.chapter,
                            /*showWord=*/true, card.count);
  drawSuspendHint(contentTop, contentBottom);

  // Left = pass, Right = fail; Confirm re-flips. Suspended review swaps grading
  // for Prev/Next browsing.
  const auto labels =
      suspendedMode
          ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), tr(STR_FLASHCARD_PREV), tr(STR_FLASHCARD_NEXT))
          : mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), tr(STR_FLASHCARD_PASS), tr(STR_FLASHCARD_FAIL));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FlashcardReviewActivity::renderSummary(int contentTop, int contentBottom, int pageWidth) {
  const auto& metrics = UITheme::getInstance().getMetrics();

  int y = contentTop + metrics.listRowHeight;
  char buf[64];
  UITheme::drawCenteredText(renderer, asRect(contentArea_), NOTOSANS_16_FONT_ID, y, tr(STR_FLASHCARD_SUMMARY_TITLE),
                            true, EpdFontFamily::BOLD);
  y += metrics.listRowHeight * 2;

  const int statFontId = uiScaleSpec().bodyFontId;
  if (suspendedMode) {
    // Suspended review has no grading tally -- only the restored count is meaningful.
    snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_UNSUSPENDED), suspended);
    UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
  } else {
    snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_REVIEWED), reviewed);
    UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
    y += metrics.listRowHeight;
    snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_CORRECT), correct);
    UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
    y += metrics.listRowHeight;
    snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_MASTERED), mastered);
    UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
    if (suspended > 0) {
      y += metrics.listRowHeight;
      snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_SUSPENDED), suspended);
      UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
    }
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
