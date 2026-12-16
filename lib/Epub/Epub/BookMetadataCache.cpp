#include "BookMetadataCache.h"

#include <BufferedFile.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <deque>

#include "FsHelpers.h"

namespace {
constexpr uint8_t BOOK_CACHE_VERSION = 13;  // v13: the page list goes to pages.bin (layout unchanged)
constexpr char bookBinFile[] = "/book.bin";
constexpr char tmpSpineBinFile[] = "/spine.bin.tmp";
constexpr char tmpTocBinFile[] = "/toc.bin.tmp";
// Buffer size for the buildBookBin streams. 3 buffers x 4KB, transient (freed on
// return); 4KB = 8 SD sectors per transfer, enough to stop the sector-cache thrash.
constexpr size_t BUILD_IO_BUFFER_SIZE = 4096;

// Entry (de)serializers, templated so they run over HalFile and the Buffered*
// wrappers alike (two instantiations each -- a few hundred bytes of flash, in
// exchange for the build path streaming at SD speed instead of per-pod).
template <typename F>
uint32_t writeSpineEntryTo(F& file, const BookMetadataCache::SpineEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.href);
  serialization::writePod(file, entry.cumulativeSize);
  serialization::writePod(file, entry.tocIndex);
  return pos;
}

template <typename F>
uint32_t writeTocEntryTo(F& file, const BookMetadataCache::TocEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.title);
  serialization::writeString(file, entry.href);
  serialization::writeString(file, entry.anchor);
  serialization::writePod(file, entry.level);
  serialization::writePod(file, entry.spineIndex);
  return pos;
}

template <typename F>
BookMetadataCache::SpineEntry readSpineEntryFrom(F& file) {
  BookMetadataCache::SpineEntry entry;
  serialization::readString(file, entry.href);
  serialization::readPod(file, entry.cumulativeSize);
  serialization::readPod(file, entry.tocIndex);
  return entry;
}

template <typename F>
BookMetadataCache::TocEntry readTocEntryFrom(F& file) {
  BookMetadataCache::TocEntry entry;
  serialization::readString(file, entry.title);
  serialization::readString(file, entry.href);
  serialization::readString(file, entry.anchor);
  serialization::readPod(file, entry.level);
  serialization::readPod(file, entry.spineIndex);
  return entry;
}
}  // namespace

/* ============= WRITING / BUILDING FUNCTIONS ================ */

bool BookMetadataCache::beginWrite() {
  buildMode = true;
  spineCount = 0;
  tocCount = 0;
  LOG_DBG("BMC", "Entering write mode");
  return true;
}

bool BookMetadataCache::beginContentOpfPass() {
  LOG_DBG("BMC", "Beginning content opf pass");

  // Open spine file for writing
  if (!Storage.openFileForWrite("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  // Wrapper OOM is fine: createSpineEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(spineFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endContentOpfPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  // Explicit close() required: member variable persists beyond function scope
  spineFile.close();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing spine tmp file");
  }
  return flushed;
}

bool BookMetadataCache::beginTocPass() {
  LOG_DBG("BMC", "Beginning toc pass");

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  if (!Storage.openFileForWrite("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variable persists beyond function scope
    spineFile.close();
    return false;
  }

  spineHrefIndex.reset();
  if (spineCount >= TOC_HREF_INDEX_THRESHOLD) {
    spineHrefIndex = makeUniqueNoThrow<std::deque<SpineHrefIndexEntry>>();
    if (!spineHrefIndex) {
      // createTocEntry then scans the spine file for every TOC entry.
      LOG_ERR("BMC", "Failed to allocate %u B spine href index; scanning %d spine items per TOC entry",
              static_cast<unsigned>(sizeof(std::deque<SpineHrefIndexEntry>)), spineCount);
    }
  }
  if (spineHrefIndex) {
    spineHrefIndex->resize(spineCount);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto entry = readSpineEntry(spineFile);
      SpineHrefIndexEntry idx;
      idx.hrefHash = fnvHash64(entry.href);
      idx.hrefLen = static_cast<uint16_t>(entry.href.size());
      idx.spineIndex = static_cast<int16_t>(i);
      (*spineHrefIndex)[i] = idx;
    }
    std::sort(spineHrefIndex->begin(), spineHrefIndex->end(),
              [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
              });
    spineFile.seek(0);
    LOG_DBG("BMC", "Using fast index for %d spine items", spineCount);
  }

  // Wrapper OOM is fine: createTocEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(tocFile, BUILD_IO_BUFFER_SIZE);
  // OOM: the book just has no printed page numbers.
  pageListWriter = makeUniqueNoThrow<PageList::Writer>(PageList::path(cachePath));
  return true;
}

bool BookMetadataCache::endTocPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing toc tmp file");
  }
  // Explicit close() required: member variables persist beyond function scope
  tocFile.close();
  if (pageListWriter) {
    pageListWriter->finish();
    pageListWriter.reset();
  } else {
    const auto stale = PageList::path(cachePath);  // no list left from an earlier build
    if (Storage.exists(stale.c_str())) Storage.remove(stale.c_str());
  }
  spineFile.close();

  spineHrefIndex.reset();

  return flushed;
}

