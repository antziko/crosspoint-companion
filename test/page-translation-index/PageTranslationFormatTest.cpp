#include <gtest/gtest.h>

#include "util/PageTranslationFormat.h"

using namespace page_translation;

TEST(PageTranslationFormat, NumbersSentencesLikeTheCount) {
  const std::string text = "他走进房间。窗外下着雨。\n「行こう。」彼は言った。";
  unsigned n = 0;
  const std::string marked = numberSentences(text, "[", "]", &n);
  EXPECT_EQ(n, countSourceSentences(text));
  EXPECT_EQ(marked, "[1]他走进房间。[2]窗外下着雨。\n[3]「行こう。」[4]彼は言った。");
  EXPECT_EQ(numberSentences("He went. \"Why?\" she asked", "[", "]"), "[1]He went. [2]\"Why?\" [3]she asked");
}

TEST(PageTranslationFormat, StripsMarks) {
  EXPECT_EQ(stripSentenceMarks("<sup lang=\"en\">1</sup>他走。<sup>12</sup>雨。"), "他走。雨。");
  EXPECT_EQ(stripSentenceMarks("<b lang=\"en\">[1]</b>他走。<b>[12]</b>雨。<b>强</b>"), "他走。雨。<b>强</b>");
  EXPECT_EQ(stripSentenceMarks("<sup lang=\"en\" style=\"font-size:0.75em\"><b>[4]</b></sup>他走。<sup>x</sup>"),
            "他走。<sup>x</sup>");
  EXPECT_EQ(stripSentenceMarks("<sup><b>①</b></sup>他走。<sup><b>㉑</b></sup>雨。<sup><b>51</b></sup>风。<b>强</b>"),
            "他走。雨。风。<b>强</b>");
  EXPECT_EQ(stripSentenceMarks("x<sup>a</sup>y"), "x<sup>a</sup>y");  // not a number
}

TEST(PageTranslationFormat, Snippet) {
  EXPECT_EQ(headingSnippet("他走进房间。窗外下着雨。桌上放着一封信"), "他走进房间。窗外下着雨。桌上放…");
  EXPECT_EQ(headingSnippet("# He *walked*\ninto"), "He walked into");
}

EntryData sample() {
  EntryData d;
  d.range = {5, 1234, 2310, false};
  d.savedAt = 0;
  d.model = "gemini-3.5-flash-lite";
  d.chapter = "第三章";
  d.page = 7;
  d.pageCount = 22;
  d.percent = 41;
  d.vertical = true;
  d.numbered = true;
  d.original = "他走进房间。窗外下着雨。\n#3 第二段。";
  d.translated = "1. He walked into the room.\n2. It was raining.\n3. #3 Second paragraph.";
  return d;
}

TEST(PageTranslationFormat, EntryRoundTrip) {
  const EntryData in = sample();
  const std::string md = renderEntry(in, true, "zh");
  EXPECT_NE(md.find("\n## 第三章\n"), std::string::npos);
  EXPECT_NE(md.find("<div lang=\"zh\" style=\"break-before:page\">"), std::string::npos);
  EXPECT_NE(md.find("### 41% · 他走进房间。"), std::string::npos);
  EXPECT_NE(md.find("<sup><b>①</b></sup>他走进房间。<sup><b>②</b></sup>窗外下着雨。"), std::string::npos);
  EXPECT_NE(md.find("\\#<sup><b>③</b></sup>3"), std::string::npos);  // a heading-like line is escaped
  EXPECT_NE(md.find("*gemini-3.5-flash-lite · p.7/22 · vertical*"), std::string::npos);
  EXPECT_NE(md.find("<div lang=\"en\" style=\"break-before:page\">\n\n1. He walked"), std::string::npos);

  EntryData out;
  ASSERT_TRUE(parseEntry(md, out));
  EXPECT_EQ(out.range.spine, 5u);
  EXPECT_EQ(out.range.a, 1234u);
  EXPECT_EQ(out.chapter, "第三章");
  EXPECT_EQ(out.page, 7u);
  EXPECT_EQ(out.pageCount, 22u);
  EXPECT_EQ(out.percent, 41u);
  EXPECT_TRUE(out.vertical);
  EXPECT_TRUE(out.numbered);
  EXPECT_EQ(out.model, "gemini-3.5-flash-lite");
  EXPECT_EQ(out.original, in.original);
  EXPECT_EQ(out.translated, in.translated);
  // Rendered again it is the same bytes.
  EXPECT_EQ(renderEntry(out, true, "zh"), md);
}

