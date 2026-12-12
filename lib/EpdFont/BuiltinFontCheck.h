#pragma once

#include <cstddef>
#include <cstdint>

#include "EpdFontData.h"

// One built-in face as share_builtin_tables.py saw it before compaction.
struct BuiltinFontCheckFace {
  const char* name;
  const EpdFontData* data;
  uint32_t glyphCount;
  uint32_t bitmapSize;   // bytes in the face's bitmap array
  uint32_t fingerprint;  // FNV-1a of the original full glyph records
};

struct BuiltinFontCheckResult {
  bool ok = true;
  uint32_t faces = 0;
  uint32_t glyphs = 0;
  // First failure: face, check name, glyph number and the expected/actual values.
  const char* face = nullptr;
  const char* check = nullptr;
  uint32_t glyph = 0;
  uint32_t expected = 0;
  uint32_t actual = 0;
};

// Verifies every built-in face: its records expand to the original values (records), every
// covered codepoint resolves to its own glyph number and record (index), and every bitmap lies
// inside its face and compressed group (bitmap). Stops at the first failure.
BuiltinFontCheckResult checkBuiltinFonts(const BuiltinFontCheckFace* faces, size_t count);

// FNV-1a over one record, in the byte layout share_builtin_tables.py fingerprints.
uint32_t builtinGlyphFingerprint(uint32_t hash, const EpdGlyph& glyph);
