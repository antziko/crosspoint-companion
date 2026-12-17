#include "FlashcardListActivity.h"

#include <Epub.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "CrossPointSettings.h"
#include "DictionaryDefinitionActivity.h"
#include "MappedInputManager.h"
#include "ReadingTimeHistory.h"  // readingHistoryDayIndex
#include "activities/TouchActionBar.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/Dictionary.h"
#include "util/DictionaryActivityUtils.h"
#include "util/FlashcardCardFace.h"
#include "util/ListSwipeScroll.h"
#include "util/LookupMarks.h"

const char* FlashcardListActivity::glyphFor(const FlashcardDeck::Entry& e, uint32_t /*today*/) {
  if (FlashcardDeck::isSuspended(e.box)) return "~";        // set aside
  if (e.misses >= FlashcardDeck::HARD_MISSES) return "?";   // hard: missed often
  if (e.box == FlashcardDeck::INBOX_BOX) return "+";        // Inbox, not studied yet
  if (FlashcardDeck::isMastered(e.box)) return "#";         // mastered
  return e.box == FlashcardDeck::LEARNING_BOX ? "1" : "2";  // Learning, Familiar
}

void FlashcardListActivity::onEnter() {
  Activity::onEnter();

  // The detail card face renders through getDefinitionFontId() (FlashcardCardFace.cpp:198),
  // so the dictionary's size needs the same font residency the definition viewer arranges.
  DictUtils::ensureCardFontResident(renderer);

  // Resolve today in the user's local calendar day (same convention as reading
  // stats / FlashcardReviewActivity); 0 when the RTC is unavailable, which makes
  // the due/box glyphs fall back to box digits.
  uint8_t dayOfWeek = 0, day = 0, month = 0, hour = 0, minute = 0;
  uint16_t year = 0;
  clockOk = halClock.isAvailable() && halClock.getLocalDateTime(dayOfWeek, day, month, year, hour, minute);
  today = clockOk ? readingHistoryDayIndex(year, month, day) : 0;
  tapBar = mappedInput.hasTouch();

  refreshCount();
  if (openCard_ >= 0 && openCard_ < totalCount) {
    selectedIndex = openCard_;
    openDetail();
    // The deck changed since (a card added or deleted): the list at that place instead.
    if (phase == Phase::Detail && detail.word != openWord_) phase = Phase::List;
  }
  requestUpdate();
}

void FlashcardListActivity::refreshCount() {
  deckTotal_ = FlashcardDeck::count(cachePath);
  totalCount = boxFilter_ >= 0 ? FlashcardDeck::indicesInBox(cachePath, static_cast<uint8_t>(boxFilter_), filtered_)
                               : deckTotal_;
  windowStart = -1;  // invalidate cached page
  windowLen = 0;
}

const FlashcardDeck::Entry* FlashcardListActivity::entryAt(int uiIndex) {
  if (uiIndex < 0 || uiIndex >= totalCount) return nullptr;
  if (windowStart < 0 || uiIndex < windowStart || uiIndex >= windowStart + windowLen) {
    windowStart = uiIndex;  // drawList enters each page at its first index
    if (boxFilter_ >= 0) {
      const int n = std::min(WINDOW_CAP, totalCount - uiIndex);
      windowLen = FlashcardDeck::loadAt(cachePath, &filtered_[uiIndex], n, window, /*wordsOnly=*/true) == n ? n : 0;
    } else {
      windowLen = FlashcardDeck::loadWindow(cachePath, windowStart, WINDOW_CAP, window, /*wordsOnly=*/true);
    }
    FlashcardDeck::placeCounts(cachePath, window, windowLen, windowPlaces);
  }
  const int off = uiIndex - windowStart;
  if (off < 0 || off >= windowLen) return nullptr;
  return &window[off];
}