TEST(PageTranslationFormat, MergedLineRoundTrip) {
  EntryData in = sample();
  in.translated = "1-2. He walked into the room as it rained.\n3. #3 Second paragraph.";
  const std::string md = renderEntry(in, true, "zh");
  EXPECT_NE(md.find("\n\n1-2. He walked into the room as it rained.\n\n3. #3"), std::string::npos) << md;
  EntryData out;
  ASSERT_TRUE(parseEntry(md, out));
  EXPECT_EQ(missingNumbers(out.translated, 3), 0u);
  EXPECT_EQ(renderEntry(out, true, "zh"), md);
}

TEST(PageTranslationFormat, ImagesRoundTrip) {
  EntryData in = sample();
  in.images = {"My Book.translations/s5-fig 1.jpg", "My Book.translations/s5-b.png"};
  const std::string md = renderEntry(in, true, "zh");
  EXPECT_NE(md.find("![](<My Book.translations/s5-fig 1.jpg>)\n\n"), std::string::npos);
  // The pictures sit under the chapter heading; the page heading and original start the next page.
  EXPECT_NE(md.find("s5-b.png>)\n\n<div style=\"break-before:page\">\n\n### "), std::string::npos) << md;
  EntryData out;
  ASSERT_TRUE(parseEntry(md, out));
  EXPECT_EQ(out.images, in.images);
  EXPECT_EQ(out.original, in.original);  // not part of the text
  EXPECT_EQ(renderEntry(out, true, "zh"), md);
}

TEST(PageTranslationFormat, EntryWithoutChapterHeading) {
  const std::string md = renderEntry(sample(), false, "zh");
  EXPECT_EQ(md.find("\n## "), std::string::npos);
  EntryData out;
  ASSERT_TRUE(parseEntry(md, out));
  EXPECT_EQ(out.chapter, "");
}

TEST(PageTranslationFormat, ReadsTheEarlierFormat) {
  const std::string md =
      "\n## 第三章 · 41% · p.7/22 (vertical) (incomplete)\n"
      "<!-- xl v=1 s=5 a=1234 b=2310 lang=en inc=1 t=1796313077 m=m1 -->\n\n"
      "*2026-12-03 23:48 · m1*\n\n"
      "> 他走进房间。\n>\n> 第二段。\n\n"
      "1. He walked.\n2. Second.\n\n---\n";
  EntryData out;
  ASSERT_TRUE(parseEntry(md, out));
  EXPECT_EQ(out.chapter, "第三章");
  EXPECT_EQ(out.percent, 41u);
  EXPECT_EQ(out.page, 7u);
  EXPECT_EQ(out.pageCount, 22u);
  EXPECT_TRUE(out.vertical);
  EXPECT_TRUE(out.range.incomplete);
  EXPECT_FALSE(out.numbered);
  EXPECT_EQ(out.savedAt, 1796313077u);
  EXPECT_EQ(out.original, "他走进房间。\n第二段。");
  EXPECT_EQ(out.translated, "1. He walked.\n2. Second.");
}

TEST(PageTranslationFormat, PreambleHasLanguage) {
  const std::string p = renderPreamble("三体", "刘慈欣", "zh");
  EXPECT_EQ(p.rfind("---\ntitle: \"三体 (Translation)\"\nauthor: \"刘慈欣\"\nlanguage: zh\nheading-size: "
                    "text\nxl-format: 8\n---\n",
                    0),
            0u);
  EXPECT_NE(p.find("<div lang=\"en\">"), std::string::npos);
}

TEST(PageTranslationFormat, GuessesLanguage) {
  EXPECT_STREQ(guessLanguage("彼は言った"), "ja");
  EXPECT_STREQ(guessLanguage("他走了"), "zh");
  EXPECT_STREQ(guessLanguage("plain"), "");
}

TEST(PageTranslationFormat, FuriganaStayInTheOriginalOnly) {
  const std::string text = "<ruby>漢字<rt>かんじ</rt></ruby>を読む。「<ruby>本<rt>ほん</rt></ruby>だ。」";
  EXPECT_EQ(stripRuby(text), "漢字を読む。「本だ。」");
  // A sentence's mark goes before its <ruby> (and its opening quote), never into the base or reading.
  EXPECT_EQ(numberSentences(text, "[", "]"),
            "[1]<ruby>漢字<rt>かんじ</rt></ruby>を読む。[2]「<ruby>本<rt>ほん</rt></ruby>だ。」");
  unsigned count = 0;
  numberSentences(text, "[", "]", &count);
  EXPECT_EQ(count, countSourceSentences(stripRuby(text)));
}
