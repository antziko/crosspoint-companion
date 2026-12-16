#include "BuiltinFontCheck.h"

#include "EpdFont.h"

namespace {

constexpr uint32_t FNV_OFFSET = 0x811C9DC5u;

uint32_t mix(uint32_t hash, const uint8_t byte) { return (hash ^ byte) * 0x01000193u; }

bool sameGlyph(const EpdGlyph& a, const EpdGlyph& b) {
  return a.width == b.width && a.height == b.height && a.advanceX == b.advanceX && a.left == b.left && a.top == b.top &&
         a.dataLength == b.dataLength && a.dataOffset == b.dataOffset;
}

bool fail(BuiltinFontCheckResult& result, const BuiltinFontCheckFace& face, const char* check, const uint32_t glyph,
          const uint32_t expected, const uint32_t actual) {
  result.ok = false;
  result.face = face.name;
  result.check = check;
  result.glyph = glyph;
  result.expected = expected;
  result.actual = actual;
  return false;
}

bool checkRecords(const BuiltinFontCheckFace& face, BuiltinFontCheckResult& result) {
  uint32_t hash = FNV_OFFSET;
  EpdGlyph scratch;
  for (uint32_t i = 0; i < face.glyphCount; i++) {
    hash = builtinGlyphFingerprint(hash, face.data->glyphAt(i, scratch));
  }
  if (hash != face.fingerprint) return fail(result, face, "records", 0, face.fingerprint, hash);
  return true;
}

bool checkIndex(const BuiltinFontCheckFace& face, BuiltinFontCheckResult& result) {
  const EpdFont font(face.data);
  const EpdFontData& data = *face.data;
  for (uint32_t n = 0; n < data.intervalCount; n++) {
    const EpdUnicodeInterval& interval = data.intervals[n];
    for (uint32_t cp = interval.first; cp <= interval.last; cp++) {
      const uint32_t want = interval.offset + (cp - interval.first);
      if (want >= face.glyphCount) return fail(result, face, "interval", want, face.glyphCount, want);
      // Drawn as another glyph on purpose (U+00AD as '-'): the lookup answers with that one.
      if (syntheticGlyph::drawnAs(cp) != cp) continue;
      // Drawn as nothing even where the font has a shape (variation selectors): no lookup.
      if (syntheticGlyph::isInvisible(cp)) continue;
      EpdGlyph scratch;
      EpdGlyph expectScratch;
      uint32_t index = GLYPH_INDEX_NONE;
      const EpdGlyph* glyph = font.getGlyph(cp, scratch, &index);
      if (!glyph || index != want) return fail(result, face, "index", want, want, index);
      if (!sameGlyph(*glyph, data.glyphAt(want, expectScratch))) return fail(result, face, "lookup", want, cp, cp);
    }
  }
  return true;
}

bool checkBitmaps(const BuiltinFontCheckFace& face, BuiltinFontCheckResult& result) {
  const EpdFontData& data = *face.data;
  EpdGlyph scratch;
  if (!data.groups) {
    for (uint32_t i = 0; i < face.glyphCount; i++) {
      const EpdGlyph& g = data.glyphAt(i, scratch);
      const uint32_t end = g.dataOffset + g.dataLength;
      if (end > face.bitmapSize) return fail(result, face, "bitmap", i, face.bitmapSize, end);
    }
    return true;
  }
  // Frequency-grouped faces interleave groups; their offsets are checked by the decompressor.
  if (data.glyphToGroup) return true;
  for (uint32_t n = 0; n < data.groupCount; n++) {
    const EpdFontGroup& group = data.groups[n];
    const uint32_t compressedEnd = group.compressedOffset + group.compressedSize;
    if (compressedEnd > face.bitmapSize) return fail(result, face, "group-data", n, face.bitmapSize, compressedEnd);
    const uint32_t lastGlyph = group.firstGlyphIndex + group.glyphCount;
    if (lastGlyph > face.glyphCount) return fail(result, face, "group-glyphs", n, face.glyphCount, lastGlyph);
    // Group bitmaps are packed back to back: each glyph's offset is the sum of the lengths
    // before it, and the aligned rows the decompressor writes fill the group exactly.
    uint32_t packed = 0;
    uint32_t aligned = 0;
    for (uint32_t i = group.firstGlyphIndex; i < lastGlyph; i++) {
      const EpdGlyph& g = data.glyphAt(i, scratch);
      if (g.dataOffset != packed) return fail(result, face, "offset", i, packed, g.dataOffset);
      packed += g.dataLength;
      if (g.width > 0 && g.height > 0) aligned += ((g.width + 3u) / 4u) * g.height;
    }
    if (aligned != group.uncompressedSize) return fail(result, face, "group-size", n, group.uncompressedSize, aligned);
  }
  return true;
}

}  // namespace

uint32_t builtinGlyphFingerprint(uint32_t hash, const EpdGlyph& glyph) {
  hash = mix(hash, glyph.width);
  hash = mix(hash, glyph.height);
  hash = mix(hash, static_cast<uint8_t>(glyph.advanceX));
  hash = mix(hash, static_cast<uint8_t>(glyph.advanceX >> 8));
  hash = mix(hash, static_cast<uint8_t>(glyph.left));
  hash = mix(hash, static_cast<uint8_t>(glyph.top));
  hash = mix(hash, static_cast<uint8_t>(glyph.dataLength));
  hash = mix(hash, static_cast<uint8_t>(glyph.dataLength >> 8));
  for (int shift = 0; shift < 32; shift += 8) hash = mix(hash, static_cast<uint8_t>(glyph.dataOffset >> shift));
  return hash;
}

BuiltinFontCheckResult checkBuiltinFonts(const BuiltinFontCheckFace* faces, const size_t count) {
  BuiltinFontCheckResult result;
  for (size_t f = 0; f < count; f++) {
    const BuiltinFontCheckFace& face = faces[f];
    if (!checkRecords(face, result) || !checkIndex(face, result) || !checkBitmaps(face, result)) return result;
    result.faces++;
    result.glyphs += face.glyphCount;
  }
  return result;
}
