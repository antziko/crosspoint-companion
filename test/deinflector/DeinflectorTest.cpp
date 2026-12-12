// Deinflector (verbatim from matcha-reader): conjugated forms reach their dictionary form, which
// word-select looks up when the surface form misses.
#include <gtest/gtest.h>

#include <string>

#include "Deinflector.h"

namespace {

bool hasCandidate(const char* surface, const char* expected) {
  for (const auto& c : Deinflector::deinflect(surface)) {
    if (c.text == expected) return true;
  }
  return false;
}

}  // namespace

TEST(Deinflector, GodanPast) { EXPECT_TRUE(hasCandidate("使った", "使う")); }

TEST(Deinflector, IchidanPolitePast) { EXPECT_TRUE(hasCandidate("食べました", "食べる")); }

TEST(Deinflector, AdjectivePast) { EXPECT_TRUE(hasCandidate("美しかった", "美しい")); }

TEST(Deinflector, SuruPassiveProgressive) { EXPECT_TRUE(hasCandidate("されていた", "する")); }

TEST(Deinflector, Negative) { EXPECT_TRUE(hasCandidate("読まない", "読む")); }

TEST(Deinflector, SurfaceComesFirst) {
  const auto c = Deinflector::deinflect("使った");
  ASSERT_FALSE(c.empty());
  EXPECT_EQ(c.front().text, "使った");
}

// The gloss box probes only the first few candidates (skipping the surface form).
TEST(Deinflector, IchidanNegativeIsAnEarlyCandidate) {
  int rank = 0;
  for (const auto& c : Deinflector::deinflect("認めない")) {
    if (c.text == "認めない") continue;
    if (c.text == "認める") break;
    rank++;
  }
  EXPECT_LT(rank, 6);
}

namespace {

int rankOf(const char* surface, const char* expected) {
  int rank = 0;
  for (const auto& c : Deinflector::deinflect(surface)) {
    if (c.text == surface) continue;
    if (c.text == expected) return rank;
    rank++;
  }
  return -1;
}

}  // namespace

// Each miss is an SD probe: the common class comes first and impossible stems never appear.
TEST(Deinflector, AmbiguousPastTriesCommonClassesFirst) {
  EXPECT_FALSE(hasCandidate("思った", "思っる")) << "an ichidan stem never ends in っ";
  EXPECT_FALSE(hasCandidate("死んだ", "死んる")) << "nor in ん";
  EXPECT_LT(rankOf("思った", "思う"), rankOf("思った", "思つ"));
  EXPECT_LT(rankOf("帰った", "帰る"), rankOf("帰った", "帰つ"));
  EXPECT_LE(rankOf("思った", "思う"), 1);
  EXPECT_LT(rankOf("読んだ", "読む"), rankOf("読んだ", "読ぬ"));
  EXPECT_TRUE(hasCandidate("待った", "待つ"));
  EXPECT_TRUE(hasCandidate("死んだ", "死ぬ"));
  EXPECT_TRUE(hasCandidate("食べた", "食べる"));
}

TEST(Deinflector, TeFormOfTheProgressiveSurvivesTheStemFilter) {
  // 待ってて -> 待ってる: the る follows て, not っ, so it is a real ichidan form.
  EXPECT_TRUE(hasCandidate("待ってて", "待ってる"));
}

TEST(Deinflector, NegativePastReachesTheVerbWithinTheProbeBudget) {
  // The gloss box probes six candidates: 気がつく must be among them.
  EXPECT_LE(rankOf("気がつかなかった", "気がつかない"), 0);
  EXPECT_LE(rankOf("気がつかなかった", "気がつく"), 3);
  EXPECT_FALSE(hasCandidate("気がつかなかった", "気がつかなかる")) << "noise on a なかった ending";
  EXPECT_TRUE(hasCandidate("少なかった", "少ない"));
  EXPECT_TRUE(hasCandidate("分かった", "分かる"));
}

namespace {

// Labels of the first candidate reaching `base` (the one a first-match lookup would take).
std::string labelsFor(const char* surface, const char* base) {
  const auto results = Deinflector::deinflect(surface);
  for (size_t i = 0; i < results.size(); i++) {
    if (results[i].text != base) continue;
    char buf[96];
    Deinflector::describe(results, i, buf, sizeof(buf));
    return buf;
  }
  return "<no candidate>";
}

}  // namespace

TEST(DeinflectorLabels, SurfaceHasNone) { EXPECT_EQ(labelsFor("食べる", "食べる"), ""); }

TEST(DeinflectorLabels, InnermostFormFirst) {
  EXPECT_EQ(labelsFor("食べなかった", "食べる"), "negative · past");
  EXPECT_EQ(labelsFor("書かなかった", "書く"), "negative · past");
  EXPECT_EQ(labelsFor("食べさせられなかった", "食べる"), "causative · passive/potential · negative · past");
}

TEST(DeinflectorLabels, CommonForms) {
  EXPECT_EQ(labelsFor("置いた", "置く"), "past");
  EXPECT_EQ(labelsFor("書いて", "書く"), "te-form");
  EXPECT_EQ(labelsFor("割れました", "割れる"), "polite · past");
  EXPECT_EQ(labelsFor("会います", "会う"), "polite");
  EXPECT_EQ(labelsFor("来た", "来る"), "past");
  EXPECT_EQ(labelsFor("きた", "くる"), "past");
  EXPECT_EQ(labelsFor("食べませんでした", "食べる"), "polite · negative · past");
  EXPECT_EQ(labelsFor("美しかった", "美しい"), "past");
  EXPECT_EQ(labelsFor("書こう", "書く"), "volitional");
  EXPECT_EQ(labelsFor("書ける", "書く"), "potential");
  EXPECT_EQ(labelsFor("書かれる", "書く"), "passive");
  EXPECT_EQ(labelsFor("食べたい", "食べる"), "want to");
}

TEST(DeinflectorLabels, AuxiliariesThroughTheBareTeForm) {
  EXPECT_EQ(labelsFor("開いている", "開く"), "progressive");
  EXPECT_EQ(labelsFor("読んでいる", "読む"), "progressive");
  EXPECT_EQ(labelsFor("開けてある", "開ける"), "-ある");
  EXPECT_EQ(labelsFor("帰っていった", "帰る"), "-いく · past");
  EXPECT_EQ(labelsFor("死んじゃった", "死ぬ"), "-しまう · past");
  EXPECT_EQ(labelsFor("小さくなった", "小さい"), "-なる · past");
}

TEST(DeinflectorLabels, TruncatesWholeLabels) {
  const auto results = Deinflector::deinflect("食べさせられなかった");
  for (size_t i = 0; i < results.size(); i++) {
    if (results[i].text != "食べる") continue;
    char buf[24];
    Deinflector::describe(results, i, buf, sizeof(buf));
    EXPECT_STREQ(buf, "causative");
    return;
  }
  FAIL();
}

TEST(DeinflectorLabels, HumbleProgressive) {
  EXPECT_EQ(labelsFor("お待ちしております", "お待ちする"), "humble progressive · polite");
}

TEST(DeinflectorLabels, ProgressivePolite) { EXPECT_EQ(labelsFor("待っています", "待つ"), "progressive · polite"); }