void FlashcardListActivity::openDetail() {
  if (selectedIndex < 0 || selectedIndex >= totalCount) return;
  // Load the selected card in full (excerpt + chapter) for the detail card face.
  const auto idx = static_cast<uint16_t>(deckIndex(selectedIndex));
  if (FlashcardDeck::loadAt(cachePath, &idx, 1, &detail, /*wordsOnly=*/false) < 1) return;
  placeCount_ = std::max(1, FlashcardDeck::placeCount(cachePath, detail.word));
  placeIndex_ = 0;
  // The reader's Back after Go to page reopens the place it went to.
  if (openPlace_ > 0 && openPlace_ < placeCount_ &&
      FlashcardDeck::loadPlace(cachePath, detail.word, openPlace_, detail)) {
    placeIndex_ = openPlace_;
  }
  openPlace_ = 0;
  resolveDetailPosition();
  phase = Phase::Detail;
  requestUpdate();
}

void FlashcardListActivity::showPlace(const int index) {
  if (index < 0 || index >= placeCount_) return;
  if (!FlashcardDeck::loadPlace(cachePath, detail.word, index, detail)) return;
  placeIndex_ = index;
  resolveDetailPosition();
  requestUpdate();
}

void FlashcardListActivity::promptRemovePlace(const bool confirm) {
  if (placeCount_ < 2) return;
  const std::string word = detail.word;
  const int index = placeIndex_;
  if (!confirm) {
    removePlaceNow(word, index);
    return;
  }
  startActivityForResultNoThrow<ConfirmationActivity>(
      [this, word, index](const ActivityResult& res) {
        if (res.isCancelled) {
          requestUpdate();
          return;
        }
        removePlaceNow(word, index);
      },
      renderer, mappedInput, tr(STR_REMOVE_PLACE_TITLE), word);
}

void FlashcardListActivity::removePlaceNow(const std::string& word, const int index) {
  if (FlashcardDeck::removePlace(cachePath, word, index)) {
    windowStart = -1;  // the list row's place count changed
    placeCount_ = std::max(1, FlashcardDeck::placeCount(cachePath, word));
    showPlace(std::min(index, placeCount_ - 1));
  }
  requestUpdate();
}

void FlashcardListActivity::flipDetail() {
  // Same rule as the review screen's flip: look the word up in the dictionary the card was
  // saved from, silently falling back to the active one when it is not installed. The two
  // screens must agree — opening the same card from the list and from a review should not
  // produce different definitions. Safe here for the same reason: loop() is the UI task and
  // the controller has nothing in flight (Dictionary.h:94-99).
  // Re-read first, for the same reason the review screen does: `detail` is a resident copy
  // and the definition screen may have written a new dictionary onto this card since.
  uint32_t recorded = 0;
  if (FlashcardDeck::cardDict(cachePath, detail.word, recorded)) detail.dictHash = recorded;
  DictUtils::applyCardDict(detail.dictHash);
  controller.startLookup(detail.word);
}

void FlashcardListActivity::jumpToDetailPage() {
  if (detailSpine < 0) return;
  FlashcardJumpResult jump;
  jump.spineIndex = static_cast<uint16_t>(detailSpine);
  jump.progress = detailProgress;
  // The word as the page prints it ("donned" for a card filed under "don"), as the underline.
  int surfaceLen = 0;
  const char* surface =
      FlashcardDeck::findSurfaceForm(detail.word.c_str(), static_cast<int>(detail.word.size()), detail.excerpt.c_str(),
                                     static_cast<int>(detail.excerpt.size()), &surfaceLen);
  if (!surface || surfaceLen <= 0) {
    surface = detail.word.c_str();
    surfaceLen = static_cast<int>(detail.word.size());
  }
  LookupMarks::Mark mark;
  if (LookupMarks::markFor(surface, surfaceLen, mark)) {
    jump.hasWord = true;
    jump.wordHash = mark.wordHash;
    jump.headHash = mark.headHash;
    jump.byteLen = mark.byteLen;
    jump.word = detail.word;
  }
  jump.cardIndex = selectedIndex;
  jump.place = placeIndex_;
  jump.panel = detailPanel;
  setResult(ActivityResult{jump});
  finish();
}

