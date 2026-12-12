#pragma once

#include <string>

// Per-book "Toggle Status Bar" state (APP_STATE.statusBarHidden), kept in the book's cache
// directory as statusbar.bin: byte 0 = version, byte 1 = bottom bar hidden, byte 2 = top bar
// hidden (absent in files written before the top toggle). The reader that has a book open calls
// load() before its first render and unload() on exit; toggle() flips a flag and saves both.
namespace ReaderStatusBar {
void load(const std::string& bookCachePath);
void unload();
void toggle(bool top = false);
}  // namespace ReaderStatusBar
