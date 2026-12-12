#include "DictionaryRegistry.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "DictTabs.h"
#include "Dictionary.h"

// Candidate SD card root directories for dictionaries, checked in priority order.
// The first directory found on the SD card is used; the rest are ignored.
static constexpr const char* DICT_ROOT_CANDIDATES[] = {
    "/.dictionaries",
    "/dictionaries",
};

bool DictionaryRegistry::discover() {
  entries_.clear();
  entries_.reserve(16);
  root_.clear();

  for (const auto* candidate : DICT_ROOT_CANDIDATES) {
    auto dir = Storage.open(candidate);
    if (dir && dir.isDirectory()) {
      root_ = candidate;
      dir.close();
      break;
    }
    if (dir) dir.close();
  }

  if (root_.empty()) {
    LOG_DBG("DREG", "No dictionary directory found on SD card");
    return false;
  }

  auto rootDir = Storage.open(root_.c_str());
  if (!rootDir || !rootDir.isDirectory()) {
    if (rootDir) rootDir.close();
    return false;
  }

  rootDir.rewindDirectory();

  char name[500];
  for (auto entry = rootDir.openNextFile(); entry; entry = rootDir.openNextFile()) {
    entry.getName(name, sizeof(name));

    if (!entry.isDirectory() || name[0] == '.') {
      entry.close();
      continue;
    }

    // Scan the subdirectory for .idx and .ifo files.
    // Folders with multiple .idx or multiple .ifo files are ambiguous and skipped.
    std::string subPath = root_ + "/" + name;
    entry.close();

    auto subDir = Storage.open(subPath.c_str());
    if (!subDir || !subDir.isDirectory()) {
      if (subDir) subDir.close();
      continue;
    }

    subDir.rewindDirectory();
    char subName[500];
    char foundStem[500];
    foundStem[0] = '\0';
    bool ambiguous = false;
    int ifoCount = 0;
    for (auto subEntry = subDir.openNextFile(); subEntry; subEntry = subDir.openNextFile()) {
      subEntry.getName(subName, sizeof(subName));

      // Skip macOS metadata files (AppleDouble resource forks, .DS_Store)
      if (strncmp(subName, "._", 2) == 0 || strcasecmp(subName, ".DS_Store") == 0) {
        subEntry.close();
        continue;
      }

      const size_t subLen = strlen(subName);
      const bool isIdx = !subEntry.isDirectory() && subLen > 4 && strcmp(subName + subLen - 4, ".idx") == 0;
      const bool isIfo = !subEntry.isDirectory() && subLen > 4 && strcmp(subName + subLen - 4, ".ifo") == 0;
      subEntry.close();

      if (isIfo) ifoCount++;
      if (isIdx) {
        if (foundStem[0] != '\0') {
          // Second .idx found — folder is ambiguous, skip it.
          ambiguous = true;
          LOG_DBG("DREG", "Skipping %s: multiple .idx files found", name);
          break;
        }
        subName[subLen - 4] = '\0';  // strip ".idx" to get stem
        strncpy(foundStem, subName, sizeof(foundStem) - 1);
      }
    }
    subDir.close();

    if (!ambiguous && ifoCount > 1) {
      ambiguous = true;
      LOG_DBG("DREG", "Skipping %s: multiple .ifo files found", name);
    }

    if (!ambiguous && foundStem[0] != '\0') {
      DictionaryEntry e;
      e.name = name;
      e.stem = foundStem;
      e.basePath = root_ + "/" + e.name + "/" + e.stem;
      // Classify now so the long-press switch never touches the SD card from an input path.
      // Free, unlike the .ifo read this replaced: the name is already in hand.
      e.nameIsSt = nameIsStGroup(name);
      e.lang = langForName(name);
      LOG_DBG("DREG", "Found dictionary: %s/%s (lang=%u)", name, foundStem, static_cast<unsigned>(e.lang));
      entries_.push_back(std::move(e));
    }
  }

  rootDir.close();

  // Sort alphabetically by folder name (case-insensitive — matches FileBrowserActivity).
  std::sort(entries_.begin(), entries_.end(), [](const DictionaryEntry& a, const DictionaryEntry& b) {
    const char* s1 = a.name.c_str();
    const char* s2 = b.name.c_str();
    while (*s1 && *s2) {
      char c1 = static_cast<char>(tolower(static_cast<unsigned char>(*s1)));
      char c2 = static_cast<char>(tolower(static_cast<unsigned char>(*s2)));
      if (c1 != c2) return c1 < c2;
      s1++;
      s2++;
    }
    return *s1 == '\0' && *s2 != '\0';
  });

  return !entries_.empty();
}

int DictionaryRegistry::nextEntryIndexInGroup(int current) const {
  return nextIndexInGroup(
      current, count(),
      [](const void* ctx, int index) {
        return static_cast<int>(static_cast<const DictionaryRegistry*>(ctx)->entries_[index].lang);
      },
      this);
}

int DictionaryRegistry::indexOf(const std::string& basePath) const {
  if (basePath.empty()) return -1;
  for (size_t i = 0; i < entries_.size(); i++) {
    if (entries_[i].basePath == basePath) return static_cast<int>(i);
  }
  return -1;
}

int DictionaryRegistry::indexOfHash(const uint32_t hash) const {
  if (hash == 0) return -1;  // reserved sentinel: "no dictionary recorded"
  for (size_t i = 0; i < entries_.size(); i++) {
    if (nameHash(entries_[i].name.c_str()) == hash) return static_cast<int>(i);
  }
  return -1;
}

std::string resolveLangDictPath(const uint8_t lang) {
  const auto want = static_cast<DictLang>(lang);
  const auto inGroup = [&](const std::string& path) {
    const int idx = dictionaryRegistry.indexOf(path);
    return idx >= 0 && dictionaryRegistry.getEntries()[idx].lang == want;
  };
  std::string path = Dictionary::readLangDictPath(lang);
  if (!inGroup(path)) path = Dictionary::readDictPath(nullptr);
  if (!inGroup(path)) {
    // Nothing chosen for this language: its first word dictionary. A grammar or names
    // dictionary (bee-ja-grammar sorts before jmdict-ja-en) only when the group has nothing else.
    const auto& entries = dictionaryRegistry.getEntries();
    int pick = -1;
    for (int i = 0; i < static_cast<int>(entries.size()); i++) {
      if (entries[i].lang != want) continue;
      if (pick < 0) pick = i;
      const uint8_t slot = DictTabs::slotOf(i);
      if (slot != DictTabs::kGrammar && slot != DictTabs::kNames) {
        pick = i;
        break;
      }
    }
    path = pick >= 0 ? entries[pick].basePath : std::string();
  }
  return path;
}

void applyBookDictLang(const uint8_t lang) {
  if (lang == Dictionary::kNoBookLang) {
    Dictionary::setBookLang(Dictionary::kNoBookLang, nullptr);
    return;
  }
  const std::string path = resolveLangDictPath(lang);
  Dictionary::setBookLang(lang, path.c_str());
  LOG_DBG("DREG", "book dictionary group %u -> %s", static_cast<unsigned>(lang),
          path.empty() ? "(global)" : path.c_str());
}