void FlashcardListActivity::deleteSelected() {
  FlashcardDeck::removeAt(cachePath, fileIndexOf(selectedIndex));
  refreshCount();
  deleteConfirmMode = false;
  if (selectedIndex >= totalCount) {
    selectedIndex = std::max(0, totalCount - 1);
  }
  requestUpdate();
}

// The card records its chapter by TOC title plus a "page/pageCount" token from the layout it
// was saved under, so the jump lands on the first spine carrying that title at the same
// fraction of the chapter. The fraction aims at the middle of the card's page slice: its
// pageCount may have been a mid-build estimate, and the start of the slice then falls on
// the page before the word.
void FlashcardListActivity::resolveDetailPosition() {
  detailSpine = -1;
  detailPanel = -1;
  if (pageBook_) {
    // The place's last number is its 1-based page and the number before it, when there is one,
    // its 1-based panel, whatever words the translation sets round them.
    const std::string& field = detail.chapter;
    const auto numberBefore = [&field](size_t& end) {
      while (end > 0 && (field[end - 1] < '0' || field[end - 1] > '9')) end--;
      size_t start = end;
      while (start > 0 && field[start - 1] >= '0' && field[start - 1] <= '9' && end - start < 6) start--;
      const int value = start < end ? atoi(field.substr(start, end - start).c_str()) : 0;
      end = start;
      return value;
    };
    size_t end = field.size();
    const int page = numberBefore(end);
    const int panel = numberBefore(end);
    if (page >= 1) {
      detailSpine = page - 1;
      detailProgress = 0.0f;
      if (panel >= 1) detailPanel = panel - 1;
    }
    return;
  }
  if (!book) return;
  int titleLen = static_cast<int>(detail.chapter.size());
  int page = 0;
  int pageCount = 0;
  FlashcardDeck::parseChapterPage(detail.chapter.c_str(), static_cast<int>(detail.chapter.size()), &titleLen, &page,
                                  &pageCount);
  const bool hasPage = page >= 1 && pageCount >= 1;
  const std::string_view field(detail.chapter.data(), detail.chapter.size());
  const std::string_view title(detail.chapter.data(), static_cast<size_t>(titleLen));
  const int tocCount = book->getTocItemsCount();
  for (int i = 0; i < tocCount; i++) {
    const std::string toc = book->getTocItem(i).title;
    bool match = toc == title;
    // A card with no page saved: an older one, or one whose long title the chapter cap cut,
    // with or without a stub of the page token after it ("...Rules 9"). Matched by prefix.
    if (!match && !hasPage && toc.size() >= kMinTitlePrefix && field.size() >= kMinTitlePrefix) {
      match = (field.size() > toc.size() && field.substr(0, toc.size()) == toc && field[toc.size()] == ' ') ||
              (toc.size() > field.size() && std::string_view(toc).substr(0, field.size()) == field);
    }
    if (!match) continue;
    detailSpine = book->getSpineIndexForTocIndex(i);
    // No page saved: the chapter start, from where the reader searches the whole chapter.
    detailProgress =
        hasPage ? (static_cast<float>(std::min(page, pageCount)) - 0.5f) / static_cast<float>(pageCount) : 0.0f;
    return;
  }
  LOG_DBG("FCL", "'%s': chapter \"%s\" not in this book's TOC", detail.word.c_str(), detail.chapter.c_str());
}

void FlashcardListActivity::onExit() {
  controller.onExit();  // stops+joins the lookup task first: nothing may free fonts under it
  DictUtils::releaseDefinitionFont(renderer);
  Activity::onExit();
}

void FlashcardListActivity::onResume() {
  // A definition opened from the detail face releases the extra size on its way out, so the
  // card would draw at the reader's size again. Re-take it (no-op if still resident).
  DictUtils::ensureCardFontResident(renderer);
}

