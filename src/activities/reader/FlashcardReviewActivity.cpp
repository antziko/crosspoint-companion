#include "FlashcardReviewActivity.h"

#include <Arduino.h>  // millis()
#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

#include "DictionaryDefinitionActivity.h"
#include "FlashcardListActivity.h"
#include "MappedInputManager.h"
#include "ReaderSettingsIO.h"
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

// Two white zig-zags across the top of a bar that was cut to fit.
void drawBarCut(const GfxRenderer& renderer, const int x, const int top, const int w, const int h) {
  constexpr int TOOTH = 8;  // zig-zag period, px
  for (int line = 0; line < 2; line++) {
    const int cy = top + h / 6 + line * 6;
    for (int zx = x; zx < x + w; zx += TOOTH) {
      const int mid = std::min(zx + TOOTH / 2, x + w);
      const int end = std::min(zx + TOOTH, x + w);
      renderer.drawLine(zx, cy, mid, cy + 3, 2, false);
      renderer.drawLine(mid, cy + 3, end, cy, 2, false);
    }
  }
}

// The overview's Mastered bar: one segment per mastered step stacked bottom-up, light grey to
// black as words settle, each segment's share of the bar its share of the cards (any non-empty
// one at least a few px), with white gaps between. `cut`: the bar was cut to fit, so two white
// zig-zags cross it near the top.
void drawMasteredBar(const GfxRenderer& renderer, const int x, const int top, const int w, const int h,
                     const int (&steps)[FlashcardDeck::MASTERED_STEPS], const bool cut) {
  constexpr int GAP = 2;
  constexpr int MIN_SEGMENT = 4;
  static constexpr Color SHADES[FlashcardDeck::MASTERED_STEPS] = {Color::LightGray, Color::DarkGray, Color::Black};
  int total = 0, filled = 0, topStep = -1;
  for (int k = 0; k < FlashcardDeck::MASTERED_STEPS; k++) {
    total += steps[k];
    if (steps[k] > 0) {
      filled++;
      topStep = k;
    }
  }
  if (total <= 0 || w <= 0 || h <= 0) return;
  const int avail = std::max(filled, h - GAP * (filled - 1));
  const int radius = std::min({UITheme::getInstance().getMetrics().controlRadius, w / 2, h});
  int bottom = top + h;
  int used = 0;
  for (int k = 0; k <= topStep; k++) {
    if (steps[k] <= 0) continue;
    const int segment = k == topStep ? std::max(1, avail - used)
                                     : std::min(avail - used, std::max(MIN_SEGMENT, avail * steps[k] / total));
    used += segment;
    const int y = bottom - segment;
    if (k == topStep && radius > 0) {
      renderer.fillRoundedRect(x, y, w, segment, radius, true, true, false, false, SHADES[k]);
    } else if (SHADES[k] == Color::Black) {
      renderer.fillRect(x, y, w, segment, true);
    } else {
      renderer.fillRectDither(x, y, w, segment, SHADES[k]);
    }
    bottom = y - GAP;
  }
  if (cut) drawBarCut(renderer, x, top, w, h);
}

}  // namespace

