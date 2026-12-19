#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "util/FlashcardDeck.h"
#include "util/PunctGaps.h"
#include "util/RubyNotes.h"

namespace {

using Sched = FlashcardDeck::Sched;

// Per-test scratch directory acting as a book cache dir.
class FlashcardDeckTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/fcdeck_XXXXXX";
    char* d = mkdtemp(tmpl);
    ASSERT_NE(d, nullptr);
    cachePath = d;
  }
  void TearDown() override {
    cleanupDir(cachePath);
    std::remove(cachePath.c_str());
    for (const auto& d : extraDirs) {
      cleanupDir(d);
      std::remove(d.c_str());
    }
  }

  // Create a second device's cache dir (cleaned up in TearDown).
  std::string makeDevice() {
    char tmpl[] = "/tmp/fcdeck_XXXXXX";
    char* d = mkdtemp(tmpl);
    EXPECT_NE(d, nullptr);
    extraDirs.emplace_back(d);
    return extraDirs.back();
  }

  // Find a card by word in `dir` (whole-deck scan). Returns false if absent.
  static bool findCard(const std::string& dir, const std::string& word, FlashcardDeck::Entry& out) {
    const int n = FlashcardDeck::count(dir);
    if (n == 0) return false;
    std::vector<FlashcardDeck::Entry> v(static_cast<size_t>(n));
    FlashcardDeck::loadWindow(dir, 0, n, v.data());
    for (auto& e : v)
      if (e.word == word) {
        out = e;
        return true;
      }
    return false;
  }

  // One A->B sync round: serialize A's upload blob, merge it into B, commit A.
  // Returns the merge result (cards added). `cap` bounds the per-sync slice.
  static int syncRound(const std::string& A, const std::string& B, size_t cap = 4096, uint32_t devices = 1,
                       int* outDeleted = nullptr) {
    std::vector<uint8_t> buf(cap);
    FlashcardDeck::BlobStats st;
    const size_t n = FlashcardDeck::serializeForUpload(A, buf.data(), cap, &st);
    int added = 0;
    if (n) added = FlashcardDeck::mergeBlob(B, buf.data(), n, outDeleted);
    FlashcardDeck::commitUpload(A, st, devices);
    return added;
  }

  // Remove the deck + all sync sidecars + temp files from a cache dir.
  static void cleanupDir(const std::string& dir) {
    for (const char* f : {"dictionary_flashcards.txt", "dictionary_flashcards.tmp", "dictionary_flashcards.ver",
                          "dictionary_flashcards.tomb", "dictionary_flashcards.tomb.tmp", "dictionary_flashcards.sync",
                          "dictionary_flashcards.ctx", "dictionary_flashcards.ctx.tmp", "dictionary_flashcards.pver",
                          "dictionary_flashcards.pver.tmp", "dictionary_flashcards.full"}) {
      std::remove((dir + "/" + f).c_str());
    }
  }

  // Read the card for a newest-first index (helper around loadWindow).
  FlashcardDeck::Entry at(int newestIdx) {
    FlashcardDeck::Entry e;
    EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, newestIdx, 1, &e), 1);
    return e;
  }

  std::string cachePath;
  std::vector<std::string> extraDirs;
};

// --------------------------------------------------------------------------
// Schedule core (pure, no I/O)
// --------------------------------------------------------------------------

Sched sched(uint8_t box, uint32_t last, bool fresh = false, uint8_t misses = 0) {
  Sched s;
  s.box = box;
  s.lastDay = last;
  s.fresh = fresh;
  s.misses = misses;
  return s;
}

TEST(FlashcardSchedule, AnswerTable) {
  constexpr uint32_t T = 100;
  // Right answers.
  Sched s = sched(FlashcardDeck::INBOX_BOX, 0);
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_EQ(s.lastDay, T);
  s = sched(FlashcardDeck::LEARNING_BOX, T - 3);
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::FAMILIAR_BOX);
  s = sched(FlashcardDeck::FAMILIAR_BOX, T - 7);
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::MASTERED_BOX);
  s = sched(FlashcardDeck::MASTERED_BOX, T - 20);
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::MASTERED_BOX + 1);
  s = sched(FlashcardDeck::TOP_BOX, T - 180);
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::TOP_BOX);  // Mastered 3 stays
  EXPECT_EQ(s.misses, 0);

  // Wrong answers.
  s = sched(FlashcardDeck::INBOX_BOX, 0);
  FlashcardDeck::applyAnswer(s, false, T);
  EXPECT_EQ(s.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(s.fresh);  // back tomorrow
  EXPECT_EQ(s.misses, 1);
  s = sched(FlashcardDeck::LEARNING_BOX, T - 3);
  FlashcardDeck::applyAnswer(s, false, T);
  EXPECT_EQ(s.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(s.fresh);
  s = sched(FlashcardDeck::FAMILIAR_BOX, T - 7);
  FlashcardDeck::applyAnswer(s, false, T);
  EXPECT_EQ(s.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(s.fresh);
  s = sched(FlashcardDeck::TOP_BOX, T - 180, false, 4);
  FlashcardDeck::applyAnswer(s, false, T);
  EXPECT_EQ(s.box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_FALSE(s.fresh);
  EXPECT_EQ(s.misses, 5);
}

TEST(FlashcardSchedule, LongWaitSkipsABox) {
  constexpr uint32_t T = 500;
  Sched s = sched(FlashcardDeck::FAMILIAR_BOX, T - 14);  // 2x the 7-day rest
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::MASTERED_BOX + 1);
  s = sched(FlashcardDeck::FAMILIAR_BOX, T - 13);  // just short of it
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::MASTERED_BOX);
  s = sched(FlashcardDeck::MASTERED_BOX + 1, T - 200);  // capped at Mastered 3
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::TOP_BOX);
  s = sched(FlashcardDeck::LEARNING_BOX, T - 30);  // Learning never skips
  FlashcardDeck::applyAnswer(s, true, T);
  EXPECT_EQ(s.box, FlashcardDeck::FAMILIAR_BOX);
}

TEST(FlashcardSchedule, ReadinessAndCooldown) {
  EXPECT_FALSE(FlashcardDeck::isReady(sched(FlashcardDeck::INBOX_BOX, 0), 100));  // Inbox: never scheduled
  EXPECT_FALSE(FlashcardDeck::isReady(sched(FlashcardDeck::SUSPENDED, 0), 100));
  EXPECT_TRUE(FlashcardDeck::isReady(sched(FlashcardDeck::LEARNING_BOX, 97), 100));          // 3-day rest run
  EXPECT_FALSE(FlashcardDeck::isReady(sched(FlashcardDeck::LEARNING_BOX, 98), 100));         // not yet
  EXPECT_TRUE(FlashcardDeck::isReady(sched(FlashcardDeck::LEARNING_BOX, 99, true), 100));    // short rest
  EXPECT_FALSE(FlashcardDeck::isReady(sched(FlashcardDeck::LEARNING_BOX, 100, true), 100));  // today: cooldown
  EXPECT_TRUE(FlashcardDeck::isReady(sched(FlashcardDeck::TOP_BOX, 0), 100));                // unknown day
  EXPECT_TRUE(FlashcardDeck::isReady(sched(FlashcardDeck::TOP_BOX, 100), 0));                // no clock
}

TEST(FlashcardSchedule, TicketsGrowWithWaitAndCap) {
  EXPECT_FLOAT_EQ(FlashcardDeck::tickets(sched(FlashcardDeck::FAMILIAR_BOX, 93), 100), 1.0f);
  EXPECT_FLOAT_EQ(FlashcardDeck::tickets(sched(FlashcardDeck::FAMILIAR_BOX, 86), 100), 2.0f);
  EXPECT_FLOAT_EQ(FlashcardDeck::tickets(sched(FlashcardDeck::FAMILIAR_BOX, 1), 100), 5.0f);  // capped
  EXPECT_FLOAT_EQ(FlashcardDeck::tickets(sched(FlashcardDeck::FAMILIAR_BOX, 1), 0), 1.0f);    // no clock
}

TEST(FlashcardSchedule, ForgotLookupDropsOneBox) {
  Sched s = sched(FlashcardDeck::FAMILIAR_BOX, 50);
  EXPECT_TRUE(FlashcardDeck::applyForgotLookup(s, 60));
  EXPECT_EQ(s.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(s.fresh);
  EXPECT_EQ(s.misses, 1);
  s = sched(FlashcardDeck::TOP_BOX, 50);
  EXPECT_TRUE(FlashcardDeck::applyForgotLookup(s, 60));
  EXPECT_EQ(s.box, FlashcardDeck::FAMILIAR_BOX);
  s = sched(FlashcardDeck::LEARNING_BOX, 50);
  EXPECT_FALSE(FlashcardDeck::applyForgotLookup(s, 60));
  s = sched(FlashcardDeck::INBOX_BOX, 0);
  EXPECT_FALSE(FlashcardDeck::applyForgotLookup(s, 60));
}

TEST(FlashcardSchedule, NewWordQuota) {
  // One per four session cards while Learning has room.
  EXPECT_EQ(FlashcardDeck::newWordQuota(5, 0, 100, 20), 1);
  EXPECT_EQ(FlashcardDeck::newWordQuota(10, 0, 100, 20), 2);
  EXPECT_EQ(FlashcardDeck::newWordQuota(15, 0, 100, 20), 3);
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 0, 100, 20), 5);
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 18, 100, 20), 2);  // only the room left
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 0, 1, 20), 1);     // only what the Inbox holds
  // Learning full: still one, until 1.5x the limit.
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 20, 100, 20), 1);
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 29, 100, 20), 1);
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 30, 100, 20), 0);
  EXPECT_EQ(FlashcardDeck::newWordQuota(20, 0, 0, 20), 0);  // empty Inbox
}

// --------------------------------------------------------------------------
// Deck file: schedule field and migration
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, ScheduleFieldRoundTrips) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  FlashcardDeck::grade(cachePath, "alpha", false, 40);  // Learning, fresh, 1 miss
  FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_EQ(e.lastDay, 40u);
  EXPECT_TRUE(e.fresh);
  EXPECT_EQ(e.misses, 1);
  FlashcardDeck::grade(cachePath, "alpha", true, 41);
  e = at(0);
  EXPECT_EQ(e.box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_FALSE(e.fresh);
  EXPECT_EQ(e.misses, 1);  // kept
}

TEST_F(FlashcardDeckTest, LegacyDueDaysMigrate) {
  FILE* f = std::fopen((cachePath + "/dictionary_flashcards.txt").c_str(), "wb");
  ASSERT_NE(f, nullptr);
  std::fputs("inbox|0|0|Ch|1|1|0|a\n", f);       // never reviewed -> Inbox
  std::fputs("relearn|0|51|Ch|1|1|0|b\n", f);    // box 0 with a day -> Learning, ready next day
  std::fputs("fam|2|57|Ch|1|1|0|c\n", f);        // due 57 in Familiar -> last 50
  std::fputs("m2|4|110|Ch|1|1|0|d\n", f);        // Mastered 2 (60 d) -> last 50
  std::fputs("retired|255|30|Ch|1|1|0|e\n", f);  // graduated -> Mastered 1, last 30
  std::fputs("aside|254|0|Ch|1|1|0|f\n", f);
  std::fclose(f);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "inbox", e));
  EXPECT_EQ(e.box, FlashcardDeck::INBOX_BOX);
  ASSERT_TRUE(findCard(cachePath, "relearn", e));
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(e.fresh);
  EXPECT_EQ(e.lastDay, 50u);
  ASSERT_TRUE(findCard(cachePath, "fam", e));
  EXPECT_EQ(e.box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_EQ(e.lastDay, 50u);
  ASSERT_TRUE(findCard(cachePath, "m2", e));
  EXPECT_EQ(e.box, 4);
  EXPECT_EQ(e.lastDay, 50u);
  ASSERT_TRUE(findCard(cachePath, "retired", e));
  EXPECT_EQ(e.box, FlashcardDeck::MASTERED_BOX);
  EXPECT_EQ(e.lastDay, 30u);
  ASSERT_TRUE(findCard(cachePath, "aside", e));
  EXPECT_EQ(e.box, FlashcardDeck::SUSPENDED);

  // A rewrite stores the new form and reads back the same.
  FlashcardDeck::grade(cachePath, "inbox", true, 60);
  ASSERT_TRUE(findCard(cachePath, "fam", e));
  EXPECT_EQ(e.box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_EQ(e.lastDay, 50u);
}

TEST_F(FlashcardDeckTest, InBookLookupOfAKnownWordCountsAsForgotten) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  FlashcardDeck::grade(cachePath, "alpha", true, 10);  // Learning
  FlashcardDeck::grade(cachePath, "alpha", true, 13);  // Familiar
  FlashcardDeck::enroll(cachePath, "alpha", "seen again", "", 0, 0, 0, /*today=*/20);
  const FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_TRUE(e.fresh);
  EXPECT_EQ(e.misses, 1);
  EXPECT_EQ(e.lastDay, 20u);
}

