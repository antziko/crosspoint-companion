#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include "util/LookupMarks.h"

struct WifiResult {
  bool connected = false;
  std::string ssid;
  std::string ip;
};

struct KeyboardResult {
  std::string text;
};

struct MenuResult {
  int action = -1;
  uint8_t orientation = 0;
  uint8_t pageTurnOption = 0;
};

struct ChapterResult {
  int spineIndex = 0;
  std::string anchor;
};

struct PercentResult {
  int percent = 0;
};

struct IntervalResult {
  uint32_t value = 0;
};

struct PageResult {
  uint32_t page = 0;
  int panel = -1;  // a manga panel to zoom to, -1 for the whole page
};

struct ProgressChangeResult {
  int spineIndex = 0;
  int page = 0;
  int totalPages = 0;
  std::string xpath;
  float percentage = 0.0f;
  bool hasSavedProgress = false;
};

enum class NetworkMode;

struct NetworkModeResult {
  NetworkMode mode;
};

enum class SyncScope;

struct SyncScopeResult {
  SyncScope scope;
};

struct FootnoteResult {
  std::string href;
  // page->links index of the chosen link, so the reader can read its index entry (with the page
  // before, where an entry can begin); -1 when unknown.
  int linkIndex = -1;
};

struct WordResult {
  std::string word;
};

struct FilePathResult {
  std::string path;
};

struct BookmarkResult {
  uint16_t spineIndex = 0;
  float progress = 0.0f;
  uint16_t paragraphIndex = std::numeric_limits<uint16_t>::max();
  // Exact character position in the chapter, 0 when unknown. Preferred over the paragraph
  // when set: see Bookmark::visibleTextOffset.
  uint32_t visibleTextOffset = 0;
  // Bookmark::imageIndex: the image an image-only page bookmark shows, UINT16_MAX for none.
  uint16_t imageIndex = std::numeric_limits<uint16_t>::max();
  // The mark's opening words (a quote's text, or the top of a bookmarked page), so the reader
  // can open the page that prints them. Empty when the mark saved none.
  std::string snippet;
  bool quote = false;
};

// Font picked in FontSelectionActivity. When isBuiltin, builtinIndex is the
// built-in family index; otherwise sdFamilyName names the chosen SD-card family.
struct FontSelectionResult {
  bool isBuiltin = true;
  uint8_t builtinIndex = 0;
  std::string sdFamilyName;
};

// A text range selected in DictionaryWordSelectActivity's HighlightRange mode, to be
// saved as a quote. Word indices are page-local (flat indices into the page's word list);
// the spine + progress anchor is supplied by the reader from its current page context.
// previewText is the joined selected text (the caller caps length when storing).
// A saved highlight on the page word select shows, in character tokens: hi past the page's last
// token runs on to the next page. bmIndex is its BOOKMARKS index.
struct SelectPageHighlight {
  uint16_t lo = 0;
  uint16_t hi = 0;
  uint8_t bmIndex = 0;
  bool crossesPage = false;  // starts or ends on another page
};

struct HighlightRangeResult {
  int startWordIndex = -1;
  int endWordIndex = -1;
  std::string previewText;
  // Select mode's edits to saved highlights, as BOOKMARKS indices valid while the store's clock
  // still reads marksClock: remove deletes them and saves nothing; otherwise this range replaces them.
  static constexpr uint8_t kMaxEdits = 16;
  bool remove = false;
  uint8_t editCount = 0;
  uint8_t editMarks[kMaxEdits] = {};
  uint32_t marksClock = 0;
};

// Outcome of an INLINE flashcard review (the reader's "review while reading" interruption).
// `skipped` distinguishes a Back-out from a finished pass, since the two defer the next review
// by different amounts. The tally is carried so the reader can summarise it in a toast over the
// page instead of the review screen spending a full refresh on a summary page.
struct FlashcardReviewResult {
  bool skipped = false;
  uint8_t reviewed = 0;
  uint8_t correct = 0;
  uint8_t mastered = 0;
};

// Go to page on a flashcard: the chapter position the card recorded, plus the word itself so the
// reader can settle on the nearby page that actually prints it after a re-layout.
struct FlashcardJumpResult {
  uint16_t spineIndex = 0;
  float progress = 0.0f;
  bool hasWord = false;
  uint32_t wordHash = 0;
  uint32_t headHash = 0;
  uint16_t byteLen = 0;
  std::string word;    // the card, so the reader can save the page it found the word on
  int cardIndex = -1;  // the card's place in the list (newest first), for the reader's Back
  int place = 0;       // which of the card's places (FlashcardDeck::placeCount) the jump opens
  int panel = -1;      // a manga card saved in panel zoom: the 0-based panel to reopen
};

// A highlight range stepped past the page's last word: the reader turns the page and opens
// HighlightRange again there with the range already running. startWordIndex is the range's
// first character token on this page, pageTokenCount the page's token count (the index
// space PageTokenScan defines), previewText this page's part of the quote.
struct HighlightContinueResult {
  int startWordIndex = -1;
  int pageTokenCount = 0;
  std::string previewText;
};

// The gloss box stepped past the first or last word: turn the page and reopen word select there.
struct GlossPageTurnResult {
  bool forward = true;
  // Characters of the new page the edge word's joined gloss already showed.
  uint8_t skipChars = 0;
  // The page turned to had no word the box stops on (all the book's other language): turn on.
  bool passedEmpty = false;
};

// An action picked on word select's Select-mode bar that the reader carries out itself.
// Bookmark: bookmark the page. DeleteMark: remove the card or highlight under the held word.
struct SelectionActionResult {
  // LookUpGloss: reopen word select in lookup mode on the word at (x, y), so the gloss box shows it.
  enum class Action : uint8_t { DeleteMark, LookUpGloss };
  Action action = Action::DeleteMark;
  int16_t x = -1;
  int16_t y = -1;
  // DeleteMark on a card word-select found itself (any underlined word, not only the held one).
  bool hasMark = false;
  LookupMarks::Mark mark{};
  char word[40] = {};        // NUL-terminated, cut on a codepoint boundary
  bool skipConfirm = false;  // DeleteMark: Remove was held, delete without asking
};

using ResultVariant =
    std::variant<std::monostate, WifiResult, KeyboardResult, MenuResult, ChapterResult, PercentResult, IntervalResult,
                 PageResult, ProgressChangeResult, NetworkModeResult, FootnoteResult, WordResult, FilePathResult,
                 BookmarkResult, FontSelectionResult, HighlightRangeResult, SyncScopeResult, FlashcardReviewResult,
                 FlashcardJumpResult, GlossPageTurnResult, HighlightContinueResult, SelectionActionResult>;

struct ActivityResult {
  bool isCancelled = false;
  ResultVariant data;

  explicit ActivityResult() = default;

  template <typename ResultType>
    requires std::is_constructible_v<ResultVariant, ResultType&&>
  // cppcheck-suppress noExplicitConstructor
  ActivityResult(ResultType&& result) : data{std::forward<ResultType>(result)} {}
};

using ActivityResultHandler = std::function<void(const ActivityResult&)>;
