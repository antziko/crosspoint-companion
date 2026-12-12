#include "WordSelectNavigator.h"

#include <Arduino.h>  // millis(), for the word-step auto-repeat interval
#include <GfxRenderer.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "DictStopwords.h"
#include "MappedInputManager.h"
#include "TextPool.h"

namespace {
// Word-step auto-repeat, horizontal axis only. Scanning a line one press per word is the
// slowest part of picking a word mid-paragraph; row navigation is deliberately excluded
// because it carries a goal column that a fast repeat would smear across rows.
constexpr unsigned long WORD_REPEAT_START_MS = 500;
constexpr unsigned long WORD_REPEAT_INTERVAL_MS = 250;
// Hold time before a direction jumps to the row/page edge (setHoldJumps).
constexpr unsigned long JUMP_HOLD_MS = 500;
}  // namespace

void WordSelectNavigator::load(std::vector<WordInfo> w, std::vector<Row> r, std::string pool,
                               bool consumeInitialConfirm, InitialMarker initialMarker) {
  words = std::move(w);
  rows = std::move(r);
  textPool = std::move(pool);
  // A reload is a fresh screen as far as the repeat is concerned: disarm, so a button still
  // held from whatever opened it cannot start stepping before it has been released once.
  wordRepeatArmed_ = 0;
  lastWordRepeatMs_ = 0;
  const int rowCount = static_cast<int>(rows.size());
  int targetRow;
  switch (initialMarker) {
    case InitialMarker::Top:
      targetRow = rowCount / 4;
      break;
    case InitialMarker::Bottom:
      targetRow = (rowCount * 3) / 4;
      break;
    case InitialMarker::Middle:
    default:
      targetRow = rowCount / 2;
      break;
  }
  currentRow = std::clamp(targetRow, 0, rowCount > 0 ? rowCount - 1 : 0);
  // Quote selection (skipStopwords_ off) keeps the plain index-middle: it has to be able to
  // start on "the" like any other word.
  currentWordInRow = 0;
  if (!rows.empty() && !rowEmpty(currentRow)) {
    const int middleOfRow = rowSize(currentRow) / 2;
    currentWordInRow = skipStopwords_ ? contentWordNear(currentRow, middleOfRow) : middleOfRow;
  }
  confirmReleaseConsumed = consumeInitialConfirm;
  // Seed the aim column from the page's text block, not from the starting row: a row that
  // holds a single short word would otherwise hand the first row move that word's own
  // far-left X, and because both row branches store what they aimed at, every move after it
  // would keep landing at the start of the line.
  rowNavGoalX = textBlockCenterX();
  moveOffSkipped();
}

void WordSelectNavigator::replaceWords(std::vector<WordInfo> w, std::vector<Row> r, std::string pool,
                                       const int cursor) {
  words = std::move(w);
  rows = std::move(r);
  textPool = std::move(pool);
  inMultiSelectMode = false;
  anchorFlatIndex = -1;
  currentRow = 0;
  currentWordInRow = 0;
  if (!selectFlatIndex(cursor)) {
    // Already on row 0, word 0, or out of range: still drop the goal column, as a select would.
    rowNavGoalX = -1;
    pendingSnapIdx = -1;
  }
}

void WordSelectNavigator::organizeIntoRows(std::vector<WordInfo>& words, std::vector<Row>& rows) {
  if (words.empty()) return;
  int16_t currentY = words[0].screenY;
  rows.push_back({currentY, 0, 0});
  for (size_t i = 0; i < words.size(); i++) {
    if (std::abs(words[i].screenY - currentY) > 2) {
      currentY = words[i].screenY;
      rows.push_back({currentY, static_cast<int16_t>(i), 0});
    }
    words[i].row = static_cast<int16_t>(rows.size() - 1);
    rows.back().wordCount++;
  }
}

void WordSelectNavigator::mergeHyphenatedPairs(std::vector<WordInfo>& words, const std::vector<Row>& rows,
                                               std::string& textPool) {
  for (size_t r = 0; r + 1 < rows.size(); r++) {
    if (rows[r].wordCount == 0 || rows[r + 1].wordCount == 0) continue;

    int lastWordIdx = rows[r].firstWord + rows[r].wordCount - 1;
    const char* lastWord = textPool.data() + words[lastWordIdx].textOffset;
    uint16_t lastLen = words[lastWordIdx].textLen;
    if (lastLen == 0) continue;
    if (!utf8EndsWithHyphen(lastWord, lastLen)) continue;
    // A word that also starts with '-' (e.g. -re-) is a standalone affix token,
    // not the first half of a line-break compound.
    if (lastWord[0] == '-') continue;

    int nextWordIdx = rows[r + 1].firstWord;
    words[lastWordIdx].continuationIndex = static_cast<int16_t>(nextWordIdx);
    words[nextWordIdx].continuationOf = static_cast<int16_t>(lastWordIdx);

    // A layout hyphen (soft) joins solid, "egali-" + "tarian"; a written one stays, "second-" +
    // "generation".
    std::string firstPart(lastWord, lastLen);
    if (utf8EndsWithSoftHyphen(lastWord, lastLen)) utf8RemoveTrailingHyphen(firstPart);
    const char* nextWord = textPool.data() + words[nextWordIdx].textOffset;
    const char* strippedNext = (nextWord[0] == '-') ? nextWord + 1 : nextWord;
    std::string merged = firstPart + strippedNext;
    uint16_t mergedOff = poolAppend(textPool, merged.c_str(), merged.size());
    words[lastWordIdx].lookupOffset = mergedOff;
    words[lastWordIdx].lookupLen = static_cast<uint16_t>(merged.size());
    words[nextWordIdx].lookupOffset = mergedOff;
    words[nextWordIdx].lookupLen = static_cast<uint16_t>(merged.size());
  }
}

uint16_t WordSelectNavigator::poolAppend(std::string& pool, const char* s, size_t len) {
  return TextPool::append(pool, s, len);
}

void WordSelectNavigator::reset() {
  words.clear();
  rows.clear();
  textPool.clear();
  currentRow = 0;
  currentWordInRow = 0;
  inMultiSelectMode = false;
  confirmReleaseConsumed = false;
  anchorFlatIndex = -1;
  pendingSnapIdx = -1;
  rowNavGoalX = -1;
  wordRepeatArmed_ = 0;
  lastWordRepeatMs_ = 0;
  skipRangeCount_ = 0;
  orderCount_ = 0;
  setInvertBand(-1, 0, 0);
}

void WordSelectNavigator::setReadingOrder(const Range* ranges, const uint8_t count) {
  orderCount_ = count <= kMaxOrderRanges ? count : 0;
  std::copy(ranges, ranges + orderCount_, order_);
}

int WordSelectNavigator::orderRangeOf(const int flatIdx) const {
  for (uint8_t i = 0; i < orderCount_; ++i) {
    if (flatIdx >= order_[i].lo && flatIdx < order_[i].hi) return i;
  }
  return -1;
}