TEST_F(FlashcardDeckTest, LookupDropsOnlyOnceUntilAnswered) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  for (uint32_t d : {10u, 13u, 20u, 40u}) FlashcardDeck::grade(cachePath, "alpha", true, d);  // Mastered 2
  ASSERT_EQ(at(0).box, FlashcardDeck::MASTERED_BOX + 1);
  FlashcardDeck::enroll(cachePath, "alpha", "seen", "", 0, 0, 0, 50);
  EXPECT_EQ(at(0).box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_TRUE(at(0).dropped);
  FlashcardDeck::enroll(cachePath, "alpha", "seen again", "", 0, 0, 0, 51);  // no second drop
  EXPECT_EQ(at(0).box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_EQ(at(0).misses, 1);
  FlashcardDeck::grade(cachePath, "alpha", false, 60);  // answered: a lookup may drop it again
  EXPECT_FALSE(at(0).dropped);
}

TEST_F(FlashcardDeckTest, IndicesInBoxAndLoadAt) {
  FlashcardDeck::enroll(cachePath, "alpha", "a");
  FlashcardDeck::enroll(cachePath, "beta", "b");
  FlashcardDeck::enroll(cachePath, "gamma", "c");
  FlashcardDeck::grade(cachePath, "alpha", true, 10);  // Learning
  FlashcardDeck::grade(cachePath, "gamma", true, 10);  // Learning
  std::vector<uint16_t> idx;
  ASSERT_EQ(FlashcardDeck::indicesInBox(cachePath, FlashcardDeck::LEARNING_BOX, idx), 2);
  EXPECT_EQ(idx[0], 0);  // gamma, newest
  EXPECT_EQ(idx[1], 2);  // alpha
  FlashcardDeck::Entry e[2];
  ASSERT_EQ(FlashcardDeck::loadAt(cachePath, idx.data(), 2, e), 2);
  EXPECT_EQ(e[0].word, "gamma");
  EXPECT_EQ(e[1].word, "alpha");
  EXPECT_EQ(FlashcardDeck::indicesInBox(cachePath, FlashcardDeck::MASTERED_BOX, idx), 0);
}

TEST_F(FlashcardDeckTest, SameDayCheckAfterTenMinutes) {
  FlashcardDeck::clearSameDayChecks();
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "", 0, /*nowMs=*/1000, 0, /*today=*/30);
  FlashcardDeck::enroll(cachePath, "beta", "", "", 0, 1000, 0, 30);  // no sentence: not a reading lookup
  uint16_t out[4];
  const uint32_t later = 1000 + FlashcardDeck::SAME_DAY_CHECK_MS;
  EXPECT_FALSE(FlashcardDeck::hasDueSameDayCheck(later - 1));
  EXPECT_EQ(FlashcardDeck::dueSameDayChecks(cachePath, later - 1, out, 4), 0);
  ASSERT_EQ(FlashcardDeck::dueSameDayChecks(cachePath, later, out, 4), 1);
  EXPECT_EQ(out[0], 1);  // alpha is the older card
  FlashcardDeck::markSameDayChecked(cachePath, "alpha");
  EXPECT_EQ(FlashcardDeck::dueSameDayChecks(cachePath, later, out, 4), 0);
  // Deleting a noted word forgets it.
  FlashcardDeck::enroll(cachePath, "gamma", "ctx", "", 0, 2000, 0, 30);
  FlashcardDeck::remove(cachePath, "gamma");
  EXPECT_FALSE(FlashcardDeck::hasDueSameDayCheck(2000 + FlashcardDeck::SAME_DAY_CHECK_MS));
  FlashcardDeck::clearSameDayChecks();
}

TEST_F(FlashcardDeckTest, RetentionCountsLongRestCardsOnly) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  FlashcardDeck::grade(cachePath, "alpha", true, 10);   // Inbox -> Learning: not counted
  FlashcardDeck::grade(cachePath, "alpha", true, 13);   // Learning -> Familiar: not counted
  FlashcardDeck::grade(cachePath, "alpha", false, 20);  // Familiar: counted, wrong
  int right = 0, total = 0;
  ASSERT_TRUE(FlashcardDeck::retention(cachePath, 20, 30, right, total));
  EXPECT_EQ(total, 1);
  EXPECT_EQ(right, 0);
  FlashcardDeck::recordRetention(cachePath, 21, true);
  FlashcardDeck::retention(cachePath, 21, 30, right, total);
  EXPECT_EQ(total, 2);
  EXPECT_EQ(right, 1);
  FlashcardDeck::retention(cachePath, 60, 30, right, total);  // all older than 30 days
  EXPECT_EQ(total, 0);
}

TEST_F(FlashcardDeckTest, NewWordWaitsUntilTheNextDay) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "", 0, 0, 0, /*today=*/30);
  EXPECT_EQ(at(0).lastDay, 30u);
  uint16_t out[FlashcardDeck::SESSION_MAX];
  FlashcardDeck::SessionPlan plan;
  EXPECT_EQ(FlashcardDeck::buildSession(cachePath, plan, 30, out, 1), 0);  // added today
  EXPECT_EQ(FlashcardDeck::computeStats(cachePath, 30).inboxReady, 0);
  EXPECT_EQ(FlashcardDeck::buildSession(cachePath, plan, 31, out, 1), 1);  // tomorrow
  EXPECT_EQ(FlashcardDeck::computeStats(cachePath, 31).inboxReady, 1);
  EXPECT_EQ(FlashcardDeck::buildSession(cachePath, plan, 0, out, 1), 1);  // no clock: no wait
}

TEST_F(FlashcardDeckTest, InboxReLookupMovesToTheFront) {
  for (const char* w : {"aa", "b", "c"}) FlashcardDeck::enroll(cachePath, w, "x");
  FlashcardDeck::enroll(cachePath, "aa", "again", "", 0, 0, 0, 20);
  EXPECT_EQ(at(0).word, "aa");
  EXPECT_EQ(at(0).box, FlashcardDeck::INBOX_BOX);
  EXPECT_EQ(at(0).misses, 0);
}

// --------------------------------------------------------------------------
// buildSession
// --------------------------------------------------------------------------

// Writes `n` cards named <prefix><i> straight to the deck with the given schedule field.
void writeCards(const std::string& dir, const char* prefix, int n, int box, const char* sched) {
  FILE* f = std::fopen((dir + "/dictionary_flashcards.txt").c_str(), "ab");
  ASSERT_NE(f, nullptr);
  for (int i = 0; i < n; i++) std::fprintf(f, "%s%d|%d|%s|Ch|1|1|0|ctx\n", prefix, i, box, sched);
  std::fclose(f);
}

struct Picked {
  int inbox = 0, learning = 0, settled = 0;
  std::vector<std::string> words;
};

Picked pickSession(const std::string& dir, FlashcardDeck::SessionPlan plan, uint32_t today, uint32_t seed = 7,
                   int* outNew = nullptr) {
  uint16_t out[FlashcardDeck::SESSION_MAX];
  const int n = FlashcardDeck::buildSession(dir, plan, today, out, seed, outNew);
  Picked p;
  for (int i = 0; i < n; i++) {
    FlashcardDeck::Entry e;
    EXPECT_EQ(FlashcardDeck::loadWindow(dir, out[i], 1, &e), 1);
    p.words.push_back(e.word);
    if (e.box == FlashcardDeck::INBOX_BOX) {
      p.inbox++;
    } else if (e.box == FlashcardDeck::LEARNING_BOX) {
      p.learning++;
    } else {
      p.settled++;
    }
  }
  return p;
}

TEST_F(FlashcardDeckTest, SessionMixesNewLearningAndSettled) {
  writeCards(cachePath, "in", 50, 0, "r0");
  writeCards(cachePath, "le", 10, 1, "r90");  // ready (rest 3)
  writeCards(cachePath, "fa", 40, 2, "r80");  // ready (rest 7)
  FlashcardDeck::SessionPlan plan;
  plan.size = 20;
  int fresh = 0;
  const Picked p = pickSession(cachePath, plan, 100, 7, &fresh);
  EXPECT_EQ(p.words.size(), 20u);
  EXPECT_EQ(p.inbox, 5);  // one per four
  EXPECT_EQ(fresh, 5);
  EXPECT_GE(p.learning, 5);  // at least a third of the 15 left
  EXPECT_EQ(p.learning + p.settled, 15);
  // New words are the newest Inbox cards.
  int newest = 0;
  for (const auto& w : p.words)
    if (w == "in49" || w == "in48" || w == "in47" || w == "in46" || w == "in45") newest++;
  EXPECT_EQ(newest, 5);
}

TEST_F(FlashcardDeckTest, SessionNeverPadsWithCardsThatAreNotReady) {
  writeCards(cachePath, "le", 3, 1, "r90");   // ready
  writeCards(cachePath, "wa", 10, 2, "r98");  // rested 2 of 7 days
  writeCards(cachePath, "td", 5, 1, "r100");  // reviewed today
  FlashcardDeck::SessionPlan plan;
  plan.size = 20;
  const Picked p = pickSession(cachePath, plan, 100);
  EXPECT_EQ(p.words.size(), 3u);  // short session: everything ready
  EXPECT_EQ(p.learning, 3);
}

TEST_F(FlashcardDeckTest, ShortGroupGivesItsSlotsAway) {
  writeCards(cachePath, "le", 1, 1, "r90");
  writeCards(cachePath, "fa", 30, 2, "r80");
  FlashcardDeck::SessionPlan plan;
  plan.size = 10;
  const Picked p = pickSession(cachePath, plan, 100);
  EXPECT_EQ(p.learning, 1);
  EXPECT_EQ(p.settled, 9);
}

TEST_F(FlashcardDeckTest, NewWordsStopAtTheCeilingAndNeverInline) {
  writeCards(cachePath, "in", 10, 0, "r0");
  writeCards(cachePath, "le", 25, 1, "r90");  // over the 20 limit, under 30
  FlashcardDeck::SessionPlan plan;
  plan.size = 10;
  EXPECT_EQ(pickSession(cachePath, plan, 100).inbox, 1);  // still one
  plan.allowNew = false;
  EXPECT_EQ(pickSession(cachePath, plan, 100).inbox, 0);  // inline review
  writeCards(cachePath, "lx", 5, 1, "r90");               // 30: at the ceiling
  plan.allowNew = true;
  EXPECT_EQ(pickSession(cachePath, plan, 100).inbox, 0);
}

TEST_F(FlashcardDeckTest, LongWaitingCardsAreDrawnMoreOften) {
  writeCards(cachePath, "old", 5, 2, "r1");    // waited far past the rest: 5 tickets
  writeCards(cachePath, "new", 5, 2, "r193");  // just ready: 1 ticket
  FlashcardDeck::SessionPlan plan;
  plan.size = 5;
  int oldWins = 0;
  for (uint32_t seed = 1; seed <= 200; seed++) {
    for (const auto& w : pickSession(cachePath, plan, 200, seed * 2654435761u).words)
      if (w.rfind("old", 0) == 0) oldWins++;
  }
  EXPECT_GT(oldWins, 600);  // of 1000 picks; equal odds would give ~500
}

TEST_F(FlashcardDeckTest, NoClockMakesEveryStudiedCardReady) {
  writeCards(cachePath, "td", 4, 2, "r100");
  FlashcardDeck::SessionPlan plan;
  plan.size = 10;
  EXPECT_EQ(pickSession(cachePath, plan, /*today=*/0).settled, 4);
}

TEST_F(FlashcardDeckTest, SessionEmptyDeck) {
  uint16_t out[FlashcardDeck::SESSION_MAX];
  FlashcardDeck::SessionPlan plan;
  EXPECT_EQ(FlashcardDeck::buildSession(cachePath, plan, 10, out, 1), 0);
}

TEST_F(FlashcardDeckTest, AsideSessionSelectsOnlySetAsideCards) {
  for (const char* w : {"aa", "b", "c"}) FlashcardDeck::enroll(cachePath, w, "");
  FlashcardDeck::suspend(cachePath, "b");
  uint16_t out[8];
  ASSERT_EQ(FlashcardDeck::buildAsideSession(cachePath, 8, out), 1);
  EXPECT_EQ(at(out[0]).word, "b");
  FlashcardDeck::SessionPlan plan;
  plan.size = 20;
  for (const auto& w : pickSession(cachePath, plan, 10).words) EXPECT_NE(w, "b");
}

TEST_F(FlashcardDeckTest, StatsAndReadyGate) {
  writeCards(cachePath, "in", 2, 0, "r0");
  writeCards(cachePath, "le", 1, 1, "r99");  // not ready yet
  writeCards(cachePath, "m", 1, 3, "r10");   // ready
  writeCards(cachePath, "s", 1, 254, "r0");
  const FlashcardDeck::Stats st = FlashcardDeck::computeStats(cachePath, 100);
  EXPECT_EQ(st.total, 5);
  EXPECT_EQ(st.boxHist[0], 2);
  EXPECT_EQ(st.boxHist[1], 1);
  EXPECT_EQ(st.mastered, 1);
  EXPECT_EQ(st.suspended, 1);
  EXPECT_EQ(st.ready, 1);
  EXPECT_TRUE(FlashcardDeck::hasReadyCards(cachePath, 100));
  EXPECT_FALSE(FlashcardDeck::hasReadyCards(cachePath, 11));  // the mastered card rests 20 d
}

// --------------------------------------------------------------------------
// enroll
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, EnrollAppendsAndCounts) {
  EXPECT_EQ(FlashcardDeck::count(cachePath), 0);
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "alpha", "the alpha wolf"));
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "beta", "a beta test"));
  EXPECT_EQ(FlashcardDeck::count(cachePath), 2);

  FlashcardDeck::Entry e = at(0);  // newest = beta
  EXPECT_EQ(e.word, "beta");
  EXPECT_EQ(e.box, FlashcardDeck::INBOX_BOX);
  EXPECT_EQ(e.lastDay, 0u);
  EXPECT_EQ(e.excerpt, "a beta test");
}

TEST_F(FlashcardDeckTest, ReEnrollDedupsAndMovesToNewest) {
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx");
  FlashcardDeck::enroll(cachePath, "beta", "beta ctx");
  FlashcardDeck::enroll(cachePath, "alpha", "second ctx");  // dedup + refresh
  EXPECT_EQ(FlashcardDeck::count(cachePath), 2);
  EXPECT_EQ(at(0).word, "alpha");  // moved to newest
  EXPECT_EQ(at(0).excerpt, "second ctx");
  EXPECT_EQ(at(1).word, "beta");
}

