#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

// Saved page translations are anchored to text, not to pages: a spine item plus a range of
// visible-text offsets (Section/VerticalSection::getVisibleTextOffsetForPage). Pages move with
// font, spacing, orientation and vertical/horizontal layout; the offsets do not.
namespace page_translation {

// The range's end when the page was a chapter's last.
constexpr uint32_t END_OF_CHAPTER = UINT32_MAX;
constexpr unsigned FORMAT_VERSION = 1;

struct Entry {
  uint16_t spine = 0;
  uint32_t a = 0;           // first offset of the translated text
  uint32_t b = 0;           // one past its last (the next page's first)
  bool incomplete = false;  // the reply was cut off or skipped sentences
};

enum class Coverage : uint8_t { None = 0, Partial = 1, Full = 2 };

inline bool sortsBefore(const Entry& e, const uint16_t spine, const uint32_t a) {
  return e.spine < spine || (e.spine == spine && e.a < a);
}

inline bool overlaps(const Entry& e, const uint16_t spine, const uint32_t a, const uint32_t b) {
  return e.spine == spine && e.a < b && a < e.b;
}

// Where an entry starting at (spine, a) goes in a list sorted by (spine, a).
inline size_t insertPos(const std::vector<Entry>& entries, const uint16_t spine, const uint32_t a) {
  size_t i = 0;
  while (i < entries.size() && sortsBefore(entries[i], spine, a)) i++;
  return i;
}

// How much of [a, b) the saved entries cover. `entries` must be sorted by (spine, a).
inline Coverage coverage(const std::vector<Entry>& entries, const uint16_t spine, const uint32_t a, uint32_t b) {
  if (b <= a) b = a + 1;
  uint32_t reach = a;
  bool any = false;
  for (const Entry& e : entries) {
    if (!overlaps(e, spine, a, b)) continue;
    any = true;
    if (e.a <= reach && e.b > reach) reach = e.b;
  }
  if (!any) return Coverage::None;
  return reach >= b ? Coverage::Full : Coverage::Partial;
}

// Whether any saved entry on [a, b) is an incomplete translation.
inline bool anyIncomplete(const std::vector<Entry>& entries, const uint16_t spine, const uint32_t a, uint32_t b) {
  if (b <= a) b = a + 1;
  return std::any_of(entries.begin(), entries.end(),
                     [&](const Entry& e) { return e.incomplete && overlaps(e, spine, a, b); });
}

// The hidden line under each entry's heading in <book>.translations.md. `savedAt` (epoch seconds,
// 0 = clock not set) and `model` say when and by what it was translated; `more` holds further
// " key=value" fields.
inline int formatHeader(char* out, const size_t size, const Entry& e, const uint32_t savedAt = 0,
                        const char* model = nullptr, const char* more = "") {
  char when[24] = "";
  if (savedAt != 0) snprintf(when, sizeof(when), " t=%lu", static_cast<unsigned long>(savedAt));
  char by[48] = "";
  if (model && *model) snprintf(by, sizeof(by), " m=%.40s", model);
  char extra[72];
  snprintf(extra, sizeof(extra), "%s%s", when, by);
  return snprintf(out, size, "<!-- xl v=%u s=%u a=%lu b=%lu lang=en%s%s%s -->", FORMAT_VERSION,
                  static_cast<unsigned>(e.spine), static_cast<unsigned long>(e.a), static_cast<unsigned long>(e.b),
                  e.incomplete ? " inc=1" : "", extra, more ? more : "");
}

// When and by which model a header's translation was made; zero / empty when not recorded.
inline void parseHeaderInfo(const char* line, uint32_t& savedAt, char* model, const size_t modelSize) {
  savedAt = 0;
  if (modelSize > 0) model[0] = '\0';
  if (const char* t = strstr(line, " t=")) {
    unsigned long v = 0;
    if (sscanf(t, " t=%lu", &v) == 1 && v <= UINT32_MAX) savedAt = static_cast<uint32_t>(v);
  }
  if (const char* m = strstr(line, " m=")) {
    m += 3;
    size_t n = 0;
    while (m[n] != '\0' && m[n] != ' ' && n + 1 < modelSize) {
      model[n] = m[n];
      n++;
    }
    if (modelSize > 0) model[n] = '\0';
  }
}

// `line` must be null-terminated. False for any other line or an unknown version.
inline bool parseHeader(const char* line, Entry& out) {
  static constexpr char kPrefix[] = "<!-- xl ";
  if (strncmp(line, kPrefix, sizeof(kPrefix) - 1) != 0) return false;
  unsigned version = 0;
  unsigned spine = 0;
  unsigned long a = 0;
  unsigned long b = 0;
  if (sscanf(line, "<!-- xl v=%u s=%u a=%lu b=%lu", &version, &spine, &a, &b) != 4) return false;
  if (version != FORMAT_VERSION || spine > UINT16_MAX || a > UINT32_MAX || b > UINT32_MAX || b <= a) return false;
  out.spine = static_cast<uint16_t>(spine);
  out.a = static_cast<uint32_t>(a);
  out.b = static_cast<uint32_t>(b);
  out.incomplete = strstr(line, " inc=1") != nullptr;
  return true;
}

namespace detail {
// Decodes one UTF-8 codepoint at s[i], advancing i; malformed bytes come back as themselves.
inline uint32_t nextCodepoint(const std::string_view s, size_t& i) {
  const auto b0 = static_cast<unsigned char>(s[i++]);
  int extra = b0 >= 0xF0 ? 3 : b0 >= 0xE0 ? 2 : b0 >= 0xC0 ? 1 : 0;
  uint32_t cp = extra == 3 ? (b0 & 0x07) : extra == 2 ? (b0 & 0x0F) : extra == 1 ? (b0 & 0x1F) : b0;
  while (extra-- > 0 && i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
    cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
  }
  return cp;
}

inline bool endsSentence(const uint32_t cp) {
  return cp == '.' || cp == '!' || cp == '?' || cp == 0x3002 /* 。 */ || cp == 0xFF01 /* ！ */ ||
         cp == 0xFF1F /* ？ */ || cp == 0xFF0E /* ． */ || cp == 0x2026 /* … */;
}

// Letters, digits and ideographs; not spaces, punctuation or quotes.
inline bool isWordChar(const uint32_t cp) {
  if (cp < 0x80) return (cp >= '0' && cp <= '9') || ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z');
  if (cp >= 0x2000 && cp <= 0x206F) return false;  // general punctuation: quotes, dashes, …
  if (cp >= 0x3000 && cp <= 0x303F) return false;  // CJK punctuation
  if (cp >= 0xFE30 && cp <= 0xFE4F) return false;  // vertical forms
  if (cp >= 0xFF00 && cp <= 0xFF0F) return false;  // fullwidth punctuation
  if (cp >= 0xFF1A && cp <= 0xFF20) return false;
  return true;
}
}  // namespace detail

// Sentences in a page's source: runs of words ended by sentence punctuation or a line end. A
// fragment cut at either page edge counts as one, as the model numbers it.
inline unsigned countSourceSentences(const std::string_view text) {
  unsigned count = 0;
  bool inSentence = false;
  size_t i = 0;
  while (i < text.size()) {
    const uint32_t cp = detail::nextCodepoint(text, i);
    if (cp == '\n' || detail::endsSentence(cp)) {
      if (inSentence) count++;
      inSentence = false;
    } else if (detail::isWordChar(cp)) {
      inSentence = true;
    }
  }
  return count + (inSentence ? 1 : 0);
}

namespace detail {
// The most sentences one translated line may stand for ("2-9.").
constexpr unsigned kMaxMergedSentences = 8;

// The sentence number a line starts with: "N.", "N)", "[N]" or "[N]." after spaces and '*'. Two
// sentences the translator could only render as one come as a range, "N-M." (hyphen or en dash):
// `last` is then M, else N. `end` is set past the number and its punctuation.
inline bool lineNumber(const std::string_view text, size_t i, unsigned& n, size_t& end, unsigned* last = nullptr) {
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '*')) i++;
  const bool bracket = i < text.size() && text[i] == '[';
  if (bracket) i++;
  const auto number = [&](unsigned& value) {
    value = 0;
    size_t digits = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 4) {
      value = value * 10 + (text[i++] - '0');
      digits++;
    }
    return digits > 0;
  };
  if (!number(n) || i >= text.size()) return false;
  unsigned to = n;
  {
    size_t dash = 0;
    if (text[i] == '-') dash = 1;
    if (text.substr(i, 3) == "\xE2\x80\x93") dash = 3;  // en dash
    if (dash > 0) {
      const size_t at = i;
      i += dash;
      unsigned m = 0;
      if (number(m) && m > n && m - n < kMaxMergedSentences && i < text.size()) {
        to = m;
      } else {
        i = at;
      }
    }
  }
  if (last) *last = to;
  if (bracket) {
    if (text[i] != ']') return false;
    i++;
    if (i < text.size() && (text[i] == '.' || text[i] == ')' || text[i] == ':')) i++;
  } else if (text[i] == '.' || text[i] == ')') {
    i++;
  } else {
    return false;
  }
  end = i;
  return true;
}
}  // namespace detail

