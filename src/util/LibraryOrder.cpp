#include "LibraryOrder.h"

#include <LibraryText.h>
#include <Memory.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "MangaSeries.h"

namespace libraryorder {

namespace {
// Copies at most `cap` bytes of `text` into `out` without splitting a UTF-8 sequence;
// returns the bytes written (no terminator).
size_t copyPrefix(char* out, const size_t cap, const std::string_view text) {
  size_t n = std::min(cap, text.size());
  // Back off continuation bytes so the cut lands on a codepoint boundary.
  if (n < text.size()) {
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80) n--;
  }
  memcpy(out, text.data(), n);
  return n;
}

uint32_t fnv1a(const std::string_view text) {
  uint32_t h = 2166136261u;
  for (const char c : text) {
    h ^= static_cast<unsigned char>(c);
    h *= 16777619u;
  }
  return h;
}

// The title part of an Author key (after the 0x01 separator).
const char* titlePart(const char* key) {
  const char* sep = strchr(key, '\x01');
  return sep ? sep + 1 : key;
}
}  // namespace

std::string_view Builder::fileStem(std::string_view path) {
  const size_t slash = path.rfind('/');
  if (slash != std::string_view::npos) path.remove_prefix(slash + 1);
  const size_t dot = path.rfind('.');
  if (dot != std::string_view::npos && dot > 0) path = path.substr(0, dot);
  return path;
}

uint32_t Builder::authorHash(const std::string_view author) {
  const std::string key = library::authorKey(author);
  if (key.empty()) return 0;
  const uint32_t h = fnv1a(key);
  return h == 0 ? 1 : h;
}

size_t Builder::bytesFor(const size_t cap) {
  // Entries, the rank index, the built order, the series tags and their working lists, and
  // (worst case) one group per two books.
  return cap * (sizeof(Entry) + sizeof(uint16_t) + sizeof(uint32_t)) + seriesBytesFor(cap);
}

size_t Builder::seriesBytesFor(const size_t cap) {
  return cap * (sizeof(SeriesTag) + 3 * sizeof(uint16_t) + sizeof(uint32_t)) + (cap / 2 + 1) * sizeof(Group);
}

bool Builder::begin(const Sort sortOrder, const std::string_view query, const size_t cap, const bool series) {
  sort = sortOrder;
  withSeries = series;
  foldedQuery = query.empty() ? std::string() : library::fold(query);
  capacity = cap;
  count = 0;
  plain.clear();
  tags.clear();
  entries.reset();
  if (withSeries) tags.reserve(cap);
  if (sort == Sort::Recent) {
    plain.reserve(cap);
    return true;
  }
  entries = makeUniqueNoThrow<Entry[]>(cap > 0 ? cap : 1);
  return entries != nullptr;
}

bool Builder::add(const uint32_t offset, const std::string_view path, std::string_view title,
                  const std::string_view author) {
  if (count >= capacity) return false;
  if (title.empty()) title = fileStem(path);
  if (!foldedQuery.empty()) {
    std::string hay = library::fold(title);
    if (!author.empty()) {
      hay.push_back(' ');
      hay += library::fold(author);
    }
    if (!library::matchesQuery(hay, foldedQuery)) return false;
  }
  if (withSeries) tags.push_back({mangaseries::seriesKey(path), mangaseries::volumeNumber(path)});
  if (sort == Sort::Recent) {
    plain.push_back(offset);
    count++;
    return true;
  }

  Entry& e = entries[count];
  e.offset = offset;
  e.seq = static_cast<uint16_t>(count);
  e.rank = 0;
  e.authorHash = 0;
  size_t n = 0;
  if (sort == Sort::Author && withSeries && tags.back().key != 0) {
    // A series volume groups under its series, placed by the series name as if it were the
    // author, its volumes in number order.
    n = copyPrefix(e.key, SURNAME_BYTES, library::fold(mangaseries::seriesName(path)));
    e.authorHash = tags.back().key;
    e.key[n++] = '\x01';
    // Six digits fit the room a full series prefix leaves in the smallest key.
    static_assert(KEY_BYTES - 1 - SURNAME_BYTES - 1 >= 6, "volume digits must fit the key");
    char vol[7];
    snprintf(vol, sizeof(vol), "%06lu", static_cast<unsigned long>(std::min<uint32_t>(tags.back().vol, 999999)));
    n += copyPrefix(e.key + n, KEY_BYTES - 1 - n, vol);
    e.key[n] = '\0';
    count++;
    return true;
  }
  if (sort == Sort::Author) {
    const std::string name = library::cleanPersonName(author);
    if (name.empty()) {
      // No author: after every named author.
      e.key[n++] = static_cast<char>(0xFF);
    } else {
      n = copyPrefix(e.key, SURNAME_BYTES, library::surnameKey(name));
      e.authorHash = authorHash(author);
    }
    e.key[n++] = '\x01';  // ends the author part
  }
  n += copyPrefix(e.key + n, KEY_BYTES - 1 - n, library::fold(title));
  e.key[n] = '\0';
  count++;
  return true;
}

