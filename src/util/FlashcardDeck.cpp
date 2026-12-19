#include "FlashcardDeck.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

#include "DictStopwords.h"
#include "SessionTally.h"

#ifdef BOARD_HAS_PSRAM
#include <HalMemory.h>
#endif

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#endif

namespace {
// Diagnostics readings for the SD log; zero in host tests, which have no clock or heap API.
uint32_t diagMs() {
#ifdef ARDUINO
  return millis();
#else
  return 0;
#endif
}
unsigned diagFree() {
#ifdef ARDUINO
  return static_cast<unsigned>(ESP.getFreeHeap());
#else
  return 0;
#endif
}
unsigned diagLargest() {
#ifdef ARDUINO
  return static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#else
  return 0;
#endif
}
// Stack left below the caller right now, and the task's lowest ever (bytes). The merge runs
// inside the stats GET's socket read, so it starts deep in the sync task's stack.
unsigned diagStackNow() {
#ifdef ARDUINO
  const auto sp = reinterpret_cast<uintptr_t>(esp_cpu_get_sp());
  const auto base = reinterpret_cast<uintptr_t>(pxTaskGetStackStart(nullptr));
  return sp > base ? static_cast<unsigned>(sp - base) : 0;
#else
  return 0;
#endif
}
unsigned diagStackMin() {
#ifdef ARDUINO
  return static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr));
#else
  return 0;
#endif
}
}  // namespace

// ---------------------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------------------

std::string FlashcardDeck::filePath(const std::string& cachePath) { return cachePath + "/" + FILE_NAME; }

std::string FlashcardDeck::tmpFilePath(const std::string& cachePath) {
  return cachePath + "/dictionary_flashcards.tmp";
}

std::string FlashcardDeck::placesFilePath(const std::string& cachePath) { return cachePath + "/" + PLACES_FILE_NAME; }

std::string FlashcardDeck::placesVerFilePath(const std::string& cachePath) {
  return cachePath + "/" + PLACES_VER_FILE_NAME;
}

std::string FlashcardDeck::verFilePath(const std::string& cachePath) {
  return cachePath + "/dictionary_flashcards.ver";
}

std::string FlashcardDeck::tombFilePath(const std::string& cachePath) {
  return cachePath + "/dictionary_flashcards.tomb";
}

std::string FlashcardDeck::syncFilePath(const std::string& cachePath) {
  return cachePath + "/dictionary_flashcards.sync";
}

// ---------------------------------------------------------------------------
// Line parsing / writing
// ---------------------------------------------------------------------------

namespace {

uint32_t parseU32(const char* p, int n) {
  uint32_t v = 0;
  for (int i = 0; i < n; i++) {
    if (p[i] < '0' || p[i] > '9') break;
    v = v * 10 + static_cast<uint32_t>(p[i] - '0');
  }
  return v;
}

// True iff [p, p+n) is a non-empty run of decimal digits. Used to tell a new
// inline version field apart from a legacy excerpt's leading token.
bool isAllDigits(const char* p, int n) {
  if (n <= 0) return false;
  for (int i = 0; i < n; i++)
    if (p[i] < '0' || p[i] > '9') return false;
  return true;
}

// Parsed fields of a "word|box|sched|chapter|version|count|dictHash|excerpt" line. The excerpt
// is the remainder after the last delimiter, so an embedded '|' in the excerpt is harmless to
// the fields BEFORE it. Each optional trailing field (version, count, dictHash) is recognised
// only when it is all-digits; the first non-numeric field ends the header and starts the
// excerpt. That is how every older layout still parses:
//   word|box|sched|chapter|version|count|excerpt   -> dictHash 0
//   word|box|sched|chapter|version|excerpt         -> count 1, dictHash 0
//   word|box|sched|chapter|excerpt                 -> version 0, count 1, dictHash 0
//   word|box|sched|excerpt                         -> no chapter either
// Malformed lines (fewer than three '|') degrade to the Inbox / no chapter / version 0 /
// no excerpt, whole line = word.
//
// The all-digits rule is a heuristic only for lines this build did NOT write. writeCard always
// emits all three optional fields, 0 included, so a current line has exactly seven header
// delimiters, every sniff tests a numeric field, and the excerpt (which may contain '|') starts
// past the last delimiter parseLine tracks. A LEGACY line that is short a field AND whose
// excerpt begins with a numeric pipe-token ("1999|was a good year") reads that token as the
// missing field. That hazard predates dictHash — it already applied to count — and it cannot be
// fixed from the write end for lines already on disk, so it is pinned by a test rather than
// papered over. Adding a FOURTH optional field would need the same audit again.
struct Parsed {
  int wordLen;
  uint8_t box;
  uint32_t lastDay;  // see FlashcardDeck::Sched
  uint8_t misses;
  bool fresh;
  bool dropped;
  const char* chapter;
  int chapterLen;
  uint32_t version;
  uint32_t count;     // local lookup count; defaults to 1 when the field is absent (legacy)
  uint32_t dictHash;  // DictionaryRegistry::nameHash of the dictionary the card was saved from;
                      // 0 = unrecorded (legacy line, or a card received from an older device)
  const char* excerpt;
  int excerptLen;
  uint32_t schedVer = 0;  // schedule stamp and the stamp it replaced (see FlashcardDeck::Sched)
  uint16_t schedTag = 0;
  uint32_t baseVer = 0;
  uint16_t baseTag = 0;
  FlashcardDeck::Sched sched() const {
    return FlashcardDeck::Sched{box, lastDay, misses, fresh, dropped, schedVer, schedTag, baseVer, baseTag};
  }
};

// "<ver>.<tag>" starting at f[i]; returns the index past it.
int parseStampAt(const char* f, const int n, int i, uint32_t& ver, uint16_t& tag) {
  uint32_t v = 0;
  uint32_t t = 0;
  for (; i < n && f[i] >= '0' && f[i] <= '9'; i++) v = v * 10 + static_cast<uint32_t>(f[i] - '0');
  if (i < n && f[i] == '.')
    for (i++; i < n && f[i] >= '0' && f[i] <= '9'; i++) t = t * 10 + static_cast<uint32_t>(f[i] - '0');
  ver = v;
  tag = static_cast<uint16_t>(std::min<uint32_t>(t, UINT16_MAX));
  return i;
}

// The schedule field. Current form "r<lastDay>[f][x<misses>]"; a bare number is an older
// build's due day, converted by working back from the interval that set it: those builds
// scheduled box b at lastDay + REST_DAYS[b] (box 0 at +1, a missed card relearning).
void parseSched(Parsed& r, const char* f, const int n) {
  if (n > 0 && f[0] == 'r') {
    int i = 1;
    uint32_t day = 0;
    for (; i < n && f[i] >= '0' && f[i] <= '9'; i++) day = day * 10 + static_cast<uint32_t>(f[i] - '0');
    r.lastDay = day;
    for (; i < n; i++) {
      if (f[i] == 'f') {
        r.fresh = true;
      } else if (f[i] == 'd') {
        r.dropped = true;
      } else if (f[i] == 'x') {
        uint32_t m = 0;
        for (i++; i < n && f[i] >= '0' && f[i] <= '9'; i++) m = m * 10 + static_cast<uint32_t>(f[i] - '0');
        r.misses = static_cast<uint8_t>(std::min<uint32_t>(m, 255));
        i--;
      } else if (f[i] == 'v') {
        i = parseStampAt(f, n, i + 1, r.schedVer, r.schedTag) - 1;
      } else if (f[i] == 'b') {
        i = parseStampAt(f, n, i + 1, r.baseVer, r.baseTag) - 1;
      }
    }
    if (r.box > FlashcardDeck::TOP_BOX && r.box != FlashcardDeck::SUSPENDED) r.box = FlashcardDeck::TOP_BOX;
    if (r.box != FlashcardDeck::LEARNING_BOX) r.fresh = false;
    return;
  }
  const uint32_t due = parseU32(f, n);
  if (r.box == FlashcardDeck::LEGACY_RETIRED) {
    r.box = FlashcardDeck::MASTERED_BOX;  // its due day was the day it graduated
    r.lastDay = due;
  } else if (r.box == FlashcardDeck::SUSPENDED) {
    r.lastDay = 0;
  } else if (r.box == FlashcardDeck::INBOX_BOX) {
    if (due != 0) {  // missed and relearning: back to Learning, ready tomorrow
      r.box = FlashcardDeck::LEARNING_BOX;
      r.fresh = true;
      r.lastDay = due - 1;
    }
  } else {
    if (r.box > FlashcardDeck::TOP_BOX) r.box = FlashcardDeck::TOP_BOX;
    const uint16_t rest = FlashcardDeck::REST_DAYS[r.box];
    r.lastDay = due > rest ? due - rest : 0;
  }
}

Parsed parseLine(const char* line, int len) {
  Parsed r{len, 0, 0, 0, false, false, line + len, 0, 0, 1, 0, line + len, 0};
  int p0 = -1, p1 = -1, p2 = -1, p3 = -1, p4 = -1, p5 = -1, p6 = -1;
  for (int i = 0; i < len; i++) {
    if (line[i] != '|') continue;
    if (p0 < 0)
      p0 = i;
    else if (p1 < 0)
      p1 = i;
    else if (p2 < 0)
      p2 = i;
    else if (p3 < 0)
      p3 = i;
    else if (p4 < 0)
      p4 = i;
    else if (p5 < 0)
      p5 = i;
    else {
      p6 = i;
      break;
    }
  }
  if (p0 < 0 || p1 < 0 || p2 < 0) return r;  // malformed / legacy: whole line is the word
  r.wordLen = p0;
  r.box = static_cast<uint8_t>(parseU32(line + p0 + 1, p1 - p0 - 1));
  parseSched(r, line + p1 + 1, p2 - p1 - 1);
  if (p3 < 0) {
    // Legacy 4-field line: no chapter, excerpt is the remainder after the schedule.
    r.excerpt = line + p2 + 1;
    r.excerptLen = len - (p2 + 1);
    return r;
  }
  r.chapter = line + p2 + 1;
  r.chapterLen = p3 - (p2 + 1);
  if (p4 >= 0 && isAllDigits(line + p3 + 1, p4 - (p3 + 1))) {
    // chapter|version|... : version present.
    r.version = parseU32(line + p3 + 1, p4 - (p3 + 1));
    if (p5 >= 0 && isAllDigits(line + p4 + 1, p5 - (p4 + 1))) {
      // chapter|version|count|... : count present.
      r.count = parseU32(line + p4 + 1, p5 - (p4 + 1));
      if (p6 >= 0 && isAllDigits(line + p5 + 1, p6 - (p5 + 1))) {
        // Current 8-field line: chapter|version|count|dictHash|excerpt.
        r.dictHash = parseU32(line + p5 + 1, p6 - (p5 + 1));
        r.excerpt = line + p6 + 1;
        r.excerptLen = len - (p6 + 1);
      } else {
        // 7-field line: chapter|version|count|excerpt (dictHash absent -> 0).
        r.excerpt = line + p5 + 1;
        r.excerptLen = len - (p5 + 1);
      }
    } else {
      // 6-field line: chapter|version|excerpt (count absent -> default 1).
      r.excerpt = line + p4 + 1;
      r.excerptLen = len - (p4 + 1);
    }
  } else {
    // Legacy 5-field line (or excerpt with a leading non-numeric token): the
    // remainder after chapter is the excerpt, version stays 0 and count 1.
    r.excerpt = line + p3 + 1;
    r.excerptLen = len - (p3 + 1);
  }
  return r;
}

bool lineWordEquals(const char* line, int len, const std::string& word) {
  const Parsed p = parseLine(line, len);
  return static_cast<size_t>(p.wordLen) == word.size() && memcmp(line, word.c_str(), p.wordLen) == 0;
}

bool writeRaw(HalFile& out, const char* p, int n) {
  return out.write(p, static_cast<size_t>(n)) == static_cast<size_t>(n);
}

// The schedule token "r<lastDay>[f][d][x<misses>]", plus the stamps when `withStamp`.
int formatSched(char* buf, const size_t cap, const FlashcardDeck::Sched& sc, const bool withStamp) {
  int m = snprintf(buf, cap, "r%lu%s%s", static_cast<unsigned long>(sc.lastDay),
                   sc.fresh && sc.box == FlashcardDeck::LEARNING_BOX ? "f" : "", sc.dropped ? "d" : "");
  if (sc.misses > 0) m += snprintf(buf + m, cap - m, "x%u", static_cast<unsigned>(sc.misses));
  if (withStamp && sc.schedVer > 0) {
    m += snprintf(buf + m, cap - m, "v%lu.%u", static_cast<unsigned long>(sc.schedVer),
                  static_cast<unsigned>(sc.schedTag));
    if (sc.baseVer > 0)
      m += snprintf(buf + m, cap - m, "b%lu.%u", static_cast<unsigned long>(sc.baseVer),
                    static_cast<unsigned>(sc.baseTag));
  }
  return m;
}

// Write a full "word|box|sched|chapter|version|count|dictHash|excerpt\n" card line.
bool writeCard(HalFile& out, const char* word, size_t wordLen, const FlashcardDeck::Sched& sc, const char* chapter,
               int chapterLen, uint32_t version, uint32_t count, uint32_t dictHash, const char* excerpt,
               int excerptLen) {
  char mid[80];
  int m = snprintf(mid, sizeof(mid), "|%u|", static_cast<unsigned>(sc.box));
  m += formatSched(mid + m, sizeof(mid) - m - 1, sc, true);
  mid[m++] = '|';
  bool ok = writeRaw(out, word, static_cast<int>(wordLen)) && writeRaw(out, mid, m);
  if (ok && chapterLen > 0) ok = writeRaw(out, chapter, chapterLen);
  // |version|count|dictHash| (delimits chapter from the remainder excerpt). Of these only
  // version goes on the sync wire in the card line — buildCardPayload omits count (a local
  // lookup tally) and dictHash (carried by its own 'D' line, so older devices ignore it
  // instead of swallowing it into the excerpt).
  //
  // dictHash is written unconditionally, 0 included: a fixed field count is what lets the
  // all-digits sniffing in parseLine stay unambiguous for every line this build produces.
  char vtail[36];
  const int v = snprintf(vtail, sizeof(vtail), "|%lu|%lu|%lu|", static_cast<unsigned long>(version),
                         static_cast<unsigned long>(count), static_cast<unsigned long>(dictHash));
  if (ok) ok = writeRaw(out, vtail, v);
  if (ok && excerptLen > 0) ok = writeRaw(out, excerpt, excerptLen);
  const char nl = '\n';
  return ok && out.write(&nl, 1) == 1;
}

// Sanitize a caller-supplied field into `dst`: collapse control chars
// (newlines/tabs) to single spaces and cap to `cap`. When `stripPipe` is set
// (chapter, a delimited field), '|' is also collapsed to a space so it cannot
// break the line parse. Returns length.
int sanitizeField(const std::string& src, char* dst, int cap, bool stripPipe) {
  int n = 0;
  for (char c : src) {
    if (n >= cap) break;
    const unsigned char uc = static_cast<unsigned char>(c);
    dst[n++] = (uc < 0x20 || (stripPipe && c == '|')) ? ' ' : c;
  }
  return n;
}

// --- Streaming contexts ---------------------------------------------------

struct CountCtx {
  const std::string* dropWord;  // nullptr = count every line
  int count;
  bool dupSeen;
  char savedExcerpt[FlashcardDeck::EXCERPT_MAX];  // excerpt of the matched dropWord line
  int savedExcerptLen;
  char savedChapter[FlashcardDeck::CHAPTER_MAX];  // chapter of the matched dropWord line
  int savedChapterLen;
  uint32_t savedCount;              // lookup count of the matched dropWord line (for the re-enroll bump)
  uint32_t savedDictHash;           // dictionary of the matched dropWord line (kept when the re-enroll
                                    // supplies none, e.g. a re-lookup from the history list)
  FlashcardDeck::Sched savedSched;  // schedule of the matched dropWord line, carried over
};

bool countLine(void* ctx, const char* line, int len) {
  auto* c = static_cast<CountCtx*>(ctx);
  if (c->dropWord && lineWordEquals(line, len, *c->dropWord)) {
    c->dupSeen = true;
    const Parsed p = parseLine(line, len);
    c->savedExcerptLen = std::min(p.excerptLen, FlashcardDeck::EXCERPT_MAX);
    if (c->savedExcerptLen > 0) memcpy(c->savedExcerpt, p.excerpt, static_cast<size_t>(c->savedExcerptLen));
    c->savedChapterLen = std::min(p.chapterLen, FlashcardDeck::CHAPTER_MAX);
    if (c->savedChapterLen > 0) memcpy(c->savedChapter, p.chapter, static_cast<size_t>(c->savedChapterLen));
    c->savedCount = p.count;
    c->savedDictHash = p.dictHash;
    c->savedSched = p.sched();
  } else {
    c->count++;
  }
  return true;
}

// Recently-enrolled words, for the re-count throttle. Fixed static storage — 8 slots x 8
// bytes — so the lookup path allocates nothing; the deck itself is streamed line-by-line
// for the same reason (see the class comment). Oldest slot is overwritten, which is
// exactly right: an entry that falls out simply stops suppressing.
//
// The key covers the BOOK as well as the word. Without it, looking a word up in book A
// and then in book B within the window would suppress B's enroll and leave B's deck
// without the card at all.
constexpr int ENROLL_RING_SLOTS = 8;

struct EnrollStamp {
  uint32_t key = 0;      // 0 = empty slot
  uint32_t stampMs = 0;  // millis() of the enroll that filled it
};

EnrollStamp enrollRing[ENROLL_RING_SLOTS];
int enrollRingNext = 0;

uint32_t enrollKeyRaw(const std::string& cachePath, const char* word, const size_t len) {
  uint32_t h = 2166136261u;  // FNV-1a over cachePath + '\0' + word
  for (const char c : cachePath) h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
  h = (h ^ 0u) * 16777619u;
  for (size_t i = 0; i < len; i++) h = (h ^ static_cast<uint8_t>(word[i])) * 16777619u;
  return h == 0 ? 1u : h;  // 0 marks an empty slot
}

uint32_t enrollKey(const std::string& cachePath, const std::string& word) {
  return enrollKeyRaw(cachePath, word.data(), word.size());
}

// True when this word was enrolled less than windowMs ago. Unsigned subtraction, so the
// millis() wrap at ~49.7 days reads as "long ago" rather than "just now".
bool enrollThrottled(uint32_t key, uint32_t nowMs, uint32_t windowMs) {
  if (windowMs == 0) return false;
  for (const auto& slot : enrollRing) {
    if (slot.key == key) return nowMs - slot.stampMs < windowMs;
  }
  return false;
}

// Start this word's window. Called only after a card was actually written, so an enroll that
// failed on SD is retried by the next lookup instead of being throttled against a card that
// was never created.
void recordEnroll(uint32_t key, uint32_t nowMs, uint32_t windowMs) {
  if (windowMs == 0) return;  // no window configured: leave the ring alone
  for (auto& slot : enrollRing) {
    if (slot.key == key) {
      slot.stampMs = nowMs;
      return;
    }
  }
  enrollRing[enrollRingNext] = EnrollStamp{key, nowMs};
  enrollRingNext = (enrollRingNext + 1) % ENROLL_RING_SLOTS;
}

}  // namespace

void FlashcardDeck::clearEnrollCooldown() {
  for (auto& slot : enrollRing) slot = EnrollStamp{};
  enrollRingNext = 0;
}

// ---------------------------------------------------------------------------
// forEachLine (512-byte buffer; lines carry an excerpt)
// ---------------------------------------------------------------------------

