#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#define REPLACEMENT_GLYPH 0xFFFD

// Bytes in the UTF-8 sequence that starts with `lead`. A stray continuation byte or an invalid
// lead byte counts as 1.
inline size_t utf8CharLength(const unsigned char lead) {
  return lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : lead < 0xF8 ? 4 : 1;
}

// Decodes the codepoint at byte `pos` of `s` and moves `pos` past it. A sequence cut off by the
// end of `s` decodes to 0 and moves `pos` to the end. `pos` must be < s.size().
inline uint32_t utf8DecodeAt(const std::string_view s, size_t& pos) {
  const auto lead = static_cast<unsigned char>(s[pos]);
  const size_t len = utf8CharLength(lead);
  if (pos + len > s.size()) {
    pos = s.size();
    return 0;
  }
  uint32_t cp = len == 1 ? lead : lead & (0x7F >> len);
  for (size_t i = 1; i < len; i++) cp = (cp << 6) | (static_cast<unsigned char>(s[pos + i]) & 0x3F);
  pos += len;
  return cp;
}

// CJK ideographs (kanji, hanzi): the unified blocks, their extensions in every plane, and the
// compatibility ideographs.
inline bool utf8IsKanji(const uint32_t cp) {
  return (cp >= 0x3400 && cp <= 0x4DBF)        // CJK Extension A
         || (cp >= 0x4E00 && cp <= 0x9FFF)     // CJK Unified Ideographs
         || (cp >= 0xF900 && cp <= 0xFAFF)     // CJK Compatibility Ideographs
         || (cp >= 0x20000 && cp <= 0x323AF);  // CJK Extensions B-H, Compatibility Supplement
}

// The Hiragana block, including the voicing marks and iteration marks.
inline bool utf8IsHiragana(const uint32_t cp) { return cp >= 0x3040 && cp <= 0x309F; }

// The Katakana block, including ー and ・.
inline bool utf8IsKatakana(const uint32_t cp) { return cp >= 0x30A0 && cp <= 0x30FF; }

inline bool utf8IsKana(const uint32_t cp) { return utf8IsHiragana(cp) || utf8IsKatakana(cp); }

uint32_t utf8NextCodepoint(const unsigned char** string);
// Appends a Unicode codepoint to a std::string in UTF-8 encoding.
void utf8AppendCodepoint(uint32_t cp, std::string& out);

// Lowercase partner of an uppercase Latin, Greek or Cyrillic letter; other codepoints are
// returned unchanged.
inline uint32_t utf8ToLower(const uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z') return cp + 0x20;
  if (cp < 0xC0) return cp;
  if (cp <= 0xDE) return cp == 0xD7 ? cp : cp + 0x20;  // Latin-1 (skips the multiplication sign)
  if (cp >= 0x100 && cp <= 0x17F) {
    // Latin Extended-A pairs: uppercase on even codepoints, except the two odd-aligned runs.
    if (cp == 0x130 || cp == 0x131 || cp == 0x138 || cp == 0x149 || cp == 0x17F) return cp;
    if (cp == 0x178) return 0xFF;
    const bool oddAligned = (cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E);
    return (cp % 2 == (oddAligned ? 1u : 0u)) ? cp + 1 : cp;
  }
  if (cp == 0x1A0 || cp == 0x1AF) return cp + 1;  // Vietnamese horn letters
  if (cp >= 0x1E00 && cp <= 0x1EFF) {
    // Latin Extended Additional pairs (Vietnamese and others): uppercase on even codepoints.
    if (cp == 0x1E9E) return 0xDF;
    if (cp >= 0x1E96 && cp <= 0x1E9F) return cp;
    return cp % 2 == 0 ? cp + 1 : cp;
  }
  if (cp == 0x386) return 0x3AC;  // Greek capitals with tonos
  if (cp >= 0x388 && cp <= 0x38A) return cp + 0x25;
  if (cp == 0x38C) return 0x3CC;
  if (cp == 0x38E || cp == 0x38F) return cp + 0x3F;
  if (cp >= 0x391 && cp <= 0x3AB) return cp == 0x3A2 ? cp : cp + 0x20;  // Greek
  if (cp >= 0x400 && cp <= 0x40F) return cp + 0x50;                     // Cyrillic
  if (cp >= 0x410 && cp <= 0x42F) return cp + 0x20;
  if (cp == 0x490) return 0x491;  // Ukrainian Ghe with upturn
  return cp;
}