// The highest sentence number a line of the translation starts with (the prompt numbers them).
inline unsigned maxSentenceNumber(const std::string_view text) {
  unsigned best = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    unsigned n = 0;
    size_t end = 0;
    unsigned last = 0;
    if (detail::lineNumber(text, pos, n, end, &last)) best = std::max(best, last);
    const size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return best;
}

// How many of the numbers 1..count no line of the translation starts with ("2-3." covers both).
inline unsigned missingNumbers(const std::string_view text, const unsigned count) {
  if (count == 0) return 0;
  std::vector<bool> seen(count + 1, false);
  size_t pos = 0;
  while (pos < text.size()) {
    unsigned n = 0;
    size_t end = 0;
    unsigned last = 0;
    if (detail::lineNumber(text, pos, n, end, &last)) {
      for (unsigned k = std::max(n, 1u); k <= std::min(last, count); k++) seen[k] = true;
    }
    const size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  unsigned missing = 0;
  for (unsigned n = 1; n <= count; n++) missing += seen[n] ? 0 : 1;
  return missing;
}

// Rewrites a "[N]" / "[N]." line start (the source's marks, copied by the model) as "N.", and a
// "[N-M]" or en-dash range as "N-M.".
inline std::string normalizeNumbering(const std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    unsigned n = 0;
    size_t end = 0;
    size_t lead = pos;
    while (lead < nl && (text[lead] == ' ' || text[lead] == '\t' || text[lead] == '*')) lead++;
    unsigned last = 0;
    const bool numbered = lead < nl && detail::lineNumber(text.substr(0, nl), pos, n, end, &last);
    size_t digitsEnd = lead;
    while (digitsEnd < nl && text[digitsEnd] >= '0' && text[digitsEnd] <= '9') digitsEnd++;
    const bool enDashRange = numbered && last != n && digitsEnd < nl && text[digitsEnd] != '-';
    if (numbered && (text[lead] == '[' || enDashRange)) {
      out.append(text, pos, lead - pos);
      char num[24];
      if (last != n) {
        snprintf(num, sizeof(num), "%u-%u.", n, last);
      } else {
        snprintf(num, sizeof(num), "%u.", n);
      }
      out += num;
      if (end < nl && text[end] != ' ') out += ' ';
      out.append(text, end, nl - end);
    } else {
      out.append(text, pos, nl - pos);
    }
    if (nl < text.size()) out += '\n';
    pos = nl + 1;
  }
  return out;
}

