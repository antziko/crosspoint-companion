#include <gtest/gtest.h>

#include "util/PageTranslationIndex.h"
#include "util/PictureOnlyPage.h"

using namespace page_translation;

TEST(PageTranslationIndex, HeaderRoundTrip) {
  char line[96];
  formatHeader(line, sizeof(line), Entry{5, 1234, END_OF_CHAPTER});
  Entry e;
  ASSERT_TRUE(parseHeader(line, e));
  EXPECT_EQ(e.spine, 5);
  EXPECT_EQ(e.a, 1234u);
  EXPECT_EQ(e.b, END_OF_CHAPTER);
}

TEST(PageTranslationIndex, HeaderRejectsOtherLines) {
  Entry e;
  EXPECT_FALSE(parseHeader("## Chapter 3", e));
  EXPECT_FALSE(parseHeader("<!-- xl v=2 s=1 a=0 b=10 lang=en -->", e));   // unknown version
  EXPECT_FALSE(parseHeader("<!-- xl v=1 s=1 a=10 b=10 lang=en -->", e));  // empty range
  EXPECT_TRUE(parseHeader("<!-- xl v=1 s=1 a=0 b=10 lang=en -->\r", e));  // CRLF from a PC edit
}

TEST(PageTranslationIndex, InsertKeepsReadingOrder) {
  std::vector<Entry> entries = {{3, 900, 1200}};  // page 9 first
  const size_t pos = insertPos(entries, 3, 700);  // then page 7
  EXPECT_EQ(pos, 0u);
  entries.insert(entries.begin() + pos, Entry{3, 700, 900});
  EXPECT_EQ(insertPos(entries, 2, 5000), 0u);  // an earlier chapter goes first
  EXPECT_EQ(insertPos(entries, 4, 0), 2u);     // a later one last
}

TEST(PageTranslationIndex, Coverage) {
  const std::vector<Entry> entries = {{1, 100, 200}, {1, 200, 300}, {2, 0, 50}};
  EXPECT_EQ(coverage(entries, 1, 100, 200), Coverage::Full);
  EXPECT_EQ(coverage(entries, 1, 120, 280), Coverage::Full);     // adjacent entries join
  EXPECT_EQ(coverage(entries, 1, 250, 400), Coverage::Partial);  // a bigger page after a re-layout
  EXPECT_EQ(coverage(entries, 1, 50, 150), Coverage::Partial);
  EXPECT_EQ(coverage(entries, 1, 300, 400), Coverage::None);  // touching is not overlapping
  EXPECT_EQ(coverage(entries, 3, 0, 50), Coverage::None);
  EXPECT_EQ(coverage(entries, 2, 10, 10), Coverage::Full);  // only the start known
}

TEST(PageTranslationIndex, CoverageWithGap) {
  const std::vector<Entry> entries = {{1, 0, 100}, {1, 150, 300}};
  EXPECT_EQ(coverage(entries, 1, 0, 300), Coverage::Partial);
}

TEST(PageTranslationIndex, TextMatchesAcrossLayouts) {
  // Horizontal joins with guessed spaces and paragraph lines; vertical has neither.
  EXPECT_TRUE(textMatches("彼は 学校へ 行った。\n次の日", "彼は学校へ行った。次の日"));
  EXPECT_TRUE(textMatches("He went.\nThen he came back.", "He went. Then he came back."));
}

TEST(PageTranslationIndex, TextMatchesPartialPieces) {
  const std::string page = "The second page begins here and keeps going for a while longer than this.";
  // A saved piece that started earlier (bigger page in another layout) holds this page's start.
  EXPECT_TRUE(textMatches("Earlier text. " + page, page));
  // One that starts partway down this page.
  EXPECT_TRUE(textMatches("keeps going for a while longer than this. And more after.", page));
  // Moved offsets: a different passage.
  EXPECT_FALSE(textMatches("Something else entirely, from another chapter of the book.", page));
  EXPECT_FALSE(textMatches("", page));
}

TEST(PageTranslationIndex, IncompleteFlagRoundTrips) {
  char line[96];
  Entry in{2, 10, 90};
  in.incomplete = true;
  formatHeader(line, sizeof(line), in);
  Entry out;
  ASSERT_TRUE(parseHeader(line, out));
  EXPECT_TRUE(out.incomplete);
  ASSERT_TRUE(parseHeader("<!-- xl v=1 s=2 a=10 b=90 lang=en -->", out));
  EXPECT_FALSE(out.incomplete);
  EXPECT_TRUE(anyIncomplete({in}, 2, 50, 60));
  EXPECT_FALSE(anyIncomplete({in}, 2, 90, 100));
}