// Uppercase partner for the same scripts as utf8ToLower. Letters whose uppercase is not a single
// codepoint (such as ß) stay unchanged, and no mapping lengthens the UTF-8 encoding.
inline uint32_t utf8ToUpper(const uint32_t cp) {
  if (cp >= 'a' && cp <= 'z') return cp - 0x20;
  if (cp < 0xE0) return cp;
  if (cp <= 0xFE) return cp == 0xF7 ? cp : cp - 0x20;  // Latin-1 (skips the division sign)
  if (cp == 0xFF) return 0x178;
  if (cp >= 0x100 && cp <= 0x17F) {
    if (cp == 0x130 || cp == 0x138 || cp == 0x149 || cp == 0x17F) return cp;
    if (cp == 0x131) return 'I';
    const bool oddAligned = (cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E);
    return (cp % 2 == (oddAligned ? 0u : 1u)) ? cp - 1 : cp;
  }
  if (cp == 0x1A1 || cp == 0x1B0) return cp - 1;  // Vietnamese horn letters
  if (cp >= 0x1E00 && cp <= 0x1EFF) {
    if (cp >= 0x1E96 && cp <= 0x1E9F) return cp;
    return cp % 2 == 1 ? cp - 1 : cp;
  }
  if (cp == 0x3AC) return 0x386;  // Greek with tonos
  if (cp >= 0x3AD && cp <= 0x3AF) return cp - 0x25;
  if (cp == 0x3CC) return 0x38C;
  if (cp == 0x3CD || cp == 0x3CE) return cp - 0x3F;
  if (cp == 0x3C2) return 0x3A3;                     // final sigma
  if (cp >= 0x3B1 && cp <= 0x3CB) return cp - 0x20;  // Greek
  if (cp >= 0x430 && cp <= 0x44F) return cp - 0x20;  // Cyrillic
  if (cp >= 0x450 && cp <= 0x45F) return cp - 0x50;
  if (cp == 0x491) return 0x490;
  return cp;
}
// Remove the last UTF-8 codepoint from a std::string and return the new size.
size_t utf8RemoveLastChar(std::string& str);
// Truncate string by removing N UTF-8 codepoints from the end.
void utf8TruncateChars(std::string& str, size_t numChars);

// Canonical composition (NFC) for the Latin / Vietnamese range and Hangul:
// precomposes a base letter followed by combining diacritical mark(s), and
// conjoining Hangul jamo sequences (L+V[+T]), into single codepoints. Needed
// because the device fonts have no combining-mark positioning and carry only
// precomposed Hangul syllables, so NFD text (some EPUB chapter titles; every
// filename written by macOS) otherwise renders broken or blank.
std::string utf8ComposeNfc(const std::string& in);

// The base letter of a precomposed Latin letter ("é" -> 'e'), or 0 when the codepoint has no
// canonical decomposition in the compose table. A linear scan: the table is sorted by
// (base, mark), against the grain of this lookup.
uint32_t utf8DecomposedBase(uint32_t cp);

// Truncate a raw char buffer to the last complete UTF-8 codepoint boundary.
// Returns the new length (<= len). If the buffer ends mid-sequence, the
// incomplete trailing bytes are excluded.
int utf8SafeTruncateBuffer(const char* buf, int len);

