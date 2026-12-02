#pragma once

#include <Epub/RubyGlossary.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Per-book word lists beside the book, one word per line, '#' starts a comment, a leading '!'
// marks a dropped word (skipped). Word select takes a listed word whole, so names the dictionary
// lacks are not cut into pieces:
// - "<book>.katakana" (scripts/katakana_words.py): katakana words and ・ compounds (ダーズリー,
//   ハリー・ポッター).
// - "<book>.names" (scripts/zh_names.py): hanzi names and terms, parts joined by · or －
//   (邓布利多, 阿不思·邓布利多, 敏西－波平顿).
// Both load into one key list; the scan matches katakana keys at katakana runs and name keys in
// Chinese runs.
namespace BookKatakanaWords {

// Longest word kept, in characters. Keep in step with both scripts.
constexpr int kMaxChars = 16;
// 4 bytes a key: 8 KB at most, held while word select is open, and only when a block that much
// larger is free (see load).
constexpr size_t kMaxWords = 2048;

// The two name joiners every spelling of them is read as: · (U+00B7) for ·•‧・, － (U+FF0D) for
// - – －. 0 for any other codepoint. A Chinese book writes 阿不思·邓布利多 with any of the dots.
constexpr uint32_t kNameDot = 0x00B7;
constexpr uint32_t kNameDash = 0xFF0D;
constexpr uint32_t nameJoinerOf(const uint32_t cp) {
  if (cp == 0x00B7 || cp == 0x2022 || cp == 0x2027 || cp == 0x30FB) return kNameDot;
  if (cp == 0x002D || cp == 0x2013 || cp == 0xFF0D) return kNameDash;
  return 0;
}

// The word on a line: up to the first space, tab, CR, '#' or '='. Empty for a comment or blank
// line. "word = note" carries a note for the book-notes dictionary.
std::string_view wordOfLine(std::string_view line);

// A listable word of 2..kMaxChars characters, either
// - katakana, ー, ヽ, ヾ and ・, with ・ only between parts and one letter that is not ー; or
// - hanzi, with joiners (nameJoinerOf) only between hanzi.
// Sets `chars` on success.
bool isListWord(std::string_view word, uint8_t& chars);

// `word` with every joiner spelled as nameJoinerOf gives it, into out (at most cap bytes).
// Returns the bytes written, 0 when it does not fit.
size_t normalizeJoiners(std::string_view word, char* out, size_t cap);

// "/books/a.epub" -> "/books/a.katakana". Empty for an empty path.
std::string listPathFor(const std::string& bookPath);
// "/books/a.epub" -> "/books/a.names". Empty for an empty path.
std::string namesPathFor(const std::string& bookPath);

// Reads both lists for `bookPath` into `out`, sorted (see RubyGlossary::longestKeyAt).
// Returns a fingerprint of the words, 0 when there is no list or the heap cannot hold it.
uint32_t load(const std::string& bookPath, std::vector<RubyGlossary::SpanKey>& out);

}  // namespace BookKatakanaWords
