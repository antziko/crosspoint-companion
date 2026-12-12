#pragma once
#include <HalStorage.h>

#include <cstdint>
#include <string>
#include <vector>

// The book's printed page numbers: its page list (EPUB 3 nav page-list, or the NCX pageList),
// kept apart from book.bin in <cache>/pages.bin and read on demand, never held whole in RAM.
//
// pages.bin: u8 version, u16 count, then count fixed records in reading order.
namespace PageList {

constexpr uint8_t VERSION = 1;
constexpr size_t LABEL_LEN = 12;   // "xxviii", "1234"; longer labels are cut
constexpr size_t ANCHOR_LEN = 34;  // an id that does not fit cannot be found, so its page is left out

struct Record {
  int16_t spine;
  char label[LABEL_LEN];
  char anchor[ANCHOR_LEN];
};
static_assert(sizeof(Record) == 48, "pages.bin record layout");

std::string path(const std::string& cachePath);

// Built during the book.bin TOC pass; the file exists only for a book with a page list.
class Writer {
  HalFile file;
  uint16_t count = 0;
  bool opened = false;
  bool failed = false;
  std::string filePath;

 public:
  explicit Writer(std::string filePath) : filePath(std::move(filePath)) {}
  void add(int16_t spine, const std::string& label, const std::string& anchor);
  // Writes the count, or removes the file when nothing was added (or a write failed).
  void finish();
};

// Fills a record; false when the label is empty or the anchor too long to store.
bool makeRecord(int16_t spine, const std::string& label, const std::string& anchor, Record& out);
// Label comparison for "Go to page": surrounding spaces and ASCII case ignored.
bool labelMatches(const char* stored, const char* wanted);

bool exists(const std::string& cachePath);
// The first record whose label matches.
bool find(const std::string& cachePath, const char* label, Record& out);
// The records of one spine item in order, and the last record of any earlier one (the page a
// chapter opens on when its first marker comes later). before.spine is -1 when there is none.
bool loadSpine(const std::string& cachePath, int spine, std::vector<Record>& out, Record& before);

}  // namespace PageList