void FlashcardReviewActivity::onEnter() {
  Activity::onEnter();

  // Card faces render through getDefinitionFontId() (FlashcardCardFace.cpp:198), so the
  // dictionary's size needs the same font residency the definition viewer arranges.
  DictUtils::ensureCardFontResident(renderer);

  // Resolve today in the user's local calendar day (same convention as reading
  // stats). Without a clock today stays 0: every card is ready and nothing is saved.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  clockOk = halClock.isAvailable() && halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute);
  today = clockOk ? readingHistoryDayIndex(year, month, day) : 0;

  refreshStats();
  // Touch boards draw no button-hint strip (BaseTheme::drawButtonHints returns early), so
  // the card's actions get on-screen buttons of their own.
  tapBar = mappedInput.hasTouch();
  cardStyle = SETTINGS.getCardStyle();  // start from the remembered defaults (the book's, if it has one)
  sizeIdx = SETTINGS.flashcardSessionSizeIdx < std::size(CrossPointSettings::FC_SESSION_SIZES)
                ? SETTINGS.flashcardSessionSizeIdx
                : 1;
  phase = Phase::Overview;

  if (isInline()) {
    // Inline mode interrupts a page turn, so the overview would be a wasted refresh on a
    // screen the user did not ask for: go straight to the first card in the remembered
    // style. startSession leaves phase at Overview if nothing is ready, which the reader's
    // hasReadyCards() gate makes unreachable in practice; bail out to the book rather than
    // stranding the user on an overview they never navigated to.
    startSession(/*aside=*/false);
    if (phase == Phase::Overview) finishInline(/*skipped=*/false);
    return;
  }
  if (startOnEnter_ && sessionAvailable()) {
    startSession(/*aside=*/false);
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

void FlashcardReviewActivity::startSession(const bool aside) {
  // A set-aside pass is a transient mode, never the remembered default.
  suspendedMode = aside;
  // A book with its own card type keeps the pick in its settings file (the open book is this deck's).
  auto ov = SETTINGS.getReaderOverride();
  const bool bookStyle = ov.active && ov.cardStyle != CrossPointSettings::ReaderOverride::CARD_STYLE_GLOBAL;
  if (!aside && !isInline() && bookStyle && ov.cardStyle != cardStyle) {
    ov.cardStyle = cardStyle;
    SETTINGS.setReaderOverride(ov);
    if (!ReaderSettingsIO::write(cachePath, ov)) LOG_ERR("FCR", "Failed to save the book's card type");
  }
  if (!aside && !isInline() &&
      (SETTINGS.flashcardSessionSizeIdx != sizeIdx || (!bookStyle && SETTINGS.flashcardCardStyle != cardStyle))) {
    // One SD write, only when a pick changed (rule 8).
    SETTINGS.flashcardSessionSizeIdx = sizeIdx;
    if (!bookStyle) SETTINGS.flashcardCardStyle = cardStyle;
    SETTINGS.saveToFile();
  }
  buildAndShuffleSession(aside);
  if (!session.empty() && loadCurrentCard()) {
    phase = Phase::Front;
  }
  requestUpdate();
}

bool FlashcardReviewActivity::sessionAvailable() const {
  if (stats.ready > 0) return true;
  return FlashcardDeck::newWordQuota(CrossPointSettings::FC_SESSION_SIZES[sizeIdx],
                                     stats.boxHist[FlashcardDeck::LEARNING_BOX], stats.inboxReady,
                                     SETTINGS.flashcardLearningLimit()) > 0;
}

void FlashcardReviewActivity::stepSize(const int delta) {
  if (!overviewActionEnabled(delta < 0 ? Tap::SizeDown : Tap::SizeUp)) {
    requestUpdate();  // clears a press fill
    return;
  }
  const int next = static_cast<int>(sizeIdx) + delta;
  if (next >= 0 && next < static_cast<int>(std::size(CrossPointSettings::FC_SESSION_SIZES))) {
    sizeIdx = static_cast<uint8_t>(next);
  }
  requestUpdate();  // also clears a press fill at either end
}

bool FlashcardReviewActivity::overviewActionEnabled(const Tap action) const {
  switch (action) {
    // The stepper only matters for a session that can start.
    case Tap::SizeDown:
      return sizeIdx > 0 && sessionAvailable();
    case Tap::SizeUp:
      return sizeIdx + 1 < std::size(CrossPointSettings::FC_SESSION_SIZES) && sessionAvailable();
    case Tap::Start:
      return sessionAvailable();
    case Tap::StartSuspended:
      return stats.suspended > 0;
    case Tap::AddMore:
      return extraCount > 0;
    default:
      return true;
  }
}

const char* FlashcardReviewActivity::formatStartLabel() {
  snprintf(startLabel, sizeof(startLabel), "%s \xC2\xB7 %d", tr(STR_FC_START),
           static_cast<int>(CrossPointSettings::FC_SESSION_SIZES[sizeIdx]));
  return startLabel;
}

void FlashcardReviewActivity::boxName(const uint8_t box, char* out, const size_t outSize) {
  if (FlashcardDeck::isMastered(box)) {
    snprintf(out, outSize, "%s %d", tr(STR_FC_BOX_MASTERED), box - FlashcardDeck::MASTERED_BOX + 1);
  } else if (box == FlashcardDeck::LEARNING_BOX) {
    snprintf(out, outSize, "%s", tr(STR_FC_BOX_LEARNING));
  } else if (box == FlashcardDeck::FAMILIAR_BOX) {
    snprintf(out, outSize, "%s", tr(STR_FC_BOX_FAMILIAR));
  } else {
    snprintf(out, outSize, "%s", tr(STR_FC_BOX_INBOX));
  }
}

void FlashcardReviewActivity::noteMissed(const std::string& word) {
  if (missedFull) return;
  const size_t used = strlen(missedWords);
  const size_t need = word.size() + (used > 0 ? 2 : 0);
  constexpr size_t ELLIPSIS = 4;  // ", …" is 5 bytes; keep room for "…" + NUL
  if (used + need + ELLIPSIS >= sizeof(missedWords)) {
    snprintf(missedWords + used, sizeof(missedWords) - used, "%s\xE2\x80\xA6", used > 0 ? " " : "");
    missedFull = true;
    return;
  }
  snprintf(missedWords + used, sizeof(missedWords) - used, "%s%s", used > 0 ? ", " : "", word.c_str());
}

void FlashcardReviewActivity::buildAndShuffleSession(const bool aside) {
  uint16_t buf[ASIDE_CAP];
  static_assert(ASIDE_CAP >= FlashcardDeck::SESSION_MAX, "buf holds a whole session");
  int n = 0;
  int want = 0;
  if (aside) {
    n = FlashcardDeck::buildAsideSession(cachePath, ASIDE_CAP, buf);
  } else {
    FlashcardDeck::SessionPlan plan;
    plan.size = isInline() ? std::min<int>(inlineCap, FlashcardDeck::SESSION_MAX)
                           : CrossPointSettings::FC_SESSION_SIZES[sizeIdx];
    plan.learningLimit = SETTINGS.flashcardLearningLimit();
    plan.allowNew = !isInline();  // a review while reading never adds new words
    want = plan.size;
    n = FlashcardDeck::buildSession(cachePath, plan, today, buf, static_cast<uint32_t>(millis()) | 1u);
  }

  session.clear();
  // Room for two repeats per card, so a miss never reallocates mid-session.
  session.reserve(aside ? n : n * 3);
  session.assign(buf, buf + n);
  showing.clear();
  showing.reserve(session.capacity());
  showing.assign(session.size(), 1);
  pending.clear();
  pending.reserve(aside ? 0 : n);
  extraCount = 0;
  shortSession = !aside && n < want;

  // Fisher-Yates shuffle for presentation order (selection groups the cards).
  uint32_t s = static_cast<uint32_t>(millis()) | 1u;
  for (int i = n - 1; i > 0; i--) {
    const int j = static_cast<int>(xorshift32(s) % static_cast<uint32_t>(i + 1));
    std::swap(session[i], session[j]);
  }

  // While reading: today's words looked up a while ago, once each, after the review cards.
  if (isInline()) {
    uint16_t checks[FlashcardDeck::SAME_DAY_CHECK_MAX];
    const int want = std::min(SETTINGS.flashcardTodayWords(), FlashcardDeck::SAME_DAY_CHECK_MAX);
    const int c = FlashcardDeck::dueSameDayChecks(cachePath, millis(), checks, want);
    for (int i = 0; i < c; i++) {
      if (std::find(session.begin(), session.end(), checks[i]) != session.end()) continue;
      session.push_back(checks[i]);
      showing.push_back(SHOWING_CHECK);
    }
  }
}

bool FlashcardReviewActivity::loadCurrentCard() {
  if (cursor >= session.size()) return false;
  if (FlashcardDeck::loadWindow(cachePath, session[cursor], 1, &card) != 1) return false;
  // A card saved on several pages shows a different one as its answer day moves on.
  placeCount_ = std::max(1, FlashcardDeck::placeCount(cachePath, card.word));
  placeIndex_ = static_cast<int>(card.lastDay % static_cast<uint32_t>(placeCount_));
  if (placeIndex_ > 0 && !FlashcardDeck::loadPlace(cachePath, card.word, placeIndex_, card)) placeIndex_ = 0;
  return true;
}

void FlashcardReviewActivity::gradeAndAdvance(bool correctRecall) {
  const uint8_t shown = cursor < showing.size() ? showing[cursor] : 1;
  const bool repeat = shown > 1;
  moveLabel[0] = '\0';
  if (shown == SHOWING_CHECK) {
    // Practice only: the word's first graded review still waits for tomorrow.
    FlashcardDeck::markSameDayChecked(cachePath, card.word);
    advanceCard();
    return;
  }
  if (!repeat) {
    // grade() is a no-op without a clock: the session still runs and tallies, nothing is saved.
    const FlashcardDeck::Sched before = card.sched();
    FlashcardDeck::Sched after = before;
    FlashcardDeck::applyAnswer(after, correctRecall, today);
    const bool recorded = FlashcardDeck::grade(cachePath, card.word, correctRecall, today);
    reviewed++;
    if (gradedOut_) *gradedOut_ = true;
    if (correctRecall) correct++;
    if (before.box == FlashcardDeck::INBOX_BOX) newWords++;
    if (recorded) {
      if (after.box > before.box && correctRecall) movedUp++;
      if (FlashcardDeck::isMastered(after.box) && !FlashcardDeck::isMastered(before.box)) mastered++;
      char from[24];
      char to[24];
      boxName(before.box, from, sizeof(from));
      boxName(after.box, to, sizeof(to));
      if (after.box == before.box) {
        snprintf(moveLabel, sizeof(moveLabel), "%s \xC2\xB7 %s", card.word.c_str(), to);
      } else {
        snprintf(moveLabel, sizeof(moveLabel), "%s \xC2\xB7 %s \xC2\xBB %s", card.word.c_str(), from, to);
      }
    }
    if (!correctRecall) {
      noteMissed(card.word);
      // Back after a short break. Never inline: the reader promised a fixed number of cards.
      if (!isInline()) pending.push_back({session[cursor], 2, millis() + REPEAT_DELAY_MS});
      // Keeps slipping: at HARD_MISSES, then every 3 more. Never while reading. A lookup since
      // the last answer added a miss too (`dropped`), so a threshold it passed still counts.
      const int from = before.misses - (before.dropped ? 1 : 0);
      const auto band = [](const int m) {
        return m < FlashcardDeck::HARD_MISSES ? -1 : (m - FlashcardDeck::HARD_MISSES) / 3;
      };
      if (recorded && !isInline() && band(after.misses) > band(from)) {
        promptSlipping(after.misses);
        return;
      }
    }
  } else if (!correctRecall && shown < 3) {
    // Missed again on its repeat: one last showing.
    pending.push_back({session[cursor], 3, millis() + REPEAT_DELAY_MS});
  }
  advanceCard();
}

void FlashcardReviewActivity::promptSlipping(const int misses) {
  const std::string word = card.word;
  const uint16_t idx = session[cursor];
  char title[96];
  snprintf(title, sizeof(title), tr(STR_FC_SLIPPING_TITLE), word.c_str());
  char body[48];
  snprintf(body, sizeof(body), tr(STR_FC_SLIPPING_BODY), misses);
  const bool started = startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word, idx](const ActivityResult& res) {
        if (!res.isCancelled) {
          FlashcardDeck::suspend(cachePath, word);
          suspended++;
          // Its repeat goes too.
          pending.erase(
              std::remove_if(pending.begin(), pending.end(), [idx](const PendingRepeat& r) { return r.idx == idx; }),
              pending.end());
        }
        advanceCard();
      },
      renderer, mappedInput, title, body, tr(STR_FC_KEEP), tr(STR_FC_SET_ASIDE));
  if (!started) advanceCard();
}

