#include "ReaderStatusBar.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cstdint>
#include <cstdio>

#include "CrossPointState.h"

namespace {
constexpr uint8_t FILE_VERSION = 1;
constexpr int FILE_BYTES = 7;
// "<cache dir>/statusbar.bin" of the open book; empty while no reader has one open.
char filePath[128] = "";
// Index 0 = top, 1 = bottom.
ReaderStatusBar::BookText texts[2];

void save() {
  if (filePath[0] == '\0') return;
  HalFile f;
  if (!Storage.openFileForWrite("RSB", filePath, f)) {
    LOG_ERR("RSB", "Failed to save status bar state");
    return;
  }
  const uint8_t data[FILE_BYTES] = {FILE_VERSION,
                                    static_cast<uint8_t>(APP_STATE.statusBarHidden ? 1 : 0),
                                    static_cast<uint8_t>(APP_STATE.topBarHidden ? 1 : 0),
                                    texts[0].size,
                                    texts[0].font,
                                    texts[1].size,
                                    texts[1].font};
  f.write(data, FILE_BYTES);
}
}  // namespace

namespace ReaderStatusBar {

void load(const std::string& bookCachePath) {
  APP_STATE.statusBarHidden = false;
  APP_STATE.topBarHidden = false;
  texts[0] = texts[1] = BookText{};
  const int n = snprintf(filePath, sizeof(filePath), "%s/statusbar.bin", bookCachePath.c_str());
  if (n <= 0 || n >= static_cast<int>(sizeof(filePath))) {
    LOG_ERR("RSB", "Cache path too long: %s", bookCachePath.c_str());
    filePath[0] = '\0';
    return;
  }
  HalFile f;
  if (!Storage.openFileForRead("RSB", filePath, f)) return;  // never changed: bars shown, global text
  uint8_t data[FILE_BYTES] = {};
  const int got = f.read(data, FILE_BYTES);
  if (got < 2 || data[0] != FILE_VERSION) return;
  APP_STATE.statusBarHidden = data[1] != 0;
  APP_STATE.topBarHidden = got >= 3 && data[2] != 0;
  if (got >= FILE_BYTES) {
    texts[0] = BookText{data[3], data[4]};
    texts[1] = BookText{data[5], data[6]};
  }
}

void unload() {
  APP_STATE.statusBarHidden = false;
  APP_STATE.topBarHidden = false;
  texts[0] = texts[1] = BookText{};
  filePath[0] = '\0';
}

void toggle(const bool top) {
  bool& hidden = top ? APP_STATE.topBarHidden : APP_STATE.statusBarHidden;
  hidden = !hidden;
  save();
}

bool hasBook() { return filePath[0] != '\0'; }

bool textOverridden() {
  for (const BookText& t : texts) {
    if (t.size != BookText::GLOBAL || t.font != BookText::GLOBAL) return true;
  }
  return false;
}

BookText bookText(const bool top) { return texts[top ? 0 : 1]; }

void setBookText(const bool top, const BookText text, const bool persist) {
  texts[top ? 0 : 1] = text;
  if (persist) save();
}

ReaderStatusBarConfig effective(const ReaderStatusBarConfig& global, const bool top) {
  ReaderStatusBarConfig out = global;
  const BookText& t = texts[top ? 0 : 1];
  if (t.size != BookText::GLOBAL && ReaderStatusBarConfig::validTextSize(t.size)) out.textSize = t.size;
  if (t.font == ReaderStatusBarConfig::FONT_UI || t.font == ReaderStatusBarConfig::FONT_BOOK) out.font = t.font;
  return out;
}

}  // namespace ReaderStatusBar