TEST_F(FlashcardDeckTest, ReEnrollEmptyExcerptPreservesOriginal) {
  FlashcardDeck::enroll(cachePath, "alpha", "original sentence");
  FlashcardDeck::enroll(cachePath, "alpha", "");  // re-lookup from history list
  EXPECT_EQ(FlashcardDeck::count(cachePath), 1);
  EXPECT_EQ(at(0).excerpt, "original sentence");
}

TEST_F(FlashcardDeckTest, LookupCountIncrementsOnReEnroll) {
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx");
  EXPECT_EQ(at(0).count, 1u);  // brand new
  FlashcardDeck::enroll(cachePath, "alpha", "second ctx");
  EXPECT_EQ(at(0).count, 2u);                     // re-lookup bumps
  FlashcardDeck::enroll(cachePath, "alpha", "");  // empty re-lookup still counts
  EXPECT_EQ(at(0).count, 3u);
  EXPECT_EQ(at(0).excerpt, "second ctx");  // empty excerpt preserved old, count still bumped
}

// Without a clock (or with no excerpt: the history list, the definition page's Add) a re-lookup
// keeps the card's schedule. Matches updateRemoteCard for the same re-enroll from a peer.
TEST_F(FlashcardDeckTest, ReEnrollKeepsTheReviewSchedule) {
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx");
  FlashcardDeck::grade(cachePath, "alpha", /*correct=*/true, /*today=*/10);  // Learning
  FlashcardDeck::grade(cachePath, "alpha", /*correct=*/true, /*today=*/13);  // Familiar
  FlashcardDeck::Entry before;
  ASSERT_TRUE(findCard(cachePath, "alpha", before));
  ASSERT_EQ(before.box, FlashcardDeck::FAMILIAR_BOX);
  ASSERT_EQ(before.lastDay, 13u);

  FlashcardDeck::enroll(cachePath, "alpha", "second ctx");                   // no clock
  FlashcardDeck::enroll(cachePath, "alpha", "", "", 0, 0, 0, /*today=*/20);  // no excerpt
  FlashcardDeck::Entry after;
  ASSERT_TRUE(findCard(cachePath, "alpha", after));
  EXPECT_EQ(after.box, before.box);  // schedule survives
  EXPECT_EQ(after.lastDay, before.lastDay);
  EXPECT_EQ(after.misses, 0);
  EXPECT_EQ(after.count, 3u);                // the lookups are still recorded
  EXPECT_GT(after.version, before.version);  // and still propagates
  EXPECT_EQ(after.excerpt, "second ctx");
}

// --------------------------------------------------------------------------
// re-count cooldown
// --------------------------------------------------------------------------

// A re-lookup inside the window leaves the card completely alone — no count bump, and no
// deck rewrite (the whole point: the rewrite is the expensive half).
TEST_F(FlashcardDeckTest, ReEnrollInsideTheWindowIsANoOp) {
  FlashcardDeck::clearEnrollCooldown();
  constexpr uint32_t kWindow = 5 * 60 * 1000;
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx", "", 0, /*nowMs=*/1000, kWindow);
  const uint32_t version = at(0).version;

  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "alpha", "second ctx", "", 0, /*nowMs=*/60000, kWindow));
  EXPECT_EQ(at(0).count, 1u);
  EXPECT_EQ(at(0).version, version);      // nothing was written, so nothing propagates
  EXPECT_EQ(at(0).excerpt, "first ctx");  // untouched, not refreshed
}

TEST_F(FlashcardDeckTest, ReEnrollPastTheWindowCountsAgain) {
  FlashcardDeck::clearEnrollCooldown();
  constexpr uint32_t kWindow = 5 * 60 * 1000;
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx", "", 0, /*nowMs=*/1000, kWindow);
  FlashcardDeck::enroll(cachePath, "alpha", "second ctx", "", 0, /*nowMs=*/1000 + kWindow, kWindow);
  EXPECT_EQ(at(0).count, 2u);
  EXPECT_EQ(at(0).excerpt, "second ctx");
}

// The window is keyed by book as well as word: a word looked up in one book must never
// suppress the card another book's deck does not have yet.
TEST_F(FlashcardDeckTest, WindowDoesNotLeakAcrossBooks) {
  FlashcardDeck::clearEnrollCooldown();
  constexpr uint32_t kWindow = 5 * 60 * 1000;
  const std::string other = makeDevice();
  FlashcardDeck::enroll(cachePath, "alpha", "book one", "", 0, /*nowMs=*/1000, kWindow);
  FlashcardDeck::enroll(other, "alpha", "book two", "", 0, /*nowMs=*/2000, kWindow);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(other, "alpha", e));  // the second book got its own card
  EXPECT_EQ(e.excerpt, "book two");
}

// Deleting a card drops the window with it, or an immediate re-lookup would be throttled
// against a card that no longer exists and the word would silently not come back.
TEST_F(FlashcardDeckTest, DeleteClearsTheWindow) {
  FlashcardDeck::clearEnrollCooldown();
  constexpr uint32_t kWindow = 5 * 60 * 1000;
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx", "", 0, /*nowMs=*/1000, kWindow);
  ASSERT_TRUE(FlashcardDeck::remove(cachePath, "alpha"));
  EXPECT_EQ(FlashcardDeck::count(cachePath), 0);

  FlashcardDeck::enroll(cachePath, "alpha", "back again", "", 0, /*nowMs=*/2000, kWindow);
  EXPECT_EQ(FlashcardDeck::count(cachePath), 1);
  EXPECT_EQ(at(0).excerpt, "back again");
}

TEST_F(FlashcardDeckTest, LookupCountSurvivesGradeAndSuspend) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  FlashcardDeck::enroll(cachePath, "alpha", "ctx2");  // count -> 2
  FlashcardDeck::grade(cachePath, "alpha", /*correct=*/true, /*today=*/100);
  EXPECT_EQ(at(0).count, 2u);  // schedule change preserves count
  FlashcardDeck::suspend(cachePath, "alpha");
  EXPECT_EQ(at(0).count, 2u);
}

TEST_F(FlashcardDeckTest, LookupCountMergesAsMax) {
  // The lookup count travels on the S line and merges as the larger, never the sum.
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1");
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1");
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1");
  EXPECT_EQ(at(0).count, 3u);
  const std::string peer = makeDevice();
  syncRound(cachePath, peer);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(peer, "alpha", e));
  EXPECT_EQ(e.count, 3u);
  syncRound(peer, cachePath);  // back again: still 3, not 6
  EXPECT_EQ(at(0).count, 3u);
}

// Excerpt pipes used to round-trip verbatim: the excerpt is the line remainder, so a '|' in it
// could not break the fields before it. That stopped being true once the line grew optional
// trailing fields sniffed by "is it all-digits" — a legacy excerpt like "1999|was a good year"
// reads its leading token as the next optional field. Stripping at the write end is what makes
// every line this build produces unambiguous, so dictHash (and anything after it) is safe to add.
// The excerpt keeps its pipes: it is the line remainder, and writeCard always emits all three
// optional fields, so every delimiter parseLine tracks is consumed by the header.
TEST_F(FlashcardDeckTest, ExcerptWithEmbeddedPipesRoundTrips) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx|with|pipes|inside");
  EXPECT_EQ(at(0).excerpt, "ctx|with|pipes|inside");
}

// The field-sniffing hazard, pinned from the write side: an excerpt beginning with a numeric
// pipe-delimited token still round-trips intact, because dictHash occupies the slot that token
// would otherwise be mistaken for. This is what makes stripping unnecessary.
TEST_F(FlashcardDeckTest, ExcerptStartingWithNumericTokenSurvives) {
  FlashcardDeck::enroll(cachePath, "alpha", "1999|was a good year");
  EXPECT_EQ(at(0).excerpt, "1999|was a good year");
}

TEST_F(FlashcardDeckTest, ExcerptNewlinesSanitizedAndCapped) {
  FlashcardDeck::enroll(cachePath, "alpha", "line1\nline2\ttabbed");
  EXPECT_EQ(at(0).excerpt, "line1 line2 tabbed");

  std::string huge(300, 'x');
  FlashcardDeck::enroll(cachePath, "beta", huge);
  EXPECT_EQ(static_cast<int>(at(0).excerpt.size()), FlashcardDeck::EXCERPT_MAX);
}

TEST_F(FlashcardDeckTest, EmptyWordRejected) {
  EXPECT_FALSE(FlashcardDeck::enroll(cachePath, "", "ctx"));
  EXPECT_EQ(FlashcardDeck::count(cachePath), 0);
}

// --------------------------------------------------------------------------
// chapter field
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, ChapterRoundTrips) {
  FlashcardDeck::enroll(cachePath, "alpha", "the alpha wolf", "Chapter 3: Wolves");
  FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.chapter, "Chapter 3: Wolves");
  EXPECT_EQ(e.excerpt, "the alpha wolf");  // excerpt (remainder) still intact
}

TEST_F(FlashcardDeckTest, ChapterPipeStripped) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx|with|pipes", "Part|II");
  EXPECT_EQ(at(0).chapter, "Part II");         // '|' collapsed so it can't break parse
  EXPECT_EQ(at(0).excerpt, "ctx|with|pipes");  // excerpt is the remainder — pipes are harmless
}

TEST_F(FlashcardDeckTest, ChapterPreservedOnEmptyReEnroll) {
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx", "Chapter 1");
  FlashcardDeck::enroll(cachePath, "alpha", "", "");  // re-lookup from history list
  EXPECT_EQ(at(0).chapter, "Chapter 1");
  EXPECT_EQ(at(0).excerpt, "first ctx");
}

TEST_F(FlashcardDeckTest, GradePreservesChapter) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Chapter 5");
  EXPECT_TRUE(FlashcardDeck::grade(cachePath, "alpha", true, 100));
  EXPECT_EQ(at(0).chapter, "Chapter 5");
  EXPECT_EQ(at(0).box, FlashcardDeck::LEARNING_BOX);
}

TEST_F(FlashcardDeckTest, LegacyFourFieldLineUpgradesCleanly) {
  // A pre-chapter deck line: word|box|dueDay|excerpt (three pipes), due day 55 in Familiar.
  FILE* f = std::fopen((cachePath + "/dictionary_flashcards.txt").c_str(), "wb");
  ASSERT_NE(f, nullptr);
  std::fputs("alpha|2|55|an old sentence\n", f);
  std::fclose(f);

  FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.word, "alpha");
  EXPECT_EQ(e.box, 2);
  EXPECT_EQ(e.lastDay, 55u - FlashcardDeck::REST_DAYS[2]);
  EXPECT_EQ(e.chapter, "");                 // no chapter in legacy line
  EXPECT_EQ(e.excerpt, "an old sentence");  // excerpt preserved as the remainder
}

// --------------------------------------------------------------------------
// loadWindow / removeAt
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, LoadWindowNewestFirst) {
  for (const char* w : {"aa", "b", "c", "d"}) FlashcardDeck::enroll(cachePath, w, "");
  FlashcardDeck::Entry win[3];
  EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 3, win), 3);
  EXPECT_EQ(win[0].word, "d");  // newest
  EXPECT_EQ(win[1].word, "c");
  EXPECT_EQ(win[2].word, "b");

  EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, 3, 3, win), 1);  // only "aa" left
  EXPECT_EQ(win[0].word, "aa");
  EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, 4, 3, win), 0);  // past end
}

TEST_F(FlashcardDeckTest, LoadWindowWordsOnlySkipsExcerptAndChapter) {
  FlashcardDeck::enroll(cachePath, "alpha", "an alpha sentence", "Chapter 1");
  FlashcardDeck::enroll(cachePath, "beta", "a beta sentence", "Chapter 2");

  // Full load populates every field.
  FlashcardDeck::Entry full[2];
  EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 2, full, /*wordsOnly=*/false), 2);
  EXPECT_EQ(full[0].word, "beta");
  EXPECT_EQ(full[0].excerpt, "a beta sentence");
  EXPECT_EQ(full[0].chapter, "Chapter 2");

  // Word-only load fills word and schedule but leaves excerpt/chapter empty (the
  // list-view fast path that avoids two string allocations per row).
  FlashcardDeck::Entry words[2];
  EXPECT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 2, words, /*wordsOnly=*/true), 2);
  EXPECT_EQ(words[0].word, "beta");
  EXPECT_EQ(words[1].word, "alpha");
  EXPECT_TRUE(words[0].excerpt.empty());
  EXPECT_TRUE(words[0].chapter.empty());
  EXPECT_TRUE(words[1].excerpt.empty());
  EXPECT_TRUE(words[1].chapter.empty());
}

TEST_F(FlashcardDeckTest, RemoveAtByFileIndex) {
  for (const char* w : {"aa", "b", "c"}) FlashcardDeck::enroll(cachePath, w, "");
  EXPECT_TRUE(FlashcardDeck::removeAt(cachePath, 1));  // oldest=0 -> removes "b"
  EXPECT_EQ(FlashcardDeck::count(cachePath), 2);
  EXPECT_EQ(at(0).word, "c");
  EXPECT_EQ(at(1).word, "aa");
  EXPECT_FALSE(FlashcardDeck::removeAt(cachePath, 5));  // out of range
}

TEST_F(FlashcardDeckTest, RemoveByWordDropsMatchingRowPreservesOrder) {
  for (const char* w : {"aa", "b", "c"}) FlashcardDeck::enroll(cachePath, w, "");
  EXPECT_TRUE(FlashcardDeck::remove(cachePath, "b"));
  EXPECT_EQ(FlashcardDeck::count(cachePath), 2);
  EXPECT_EQ(at(0).word, "c");  // newest-first order otherwise unchanged
  EXPECT_EQ(at(1).word, "aa");
}

TEST_F(FlashcardDeckTest, RemoveAbsentWordIsNoOp) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  EXPECT_FALSE(FlashcardDeck::remove(cachePath, "ghost"));
  EXPECT_EQ(FlashcardDeck::count(cachePath), 1);
  EXPECT_EQ(at(0).word, "alpha");
}