void FlashcardReviewActivity::refreshStats() {
  stats = FlashcardDeck::computeStats(cachePath, today);
  FlashcardDeck::retention(cachePath, today, FlashcardDeck::RETENTION_DAYS, retRight_, retTotal_);
}

int FlashcardReviewActivity::firstShowings(const size_t end) const {
  int n = 0;
  for (size_t i = 0; i < end && i < showing.size(); i++) n += showing[i] == 1;
  return n;
}

bool FlashcardReviewActivity::promoteRepeat(const bool force) {
  if (pending.empty()) return false;
  const PendingRepeat r = pending.front();
  if (!force && static_cast<int32_t>(millis() - r.dueMs) < 0) return false;
  pending.erase(pending.begin());
  const size_t at = std::min(cursor, session.size());
  session.insert(session.begin() + at, r.idx);
  showing.insert(showing.begin() + at, r.showing);
  return true;
}

void FlashcardReviewActivity::advanceCard() {
  cursor++;
  landOnCurrent();
}

void FlashcardReviewActivity::landOnCurrent() {
  // A repeat whose break is over goes ahead of the unseen cards.
  promoteRepeat(/*force=*/false);
  if (cursor >= session.size() && !pending.empty() && !isInline()) {
    enterWaiting();
    return;
  }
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
  showing.clear();
  pending.clear();
  extraCount = 0;
  cursor = 0;
  shortSession = false;
  reviewed = correct = mastered = suspended = movedUp = newWords = 0;
  moveLabel[0] = '\0';
  missedWords[0] = '\0';
  missedFull = false;
  suspendedMode = false;
  barSel_ = -1;
  refreshStats();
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
    // A missed card's repeat names the same row; it goes too.
    const uint16_t removed = session[cursor];
    size_t kept = 0;
    size_t newCursor = cursor;
    for (size_t i = 0; i < session.size(); i++) {
      if (session[i] == removed) {
        if (i < cursor) newCursor--;
        continue;
      }
      showing[kept] = showing[i];
      session[kept++] = session[i] > removed ? static_cast<uint16_t>(session[i] - 1) : session[i];
    }
    session.resize(kept);
    showing.resize(kept);
    cursor = newCursor;
    size_t keptPending = 0;
    for (const PendingRepeat& r : pending) {
      if (r.idx == removed) continue;
      pending[keptPending++] = {r.idx > removed ? static_cast<uint16_t>(r.idx - 1) : r.idx, r.showing, r.dueMs};
    }
    pending.resize(keptPending);
    extraCount = 0;
  }
  // Inline sessions have no summary page: landOnCurrent hands the tally to the reader, so
  // deleting the last card takes the same exit.
  landOnCurrent();
}