int WordSelectNavigator::readingPos(const int flatIdx) const {
  const int r = orderRangeOf(flatIdx);
  if (r < 0) return flatIdx;
  int pos = 0;
  for (int i = 0; i < r; ++i) pos += order_[i].hi - order_[i].lo;
  return pos + flatIdx - order_[r].lo;
}

int WordSelectNavigator::readingNeighbor(const int flatIdx, const bool forward) const {
  const int n = static_cast<int>(words.size());
  const int r = orderRangeOf(flatIdx);
  if (r < 0) {
    const int next = flatIdx + (forward ? 1 : -1);
    return next >= 0 && next < n ? next : -1;
  }
  if (forward) {
    if (flatIdx + 1 < order_[r].hi) return flatIdx + 1;
    for (int i = r + 1; i < orderCount_; ++i) {
      if (order_[i].hi > order_[i].lo) return order_[i].lo;
    }
    return -1;
  }
  if (flatIdx > order_[r].lo) return flatIdx - 1;
  for (int i = r - 1; i >= 0; --i) {
    if (order_[i].hi > order_[i].lo) return order_[i].hi - 1;
  }
  return -1;
}

int WordSelectNavigator::firstInReadingOrder() const {
  for (uint8_t i = 0; i < orderCount_; ++i) {
    if (order_[i].hi > order_[i].lo) return order_[i].lo;
  }
  return words.empty() ? -1 : 0;
}

int WordSelectNavigator::lastInReadingOrder() const {
  for (int i = orderCount_ - 1; i >= 0; --i) {
    if (order_[i].hi > order_[i].lo) return order_[i].hi - 1;
  }
  return words.empty() ? -1 : static_cast<int>(words.size()) - 1;
}

void WordSelectNavigator::setSkipRanges(const Range* ranges, const uint8_t count) {
  skipRangeCount_ = std::min(count, kMaxSkipRanges);
  std::copy(ranges, ranges + skipRangeCount_, skipRanges_);
  moveOffSkipped();
}

bool WordSelectNavigator::isSkippedAt(const int flatIdx) const {
  for (uint8_t i = 0; i < skipRangeCount_; ++i) {
    if (flatIdx >= skipRanges_[i].lo && flatIdx < skipRanges_[i].hi) return true;
  }
  return skipNumbers_ && isNumberAt(flatIdx);
}

bool WordSelectNavigator::isTapSkippedAt(const int flatIdx) const {
  if (!skipRangesTappable_) return isSkippedAt(flatIdx);
  return skipNumbers_ && isNumberAt(flatIdx);
}

bool WordSelectNavigator::isNumberAt(const int flatIdx) const {
  if (flatIdx < 0 || flatIdx >= static_cast<int>(words.size())) return false;
  const WordInfo& w = words[flatIdx];
  const auto* p = reinterpret_cast<const unsigned char*>(textPool.data() + w.textOffset);
  const auto* end = p + w.textLen;
  bool digit = false;
  while (p < end) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10 && cp <= 0xFF19)) {
      digit = true;
    } else if (!(cp < 0x80 && std::strchr(".,:;-/%+()#~*", static_cast<int>(cp)) != nullptr) &&
               !utf8IsCjkPunctuation(cp) && cp != 0x00B7 && cp != 0x3000) {
      return false;  // a letter, a CJK character, anything a number does not carry
    }
  }
  return digit;
}

bool WordSelectNavigator::rowSkipped(const int row) const {
  if ((skipRangeCount_ == 0 && !skipNumbers_) || rowEmpty(row)) return false;
  for (int i = 0; i < rowSize(row); ++i) {
    if (!isSkippedAt(wordAt(row, i))) return false;
  }
  return true;
}

void WordSelectNavigator::moveOffSkipped() {
  const int idx = getCurrentFlatIndex();
  // A word only a tap reaches (setSkipRangesTappable) was put there on purpose: it stays.
  if (idx < 0 || !isTapSkippedAt(idx)) return;
  const int n = static_cast<int>(words.size());
  for (int d = 1; d < n; ++d) {
    for (const int cand : {idx + d, idx - d}) {
      if (cand < 0 || cand >= n || isSkippedAt(cand)) continue;
      const int row = words[cand].row;
      if (row < 0 || row >= static_cast<int>(rows.size())) continue;
      currentRow = row;
      currentWordInRow = posInRow(row, cand);
      return;
    }
  }
}

int WordSelectNavigator::wordIndexAtPoint(const int x, const int y, const int lineHeight, const int slop) const {
  for (int i = 0; i < static_cast<int>(words.size()); i++) {
    if (isTapSkippedAt(i)) continue;
    const WordInfo& w = words[i];
    if (vertical_) {
      if (x >= w.screenX - slop && x < w.screenX + columnWidthOf(w) + slop && y >= w.screenY &&
          y < w.screenY + w.width) {
        return i;
      }
      continue;
    }
    // drawYFor, not screenY: an IPA run is drawn on a shifted baseline, so its box is
    // where it was painted rather than where the row nominally starts.
    const int top = drawYFor(w);
    const int height = inInvertBand(i) ? bandHeight_ : lineHeightFor(w, lineHeight);
    if (x >= w.screenX - slop && x < w.screenX + w.width + slop && y >= top - slop && y < top + height + slop) {
      return i;
    }
  }
  if (!vertical_) return -1;
  // Between two columns: the nearer column's word at that height, within half a column. A tap
  // there is aimed at a character; past half a column, or beyond a column's end, it is not.
  int best = -1;
  int bestDx = columnWidth_ / 2 + 1;
  for (int i = 0; i < static_cast<int>(words.size()); i++) {
    if (isSkippedAt(i)) continue;
    const WordInfo& w = words[i];
    if (y < w.screenY || y >= w.screenY + w.width) continue;
    const int dx = x < w.screenX ? w.screenX - x : x - (w.screenX + columnWidthOf(w) - 1);
    if (dx > 0 && dx < bestDx) {
      best = i;
      bestDx = dx;
    }
  }
  return best;
}

bool WordSelectNavigator::selectFlatIndex(const int idx, const bool allowSkipped) {
  if (idx < 0 || idx >= static_cast<int>(words.size())) return false;
  if (allowSkipped ? isTapSkippedAt(idx) : isSkippedAt(idx)) return false;
  const int row = words[idx].row;
  if (row < 0 || row >= static_cast<int>(rows.size())) return false;
  const int pos = posInRow(row, idx);
  if (row == currentRow && pos == currentWordInRow) return false;
  currentRow = row;
  currentWordInRow = pos;
  rowNavGoalX = -1;
  pendingSnapIdx = -1;
  return true;
}

const WordSelectNavigator::WordInfo* WordSelectNavigator::getSelected() const {
  if (rows.empty() || currentRow >= static_cast<int>(rows.size())) return nullptr;
  if (rowEmpty(currentRow)) return nullptr;
  return &words[wordAt(currentRow, currentWordInRow)];
}