// --------------------------------------------------------------------------
// grade (I/O)
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, GradeMutatesRowPreservesExcerptAndOrder) {
  FlashcardDeck::enroll(cachePath, "alpha", "alpha ctx");
  FlashcardDeck::enroll(cachePath, "beta", "beta ctx");
  EXPECT_TRUE(FlashcardDeck::grade(cachePath, "alpha", /*correct=*/true, /*today=*/100));

  // Order unchanged: alpha still oldest, beta still newest.
  EXPECT_EQ(at(1).word, "alpha");
  EXPECT_EQ(at(1).box, FlashcardDeck::LEARNING_BOX);
  EXPECT_EQ(at(1).lastDay, 100u);
  EXPECT_EQ(at(1).excerpt, "alpha ctx");  // excerpt preserved
  EXPECT_EQ(at(0).word, "beta");
  EXPECT_EQ(at(0).box, 0);  // untouched
}

// Grading with no clock (today == 0) must not touch the deck: with no date every card is ready,
// so a recorded answer would let one card climb every box in a single sitting.
TEST_F(FlashcardDeckTest, GradeWithoutClockIsNoOp) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  FlashcardDeck::grade(cachePath, "alpha", true, 10);
  ASSERT_EQ(at(0).box, FlashcardDeck::LEARNING_BOX);

  EXPECT_FALSE(FlashcardDeck::grade(cachePath, "alpha", true, 0));
  EXPECT_EQ(at(0).box, FlashcardDeck::LEARNING_BOX);  // unchanged -- no promotion
  EXPECT_EQ(at(0).lastDay, 10u);                      // unchanged
}

TEST_F(FlashcardDeckTest, GradeWithoutClockCannotGraduateACard) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  // Six correct grades is exactly what graduates a card when a clock is present.
  for (int i = 0; i < 6; i++) EXPECT_FALSE(FlashcardDeck::grade(cachePath, "alpha", true, 0));
  EXPECT_EQ(at(0).box, 0);
  EXPECT_FALSE(FlashcardDeck::isMastered(at(0).box));
}

TEST_F(FlashcardDeckTest, GradeAbsentWordIsNoOp) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  EXPECT_FALSE(FlashcardDeck::grade(cachePath, "ghost", true, 100));
  EXPECT_EQ(at(0).box, 0);
}

// --------------------------------------------------------------------------
// suspend / unsuspend
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, SuspendSetsSentinelAndPreservesContext) {
  FlashcardDeck::enroll(cachePath, "alpha", "the alpha wolf", "Chapter 3");
  FlashcardDeck::grade(cachePath, "alpha", false, 5);  // Learning, one miss
  EXPECT_TRUE(FlashcardDeck::suspend(cachePath, "alpha"));

  const FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.box, FlashcardDeck::SUSPENDED);
  EXPECT_TRUE(FlashcardDeck::isSuspended(e.box));
  EXPECT_EQ(e.lastDay, 0u);
  EXPECT_EQ(e.misses, 1);                  // the miss count is kept
  EXPECT_EQ(e.excerpt, "the alpha wolf");  // context preserved
  EXPECT_EQ(e.chapter, "Chapter 3");
}

TEST_F(FlashcardDeckTest, SuspendPreservesOrder) {
  for (const char* w : {"aa", "b", "c"}) FlashcardDeck::enroll(cachePath, w, "");
  EXPECT_TRUE(FlashcardDeck::suspend(cachePath, "b"));  // middle card
  EXPECT_EQ(at(0).word, "c");
  EXPECT_EQ(at(1).word, "b");  // still in place, just suspended
  EXPECT_EQ(at(1).box, FlashcardDeck::SUSPENDED);
  EXPECT_EQ(at(2).word, "aa");
}

TEST_F(FlashcardDeckTest, SuspendAbsentWordIsNoOp) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  EXPECT_FALSE(FlashcardDeck::suspend(cachePath, "ghost"));
  EXPECT_EQ(at(0).box, 0);
}

TEST_F(FlashcardDeckTest, UnsuspendRestoresAsNewCard) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1");
  FlashcardDeck::grade(cachePath, "alpha", true, 5);  // promoted off the new pool
  FlashcardDeck::suspend(cachePath, "alpha");
  EXPECT_TRUE(FlashcardDeck::unsuspend(cachePath, "alpha"));

  const FlashcardDeck::Entry e = at(0);
  EXPECT_EQ(e.box, FlashcardDeck::INBOX_BOX);  // back in the Inbox
  EXPECT_EQ(e.lastDay, 0u);
  EXPECT_EQ(e.excerpt, "ctx");  // context still preserved
  EXPECT_EQ(e.chapter, "Ch1");
}

// --------------------------------------------------------------------------
// Cross-device sync ("fc" blob)
// --------------------------------------------------------------------------

// enroll bumps the per-word version; grade/suspend preserve it (schedule-local).
TEST_F(FlashcardDeckTest, EnrollBumpsVersionScheduleChangesPreserveIt) {
  FlashcardDeck::enroll(cachePath, "cat", "the cat sat", "Ch1");
  const uint32_t catV = at(0).version;
  EXPECT_GT(catV, 0u);

  FlashcardDeck::enroll(cachePath, "dog", "a dog ran", "Ch1");
  EXPECT_GT(at(0).version, catV);  // newest enroll bumped past cat

  // Grading "cat" is a local schedule change -- version unchanged.
  FlashcardDeck::grade(cachePath, "cat", /*correct=*/true, /*today=*/10);
  FlashcardDeck::Entry cat;
  ASSERT_TRUE(findCard(cachePath, "cat", cat));
  EXPECT_EQ(cat.version, catV);
  EXPECT_EQ(cat.box, FlashcardDeck::LEARNING_BOX);

  // Suspend likewise preserves the version.
  FlashcardDeck::suspend(cachePath, "cat");
  ASSERT_TRUE(findCard(cachePath, "cat", cat));
  EXPECT_EQ(cat.version, catV);
}

// A enrolled card appears on B as a fresh box-0 card with its content + version.
TEST_F(FlashcardDeckTest, RoundTripCardContent) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "the cat sat", "Ch1");

  EXPECT_EQ(syncRound(cachePath, B), 1);  // one card added on B

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.chapter, "Ch1");
  EXPECT_EQ(e.excerpt, "the cat sat");
  EXPECT_EQ(e.box, FlashcardDeck::INBOX_BOX);  // a received card lands in the Inbox
  EXPECT_EQ(e.lastDay, 0u);
  EXPECT_EQ(e.version, at(0).version);  // same Lamport version as the source
}

// A newer enroll (higher version) updates B's copy in place.
TEST_F(FlashcardDeckTest, VersionWinsNewerEnroll) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "old sentence", "Ch1");
  syncRound(cachePath, B);

  FlashcardDeck::enroll(cachePath, "cat", "new sentence", "Ch2");  // re-enroll -> higher version
  syncRound(cachePath, B);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.excerpt, "new sentence");
  EXPECT_EQ(e.chapter, "Ch2");
  EXPECT_EQ(e.version, at(0).version);
  EXPECT_EQ(FlashcardDeck::count(B), 1);  // updated in place, not duplicated
}

// A delete on A propagates to B and removes its card.
TEST_F(FlashcardDeckTest, TombstonePropagation) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "x", "Ch1");
  FlashcardDeck::enroll(cachePath, "dog", "y", "Ch1");
  syncRound(cachePath, B);
  EXPECT_EQ(FlashcardDeck::count(B), 2);

  FlashcardDeck::remove(cachePath, "cat");  // writes a tombstone
  int deleted = 0;
  syncRound(cachePath, B, 4096, 1, &deleted);

  EXPECT_EQ(deleted, 1);
  FlashcardDeck::Entry e;
  EXPECT_FALSE(findCard(B, "cat", e));
  EXPECT_TRUE(findCard(B, "dog", e));
}

// Re-enrolling a deleted word (higher version) beats the tombstone on merge.
TEST_F(FlashcardDeckTest, ReEnrollAfterDeleteWins) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "first", "Ch1");
  syncRound(cachePath, B);
  FlashcardDeck::remove(cachePath, "cat");
  syncRound(cachePath, B);
  FlashcardDeck::Entry e;
  ASSERT_FALSE(findCard(B, "cat", e));

  FlashcardDeck::enroll(cachePath, "cat", "reborn", "Ch3");  // version > tombstone
  syncRound(cachePath, B);

  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.excerpt, "reborn");
}

// A remote content update must NOT reset B's local Leitner schedule.
TEST_F(FlashcardDeckTest, FieldLevelMergePreservesSchedule) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "ctx", "Ch1");
  syncRound(cachePath, B);

  // B grades "cat" onto the top box (its own schedule).
  FlashcardDeck::grade(B, "cat", /*correct=*/true, /*today=*/10);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "cat", e));
  ASSERT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
  const uint32_t lastBefore = e.lastDay;

  // A re-enrolls "cat" with new content (higher version) and syncs to B.
  FlashcardDeck::enroll(cachePath, "cat", "updated ctx", "Ch9");
  syncRound(cachePath, B);

  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);  // schedule preserved
  EXPECT_EQ(e.lastDay, lastBefore);               // schedule preserved
  EXPECT_EQ(e.excerpt, "updated ctx");            // content updated
  EXPECT_EQ(e.chapter, "Ch9");
}

// A suspended card on B stays suspended through a remote content update.
TEST_F(FlashcardDeckTest, SuspendSurvivesRemoteUpdate) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "ctx", "Ch1");
  syncRound(cachePath, B);
  FlashcardDeck::suspend(B, "cat");

  FlashcardDeck::enroll(cachePath, "cat", "updated", "Ch2");
  syncRound(cachePath, B);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.box, FlashcardDeck::SUSPENDED);
  EXPECT_EQ(e.excerpt, "updated");
}

// A deck larger than one slice fully propagates over repeated bounded syncs,
// with no lost or duplicated cards (rolling cursor + delta coverage).
TEST_F(FlashcardDeckTest, RollingCursorCoversLargeDeck) {
  const std::string B = makeDevice();
  const int N = 50;
  const std::string longExcerpt(100, 'x');  // fat cards so a 512B slice holds only a few
  for (int i = 0; i < N; i++) {
    char w[16];
    std::snprintf(w, sizeof(w), "word%02d", i);
    FlashcardDeck::enroll(cachePath, w, longExcerpt, "Ch");
  }

  int rounds = 0;
  while (FlashcardDeck::count(B) < N && rounds < 400) {
    syncRound(cachePath, B, /*cap=*/512);
    rounds++;
  }
  EXPECT_LT(rounds, 400);                 // converged
  EXPECT_EQ(FlashcardDeck::count(B), N);  // every card arrived, none duplicated

  // Every source word is present exactly once on B.
  for (int i = 0; i < N; i++) {
    char w[16];
    std::snprintf(w, sizeof(w), "word%02d", i);
    FlashcardDeck::Entry e;
    EXPECT_TRUE(findCard(B, w, e)) << "missing " << w;
  }
  // Extra rounds are idempotent -- count stays N (rolling re-sends are no-ops).
  for (int k = 0; k < 5; k++) syncRound(cachePath, B, 512);
  EXPECT_EQ(FlashcardDeck::count(B), N);
}

// A new tombstone is pushed once as a delta delete, then only heals silently -- it is
// NOT re-counted as a "new" delete every sync. This lets the on-screen "new:-N" tomb
// count converge to 0 instead of perpetually re-broadcasting the whole tomb pile.
TEST_F(FlashcardDeckTest, NewTombPushedOnceThenHealsSilently) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "x", "Ch1");
  FlashcardDeck::enroll(cachePath, "dog", "y", "Ch1");
  syncRound(cachePath, B);  // both cards to B; A's lastVer advances past the enrolls

  FlashcardDeck::remove(cachePath, "cat");  // new tombstone, version > lastVer

  std::vector<uint8_t> buf(4096);
  FlashcardDeck::BlobStats st;
  FlashcardDeck::serializeForUpload(cachePath, buf.data(), buf.size(), &st);
  EXPECT_EQ(st.tombCount, 1);                     // counts as a NEW delete this once
  EXPECT_EQ(st.tombRollCount, 0);                 // not yet healing
  FlashcardDeck::commitUpload(cachePath, st, 1);  // lastVer catches up to the tomb

  // Next serialize: the tomb is now OLD (version <= lastVer). It must not re-count as
  // a new delete -- it only re-broadcasts via the rolling heal (hidden from "-N").
  st = FlashcardDeck::BlobStats{};
  FlashcardDeck::serializeForUpload(cachePath, buf.data(), buf.size(), &st);
  EXPECT_EQ(st.tombCount, 0);      // converged: no "new" delete
  EXPECT_GE(st.tombRollCount, 1);  // still healed in the background
}

// An OLD tombstone (already below the watermark) still reaches a brand-new peer via
// the rolling tomb heal, so a late-joining device can't resurrect a deleted word.
// Proven by the merge deleting the peer's own copy of the word.
TEST_F(FlashcardDeckTest, OldTombHealsToFreshPeer) {
  const std::string B = makeDevice();
  FlashcardDeck::enroll(cachePath, "cat", "x", "Ch1");
  FlashcardDeck::enroll(cachePath, "dog", "y", "Ch1");
  syncRound(cachePath, B);
  FlashcardDeck::remove(cachePath, "cat");
  // Sync several times so the cat-tomb falls below A's watermark (becomes "old").
  for (int i = 0; i < 3; i++) syncRound(cachePath, B);

  // Fresh device C with its own (lower-version) copy of "cat". A's old tomb must still
  // propagate and delete it.
  const std::string C = makeDevice();
  FlashcardDeck::enroll(C, "cat", "localcopy", "Ch");
  int totalDeleted = 0;
  for (int i = 0; i < 10; i++) {
    int d = 0;
    syncRound(cachePath, C, 4096, 1, &d);
    totalDeleted += d;
  }
  EXPECT_GE(totalDeleted, 1);  // the old cat-tomb reached C and removed its card
  FlashcardDeck::Entry e;
  EXPECT_FALSE(findCard(C, "cat", e));  // not resurrected
  EXPECT_TRUE(findCard(C, "dog", e));   // the live card also arrived
}

