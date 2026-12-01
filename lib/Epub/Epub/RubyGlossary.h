#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Per-book furigana glossary: harvested (base text -> ruby reading) pairs from <ruby>
// markup, persisted to <bookCachePath>/ruby.bin. Japanese books typically annotate a
// name's reading only on its FIRST appearance; word lookup consults this glossary so
// "In this book: <reading>" can be shown for later, bare-kanji occurrences too.
//
// Unlike section caches, the pairs depend only on the book's content -- never on font,
// margins, or viewport -- so the file survives every relayout and is only invalidated
// with the book cache directory itself.
namespace RubyGlossary {

using Pair = std::pair<std::string, std::string>;  // {baseText, rubyText}, both UTF-8

// Bounded parse-time collection: appends {base, ruby} if it is worth storing (ruby
// non-empty, base contains kanji, both reasonably short) and not already collected.
// Silently drops entries once `pairs` reaches its per-section cap.
void collect(std::vector<Pair>& pairs, const std::string& base, const std::string& ruby);

// Merge collected pairs into <bookCachePath>/ruby.bin, skipping pairs already present.
// Best-effort: caps the file size, tolerates a missing/corrupt file by rewriting it,
// and never fails the caller (a lost glossary entry is cosmetic).
void merge(const std::string& bookCachePath, const std::vector<Pair>& pairs);

// Find the reading(s) recorded for an exact base text. Multiple distinct readings
// (e.g. two characters sharing surname kanji) are joined with '・'. Returns false
// when the glossary has no entry (or no glossary file exists).
bool lookup(const std::string& bookCachePath, const std::string& base, std::string& outReadings);

// Longest glossary base of at least two characters that `text` starts with. Fills outBase and
// its reading(s) as lookup() does. Lets a name the dictionary lacks (緋倉美津子) be selected whole.
bool longestPrefix(const std::string& bookCachePath, const std::string& text, std::string& outBase,
                   std::string& outReadings);

// FNV-1a. Inline so host tests of the key matchers need no Arduino stubs.
inline uint32_t hashText(const char* data, const size_t len) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < len; i++) {
    h ^= static_cast<unsigned char>(data[i]);
    h *= 16777619u;
  }
  return h;
}
size_t charCount(std::string_view utf8);

// In-memory key of a base of at least two characters: its length in characters in the top 5 bits,
// the low 27 bits of its hash (hashText) below. The word-lookup scan tests page text against these
// without reading the file. One word, so a list of keys has no padding.
using SpanKey = uint32_t;
constexpr int kMaxSpanKeyChars = 31;
constexpr SpanKey spanKey(const uint32_t hash, const int chars) {
  return (static_cast<uint32_t>(chars) << 27) | (hash & 0x07FFFFFFu);
}

// Characters of the longest key (sorted) of at most maxChars that `text` starts with, or 0.
// Keys are hashes, so a hit is a near-certain match, not a proven one.
inline int longestKeyAt(const std::vector<SpanKey>& keys, const std::string_view text, int maxChars) {
  if (keys.empty()) return 0;
  maxChars = std::min(maxChars, kMaxSpanKeyChars);
  int best = 0;
  int chars = 0;
  for (size_t pos = 0; pos < text.size() && chars < maxChars;) {
    pos++;
    while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) pos++;
    chars++;
    if (chars >= 2 && std::binary_search(keys.begin(), keys.end(), spanKey(hashText(text.data(), pos), chars))) {
      best = chars;
    }
  }
  return best;
}

// Keys of every base of at least two characters, sorted. Returns the file's record count
// (0 when there is no glossary, or when the heap cannot hold the keys).
uint16_t loadSpanKeys(const std::string& bookCachePath, std::vector<SpanKey>& out);

}  // namespace RubyGlossary