void FlashcardListActivity::loop() {
  if (controller.isActive()) {
    switch (controller.handleInput()) {
      case DictionaryLookupController::LookupEvent::FoundDefinition: {
        // Nothrow: ~4.8 KB pushed straight after the lookup's glyph prewarm. See the note at
        // the matching site in DictionaryWordSelectActivity — a bare new aborts the device.
        auto definition = makeUniqueNoThrow<DictionaryDefinitionActivity>(
            renderer, mappedInput, controller.getFoundWord(), controller.getFoundLocation(), true, cachePath,
            controller.getRecordHistory(), controller.getLookupWord(),
            DictionaryLookupController::toHistStatus(controller.getFoundStatus()));
        if (!definition) {
          LOG_ERR("FCL", "OOM: DictionaryDefinitionActivity");
          requestUpdate();
          break;
        }
        DictUtils::releaseCardFontForDefinition(renderer);
        startActivityForResult(std::move(definition), [this](const ActivityResult& result) {
          refreshCount();
          if (!result.isCancelled) {
            setResult(ActivityResult{});
            finish();
          } else {
            requestUpdate();  // back to the detail view
          }
        });
        break;
      }
      case DictionaryLookupController::LookupEvent::NotFoundDismissedBack:
        refreshCount();
        requestUpdate();
        break;
      case DictionaryLookupController::LookupEvent::NotFoundDismissedDone:
        setResult(ActivityResult{});
        finish();
        break;
      case DictionaryLookupController::LookupEvent::Cancelled:
        requestUpdate();
        break;
      default:
        break;
    }
    return;
  }

  // The on-screen buttons first: on a touch-only board they are the only route to these actions.
  if (handleTapBar()) return;

  // ----- Detail phase: Confirm looks up the live definition, Back returns. -----
  if (phase == Phase::Detail) {
    // A swipe steps through the places: left = next, right = previous. A right swipe from the
    // left edge stays Back.
    if (placeCount_ > 1 && !mappedInput.wasBackGesture()) {
      const auto swipe = mappedInput.wasSwipe();
      if (swipe == MappedInputManager::SwipeDir::Left || swipe == MappedInputManager::SwipeDir::Right) {
        const int step = swipe == MappedInputManager::SwipeDir::Left ? 1 : placeCount_ - 1;
        showPlace((placeIndex_ + step) % placeCount_);
        return;
      }
    }
    int tapX = 0;
    int tapY = 0;
    // A tap anywhere on the card flips it, like Confirm.
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(tapX, tapY)) {
      flipDetail();
      return;
    }
    // Left / Up: the next place; holding either removes the one on show.
    if (placeCount_ > 1) {
      const bool held = mappedInput.isPressed(MappedInputManager::Button::Left) ||
                        mappedInput.isPressed(MappedInputManager::Button::Up);
      const bool released = mappedInput.wasReleased(MappedInputManager::Button::Left) ||
                            mappedInput.wasReleased(MappedInputManager::Button::Up);
      if (placeHoldFired_) {
        if (released) placeHoldFired_ = false;
        return;
      }
      if (held && mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
        placeHoldFired_ = true;
        promptRemovePlace();
        return;
      }
      if (released) {
        showPlace((placeIndex_ + 1) % placeCount_);
        return;
      }
    }
    // Right on the front row; Down too, because the X4 Pro has only the side pair.
    if (detailSpine >= 0 && (mappedInput.wasReleased(MappedInputManager::Button::Right) ||
                             mappedInput.wasReleased(MappedInputManager::Button::Down))) {
      jumpToDetailPage();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      phase = Phase::List;
      requestUpdate();
      return;
    }
    return;
  }

  // ----- List phase -----
  if (totalCount == 0) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      DictUtils::cancelAndFinish(*this);
    }
    return;
  }

  // Swipe to delete, ahead of the delete mode: while the trash shows, input only hides it.
  if (!deleteConfirmMode) {
    const auto swipe = swipeDelete_.handle(
        mappedInput, renderer, listTouch_,
        [](void* self, const int row) { return row < static_cast<FlashcardListActivity*>(self)->totalCount; }, this);
    if (swipe.kind != SwipeDeleteReveal::Kind::None) {
      if (swipe.kind == SwipeDeleteReveal::Kind::Delete) {
        // The same Cancel/Delete prompt as the Confirm hold, answered from the tap bar. A held
        // trash skips it.
        selectedIndex = swipe.row;
        if (swipe.held) {
          deleteSelected();
          return;
        }
        deleteConfirmMode = true;
      }
      requestUpdate();
      return;
    }
  }

  // Long press Confirm: enter delete-confirm mode (fire at threshold).
  if (!deleteConfirmMode && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= Dictionary::LONG_PRESS_MS) {
    deleteConfirmMode = true;
    confirmReleaseConsumed = true;
    requestUpdate();
    return;
  }

  if (deleteConfirmMode) {
    // Consume the Confirm release that follows the threshold-fire.
    if (confirmReleaseConsumed && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      confirmReleaseConsumed = false;
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      deleteSelected();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      deleteConfirmMode = false;
      requestUpdate();
      return;
    }
    return;
  }

  const int totalItems = totalCount;
  const int pageItems = UITheme::getNumberOfItemsPerPage(renderer, true, false, true, false, tapBarReserve());

  buttonNavigator.onNextRelease([this, totalItems] {
    selectedIndex = ButtonNavigator::nextIndex(selectedIndex, totalItems);
    requestUpdate();
  });
  buttonNavigator.onPreviousRelease([this, totalItems] {
    selectedIndex = ButtonNavigator::previousIndex(selectedIndex, totalItems);
    requestUpdate();
  });
  buttonNavigator.onNextContinuous([this, totalItems, pageItems] {
    selectedIndex = ButtonNavigator::nextPageIndex(selectedIndex, totalItems, pageItems);
    requestUpdate();
  });
  buttonNavigator.onPreviousContinuous([this, totalItems, pageItems] {
    selectedIndex = ButtonNavigator::previousPageIndex(selectedIndex, totalItems, pageItems);
    requestUpdate();
  });
  // A swipe pages like a held side key, wrapping at both ends.
  if (const int step = listSwipeStep(mappedInput)) {
    selectedIndex = step > 0 ? ButtonNavigator::nextPageIndex(selectedIndex, totalItems, pageItems)
                             : ButtonNavigator::previousPageIndex(selectedIndex, totalItems, pageItems);
    requestUpdate();
  }

  // A tap on a row selects and activates it in one go, like the FUI list screens.
  // A tap is never a hold, so it cannot reach the long-press branch above.
  int tapX = 0;
  int tapY = 0;
  const int tappedRow = mappedInput.wasScreenTapped(tapX, tapY) ? listTouch_.touchRow(renderer, tapX, tapY) : -1;
  if (tappedRow >= 0) selectedIndex = tappedRow;

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || tappedRow >= 0) {
    openDetail();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    DictUtils::cancelAndFinish(*this);
    return;
  }
}

