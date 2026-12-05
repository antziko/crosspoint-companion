#include "BookKatakanaWords.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <strings.h>  // strcasecmp

#include <algorithm>
#include <cstring>
#include <new>

#include "util/CjkScript.h"

namespace BookKatakanaWords {

namespace {

constexpr char kListExtension[] = ".katakana";
constexpr char kNamesExtension[] = ".names";
constexpr uint32_t kNakaguro = 0x30FB;  // ・
constexpr uint32_t kChoonpu = 0x30FC;   // ー
constexpr size_t kHeapHeadroom = 8 * 1024;

bool isListLetter(const uint32_t cp) {
  return (cp >= 0x30A1 && cp <= 0x30FA) || cp == kChoonpu || cp == 0x30FD || cp == 0x30FE;
}

// The codepoint at word[i], advancing i; 0 for a malformed sequence.
uint32_t decodeAt(const std::string_view word, size_t& i) {
  const auto c0 = static_cast<unsigned char>(word[i]);
  int extra = 0;
  uint32_t cp = 0;
  if (c0 < 0x80) {
    cp = c0;
  } else if ((c0 & 0xE0) == 0xC0) {
    cp = c0 & 0x1Fu, extra = 1;
  } else if ((c0 & 0xF0) == 0xE0) {
    cp = c0 & 0x0Fu, extra = 2;
  } else if ((c0 & 0xF8) == 0xF0) {
    cp = c0 & 0x07u, extra = 3;
  } else {
    return 0;
  }
  if (i + 1 + extra > word.size()) return 0;
  for (int k = 1; k <= extra; k++) {
    const auto c = static_cast<unsigned char>(word[i + k]);
    if ((c & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (c & 0x3Fu);
  }
  i += 1 + extra;
  return cp;
}

size_t encode(const uint32_t cp, char* out) {
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    return 1;
  }
  if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0 | (cp >> 6));
    out[1] = static_cast<char>(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0 | (cp >> 12));
    out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = static_cast<char>(0xF0 | (cp >> 18));
  out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (cp & 0x3F));
  return 4;
}

bool isKatakanaWord(const std::string_view word, uint8_t& chars) {
  int n = 0;
  int letters = 0;
  uint32_t prev = kNakaguro;  // a leading ・ is rejected as if it followed another
  for (size_t i = 0; i < word.size();) {
    const uint32_t cp = decodeAt(word, i);
    if (cp == kNakaguro) {
      if (prev == kNakaguro) return false;
    } else if (isListLetter(cp)) {
      if (cp != kChoonpu) letters++;
    } else {
      return false;
    }
    prev = cp;
    if (++n > kMaxChars) return false;
  }
  if (n < 2 || letters == 0 || prev == kNakaguro) return false;
  chars = static_cast<uint8_t>(n);
  return true;
}

bool isNameWord(const std::string_view word, uint8_t& chars) {
  int n = 0;
  bool prevHan = false;  // a leading joiner is rejected as if it followed another
  for (size_t i = 0; i < word.size();) {
    const uint32_t cp = decodeAt(word, i);
    if (cjk::isHan(cp)) {
      prevHan = true;
    } else if (nameJoinerOf(cp) != 0 && prevHan) {
      prevHan = false;
    } else {
      return false;
    }
    if (++n > kMaxChars) return false;
  }
  if (n < 2 || !prevHan) return false;
  chars = static_cast<uint8_t>(n);
  return true;
}

// Calls cb(word) for every listable word in the file, stopping when cb returns false.
template <typename Callback>
void forEachWord(HalFile& f, const Callback& cb) {
  // Holds the start of a line: the word comes first and is at most kMaxChars * 4 bytes, so a long
  // note ("word = note  # 4") is cut, never the word. Whatever is cut is only note or comment.
  char line[96];
  static_assert(sizeof(line) > kMaxChars * 4, "a whole word must fit");
  size_t len = 0;
  uint8_t chunk[128];
  for (;;) {
    const int got = f.read(chunk, sizeof(chunk));
    const bool eof = got <= 0;
    for (int i = 0; i <= (eof ? 0 : got - 1); i++) {
      const bool endOfLine = eof || chunk[i] == '\n';
      if (!endOfLine) {
        if (len < sizeof(line)) line[len++] = static_cast<char>(chunk[i]);
        continue;
      }
      if (len > 0) {
        const std::string_view word = wordOfLine(std::string_view(line, len));
        uint8_t chars = 0;
        if (isListWord(word, chars) && !cb(word, chars)) return;
      }
      len = 0;
    }
    if (eof) return;
  }
}

}  // namespace

std::string_view wordOfLine(const std::string_view line) {
  size_t start = 0;
  while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) start++;
  size_t end = start;
  while (end < line.size() && line[end] != ' ' && line[end] != '\t' && line[end] != '\r' && line[end] != '#' &&
         line[end] != '=')
    end++;
  return line.substr(start, end - start);
}