bool FlashcardDeck::forEachLine(const std::string& path, bool (*fn)(void* ctx, const char* line, int len), void* ctx) {
  HalFile file;
  if (!Storage.openFileForRead("FCD", path, file)) return false;

  char lineBuf[512];
  int lineLen = 0;

  // Block reads, not byte reads — same change and same reason as
  // LookupHistory::forEachLine (see the comment there): each HalFile call takes the
  // storage mutex, and mergeBlob rescans the deck once per blob line. Behaviour is
  // identical; only the byte source changes.
  char chunk[64];
  int have = 0;
  int pos = 0;

  for (;;) {
    if (pos == have) {
      have = file.read(chunk, sizeof(chunk));
      if (have <= 0) break;  // EOF or error
      pos = 0;
    }
    const char b = chunk[pos++];

    if (b == '\n' || b == '\r') {
      if (lineLen > 0) {
        lineBuf[lineLen] = '\0';
        if (!fn(ctx, lineBuf, lineLen)) return true;
        lineLen = 0;
      }
      continue;
    }

    if (lineLen < static_cast<int>(sizeof(lineBuf)) - 1) lineBuf[lineLen++] = b;
  }

  if (lineLen > 0) {
    lineBuf[lineLen] = '\0';
    fn(ctx, lineBuf, lineLen);
  }
  return true;
}

size_t FlashcardDeck::chapterTitleKeep(const char* title, const size_t len) {
  constexpr size_t kMax = CHAPTER_MAX - CHAPTER_TOKEN_MAX;
  if (!title || len <= kMax) return title ? len : 0;
  size_t keep = kMax;
  while (keep > 0 && (static_cast<unsigned char>(title[keep]) & 0xC0) == 0x80) keep--;
  return keep;
}

bool FlashcardDeck::parseChapterPage(const char* chapter, const int len, int* outTitleLen, int* outPage,
                                     int* outPageCount) {
  if (!chapter || len <= 0) return false;

  // The token is the last space-delimited run of digits and '/'.
  int sp = -1;
  for (int i = len - 1; i >= 0; --i) {
    if (chapter[i] == ' ') {
      sp = i;
      break;
    }
  }
  if (sp < 0 || sp + 1 >= len) return false;

  bool slash = false;
  for (int i = sp + 1; i < len; ++i) {
    if (chapter[i] == '/') {
      slash = true;
    } else if (chapter[i] < '0' || chapter[i] > '9') {
      return false;
    }
  }
  if (!slash) return false;

  int page = 0, pageCount = 0;
  bool afterSlash = false;
  for (int i = sp + 1; i < len; ++i) {
    if (chapter[i] == '/') {
      afterSlash = true;
      continue;
    }
    const int d = chapter[i] - '0';
    if (afterSlash)
      pageCount = pageCount * 10 + d;
    else
      page = page * 10 + d;
  }

  if (outTitleLen) *outTitleLen = sp;
  if (outPage) *outPage = page;
  if (outPageCount) *outPageCount = pageCount;
  return true;
}

namespace {

// One byte of a word under the mark-hash normalisation: ASCII folded to lower case, ASCII
// punctuation and spaces reported as "not part of the word". Non-ASCII passes through, so an
// accented or CJK byte keeps its identity.
bool wordByte(char c, unsigned char& out) {
  auto b = static_cast<unsigned char>(c);
  if (b >= 0x80) {
    out = b;
    return true;
  }
  if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
  if ((b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')) {
    out = b;
    return true;
  }
  return false;
}

// Length of the shared prefix of two words, skipping bytes that carry no identity, plus each
// word's normalised length. Both walks advance independently, so "pontificate" and
// "pontifications," agree on "pontificat" despite the comma.
int commonPrefixLen(const char* a, int alen, const char* b, int blen, int* outNormA, int* outNormB) {
  int i = 0, j = 0, shared = 0;
  bool diverged = false;
  int normA = 0, normB = 0;
  while (i < alen || j < blen) {
    unsigned char ca = 0, cb = 0;
    while (i < alen && !wordByte(a[i], ca)) i++;
    while (j < blen && !wordByte(b[j], cb)) j++;
    const bool haveA = i < alen, haveB = j < blen;
    if (haveA) normA++;
    if (haveB) normB++;
    if (haveA && haveB && !diverged && ca == cb)
      shared++;
    else
      diverged = true;
    if (haveA) i++;
    if (haveB) j++;
  }
  if (outNormA) *outNormA = normA;
  if (outNormB) *outNormB = normB;
  return shared;
}

bool hasCjk(const char* s, int len) {
  for (int i = 0; i + 2 < len; i++) {
    const auto b = static_cast<unsigned char>(s[i]);
    // CJK, Kana, Hangul and fullwidth forms are all 3-byte sequences starting at 0xE3..0xEF,
    // which is as much as this needs: it only decides whether the prefix rule may run.
    if (b >= 0xE3 && b <= 0xEF) return true;
  }
  return false;
}

// Case-insensitive search for `needle` in `hay`. With `requireBoundary`, a hit that continues
// into a longer word does not count: "administer" inside "administered" has to fall through to
// the prefix rule, which returns the whole printed word instead of its first half. CJK is
// written without spaces, so it passes false — there are no boundaries to test.
const char* findNoCase(const char* hay, int haylen, const char* needle, int needleLen, bool requireBoundary) {
  if (needleLen <= 0 || needleLen > haylen) return nullptr;
  unsigned char tmp = 0;
  for (int i = 0; i + needleLen <= haylen; i++) {
    if (requireBoundary) {
      if (i > 0 && wordByte(hay[i - 1], tmp)) continue;                           // starts mid-word
      if (i + needleLen < haylen && wordByte(hay[i + needleLen], tmp)) continue;  // ends mid-word
    }
    int k = 0;
    for (; k < needleLen; k++) {
      unsigned char x = static_cast<unsigned char>(hay[i + k]);
      unsigned char y = static_cast<unsigned char>(needle[k]);
      if (x >= 'A' && x <= 'Z') x = static_cast<unsigned char>(x + ('a' - 'A'));
      if (y >= 'A' && y <= 'Z') y = static_cast<unsigned char>(y + ('a' - 'A'));
      if (x != y) break;
    }
    if (k == needleLen) return hay + i;
  }
  return nullptr;
}

struct AnchorCtx {
  bool (*fn)(void*, const char*, int, const char*, int, int, int, const char*, int);
  void* ctx;
};

bool anchorLine(void* vc, const char* line, int len) {
  auto* c = static_cast<AnchorCtx*>(vc);
  const Parsed p = parseLine(line, len);
  int titleLen = p.chapterLen;
  int page = 0, pageCount = 0;
  FlashcardDeck::parseChapterPage(p.chapter, p.chapterLen, &titleLen, &page, &pageCount);
  return c->fn(c->ctx, line, p.wordLen, p.chapter, titleLen, page, pageCount, p.excerpt, p.excerptLen);
}

// A "word|chapter|excerpt" line of the places file. The excerpt is the remainder.
struct PlaceLine {
  bool ok;
  int wordLen;
  const char* chapter;
  int chapterLen;
  const char* excerpt;
  int excerptLen;
};

PlaceLine parsePlace(const char* line, const int len) {
  PlaceLine p{false, 0, nullptr, 0, nullptr, 0};
  const char* end = line + len;
  const auto* a = static_cast<const char*>(memchr(line, '|', static_cast<size_t>(len)));
  if (!a) return p;
  const auto* b = static_cast<const char*>(memchr(a + 1, '|', static_cast<size_t>(end - (a + 1))));
  if (!b) return p;
  p.ok = true;
  p.wordLen = static_cast<int>(a - line);
  p.chapter = a + 1;
  p.chapterLen = static_cast<int>(b - (a + 1));
  p.excerpt = b + 1;
  p.excerptLen = static_cast<int>(end - (b + 1));
  return p;
}

bool placeOf(const PlaceLine& p, const char* line, const std::string& word) {
  return p.ok && static_cast<size_t>(p.wordLen) == word.size() && memcmp(line, word.data(), word.size()) == 0;
}

bool placeAnchorLine(void* vc, const char* line, int len) {
  auto* c = static_cast<AnchorCtx*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (!p.ok) return true;
  int titleLen = p.chapterLen;
  int page = 0, pageCount = 0;
  FlashcardDeck::parseChapterPage(p.chapter, p.chapterLen, &titleLen, &page, &pageCount);
  return c->fn(c->ctx, line, p.wordLen, p.chapter, titleLen, page, pageCount, p.excerpt, p.excerptLen);
}

}  // namespace

int FlashcardDeck::sourceLength(const char* excerpt, const int len) {
  if (!excerpt) return 0;
  for (int i = 0; i + kTranslationSepLen <= len; i++) {
    if (memcmp(excerpt + i, kTranslationSep, kTranslationSepLen) == 0) return i;
  }
  return len;
}

int FlashcardDeck::stripRuby(const char* in, const int len, char* out, const int cap, const RubyVisitor visit,
                             void* ctx) {
  int n = 0, baseStart = -1;
  const char* reading = nullptr;
  for (int i = 0; i < len;) {
    if (i + kRubyMarkLen <= len && memcmp(in + i, kRubyOpen, kRubyMarkLen) == 0) {
      baseStart = n;
      reading = nullptr;
      i += kRubyMarkLen;
      continue;
    }
    if (i + kRubyMarkLen <= len && memcmp(in + i, kRubySep, kRubyMarkLen) == 0) {
      reading = in + i + kRubyMarkLen;
      i += kRubyMarkLen;
      continue;
    }
    if (i + kRubyMarkLen <= len && memcmp(in + i, kRubyClose, kRubyMarkLen) == 0) {
      const char* close = in + i;
      if (visit && baseStart >= 0 && reading && n > baseStart) {
        visit(ctx, baseStart, n, reading, static_cast<int>(close - reading));
      }
      baseStart = -1;
      reading = nullptr;
      i += kRubyMarkLen;
      continue;
    }
    if (!reading) {  // base text (or plain); a reading is skipped
      if (n >= cap) break;
      out[n++] = in[i];
    }
    i++;
  }
  // Never end on a partial sequence (only possible when `cap` cut the text).
  while (n > 0 && (static_cast<unsigned char>(out[n - 1]) & 0x80) != 0) {
    int lead = n - 1;
    while (lead > 0 && (static_cast<unsigned char>(out[lead]) & 0xC0) == 0x80) lead--;
    const auto b = static_cast<unsigned char>(out[lead]);
    const int want = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
    if (n - lead >= want) break;
    n = lead;
  }
  out[n] = '\0';
  return n;
}

const char* FlashcardDeck::findSurfaceForm(const char* word, const int wordLen, const char* excerpt,
                                           const int excerptLenIn, int* outLen) {
  if (!word || wordLen <= 0 || !excerpt || excerptLenIn <= 0) return nullptr;
  // Only the book's sentence: a translation stored after it names the word in another language.
  const int excerptLen = sourceLength(excerpt, excerptLenIn);
  if (excerptLen <= 0) return nullptr;

  const bool cjk = hasCjk(word, wordLen);

  // The ordinary card: the headword is printed on the page verbatim.
  if (const char* hit = findNoCase(excerpt, excerptLen, word, wordLen, /*requireBoundary=*/!cjk)) {
    if (outLen) *outLen = wordLen;
    return hit;
  }

  // CJK does not inflect, and a CJK excerpt has no spaces to split on — an exact miss is a miss.
  if (cjk) return nullptr;

  const char* best = nullptr;
  int bestLen = 0, bestShared = 0;
  int i = 0;
  while (i < excerptLen) {
    while (i < excerptLen && excerpt[i] == ' ') i++;
    const int start = i;
    while (i < excerptLen && excerpt[i] != ' ') i++;
    int tokLen = i - start;
    if (tokLen <= 0) continue;

    // Trim edge punctuation so the mark covers the word, not the comma after it.
    int s = start, e = start + tokLen;
    unsigned char tmp = 0;
    while (s < e && !wordByte(excerpt[s], tmp)) s++;
    while (e > s && !wordByte(excerpt[e - 1], tmp)) e--;
    tokLen = e - s;
    if (tokLen <= 0) continue;

    int normWord = 0, normTok = 0;
    const int shared = commonPrefixLen(word, wordLen, excerpt + s, tokLen, &normWord, &normTok);
    const int shorter = normWord < normTok ? normWord : normTok;
    if (shared < kSurfaceMinPrefix || shorter <= 0) continue;
    if (shared * 10 < shorter * 7) continue;  // < 70% of the shorter word
    if (shared > bestShared) {
      bestShared = shared;
      best = excerpt + s;
      bestLen = tokLen;
    }
  }

  if (!best) return nullptr;
  if (outLen) *outLen = bestLen;
  return best;
}

bool FlashcardDeck::forEachCardAnchor(const std::string& cachePath,
                                      bool (*fn)(void* ctx, const char* word, int wordLen, const char* title,
                                                 int titleLen, int page, int pageCount, const char* excerpt,
                                                 int excerptLen),
                                      void* ctx) {
  if (!fn) return false;
  AnchorCtx c{fn, ctx};
  if (!forEachLine(filePath(cachePath), anchorLine, &c)) return false;
  forEachLine(placesFilePath(cachePath), placeAnchorLine, &c);
  return true;
}

// ---------------------------------------------------------------------------
// rewriteDeck (shared atomic temp-file -> rename scaffold)
// ---------------------------------------------------------------------------

namespace {

// Bridges a (ctx, out, line, len) transform to forEachLine's signature, carrying
// the output file and a sticky ok flag so a single I/O failure stops the stream.
// Deck rewrites since boot; mergeBlob reports how many each pass cost.
uint32_t s_rewriteCount = 0;
uint32_t s_rewriteLogged = 0;  // rewrite-start lines written this boot; capped

struct RewriteAdapter {
  bool (*lineFn)(void* ctx, HalFile& out, const char* line, int len);
  void* ctx;
  HalFile* out;
  bool ok;
};

bool rewriteAdapterLine(void* a, const char* line, int len) {
  auto* r = static_cast<RewriteAdapter*>(a);
  r->ok = r->lineFn(r->ctx, *r->out, line, len);
  return r->ok;  // false -> forEachLine stops early on I/O failure
}

}  // namespace

bool FlashcardDeck::rewriteDeck(const std::string& cachePath, void* ctx,
                                bool (*lineFn)(void* ctx, HalFile& out, const char* line, int len),
                                bool (*tailFn)(void* ctx, HalFile& out)) {
  return rewriteFile(filePath(cachePath), tmpFilePath(cachePath), ctx, lineFn, tailFn);
}

bool FlashcardDeck::rewriteFile(const std::string& path, const std::string& tmpPath, void* ctx,
                                bool (*lineFn)(void* ctx, HalFile& out, const char* line, int len),
                                bool (*tailFn)(void* ctx, HalFile& out)) {
  s_rewriteCount++;
  if (s_rewriteLogged < 4) {
    s_rewriteLogged++;
    SdDebugLog::log("FCD", "rewrite start #%lu stackNow=%u stackMin=%u free=%u largest=%u",
                    static_cast<unsigned long>(s_rewriteCount), diagStackNow(), diagStackMin(), diagFree(),
                    diagLargest());
  }
  HalFile out;
  if (!Storage.openFileForWrite("FCD", tmpPath, out)) {
    LOG_ERR("FCD", "Failed to open temp for write: %s", tmpPath.c_str());
    SdDebugLog::log("FCD", "rewrite: temp open FAILED %s", tmpPath.c_str());
    return false;
  }
  RewriteAdapter ad{lineFn, ctx, &out, true};
  forEachLine(path, rewriteAdapterLine, &ad);
  if (ad.ok && tailFn) ad.ok = tailFn(ctx, out);
  out.close();

  if (!ad.ok) {
    LOG_ERR("FCD", "Deck rewrite failed: %s", tmpPath.c_str());
    SdDebugLog::log("FCD", "rewrite: write FAILED %s", tmpPath.c_str());
    Storage.remove(tmpPath.c_str());
    return false;
  }
  Storage.remove(path.c_str());
  if (!Storage.rename(tmpPath.c_str(), path.c_str())) {
    LOG_ERR("FCD", "Deck rewrite rename failed: %s", path.c_str());
    SdDebugLog::log("FCD", "rewrite: rename FAILED %s", path.c_str());
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Leitner core
// ---------------------------------------------------------------------------

uint16_t FlashcardDeck::restDays(const Sched& s) {
  if (s.box == LEARNING_BOX && s.fresh) return SHORT_REST_DAYS;
  return s.box <= TOP_BOX ? REST_DAYS[s.box] : 0;
}

bool FlashcardDeck::isReady(const Sched& s, const uint32_t today) {
  if (s.box < LEARNING_BOX || s.box > TOP_BOX) return false;  // Inbox and set-aside cards
  if (today == 0 || s.lastDay == 0) return true;
  return today > s.lastDay && today - s.lastDay >= restDays(s);
}

float FlashcardDeck::tickets(const Sched& s, const uint32_t today) {
  if (today == 0) return 1.0f;
  if (s.lastDay == 0 || today <= s.lastDay) return s.lastDay == 0 ? static_cast<float>(MAX_TICKETS) : 1.0f;
  const float waited = static_cast<float>(today - s.lastDay) / static_cast<float>(std::max<uint16_t>(restDays(s), 1));
  return std::clamp(waited, 1.0f, static_cast<float>(MAX_TICKETS));
}

void FlashcardDeck::applyAnswer(Sched& s, const bool correct, const uint32_t today) {
  if (s.box == SUSPENDED) return;
  if (s.box > TOP_BOX) s.box = TOP_BOX;
  if (correct) {
    if (s.box == INBOX_BOX || s.box == LEARNING_BOX) {
      s.box = s.box == INBOX_BOX ? LEARNING_BOX : FAMILIAR_BOX;
    } else {
      const uint32_t rest = restDays(s);
      const bool longWait =
          today > 0 && s.lastDay > 0 && today > s.lastDay && today - s.lastDay >= rest * SKIP_AFTER_RESTS;
      s.box = static_cast<uint8_t>(std::min<int>(TOP_BOX, s.box + (longWait ? 2 : 1)));
    }
    s.fresh = false;
  } else {
    if (s.misses < 255) s.misses++;
    if (isMastered(s.box)) {
      s.box = FAMILIAR_BOX;
      s.fresh = false;
    } else {
      s.box = LEARNING_BOX;
      s.fresh = true;
    }
  }
  s.dropped = false;
  s.lastDay = today;
}

bool FlashcardDeck::applyForgotLookup(Sched& s, const uint32_t today) {
  if (s.dropped) return false;
  if (s.box == FAMILIAR_BOX) {
    s.box = LEARNING_BOX;
    s.fresh = true;
  } else if (isMastered(s.box)) {
    s.box = FAMILIAR_BOX;
    s.fresh = false;
  } else {
    return false;
  }
  if (s.misses < 255) s.misses++;
  s.lastDay = today;
  s.dropped = true;
  return true;
}

// ---------------------------------------------------------------------------
// Schedule sync stamps
// ---------------------------------------------------------------------------

namespace {
uint16_t s_deviceTag = 0;

// A local schedule change: the old stamp becomes the base, the new one is (v, this device).
void restamp(FlashcardDeck::Sched& s, const uint32_t v) {
  s.baseVer = s.schedVer;
  s.baseTag = s.schedTag;
  s.schedVer = v;
  s.schedTag = FlashcardDeck::deviceTag();
}

int boxRank(const uint8_t box) { return box == FlashcardDeck::SUSPENDED ? 0 : box + 1; }
}  // namespace

uint16_t FlashcardDeck::deviceTagFor(const uint64_t chipId) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < 8; i++) {
    h ^= static_cast<uint8_t>(chipId >> (i * 8));
    h *= 16777619u;
  }
  const auto tag = static_cast<uint16_t>((h >> 16) ^ (h & 0xFFFF));
  return tag == 0 ? 1 : tag;
}

void FlashcardDeck::setDeviceTag(const uint16_t tag) { s_deviceTag = tag == 0 ? 1 : tag; }

uint16_t FlashcardDeck::deviceTag() {
#ifdef ARDUINO
  if (s_deviceTag == 0) s_deviceTag = deviceTagFor(ESP.getEfuseMac());
#endif
  return s_deviceTag == 0 ? 1 : s_deviceTag;
}

bool FlashcardDeck::takeIncomingSched(const Sched& local, const Sched& in) {
  if (in.schedVer == 0) return false;
  if (local.schedVer == 0) return true;
  if (in.schedVer == local.schedVer && in.schedTag == local.schedTag) return false;
  // Made on top of the other one: causal order decides.
  if ((in.baseVer == local.schedVer && in.baseTag == local.schedTag) ||
      (in.schedTag == local.schedTag && in.schedVer > local.schedVer)) {
    return true;
  }
  if ((local.baseVer == in.schedVer && local.baseTag == in.schedTag) ||
      (in.schedTag == local.schedTag && in.schedVer < local.schedVer)) {
    return false;
  }
  // Made without seeing each other: keep the later review, else the more cautious result.
  if (in.lastDay != 0 && local.lastDay != 0 && in.lastDay != local.lastDay) return in.lastDay > local.lastDay;
  if (boxRank(in.box) != boxRank(local.box)) return boxRank(in.box) < boxRank(local.box);
  if (in.misses != local.misses) return in.misses > local.misses;
  if (in.schedVer != local.schedVer) return in.schedVer > local.schedVer;
  return in.schedTag > local.schedTag;
}

int FlashcardDeck::newWordQuota(const int size, const int learning, const int inbox, const int limit) {
  if (inbox <= 0 || size <= 0) return 0;
  if (learning >= limit + limit / 2) return 0;
  if (learning >= limit) return 1;
  const int quota = std::max(1, size / 4);
  return std::max(1, std::min({quota, limit - learning, inbox}));
}

// ---------------------------------------------------------------------------
// enroll
// ---------------------------------------------------------------------------

bool FlashcardDeck::enroll(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                           const std::string& chapter, uint32_t dictHash, uint32_t nowMs, uint32_t windowMs,
                           const uint32_t today) {
  if (word.empty() || cachePath.empty()) return false;
  // Same filter, same reason, as LookupHistory::addWordIf (LookupHistory.cpp:362): a closed-class
  // function word is not study material. Enrollment is automatic on every in-book lookup, so
  // without this every "a"/"the"/"of" the reader taps became a card while being correctly kept
  // out of the history log — the two lists disagreeing about the same lookup.
  //
  // Ahead of the throttle deliberately: a word that can never be enrolled should not occupy a
  // slot in the re-enroll table either.
  if (DictStopwords::isStopword(word)) return false;

  // Before any file I/O: a throttled re-enroll skips the counting pass AND the full deck
  // rewrite below, which is the expensive half of looking a word up twice in one sitting.
  const uint32_t throttleKey = enrollKey(cachePath, word);
  if (enrollThrottled(throttleKey, nowMs, windowMs)) return true;

  const std::string path = filePath(cachePath);

  // Pass 1: count survivors and, if the word is already present, capture its
  // existing excerpt + chapter so we can preserve them when the new ones are empty.
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  forEachLine(path, countLine, &cc);

  // stripPipe stays FALSE for the excerpt (unlike chapter). The excerpt is the line remainder
  // and writeCard always emits all three optional fields — version|count|dictHash, 0 included —
  // so a line this build writes always has exactly seven header delimiters and parseLine's
  // all-digits sniffs always resolve against numeric fields. Any '|' in the excerpt lands past
  // the last one parseLine tracks and is returned intact. Stripping it would destroy the user's
  // sentence to buy a disambiguation the fixed field count already provides.
  char newExcerpt[EXCERPT_MAX];
  int newLen = sanitizeField(excerpt, newExcerpt, EXCERPT_MAX, /*stripPipe=*/false);
  // Empty new excerpt on a re-enroll keeps the previously captured sentence.
  const char* useExcerpt = newExcerpt;
  if (newLen == 0 && cc.dupSeen) {
    useExcerpt = cc.savedExcerpt;
    newLen = cc.savedExcerptLen;
  }

  // The association is decided ONCE, by the lookup that created the card, and changed after
  // that only by the user's explicit "Set Dict" (setCardDict). Every later lookup of the same
  // word resolves through whatever dictionary happens to be active then, so taking its value
  // here would silently undo that choice -- look the word up again tomorrow and the card
  // quietly reverts to the book's dictionary.
  //
  // A card recording 0 (a legacy line, or one synced from a peer that sent no 'D' line) is
  // still stamped: that is the only way those ever acquire an association. This also subsumes
  // the older rule that a context-free re-enroll (the history-list re-lookup, which passes 0)
  // must not erase what the original in-book lookup recorded.
  if (cc.dupSeen && cc.savedDictHash != 0) dictHash = cc.savedDictHash;

  char newChapter[CHAPTER_MAX];
  int chapLen = sanitizeField(chapter, newChapter, CHAPTER_MAX, /*stripPipe=*/true);
  const char* useChapter = newChapter;
  if (chapLen == 0 && cc.dupSeen) {
    useChapter = cc.savedChapter;
    chapLen = cc.savedChapterLen;
  }
  // A card already anchored to a page keeps it: another page becomes a place only through
  // addPlace. A card with no page takes the new one.
  if (cc.dupSeen && parseChapterPage(cc.savedChapter, cc.savedChapterLen, nullptr, nullptr, nullptr)) {
    useChapter = cc.savedChapter;
    chapLen = cc.savedChapterLen;
    useExcerpt = cc.savedExcerpt;
    newLen = cc.savedExcerptLen;
  }

  // Enroll is new content to propagate: stamp a fresh Lamport version and drop
  // any tombstone for this word so a stale remote delete can't resurrect over
  // this newer add on merge (mirrors LookupHistory::addWordVer).
  const uint32_t version = nextVersion(cachePath);
  clearTombstone(cachePath, word);

  // Lookup count: a brand-new card is 1; a re-enroll bumps the saved count. Local
  // only -- never synced (a received card starts at 1 on the peer).
  const uint32_t newCount = cc.dupSeen ? cc.savedCount + 1 : 1;

  // Fast path: brand-new word -> a single append. Prior cards are untouched.
  if (!cc.dupSeen) {
    HalFile out;
    if (!Storage.openFileForAppend("FCD", path.c_str(), out)) {
      LOG_ERR("FCD", "Failed to open for append: %s", path.c_str());
      return false;
    }
    Sched added{};
    added.lastDay = today;  // the day it was added: a session takes it from the next day
    const bool ok = writeCard(out, word.c_str(), word.size(), added, useChapter, chapLen, version, newCount, dictHash,
                              useExcerpt, newLen);
    out.close();
    if (!ok) LOG_ERR("FCD", "Enroll append failed: %s", path.c_str());
    if (ok) recordEnroll(throttleKey, nowMs, windowMs);
    if (ok) SessionTally::bump(SessionTally::get().cardsAdded);
    if (ok && today > 0 && !excerpt.empty()) noteSameDayLookup(cachePath, word, nowMs);
    return ok;
  }

  // Dedup path: drop the old copy while copying survivors, then append the
  // refreshed card as newest -- via the shared atomic rewrite.
  struct EnrollCtx {
    const std::string* word;
    const char* chapter;
    int chapLen;
    const char* excerpt;
    int excerptLen;
    uint32_t version;
    uint32_t count;
    uint32_t dictHash;
    Sched sched;
  } ec{&word, useChapter, chapLen, useExcerpt, newLen, version, newCount, dictHash, cc.savedSched};
  // Looking a reviewed word up again in the book: it was forgotten. Only an in-book lookup
  // counts (the history list and the definition page's Add pass no excerpt).
  if (today > 0 && !excerpt.empty() && applyForgotLookup(ec.sched, today)) restamp(ec.sched, nextVersion(cachePath));
  // An Inbox word looked up again is fresh in mind again: it waits a day like a new one.
  if (today > 0 && ec.sched.box == INBOX_BOX) ec.sched.lastDay = today;
  const bool ok = rewriteDeck(
      cachePath, &ec,
      [](void* ctx, HalFile& out, const char* line, int len) {
        auto* c = static_cast<EnrollCtx*>(ctx);
        if (lineWordEquals(line, len, *c->word)) return true;  // drop old copy
        return writeRaw(out, line, len) && out.write("\n", 1) == 1;
      },
      [](void* ctx, HalFile& out) {
        auto* c = static_cast<EnrollCtx*>(ctx);
        // The card keeps its schedule (applyForgotLookup aside).
        return writeCard(out, c->word->c_str(), c->word->size(), c->sched, c->chapter, c->chapLen, c->version, c->count,
                         c->dictHash, c->excerpt, c->excerptLen);
      });
  if (ok) recordEnroll(throttleKey, nowMs, windowMs);
  if (ok && today > 0 && !excerpt.empty() && ec.sched.box == INBOX_BOX) noteSameDayLookup(cachePath, word, nowMs);
  return ok;
}

// ---------------------------------------------------------------------------
// count / loadWindow
// ---------------------------------------------------------------------------

int FlashcardDeck::count(const std::string& cachePath) {
  CountCtx cc{nullptr, 0, false, {}, 0, {}, 0, 0, 0, {}};
  forEachLine(filePath(cachePath), countLine, &cc);
  return cc.count;
}

FlashcardDeck::Stats FlashcardDeck::computeStats(const std::string& cachePath, uint32_t today) {
  struct StatsCtx {
    Stats s;
    uint32_t today;
  } sc{{}, today};
  forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<StatsCtx*>(ctx);
        const Parsed p = parseLine(line, len);
        c->s.total++;
        if (p.box == SUSPENDED) {
          c->s.suspended++;
        } else {
          c->s.boxHist[p.box]++;
          if (isMastered(p.box)) c->s.mastered++;
          if (isReady(p.sched(), c->today)) c->s.ready++;
          if (inboxReady(p.sched(), c->today)) c->s.inboxReady++;
        }
        return true;
      },
      &sc);
  return sc.s;
}