// The numbered lines of a translation, in order, each as "N. text" with its number stripped.
inline std::vector<std::string_view> numberedLineTexts(const std::string_view text) {
  std::vector<std::string_view> out;
  size_t start = 0;
  while (start <= text.size()) {
    size_t eol = text.find('\n', start);
    if (eol == std::string_view::npos) eol = text.size();
    unsigned n = 0;
    size_t end = 0;
    if (detail::lineNumber(text.substr(0, eol), start, n, end)) {
      std::string_view rest = text.substr(end, eol - end);
      while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
      out.push_back(rest);
    }
    start = eol + 1;
  }
  return out;
}

// Gives the numbered lines of `text`, in order, the source sentences each covers ("3", "6-7"),
// as an alignment reply listed them. False, text untouched, unless there is one label per
// numbered line, each parses, and they run strictly forward within 1..total.
inline bool relabelLines(std::string& text, const std::vector<std::string>& labels, const unsigned total) {
  const auto lines = numberedLineTexts(text);
  if (lines.empty() || lines.size() != labels.size()) return false;
  std::vector<unsigned> first(labels.size()), last(labels.size());
  unsigned previous = 0;
  for (size_t k = 0; k < labels.size(); k++) {
    std::string label = labels[k];
    while (!label.empty() && label.back() == ' ') label.pop_back();
    label += '.';
    size_t end = 0;
    if (!detail::lineNumber(label, 0, first[k], end, &last[k]) || end != label.size()) return false;
    if (first[k] <= previous || last[k] > total) return false;
    previous = last[k];
  }
  std::string out;
  out.reserve(text.size() + 4 * labels.size());
  for (size_t k = 0; k < lines.size(); k++) {
    char num[24];
    if (first[k] == last[k]) {
      snprintf(num, sizeof(num), "%u. ", first[k]);
    } else {
      snprintf(num, sizeof(num), "%u-%u. ", first[k], last[k]);
    }
    if (!out.empty()) out += '\n';
    out += num;
    out.append(lines[k]);
  }
  text = std::move(out);
  return true;
}