bool isListWord(const std::string_view word, uint8_t& chars) {
  return isKatakanaWord(word, chars) || isNameWord(word, chars);
}

size_t normalizeJoiners(const std::string_view word, char* out, const size_t cap) {
  size_t len = 0;
  for (size_t i = 0; i < word.size();) {
    uint32_t cp = decodeAt(word, i);
    if (cp == 0) return 0;
    if (const uint32_t j = nameJoinerOf(cp)) cp = j;
    if (len + 4 > cap) return 0;
    len += encode(cp, out + len);
  }
  return len;
}

namespace {
// A book's saved translations ("<book>.translations.md", PageTranslationStore) read the
// original book's lists, so the whole two-part suffix is the extension.
constexpr char kTranslationSuffix[] = ".translations.md";

std::string withExtension(const std::string& bookPath, const char* extension) {
  if (bookPath.empty()) return {};
  constexpr size_t suffixLen = sizeof(kTranslationSuffix) - 1;
  if (bookPath.size() > suffixLen &&
      strcasecmp(bookPath.c_str() + bookPath.size() - suffixLen, kTranslationSuffix) == 0) {
    return bookPath.substr(0, bookPath.size() - suffixLen) + extension;
  }
  const size_t slash = bookPath.find_last_of('/');
  const size_t dot = bookPath.find_last_of('.');
  const size_t stem = (dot != std::string::npos && (slash == std::string::npos || dot > slash)) ? dot : bookPath.size();
  return bookPath.substr(0, stem) + extension;
}
}  // namespace

std::string listPathFor(const std::string& bookPath) { return withExtension(bookPath, kListExtension); }
std::string namesPathFor(const std::string& bookPath) { return withExtension(bookPath, kNamesExtension); }

uint32_t load(const std::string& bookPath, std::vector<RubyGlossary::SpanKey>& out) {
  out.clear();
  const std::string paths[] = {listPathFor(bookPath), namesPathFor(bookPath)};
  bool exists[2] = {};
  bool any = false;
  for (int k = 0; k < 2; k++) {
    exists[k] = !paths[k].empty() && Storage.exists(paths[k].c_str());
    any = any || exists[k];
  }
  if (!any) return 0;

  // Count first so the keys take one block of exactly the size needed.
  size_t count = 0;
  for (int k = 0; k < 2 && count < kMaxWords; k++) {
    if (!exists[k]) continue;
    HalFile f;
    if (!Storage.openFileForRead("KATA", paths[k], f)) continue;
    forEachWord(f, [&](std::string_view, uint8_t) { return ++count < kMaxWords; });
  }
  if (count == 0) return 0;
  // The lists are an extra, so they give way to the page scan: they load only when a block this
  // much larger than the keys is free (RubyGlossary::loadSpanKeys keeps the same margin).
  const size_t keyBytes = count * sizeof(RubyGlossary::SpanKey);
  void* probe = ::operator new(keyBytes + kHeapHeadroom, std::nothrow);
  if (probe == nullptr) {
    // SD log, not serial: how often a crowded page drops the list is only seen on device runs.
    SdDebugLog::log("KATA", "skipped %u words: no %u-byte block", static_cast<unsigned>(count),
                    static_cast<unsigned>(keyBytes + kHeapHeadroom));
    return 0;
  }
  ::operator delete(probe);
  if (!reserveNoThrow(out, count)) {
    SdDebugLog::log("KATA", "OOM: %u words", static_cast<unsigned>(count));
    return 0;
  }

  // Order-independent, so an edited list redoes cached page scans even at the same word count.
  uint32_t fingerprint = 0;
  for (int k = 0; k < 2 && out.size() < count; k++) {
    if (!exists[k]) continue;
    HalFile f;
    if (!Storage.openFileForRead("KATA", paths[k], f)) continue;
    forEachWord(f, [&](std::string_view word, uint8_t chars) {
      if (out.size() >= count) return false;
      // A hanzi name's key hashes its joiners as the Chinese scan spells them (阿不思-邓布利多
      // matches 阿不思·邓布利多). Katakana words keep their ・, as katakanaListSpanAt reads it.
      char key[kMaxChars * 4];
      uint8_t nameChars = 0;
      size_t len = word.size();
      if (isNameWord(word, nameChars)) {
        len = normalizeJoiners(word, key, sizeof(key));
        if (len == 0) return true;
      } else {
        if (len > sizeof(key)) return true;
        std::memcpy(key, word.data(), len);
      }
      const uint32_t h = RubyGlossary::hashText(key, len);
      out.push_back(RubyGlossary::spanKey(h, chars));
      fingerprint += h * 2654435761u + chars;
      return true;
    });
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  LOG_INF("KATA", "loaded %u words for %s", static_cast<unsigned>(out.size()), bookPath.c_str());
  return out.empty() ? 0 : (fingerprint | 1u);
}

}  // namespace BookKatakanaWords
