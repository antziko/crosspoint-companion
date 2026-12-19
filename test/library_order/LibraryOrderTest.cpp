#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "LibraryOrder.h"

using libraryorder::Builder;
using libraryorder::Group;
using libraryorder::Sort;

namespace {
struct Book {
  const char* path;
  const char* title;
  const char* author;
};

const std::vector<Book> kBooks = {
    {"/a/emma.epub", "Emma", "Jane Austen"},                  // offset 0 (newest)
    {"/b/moby.epub", "Moby-Dick", "Herman Melville"},         // 1
    {"/c/persuasion.epub", "Persuasion", "Austen, Jane"},     // 2
    {"/d/eneide.epub", "L'\xC3\x89n\xC3\xA9ide", "Virgile"},  // 3
    {"/e/untitled_notes.epub", "", ""},                       // 4
    {"/f/billy.epub", "Billy Budd", "Herman Melville"},       // 5
};

std::vector<uint32_t> build(Sort sort, bool reverse, const char* query = "", std::vector<Group>* groups = nullptr) {
  Builder b;
  EXPECT_TRUE(b.begin(sort, query, kBooks.size()));
  for (uint32_t i = 0; i < kBooks.size(); i++) b.add(i, kBooks[i].path, kBooks[i].title, kBooks[i].author);
  std::vector<uint32_t> order;
  b.finish(reverse, order, groups);
  return order;
}
}  // namespace

TEST(LibraryOrder, RecentKeepsListOrderAndReverses) {
  EXPECT_EQ(build(Sort::Recent, false), (std::vector<uint32_t>{0, 1, 2, 3, 4, 5}));
  EXPECT_EQ(build(Sort::Recent, true), (std::vector<uint32_t>{5, 4, 3, 2, 1, 0}));
}

TEST(LibraryOrder, TitleFoldsAccentsAndFallsBackToFileName) {
  // billy, emma, l'eneide, moby, persuasion, untitled notes
  EXPECT_EQ(build(Sort::Title, false), (std::vector<uint32_t>{5, 0, 3, 1, 2, 4}));
  EXPECT_EQ(build(Sort::Title, true), (std::vector<uint32_t>{4, 2, 1, 3, 0, 5}));
}

TEST(LibraryOrder, AuthorSortsBySurnameAndGroupsSpellings) {
  std::vector<Group> groups;
  const auto order = build(Sort::Author, false, "", &groups);
  // Austen (Emma, Persuasion), Melville (Billy Budd, Moby-Dick), Virgile, then no author.
  EXPECT_EQ(order, (std::vector<uint32_t>{0, 2, 5, 1, 3, 4}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].first, 0);
  EXPECT_EQ(groups[0].count, 2);
  EXPECT_EQ(groups[0].key, Builder::authorHash("Jane Austen"));
  EXPECT_EQ(groups[1].first, 2);
  EXPECT_EQ(groups[1].count, 2);
  EXPECT_EQ(groups[1].key, Builder::authorHash("Herman Melville"));
}

TEST(LibraryOrder, QueryMatchesWordPrefixesOfTitleOrAuthor) {
  EXPECT_EQ(build(Sort::Recent, false, "mel"), (std::vector<uint32_t>{1, 5}));
  EXPECT_EQ(build(Sort::Title, false, "eneide"), (std::vector<uint32_t>{3}));
  EXPECT_EQ(build(Sort::Recent, false, "jane pers"), (std::vector<uint32_t>{2}));
  EXPECT_TRUE(build(Sort::Recent, false, "zzz").empty());
}

TEST(LibraryOrder, FileStemDropsFolderAndExtension) {
  EXPECT_EQ(Builder::fileStem("/books/My Book.epub"), "My Book");
  EXPECT_EQ(Builder::fileStem("plain"), "plain");
  EXPECT_EQ(Builder::fileStem("/x/.hidden"), ".hidden");
}

namespace {
std::vector<uint32_t> buildAuthors(const std::vector<Book>& books, std::vector<Group>& groups) {
  Builder b;
  EXPECT_TRUE(b.begin(Sort::Author, "", books.size()));
  for (uint32_t i = 0; i < books.size(); i++) b.add(i, books[i].path, books[i].title, books[i].author);
  std::vector<uint32_t> order;
  b.finish(false, order, &groups);
  return order;
}
}  // namespace

TEST(LibraryOrder, SameSurnameAuthorsStaySeparateGroups) {
  const std::vector<Book> books = {
      {"/1.epub", "Wuthering Heights", "Emily Bronte"},  // 0
      {"/2.epub", "Jane Eyre", "Charlotte Bronte"},      // 1
      {"/3.epub", "Poems", "Emily Bronte"},              // 2
      {"/4.epub", "Villette", "Charlotte Bronte"},       // 3
  };
  std::vector<Group> groups;
  // Charlotte before Emily, each author's titles together and in order.
  EXPECT_EQ(buildAuthors(books, groups), (std::vector<uint32_t>{1, 3, 2, 0}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].count, 2);
  EXPECT_EQ(groups[1].count, 2);
  EXPECT_NE(groups[0].key, groups[1].key);
}