namespace detail {
inline void appendUtf8(std::string& out, const uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

inline bool hex4(const std::string_view s, const size_t at, uint32_t& v) {
  if (at + 4 > s.size()) return false;
  v = 0;
  for (size_t k = at; k < at + 4; k++) {
    const char c = s[k];
    const int d = c >= '0' && c <= '9'   ? c - '0'
                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                         : -1;
    if (d < 0) return false;
    v = v * 16 + static_cast<uint32_t>(d);
  }
  return true;
}
}  // namespace detail

// The strings of a JSON array reply, ["...", "..."], kept up to where a cut-off reply stops: a
// string left unterminated is dropped. False when the text is not a JSON array at all.
inline bool jsonStringArray(const std::string_view text, std::vector<std::string>& out) {
  out.clear();
  size_t i = text.find_first_not_of(" \t\r\n");
  // A reply fenced as ```json ... ``` despite the JSON mime type.
  if (i != std::string_view::npos && text.substr(i, 3) == "```") {
    i = text.find('\n', i);
    if (i != std::string_view::npos) i = text.find_first_not_of(" \t\r\n", i);
  }
  if (i == std::string_view::npos || text[i] != '[') return false;
  i++;
  while (i < text.size()) {
    while (i < text.size() &&
           (text[i] == ' ' || text[i] == ',' || text[i] == '\n' || text[i] == '\r' || text[i] == '\t'))
      i++;
    if (i >= text.size() || text[i] == ']') break;
    if (text[i] != '"') return !out.empty();  // not a string array past this point; keep what was read
    i++;
    std::string s;
    bool closed = false;
    while (i < text.size()) {
      const char c = text[i++];
      if (c == '"') {
        closed = true;
        break;
      }
      if (c != '\\') {
        s += c;
        continue;
      }
      if (i >= text.size()) break;
      const char e = text[i++];
      switch (e) {
        case 'n':
          s += '\n';
          break;
        case 't':
          s += '\t';
          break;
        case 'r':
          s += '\r';
          break;
        case 'b':
        case 'f':
          break;
        case 'u': {
          uint32_t cp = 0;
          if (!detail::hex4(text, i, cp)) return true;
          i += 4;
          uint32_t low = 0;
          if (cp >= 0xD800 && cp < 0xDC00 && text.substr(i, 2) == "\\u" && detail::hex4(text, i + 2, low) &&
              low >= 0xDC00 && low < 0xE000) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            i += 6;
          }
          detail::appendUtf8(s, cp);
          break;
        }
        default:
          s += e;  // \" \\ \/
      }
    }
    if (!closed) break;
    out.push_back(std::move(s));
  }
  return true;
}