// Returns true for CJK characters that break without hyphenation. Covers CJK Unified Ideographs,
// Hiragana, Katakana, Hangul, CJK punctuation, and fullwidth forms. Han and Kana have implicit
// word boundaries per character; Hangul is space-delimited, so layout keeps Hangul words whole
// (see utf8IsHangul) and splits one without a hyphen only through the hyphenation path.
inline bool utf8IsCjkBreakable(const uint32_t cp) {
  return (cp >= 0x1100 && cp <= 0x11FF)        // Hangul Jamo
         || (cp >= 0x3000 && cp <= 0x303F)     // CJK Symbols and Punctuation
         || (cp >= 0x3040 && cp <= 0x309F)     // Hiragana
         || (cp >= 0x30A0 && cp <= 0x30FF)     // Katakana
         || (cp >= 0x3130 && cp <= 0x318F)     // Hangul Compatibility Jamo
         || (cp >= 0x3400 && cp <= 0x4DBF)     // CJK Extension A
         || (cp >= 0x4E00 && cp <= 0x9FFF)     // CJK Unified Ideographs
         || (cp >= 0xAC00 && cp <= 0xD7AF)     // Hangul Syllables
         || (cp >= 0xD7B0 && cp <= 0xD7FF)     // Hangul Jamo Extended-B
         || (cp >= 0xF900 && cp <= 0xFAFF)     // CJK Compatibility Ideographs
         || (cp >= 0xFE30 && cp <= 0xFE4F)     // CJK Compatibility Forms
         || (cp >= 0xFF01 && cp <= 0xFF60)     // Fullwidth Latin / Punctuation
         || (cp >= 0xFF65 && cp <= 0xFFEF)     // Halfwidth Katakana / Hangul
         || (cp >= 0x20000 && cp <= 0x2A6DF)   // CJK Extension B
         || (cp >= 0x2A700 && cp <= 0x2B73F);  // CJK Extension C
}

// Returns true for Hangul letters. Korean separates words with spaces, so a boundary touching
// Hangul is never an implicit line-break opportunity (CSS word-break: keep-all).
inline bool utf8IsHangul(const uint32_t cp) {
  return (cp >= 0x1100 && cp <= 0x11FF)      // Hangul Jamo
         || (cp >= 0x3130 && cp <= 0x318F)   // Hangul Compatibility Jamo
         || (cp >= 0xA960 && cp <= 0xA97F)   // Hangul Jamo Extended-A
         || (cp >= 0xAC00 && cp <= 0xD7FF)   // Hangul Syllables, Hangul Jamo Extended-B
         || (cp >= 0xFFA0 && cp <= 0xFFDC);  // Halfwidth Hangul
}

// Returns true for any codepoint in a CJK script block (Han, Kana, Hangul, Bopomofo,
// radicals, and CJK punctuation/compatibility/enclosed forms). Used for fallback font
// selection — deliberately broader than utf8IsCjkBreakable, whose ranges are tuned to
// implicit line-break opportunities and must not grow without rethinking layout.
inline bool utf8IsCjkCodepoint(const uint32_t cp) {
  return (cp >= 0x1100 && cp <= 0x11FF)        // Hangul Jamo
         || (cp >= 0x2E80 && cp <= 0x2FDF)     // CJK Radicals Supplement, Kangxi Radicals
         || (cp >= 0x3000 && cp <= 0x33FF)     // CJK punctuation, Kana, Bopomofo, Hangul Compat
                                               // Jamo, Kanbun, strokes, enclosed + compat forms
         || (cp >= 0x3400 && cp <= 0x4DBF)     // CJK Extension A
         || (cp >= 0x4E00 && cp <= 0x9FFF)     // CJK Unified Ideographs
         || (cp >= 0xA960 && cp <= 0xA97F)     // Hangul Jamo Extended-A
         || (cp >= 0xAC00 && cp <= 0xD7FF)     // Hangul Syllables, Hangul Jamo Extended-B
         || (cp >= 0xF900 && cp <= 0xFAFF)     // CJK Compatibility Ideographs
         || (cp >= 0xFE10 && cp <= 0xFE1F)     // Vertical Forms
         || (cp >= 0xFE30 && cp <= 0xFE4F)     // CJK Compatibility Forms
         || (cp >= 0xFF01 && cp <= 0xFF60)     // Fullwidth Latin / Punctuation
         || (cp >= 0xFF65 && cp <= 0xFFEF)     // Halfwidth Katakana / Hangul
         || (cp >= 0x20000 && cp <= 0x2EBEF)   // CJK Extensions B-F
         || (cp >= 0x2F800 && cp <= 0x2FA1F)   // CJK Compatibility Ideographs Supplement
         || (cp >= 0x30000 && cp <= 0x323AF);  // CJK Extensions G-H
}

