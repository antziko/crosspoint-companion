#include <gtest/gtest.h>

#include <cstdio>
#include <string>

#include "CssParser.h"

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

bool scanText(CssParser::SelectorSet& set, const std::string& xhtml) {
  const std::string path = tempPath("selector_set.xhtml");
  writeFile(path, xhtml);
  HalFile file;
  if (!file.open(path.c_str(), "rb")) return false;
  return set.scan(file);
}

TEST(CssSelectorSet, CollectsTagsAndClassTokens) {
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<html><body><p class=\"a b\">x</p><div class=\"c\"/></body></html>"));
  EXPECT_TRUE(set.wants("p"));
  EXPECT_TRUE(set.wants("body"));
  EXPECT_TRUE(set.wants(".a"));
  EXPECT_TRUE(set.wants(".b"));
  EXPECT_TRUE(set.wants("p.a"));
  EXPECT_TRUE(set.wants("div.c"));
  EXPECT_FALSE(set.wants("span"));
  EXPECT_FALSE(set.wants(".zz"));
  EXPECT_FALSE(set.wants("h1.a"));  // class used, tag not
  EXPECT_FALSE(set.wants("p.zz"));  // tag used, class not
}

TEST(CssSelectorSet, ClassValueWhitespaceAndQuotes) {
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<p class='  one\ttwo\n three  '>x</p><span class = \"four\">y</span>"));
  EXPECT_TRUE(set.wants(".one"));
  EXPECT_TRUE(set.wants(".two"));
  EXPECT_TRUE(set.wants(".three"));
  EXPECT_TRUE(set.wants(".four"));
  EXPECT_FALSE(set.wants(".one two"));
}

TEST(CssSelectorSet, OtherAttributesDoNotLeak) {
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set,
                       "<a href=\"x>y\" title='class=\"fake\"' classname=\"nope\" data-class=\"no\" "
                       "class=\"real\">t</a>"));
  EXPECT_TRUE(set.wants("a.real"));
  EXPECT_FALSE(set.wants(".fake"));
  EXPECT_FALSE(set.wants(".nope"));
  EXPECT_FALSE(set.wants(".no"));
  EXPECT_FALSE(set.wants("y"));  // '>' inside a quoted value does not end the tag
}

TEST(CssSelectorSet, SkipsDeclarationsAndEndTags) {
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set,
                       "<?xml version=\"1.0\"?><!DOCTYPE html><html><!-- note --><body>"
                       "<br/><img class=\"pic\" src=\"a.png\"/></body></html>"));
  EXPECT_TRUE(set.wants("br"));
  EXPECT_TRUE(set.wants("img.pic"));
  EXPECT_FALSE(set.wants("xml"));
  EXPECT_FALSE(set.wants("doctype"));
}

TEST(CssSelectorSet, CaseInsensitiveLikeNormalizedSelectors) {
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<P class=\"Title\">x</P>"));
  EXPECT_TRUE(set.wants("p"));
  EXPECT_TRUE(set.wants("p.title"));
}

TEST(CssSelectorSet, TokenAcrossReadBufferBoundary) {
  // The scan reads 1KB at a time; place a class token across that boundary.
  std::string xhtml = "<html><body><p>" + std::string(1024 - 33, 'x') + "</p><p class=\"straddle\">y</p></body></html>";
  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, xhtml));
  EXPECT_TRUE(set.wants("p.straddle"));
}

TEST(CssSelectorSet, TooManyNamesFallsBackToEveryRule) {
  std::string xhtml = "<body>";
  for (int i = 0; i < CssParser::SelectorSet::CAPACITY + 10; ++i) {
    xhtml += "<p class=\"c" + std::to_string(i) + "\"/>";
  }
  xhtml += "</body>";
  CssParser::SelectorSet set;
  EXPECT_FALSE(scanText(set, xhtml));
  EXPECT_TRUE(set.wants(".anything"));
}

TEST(CssSelectorSet, UnscannedSetWantsEverything) {
  const CssParser::SelectorSet set;
  EXPECT_TRUE(set.wants("p"));
  EXPECT_TRUE(set.wants(".x"));
}

TEST(CssSelectorSet, LoadFromCacheKeepsOnlyChapterRules) {
  const std::string dir = ::testing::TempDir();
  const std::string cssPath = tempPath("selector_set.css");
  writeFile(cssPath,
            "p { text-align: right; }\n"
            ".used { font-style: italic; }\n"
            ".unused { font-weight: bold; }\n"
            "h1.used { text-decoration: underline; }\n"
            "span.used { text-align: center; }\n");
  CssParser parser{dir};
  {
    HalFile css;
    ASSERT_TRUE(css.open(cssPath.c_str(), "rb"));
    ASSERT_TRUE(parser.loadFromStream(css));
  }
  ASSERT_EQ(parser.ruleCount(), 5u);
  ASSERT_TRUE(parser.saveToCache());

  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<body><p class=\"used\">x</p><span>y</span></body>"));
  ASSERT_TRUE(parser.loadFromCache(&set));
  EXPECT_EQ(parser.ruleCount(), 3u);  // p, .used, span.used

  const CssStyle style = parser.resolveStyle("p", "used");
  EXPECT_EQ(style.fontStyle, CssFontStyle::Italic);
  EXPECT_EQ(style.textAlign, CssTextAlign::Right);
  EXPECT_EQ(parser.resolveStyle("span", "used").textAlign, CssTextAlign::Center);

  ASSERT_TRUE(parser.loadFromCache());
  EXPECT_EQ(parser.ruleCount(), 5u);
  parser.deleteCache();
}

