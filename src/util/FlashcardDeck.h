#pragma once

#include <cstdint>
#include <string>

class HalFile;  // fwd-decl: rewriteDeck's callbacks take a HalFile& (defined in <HalStorage.h>)

// Per-book spaced-repetition flashcard deck. Stored as
// <cachePath>/dictionary_flashcards.txt, one card per line:
//
//     word|box|dueDay|chapter|version|excerpt
//
// - word    : headword/phrase (the dictionary lookup word).
// - box     : Leitner box 0..5, or 255 (RETIRED) once graduated.
// - dueDay  : days-since-2000 (readingHistoryDayIndex); 0 = new/never scheduled.
// - chapter : TOC chapter title the word was looked up in (pipe-stripped, may be
//             empty). Delimited field, never the remainder, so it must not '|'.
// - version : per-word Lamport version for cross-device sync (0 = legacy/unset).
//             Bumped on enroll; preserved by grade/suspend (schedule is local).
// - excerpt : page-local sentence the word was looked up from (may be empty).
//             The remainder of the line, so an embedded '|' here is harmless. A
//             bilingual book appends kTranslationSep + the book's translation.
//
// Legacy lines upgrade cleanly: a 5-field "word|box|dueDay|chapter|excerpt" (no
// version) parses with version 0 (the field between chapter and excerpt is read
// as a version only when it is all-digits), and a 4-field "word|box|dueDay|
// excerpt" (no chapter) parses with empty chapter + version 0.
//
// The card BACK face is never stored: it is the live dictionary definition,
// re-rendered on demand by DictionaryLookupController. Only the front context
// (word + chapter + excerpt) and the Leitner schedule live here.
//
// Cards are enrolled at the in-book lookup gesture (the sole site with page
// context for the excerpt) and graded during a review session.
//
// Cross-device sync: card CONTENT (word + chapter + excerpt) is synced via the
// KOSync stats "fc" blob, Lamport-versioned exactly like LookupHistory's "dh".
// The SRS SCHEDULE (box/dueDay) is never synced -- a received card is box-0/new
// and studied on each device's own clock. Sidecars hold the sync state:
//   dictionary_flashcards.ver   Lamport clock (one int)
//   dictionary_flashcards.tomb  deleted "word|VER" tombstones
//   dictionary_flashcards.sync  "lastVer cursorIndex lastDeviceCount tombCursorIndex" watermark
// The deck file stays the single source of per-word versions (inline, above).
//
// Every mutator streams the file line-by-line through a fixed stack buffer and
// never materializes the deck in RAM (the same OOM discipline as LookupHistory:
// this runs while the EPUB reader is resident and the largest free block can be
// a few KB; with -fno-exceptions a failed std::vector/std::string growth there
// aborts the firmware). The read buffer is larger here (512 vs LookupHistory's
// 256) because lines carry an excerpt.
class FlashcardDeck {
 public:
  // Backing-file name inside a book's cache dir.
  static constexpr char FILE_NAME[] = "dictionary_flashcards.txt";

  // Leitner schedule: interval (days) applied when a card is promoted INTO each
  // box. Box 0 is the new/relearn slot; its 1-day interval is what a lapse buys.
  // A clean run is new -> +3d -> +7d -> mastered: three correct recalls over ten
  // days, short enough that a word finishes while the book is still being read.
  // Decks carrying cards in higher boxes from the older six-box ladder are handled
  // by applyGrade's clamp -- they graduate on their next correct recall.
  // constexpr -> flash (CLAUDE.md rule 6), integer-only.
  static constexpr uint16_t BOX_INTERVAL_DAYS[3] = {1, 3, 7};
  static constexpr uint8_t TOP_BOX = 2;
  static constexpr uint8_t RETIRED = 255;    // graduated; never scheduled again.
  static constexpr uint8_t SUSPENDED = 254;  // set aside by the user; never
                                             // scheduled until explicitly
                                             // unsuspended (or cleared on PC).

