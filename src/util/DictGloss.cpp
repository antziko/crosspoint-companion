#include "DictGloss.h"

#include <Utf8.h>

#include <algorithm>
#include <cstring>
#include <string_view>

namespace DictGloss {

namespace {

// Longest bracketed run still treated as a reading. Pinyin for the longest word anyone glosses
// runs to about seven syllables — "zhong1 hua2 ren2 min2 gong4 he2 guo2", 35 bytes with the
// brackets. Past 64 the run is a bracketed something else, so it is left unbolded rather than
// bolding most of a row.
constexpr size_t kMaxReadingBytes = 64;

// How far into the entry the reading's '[' may start. It follows the headword, which is a handful
// of Han characters (3 bytes each) — 96 covers a long one with room to spare, and stops a bracket
// deep inside the definition text from being mistaken for a reading.
constexpr size_t kMaxReadingOffset = 96;

// Three ASCII dots, not U+2026. No font on the card is guaranteed to carry General
// Punctuation, and a missing glyph draws as U+FFFD, which EpdFont renders as a bare '?' — the
// same silent substitution that once put a '?' in front of every dictionary cross-reference.
constexpr char kEllipsis[] = "...";
constexpr size_t kEllipsisLen = 3;

constexpr char kBullet[] = "\xE2\x80\xA2";  // U+2022, how 'm' entries open each sense
constexpr size_t kBulletLen = 3;

// JMdict part-of-speech tags the gloss shortens. A tag not listed keeps its full word and only
// loses the brackets.
struct TagShort {
  const char* tag;
  const char* shortForm;
};
constexpr TagShort kTagShorts[] = {
    {"noun", "n."},
    {"adjective", "adj."},
    {"adverb", "adv."},
    {"transitive", "vt."},
    {"intransitive", "vi."},
    {"pronoun", "pron."},
    {"interjection", "interj."},
    {"conjunction", "conj."},
    {"colloquial", "colloq."},
    {"archaic", "arch."},
    {"historical", "hist."},
    {"exp", "expr."},
    {"computing", "comp."},
    {"chemistry", "chem."},
    {"physics", "phys."},
    {"derogatory", "derog."},
    {"suru", "+\xE3\x81\x99\xE3\x82\x8B"},  // +する
    {"no-adj", "+\xE3\x81\xAE"},            // +の
    {"na-adj", "+\xE3\x81\xAA"},            // +な
    {"to-adverb", "+\xE3\x81\xA8"},         // +と
    {"taru", "+\xE3\x81\x9F\xE3\x82\x8B"},  // +たる
};

constexpr char kNotePrefix[] = " \xE2\x86\x92 Note: ";  // " → Note: "
constexpr char kNoteMark[] = "\xE2\x80\xBB ";           // "※ "
constexpr char kArrowLead[] = "\xE2\x86\x92";           // U+2192

bool startsWith(const char* s, const size_t n, const char* prefix) {
  const size_t p = strlen(prefix);
  return n >= p && memcmp(s, prefix, p) == 0;
}

// A Tatoeba example: one space, then Japanese text (not a "→ Note" line).
// Same rule as the example gap in DictionaryDefinitionActivity::wrapPlain; keep the two in step.
bool isExampleLine(const char* s, const size_t n) {
  return n >= 2 && s[0] == ' ' && static_cast<unsigned char>(s[1]) >= 0x80 && !startsWith(s + 1, n - 1, kArrowLead);
}

// Lines that open something new rather than continuing an example's translation.
bool opensStructure(const char* s, const size_t n) {
  return n == 0 || s[0] == ' ' || s[0] == '[' || startsWith(s, n, kBullet) || startsWith(s, n, "\xE3\x80\x90");
}

// A JMdict tag ("noun", "5-dan", "go (game)") rather than a CC-CEDICT pinyin reading ("ling2",
// "lu:3", "yāo1", "Q"): ASCII, no capitals, and no tone digit after a letter or ':'. Also a
// capitalised place tag ("Ōsaka", "Kansai", "Kyōto"): capital first, some lowercase, no digit.
// Lowercase tone-marked runs stay readings -- st-xhzd writes "[kǒu]" with no digit.
bool isTagToken(const char* s, const size_t n) {
  const auto* u = reinterpret_cast<const unsigned char*>(s);
  const bool asciiCapital = n > 0 && u[0] >= 'A' && u[0] <= 'Z';
  // Ā Ē Ī Ō Ū (U+0100 U+0112 U+012A U+014C U+016A): the macron capitals of romanised place names.
  const bool macronCapital = n > 1 && ((u[0] == 0xC4 && (u[1] == 0x80 || u[1] == 0x92 || u[1] == 0xAA)) ||
                                       (u[0] == 0xC5 && (u[1] == 0x8C || u[1] == 0xAA)));
  bool lower = false;
  bool toneDigit = false;
  bool nonAscii = false;
  bool capital = false;
  for (size_t i = 0; i < n; i++) {
    const auto c = u[i];
    if (c >= 0x80) nonAscii = true;
    if (c >= 'A' && c <= 'Z') capital = true;
    if (c >= '0' && c <= '9' && i > 0 && ((u[i - 1] >= 'a' && u[i - 1] <= 'z') || u[i - 1] == ':')) toneDigit = true;
    if (c >= 'a' && c <= 'z') lower = true;
  }
  if ((asciiCapital || macronCapital) && n >= 2 && lower && !toneDigit) return true;
  return lower && !toneDigit && !nonAscii && !capital;
}

// "[noun] [suru] 〔わ only〕" -> "n. +する 〔わ only〕". Returns the length written to out, or 0 when
// it does not fit.
size_t rewriteTagLine(const char* s, const size_t n, char* out, const size_t cap) {
  size_t o = 0;
  auto put = [&](const char* p, const size_t k) {
    if (o + k > cap) return false;
    memcpy(out + o, p, k);
    o += k;
    return true;
  };
  size_t i = 0;
  while (i < n) {
    if (s[i] == ' ') {
      if (o > 0 && out[o - 1] != ' ' && !put(" ", 1)) return 0;
      i++;
      continue;
    }
    if (s[i] == '[') {
      size_t j = i + 1;
      while (j < n && s[j] != ']' && s[j] != '[') j++;
      if (j < n && s[j] == ']' && isTagToken(s + i + 1, j - i - 1)) {
        const char* tag = s + i + 1;
        const size_t tagLen = j - i - 1;
        const char* repl = tag;
        size_t replLen = tagLen;
        for (const TagShort& t : kTagShorts) {
          if (strlen(t.tag) == tagLen && memcmp(t.tag, tag, tagLen) == 0) {
            repl = t.shortForm;
            replLen = strlen(t.shortForm);
            break;
          }
        }
        if (!put(repl, replLen)) return 0;
        i = j + 1;
        continue;
      }
    }
    if (!put(s + i, 1)) return 0;
    i++;
  }
  while (o > 0 && out[o - 1] == ' ') o--;
  return o;
}

// Drop a trailing incomplete UTF-8 sequence from [s, s+len). Only bytes that were actually
// filled are inspected, so this is safe on a buffer whose tail is uninitialised.
size_t trimTrailingPartialUtf8(const char* s, size_t len) {
  size_t lead = len;
  int back = 0;
  while (lead > 0 && back < 4 && (static_cast<unsigned char>(s[lead - 1]) & 0xC0) == 0x80) {
    lead--;
    back++;
  }
  if (lead == 0) return len;  // nothing but continuation bytes: not a truncation we can fix
  const auto b = static_cast<unsigned char>(s[lead - 1]);
  size_t need = 1;
  if ((b & 0xF8) == 0xF0) {
    need = 4;
  } else if ((b & 0xF0) == 0xE0) {
    need = 3;
  } else if ((b & 0xE0) == 0xC0) {
    need = 2;
  }
  const size_t have = len - (lead - 1);
  return have < need ? lead - 1 : len;
}

// Largest n <= max that does not split a UTF-8 sequence in s.
size_t fitToCodepoint(const char* s, size_t max) {
  size_t n = max;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
  return n;
}

// Append the ellipsis to a NUL-terminated row, dropping trailing codepoints until it fits.
void appendEllipsis(char* row) {
  // Makes the loop's non-underflow structural rather than incidental: entering it requires
  // len > kRowBytes - (kEllipsisLen + 1), which with a row this size is always >= 1.
  static_assert(GlossResult::kRowBytes > kEllipsisLen + 1, "row must have room for an ellipsis");
  size_t len = strlen(row);
  while (len + kEllipsisLen + 1 > GlossResult::kRowBytes) {
    len = fitToCodepoint(row, len - 1);
  }
  memcpy(row + len, kEllipsis, kEllipsisLen + 1);
}

// Sink for DictLayout::Wrapper: copy the first kMaxRows lines into the result and count the
// rest, so `truncated` is accurate rather than a guess. The Wrapper merges same-style runs, so
// a plain-text gloss line is normally a single segment; concatenating them adds no separator
// because the Wrapper already appended its own spaces as text.
void collectRow(void* ctx, DictLayout::LayoutLine&& line) {
  auto* out = static_cast<GlossResult*>(ctx);
  if (out->rowCount >= out->rowLimit) {
    out->truncated = true;
    return;
  }
  char* dst = out->rows[out->rowCount];
  size_t used = 0;
  size_t boldStart = 0;
  size_t boldLen = 0;
  for (const auto& seg : line.segments) {
    const bool isBold = seg.style == EpdFontFamily::BOLD;
    size_t n = seg.text.size();
    bool cut = false;
    if (used + n + 1 > GlossResult::kRowBytes) {
      n = fitToCodepoint(seg.text.data(), GlossResult::kRowBytes - 1 - used);
      cut = true;
    }
    memcpy(dst + used, seg.text.data(), n);
    // The FIRST bold segment is the whole of the run: the entry carries a single bold span, and
    // the Wrapper merges adjacent same-style segments, so two disjoint bold runs cannot reach one
    // row. Taking only the first keeps that assumption from silently becoming a wrong offset.
    if (isBold && boldLen == 0) {
      boldStart = used;
      boldLen = n;
    }
    used += n;
    if (cut) {
      out->truncated = true;
      break;
    }
  }
  dst[used] = '\0';
  out->boldStart[out->rowCount] = static_cast<uint8_t>(boldStart);
  out->boldLen[out->rowCount] = static_cast<uint8_t>(boldLen);
  out->rowCount++;
}

}  // namespace

ReadingSpan findReading(const char* s) {
  ReadingSpan out;
  if (s == nullptr) return out;
  for (size_t i = 0; i <= kMaxReadingOffset && s[i] != '\0'; i++) {
    if (s[i] == '\n') break;  // first line only
    if (s[i] != '[') continue;
    for (size_t j = i + 1; j - i <= kMaxReadingBytes && s[j] != '\0'; j++) {
      // A newline or a second '[' before the closer means this bracket is not a reading. Stop
      // rather than pairing it with some later ']' and bolding everything in between.
      if (s[j] == '\n' || s[j] == '[') return out;
      if (s[j] != ']') continue;
      if (j == i + 1) return out;  // "[]" — nothing to bold
      out.start = i;
      out.len = j - i + 1;
      out.found = true;
      return out;
    }
    // The first '[' had no usable closer. Whatever it is, it is not the reading, and the reading
    // is defined as the first bracketed run — so there is nothing further to look for.
    return out;
  }
  return out;
}

ReadingSpan findFurigana(const char* s, const ReadingSpan& reading) {
  ReadingSpan out;
  if (s == nullptr || !reading.found) return out;
  static constexpr char kOpen[] = "\xE3\x80\x90";   // 【
  static constexpr char kClose[] = "\xE3\x80\x91";  // 】
  size_t i = reading.start + reading.len;
  while (s[i] == ' ') i++;
  if (strncmp(s + i, kOpen, 3) != 0) return out;
  for (size_t j = i + 3; j - i <= kMaxReadingBytes && s[j] != '\0'; j++) {
    if (s[j] == '\n') return out;
    if (strncmp(s + j, kClose, 3) != 0) continue;
    if (j == i + 3) return out;  // 【】
    out.start = i;
    out.len = j + 3 - i;
    out.found = true;
    return out;
  }
  return out;
}

namespace {

// One 3-byte UTF-8 codepoint at s, or 0 when s does not start with one.
uint32_t threeByteCodepoint(const char* s) {
  const auto* u = reinterpret_cast<const unsigned char*>(s);
  if ((u[0] & 0xF0) != 0xE0 || (u[1] & 0xC0) != 0x80 || (u[2] & 0xC0) != 0x80) return 0;
  return ((u[0] & 0x0Fu) << 12) | ((u[1] & 0x3Fu) << 6) | (u[2] & 0x3Fu);
}

}  // namespace

bool kanaTokenHitKanjiWord(const char* token, const char* entry) {
  if (token == nullptr || *token == '\0' || entry == nullptr) return false;
  for (const char* p = token; *p != '\0'; p += 3) {
    const uint32_t cp = threeByteCodepoint(p);
    if (cp < 0x3041 || cp > 0x30FF) return false;
  }
  if (threeByteCodepoint(entry) != 0x3010) return false;  // 【
  const auto lead = static_cast<unsigned char>(entry[3]);
  if (lead >= 0xF0) return true;  // a supplementary-plane kanji
  return threeByteCodepoint(entry + 3) >= 0x3400;
}

bool isLoneSmallKana(const char* token) {
  if (token == nullptr || token[0] == '\0') return false;
  const uint32_t cp = threeByteCodepoint(token);
  if (cp == 0 || token[3] != '\0') return false;
  if (cp == 0x30FC) return true;  // ー
  // Hiragana small forms, and katakana (+0x60) likewise, plus ヵ ヶ.
  constexpr uint32_t kSmall[] = {0x3041, 0x3043, 0x3045, 0x3047, 0x3049, 0x3063, 0x3083, 0x3085, 0x3087, 0x308E};
  for (const uint32_t k : kSmall) {
    if (cp == k || cp == k + 0x60) return true;
  }
  return cp == 0x30F5 || cp == 0x30F6;
}

bool kanjiWordHitIsInterjection(const char* token, const char* entry, const size_t len) {
  if (token == nullptr || entry == nullptr) return false;
  bool hasKanji = false;
  for (const auto* p = reinterpret_cast<const unsigned char*>(token); *p != '\0'; p++) {
    if (*p >= 0xE4 && *p <= 0xE9) hasKanji = true;  // lead byte of U+4000-U+9FFF
  }
  if (!hasKanji) return false;
  // The first line that is not the header (pinyin, 【reading】) or blank is the tag line.
  size_t i = 0;
  while (i < len) {
    size_t e = i;
    while (e < len && entry[e] != '\n') e++;
    const std::string_view line = std::string_view(entry + i, e - i);
    const bool header =
        line.empty() || line == " " || line.substr(0, 3) == "\xE3\x80\x90" ||
        (line[0] == '[' &&
         !isTagToken(line.data() + 1, line.find(']') == std::string_view::npos ? 0 : line.find(']') - 1));
    if (!header) {
      std::string_view tags = line;
      while (!tags.empty() && tags.back() == ' ') tags.remove_suffix(1);
      return tags == "[interjection]" || tags == "interj.";
    }
    i = e + 1;
  }
  return false;
}

bool endsInHiragana(const std::string& word) {
  const uint32_t cp = utf8LastCodepoint(word);
  return cp >= 0x3041 && cp <= 0x309F;
}

void deinflectedForms(const std::string& word, std::vector<std::string>& forms, std::vector<WordCondition>& classes,
                      std::vector<uint8_t>& mustFit, const size_t maxForms) {
  forms.reserve(maxForms + 1);
  classes.reserve(maxForms + 1);
  mustFit.reserve(maxForms + 1);
  static constexpr char kSuru[] = "\xE3\x81\x99\xE3\x82\x8B";  // する
  for (auto& c : Deinflector::deinflect(word)) {
    if (c.text == word) continue;
    const bool suruForm =
        c.condition == WordCondition::VS && c.text.size() > 6 && c.text.compare(c.text.size() - 6, 6, kSuru) == 0;
    std::string noun = suruForm ? c.text.substr(0, c.text.size() - 6) : std::string();
    forms.push_back(std::move(c.text));
    classes.push_back(c.condition);
    mustFit.push_back(0);
    if (suruForm && forms.size() < maxForms) {
      forms.push_back(std::move(noun));
      classes.push_back(WordCondition::VS);
      mustFit.push_back(1);
    }
    if (forms.size() >= maxForms) break;
  }
}

bool entryFitsCondition(const char* entry, const size_t len, const WordCondition cond) {
  if (entry == nullptr) return false;
  const std::string_view text(entry, len);
  const auto has = [&text](const char* needle) { return text.find(needle) != std::string_view::npos; };
  switch (cond) {
    case WordCondition::V1:
      return has("1-dan") || has("kuru");  // 来た / 来て conjugate like an ichidan verb
    case WordCondition::V5:
      return has("5-dan");
    case WordCondition::ADJ_I:
      return has("adjective") || has("adj.");
    case WordCondition::VS:
      return has("suru") || has("+\xE3\x81\x99\xE3\x82\x8B");  // +する
    case WordCondition::VK:
      return has("kuru");
    default:
      return true;
  }
}

size_t readEntry(Dictionary::LookupCtx& ctx, HalFile& dictFile, const char* token, char* buf, size_t bufSize) {
  if (token == nullptr || *token == '\0' || buf == nullptr || bufSize < 2) return 0;
  if (!dictFile.isOpen()) return 0;

  const DictLocation loc = Dictionary::locateIn(ctx, token);
  if (!loc.found) return 0;
  return readEntryAt(dictFile, loc.offset, loc.size, buf, bufSize);
}

size_t readEntryAt(HalFile& dictFile, const uint32_t offset, const uint32_t size, char* buf, const size_t bufSize) {
  if (buf == nullptr || bufSize < 2 || size == 0) return 0;
  if (!dictFile.isOpen() || !dictFile.seekSet(offset)) return 0;

  const size_t want = std::min(static_cast<size_t>(size), bufSize - 1);
  const int n = dictFile.read(reinterpret_cast<uint8_t*>(buf), static_cast<int>(want));
  if (n <= 0) return 0;

  size_t len = static_cast<size_t>(n);
  if (len < size) len = trimTrailingPartialUtf8(buf, len);
  buf[len] = '\0';
  return compactEntry(buf, stripMarkup(buf, len));
}

size_t insertNote(char* buf, size_t len, const size_t cap, const char* note) {
  if (cap == 0) return 0;
  if (len >= cap) len = cap - 1;
  const size_t noteLen = note ? std::strlen(note) : 0;
  if (noteLen == 0) {
    buf[len] = '\0';
    return len;
  }
  size_t at = 0;
  while (at < len && buf[at] != '\n') at++;
  const bool oneLine = at >= len;
  while (at < len && buf[at] == '\n') at++;
  // "\n" + note for a one-line entry, note + " " before the body otherwise.
  const size_t add = noteLen + 1;
  if (add >= cap) return len;
  size_t keep = len - at;                                    // body bytes after the insertion point
  if (at + add + keep > cap - 1) keep = cap - 1 - at - add;  // the end that no longer fits is cut
  if (at + add > cap - 1) return len;
  while (keep > 0 && (static_cast<unsigned char>(buf[at + keep]) & 0xC0) == 0x80 && at + keep < len) keep--;
  std::memmove(buf + at + add, buf + at, keep);
  if (oneLine) {
    buf[at] = '\n';
    std::memcpy(buf + at + 1, note, noteLen);
  } else {
    std::memcpy(buf + at, note, noteLen);
    buf[at + noteLen] = ' ';
  }
  len = at + add + keep;
  buf[len] = '\0';
  return len;
}

size_t compactEntry(char* buf, const size_t len) {
  if (buf == nullptr) return 0;
  // A header first line is kept: a CC-CEDICT reading lives there and findReading looks for it.
  // A JMdict entry may instead open straight on its tag line or a "= " cross-reference.
  size_t r = 0;
  const char* close = len > 0 && buf[0] == '[' ? static_cast<const char*>(memchr(buf, ']', len)) : nullptr;
  const bool tagFirst = close != nullptr && isTagToken(buf + 1, static_cast<size_t>(close - buf - 1));
  if (len > 0 && !tagFirst && !startsWith(buf, len, "= ")) {
    while (r < len && buf[r] != '\n') r++;
    if (r < len) r++;
  }
  size_t w = r;
  bool afterExample = false;
  while (r < len) {
    size_t e = r;
    while (e < len && buf[e] != '\n') e++;
    const size_t next = e < len ? e + 1 : e;
    const char* line = buf + r;
    const size_t n = e - r;

    // The English line following an example is its translation.
    const bool translation = afterExample && !opensStructure(line, n);
    afterExample = false;
    if (translation) {
      r = next;
      continue;
    }
    if (isExampleLine(line, n)) {
      afterExample = true;
      r = next;
      continue;
    }
    if (startsWith(line, n, "JMdict") || startsWith(line, n, "Antonym ") || startsWith(line, n, "= ")) {
      r = next;
      continue;
    }

    if (startsWith(line, n, kNotePrefix)) {
      const size_t skip = strlen(kNotePrefix);
      const size_t markLen = strlen(kNoteMark);
      memcpy(buf + w, kNoteMark, markLen);  // shorter than the prefix it replaces
      memmove(buf + w + markLen, line + skip, n - skip);
      w += markLen + n - skip;
    } else if (n > 0 && line[0] == '[') {
      char scratch[128];
      const size_t k = rewriteTagLine(line, n, scratch, sizeof(scratch));
      // "[suru]" alone grows by a byte; writing past the line's end would clobber unread text.
      if (k > 0 && w + k <= e) {
        memcpy(buf + w, scratch, k);
        w += k;
      } else {
        memmove(buf + w, line, n);
        w += n;
      }
    } else {
      memmove(buf + w, line, n);
      w += n;
    }
    if (e < len) buf[w++] = '\n';
    r = next;
  }
  buf[w] = '\0';
  return w;
}

size_t stripMarkup(char* buf, const size_t len) {
  constexpr size_t kMaxTag = 64;
  struct Entity {
    const char* name;
    char c;
  };
  static constexpr Entity kEntities[] = {
      {"&nbsp;", ' '}, {"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}};
  auto isAlpha = [](const char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  size_t out = 0;
  size_t i = 0;
  while (i < len) {
    const char c = buf[i];
    if (c == '<' && i + 1 < len && (isAlpha(buf[i + 1]) || buf[i + 1] == '/')) {
      size_t j = i + 1;
      while (j < len && j - i <= kMaxTag && buf[j] != '>' && buf[j] != '<') j++;
      if (j < len && buf[j] == '>') {
        buf[out++] = ' ';
        i = j + 1;
        continue;
      }
      if (j >= len) break;  // cut off by the peek: the rest is the tag
    } else if (c == '`' && i + 1 < len && buf[i + 1] >= '0' && buf[i + 1] <= '9') {
      size_t j = i + 1;
      while (j < len && buf[j] >= '0' && buf[j] <= '9') j++;
      if (j < len && buf[j] == '`') {
        buf[out++] = ' ';
        i = j + 1;
        continue;
      }
    } else if (c == '&') {
      bool matched = false;
      for (const Entity& e : kEntities) {
        const size_t n = strlen(e.name);
        if (i + n <= len && memcmp(buf + i, e.name, n) == 0) {
          buf[out++] = e.c;
          i += n;
          matched = true;
          break;
        }
      }
      if (matched) continue;
    }
    buf[out++] = c;
    i++;
  }
  buf[out] = '\0';
  return out;
}

void fit(char* buf, const DictLayout::WrapMetrics& metrics, const DictLayout::Measurer& measure, GlossResult& out,
         const FitOptions opts) {
  out.reset();
  out.rowLimit = std::max(1, std::min(opts.maxRows, static_cast<int>(GlossResult::kMaxRows)));
  if (buf == nullptr || buf[0] == '\0') return;

  // Asked before the sanitiser turns newlines into spaces, when "the first line" still exists as
  // something findReading can see. Only the answer is kept, not the offsets: collapsing whitespace
  // moves them. It cannot change WHICH bracket is first, though — the sanitiser neither adds nor
  // removes brackets, nor reorders anything — so re-asking afterwards yields the same run.
  const bool readingOnFirstLine = findReading(buf).found;
  const bool furiganaOnFirstLine = readingOnFirstLine && findFurigana(buf, findReading(buf)).found;

  // Sanitise in place. Every control byte becomes a space, whitespace runs collapse to one,
  // and leading whitespace goes: the Wrapper's fast path (whole span fits on one line) appends
  // a span verbatim, so a leading space would indent the first row and a run of them would
  // spend visible width on nothing. Newlines are separators rather than row breaks on purpose
  // — a 'm' entry uses them between senses, and with only three rows visible a flowing block
  // shows far more than one sense per row.
  char* dst = buf;
  bool pendingSpace = false;
  for (const char* src = buf; *src != '\0'; src++) {
    const auto c = static_cast<unsigned char>(*src);
    if (c <= 0x20 || c == 0x7F) {
      pendingSpace = dst != buf;  // never leading
      continue;
    }
    if (pendingSpace) {
      *dst++ = ' ';
      pendingSpace = false;
    }
    *dst++ = *src;
  }
  *dst = '\0';
  if (buf[0] == '\0') return;

  DictLayout::LineSink sink{&out, &collectRow};
  DictLayout::Wrapper wrapper(metrics, measure, sink);

  // Headword / reading / definition as three spans rather than one, so the Wrapper carries the
  // style through its own segments and the row-to-byte mapping comes back exact — including when
  // the reading straddles a line break, where deriving offsets afterwards would have to account
  // for the spaces the Wrapper dropped to break on. Each split is a terminator swapped in and out
  // again, never a copy of the entry.
  const ReadingSpan reading = readingOnFirstLine ? findReading(buf) : ReadingSpan{};
  const size_t readingEnd = reading.start + reading.len;
  // The reading is drawn without its brackets (the bold sets it apart): [first, last) is the text
  // between them.
  const size_t readingFirst = reading.start + 1;
  const size_t readingLast = readingEnd - 1;

  if (reading.found) {
    // The leading field — the script variant — is dropped when the caller is drawing it as its own
    // column, and kept ahead of the definition otherwise.
    bool emitted = false;
    if (reading.start > 0 && !opts.dropLeadingField) {
      const char saved = buf[reading.start];
      buf[reading.start] = '\0';
      StyledSpan head;
      head.text = buf;
      wrapper.onSpan(head);
      buf[reading.start] = saved;
      emitted = true;
    }

    if (!opts.omitReading) {
      const char saved = buf[readingLast];
      buf[readingLast] = '\0';
      StyledSpan bold;
      bold.text = buf + readingFirst;
      bold.bold = true;
      wrapper.onSpan(bold);
      buf[readingLast] = saved;
      emitted = true;
    }

    // Furigana is bold too. Behind a drawn reading the joining space is bold as well, so the
    // Wrapper merges the two into the row's single bold run (collectRow keeps only the first).
    const ReadingSpan furigana = furiganaOnFirstLine ? findFurigana(buf, reading) : ReadingSpan{};
    if (furigana.found) {
      if (emitted) {
        StyledSpan space;
        space.text = " ";
        space.bold = !opts.omitReading;
        wrapper.onSpan(space);
      }
      const size_t furiganaEnd = furigana.start + furigana.len;
      const char saved = buf[furiganaEnd];
      buf[furiganaEnd] = '\0';
      StyledSpan bold;
      bold.text = buf + furigana.start;
      bold.bold = true;
      wrapper.onSpan(bold);
      buf[furiganaEnd] = saved;
      emitted = true;
    }

    // The first sense's bullet marks nothing in a box this small: the reading or the box edge
    // already sets it apart. Later bullets stay, as they separate senses.
    const char* bodyText = buf + (furigana.found ? furigana.start + furigana.len : readingEnd);
    while (*bodyText == ' ') bodyText++;
    if (strncmp(bodyText, kBullet, kBulletLen) == 0) {
      bodyText += kBulletLen;
      while (*bodyText == ' ') bodyText++;
    }
    // The separating space, when something precedes the body; none at the start of row 0.
    if (emitted && *bodyText != '\0') {
      StyledSpan space;
      space.text = " ";
      wrapper.onSpan(space);
    }
    StyledSpan body;
    body.text = bodyText;
    wrapper.onSpan(body);
  } else {
    StyledSpan span;
    span.text = buf;
    wrapper.onSpan(span);
  }
  wrapper.finish();
  // An OOM inside the wrap stops it early, so the rows collected so far are a prefix of the
  // gloss rather than the whole of it. Report that the same way a row-cap cut does: the box has
  // no space for a message, but the ellipsis below at least marks the text as incomplete.
  if (wrapper.oom()) out.truncated = true;

  if (out.truncated && out.rowCount > 0) {
    const int last = out.rowCount - 1;
    appendEllipsis(out.rows[last]);
    // The ellipsis can shorten the row it lands on. Left unclamped, the bold range would point
    // past the terminator and the draw would split the row outside its own string.
    const size_t len = strlen(out.rows[last]);
    if (out.boldStart[last] >= len) {
      out.boldStart[last] = 0;
      out.boldLen[last] = 0;
    } else if (out.boldStart[last] + out.boldLen[last] > len) {
      out.boldLen[last] = static_cast<uint8_t>(len - out.boldStart[last]);
    }
  }
  // A reading the caller draws in the cell is content even when no definition text follows it.
  out.found = out.rowCount > 0 || (reading.found && opts.omitReading);
}

bool planBand(const char* token, const bool japanese, const char* reading, BandPlan& out) {
  out = BandPlan{};
  if (token == nullptr || *token == '\0') return false;
  const auto takesSyllable = [japanese](const uint32_t cp) { return !(japanese && cp >= 0x3041 && cp <= 0x30FF); };
  // One codepoint per iteration, decoded before anything is asked of it: a decode inside a
  // short-circuited condition once left the cursor in place and hung the render task.
  for (const auto* p = reinterpret_cast<const unsigned char*>(token); *p != '\0';) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (takesSyllable(cp)) out.kanjiTotal++;
    if (out.count < BandPlan::kMaxChars) {
      out.cps[out.count++] = cp;
    } else {
      out.more = true;
    }
  }
  if (out.count == 0) return false;

  if (reading == nullptr || *reading == '\0') return true;
  out.syllables = 1;
  for (const char* c = reading; *c != '\0'; c++) out.syllables += *c == ' ' ? 1 : 0;
  out.paired = out.syllables == out.kanjiTotal;
  if (!out.paired) return true;
  const char* syl = reading;
  for (int i = 0; i < out.count && *syl != '\0'; i++) {
    if (!takesSyllable(out.cps[i])) continue;
    const char* end = strchr(syl, ' ');
    const size_t len = end != nullptr ? static_cast<size_t>(end - syl) : strlen(syl);
    const size_t start = static_cast<size_t>(syl - reading);
    if (start > 255 || len > 255) break;
    out.sylStart[i] = static_cast<uint8_t>(start);
    out.sylLen[i] = static_cast<uint8_t>(len);
    syl = end != nullptr ? end + 1 : syl + len;
  }
  return true;
}

namespace {
// Lowercase of a capital Latin letter pinyin can start with (A-Z, Latin-1, Latin Extended-A/B
// tone-marked vowels); the codepoint itself otherwise. Same UTF-8 length either way.
uint32_t pinyinLower(const uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z') return cp + 0x20;
  if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 0x20;
  if (cp >= 0x100 && cp <= 0x17F && (cp % 2) == 0) return cp + 1;
  if (cp >= 0x1CD && cp <= 0x1DB && (cp % 2) == 1) return cp + 1;
  return cp;
}

// Tone of a lowercase tone-marked vowel, 0 for any other codepoint.
int pinyinMarkTone(const uint32_t cp) {
  static constexpr uint32_t kMarks[][4] = {
      {0x101, 0xE1, 0x1CE, 0xE0}, {0x113, 0xE9, 0x11B, 0xE8}, {0x12B, 0xED, 0x1D0, 0xEC},
      {0x14D, 0xF3, 0x1D2, 0xF2}, {0x16B, 0xFA, 0x1D4, 0xF9}, {0x1D6, 0x1D8, 0x1DA, 0x1DC},
  };
  for (const auto& vowel : kMarks) {
    for (int t = 0; t < 4; t++) {
      if (vowel[t] == cp) return t + 1;
    }
  }
  return 0;
}
}  // namespace

bool normalizeCellPinyin(char* buf, const size_t cap) {
  if (buf == nullptr || cap == 0) return false;
  char out[128];
  const size_t limit = std::min(cap, sizeof(out));
  size_t o = 0;
  const auto* p = reinterpret_cast<const unsigned char*>(buf);
  while (*p != '\0') {
    if (*p == ' ') {
      if (o + 1 >= limit) return false;
      out[o++] = ' ';
      p++;
      continue;
    }
    // One syllable: up to the next space.
    bool letters = false;
    bool digit = false;
    int tone = 0;
    while (*p != '\0' && *p != ' ') {
      const uint32_t cp = pinyinLower(utf8NextCodepoint(&p));
      if (cp == 0) break;
      const bool isDigit = cp >= '0' && cp <= '9';
      digit = isDigit;  // whether the syllable ENDS on a digit
      letters = letters || (!isDigit && (cp >= 'a' || pinyinMarkTone(cp) != 0) && cp != 0xB7);
      if (tone == 0) tone = pinyinMarkTone(cp);
      char enc[4];
      const int n = utf8EncodeCodepoint(cp, enc);
      if (o + static_cast<size_t>(n) >= limit) return false;
      memcpy(out + o, enc, static_cast<size_t>(n));
      o += static_cast<size_t>(n);
    }
    if (letters && !digit) {
      if (o + 1 >= limit) return false;
      out[o++] = static_cast<char>('0' + (tone == 0 ? 5 : tone));
    }
  }
  out[o] = '\0';
  memcpy(buf, out, o + 1);
  return true;
}

}  // namespace DictGloss
