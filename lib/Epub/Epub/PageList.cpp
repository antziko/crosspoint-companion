#include "PageList.h"

#include <Logging.h>
#include <Serialization.h>

#include <cctype>
#include <cstring>

namespace PageList {

namespace {
constexpr size_t HEADER_SIZE = sizeof(uint8_t) + sizeof(uint16_t);
// Records read per SD request.
constexpr size_t READ_BATCH = 8;

bool openForRead(const std::string& cachePath, HalFile& file, uint16_t& count) {
  if (!Storage.exists(path(cachePath).c_str())) return false;
  if (!Storage.openFileForRead("PGL", path(cachePath), file)) return false;
  uint8_t version = 0;
  serialization::readPod(file, version);
  serialization::readPod(file, count);
  if (version != VERSION || file.size() < HEADER_SIZE + static_cast<size_t>(count) * sizeof(Record)) {
    LOG_ERR("PGL", "Bad pages.bin (version %u, %u records)", version, count);
    return false;
  }
  return true;
}

// Calls visit(record) for every record; stops early when visit returns false.
template <typename Visit>
bool forEach(const std::string& cachePath, Visit visit) {
  HalFile file;
  uint16_t count = 0;
  if (!openForRead(cachePath, file, count)) return false;
  Record batch[READ_BATCH];
  for (uint16_t done = 0; done < count;) {
    const size_t n = std::min<size_t>(READ_BATCH, count - done);
    if (file.read(reinterpret_cast<uint8_t*>(batch), n * sizeof(Record)) != static_cast<int>(n * sizeof(Record))) {
      LOG_ERR("PGL", "Short read at record %u", done);
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      batch[i].label[LABEL_LEN - 1] = '\0';
      batch[i].anchor[ANCHOR_LEN - 1] = '\0';
      if (!visit(batch[i])) return true;
    }
    done = static_cast<uint16_t>(done + n);
  }
  return true;
}
}  // namespace

std::string path(const std::string& cachePath) { return cachePath + "/pages.bin"; }

bool makeRecord(const int16_t spine, const std::string& label, const std::string& anchor, Record& out) {
  if (spine < 0 || anchor.empty() || anchor.size() >= ANCHOR_LEN) return false;
  size_t start = 0;
  size_t end = label.size();
  while (start < end && isspace(static_cast<unsigned char>(label[start]))) start++;
  while (end > start && isspace(static_cast<unsigned char>(label[end - 1]))) end--;
  if (start == end) return false;
  memset(&out, 0, sizeof(out));
  out.spine = spine;
  // Cut on a UTF-8 boundary.
  size_t len = std::min(end - start, LABEL_LEN - 1);
  while (len > 0 && start + len < end && (static_cast<unsigned char>(label[start + len]) & 0xC0) == 0x80) len--;
  memcpy(out.label, label.data() + start, len);
  memcpy(out.anchor, anchor.data(), anchor.size());
  return true;
}

bool labelMatches(const char* stored, const char* wanted) {
  while (*wanted && isspace(static_cast<unsigned char>(*wanted))) wanted++;
  size_t wantedLen = strlen(wanted);
  while (wantedLen > 0 && isspace(static_cast<unsigned char>(wanted[wantedLen - 1]))) wantedLen--;
  if (wantedLen == 0 || strlen(stored) != wantedLen) return false;
  for (size_t i = 0; i < wantedLen; ++i) {
    if (tolower(static_cast<unsigned char>(stored[i])) != tolower(static_cast<unsigned char>(wanted[i]))) return false;
  }
  return true;
}

void Writer::add(const int16_t spine, const std::string& label, const std::string& anchor) {
  if (failed || count == UINT16_MAX) return;
  Record record;
  if (!makeRecord(spine, label, anchor, record)) {
    LOG_DBG("PGL", "Page \"%s\" left out (spine %d, anchor %u bytes)", label.c_str(), spine,
            static_cast<unsigned>(anchor.size()));
    return;
  }
  if (!opened) {
    if (!Storage.openFileForWrite("PGL", filePath, file)) {
      failed = true;
      return;
    }
    opened = true;
    serialization::writePod(file, VERSION);
    serialization::writePod(file, count);
  }
  if (file.write(reinterpret_cast<const uint8_t*>(&record), sizeof(record)) != sizeof(record)) {
    LOG_ERR("PGL", "Write failed at record %u", count);
    failed = true;
    return;
  }
  count++;
}

void Writer::finish() {
  if (opened && !failed && count > 0) {
    file.seek(sizeof(uint8_t));
    serialization::writePod(file, count);
    file.close();
    LOG_DBG("PGL", "Wrote %u printed pages", count);
    return;
  }
  if (opened) file.close();  // close before remove
  if (Storage.exists(filePath.c_str())) Storage.remove(filePath.c_str());
}

bool exists(const std::string& cachePath) { return Storage.exists(path(cachePath).c_str()); }

bool find(const std::string& cachePath, const char* label, Record& out) {
  bool found = false;
  forEach(cachePath, [&](const Record& record) {
    if (!labelMatches(record.label, label)) return true;
    out = record;
    found = true;
    return false;
  });
  return found;
}

bool loadSpine(const std::string& cachePath, const int spine, std::vector<Record>& out, Record& before) {
  out.clear();
  before.spine = -1;
  return forEach(cachePath, [&](const Record& record) {
    if (record.spine < spine) {
      if (before.spine <= record.spine) before = record;
    } else if (record.spine == spine) {
      // Bounded: one chapter rarely holds more than a few dozen printed pages.
      if (out.size() < 512) {
        if (out.empty()) out.reserve(32);
        out.push_back(record);
      }
    }
    return true;
  });
}

}  // namespace PageList