  // Excerpt is capped so a line fits the 512-byte streaming buffer with room to
  // spare for the word + the box/dueDay/chapter fields (~40 + CHAPTER_MAX 128 + 280).
  static constexpr int EXCERPT_MAX = 280;
  // A bilingual book's excerpt is the sentence, this separator (U+2029 PARAGRAPH SEPARATOR),
  // then the book's translation of it. It survives sanitizeField (no byte below 0x20) and the
  // sync blob unchanged; findSurfaceForm and the card face read only the part before it.
  static constexpr char kTranslationSep[] = "\xe2\x80\xa9";
  static constexpr int kTranslationSepLen = 3;
  // Bytes of `excerpt` before the translation separator (all of it when there is none).
  static int sourceLength(const char* excerpt, int len);
  // The book's furigana in the sentence, as Unicode interlinear annotation: U+FFF9 base U+FFFA
  // reading U+FFFB. Matching reads the base text only (stripRuby).
  static constexpr char kRubyOpen[] = "\xef\xbf\xb9";
  static constexpr char kRubySep[] = "\xef\xbf\xba";
  static constexpr char kRubyClose[] = "\xef\xbf\xbb";
  static constexpr int kRubyMarkLen = 3;
  // [in, in + len) without its annotations into `out` (room for `cap` bytes plus a NUL); returns
  // the length written. `visit`, when given, is called per annotation with its base range in the
  // output and its reading in the input.
  using RubyVisitor = void (*)(void* ctx, int baseStart, int baseEnd, const char* reading, int readingLen);
  static int stripRuby(const char* in, int len, char* out, int cap, RubyVisitor visit = nullptr, void* ctx = nullptr);
  // Holds the TOC title plus the " page/pageCount" token the reader appends; a cap that cuts
  // the token leaves the card unanchored (no page underline, no Go to page).
  static constexpr int CHAPTER_MAX = 128;

  // Cross-device sync ("fc" blob): adaptive per-sync slice cap bounds, in bytes.
  // The blob is bounded by a card *count* (it stops when the next card would
  // overflow the cap), so a large deck propagates over several syncs instead of
  // one huge blob. The floor keeps the upload contig-safe and the GET aggregate
  // small when heap is low / many devices share the GET; the ceiling speeds
  // backfill when heap is high / few devices. See adaptiveSliceCap().
  static constexpr size_t FC_SLICE_FLOOR = 2048;
  static constexpr size_t FC_SLICE_CEIL = 6144;

  // DueFirst/AllShuffled are the two normal review orders. Suspended is a
  // dedicated pass over set-aside cards (box==SUSPENDED) for unsuspending them;
  // it is never persisted as the default scope.
  enum class SessionScope : uint8_t { DueFirst = 0, AllShuffled = 1, Suspended = 2 };

  struct Entry {
    std::string word;
    uint8_t box = 0;
    uint32_t dueDay = 0;
    std::string chapter;
    std::string excerpt;
    uint32_t version = 0;   // per-word Lamport version (sync); 0 for legacy lines
    uint32_t count = 1;     // local lookup count (times re-enrolled); 1 for legacy lines
    uint32_t dictHash = 0;  // dictionary the card was saved from; 0 = unrecorded -> use active
  };

  // Deck-wide review stats, computed in one streaming pass (no materialization).
  // `boxHist[b]` counts cards currently in box b (0..TOP_BOX); retired cards are in
  // `mastered`, suspended cards in `suspended` -- neither is in the histogram. An
  // over-range box from an older, longer ladder counts into the top bucket.
  // `due` counts isDue() cards; `nextDueDay` is the soonest future scheduled day
  // (> today, non-retired), 0 if none.
  struct Stats {
    int total = 0;
    int due = 0;
    int mastered = 0;
    int suspended = 0;
    int boxHist[TOP_BOX + 1] = {};
    uint32_t nextDueDay = 0;
  };

  // --- Leitner core (pure, no I/O -- directly unit-testable) ----------------

  // Apply one graded recall in place, re-scheduling dueDay to
  // `today + BOX_INTERVAL_DAYS[box]` (untouched on graduation).
  //   miss           -> demote ONE box (0 stays 0), not a reset: on a three-step
  //                     ladder a full reset would make one lapse cost the whole run.
  //   hit at TOP_BOX -> RETIRED (graduated).
  //   hit on a card being shown for the FIRST time (box 0, never scheduled)
  //                  -> promote TWO boxes: the reader already knew the word, so it
  //                     should not occupy three review slots to prove it.
  //   any other hit  -> promote one box.
  // A box above TOP_BOX (a card left over from the older six-box ladder) is clamped
  // to TOP_BOX first, so it graduates on its next correct recall. RETIRED/SUSPENDED
  // are returned untouched -- neither is ever scheduled, so neither should be graded.
  static void applyGrade(uint8_t& box, uint32_t& dueDay, bool correct, uint32_t today);

