#include "MissingGlyphReport.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <MissingGlyphLog.h>
#include <Utf8.h>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <ctime>

#include "CrossPointSettings.h"

namespace MissingGlyphReport {
namespace {

constexpr int BATCH = 8;
// The file is for collecting over weeks; past this it starts over rather than grow forever.
constexpr size_t MAX_BYTES = 512 * 1024;

// Font id and style holding `font`, or false when it is no longer loaded.
bool findFont(const GfxRenderer& renderer, const EpdFont* font, int& fontId, int& style) {
  if (!font) return false;
  static constexpr EpdFontFamily::Style kStyles[] = {EpdFontFamily::REGULAR, EpdFontFamily::BOLD,
                                                     EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC};
  for (const auto& [id, family] : renderer.getFontMap()) {
    for (const auto s : kStyles) {
      if (family.getData(s) == font->data) {
        fontId = id;
        style = s;
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void flush(const GfxRenderer& renderer, const char* bookPath, const int spine, const int page) {
  if (!MissingGlyphLog::hasPending()) return;
  MissingGlyphLog::Entry entries[BATCH];
  bool overflow = false;
  const int n = MissingGlyphLog::drain(entries, BATCH, &overflow);

  HalFile file;
  if (!Storage.openFileForAppend("MGLYPH", PATH, file)) return;
  if (file.size() > MAX_BYTES) {
    file.close();
    Storage.remove(PATH);
    if (!Storage.openFileForAppend("MGLYPH", PATH, file)) return;
  }

  // Wall-clock date when the clock is set, so lines from different days can be told apart.
  char when[20] = "-";
  const time_t now = time(nullptr);
  if (now > 1700000000) {
    tm local{};
    localtime_r(&now, &local);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &local);
  }

  // Static: main task only, and keeps this frame small.
  static char line[320];
  const auto put = [&file](const int len) {
    if (len <= 0) return;
    // A long book path can truncate the line; keep it a line.
    if (len >= static_cast<int>(sizeof(line))) line[sizeof(line) - 2] = '\n';
    file.write(line, static_cast<size_t>(std::min(len, static_cast<int>(sizeof(line)) - 1)));
  };
  static constexpr const char* kKindNames[] = {"glyph", "script", "symbol", "other"};
  const int readerFontId = SETTINGS.getReaderFontId();
  static constexpr const char* kStyleNames[] = {"regular", "bold", "italic", "bold-italic"};
  for (int i = 0; i < n; i++) {
    char ch[8] = "";
    const uint32_t cp = entries[i].cp;
    // Controls would garble the line; the U+ code still names them.
    if (cp >= 0x20 && cp != 0x7F && !(cp >= 0x80 && cp < 0xA0)) {
      const int len = utf8EncodeCodepoint(cp, ch);
      ch[len > 0 && len < static_cast<int>(sizeof(ch)) ? len : 0] = '\0';
    }
    int fontId = 0, style = 0;
    char fontLabel[40];
    if (findFont(renderer, entries[i].font, fontId, style)) {
      snprintf(fontLabel, sizeof(fontLabel), "%s%d %s", fontId == readerFontId ? "book " : "", fontId,
               kStyleNames[style & 3]);
    } else {
      snprintf(fontLabel, sizeof(fontLabel), "unloaded");
    }
    const auto kind = static_cast<unsigned>(entries[i].kind);
    char kindLabel[32];
    snprintf(kindLabel, sizeof(kindLabel), "%s%s%s", kind < std::size(kKindNames) ? kKindNames[kind] : "?",
             entries[i].script ? ":" : "", entries[i].script ? entries[i].script : "");
    put(snprintf(line, sizeof(line), "%s\tU+%04lX\t%s\t%s\tfont=%s\tspine=%d page=%d\t%s\n", when,
                 static_cast<unsigned long>(cp), ch, kindLabel, fontLabel, spine, page + 1,
                 bookPath ? bookPath : "-"));
  }
  if (overflow) {
    put(snprintf(line, sizeof(line), "%s\t(table full: further missing characters in this book not recorded)\t%s\n",
                 when, bookPath ? bookPath : "-"));
  }
  file.flush();
}

}  // namespace MissingGlyphReport
