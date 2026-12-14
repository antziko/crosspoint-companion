#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../Activity.h"
#include "CrossPointSettings.h"
#include "activities/TapFeedback.h"
#include "util/DictionaryLookupController.h"
#include "util/FlashcardDeck.h"

// Per-book spaced-repetition review loop over the dictionary-lookup flashcard
// deck (FlashcardDeck). Modeled on LookedUpWordsActivity: it owns a
// DictionaryLookupController and reuses DictionaryDefinitionActivity (with
// recordHistory=false) for the card BACK face, so the dict render-race and
// font-fragmentation hazards are handled by that proven path rather than
// re-implemented here.
//
// The session is a bounded vector of newest-first deck indices selected by
// FlashcardDeck::buildSession and shuffled here for presentation. Only one card
// (word + excerpt + schedule) is resident at a time; the deck is never
// materialized.
class FlashcardReviewActivity final : public Activity {
 public:
  // inlineCards > 0 puts the activity in INLINE mode: it is being shown mid-page-turn by
  // the reader rather than opened from the menu. That skips the overview, caps the session
  // at inlineCards, and makes Back mean "back to the book" instead of "back to the
  // overview". 0 (the default) is the normal full-screen review.
  // nextMinutes / skipMinutes are the reader's projected gap until the next inline review,
  // for leaving now with at least one card graded and for skipping outright. Display only:
  // the leave-confirmation names the cost, and only the reader knows the session's schedule.
  explicit FlashcardReviewActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookCachePath,
                                   uint8_t inlineCards = 0, uint16_t nextMinutes = 0, uint16_t skipMinutes = 0)
      : Activity("FlashcardReview", renderer, mappedInput),
        cachePath(std::move(bookCachePath)),
        controller(renderer, mappedInput, *this, cachePath),
        inlineCap(inlineCards),
        inlineNextMinutes(nextMinutes),
        inlineSkipMinutes(skipMinutes) {}

  // Skip the overview and start a session at once (the book-open review prompt). *graded,
  // owned by the caller and outliving this activity, is set once any card is graded.
  void startOnEnter(bool* graded) {
    startOnEnter_ = true;
    gradedOut_ = graded;
  }

  void onEnter() override;
  void onExit() override;
  void onResume() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Overview = pre-session deck stats (box-ladder); Confirm starts the session.
  // Front = card context shown, word hidden (cloze) or shown (word+context).
  // Revealed = cloze answer shown after a front grade; the grade is re-pickable
  //   (Left/Right), Confirm flips to the definition, the "prev" side button
  //   (PageBack) suspends and the "next" side button (PageForward) commits the
  //   grade + advances -- the "now that I see it, grade honestly" step, only
  //   reached from a cloze front, never word+context.
  // AwaitingGrade = the definition (back face) has been viewed; pass/fail prompt.
  // Waiting = only missed cards are left and none is due back yet: +5 cards / Show now / Finish.
  // Summary = session finished; show the tally.
  enum class Phase { Overview, Front, Revealed, AwaitingGrade, Waiting, Summary };

  // The set-aside pass's window. A normal session is at most FlashcardDeck::SESSION_MAX,
  // plus one repeat per missed card.
  static constexpr int ASIDE_CAP = 32;

  std::string cachePath;
  DictionaryLookupController controller;

  // Clears any session dictionary override (set by long-press Confirm on the definition
  // screen) when this activity is destroyed, so a switch cannot outlive the screen that
  // hosted it. RAII rather than a call in onExit(): activities are heap-allocated and
  // deleted on exit, so the destructor always runs.
  Dictionary::SessionOverrideScope dictOverrideScope_;

  std::vector<uint16_t> session;  // newest-first deck indices, shuffled
  size_t cursor = 0;
  uint32_t today = 0;
  bool clockOk = false;

  FlashcardDeck::Entry card;  // the one resident card

  // The place of the card on show (FlashcardDeck::placeCount): one per review, rotating.

  int placeIndex_ = 0;

  int placeCount_ = 1;
  FlashcardDeck::Stats stats;  // deck-wide stats for the overview screen
  Phase phase = Phase::Overview;
  uint8_t cardStyle = 0;        // FLASHCARD_STYLE_* chosen on the overview (Up/Down)
  bool pendingCorrect = false;  // grade picked on a cloze front, committed on Revealed-confirm
  // A suspended-review session (entered from the overview when cards are set
  // aside): cards are always shown word+context, Pass/Fail are disabled, and the
  // Up button unsuspends instead of suspending.
  bool suspendedMode = false;
  // Holding Confirm on the overview opened the set-aside pass; its release is swallowed so
  // it does not also start a session.
  bool confirmHoldFired = false;
  // Overview stepper: index into CrossPointSettings::FC_SESSION_SIZES, saved on Start.
  uint8_t sizeIdx = 1;
  // Parallel to `session`: which showing of its card each entry is (1 = first; 2 and 3 are
  // repeats of a miss, never graded -- a right answer minutes after a miss proves nothing).
  std::vector<uint8_t> showing;
  // `showing` value of a same-day check: a word looked up earlier today, shown once ungraded
  // in a review while reading (FlashcardDeck::SAME_DAY_CHECK_MS).
  static constexpr uint8_t SHOWING_CHECK = 9;
  // A missed card waits REPEAT_DELAY_MS, then goes ahead of the unseen cards. Queued in the
  // order missed, which with one fixed delay is also the order due.
  struct PendingRepeat {
    uint16_t idx;     // newest-first deck index
    uint8_t showing;  // the showing it will be (2 or 3)
    uint32_t dueMs;   // millis() when it may come back
  };
  static constexpr uint32_t REPEAT_DELAY_MS = 3 * 60 * 1000;
  std::vector<PendingRepeat> pending;
  // The Waiting screen's "+5 cards": drawn when the wait starts, appended on the press.
  static constexpr int EXTRA_BATCH = 5;
  uint16_t extra[EXTRA_BATCH] = {};
  int extraCount = 0;
  char waitLabel[48] = "";  // "Back at 10:42 (in 3 min)", set when the wait starts
  char addLabel[24] = "";
  // The session came back shorter than asked: everything ready was shown.
  bool shortSession = false;
  // The last answer's word and box move ("cat · Familiar » Learning"), shown in the header
  // of the next card.
  char moveLabel[80] = "";
  // Words missed this session, for the summary; ", "-joined, cut with an ellipsis when full.
  char missedWords[160] = "";
  bool missedFull = false;

  // Inline ("review while reading") mode: non-zero card cap set by the reader. See the
  // constructor. Zero for the menu-launched full review.
  uint8_t inlineCap = 0;
  uint16_t inlineNextMinutes = 0;  // gap if the user leaves having graded something
  uint16_t inlineSkipMinutes = 0;  // gap if the user skips without grading anything
  bool isInline() const { return inlineCap > 0; }
  bool startOnEnter_ = false;
  bool* gradedOut_ = nullptr;
  // Finish an inline session, handing the reader the skip flag (which picks the deferral) and
  // the tally (which it renders as a toast over the page). No-op outside inline mode.
  void finishInline(bool skipped);

  // Session tally (rendered on the summary screen).
  int reviewed = 0;
  int correct = 0;
  int mastered = 0;   // became mastered (the reader's inline toast)
  int movedUp = 0;    // answered right and moved up a box
  int newWords = 0;   // Inbox words met for the first time
  int suspended = 0;  // cards set aside (or restored, in suspendedMode) this session

  int pagesUntilFullRefresh = 0;  // landscape ghost-scrub cadence (0 = scrub next render)

  bool skipLoopDelay() override { return controller.skipLoopDelay(); }

  void buildAndShuffleSession(bool aside);
  // Start a review session (aside: the set-aside pass). Saves the overview's picks as the
  // defaults, then builds + shuffles. Stays on the overview if nothing is ready.
  void startSession(bool aside);
  // Whether Start has anything to show: a ready card or a new word to take.
  bool sessionAvailable() const;
  void stepSize(int delta);
  void noteMissed(const std::string& word);
  // Box name for the move label and summary: Inbox, Learning, Familiar, Mastered 1-3.
  static void boxName(uint8_t box, char* out, size_t outSize);
  bool loadCurrentCard();  // fills `card` from session[cursor]; false if exhausted
  void gradeAndAdvance(bool correctRecall);
  // A word missed HARD_MISSES times (then every 3 more): offer to set it aside, then advance.
  void promptSlipping(int misses);
  // Deck stats and the retention line, re-read after anything that changes the deck.
  void refreshStats();
  int retRight_ = 0;
  int retTotal_ = 0;
  // Overview chart, button boards: holding Up/Down picks a bar (barSel_ >= 0); Confirm lists it.
  int barSel_ = -1;
  bool upDownHoldFired = false;
  void openBoxList(int cell);
  // First showings in the session, and those up to and including the cursor (the header count).
  int firstShowings(size_t end) const;
  // Move the oldest pending repeat (only if due, unless `force`) to the cursor.
  bool promoteRepeat(bool force);
  // After the cursor moved or the session changed: show the card at the cursor, wait for a
  // pending repeat, or finish.
  void landOnCurrent();
  void enterWaiting();
  void addExtraCards();
  // Advance to the next session card (or the summary if exhausted). Shared by
  // grading and the suspend/unsuspend flows; performs no grading or re-queue.
  void advanceCard();
  // Browse the session by `delta` (-1 prev, +1 next), clamped to the session
  // bounds, without mutating any card. Used by the suspended-review pass so the
  // user can page through set-aside cards before deciding to resume one.
  void navigateCard(int delta);
  // Abandon the in-progress session and return to the deck overview (the flashcard
  // "home" page). Resets the session + tallies and recomputes deck stats. Used by
  // Back from a card face, so the user lands on the overview instead of the reader.
  void returnToOverview();
  // Inline mode only: confirm before Back leaves the review. Grading anything first makes
  // this a partial review rather than a skip, which the prompt says and the reader honours.
  void promptLeaveReview();
  // Prompt to suspend (active session) or unsuspend (suspendedMode) the resident
  // card via ConfirmationActivity; on confirm, mutate the deck and advance.
  void promptSuspendToggle();
  // Suspended-review only: confirm + permanently delete the current set-aside card.
  void promptDelete();
  // The deck row named by session[cursor] is already gone. Drop it and renumber the survivors --
  // a newest-first index shifts down for every card OLDER than the removed one -- then land on
  // whatever slid into this slot. Removing the row itself stays at the call site: a delete
  // performed on the back-face definition has already done it by the time we get here.
  void dropCurrentCardFromSession();
  // Flip to the back face: look the word up in the dictionary the card was SAVED from, falling
  // back to the active one when that dictionary is not installed here. Every flip goes through
  // this rather than calling startLookup directly, so the override is applied in exactly one
  // place — and applied from loop(), which is the UI task with no lookup in flight, the
  // condition Dictionary::setSessionDictPath requires (Dictionary.h:94-99).
  void flipToBackFace();
  void displayList();  // push with the list refresh policy (FAST + landscape scrub)

  // --- on-screen action bar --------------------------------------------------
  // BaseTheme::drawButtonHints draws nothing on a touch board, and the X4 Pro wires no
  // front buttons at all -- so without this the review is unreachable there: flip, Got it
  // and Missed all hang off Left/Right/Confirm, and only suspend/commit (the side buttons)
  // would work. One bar of equal buttons along the bottom, each firing exactly what the
  // physical button it stands in for fires.
  // Double tap on the underlined word = Flip (handleWordDoubleTap).
  bool wordTapPending_ = false;
  unsigned long wordTapMs_ = 0;
  bool handleWordDoubleTap();
  enum class Tap : uint8_t {
    None,
    Pass,
    Fail,
    Flip,
    Commit,  // Revealed: commit the picked grade and advance ("next" side button)
    Prev,
    Next,
    Done,
    SizeDown,
    Start,
    SizeUp,
    StartSuspended,
    AddMore,  // Waiting: +5 cards
    ShowNow,  // Waiting: bring the missed cards back now
    Finish    // Waiting: end the session
  };
  static constexpr int MAX_TAP_ACTIONS = 4;
  static constexpr int TAP_BUTTON_PADDING_Y = 12;
  static constexpr int TAP_BUTTON_GAP = 10;
  // Touch board: the bar is drawn and hit-tested. Seeded in onEnter().
  bool tapBar = false;
  // The current phase's actions in bar order -- the order the X3's button-hint strip puts
  // them in (Flip, Got it, Missed), so the two boards read the same, minus Back, which has
  // the left-edge swipe. With their labels. The ONE source both the
  // render and the hit test read, so a tap can never mean something other than the label
  // it landed on. Returns the count (0 = no bar this phase).
  int buildTapActions(Tap* actions, const char** labels);
  // "Start · 10": the overview's Start button carries the session size.
  char startLabel[40] = "";
  const char* formatStartLabel();
  // Whether an overview button can act now; one that cannot is drawn dimmed.
  bool overviewActionEnabled(Tap action) const;
  // Bar geometry, recomputed identically on the render task and the loop task. Its own
  // struct rather than the theme's Rect, which this header does not pull in (BaseTheme.h).
  struct TapBarRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };
  TapBarRect tapBarRect() const;
  // The hint-safe area of the frame being drawn, set at the top of render().
  TapBarRect contentArea_{};
  // filledIdx: the button drawn filled, as tap feedback (-1 = none, the resting look).
  void drawTapBar(int filledIdx = -1);
  // The on-screen button under a finger still down, drawn filled until it lifts.
  ButtonPress tapPress_;
  void paintTapBar(int filledIdx);  // redraws just the bar, `filledIdx` filled
  // True when a tap was consumed. handleStyleTap covers the overview's card-style pair,
  // which is drawn as two boxes already and only had Up/Down to switch it.
  bool handleTapBar();
  bool handleStyleTap();
  // Holding a chart bar on the overview lists that box's cards.
  bool handleChartHold();
  // The overview chart's bars and labels, set by renderOverview for handleChartHold.
  int chartLeft_ = 0;
  int chartCellW_ = 0;
  int chartTop_ = 0;
  int chartBottom_ = 0;
  void runTapAction(Tap action);
  // Top of the content band. Shared by render() and the overview's hit test.
  int contentTopY() const;
  // Height of the overview's card-style toggle; renderOverview and handleStyleTap share it.
  int styleRowHeight() const;

  // Render helpers.
  void renderOverview(int contentTop, int contentBottom, int pageWidth);
  void renderFront(int contentTop, int contentBottom, int pageWidth);
  void renderRevealed(int contentTop, int contentBottom, int pageWidth);
  void renderAwaitingGrade(int contentTop, int contentBottom, int pageWidth);
  void renderSummary(int contentTop, int contentBottom, int pageWidth);
  void renderWaiting(int contentTop, int contentBottom, int pageWidth);
  // The card face (bold word header + underlined-in-context excerpt + chapter
  // footer) is rendered by the shared FlashcardCardFace::render helper, reused by
  // the deck-browser detail view. This activity passes its resident `card` fields.
  // Draw the side-button suspend/unsuspend clue at the top of the content area --
  // the side buttons are not part of the front-button hints row, so they need an
  // explicit on-screen label. Text reflects suspendedMode. The suspend clue ("prev"
  // / PageBack button) and, when showNextHint is true (cloze reveal), the "Next"
  // clue ("next" / PageForward button) are placed at the physical position of the
  // side button that triggers them, folding in the Side Button Layout + CW swap (via
  // usesUpButton) and the per-device button geometry: edge-button boards (X3, X4 Pro)
  // side-by-side along the top (Up=top-left, Down=top-right); the X4's off-screen rocker
  // stacked on the right (Up=top-right, Down=bottom-right -- hence contentBottom is needed).
  void drawSuspendHint(int contentTop, int contentBottom, bool showNextHint = false);
};
