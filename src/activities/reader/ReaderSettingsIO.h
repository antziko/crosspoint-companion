#pragma once

#include <string>

#include "CrossPointSettings.h"

// Per-book reader settings persistence (reader_settings.bin inside the epub
// cache dir). Single source of truth for the on-disk format, shared by the
// reader (seed/load on open) and the in-reader options editor (write on change).
// Keeping one implementation guarantees the writer and reader can never drift
// out of sync on field order or file version.
namespace ReaderSettingsIO {

// Reads reader_settings.bin from `cachePath`. On success fills `out` (with
// active = true) and returns true. Returns false if the file is missing or its
// version does not match the current layout.
bool load(const std::string& cachePath, CrossPointSettings::ReaderOverride& out);

// A book's first override: the current global render defaults, the dictionary and card
// style following the globals.
CrossPointSettings::ReaderOverride seedFromGlobals();

// Writes `ov` to reader_settings.bin in `cachePath`. Returns true on success.
bool write(const std::string& cachePath, const CrossPointSettings::ReaderOverride& ov);

// Puts the Settings default font for language `slot` (CrossPointSettings::BOOK_FONT_LANG_*) into
// `ov`. False when that slot has no font, its SD family is not installed, or `ov` already has it.
bool applyLanguageFont(uint8_t slot, CrossPointSettings::ReaderOverride& ov);

}  // namespace ReaderSettingsIO
