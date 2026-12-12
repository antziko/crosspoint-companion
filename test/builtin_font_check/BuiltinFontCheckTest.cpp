#include <BuiltinFontCheck.h>
#include <BuiltinFontsShared.generated.h>
#include <gtest/gtest.h>

#include <iterator>
#include <vector>

namespace {

constexpr size_t FACE_COUNT = std::size(builtin_font_check::FACES);

TEST(BuiltinFontCheck, EveryFaceIsCompactedAndPasses) {
  for (const auto& face : builtin_font_check::FACES) {
    EXPECT_NE(face.data->builtinGlyphs, nullptr) << face.name << " kept full records";
  }
  const BuiltinFontCheckResult result = checkBuiltinFonts(builtin_font_check::FACES, FACE_COUNT);
  EXPECT_TRUE(result.ok) << result.face << " " << result.check << " glyph " << result.glyph << " expected "
                         << result.expected << " got " << result.actual;
  EXPECT_EQ(result.faces, FACE_COUNT);
}

// The check must catch each failure type in the #4609 mockup.
std::vector<BuiltinFontCheckFace> facesWith(const BuiltinFontCheckFace& changed) {
  std::vector<BuiltinFontCheckFace> faces(std::begin(builtin_font_check::FACES), std::end(builtin_font_check::FACES));
  faces[0] = changed;
  return faces;
}

const char* failedCheck(const BuiltinFontCheckFace& changed) {
  const auto faces = facesWith(changed);
  const BuiltinFontCheckResult result = checkBuiltinFonts(faces.data(), faces.size());
  return result.ok ? "ok" : result.check;
}

TEST(BuiltinFontCheck, CatchesRecordsThatDoNotExpandToTheOriginal) {
  BuiltinFontCheckFace face = builtin_font_check::FACES[0];
  face.fingerprint ^= 1;
  EXPECT_STREQ(failedCheck(face), "records");
}

TEST(BuiltinFontCheck, CatchesRecordsShiftedByOne) {
  // A wrong glyph number: every codepoint picks up its neighbour's record.
  const BuiltinFontCheckFace& original = builtin_font_check::FACES[0];
  EpdFontData shifted = *original.data;
  shifted.builtinGlyphs = original.data->builtinGlyphs + 1;
  BuiltinFontCheckFace face = original;
  face.data = &shifted;
  face.glyphCount -= 1;
  EXPECT_STRNE(failedCheck(face), "ok");
}

TEST(BuiltinFontCheck, CatchesASignedFieldStoredUnsigned) {
  const BuiltinFontCheckFace& original = builtin_font_check::FACES[0];
  std::vector<EpdBuiltinGlyph> glyphs(original.data->builtinGlyphs, original.data->builtinGlyphs + original.glyphCount);
  bool changed = false;
  for (auto& g : glyphs) {
    if (g.left < 0) {
      g.left = static_cast<int8_t>(-g.left);
      changed = true;
      break;
    }
  }
  ASSERT_TRUE(changed) << original.name << " has no glyph with a negative left bearing";
  EpdFontData data = *original.data;
  data.builtinGlyphs = glyphs.data();
  BuiltinFontCheckFace face = original;
  face.data = &data;
  EXPECT_STREQ(failedCheck(face), "records");
}

TEST(BuiltinFontCheck, CatchesABitmapOffsetOutsideItsGroup) {
  const BuiltinFontCheckFace* compressed = nullptr;
  for (const auto& face : builtin_font_check::FACES) {
    if (face.data->groups) {
      compressed = &face;
      break;
    }
  }
  ASSERT_NE(compressed, nullptr);
  std::vector<EpdBuiltinGlyph> glyphs(compressed->data->builtinGlyphs,
                                      compressed->data->builtinGlyphs + compressed->glyphCount);
  glyphs[compressed->data->groups[0].firstGlyphIndex + 1].dataOffset += 7;
  EpdFontData data = *compressed->data;
  data.builtinGlyphs = glyphs.data();
  BuiltinFontCheckFace face = *compressed;
  face.data = &data;
  // The fingerprint is checked first; give it the corrupted records' value so the offset check
  // is the one that has to fire.
  uint32_t hash = 0x811C9DC5u;
  EpdGlyph scratch;
  for (uint32_t i = 0; i < face.glyphCount; i++) hash = builtinGlyphFingerprint(hash, data.glyphAt(i, scratch));
  face.fingerprint = hash;
  EXPECT_STREQ(failedCheck(face), "offset");
}

}  // namespace
