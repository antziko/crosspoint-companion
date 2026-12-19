#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "RecentBooksStore.h"

// Books on the card that have never been opened, for the Library screen's Unread filter.
// The list is /.crosspoint/unread.tsv in the recent-books line format (util/RecentBooksLine.h),
// rebuilt by a card walk. A book counts as opened when it is in the recent-books list or has
// saved reading progress, so removing a book from the list does not make it unread again.
// PSRAM boards only: the first walk reads each new EPUB's metadata, which is slow on the C3.
namespace unreadbooks {

constexpr const char* LIST_FILE = "/.crosspoint/unread.tsv";
// The filter value the Library stores in CrossPointState::recentBooksFolder. Not a folder name:
// FAT names cannot contain ':'.
constexpr const char* FILTER = ":unread";
// Every manga volume on the card, opened or not, for the Library's Manga filter: written by the
// same walk, in the same format, in path order.
constexpr const char* MANGA_LIST_FILE = "/.crosspoint/manga.tsv";
constexpr const char* MANGA_FILTER = ":manga";
// Books the walk lists at most.
constexpr size_t MAX_BOOKS = 2000;

constexpr bool supported() {
#ifdef BOARD_HAS_PSRAM
  return true;
#else
  return false;
#endif
}

// Whether a file name is a book the Library lists: EPUB, XTC, TXT and MD, without the
// firmware's own text files and translation sidecars.
bool isBookFile(std::string_view name);

// True once rebuild() has run since boot and no book was added, moved or deleted since; the
// screen walks the card only when this is false.
bool scannedThisSession();
// A book was added, moved or deleted: the next visit to the Unread list walks the card again.
void invalidate();

// Progress of a rebuild: done of total books checked; total is 0 while the card is walked.
// Returns false to stop the rebuild.
using ProgressFn = bool (*)(void* ctx, int done, int total);

// Walks the card and rewrites the list. Titles, authors and covers are kept for books already
// listed, so only new books are read. Stopped during the walk, the old list stays; stopped
// while books are read, the list keeps the books read so far and those already listed, and
// the next rebuild reads only the rest. False when stopped or the list could not be written.
bool rebuild(ProgressFn progress, void* ctx);

// fn(ctx, fields, offset) per listed book that has not been opened since the last walk (the
// list is rewritten only by a walk, so a book opened since is filtered out here).
bool forEachUnread(RecentBooksStore::BookScanFn fn, void* ctx);

// fn(ctx, fields, offset) per manga volume the last walk found.
bool forEachManga(RecentBooksStore::BookScanFn fn, void* ctx);

// Drops one book from the Unread and Manga lists (deleted from the card).
bool forget(const std::string& path);

// Moves an opened book back to Unread: deletes its saved progress, drops it from the
// recent-books list and adds it to the unread list.
bool markUnread(const RecentBook& book);

}  // namespace unreadbooks