const WordSelectNavigator::WordInfo* WordSelectNavigator::getPairedHalf() const {
  const WordInfo* sel = getSelected();
  if (!sel) return nullptr;
  const int wordIdx = wordAt(currentRow, currentWordInRow);
  int otherIdx = (sel->continuationOf >= 0) ? sel->continuationOf : -1;
  if (otherIdx < 0 && sel->continuationIndex >= 0 && sel->continuationIndex != wordIdx) {
    otherIdx = sel->continuationIndex;
  }
  if (otherIdx >= 0 && otherIdx < static_cast<int>(words.size())) {
    return &words[otherIdx];
  }
  return nullptr;
}

int WordSelectNavigator::getCurrentFlatIndex() const {
  if (rows.empty() || currentRow >= static_cast<int>(rows.size())) return -1;
  if (rowEmpty(currentRow)) return -1;
  return wordAt(currentRow, currentWordInRow);
}

const WordSelectNavigator::WordInfo* WordSelectNavigator::getWordAt(int idx) const {
  if (idx < 0 || idx >= static_cast<int>(words.size())) return nullptr;
  return &words[idx];
}

std::string WordSelectNavigator::buildPhrase(int fromIdx, int toIdx) const {
  const int lo = std::min(fromIdx, toIdx);
  const int hi = std::max(fromIdx, toIdx);
  std::string phrase;
  // Skip index for a hyphenated pair's second half once its merged lookup text
  // has already been emitted via the first half, so the pair isn't duplicated.
  int skipIdx = -1;
  for (int i = lo; i <= hi; i++) {
    if (i == skipIdx) continue;
    const auto* w = getWordAt(i);
    if (!w) continue;
    // getLookup() returns the merged, hyphen-stripped text for a hyphenated
    // pair (e.g. "externity" for "exter-" + "nity"), matching the single-word
    // lookup path. For ordinary words it equals the display text.
    const char* lookup = getLookup(*w);
    // CJK words are written without spaces, so joining 中 + 国 with one produces "中 国",
    // which matches no headword. utf8NeedsSpaceBetween is the shared rule — Section's
    // page-text flattening reconstructs the same one.
    if (utf8NeedsSpaceBetween(phrase, lookup)) phrase += ' ';
    phrase += lookup;
    if (w->continuationIndex >= 0) skipIdx = static_cast<int>(w->continuationIndex);
  }
  return phrase;
}

std::string WordSelectNavigator::buildDisplayPhrase(int fromIdx, int toIdx) const {
  const int lo = std::min(fromIdx, toIdx);
  const int hi = std::max(fromIdx, toIdx);
  std::string phrase;
  for (int i = lo; i <= hi; i++) {
    const auto* w = getWordAt(i);
    if (!w) continue;
    // Both halves of a hyphenated pair are joined here, unlike buildPhrase, which emits the
    // merged lookup text once: a note is the text on screen, and on screen the pair is two
    // words on two lines.
    const char* display = getDisplay(*w);
    if (utf8NeedsSpaceBetween(phrase, display)) phrase += ' ';
    phrase += display;
  }
  return phrase;
}

// The token closes a sentence: it ends in . ! ? or their CJK forms 。！？ (or …), optionally
// followed by closing quotes/brackets (」』）" ' ’ ”), since a quoted sentence ends inside them.
bool WordSelectNavigator::endsSentence(const char* s) {
  if (!s || !*s) return false;
  const auto* p = reinterpret_cast<const unsigned char*>(s);
  uint32_t c = 0;  // the last codepoint that is not a closer
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&p))) {
    const bool closer = cp == 0x300D || cp == 0x300F || cp == 0xFF09 || cp == ')' || cp == '"' || cp == '\'' ||
                        cp == 0x2019 || cp == 0x201D;
    if (!closer) c = cp;
  }
  return c == '.' || c == '!' || c == '?' || c == 0x3002 || c == 0xFF01 || c == 0xFF1F || c == 0x2026;
}

std::string WordSelectNavigator::buildSentenceExcerpt(const int keepLo, const int keepHi, const int maxBytes,
                                                      const int maxWords) const {
  const int last = static_cast<int>(words.size()) - 1;
  if (last < 0 || keepLo < 0) return "";
  const int kLo = std::clamp(std::min(keepLo, keepHi), 0, last);
  const int kHi = std::clamp(std::max(keepLo, keepHi), kLo, last);
  // Upper bound on a word's share of the join: drawn text plus a separator.
  auto cost = [this](const int idx) {
    const auto* w = getWordAt(idx);
    return w ? static_cast<int>(strlen(getDisplay(*w))) + 1 : 0;
  };
  // A row that ends while the next row's first word would still have fitted was broken by the
  // layout, not by wrapping: a new paragraph, or a definition page's next sense, example or
  // label line. Those carry no full stop, so they bound the excerpt like one.
  int rightEdge = 0, minGap = 0;
  if (!vertical_) {
    for (int i = 0; i <= last; i++) {
      const auto* w = getWordAt(i);
      if (!w) continue;
      rightEdge = std::max(rightEdge, w->screenX + w->width);
      const auto* n = i < last ? getWordAt(i + 1) : nullptr;
      if (n && n->row == w->row) {
        const int gap = n->screenX - (w->screenX + w->width);
        if (gap > 0 && (minGap == 0 || gap < minGap)) minGap = gap;
      }
    }
  }
  auto hardBreakBefore = [&](const int idx) {
    if (vertical_ || idx <= 0 || idx > last) return false;
    const auto* prev = getWordAt(idx - 1);
    const auto* w = getWordAt(idx);
    if (!prev || !w || prev->row == w->row) return false;
    return prev->screenX + prev->width + std::max(minGap, 1) + w->width <= rightEdge;
  };
  int lo = kLo, hi = kHi, used = 0;
  for (int i = lo; i <= hi; i++) used += cost(i);
  // Grow one word at a time, alternating sides, until each side meets a sentence end or the
  // budget; the kept words always stay, so the card can underline them.
  bool leftOpen = true, rightOpen = true;
  while ((leftOpen || rightOpen) && hi - lo + 1 < maxWords) {
    if (leftOpen) {
      const auto* prev = lo > 0 ? getWordAt(lo - 1) : nullptr;
      if (!prev || endsSentence(getDisplay(*prev)) || hardBreakBefore(lo) || used + cost(lo - 1) > maxBytes) {
        leftOpen = false;
      } else {
        used += cost(--lo);
      }
    }
    if (rightOpen && hi - lo + 1 < maxWords) {
      const auto* cur = getWordAt(hi);
      if (hi >= last || !cur || endsSentence(getDisplay(*cur)) || hardBreakBefore(hi + 1) ||
          used + cost(hi + 1) > maxBytes) {
        rightOpen = false;
      } else {
        used += cost(++hi);
      }
    }
  }
  return buildDisplayPhrase(lo, hi);
}

