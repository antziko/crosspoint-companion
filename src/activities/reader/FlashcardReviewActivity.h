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
  // Summary = session finished; show the tally.
  enum class Phase { Overview, Front, Revealed, AwaitingGrade, Summary };

  // Bounded selection window, reserve()'d once. Even: buildSession's due-first scope splits
  // it across four equally weighted groups (see selectBalanced), so an odd cap would
  // silently under-fill one of them.
  static constexpr int SESSION_CAP = 32;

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

  FlashcardDeck::Entry card;   // the one resident card
  FlashcardDeck::Stats stats;  // deck-wide stats for the overview screen
  Phase phase = Phase::Overview;
  uint8_t cardStyle = 0;        // FLASHCARD_STYLE_* chosen on the overview (Up/Down)
  bool pendingCorrect = false;  // grade picked on a cloze front, committed on Revealed-confirm
  // A suspended-review session (entered from the overview when cards are set
  // aside): cards are always shown word+context, Pass/Fail are disabled, and the
  // Up button unsuspends instead of suspending.
  bool suspendedMode = false;

  // Inline ("review while reading") mode: non-zero card cap set by the reader. See the
  // constructor. Zero for the menu-launched full review.
  uint8_t inlineCap = 0;
  uint16_t inlineNextMinutes = 0;  // gap if the user leaves having graded something
  uint16_t inlineSkipMinutes = 0;  // gap if the user skips without grading anything
  bool isInline() const { return inlineCap > 0; }
  // Finish an inline session, handing the reader the skip flag (which picks the deferral) and
  // the tally (which it renders as a toast over the page). No-op outside inline mode.
  void finishInline(bool skipped);

  // Session tally (rendered on the summary screen).
  int reviewed = 0;
  int correct = 0;
  int mastered = 0;
  int suspended = 0;  // cards set aside (or restored, in suspendedMode) this session

  int pagesUntilFullRefresh = 0;  // landscape ghost-scrub cadence (0 = scrub next render)

  bool skipLoopDelay() override { return controller.skipLoopDelay(); }

  void buildAndShuffleSession(FlashcardDeck::SessionScope scope);
  // Start a review session in `scope` (persists the choice as the new default,
  // then builds + shuffles). No-op if the chosen scope yields no cards.
  void startSession(FlashcardDeck::SessionScope scope);
  bool loadCurrentCard();  // fills `card` from session[cursor]; false if exhausted
  void gradeAndAdvance(bool correctRecall);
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
  enum class Tap : uint8_t {
    None,
    Pass,
    Fail,
    Flip,
    Commit,  // Revealed: commit the picked grade and advance ("next" side button)
    Prev,
    Next,
    Done,
    StartDue,
    StartShuffled,
    StartSuspended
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
  // "Set aside (3)": the overview's badge for that count is drawn over a button-hint slot,
  // which a touch board has none of, so the count rides on the button label instead.
  char tapSuspendLabel[40] = "";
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