  // A card is due if it is not retired and either never scheduled (dueDay==0)
  // or its due day has arrived.
  static bool isDue(uint8_t box, uint32_t dueDay, uint32_t today);
  static bool isMastered(uint8_t box) { return box == RETIRED; }
  static bool isSuspended(uint8_t box) { return box == SUSPENDED; }

  // --- Deck store -----------------------------------------------------------

  // Enroll `word` with `excerpt` + `chapter` as a fresh box-0 / dueDay-0 (new)
  // card. If the word is already in the deck its prior row is dropped and
  // re-appended as newest, resetting it to box 0 / new. Each of excerpt and
  // chapter is overwritten only when the new value is non-empty (a re-lookup
  // from the history list passes ""), so a re-enroll without page context keeps
  // the original context. Values are control-char-stripped and capped
  // (EXCERPT_MAX / CHAPTER_MAX); chapter additionally has '|' stripped.
  //
  // dictHash is DictionaryRegistry::nameHash() of the dictionary the lookup resolved through,
  // so the card's back face can be rendered in THAT dictionary later instead of whatever is
  // active at review time. 0 = unrecorded, which falls back to the active dictionary. Like
  // excerpt/chapter it is overwritten only when non-zero, so a re-lookup from the history list
  // (which has no dictionary context) keeps the original association.
  //
  // A re-enroll KEEPS the card's box and dueDay: enrollment is automatic on every lookup, so
  // looking a word up again is not evidence of a failed recall (grading it wrong in review is,
  // and that path already resets the box). This matches updateRemoteCard, which keeps the local
  // schedule when the identical re-enroll arrives from a peer.
  //
  // Returns false without touching the deck for a DictStopwords closed-class word, matching the
  // filter LookupHistory::addWordIf applies — the history log and the deck capture the same set.
  //
  // nowMs / windowMs throttle the RE-COUNT: a re-enroll of the same word in the same book within
  // windowMs of the previous one is a no-op and returns true (the card is present and already
  // current). windowMs 0 disables the throttle, which is what every caller without a clock — and
  // every host test — uses. Suppressing also skips the deck rewrite a re-enroll otherwise costs.
  static bool enroll(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                     const std::string& chapter = "", uint32_t dictHash = 0, uint32_t nowMs = 0, uint32_t windowMs = 0);

  // Forget every recorded enroll time. Called when a card is deleted, so re-looking the word up
  // immediately re-creates it rather than being throttled against the card that no longer exists.
  static void clearEnrollCooldown();

  // Set only the dictionary association for `word`, leaving its content and its local
  // schedule untouched. Two callers: mergeBlob applying an incoming 'D' line, and the
  // definition screen when the user picks a dictionary for the word on show.
  //
  // Scans before rewriting, so it is cheap to call speculatively: returns false without
  // any I/O when the word has no card, and true without any I/O when the association is
  // already what was asked for. Only a genuine change costs a deck rewrite.
  static bool setCardDict(const std::string& cachePath, const std::string& word, uint32_t dictHash);

  // Set the page token on `word`'s chapter field to `page`/`pageCount`, where Go to page found
  // the word, appending one to a card that has none. Local only (version kept). True only when
  // it rewrote the card: false when it already matches, or when the token would not fit beside
  // the title (a title cut by the cap).
  static bool setCardPage(const std::string& cachePath, const std::string& word, int page, int pageCount);

  // Read the dictionary association recorded for `word`, without touching the deck.
  //
  // Returns false when the word has no card at all; true otherwise, with outDictHash set to the
  // recorded value (0 = the card exists but records no dictionary, i.e. a legacy line or one
  // enrolled before the association existed). outDictHash is left alone when this returns false.
  //
  // Callers need this to tell "this dictionary is already the card's" from "this card has none":
  // setCardDict collapses both into a bool and cannot be used to ask. One streaming pass that
  // stops at the match, so it is cheap enough to run before a lookup.
  //
  // outCount, when given, also receives the card's lookup count -- the pass already parses the
  // whole line, so the field is free here and a separate query would be a second read of the same
  // file. Untouched when this returns false. A legacy line with no count field reads as 1.
  static bool cardDict(const std::string& cachePath, const std::string& word, uint32_t& outDictHash,
                       uint32_t* outCount = nullptr);

  // Every card's word and recorded dictionary (0 = none), in one streaming pass; `fn` returns
  // false to stop. For the gloss box, which reads a card's word in the card's own dictionary.
  static bool forEachCardDict(const std::string& cachePath,
                              bool (*fn)(void* ctx, const char* word, int wordLen, uint32_t dictHash), void* ctx);

