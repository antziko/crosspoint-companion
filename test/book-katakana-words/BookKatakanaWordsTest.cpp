#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "HalStorage.h"
#include "util/BookKatakanaWords.h"

namespace {

using BookKatakanaWords::isListWord;
using BookKatakanaWords::wordOfLine;

int spanAt(const std::vector<RubyGlossary::SpanKey>& keys, const std::string& text) {
  return RubyGlossary::longestKeyAt(keys, text, BookKatakanaWords::kMaxChars);
}

class BookKatakanaWordsLoad : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = std::filesystem::temp_directory_path() /
            ("kata-test-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "-" +
             ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::filesystem::create_directories(root_ / "books");
    Storage.setRoot(root_.string());
  }
  void TearDown() override { std::filesystem::remove_all(root_); }
  void writeList(const std::string& text) { std::ofstream(root_ / "books" / "hp.katakana", std::ios::binary) << text; }
  std::filesystem::path root_;
};

}  // namespace

TEST(BookKatakanaWords, WordOfLineStripsCommentAndSpace) {
  EXPECT_EQ(wordOfLine("ハリー  # 1662"), "ハリー");
  EXPECT_EQ(wordOfLine("  ロン\r"), "ロン");
  EXPECT_EQ(wordOfLine("# header"), "");
  EXPECT_EQ(wordOfLine(""), "");
  EXPECT_EQ(wordOfLine("ダンブルドア = Dumbledore, headmaster  # 164"), "ダンブルドア");
  EXPECT_EQ(wordOfLine("マグル=Muggle"), "マグル");
}

TEST(BookKatakanaWords, IsListWordAcceptsKatakanaAndNakaguro) {
  uint8_t chars = 0;
  EXPECT_TRUE(isListWord("ダーズリー", chars));
  EXPECT_EQ(chars, 5);
  EXPECT_TRUE(isListWord("ハーマイオニー・グレンジャー", chars));
  EXPECT_EQ(chars, 14);
}

TEST(BookKatakanaWords, IsListWordRejectsOthers) {
  uint8_t chars = 0;
  EXPECT_FALSE(isListWord("ハ", chars));                                  // one character
  EXPECT_FALSE(isListWord("ーー", chars));                                // only long-vowel marks
  EXPECT_FALSE(isListWord("ハリーの", chars));                            // hiragana
  EXPECT_FALSE(isListWord("・ハリー", chars));                            // leading ・
  EXPECT_FALSE(isListWord("ハリー・", chars));                            // trailing ・
  EXPECT_FALSE(isListWord("ハリー・・ロン", chars));                      // doubled ・
  EXPECT_FALSE(isListWord("Harry", chars));                               // Latin
  EXPECT_TRUE(isListWord("アイウエオカキクケコサシスセソタ", chars));     // 16 characters
  EXPECT_FALSE(isListWord("アイウエオカキクケコサシスセソタチ", chars));  // 17 characters
}

TEST(BookKatakanaWords, ListPathReplacesExtension) {
  EXPECT_EQ(BookKatakanaWords::listPathFor("/books/(x) ハリー.epub"), "/books/(x) ハリー.katakana");
  EXPECT_EQ(BookKatakanaWords::listPathFor("/a.b/book"), "/a.b/book.katakana");
  EXPECT_EQ(BookKatakanaWords::listPathFor(""), "");
}

TEST_F(BookKatakanaWordsLoad, LoadsWordsAndMatchesLongest) {
  writeList("# list\nハリー  # 10\nハリー・ポッター  # 5\nダーズリー\nnot a word\nハリーの\n");
  std::vector<RubyGlossary::SpanKey> keys;
  const uint32_t fp = BookKatakanaWords::load("/books/hp.epub", keys);
  EXPECT_NE(fp, 0u);
  ASSERT_EQ(keys.size(), 3u);
  EXPECT_EQ(spanAt(keys, "ハリー・ポッターは"), 8);
  EXPECT_EQ(spanAt(keys, "ハリーは"), 3);
  EXPECT_EQ(spanAt(keys, "ダーズリー家"), 5);
  EXPECT_EQ(spanAt(keys, "ロンは"), 0);
}

TEST_F(BookKatakanaWordsLoad, LastLineWithoutNewline) {
  writeList("ロン\nダーズリー");
  std::vector<RubyGlossary::SpanKey> keys;
  BookKatakanaWords::load("/books/hp.epub", keys);
  EXPECT_EQ(keys.size(), 2u);
}

// A long note must not cost the word: the line reader keeps only a line's start.
TEST_F(BookKatakanaWordsLoad, LongNoteKeepsTheWord) {
  writeList(
      "ディーダラス・ディグル = Dedalus Diggle, a wizard who once bowed to Harry in a shop  # 4 no-dict\n"
      "ノルウェー・リッジバック = Norwegian Ridgeback, the breed of Hagrid's dragon Norbert  # 3\n" +
      std::string(300, 'x') + "\nロン\n");
  std::vector<RubyGlossary::SpanKey> keys;
  BookKatakanaWords::load("/books/hp.epub", keys);
  EXPECT_EQ(keys.size(), 3u);
  EXPECT_EQ(spanAt(keys, "ディーダラス・ディグルは"), 11);
  EXPECT_EQ(spanAt(keys, "ノルウェー・リッジバック"), 12);
}