std::string WordSelectNavigator::buildPhraseWindow(int lo, int hi, int keepLo, int keepHi, int maxBytes,
                                                   int maxWords) const {
  const int last = static_cast<int>(words.size()) - 1;
  if (last < 0) return "";
  const int from = std::clamp(std::min(lo, hi), 0, last);
  const int to = std::clamp(std::max(lo, hi), from, last);
  const int keepFrom = std::clamp(std::min(keepLo, keepHi), from, to);
  const int keepTo = std::clamp(std::max(keepLo, keepHi), keepFrom, to);

  // Upper bound on a word's contribution to the join: its text plus the separator that
  // may precede it.
  auto cost = [this](int idx) {
    const auto* w = getWordAt(idx);
    return w ? static_cast<int>(w->lookupLen) + 1 : 0;
  };

  int wLo = keepFrom, wHi = keepTo;
  int used = 0;
  for (int i = wLo; i <= wHi; i++) used += cost(i);
  int taken = wHi - wLo + 1;
  int tookLeft = 0, tookRight = 0;

  // Grow outward, alternating so the kept span stays near the middle. Neither candidate
  // ever gets cheaper, so a side that no longer fits is closed for good -- but only that
  // side; the other may still have room.
  bool leftOpen = true, rightOpen = true;
  while ((leftOpen || rightOpen) && taken < maxWords) {
    const bool canLeft = leftOpen && wLo > from && used + cost(wLo - 1) <= maxBytes;
    const bool canRight = rightOpen && wHi < to && used + cost(wHi + 1) <= maxBytes;
    if (!canLeft) leftOpen = false;
    if (!canRight) rightOpen = false;
    if (!canLeft && !canRight) break;

    if (canLeft && (!canRight || tookLeft <= tookRight)) {
      used += cost(--wLo);
      tookLeft++;
    } else {
      used += cost(++wHi);
      tookRight++;
    }
    taken++;
  }

  return buildPhrase(wLo, wHi);
}

bool WordSelectNavigator::isStopwordAt(int flatIdx) const {
  for (size_t i = 0; i < keptCount_; i++) {
    if (keptWords_[i] == flatIdx) return false;
  }
  const WordInfo& w = words[flatIdx];
  const char* text = textPool.data() + w.lookupOffset;
  if (DictStopwords::isStopword(text, w.lookupLen)) return true;
  // Only once the page is merged into words: before that every character is its own stop, and
  // 了 may be the first half of 了解.
  return hanStopwordsActive_ && DictStopwords::isHanStopword(text, w.lookupLen);
}

int WordSelectNavigator::contentWordNear(int row, int pos) const {
  if (rowEmpty(row)) return 0;
  const int n = rowSize(row);
  pos = std::clamp(pos, 0, n - 1);
  if (!isStopwordAt(wordAt(row, pos))) return pos;
  // Walk outwards by index rather than by pixel: this only ever nudges the cursor off a
  // closed-class word it happened to land on, so the nearest neighbour in either direction
  // is the least surprising place to put it.
  for (int d = 1; d < n; d++) {
    if (pos - d >= 0 && !isStopwordAt(wordAt(row, pos - d))) return pos - d;
    if (pos + d < n && !isStopwordAt(wordAt(row, pos + d))) return pos + d;
  }
  return pos;  // the whole row is closed-class
}

int WordSelectNavigator::textBlockCenterX() const {
  if (words.empty()) return -1;
  int minX = INT_MAX;
  int maxX = INT_MIN;
  for (const auto& w : words) {
    const int start = vertical_ ? w.screenY : w.screenX;  // the axis words run along
    minX = std::min<int>(minX, start);
    maxX = std::max<int>(maxX, start + w.width);
  }
  return (minX + maxX) / 2;
}

int WordSelectNavigator::findClosestWordFromX(int targetRow, int refCenterX, bool preferContentWord) const {
  if (rowEmpty(targetRow)) return 0;
  int bestMatch = 0;
  int bestDist = INT_MAX;
  int bestContent = -1;
  int bestContentDist = INT_MAX;
  for (int i = 0; i < rowSize(targetRow); i++) {
    const int flat = wordAt(targetRow, i);
    if (isSkippedAt(flat)) continue;
    const int dist = std::abs(wordCenterX(flat) - refCenterX);
    if (dist < bestDist) {
      bestDist = dist;
      bestMatch = i;
    }
    if (preferContentWord && dist < bestContentDist && !isStopwordAt(flat)) {
      bestContentDist = dist;
      bestContent = i;
    }
  }
  return bestContent >= 0 ? bestContent : bestMatch;
}

void WordSelectNavigator::advanceHorizontal(const bool forward) {
  const int rowCount = static_cast<int>(rows.size());
  const int prevFlatIdx = getCurrentFlatIndex();

  if (orderCount_ > 0 && prevFlatIdx >= 0) {
    // Reading order, wrapping at its ends; the same hyphenated-pair smoothing as below.
    const auto stepFrom = [this, forward](const int from) {
      const int next = readingNeighbor(from, forward);
      if (next >= 0) return next;
      return forward ? firstInReadingOrder() : lastInReadingOrder();
    };
    int idx = stepFrom(prevFlatIdx);
    if (words[idx].continuationOf >= 0) {
      if (forward) {
        idx = stepFrom(idx);
        if (words[idx].continuationOf >= 0) idx = words[idx].continuationOf;
      } else {
        pendingSnapIdx = idx;
        idx = words[idx].continuationOf;
      }
    }
    if (!forward && words[idx].continuationOf < 0 && words[idx].continuationIndex >= 0 &&
        prevFlatIdx == words[idx].continuationIndex) {
      idx = stepFrom(idx);
    }
    placeAt(idx);
    return;
  }

  if (forward) {
    if (currentWordInRow < rowSize(currentRow) - 1) {
      currentWordInRow++;
    } else if (rowCount > 1) {
      currentRow = (currentRow < rowCount - 1) ? currentRow + 1 : 0;
      currentWordInRow = 0;
    } else {
      currentWordInRow = 0;  // single-row wrap
    }
  } else {
    if (currentWordInRow > 0) {
      currentWordInRow--;
    } else if (rowCount > 1) {
      currentRow = (currentRow > 0) ? currentRow - 1 : rowCount - 1;
      currentWordInRow = rowSize(currentRow) - 1;
    }
  }

  // Hyphenated pair smoothing: the second half should not be a horizontal stop since both
  // halves highlight together. Row navigation is exempt — the user may intend to land on the
  // second half's row — so this lives here rather than in handleNavigation.
  const int idx = getCurrentFlatIndex();
  if (idx >= 0 && words[idx].continuationOf >= 0) {
    if (forward) {
      // Moving forward: skip past the second half to the next word.
      if (currentWordInRow < rowSize(currentRow) - 1) {
        currentWordInRow++;
      } else if (rowCount > 1) {
        currentRow = (currentRow < rowCount - 1) ? currentRow + 1 : 0;
        currentWordInRow = 0;
      } else {
        currentWordInRow = 0;  // single-row wrap
      }
      // If the skip landed on yet another continuation, snap to its first half.
      const int skippedIdx = getCurrentFlatIndex();
      if (skippedIdx >= 0 && words[skippedIdx].continuationOf >= 0) {
        const int firstIdx = words[skippedIdx].continuationOf;
        currentRow = words[firstIdx].row;
        currentWordInRow = posInRow(currentRow, firstIdx);
      }
    } else {
      // Moving backward: snap to the first half.
      // Record the second half's index so subsequent row navigation
      // references its position rather than the first half's.
      pendingSnapIdx = idx;
      const int firstIdx = words[idx].continuationOf;
      currentRow = words[firstIdx].row;
      currentWordInRow = posInRow(currentRow, firstIdx);
    }
  }

  // Symmetric with the forward skip: if we came directly from the second half and wrapped
  // into its first half, skip backward past the first half so the pair is treated as a
  // single navigation unit in both directions.
  if (!forward) {
    const int curIdx = getCurrentFlatIndex();
    if (curIdx >= 0 && words[curIdx].continuationOf < 0 && words[curIdx].continuationIndex >= 0 &&
        prevFlatIdx == words[curIdx].continuationIndex) {
      if (currentWordInRow > 0) {
        currentWordInRow--;
      } else if (rowCount > 1) {
        currentRow = (currentRow > 0) ? currentRow - 1 : rowCount - 1;
        currentWordInRow = rowSize(currentRow) - 1;
      }
    }
  }
}

