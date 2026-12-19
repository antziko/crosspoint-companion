#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// The order the Recent Books / Library screen shows a book list in: list order (newest first),
// by title, or by author with each author's books grouped. Books are added in list order
// (their line offsets in the list file) and come back as an ordered offset list. Sort keys are
// fixed-size prefixes of the LibraryText fold, so the working set is one allocation of
// capacity * sizeof(Entry) that lives only while the order is built. Host-testable.
namespace libraryorder {

enum class Sort : uint8_t { Recent = 0, Title = 1, Author = 2 };
constexpr uint8_t SORT_COUNT = 3;

// Two or more books by one author, in Author order; in every order, the volumes of one manga
// series (MangaSeries.h; a single volume too, outside a search), gathered where the series' first volume falls (in
// Author order, where its name falls among the authors) and in volume order. Single books get no group. The display
// name is not kept: the screen reads it from the group's first book when it shows the header, so a long library costs
// no name pool.
struct Group {
  uint32_t key = 0;     // identity: hash of LibraryText::authorKey (0 for no author), or the series key
  uint16_t first = 0;   // index into the built order
  uint16_t count = 0;   // books in the group
  bool series = false;  // a manga series rather than an author
  bool collapsed = true;
};

class Builder {
 public:
  // Bytes of fold kept per book; equal prefixes fall back to list order. Smaller on the
  // boards without PSRAM, where the keys live in the ~380 KB internal heap.
#ifdef BOARD_HAS_PSRAM
  static constexpr size_t KEY_BYTES = 28;
#else
  static constexpr size_t KEY_BYTES = 20;
#endif
  // Bytes of the surname key ("melville herman") kept ahead of the title in an Author key.
  static constexpr size_t SURNAME_BYTES = 12;

  // Peak heap a Title or Author build of `capacity` books takes, for a caller that checks
  // the largest free block first (the vectors below use plain new, which aborts on OOM).
  static size_t bytesFor(size_t capacity);

  // Room for `capacity` books. `query` filters by title and author (every typed word must
  // prefix a word of either); empty shows every book. False on OOM, in which case the caller
  // shows list order.
  // `series` false skips the manga-series pass (low heap).
  bool begin(Sort sort, std::string_view query, size_t capacity, bool series = true);
  // Extra peak heap the series pass takes for `capacity` books.
  static size_t seriesBytesFor(size_t capacity);
  // Adds the next book in list order. False when the query filters it out or the builder is full.
  bool add(uint32_t offset, std::string_view path, std::string_view title, std::string_view author);
  // The built order (book offsets), reversed when asked, with its groups (authors in Author
  // order, manga series otherwise).
  // Frees the working set.
  void finish(bool reverse, std::vector<uint32_t>& order, std::vector<Group>* groups);

  size_t size() const { return count; }

  // What a book is titled when its metadata has no title: the file name without folder or extension.
  static std::string_view fileStem(std::string_view path);
  // The group identity of an author string (as stored in the list file); 0 for none.
  static uint32_t authorHash(std::string_view author);

 private:
  struct Entry {
    uint32_t offset;
    uint32_t authorHash;
    uint16_t seq;         // position in list order: the tie-break
    uint16_t rank;        // Author: first sorted position of this author's group
    char key[KEY_BYTES];  // NUL-terminated: Author = surname key, 0x01, title fold; Title = title fold
  };
  Sort sort = Sort::Recent;
  bool withSeries = true;
  std::string foldedQuery;
  std::unique_ptr<Entry[]> entries;
  std::vector<uint32_t> plain;  // Recent order: offsets only
  struct SeriesTag {
    uint32_t key;  // MangaSeries key, 0 for none
    uint32_t vol;  // volume number
  };
  std::vector<SeriesTag> tags;  // by seq
  // Regroups `seqs` (book seqs in display order) so each series sits together; appends its groups.
  void gatherSeries(std::vector<uint16_t>& seqs, std::vector<Group>* groups);
  size_t capacity = 0;
  size_t count = 0;
};

}  // namespace libraryorder
