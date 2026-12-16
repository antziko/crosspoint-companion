#include "DictIndexBuilder.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
// "StarDict's Cache, Version: 0.2" (30 bytes) + fixed 8-byte magic, as real StarDict .oft files.
constexpr uint32_t OFT_HEADER_SIZE = 38;
constexpr uint8_t OFT_HEADER[OFT_HEADER_SIZE] = {
    'S', 't', 'a', 'r', 'D', 'i', 'c', 't', '\'', 's', ' ', 'C', 'a',  'c',  'h',  'e',  ',',  ' ',  'V',
    'e', 'r', 's', 'i', 'o', 'n', ':', ' ', '0',  '.', '2', 0xc1, 0xd1, 0xa4, 0x51, 0x00, 0x00, 0x00, 0x00};
constexpr uint32_t OFT_STRIDE = 32;
constexpr uint32_t CSPT_HEADER_SIZE = 12;
constexpr uint32_t CSPT_PREFIX = 16;
constexpr uint32_t CSPT_ENTRY_SIZE = CSPT_PREFIX + 4;
}  // namespace

DictIndexBuilder::~DictIndexBuilder() { abandon(); }

void DictIndexBuilder::abandon() {
  if (kind == Kind::None) return;
  src.close();
  oft.close();
  out.close();
  Storage.remove(tmpPath);
  kind = Kind::None;
}

bool DictIndexBuilder::fill(const uint32_t start) {
  winStart = start;
  winPos = 0;
  winLen = 0;
  if (start >= srcSize || !src.seek(start)) return false;
  const int n = src.read(win, std::min<size_t>(WINDOW, srcSize - start));
  if (n <= 0) return false;
  winLen = static_cast<uint32_t>(n);
  return true;
}

int DictIndexBuilder::getByte() {
  if (winPos >= winLen && !fill(winStart + winLen)) return -1;
  return win[winPos++];
}

bool DictIndexBuilder::skipBytes(const size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (getByte() < 0) return false;
  }
  return true;
}

void DictIndexBuilder::seekTo(const uint32_t offset) {
  if (offset >= winStart && offset < winStart + winLen) {
    winPos = offset - winStart;
    return;
  }
  // Loaded by the next getByte().
  winStart = offset;
  winLen = 0;
  winPos = 0;
}

uint32_t DictIndexBuilder::progress() const { return kind == Kind::Oft ? position() : entryCount; }

bool DictIndexBuilder::openOutput(const char* path) {
  if (std::strlen(path) >= sizeof(outPath)) {
    LOG_ERR("DIDX", "Path too long: %s", path);
    return false;
  }
  std::snprintf(outPath, sizeof(outPath), "%s", path);
  std::snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", path);
  if (!Storage.openFileForWrite("DIDX", tmpPath, out)) {
    LOG_ERR("DIDX", "Cannot write %s", tmpPath);
    return false;
  }
  return true;
}

bool DictIndexBuilder::beginOft(const char* srcPath, const char* oftPath, const uint8_t suffixBytes) {
  abandon();
  if (!Storage.openFileForRead("DIDX", srcPath, src)) {
    LOG_ERR("DIDX", "Cannot open %s", srcPath);
    return false;
  }
  if (!openOutput(oftPath)) {
    src.close();
    return false;
  }
  kind = Kind::Oft;
  suffix = suffixBytes;
  srcSize = static_cast<uint32_t>(src.size());
  totalUnits = srcSize;
  entryCount = 0;
  winStart = winLen = winPos = 0;  // a window left from another file must not be reused
  if (out.write(OFT_HEADER, OFT_HEADER_SIZE) != OFT_HEADER_SIZE) {
    LOG_ERR("DIDX", "Header write failed: %s", tmpPath);
    abandon();
    return false;
  }
  return true;
}