  // Total card count without materializing the deck (one streaming pass).
  static int count(const std::string& cachePath);

  // Deck-wide review stats in one streaming pass (for the pre-session overview).
  static Stats computeStats(const std::string& cachePath, uint32_t today);

  // True if at least one card is due. Same streaming pass as computeStats but stops at
  // the first hit, so it does not read the whole deck when a due card is near the front.
  // For the reader's inline-review gate, which asks per review interval rather than per
  // page turn -- computeStats' full histogram would be wasted work there.
  static bool hasDueCards(const std::string& cachePath, uint32_t today);

  // Fill out[0..n) with up to `n` cards newest-first starting at newest-first
  // index `startNewest` (0 = most recently enrolled). One streaming pass.
  // Returns the number actually filled. When `wordsOnly` is true, only
  // word/box/dueDay are populated (chapter/excerpt left empty) -- the list view
  // shows word + box glyph only, so skipping the two excerpt/chapter string
  // assignments per row keeps the window's heap at one allocation per row.
  static int loadWindow(const std::string& cachePath, int startNewest, int n, Entry* out, bool wordsOnly = false);

  // Remove the card at 0-based file index (oldest=0). Drops the row and writes a
  // version-stamped tombstone so the delete propagates on sync.
  static bool removeAt(const std::string& cachePath, int index);

  // Remove the card matching `word` (the by-word analogue of removeAt, matching
  // grade/suspend/unsuspend which all key on the word). Drops the matching row
  // and writes a version-stamped tombstone (delete propagates on sync). No-op if
  // the word is absent. Returns false on I/O failure.
  static bool remove(const std::string& cachePath, const std::string& word);

  // Grade the card for `word`: load its box/dueDay, apply applyGrade(), rewrite
  // the row in place (excerpt preserved, order unchanged). No-op if the word is
  // absent. Returns false on I/O failure.
  //
  // today == 0 (no clock) is a deliberate no-op returning false: with no date there is no
  // schedule to write, and buildSession has already dropped the due filter for the same
  // reason, so recording grades would let one card climb every box in a single sitting and
  // graduate without ever being spaced. Callers should present such a session as drill-only.
  static bool grade(const std::string& cachePath, const std::string& word, bool correct, uint32_t today);

  // Set `word` aside: rewrite its row with box=SUSPENDED and dueDay=0 (excerpt,
  // chapter and order preserved). A suspended card is skipped by every normal
  // review session (isDue / buildSession exclude it) until unsuspend(). No-op if
  // the word is absent. Returns false on I/O failure.
  static bool suspend(const std::string& cachePath, const std::string& word);

  // Reverse suspend(): rewrite `word`'s row back to a fresh card (box=0,
  // dueDay=0). The card re-enters the new-card pool -- its pre-suspend box is not
  // recoverable (it was overwritten by SUSPENDED). No-op if the word is absent.
  // Returns false on I/O failure.
  static bool unsuspend(const std::string& cachePath, const std::string& word);

  // Select up to `cap` cards for a review session, writing their newest-first
  // indices into out[0..cap). Returns the count selected. Pure SELECTION (no
  // shuffle): the caller shuffles the returned window for presentation -- this
  // keeps selection deterministic and host-testable.
  //   DueFirst (today>0): scheduled-and-due cards newest-first, then new
  //     (never-scheduled) cards fill any remaining budget.
  //   AllShuffled (or today==0, clock unavailable): any non-retired cards,
  //     newest-first, up to cap.
  static int buildSession(const std::string& cachePath, SessionScope scope, uint32_t today, int cap, uint16_t* out);

  // Stream each line of `path` through `fn` (fixed 512-byte line buffer, no
  // heap). `fn` returns false to stop early. Returns false iff the file could
  // not be opened. Public so the buildSession selection helpers (and tests) can
  // reuse the streaming primitive.
  static bool forEachLine(const std::string& path, bool (*fn)(void* ctx, const char* line, int len), void* ctx);

  // Split the in-chapter page token off a chapter field. The field is stored as
  // "<title> X/Y" (appended at enroll in EpubReaderActivity::openWordSelect); the token is
  // the last space-delimited run of digits and '/'. Returns true when one is present, with
  // *outTitleLen shortened to the bytes before the separating space.
  // False leaves every out param untouched: a legacy card, one synced from a peer, or one
  // whose title was long enough that the cap cut the token off.
  static bool parseChapterPage(const char* chapter, int len, int* outTitleLen, int* outPage, int* outPageCount);

