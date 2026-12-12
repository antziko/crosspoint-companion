#include "LookupMarks.h"

#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

namespace {

// Bytes of the leading UTF-8 codepoint. A malformed leading byte counts as one, which is what
// every other walk in the firmware does with one.
size_t firstCodepointLen(const char* text, size_t len) {
  if (len == 0) return 0;
  const auto b = static_cast<unsigned char>(text[0]);
  if (b < 0x80) return 1;
  if ((b & 0xE0) == 0xC0) return len >= 2 ? 2 : 1;
  if ((b & 0xF0) == 0xE0) return len >= 3 ? 3 : 1;
  if ((b & 0xF8) == 0xF0) return len >= 4 ? 4 : 1;
  return 1;
}

// Codepoint of the multi-byte sequence at text[0..n), n from firstCodepointLen. 0 when n is 1
// (a malformed lead byte), which no punctuation test matches.
uint32_t decodeCodepoint(const char* text, const size_t n) {
  const auto* b = reinterpret_cast<const unsigned char*>(text);
  if (n == 2) return ((b[0] & 0x1Fu) << 6) | (b[1] & 0x3Fu);
  if (n == 3) return ((b[0] & 0x0Fu) << 12) | ((b[1] & 0x3Fu) << 6) | (b[2] & 0x3Fu);
  if (n == 4) return ((b[0] & 0x07u) << 18) | ((b[1] & 0x3Fu) << 12) | ((b[2] & 0x3Fu) << 6) | (b[3] & 0x3Fu);
  return 0;
}

bool isSkippedPunctuation(const uint32_t cp) {
  return utf8IsCjkPunctuation(cp) || (cp >= 0x2010 && cp <= 0x2027) || cp == 0x00B7 || cp == 0x00AD;
}

// Bytes before the first space that has a word on both sides of it, or 0 for a single word.
size_t firstWordLen(const char* text, const size_t len) {
  size_t i = 0;
  while (i < len && text[i] == ' ') i++;
  while (i < len && text[i] != ' ') i++;
  const size_t end = i;
  while (i < len && text[i] == ' ') i++;
  return i < len ? end : 0;
}

}  // namespace

uint32_t LookupMarks::hashAppend(uint32_t h, const char* text, const size_t len, uint16_t* inOutLen) {
  if (!text) return h;
  uint16_t kept = 0;
  for (size_t i = 0; i < len; i++) {
    auto b = static_cast<unsigned char>(text[i]);
    if (b >= 0x80) {
      const size_t n = firstCodepointLen(text + i, len - i);
      if (n > 1 && isSkippedPunctuation(decodeCodepoint(text + i, n))) {
        i += n - 1;
        continue;
      }
    } else {
      if (b >= 'A' && b <= 'Z') {
        b = static_cast<unsigned char>(b + ('a' - 'A'));
      } else if (!((b >= 'a' && b <= 'z') || (b >= '0' && b <= '9'))) {
        continue;  // ASCII punctuation and spaces carry no identity
      }
    }
    h ^= b;
    h *= 16777619u;
    kept++;
  }
  if (inOutLen) *inOutLen = static_cast<uint16_t>(*inOutLen + kept);
  return h;
}

LookupMarks::Step LookupMarks::step(const Mark& m, RunState& r, const bool isCjk, const uint32_t tokenHash,
                                    const uint16_t tokenLen, const char* text, const size_t len, const int16_t rowY) {
  if (!isCjk && !m.multiWord) {
    // One token, one word: the whole identity is here or it is not.
    return (tokenHash == m.wordHash && tokenLen == m.byteLen) ? Step::MatchedToken : Step::None;
  }

  r.wrappedHere = false;
  if (r.open && r.y != rowY) {
    if (r.wrapped) {
      r.open = false;  // a second line break: no mark, no guess
    } else {
      r.wrapped = true;
      r.wrappedHere = true;
      r.y = rowY;
    }
  }

  const bool opening = !r.open;
  if (opening) {
    if (tokenHash != m.headHash) return Step::None;
    r.open = true;
    r.hash = tokenHash;
    r.len = tokenLen;
    r.y = rowY;
    r.wrapped = false;
  } else {
    r.hash = hashAppend(r.hash, text, len, &r.len);
  }

  if (r.len < m.byteLen) return opening ? Step::Opened : Step::Extended;

  // Complete, or overshot the word's length -- either way the run is done.
  const bool matched = r.len == m.byteLen && r.hash == m.wordHash;
  r.open = false;
  if (!matched) return opening ? Step::Opened : Step::Extended;
  // A one-character CJK word opens and completes on the same token, so its span is that token
  // rather than a run the caller has had a chance to seed.
  return opening ? Step::MatchedToken : Step::MatchedRun;
}