void FlashcardReviewActivity::enterWaiting() {
  phase = Phase::Waiting;
  // When the next missed card is back, as a clock time where there is one.
  const uint32_t leftMs =
      static_cast<int32_t>(pending.front().dueMs - millis()) > 0 ? pending.front().dueMs - millis() : 0;
  const int mins = std::max<int>(1, static_cast<int>((leftMs + 59999) / 60000));
  uint8_t dow = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  if (halClock.isAvailable() && halClock.getLocalDateTime(dow, day, month, year, hour, minute)) {
    const int at = (hour * 60 + minute + mins) % (24 * 60);
    snprintf(waitLabel, sizeof(waitLabel), tr(STR_FC_WAIT_BACK_AT), at / 60, at % 60, mins);
  } else {
    snprintf(waitLabel, sizeof(waitLabel), tr(STR_FC_WAIT_BACK_IN), mins);
  }

  // "+5 cards": ready cards this session has not drawn first, new words only to fill the rest.
  // Graded cards are resting and the session's own Inbox words moved to Learning, so the deck
  // offers neither again; without a clock nothing rests, hence the in-session filter.
  extraCount = 0;
  const auto inSession = [this](const uint16_t idx) {
    if (std::find(session.begin(), session.end(), idx) != session.end()) return true;
    for (const PendingRepeat& r : pending)
      if (r.idx == idx) return true;
    return false;
  };
  uint16_t buf[EXTRA_BATCH];
  FlashcardDeck::SessionPlan plan;
  plan.size = EXTRA_BATCH;
  plan.learningLimit = SETTINGS.flashcardLearningLimit();
  plan.allowNew = false;
  const uint32_t seed = static_cast<uint32_t>(millis()) | 1u;
  int n = FlashcardDeck::buildSession(cachePath, plan, today, buf, seed);
  for (int i = 0; i < n && extraCount < EXTRA_BATCH; i++)
    if (!inSession(buf[i])) extra[extraCount++] = buf[i];
  if (extraCount < EXTRA_BATCH) {
    plan.allowNew = true;
    int newCount = 0;
    n = FlashcardDeck::buildSession(cachePath, plan, today, buf, seed, &newCount);
    for (int i = 0; i < newCount && extraCount < EXTRA_BATCH; i++)  // new words come first in buf
      if (!inSession(buf[i])) extra[extraCount++] = buf[i];
  }
  snprintf(addLabel, sizeof(addLabel), tr(STR_FC_ADD_CARDS), extraCount > 0 ? extraCount : EXTRA_BATCH);
  requestUpdate();
}