TEST(CssSelectorSet, FirstLetterRulesSurviveTheCache) {
  const std::string dir = ::testing::TempDir();
  const std::string cssPath = tempPath("first_letter.css");
  writeFile(cssPath,
            "p.first::first-letter { float: left; initial-letter: 3 2; font-weight: bold; }\n"
            ".x:FIRST-LETTER { initial-letter: 9; }\n"
            "a:hover { font-weight: bold; }\n");
  CssParser parser{dir};
  {
    HalFile css;
    ASSERT_TRUE(css.open(cssPath.c_str(), "rb"));
    ASSERT_TRUE(parser.loadFromStream(css));
  }
  EXPECT_EQ(parser.ruleCount(), 2u);  // :hover stays rejected
  ASSERT_TRUE(parser.saveToCache());

  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<body><p class=\"first x\">x</p></body>"));
  ASSERT_TRUE(parser.loadFromCache(&set));
  ASSERT_TRUE(parser.hasFirstLetterRules());
  const CssStyle letter = parser.resolveStyle("p", "first", CssPseudo::FirstLetter);
  EXPECT_TRUE(letter.floatLeft);
  EXPECT_EQ(letter.initialLetter, 3);
  EXPECT_EQ(letter.fontWeight, CssFontWeight::Bold);
  EXPECT_EQ(parser.resolveStyle("p", "x", CssPseudo::FirstLetter).initialLetter, 6);  // clamped
  // The element's own style is untouched.
  EXPECT_FALSE(parser.resolveStyle("p", "first").defined.floatLeft);
  parser.deleteCache();
}

TEST(CssSelectorSet, FontVariantAndFirstLineSurviveTheCache) {
  const std::string dir = ::testing::TempDir();
  const std::string cssPath = tempPath("font_variant.css");
  writeFile(cssPath,
            ".sc { font-variant: small-caps; }\n"
            ".asc { font-variant-caps: all-small-caps; }\n"
            ".n { font-variant: normal; }\n"
            "p.open::first-line { font-variant: small-caps; }\n"
            "p.legacy:first-line { font-variant: small-caps; }\n");
  CssParser parser{dir};
  {
    HalFile css;
    ASSERT_TRUE(css.open(cssPath.c_str(), "rb"));
    ASSERT_TRUE(parser.loadFromStream(css));
  }
  ASSERT_TRUE(parser.saveToCache());

  CssParser::SelectorSet set;
  ASSERT_TRUE(scanText(set, "<body><p class=\"open legacy sc asc n\">x</p></body>"));
  ASSERT_TRUE(parser.loadFromCache(&set));
  EXPECT_TRUE(parser.hasPseudoRules(CssPseudo::FirstLine));
  EXPECT_FALSE(parser.hasFirstLetterRules());
  EXPECT_EQ(parser.resolveStyle("span", "sc").fontVariant, CssFontVariant::SmallCaps);
  EXPECT_EQ(parser.resolveStyle("span", "asc").fontVariant, CssFontVariant::SmallCaps);
  EXPECT_EQ(parser.resolveStyle("span", "n").fontVariant, CssFontVariant::Normal);
  EXPECT_EQ(parser.resolveStyle("span", "x").fontVariant, CssFontVariant::Unset);
  EXPECT_EQ(parser.resolveStyle("p", "open", CssPseudo::FirstLine).fontVariant, CssFontVariant::SmallCaps);
  EXPECT_EQ(parser.resolveStyle("p", "legacy", CssPseudo::FirstLine).fontVariant, CssFontVariant::SmallCaps);
  // The element itself and its ::first-letter are untouched.
  EXPECT_FALSE(parser.resolveStyle("p", "open").hasFontVariant());
  EXPECT_FALSE(parser.resolveStyle("p", "open", CssPseudo::FirstLetter).hasFontVariant());
  parser.deleteCache();
}

CssFontWeight weightOf(const char* declaration) { return CssParser::parseInlineStyle(declaration).fontWeight; }

TEST(CssFontWeight, SemiboldAndHeavierAreBold) {
  EXPECT_EQ(weightOf("font-weight: 600"), CssFontWeight::Bold);
  EXPECT_EQ(weightOf("font-weight: 700"), CssFontWeight::Bold);
  EXPECT_EQ(weightOf("font-weight: 900"), CssFontWeight::Bold);
  EXPECT_EQ(weightOf("font-weight: bold"), CssFontWeight::Bold);
  EXPECT_EQ(weightOf("font-weight: bolder"), CssFontWeight::Bold);
}

TEST(CssFontWeight, MediumAndLighterAreNormal) {
  EXPECT_EQ(weightOf("font-weight: 500"), CssFontWeight::Normal);
  EXPECT_EQ(weightOf("font-weight: 400"), CssFontWeight::Normal);
  EXPECT_EQ(weightOf("font-weight: 100"), CssFontWeight::Normal);
  EXPECT_EQ(weightOf("font-weight: normal"), CssFontWeight::Normal);
  EXPECT_EQ(weightOf("font-weight: lighter"), CssFontWeight::Normal);
  EXPECT_EQ(weightOf("font-weight: 600px"), CssFontWeight::Normal);  // not a bare number
}

}  // namespace