// A legacy 3-field watermark file (written before tombCursorIndex existed) loads
// cleanly: the first three fields parse and the new field defaults to 0. No format
// version bump -- the file is whitespace-delimited and forward/backward tolerant.
TEST_F(FlashcardDeckTest, LegacyThreeFieldWatermarkLoadsTombCursorZero) {
  const std::string path = cachePath + "/dictionary_flashcards.sync";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  std::fputs("7 3 2", f);  // lastVer cursorIndex lastDeviceCount, no 4th field
  std::fclose(f);

  const FlashcardDeck::SyncWatermark wm = FlashcardDeck::loadWatermark(cachePath);
  EXPECT_EQ(wm.lastVer, 7u);
  EXPECT_EQ(wm.cursorIndex, 3u);
  EXPECT_EQ(wm.lastDeviceCount, 2u);
  EXPECT_EQ(wm.tombCursorIndex, 0u);  // defaulted, not garbage
}

// Adaptive slice cap: floor when constrained, grows with heap, clamped under the
// 64 KB GET aggregate regardless of inputs.
TEST_F(FlashcardDeckTest, AdaptiveSliceCapSizing) {
  // Low heap -> floor.
  EXPECT_EQ(FlashcardDeck::adaptiveSliceCap(/*freeHeap=*/40 * 1024, /*devices=*/1), FlashcardDeck::FC_SLICE_FLOOR);
  // High heap, few devices -> ceiling.
  EXPECT_EQ(FlashcardDeck::adaptiveSliceCap(/*freeHeap=*/100 * 1024, /*devices=*/2), FlashcardDeck::FC_SLICE_CEIL);
  // Never below the floor even with many devices.
  EXPECT_GE(FlashcardDeck::adaptiveSliceCap(80 * 1024, 8), FlashcardDeck::FC_SLICE_FLOOR);
  // Aggregate stays under the 64 KB GET cap for the worst case (8 devices, each
  // a maxed dh blob + counters + this slice).
  constexpr size_t kReserve = 4 * 1024 + 256;
  for (uint32_t devs : {1u, 2u, 4u, 8u}) {
    for (uint32_t heap : {40u, 56u, 72u, 120u}) {
      const size_t cap = FlashcardDeck::adaptiveSliceCap(heap * 1024, devs);
      EXPECT_LE(devs * (kReserve + cap), 64u * 1024u) << "devs=" << devs << " heap=" << heap;
    }
  }
}

// Legacy deck lines (no inline version) parse as version 0 with content intact.
TEST_F(FlashcardDeckTest, LegacyLinesParseAsVersionZero) {
  // Hand-write a legacy 5-field line (word|box|due|chapter|excerpt) and a
  // legacy 4-field line (word|box|due|excerpt) -- neither has a version field.
  const std::string path = cachePath + "/dictionary_flashcards.txt";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  const char* lines = "old5|2|40|ChA|five field excerpt\nold4|1|0|four field excerpt\n";
  std::fwrite(lines, 1, std::strlen(lines), f);
  std::fclose(f);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "old5", e));
  EXPECT_EQ(e.box, 2);
  EXPECT_EQ(e.lastDay, 40u - FlashcardDeck::REST_DAYS[2]);
  EXPECT_EQ(e.chapter, "ChA");
  EXPECT_EQ(e.excerpt, "five field excerpt");
  EXPECT_EQ(e.version, 0u);

  ASSERT_TRUE(findCard(cachePath, "old4", e));
  EXPECT_EQ(e.box, 1);
  EXPECT_EQ(e.chapter, "");
  EXPECT_EQ(e.excerpt, "four field excerpt");
  EXPECT_EQ(e.version, 0u);
}

// --------------------------------------------------------------------------
// dictHash: which dictionary a card was saved from
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, DictHashRoundTrips) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 12345u);
  EXPECT_EQ(at(0).dictHash, 12345u);
}

TEST_F(FlashcardDeckTest, DictHashDefaultsToZeroWhenNotSupplied) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  EXPECT_EQ(at(0).dictHash, 0u);
}

// A re-lookup from the history list has no page and no dictionary context, and passes 0. That
// must not erase what the original in-book lookup recorded -- same rule excerpt/chapter follow.
TEST_F(FlashcardDeckTest, DictHashPreservedOnReEnrollWithoutContext) {
  FlashcardDeck::enroll(cachePath, "alpha", "first ctx", "Ch1", 999u);
  FlashcardDeck::enroll(cachePath, "alpha", "", "", 0u);
  EXPECT_EQ(at(0).dictHash, 999u);
}

// An existing association is the user's to change, via the definition screen's explicit "Set
// Dict" -- never by a later lookup landing in some other dictionary. Without this a set choice
// survives only until the next time the word is looked up.
TEST_F(FlashcardDeckTest, DictHashNotOverwrittenByALaterLookupElsewhere) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 111u);
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 222u);
  EXPECT_EQ(at(0).dictHash, 111u);
  // ...and the explicit set is what does change it.
  ASSERT_TRUE(FlashcardDeck::setCardDict(cachePath, "alpha", 222u));
  EXPECT_EQ(at(0).dictHash, 222u);
  // A lookup after the set leaves the set value alone too.
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 111u);
  EXPECT_EQ(at(0).dictHash, 222u);
}

// A card that records nothing yet is still stamped by the next lookup -- otherwise legacy
// cards and cards synced from a peer that sent no 'D' line could never acquire one.
TEST_F(FlashcardDeckTest, DictHashStampedOnACardThatRecordsNone) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 0u);
  ASSERT_EQ(at(0).dictHash, 0u);
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 333u);
  EXPECT_EQ(at(0).dictHash, 333u);
}

// The local schedule must survive a dictHash write, and the dictHash must survive a grade --
// they are stored on the same line but owned by different halves of the system.
TEST_F(FlashcardDeckTest, DictHashSurvivesGradeAndScheduleSurvivesDictHash) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 777u);
  FlashcardDeck::grade(cachePath, "alpha", /*correct=*/true, /*today=*/100);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "alpha", e));
  EXPECT_EQ(e.dictHash, 777u);
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
}

// A card written before dictHash existed: 7 fields, no hash. Must parse with dictHash 0 and an
// intact excerpt rather than reading the excerpt's leading token as a hash.
TEST_F(FlashcardDeckTest, LegacySevenFieldLineParsesWithoutDictHash) {
  const std::string path = cachePath + "/dictionary_flashcards.txt";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  const char* lines = "old7|2|40|ChA|9|3|seven field excerpt\n";
  std::fwrite(lines, 1, std::strlen(lines), f);
  std::fclose(f);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "old7", e));
  EXPECT_EQ(e.version, 9u);
  EXPECT_EQ(e.count, 3u);
  EXPECT_EQ(e.dictHash, 0u);
  EXPECT_EQ(e.excerpt, "seven field excerpt");
}

// cardDict(): the query the definition screen needs to tell "already this card's dictionary" from
// "this card records none" -- setCardDict collapses both into a bool and cannot be asked.
TEST_F(FlashcardDeckTest, CardDictReportsMissingCard) {
  FlashcardDeck::enroll(cachePath, "present", "ctx", "", 4242u);
  uint32_t hash = 0xDEADBEEF;
  EXPECT_FALSE(FlashcardDeck::cardDict(cachePath, "absent", hash));
  EXPECT_EQ(hash, 0xDEADBEEFu);  // untouched on the miss, so a caller can pre-seed it
}

TEST_F(FlashcardDeckTest, CardDictReturnsRecordedHash) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "", 4242u);
  FlashcardDeck::enroll(cachePath, "beta", "ctx", "", 777u);
  uint32_t hash = 0;
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "alpha", hash));
  EXPECT_EQ(hash, 4242u);
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "beta", hash));
  EXPECT_EQ(hash, 777u);
}

// The optional count out-param. The definition screen draws it as an "xN" badge beside the
// headword, and it rides the pass cardDict already makes rather than costing a second read of the
// deck file.
TEST_F(FlashcardDeckTest, CardDictReportsLookupCount) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "", 4242u);
  uint32_t hash = 0;
  uint32_t count = 0;
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "alpha", hash, &count));
  EXPECT_EQ(count, 1u);  // a first lookup is 1, which is also the "draw no badge" value

  FlashcardDeck::enroll(cachePath, "alpha", "ctx again", "", 4242u);
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "alpha", hash, &count));
  EXPECT_EQ(count, 2u);
  EXPECT_EQ(hash, 4242u);  // still reports the dictionary; the count rides along
}

TEST_F(FlashcardDeckTest, CardDictLeavesCountAloneOnAMiss) {
  FlashcardDeck::enroll(cachePath, "present", "ctx");
  uint32_t hash = 0;
  uint32_t count = 99;
  EXPECT_FALSE(FlashcardDeck::cardDict(cachePath, "absent", hash, &count));
  EXPECT_EQ(count, 99u);  // untouched, same contract as outDictHash
}

// A legacy line carries no count field; it must read as 1 rather than 0, so a caller comparing
// against 1 to suppress the badge treats old cards and new ones alike.
TEST_F(FlashcardDeckTest, CardDictCountDefaultsToOneForLegacyLine) {
  const std::string path = cachePath + "/dictionary_flashcards.txt";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  const char* lines = "old5|2|40|ChA|no version no count excerpt\n";
  std::fwrite(lines, 1, std::strlen(lines), f);
  std::fclose(f);

  uint32_t hash = 0;
  uint32_t count = 0;
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "old5", hash, &count));
  EXPECT_EQ(count, 1u);
}

// A legacy 7-field line has no hash field at all. It must report FOUND with 0, not missing:
// the two mean different things to the caller (0 = offer to stamp it, missing = no card).
TEST_F(FlashcardDeckTest, CardDictReturnsZeroForLegacyLine) {
  const std::string path = cachePath + "/dictionary_flashcards.txt";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  const char* lines = "old7|2|40|ChA|9|3|seven field excerpt\n";
  std::fwrite(lines, 1, std::strlen(lines), f);
  std::fclose(f);

  uint32_t hash = 0xFFFFFFFF;
  ASSERT_TRUE(FlashcardDeck::cardDict(cachePath, "old7", hash));
  EXPECT_EQ(hash, 0u);
}

// The documented limit of the all-digits sniffing, pinned so a future change has to notice it: a
// PRE-EXISTING line whose excerpt still contains a pipe after a numeric token is misread. Lines
// this build writes cannot hit it -- enroll() strips '|' from excerpts (see
// ExcerptStartingWithNumericTokenSurvives) -- but a SHORT legacy line can still trip it.
TEST_F(FlashcardDeckTest, LegacyExcerptWithNumericPipeTokenIsAbsorbedAsDictHash) {
  const std::string path = cachePath + "/dictionary_flashcards.txt";
  std::FILE* f = std::fopen(path.c_str(), "wb");
  ASSERT_NE(f, nullptr);
  const char* lines = "old|0|0|ChA|9|3|1999|was a good year\n";
  std::fwrite(lines, 1, std::strlen(lines), f);
  std::fclose(f);

  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "old", e));
  EXPECT_EQ(e.dictHash, 1999u);  // absorbed -- the known, bounded cost
  EXPECT_EQ(e.excerpt, "was a good year");
}

// --------------------------------------------------------------------------
// dictHash over the sync wire (the 'D' line)
// --------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, DictHashPropagatesToPeer) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx", "Ch1", 4242u);
  uint8_t blob[2048];
  FlashcardDeck::BlobStats st;
  const size_t n = FlashcardDeck::serializeForUpload(cachePath, blob, sizeof(blob), &st);
  ASSERT_GT(n, 0u);

  const std::string peer = makeDevice();
  FlashcardDeck::mergeBlob(peer, blob, n, nullptr);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(peer, "alpha", e));
  EXPECT_EQ(e.dictHash, 4242u);
  EXPECT_EQ(e.excerpt, "ctx");  // the card line itself is untouched by the 'D' line
}

// A card with no association emits no 'D' line, and the peer simply has none.
TEST_F(FlashcardDeckTest, NoDictHashMeansNoAssociationOnPeer) {
  FlashcardDeck::enroll(cachePath, "alpha", "ctx");
  uint8_t blob[2048];
  FlashcardDeck::BlobStats st;
  const size_t n = FlashcardDeck::serializeForUpload(cachePath, blob, sizeof(blob), &st);
  ASSERT_GT(n, 0u);

  const std::string peer = makeDevice();
  FlashcardDeck::mergeBlob(peer, blob, n, nullptr);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(peer, "alpha", e));
  EXPECT_EQ(e.dictHash, 0u);
}

// A 'D' for a word the peer does not have must be dropped, not create a card.
TEST_F(FlashcardDeckTest, DictLineForUnknownWordIsIgnored) {
  const std::string peer = makeDevice();
  const char* blob = "Dghost|55|7\n";
  const int added = FlashcardDeck::mergeBlob(peer, reinterpret_cast<const uint8_t*>(blob), std::strlen(blob), nullptr);
  EXPECT_EQ(added, 0);
  EXPECT_EQ(FlashcardDeck::count(peer), 0);
}