void Builder::finish(const bool reverse, std::vector<uint32_t>& order, std::vector<Group>* groups) {
  order.clear();
  if (groups) groups->clear();

  if (sort == Sort::Recent) {
    std::vector<uint16_t> seqs(count);
    for (size_t i = 0; i < count; i++) seqs[i] = static_cast<uint16_t>(reverse ? count - 1 - i : i);
    gatherSeries(seqs, groups);
    order.reserve(count);
    for (const uint16_t s : seqs) order.push_back(plain[s]);
    plain.clear();
    tags.clear();
    count = 0;
    return;
  }

  Entry* const begin = entries.get();
  Entry* const end = begin + count;
  std::sort(begin, end, [](const Entry& a, const Entry& b) {
    const int c = strcmp(a.key, b.key);  // byte order: unsigned, so 0xFF sorts last
    return c != 0 ? c < 0 : a.seq < b.seq;
  });

  if (sort == Sort::Author) {
    // Spellings of one author ("Tolkien, J.R.R.", "J. R. R. Tolkien") share an authorKey but
    // not always a surname key, so the sort above can split them; two authors can also share a
    // truncated surname key. Rank each book by the first sorted position of its authorKey, then
    // sort by (rank, title): every author's books end up together, placed where the
    // alphabetically first spelling falls.
    std::vector<uint16_t> byHash(count);
    for (size_t i = 0; i < count; i++) byHash[i] = static_cast<uint16_t>(i);
    std::sort(byHash.begin(), byHash.end(), [begin](const uint16_t a, const uint16_t b) {
      return begin[a].authorHash != begin[b].authorHash ? begin[a].authorHash < begin[b].authorHash : a < b;
    });
    for (size_t i = 0; i < count;) {
      size_t j = i;
      const uint32_t hash = begin[byHash[i]].authorHash;
      while (j < count && begin[byHash[j]].authorHash == hash) {
        // No author (hash 0) keeps its own position: all of them already sort last together.
        begin[byHash[j]].rank = hash == 0 ? byHash[j] : byHash[i];
        j++;
      }
      i = j;
    }
    std::sort(begin, end, [](const Entry& a, const Entry& b) {
      if (a.rank != b.rank) return a.rank < b.rank;
      const int c = strcmp(titlePart(a.key), titlePart(b.key));
      return c != 0 ? c < 0 : a.seq < b.seq;
    });
  }
  if (reverse) std::reverse(begin, end);
  order.reserve(count);
  if (sort == Sort::Title) {
    std::vector<uint32_t> offsetOf(count);
    std::vector<uint16_t> seqs;
    seqs.reserve(count);
    for (const Entry* e = begin; e != end; ++e) {
      offsetOf[e->seq] = e->offset;
      seqs.push_back(e->seq);
    }
    gatherSeries(seqs, groups);
    for (const uint16_t s : seqs) order.push_back(offsetOf[s]);
    tags.clear();
    entries.reset();
    count = 0;
    return;
  }
  for (const Entry* e = begin; e != end; ++e) order.push_back(e->offset);

  if (sort == Sort::Author && groups) {
    // Groups: runs of one authorHash; the books with no author form one run of their own. A
    // series is a group from its first volume (outside a search, which shows only what matched).
    const auto seriesRun = [this](const Entry& e) {
      return withSeries && tags[e.seq].key != 0 && tags[e.seq].key == e.authorHash;
    };
    const auto sameGroup = [](const Entry& a, const Entry& b) { return a.authorHash == b.authorHash; };
    size_t runs = 0;
    for (size_t i = 0; i < count;) {
      size_t j = i + 1;
      while (j < count && sameGroup(begin[j], begin[i])) j++;
      if (j - i >= 2 || seriesRun(begin[i])) runs++;
      i = j;
    }
    groups->reserve(runs);
    for (size_t i = 0; i < count;) {
      size_t j = i + 1;
      while (j < count && sameGroup(begin[j], begin[i])) j++;
      if (j - i >= 2 || seriesRun(begin[i])) {
        Group g;
        g.key = begin[i].authorHash;
        g.series = seriesRun(begin[i]);
        g.first = static_cast<uint16_t>(i);
        g.count = static_cast<uint16_t>(j - i);
        groups->push_back(g);
      }
      i = j;
    }
  }

  tags.clear();
  entries.reset();
  count = 0;
}