void FlashcardListActivity::displayList() {
  // Same fast/periodic-clean refresh cadence as LookedUpWordsActivity: FAST in
  // portrait; FAST + one HALF scrub every N moves in landscape to clear the
  // differential-waveform ghosting that accumulates with repeated up/down.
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

void FlashcardListActivity::render(RenderLock&&) {
  if (phase == Phase::Detail) {
    renderDetail();
  } else {
    renderList();
  }
}

void FlashcardListActivity::renderList() {
  renderer.clearScreen();
  if (controller.render()) return;

  const auto& metrics = UITheme::getInstance().getMetrics();

  const int pageItems =
      std::max(1, UITheme::getNumberOfItemsPerPage(renderer, true, false, true, false, tapBarReserve()));
  const int curPage = selectedIndex / pageItems + 1;
  const int totalPages = std::max(1, (totalCount + pageItems - 1) / pageItems);

  char titleBuf[64];
  const char* listName = tr(STR_FLASHCARDS_LIST);
  if (boxFilter_ == FlashcardDeck::INBOX_BOX) listName = tr(STR_FC_BOX_INBOX);
  if (boxFilter_ == FlashcardDeck::LEARNING_BOX) listName = tr(STR_FC_BOX_LEARNING);
  if (boxFilter_ == FlashcardDeck::FAMILIAR_BOX) listName = tr(STR_FC_BOX_FAMILIAR);
  if (boxFilter_ == FlashcardDeck::MASTERED_BOX) listName = tr(STR_FC_BOX_MASTERED);
  snprintf(titleBuf, sizeof(titleBuf), tr(STR_LOOKUP_HIST_HEADER_FORMAT), listName, static_cast<int>(totalCount),
           curPage, totalPages);
  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer), titleBuf);

  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  const int contentTop = safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;

  if (totalCount == 0) {
    const int midY = contentTop + (safe.y + safe.height - contentTop) / 2;
    renderer.drawCenteredText(UI_10_FONT_ID, midY, tr(STR_FLASHCARDS_EMPTY));
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    drawTapBar(tapPress_.pressed());
    displayList();
    return;
  }

  const int contentHeight = pageItems * metrics.listRowHeight;
  const uint32_t todayLocal = today;
  listTouch_.record(Rect{safe.x, contentTop, safe.width, contentHeight}, totalCount, selectedIndex);
  GUI.drawList(
      renderer, Rect{safe.x, contentTop, safe.width, contentHeight}, totalCount, selectedIndex,
      [this, todayLocal](int i) {
        const auto* e = entryAt(i);
        if (!e) return std::string();
        std::string row = std::string(glyphFor(*e, todayLocal)) + " " + e->word;
        // "  x3" lookups, "  2 places" places, "  x3 · 2 places" both.
        const int places = i >= windowStart && i < windowStart + windowLen ? windowPlaces[i - windowStart] : 1;
        char tag[48] = "";
        int n = 0;
        if (e->count > 1) n = snprintf(tag, sizeof(tag), "  x%lu", static_cast<unsigned long>(e->count));
        if (places > 1 && n >= 0 && n < static_cast<int>(sizeof(tag))) {
          n += snprintf(tag + n, sizeof(tag) - n, n > 0 ? " \xC2\xB7 " : "  ");
          if (n < static_cast<int>(sizeof(tag))) snprintf(tag + n, sizeof(tag) - n, tr(STR_FLASHCARD_PLACES), places);
        }
        row += tag;
        return row;
      },
      nullptr, nullptr, nullptr, false);
  swipeDelete_.draw(renderer);

  if (deleteConfirmMode) {
    char buf[128];
    const auto* sel = entryAt(selectedIndex);
    snprintf(buf, sizeof(buf), "%s: %s?", tr(STR_DELETE), sel ? sel->word.c_str() : "");
    GUI.drawPopup(renderer, buf);
    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_DELETE), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  drawTapBar(tapPress_.pressed());

  displayList();
}