// The peer's own Leitner schedule is local and must not be disturbed by an incoming association.
TEST_F(FlashcardDeckTest, DictLineDoesNotDisturbLocalSchedule) {
  const std::string peer = makeDevice();
  FlashcardDeck::enroll(peer, "alpha", "ctx");
  FlashcardDeck::grade(peer, "alpha", /*correct=*/true, /*today=*/100);
  FlashcardDeck::Entry before;
  ASSERT_TRUE(findCard(peer, "alpha", before));

  const std::string line = "Dalpha|8080|" + std::to_string(before.version) + "\n";
  FlashcardDeck::mergeBlob(peer, reinterpret_cast<const uint8_t*>(line.data()), line.size(), nullptr);

  FlashcardDeck::Entry after;
  ASSERT_TRUE(findCard(peer, "alpha", after));
  EXPECT_EQ(after.dictHash, 8080u);
  EXPECT_EQ(after.box, before.box);
  EXPECT_EQ(after.lastDay, before.lastDay);
  EXPECT_EQ(after.excerpt, before.excerpt);
}

// A blob from an older device carries no 'D' lines at all; merging must still work unchanged.
TEST_F(FlashcardDeckTest, BlobWithoutDictLinesStillMerges) {
  const std::string peer = makeDevice();
  const char* blob = "Halpha|ChA|5|some excerpt\n";
  const int added = FlashcardDeck::mergeBlob(peer, reinterpret_cast<const uint8_t*>(blob), std::strlen(blob), nullptr);
  EXPECT_EQ(added, 1);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(peer, "alpha", e));
  EXPECT_EQ(e.excerpt, "some excerpt");
  EXPECT_EQ(e.dictHash, 0u);
}

// --- Stopword filter -----------------------------------------------------------
//
// Enrollment is automatic on every in-book lookup, and LookupHistory::addWordIf drops
// closed-class function words. Without the same filter here, tapping "a" was kept out of the
// history log and still created a card — the two per-book lists disagreeing about one lookup.

TEST_F(FlashcardDeckTest, StopwordsAreNotEnrolled) {
  for (const char* w : {"a", "the", "of", "would", "themselves"}) {
    EXPECT_FALSE(FlashcardDeck::enroll(cachePath, w, "some sentence")) << w;
  }
  EXPECT_EQ(FlashcardDeck::count(cachePath), 0);
}

TEST_F(FlashcardDeckTest, StopwordFilterIsCaseInsensitiveAndSparesContentWords) {
  EXPECT_FALSE(FlashcardDeck::enroll(cachePath, "The", "capitalised at a sentence start"));
  // Deliberately omitted from the list because their content sense is common (DictStopwords.h).
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "will", "a last will and testament"));
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "serendipity", "pure serendipity"));

  FlashcardDeck::Entry e;
  EXPECT_FALSE(findCard(cachePath, "the", e));
  EXPECT_TRUE(findCard(cachePath, "will", e));
  EXPECT_TRUE(findCard(cachePath, "serendipity", e));
}

// The filter guards automatic capture, not the sync merge: a peer on older firmware may still
// send a stopword card, and dropping it here would break Lamport convergence. Mirrors the same
// carve-out LookupHistory::mergeBlob makes.
TEST_F(FlashcardDeckTest, StopwordFilterDoesNotApplyToTheSyncMerge) {
  const std::string peer = makeDevice();
  const char* blob = "Hthe|ChA|5|sent by an older device\n";
  EXPECT_EQ(FlashcardDeck::mergeBlob(peer, reinterpret_cast<const uint8_t*>(blob), std::strlen(blob), nullptr), 1);
  FlashcardDeck::Entry e;
  EXPECT_TRUE(findCard(peer, "the", e));
}

// --- Page anchors ----------------------------------------------------------------------
//
// The chapter field doubles as the lookup's page anchor: enroll appends " X/Y" to the title,
// and the reader's page underline resolves a card to a page from it. The parse is shared with
// the card face's footer, so one rule covers both.

TEST_F(FlashcardDeckTest, ParseChapterPageSplitsTitleFromToken) {
  const char* ch = "Chapter 22: Sign of the Bident 11/27";
  int titleLen = -1, page = -1, count = -1;
  ASSERT_TRUE(FlashcardDeck::parseChapterPage(ch, static_cast<int>(std::strlen(ch)), &titleLen, &page, &count));
  EXPECT_EQ(std::string(ch, titleLen), "Chapter 22: Sign of the Bident");
  EXPECT_EQ(page, 11);
  EXPECT_EQ(count, 27);
}

TEST_F(FlashcardDeckTest, ParseChapterPageRejectsWhatIsNotAToken) {
  int titleLen = -1, page = -1, count = -1;
  // A title with no token at all, and one whose last word is digits but carries no '/'.
  const char* plain = "Chapter 22";
  EXPECT_FALSE(FlashcardDeck::parseChapterPage(plain, static_cast<int>(std::strlen(plain)), &titleLen, &page, &count));
  const char* noSlash = "Room 101";
  EXPECT_FALSE(
      FlashcardDeck::parseChapterPage(noSlash, static_cast<int>(std::strlen(noSlash)), &titleLen, &page, &count));
  // A token cut in half by the chapter cap is not a token either.
  const char* truncated = "A very long chapter title 11/";
  ASSERT_TRUE(
      FlashcardDeck::parseChapterPage(truncated, static_cast<int>(std::strlen(truncated)), &titleLen, &page, &count));
  EXPECT_EQ(count, 0);  // no denominator: the reader treats this as unanchored
  EXPECT_EQ(titleLen, static_cast<int>(std::strlen("A very long chapter title")));
  // Nothing at all.
  EXPECT_FALSE(FlashcardDeck::parseChapterPage(nullptr, 0, &titleLen, &page, &count));
}

TEST_F(FlashcardDeckTest, ParseChapterPageKeepsATitleThatEndsInDigits) {
  const char* ch = "Part 3 4/9";
  int titleLen = -1, page = -1, count = -1;
  ASSERT_TRUE(FlashcardDeck::parseChapterPage(ch, static_cast<int>(std::strlen(ch)), &titleLen, &page, &count));
  EXPECT_EQ(std::string(ch, titleLen), "Part 3");
  EXPECT_EQ(page, 4);
  EXPECT_EQ(count, 9);
}

TEST_F(FlashcardDeckTest, LongChapterTitleKeepsItsPageToken) {
  const std::string title = "Chapter Eleven: The Reality Distortion Field: Playing by His Own Set of Rules";
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "m\xC3\xA9lange", "a confounding m\xC3\xA9lange of", title + " 5/41"));
  FlashcardDeck::Entry e;
  ASSERT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 1, &e), 1);
  int titleLen = -1, page = -1, count = -1;
  ASSERT_TRUE(
      FlashcardDeck::parseChapterPage(e.chapter.c_str(), static_cast<int>(e.chapter.size()), &titleLen, &page, &count));
  EXPECT_EQ(std::string(e.chapter.c_str(), titleLen), title);
  EXPECT_EQ(page, 5);
  EXPECT_EQ(count, 41);
}

TEST_F(FlashcardDeckTest, SetCardPageRewritesOnlyTheTokenAndKeepsTheVersion) {
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "skunkworks", "a small skunkworks project", "Chapter Nine 24/35"));
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "vermiform", "nasty vermiform creature", "Sign of the Bident"));
  FlashcardDeck::Entry before[2];
  ASSERT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 2, before), 2);

  EXPECT_TRUE(FlashcardDeck::setCardPage(cachePath, "skunkworks", 13, 51));
  EXPECT_FALSE(FlashcardDeck::setCardPage(cachePath, "skunkworks", 13, 51));  // already there
  EXPECT_TRUE(FlashcardDeck::setCardPage(cachePath, "vermiform", 2, 9));      // no token yet: one is appended
  EXPECT_FALSE(FlashcardDeck::setCardPage(cachePath, "vermiform", 2, 9));
  EXPECT_FALSE(FlashcardDeck::setCardPage(cachePath, "absent", 2, 9));

  FlashcardDeck::Entry e[2];
  ASSERT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 2, e), 2);
  EXPECT_EQ(e[1].chapter, "Chapter Nine 13/51");
  EXPECT_EQ(e[1].excerpt, "a small skunkworks project");
  EXPECT_EQ(e[0].chapter, "Sign of the Bident 2/9");
  EXPECT_EQ(e[0].version, before[0].version);
  EXPECT_EQ(e[1].version, before[1].version);  // local only: nothing to propagate
}

TEST_F(FlashcardDeckTest, SetCardPageLeavesACapCutTitleAlone) {
  // A title the cap cut fills the chapter field, so no token fits beside it.
  const std::string title(FlashcardDeck::CHAPTER_MAX + 20, 'x');
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "lagniappe", "a little lagniappe", title));
  EXPECT_FALSE(FlashcardDeck::setCardPage(cachePath, "lagniappe", 3, 40));
  FlashcardDeck::Entry e;
  ASSERT_EQ(FlashcardDeck::loadWindow(cachePath, 0, 1, &e), 1);
  EXPECT_EQ(e.chapter.find('/'), std::string::npos);
}

struct Anchor {
  std::string word;
  std::string title;
  int page;
  int pageCount;
};

TEST_F(FlashcardDeckTest, ForEachCardAnchorStreamsWordsWithTheirPages) {
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "pews", "lined with pews.", "Sign of the Bident 11/27"));
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "helix", "a double helix", "Sign of the Bident 12/27"));
  // A card with no page token at all (a legacy card, or one synced from a peer).
  EXPECT_TRUE(FlashcardDeck::enroll(cachePath, "vermiform", "nasty vermiform creature", "Sign of the Bident"));

  std::vector<Anchor> got;
  ASSERT_TRUE(FlashcardDeck::forEachCardAnchor(
      cachePath,
      [](void* ctx, const char* word, int wordLen, const char* title, int titleLen, int page, int pageCount,
         const char* excerpt, int excerptLen) {
        (void)excerpt;
        (void)excerptLen;
        static_cast<std::vector<Anchor>*>(ctx)->push_back(
            Anchor{std::string(word, wordLen), std::string(title, titleLen > 0 ? titleLen : 0), page, pageCount});
        return true;
      },
      &got));

  ASSERT_EQ(got.size(), 3u);
  EXPECT_EQ(got[0].word, "pews");
  EXPECT_EQ(got[0].title, "Sign of the Bident");
  EXPECT_EQ(got[0].page, 11);
  EXPECT_EQ(got[0].pageCount, 27);
  EXPECT_EQ(got[1].word, "helix");
  EXPECT_EQ(got[1].page, 12);
  // Unanchored card: the title survives whole, the page reports 0.
  EXPECT_EQ(got[2].word, "vermiform");
  EXPECT_EQ(got[2].title, "Sign of the Bident");
  EXPECT_EQ(got[2].page, 0);
  EXPECT_EQ(got[2].pageCount, 0);
}

// --- Surface form ----------------------------------------------------------------------
//
// A "Did you mean?" lookup files the card under the SUGGESTION, so the card word can differ
// from the word the page printed. Both marks (the excerpt underline and the reader-page one)
// have to land on the printed form, which is recovered from the card's own excerpt.

static std::string surfaceOf(const std::string& word, const std::string& excerpt) {
  int len = 0;
  const char* p = FlashcardDeck::findSurfaceForm(word.c_str(), static_cast<int>(word.size()), excerpt.c_str(),
                                                 static_cast<int>(excerpt.size()), &len);
  return p ? std::string(p, static_cast<size_t>(len)) : std::string();
}

TEST_F(FlashcardDeckTest, SurfaceFormPrefersAnExactOccurrence) {
  EXPECT_EQ(surfaceOf("helix", "in the form of a double helix that spiraled"), "helix");
  // Case as printed, not as filed.
  EXPECT_EQ(surfaceOf("citra", "Citra followed a stone path"), "Citra");
  // An exact hit wins even when an inflected sibling sits in the same sentence.
  EXPECT_EQ(surfaceOf("pontificate", "he would pontificate; his pontifications were tedious"), "pontificate");
}

TEST_F(FlashcardDeckTest, SurfaceFormRecoversTheInflectedPrintedWord) {
  EXPECT_EQ(surfaceOf("pontificate", "Goddard's pontifications were"), "pontifications");
  // Trailing punctuation belongs to the sentence, not the word.
  EXPECT_EQ(surfaceOf("pontificate", "and so, pontifications, endlessly"), "pontifications");
  // The headword inside a longer printed word is not an occurrence of it: the mark covers the
  // word the page shows, not its first half.
  EXPECT_EQ(surfaceOf("administer", "\"Gleaning is performed, not administered,\" Scythe Goddard"), "administered");
  EXPECT_EQ(surfaceOf("helix", "a nasty vermiform creature and some helices"), "helices");
}

TEST_F(FlashcardDeckTest, SurfaceFormRejectsWhatIsMerelySimilar) {
  // Four shared letters out of seven is a coincidence, not an inflection.
  EXPECT_EQ(surfaceOf("pontificate", "he fell from the pontoon"), "");
  // Short words cannot clear the minimum prefix — "ox" must not drag in "oxen".
  EXPECT_EQ(surfaceOf("ox", "the oxen were slow"), "");
  // Nothing in common at all.
  EXPECT_EQ(surfaceOf("pontificate", "a stone fracturing and shooting forth bolts"), "");
}

TEST_F(FlashcardDeckTest, SurfaceFormIsExactOnlyForCjk) {
  const std::string sentence = "\xE4\xBB\x96\xE6\x98\xAF\xE4\xB8\xAD\xE5\x9B\xBD\xE4\xBA\xBA";  // 他是中国人
  EXPECT_EQ(surfaceOf("\xE4\xB8\xAD\xE5\x9B\xBD\xE4\xBA\xBA", sentence), "\xE4\xB8\xAD\xE5\x9B\xBD\xE4\xBA\xBA");
  // A CJK headword absent from the excerpt gets no prefix-family fallback: 中国 must not be
  // recovered from a sentence that only contains 中文.
  const std::string other = "\xE4\xBB\x96\xE5\xAD\xA6\xE4\xB8\xAD\xE6\x96\x87";  // 他学中文
  EXPECT_EQ(surfaceOf("\xE4\xB8\xAD\xE5\x9B\xBD", other), "");
}