void Builder::gatherSeries(std::vector<uint16_t>& seqs, std::vector<Group>* groups) {
  if (!groups || !withSeries || tags.size() != count) return;
  // Every book in a series, sorted by (series, volume, list order): each series' run is its
  // volumes in reading order.
  std::vector<uint16_t> members;
  members.reserve(count);
  for (size_t s = 0; s < count; s++) {
    if (tags[s].key != 0) members.push_back(static_cast<uint16_t>(s));
  }
  // A series is a group from its first volume, except in a search, which shows only what matched.
  const size_t minVolumes = foldedQuery.empty() ? 1 : 2;
  if (members.size() < minVolumes) return;
  std::sort(members.begin(), members.end(), [this](const uint16_t a, const uint16_t b) {
    if (tags[a].key != tags[b].key) return tags[a].key < tags[b].key;
    if (tags[a].vol != tags[b].vol) return tags[a].vol < tags[b].vol;
    return a < b;
  });
  // runOf[seq]: start of the seq's run in `members` when the run has minVolumes or more.
  constexpr uint16_t NONE = 0xFFFF;
  std::vector<uint16_t> runOf(count, NONE);
  bool any = false;
  for (size_t i = 0; i < members.size();) {
    size_t j = i + 1;
    while (j < members.size() && tags[members[j]].key == tags[members[i]].key) j++;
    if (j - i >= minVolumes) {
      for (size_t k = i; k < j; k++) runOf[members[k]] = static_cast<uint16_t>(i);
      any = true;
    }
    i = j;
  }
  if (!any) return;

  std::vector<uint16_t> out;
  out.reserve(count);
  for (const uint16_t s : seqs) {
    const uint16_t run = runOf[s];
    if (run == NONE) {
      out.push_back(s);
      continue;
    }
    if (tags[members[run]].key == 0) continue;  // already emitted (marked below)
    Group g;
    g.key = tags[members[run]].key;
    g.series = true;
    g.first = static_cast<uint16_t>(out.size());
    size_t k = run;
    while (k < members.size() && runOf[members[k]] == run) out.push_back(members[k++]);
    g.count = static_cast<uint16_t>(k - run);
    groups->push_back(g);
    // Marks the run emitted: the sort above is done with the keys.
    tags[members[run]].key = 0;
  }
  seqs.swap(out);
}

}  // namespace libraryorder