// Returns true for CJK punctuation and symbol codepoints — the subset of the CJK blocks
// that carries no lexical content. Both utf8IsCjkBreakable and utf8IsCjkCodepoint include
// these ranges (they are break opportunities and need the CJK fallback font), so callers
// that want CJK *letters* must subtract this set. Deliberately excludes the fullwidth
// digits (U+FF10-FF19) and fullwidth Latin letters (U+FF21-FF3A, U+FF41-FF5A), which are
// content.
inline bool utf8IsCjkPunctuation(const uint32_t cp) {
  return (cp >= 0x3000 && cp <= 0x303F)      // CJK Symbols and Punctuation 。、「」『』【】〔〕
         || (cp >= 0xFE10 && cp <= 0xFE1F)   // Vertical Forms
         || (cp >= 0xFE30 && cp <= 0xFE4F)   // CJK Compatibility Forms (vertical punctuation)
         || (cp >= 0xFF01 && cp <= 0xFF0F)   // Fullwidth ! " # $ % & ' ( ) * + , - . /
         || (cp >= 0xFF1A && cp <= 0xFF20)   // Fullwidth : ; < = > ? @
         || (cp >= 0xFF3B && cp <= 0xFF40)   // Fullwidth [ \ ] ^ _ `
         || (cp >= 0xFF5B && cp <= 0xFF65);  // Fullwidth { | } ~ and halfwidth punctuation
}

// Codepoints in a NUL-terminated UTF-8 string (0 for null).
inline int utf8CodepointCount(const char* s) {
  if (!s) return 0;
  int n = 0;
  for (; *s; ++s) {
    if ((static_cast<unsigned char>(*s) & 0xC0) != 0x80) n++;
  }
  return n;
}

// Closing CJK punctuation that may not open a line (kinsoku): 、。，．）」』】〕〉》！？；：
inline bool utf8IsCjkNoLineStart(const uint32_t cp) {
  switch (cp) {
    case 0x3001:  // 、
    case 0x3002:  // 。
    case 0x3009:  // 〉
    case 0x300B:  // 》
    case 0x300D:  // 」
    case 0x300F:  // 』
    case 0x3011:  // 】
    case 0x3015:  // 〕
    case 0xFF01:  // ！
    case 0xFF09:  // ）
    case 0xFF0C:  // ，
    case 0xFF0E:  // ．
    case 0xFF1A:  // ：
    case 0xFF1B:  // ；
    case 0xFF1F:  // ？
      return true;
    default:
      return false;
  }
}

// First codepoint of a string, or 0 when empty/null. Takes const char* so callers with a
// raw pool pointer don't materialise a temporary std::string just to read one codepoint.
// Named with the utf8 prefix because ParsedText.cpp has its own file-local
// firstCodepoint/lastCodepoint and includes this header — unprefixed names would make its
// unqualified calls ambiguous.
inline uint32_t utf8FirstCodepoint(const char* s) {
  if (!s || !*s) return 0;
  const auto* ptr = reinterpret_cast<const unsigned char*>(s);
  return utf8NextCodepoint(&ptr);
}

// Last codepoint of a string, or 0 when empty. Scans backward over continuation bytes
// (10xxxxxx) to find the start of the final sequence, then decodes forward from there.
inline uint32_t utf8LastCodepoint(const std::string& s) {
  if (s.empty()) return 0;
  size_t i = s.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(s[i]) & 0xC0) == 0x80) {
    --i;
  }
  const auto* ptr = reinterpret_cast<const unsigned char*>(s.c_str()) + i;
  return utf8NextCodepoint(&ptr);
}