TEST_F(FlashcardDeckTest, SurfaceFormHandlesEmptyInput) {
  EXPECT_EQ(surfaceOf("pontificate", ""), "");
  EXPECT_EQ(surfaceOf("", "Goddard's pontifications were"), "");
}

}  // namespace

// --- Bilingual excerpt: sentence + U+2029 + the book's translation -----------------------------

namespace {
const std::string kSep = FlashcardDeck::kTranslationSep;
}

TEST_F(FlashcardDeckTest, TranslationExcerptRoundTrips) {
  const std::string excerpt = "\xe5\x88\x98\xe5\xa4\x87\xe7\xbb\x93\xe8\xaf\x86\xe4\xba\x86\xe5\x85\xb3\xe7\xbe\xbd" +
                              kSep + "Liu Bei met Guan Yu.";
  FlashcardDeck::enroll(cachePath, "\xe7\xbb\x93\xe8\xaf\x86", excerpt);
  EXPECT_EQ(at(0).excerpt, excerpt);
}

TEST_F(FlashcardDeckTest, SourceLengthStopsAtTheSeparator) {
  const std::string withTr = "abc" + kSep + "def";
  EXPECT_EQ(FlashcardDeck::sourceLength(withTr.c_str(), static_cast<int>(withTr.size())), 3);
  EXPECT_EQ(FlashcardDeck::sourceLength("plain", 5), 5);
  EXPECT_EQ(FlashcardDeck::sourceLength(nullptr, 0), 0);
}

// The page underline and Go to page search the excerpt for the word; a word that appears only in
// the translation must not match, or the mark would point at text the page does not print.
TEST_F(FlashcardDeckTest, SurfaceFormIgnoresTheTranslation) {
  const std::string excerpt = "\xe5\x88\x98\xe5\xa4\x87\xe7\xbb\x93\xe8\xaf\x86" + kSep + "Liu Bei met Guan Yu";
  int len = 0;
  EXPECT_EQ(FlashcardDeck::findSurfaceForm("met", 3, excerpt.c_str(), static_cast<int>(excerpt.size()), &len), nullptr);
  const char* hit = FlashcardDeck::findSurfaceForm("\xe7\xbb\x93\xe8\xaf\x86", 6, excerpt.c_str(),
                                                   static_cast<int>(excerpt.size()), &len);
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(hit - excerpt.c_str(), 6);
  EXPECT_EQ(len, 6);
}

// The cap is sized so the longest line (full chapter + full excerpt) still fits the 512-byte
// streaming buffer: both fields come back whole.
TEST_F(FlashcardDeckTest, LongestLineFitsTheStreamingBuffer) {
  const std::string chapter(FlashcardDeck::CHAPTER_MAX, 'c');
  const std::string excerpt(FlashcardDeck::EXCERPT_MAX, 'x');
  const std::string word(48, 'w');
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, word, excerpt, chapter));
  EXPECT_EQ(at(0).word, word);
  EXPECT_EQ(at(0).chapter, chapter);
  EXPECT_EQ(at(0).excerpt, excerpt);
}

// Word select files the punctuation it leaves out under the token after it; adjacent marks merge.
TEST(PunctGaps, MergesAndFindsGaps) {
  PunctGaps gaps;
  gaps.clear();
  gaps.add(3, "\xe3\x80\x82", 3);  // 。
  gaps.add(3, "\xe3\x80\x8c", 3);  // 「 straight after: one gap
  gaps.add(7, "/", 1);
  EXPECT_EQ(gaps.before(3), std::string_view("\xe3\x80\x82\xe3\x80\x8c"));
  EXPECT_EQ(gaps.before(7), std::string_view("/"));
  EXPECT_TRUE(gaps.before(4).empty());
  EXPECT_TRUE(gaps.before(0).empty());
}

TEST(PunctGaps, StopsAtItsCapWithoutCorruptingEarlierGaps) {
  PunctGaps gaps;
  gaps.clear();
  for (int i = 0; i < PunctGaps::kMaxGaps + 10; i++) gaps.add(i, ",", 1);
  EXPECT_EQ(gaps.before(0), std::string_view(","));
  EXPECT_EQ(gaps.before(PunctGaps::kMaxGaps - 1), std::string_view(","));
  EXPECT_TRUE(gaps.before(PunctGaps::kMaxGaps).empty());
}

// A horizontal page files the whole reading on the group's first token; a vertical page splits it
// over the base characters. Both read back as one group.
TEST(RubyNotes, GroupsLeaderAndContinuations) {
  RubyNotes ruby;
  ruby.clear();
  ruby.add(2, "\xe3\x81\x82\xe3\x81\x97\xe3\x81\x9f", 9, false);  // 明 あした
  ruby.add(3, "", 0, true);                                       // 日
  ruby.add(5, "\xe3\x81\x8b", 3, false);                          // 漢 か
  ruby.add(6, "\xe3\x82\x93\xe3\x81\x98", 6, true);               // 字 んじ
  ruby.add(9, "x", 1, true);                                      // orphan continuation: ignored
  ASSERT_EQ(ruby.startingAt(2), 0);
  EXPECT_EQ(ruby.lastOf(0), 3);
  EXPECT_EQ(ruby.reading(0), std::string_view("\xe3\x81\x82\xe3\x81\x97\xe3\x81\x9f"));
  ASSERT_EQ(ruby.startingAt(5), 1);
  EXPECT_EQ(ruby.lastOf(1), 6);
  EXPECT_EQ(ruby.reading(1), std::string_view("\xe3\x81\x8b\xe3\x82\x93\xe3\x81\x98"));
  EXPECT_EQ(ruby.startingAt(3), -1);
  EXPECT_TRUE(ruby.touches(3, 4));
  EXPECT_FALSE(ruby.touches(7, 9));
}

namespace {
struct RubySeen {
  int start = -1, end = -1;
  std::string reading;
  int count = 0;
};
void seeRuby(void* ctx, int s, int e, const char* r, int n) {
  auto* seen = static_cast<RubySeen*>(ctx);
  seen->start = s;
  seen->end = e;
  seen->reading.assign(r, static_cast<size_t>(n));
  seen->count++;
}
}  // namespace

// The card face and matching read the base text; the reading comes back with its base's range.
TEST(FlashcardDeckRuby, StripKeepsBaseAndReportsReading) {
  const std::string in = std::string("\xe3\x81\xaf") + FlashcardDeck::kRubyOpen + "\xe6\x98\x8e\xe6\x97\xa5" +
                         FlashcardDeck::kRubySep + "\xe3\x81\x82\xe3\x81\x97\xe3\x81\x9f" + FlashcardDeck::kRubyClose +
                         "\xe3\x80\x82";  // は￹明日￺あした￻。
  char out[64];
  RubySeen seen;
  const int n = FlashcardDeck::stripRuby(in.data(), static_cast<int>(in.size()), out, 63, seeRuby, &seen);
  EXPECT_EQ(std::string(out, n), "\xe3\x81\xaf\xe6\x98\x8e\xe6\x97\xa5\xe3\x80\x82");
  EXPECT_EQ(seen.count, 1);
  EXPECT_EQ(seen.start, 3);
  EXPECT_EQ(seen.end, 9);
  EXPECT_EQ(seen.reading, "\xe3\x81\x82\xe3\x81\x97\xe3\x81\x9f");
  // Plain text passes through unchanged, and a short buffer never ends mid-character.
  EXPECT_EQ(FlashcardDeck::stripRuby("abc", 3, out, 63), 3);
  EXPECT_EQ(FlashcardDeck::stripRuby(in.data(), static_cast<int>(in.size()), out, 5), 3);
}

// ---------------------------------------------------------------------------
// Places
// ---------------------------------------------------------------------------

TEST_F(FlashcardDeckTest, PlacesAddDedupeAndCap) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "vertical", "first vertical line", "Ch1 3/20"));
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "vertical"), 1);
  EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "absent", "x", "Ch1 1/2"), FlashcardDeck::AddPlaceResult::NoCard);
  // The card's own page and sentence count as saved.
  EXPECT_TRUE(FlashcardDeck::hasPlace(cachePath, "vertical", "other words", "Ch1 3/20"));
  EXPECT_TRUE(FlashcardDeck::hasPlace(cachePath, "vertical", "first vertical line", "Ch1 4/22"));
  EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "vertical", "first vertical line", "Ch1 4/22"),
            FlashcardDeck::AddPlaceResult::AlreadySaved);
  for (int i = 0; i < 6; i++) {
    const std::string ex = "vertical sentence " + std::to_string(i);
    const std::string ch = "Ch2 " + std::to_string(i + 1) + "/30";
    EXPECT_FALSE(FlashcardDeck::hasPlace(cachePath, "vertical", ex, ch));
    EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "vertical", ex, ch), FlashcardDeck::AddPlaceResult::Added);
    EXPECT_TRUE(FlashcardDeck::hasPlace(cachePath, "vertical", ex, ch));
  }
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "vertical"), FlashcardDeck::MAX_PLACES);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(FlashcardDeck::loadPlace(cachePath, "vertical", 0, e));
  EXPECT_EQ(e.excerpt, "first vertical line");  // the first place always stays
  ASSERT_TRUE(FlashcardDeck::loadPlace(cachePath, "vertical", 1, e));
  EXPECT_EQ(e.excerpt, "vertical sentence 2");  // the oldest extras went
  ASSERT_TRUE(FlashcardDeck::loadPlace(cachePath, "vertical", 4, e));
  EXPECT_EQ(e.excerpt, "vertical sentence 5");
  EXPECT_EQ(e.chapter, "Ch2 6/30");
  EXPECT_FALSE(FlashcardDeck::loadPlace(cachePath, "vertical", 5, e));
}

// Manga places carry no page token: the same panel's two bubbles are two places, and the card's
// first bubble is kept rather than re-anchored.
TEST_F(FlashcardDeckTest, PlacesWithoutPageToken) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "attack", "attack ready", "Panel 6 · Page 3"));
  EXPECT_FALSE(FlashcardDeck::hasPlace(cachePath, "attack", "then attack", "Panel 6 · Page 3"));
  EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "attack", "then attack", "Panel 6 · Page 3", true),
            FlashcardDeck::AddPlaceResult::Added);
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "attack"), 2);
  EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "attack", "then attack", "Panel 6 · Page 3", true),
            FlashcardDeck::AddPlaceResult::AlreadySaved);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "attack", e));
  EXPECT_EQ(e.excerpt, "attack ready");
  // Without the flag such a card is taken as having no page yet: re-anchored, as before.
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "guard", "guard one", "Panel 1 · Page 2"));
  EXPECT_EQ(FlashcardDeck::addPlace(cachePath, "guard", "guard two", "Panel 1 · Page 2"),
            FlashcardDeck::AddPlaceResult::Added);
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "guard"), 1);
}

TEST_F(FlashcardDeckTest, PlacesRemoveAndPromote) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "helix", "a helix here", "A 1/5"));
  EXPECT_FALSE(FlashcardDeck::removePlace(cachePath, "helix", 0));  // only place: delete the card instead
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "helix", "helix two", "B 2/5"), FlashcardDeck::AddPlaceResult::Added);
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "helix", "helix three", "C 3/5"), FlashcardDeck::AddPlaceResult::Added);
  EXPECT_EQ(FlashcardDeck::placeIndexOf(cachePath, "helix", "helix three", 11), 2);
  EXPECT_EQ(FlashcardDeck::placeIndexOf(cachePath, "helix", "a helix here", 12), 0);
  ASSERT_TRUE(FlashcardDeck::removePlace(cachePath, "helix", 0));  // place 0 takes the first extra
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "helix", e));
  EXPECT_EQ(e.excerpt, "helix two");
  EXPECT_EQ(e.chapter, "B 2/5");
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "helix"), 2);
  ASSERT_TRUE(FlashcardDeck::setPlacePage(cachePath, "helix", 1, 4, 6));
  ASSERT_TRUE(FlashcardDeck::loadPlace(cachePath, "helix", 1, e));
  EXPECT_EQ(e.chapter, "C 4/6");
  EXPECT_EQ(e.excerpt, "helix three");
  ASSERT_TRUE(FlashcardDeck::removePlace(cachePath, "helix", 1));
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "helix"), 1);
}

TEST_F(FlashcardDeckTest, PlacesGoWithTheCardAndAnchorTheBook) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "pews", "the pews", "A 1/5"));
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "nave", "the nave", "A 1/5"));
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "pews", "more pews", "B 2/5"), FlashcardDeck::AddPlaceResult::Added);
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "nave", "a nave", "B 3/5"), FlashcardDeck::AddPlaceResult::Added);
  int anchors = 0;
  FlashcardDeck::forEachCardAnchor(
      cachePath,
      [](void* ctx, const char*, int, const char*, int, int page, int, const char*, int) {
        if (page > 0) ++*static_cast<int*>(ctx);
        return true;
      },
      &anchors);
  EXPECT_EQ(anchors, 4);
  ASSERT_TRUE(FlashcardDeck::remove(cachePath, "pews"));
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "pews", "pews again", "C 1/5"));
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "pews"), 1);  // the old places did not come back
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "nave"), 2);
}

TEST_F(FlashcardDeckTest, ReLookupKeepsAnAnchoredCardsPlace) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "skein", "a skein of wool", "A 1/5"));
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "skein", "another skein", "B 2/5"));
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(cachePath, "skein", e));
  EXPECT_EQ(e.excerpt, "a skein of wool");
  EXPECT_EQ(e.chapter, "A 1/5");
  EXPECT_EQ(e.count, 2u);
  // A card with no page yet takes the first page it is looked up on.
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "loom", "", ""));
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "loom", "the loom", "C 3/5"), FlashcardDeck::AddPlaceResult::Added);
  ASSERT_TRUE(findCard(cachePath, "loom", e));
  EXPECT_EQ(e.chapter, "C 3/5");
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "loom"), 1);
}