void FlashcardListActivity::renderDetail() {
  renderer.clearScreen();
  if (controller.render()) return;

  const auto& metrics = UITheme::getInstance().getMetrics();

  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer), tr(STR_FLASHCARDS_LIST));

  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  const int contentTop = safe.y + metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int contentBottom = safe.y + safe.height - tapBarReserve();

  // Shared card face: bold word + excerpt (word underlined in context) + chapter.
  FlashcardCardFace::render(renderer, contentTop, contentBottom, safe.x, safe.width, detail.word, detail.excerpt,
                            detail.chapter,
                            /*showWord=*/true, detail.count, placeIndex_, placeCount_);

  // Status line, in the gap between the word header and the excerpt: the box, when it was last
  // reviewed, and how often it was missed.
  char statusBuf[96];
  if (FlashcardDeck::isSuspended(detail.box)) {
    snprintf(statusBuf, sizeof(statusBuf), "%s", tr(STR_FLASHCARD_SUMMARY_SUSPENDED));
  } else if (FlashcardDeck::isMastered(detail.box)) {
    snprintf(statusBuf, sizeof(statusBuf), "%s %d", tr(STR_FC_BOX_MASTERED),
             detail.box - FlashcardDeck::MASTERED_BOX + 1);
  } else if (detail.box == FlashcardDeck::LEARNING_BOX) {
    snprintf(statusBuf, sizeof(statusBuf), "%s", tr(STR_FC_BOX_LEARNING));
  } else if (detail.box == FlashcardDeck::FAMILIAR_BOX) {
    snprintf(statusBuf, sizeof(statusBuf), "%s", tr(STR_FC_BOX_FAMILIAR));
  } else {
    snprintf(statusBuf, sizeof(statusBuf), "%s", tr(STR_FC_BOX_INBOX));
  }
  size_t used = strlen(statusBuf);
  if (detail.box != FlashcardDeck::INBOX_BOX && clockOk && detail.lastDay > 0 && detail.lastDay <= today &&
      used < sizeof(statusBuf)) {
    const int ago = static_cast<int>(today - detail.lastDay);
    used += snprintf(statusBuf + used, sizeof(statusBuf) - used, " \xC2\xB7 ");
    if (used < sizeof(statusBuf)) {
      used += ago == 0 ? snprintf(statusBuf + used, sizeof(statusBuf) - used, "%s", tr(STR_FC_REVIEWED_TODAY))
                       : snprintf(statusBuf + used, sizeof(statusBuf) - used, tr(STR_FC_REVIEWED_AGO), ago);
    }
  }
  if (detail.misses > 0 && used < sizeof(statusBuf)) {
    used += snprintf(statusBuf + used, sizeof(statusBuf) - used, " \xC2\xB7 ");
    if (used < sizeof(statusBuf))
      snprintf(statusBuf + used, sizeof(statusBuf) - used, tr(STR_FC_MISSED_N), detail.misses);
  }
  // Box/due status sits at the very top of the content area, above the bold word
  // header (which the card face draws at contentTop + listRowHeight).
  renderer.drawCenteredText(UI_10_FONT_ID, contentTop, statusBuf, true, EpdFontFamily::ITALIC);

  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), tr(STR_FLASHCARD_FLIP), placeCount_ > 1 ? tr(STR_NEXT_PLACE) : "",
                            detailSpine >= 0 ? tr(STR_GO_TO_PAGE) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  drawTapBar(tapPress_.pressed());

  displayList();
}