  // The word as the page printed it — the excerpt token the card's headword came from.
  //
  // A "Did you mean?" lookup enrolls the card under the SUGGESTION (the controller overwrites
  // its lookup word before the enroll site sees it), so a card can read "pontificate" while
  // the page, and the card's own excerpt, read "pontifications". Both marks — the underline in
  // the excerpt and the one on the reader page — have to land on the printed form, and it is
  // already there in the excerpt, so it is recovered rather than stored: no deck format change,
  // and cards already on disk are covered.
  //
  // Returns a pointer INTO `excerpt` (never a copy) with *outLen set, or nullptr when nothing
  // qualifies. An exact occurrence of the headword always wins; failing that, and only for a
  // headword with no CJK, the excerpt token sharing the longest normalised prefix is taken when
  // that prefix is at least kSurfaceMinPrefix bytes and 70% of the shorter word.
  static const char* findSurfaceForm(const char* word, int wordLen, const char* excerpt, int excerptLen, int* outLen);

  // Shortest prefix that can carry a word family. Below this, "part"/"partition" style
  // coincidences outnumber real inflections.
  static constexpr int kSurfaceMinPrefix = 4;

  // Stream every card's (word, chapter title, in-chapter page) in file order — oldest first.
  // One pass, no materialization, nothing heap-allocated per card: for the reader's page
  // underline index, which needs the anchor of every card and the text of none.
  // `fn` returns false to stop early. Cards with no page token report page/pageCount 0. The
  // excerpt comes along because that is where the printed form of the word is recovered from
  // (findSurfaceForm), and re-reading the deck for it would be a second pass.
  // Returns false iff the deck could not be opened.
  static bool forEachCardAnchor(const std::string& cachePath,
                                bool (*fn)(void* ctx, const char* word, int wordLen, const char* title, int titleLen,
                                           int page, int pageCount, const char* excerpt, int excerptLen),
                                void* ctx);

  // --- Cross-device sync ("fc" blob; mirrors LookupHistory's "dh") -----------
  //
  // Wire format (one line each, '\n'-terminated):
  //   H<word>|<chapter>|<version>|<excerpt>   a card (content only, no schedule)
  //   T<word>|<version>                       a tombstone (delete)
  // Box/dueDay never go on the wire: a merged card is always box-0 / dueDay-0.

  // Outcome of a serialize pass (for upload bookkeeping + tests).
  struct BlobStats {
    int histCount = 0;            // phase-2 delta cards (new/changed since last upload)
    int rollCount = 0;            // phase-4 rolling-slice cards (re-broadcast heal)
    int tombCount = 0;            // phase-1 NEW tombstones (version > lastVer)
    int tombRollCount = 0;        // phase-3 rolling-slice tombstones (re-broadcast heal)
    uint32_t maxVer = 0;          // highest version emitted (advances the watermark)
    uint32_t nextCursor = 0;      // deck file index to resume the card rolling slice next time
    uint32_t nextTombCursor = 0;  // tomb file index to resume the tomb rolling slice next time
    bool truncated = false;       // a line did not fit the cap (rolling slice stopped)
  };

  // Upload watermark persisted in dictionary_flashcards.sync as four decimals
  // "lastVer cursorIndex lastDeviceCount tombCursorIndex". lastVer = highest version
  // known to be accepted by the server (delta filter). cursorIndex = where the rolling
  // card heal slice resumes. lastDeviceCount = devices seen on the last GET (caps
  // sizing). tombCursorIndex = where the rolling tomb heal slice resumes. The 4th field
  // is optional on read: a legacy 3-field file loads tombCursorIndex = 0 (no version
  // bump needed -- the format is whitespace-delimited and forward/backward tolerant).
  struct SyncWatermark {
    uint32_t lastVer = 0;
    uint32_t cursorIndex = 0;
    uint32_t lastDeviceCount = 0;
    uint32_t tombCursorIndex = 0;
  };

  // Adaptive per-sync slice cap from free heap + the last-seen device count.
  // Pure (no I/O) so it is directly unit-testable. Grows toward FC_SLICE_CEIL
  // when heap is high and few devices share the GET; clamps to FC_SLICE_FLOOR
  // otherwise; never lets deviceCount*(reserve+cap) approach the GET ceiling.
  static size_t adaptiveSliceCap(uint32_t freeHeap, uint32_t deviceCount);

