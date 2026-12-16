#pragma once

#include <HalStorage.h>

#include <cstddef>
#include <cstdint>
#include <string>

// Builds a StarDict dictionary's page indexes (.idx.oft, .syn.oft, .idx.oft.cspt, .syn.oft.cspt)
// in slices. The Prepare screen runs it to the end; the reader runs it a few milliseconds at a time
// while it rests on a page. Each file is written as <name>.tmp and moved into place only when
// complete, so a lookup never opens a partial index. Working memory is the 512-byte read window.
class DictIndexBuilder {
 public:
  enum class Step : uint8_t { Running, Done, Failed };

  DictIndexBuilder() = default;
  ~DictIndexBuilder();  // an unfinished .tmp is removed
  DictIndexBuilder(const DictIndexBuilder&) = delete;
  DictIndexBuilder& operator=(const DictIndexBuilder&) = delete;

  // .oft: the offset of every 32nd entry of srcPath (.idx: suffixBytes 8, .syn: 4).
  bool beginOft(const char* srcPath, const char* oftPath, uint8_t suffixBytes);
  // .cspt: 16-byte headword prefixes at entries 0 and 16 of every .oft page.
  bool beginCspt(const char* srcPath, const char* oftPath, const char* csptPath, uint8_t suffixBytes);
  // Starts the first index `basePath` lacks, in the Prepare screen's order. False when none is
  // missing, or when the dictionary is not usable yet (.dict or .idx still compressed or absent:
  // only the Prepare screen extracts).
  bool beginNextMissing(const std::string& basePath);

  // Works for about budgetMs. Done when the file is in place.
  Step step(uint32_t budgetMs);
  // Stops and removes the unfinished file.
  void abandon();

  bool active() const { return kind != Kind::None; }
  // Progress in the unit of total(): source bytes for .oft, entries for .cspt.
  uint32_t progress() const;
  uint32_t total() const { return totalUnits; }
  const char* outputPath() const { return outPath; }

 private:
  enum class Kind : uint8_t { None, Oft, Cspt };
  static constexpr size_t WINDOW = 512;
  static constexpr size_t PATH_MAX_LEN = 160;
  static constexpr int MAX_WORD = 4096;

  bool openOutput(const char* path);
  bool finish();
  Step stepOft(uint32_t budgetMs);
  Step stepCspt(uint32_t budgetMs);
  bool writeCsptEntry(uint32_t offset);
  bool skipEntries(int count);

  // Buffered reads of src: every HalFile call takes the storage mutex.
  int getByte();
  bool skipBytes(size_t n);
  void seekTo(uint32_t offset);
  uint32_t position() const { return winStart + winPos; }
  bool fill(uint32_t start);

  Kind kind = Kind::None;
  HalFile src;
  HalFile oft;  // read by a .cspt build
  HalFile out;
  char outPath[PATH_MAX_LEN] = {};
  char tmpPath[PATH_MAX_LEN + 4] = {};
  uint8_t suffix = 0;
  uint32_t srcSize = 0;
  uint32_t totalUnits = 0;
  uint32_t entryCount = 0;  // .oft: entries walked; .cspt: entries written
  uint32_t page = 0;        // .cspt: next .oft page
  uint32_t totalPages = 0;  // .cspt
  uint8_t win[WINDOW] = {};
  uint32_t winStart = 0;
  uint32_t winLen = 0;
  uint32_t winPos = 0;
};