bool BookMetadataCache::endWrite() {
  if (!buildMode) {
    LOG_DBG("BMC", "endWrite called but not in build mode");
    return false;
  }

  buildMode = false;
  LOG_DBG("BMC", "Wrote %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::buildBookBin(const std::string& epubPath, const BookMetadata& metadata,
                                     const std::vector<uint32_t>* knownSizes) {
  // Open all three files, writing to meta, reading from spine and toc
  if (!Storage.openFileForWrite("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    return false;
  }

  // Buffered streams for the whole build: every access below is sequential per
  // file, but interleaved ACROSS files, which thrashes SdFat's single shared
  // sector cache when unbuffered (one 512B SD transaction per 4-byte pod --
  // measured 31s for a 1,732-spine omnibus). Three 4KB buffers, freed on return.
  serialization::BufferedFileWriter bookOut(bookFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader spineIn(spineFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader tocIn(tocFile, BUILD_IO_BUFFER_SIZE);

  constexpr uint32_t headerASize =
      sizeof(BOOK_CACHE_VERSION) + /* LUT Offset */ sizeof(uint32_t) + sizeof(spineCount) + sizeof(tocCount);
  const uint32_t metadataSize = metadata.title.size() + metadata.author.size() + metadata.language.size() +
                                metadata.coverItemHref.size() + metadata.textReferenceHref.size() +
                                sizeof(uint32_t) * 5 + sizeof(uint8_t);
  const uint32_t lutSize = sizeof(uint32_t) * spineCount + sizeof(uint32_t) * tocCount;
  const uint32_t lutOffset = headerASize + metadataSize;

  // Header A
  serialization::writePod(bookOut, BOOK_CACHE_VERSION);
  serialization::writePod(bookOut, lutOffset);
  serialization::writePod(bookOut, spineCount);
  serialization::writePod(bookOut, tocCount);
  // Metadata
  serialization::writeString(bookOut, metadata.title);
  serialization::writeString(bookOut, metadata.author);
  serialization::writeString(bookOut, metadata.language);
  serialization::writeString(bookOut, metadata.coverItemHref);
  serialization::writeString(bookOut, metadata.textReferenceHref);
  serialization::writePod(bookOut, static_cast<uint8_t>(metadata.pageProgressionRtl ? 1 : 0));

  // Loop through spine entries, writing LUT positions
  spineIn.seek(0);
  for (int i = 0; i < spineCount; i++) {
    const uint32_t pos = spineIn.position();
    readSpineEntryFrom(spineIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize);
  }
  // Total size of the spine tmp file: entries land in book.bin after the toc LUT
  // and the full spine block, so toc LUT positions are offset by it.
  const auto spineBytes = static_cast<uint32_t>(spineIn.position());

  // Loop through toc entries, writing LUT positions
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    const uint32_t pos = tocIn.position();
    readTocEntryFrom(tocIn);
    serialization::writePod(bookOut, pos + lutOffset + lutSize + spineBytes);
  }

  // LUTs complete
  // Loop through spines from spine file matching up TOC indexes, calculating cumulative size and writing to book.bin

  // Build spineIndex->tocIndex mapping in one pass (O(n) instead of O(n*m))
  std::deque<int16_t> spineToTocIndex(spineCount, -1);
  tocIn.seek(0);
  for (int j = 0; j < tocCount; j++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    if (tocEntry.spineIndex >= 0 && tocEntry.spineIndex < spineCount) {
      if (spineToTocIndex[tocEntry.spineIndex] == -1) {
        spineToTocIndex[tocEntry.spineIndex] = static_cast<int16_t>(j);
      }
    }
  }

  ZipFile zip(epubPath);
  // Pre-open zip file to speed up size calculations
  if (!knownSizes && !zip.open()) {
    LOG_ERR("BMC", "Could not open EPUB zip for size calculations");
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    tocFile.close();
    return false;
  }
  // NOTE: We intentionally skip calling loadAllFileStatSlims() here.
  // For large EPUBs (2000+ chapters), pre-loading all ZIP central directory entries
  // into memory causes OOM crashes on ESP32-C3's limited ~380KB RAM.
  // Instead, for large books we use a batch lookup that scans the ZIP central
  // directory once per chunk and matches against spine targets using hash comparison.
  // This is O(n*log(m)) instead of O(n*m) while avoiding memory exhaustion.
  // See: https://github.com/crosspoint-reader/crosspoint-reader/issues/134

  std::deque<uint32_t> spineSizes;
  bool useBatchSizes = false;

  if (!knownSizes && spineCount >= LARGE_SPINE_THRESHOLD) {
    LOG_DBG("BMC", "Using batch size lookup for %d spine items", spineCount);

    std::deque<ZipFile::SizeTarget> targets;
    spineSizes.resize(spineCount, 0);
    int matched = 0;

    spineIn.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto entry = readSpineEntryFrom(spineIn);
      std::string path = FsHelpers::normalisePath(entry.href);

      ZipFile::SizeTarget t;
      t.hash = ZipFile::fnvHash64(path.c_str(), path.size());
      t.len = static_cast<uint16_t>(path.size());
      t.index = static_cast<uint16_t>(i);
      targets.push_back(t);
      // Targets take 16 B per spine item, so look sizes up 2,048 items at a time.
      if (targets.size() < 2048 && i + 1 < spineCount) continue;

      std::sort(targets.begin(), targets.end(), [](const ZipFile::SizeTarget& a, const ZipFile::SizeTarget& b) {
        return a.hash < b.hash || (a.hash == b.hash && a.len < b.len);
      });
      matched += zip.fillUncompressedSizes(targets, spineSizes);
      targets.clear();
    }
    LOG_DBG("BMC", "Batch lookup matched %d/%d spine items", matched, spineCount);

    targets.shrink_to_fit();

    useBatchSizes = true;
  }

  uint32_t cumSize = 0;
  spineIn.seek(0);
  int lastSpineTocIndex = -1;
  for (int i = 0; i < spineCount; i++) {
    auto spineEntry = readSpineEntryFrom(spineIn);

    spineEntry.tocIndex = spineToTocIndex[i];

    // Not a huge deal if we don't fine a TOC entry for the spine entry, this is expected behaviour for EPUBs
    // Logging here is for debugging
    if (spineEntry.tocIndex == -1) {
      LOG_DBG("BMC", "Warning: Could not find TOC entry for spine item %d: %s, using title from last section", i,
              spineEntry.href.c_str());
      spineEntry.tocIndex = lastSpineTocIndex;
    }
    lastSpineTocIndex = spineEntry.tocIndex;

    size_t itemSize = 0;
    if (knownSizes) {
      itemSize = i < static_cast<int>(knownSizes->size()) ? (*knownSizes)[i] : 0;
    } else if (useBatchSizes) {
      itemSize = spineSizes[i];
      if (itemSize == 0) {
        const std::string path = FsHelpers::normalisePath(spineEntry.href);
        if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
          LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
        }
      }
    } else {
      const std::string path = FsHelpers::normalisePath(spineEntry.href);
      if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
        LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
      }
    }

    cumSize += itemSize;
    spineEntry.cumulativeSize = cumSize;

    // Write out spine data to book.bin
    writeSpineEntryTo(bookOut, spineEntry);
  }
  // Close opened zip file
  if (!knownSizes) zip.close();

  // Loop through toc entries from toc file writing to book.bin
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    auto tocEntry = readTocEntryFrom(tocIn);
    writeTocEntryTo(bookOut, tocEntry);
  }

  const bool written = bookOut.flush();

  // Explicit close() required: member variables persist beyond function scope
  bookFile.close();
  spineFile.close();
  tocFile.close();

  if (!written) {
    // A short write (card full/removed) would leave a truncated book.bin that
    // still passes the version check on load; remove it so the next open rebuilds.
    LOG_ERR("BMC", "Failed writing book.bin, removing truncated file");
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  }

  // Write an empty, human-readable label file *next to* the opaque epub_<hash> dir (in the
  // parent .crosspoint dir, not inside it) so the cache is identifiable from the parent listing
  // without opening the folder. Named "<hash-dir>--<title>-by-<author>.txt" so it sorts adjacent
  // to its folder. Filename carries all info; file is empty.
  const size_t slash = cachePath.rfind('/');
  if (slash != std::string::npos) {
    const std::string parentDir = cachePath.substr(0, slash);     // e.g. /.crosspoint
    const std::string hashDirName = cachePath.substr(slash + 1);  // e.g. epub_<hash>
    char titleBuf[80];
    char authorBuf[64];
    // A saved-translations book shares its original's title: tag it as the file browser does.
    const std::string labelTitle = FsHelpers::isTranslationSidecar(epubPath) ? "[T] " + metadata.title : metadata.title;
    FsHelpers::sanitizePathComponentForFat32(labelTitle.c_str(), titleBuf, sizeof(titleBuf));
    FsHelpers::sanitizePathComponentForFat32(metadata.author.c_str(), authorBuf, sizeof(authorBuf));
    std::string labelPath = parentDir + "/" + hashDirName + "--" + (titleBuf[0] != '\0' ? titleBuf : "untitled");
    if (authorBuf[0] != '\0') {
      labelPath += "-by-";
      labelPath += authorBuf;
    }
    labelPath += ".txt";
    HalFile labelFile;
    if (Storage.openFileForWrite("BMC", labelPath, labelFile)) {
      // Empty file: the filename carries the info. HalFile destructor closes at scope exit.
      LOG_DBG("BMC", "Wrote cache label: %s", labelPath.c_str());
    }
  }

  LOG_DBG("BMC", "Successfully built book.bin");
  return true;
}

