#pragma once

#include <cstdint>

// The other-language size: in a bilingual book, blocks whose lang attribute names another
// language than the book's are laid out at a size of their own (a per-book setting).
namespace OtherLanguage {

// Setting values, percent of the reader size; 0 = the book's own CSS decides.
inline constexpr uint8_t PERCENTS[] = {0, 50, 60, 70, 80, 90, 110, 120};
inline constexpr uint8_t COUNT = sizeof(PERCENTS);

inline bool isValidPercent(const uint8_t percent) {
  for (const uint8_t p : PERCENTS) {
    if (p == percent) return true;
  }
  return false;
}

// The primary subtag of a BCP 47 tag ("zh-Hans" -> "zh", "EN_us" -> "en"), letters folded to
// lower case and packed 5 bits each; 0 for a missing or malformed tag. Up to 3 letters.
inline uint16_t code(const char* tag) {
  if (!tag) return 0;
  uint16_t packed = 0;
  int letters = 0;
  for (const char* c = tag; *c && *c != '-' && *c != '_'; ++c) {
    char ch = *c;
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    if (ch < 'a' || ch > 'z' || letters == 3) return 0;
    packed = static_cast<uint16_t>((packed << 5) | (ch - 'a' + 1));
    ++letters;
  }
  return letters >= 2 ? packed : 0;
}

}  // namespace OtherLanguage