void FlashcardReviewActivity::addExtraCards() {
  if (extraCount <= 0) {
    requestUpdate();  // clears a press fill
    return;
  }
  for (int i = 0; i < extraCount; i++) {
    session.push_back(extra[i]);
    showing.push_back(1);
  }
  extraCount = 0;
  landOnCurrent();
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
  if (handleTapBar() || handleStyleTap() || handleChartHold() || handleWordDoubleTap()) return;

  if (phase == Phase::Overview && barSel_ >= 0 && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    barSel_ = -1;  // leave bar choosing, stay on the overview
    requestUpdate();
    return;
  }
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
    if (phase == Phase::Front || phase == Phase::Revealed || phase == Phase::AwaitingGrade || phase == Phase::Waiting) {
      returnToOverview();
    } else {
      DictUtils::cancelAndFinish(*this);
    }
    return;
  }

  switch (phase) {
    case Phase::Overview:
      // Up/Down toggle the card style (cloze <-> word+context); Left/Right step the session
      // size, Confirm starts, holding Confirm opens the set-aside pass. The hold fires at its
      // threshold and swallows the release that follows.
      if (barSel_ >= 0) {
        // Choosing a chart bar: Up/Left back, Down/Right on, Confirm lists its cards.
        if (upDownHoldFired && (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                                mappedInput.wasReleased(MappedInputManager::Button::Down))) {
          upDownHoldFired = false;  // the hold that started choosing
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                   mappedInput.wasReleased(MappedInputManager::Button::Left)) {
          barSel_ = (barSel_ + 3) % 4;
          requestUpdate();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                   mappedInput.wasReleased(MappedInputManager::Button::Right)) {
          barSel_ = (barSel_ + 1) % 4;
          requestUpdate();
        } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
          openBoxList(barSel_);
        }
        break;
      }
      if (!upDownHoldFired &&
          (mappedInput.isPressed(MappedInputManager::Button::Up) ||
           mappedInput.isPressed(MappedInputManager::Button::Down)) &&
          mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
        upDownHoldFired = true;
        barSel_ = 0;
        requestUpdate();
        break;
      }
      if (!confirmHoldFired && stats.suspended > 0 && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
          mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
        confirmHoldFired = true;
        startSession(/*aside=*/true);
      } else if (confirmHoldFired && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        confirmHoldFired = false;
      } else if (upDownHoldFired && (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                                     mappedInput.wasReleased(MappedInputManager::Button::Down))) {
        upDownHoldFired = false;
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                 mappedInput.wasReleased(MappedInputManager::Button::Down)) {
        cardStyle = (cardStyle == CrossPointSettings::FLASHCARD_STYLE_CLOZE)
                        ? CrossPointSettings::FLASHCARD_STYLE_WORD_CONTEXT
                        : CrossPointSettings::FLASHCARD_STYLE_CLOZE;
        requestUpdate();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        stepSize(-1);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        stepSize(+1);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        if (sessionAvailable()) startSession(/*aside=*/false);
      }
      break;
    case Phase::Waiting:
      // The first missed card back on time brings itself; the screen then shows it.
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        addExtraCards();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        runTapAction(Tap::ShowNow);
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        runTapAction(Tap::Finish);
      } else if (promoteRepeat(/*force=*/false)) {
        landOnCurrent();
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

  // Progress counts first showings; a missed card's repeat shows "again" instead.
  const int sessionTotal = suspendedMode ? static_cast<int>(session.size()) : firstShowings(session.size());
  const int pos = suspendedMode ? std::min(static_cast<int>(cursor) + 1, std::max(1, sessionTotal))
                                : std::max(1, firstShowings(cursor + 1));
  char titleBuf[64];
  const char* subtitle = nullptr;
  if (phase == Phase::Front || phase == Phase::Revealed || phase == Phase::AwaitingGrade) {
    // The progress alone: next to the move label a longer title is cut, count first.
    if (!suspendedMode && cursor < showing.size() && showing[cursor] == SHOWING_CHECK) {
      snprintf(titleBuf, sizeof(titleBuf), "%s", tr(STR_FC_TODAY_CHECK));
    } else if (!suspendedMode && cursor < showing.size() && showing[cursor] > 1) {
      snprintf(titleBuf, sizeof(titleBuf), "%s", tr(STR_FC_AGAIN));
    } else {
      snprintf(titleBuf, sizeof(titleBuf), "%d / %d", pos, sessionTotal);
    }
    // The previous answer's move, on every face of this card until it is answered.
    if (moveLabel[0] != '\0') subtitle = moveLabel;
  } else {
    snprintf(titleBuf, sizeof(titleBuf), "%s", tr(STR_FLASHCARDS_REVIEW));
  }
  const Rect headerRect = UITheme::getInstance().getSafeHeaderRect(renderer);
  if (phase == Phase::Front || phase == Phase::Revealed || phase == Phase::AwaitingGrade) {
    // The progress at the content's left edge and the move label at its right, on one baseline;
    // the label is cut to the room the progress leaves so the two never meet.
    GUI.drawHeader(renderer, headerRect, "", nullptr);
    const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
    const int left = safe.x + metrics.contentSidePadding;
    const int right = safe.x + safe.width - metrics.contentSidePadding;
    const int fontId = uiScaleSpec().titleFontId;
    const int y = headerRect.y + (headerRect.height - renderer.getLineHeight(fontId)) / 2;
    renderer.drawText(fontId, left, y, titleBuf, true, EpdFontFamily::BOLD);
    if (subtitle) {
      const int smallId = uiScaleSpec().smallFontId;
      constexpr int kGap = 12;
      const int room = right - (left + renderer.getTextWidth(fontId, titleBuf, EpdFontFamily::BOLD) + kGap);
      if (room > 0) {
        const std::string label = renderer.truncatedText(smallId, subtitle, room);
        const int labelY = y + renderer.getFontAscenderSize(fontId) - renderer.getFontAscenderSize(smallId);
        renderer.drawText(smallId, right - renderer.getTextWidth(smallId, label.c_str()), labelY, label.c_str());
      }
    }
  } else {
    GUI.drawHeader(renderer, headerRect, titleBuf, subtitle);
  }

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
    case Phase::Waiting:
      renderWaiting(contentTop, contentBottom, contentArea_.width);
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
      // The size stepper around Start; the set-aside pass last, only when cards are aside.
      add(Tap::SizeDown, "\xE2\x88\x92");
      add(Tap::Start, formatStartLabel());
      add(Tap::SizeUp, "+");
      if (stats.suspended > 0) add(Tap::StartSuspended, tr(STR_FC_MODE_ASIDE));
      break;
    case Phase::Waiting:
      add(Tap::AddMore, addLabel);
      add(Tap::ShowNow, tr(STR_FC_SHOW_NOW));
      add(Tap::Finish, tr(STR_FC_FINISH));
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
  // Start, when there is something to start, gets a heavier outline. Fill stays reserved for
  // press feedback.
  const bool markStart = phase == Phase::Overview && sessionAvailable();
  const int radius = UITheme::getInstance().getMetrics().controlRadius;
  for (int i = 0; i < count; ++i) {
    const int x = bar.x + step * i;
    if ((phase == Phase::Overview || phase == Phase::Waiting) && i != filledIdx && !overviewActionEnabled(actions[i])) {
      // Nothing to start: grey ground, no outline.
      renderer.fillRoundedRect(x, bar.y, width, bar.height, std::max(radius, 0), Color::LightGray);
      const int textW = renderer.getTextWidth(UI_10_FONT_ID, labels[i]);
      renderer.drawText(UI_10_FONT_ID, x + (width - textW) / 2,
                        bar.y + (bar.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, labels[i], true);
      continue;
    }
    TouchActionBar::drawButton(renderer, UI_10_FONT_ID, x, bar.y, width, bar.height, labels[i], i == filledIdx);
    if (markStart && actions[i] == Tap::Start && i != filledIdx) {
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
  const size_t cursorBefore = cursor;
  runTapAction(actions[r.index]);
  // Prev/Next at the session's ends change nothing and paint nothing: repaint to clear the fill.
  if ((actions[r.index] == Tap::Prev || actions[r.index] == Tap::Next) && cursor == cursorBefore) requestUpdate();
  return true;
}

// A double tap on the underlined word does what the Flip button does. A single tap on the card
// face does nothing, so the first tap needs no replay.
bool FlashcardReviewActivity::handleWordDoubleTap() {
  constexpr unsigned long kDoubleTapMs = 400;
  constexpr int kSlack = 16;  // a finger is wider than a short word
  if (!tapBar || (phase != Phase::Front && phase != Phase::Revealed && phase != Phase::AwaitingGrade)) {
    wordTapPending_ = false;
    return false;
  }
  int x = 0;
  int y = 0;
  if (!mappedInput.wasScreenTapped(x, y)) return false;
  if (!FlashcardCardFace::underlinedWordAt(x, y, kSlack)) {
    wordTapPending_ = false;
    return false;
  }
  if (wordTapPending_ && millis() - wordTapMs_ < kDoubleTapMs) {
    wordTapPending_ = false;
    SdDebugLog::log("FCR", "word double tap at (%d,%d) phase=%d", x, y, static_cast<int>(phase));
    runTapAction(Tap::Flip);
    return true;
  }
  wordTapPending_ = true;
  wordTapMs_ = millis();
  return true;
}

bool FlashcardReviewActivity::handleChartHold() {
  if (!tapBar || phase != Phase::Overview || stats.total == 0 || chartCellW_ <= 0) return false;
  int x = 0;
  int y = 0;
  if (!mappedInput.wasScreenLongPress(x, y)) return false;
  if (y < chartTop_ || y > chartBottom_ || x < chartLeft_) return true;  // the hold is spent either way
  const int cell = (x - chartLeft_) / chartCellW_;
  if (cell > 3) return true;
  openBoxList(cell);
  return true;
}

void FlashcardReviewActivity::openBoxList(const int cell) {
  // Inbox, Learning, Familiar, then every Mastered level.
  const int box = cell <= FlashcardDeck::FAMILIAR_BOX ? cell : FlashcardDeck::MASTERED_BOX;
  auto list =
      makeUniqueNoThrow<FlashcardListActivity>(renderer, mappedInput, cachePath, nullptr, -1, std::string{}, box);
  if (!list) {
    LOG_ERR("FCR", "OOM: FlashcardListActivity");
    return;
  }
  startActivityForResult(std::move(list), [this](const ActivityResult&) {
    // The list can delete cards.
    refreshStats();
    requestUpdate();
  });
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
    case Tap::SizeDown:
      stepSize(-1);
      break;
    case Tap::SizeUp:
      stepSize(+1);
      break;
    case Tap::Start:
    case Tap::StartSuspended:
      if (overviewActionEnabled(action)) {
        startSession(action == Tap::StartSuspended);
      } else {
        requestUpdate();  // clear the press fill
      }
      break;
    case Tap::Done:
      setResult(ActivityResult{});
      finish();
      break;
    case Tap::AddMore:
      addExtraCards();
      break;
    case Tap::ShowNow:
      // Every missed card back now, oldest first.
      {
        const size_t start = cursor;
        while (promoteRepeat(/*force=*/true)) cursor++;
        cursor = start;
      }
      landOnCurrent();
      break;
    case Tap::Finish:
      pending.clear();
      phase = Phase::Summary;
      requestUpdate();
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

  // Status: the chart carries the box counts, so only what it cannot show is here -- the
  // set-aside count and why Start may not run -- one centred line each.
  {
    char aside[32] = "";
    if (stats.suspended > 0) snprintf(aside, sizeof(aside), "%s %d", tr(STR_FC_MODE_ASIDE), stats.suspended);
    const char* status = nullptr;
    if (!clockOk) {
      status = tr(STR_FLASHCARD_NO_CLOCK);
    } else if (!sessionAvailable()) {
      status = tr(STR_FC_NOTHING_READY);
    }
    char kept[48] = "";
    // Only once there are enough answers for the number to mean something.
    if (retTotal_ >= 10) {
      snprintf(kept, sizeof(kept), tr(STR_FC_RETENTION), retRight_ * 100 / retTotal_, FlashcardDeck::RETENTION_DAYS);
    }
    if (kept[0] != '\0') {
      UITheme::drawCenteredText(renderer, asRect(contentArea_), UI_10_FONT_ID, y, kept);
      y += lh + gap / 2;
    }
    if (aside[0] != '\0') {
      UITheme::drawCenteredText(renderer, asRect(contentArea_), UI_10_FONT_ID, y, aside);
      y += lh + gap / 2;
    }
    if (status) {
      UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, status, true, EpdFontFamily::ITALIC);
      y += smallLh;
    }
    y += gap;
  }

  // Bottom-up: the progress row sits on contentBottom, the bar labels above it, and the
  // bar chart takes whatever height is left between the pill and the labels.
  const int progY = contentBottom - lh - gap;
  const int labY = progY - gap * 2 - smallLh;
  const int baseY = labY - 4;

  // Box distribution: Inbox, Learning, Familiar, and Mastered (its three steps stacked, first
  // at the bottom). Square-root scaling keeps a 500-card bar from flattening a 3-card
  // neighbour to nothing; any non-zero bar is at least one text line tall. A bar more than
  // twice the next tallest is cut to fit: full height with a break, the others scaled to most
  // of the height below it, so a large Inbox or Mastered pile never flattens the rest.
  constexpr int CELLS = 4;
  constexpr int MASTERED_CELL = CELLS - 1;
  static_assert(FlashcardDeck::FAMILIAR_BOX + 2 == CELLS, "bar labels assume Inbox, two boxes, Mastered");
  int counts[CELLS] = {};
  for (int b = 0; b <= FlashcardDeck::FAMILIAR_BOX; b++) counts[b] = stats.boxHist[b];
  counts[MASTERED_CELL] = stats.mastered;
  int tallest = 0;
  for (int i = 1; i < CELLS; i++)
    if (counts[i] > counts[tallest]) tallest = i;
  int runnerUp = 0;
  for (int i = 0; i < CELLS; i++)
    if (i != tallest) runnerUp = std::max(runnerUp, counts[i]);
  const int cutCell = runnerUp > 0 && counts[tallest] > runnerUp * 2 ? tallest : -1;
  const bool masteredCut = cutCell >= 0;
  const int scaleMax = masteredCut ? runnerUp : counts[tallest];

  const int cellW = innerW / CELLS;
  const int barW = cellW * 3 / 5;
  const int chartH = std::max(lh, baseY - y - lh - 4);
  // A cut Mastered bar stands taller than every learning bar.
  const int maxBarH = masteredCut ? std::max(lh, chartH * 85 / 100) : chartH;
  const int minBarH = std::min(lh, maxBarH);
  const float maxRoot = scaleMax > 0 ? sqrtf(static_cast<float>(scaleMax)) : 1.0f;
  const char* labels[CELLS] = {tr(STR_FC_BOX_INBOX), tr(STR_FC_BOX_LEARNING), tr(STR_FC_BOX_FAMILIAR),
                               tr(STR_FC_BOX_MASTERED)};
  chartLeft_ = left;
  chartCellW_ = cellW;
  chartTop_ = baseY - chartH;
  chartBottom_ = labY + smallLh;
  for (int i = 0; i < CELLS; i++) {
    const int cellX = left + i * cellW;
    if (i == barSel_) renderer.drawRect(cellX + 2, chartTop_ - 4, cellW - 4, chartBottom_ - chartTop_ + 8, 2, true);
    const int barX = cellX + (cellW - barW) / 2;
    int h = 0;
    if (counts[i] > 0) {
      h = i == cutCell
              ? chartH
              : minBarH + static_cast<int>((maxBarH - minBarH) * sqrtf(static_cast<float>(counts[i])) / maxRoot);
      if (i == MASTERED_CELL) {
        int steps[FlashcardDeck::MASTERED_STEPS];
        for (int k = 0; k < FlashcardDeck::MASTERED_STEPS; k++) {
          steps[k] = stats.boxHist[FlashcardDeck::MASTERED_BOX + k];
        }
        drawMasteredBar(renderer, barX, baseY - h, barW, h, steps, i == cutCell);
      } else {
        BaseTheme::fillChartBar(renderer, barX, baseY - h, barW, h);
        if (i == cutCell) drawBarCut(renderer, barX, baseY - h, barW, h);
      }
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

  // Weighted learning progress: every card in study contributes its box position (Learning a
  // third, Familiar two, any mastered step full), so it advances on each promotion. The Inbox
  // is not in study yet and set-aside cards are out of it; neither counts.
  constexpr long FULL = FlashcardDeck::MASTERED_BOX;
  int active = stats.mastered;
  long weighted = stats.mastered * FULL;
  for (int b = FlashcardDeck::LEARNING_BOX; b < FlashcardDeck::MASTERED_BOX; b++) {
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

  // Left/Right step the session size, Confirm starts. Holding Confirm opens the set-aside pass;
  // it has no slot of its own, the status line carries its count.
  const auto hints = barSel_ >= 0 ? mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), "<", ">")
                                  : mappedInput.mapLabels(tr(STR_BACK), sessionAvailable() ? formatStartLabel() : "",
                                                          overviewActionEnabled(Tap::SizeDown) ? "\xE2\x88\x92" : "",
                                                          overviewActionEnabled(Tap::SizeUp) ? "+" : "");
  GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
}

void FlashcardReviewActivity::renderFront(int contentTop, int contentBottom, int pageWidth) {
  // Word+context shows the word; cloze hides it (masked excerpt + blank header).
  // Suspended review always shows the word (recall isn't being tested).
  const bool showWord = suspendedMode || cardStyle != CrossPointSettings::FLASHCARD_STYLE_CLOZE;
  FlashcardCardFace::render(renderer, contentTop, contentBottom, contentArea_.x, pageWidth, card.word, card.excerpt,
                            card.chapter, showWord, card.count, placeIndex_, placeCount_);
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
                            /*showWord=*/true, card.count, placeIndex_, placeCount_);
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
                            /*showWord=*/true, card.count, placeIndex_, placeCount_);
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
    const int rows[4] = {reviewed, correct, movedUp, newWords};
    const char* names[4] = {tr(STR_FLASHCARD_SUMMARY_REVIEWED), tr(STR_FLASHCARD_SUMMARY_CORRECT),
                            tr(STR_FC_SUMMARY_MOVED_UP), tr(STR_FC_SUMMARY_NEW_WORDS)};
    for (int k = 0; k < 4; k++) {
      snprintf(buf, sizeof(buf), "%s: %d", names[k], rows[k]);
      UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
      y += metrics.listRowHeight;
    }
    if (suspended > 0) {
      snprintf(buf, sizeof(buf), "%s: %d", tr(STR_FLASHCARD_SUMMARY_SUSPENDED), suspended);
      UITheme::drawCenteredText(renderer, asRect(contentArea_), statFontId, y, buf);
      y += metrics.listRowHeight;
    }
    if (missedWords[0] != '\0') {
      // Missed words, wrapped to the content width in the small font.
      y += metrics.verticalSpacing;
      UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, tr(STR_FC_SUMMARY_MISSED), true,
                                EpdFontFamily::BOLD);
      y += renderer.getLineHeight(SMALL_FONT_ID);
      const int maxW = pageWidth - 2 * metrics.contentSidePadding;
      const auto lines = renderer.wrappedText(SMALL_FONT_ID, missedWords, maxW, 4);
      for (const auto& l : lines) {
        if (y + renderer.getLineHeight(SMALL_FONT_ID) > contentBottom) break;
        UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, l.c_str());
        y += renderer.getLineHeight(SMALL_FONT_ID);
      }
    }
    if (shortSession && y + metrics.listRowHeight <= contentBottom) {
      y += metrics.verticalSpacing;
      UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, tr(STR_FC_ALL_READY_DONE), true,
                                EpdFontFamily::ITALIC);
    }
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FlashcardReviewActivity::renderWaiting(int contentTop, int contentBottom, int pageWidth) {
  (void)pageWidth;
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int bodyFont = uiScaleSpec().bodyFontId;
  const int bodyLh = renderer.getLineHeight(bodyFont);
  const int smallLh = renderer.getLineHeight(SMALL_FONT_ID);
  const int blockH = bodyLh * 2 + smallLh + metrics.verticalSpacing;
  int y = contentTop + std::max(0, (contentBottom - contentTop - blockH) / 2);
  char buf[48];
  snprintf(buf, sizeof(buf), tr(STR_FC_WAIT_MISSED), static_cast<int>(pending.size()));
  UITheme::drawCenteredText(renderer, asRect(contentArea_), bodyFont, y, buf, true, EpdFontFamily::BOLD);
  y += bodyLh;
  UITheme::drawCenteredText(renderer, asRect(contentArea_), bodyFont, y, waitLabel);
  y += bodyLh + metrics.verticalSpacing;
  UITheme::drawCenteredText(renderer, asRect(contentArea_), SMALL_FONT_ID, y, tr(STR_FC_WAIT_NOTE), true,
                            EpdFontFamily::ITALIC);

  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), extraCount > 0 ? addLabel : "", tr(STR_FC_SHOW_NOW), tr(STR_FC_FINISH));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