bool BookMetadataCache::cleanupTmpFiles() const {
  const auto spineBinFile = cachePath + tmpSpineBinFile;
  if (Storage.exists(spineBinFile.c_str())) {
    Storage.remove(spineBinFile.c_str());
  }
  const auto tocBinFile = cachePath + tmpTocBinFile;
  if (Storage.exists(tocBinFile.c_str())) {
    Storage.remove(tocBinFile.c_str());
  }
  return true;
}

uint32_t BookMetadataCache::writeSpineEntry(HalFile& file, const SpineEntry& entry) const {
  return writeSpineEntryTo(file, entry);
}

uint32_t BookMetadataCache::writeTocEntry(HalFile& file, const TocEntry& entry) const {
  return writeTocEntryTo(file, entry);
}

// Note: for the LUT to be accurate, this **MUST** be called for all spine items before `addTocEntry` is ever called
// this is because in this function we're marking positions of the items
void BookMetadataCache::createSpineEntry(const std::string& href) {
  if (!buildMode || !spineFile) {
    LOG_DBG("BMC", "createSpineEntry called but not in build mode");
    return;
  }

  const SpineEntry entry(href, 0, -1);
  if (passOut) {
    writeSpineEntryTo(*passOut, entry);
  } else {
    writeSpineEntry(spineFile, entry);
  }
  spineCount++;
}