bool FlashcardDeck::hasReadyCards(const std::string& cachePath, uint32_t today) {
  struct DueCtx {
    uint32_t today;
    bool found;
  } dc{today, false};
  forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<DueCtx*>(ctx);
        const Parsed p = parseLine(line, len);
        if (!isReady(p.sched(), c->today)) return true;
        c->found = true;
        return false;  // stop the scan at the first ready card
      },
      &dc);
  return dc.found;
}

namespace {
void fillEntry(FlashcardDeck::Entry& e, const char* line, const Parsed& p, const bool wordsOnly) {
  e.word.assign(line, static_cast<size_t>(p.wordLen));
  e.box = p.box;
  e.lastDay = p.lastDay;
  e.misses = p.misses;
  e.fresh = p.fresh;
  e.dropped = p.dropped;
  e.version = p.version;
  e.count = p.count;  // kept even in wordsOnly mode so the list row can show "xN"
  // Also kept in wordsOnly mode: the list view opens definitions straight from a row, so
  // it needs the association without a second pass over the deck.
  e.dictHash = p.dictHash;
  if (wordsOnly) {
    // List view shows word + box glyph only; skip the two string allocs.
    e.chapter.clear();
    e.excerpt.clear();
  } else {
    e.chapter.assign(p.chapter, static_cast<size_t>(p.chapterLen));
    e.excerpt.assign(p.excerpt, static_cast<size_t>(p.excerptLen));
  }
}
}  // namespace

int FlashcardDeck::indicesInBox(const std::string& cachePath, const uint8_t box, std::vector<uint16_t>& out) {
  out.clear();
  const int total = count(cachePath);
  if (total == 0) return 0;
  struct BoxCtx {
    uint8_t box;
    int fileIdx;
    int matches;
    std::vector<uint16_t>* out;
  } bc{box, 0, 0, &out};
  // Two passes: count, then fill an exactly reserved vector (no growth reallocations).
  const auto pass = [](void* ctx, const char* line, int len) {
    auto* c = static_cast<BoxCtx*>(ctx);
    const Parsed p = parseLine(line, len);
    const bool hit = c->box == MASTERED_BOX ? isMastered(p.box) : p.box == c->box;
    if (hit) {
      if (c->out->capacity() > c->out->size()) c->out->push_back(static_cast<uint16_t>(c->fileIdx));
      c->matches++;
    }
    c->fileIdx++;
    return true;
  };
  const std::string path = filePath(cachePath);
  forEachLine(path, pass, &bc);
  if (bc.matches == 0) return 0;
  out.reserve(static_cast<size_t>(bc.matches));
  bc.fileIdx = 0;
  bc.matches = 0;
  forEachLine(path, pass, &bc);
  // File order is oldest first: flip to newest-first indices, newest first.
  std::reverse(out.begin(), out.end());
  for (auto& v : out) v = static_cast<uint16_t>(total - 1 - v);
  return static_cast<int>(out.size());
}

int FlashcardDeck::loadAt(const std::string& cachePath, const uint16_t* idx, const int n, Entry* out,
                          const bool wordsOnly) {
  if (!idx || !out || n <= 0) return 0;
  const int total = count(cachePath);
  struct AtCtx {
    const uint16_t* idx;
    int n;
    int total;
    int fileIdx;
    int filled;
    Entry* out;
    bool wordsOnly;
  } ac{idx, n, total, 0, 0, out, wordsOnly};
  forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<AtCtx*>(ctx);
        const int newest = c->total - 1 - c->fileIdx++;
        for (int k = 0; k < c->n; k++) {
          if (c->idx[k] != newest) continue;
          fillEntry(c->out[k], line, parseLine(line, len), c->wordsOnly);
          c->filled++;
        }
        return c->filled < c->n;
      },
      &ac);
  return ac.filled;
}

int FlashcardDeck::loadWindow(const std::string& cachePath, int startNewest, int n, Entry* out, bool wordsOnly) {
  if (startNewest < 0 || n <= 0 || !out) return 0;
  const std::string path = filePath(cachePath);

  CountCtx cc{nullptr, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(path, countLine, &cc) || cc.count == 0) return 0;
  const int total = cc.count;
  if (startNewest >= total) return 0;

  const int want = std::min(n, total - startNewest);
  const int hi = total - 1 - startNewest;  // file index of out[0]
  const int lo = total - 1 - (startNewest + want - 1);

  struct WinCtx {
    int fileIdx;
    int lo;
    int hi;
    Entry* out;
    bool wordsOnly;
  } wc{0, lo, hi, out, wordsOnly};
  forEachLine(
      path,
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<WinCtx*>(ctx);
        const int idx = c->fileIdx++;
        if (idx < c->lo || idx > c->hi) return true;
        const Parsed p = parseLine(line, len);
        fillEntry(c->out[c->hi - idx], line, p, c->wordsOnly);  // newest-first offset
        return c->fileIdx <= c->hi;                             // stop once past the window
      },
      &wc);
  return want;
}

// ---------------------------------------------------------------------------
// removeAt
// ---------------------------------------------------------------------------

bool FlashcardDeck::removeAt(const std::string& cachePath, int index) {
  if (index < 0) return false;
  // The card is going away, so nothing is left for the re-count window to protect: a
  // re-lookup right after a delete must re-create the card, not be throttled against it.
  clearEnrollCooldown();
  const std::string path = filePath(cachePath);

  CountCtx cc{nullptr, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(path, countLine, &cc)) return false;
  if (index >= cc.count) return false;

  struct RemoveCtx {
    int seen;
    int skipIdx;
    std::string word;  // captured word of the dropped row (for the tombstone)
  } rc{0, index, {}};
  const bool ok = rewriteDeck(cachePath, &rc, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<RemoveCtx*>(ctx);
    if (c->seen++ == c->skipIdx) {
      const Parsed p = parseLine(line, len);
      c->word.assign(line, static_cast<size_t>(p.wordLen));
      return true;  // drop this row
    }
    return writeRaw(out, line, len) && out.write("\n", 1) == 1;
  });
  // Tombstone the dropped word so the delete propagates on sync.
  if (ok && !rc.word.empty()) {
    setTombstone(cachePath, rc.word, nextVersion(cachePath));
    forgetSameDayLookup(cachePath, rc.word);
    dropPlaces(cachePath, rc.word);
  }
  return ok;
}

bool FlashcardDeck::remove(const std::string& cachePath, const std::string& word) {
  if (word.empty() || cachePath.empty()) return false;
  clearEnrollCooldown();  // see removeAt()
  const std::string path = filePath(cachePath);

  // Scan first: skip the rewrite entirely if the word is absent.
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(path, countLine, &cc) || !cc.dupSeen) return false;

  const bool ok =
      rewriteDeck(cachePath, const_cast<std::string*>(&word), [](void* ctx, HalFile& out, const char* line, int len) {
        const auto* w = static_cast<const std::string*>(ctx);
        if (lineWordEquals(line, len, *w)) return true;  // drop the matching row
        return writeRaw(out, line, len) && out.write("\n", 1) == 1;
      });
  // Tombstone the dropped word so the delete propagates on sync.
  if (ok) {
    setTombstone(cachePath, word, nextVersion(cachePath));
    forgetSameDayLookup(cachePath, word);
    dropPlaces(cachePath, word);
  }
  return ok;
}

// ---------------------------------------------------------------------------
// grade
// ---------------------------------------------------------------------------

bool FlashcardDeck::grade(const std::string& cachePath, const std::string& word, bool correct, uint32_t today) {
  if (word.empty() || cachePath.empty()) return false;
  // No clock (today == 0): refuse to record the grade at all. Every interval this would write
  // would be measured from day 0, and with no date every card is ready -- so nothing would stop
  // the same card being re-drawn and promoted a box every session until it was mastered.
  // A drill without a date is not spaced repetition; leave the schedule exactly as it was.
  if (today == 0) return false;
  const std::string path = filePath(cachePath);

  // Scan first: skip the rewrite entirely if the word is absent.
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(path, countLine, &cc) || !cc.dupSeen) return false;

  struct GradeCtx {
    const std::string* word;
    bool correct;
    uint32_t today;
    uint8_t before;
    uint32_t stamp;
  } gc{&word, correct, today, INBOX_BOX, nextVersion(cachePath)};
  const bool ok = rewriteDeck(cachePath, &gc, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<GradeCtx*>(ctx);
    const Parsed p = parseLine(line, len);
    if (static_cast<size_t>(p.wordLen) != c->word->size() || memcmp(line, c->word->c_str(), p.wordLen) != 0)
      return writeRaw(out, line, len) && out.write("\n", 1) == 1;  // copy verbatim
    Sched sc = p.sched();
    applyAnswer(sc, c->correct, c->today);
    restamp(sc, c->stamp);
    c->before = p.box;
    // The schedule carries its own stamp: the card's content version, lookup count and
    // dictionary are kept.
    return writeCard(out, line, static_cast<size_t>(p.wordLen), sc, p.chapter, p.chapterLen, p.version, p.count,
                     p.dictHash, p.excerpt, p.excerptLen);
  });
  // Retention counts the cards that came back from a long rest.
  if (ok && gc.before >= FAMILIAR_BOX && !isSuspended(gc.before)) recordRetention(cachePath, today, correct);
  return ok;
}

