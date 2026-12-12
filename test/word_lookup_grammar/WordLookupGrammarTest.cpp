// Grammar patterns stay out of word splitting and are found as stops of their own.

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "HalStorage.h"
#include "WordLookup.h"

namespace {

struct Rec {
  const char* headword;
  uint8_t posFlags;
};

void writeU32(std::string& out, uint32_t v) {
  for (int b = 0; b < 4; b++) out.push_back(static_cast<char>((v >> (8 * b)) & 0xFF));
}

void buildDictionary(const std::filesystem::path& dir, const char* name, std::vector<Rec> recs) {
  std::stable_sort(recs.begin(), recs.end(),
                   [](const Rec& a, const Rec& b) { return std::strcmp(a.headword, b.headword) < 0; });
  std::string idx, dat;
  for (const Rec& r : recs) {
    char hw[DictIndexRecord::HEADWORD_SIZE] = {};
    std::memcpy(hw, r.headword, std::strlen(r.headword));
    idx.append(hw, sizeof(hw));
    writeU32(idx, static_cast<uint32_t>(dat.size()));
    const std::string def = std::string("def of ") + r.headword;
    idx.push_back(static_cast<char>(def.size() & 0xFF));
    idx.push_back(static_cast<char>((def.size() >> 8) & 0xFF));
    idx.push_back(static_cast<char>(255));
    idx.push_back(static_cast<char>(r.posFlags));
    dat += def;
  }
  const auto jp = dir / "dictionaries" / "jp";
  std::filesystem::create_directories(jp);
  const auto write = [&jp](const std::string& file, const std::string& bytes) {
    std::FILE* f = std::fopen((jp / file).string().c_str(), "wb");
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(std::fwrite(bytes.data(), 1, bytes.size(), f), bytes.size());
    std::fclose(f);
  };
  write(std::string(name) + ".idx", idx);
  write(std::string(name) + ".dat", dat);
}

class WordLookupGrammar : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = std::filesystem::temp_directory_path() / ("cp_word_lookup_grammar_" + std::to_string(::getpid()));
    std::filesystem::remove_all(root_);
    constexpr uint8_t OTHER = DictIndexRecord::POS_OTHER;
    buildDictionary(root_, "vocab",
                    {{"食べる", DictIndexRecord::POS_V1},
                     {"前", OTHER},
                     {"机", OTHER},
                     {"思う", DictIndexRecord::POS_V5},
                     {"社長", OTHER},
                     {"帰る", DictIndexRecord::POS_V5},
                     {"お帰り", OTHER},
                     {"なる", DictIndexRecord::POS_V5},
                     {"こちら", OTHER},
                     {"待つ", DictIndexRecord::POS_V5},
                     {"お待ち", OTHER}});
    buildDictionary(root_, "grammar",
                    {{"前に", 0}, {"と思う", 0}, {"ことができる", 0}, {"ば", 0}, {"の前で", 0}, {"まで", 0}});
    testRoot() = root_.string();
    DictIndex::releaseCaches();
  }
  void TearDown() override {
    DictIndex::releaseCaches();
    std::filesystem::remove_all(root_);
  }
  static std::string pattern(const std::string& text) {
    return text.substr(0, WordLookup::grammarPatternAt(text, 0));
  }
  std::filesystem::path root_;
};

}  // namespace

TEST_F(WordLookupGrammar, GrammarNoLongerSplitsWords) {
  WordLookupResult r;
  ASSERT_TRUE(WordLookup::lookup("前に本を", 0, r));
  EXPECT_EQ(r.entry.headword, "前");
  EXPECT_EQ(r.matchLength, std::string("前").size());
}

TEST_F(WordLookupGrammar, FindsTheLongestPattern) {
  EXPECT_EQ(pattern("前に手を洗う"), "前に");
  EXPECT_EQ(pattern("と思う。"), "と思う");
  EXPECT_EQ(pattern("ことができる。"), "ことができる");
}

TEST_F(WordLookupGrammar, ConjugatedPatternsCountThroughTheirDictionaryForm) {
  EXPECT_EQ(pattern("と思った。"), "と思った");
  EXPECT_EQ(pattern("ことができた。"), "ことができた");
  EXPECT_EQ(pattern("ことができない。"), "ことができない");
}

TEST_F(WordLookupGrammar, SingleCharactersAndMissesAreNoPattern) {
  EXPECT_EQ(pattern("ばかり"), "");
  EXPECT_EQ(pattern("手を洗う"), "");
  EXPECT_EQ(pattern(""), "");
}

namespace {
std::pair<std::string, std::string> wordAt(const std::string& text) {
  WordLookupResult r;
  if (!WordLookup::lookup(text, 0, r)) return {"<none>", ""};
  return {r.entry.headword, text.substr(0, r.matchLength)};
}
}  // namespace

TEST_F(WordLookupGrammar, HonorificNiNaruIsTheVerb) {
  EXPECT_EQ(wordAt("お帰りになるまで、"), std::make_pair(std::string("帰る"), std::string("お帰りになる")));
  EXPECT_EQ(wordAt("お帰りになりました。"), std::make_pair(std::string("帰る"), std::string("お帰りになりました")));
  EXPECT_EQ(pattern("まで、こちらで"), "まで");
}

TEST_F(WordLookupGrammar, HumbleProgressiveIsTheVerb) {
  EXPECT_EQ(wordAt("お待ちしております。"), std::make_pair(std::string("待つ"), std::string("お待ちしております")));
}