bool WordSelectNavigator::handleNavigation(const MappedInputManager& input, const GfxRenderer& renderer,
                                           const bool swapAxes, const int wordStep) {
  if (rows.empty()) return false;

  const auto orient = renderer.getOrientation();
  const bool isLandscapeCw = orient == GfxRenderer::Orientation::LandscapeClockwise;
  const bool isLandscapeCcw = orient == GfxRenderer::Orientation::LandscapeCounterClockwise;
  const bool isInverted = orient == GfxRenderer::Orientation::PortraitInverted;
  const bool landscape = isLandscapeCw || isLandscapeCcw;

  // Which physical button drives each direction, carried alongside the edge result so the
  // auto-repeat below can re-read the same button at LEVEL. applySwap is false for the front
  // Left/Right reads because this class does its own mapping.
  struct Bound {
    MappedInputManager::Button button;
    bool applySwap;
  };
  Bound rowPrev, rowNext, wordPrev, wordNext;

  if (isLandscapeCw) {
    rowPrev = {MappedInputManager::Button::Left, false};
    rowNext = {MappedInputManager::Button::Right, false};
    wordPrev = {MappedInputManager::Button::Down, true};
    wordNext = {MappedInputManager::Button::Up, true};
  } else if (landscape) {
    rowPrev = {MappedInputManager::Button::Right, false};
    rowNext = {MappedInputManager::Button::Left, false};
    wordPrev = {MappedInputManager::Button::Up, true};
    wordNext = {MappedInputManager::Button::Down, true};
  } else if (isInverted) {
    rowPrev = {MappedInputManager::Button::Down, true};
    rowNext = {MappedInputManager::Button::Up, true};
    wordPrev = {MappedInputManager::Button::Right, false};
    wordNext = {MappedInputManager::Button::Left, false};
  } else {
    rowPrev = {MappedInputManager::Button::Up, true};
    rowNext = {MappedInputManager::Button::Down, true};
    wordPrev = {MappedInputManager::Button::Left, false};
    wordNext = {MappedInputManager::Button::Right, false};
  }

  // A vertical page reads down each column and its columns right to left. The chain above maps
  // word steps to screen +X/-X and row steps to +Y/-Y, so the column order takes the -X/+X pair
  // and the step down a column the +Y/-Y pair.
  if (vertical_) {
    const Bound plusX = wordNext;
    const Bound minusX = wordPrev;
    wordNext = rowNext;
    wordPrev = rowPrev;
    rowNext = minusX;
    rowPrev = plusX;
  }

  // Trade the axes AFTER the orientation chain has resolved which physical button means
  // which direction, so each pair keeps its own direction sense in all four orientations.
  // Swapping the bindings rather than the results keeps the repeat pointed at whichever
  // button now drives the word axis. A vertical page already has its word steps on the pair
  // swapAxes asks for them on, so there the trade runs the other way round.
  if (swapAxes != vertical_) {
    std::swap(rowPrev, wordPrev);
    std::swap(rowNext, wordNext);
  }

  bool rowPrevPressed = input.wasReleased(rowPrev.button, rowPrev.applySwap);
  bool rowNextPressed = input.wasReleased(rowNext.button, rowNext.applySwap);
  bool wordPrevPressed = input.wasReleased(wordPrev.button, wordPrev.applySwap);
  bool wordNextPressed = input.wasReleased(wordNext.button, wordNext.applySwap);
  if (wordStep > 0) wordNextPressed = true;
  if (wordStep < 0) wordPrevPressed = true;

  // Auto-repeat the word axis while it is held. Navigation here fires on RELEASE, so the
  // repeat is a separate LEVEL read: hold past WORD_REPEAT_START_MS and the cursor keeps
  // stepping every WORD_REPEAT_INTERVAL_MS. The button must be armed first -- see
  // wordRepeatArmed_ for the hold-carried-in case that guards against. getHeldTime() is
  // global rather than per-button, which is precisely why arming is per-button.
  // Hold-to-jump replaces the word-axis repeat. Fired at the threshold, from the held LEVEL; the
  // hold's own release is swallowed.
  int jumpDir = -1;  // 0 rowPrev, 1 rowNext, 2 wordPrev, 3 wordNext
  if (holdJumps_) {
    const Bound bounds[4] = {rowPrev, rowNext, wordPrev, wordNext};
    bool* released[4] = {&rowPrevPressed, &rowNextPressed, &wordPrevPressed, &wordNextPressed};
    for (int d = 0; d < 4; d++) {
      const Bound& bound = bounds[d];
      const auto bit = static_cast<uint16_t>(1u << static_cast<uint8_t>(bound.button));
      const bool pressed = input.isPressed(bound.button, bound.applySwap);
      if ((jumpFired_ & bit) != 0) {
        *released[d] = false;  // the end of a hold that already jumped
        if (!pressed) jumpFired_ &= static_cast<uint16_t>(~bit);
        continue;
      }
      if (!pressed || input.wasPressed(bound.button, bound.applySwap)) jumpArmed_ |= bit;
      if (!pressed) continue;
      if ((jumpArmed_ & bit) == 0 || input.getHeldTime() < JUMP_HOLD_MS) continue;
      jumpFired_ |= bit;
      jumpDir = d;
    }
  }

  const unsigned long nowMs = millis();
  for (const Bound& bound : {wordPrev, wordNext}) {
    if (holdJumps_) break;
    const auto bit = static_cast<uint16_t>(1u << static_cast<uint8_t>(bound.button));
    const bool pressed = input.isPressed(bound.button, bound.applySwap);
    if (!pressed || input.wasPressed(bound.button, bound.applySwap)) wordRepeatArmed_ |= bit;
    if (!pressed) continue;
    if ((wordRepeatArmed_ & bit) == 0) continue;
    if (input.getHeldTime() < WORD_REPEAT_START_MS) continue;
    if (lastWordRepeatMs_ != 0 && nowMs - lastWordRepeatMs_ < WORD_REPEAT_INTERVAL_MS) continue;
    lastWordRepeatMs_ = nowMs;
    if (bound.button == wordPrev.button)
      wordPrevPressed = true;
    else
      wordNextPressed = true;
  }
  // Reset the interval once nothing on the word axis is down, so the next hold waits out
  // WORD_REPEAT_START_MS again instead of repeating from its first frame.
  if (!input.isPressed(wordPrev.button, wordPrev.applySwap) && !input.isPressed(wordNext.button, wordNext.applySwap)) {
    lastWordRepeatMs_ = 0;
  }

  const int rowCount = static_cast<int>(rows.size());
  bool changed = false;

  if (jumpDir >= 0) {
    pendingSnapIdx = -1;
    if (jumpDir <= 1) {
      // First/last row holding a token, nearest the column the cursor is on.
      const int refX = rowNavGoalX >= 0
                           ? rowNavGoalX
                           : (rowEmpty(currentRow) ? 0 : wordCenterX(wordAt(currentRow, currentWordInRow)));
      int target = jumpDir == 0 ? 0 : rowCount - 1;
      const int step = jumpDir == 0 ? 1 : -1;
      while (target >= 0 && target < rowCount && (rowEmpty(target) || rowSkipped(target))) target += step;
      if (target < 0 || target >= rowCount) return false;
      currentWordInRow = findClosestWordFromX(target, refX, false);
      currentRow = target;
      rowNavGoalX = refX;
    } else {
      if (rowEmpty(currentRow)) return false;
      const int step = jumpDir == 2 ? 1 : -1;
      int pos = jumpDir == 2 ? 0 : rowSize(currentRow) - 1;
      while (pos >= 0 && pos < rowSize(currentRow) && isSkippedAt(wordAt(currentRow, pos))) pos += step;
      if (pos < 0 || pos >= rowSize(currentRow)) return false;
      currentWordInRow = pos;
      rowNavGoalX = -1;
    }
    return true;
  }

  // Where the cursor was before this step, to put it back when the step only wrapped.
  const int edgeFromFlat = getCurrentFlatIndex();
  const int edgeFromRow = currentRow;
  const int edgeFromWordInRow = currentWordInRow;
  const int edgeFromSnap = pendingSnapIdx;
  const int edgeFromGoalX = rowNavGoalX;

  // Row navigation aims at a reference column, freshest source first:
  //  - the second half a wordPrev just snapped away from (across rows), so rowPrev/rowNext
  //    feels like it originates from where the user was — this picks the base row too;
  //  - the column carried over from the last left/right step;
  //  - failing both, the cursor's own centre.
  // Any directional input clears the snap.
  const bool hasPendingSnap = pendingSnapIdx >= 0;
  const int rowNavBase = hasPendingSnap ? words[pendingSnapIdx].row : currentRow;
  int rowNavRefX;
  if (hasPendingSnap) {
    rowNavRefX = wordCenterX(pendingSnapIdx);
  } else if (rowNavGoalX >= 0) {
    rowNavRefX = rowNavGoalX;
  } else {
    rowNavRefX = rowEmpty(currentRow) ? 0 : wordCenterX(wordAt(currentRow, currentWordInRow));
  }
  if (rowPrevPressed || rowNextPressed || wordPrevPressed || wordNextPressed) {
    pendingSnapIdx = -1;
  }

  // Both row branches carry the reference column forward rather than the landed word's
  // own X, so passing through a row that holds a single short word leaves it intact.
  if (rowPrevPressed) {
    int targetRow = (rowNavBase > 0) ? rowNavBase - 1 : rowCount - 1;
    for (int guard = rowCount; guard > 1 && rowSkipped(targetRow); guard--) {
      targetRow = targetRow > 0 ? targetRow - 1 : rowCount - 1;
    }
    currentWordInRow = findClosestWordFromX(targetRow, rowNavRefX, skipStopwords_ && !inMultiSelectMode);
    currentRow = targetRow;
    rowNavGoalX = rowNavRefX;
    changed = true;
  }

  if (rowNextPressed) {
    int targetRow = (rowNavBase < rowCount - 1) ? rowNavBase + 1 : 0;
    for (int guard = rowCount; guard > 1 && rowSkipped(targetRow); guard--) {
      targetRow = targetRow < rowCount - 1 ? targetRow + 1 : 0;
    }
    currentWordInRow = findClosestWordFromX(targetRow, rowNavRefX, skipStopwords_ && !inMultiSelectMode);
    currentRow = targetRow;
    rowNavGoalX = rowNavRefX;
    changed = true;
  }

  if (wordPrevPressed) {
    advanceHorizontal(false);
    changed = true;
  }

  if (wordNextPressed) {
    advanceHorizontal(true);
    changed = true;
  }

  // Closed-class words are never what a lookup is after, so a left/right step keeps walking
  // until it reaches a content word. Bounded by the word count, and the landing position is
  // restored when the walk finds nothing else, so a page of nothing but stopwords still moves
  // exactly one stop per press instead of spinning or feeling dead. Multi-select is excluded
  // for the same reason row navigation excludes it: the range is contiguous, and a phrase like
  // "man of the world" has to stay selectable.
  if (skipStopwords_ && !inMultiSelectMode && (wordPrevPressed || wordNextPressed)) {
    const bool forward = wordNextPressed;
    const int landedRow = currentRow;
    const int landedWordInRow = currentWordInRow;
    const int landedSnapIdx = pendingSnapIdx;
    for (int guard = static_cast<int>(words.size()); guard > 0; guard--) {
      const int idx = getCurrentFlatIndex();
      if (idx < 0 || !isStopwordAt(idx)) break;
      advanceHorizontal(forward);
    }
    const int idx = getCurrentFlatIndex();
    if (idx >= 0 && isStopwordAt(idx)) {
      currentRow = landedRow;
      currentWordInRow = landedWordInRow;
      pendingSnapIdx = landedSnapIdx;
    }
  }
  // Skipped words are passed over in every mode; with nothing else left the step is undone.
  if ((skipRangeCount_ > 0 || skipNumbers_) && (wordPrevPressed || wordNextPressed)) {
    const bool forward = wordNextPressed;
    for (int guard = static_cast<int>(words.size()); guard > 0; guard--) {
      const int idx = getCurrentFlatIndex();
      if (idx < 0 || !isSkippedAt(idx)) break;
      advanceHorizontal(forward);
    }
    const int idx = getCurrentFlatIndex();
    if (idx >= 0 && isSkippedAt(idx)) {
      currentRow = edgeFromRow;
      currentWordInRow = edgeFromWordInRow;
      pendingSnapIdx = edgeFromSnap;
      rowNavGoalX = edgeFromGoalX;
      return false;
    }
  }

  const bool rangeEdge = rangeStopsAtPageEnd_ && inMultiSelectMode;
  if (((stopAtPageEdges_ && !inMultiSelectMode) || rangeEdge) && edgeFromFlat >= 0) {
    // A word step compares positions in reading order; a row step moves by geometry, in flat order.
    const bool wordStep = wordPrevPressed || wordNextPressed;
    const int now = wordStep ? readingPos(getCurrentFlatIndex()) : getCurrentFlatIndex();
    const int from = wordStep ? readingPos(edgeFromFlat) : edgeFromFlat;
    const bool forward = rowNextPressed || wordNextPressed;
    const bool backward = rowPrevPressed || wordPrevPressed;
    if ((forward && now <= from) || (!rangeEdge && backward && !forward && now >= from)) {
      currentRow = edgeFromRow;
      currentWordInRow = edgeFromWordInRow;
      pendingSnapIdx = edgeFromSnap;
      rowNavGoalX = edgeFromGoalX;
      pageEdge_ = forward ? 1 : -1;
      return false;
    }
  }

  // A left/right step redefines the column; the next row move re-derives it from wherever
  // the cursor ended up, hyphenated-pair smoothing included.
  if (wordPrevPressed || wordNextPressed) rowNavGoalX = -1;

  return changed;
}