// ---------------------------------------------------------------------------
// suspend / unsuspend  (fixed-value row rewrite over the shared rewriteDeck
// scaffold; no deck materialization, no new heap)
// ---------------------------------------------------------------------------

bool FlashcardDeck::suspend(const std::string& cachePath, const std::string& word) {
  return setBoxForWord(cachePath, word, SUSPENDED);
}

bool FlashcardDeck::unsuspend(const std::string& cachePath, const std::string& word) {
  return setBoxForWord(cachePath, word, INBOX_BOX);
}

bool FlashcardDeck::setBoxForWord(const std::string& cachePath, const std::string& word, uint8_t box) {
  if (word.empty() || cachePath.empty()) return false;
  const std::string path = filePath(cachePath);

  // Scan first: skip the rewrite entirely if the word is absent.
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(path, countLine, &cc) || !cc.dupSeen) return false;

  // Force the matched row's box, copying every other line verbatim.
  struct SetCtx {
    const std::string* word;
    uint8_t box;
    uint32_t stamp;
  } sc{&word, box, nextVersion(cachePath)};
  return rewriteDeck(cachePath, &sc, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<SetCtx*>(ctx);
    const Parsed p = parseLine(line, len);
    if (static_cast<size_t>(p.wordLen) != c->word->size() || memcmp(line, c->word->c_str(), p.wordLen) != 0)
      return writeRaw(out, line, len) && out.write("\n", 1) == 1;  // copy verbatim
    // suspend/unsuspend change the schedule only: version, count and dictHash are kept.
    Sched forced = p.sched();
    forced.box = c->box;
    forced.lastDay = 0;
    forced.fresh = false;
    forced.dropped = false;
    restamp(forced, c->stamp);
    return writeCard(out, line, static_cast<size_t>(p.wordLen), forced, p.chapter, p.chapterLen, p.version, p.count,
                     p.dictHash, p.excerpt, p.excerptLen);
  });
}

// ---------------------------------------------------------------------------
// buildSession
// ---------------------------------------------------------------------------

namespace {

// The set-aside pass: the newest `cap` suspended cards, via a fixed ring over the oldest-first
// stream (no per-deck allocation).
struct AsideCtx {
  int total;
  int fileIdx;
  uint16_t* ring;  // size cap
  int cap;
  int seen;
};

bool asideLine(void* ctx, const char* line, int len) {
  auto* c = static_cast<AsideCtx*>(ctx);
  const int fileIdx = c->fileIdx++;
  if (parseLine(line, len).box != FlashcardDeck::SUSPENDED) return true;
  c->ring[c->seen % c->cap] = static_cast<uint16_t>(c->total - 1 - fileIdx);
  c->seen++;
  return true;
}

// A weighted draw without replacement in one streaming pass (Efraimidis-Spirakis): each card's
// key is log(u) / weight for a uniform u in (0, 1], and the largest keys win. The same odds as
// drawing tickets from a hat one at a time, each card holding `weight` tickets.
struct TopKeys {
  float key[FlashcardDeck::SESSION_MAX];
  uint16_t idx[FlashcardDeck::SESSION_MAX];
  int n;
  int cap;
  void offer(const float k, const uint16_t i) {
    int j;
    if (n < cap) {
      j = n++;
    } else if (cap > 0 && k > key[n - 1]) {
      j = n - 1;
    } else {
      return;
    }
    for (; j > 0 && key[j - 1] < k; j--) {
      key[j] = key[j - 1];
      idx[j] = idx[j - 1];
    }
    key[j] = k;
    idx[j] = i;
  }
};

constexpr int NEW_MAX = FlashcardDeck::SESSION_MAX / 4;  // newWordQuota never exceeds this

struct SessionCtx {
  uint32_t today;
  uint32_t rng;
  int total;
  int fileIdx;
  TopKeys learning;  // ready Learning cards
  TopKeys settled;   // ready Familiar and Mastered cards
  int learningReady;
  int settledReady;
  int learningCount;        // every Learning card, ready or not (the Learning limit counts them all)
  uint16_t inbox[NEW_MAX];  // ring of the newest Inbox cards
  int inboxSeen;
};

float drawKey(SessionCtx* c, const float weight) {
  c->rng ^= c->rng << 13;
  c->rng ^= c->rng >> 17;
  c->rng ^= c->rng << 5;
  const float u = static_cast<float>((c->rng >> 8) + 1) / 16777217.0f;
  return logf(u) / weight;
}

bool sessionLine(void* ctx, const char* line, int len) {
  auto* c = static_cast<SessionCtx*>(ctx);
  const auto newestIdx = static_cast<uint16_t>(c->total - 1 - c->fileIdx++);
  const Parsed p = parseLine(line, len);
  if (p.box == FlashcardDeck::INBOX_BOX) {
    if (!FlashcardDeck::inboxReady(p.sched(), c->today)) return true;  // added today
    c->inbox[c->inboxSeen % NEW_MAX] = newestIdx;
    c->inboxSeen++;
    return true;
  }
  if (p.box == FlashcardDeck::LEARNING_BOX) c->learningCount++;
  const FlashcardDeck::Sched sc = p.sched();
  if (!FlashcardDeck::isReady(sc, c->today)) return true;
  const float key = drawKey(c, FlashcardDeck::tickets(sc, c->today));
  if (p.box == FlashcardDeck::LEARNING_BOX) {
    c->learningReady++;
    c->learning.offer(key, newestIdx);
  } else {
    c->settledReady++;
    c->settled.offer(key, newestIdx);
  }
  return true;
}

}  // namespace

int FlashcardDeck::buildSession(const std::string& cachePath, const SessionPlan& plan, const uint32_t today,
                                uint16_t* out, const uint32_t seed, int* outNew) {
  if (outNew) *outNew = 0;
  if (!out) return 0;
  const int size = std::clamp(plan.size, 0, SESSION_MAX);
  if (size == 0) return 0;
  const std::string path = filePath(cachePath);
  const int total = count(cachePath);
  if (total == 0) return 0;

  // ~300 B on the stack, no heap: the two draw tables are bounded by SESSION_MAX.
  SessionCtx c{};
  c.today = today;
  c.rng = seed == 0 ? 1u : seed;
  c.total = total;
  c.learning.cap = size;
  c.settled.cap = size;
  forEachLine(path, sessionLine, &c);

  const int inbox = c.inboxSeen;
  const int newCount =
      plan.allowNew ? std::min({newWordQuota(size, c.learningCount, inbox, plan.learningLimit), inbox, NEW_MAX}) : 0;
  int written = 0;
  for (int k = 0; k < newCount; k++) out[written++] = c.inbox[(c.inboxSeen - 1 - k) % NEW_MAX];

  // The rest: in proportion to what is ready, Learning never under a third, and a group that
  // runs short hands its slots to the other.
  const int room = size - newCount;
  const int learningReady = std::min(c.learningReady, c.learning.n);
  const int settledReady = std::min(c.settledReady, c.settled.n);
  int learningTake = learningReady;
  int settledTake = settledReady;
  if (learningReady + settledReady > room) {
    const int readyTotal = c.learningReady + c.settledReady;
    const int share = (room * c.learningReady + readyTotal / 2) / readyTotal;
    learningTake = std::min(learningReady, std::max(share, (room + 2) / 3));
    settledTake = std::min(settledReady, room - learningTake);
    learningTake = std::min(learningReady, room - settledTake);
  }
  for (int k = 0; k < learningTake; k++) out[written++] = c.learning.idx[k];
  for (int k = 0; k < settledTake; k++) out[written++] = c.settled.idx[k];
  if (outNew) *outNew = newCount;
  return written;
}

int FlashcardDeck::buildAsideSession(const std::string& cachePath, int cap, uint16_t* out) {
  if (cap <= 0 || !out) return 0;
  const int total = count(cachePath);
  if (total == 0) return 0;
  constexpr int ASIDE_MAX = 64;
  cap = std::min(cap, ASIDE_MAX);
  uint16_t ring[ASIDE_MAX];
  AsideCtx ac{total, 0, ring, cap, 0};
  forEachLine(filePath(cachePath), asideLine, &ac);
  // Emit newest-first: the most recently written slot holds the newest card.
  const int m = std::min(ac.seen, cap);
  for (int k = 0; k < m; k++) out[k] = ring[(ac.seen - 1 - k) % cap];
  return m;
}

// ===========================================================================
// Cross-device sync ("fc" blob) -- mirrors LookupHistory's Lamport-versioned
// delta sync, with the all-at-once keyframe replaced by a rolling cursor so the
// per-sync blob is bounded by a card count, not deck size.
// ===========================================================================

namespace {

// Parse a tombstone line "word|VER": returns the version, sets *wordLen to the
// word length (the bytes before the last '|'). A line with no '|' is treated as
// a bare word at version 0.
uint32_t parseTomb(const char* line, int len, int* wordLen) {
  int p = -1;
  for (int i = len - 1; i >= 0; i--)
    if (line[i] == '|') {
      p = i;
      break;
    }
  if (p < 0) {
    *wordLen = len;
    return 0;
  }
  *wordLen = p;
  return parseU32(line + p + 1, len - (p + 1));
}

bool tombLineWordEquals(const char* line, int len, const std::string& word) {
  int wl = 0;
  parseTomb(line, len, &wl);
  return static_cast<size_t>(wl) == word.size() && memcmp(line, word.c_str(), static_cast<size_t>(wl)) == 0;
}

// A "word|VER[.TAG]" line: the version and tag after the last '|'.
uint32_t parseWordStamp(const char* line, const int len, int* wordLen, uint16_t* tag) {
  const uint32_t v = parseTomb(line, len, wordLen);
  uint32_t ver = 0;
  uint16_t t = 0;
  if (*wordLen < len) parseStampAt(line, len, *wordLen + 1, ver, t);
  if (tag) *tag = t;
  return v;
}

struct WordLineCtx {
  const std::string* word;
  HalFile* out;
  bool ok;
  bool found;
  uint32_t ver;
  uint16_t tag;
};

bool wordLineCopyOthers(void* ctx, const char* line, int len) {
  auto* c = static_cast<WordLineCtx*>(ctx);
  if (tombLineWordEquals(line, len, *c->word)) {
    c->found = true;
    return true;
  }
  c->ok = c->ok && writeRaw(*c->out, line, len) && c->out->write("\n", 1) == 1;
  return c->ok;
}

bool wordLineFind(void* ctx, const char* line, int len) {
  auto* c = static_cast<WordLineCtx*>(ctx);
  if (!tombLineWordEquals(line, len, *c->word)) return true;
  int wl = 0;
  c->ver = parseWordStamp(line, len, &wl, &c->tag);
  c->found = true;
  return false;
}

// Stamp of `word` in a "word|VER[.TAG]" file; false when it has no line.
bool wordLineStamp(const std::string& path, const std::string& word, uint32_t* ver, uint16_t* tag) {
  WordLineCtx c{&word, nullptr, true, false, 0, 0};
  FlashcardDeck::forEachLine(path, wordLineFind, &c);
  if (ver) *ver = c.ver;
  if (tag) *tag = c.tag;
  return c.found;
}

// Replace `word`'s line with word + tail ("|VER[.TAG]") and move it last.
void upsertWordLine(const std::string& path, const std::string& tmp, const std::string& word, const char* tail,
                    const int tailLen) {
  HalFile out;
  if (!Storage.openFileForWrite("FCD", tmp, out)) {
    LOG_ERR("FCD", "Failed to open temp: %s", tmp.c_str());
    return;
  }
  WordLineCtx c{&word, &out, true, false, 0, 0};
  FlashcardDeck::forEachLine(path, wordLineCopyOthers, &c);
  c.ok = c.ok && out.write(word.c_str(), word.size()) == word.size() && writeRaw(out, tail, tailLen) &&
         out.write("\n", 1) == 1;
  out.close();
  if (!c.ok) {
    LOG_ERR("FCD", "Word line write failed: %s", tmp.c_str());
    Storage.remove(tmp.c_str());
    return;
  }
  Storage.remove(path.c_str());
  Storage.rename(tmp.c_str(), path.c_str());
}

void removeWordLine(const std::string& path, const std::string& tmp, const std::string& word) {
  if (!wordLineStamp(path, word, nullptr, nullptr)) return;  // the common case: nothing to drop
  HalFile out;
  if (!Storage.openFileForWrite("FCD", tmp, out)) return;
  WordLineCtx c{&word, &out, true, false, 0, 0};
  FlashcardDeck::forEachLine(path, wordLineCopyOthers, &c);
  out.close();
  if (!c.ok) {
    Storage.remove(tmp.c_str());
    return;
  }
  Storage.remove(path.c_str());
  Storage.rename(tmp.c_str(), path.c_str());
}

// Single-number Lamport counter file IO (dictionary_flashcards.ver).
uint32_t readCounterFile(const std::string& path) {
  HalFile f;
  if (!Storage.openFileForRead("FCD", path, f)) return 0;
  char buf[16];
  int n = 0;
  while (f.available() && n < 15) {
    const int b = f.read();
    if (b < '0' || b > '9') break;
    buf[n++] = static_cast<char>(b);
  }
  return n ? parseU32(buf, n) : 0;
}

bool writeCounterFile(const std::string& path, uint32_t v) {
  HalFile f;
  if (!Storage.openFileForWrite("FCD", path, f)) return false;
  char buf[16];
  const int n = snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(v));
  const bool ok = f.write(buf, static_cast<size_t>(n)) == static_cast<size_t>(n);
  f.close();
  return ok;
}

// Build the wire card payload "word|chapter|version|excerpt" (no schedule)
// from a parsed deck line into buf. Returns the length, or -1 if it would not
// fit (defensive; a payload is always shorter than its source deck line).
int buildCardPayload(char* buf, int cap, const char* line, const Parsed& p) {
  char ver[12];
  const int vlen = snprintf(ver, sizeof(ver), "%lu", static_cast<unsigned long>(p.version));
  const int total = p.wordLen + 1 + p.chapterLen + 1 + vlen + 1 + p.excerptLen;
  if (total > cap) return -1;
  int n = 0;
  memcpy(buf + n, line, static_cast<size_t>(p.wordLen));
  n += p.wordLen;
  buf[n++] = '|';
  if (p.chapterLen > 0) memcpy(buf + n, p.chapter, static_cast<size_t>(p.chapterLen));
  n += p.chapterLen;
  buf[n++] = '|';
  memcpy(buf + n, ver, static_cast<size_t>(vlen));
  n += vlen;
  buf[n++] = '|';
  if (p.excerptLen > 0) memcpy(buf + n, p.excerpt, static_cast<size_t>(p.excerptLen));
  n += p.excerptLen;
  return n;
}

// Serialize accumulator shared by the tombstone / delta / rolling passes.
struct FcUploadCtx {
  uint8_t* out = nullptr;
  size_t used = 0;
  size_t cap = 0;
  uint32_t lastVer = 0;   // delta filter: emit cards/tombs with version > lastVer as deltas
  uint32_t maxVer = 0;    // highest version emitted (advances the watermark)
  int tombCount = 0;      // phase-1 NEW tombstones (version > lastVer)
  int histCount = 0;      // phase-2 delta cards (version > lastVer): genuinely new/changed
  int rollCount = 0;      // phase-4 rolling-slice cards (version <= lastVer): re-broadcast heal
  int tombRollCount = 0;  // phase-3 rolling-slice tombstones (version <= lastVer): re-broadcast heal
  bool truncated = false;
  int fileIdx = 0;               // running deck index for the card rolling passes
  uint32_t cursorStart = 0;      // card rolling resume index (deck file index)
  int nextCursor = 0;            // index after the last rolling card emitted
  int tombFileIdx = 0;           // running tomb index for the tomb rolling passes
  uint32_t tombCursorStart = 0;  // tomb rolling resume index (tomb file index)
  int nextTombCursor = 0;        // index after the last rolling tomb emitted
  int phase = 0;                 // rolling sub-pass: 1 = [cursorStart, N), 2 = [0, cursorStart)
  int schedCount = 0;            // schedule-only lines
  int placeGroupCount = 0;       // place groups emitted
  const std::string* cachePath = nullptr;
  std::string pverPath;  // places stamps, for the rolling records
};

// Append "tag<payload>\n" if it fits; set truncated + return false otherwise.
// "word|dictHash|version" for a 'D' line: the dictionary a card was saved from.
//
// A SEPARATE line type rather than an eighth field on 'H', because the card decoder in
// mergeBlob() finds exactly three pipes and then takes the excerpt as everything after the
// third. An older device reading an extended 'H' would therefore store "dictHash|excerpt" as
// the excerpt and re-broadcast that corruption through the rolling heal. Unknown line types,
// by contrast, are skipped by construction (`lineStart[0] != want`), so 'D' is invisible to
// every build that predates it.
int buildDictPayload(char* buf, int cap, const char* line, const Parsed& p) {
  char nums[24];
  const int nlen = snprintf(nums, sizeof(nums), "|%lu|%lu", static_cast<unsigned long>(p.dictHash),
                            static_cast<unsigned long>(p.version));
  if (p.wordLen + nlen > cap) return -1;
  memcpy(buf, line, static_cast<size_t>(p.wordLen));
  memcpy(buf + p.wordLen, nums, static_cast<size_t>(nlen));
  return p.wordLen + nlen;
}

// "word|ver.tag|base.btag|box|sched|count" for an 'S' line.
int buildSchedPayload(char* buf, int cap, const char* line, const Parsed& p) {
  const FlashcardDeck::Sched sc = p.sched();
  char sched[48];
  formatSched(sched, sizeof(sched), sc, false);
  char nums[112];
  const int nlen = snprintf(nums, sizeof(nums), "|%lu.%u|%lu.%u|%u|%s|%lu", static_cast<unsigned long>(sc.schedVer),
                            static_cast<unsigned>(sc.schedTag), static_cast<unsigned long>(sc.baseVer),
                            static_cast<unsigned>(sc.baseTag), static_cast<unsigned>(sc.box), sched,
                            static_cast<unsigned long>(p.count));
  if (nlen <= 0 || p.wordLen + nlen > cap) return -1;
  memcpy(buf, line, static_cast<size_t>(p.wordLen));
  memcpy(buf + p.wordLen, nums, static_cast<size_t>(nlen));
  return p.wordLen + nlen;
}

bool fcEmit(FcUploadCtx* c, char tag, const char* payload, int plen) {
  const size_t need = 1 + static_cast<size_t>(plen) + 1;
  if (c->used + need > c->cap) {
    c->truncated = true;
    return false;
  }
  c->out[c->used++] = static_cast<uint8_t>(tag);
  memcpy(c->out + c->used, payload, static_cast<size_t>(plen));
  c->used += static_cast<size_t>(plen);
  c->out[c->used++] = static_cast<uint8_t>('\n');
  return true;
}

// One card's H, D and S lines, all or nothing. False when they did not fit (nothing written).
bool emitCardRecord(FcUploadCtx* c, const char* line, const Parsed& p) {
  const size_t start = c->used;
  char buf[512];
  const int n = buildCardPayload(buf, sizeof(buf), line, p);
  if (n < 0) return true;  // pathological oversize; skip
  bool ok = fcEmit(c, 'H', buf, n);
  if (ok && p.dictHash != 0) {
    const int dn = buildDictPayload(buf, sizeof(buf), line, p);
    ok = dn < 0 || fcEmit(c, 'D', buf, dn);
  }
  if (ok && (p.schedVer > 0 || p.count > 1)) {
    const int sn = buildSchedPayload(buf, sizeof(buf), line, p);
    ok = sn < 0 || fcEmit(c, 'S', buf, sn);
  }
  if (!ok) c->used = start;
  return ok;
}

}  // namespace