bool DictIndexBuilder::beginCspt(const char* srcPath, const char* oftPath, const char* csptPath,
                                 const uint8_t suffixBytes) {
  abandon();
  if (!Storage.openFileForRead("DIDX", oftPath, oft) || !Storage.openFileForRead("DIDX", srcPath, src)) {
    LOG_ERR("DIDX", "Cannot open %s / %s", oftPath, srcPath);
    oft.close();
    src.close();
    return false;
  }
  if (!openOutput(csptPath)) {
    oft.close();
    src.close();
    return false;
  }
  kind = Kind::Cspt;
  suffix = suffixBytes;
  srcSize = static_cast<uint32_t>(src.size());
  const uint32_t oftSize = static_cast<uint32_t>(oft.size());
  // Pages listed in the .oft (header and end sentinel excluded), plus the implicit page 0.
  const uint32_t oftEntries = oftSize > OFT_HEADER_SIZE + 4 ? (oftSize - OFT_HEADER_SIZE - 4) / 4 : 0;
  totalPages = oftEntries + 1;
  totalUnits = totalPages * 2;
  entryCount = 0;
  page = 0;
  winStart = winLen = winPos = 0;  // a window left from another file must not be reused

  uint8_t hdr[CSPT_HEADER_SIZE] = {'C', 'S', 'P', 'T'};
  hdr[4] = 1;  // version
  hdr[5] = CSPT_PREFIX;
  const uint16_t stride = 16;
  std::memcpy(hdr + 6, &stride, 2);  // little-endian on both targets; entryCount at 8 is patched last
  if (out.write(hdr, CSPT_HEADER_SIZE) != CSPT_HEADER_SIZE) {
    LOG_ERR("DIDX", "Header write failed: %s", tmpPath);
    abandon();
    return false;
  }
  return true;
}

bool DictIndexBuilder::beginNextMissing(const std::string& basePath) {
  const std::string dict = basePath + ".dict";
  const std::string idx = basePath + ".idx";
  if (!Storage.exists(dict.c_str()) || !Storage.exists(idx.c_str())) return false;
  const std::string idxOft = idx + ".oft";
  const std::string idxCspt = idxOft + ".cspt";
  const std::string syn = basePath + ".syn";
  const bool hasSyn = Storage.exists(syn.c_str());
  const std::string synOft = syn + ".oft";
  const std::string synCspt = synOft + ".cspt";

  // A .cspt beside a missing .oft may be stale; the Prepare screen drops it the same way.
  if (!Storage.exists(idxOft.c_str())) {
    if (Storage.exists(idxCspt.c_str())) Storage.remove(idxCspt.c_str());
    return beginOft(idx.c_str(), idxOft.c_str(), 8);
  }
  if (hasSyn && !Storage.exists(synOft.c_str())) {
    if (Storage.exists(synCspt.c_str())) Storage.remove(synCspt.c_str());
    return beginOft(syn.c_str(), synOft.c_str(), 4);
  }
  if (!Storage.exists(idxCspt.c_str())) return beginCspt(idx.c_str(), idxOft.c_str(), idxCspt.c_str(), 8);
  if (hasSyn && !Storage.exists(synCspt.c_str())) {
    return beginCspt(syn.c_str(), synOft.c_str(), synCspt.c_str(), 4);
  }
  return false;
}

DictIndexBuilder::Step DictIndexBuilder::step(const uint32_t budgetMs) {
  if (kind == Kind::Oft) return stepOft(budgetMs);
  if (kind == Kind::Cspt) return stepCspt(budgetMs);
  return Step::Done;
}