  // Serialize the upload blob into out[0..cap): all tombstones first (delete
  // propagation), then changed cards (version > watermark, newest-first, low
  // latency for new enrollments), then a rolling slice of older cards from the
  // persisted cursor (heals a fresh device over successive syncs). Stops when a
  // card would overflow the cap. Returns bytes written; fills outStats.
  static size_t serializeForUpload(const std::string& cachePath, uint8_t* out, size_t cap, BlobStats* outStats);

  // Advance the watermark to the max version sent, persist the rolling cursor
  // and the device count -- ONLY after a confirmed PUT (a failed PUT re-sends
  // the same slice next time).
  static void commitUpload(const std::string& cachePath, const BlobStats& uploaded, uint32_t deviceCount);

  // Merge a remote "fc" blob, field-level + version-wins. A new word is appended
  // box-0/dueDay-0 with the wire content; an existing word newer on the wire has
  // its chapter/excerpt/version updated in place (box/dueDay/order preserved); a
  // tombstone newer than what we know removes the card + records the delete.
  // Raises the local Lamport clock past every version seen. Returns cards added;
  // *outDeleted (if non-null) gets the deletes applied.
  static int mergeBlob(const std::string& cachePath, const uint8_t* blob, size_t len, int* outDeleted = nullptr);

  // Liveness pump for mergeBlob — same contract as LookupHistory::setMergeProgressHook:
  // called once per blob line with progress in BYTES across both passes (total = 2 * len),
  // must not allocate or touch the deck files, and must rate-limit itself. Null by default.
  static void setMergeProgressHook(void (*fn)(void* ctx, size_t done, size_t total), void* ctx);

  // Read the upload watermark (exposed for the activity + tests).
  static SyncWatermark loadWatermark(const std::string& cachePath);

 private:
  static std::string filePath(const std::string& cachePath);
  static std::string tmpFilePath(const std::string& cachePath);

  // --- Sync sidecar paths + Lamport/tombstone helpers (clone LookupHistory) --
  static std::string verFilePath(const std::string& cachePath);
  static std::string tombFilePath(const std::string& cachePath);
  static std::string syncFilePath(const std::string& cachePath);
  // Lamport clock (dictionary_flashcards.ver). loadCounter reconstructs from the
  // max version across deck + tombstones if the .ver file is missing (legacy).
  static uint32_t loadCounter(const std::string& cachePath);
  static uint32_t nextVersion(const std::string& cachePath);
  static void observeVersion(const std::string& cachePath, uint32_t v);
  static void storeWatermark(const std::string& cachePath, const SyncWatermark& wm);
  // Word's inline deck version, or -1 if the word is not in the deck.
  static int cardVersionOf(const std::string& cachePath, const std::string& word);
  // Word's tombstone version, or 0 if not tombstoned.
  static uint32_t tombstoneVersionOf(const std::string& cachePath, const std::string& word);
  static void setTombstone(const std::string& cachePath, const std::string& word, uint32_t version);
  static void clearTombstone(const std::string& cachePath, const std::string& word);
  // Merge primitives (no version bump -- the wire version is authoritative):
  // append a brand-new card, update an existing card's content in place, or drop
  // a card row (tombstone is written separately by mergeBlob).
  static bool appendRemoteCard(const std::string& cachePath, const std::string& word, const char* chapter,
                               int chapterLen, const char* excerpt, int excerptLen, uint32_t version);
  static bool updateRemoteCard(const std::string& cachePath, const std::string& word, const char* chapter,
                               int chapterLen, const char* excerpt, int excerptLen, uint32_t version);
  static void removeCardRow(const std::string& cachePath, const std::string& word);
  // Shared fixed-value row rewrite backing suspend()/unsuspend(): force `word`'s
  // box/dueDay, copying all other rows verbatim. No-op if the word is absent.
  static bool setBoxForWord(const std::string& cachePath, const std::string& word, uint8_t box, uint32_t dueDay);

  // Atomic streaming deck rewrite shared by enroll(dedup)/removeAt/grade/setBox.
  // Opens a temp file, streams every existing line through `lineFn` (which writes
  // its output to `out` -- write nothing to drop the row, return false on I/O
  // failure to abort), optionally appends rows via `tailFn`, then replaces the
  // original only after a clean write so a mid-write failure cannot lose the
  // deck. Callers must pre-verify the work is needed (the file exists / the
  // target row is present). Returns false on any I/O failure.
  static bool rewriteDeck(const std::string& cachePath, void* ctx,
                          bool (*lineFn)(void* ctx, HalFile& out, const char* line, int len),
                          bool (*tailFn)(void* ctx, HalFile& out) = nullptr);
};