// --- Lamport clock ---------------------------------------------------------

uint32_t FlashcardDeck::loadCounter(const std::string& cachePath) {
  const std::string verPath = verFilePath(cachePath);
  uint32_t cur = readCounterFile(verPath);
  if (cur == 0) {
    // .ver missing/zero: reconstruct as the max version across deck + tombstones
    // (covers upgrade from unversioned decks and a lost counter), then persist.
    uint32_t mx = 0;
    forEachLine(
        filePath(cachePath),
        [](void* ctx, const char* line, int len) {
          auto* m = static_cast<uint32_t*>(ctx);
          const uint32_t v = parseLine(line, len).version;
          if (v > *m) *m = v;
          return true;
        },
        &mx);
    forEachLine(
        tombFilePath(cachePath),
        [](void* ctx, const char* line, int len) {
          auto* m = static_cast<uint32_t*>(ctx);
          int wl = 0;
          const uint32_t v = parseTomb(line, len, &wl);
          if (v > *m) *m = v;
          return true;
        },
        &mx);
    cur = mx;
    if (cur > 0) writeCounterFile(verPath, cur);
  }
  return cur;
}

uint32_t FlashcardDeck::nextVersion(const std::string& cachePath) {
  const uint32_t v = loadCounter(cachePath) + 1;
  writeCounterFile(verFilePath(cachePath), v);
  return v;
}

void FlashcardDeck::observeVersion(const std::string& cachePath, uint32_t v) {
  if (v > loadCounter(cachePath)) writeCounterFile(verFilePath(cachePath), v);
}

// --- Per-word version lookups ----------------------------------------------

uint32_t FlashcardDeck::tombstoneVersionOf(const std::string& cachePath, const std::string& word) {
  struct C {
    const std::string* word;
    uint32_t ver;
  } c{&word, 0};
  forEachLine(
      tombFilePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<C*>(ctx);
        if (tombLineWordEquals(line, len, *c->word)) {
          int wl = 0;
          const uint32_t v = parseTomb(line, len, &wl);
          if (v > c->ver) c->ver = v;
        }
        return true;
      },
      &c);
  return c.ver;
}

// --- Tombstone file (dictionary_flashcards.tomb) ---------------------------

void FlashcardDeck::setTombstone(const std::string& cachePath, const std::string& word, uint32_t version) {
  char tail[16];
  const int n = snprintf(tail, sizeof(tail), "|%lu", static_cast<unsigned long>(version));
  upsertWordLine(tombFilePath(cachePath), cachePath + "/dictionary_flashcards.tomb.tmp", word, tail, n);
}

void FlashcardDeck::clearTombstone(const std::string& cachePath, const std::string& word) {
  removeWordLine(tombFilePath(cachePath), cachePath + "/dictionary_flashcards.tomb.tmp", word);
}

// --- Places stamps (dictionary_flashcards.pver) ------------------------------

void FlashcardDeck::bumpPlacesVer(const std::string& cachePath, const std::string& word) {
  char tail[24];
  const int n = snprintf(tail, sizeof(tail), "|%lu.%u", static_cast<unsigned long>(nextVersion(cachePath)),
                         static_cast<unsigned>(deviceTag()));
  const std::string path = placesVerFilePath(cachePath);
  upsertWordLine(path, path + ".tmp", word, tail, n);
}

// --- Merge primitives (no version bump; the wire version is authoritative) --

bool FlashcardDeck::forEachCardDict(const std::string& cachePath,
                                    bool (*fn)(void* ctx, const char* word, int wordLen, uint32_t dictHash),
                                    void* ctx) {
  struct C {
    bool (*fn)(void*, const char*, int, uint32_t);
    void* ctx;
  } c{fn, ctx};
  return forEachLine(
      filePath(cachePath),
      [](void* raw, const char* line, int len) {
        auto* cc = static_cast<C*>(raw);
        const Parsed p = parseLine(line, len);
        return cc->fn(cc->ctx, line, p.wordLen, p.dictHash);
      },
      &c);
}

bool FlashcardDeck::cardDict(const std::string& cachePath, const std::string& word, uint32_t& outDictHash,
                             uint32_t* outCount) {
  // Deliberately not CountCtx: that carries a 160-byte excerpt and an 80-byte chapter on the
  // stack for fields this query never reads. Four words is enough, and the ESP32-C3 stack is
  // small enough for the difference to matter on a path called before every flip.
  struct Q {
    const std::string* word;
    uint32_t hash;
    uint32_t count;
    bool found;
  } q{&word, 0, 1, false};

  const bool opened = forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<Q*>(ctx);
        const Parsed p = parseLine(line, len);
        if (static_cast<size_t>(p.wordLen) != c->word->size() || memcmp(line, c->word->c_str(), p.wordLen) != 0) {
          return true;  // keep scanning
        }
        c->hash = p.dictHash;
        c->count = p.count;
        c->found = true;
        return false;  // stop at the match — the deck holds one line per word
      },
      &q);
  if (!opened || !q.found) return false;  // no deck file, or no card for this word
  outDictHash = q.hash;
  if (outCount) *outCount = q.count;
  return true;
}

// Apply a 'D' line: set the dictionary a card was saved from, leaving every other field alone.
// Separate from the content because the association travels on its own line and may arrive
// for a card this device already had (no content change) as well as one that just landed.
bool FlashcardDeck::setCardDict(const std::string& cachePath, const std::string& word, uint32_t dictHash) {
  // Scan before rewriting. rewriteDeck reads the whole deck, writes a temp copy and renames, so
  // it is far too expensive to run unconditionally here: the rolling heal re-broadcasts a 'D'
  // for every card in its slice on every sync, and nearly all of those carry a value this device
  // already has. Without this guard a sync costs one full deck rewrite per healed card.
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return false;
  if (cc.savedDictHash == dictHash) return true;  // already correct — no I/O, no SD wear

  struct D {
    const std::string* word;
    uint32_t dictHash;
  } d{&word, dictHash};
  return rewriteDeck(cachePath, &d, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<D*>(ctx);
    const Parsed p = parseLine(line, len);
    if (static_cast<size_t>(p.wordLen) != c->word->size() || memcmp(line, c->word->c_str(), p.wordLen) != 0)
      return writeRaw(out, line, len) && out.write("\n", 1) == 1;  // copy verbatim
    // Only the dictionary changes. the box and schedule are this device's own and are never
    // synced; version/count/chapter/excerpt are whatever the 'H' pass already settled.
    return writeCard(out, line, static_cast<size_t>(p.wordLen), p.sched(), p.chapter, p.chapterLen, p.version, p.count,
                     c->dictHash, p.excerpt, p.excerptLen);
  });
}

// ---------------------------------------------------------------------------
// Places
// ---------------------------------------------------------------------------

namespace {

// The same page: the same chapter field with its page token, or the same sentence (the page
// numbers move when the layout changes, the sentence does not).
bool samePlace(const char* chA, const int chALen, const char* exA, const int exALen, const char* chB, const int chBLen,
               const char* exB, const int exBLen) {
  if (chALen > 0 && chALen == chBLen && memcmp(chA, chB, static_cast<size_t>(chALen)) == 0 &&
      FlashcardDeck::parseChapterPage(chA, chALen, nullptr, nullptr, nullptr)) {
    return true;
  }
  const int a = FlashcardDeck::sourceLength(exA, exALen);
  const int b = FlashcardDeck::sourceLength(exB, exBLen);
  return a > 0 && a == b && memcmp(exA, exB, static_cast<size_t>(a)) == 0;
}

bool writePlace(HalFile& out, const std::string& word, const char* chapter, const int chapterLen, const char* excerpt,
                const int excerptLen) {
  bool ok = writeRaw(out, word.data(), static_cast<int>(word.size())) && writeRaw(out, "|", 1);
  if (ok && chapterLen > 0) ok = writeRaw(out, chapter, chapterLen);
  ok = ok && writeRaw(out, "|", 1);
  if (ok && excerptLen > 0) ok = writeRaw(out, excerpt, excerptLen);
  return ok && writeRaw(out, "\n", 1);
}

// "<title> page/pageCount" from `chapter` (its own token replaced, or appended when it has none)
// into out[0..CHAPTER_MAX]. Returns the length, or -1 when it would not fit beside the title or
// already says that page.
int retokenChapter(const char* chapter, const int len, const int page, const int pageCount, char* out) {
  int titleLen = len;
  int oldPage = 0, oldCount = 0;
  if (FlashcardDeck::parseChapterPage(chapter, len, &titleLen, &oldPage, &oldCount) && oldPage == page &&
      oldCount == pageCount) {
    return -1;
  }
  if (titleLen > 0) memcpy(out, chapter, static_cast<size_t>(titleLen));
  const int tokenLen = snprintf(out + titleLen, static_cast<size_t>(FlashcardDeck::CHAPTER_MAX + 1 - titleLen),
                                " %d/%d", page, pageCount);
  if (tokenLen <= 0 || titleLen + tokenLen > FlashcardDeck::CHAPTER_MAX) return -1;
  return titleLen + tokenLen;
}

// One word's extra places, streamed: counts them, and copies out the `want`-th (1-based) or
// notes whether any matches `match*`.
struct PlaceScan {
  const std::string* word;
  int count;
  int want;
  char chapter[FlashcardDeck::CHAPTER_MAX];
  int chapterLen;
  char excerpt[FlashcardDeck::EXCERPT_MAX];
  int excerptLen;
  const char* matchChapter;
  int matchChapterLen;
  const char* matchExcerpt;
  int matchExcerptLen;
  bool matched;
  int matchedAt;  // 1-based index of the first extra whose excerpt is exactly matchExcerpt
};

bool placeScanLine(void* vc, const char* line, int len) {
  auto* c = static_cast<PlaceScan*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (!placeOf(p, line, *c->word)) return true;
  c->count++;
  if (c->count == c->want) {
    c->chapterLen = std::min(p.chapterLen, FlashcardDeck::CHAPTER_MAX);
    if (c->chapterLen > 0) memcpy(c->chapter, p.chapter, static_cast<size_t>(c->chapterLen));
    c->excerptLen = std::min(p.excerptLen, FlashcardDeck::EXCERPT_MAX);
    if (c->excerptLen > 0) memcpy(c->excerpt, p.excerpt, static_cast<size_t>(c->excerptLen));
  }
  if (c->matchChapter && !c->matched &&
      samePlace(c->matchChapter, c->matchChapterLen, c->matchExcerpt, c->matchExcerptLen, p.chapter, p.chapterLen,
                p.excerpt, p.excerptLen)) {
    c->matched = true;
  }
  if (c->matchExcerpt && c->matchedAt == 0 && p.excerptLen == c->matchExcerptLen &&
      memcmp(p.excerpt, c->matchExcerpt, static_cast<size_t>(p.excerptLen)) == 0) {
    c->matchedAt = c->count;
  }
  return true;
}

// Rewrites the places file without one word's `skip`-th extra (1-based; 0 = every one), then
// appends `add*` for it when given; `replace*` instead rewrites the skip-th line in place.
struct PlaceEdit {
  const std::string* word;
  int seen;
  int skip;
  const char* replaceChapter;
  int replaceChapterLen;
  const char* addChapter;
  int addChapterLen;
  const char* addExcerpt;
  int addExcerptLen;
  bool add;
};

bool placeEditLine(void* vc, HalFile& out, const char* line, int len) {
  auto* c = static_cast<PlaceEdit*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (placeOf(p, line, *c->word)) {
    c->seen++;
    if (c->skip == 0 || c->seen == c->skip) {
      if (c->replaceChapter) {
        return writePlace(out, *c->word, c->replaceChapter, c->replaceChapterLen, p.excerpt, p.excerptLen);
      }
      return true;  // dropped
    }
  }
  return writeRaw(out, line, len) && writeRaw(out, "\n", 1);
}

bool placeEditTail(void* vc, HalFile& out) {
  auto* c = static_cast<PlaceEdit*>(vc);
  if (!c->add) return true;
  return writePlace(out, *c->word, c->addChapter, c->addChapterLen, c->addExcerpt, c->addExcerptLen);
}

PlaceScan placeScanFor(const std::string& word) {
  PlaceScan scan;
  scan.word = &word;
  scan.count = 0;
  scan.want = 0;
  scan.chapterLen = 0;
  scan.excerptLen = 0;
  scan.matchChapter = nullptr;
  scan.matchChapterLen = 0;
  scan.matchExcerpt = nullptr;
  scan.matchExcerptLen = 0;
  scan.matched = false;
  scan.matchedAt = 0;
  return scan;
}

PlaceEdit placeEditFor(const std::string& word, const int skip) {
  return PlaceEdit{&word, 0, skip, nullptr, 0, nullptr, 0, nullptr, 0, false};
}

}  // namespace

bool FlashcardDeck::replaceCardContext(const std::string& cachePath, const std::string& word, const char* chapter,
                                       const int chapterLen, const char* excerpt, const int excerptLen) {
  // New content: a new version, so the context reaches other devices.
  struct R {
    const std::string* word;
    const char* chapter;
    int chapterLen;
    const char* excerpt;
    int excerptLen;
    uint32_t version;
  } r{&word, chapter, chapterLen, excerpt, excerptLen, nextVersion(cachePath)};
  return rewriteDeck(cachePath, &r, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<R*>(ctx);
    if (!lineWordEquals(line, len, *c->word)) return writeRaw(out, line, len) && out.write("\n", 1) == 1;
    const Parsed p = parseLine(line, len);
    return writeCard(out, line, static_cast<size_t>(p.wordLen), p.sched(), c->chapter, c->chapterLen, c->version,
                     p.count, p.dictHash, c->excerpt, c->excerptLen);
  });
}

void FlashcardDeck::dropPlaces(const std::string& cachePath, const std::string& word) {
  const std::string verPath = placesVerFilePath(cachePath);
  removeWordLine(verPath, verPath + ".tmp", word);
  PlaceScan scan = placeScanFor(word);
  const std::string path = placesFilePath(cachePath);
  if (!forEachLine(path, placeScanLine, &scan) || scan.count == 0) return;
  PlaceEdit edit = placeEditFor(word, 0);
  rewriteFile(path, path + ".tmp", &edit, placeEditLine, nullptr);
}

int FlashcardDeck::placeCount(const std::string& cachePath, const std::string& word) {
  if (word.empty() || cachePath.empty()) return 0;
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return 0;
  PlaceScan scan = placeScanFor(word);
  forEachLine(placesFilePath(cachePath), placeScanLine, &scan);
  return 1 + std::min(scan.count, MAX_PLACES - 1);
}

namespace {
struct PlaceCountCtx {
  const FlashcardDeck::Entry* entries;
  int n;
  uint8_t* places;
};

bool placeCountLine(void* vc, const char* line, const int len) {
  auto* c = static_cast<PlaceCountCtx*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (!p.ok) return true;
  for (int i = 0; i < c->n; i++) {
    if (placeOf(p, line, c->entries[i].word)) {
      if (c->places[i] < FlashcardDeck::MAX_PLACES) c->places[i]++;
      break;
    }
  }
  return true;
}
}  // namespace

void FlashcardDeck::placeCounts(const std::string& cachePath, const Entry* entries, const int n, uint8_t* places) {
  if (!entries || !places || n <= 0) return;
  for (int i = 0; i < n; i++) places[i] = 1;
  if (cachePath.empty()) return;
  PlaceCountCtx c{entries, n, places};
  forEachLine(placesFilePath(cachePath), placeCountLine, &c);
}

bool FlashcardDeck::loadPlace(const std::string& cachePath, const std::string& word, const int index, Entry& out) {
  if (word.empty() || cachePath.empty() || index < 0) return false;
  if (index == 0) {
    CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
    if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return false;
    out.chapter.assign(cc.savedChapter, static_cast<size_t>(cc.savedChapterLen));
    out.excerpt.assign(cc.savedExcerpt, static_cast<size_t>(cc.savedExcerptLen));
    return true;
  }
  PlaceScan scan = placeScanFor(word);
  scan.want = index;
  if (!forEachLine(placesFilePath(cachePath), placeScanLine, &scan) || scan.count < index) return false;
  out.chapter.assign(scan.chapter, static_cast<size_t>(scan.chapterLen));
  out.excerpt.assign(scan.excerpt, static_cast<size_t>(scan.excerptLen));
  return true;
}

bool FlashcardDeck::hasPlace(const std::string& cachePath, const std::string& word, const std::string& excerpt,
                             const std::string& chapter) {
  if (word.empty() || cachePath.empty()) return false;
  char ex[EXCERPT_MAX];
  const int exLen = sanitizeField(excerpt, ex, EXCERPT_MAX, /*stripPipe=*/false);
  char ch[CHAPTER_MAX];
  const int chLen = sanitizeField(chapter, ch, CHAPTER_MAX, /*stripPipe=*/true);
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return false;
  if (samePlace(cc.savedChapter, cc.savedChapterLen, cc.savedExcerpt, cc.savedExcerptLen, ch, chLen, ex, exLen)) {
    return true;
  }
  PlaceScan scan = placeScanFor(word);
  scan.matchChapter = ch;
  scan.matchChapterLen = chLen;
  scan.matchExcerpt = ex;
  scan.matchExcerptLen = exLen;
  forEachLine(placesFilePath(cachePath), placeScanLine, &scan);
  return scan.matched;
}

FlashcardDeck::AddPlaceResult FlashcardDeck::addPlace(const std::string& cachePath, const std::string& word,
                                                      const std::string& excerpt, const std::string& chapter,
                                                      const bool placeWithoutPage) {
  if (word.empty() || cachePath.empty()) return AddPlaceResult::NoCard;
  char ex[EXCERPT_MAX];
  const int exLen = sanitizeField(excerpt, ex, EXCERPT_MAX, /*stripPipe=*/false);
  char ch[CHAPTER_MAX];
  const int chLen = sanitizeField(chapter, ch, CHAPTER_MAX, /*stripPipe=*/true);
  if (exLen == 0 && chLen == 0) return AddPlaceResult::Failed;
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return AddPlaceResult::NoCard;
  // A card with no page yet: this page becomes its own.
  const bool anchored = placeWithoutPage
                            ? cc.savedChapterLen > 0 || cc.savedExcerptLen > 0
                            : parseChapterPage(cc.savedChapter, cc.savedChapterLen, nullptr, nullptr, nullptr);
  if (!anchored) {
    if (!replaceCardContext(cachePath, word, ch, chLen, ex, exLen)) return AddPlaceResult::Failed;
    SdDebugLog::log("FCD", "place: '%s' card anchored chapterBytes=%d", word.c_str(), chLen);
    return AddPlaceResult::Added;
  }
  if (samePlace(cc.savedChapter, cc.savedChapterLen, cc.savedExcerpt, cc.savedExcerptLen, ch, chLen, ex, exLen)) {
    return AddPlaceResult::AlreadySaved;
  }
  const std::string path = placesFilePath(cachePath);
  PlaceScan scan = placeScanFor(word);
  scan.matchChapter = ch;
  scan.matchChapterLen = chLen;
  scan.matchExcerpt = ex;
  scan.matchExcerptLen = exLen;
  forEachLine(path, placeScanLine, &scan);
  if (scan.matched) return AddPlaceResult::AlreadySaved;
  // Full: the oldest extra place goes; the card's own place always stays.
  PlaceEdit edit = placeEditFor(word, scan.count >= MAX_PLACES - 1 ? 1 : -1);
  edit.add = true;
  edit.addChapter = ch;
  edit.addChapterLen = chLen;
  edit.addExcerpt = ex;
  edit.addExcerptLen = exLen;
  if (!rewriteFile(path, path + ".tmp", &edit, placeEditLine, placeEditTail)) return AddPlaceResult::Failed;
  bumpPlacesVer(cachePath, word);
  SdDebugLog::log("FCD", "place: '%s' added places=%d", word.c_str(), 1 + std::min(scan.count + 1, MAX_PLACES - 1));
  return AddPlaceResult::Added;
}