bool WordSelectNavigator::beginMultiSelectAt(const int flatIdx) {
  if (flatIdx < 0 || flatIdx >= static_cast<int>(words.size())) return false;
  selectFlatIndex(flatIdx);
  inMultiSelectMode = true;
  anchorFlatIndex = flatIdx;
  return true;
}

WordSelectNavigator::MultiSelectAction WordSelectNavigator::handleMultiSelectInput(const MappedInputManager& input,
                                                                                   std::string& outPhrase,
                                                                                   unsigned long longPressMs) {
  if (inMultiSelectMode) {
    // Consume the Confirm release that follows the threshold-fire entry into multi-select.
    if (confirmReleaseConsumed) {
      if (input.wasReleased(MappedInputManager::Button::Confirm)) {
        confirmReleaseConsumed = false;
      }
      return MultiSelectAction::None;
    }
    if (input.wasReleased(MappedInputManager::Button::Confirm)) {
      const int cursorIdx = getCurrentFlatIndex();
      outPhrase = buildPhrase(anchorFlatIndex, cursorIdx);
      inMultiSelectMode = false;
      return MultiSelectAction::PhraseReady;
    }
    if (input.wasReleased(MappedInputManager::Button::Back)) {
      inMultiSelectMode = false;
      return MultiSelectAction::ExitedMultiSelect;
    }
    return MultiSelectAction::None;
  }

  // Consume the Confirm press+release that carried over from the long-press that opened word selection.
  // Must block both the held-state check (which would immediately enter multi-select) and
  // the subsequent release event (which would trigger a single-word lookup in the activity).
  if (confirmReleaseConsumed) {
    if (input.wasReleased(MappedInputManager::Button::Confirm)) {
      confirmReleaseConsumed = false;
    }
    return MultiSelectAction::Consumed;
  }

  // Long press Confirm: enter multi-select (fire at threshold, not on release).
  if (input.isPressed(MappedInputManager::Button::Confirm) && input.getHeldTime() >= longPressMs) {
    const int flatIdx = getCurrentFlatIndex();
    if (flatIdx >= 0) {
      inMultiSelectMode = true;
      anchorFlatIndex = flatIdx;
      confirmReleaseConsumed = true;
      return MultiSelectAction::EnteredMultiSelect;
    }
    return MultiSelectAction::Consumed;
  }

  return MultiSelectAction::None;
}

