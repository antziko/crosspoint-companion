#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "CssParser.h"
#include "Epub/FontObfuscation.h"

namespace {

// ctest runs each case as its own process, in parallel: prefix the case name so they never share a file.
std::string tempPath(const char* name) {
  const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
  return ::testing::TempDir() + (info ? std::string(info->name()) + "_" : std::string()) + name;
}

void writeFile(const std::string& path, const std::string& content) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
}

bool loadCss(CssParser& parser, const std::string& css, const std::string_view baseDir = "OEBPS/Styles/") {
  const std::string path = tempPath("style.css");
  writeFile(path, css);
  HalFile file;
  if (!file.open(path.c_str(), "rb")) return false;
  return parser.loadFromStream(file, baseDir);
}

}  // namespace

TEST(CssFontFace, CollectsFacesWithStyleAndPath) {
  CssParser parser("");
  ASSERT_TRUE(loadCss(parser, R"(
    @font-face { font-family: "Book Serif"; src: url(../Fonts/BookSerif.otf); }
    @font-face {
      font-family: 'Book Serif'; font-weight: bold; font-style: italic;
      src: url("../Fonts/BookSerif-BI.woff2") format("woff2"), url("../Fonts/BookSerif-BI.ttf");
    }
    @font-face { font-family: Inline; src: url(data:font/ttf;base64,AAAA); }
    p { text-indent: 1em; }
  )"));
  const auto& faces = parser.fontFaces();
  ASSERT_EQ(faces.size(), 2u);
  EXPECT_EQ(faces[0].family, CssParser::hashFontFamily("book serif"));
  EXPECT_FALSE(faces[0].bold);
  EXPECT_FALSE(faces[0].italic);
  EXPECT_EQ(faces[0].href, "OEBPS/Styles/../Fonts/BookSerif.otf");
  EXPECT_EQ(faces[1].family, faces[0].family);
  EXPECT_TRUE(faces[1].bold);
  EXPECT_TRUE(faces[1].italic);
  // The WOFF2 source is skipped for the next one FreeType reads.
  EXPECT_EQ(faces[1].href, "OEBPS/Styles/../Fonts/BookSerif-BI.ttf");
  // Rules after the at-rule still parse.
  EXPECT_TRUE(parser.resolveStyle("p", "").hasTextIndent());
}

TEST(CssFontFace, FontFamilyTakesFirstNamedFamily) {
  CssParser parser("");
  ASSERT_TRUE(loadCss(parser, R"(
    @font-face { font-family: Display; src: url(display.ttf); }
    h1 { font-family: "Display", Georgia, serif; }
    p { font-family: serif; }
  )"));
  const CssStyle h1 = parser.resolveStyle("h1", "");
  ASSERT_TRUE(h1.defined.fontFamily);
  EXPECT_EQ(h1.fontFamily, CssParser::hashFontFamily("display"));
  const CssStyle p = parser.resolveStyle("p", "");
  ASSERT_TRUE(p.defined.fontFamily);
  EXPECT_EQ(p.fontFamily, 0u);
}

TEST(CssFontFace, UnembeddedFamilyIsReaderFont) {
  CssParser parser("");
  ASSERT_TRUE(loadCss(parser, R"(
    @font-face { font-family: Display; src: url(display.ttf); }
    h1 { font-family: Display; }
    .quote { font-family: "Times New Roman"; }
  )"));
  parser.dropUnembeddedFamilies();
  EXPECT_EQ(parser.resolveStyle("h1", "").fontFamily, CssParser::hashFontFamily("display"));
  const CssStyle quote = parser.resolveStyle("div", "quote");
  // Still defined: a child naming another family leaves its parent's embedded font.
  EXPECT_TRUE(quote.defined.fontFamily);
  EXPECT_EQ(quote.fontFamily, 0u);
}

TEST(CssFontFace, NoFacesDropsFamilyRules) {
  CssParser parser("");
  ASSERT_TRUE(loadCss(parser, "h1 { font-family: Georgia; }\np { text-indent: 2em; font-family: Georgia; }"));
  parser.dropUnembeddedFamilies();
  EXPECT_FALSE(parser.resolveStyle("h1", "").defined.fontFamily);
  EXPECT_FALSE(parser.resolveStyle("p", "").defined.fontFamily);
  EXPECT_TRUE(parser.resolveStyle("p", "").hasTextIndent());
}

TEST(CssFontFace, CacheRoundTrip) {
  const std::string dir = tempPath("cache");
  std::filesystem::create_directories(dir);
  CssParser parser(dir);
  ASSERT_TRUE(loadCss(parser, R"(
    @font-face { font-family: A; src: url(a.ttf); }
    @font-face { font-family: B; font-style: italic; src: url(b.otf); }
  )"));
  ASSERT_TRUE(parser.saveFontFaces());
  std::vector<CssFontFace> loaded;
  ASSERT_TRUE(CssParser::loadFontFaces(dir, loaded));
  ASSERT_EQ(loaded.size(), 2u);
  EXPECT_EQ(loaded[0].family, CssParser::hashFontFamily("a"));
  EXPECT_EQ(loaded[0].href, "OEBPS/Styles/a.ttf");
  EXPECT_TRUE(loaded[1].italic);
  EXPECT_EQ(loaded[1].href, "OEBPS/Styles/b.otf");
}

TEST(CssFontFace, OversizedRuleIsDropped) {
  CssParser parser("");
  std::string longSrc(1100, 'x');
  ASSERT_TRUE(loadCss(parser, "@font-face { font-family: Big; src: url(" + longSrc + ".ttf); }\n"
                              "@font-face { font-family: Small; src: url(s.ttf); }"));
  ASSERT_EQ(parser.fontFaces().size(), 1u);
  EXPECT_EQ(parser.fontFaces()[0].family, CssParser::hashFontFamily("small"));
}

namespace {
std::string lastSha1Input;
void fakeSha1(const uint8_t* data, const size_t len, uint8_t out[20]) {
  lastSha1Input.assign(reinterpret_cast<const char*>(data), len);
  for (int i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(i + 1);
}
}  // namespace

TEST(FontObfuscation, AdobeKeyAndSpan) {
  uint8_t key[FontObfuscation::MAX_KEY];
  const size_t len = FontObfuscation::deriveKey(FontObfuscation::Method::Adobe,
                                                "urn:uuid:0102030a-0b0c-0d0e-0f10-1112131415ff", nullptr, key);
  ASSERT_EQ(len, 16u);
  EXPECT_EQ(key[0], 0x01);
  EXPECT_EQ(key[3], 0x0a);
  EXPECT_EQ(key[15], 0xff);

  std::vector<uint8_t> data(2000, 0x5A);
  FontObfuscation::apply(FontObfuscation::Method::Adobe, key, len, data.data(), data.size());
  EXPECT_EQ(data[0], 0x5A ^ 0x01);
  EXPECT_EQ(data[1023], 0x5A ^ key[1023 % 16]);
  EXPECT_EQ(data[1024], 0x5A);
  FontObfuscation::apply(FontObfuscation::Method::Adobe, key, len, data.data(), data.size());
  EXPECT_EQ(data, std::vector<uint8_t>(2000, 0x5A));
}

TEST(FontObfuscation, AdobeRejectsNonUuid) {
  uint8_t key[FontObfuscation::MAX_KEY];
  EXPECT_EQ(FontObfuscation::deriveKey(FontObfuscation::Method::Adobe, "isbn:9780000000000", nullptr, key), 0u);
}

TEST(FontObfuscation, IdpfHashesIdentifierWithoutWhitespace) {
  uint8_t key[FontObfuscation::MAX_KEY];
  const size_t len =
      FontObfuscation::deriveKey(FontObfuscation::Method::Idpf, " urn:isbn:123\n 456\t", &fakeSha1, key);
  ASSERT_EQ(len, 20u);
  EXPECT_EQ(lastSha1Input, "urn:isbn:123456");

  std::vector<uint8_t> data(1100, 0);
  FontObfuscation::apply(FontObfuscation::Method::Idpf, key, len, data.data(), data.size());
  EXPECT_EQ(data[0], 1);
  EXPECT_EQ(data[1039], key[1039 % 20]);
  EXPECT_EQ(data[1040], 0);
}

TEST(FontObfuscation, ManifestListsObfuscatedFonts) {
  const std::string xml = R"(<?xml version="1.0"?>
<encryption xmlns="urn:oasis:names:tc:opendocument:xmlns:container" xmlns:enc="http://www.w3.org/2001/04/xmlenc#">
  <enc:EncryptedData>
    <enc:EncryptionMethod Algorithm="http://www.idpf.org/2008/embedding"/>
    <enc:CipherData><enc:CipherReference URI="OEBPS/Fonts/A.otf"/></enc:CipherData>
  </enc:EncryptedData>
  <enc:EncryptedData>
    <enc:EncryptionMethod Algorithm="http://www.w3.org/2001/04/xmlenc#aes128-cbc"/>
    <enc:CipherData><enc:CipherReference URI="OEBPS/Text/c1.xhtml"/></enc:CipherData>
  </enc:EncryptedData>
  <enc:EncryptedData>
    <enc:EncryptionMethod Algorithm="http://ns.adobe.com/pdf/enc#RC"/>
    <enc:CipherData><enc:CipherReference URI="OEBPS/Fonts/B.ttf"/></enc:CipherData>
  </enc:EncryptedData>
</encryption>)";
  FontObfuscation::ManifestReader reader;
  ASSERT_TRUE(reader.setup());
  ASSERT_EQ(reader.write(reinterpret_cast<const uint8_t*>(xml.data()), xml.size()), xml.size());
  ASSERT_TRUE(reader.finish());
  ASSERT_EQ(reader.entries.size(), 2u);
  EXPECT_EQ(reader.entries[0].uri, "OEBPS/Fonts/A.otf");
  EXPECT_EQ(reader.entries[0].method, FontObfuscation::Method::Idpf);
  EXPECT_EQ(reader.entries[1].uri, "OEBPS/Fonts/B.ttf");
  EXPECT_EQ(reader.entries[1].method, FontObfuscation::Method::Adobe);
}

TEST(FontObfuscation, IdentifierFollowsUniqueIdentifier) {
  const std::string opf = R"(<?xml version="1.0"?>
<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="BookId" version="2.0">
  <metadata xmlns:dc="http://purl.org/dc/elements/1.1/">
    <dc:identifier id="isbn">9780000000000</dc:identifier>
    <dc:identifier id="BookId">urn:uuid:12345678-1234-1234-1234-123456789abc</dc:identifier>
  </metadata>
  <manifest><item id="x" href="x.xhtml" media-type="application/xhtml+xml"/></manifest>
</package>)";
  FontObfuscation::IdentifierReader reader;
  ASSERT_TRUE(reader.setup());
  reader.write(reinterpret_cast<const uint8_t*>(opf.data()), opf.size());
  ASSERT_TRUE(reader.finish());
  EXPECT_EQ(reader.identifier(), "urn:uuid:12345678-1234-1234-1234-123456789abc");
}