int FlashcardDeck::placeIndexOf(const std::string& cachePath, const std::string& word, const char* excerpt,
                                const int excerptLen) {
  if (word.empty() || cachePath.empty() || !excerpt) return -1;
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return -1;
  if (cc.savedExcerptLen == excerptLen && memcmp(cc.savedExcerpt, excerpt, static_cast<size_t>(excerptLen)) == 0) {
    return 0;
  }
  PlaceScan scan = placeScanFor(word);
  scan.matchExcerpt = excerpt;
  scan.matchExcerptLen = excerptLen;
  forEachLine(placesFilePath(cachePath), placeScanLine, &scan);
  return scan.matchedAt > 0 ? scan.matchedAt : -1;
}

bool FlashcardDeck::removePlace(const std::string& cachePath, const std::string& word, const int index) {
  if (word.empty() || cachePath.empty() || index < 0) return false;
  const std::string path = placesFilePath(cachePath);
  PlaceScan scan = placeScanFor(word);
  scan.want = 1;  // the first extra: what place 0 is replaced by
  if (!forEachLine(path, placeScanLine, &scan) || scan.count == 0 || index > scan.count) return false;
  if (index == 0 &&
      !replaceCardContext(cachePath, word, scan.chapter, scan.chapterLen, scan.excerpt, scan.excerptLen)) {
    return false;
  }
  PlaceEdit edit = placeEditFor(word, index == 0 ? 1 : index);
  const bool ok = rewriteFile(path, path + ".tmp", &edit, placeEditLine, nullptr);
  if (ok) bumpPlacesVer(cachePath, word);
  SdDebugLog::log("FCD", "place: '%s' removed #%d of %d ok=%d", word.c_str(), index, scan.count + 1, ok ? 1 : 0);
  return ok;
}

bool FlashcardDeck::setPlacePage(const std::string& cachePath, const std::string& word, const int index, const int page,
                                 const int pageCount) {
  if (index <= 0) return setCardPage(cachePath, word, page, pageCount);
  if (word.empty() || cachePath.empty() || page < 1 || pageCount < page) return false;
  const std::string path = placesFilePath(cachePath);
  PlaceScan scan = placeScanFor(word);
  scan.want = index;
  if (!forEachLine(path, placeScanLine, &scan) || scan.count < index) return false;
  char chapter[CHAPTER_MAX + 1];
  const int chapterLen = retokenChapter(scan.chapter, scan.chapterLen, page, pageCount, chapter);
  if (chapterLen < 0) return false;
  PlaceEdit edit = placeEditFor(word, index);
  edit.replaceChapter = chapter;
  edit.replaceChapterLen = chapterLen;
  return rewriteFile(path, path + ".tmp", &edit, placeEditLine, nullptr);
}

// The version is kept, so the correction stays on this device: a peer's page counts its own
// layout, and an incoming update may bring it back until the next jump corrects it again.
bool FlashcardDeck::setCardPage(const std::string& cachePath, const std::string& word, const int page,
                                const int pageCount) {
  if (word.empty() || cachePath.empty() || page < 1 || pageCount < page) return false;
  CountCtx cc{&word, 0, false, {}, 0, {}, 0, 0, 0, {}};
  if (!forEachLine(filePath(cachePath), countLine, &cc) || !cc.dupSeen) return false;
  // A title cut by the chapter cap fills the field, so the token does not fit and the card is left
  // as it is: appending to a cut title would leave a title the chapter hash no longer matches.
  char chapter[CHAPTER_MAX + 1];
  const int chapterLen = retokenChapter(cc.savedChapter, cc.savedChapterLen, page, pageCount, chapter);
  if (chapterLen < 0) return false;

  struct P {
    const std::string* word;
    const char* chapter;
    int chapterLen;
  } pc{&word, chapter, chapterLen};
  return rewriteDeck(cachePath, &pc, [](void* ctx, HalFile& out, const char* line, int len) {
    auto* c = static_cast<P*>(ctx);
    const Parsed p = parseLine(line, len);
    if (static_cast<size_t>(p.wordLen) != c->word->size() || memcmp(line, c->word->c_str(), p.wordLen) != 0)
      return writeRaw(out, line, len) && out.write("\n", 1) == 1;  // copy verbatim
    return writeCard(out, line, static_cast<size_t>(p.wordLen), p.sched(), c->chapter, c->chapterLen, p.version,
                     p.count, p.dictHash, p.excerpt, p.excerptLen);
  });
}

// --- Watermark (dictionary_flashcards.sync) --------------------------------

FlashcardDeck::SyncWatermark FlashcardDeck::loadWatermark(const std::string& cachePath) {
  SyncWatermark wm;
  HalFile f;
  if (!Storage.openFileForRead("FCD", syncFilePath(cachePath), f)) return wm;  // unset -> {0,0,0,0}
  // 4th field (tombCursorIndex) is optional: legacy 3-field files leave it 0.
  uint32_t* field[4] = {&wm.lastVer, &wm.cursorIndex, &wm.lastDeviceCount, &wm.tombCursorIndex};
  int fi = 0;
  char buf[16];
  int n = 0;
  bool inNum = false;
  while (f.available() && fi < 4) {
    const int b = f.read();
    if (b >= '0' && b <= '9') {
      if (n < 15) buf[n++] = static_cast<char>(b);
      inNum = true;
    } else if (inNum) {
      *field[fi++] = parseU32(buf, n);
      n = 0;
      inNum = false;
    }
  }
  if (inNum && fi < 4) *field[fi] = parseU32(buf, n);
  return wm;
}

void FlashcardDeck::storeWatermark(const std::string& cachePath, const SyncWatermark& wm) {
  HalFile f;
  if (!Storage.openFileForWrite("FCD", syncFilePath(cachePath), f)) {
    LOG_ERR("FCD", "Failed to write sync watermark: %s", syncFilePath(cachePath).c_str());
    // Serial is unreachable on a USB-locked X3; mirror to SD so a stuck watermark
    // (which keeps re-uploading the same "new:+N" cards) is diagnosable from the card.
    SdDebugLog::log("FCD", "WATERMARK write FAILED: %s", syncFilePath(cachePath).c_str());
    return;
  }
  char buf[56];
  const int n = snprintf(buf, sizeof(buf), "%lu %lu %lu %lu", static_cast<unsigned long>(wm.lastVer),
                         static_cast<unsigned long>(wm.cursorIndex), static_cast<unsigned long>(wm.lastDeviceCount),
                         static_cast<unsigned long>(wm.tombCursorIndex));
  f.write(buf, static_cast<size_t>(n));
  f.close();
}

// --- Adaptive slice cap ----------------------------------------------------

size_t FlashcardDeck::adaptiveSliceCap(uint32_t freeHeap, uint32_t deviceCount) {
  // Grow toward the ceiling only when heap is comfortable. Thresholds are
  // heuristic; the clamp below is the actual safety guarantee.
  size_t cap = FC_SLICE_FLOOR;
  if (freeHeap >= 72 * 1024)
    cap = FC_SLICE_CEIL;
  else if (freeHeap >= 56 * 1024)
    cap = (FC_SLICE_FLOOR + FC_SLICE_CEIL) / 2;

  // Clamp so deviceCount * (per-device reserve + cap) stays under half the 64 KB
  // GET response cap -- the aggregate every peer double-buffers. Reserve covers a
  // maxed "dh" blob (4 KB) plus counters that may ride the same GET.
  constexpr size_t kGetHalfCap = 32 * 1024;
  constexpr size_t kPerDeviceReserve = 4 * 1024 + 256;
  const uint32_t devs = deviceCount > 0 ? deviceCount : 1;
  const size_t budget = kGetHalfCap / devs;
  const size_t maxCap = budget > kPerDeviceReserve ? budget - kPerDeviceReserve : 0;
  if (cap > maxCap) cap = maxCap;
  // The floor is always safe (8 * (2048 + 4352) = 51200 < 64 KB), so never go
  // below it even if the half-cap clamp would -- a sub-floor blob stalls backfill.
  if (cap < FC_SLICE_FLOOR) cap = FC_SLICE_FLOOR;
  return cap;
}

// --- Serialize (tombstones + delta cards + rolling slice) ------------------

namespace {
// Streams one word's place group into the upload buffer: pass 1 counts the lines and bytes,
// pass 2 writes "P<word>|<ver>.<tag>|<i>|<n>|<chapter>|<excerpt>" straight into the buffer.
struct GroupCtx {
  const std::string* word;
  FcUploadCtx* up;
  char head[32];  // "|<ver>.<tag>|"
  int headLen;
  int n;
  int i;
  size_t bytes;
  bool ok;
};

size_t placeLineBytes(const GroupCtx* g, const int wordLen, const int chapterLen, const int excerptLen, int i, int n) {
  char nums[24];
  const int numLen = snprintf(nums, sizeof(nums), "%d|%d|", i, n);
  return 1 + static_cast<size_t>(wordLen) + static_cast<size_t>(g->headLen) + static_cast<size_t>(numLen) +
         static_cast<size_t>(chapterLen) + 1 + static_cast<size_t>(excerptLen) + 1;
}

void putBytes(FcUploadCtx* c, const char* p, const int n) {
  if (n > 0) memcpy(c->out + c->used, p, static_cast<size_t>(n));
  c->used += static_cast<size_t>(n);
}

// Writes one P line; the caller has checked it fits.
void putPlaceLine(GroupCtx* g, const char* chapter, const int chapterLen, const char* excerpt, const int excerptLen,
                  const int i, const int n) {
  FcUploadCtx* c = g->up;
  char nums[24];
  const int numLen = snprintf(nums, sizeof(nums), "%d|%d|", i, n);
  c->out[c->used++] = 'P';
  putBytes(c, g->word->data(), static_cast<int>(g->word->size()));
  putBytes(c, g->head, g->headLen);
  putBytes(c, nums, numLen);
  putBytes(c, chapter, chapterLen);
  c->out[c->used++] = '|';
  putBytes(c, excerpt, excerptLen);
  c->out[c->used++] = '\n';
}

bool groupCountLine(void* vc, const char* line, int len) {
  auto* g = static_cast<GroupCtx*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (!placeOf(p, line, *g->word) || g->n >= FlashcardDeck::MAX_PLACES - 1) return true;
  g->n++;
  g->bytes += placeLineBytes(g, static_cast<int>(g->word->size()), p.chapterLen, p.excerptLen, 9, 9);
  return true;
}

bool groupEmitLine(void* vc, const char* line, int len) {
  auto* g = static_cast<GroupCtx*>(vc);
  const PlaceLine p = parsePlace(line, len);
  if (!placeOf(p, line, *g->word) || g->i >= g->n) return true;
  g->i++;
  putPlaceLine(g, p.chapter, p.chapterLen, p.excerpt, p.excerptLen, g->i, g->n);
  return true;
}

bool isDefaultSched(const Parsed& p) { return p.box == FlashcardDeck::INBOX_BOX && p.misses == 0; }
}  // namespace

bool FlashcardDeck::emitPlaceGroup(const std::string& cachePath, void* uploadCtx, const char* word, const int wordLen,
                                   const uint32_t ver, const uint16_t tag) {
  auto* c = static_cast<FcUploadCtx*>(uploadCtx);
  const std::string w{word, static_cast<size_t>(wordLen)};
  GroupCtx g{&w, c, {}, 0, 0, 0, 0, true};
  g.headLen = snprintf(g.head, sizeof(g.head), "|%lu.%u|", static_cast<unsigned long>(ver), static_cast<unsigned>(tag));
  const std::string path = placesFilePath(cachePath);
  forEachLine(path, groupCountLine, &g);
  // Bytes counted with one-digit indices: exact, as n <= MAX_PLACES - 1.
  const size_t need = g.n == 0 ? placeLineBytes(&g, wordLen, 0, 0, 0, 0) : g.bytes;
  if (need > c->cap) {
    // Larger than a whole slice: it can only travel on the full-deck channel.
    SdDebugLog::log("FCD", "place group '%.*s' skipped bytes=%u cap=%u", wordLen, word, static_cast<unsigned>(need),
                    static_cast<unsigned>(c->cap));
    return true;
  }
  if (c->used + need > c->cap) {
    c->truncated = true;
    return false;
  }
  if (g.n == 0) {
    putPlaceLine(&g, "", 0, "", 0, 0, 0);
  } else {
    forEachLine(path, groupEmitLine, &g);
  }
  c->placeGroupCount++;
  return true;
}

void FlashcardDeck::stampLegacy(const std::string& cachePath) {
  // Schedules written before they were synced: one shared stamp, based on nothing.
  int unstamped = 0;
  forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        const Parsed p = parseLine(line, len);
        if (p.schedVer == 0 && !isDefaultSched(p)) ++*static_cast<int*>(ctx);
        return true;
      },
      &unstamped);
  if (unstamped > 0) {
    struct L {
      uint32_t v;
    } l{nextVersion(cachePath)};
    rewriteDeck(cachePath, &l, [](void* ctx, HalFile& out, const char* line, int len) {
      const Parsed p = parseLine(line, len);
      if (p.schedVer != 0 || isDefaultSched(p)) return writeRaw(out, line, len) && out.write("\n", 1) == 1;
      Sched sc = p.sched();
      sc.schedVer = static_cast<L*>(ctx)->v;
      sc.schedTag = deviceTag();
      return writeCard(out, line, static_cast<size_t>(p.wordLen), sc, p.chapter, p.chapterLen, p.version, p.count,
                       p.dictHash, p.excerpt, p.excerptLen);
    });
    SdDebugLog::log("FCD", "stamped %d legacy schedules", unstamped);
  }

  // Place lists saved before they were synced: no stamps file yet.
  const std::string verPath = placesVerFilePath(cachePath);
  {
    HalFile probe;
    if (Storage.openFileForRead("FCD", verPath, probe)) return;
  }
  struct W {
    const std::string* placesPath;
    HalFile* out;
    char tail[24];
    int tailLen;
    int idx;
    int words;
  };
  HalFile out;
  const std::string placesPath = placesFilePath(cachePath);
  {
    HalFile probe;
    if (!Storage.openFileForRead("FCD", placesPath, probe)) return;
  }
  if (!Storage.openFileForWrite("FCD", verPath, out)) return;
  W w{&placesPath, &out, {}, 0, 0, 0};
  w.tailLen = snprintf(w.tail, sizeof(w.tail), "|%lu.%u\n", static_cast<unsigned long>(nextVersion(cachePath)),
                       static_cast<unsigned>(deviceTag()));
  forEachLine(
      placesPath,
      [](void* ctx, const char* line, int len) {
        auto* w = static_cast<W*>(ctx);
        const int idx = w->idx++;
        const PlaceLine p = parsePlace(line, len);
        if (!p.ok) return true;
        // First line of this word only.
        struct Seen {
          const char* word;
          int wordLen;
          int stop;
          int at;
          bool seen;
        } seen{line, p.wordLen, idx, 0, false};
        forEachLine(
            *w->placesPath,
            [](void* sc, const char* l2, int n2) {
              auto* s = static_cast<Seen*>(sc);
              if (s->at++ >= s->stop) return false;
              const PlaceLine q = parsePlace(l2, n2);
              if (q.ok && q.wordLen == s->wordLen && memcmp(l2, s->word, static_cast<size_t>(q.wordLen)) == 0) {
                s->seen = true;
                return false;
              }
              return true;
            },
            &seen);
        if (seen.seen) return true;
        w->words++;
        return writeRaw(*w->out, line, p.wordLen) && writeRaw(*w->out, w->tail, w->tailLen);
      },
      &w);
  out.close();
  if (w.words > 0) SdDebugLog::log("FCD", "stamped %d legacy place lists", w.words);
}

