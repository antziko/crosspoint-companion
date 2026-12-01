#include "BookKatakanaWords.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <new>

namespace BookKatakanaWords {

namespace {

constexpr char kListExtension[] = ".katakana";
constexpr uint32_t kNakaguro = 0x30FB;  // ・
constexpr uint32_t kChoonpu = 0x30FC;   // ー
constexpr size_t kHeapHeadroom = 8 * 1024;

bool isListLetter(const uint32_t cp) {
  return (cp >= 0x30A1 && cp <= 0x30FA) || cp == kChoonpu || cp == 0x30FD || cp == 0x30FE;
}

// Calls cb(word) for every listable word in the file, stopping when cb returns false.
template <typename Callback>
void forEachWord(HalFile& f, const Callback& cb) {
  // Holds the start of a line: the word comes first and is at most kMaxChars * 3 bytes, so a long
  // note ("word = note  # 4") is cut, never the word. Whatever is cut is only note or comment.
  char line[96];
  static_assert(sizeof(line) > kMaxChars * 3, "a whole word must fit");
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
  int n = 0;
  int letters = 0;
  uint32_t prev = kNakaguro;  // a leading ・ is rejected as if it followed another
  for (size_t i = 0; i < word.size();) {
    const auto c0 = static_cast<unsigned char>(word[i]);
    // Every listable codepoint is three UTF-8 bytes (U+30xx).
    if ((c0 & 0xF0) != 0xE0 || i + 3 > word.size()) return false;
    const uint32_t cp = ((c0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(word[i + 1]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(word[i + 2]) & 0x3Fu);
    i += 3;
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

std::string listPathFor(const std::string& bookPath) {
  if (bookPath.empty()) return {};
  const size_t slash = bookPath.find_last_of('/');
  const size_t dot = bookPath.find_last_of('.');
  const size_t stem = (dot != std::string::npos && (slash == std::string::npos || dot > slash)) ? dot : bookPath.size();
  return bookPath.substr(0, stem) + kListExtension;
}

uint32_t load(const std::string& bookPath, std::vector<RubyGlossary::SpanKey>& out) {
  out.clear();
  const std::string path = listPathFor(bookPath);
  if (path.empty() || !Storage.exists(path.c_str())) return 0;

  // Count first so the keys take one block of exactly the size needed.
  size_t count = 0;
  {
    HalFile f;
    if (!Storage.openFileForRead("KATA", path, f)) return 0;
    forEachWord(f, [&](std::string_view, uint8_t) { return ++count < kMaxWords; });
  }
  if (count == 0) return 0;
  // The list is an extra, so it gives way to the page scan: it loads only when a block this much
  // larger than the keys is free (RubyGlossary::loadSpanKeys keeps the same margin).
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

  HalFile f;
  if (!Storage.openFileForRead("KATA", path, f)) return 0;
  // Order-independent, so an edited list redoes cached page scans even at the same word count.
  uint32_t fingerprint = 0;
  forEachWord(f, [&](std::string_view word, uint8_t chars) {
    if (out.size() >= count) return false;
    const uint32_t h = RubyGlossary::hashText(word.data(), word.size());
    out.push_back(RubyGlossary::spanKey(h, chars));
    fingerprint += h * 2654435761u + chars;
    return true;
  });
  std::sort(out.begin(), out.end());
  LOG_INF("KATA", "loaded %u words from %s", static_cast<unsigned>(out.size()), path.c_str());
  return out.empty() ? 0 : (fingerprint | 1u);
}

}  // namespace BookKatakanaWords