// One .oft entry per 32 source entries, before the entry is parsed: the offset of entry N*32.
// A source that ends mid-entry ends the index there, as StarDict's own builder does.
DictIndexBuilder::Step DictIndexBuilder::stepOft(const uint32_t budgetMs) {
  const unsigned long start = millis();
  bool ended = false;
  while (!ended && millis() - start < budgetMs) {
    // A slice of entries between clock reads.
    for (int n = 0; n < 64; n++) {
      const uint32_t entryPos = position();
      if (entryPos >= srcSize) {
        ended = true;
        break;
      }
      if (entryCount > 0 && entryCount % OFT_STRIDE == 0 && out.write(&entryPos, 4) != 4) {
        LOG_ERR("DIDX", "Write failed: %s", tmpPath);
        abandon();
        return Step::Failed;
      }
      bool foundNull = false;
      for (int b = 0; b < MAX_WORD; b++) {
        const int ch = getByte();
        if (ch < 0) {
          ended = true;
          break;
        }
        if (ch == 0) {
          foundNull = true;
          break;
        }
      }
      if (ended) break;
      if (!foundNull) {
        LOG_ERR("DIDX", "Word too long or read error in %s", outPath);
        abandon();
        return Step::Failed;
      }
      if (!skipBytes(suffix)) {
        ended = true;
        break;
      }
      entryCount++;
    }
  }
  if (!ended) return Step::Running;
  const uint32_t sentinel = srcSize;
  if (out.write(&sentinel, 4) != 4) {
    LOG_ERR("DIDX", "Sentinel write failed: %s", tmpPath);
    abandon();
    return Step::Failed;
  }
  return finish() ? Step::Done : Step::Failed;
}

bool DictIndexBuilder::writeCsptEntry(const uint32_t offset) {
  uint8_t entry[CSPT_ENTRY_SIZE] = {};
  seekTo(offset);
  for (uint32_t i = 0; i < CSPT_PREFIX; i++) {
    const int ch = getByte();
    if (ch <= 0) break;  // end of the headword, or of the file
    entry[i] = static_cast<uint8_t>(ch);
  }
  std::memcpy(entry + CSPT_PREFIX, &offset, 4);
  if (out.write(entry, CSPT_ENTRY_SIZE) != CSPT_ENTRY_SIZE) {
    LOG_ERR("DIDX", "Entry write failed: %s", tmpPath);
    return false;
  }
  entryCount++;
  return true;
}

bool DictIndexBuilder::skipEntries(const int count) {
  for (int i = 0; i < count; i++) {
    for (int b = 0; b < MAX_WORD; b++) {
      const int ch = getByte();
      if (ch < 0) return false;
      if (ch == 0) break;
    }
    if (!skipBytes(suffix)) return false;
  }
  return true;
}

DictIndexBuilder::Step DictIndexBuilder::stepCspt(const uint32_t budgetMs) {
  const unsigned long start = millis();
  bool ended = false;
  while (!ended && millis() - start < budgetMs) {
    if (page >= totalPages) {
      ended = true;
      break;
    }
    uint32_t pageOffset = 0;
    if (page > 0) {
      uint8_t raw[4];
      if (!oft.seek(OFT_HEADER_SIZE + (page - 1) * 4) || oft.read(raw, 4) != 4) {
        LOG_ERR("DIDX", "Cannot read the .oft for %s", outPath);
        abandon();
        return Step::Failed;
      }
      std::memcpy(&pageOffset, raw, 4);
    }
    if (pageOffset >= srcSize) {
      ended = true;
      break;
    }
    page++;
    if (!writeCsptEntry(pageOffset)) {
      abandon();
      return Step::Failed;
    }
    // Entry 16 of the page; a last page shorter than that has no second entry.
    seekTo(pageOffset);
    if (!skipEntries(16)) continue;
    const uint32_t midOffset = position();
    if (midOffset >= srcSize) continue;
    if (!writeCsptEntry(midOffset)) {
      abandon();
      return Step::Failed;
    }
  }
  if (!ended) return Step::Running;
  if (!out.seek(8) || out.write(&entryCount, 4) != 4) {
    LOG_ERR("DIDX", "entryCount write failed: %s", tmpPath);
    abandon();
    return Step::Failed;
  }
  return finish() ? Step::Done : Step::Failed;
}

bool DictIndexBuilder::finish() {
  src.close();
  oft.close();
  out.close();
  kind = Kind::None;
  if (!Storage.replaceFile(tmpPath, outPath)) {
    LOG_ERR("DIDX", "Could not move %s into place", tmpPath);
    Storage.remove(tmpPath);
    return false;
  }
  return true;
}
