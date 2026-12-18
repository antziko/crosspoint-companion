#pragma once

#include <cstdint>
#include <string>

#include "ReaderStatusBarConfig.h"

// Per-book bar state, kept in the book's cache directory as statusbar.bin: byte 0 = version,
// byte 1 = bottom bar hidden, byte 2 = top bar hidden, bytes 3-6 = top text size, top font,
// bottom text size, bottom font (BookText::GLOBAL = the Status Bar setting). Older files stop
// sooner; a missing byte reads as its default. The reader that has a book open calls load()
// before its first render and unload() on exit; toggle() flips a flag and saves the file.
namespace ReaderStatusBar {

// The book's own text size and font for one bar; GLOBAL follows Settings > Status Bar.
struct BookText {
  static constexpr uint8_t GLOBAL = 0xFF;
  uint8_t size = GLOBAL;
  uint8_t font = GLOBAL;
};

void load(const std::string& bookCachePath);
void unload();
void toggle(bool top = false);

// A book is open (load() succeeded in naming its file).
bool hasBook();
// Either bar has its own text size or font: the bar fonts need a sync after load() and unload().
bool textOverridden();
BookText bookText(bool top);
// Sets one bar's book text, and saves the file unless `persist` is false.
void setBookText(bool top, BookText text, bool persist = true);
// `global` with the open book's text size and font applied.
ReaderStatusBarConfig effective(const ReaderStatusBarConfig& global, bool top);

}  // namespace ReaderStatusBar
