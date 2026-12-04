#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

#include "util/PageTranslationIndex.h"

// How one saved page translation is written to <book>.translations.md, read like a bilingual
// book: the original on a page of its own, its English on the next. Everything that is not the
// book's own text is marked lang="en", so the reader's other-language size applies to it.
namespace page_translation {

struct EntryData {
  Entry range;
  uint32_t savedAt = 0;  // epoch seconds; 0 = the clock was not set
  std::string model;
  std::string chapter;
  uint16_t page = 0;  // 1-based, in the layout it was translated in
  uint16_t pageCount = 0;
  uint8_t percent = 0;  // through the book
  bool vertical = false;
  bool numbered = false;  // the original's sentences carry the numbers the translation uses
  std::string original;   // plain text, '\n' between paragraphs
  std::string translated;
  std::vector<std::string> images;  // the page's images, relative to the Markdown's folder
};

namespace detail {
inline bool opensQuote(const uint32_t cp) {
  return cp == '"' || cp == '\'' || cp == '(' || cp == '[' || cp == 0x201C /* “ */ || cp == 0x2018 /* ‘ */ ||
         cp == 0x300C /* 「 */ || cp == 0x300E /* 『 */ || cp == 0xFF08 /* （ */ || cp == 0x300A /* 《 */ ||
         cp == 0x3008 /* 〈 */ || cp == 0x3010 /* 【 */ || cp == 0xFE41 || cp == 0xFE43;
}

inline void appendNumber(std::string& out, const unsigned n) {
  char digits[12];
  snprintf(digits, sizeof(digits), "%u", n);
  out += digits;
}

inline std::string_view trimView(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

inline bool startsWith(const std::string_view s, const std::string_view prefix) {
  return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

// Lines and line breaks of a header field value go to spaces.
inline void appendOneLine(std::string& out, const std::string_view s) {
  for (const char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
}

// A field " key=value" of a header line; false when absent.
inline bool headerField(const char* line, const char* key, unsigned long& value) {
  char probe[12];
  snprintf(probe, sizeof(probe), " %s=", key);
  const char* at = strstr(line, probe);
  return at && sscanf(at + strlen(probe), "%lu", &value) == 1;
}
}  // namespace detail

// Marks the start of each sentence with open + its number + close, by the same rule
// countSourceSentences counts them, so the n-th mark is sentence n. A mark goes in front of the
// opening quotes the sentence begins with.
namespace detail {
// ① .. ㊿ for 1..50 (three Unicode runs); 0 past them.
inline uint32_t circledNumber(const unsigned n) {
  if (n >= 1 && n <= 20) return 0x2460 + (n - 1);
  if (n >= 21 && n <= 35) return 0x3251 + (n - 21);
  if (n >= 36 && n <= 50) return 0x32B1 + (n - 36);
  return 0;
}
inline void appendUtf8(std::string& out, const uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}
inline bool isCircledNumber(const uint32_t cp) {
  return (cp >= 0x2460 && cp <= 0x2473) || (cp >= 0x3251 && cp <= 0x325F) || (cp >= 0x32B1 && cp <= 0x32BF);
}
}  // namespace detail

// `circled`: the number is written ① .. ㊿ (plain digits past 50) between `open` and `close`.
inline std::string numberSentences(const std::string_view text, const std::string_view open,
                                   const std::string_view close, unsigned* count = nullptr,
                                   const bool circled = false) {
  std::string out;
  out.reserve(text.size() + text.size() / 6 + 16);
  unsigned n = 0;
  bool inSentence = false;
  size_t quoteStart = std::string::npos;  // where in `out` a run of opening quotes began
  size_t i = 0;
  while (i < text.size()) {
    // Furigana markup goes through as it is: a reading is not text of its own, and a mark that
    // starts a sentence goes before <ruby>, not inside its base.
    if (text[i] == '<') {
      const std::string_view r = text.substr(i);
      size_t end = std::string_view::npos;
      if (r.substr(0, 4) == "<rt>" || r.substr(0, 4) == "<rp>") {
        const char close[] = {'<', '/', 'r', r[2], '>', '\0'};
        end = text.find(close, i);
        if (end != std::string_view::npos) end += 5;
      } else if (r.substr(0, 6) == "<ruby>" || r.substr(0, 7) == "</ruby>") {
        end = text.find('>', i) + 1;
      }
      if (end != std::string_view::npos) {
        if (!inSentence && r[1] != '/' && r[1] == 'r' && r[2] == 'u' && quoteStart == std::string::npos) {
          quoteStart = out.size();
        }
        out.append(text, i, end - i);
        i = end;
        continue;
      }
    }
    const size_t from = i;
    const uint32_t cp = detail::nextCodepoint(text, i);
    if (cp == '\n' || detail::endsSentence(cp)) {
      inSentence = false;
      quoteStart = std::string::npos;
    } else if (detail::isWordChar(cp)) {
      if (!inSentence) {
        std::string mark(open);
        ++n;
        const uint32_t ring = circled ? detail::circledNumber(n) : 0;
        if (ring != 0) {
          detail::appendUtf8(mark, ring);
        } else {
          detail::appendNumber(mark, n);
        }
        mark += close;
        out.insert(quoteStart != std::string::npos ? quoteStart : out.size(), mark);
        inSentence = true;
      }
      quoteStart = std::string::npos;
    } else if (!inSentence && detail::opensQuote(cp)) {
      if (quoteStart == std::string::npos) quoteStart = out.size();
    } else {
      quoteStart = std::string::npos;
    }
    out.append(text, from, i - from);
  }
  if (count) *count = n;
  return out;
}

// Drops the sentence marks numberSentences put in a saved original: "<sup><b>③</b></sup>", or
// "<sup…><b>[N]</b></sup>" / "<b…>[N]</b>" / "<sup…>N</sup>" as earlier entries have them.
inline std::string stripSentenceMarks(const std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '<') {
      const std::string_view r = text.substr(i);
      const bool sup = detail::startsWith(r, "<sup");
      const bool bold = detail::startsWith(r, "<b>") || detail::startsWith(r, "<b ");
      if (sup || bold) {
        const std::string_view close = sup ? "</sup>" : "</b>";
        const size_t gt = text.find('>', i);
        const size_t end = gt == std::string_view::npos ? gt : text.find(close, gt);
        size_t from = gt + 1;
        size_t to = end;
        if (sup && end != std::string_view::npos && detail::startsWith(text.substr(from, to - from), "<b>") &&
            to >= from + 7 && text.substr(to - 4, 4) == "</b>") {
          from += 3;
          to -= 4;
        }
        if (end != std::string_view::npos && to > from + 1 && text[from] == '[' && text[to - 1] == ']') {
          from++;
          to--;
        }
        bool digits = end != std::string_view::npos && to > from;
        if (digits && to - from == 3) {
          size_t at = from;
          const uint32_t cp = detail::nextCodepoint(text, at);
          if (at == to && detail::isCircledNumber(cp)) {
            i = end + close.size();
            continue;
          }
        }
        for (size_t k = from; digits && k < to; k++) digits = text[k] >= '0' && text[k] <= '9';
        if (digits) {
          i = end + close.size();
          continue;
        }
      }
    }
    out += text[i++];
  }
  return out;
}

// The page's first words, for its contents entry: Markdown punctuation left out, about 15 CJK
// characters or 30 Latin ones.
inline std::string headingSnippet(const std::string_view original) {
  std::string out;
  unsigned width = 0;
  bool space = false;
  size_t i = 0;
  while (i < original.size() && width < 30) {
    const size_t from = i;
    const uint32_t cp = detail::nextCodepoint(original, i);
    if (cp == ' ' || cp == '\n' || cp == '\t' || cp == '\r') {
      space = !out.empty();
      continue;
    }
    if (cp < 0x80 && strchr("#*_`<>[]|\\~", static_cast<int>(cp))) continue;
    if (space) out += ' ', width++;
    space = false;
    out.append(original, from, i - from);
    width += cp >= 0x2E80 ? 2 : 1;
  }
  if (i < original.size()) out += "…";
  return out;
}

// A guess at the original's language from its script, for a book that names none.
inline const char* guessLanguage(const std::string_view text) {
  bool han = false;
  size_t i = 0;
  while (i < text.size()) {
    const uint32_t cp = detail::nextCodepoint(text, i);
    if (cp >= 0x3040 && cp <= 0x30FF) return "ja";  // kana
    if (cp >= 0xAC00 && cp <= 0xD7AF) return "ko";
    if (cp >= 0x4E00 && cp <= 0x9FFF) han = true;
  }
  return han ? "zh" : "";
}

inline std::string formatSavedAt(const uint32_t savedAt) {
  if (savedAt == 0) return {};
  const time_t t = static_cast<time_t>(savedAt);
  tm local{};
  localtime_r(&t, &local);
  char when[24];
  strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
  return when;
}

// A front-matter line naming this preamble's version: a file without it is rewritten whole.
constexpr char PREAMBLE_MARK[] = "xl-format: 8";

// The file's start: front matter naming the book and its language (the reader takes the
// language from it, which makes English the other language), then a title page.
inline std::string renderPreamble(const std::string_view title, const std::string_view author,
                                  const std::string_view lang) {
  const auto quoted = [](std::string& out, const std::string_view s) {
    out += '"';
    for (const char c : s) out += (c == '"') ? '\'' : (c == '\n' || c == '\r') ? ' ' : c;
    out += '"';
  };
  // The library lists it by the book's title with a tag, so it sorts beside the book.
  std::string tagged(title);
  tagged += " (Translation)";
  std::string s = "---\ntitle: ";
  quoted(s, tagged);
  if (!author.empty()) {
    s += "\nauthor: ";
    quoted(s, author);
  }
  if (!lang.empty()) {
    s += "\nlanguage: ";
    s.append(lang);
  }
  s += "\nheading-size: text\n";
  s += PREAMBLE_MARK;
  s += "\n---\n\n# ";
  detail::appendOneLine(s, title);
  s += "\n\n";
  if (!author.empty()) {
    detail::appendOneLine(s, author);
    s += "\n\n";
  }
  s += "<div lang=\"en\">\n\n*Page translations*\n\n</div>\n";
  return s;
}

// One entry. It starts with a newline so it always begins a line. `chapterHeading` puts the
// chapter's "##" heading (a contents entry) in front of it.
inline std::string renderEntry(const EntryData& d, const bool chapterHeading, const std::string_view lang) {
  std::string s;
  s.reserve(d.original.size() + d.original.size() / 4 + d.translated.size() + 512);
  s += '\n';
  s += "<div";
  if (!lang.empty()) {
    s += " lang=\"";
    s.append(lang);
    s += '"';
  }
  s += " style=\"break-before:page\">\n\n";
  // Inside the page break, so the chapter's heading opens its first page instead of a page of
  // its own.
  if (chapterHeading) {
    s += "## ";
    detail::appendOneLine(s, d.chapter.empty() ? std::string_view("—") : std::string_view(d.chapter));
    s += "\n\n";
  }
  // The page's pictures under the chapter heading, like the book's chapter title page; the
  // page heading and the original follow on the next page.
  for (const std::string& image : d.images) {
    s += "![](<";
    detail::appendOneLine(s, image);
    s += ">)\n\n";
  }
  if (!d.images.empty()) s += "<div style=\"break-before:page\">\n\n";
  s += "### ";
  char pct[8];
  snprintf(pct, sizeof(pct), "%u%%", static_cast<unsigned>(d.percent));
  s += pct;
  const std::string snippet = headingSnippet(stripRuby(d.original));
  if (!snippet.empty()) {
    s += " · ";
    s += snippet;
  }
  s += '\n';
  char more[64];
  snprintf(more, sizeof(more), " p=%u/%u pct=%u lay=%c%s", static_cast<unsigned>(d.page),
           static_cast<unsigned>(d.pageCount), static_cast<unsigned>(d.percent), d.vertical ? 'v' : 'h',
           d.numbered ? " n=1" : "");
  char header[224];
  formatHeader(header, sizeof(header), d.range, d.savedAt, d.model.c_str(), more);
  s += header;
  s += "\n\n<div lang=\"en\">\n\n*";
  const std::string when = formatSavedAt(d.savedAt);
  bool first = true;
  const auto part = [&](const std::string_view text) {
    if (text.empty()) return;
    if (!first) s += " · ";
    detail::appendOneLine(s, text);
    first = false;
  };
  part(when);
  part(d.model);
  char where[24] = "";
  if (d.page > 0) snprintf(where, sizeof(where), "p.%u/%u", static_cast<unsigned>(d.page), d.pageCount);
  part(where);
  part(d.vertical ? "vertical" : "horizontal");
  if (d.range.incomplete) part("incomplete");
  s += "*\n\n</div>\n\n";

  // The original, a paragraph per line. A line that would read as Markdown syntax is escaped.
  // Sentence numbers, bold: "③" points at line "3." of the translation. Horizontal layout shrinks
  // the <sup>; vertical sets the circled number upright, where ASCII brackets would turn sideways.
  const std::string body =
      d.numbered ? numberSentences(d.original, "<sup><b>", "</b></sup>", nullptr, /*circled=*/true) : d.original;
  size_t pos = 0;
  while (pos < body.size()) {
    size_t nl = body.find('\n', pos);
    if (nl == std::string::npos) nl = body.size();
    const std::string_view para = detail::trimView(std::string_view(body).substr(pos, nl - pos));
    pos = nl + 1;
    if (para.empty()) continue;
    const char c = para.front();
    size_t digits = 0;
    while (digits < para.size() && para[digits] >= '0' && para[digits] <= '9') digits++;
    const bool numberedLine = digits > 0 && digits < para.size() && (para[digits] == '.' || para[digits] == ')');
    const bool mark =
        detail::startsWith(para, "<sup") || detail::startsWith(para, "<b") || detail::startsWith(para, "<ruby>");
    if (!mark && (strchr("#>-+*=|`~<_[", c) || numberedLine)) {
      if (numberedLine) {
        s.append(para.substr(0, digits));
        s += '\\';
        s.append(para.substr(digits));
      } else {
        s += '\\';
        s.append(para);
      }
    } else {
      s.append(para);
    }
    s += "\n\n";
  }
  if (!d.images.empty()) s += "</div>\n\n";
  s += "</div>\n\n<div lang=\"en\" style=\"break-before:page\">\n\n";
  const std::string translated = normalizeNumbering(d.translated);
  size_t tEnd = translated.size();
  while (tEnd > 0 && (translated[tEnd - 1] == '\n' || translated[tEnd - 1] == '\r' || translated[tEnd - 1] == ' ')) {
    tEnd--;
  }
  s.append(translated, 0, tEnd);
  s += "\n\n</div>\n";
  return s;
}

// Reads an entry's bytes, as renderEntry writes them or in the earlier quoted format. False when
// they hold no hidden header.
inline bool parseEntry(const std::string_view bytes, EntryData& d) {
  d = EntryData{};
  // Find the header; the lines before it are the chapter heading, the opening div, the heading.
  size_t pos = 0;
  size_t headerEnd = std::string_view::npos;
  std::string_view prevLine;
  bool openDivBefore = false;
  int divsBefore = 0;  // divs open at the header: the entry's, and its page-break wrapper
  std::string_view chapterLine;
  const auto appendImage = [&](std::string_view line) {
    std::string_view target = line.substr(4);
    if (!target.empty() && target.back() == ')') target.remove_suffix(1);
    if (target.size() >= 2 && target.front() == '<' && target.back() == '>') target = target.substr(1, target.size() - 2);
    if (!target.empty()) d.images.emplace_back(target);
  };
  while (pos < bytes.size()) {
    size_t nl = bytes.find('\n', pos);
    if (nl == std::string_view::npos) nl = bytes.size();
    const std::string_view line = detail::trimView(bytes.substr(pos, nl - pos));
    pos = nl + 1;
    if (detail::startsWith(line, "<!-- xl ")) {
      const std::string header(line);
      if (!parseHeader(header.c_str(), d.range)) return false;
      char model[48];
      parseHeaderInfo(header.c_str(), d.savedAt, model, sizeof(model));
      d.model = model;
      unsigned long v = 0;
      if (const char* p = strstr(header.c_str(), " p=")) {
        unsigned long page = 0;
        unsigned long count = 0;
        if (sscanf(p, " p=%lu/%lu", &page, &count) == 2) {
          d.page = static_cast<uint16_t>(page);
          d.pageCount = static_cast<uint16_t>(count);
        }
      }
      if (detail::headerField(header.c_str(), "pct", v)) d.percent = static_cast<uint8_t>(v > 100 ? 100 : v);
      d.vertical = strstr(header.c_str(), " lay=v") != nullptr;
      d.numbered = strstr(header.c_str(), " n=1") != nullptr;
      // The earlier format kept the chapter, place and layout in the "## " heading above.
      if (!openDivBefore && detail::startsWith(prevLine, "## ")) {
        const std::string_view h = prevLine.substr(3);
        size_t cut = std::string_view::npos;
        for (size_t at = h.find(" · "); at != std::string_view::npos; at = h.find(" · ", at + 1)) {
          const size_t after = at + std::strlen(" · ");
          if (after < h.size() && h[after] >= '0' && h[after] <= '9') {
            cut = at;
            break;
          }
        }
        d.chapter = std::string(h.substr(0, cut));
        if (cut != std::string_view::npos) {
          const std::string meta(h.substr(cut + std::strlen(" · ")));
          unsigned long percent = 0;
          unsigned long page = 0;
          unsigned long count = 0;
          if (sscanf(meta.c_str(), "%lu%% · p.%lu/%lu", &percent, &page, &count) >= 1) {
            d.percent = static_cast<uint8_t>(percent > 100 ? 100 : percent);
            d.page = static_cast<uint16_t>(page);
            d.pageCount = static_cast<uint16_t>(count);
          }
          d.vertical = meta.find("(vertical)") != std::string::npos;
        }
      } else if (detail::startsWith(chapterLine, "## ")) {
        d.chapter = std::string(chapterLine.substr(3));
      }
      headerEnd = pos;
      break;
    }
    if (detail::startsWith(line, "<div") && line.back() == '>') {
      openDivBefore = true;
      divsBefore++;
    }
    if (line == "</div>" && divsBefore > 0) divsBefore--;
    if (detail::startsWith(line, "## ")) chapterLine = line;
    if (detail::startsWith(line, "![](")) appendImage(line);
    if (!line.empty()) prevLine = line;
  }
  if (headerEnd == std::string_view::npos) return false;

  const auto appendPara = [&](std::string_view text) {
    if (text.size() >= 2 && text[0] == '\\') text.remove_prefix(1);
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') digits++;
    std::string para(text);
    if (digits > 0 && digits + 1 < para.size() && para[digits] == '\\') para.erase(digits, 1);
    if (!d.original.empty()) d.original += '\n';
    d.original += stripSentenceMarks(para);
  };
  const auto finishTranslation = [&](size_t from, size_t to) {
    while (from < to && (bytes[from] == '\n' || bytes[from] == '\r' || bytes[from] == ' ')) from++;
    while (to > from && (bytes[to - 1] == '\n' || bytes[to - 1] == '\r' || bytes[to - 1] == ' ')) to--;
    d.translated = std::string(bytes.substr(from, to - from));
  };

  pos = headerEnd;
  if (openDivBefore) {
    int depth = divsBefore > 0 ? divsBefore : 1;  // inside the original's div (and wrapper)
    // The depth the original's lines sit at: 1, or one more inside its page-break wrapper.
    int contentDepth = depth;
    bool inTranslation = false;
    size_t translationStart = 0;
    while (pos < bytes.size()) {
      size_t nl = bytes.find('\n', pos);
      if (nl == std::string_view::npos) nl = bytes.size();
      const std::string_view line = detail::trimView(bytes.substr(pos, nl - pos));
      const size_t lineStart = pos;
      pos = nl + 1;
      if (detail::startsWith(line, "<div") && line.back() == '>') {
        depth++;
        if (depth == 1 && !inTranslation) {
          inTranslation = true;
          translationStart = pos;
        } else if (!inTranslation && depth == contentDepth + 1 && line.find("break-before") != std::string_view::npos) {
          contentDepth = depth;
        }
        continue;
      }
      if (line == "</div>") {
        if (!inTranslation && depth == contentDepth && contentDepth > 1) contentDepth--;
        depth--;
        if (inTranslation && depth == 0) {
          finishTranslation(translationStart, lineStart);
          return true;
        }
        continue;
      }
      if (inTranslation || depth != contentDepth || line.empty()) continue;
      if (detail::startsWith(line, "![](")) {  // xl-format 7 kept them after the info line
        appendImage(line);
        continue;
      }
      appendPara(line);
    }
    if (inTranslation) finishTranslation(translationStart, bytes.size());
    return true;
  }

  // The earlier format: an italic date line, the original as a "> " quote, then the translation.
  bool inQuote = true;
  bool paragraphBreak = false;
  size_t translationStart = bytes.size();
  while (pos < bytes.size()) {
    size_t nl = bytes.find('\n', pos);
    if (nl == std::string_view::npos) nl = bytes.size();
    const std::string_view line = detail::trimView(bytes.substr(pos, nl - pos));
    const size_t lineStart = pos;
    pos = nl + 1;
    if (!inQuote) continue;
    if (!line.empty() && line[0] == '>') {
      std::string_view text = line.substr(1);
      if (!text.empty() && text[0] == ' ') text.remove_prefix(1);
      if (!text.empty()) {
        if (!d.original.empty()) d.original += paragraphBreak ? "\n" : " ";
        d.original.append(text);
        paragraphBreak = false;
      } else {
        paragraphBreak = true;
      }
    } else if (!line.empty() && d.original.empty() && line[0] == '*') {
      // the italic date/model line
    } else if (!line.empty()) {
      inQuote = false;
      translationStart = lineStart;
    }
  }
  if (translationStart >= bytes.size()) return true;
  size_t tEnd = bytes.size();
  while (tEnd > translationStart && (bytes[tEnd - 1] == '\n' || bytes[tEnd - 1] == '\r' || bytes[tEnd - 1] == ' ')) {
    tEnd--;
  }
  if (tEnd >= translationStart + 3 && bytes.substr(tEnd - 3, 3) == "---") tEnd -= 3;
  finishTranslation(translationStart, tEnd);
  return true;
}

}  // namespace page_translation