// Whether a separating space belongs between text built so far and the next token, when
// re-joining words that layout had already split.
//
// The problem this solves: CJK is written without spaces, and layout tokenises it one word
// per character. Joining those tokens with an unconditional " " turns 中国人民 into
// "中 国 人 民" — which matches no dictionary headword, and which any consumer that splits
// the string back on spaces (the Reader Options preview) then renders as spaced-out text.
// Layout itself records the distinction per word as noSpaceBefore (ParsedText.cpp:351-356);
// this is the rule to apply when that flag is no longer available, and it mirrors layout's
// own hasCjkBreakOpportunityBetween (ParsedText.cpp:150).
//
// Latin text carries no CJK codepoints, so both tests pass and the space is inserted exactly
// as an unconditional join would have.
inline bool utf8NeedsSpaceBetween(const std::string& left, const char* right) {
  if (left.empty() || !right || !*right) return false;
  return !utf8IsCjkBreakable(utf8LastCodepoint(left)) && !utf8IsCjkBreakable(utf8FirstCodepoint(right));
}

// Hebrew combining marks (Unicode 18.0), including niqqud, cantillation and Judeo-Spanish varika.
inline bool isHebrewMark(const uint32_t cp) {
  return (cp >= 0x0591 && cp <= 0x05BD) || cp == 0x05BF || (cp >= 0x05C1 && cp <= 0x05C2) ||
         (cp >= 0x05C4 && cp <= 0x05C5) || (cp >= 0x05C7 && cp <= 0x05C9) || cp == 0xFB1E;
}

// Basic harakat and superscript alef, excluding shaddah, hamza and maddah.
inline bool isArabicVowelMark(const uint32_t cp) {
  return (cp >= 0x064B && cp <= 0x0650) || cp == 0x0652 || cp == 0x0670;
}

// Returns true for Unicode combining diacritical marks that should not advance the cursor.
inline bool utf8IsCombiningMark(const uint32_t cp) {
  return (cp >= 0x0300 && cp <= 0x036F)      // Combining Diacritical Marks
         || (cp >= 0x1DC0 && cp <= 0x1DFF)   // Combining Diacritical Marks Supplement
         || (cp >= 0x20D0 && cp <= 0x20FF)   // Combining Diacritical Marks for Symbols
         || (cp >= 0xFE20 && cp <= 0xFE2F);  // Combining Half Marks
}

// Encode a Unicode codepoint to UTF-8. Writes 1-4 bytes to buf (must be >= 4 bytes).
// Returns the number of bytes written.
int utf8EncodeCodepoint(uint32_t cp, char* buf);

// Append a Unicode codepoint as UTF-8 to a string.
void utf8AppendCodepoint(std::string& str, uint32_t cp);

// As above, but reports failure instead of aborting — for the dictionary wrap path, which
// runs on a few KB of free heap where an unguarded append() reboots the device. On false the
// string is unchanged. See appendNoThrow() in Memory.h for the mechanism and its caveat.
[[nodiscard]] bool utf8AppendCodepointNoThrow(std::string& str, uint32_t cp);

// True if the string ends with a soft hyphen (U+00AD). In laid-out text a trailing one is the
// hyphen layout inserted where it broke a word; a trailing '-' is one the author wrote.
inline bool utf8EndsWithSoftHyphen(const char* str, size_t len) {
  return len >= 2 && static_cast<uint8_t>(str[len - 2]) == 0xC2 && static_cast<uint8_t>(str[len - 1]) == 0xAD;
}

// Returns true if the string ends with '-' or soft-hyphen (U+00AD = 0xC2 0xAD in UTF-8).
inline bool utf8EndsWithHyphen(const char* str, size_t len) {
  if (len == 0) return false;
  if (str[len - 1] == '-') return true;
  return len >= 2 && static_cast<uint8_t>(str[len - 2]) == 0xC2 && static_cast<uint8_t>(str[len - 1]) == 0xAD;
}

// Remove trailing '-' or soft-hyphen (U+00AD) from string.
inline void utf8RemoveTrailingHyphen(std::string& str) {
  if (str.empty()) return;
  if (str.back() == '-') {
    str.pop_back();
  } else if (str.size() >= 2 && static_cast<uint8_t>(str[str.size() - 2]) == 0xC2 &&
             static_cast<uint8_t>(str[str.size() - 1]) == 0xAD) {
    str.erase(str.size() - 2);
  }
}