TEST_F(BookKatakanaWordsLoad, EditedListChangesFingerprint) {
  std::vector<RubyGlossary::SpanKey> keys;
  writeList("ハリー\nロン\n");
  const uint32_t a = BookKatakanaWords::load("/books/hp.epub", keys);
  writeList("ハリー\nネビル\n");
  const uint32_t b = BookKatakanaWords::load("/books/hp.epub", keys);
  EXPECT_NE(a, b);
}

TEST_F(BookKatakanaWordsLoad, NoListLoadsNothing) {
  std::vector<RubyGlossary::SpanKey> keys{1, 2};
  EXPECT_EQ(BookKatakanaWords::load("/books/none.epub", keys), 0u);
  EXPECT_TRUE(keys.empty());
}

TEST(BookKatakanaWords, IsListWordAcceptsHanziNames) {
  uint8_t chars = 0;
  EXPECT_TRUE(isListWord("邓布利多", chars));
  EXPECT_EQ(chars, 4);
  EXPECT_TRUE(isListWord("阿不思·邓布利多", chars));
  EXPECT_EQ(chars, 8);
  EXPECT_TRUE(isListWord("敏西－波平顿", chars));
  EXPECT_TRUE(isListWord("敏西-波平顿", chars));
  EXPECT_TRUE(isListWord("贝拉特里克斯·莱斯特兰奇", chars));
  EXPECT_EQ(chars, 12);
}

TEST(BookKatakanaWords, IsListWordRejectsBadHanziNames) {
  uint8_t chars = 0;
  EXPECT_FALSE(isListWord("邓", chars));              // one character
  EXPECT_FALSE(isListWord("·邓布利多", chars));       // leading joiner
  EXPECT_FALSE(isListWord("邓布利多·", chars));       // trailing joiner
  EXPECT_FALSE(isListWord("阿不思··邓", chars));      // doubled joiner
  EXPECT_FALSE(isListWord("哈利波特a", chars));       // Latin
  EXPECT_FALSE(isListWord("!本赛季", chars));         // a dropped word
  EXPECT_FALSE(isListWord("哈利・ポッター", chars));  // hanzi and katakana mixed
}

TEST(BookKatakanaWords, NormalizeJoinersSpellsEveryDotAlike) {
  char buf[64];
  const auto norm = [&](const char* w) {
    return std::string(buf, BookKatakanaWords::normalizeJoiners(w, buf, sizeof(buf)));
  };
  EXPECT_EQ(norm("阿不思•邓布利多"), "阿不思·邓布利多");
  EXPECT_EQ(norm("阿不思‧邓布利多"), "阿不思·邓布利多");
  EXPECT_EQ(norm("敏西-波平顿"), "敏西－波平顿");
  EXPECT_EQ(norm("敏西–波平顿"), "敏西－波平顿");
}

TEST(BookKatakanaWords, NamesPathReplacesExtension) {
  EXPECT_EQ(BookKatakanaWords::namesPathFor("/books/哈利.epub"), "/books/哈利.names");
  EXPECT_EQ(BookKatakanaWords::namesPathFor(""), "");
}

TEST(BookKatakanaWords, TranslationsBookUsesOriginalLists) {
  EXPECT_EQ(BookKatakanaWords::namesPathFor("/books/哈利.translations.md"), "/books/哈利.names");
  EXPECT_EQ(BookKatakanaWords::listPathFor("/books/hp.Translations.MD"), "/books/hp.katakana");
  EXPECT_EQ(BookKatakanaWords::listPathFor("/books/notes.md"), "/books/notes.katakana");
}

TEST_F(BookKatakanaWordsLoad, LoadsNamesBesideKatakana) {
  writeList("ハリー\n");
  std::ofstream(root_ / "books" / "hp.names", std::ios::binary)
      << "# names\n邓布利多 = Dumbledore  # 4080\n阿不思·邓布利多 = Albus Dumbledore  # 50\n敏西-波平顿  # 2\n"
         "!本赛季\n\n# --- dropped\n";
  std::vector<RubyGlossary::SpanKey> keys;
  EXPECT_NE(BookKatakanaWords::load("/books/hp.epub", keys), 0u);
  EXPECT_EQ(keys.size(), 4u);
  EXPECT_EQ(spanAt(keys, "邓布利多说"), 4);
  EXPECT_EQ(spanAt(keys, "阿不思·邓布利多说"), 8);
  EXPECT_EQ(spanAt(keys, "敏西－波平顿的"), 6);  // the scan spells joiners as normalizeJoiners does
  EXPECT_EQ(spanAt(keys, "本赛季"), 0);
}

TEST_F(BookKatakanaWordsLoad, NamesAloneLoad) {
  std::ofstream(root_ / "books" / "hp.names", std::ios::binary) << "赫敏\n海格\n";
  std::vector<RubyGlossary::SpanKey> keys;
  EXPECT_NE(BookKatakanaWords::load("/books/hp.epub", keys), 0u);
  EXPECT_EQ(keys.size(), 2u);
}