TEST(LibraryOrder, LongSurnamePrefixesDoNotMergeAuthors) {
  const std::vector<Book> books = {
      {"/1.epub", "A", "Agatha Wollstonecraftson"},
      {"/2.epub", "B", "Agathe Wollstonecraftson"},
  };
  std::vector<Group> groups;
  buildAuthors(books, groups);
  EXPECT_TRUE(groups.empty());  // two authors with one book each
}

TEST(LibraryOrder, NoAuthorBooksGroupLast) {
  const std::vector<Book> books = {
      {"/1.epub", "Zed", ""},
      {"/2.epub", "Alpha", "Some One"},
      {"/3.epub", "Beta", ""},
  };
  std::vector<Group> groups;
  EXPECT_EQ(buildAuthors(books, groups), (std::vector<uint32_t>{1, 2, 0}));
  ASSERT_EQ(groups.size(), 1u);
  EXPECT_EQ(groups[0].key, 0u);
  EXPECT_EQ(groups[0].first, 1);
}

TEST(LibraryOrder, SpellingsOfOneAuthorFormOneGroup) {
  const std::vector<Book> books = {
      {"/1.epub", "The Hobbit", "J. R. R. Tolkien"},
      {"/2.epub", "Dracula", "Bram Stoker"},
      {"/3.epub", "The Silmarillion", "Tolkien, J.R.R."},
  };
  std::vector<Group> groups;
  const auto order = buildAuthors(books, groups);
  ASSERT_EQ(groups.size(), 1u);
  EXPECT_EQ(groups[0].count, 2);
  EXPECT_EQ(order, (std::vector<uint32_t>{1, 0, 2}));  // Stoker, then both Tolkiens
}

namespace {
const std::vector<Book> kManga = {
    {"/manga/kingdom-raw/kingdom-897.matcha", "kingdom-897", "Hara"},  // 0 (newest)
    {"/a/emma.epub", "Emma", "Jane Austen"},                           // 1
    {"/manga/kingdom-raw/kingdom-10.matcha", "kingdom-10", "Hara"},    // 2
    {"/manga/oneshot.matcha", "oneshot", ""},                          // 3: loose, no series
    {"/manga/Kingdom-Raw/kingdom-9.matcha", "kingdom-9", "Hara"},      // 4: same folder, other case
    {"/manga/solo/solo-1.matcha", "solo-1", ""},                       // 5: one volume, a series of one
};

std::vector<uint32_t> buildManga(Sort sort, bool reverse, std::vector<Group>* groups, const char* query = "") {
  Builder b;
  EXPECT_TRUE(b.begin(sort, query, kManga.size()));
  for (uint32_t i = 0; i < kManga.size(); i++) b.add(i, kManga[i].path, kManga[i].title, kManga[i].author);
  std::vector<uint32_t> order;
  b.finish(reverse, order, groups);
  return order;
}
}  // namespace

TEST(LibraryOrder, RecentGathersSeriesAtNewestVolumeInVolumeOrder) {
  std::vector<Group> groups;
  EXPECT_EQ(buildManga(Sort::Recent, false, &groups), (std::vector<uint32_t>{4, 2, 0, 1, 3, 5}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_TRUE(groups[0].series);
  EXPECT_EQ(groups[0].first, 0);
  EXPECT_EQ(groups[0].count, 3);
  EXPECT_TRUE(groups[1].series);  // solo: one volume is still a series
  EXPECT_EQ(groups[1].first, 5);
  EXPECT_EQ(groups[1].count, 1);
}

TEST(LibraryOrder, ReversedRecentKeepsVolumeOrder) {
  std::vector<Group> groups;
  // Reversed list: solo, Kingdom-9 (series lands here), oneshot, emma.
  EXPECT_EQ(buildManga(Sort::Recent, true, &groups), (std::vector<uint32_t>{5, 4, 2, 0, 3, 1}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].first, 0);  // solo
  EXPECT_EQ(groups[1].first, 1);
}

TEST(LibraryOrder, TitleGathersSeries) {
  std::vector<Group> groups;
  // emma, kingdom-10 (series first by title: kingdom-10 < kingdom-897 < kingdom-9), oneshot, solo-1
  EXPECT_EQ(buildManga(Sort::Title, false, &groups), (std::vector<uint32_t>{1, 4, 2, 0, 3, 5}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].first, 1);
  EXPECT_EQ(groups[1].first, 5);
}

TEST(LibraryOrder, AuthorGroupsSeriesUnderSeriesName) {
  std::vector<Group> groups;
  // austen (emma), kingdom-raw (9, 10, 897), solo (a series of one), then no author.
  EXPECT_EQ(buildManga(Sort::Author, false, &groups), (std::vector<uint32_t>{1, 4, 2, 0, 5, 3}));
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_TRUE(groups[0].series);
  EXPECT_EQ(groups[0].first, 1);
  EXPECT_EQ(groups[0].count, 3);
  EXPECT_TRUE(groups[1].series);
  EXPECT_EQ(groups[1].first, 4);
  EXPECT_EQ(groups[1].count, 1);
}

TEST(LibraryOrder, SearchGroupsOnlyMatchingVolumes) {
  std::vector<Group> groups;
  EXPECT_EQ(buildManga(Sort::Recent, false, &groups, "kingdom-8"), (std::vector<uint32_t>{0}));
  EXPECT_TRUE(groups.empty());
}