int16_t BookMetadataCache::spineIndexForHref(const std::string& href) {
  int16_t spineIndex = -1;

  if (spineHrefIndex) {
    uint64_t targetHash = fnvHash64(href);
    uint16_t targetLen = static_cast<uint16_t>(href.size());

    auto it =
        std::lower_bound(spineHrefIndex->begin(), spineHrefIndex->end(), SpineHrefIndexEntry{targetHash, targetLen, 0},
                         [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                           return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
                         });

    while (it != spineHrefIndex->end() && it->hrefHash == targetHash && it->hrefLen == targetLen) {
      spineIndex = it->spineIndex;
      break;
    }

    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
    }
  } else {
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      auto spineEntry = readSpineEntry(spineFile);
      if (spineEntry.href == href) {
        spineIndex = static_cast<int16_t>(i);
        break;
      }
    }
    if (spineIndex == -1) {
      LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", href.c_str());
    }
  }

  return spineIndex;
}

void BookMetadataCache::createPageListEntry(const std::string& label, const std::string& href,
                                            const std::string& anchor) {
  if (!buildMode || !spineFile || !pageListWriter) return;
  pageListWriter->add(spineIndexForHref(href), label, anchor);
}

void BookMetadataCache::createTocEntry(const std::string& title, const std::string& href, const std::string& anchor,
                                       const uint8_t level) {
  if (!buildMode || !tocFile || !spineFile) {
    LOG_DBG("BMC", "createTocEntry called but not in build mode");
    return;
  }

  const int16_t spineIndex = spineIndexForHref(href);

  // Tools that pre-hyphenate a book (Calibre's "Insert soft hyphens") also add U+00AD to the
  // nav document's titles. A title is drawn as stored, and the fonts draw U+00AD as a hyphen.
  // Removed before composing, so a base letter and its mark on either side of one still combine.
  std::string storedTitle = title;
  for (size_t pos = 0; (pos = storedTitle.find("\xC2\xAD", pos)) != std::string::npos;) storedTitle.erase(pos, 2);
  // Compose the title to NFC at index time so the cache stores precomposed glyphs;
  // device fonts have no combining-mark positioning, so NFD titles render broken.
  const TocEntry entry(utf8ComposeNfc(storedTitle), href, anchor, level, spineIndex);
  if (passOut) {
    writeTocEntryTo(*passOut, entry);
  } else {
    writeTocEntry(tocFile, entry);
  }
  tocCount++;
}