void LookupMarks::clear() {
  marks_.reset();
  count_ = 0;
  writeIdx_ = 0;
  hasPreferred_ = false;
}

bool LookupMarks::markFor(const char* word, const int wordLen, Mark& out) {
  if (!word || wordLen <= 0) return false;
  uint16_t byteLen = 0;
  const uint32_t wordHash = hashAppend(FNV_OFFSET, word, static_cast<size_t>(wordLen), &byteLen);
  if (byteLen == 0) return false;
  out = Mark{};
  out.wordHash = wordHash;
  out.byteLen = byteLen;
  const size_t headWord = firstWordLen(word, static_cast<size_t>(wordLen));
  out.multiWord = headWord > 0 ? 1 : 0;
  out.headHash = hashWord(word, headWord > 0 ? headWord : firstCodepointLen(word, static_cast<size_t>(wordLen)));
  return true;
}

bool LookupMarks::add(const char* word, const int wordLen, const char* chapterTitle, const int titleLen, const int page,
                      const int pageCount) {
  // No page anchor, no mark: a legacy card, one synced from a peer, or one whose chapter title
  // was long enough that the " X/Y" token was cut off by the deck's chapter cap.
  if (!word || wordLen <= 0 || page <= 0 || pageCount <= 0) return false;
  if (page > UINT16_MAX || pageCount > UINT16_MAX) return false;

  if (!marks_) {
    marks_ = makeUniqueNoThrow<Mark[]>(MAX_MARKS);
    if (!marks_) {
      LOG_ERR("LMK", "OOM: %d marks", MAX_MARKS);
      return false;
    }
  }

  Mark identity;
  if (!markFor(word, wordLen, identity)) return false;  // nothing but punctuation

  const uint32_t chapterHash = hashChapter(chapterTitle, titleLen > 0 ? static_cast<size_t>(titleLen) : 0);
  if (count_ == MAX_MARKS && hasPreferred_) {
    // Full: the slot to overwrite is the oldest one outside the preferred chapter. With none
    // left, a preferred mark replaces the oldest preferred one and any other mark is dropped.
    int slot = -1;
    for (int k = 0; k < MAX_MARKS && slot < 0; k++) {
      const int i = (writeIdx_ + k) % MAX_MARKS;
      if (marks_[i].chapterHash != preferred_) slot = i;
    }
    if (slot >= 0) {
      writeIdx_ = slot;
    } else if (chapterHash != preferred_) {
      return false;
    }
  }

  Mark& m = marks_[writeIdx_];
  m = identity;
  m.chapterHash = chapterHash;
  m.page = static_cast<uint16_t>(page);
  m.pageCount = static_cast<uint16_t>(pageCount);

  writeIdx_ = (writeIdx_ + 1) % MAX_MARKS;
  if (count_ < MAX_MARKS) count_++;
  return true;
}

const LookupMarks::Mark* LookupMarks::findWord(const uint32_t wordHash) const {
  if (!marks_) return nullptr;
  // Walk back from the newest write so a re-enrolled word reports its latest anchor.
  for (int k = 1; k <= count_; k++) {
    const Mark& m = marks_[(writeIdx_ - k + MAX_MARKS) % MAX_MARKS];
    if (m.wordHash == wordHash) return &m;
  }
  return nullptr;
}

int LookupMarks::collectForPage(const uint32_t chapterHash, const int page, const int pageCount, const Mark** out,
                                const int cap) const {
  if (!marks_ || count_ == 0 || !out || cap <= 0 || page <= 0 || pageCount <= 0) return 0;
  int found = 0;
  for (int i = 0; i < count_ && found < cap; i++) {
    const Mark& m = marks_[i];
    if (m.chapterHash != chapterHash) continue;
    // The same page number, or slices of the chapter that overlap: [(m.page-1)/m.pageCount,
    // m.page/m.pageCount) against the same for this page, cross-multiplied. The first holds
    // whenever the layout is unchanged, even though a total recorded mid-build was an estimate;
    // the second follows the word through a re-layout.
    // After a re-layout the slices only approximate where the text went -- headings, images
    // and paragraph gaps do not scale evenly, and another device's screen paginates another
    // way -- so this page's slice is widened by RELAYOUT_SLACK_PAGES each side.
    const int64_t mp = m.page, mc = m.pageCount, p = page, c = pageCount;
    if (mp != p) {
      const int64_t slack = mc == c ? 0 : RELAYOUT_SLACK_PAGES;
      if (!((mp - 1) * c < (p + slack) * mc && (p - 1 - slack) * mc < mp * c)) continue;
    }
    out[found++] = &m;
  }
  return found;
}
