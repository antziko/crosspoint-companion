#pragma once

#include <cstdint>
#include <string>
#include <vector>

class HalFile;  // fwd-decl: rewriteDeck's callbacks take a HalFile& (defined in <HalStorage.h>)

// Per-book spaced-repetition flashcard deck. Stored as
// <cachePath>/dictionary_flashcards.txt, one card per line:
//
//     word|box|sched|chapter|version|count|dictHash|excerpt
//
// - word    : headword/phrase (the dictionary lookup word).
// - box     : 0 Inbox, 1 Learning, 2 Familiar, 3-5 Mastered 1-3, or 254 (SUSPENDED).
// - sched   : "r<lastDay>[f][d][x<misses>][v<ver>.<tag>[b<ver>.<tag>]]": the day the card was
//             last answered (days since 2000, readingHistoryDayIndex; 0 = unknown) -- for an
//             Inbox card, the day it was added --, `f` for a Learning card whose next rest is the
//             short one, `d` once a lookup has dropped it since its last answer, `x` its lifetime
//             miss count, `v` the schedule's sync stamp and `b` the stamp it replaced (see
//             takeIncomingSched). A plain number is an older build's due day and is converted on
//             read (parseLine); 255, an older build's graduated card, reads as Mastered 1.
// - chapter : TOC chapter title the word was looked up in (pipe-stripped, may be
//             empty). Delimited field, never the remainder, so it must not '|'.
// - version : per-word Lamport version of the card's content for cross-device sync (0 =
//             legacy/unset). Bumped on enroll; grade/suspend stamp the schedule instead.
// - excerpt : page-local sentence the word was looked up from (may be empty).
//             The remainder of the line, so an embedded '|' here is harmless. A
//             bilingual book appends kTranslationSep + the book's translation.
//
// Legacy lines upgrade cleanly: a 5-field "word|box|sched|chapter|excerpt" (no
// version) parses with version 0 (the field between chapter and excerpt is read
// as a version only when it is all-digits), and a 4-field "word|box|sched|
// excerpt" (no chapter) parses with empty chapter + version 0.
//
// The card BACK face is never stored: it is the live dictionary definition,
// re-rendered on demand by DictionaryLookupController. Only the front context
// (word + chapter + excerpt) and the Leitner schedule live here.
//
// Cards are enrolled at the in-book lookup gesture (the sole site with page
// context for the excerpt) and graded during a review session.
//
// Cross-device sync: card content, schedule, lookup count and extra places are synced via
// the KOSync stats "fc" blob, Lamport-versioned like LookupHistory's "dh". Sidecars hold the
// sync state:
//   dictionary_flashcards.ver   Lamport clock (one int)
//   dictionary_flashcards.tomb  deleted "word|VER" tombstones
//   dictionary_flashcards.pver  "word|VER.TAG" stamp of each word's extra places
//   dictionary_flashcards.sync  "lastVer cursorIndex lastDeviceCount tombCursorIndex" watermark
//   dictionary_flashcards.full  hash of the last full deck sent (PSRAM boards)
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

  // Session-based review with no backlog: nothing is ever "due". Each box has a REST time,
  // the days a card sits out after being answered; past it the card is READY, and a session
  // draws ready cards at random, weighted by how many rest times they have waited. The
  // Inbox is never reviewed on a schedule: sessions take new words from it.
  // constexpr -> flash (CLAUDE.md rule 6), integer-only.
  static constexpr uint8_t INBOX_BOX = 0;
  static constexpr uint8_t LEARNING_BOX = 1;
  static constexpr uint8_t FAMILIAR_BOX = 2;  // a forgotten mastered card returns here
  static constexpr uint8_t MASTERED_BOX = 3;  // the first mastered box
  static constexpr uint8_t TOP_BOX = 5;
  static constexpr uint8_t MASTERED_STEPS = TOP_BOX - MASTERED_BOX + 1;
  static constexpr uint16_t REST_DAYS[TOP_BOX + 1] = {0, 3, 7, 20, 60, 180};
  // A Learning card just missed rests one day only: the first review after a lapse matters most.
  static constexpr uint16_t SHORT_REST_DAYS = 1;
  // A ready card's draw weight is how many rest times it has waited, capped so one long-
  // forgotten card cannot crowd out every other.
  static constexpr int MAX_TICKETS = 5;
  // A Familiar or Mastered card answered right after waiting at least this many rest times
  // skips a box: remembering it across that gap shows the memory is stronger than its box.
  static constexpr int SKIP_AFTER_RESTS = 2;
  // Misses at which the card list marks a card as hard.
  static constexpr uint8_t HARD_MISSES = 5;
  // Largest session; also bounds the selection arrays.
  static constexpr int SESSION_MAX = 20;
  // Written by builds that retired a mastered card for good; read as Mastered 1 (parseLine).
  static constexpr uint8_t LEGACY_RETIRED = 255;
  static constexpr uint8_t SUSPENDED = 254;  // set aside by the user; never
                                             // scheduled until explicitly
                                             // unsuspended (or cleared on PC).

  // Excerpt is capped so a line fits the 512-byte streaming buffer with room to
  // spare for the word + the box/sched/chapter fields (~40 + CHAPTER_MAX 128 + 280).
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
  // Room the token needs at most (" 65535/65535").
  static constexpr int CHAPTER_TOKEN_MAX = 12;
  // Bytes of `title` a card keeps so the page token still fits: the whole title, or a long one cut
  // at a UTF-8 boundary. The reader hashes the same cut, so the card's chapter still matches.
  static size_t chapterTitleKeep(const char* title, size_t len);

  // Cross-device sync ("fc" blob): adaptive per-sync slice cap bounds, in bytes.
  // The blob is bounded by a card *count* (it stops when the next card would
  // overflow the cap), so a large deck propagates over several syncs instead of
  // one huge blob. The floor keeps the upload contig-safe and the GET aggregate
  // small when heap is low / many devices share the GET; the ceiling speeds
  // backfill when heap is high / few devices. See adaptiveSliceCap().
  static constexpr size_t FC_SLICE_FLOOR = 2048;
  static constexpr size_t FC_SLICE_CEIL = 6144;

  // A card's schedule. The stamp (schedVer, schedTag) is the Lamport version and device of
  // its last change; (baseVer, baseTag) is the stamp that change replaced. 0.0 = never changed.
  struct Sched {
    uint8_t box = INBOX_BOX;
    uint32_t lastDay = 0;  // day last answered; 0 = unknown (counts as long rested)
    uint8_t misses = 0;    // lifetime wrong answers, saturating
    bool fresh = false;    // Learning only: the next rest is SHORT_REST_DAYS
    bool dropped = false;  // a lookup dropped it a box since its last answer (one drop per answer)
    uint32_t schedVer = 0;
    uint16_t schedTag = 0;
    uint32_t baseVer = 0;
    uint16_t baseTag = 0;
  };

  // Whether a schedule received from another device replaces the local one. Pure: decided on
  // the two schedules alone, so every device picks the same winner.
  //   - a change made on top of the other one wins (its base is the other's stamp, or it is the
  //     same device's later change);
  //   - changes made without seeing each other: the later review day (when both have one),
  //     then the lower box (Suspended lowest), then more misses, then the higher stamp.
  // A stamp of 0 loses to any stamp.
  static bool takeIncomingSched(const Sched& local, const Sched& incoming);

  // This device's stamp tag (never 0). Set at boot from the chip id; tests set it directly.
  static void setDeviceTag(uint16_t tag);
  static uint16_t deviceTag();
  static uint16_t deviceTagFor(uint64_t chipId);

  struct Entry {
    std::string word;
    uint8_t box = 0;
    uint32_t lastDay = 0;
    uint8_t misses = 0;
    bool fresh = false;
    bool dropped = false;
    std::string chapter;
    std::string excerpt;
    uint32_t version = 0;   // per-word Lamport version (sync); 0 for legacy lines
    uint32_t count = 1;     // local lookup count (times re-enrolled); 1 for legacy lines
    uint32_t dictHash = 0;  // dictionary the card was saved from; 0 = unrecorded -> use active
    Sched sched() const { return Sched{box, lastDay, misses, fresh, dropped}; }
  };

  // Deck-wide stats, computed in one streaming pass (no materialization).
  // `boxHist[b]` counts cards in box b (0 = Inbox .. TOP_BOX); `mastered` is the sum of the
  // mastered boxes. Suspended cards are only in `suspended`. `ready` counts isReady() cards;
  // it decides whether a session has anything to show and is never displayed.
  struct Stats {
    int total = 0;
    int ready = 0;
    int inboxReady = 0;  // Inbox words a session may take today (added before today)
    int mastered = 0;
    int suspended = 0;
    int boxHist[TOP_BOX + 1] = {};
  };

  // --- Schedule core (pure, no I/O -- directly unit-testable) ---------------

  // Days a card in `s` rests after being answered.
  static uint16_t restDays(const Sched& s);
  // Ready to review: a Learning/Familiar/Mastered card whose rest has run since lastDay.
  // Every rest is at least a day, so a card answered today is never ready (the cooldown).
  // today == 0 (no clock): every such card is ready. lastDay 0: ready.
  static bool isReady(const Sched& s, uint32_t today);
  // A ready card's draw weight: rest times waited, 1..MAX_TICKETS. An unknown lastDay draws
  // the maximum; with no clock every card draws 1.
  static float tickets(const Sched& s, uint32_t today);

  // Apply one answer in place and stamp lastDay = today.
  //   right: Inbox -> Learning (a word just looked up may be remembered short-term only);
  //          Learning -> Familiar; Familiar and Mastered up one box, two when the card waited
  //          SKIP_AFTER_RESTS rest times or more; Mastered 3 stays.
  //   wrong: Inbox, Learning, Familiar -> Learning with the short rest; Mastered -> Familiar;
  //          the miss count goes up.
  // SUSPENDED is returned untouched.
  static void applyAnswer(Sched& s, bool correct, uint32_t today);

  // Looking a reviewed word up again in the book means it was forgotten: a Familiar card
  // drops to Learning (short rest), a Mastered one to Familiar, and the miss counts. Once
  // per answer: a card already dropped by a lookup is not dropped again until it is next
  // answered in review. Other boxes are unchanged. Returns whether anything changed.
  static bool applyForgotLookup(Sched& s, uint32_t today);
  // An Inbox word may be taken as a new word from the day after it was added.
  static bool inboxReady(const Sched& s, uint32_t today) {
    return s.box == INBOX_BOX && (today == 0 || s.lastDay == 0 || s.lastDay < today);
  }

  // New words a session of `size` takes from an Inbox of `inbox` when Learning holds
  // `learning` cards against `limit`: up to one per four cards while there is room, one
  // when Learning is at or over the limit, none once it reaches 1.5x the limit.
  static int newWordQuota(int size, int learning, int inbox, int limit);

  static bool isMastered(uint8_t box) { return box >= MASTERED_BOX && box <= TOP_BOX; }
  static bool isSuspended(uint8_t box) { return box == SUSPENDED; }

  // --- Deck store -----------------------------------------------------------

  // Enroll `word` with `excerpt` + `chapter` as a new card in the Inbox. If the word is
  // already in the deck its prior row is dropped and re-appended as newest (which is what
  // moves an Inbox word to the front of the Inbox). Each of excerpt and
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
  // A re-enroll keeps the card's schedule, except that an in-book lookup (a non-empty excerpt)
  // with a clock (`today` > 0) of a Familiar or Mastered word means it was forgotten, and
  // goes through applyForgotLookup.
  //
  // Returns false without touching the deck for a DictStopwords closed-class word, matching the
  // filter LookupHistory::addWordIf applies — the history log and the deck capture the same set.
  //
  // nowMs / windowMs throttle the RE-COUNT: a re-enroll of the same word in the same book within
  // windowMs of the previous one is a no-op and returns true (the card is present and already
  // current). windowMs 0 disables the throttle, which is what every caller without a clock — and
  // every host test — uses. Suppressing also skips the deck rewrite a re-enroll otherwise costs.
  static bool enroll(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                     const std::string& chapter = "", uint32_t dictHash = 0, uint32_t nowMs = 0, uint32_t windowMs = 0,
                     uint32_t today = 0);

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

  // True if at least one card is ready. Same streaming pass as computeStats but stops at
  // the first hit. For the reader's inline-review gate, which asks per review interval
  // rather than per page turn -- computeStats' full histogram would be wasted work there.
  static bool hasReadyCards(const std::string& cachePath, uint32_t today);

  // Fill out[0..n) with up to `n` cards newest-first starting at newest-first
  // index `startNewest` (0 = most recently enrolled). One streaming pass.
  // Returns the number actually filled. When `wordsOnly` is true, only
  // word and schedule are populated (chapter/excerpt left empty) -- the list view
  // shows word + box glyph only, so skipping the two excerpt/chapter string
  // assignments per row keeps the window's heap at one allocation per row.
  static int loadWindow(const std::string& cachePath, int startNewest, int n, Entry* out, bool wordsOnly = false);
  // Newest-first indices of the cards in `box`, newest first; MASTERED_BOX takes every
  // Mastered level. Replaces `out`. Returns the count.
  static int indicesInBox(const std::string& cachePath, uint8_t box, std::vector<uint16_t>& out);
  // The cards at newest-first indices idx[0..n) into out[0..n), in one pass. Returns the
  // number filled; an index past the deck leaves its entry untouched.
  static int loadAt(const std::string& cachePath, const uint16_t* idx, int n, Entry* out, bool wordsOnly = false);

  // --- Same-day check (RAM only: deep sleep forgets it) ---------------------------------
  // An in-book lookup that leaves its card in the Inbox is noted with the time. From
  // SAME_DAY_CHECK_MS later the card may be shown once, ungraded, in a review while reading;
  // its first graded review still waits for the next day.
  static constexpr uint32_t SAME_DAY_CHECK_MS = 10 * 60 * 1000;
  static constexpr int SAME_DAY_CHECK_MAX = 3;  // most per review while reading (the setting's top)
  static void noteSameDayLookup(const std::string& cachePath, const std::string& word, uint32_t nowMs);
  // Whether any noted lookup's check is due (no file access).
  static bool hasDueSameDayCheck(uint32_t nowMs);
  // Newest-first indices of this deck's Inbox cards whose check is due, oldest lookup first;
  // at most `cap`.
  static int dueSameDayChecks(const std::string& cachePath, uint32_t nowMs, uint16_t* out, int cap);
  static void markSameDayChecked(const std::string& cachePath, const std::string& word);
  static void forgetSameDayLookup(const std::string& cachePath, const std::string& word);  // card deleted
  static void clearSameDayChecks();                                                        // tests

  // --- Retention: how often a card back from a long rest (Familiar, Mastered) is right ---
  // Per-day right/total, kept for RETENTION_DAYS in the book's cache folder.
  static constexpr int RETENTION_DAYS = 30;
  static void recordRetention(const std::string& cachePath, uint32_t today, bool right);
  // Totals over the last `days` days up to today. False when nothing was recorded.
  static bool retention(const std::string& cachePath, uint32_t today, int days, int& right, int& total);

  // Remove the card at 0-based file index (oldest=0). Drops the row and writes a
  // version-stamped tombstone so the delete propagates on sync.
  static bool removeAt(const std::string& cachePath, int index);

  // Remove the card matching `word` (the by-word analogue of removeAt, matching
  // grade/suspend/unsuspend which all key on the word). Drops the matching row
  // and writes a version-stamped tombstone (delete propagates on sync). No-op if
  // the word is absent. Returns false on I/O failure.
  static bool remove(const std::string& cachePath, const std::string& word);

  // Grade the card for `word`: load its schedule, apply applyAnswer(), rewrite the row in
  // place (excerpt preserved, order unchanged). No-op if the word is absent. Returns false
  // on I/O failure.
  //
  // today == 0 (no clock) is a deliberate no-op returning false: with no date nothing can
  // rest, so recording answers would let one card climb every box in a single sitting.
  // Callers present such a session as practice only.
  static bool grade(const std::string& cachePath, const std::string& word, bool correct, uint32_t today);

  // Set `word` aside: rewrite its row with box=SUSPENDED (excerpt, chapter, order and miss
  // count preserved). A suspended card is skipped by every review session until
  // unsuspend(). No-op if
  // the word is absent. Returns false on I/O failure.
  static bool suspend(const std::string& cachePath, const std::string& word);

  // Reverse suspend(): `word` goes back to the Inbox. Its pre-suspend box is not
  // recoverable (it was overwritten by SUSPENDED). No-op if the word is absent.
  // Returns false on I/O failure.
  static bool unsuspend(const std::string& cachePath, const std::string& word);

  // What a session asks for.
  struct SessionPlan {
    int size = 10;           // cards wanted, <= SESSION_MAX
    int learningLimit = 20;  // the soft Learning cap newWordQuota works against
    bool allowNew = true;    // false for the reader's inline review: no new words there
  };

  // Select up to plan.size cards, writing their newest-first indices into out[] (room for
  // SESSION_MAX). Returns the count, which is short when fewer cards are ready.
  //   1. New words: newWordQuota of the newest Inbox cards.
  //   2. The rest split between ready Learning cards and ready Familiar/Mastered cards, in
  //      proportion to how many of each are ready, Learning never under a third; a group
  //      that runs short gives its slots to the other. Never a card that is not ready.
  //   3. Within a group, a weighted random draw without replacement (tickets()).
  // Selection only: the caller shuffles. `seed` makes the draw reproducible for tests.
  // *outNew, when given, receives how many of the selected are Inbox cards.
  static int buildSession(const std::string& cachePath, const SessionPlan& plan, uint32_t today, uint16_t* out,
                          uint32_t seed, int* outNew = nullptr);

  // The set-aside pass: up to `cap` suspended cards, newest first.
  static int buildAsideSession(const std::string& cachePath, int cap, uint16_t* out);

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

  // Stream every card's (word, chapter title, in-chapter page) in file order — oldest first —
  // then every extra place the same way (see placeCount).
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

  // --- Places: more pages a card's word was saved from -------------------------------
  //
  // The card line's own chapter + excerpt is place 0. Further places, added from the definition
  // screen, live in PLACES_FILE_NAME as "word|chapter|excerpt" lines (the excerpt is the
  // remainder; same sanitising and caps as enroll), oldest first, at most MAX_PLACES - 1 per word.
  // Synced as P lines; PLACES_VER_FILE_NAME holds each word's stamp.
  static constexpr char PLACES_FILE_NAME[] = "dictionary_flashcards.ctx";
  static constexpr char PLACES_VER_FILE_NAME[] = "dictionary_flashcards.pver";
  static constexpr int MAX_PLACES = 5;

  enum class AddPlaceResult : uint8_t { Added, AlreadySaved, NoCard, Failed };

  // 0 when the word has no card, else 1 + its extra places.
  static int placeCount(const std::string& cachePath, const std::string& word);
  // 1 + the extra places of each of entries[0..n) into places[0..n), in one pass over the places
  // file (capped at MAX_PLACES). For the list's page of rows, not per row.
  static void placeCounts(const std::string& cachePath, const Entry* entries, int n, uint8_t* places);
  // Place `index` of `word` (0 = the card's own) into out.chapter / out.excerpt.
  static bool loadPlace(const std::string& cachePath, const std::string& word, int index, Entry& out);
  // Whether this page context is already one of the word's places: the same chapter field with
  // its page token, or the same sentence. False when the word has no card.
  static bool hasPlace(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                       const std::string& chapter);
  // Save this page context as a place of `word`. A card with no page yet takes it as its own
  // context; a card with MAX_PLACES places drops its oldest extra place. `placeWithoutPage`: the
  // card's context is a place even without a page token (manga's "Panel 6 · Page 3").
  static AddPlaceResult addPlace(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                                 const std::string& chapter, bool placeWithoutPage = false);
  // Index of the place whose sentence is exactly `excerpt`, or -1.
  static int placeIndexOf(const std::string& cachePath, const std::string& word, const char* excerpt, int excerptLen);
  // Remove place `index`. Removing place 0 moves the first extra place into the card line.
  // False when the card has no other place (delete the card instead) or on I/O failure.
  static bool removePlace(const std::string& cachePath, const std::string& word, int index);
  // setCardPage for place `index`.
  static bool setPlacePage(const std::string& cachePath, const std::string& word, int index, int page, int pageCount);

  // --- Cross-device sync ("fc" blob; mirrors LookupHistory's "dh") -----------
  //
  // Wire format (one line each, '\n'-terminated; older builds skip line types they do not know):
  //   H<word>|<chapter>|<version>|<excerpt>               card content
  //   T<word>|<version>                                   a tombstone (delete)
  //   D<word>|<dictHash>|<version>                        the dictionary the card was saved from
  //   S<word>|<ver>.<tag>|<base>.<btag>|<box>|<sched>|<count>   schedule + lookup count
  //   P<word>|<ver>.<tag>|<i>|<n>|<chapter>|<excerpt>     extra place i of n; n = 0: none
  // A schedule is taken per takeIncomingSched; the count merges as the larger. A word's P lines
  // travel together and replace its extra places when their stamp is higher; a group cut short
  // is ignored.

  // Outcome of a serialize pass (for upload bookkeeping + tests).
  struct BlobStats {
    int histCount = 0;            // phase-2 delta cards (new/changed since last upload)
    int rollCount = 0;            // phase-4 rolling-slice cards (re-broadcast heal)
    int tombCount = 0;            // phase-1 NEW tombstones (version > lastVer)
    int tombRollCount = 0;        // phase-3 rolling-slice tombstones (re-broadcast heal)
    int schedCount = 0;           // schedule-only lines for cards whose content was not sent
    int placeGroupCount = 0;      // place groups (delta and rolling)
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
  // to the Inbox with the wire content; an existing word newer on the wire has
  // its chapter/excerpt/version updated in place (schedule and order preserved); a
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

  // The whole deck as one blob (every T, H, D, S and P line) for the full-deck channel the
  // PSRAM boards exchange. Returns the bytes written, or 0 with *outOverflow set when it does
  // not fit `cap`.
  static size_t serializeFull(const std::string& cachePath, uint8_t* out, size_t cap, bool* outOverflow = nullptr);
  // Hash of the last full blob this device sent (0 = none), so an unchanged deck is not re-sent.
  static uint32_t lastFullHash(const std::string& cachePath);
  static void storeFullHash(const std::string& cachePath, uint32_t hash);

 private:
  static std::string filePath(const std::string& cachePath);
  static std::string tmpFilePath(const std::string& cachePath);
  static std::string placesFilePath(const std::string& cachePath);
  static std::string placesVerFilePath(const std::string& cachePath);
  // Stamp `word`'s extra places as changed here (a new Lamport version, this device's tag).
  static void bumpPlacesVer(const std::string& cachePath, const std::string& word);
  // Give a stamp to the schedules and place lists written before they were synced, so they
  // travel once. Cheap when there are none.
  static void stampLegacy(const std::string& cachePath);
  // Emit `word`'s place group (P lines) through the upload accumulator; see serializeForUpload.
  static bool emitPlaceGroup(const std::string& cachePath, void* uploadCtx, const char* word, int wordLen, uint32_t ver,
                             uint16_t tag);
  // Drop every extra place of `word`: its card is gone, and a card made again later starts afresh.
  static void dropPlaces(const std::string& cachePath, const std::string& word);
  // Replace the card line's chapter + excerpt, keeping schedule, version, count and dictionary.
  static bool replaceCardContext(const std::string& cachePath, const std::string& word, const char* chapter,
                                 int chapterLen, const char* excerpt, int excerptLen);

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
  // Word's tombstone version, or 0 if not tombstoned.
  static uint32_t tombstoneVersionOf(const std::string& cachePath, const std::string& word);
  static void setTombstone(const std::string& cachePath, const std::string& word, uint32_t version);
  static void clearTombstone(const std::string& cachePath, const std::string& word);
  // Shared fixed-value row rewrite backing suspend()/unsuspend(): force `word`'s
  // box (lastDay and fresh cleared, misses kept), copying all other rows verbatim. No-op
  // if the word is absent.
  static bool setBoxForWord(const std::string& cachePath, const std::string& word, uint8_t box);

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
  // rewriteDeck for any file of the deck.
  static bool rewriteFile(const std::string& path, const std::string& tmpPath, void* ctx,
                          bool (*lineFn)(void* ctx, HalFile& out, const char* line, int len),
                          bool (*tailFn)(void* ctx, HalFile& out));
};