/* ============= READING / LOADING FUNCTIONS ================ */

bool BookMetadataCache::readProgressSizes(const std::string& cachePath, uint16_t spine, uint32_t& before,
                                          uint32_t& through, uint32_t& total, uint32_t& first) {
  HalFile file;
  if (!Storage.openFileForRead("BMC", cachePath + bookBinFile, file)) return false;
  const uint64_t size = file.size();
  uint8_t version = 0;
  uint32_t lut = 0;
  uint16_t count = 0, toc = 0;
  if (!serialization::tryReadPod(file, version) || version != BOOK_CACHE_VERSION ||
      !serialization::tryReadPod(file, lut) || !serialization::tryReadPod(file, count) ||
      !serialization::tryReadPod(file, toc) || !count || spine > count || lut > size)
    return false;
  // Validate length-prefixed header strings without allocating them.
  for (int i = 0; i < 5; ++i) {
    uint32_t length = 0;
    if (file.position() > lut || lut - file.position() < sizeof(length) || !serialization::tryReadPod(file, length) ||
        length > lut - file.position() || !file.seek(file.position() + length))
      return false;
  }
  uint8_t rtl = 0;  // pageProgressionRtl, written after the strings
  if (!serialization::tryReadPod(file, rtl)) return false;
  const uint64_t start = uint64_t(lut) + (uint32_t(count) + toc) * sizeof(uint32_t);
  if (file.position() != lut || start > size) return false;
  const auto readSize = [&](uint16_t index, uint32_t& value) {
    uint32_t pos = 0, length = 0;
    if (!file.seek(lut + uint32_t(index) * sizeof(uint32_t)) || !serialization::tryReadPod(file, pos) || pos < start ||
        pos > size || size - pos < 10 || !file.seek(pos) || !serialization::tryReadPod(file, length) ||
        length > size - pos - 10)
      return false;
    // The next LUT entry (including the first TOC entry) bounds this record.
    const uint64_t end = uint64_t(pos) + 10 + length;
    if (uint32_t(index) + 1 < uint32_t(count) + toc) {
      uint32_t next = 0;
      if (!file.seek(lut + uint32_t(index + 1) * sizeof(uint32_t)) || !serialization::tryReadPod(file, next) ||
          next != end)
        return false;
    } else if (end != size)
      return false;
    if (!index && pos != start) return false;
    return file.seek(uint64_t(pos) + sizeof(length) + length) && serialization::tryReadPod(file, value);
  };
  if (!readSize(0, first) || !readSize(count - 1, total) || !total || first > total) return false;
  if (spine == count) {
    before = through = total;
    return true;
  }
  before = 0;
  return (!spine || readSize(spine - 1, before)) && readSize(spine, through) && before <= through && through <= total &&
         (!spine || first <= before);
}