// One translation per sentence (the JSON reply, in source order) as "N. text" lines, the form
// every other reader of a translation takes. An empty entry gets no line, so missingNumbers still
// sees that sentence as untranslated. Line breaks inside an entry become spaces; a number the
// model put in front anyway ("3. ", "[3] ") is dropped.
inline std::string numberedLines(const std::vector<std::string>& sentences) {
  std::string out;
  for (size_t k = 0; k < sentences.size(); k++) {
    std::string_view text = sentences[k];
    unsigned n = 0;
    size_t end = 0;
    if (detail::lineNumber(text, 0, n, end) && n == k + 1) text.remove_prefix(end);
    std::string line;
    line.reserve(text.size());
    for (const char c : text) line += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    const size_t first = line.find_first_not_of(' ');
    if (first == std::string::npos) continue;
    const size_t last = line.find_last_not_of(' ');
    if (!out.empty()) out += '\n';
    char num[12];
    snprintf(num, sizeof(num), "%u. ", static_cast<unsigned>(k + 1));
    out += num;
    out.append(line, first, last - first + 1);
  }
  return out;
}

// The translation as a Markdown ordered list that keeps every line's sentence number, on the
// device and in any CommonMark viewer. A merged "N-M." line becomes item N; where the numbering
// then jumps (after a merge or a gap), a blank line and the other delimiter ("." <-> ")") start a
// new list at the written number, since one list numbers its items 1, 2, 3 from its first.
// Idempotent, so a saved entry read back and written again keeps its shape.
inline std::string listNumbering(const std::string_view text) {
  std::string out;
  out.reserve(text.size() + 16);
  unsigned expected = 0;  // the number the current list gives its next item; 0 before the first
  char delimiter = '.';
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    unsigned n = 0;
    size_t end = 0;
    if (detail::lineNumber(text.substr(0, nl), pos, n, end)) {
      if (expected != 0 && n != expected) {
        delimiter = delimiter == '.' ? ')' : '.';
        if (!out.empty() && !(out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')) {
          out += '\n';
        }
      }
      size_t textStart = end;
      while (textStart < nl && text[textStart] == ' ') textStart++;
      char num[16];
      snprintf(num, sizeof(num), "%u%c ", n, delimiter);
      out += num;
      out.append(text, textStart, nl - textStart);
      expected = n + 1;  // what the list shows next, whatever this line covered
    } else {
      out.append(text, pos, nl - pos);
    }
    if (nl < text.size()) out += '\n';
    pos = nl + 1;
  }
  return out;
}

inline std::string squeezeSpaces(const std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c != ' ' && c != '\n' && c != '\r' && c != '\t') out += c;
  }
  return out;
}

// The text without its furigana: <ruby>base<rt>reading</rt></ruby> keeps only the base.
inline std::string stripRuby(const std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    const std::string_view r = text.substr(i);
    if (r.substr(0, 6) == "<ruby>") {
      i += 6;
    } else if (r.substr(0, 7) == "</ruby>") {
      i += 7;
    } else if (r.substr(0, 4) == "<rt>" || r.substr(0, 4) == "<rp>") {
      const char close[] = {'<', '/', 'r', r[2], '>', '\0'};
      const size_t end = text.find(close, i);
      if (end == std::string_view::npos) {
        out += text[i++];
      } else {
        i = end + 5;
      }
    } else {
      out += text[i++];
    }
  }
  return out;
}

// Whether saved text and the page's text are the same text: the start of either lies inside the
// other (a saved piece may begin before the page or partway down it). Whitespace is skipped:
// horizontal pages join words with guessed spaces, vertical pages with none.
inline bool textMatches(const std::string_view saved, const std::string_view page) {
  // Short: a piece that starts partway down the page may share only the page's last lines.
  static constexpr size_t kKeyBytes = 24;
  const std::string s = squeezeSpaces(saved);
  const std::string p = squeezeSpaces(page);
  if (s.empty() || p.empty()) return false;
  if (s.find(std::string_view(p).substr(0, kKeyBytes)) != std::string::npos) return true;
  return p.find(std::string_view(s).substr(0, kKeyBytes)) != std::string::npos;
}

}  // namespace page_translation