int FlashcardListActivity::buildTapActions(Tap* actions, const char** labels) const {
  if (!tapBar) return 0;
  int count = 0;
  const auto add = [&](const Tap action, const char* label) {
    if (count >= MAX_TAP_ACTIONS) return;
    actions[count] = action;
    labels[count] = label;
    ++count;
  };
  // Hint-strip order. Select needs no button in the list: a tap on a row opens it, and Back is a
  // swipe right.
  if (phase == Phase::Detail) {
    add(Tap::Flip, tr(STR_FLASHCARD_FLIP));
    if (detailSpine >= 0) add(Tap::GoToPage, tr(STR_GO_TO_PAGE));
    if (placeCount_ > 1) {
      // The card itself is still deleted from the list (a swipe on its row).
      add(Tap::NextPlace, tr(STR_NEXT_PLACE));
      add(Tap::RemovePlace, tr(STR_REMOVE_PLACE));
    } else {
      // Long-press Confirm on the list deletes; a finger has no Confirm to hold.
      add(Tap::Delete, tr(STR_DELETE));
    }
  } else if (deleteConfirmMode) {
    add(Tap::Cancel, tr(STR_CANCEL));
    add(Tap::ConfirmDelete, tr(STR_DELETE));
  }
  return count;
}

int FlashcardListActivity::tapBarReserve() const {
  Tap actions[MAX_TAP_ACTIONS];
  const char* labels[MAX_TAP_ACTIONS];
  if (!tapBar || buildTapActions(actions, labels) == 0) return 0;
  return renderer.getLineHeight(UI_10_FONT_ID) + TAP_BUTTON_PADDING_Y * 2 +
         UITheme::getInstance().getMetrics().verticalSpacing;
}

