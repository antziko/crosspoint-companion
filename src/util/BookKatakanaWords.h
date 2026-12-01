#pragma once

#include <Epub/RubyGlossary.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Per-book katakana word list written by scripts/katakana_words.py: "<book>.katakana" beside the
// book, one word per line, '#' starts a comment. Word select takes a listed word whole, so names
// and loanwords the dictionary lacks (ダーズリー, ハリー・ポッター) are not cut into pieces.
namespace BookKatakanaWords {

// Longest word kept, in characters. Keep in step with scripts/katakana_words.py.
constexpr int kMaxChars = 16;
// 4 bytes a key: 4 KB at most, held while word select is open.
constexpr size_t kMaxWords = 1024;

// The word on a line: up to the first space, tab, CR, '#' or '='. Empty for a comment or blank
// line. "word = note" carries a note for the book-notes dictionary (scripts/katakana_words.py).
std::string_view wordOfLine(std::string_view line);

// A listable word: 2..kMaxChars characters of katakana, ー, ヽ, ヾ and ・, with ・ only between
// parts and at least one letter that is not ー. Sets `chars` on success.
bool isListWord(std::string_view word, uint8_t& chars);

// "/books/a.epub" -> "/books/a.katakana". Empty for an empty path.
std::string listPathFor(const std::string& bookPath);

// Reads the list for `bookPath` into `out`, sorted (see RubyGlossary::longestKeyAt).
// Returns a fingerprint of the words, 0 when there is no list or the heap cannot hold it.
uint32_t load(const std::string& bookPath, std::vector<RubyGlossary::SpanKey>& out);

}  // namespace BookKatakanaWords