// --------------------------------------------------------------------------
// Schedule and places sync
// --------------------------------------------------------------------------

namespace {
Sched stamped(uint8_t box, uint32_t last, uint8_t misses, uint32_t ver, uint16_t tag, uint32_t bver = 0,
              uint16_t btag = 0) {
  Sched s = sched(box, last, false, misses);
  s.schedVer = ver;
  s.schedTag = tag;
  s.baseVer = bver;
  s.baseTag = btag;
  return s;
}
}  // namespace

TEST(FlashcardSchedSync, ConflictRule) {
  using FD = FlashcardDeck;
  const Sched mine = stamped(FD::FAMILIAR_BOX, 100, 0, 5, 1);
  // Same stamp: nothing to do.
  EXPECT_FALSE(FD::takeIncomingSched(mine, mine));
  // Made on top of ours: taken, even with an earlier day and a higher box.
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::MASTERED_BOX, 90, 0, 3, 2, 5, 1)));
  // Ours made on top of it: kept.
  EXPECT_FALSE(
      FD::takeIncomingSched(stamped(FD::FAMILIAR_BOX, 100, 0, 6, 1, 4, 2), stamped(FD::INBOX_BOX, 200, 0, 4, 2)));
  // The same device's later and earlier changes.
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::LEARNING_BOX, 90, 0, 9, 1)));
  EXPECT_FALSE(FD::takeIncomingSched(mine, stamped(FD::LEARNING_BOX, 120, 0, 4, 1)));
  // Concurrent: the later day wins.
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::MASTERED_BOX, 101, 0, 2, 2)));
  EXPECT_FALSE(FD::takeIncomingSched(mine, stamped(FD::LEARNING_BOX, 99, 3, 9, 2)));
  // Concurrent, same day: the lower box wins; Suspended is lowest.
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::LEARNING_BOX, 100, 0, 2, 2)));
  EXPECT_FALSE(FD::takeIncomingSched(mine, stamped(FD::MASTERED_BOX, 100, 0, 9, 2)));
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::SUSPENDED, 100, 0, 2, 2)));
  // No clock on one side: the day is skipped, the lower box decides.
  EXPECT_TRUE(FD::takeIncomingSched(stamped(FD::MASTERED_BOX, 0, 0, 5, 1), stamped(FD::LEARNING_BOX, 200, 0, 4, 2)));
  EXPECT_FALSE(FD::takeIncomingSched(stamped(FD::LEARNING_BOX, 0, 0, 5, 1), stamped(FD::MASTERED_BOX, 200, 0, 4, 2)));
  // Same box: more misses wins; then the higher stamp.
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::FAMILIAR_BOX, 100, 2, 2, 2)));
  EXPECT_TRUE(FD::takeIncomingSched(mine, stamped(FD::FAMILIAR_BOX, 100, 0, 5, 2)));
  EXPECT_FALSE(FD::takeIncomingSched(mine, stamped(FD::FAMILIAR_BOX, 100, 0, 5, 0 + 0)));
  // Unstamped.
  EXPECT_FALSE(FD::takeIncomingSched(mine, stamped(FD::LEARNING_BOX, 300, 0, 0, 0)));
  EXPECT_TRUE(FD::takeIncomingSched(stamped(FD::MASTERED_BOX, 300, 0, 0, 0), stamped(FD::LEARNING_BOX, 1, 0, 1, 2)));
}

TEST(FlashcardSchedSync, ConcurrentRuleIsSymmetric) {
  using FD = FlashcardDeck;
  const Sched all[] = {
      stamped(FD::LEARNING_BOX, 100, 0, 5, 1), stamped(FD::FAMILIAR_BOX, 100, 0, 5, 2),
      stamped(FD::FAMILIAR_BOX, 101, 0, 4, 3), stamped(FD::SUSPENDED, 0, 1, 7, 4),
      stamped(FD::MASTERED_BOX, 0, 0, 7, 5),   stamped(FD::FAMILIAR_BOX, 100, 3, 6, 6),
      stamped(FD::FAMILIAR_BOX, 100, 3, 6, 7),
  };
  for (const auto& a : all)
    for (const auto& b : all) {
      if (&a == &b) continue;
      EXPECT_NE(FD::takeIncomingSched(a, b), FD::takeIncomingSched(b, a));
    }
}

TEST_F(FlashcardDeckTest, ScheduleSyncsToPeer) {
  const std::string B = makeDevice();
  FlashcardDeck::setDeviceTag(1);
  FlashcardDeck::enroll(cachePath, "cat", "ctx", "Ch1");
  syncRound(cachePath, B);
  ASSERT_TRUE(FlashcardDeck::grade(cachePath, "cat", true, 10));
  ASSERT_TRUE(FlashcardDeck::grade(cachePath, "cat", true, 20));
  syncRound(cachePath, B);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "cat", e));
  EXPECT_EQ(e.box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_EQ(e.lastDay, 20u);
  // B carries on from there; A takes B's later review.
  FlashcardDeck::setDeviceTag(2);
  ASSERT_TRUE(FlashcardDeck::grade(B, "cat", true, 30));
  syncRound(B, cachePath);
  EXPECT_EQ(at(0).box, FlashcardDeck::MASTERED_BOX);
  EXPECT_EQ(at(0).lastDay, 30u);
}

TEST_F(FlashcardDeckTest, NewCardArrivesWithItsSchedule) {
  const std::string B = makeDevice();
  FlashcardDeck::setDeviceTag(1);
  FlashcardDeck::enroll(cachePath, "owl", "ctx", "Ch1");
  ASSERT_TRUE(FlashcardDeck::grade(cachePath, "owl", false, 12));
  syncRound(cachePath, B);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "owl", e));
  EXPECT_EQ(e.box, FlashcardDeck::LEARNING_BOX);
  EXPECT_EQ(e.misses, 1);
  EXPECT_EQ(e.lastDay, 12u);
}

TEST_F(FlashcardDeckTest, ConcurrentReviewsConvergeInEitherOrder) {
  for (int order = 0; order < 2; order++) {
    const std::string A = makeDevice();
    const std::string B = makeDevice();
    FlashcardDeck::setDeviceTag(1);
    FlashcardDeck::enroll(A, "fox", "ctx", "Ch1");
    ASSERT_TRUE(FlashcardDeck::grade(A, "fox", true, 5));
    ASSERT_TRUE(FlashcardDeck::grade(A, "fox", true, 10));  // Familiar
    syncRound(A, B);
    // Both review on day 20 without syncing: A right, B wrong.
    ASSERT_TRUE(FlashcardDeck::grade(A, "fox", true, 20));
    FlashcardDeck::setDeviceTag(2);
    ASSERT_TRUE(FlashcardDeck::grade(B, "fox", false, 20));
    if (order == 0) {
      syncRound(A, B);
      syncRound(B, A);
    } else {
      syncRound(B, A);
      syncRound(A, B);
    }
    FlashcardDeck::Entry ea, eb;
    ASSERT_TRUE(findCard(A, "fox", ea));
    ASSERT_TRUE(findCard(B, "fox", eb));
    EXPECT_EQ(ea.box, FlashcardDeck::LEARNING_BOX) << "order " << order;  // the cautious result
    EXPECT_EQ(eb.box, FlashcardDeck::LEARNING_BOX) << "order " << order;
  }
}

TEST_F(FlashcardDeckTest, StampRoundTripsAndOldLinesParse) {
  FlashcardDeck::setDeviceTag(7);
  FlashcardDeck::enroll(cachePath, "elm", "ctx", "Ch1");
  ASSERT_TRUE(FlashcardDeck::grade(cachePath, "elm", true, 10));
  std::ifstream in(cachePath + "/dictionary_flashcards.txt");
  std::string line;
  std::getline(in, line);
  EXPECT_NE(line.find("v"), std::string::npos);
  EXPECT_NE(line.find(".7"), std::string::npos);
  EXPECT_EQ(at(0).box, FlashcardDeck::LEARNING_BOX);
  // An older build's line (no stamp) still reads.
  {
    std::ofstream out(cachePath + "/dictionary_flashcards.txt");
    out << "ash|2|r40x1|Ch2|3|1|0|old\n";
  }
  EXPECT_EQ(at(0).box, FlashcardDeck::FAMILIAR_BOX);
  EXPECT_EQ(at(0).misses, 1);
  EXPECT_EQ(at(0).lastDay, 40u);
}

TEST_F(FlashcardDeckTest, LegacyScheduleIsStampedAndSent) {
  {
    std::ofstream out(cachePath + "/dictionary_flashcards.txt");
    out << "ash|3|r40|Ch2|3|1|0|old\n";
  }
  const std::string B = makeDevice();
  FlashcardDeck::setDeviceTag(1);
  syncRound(cachePath, B);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "ash", e));
  EXPECT_EQ(e.box, FlashcardDeck::MASTERED_BOX);
  EXPECT_EQ(e.lastDay, 40u);
}

TEST_F(FlashcardDeckTest, PlacesSyncAndClear) {
  const std::string B = makeDevice();
  FlashcardDeck::setDeviceTag(1);
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "nave", "the nave", "A 1/5"));
  syncRound(cachePath, B);
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "nave", "nave two", "B 2/5"), FlashcardDeck::AddPlaceResult::Added);
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "nave", "nave three", "C 3/5"), FlashcardDeck::AddPlaceResult::Added);
  syncRound(cachePath, B);
  EXPECT_EQ(FlashcardDeck::placeCount(B, "nave"), 3);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(FlashcardDeck::loadPlace(B, "nave", 2, e));
  EXPECT_EQ(e.excerpt, "nave three");
  // Removing every extra place travels as an empty group.
  ASSERT_TRUE(FlashcardDeck::removePlace(cachePath, "nave", 2));
  ASSERT_TRUE(FlashcardDeck::removePlace(cachePath, "nave", 1));
  syncRound(cachePath, B);
  EXPECT_EQ(FlashcardDeck::placeCount(B, "nave"), 1);
}

TEST_F(FlashcardDeckTest, PlaceZeroPromotionTravels) {
  const std::string B = makeDevice();
  FlashcardDeck::setDeviceTag(1);
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "helix", "helix one", "A 1/5"));
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "helix", "helix two", "B 2/5"), FlashcardDeck::AddPlaceResult::Added);
  syncRound(cachePath, B);
  ASSERT_TRUE(FlashcardDeck::removePlace(cachePath, "helix", 0));
  syncRound(cachePath, B);
  FlashcardDeck::Entry e;
  ASSERT_TRUE(findCard(B, "helix", e));
  EXPECT_EQ(e.excerpt, "helix two");
  EXPECT_EQ(FlashcardDeck::placeCount(B, "helix"), 1);
}

TEST_F(FlashcardDeckTest, CutPlaceGroupIsIgnored) {
  ASSERT_TRUE(FlashcardDeck::enroll(cachePath, "spire", "the spire", "A 1/5"));
  const std::string blob = "Pspire|99.3|1|2|B 2/5|spire two\n";  // the second line never came
  FlashcardDeck::mergeBlob(cachePath, reinterpret_cast<const uint8_t*>(blob.data()), blob.size());
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "spire"), 1);
  const std::string whole = blob + "Pspire|99.3|2|2|C 3/5|spire three\n";
  FlashcardDeck::mergeBlob(cachePath, reinterpret_cast<const uint8_t*>(whole.data()), whole.size());
  EXPECT_EQ(FlashcardDeck::placeCount(cachePath, "spire"), 3);
}

TEST_F(FlashcardDeckTest, FullBlobReproducesDeck) {
  FlashcardDeck::setDeviceTag(1);
  for (int i = 0; i < 40; i++) {
    const std::string w = "w" + std::to_string(i);
    ASSERT_TRUE(FlashcardDeck::enroll(cachePath, w, "sentence " + w, "A 1/5"));
    if (i % 3 == 0) ASSERT_TRUE(FlashcardDeck::grade(cachePath, w, i % 2 == 0, 10));
  }
  ASSERT_EQ(FlashcardDeck::addPlace(cachePath, "w5", "five again", "B 2/5"), FlashcardDeck::AddPlaceResult::Added);
  ASSERT_TRUE(FlashcardDeck::remove(cachePath, "w7"));
  std::vector<uint8_t> buf(64 * 1024);
  bool overflow = true;
  const size_t n = FlashcardDeck::serializeFull(cachePath, buf.data(), buf.size(), &overflow);
  ASSERT_GT(n, 0u);
  EXPECT_FALSE(overflow);
  const std::string B = makeDevice();
  EXPECT_EQ(FlashcardDeck::mergeBlob(B, buf.data(), n), 39);
  for (int i = 0; i < 40; i++) {
    const std::string w = "w" + std::to_string(i);
    FlashcardDeck::Entry a, b;
    if (i == 7) {
      EXPECT_FALSE(findCard(B, w, b));
      continue;
    }
    ASSERT_TRUE(findCard(cachePath, w, a));
    ASSERT_TRUE(findCard(B, w, b));
    EXPECT_EQ(a.box, b.box) << w;
    EXPECT_EQ(a.lastDay, b.lastDay) << w;
    EXPECT_EQ(a.excerpt, b.excerpt) << w;
  }
  EXPECT_EQ(FlashcardDeck::placeCount(B, "w5"), 2);
  // A second merge of the same blob changes nothing.
  EXPECT_EQ(FlashcardDeck::mergeBlob(B, buf.data(), n), 0);
  // Too small a buffer reports overflow.
  EXPECT_EQ(FlashcardDeck::serializeFull(cachePath, buf.data(), 100, &overflow), 0u);
  EXPECT_TRUE(overflow);
}