bool BookMetadataCache::load() {
  if (!Storage.openFileForRead("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  uint8_t version;
  serialization::readPod(bookFile, version);
  if (version != BOOK_CACHE_VERSION) {
    LOG_DBG("BMC", "Cache version mismatch: expected %d, got %d", BOOK_CACHE_VERSION, version);
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  }

  serialization::readPod(bookFile, lutOffset);
  serialization::readPod(bookFile, spineCount);
  serialization::readPod(bookFile, tocCount);

  serialization::readString(bookFile, coreMetadata.title);
  serialization::readString(bookFile, coreMetadata.author);
  serialization::readString(bookFile, coreMetadata.language);
  serialization::readString(bookFile, coreMetadata.coverItemHref);
  serialization::readString(bookFile, coreMetadata.textReferenceHref);
  uint8_t pageProgressionRtl = 0;
  serialization::readPod(bookFile, pageProgressionRtl);
  coreMetadata.pageProgressionRtl = pageProgressionRtl != 0;

  // Cache cumulative spine sizes in RAM. ProgressMapper resolves a sync position by
  // linear-scanning these (ProgressMapper.cpp:805), which otherwise costs 2 seeks plus
  // a heap-allocating SpineEntry read *per spine item scanned*; the progress bar pays
  // the same cost on every render. Spine entries are written contiguously in index
  // order immediately after the two LUTs (see finalize(): LUT positions are
  // pos + lutOffset + lutSize), so one sequential pass fills the whole table.
  //
  // Optional by design — on OOM we simply keep the old per-access seek path rather
  // than failing the book open. See the member declaration for why this is not a vector.
  cumulativeSizeCount = 0;
  cumulativeSizes = makeUniqueNoThrow<uint32_t[]>(spineCount);
  if (cumulativeSizes) {
    const uint32_t lutSize = (static_cast<uint32_t>(spineCount) + tocCount) * sizeof(uint32_t);
    bookFile.seek(lutOffset + lutSize);
    for (uint16_t i = 0; i < spineCount; i++) {
      cumulativeSizes[i] = readSpineEntry(bookFile).cumulativeSize;
    }
    cumulativeSizeCount = spineCount;
  } else {
    LOG_ERR("BMC", "OOM: %u bytes for cumulative size cache; falling back to per-access reads",
            static_cast<unsigned>(spineCount * sizeof(uint32_t)));
  }

  loaded = true;
  LOG_DBG("BMC", "Loaded cache data: %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::tryGetCumulativeSize(const int index, uint32_t& out) const {
  if (!cumulativeSizes || index < 0 || index >= static_cast<int>(cumulativeSizeCount)) {
    return false;
  }
  out = cumulativeSizes[index];
  return true;
}

BookMetadataCache::SpineEntry BookMetadataCache::getSpineEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getSpineEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(spineCount)) {
    LOG_ERR("BMC", "getSpineEntry index %d out of range", index);
    return {};
  }

  // Seek to spine LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * index);
  uint32_t spineEntryPos;
  serialization::readPod(bookFile, spineEntryPos);
  bookFile.seek(spineEntryPos);
  return readSpineEntry(bookFile);
}

BookMetadataCache::TocEntry BookMetadataCache::getTocEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getTocEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(tocCount)) {
    LOG_ERR("BMC", "getTocEntry index %d out of range", index);
    return {};
  }

  // Seek to TOC LUT item, read from LUT and get out data
  bookFile.seek(lutOffset + sizeof(uint32_t) * spineCount + sizeof(uint32_t) * index);
  uint32_t tocEntryPos;
  serialization::readPod(bookFile, tocEntryPos);
  bookFile.seek(tocEntryPos);
  return readTocEntry(bookFile);
}

BookMetadataCache::SpineEntry BookMetadataCache::readSpineEntry(HalFile& file) const {
  return readSpineEntryFrom(file);
}

BookMetadataCache::TocEntry BookMetadataCache::readTocEntry(HalFile& file) const { return readTocEntryFrom(file); }