bool WordSelectNavigator::HighlightSnapshot::capture(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                                     const GfxRenderer& renderer) {
  if (w == 0 || h == 0) {
    bytes_ = 0;
    return false;
  }
  // The renderer translates (x, y, w, h) from screen to byte-aligned memory
  // coords and writes that many bytes; it returns 0 on capacity overflow,
  // out-of-bounds, or rejection. We do NOT pre-check capacity here because the
  // aligned-memory size differs from the naive screen-coord size, and only
  // the renderer knows the exact figure.
  if (!buf_) {
    buf_ = makeUniqueNoThrow<uint8_t[]>(MAX_SNAPSHOT_BYTES);
    if (!buf_) {  // OOM: the caller takes its full-repaint fallback
      bytes_ = 0;
      return false;
    }
  }
  const size_t written = renderer.readFramebufferRegion(x, y, w, h, buf_.get(), MAX_SNAPSHOT_BYTES);
  if (written == 0) {
    bytes_ = 0;
    return false;
  }
  x_ = x;
  y_ = y;
  w_ = w;
  h_ = h;
  bytes_ = written;
  return true;
}

void WordSelectNavigator::HighlightSnapshot::restore(GfxRenderer& renderer) const {
  if (bytes_ == 0) return;
  renderer.writeFramebufferRegion(x_, y_, w_, h_, buf_.get());
}

void WordSelectNavigator::renderHighlight(const GfxRenderer& renderer, int lineHeight, const bool hollowAnchor) const {
  if (inMultiSelectMode) {
    const int cursorIdx = getCurrentFlatIndex();
    const int lo = std::min(anchorFlatIndex, cursorIdx);
    const int hi = std::max(anchorFlatIndex, cursorIdx);
    for (int i = lo; i <= hi; i++) {
      if (!hollowAnchor || i != anchorFlatIndex) drawSingleHighlight(renderer, lineHeight, i);
      drawContinuationsIfOutside(renderer, lineHeight, getWordAt(i), lo, hi);
    }
    // Last, so a neighbour band's padding that reached into the anchor's cell is cleared.
    if (hollowAnchor) drawHollowHighlight(renderer, lineHeight, anchorFlatIndex);
  } else {
    const int selIdx = getCurrentFlatIndex();
    if (selIdx < 0) return;
    drawSingleHighlight(renderer, lineHeight, selIdx);
    drawContinuationsIfOutside(renderer, lineHeight, getWordAt(selIdx), selIdx, selIdx);
  }
}

void WordSelectNavigator::drawSingleHighlight(const GfxRenderer& renderer, int lineHeight, int wordIndex) const {
  const auto* w = getWordAt(wordIndex);
  if (!w) return;
  if (vertical_ || inInvertBand(wordIndex)) {
    const Rect band = boundsForWord(wordIndex, lineHeight);
    renderer.invertRect(band.x, band.y, band.width, band.height);
    return;
  }
  // Same rect renderHighlightDifferential snapshots and restores — they must not diverge.
  const Rect band = boundsForWord(wordIndex, lineHeight, &renderer);
  renderer.fillRect(band.x, band.y, band.width, band.height, true);
  renderer.drawText(fontIdFor(*w), w->screenX, drawYFor(*w), getDisplay(*w), false, w->style,
                    BidiUtils::BidiBaseDir::AUTO, tracking_);
}