TEST(PageTranslationIndex, CountsSourceSentences) {
  // The device page that came back short: a fragment, then two paragraphs.
  EXPECT_EQ(countSourceSentences("分。他回头朝窃窃私语的人群看了一眼，似乎想听他们说点什么，后来又改变了主意。\n"
                                 "他急忙冲到马路对面，回到办公室。他放下话筒，摸着胡须，琢磨起来……不，他太愚蠢了。"
                                 "波特并不是一个稀有的姓，肯定有许多人姓波特，而且有儿子叫哈"),
            6u);
  EXPECT_EQ(countSourceSentences("He went. \"Why?\" she asked... Then nothing"), 4u);
  EXPECT_EQ(countSourceSentences("「行こう。」\n彼は言った。"), 2u);  // closing quotes are not a sentence
  EXPECT_EQ(countSourceSentences(""), 0u);
}

TEST(PageTranslationIndex, ReadsTranslationNumbering) {
  EXPECT_EQ(maxSentenceNumber("1. minutes.\n2. He turned back."), 2u);
  EXPECT_EQ(maxSentenceNumber("1) a\n  12. b\nno number\n3. c"), 12u);
  EXPECT_EQ(maxSentenceNumber("Just prose, no numbers. 4. inside a line"), 0u);
}

TEST(PageTranslationIndex, BracketedNumbers) {
  // The model may copy the source's "[N]" marks.
  EXPECT_EQ(missingNumbers("[1]. At the lot.\n[2]. Mr. Dursley sat.\n[3] If he hadn't.", 3), 0u);
  EXPECT_EQ(maxSentenceNumber("[12]. x"), 12u);
  EXPECT_EQ(normalizeNumbering("[1]. At the lot.\n[2]Mr. Dursley\n3. Plain\n[x] not"),
            "1. At the lot.\n2. Mr. Dursley\n3. Plain\n[x] not");
  EXPECT_EQ(missingNumbers("[1 no close\n", 1), 1u);
}

TEST(PageTranslationIndex, MissingNumbers) {
  EXPECT_EQ(missingNumbers("1. a\n2. b\n3. c", 3), 0u);
  EXPECT_EQ(missingNumbers("1. a\n3. c", 3), 1u);  // one skipped in the middle
  EXPECT_EQ(missingNumbers("1. a\n2. b", 4), 2u);  // cut short
  EXPECT_EQ(missingNumbers("No numbers at all.", 2), 2u);
  EXPECT_EQ(missingNumbers("1. a\n9. b", 2), 1u);  // out of range ignored
  EXPECT_EQ(missingNumbers("", 0), 0u);
}

TEST(PageTranslationIndex, MergedSentencesCoverTheirRange) {
  // Two sentences the model could only translate as one ("拜托，拜托了。" -> ", thank you").
  EXPECT_EQ(missingNumbers("1-2. Proud to say they were normal, thank you.\n3. c", 3), 0u);
  EXPECT_EQ(missingNumbers("1. a\n2\xE2\x80\x93"
                           "3. b\n4. c",
                           4),
            0u);  // en dash
  EXPECT_EQ(missingNumbers("[1-2] a\n3. c", 3), 0u);
  EXPECT_EQ(missingNumbers("1-2. a", 4), 2u);     // still cut short
  EXPECT_EQ(missingNumbers("2-1. a", 2), 2u);     // backwards: not a range, not a number
  EXPECT_EQ(missingNumbers("1-30. a", 30), 30u);  // too wide to be a merge: not read
  EXPECT_EQ(maxSentenceNumber("1. a\n2-4. b"), 4u);
  EXPECT_EQ(normalizeNumbering("[2-3]. a\n4\xE2\x80\x93"
                               "5) b\n6-7. c"),
            "2-3. a\n4-5. b\n6-7. c");
}

TEST(PageTranslationIndex, ListNumberingKeepsSentenceNumbers) {
  // A merged line is item 2; the list after it restarts at 4 with the other delimiter.
  EXPECT_EQ(listNumbering("1. a\n2-3. b\n4. c\n5. d"), "1. a\n2. b\n\n4) c\n5) d");
  EXPECT_EQ(listNumbering("1-2. a\n3. b\n4. c\n5. d\n6-7. e"), "1. a\n\n3) b\n4) c\n5) d\n6) e");
  // A real gap restarts the same way, so no line takes another sentence's number.
  EXPECT_EQ(listNumbering("1. a\n2. b\n4. c"), "1. a\n2. b\n\n4) c");
  // Unchanged when nothing jumps; idempotent when read back.
  EXPECT_EQ(listNumbering("1. a\n2. b"), "1. a\n2. b");
  const std::string once = listNumbering("1-2. a\n3. b\n5. c");
  EXPECT_EQ(once, "1. a\n\n3) b\n\n5. c");
  EXPECT_EQ(listNumbering(once), once);
}

TEST(PageTranslationIndex, JsonArrayReply) {
  std::vector<std::string> out;
  ASSERT_TRUE(jsonStringArray(R"(["The Dursleys were normal.", "Thank you very much.", "Line\nbreak \"q\" é"])", out));
  ASSERT_EQ(out.size(), 3u);
  EXPECT_EQ(out[1], "Thank you very much.");
  EXPECT_EQ(out[2], "Line\nbreak \"q\" \xC3\xA9");
  // Cut off mid-string: the finished strings stay.
  ASSERT_TRUE(jsonStringArray(R"(["one", "two", "thr)", out));
  EXPECT_EQ(out.size(), 2u);
  // Fenced despite the JSON mime type, and a surrogate pair.
  ASSERT_TRUE(jsonStringArray("```json\n[\"\\ud83d\\ude00\"]\n```", out));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0], "\xF0\x9F\x98\x80");
  EXPECT_FALSE(jsonStringArray("1. Not JSON at all.", out));
  ASSERT_TRUE(jsonStringArray("[]", out));
  EXPECT_TRUE(out.empty());
}