Rect FlashcardListActivity::tapBarRect() const {
  if (!tapBar) return Rect{};
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int height = renderer.getLineHeight(UI_10_FONT_ID) + TAP_BUTTON_PADDING_Y * 2;
  const int inset = metrics.contentSidePadding;
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int y = safe.y + safe.height - metrics.verticalSpacing - height;
  return Rect{safe.x + inset, y, safe.width - inset * 2, height};
}

void FlashcardListActivity::drawTapBar(const int filledIdx) {
  Tap actions[MAX_TAP_ACTIONS];
  const char* labels[MAX_TAP_ACTIONS];
  const int count = buildTapActions(actions, labels);
  if (count <= 0) return;
  const Rect bar = tapBarRect();
  const int step = bar.width / count;
  const int width = step - TAP_BUTTON_GAP;
  for (int i = 0; i < count; ++i) {
    TouchActionBar::drawButton(renderer, UI_10_FONT_ID, bar.x + step * i, bar.y, width, bar.height, labels[i],
                               i == filledIdx);
  }
}

void FlashcardListActivity::paintTapBar(const int filledIdx) {
  const Rect bar = tapBarRect();
  RenderLock lock;
  drawTapBar(filledIdx);
  renderer.displayWindowRegion(bar.x, bar.y, bar.width, bar.height);
}

bool FlashcardListActivity::handleTapBar() {
  Tap actions[MAX_TAP_ACTIONS];
  const char* labels[MAX_TAP_ACTIONS];
  const int count = buildTapActions(actions, labels);
  if (count <= 0) return false;
  const Rect bar = tapBarRect();
  // A touch in the gap between two buttons belongs to neither.
  const ButtonRow row{bar.x, bar.y, bar.width, bar.height, count, TAP_BUTTON_GAP};
  const ButtonPress::Result r = tapPress_.poll(mappedInput, &ButtonRow::hit, &row, /*holds=*/true);
  switch (r.event) {
    case ButtonPress::Event::Pressed:
      paintTapBar(r.index);
      return true;
    case ButtonPress::Event::Released:
      paintTapBar(-1);
      return false;
    case ButtonPress::Event::None:
      return false;
    case ButtonPress::Event::Held:
    case ButtonPress::Event::Tapped:
      break;
  }
  runTapAction(actions[r.index], r.event == ButtonPress::Event::Held);
  return true;
}

void FlashcardListActivity::runTapAction(const Tap action, const bool held) {
  switch (action) {
    case Tap::Back:
      if (phase == Phase::Detail) {
        phase = Phase::List;
        requestUpdate();
      } else {
        DictUtils::cancelAndFinish(*this);
      }
      break;
    case Tap::Flip:
      flipDetail();
      break;
    case Tap::GoToPage:
      jumpToDetailPage();
      break;
    case Tap::Delete:
      // The detail card is the selected row, so the list's confirm prompt deletes it. Held: no prompt.
      phase = Phase::List;
      if (held) {
        deleteSelected();
        break;
      }
      deleteConfirmMode = true;
      confirmReleaseConsumed = false;
      requestUpdate();
      break;
    case Tap::Cancel:
      deleteConfirmMode = false;
      requestUpdate();
      break;
    case Tap::ConfirmDelete:
      deleteSelected();
      break;
    case Tap::NextPlace:
      showPlace((placeIndex_ + 1) % placeCount_);
      break;
    case Tap::RemovePlace:
      promptRemovePlace(/*confirm=*/!held);
      break;
  }
}