size_t FlashcardDeck::serializeForUpload(const std::string& cachePath, uint8_t* out, size_t cap, BlobStats* outStats) {
  if (outStats) *outStats = BlobStats{};
  if (!out || cap == 0) return 0;
  stampLegacy(cachePath);

  const SyncWatermark wm = loadWatermark(cachePath);
  const std::string deckPath = filePath(cachePath);
  // SD-only (USB-locked X3): logs what the watermark READ BACK at the start of this
  // sync. Compare against the previous sync's "commitUpload: lastVer ...->B": if this
  // read shows a lastVer LOWER than the last committed B, the watermark write isn't
  // persisting (the cards keep looking "new" -> perpetual "new:+N").
  SdDebugLog::log("FCD", "serializeForUpload: read lastVer=%lu cursor=%lu tombCursor=%lu",
                  static_cast<unsigned long>(wm.lastVer), static_cast<unsigned long>(wm.cursorIndex),
                  static_cast<unsigned long>(wm.tombCursorIndex));

  FcUploadCtx c;
  c.out = out;
  c.cap = cap;
  c.lastVer = wm.lastVer;
  c.cursorStart = wm.cursorIndex;
  c.nextCursor = static_cast<int>(wm.cursorIndex);
  c.tombCursorStart = wm.tombCursorIndex;
  c.nextTombCursor = static_cast<int>(wm.tombCursorIndex);
  c.cachePath = &cachePath;
  c.pverPath = placesVerFilePath(cachePath);

  const std::string tombPath = tombFilePath(cachePath);

  // 1) NEW tombstones (version > watermark) -- low-latency delete push, mirroring the
  //    delta-card pass. Older tombs are NOT re-sent here (they would re-broadcast the
  //    entire pile every sync); they heal via the rolling pass below. Emitted first so
  //    a delete still beats a concurrent re-add on the receiver (mergeBlob's T-before-H).
  forEachLine(
      tombPath,
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<FcUploadCtx*>(ctx);
        int wl = 0;
        const uint32_t v = parseTomb(line, len, &wl);
        if (v <= c->lastVer) return true;              // old delete -> handled by the rolling pass
        if (!fcEmit(c, 'T', line, len)) return false;  // budget full -> stop
        c->tombCount++;
        if (v > c->maxVer) c->maxVer = v;
        return true;
      },
      &c);

  // 2) Changed cards (version > watermark) -- low-latency new-enrollment push, with their
  //    dictionary and schedule lines. A record cut by the budget heals through the rolling pass.
  forEachLine(
      deckPath,
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<FcUploadCtx*>(ctx);
        const Parsed p = parseLine(line, len);
        if (p.version <= c->lastVer) return true;  // not new since last upload
        if (!emitCardRecord(c, line, p)) return false;
        c->histCount++;
        if (p.version > c->maxVer) c->maxVer = p.version;
        if (p.schedVer > c->maxVer) c->maxVer = p.schedVer;
        return true;
      },
      &c);

  // 3) Changed schedules of cards whose content was not sent above.
  if (!c.truncated) {
    forEachLine(
        deckPath,
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          const Parsed p = parseLine(line, len);
          if (p.schedVer <= c->lastVer || p.version > c->lastVer) return true;
          char buf[160];
          const int n = buildSchedPayload(buf, sizeof(buf), line, p);
          if (n < 0) return true;
          if (!fcEmit(c, 'S', buf, n)) return false;
          c->schedCount++;
          if (p.schedVer > c->maxVer) c->maxVer = p.schedVer;
          return true;
        },
        &c);
  }

  // 4) Changed place lists.
  if (!c.truncated) {
    forEachLine(
        c.pverPath,
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          int wl = 0;
          uint16_t tag = 0;
          const uint32_t v = parseWordStamp(line, len, &wl, &tag);
          if (v <= c->lastVer || wl <= 0) return true;
          if (!emitPlaceGroup(*c->cachePath, c, line, wl, v, tag)) return false;
          if (v > c->maxVer) c->maxVer = v;
          return true;
        },
        &c);
  }

  // 5) Rolling tomb slice: older tombstones (version <= watermark) from the tomb cursor,
  //    wrapping, to heal a fresh device's delete set over successive syncs. Bounds the
  //    per-sync tomb cost to the budget instead of re-sending all tombs every time.
  //    Runs BEFORE the card heal so a large deck can't starve delete propagation (the
  //    tomb set is small, so it completes a full pass quickly). Two sub-passes over the
  //    tomb file: [tombCursorStart, M) then [0, tombCursorStart).
  for (int phase = 1; phase <= 2 && !c.truncated; phase++) {
    c.tombFileIdx = 0;
    c.phase = phase;
    forEachLine(
        tombPath,
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          const int idx = c->tombFileIdx++;
          if (c->phase == 1 && idx < static_cast<int>(c->tombCursorStart)) return true;    // before the window
          if (c->phase == 2 && idx >= static_cast<int>(c->tombCursorStart)) return false;  // past the wrap region
          int wl = 0;
          const uint32_t v = parseTomb(line, len, &wl);
          if (v > c->lastVer) return true;               // a new tomb already covered it (phase 1)
          if (!fcEmit(c, 'T', line, len)) return false;  // budget full -> stop rolling
          c->tombRollCount++;                            // re-broadcast heal, not a new delete
          c->nextTombCursor = idx + 1;                   // resume after this tomb next sync
          return true;
        },
        &c);
  }

  // 6) Rolling card slice: older cards (version <= watermark) from the card cursor, wrapping,
  //    each with its dictionary, schedule and place lines, to heal a fresh device over
  //    successive syncs. Two sub-passes over the deck file: [cursorStart, N) then [0, cursorStart).
  for (int phase = 1; phase <= 2 && !c.truncated; phase++) {
    c.fileIdx = 0;
    c.phase = phase;
    forEachLine(
        deckPath,
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          const int idx = c->fileIdx++;
          if (c->phase == 1 && idx < static_cast<int>(c->cursorStart)) return true;    // before the window
          if (c->phase == 2 && idx >= static_cast<int>(c->cursorStart)) return false;  // past the wrap region
          const Parsed p = parseLine(line, len);
          if (p.version > c->lastVer) return true;  // a delta card already covered it
          const size_t start = c->used;
          if (!emitCardRecord(c, line, p)) return false;  // budget full -> stop rolling
          const std::string w{line, static_cast<size_t>(p.wordLen)};
          uint32_t pv = 0;
          uint16_t pt = 0;
          if (wordLineStamp(c->pverPath, w, &pv, &pt) && !emitPlaceGroup(*c->cachePath, c, line, p.wordLen, pv, pt)) {
            c->used = start;  // the card and its places travel together
            return false;
          }
          c->rollCount++;           // re-broadcast heal, not a new delta
          c->nextCursor = idx + 1;  // resume after this card next sync
          return true;
        },
        &c);
  }

  if (outStats) {
    outStats->histCount = c.histCount;
    outStats->rollCount = c.rollCount;
    outStats->tombCount = c.tombCount;
    outStats->tombRollCount = c.tombRollCount;
    outStats->schedCount = c.schedCount;
    outStats->placeGroupCount = c.placeGroupCount;
    outStats->maxVer = c.maxVer;
    outStats->nextCursor = static_cast<uint32_t>(c.nextCursor);
    outStats->nextTombCursor = static_cast<uint32_t>(c.nextTombCursor);
    outStats->truncated = c.truncated;
  }
  return c.used;
}

size_t FlashcardDeck::serializeFull(const std::string& cachePath, uint8_t* out, const size_t cap, bool* outOverflow) {
  if (outOverflow) *outOverflow = false;
  if (!out || cap == 0) return 0;
  stampLegacy(cachePath);
  FcUploadCtx c;
  c.out = out;
  c.cap = cap;
  c.cachePath = &cachePath;
  c.pverPath = placesVerFilePath(cachePath);
  forEachLine(
      tombFilePath(cachePath),
      [](void* ctx, const char* line, int len) { return fcEmit(static_cast<FcUploadCtx*>(ctx), 'T', line, len); }, &c);
  if (!c.truncated) {
    forEachLine(
        filePath(cachePath),
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          return emitCardRecord(c, line, parseLine(line, len)) || (c->truncated = true, false);
        },
        &c);
  }
  if (!c.truncated) {
    forEachLine(
        c.pverPath,
        [](void* ctx, const char* line, int len) {
          auto* c = static_cast<FcUploadCtx*>(ctx);
          int wl = 0;
          uint16_t tag = 0;
          const uint32_t v = parseWordStamp(line, len, &wl, &tag);
          return wl <= 0 || emitPlaceGroup(*c->cachePath, c, line, wl, v, tag);
        },
        &c);
  }
  if (c.truncated) {
    if (outOverflow) *outOverflow = true;
    return 0;
  }
  return c.used;
}

uint32_t FlashcardDeck::lastFullHash(const std::string& cachePath) {
  return readCounterFile(cachePath + "/dictionary_flashcards.full");
}

void FlashcardDeck::storeFullHash(const std::string& cachePath, const uint32_t hash) {
  writeCounterFile(cachePath + "/dictionary_flashcards.full", hash);
}

void FlashcardDeck::commitUpload(const std::string& cachePath, const BlobStats& uploaded, uint32_t deviceCount) {
  SyncWatermark wm = loadWatermark(cachePath);
  const uint32_t prevVer = wm.lastVer;
  if (uploaded.maxVer > wm.lastVer) wm.lastVer = uploaded.maxVer;  // never regress
  wm.cursorIndex = uploaded.nextCursor;
  wm.tombCursorIndex = uploaded.nextTombCursor;
  wm.lastDeviceCount = deviceCount;
  storeWatermark(cachePath, wm);
  // SD-only (USB-locked X3 has no serial): records that the upload watermark moved.
  // If "new:+N" persists across syncs while lastVer stops advancing here, the cards
  // keep re-uploading because this commit was skipped (failed PUT) or didn't progress.
  SdDebugLog::log("FCD",
                  "commitUpload: lastVer %lu->%lu cursor->%lu tombCursor->%lu hist=%d tomb=%d roll=%d tombRoll=%d "
                  "sched=%d places=%d",
                  static_cast<unsigned long>(prevVer), static_cast<unsigned long>(wm.lastVer),
                  static_cast<unsigned long>(wm.cursorIndex), static_cast<unsigned long>(wm.tombCursorIndex),
                  uploaded.histCount, uploaded.tombCount, uploaded.rollCount, uploaded.tombRollCount,
                  uploaded.schedCount, uploaded.placeGroupCount);
}

// --- Merge -----------------------------------------------------------------

namespace {
// Liveness pump — see FlashcardDeck::setMergeProgressHook.
void (*s_mergePumpFn)(void* ctx, size_t done, size_t total) = nullptr;
void* s_mergePumpCtx = nullptr;

void mergePump(const size_t done, const size_t total) {
  if (s_mergePumpFn) s_mergePumpFn(s_mergePumpCtx, done, total);
}

size_t lineLenAt(const uint8_t* blob, const size_t len, const size_t i) {
  const void* nl = memchr(blob + i, '\n', len - i);
  return nl ? static_cast<size_t>(static_cast<const uint8_t*>(nl) - (blob + i)) : len - i;
}

// Pipe positions in [p, p + n): up to `want`, the rest -1. Returns how many were found.
int findPipes(const char* p, const int n, int* pos, const int want) {
  int found = 0;
  for (int k = 0; k < n && found < want; k++)
    if (p[k] == '|') pos[found++] = k;
  for (int k = found; k < want; k++) pos[k] = -1;
  return found;
}

// "word|chapter|version|excerpt"
struct HLine {
  bool ok;
  const char* word;
  int wordLen;
  const char* chapter;
  int chapterLen;
  uint32_t ver;
  const char* excerpt;
  int excerptLen;
};

HLine parseH(const char* p, const int n) {
  HLine h{};
  int pos[3];
  if (findPipes(p, n, pos, 3) < 3 || pos[0] == 0) return h;
  h.ok = true;
  h.word = p;
  h.wordLen = pos[0];
  h.chapter = p + pos[0] + 1;
  h.chapterLen = pos[1] - pos[0] - 1;
  h.ver = parseU32(p + pos[1] + 1, pos[2] - pos[1] - 1);
  h.excerpt = p + pos[2] + 1;
  h.excerptLen = n - (pos[2] + 1);
  return h;
}

// "word|ver.tag|i|n|chapter|excerpt"
struct PLine {
  bool ok;
  const char* word;
  int wordLen;
  uint32_t ver;
  uint16_t tag;
  int i;
  int n;
  const char* chapter;
  int chapterLen;
  const char* excerpt;
  int excerptLen;
};

PLine parseP(const char* p, const int n) {
  PLine r{};
  int pos[5];
  if (findPipes(p, n, pos, 5) < 5 || pos[0] == 0) return r;
  r.word = p;
  r.wordLen = pos[0];
  parseStampAt(p, n, pos[0] + 1, r.ver, r.tag);
  r.i = static_cast<int>(parseU32(p + pos[1] + 1, pos[2] - pos[1] - 1));
  r.n = static_cast<int>(parseU32(p + pos[2] + 1, pos[3] - pos[2] - 1));
  r.chapter = p + pos[3] + 1;
  r.chapterLen = pos[4] - pos[3] - 1;
  r.excerpt = p + pos[4] + 1;
  r.excerptLen = n - (pos[4] + 1);
  r.ok = r.ver > 0 && r.n >= 0 && r.n <= FlashcardDeck::MAX_PLACES - 1 && r.i <= r.n;
  return r;
}

// "word|ver.tag|base.btag|box|sched|count" -> the schedule and count.
bool parseS(const char* p, const int n, FlashcardDeck::Sched& out, uint32_t& count) {
  int pos[5];
  if (findPipes(p, n, pos, 5) < 5) return false;
  Parsed t = parseLine("", 0);
  t.box = static_cast<uint8_t>(parseU32(p + pos[2] + 1, pos[3] - pos[2] - 1));
  parseSched(t, p + pos[3] + 1, pos[4] - pos[3] - 1);
  out = t.sched();
  parseStampAt(p, n, pos[0] + 1, out.schedVer, out.schedTag);
  parseStampAt(p, n, pos[1] + 1, out.baseVer, out.baseTag);
  count = parseU32(p + pos[4] + 1, n - (pos[4] + 1));
  return true;
}

constexpr uint8_t kFlagHMatched = 1;     // H: the word has a deck line
constexpr uint8_t kFlagTRejected = 2;    // T: the local card is newer
constexpr uint8_t kFlagTDropped = 4;     // T: removed the local card
constexpr uint8_t kFlagCardPresent = 8;  // P: the word has a card after the deck pass
constexpr uint8_t kFlagTombSeen = 16;    // T: matched a local tombstone line

constexpr int kChangedDict = 1;
constexpr int kChangedSched = 2;
constexpr int kChangedCount = 4;

uint32_t wordKey(const char type, const char* word, const int wordLen) {
  uint32_t h = 2166136261u;
  h = (h ^ static_cast<uint8_t>(type)) * 16777619u;
  for (int i = 0; i < wordLen; i++) h = (h ^ static_cast<uint8_t>(word[i])) * 16777619u;
  return h;
}

// Every T, H, D, S line and each P group's first line, sorted by (type, word) hash. 9 bytes a
// line: a few hundred bytes for a slice; for a full deck, PSRAM where the board has it.
struct MergeIndex {
  struct E {
    uint32_t key;
    uint32_t off;
  };
  const uint8_t* blob = nullptr;
  size_t len = 0;
  E* e = nullptr;
  uint8_t* flags = nullptr;
  int n = 0;
  std::unique_ptr<uint8_t[]> heap;
#ifdef BOARD_HAS_PSRAM
  HalMemory::PsramBuffer psram;
#endif

  char typeAt(const int k) const { return static_cast<char>(blob[e[k].off]); }
  const char* payloadAt(const int k, int* plen) const {
    *plen = static_cast<int>(lineLenAt(blob, len, e[k].off)) - 1;
    return reinterpret_cast<const char*>(blob + e[k].off + 1);
  }
  const char* wordAt(const int k, int* wl) const {
    int plen = 0;
    const char* p = payloadAt(k, &plen);
    const void* bar = memchr(p, '|', static_cast<size_t>(plen));
    *wl = bar ? static_cast<int>(static_cast<const char*>(bar) - p) : plen;
    return p;
  }

  // Whether the line at `off` is indexed; its word and highest version.
  static bool entryOf(const char* line, const int lineLen, int* wordLen, uint32_t* ver) {
    if (lineLen < 2) return false;
    const char type = line[0];
    const char* p = line + 1;
    const int plen = lineLen - 1;
    int pos[3];
    const int pipes = findPipes(p, plen, pos, 3);
    if (pipes < 1 || pos[0] == 0) return false;
    *wordLen = pos[0];
    *ver = 0;
    uint16_t tag = 0;
    switch (type) {
      case 'T':
        *ver = parseU32(p + pos[0] + 1, plen - (pos[0] + 1));
        return true;
      case 'H':
        if (pipes < 3) return false;
        *ver = parseU32(p + pos[1] + 1, pos[2] - pos[1] - 1);
        return true;
      case 'D':
        if (pipes < 2) return false;
        *ver = parseU32(p + pos[1] + 1, plen - (pos[1] + 1));
        return true;
      case 'S':
        parseStampAt(p, plen, pos[0] + 1, *ver, tag);
        return true;
      case 'P': {
        const PLine q = parseP(p, plen);
        if (!q.ok) return false;
        *ver = q.ver;
        return q.i <= 1;
      }
      default:
        return false;
    }
  }

  bool build(const uint8_t* b, const size_t l, uint32_t* maxVer) {
    blob = b;
    len = l;
    int count = 0;
    for (size_t i = 0; i < len;) {
      const size_t ll = lineLenAt(blob, len, i);
      int wl = 0;
      uint32_t v = 0;
      if (entryOf(reinterpret_cast<const char*>(blob + i), static_cast<int>(ll), &wl, &v)) {
        count++;
        if (v > *maxVer) *maxVer = v;
      } else if (ll >= 2 && blob[i] == 'P') {
        const PLine q = parseP(reinterpret_cast<const char*>(blob + i + 1), static_cast<int>(ll) - 1);
        if (q.ok && q.ver > *maxVer) *maxVer = q.ver;  // later lines of a group
      }
      i += ll + 1;
    }
    if (count == 0) return true;
    const size_t bytes = static_cast<size_t>(count) * (sizeof(E) + 1);
    uint8_t* mem = nullptr;
#ifdef BOARD_HAS_PSRAM
    if (bytes > 16 * 1024) {
      psram = HalMemory::allocatePsram(bytes);
      mem = psram.get();
    }
#endif
    if (!mem) {
      heap = makeUniqueNoThrow<uint8_t[]>(bytes);
      mem = heap.get();
    }
    if (!mem) {
      LOG_ERR("FCD", "OOM: merge index %u bytes", static_cast<unsigned>(bytes));
      SdDebugLog::log("FCD", "merge index OOM bytes=%u lines=%d", static_cast<unsigned>(bytes), count);
      return false;
    }
    e = reinterpret_cast<E*>(mem);
    flags = mem + static_cast<size_t>(count) * sizeof(E);
    for (size_t i = 0; i < len;) {
      const size_t ll = lineLenAt(blob, len, i);
      const char* line = reinterpret_cast<const char*>(blob + i);
      int wl = 0;
      uint32_t v = 0;
      if (entryOf(line, static_cast<int>(ll), &wl, &v)) {
        e[n++] = E{wordKey(line[0], line + 1, wl), static_cast<uint32_t>(i)};
      }
      i += ll + 1;
    }
    std::sort(e, e + n, [](const E& a, const E& b) { return a.key < b.key || (a.key == b.key && a.off < b.off); });
    memset(flags, 0, static_cast<size_t>(n));
    return true;
  }

  int find(const char type, const char* word, const int wordLen) const {
    if (n == 0) return -1;
    const uint32_t key = wordKey(type, word, wordLen);
    const E* it = std::lower_bound(e, e + n, key, [](const E& a, const uint32_t k) { return a.key < k; });
    for (; it != e + n && it->key == key; ++it) {
      const int k = static_cast<int>(it - e);
      if (typeAt(k) != type) continue;
      int wl = 0;
      const char* w = wordAt(k, &wl);
      if (wl == wordLen && memcmp(w, word, static_cast<size_t>(wl)) == 0) return k;
    }
    return -1;
  }

