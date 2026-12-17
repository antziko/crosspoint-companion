#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "../Activity.h"
#include "activities/ListTouchTarget.h"
#include "activities/SwipeDeleteReveal.h"
#include "activities/TapFeedback.h"
#include "util/ButtonNavigator.h"
#include "util/DictionaryLookupController.h"
#include "util/FlashcardDeck.h"

class Epub;

// Browse the per-book flashcard deck (FlashcardDeck) as a paged list, modeled on
// LookedUpWordsActivity: the deck is paged from SD a window at a time (never
// materialized), so RAM is bounded regardless of deck size. Each row shows a box
// glyph + the word; Confirm opens an in-activity Detail phase (full card face +
// Leitner status + a re-lookup button reusing DictionaryLookupController);
// long-press Confirm deletes the card.
//
// The list window loads word + schedule ONLY (wordsOnly), so each row costs one
// string allocation, not three -- the excerpt/chapter are read on demand for the
// single resident Detail card. Detail is a Phase, not a second Activity, so the
// one DictionaryLookupController member is shared by both list-lookup and
// detail-lookup (one fewer heap object on the fragmented reader heap).
class FlashcardListActivity final : public Activity {
 public:
  // `book` resolves a card's chapter to a reader position for Go to page; null hides the action.
  // `openCard` (a list index) opens on that card's face when it still holds `openWord`: the
  // reader's Back after Go to page. `boxFilter` >= 0 lists only that box (MASTERED_BOX: every
  // Mastered level): the review overview's chart bars.
  explicit FlashcardListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookCachePath,
                                 const Epub* book = nullptr, const int openCard = -1, std::string openWord = {},
                                 const int boxFilter = -1, const int openPlace = 0)
      : Activity("FlashcardList", renderer, mappedInput),
        book(book),
        cachePath(std::move(bookCachePath)),
        openCard_(openCard),
        openWord_(std::move(openWord)),
        boxFilter_(boxFilter),
        openPlace_(openPlace),
        controller(renderer, mappedInput, *this, cachePath) {}

  // A picture book (manga): a card's place is "Page N", and Go to page returns that page
  // (FlashcardJumpResult::spineIndex is then the 0-based page).
  void setPageBook() { pageBook_ = true; }

  void onEnter() override;
  void onExit() override;
  void onResume() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class Phase { List, Detail };

  // Clears any session dictionary override (set by long-press Confirm on the definition
  // screen) when this activity is destroyed, so a switch cannot outlive the screen that
  // hosted it. RAII rather than a call in onExit(): activities are heap-allocated and
  // deleted on exit, so the destructor always runs.
  Dictionary::SessionOverrideScope dictOverrideScope_;

  const Epub* book;
  bool pageBook_ = false;
  std::string cachePath;
  // Same windowed-paging discipline as LookedUpWordsActivity: only the on-screen
  // page lives in RAM. WINDOW_CAP is the real max rows/page (not over-sized), and
  // each Entry holds only `word` (wordsOnly load) to keep per-row heap minimal.
  int totalCount = 0;
  static constexpr int WINDOW_CAP = 16;  // >= max rows per page; bounded RAM
  FlashcardDeck::Entry window[WINDOW_CAP];
  uint8_t windowPlaces[WINDOW_CAP] = {};  // places per window row (1 = the card's own only)
  int windowStart = -1;                   // newest-first index of window[0]; -1 = invalid
  int windowLen = 0;
  int selectedIndex = 0;
  int openCard_ = -1;
  std::string openWord_;
  // A box-filtered list: list row i is the card at newest-first deck index filtered_[i].
  int boxFilter_ = -1;
  int openPlace_ = 0;  // the place openCard_ opens on
  std::vector<uint16_t> filtered_;
  int deckTotal_ = 0;
  int deckIndex(int uiIndex) const { return boxFilter_ >= 0 ? filtered_[uiIndex] : uiIndex; }
  bool deleteConfirmMode = false;
  bool confirmReleaseConsumed = false;
  int pagesUntilFullRefresh = 0;  // landscape ghost-scrub cadence (0 = scrub next render)

  Phase phase = Phase::List;
  FlashcardDeck::Entry detail;  // the one resident full card (word+excerpt+chapter)
  int detailSpine = -1;         // spine the detail card was saved on, -1 = unknown (no Go to page)
  float detailProgress = 0.0f;  // its page as a fraction of that chapter
  int detailPanel = -1;         // page books: the place's panel ("Panel 3 · Page 12"), -1 = whole page
  // The detail card's place on show (FlashcardDeck::placeCount); detail.chapter/excerpt hold it.
  int placeIndex_ = 0;
  int placeCount_ = 1;
  bool placeHoldFired_ = false;  // a Left/Up hold opened Remove Place: swallow its release
  // Shortest saved title matched by prefix against the TOC, so a short stub cannot pick a
  // chapter at random.
  static constexpr size_t kMinTitlePrefix = 16;
  uint32_t today = 0;  // days-since-2000 (local), 0 if clock unavailable
  bool clockOk = false;

  DictionaryLookupController controller;
  ButtonNavigator buttonNavigator;

  bool skipLoopDelay() override { return controller.skipLoopDelay(); }

  // Convert UI index (0 = most recent) to 0-based file index (0 = oldest).
  int fileIndexOf(int uiIndex) const { return deckTotal_ - 1 - deckIndex(uiIndex); }

  void displayList();                                // push with the list refresh policy (FAST + landscape scrub)
  void refreshCount();                               // refresh totalCount from SD; invalidate cached window
  const FlashcardDeck::Entry* entryAt(int uiIndex);  // word-only paged fetch

  void openDetail();  // load the selected card full -> phase = Detail
  void flipDetail();  // look the detail card up in the dictionary
  void jumpToDetailPage();
  void showPlace(int index);  // load place `index` of the detail card and repaint
  // confirm false: Remove Place was held, so remove without asking.
  void promptRemovePlace(bool confirm = true);
  void removePlaceNow(const std::string& word, int index);
  void deleteSelected();
  void resolveDetailPosition();
  void renderList();
  void renderDetail();

  // Single-char status glyph for the row (mastered/suspended/new/due/box digit).
  static const char* glyphFor(const FlashcardDeck::Entry& e, uint32_t today);

  // Rows the last render drew, so a tap can pick one (see ListTouchTarget).
  ListTouchTarget listTouch_;
  // Left swipe on a row reveals a trash button; tapping it opens the delete-confirm mode.
  SwipeDeleteReveal swipeDelete_;

  // Touch boards draw no button-hint strip, so each hint gets an on-screen button instead
  // (same bar as FlashcardReviewActivity's).
  enum class Tap : uint8_t { Back, Flip, GoToPage, Delete, Cancel, ConfirmDelete, NextPlace, RemovePlace };
  static constexpr int MAX_TAP_ACTIONS = 4;
  static constexpr int TAP_BUTTON_PADDING_Y = 12;
  static constexpr int TAP_BUTTON_GAP = 10;
  bool tapBar = false;
  int buildTapActions(Tap* actions, const char** labels) const;
  Rect tapBarRect() const;
  int tapBarReserve() const;  // height the bar takes from the bottom of the content area
  void drawTapBar(int filledIdx = -1);
  bool handleTapBar();
  // The on-screen button under a finger still down, drawn filled until it lifts.
  ButtonPress tapPress_;
  void paintTapBar(int filledIdx);  // redraws just the bar, `filledIdx` filled
  void runTapAction(Tap action, bool held = false);
};