TEST(PageTranslationIndex, NumberedLinesFromSentences) {
  EXPECT_EQ(numberedLines({"a", "b\nc", "3. d"}), "1. a\n2. b c\n3. d");
  // An empty entry gets no line, so it still counts as untranslated.
  const std::string lines = numberedLines({"a", "  ", "c"});
  EXPECT_EQ(lines, "1. a\n3. c");
  EXPECT_EQ(missingNumbers(lines, 3), 1u);
  // A number that is not its own stays part of the text.
  EXPECT_EQ(numberedLines({"5. items"}), "1. 5. items");
}

TEST(PageTranslationIndex, RelabelMergedLines) {
  // The published edition's five sentences over the source's seven.
  std::string text = "1. Normal, thank you.\n2. Not mysterious.\n3. Drills.\n4. No neck.\n5. Twice the neck.";
  ASSERT_TRUE(relabelLines(text, {"1-2", "3", "4", "5", "6-7"}, 7));
  EXPECT_EQ(text, "1-2. Normal, thank you.\n3. Not mysterious.\n4. Drills.\n5. No neck.\n6-7. Twice the neck.");
  EXPECT_EQ(missingNumbers(text, 7), 0u);
  // A sentence nobody covered stays missing.
  text = "1. a\n2. b";
  ASSERT_TRUE(relabelLines(text, {"1", "3"}, 3));
  EXPECT_EQ(missingNumbers(text, 3), 1u);
}

TEST(PageTranslationIndex, RelabelRejectsBadLabels) {
  const std::string original = "1. a\n2. b";
  std::string text = original;
  EXPECT_FALSE(relabelLines(text, {"1"}, 3));         // count differs
  EXPECT_FALSE(relabelLines(text, {"2", "1"}, 3));    // backwards
  EXPECT_FALSE(relabelLines(text, {"1-2", "2"}, 3));  // overlap
  EXPECT_FALSE(relabelLines(text, {"1", "4"}, 3));    // past the source
  EXPECT_FALSE(relabelLines(text, {"1", "two"}, 3));  // not a number
  EXPECT_FALSE(relabelLines(text, {"1", "2-1"}, 3));  // empty range
  EXPECT_EQ(text, original);
}

TEST(PageTranslationIndex, PictureOnlyPageImages) {
  const std::string svg =
      "<html><head><title>A long book title that is not body text at all, really quite long indeed</title></head>"
      "<body><div><svg><image width=\"600\" xlink:href=\"../Images/chap1.jpg\"/></svg></div></body></html>";
  const auto refs = page_translation::pictureOnlyImages(svg);
  ASSERT_EQ(refs.size(), 1u);
  EXPECT_EQ(refs[0], "../Images/chap1.jpg");
  // A short title beside the picture still counts as a picture page.
  const auto titled = page_translation::pictureOnlyImages(
      "<body><h1>\xE7\xAC\xAC\xE4\xB8\x80\xE7\xAB\xA0&nbsp;</h1><p><img src='a.png'/></p></body>");
  ASSERT_EQ(titled.size(), 1u);
  EXPECT_EQ(titled[0], "a.png");
  // A chapter that ends with a picture keeps it.
  std::string chapter = "<body>";
  for (int i = 0; i < 20; i++) chapter += "<p>Some sentence of the chapter.</p>";
  chapter += "<img src=\"end.jpg\"/></body>";
  EXPECT_TRUE(page_translation::pictureOnlyImages(chapter).empty());
}

TEST(PageTranslationIndex, HeaderCarriesTimeAndModel) {
  char line[160];
  formatHeader(line, sizeof(line), Entry{7, 100, 200}, 1796313077u, "gemini-3.5-flash-lite");
  Entry e;
  ASSERT_TRUE(parseHeader(line, e));
  EXPECT_EQ(e.a, 100u);
  uint32_t t = 0;
  char model[40];
  parseHeaderInfo(line, t, model, sizeof(model));
  EXPECT_EQ(t, 1796313077u);
  EXPECT_STREQ(model, "gemini-3.5-flash-lite");
  // An older entry has neither.
  parseHeaderInfo("<!-- xl v=1 s=7 a=100 b=200 lang=en -->", t, model, sizeof(model));
  EXPECT_EQ(t, 0u);
  EXPECT_STREQ(model, "");
  // A model with no clock.
  formatHeader(line, sizeof(line), Entry{7, 100, 200}, 0, "m1");
  parseHeaderInfo(line, t, model, sizeof(model));
  EXPECT_EQ(t, 0u);
  EXPECT_STREQ(model, "m1");
}