void WordSelectNavigator::drawHollowHighlight(const GfxRenderer& renderer, int lineHeight, int wordIndex) const {
  const auto* w = getWordAt(wordIndex);
  if (!w) return;
  if (vertical_ || inInvertBand(wordIndex)) {
    // The range skips the anchor's inversion; outline it instead.
    const Rect band = boundsForWord(wordIndex, lineHeight);
    renderer.drawRect(band.x, band.y, band.width, band.height, 2, true);
    return;
  }
  const Rect band = boundsForWord(wordIndex, lineHeight);
  const int x = w->screenX;
  const int width = w->width;
  renderer.fillRect(x, band.y, width, band.height, false);
  renderer.drawText(fontIdFor(*w), w->screenX, drawYFor(*w), getDisplay(*w), true, w->style,
                    BidiUtils::BidiBaseDir::AUTO, tracking_);
  renderer.drawRect(x, band.y, width, band.height, 2, true);
}

void WordSelectNavigator::drawContinuationsIfOutside(const GfxRenderer& renderer, int lineHeight, const WordInfo* w,
                                                     int lo, int hi) const {
  if (!w) return;
  if (w->continuationIndex >= 0 && (w->continuationIndex < lo || w->continuationIndex > hi)) {
    drawSingleHighlight(renderer, lineHeight, w->continuationIndex);
  }
  if (w->continuationOf >= 0 && (w->continuationOf < lo || w->continuationOf > hi)) {
    drawSingleHighlight(renderer, lineHeight, w->continuationOf);
  }
}

void WordSelectNavigator::inkInsets(const GfxRenderer& renderer, const int fontId, const char* text,
                                    const EpdFontFamily::Style style, const int width, int& left, int& right) {
  left = 0;
  right = 0;
  if (!text || !*text || width <= 0) return;
  // The whole word's ink, laid out exactly as drawText places it: per-glyph snapped advances,
  // kerning and ligatures. width comes from the layout measure, which sums an SD font's
  // advances unsnapped and unkerned, so a long word draws several px past it.
  int minX = 0;
  int maxX = 0;
  renderer.getTextInkBounds(fontId, text, &minX, &maxX, style);
  if (maxX <= minX) return;  // no ink, or no metrics: keep the advance box
  const int l = minX;
  const int r = width - maxX;
  // Plausibility only: a bearing is a few px, and the snapping drift is well under a px a glyph.
  constexpr int kLimit = kMaxBandPadX;
  if (l < -kLimit || l > kLimit || r > kLimit || r < -(width / 4 + kLimit)) return;
  left = l;
  right = r;
}

WordSelectNavigator::Rect WordSelectNavigator::boundsForWord(int wordIndex, int lineHeight,
                                                             const GfxRenderer* renderer) const {
  const auto* w = getWordAt(wordIndex);
  if (!w) return Rect{};
  if (vertical_) {
    // Flush along the column: neighbouring boxes must not overlap, or a range's inversions
    // would cancel where they meet. A pixel of slack across it.
    return Rect{static_cast<int>(w->screenX) - 1, static_cast<int>(w->screenY), columnWidthOf(*w) + 2,
                static_cast<int>(w->width)};
  }
  if (inInvertBand(wordIndex)) {
    // Flush side by side for the same reason as a column's cells.
    return Rect{static_cast<int>(w->screenX), static_cast<int>(w->screenY), static_cast<int>(w->width), bandHeight_};
  }
  // An IPA word is drawn ipaDy_ off the line top, so grow the band in that direction by the
  // same amount rather than clipping the glyphs it moved.
  const int dy = w->isIpa ? ipaDy_ : 0;
  const int top = static_cast<int>(w->screenY) - 2 + std::min(dy, 0);
  int inkLeft = 0;
  int inkRight = 0;
  if (renderer && w->inkCentred) {
    inkInsets(*renderer, fontIdFor(*w), getDisplay(*w), w->style, w->width, inkLeft, inkRight);
  }
  const int padX = w->padX;
  return Rect{static_cast<int>(w->screenX) + inkLeft - padX, top,
              static_cast<int>(w->width) - inkLeft - inkRight + 2 * padX,
              lineHeightFor(*w, lineHeight) + 4 + (dy < 0 ? -dy : dy)};
}

WordSelectNavigator::Rect WordSelectNavigator::computeDirtyRect(int prevWordIdx, int currWordIdx, int lineHeight,
                                                                const GfxRenderer* renderer) const {
  Rect curr = boundsForWord(currWordIdx, lineHeight, renderer);
  if (prevWordIdx < 0) return curr;
  Rect prev = boundsForWord(prevWordIdx, lineHeight, renderer);
  if (prev.width == 0 || prev.height == 0) return curr;
  if (curr.width == 0 || curr.height == 0) return prev;
  const int x0 = std::min(prev.x, curr.x);
  const int y0 = std::min(prev.y, curr.y);
  const int x1 = std::max(prev.x + prev.width, curr.x + curr.width);
  const int y1 = std::max(prev.y + prev.height, curr.y + curr.height);
  return Rect{x0, y0, x1 - x0, y1 - y0};
}

std::optional<WordSelectNavigator::Rect> WordSelectNavigator::renderHighlightDifferential(GfxRenderer& renderer,
                                                                                          int lineHeight,
                                                                                          int prevWordIdx,
                                                                                          int currWordIdx) {
  // Fallback paths.
  if (inMultiSelectMode) return std::nullopt;
  const auto* curr = getWordAt(currWordIdx);
  if (!curr) return std::nullopt;
  if (curr->continuationIndex >= 0 || curr->continuationOf >= 0) {
    // Hyphenated wrap — two-word highlight is not yet supported by the
    // single-snapshot fast path. Caller falls back to full repaint.
    return std::nullopt;
  }

  // Step 1: restore pixels under the previous highlight (wipe it).
  // prevWordIdx < 0 is the caller's signal "no previous highlight on screen"
  // (typically because the framebuffer was just redrawn from scratch via the
  // full-repaint path or a sub-activity return). In that case any snapshot we
  // still hold from a prior render cycle is stale relative to the current
  // framebuffer — discard it rather than restoring it on top of fresh pixels.
  if (prevWordIdx >= 0 && snapshot_.valid()) {
    snapshot_.restore(renderer);
  }
  snapshot_.clear();

  // Step 2: snapshot pixels under the new highlight, clamping coordinates so we
  // never pass negative values into the renderer's uint16_t API.
  const Rect newRect = boundsForWord(currWordIdx, lineHeight, &renderer);
  const uint16_t snapX = static_cast<uint16_t>(std::max(newRect.x, 0));
  const uint16_t snapY = static_cast<uint16_t>(std::max(newRect.y, 0));
  const uint16_t snapW = static_cast<uint16_t>(std::max(newRect.width, 0));
  const uint16_t snapH = static_cast<uint16_t>(std::max(newRect.height, 0));
  if (!snapshot_.capture(snapX, snapY, snapW, snapH, renderer)) {
    // Capture failed — either too big or out of bounds. Caller falls back.
    return std::nullopt;
  }

  // Step 3: draw the new highlight on top of the captured pixels.
  drawSingleHighlight(renderer, lineHeight, currWordIdx);

  // Step 4: caller pushes the union region.
  return computeDirtyRect(prevWordIdx, currWordIdx, lineHeight, &renderer);
}