  // The incoming dictionary (for content at `cardVer`), schedule and count for `word`.
  int applyIncoming(const char* word, const int wordLen, const uint32_t cardVer, FlashcardDeck::Sched& sc,
                    uint32_t& count, uint32_t& dict) const {
    int changed = 0;
    int plen = 0;
    const int dk = find('D', word, wordLen);
    if (dk >= 0) {
      const char* p = payloadAt(dk, &plen);
      int pos[2];
      if (findPipes(p, plen, pos, 2) == 2) {
        const uint32_t dh = parseU32(p + pos[0] + 1, pos[1] - pos[0] - 1);
        const uint32_t dv = parseU32(p + pos[1] + 1, plen - (pos[1] + 1));
        // >= not >: the 'D' carries its card's own version, equal once the content is taken.
        if (dh != 0 && dv >= cardVer && dh != dict) {
          dict = dh;
          changed |= kChangedDict;
        }
      }
    }
    const int sk = find('S', word, wordLen);
    if (sk >= 0) {
      const char* p = payloadAt(sk, &plen);
      FlashcardDeck::Sched in;
      uint32_t inCount = 0;
      if (parseS(p, plen, in, inCount)) {
        if (inCount > count) {
          count = inCount;
          changed |= kChangedCount;
        }
        if (FlashcardDeck::takeIncomingSched(sc, in)) {
          sc = in;
          changed |= kChangedSched;
        }
      }
    }
    return changed;
  }
};

struct DeckMerge {
  MergeIndex* ix;
  bool dry;
  int changed;
  int updated;
  int scheds;
  int dicts;
  int dropped;
};

bool deckMergeProcess(DeckMerge* m, HalFile* out, const char* line, const int len) {
  MergeIndex& ix = *m->ix;
  mergePump(ix.len / 8, ix.len);
  const Parsed p = parseLine(line, len);
  int plen = 0;
  const int tk = ix.find('T', line, p.wordLen);
  if (tk >= 0) {
    int wl = 0;
    const char* tp = ix.payloadAt(tk, &plen);
    const uint32_t tv = parseTomb(tp, plen, &wl);
    if (tv > p.version) {
      ix.flags[tk] |= kFlagTDropped;
      m->changed++;
      m->dropped++;
      return true;  // the row is dropped
    }
    ix.flags[tk] |= kFlagTRejected;
  }
  bool changed = false;
  const char* chapter = p.chapter;
  int chapterLen = p.chapterLen;
  const char* excerpt = p.excerpt;
  int excerptLen = p.excerptLen;
  uint32_t version = p.version;
  const int hk = ix.find('H', line, p.wordLen);
  if (hk >= 0) {
    ix.flags[hk] |= kFlagHMatched;
    const char* hp = ix.payloadAt(hk, &plen);
    const HLine h = parseH(hp, plen);
    if (h.ok && h.ver > version) {
      // Content only: schedule, count and dictionary are settled below.
      chapter = h.chapter;
      chapterLen = h.chapterLen;
      excerpt = h.excerpt;
      excerptLen = h.excerptLen;
      version = h.ver;
      changed = true;
      m->updated++;
    }
  }
  FlashcardDeck::Sched sc = p.sched();
  uint32_t count = p.count;
  uint32_t dict = p.dictHash;
  const int what = ix.applyIncoming(line, p.wordLen, version, sc, count, dict);
  if (what) changed = true;
  if (what & kChangedSched) m->scheds++;
  if (what & kChangedDict) m->dicts++;
  const int pk = ix.find('P', line, p.wordLen);
  if (pk >= 0) ix.flags[pk] |= kFlagCardPresent;
  if (changed) m->changed++;
  if (!out) return true;
  if (!changed) return writeRaw(*out, line, len) && out->write("\n", 1) == 1;
  return writeCard(*out, line, static_cast<size_t>(p.wordLen), sc, chapter, chapterLen, version, count, dict, excerpt,
                   excerptLen);
}

bool deckMergeScan(void* ctx, const char* line, int len) {
  return deckMergeProcess(static_cast<DeckMerge*>(ctx), nullptr, line, len);
}

bool deckMergeLine(void* ctx, HalFile& out, const char* line, int len) {
  return deckMergeProcess(static_cast<DeckMerge*>(ctx), &out, line, len);
}

struct TombMerge {
  MergeIndex* ix;
  int changed;
};

// The incoming tombstone for this tomb line's word, when it applies; -1 otherwise.
int tombIncoming(TombMerge* t, const char* line, const int len, uint32_t* inVer, uint32_t* localVer) {
  int wl = 0;
  *localVer = parseTomb(line, len, &wl);
  const int k = t->ix->find('T', line, wl);
  if (k < 0 || (t->ix->flags[k] & kFlagTRejected)) return -1;
  t->ix->flags[k] |= kFlagTombSeen;
  int plen = 0;
  int wl2 = 0;
  const char* tp = t->ix->payloadAt(k, &plen);
  *inVer = parseTomb(tp, plen, &wl2);
  return k;
}

bool tombMergeScan(void* ctx, const char* line, int len) {
  auto* t = static_cast<TombMerge*>(ctx);
  uint32_t inVer = 0;
  uint32_t localVer = 0;
  if (tombIncoming(t, line, len, &inVer, &localVer) >= 0 && inVer > localVer) t->changed++;
  return true;
}

bool writeTombLine(HalFile& out, const char* word, const int wordLen, const uint32_t ver) {
  char tail[16];
  const int n = snprintf(tail, sizeof(tail), "|%lu\n", static_cast<unsigned long>(ver));
  return writeRaw(out, word, wordLen) && writeRaw(out, tail, n);
}

bool tombMergeLine(void* ctx, HalFile& out, const char* line, int len) {
  auto* t = static_cast<TombMerge*>(ctx);
  uint32_t inVer = 0;
  uint32_t localVer = 0;
  if (tombIncoming(t, line, len, &inVer, &localVer) >= 0 && inVer > localVer) {
    int wl = 0;
    parseTomb(line, len, &wl);
    t->changed++;
    return writeTombLine(out, line, wl, inVer);
  }
  return writeRaw(out, line, len) && out.write("\n", 1) == 1;
}

bool tombMergeTail(void* ctx, HalFile& out) {
  auto* t = static_cast<TombMerge*>(ctx);
  MergeIndex& ix = *t->ix;
  for (int k = 0; k < ix.n; k++) {
    if (ix.typeAt(k) != 'T' || (ix.flags[k] & (kFlagTRejected | kFlagTombSeen))) continue;
    int plen = 0;
    int wl = 0;
    const char* tp = ix.payloadAt(k, &plen);
    const uint32_t v = parseTomb(tp, plen, &wl);
    if (wl <= 0) continue;
    if (!writeTombLine(out, tp, wl, v)) return false;
    ix.flags[k] |= kFlagTombSeen;
    t->changed++;
  }
  return true;
}

// Replaces one word's extra places with the group starting at blob offset `start`.
struct GroupApply {
  MergeIndex* ix;
  const uint8_t* blob;
  size_t len;
  size_t start;
  const std::string* word;
  PLine first;
};

bool groupApplyLine(void* ctx, HalFile& out, const char* line, int len) {
  auto* g = static_cast<GroupApply*>(ctx);
  if (placeOf(parsePlace(line, len), line, *g->word)) return true;  // replaced
  return writeRaw(out, line, len) && out.write("\n", 1) == 1;
}

bool groupApplyTail(void* ctx, HalFile& out) {
  auto* g = static_cast<GroupApply*>(ctx);
  size_t i = g->start;
  for (int k = 0; k < g->first.n && i < g->len; k++) {
    const size_t ll = lineLenAt(g->blob, g->len, i);
    const PLine q = parseP(reinterpret_cast<const char*>(g->blob + i + 1), static_cast<int>(ll) - 1);
    if (!writePlace(out, *g->word, q.chapter, q.chapterLen, q.excerpt, q.excerptLen)) return false;
    i += ll + 1;
  }
  return true;
}
}  // namespace

void FlashcardDeck::setMergeProgressHook(void (*fn)(void* ctx, size_t done, size_t total), void* ctx) {
  s_mergePumpFn = fn;
  s_mergePumpCtx = ctx;
}

int FlashcardDeck::mergeBlob(const std::string& cachePath, const uint8_t* blob, size_t len, int* outDeleted) {
  if (outDeleted) *outDeleted = 0;
  if (!blob || len == 0) return 0;
  const uint32_t startMs = diagMs();
  const uint32_t startRewrites = s_rewriteCount;
  SdDebugLog::log("FCD", "merge start blob=%u stackNow=%u stackMin=%u", static_cast<unsigned>(len), diagStackNow(),
                  diagStackMin());

  // One index over the blob, so each deck line finds its incoming lines without rescanning.
  MergeIndex ix;
  uint32_t maxVer = 0;
  if (!ix.build(blob, len, &maxVer)) return 0;
  // Raise the Lamport clock once, past every version the blob carries, before any edit lands.
  observeVersion(cachePath, maxVer);
  if (ix.n == 0) return 0;

  // 1) Deck: drops (T), content (H), dictionary (D), schedule and count (S), in one rewrite.
  DeckMerge dm{&ix, true, 0, 0, 0, 0, 0};
  const std::string deckPath = filePath(cachePath);
  forEachLine(deckPath, deckMergeScan, &dm);
  if (dm.changed > 0) {
    dm = DeckMerge{&ix, false, 0, 0, 0, 0, 0};
    rewriteDeck(cachePath, &dm, deckMergeLine);
  }
  mergePump(len / 4, len);

  // 2) Tombstones: raise known ones, record new ones.
  TombMerge tm{&ix, 0};
  const std::string tombPath = tombFilePath(cachePath);
  forEachLine(tombPath, tombMergeScan, &tm);
  for (int k = 0; k < ix.n; k++)
    if (ix.typeAt(k) == 'T' && !(ix.flags[k] & (kFlagTRejected | kFlagTombSeen))) tm.changed++;
  if (tm.changed > 0) {
    for (int k = 0; k < ix.n; k++) ix.flags[k] &= static_cast<uint8_t>(~kFlagTombSeen);
    tm.changed = 0;
    rewriteFile(tombPath, cachePath + "/dictionary_flashcards.tomb.tmp", &tm, tombMergeLine, tombMergeTail);
  }
  const int deleted = tm.changed;
  mergePump(len / 2, len);

  // 3) Cards new to this device, in blob order, with their dictionary and schedule.
  int added = 0;
  {
    HalFile out;
    bool open = false;
    for (size_t i = 0; i < len;) {
      const char* line = reinterpret_cast<const char*>(blob + i);
      const size_t lineLen = lineLenAt(blob, len, i);
      i += lineLen + 1;
      if (lineLen < 2 || line[0] != 'H') continue;
      const HLine h = parseH(line + 1, static_cast<int>(lineLen) - 1);
      if (!h.ok) continue;
      const int k = ix.find('H', h.word, h.wordLen);
      if (k < 0 || (ix.flags[k] & kFlagHMatched)) continue;
      ix.flags[k] |= kFlagHMatched;  // a repeated line for the word adds nothing
      const std::string w{h.word, static_cast<size_t>(h.wordLen)};
      const uint32_t tombVer = tombstoneVersionOf(cachePath, w);
      if (tombVer > 0 && h.ver <= tombVer) continue;  // a newer/equal delete still wins
      if (tombVer > 0) clearTombstone(cachePath, w);
      Sched sc{};
      uint32_t count = 1;
      uint32_t dict = 0;
      ix.applyIncoming(h.word, h.wordLen, h.ver, sc, count, dict);
      if (!open && !Storage.openFileForAppend("FCD", deckPath.c_str(), out)) {
        LOG_ERR("FCD", "Failed to append remote cards: %s", deckPath.c_str());
        break;
      }
      open = true;
      if (!writeCard(out, h.word, static_cast<size_t>(h.wordLen), sc, h.chapter, h.chapterLen, h.ver, count, dict,
                     h.excerpt, h.excerptLen)) {
        break;
      }
      const int pk = ix.find('P', h.word, h.wordLen);
      if (pk >= 0) ix.flags[pk] |= kFlagCardPresent;
      added++;
      mergePump(len / 2 + i / 4, len);
    }
    if (open) out.close();
  }

  // 4) Cards a delete removed: their places and same-day check go too.
  for (int k = 0; k < ix.n; k++) {
    if (ix.typeAt(k) != 'T' || !(ix.flags[k] & kFlagTDropped)) continue;
    int wl = 0;
    const char* word = ix.wordAt(k, &wl);
    const std::string w{word, static_cast<size_t>(wl)};
    dropPlaces(cachePath, w);
    forgetSameDayLookup(cachePath, w);
  }

  // 5) Place lists: a complete group with a higher stamp replaces the word's extra places.
  int placeGroups = 0;
  const std::string placesPath = placesFilePath(cachePath);
  const std::string pverPath = placesVerFilePath(cachePath);
  for (size_t i = 0; i < len;) {
    const char* line = reinterpret_cast<const char*>(blob + i);
    const size_t lineLen = lineLenAt(blob, len, i);
    const size_t groupStart = i;
    i += lineLen + 1;
    if (lineLen < 2 || line[0] != 'P') continue;
    const PLine first = parseP(line + 1, static_cast<int>(lineLen) - 1);
    if (!first.ok || first.i > 1 || (first.n > 0 && first.i != 1)) continue;  // not a group start
    // Count the group's lines: i = 1..n in order, same word and stamp (n = 0: the line alone).
    GroupApply ga{&ix, blob, len, groupStart, nullptr, first};
    size_t j = i;
    int got = first.n == 0 ? 0 : 1;
    while (first.n > 0 && got < first.n && j < len) {
      const char* l2 = reinterpret_cast<const char*>(blob + j);
      const size_t n2 = lineLenAt(blob, len, j);
      if (n2 < 2 || l2[0] != 'P') break;
      const PLine q = parseP(l2 + 1, static_cast<int>(n2) - 1);
      if (!q.ok || q.i != got + 1 || q.n != first.n || q.ver != first.ver || q.tag != first.tag ||
          q.wordLen != first.wordLen || memcmp(q.word, first.word, static_cast<size_t>(q.wordLen)) != 0) {
        break;
      }
      got++;
      j += n2 + 1;
    }
    if (got != first.n) continue;  // cut short: ignored
    i = first.n == 0 ? i : j;
    const int pk = ix.find('P', first.word, first.wordLen);
    if (pk < 0 || !(ix.flags[pk] & kFlagCardPresent)) continue;
    const std::string w{first.word, static_cast<size_t>(first.wordLen)};
    uint32_t lv = 0;
    uint16_t lt = 0;
    if (wordLineStamp(pverPath, w, &lv, &lt) && !(first.ver > lv || (first.ver == lv && first.tag > lt))) continue;
    ga.word = &w;
    if (!rewriteFile(placesPath, placesPath + ".tmp", &ga, groupApplyLine, groupApplyTail)) continue;
    char tail[24];
    const int tn = snprintf(tail, sizeof(tail), "|%lu.%u", static_cast<unsigned long>(first.ver),
                            static_cast<unsigned>(first.tag));
    upsertWordLine(pverPath, pverPath + ".tmp", w, tail, tn);
    placeGroups++;
  }
  mergePump(len, len);

  SdDebugLog::log("FCD",
                  "merge done blob=%u lines=%d added=%d updated=%d sched=%d dict=%d deleted=%d places=%d "
                  "rewrites=%lu ms=%lu free=%u largest=%u stackMin=%u",
                  static_cast<unsigned>(len), ix.n, added, dm.updated, dm.scheds, dm.dicts, deleted, placeGroups,
                  static_cast<unsigned long>(s_rewriteCount - startRewrites),
                  static_cast<unsigned long>(diagMs() - startMs), diagFree(), diagLargest(), diagStackMin());
  if (outDeleted) *outDeleted = deleted;
  return added;
}

// ---------------------------------------------------------------------------
// Same-day check
// ---------------------------------------------------------------------------

namespace {
// enrollKey of the looked-up word (per book) and when; 0 key = empty slot. 8 x 12 B of DRAM.
struct SameDaySlot {
  uint32_t key;
  uint32_t ms;
  bool checked;
};
SameDaySlot sameDayRing[8] = {};
static_assert(sizeof(sameDayRing) / sizeof(sameDayRing[0]) == 8, "CheckCtx tables are sized to the ring");
int sameDayNext = 0;

bool sameDayDue(const SameDaySlot& s, const uint32_t nowMs) {
  return s.key != 0 && !s.checked && nowMs - s.ms >= FlashcardDeck::SAME_DAY_CHECK_MS;
}
}  // namespace

void FlashcardDeck::noteSameDayLookup(const std::string& cachePath, const std::string& word, const uint32_t nowMs) {
  const uint32_t key = enrollKey(cachePath, word);
  for (auto& s : sameDayRing) {
    if (s.key == key) {
      s.ms = nowMs;  // a fresh lookup restarts the wait
      return;
    }
  }
  sameDayRing[sameDayNext] = {key, nowMs, false};
  sameDayNext = (sameDayNext + 1) % static_cast<int>(sizeof(sameDayRing) / sizeof(sameDayRing[0]));
}

bool FlashcardDeck::hasDueSameDayCheck(const uint32_t nowMs) {
  for (const auto& s : sameDayRing)
    if (sameDayDue(s, nowMs)) return true;
  return false;
}

int FlashcardDeck::dueSameDayChecks(const std::string& cachePath, const uint32_t nowMs, uint16_t* out, const int cap) {
  if (!out || cap <= 0 || !hasDueSameDayCheck(nowMs)) return 0;
  const int total = count(cachePath);
  if (total == 0) return 0;
  struct CheckCtx {
    const std::string* cachePath;
    uint32_t nowMs;
    int total;
    int fileIdx;
    uint16_t idx[8];
    uint32_t ms[8];
    int n;
  } cc{&cachePath, nowMs, total, 0, {}, {}, 0};
  forEachLine(
      filePath(cachePath),
      [](void* ctx, const char* line, int len) {
        auto* c = static_cast<CheckCtx*>(ctx);
        const int fileIdx = c->fileIdx++;
        const Parsed p = parseLine(line, len);
        const uint32_t key = enrollKeyRaw(*c->cachePath, line, static_cast<size_t>(p.wordLen));
        for (auto& s : sameDayRing) {
          if (s.key != key || !sameDayDue(s, c->nowMs)) continue;
          if (p.box != INBOX_BOX) {
            s.checked = true;  // already reviewed for real: nothing left to check
          } else if (c->n < 8) {
            c->idx[c->n] = static_cast<uint16_t>(c->total - 1 - fileIdx);
            c->ms[c->n++] = s.ms;
          }
          break;
        }
        return true;
      },
      &cc);
  // Oldest lookup first.
  for (int i = 1; i < cc.n; i++)
    for (int j = i; j > 0 && cc.ms[j] < cc.ms[j - 1]; j--) {
      std::swap(cc.ms[j], cc.ms[j - 1]);
      std::swap(cc.idx[j], cc.idx[j - 1]);
    }
  const int n = std::min(cc.n, cap);
  for (int i = 0; i < n; i++) out[i] = cc.idx[i];
  return n;
}

void FlashcardDeck::markSameDayChecked(const std::string& cachePath, const std::string& word) {
  const uint32_t key = enrollKey(cachePath, word);
  for (auto& s : sameDayRing)
    if (s.key == key) s.checked = true;
}

void FlashcardDeck::forgetSameDayLookup(const std::string& cachePath, const std::string& word) {
  const uint32_t key = enrollKey(cachePath, word);
  for (auto& s : sameDayRing)
    if (s.key == key) s = SameDaySlot{};
}

void FlashcardDeck::clearSameDayChecks() {
  for (auto& s : sameDayRing) s = SameDaySlot{};
  sameDayNext = 0;
}

// ---------------------------------------------------------------------------
// Retention
// ---------------------------------------------------------------------------

namespace {
// RETENTION_DAYS slots indexed by day % RETENTION_DAYS; a slot whose day differs is stale.
struct RetentionDay {
  uint32_t day;
  uint16_t right;
  uint16_t total;
};
std::string retentionPath(const std::string& cachePath) { return cachePath + "/flashcard_retention.bin"; }

bool loadRetention(const std::string& cachePath, RetentionDay* days) {
  memset(days, 0, sizeof(RetentionDay) * FlashcardDeck::RETENTION_DAYS);
  const std::string path = retentionPath(cachePath);
  HalFile in;
  if (!Storage.openFileForRead("FCD", path, in)) return false;
  const size_t want = sizeof(RetentionDay) * FlashcardDeck::RETENTION_DAYS;
  return in.read(reinterpret_cast<uint8_t*>(days), want) == static_cast<int>(want);
}
}  // namespace

void FlashcardDeck::recordRetention(const std::string& cachePath, const uint32_t today, const bool right) {
  if (today == 0) return;
  RetentionDay days[RETENTION_DAYS];  // 240 B
  loadRetention(cachePath, days);
  RetentionDay& d = days[today % RETENTION_DAYS];
  if (d.day != today) d = RetentionDay{today, 0, 0};
  if (d.total < UINT16_MAX) {
    d.total++;
    if (right) d.right++;
  }
  HalFile out;
  if (!Storage.openFileForWrite("FCD", retentionPath(cachePath), out)) {
    LOG_ERR("FCD", "retention write failed");
    return;
  }
  out.write(reinterpret_cast<const uint8_t*>(days), sizeof(days));
}

bool FlashcardDeck::retention(const std::string& cachePath, const uint32_t today, const int days, int& right,
                              int& total) {
  right = total = 0;
  if (today == 0) return false;
  RetentionDay all[RETENTION_DAYS];
  if (!loadRetention(cachePath, all)) return false;
  const uint32_t span = static_cast<uint32_t>(std::clamp(days, 1, RETENTION_DAYS));
  for (const auto& d : all) {
    if (d.day == 0 || d.day > today || today - d.day >= span) continue;
    right += d.right;
    total += d.total;
  }
  return total > 0;
}
