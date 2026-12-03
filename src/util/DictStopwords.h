#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <string_view>

// Curated English closed-class stopword list, plus the common Japanese particles, for the
// automatic-capture filter and the word-select cursor.
// These are the function words (articles, prepositions, pronouns, conjunctions,
// core auxiliaries/modals) that clutter the per-book lookup history and
// flashcard deck with no value as study material. The dictionary still LOOKS UP
// and DISPLAYS these words when tapped; they are only excluded from being
// captured. Two choke points, which must stay in agreement — a word kept out of
// history but enrolled as a card is the two lists disagreeing about one lookup:
//   * LookupHistory::addWordIf  (per-book lookup log)
//   * FlashcardDeck::enroll     (per-book deck)
//
// Design constraints (CLAUDE.md):
//   * Flash-resident, zero DRAM: an array of `const char*` literals marked
//     `constexpr` lives entirely in flash. No heap, no SD I/O at lookup time.
//   * No POS tagger exists on-device, so this is a hand-curated CLOSED-CLASS
//     list, not part-of-speech detection. Japanese: particles only (な/だ/て/た are left out, they
//     are as often part of an inflection or a word as a particle).
//   * Conservative on purpose: surface-ambiguous words with a common content
//     sense are deliberately OMITTED so a real lookup is never silently dropped
//     (e.g. will/can/may/might/must, well, like, back, right, since, down, up,
//     out, off, over, near, past, mine). Add such words only if their function
//     reading clearly dominates.
//
// Filtering happens at record time only; the cross-device sync merge path
// (LookupHistory::mergeBlob) is intentionally NOT filtered, so a peer on older
// firmware can still reintroduce a stopword without breaking Lamport
// convergence. That is an accepted trade-off.
//
// The array MUST stay sorted ascending (byte/strcmp order, all lowercase) for
// the binary search below. test/dict-stopwords asserts this.
namespace DictStopwords {

inline constexpr const char* const STOPWORDS[] = {
    "a",
    "about",
    "above",
    "across",
    "after",
    "against",
    "all",
    "alongside",
    "although",
    "am",
    "amid",
    "among",
    "amongst",
    "an",
    "and",
    "another",
    "any",
    "anybody",
    "anyone",
    "anything",
    "anywhere",
    "are",
    "around",
    "as",
    "at",
    "be",
    "because",
    "been",
    "before",
    "behind",
    "being",
    "below",
    "beneath",
    "beside",
    "between",
    "beyond",
    "both",
    "but",
    "by",
    "could",
    "despite",
    "did",
    "do",
    "does",
    "during",
    "each",
    "either",
    "enough",
    "every",
    "everybody",
    "everyone",
    "everything",
    "everywhere",
    "except",
    "few",
    "fewer",
    "for",
    "from",
    "had",
    "has",
    "have",
    "he",
    "her",
    "hers",
    "herself",
    "him",
    "himself",
    "his",
    "how",
    "i",
    "if",
    "in",
    "inside",
    "into",
    "is",
    "it",
    "its",
    "itself",
    "many",
    "me",
    "more",
    "most",
    "much",
    "my",
    "myself",
    "neither",
    "nobody",
    "none",
    "nor",
    "not",
    "nothing",
    "nowhere",
    "of",
    "on",
    "onto",
    "or",
    "our",
    "ours",
    "ourselves",
    "outside",
    "per",
    "plus",
    "several",
    "shall",
    "she",
    "should",
    "so",
    "some",
    "somebody",
    "someone",
    "something",
    "somewhere",
    "such",
    "than",
    "that",
    "the",
    "their",
    "theirs",
    "them",
    "themselves",
    "these",
    "they",
    "this",
    "those",
    "though",
    "through",
    "throughout",
    "to",
    "toward",
    "towards",
    "under",
    "underneath",
    "unless",
    "unlike",
    "until",
    "upon",
    "us",
    "various",
    "via",
    "was",
    "we",
    "were",
    "what",
    "whatever",
    "whatsoever",
    "when",
    "whenever",
    "where",
    "whereas",
    "wherever",
    "whether",
    "which",
    "whichever",
    "while",
    "who",
    "whoever",
    "whom",
    "whomever",
    "whose",
    "why",
    "with",
    "within",
    "without",
    "would",
    "yet",
    "you",
    "your",
    "yours",
    "yourself",
    "yourselves",
    // Japanese particles, UTF-8 (sorts after ASCII): か から が で では と とは に には ね の は へ
    // まで も や よ より を
    "\xe3\x81\x8b",
    "\xe3\x81\x8b\xe3\x82\x89",
    "\xe3\x81\x8c",
    "\xe3\x81\xa7",
    "\xe3\x81\xa7\xe3\x81\xaf",
    "\xe3\x81\xa8",
    "\xe3\x81\xa8\xe3\x81\xaf",
    "\xe3\x81\xab",
    "\xe3\x81\xab\xe3\x81\xaf",
    "\xe3\x81\xad",
    "\xe3\x81\xae",
    "\xe3\x81\xaf",
    "\xe3\x81\xb8",
    "\xe3\x81\xbe\xe3\x81\xa7",
    "\xe3\x82\x82",
    "\xe3\x82\x84",
    "\xe3\x82\x88",
    "\xe3\x82\x88\xe3\x82\x8a",
    "\xe3\x82\x92",
    // The middle dot between the parts of a foreign name (サー・ハリー): punctuation the
    // selectable-token rule counts as a katakana letter.
    "\xe3\x83\xbb",
};

inline constexpr size_t STOPWORD_COUNT = sizeof(STOPWORDS) / sizeof(STOPWORDS[0]);

// Longest entry is 10 chars; a 16-byte stack buffer bounds the lowercase copy
// and lets us early-out on any token that cannot possibly be a stopword.
inline constexpr size_t MAX_STOPWORD_LEN = 15;

// True iff `word[0..len)`, lowercased, is in STOPWORDS. No heap; `word` need not
// be null-terminated (only the first `len` bytes are read), so this is safe on a
// std::string_view substring.
inline bool isStopword(const char* word, size_t len) {
  if (len == 0 || len > MAX_STOPWORD_LEN) return false;
  char buf[MAX_STOPWORD_LEN + 1];
  for (size_t i = 0; i < len; ++i) {
    buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(word[i])));
  }
  buf[len] = '\0';
  const char* const* end = STOPWORDS + STOPWORD_COUNT;
  const char* const* it =
      std::lower_bound(STOPWORDS, end, buf, [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
  return it != end && std::strcmp(*it, buf) == 0;
}

inline bool isStopword(std::string_view word) { return isStopword(word.data(), word.size()); }

// Chinese function words the word-select cursor steps past in a Chinese book: particles,
// prepositions and conjunctions, pronouns. Kept out of STOPWORDS because the capture filter
// there is language-blind, and several are content words in Japanese (地, 着, 和).
// UTF-8 byte order for the binary search; test/dict-stopwords asserts it.
inline constexpr const char* const HAN_STOPWORDS[] = {
    "\xe4\xb8\x8e",              // 与
    "\xe4\xb9\x8b",              // 之
    "\xe4\xb9\x9f",              // 也
    "\xe4\xba\x86",              // 了
    "\xe4\xbb\x96",              // 他
    "\xe4\xbb\x96\xe4\xbb\xac",  // 他们
    "\xe4\xbd\xa0",              // 你
    "\xe4\xbd\xa0\xe4\xbb\xac",  // 你们
    "\xe5\x8f\x8a",              // 及
    "\xe5\x90\x97",              // 吗
    "\xe5\x90\xa7",              // 吧
    "\xe5\x91\x80",              // 呀
    "\xe5\x91\xa2",              // 呢
    "\xe5\x92\x8c",              // 和
    "\xe5\x95\x8a",              // 啊
    "\xe5\x98\x9b",              // 嘛
    "\xe5\x9c\xa8",              // 在
    "\xe5\x9c\xb0",              // 地
    "\xe5\xa5\xb9",              // 她
    "\xe5\xa5\xb9\xe4\xbb\xac",  // 她们
    "\xe5\xae\x83",              // 它
    "\xe5\xae\x83\xe4\xbb\xac",  // 它们
    "\xe5\xb0\xb1",              // 就
    "\xe5\xbe\x97",              // 得
    "\xe6\x88\x91",              // 我
    "\xe6\x88\x91\xe4\xbb\xac",  // 我们
    "\xe6\x8a\x8a",              // 把
    "\xe6\x98\xaf",              // 是
    "\xe7\x9a\x84",              // 的
    "\xe7\x9d\x80",              // 着
    "\xe7\xbb\x99",              // 给
    "\xe8\x80\x8c",              // 而
    "\xe8\xa2\xab",              // 被
    "\xe8\xbf\x87",              // 过
    "\xe8\xbf\x99",              // 这
    "\xe8\xbf\x99\xe4\xb8\xaa",  // 这个
    "\xe9\x82\xa3",              // 那
    "\xe9\x82\xa3\xe4\xb8\xaa",  // 那个
    "\xe9\x83\xbd",              // 都
};

inline constexpr size_t HAN_STOPWORD_COUNT = sizeof(HAN_STOPWORDS) / sizeof(HAN_STOPWORDS[0]);
// Two hanzi of three bytes each.
inline constexpr size_t MAX_HAN_STOPWORD_LEN = 6;

// True iff `word[0..len)` is in HAN_STOPWORDS. No heap; `word` need not be null-terminated.
inline bool isHanStopword(const char* word, size_t len) {
  if (len == 0 || len > MAX_HAN_STOPWORD_LEN) return false;
  char buf[MAX_HAN_STOPWORD_LEN + 1];
  std::memcpy(buf, word, len);
  buf[len] = '\0';
  const char* const* end = HAN_STOPWORDS + HAN_STOPWORD_COUNT;
  const char* const* it =
      std::lower_bound(HAN_STOPWORDS, end, buf, [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
  return it != end && std::strcmp(*it, buf) == 0;
}

inline bool isHanStopword(std::string_view word) { return isHanStopword(word.data(), word.size()); }

}  // namespace DictStopwords
