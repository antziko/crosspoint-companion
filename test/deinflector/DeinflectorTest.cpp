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
