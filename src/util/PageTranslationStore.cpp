#include "PageTranslationStore.h"

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "util/PageTranslationFormat.h"

using page_translation::Entry;

namespace {

constexpr char kMdExtension[] = ".translations.md";
constexpr char kIndexName[] = "/xlat.idx";
constexpr char kIndexMagic[4] = {'X', 'L', 'I', '2'};
constexpr size_t kIndexEntryBytes = 11;  // u16 spine, u32 a, u32 b, u8 flags (bit 0: incomplete)
constexpr uint32_t kMaxEntries = 4096;
constexpr size_t kIoBufBytes = 512;
// A line is only matched on its start: a heading (a chapter title) or the hidden header.
constexpr size_t kLinePrefixBytes = 160;
// One entry is a page of source plus its translation; anything larger is not ours.
constexpr uint32_t kMaxEntryBytes = 32 * 1024;
constexpr char kStashTag[] = "XLAT-ANCHOR";

// An entry's byte range in the Markdown: from its "## " heading to the next entry's.
struct Located {
  Entry e;
  uint32_t start;
  uint32_t end;
};

bool before(const Entry& x, const Entry& y) { return page_translation::sortsBefore(x, y.spine, y.a); }

std::string withExtension(const std::string& bookPath, const char* extension) {
  if (bookPath.empty()) return {};
  const size_t slash = bookPath.find_last_of('/');
  const size_t dot = bookPath.find_last_of('.');
  const size_t stem = (dot != std::string::npos && (slash == std::string::npos || dot > slash)) ? dot : bookPath.size();
  return bookPath.substr(0, stem) + extension;
}

std::string indexPathFor(const std::string& cachePath) { return cachePath + kIndexName; }

// What a scan of the Markdown found besides its entries.
struct ScanInfo {
  uint32_t fileSize = 0;
  uint32_t preambleEnd = 0;  // where the first entry (in file order) starts
  bool frontMatter = false;  // the file starts with front matter holding renderPreamble's current keys
  bool oldFormat = false;    // an entry in the earlier quoted format
  std::string lastChapter;   // the last "## " chapter heading
};

// Finds every entry of the Markdown, sorted by (spine, offset). An entry starts at the first of
// the chapter heading, opening div and "###" heading that lead to its hidden header.
bool scanMd(const std::string& path, std::vector<Located>& out, ScanInfo& info) {
  out.clear();
  info = ScanInfo{};
  HalFile f;
  if (!Storage.openFileForRead("XLS", path, f)) return false;
  info.fileSize = static_cast<uint32_t>(f.size());
  auto buf = makeUniqueNoThrow<char[]>(kIoBufBytes);
  if (!buf) {
    LOG_ERR("XLS", "OOM: scan buffer");
    return false;
  }
  out.reserve(info.fileSize / 2048 + 8);

  char prefix[kLinePrefixBytes];
  size_t prefixLen = 0;
  uint32_t pos = 0;
  uint32_t lineStart = 0;
  bool firstLine = true;
  bool inFrontMatter = false;
  int64_t blockStart = -1;   // where the entry being read began
  bool prevHeading = false;  // the previous line was a "##" / "###" heading
  bool prevChapterLevel = false;
  std::string candidate;  // a "## " line: a chapter heading unless a header follows it directly
  bool hasCandidate = false;
  const auto commitCandidate = [&]() {
    if (hasCandidate) info.lastChapter = candidate;
    hasCandidate = false;
  };
  const auto endLine = [&]() {
    while (prefixLen > 0 && prefix[prefixLen - 1] == '\r') prefixLen--;
    prefix[prefixLen] = '\0';
    if (firstLine)
      inFrontMatter = strcmp(prefix, "---") == 0;
    else if (inFrontMatter && strcmp(prefix, "---") == 0)
      inFrontMatter = false;
    else if (inFrontMatter && strcmp(prefix, page_translation::PREAMBLE_MARK) == 0)
      info.frontMatter = true;
    firstLine = false;
    const std::string_view line(prefix, prefixLen);
    const bool blank = line.find_first_not_of(" \t") == std::string_view::npos;
    Entry e;
    if (prevHeading && out.size() < kMaxEntries && page_translation::parseHeader(prefix, e)) {
      out.push_back({e, static_cast<uint32_t>(blockStart), 0});
      if (prevChapterLevel) info.oldFormat = true;
      hasCandidate = false;  // that "## " was the old format's entry heading
      blockStart = -1;
      prevHeading = false;
    } else if (line.substr(0, 3) == "## " || line.substr(0, 4) == "### ") {
      commitCandidate();
      prevChapterLevel = line[2] == ' ';
      if (prevChapterLevel) {
        candidate.assign(line.substr(3));
        hasCandidate = true;
      }
      if (blockStart < 0) blockStart = lineStart;
      prevHeading = true;
    } else {
      commitCandidate();
      prevHeading = false;
      if (line.substr(0, 4) == "<div") {
        if (blockStart < 0) blockStart = lineStart;
      } else if (line.substr(0, 4) == "![](" && blockStart >= 0) {
        // An entry's pictures sit between its chapter heading and its page heading.
      } else if (!blank) {
        blockStart = -1;
      }
    }
    prefixLen = 0;
  };
  while (true) {
    const int n = f.read(buf.get(), kIoBufBytes);
    if (n <= 0) break;
    for (int i = 0; i < n; i++, pos++) {
      const char c = buf[i];
      if (c == '\n') {
        endLine();
        lineStart = pos + 1;
      } else if (prefixLen < kLinePrefixBytes - 1) {
        prefix[prefixLen++] = c;
      }
    }
  }
  if (prefixLen > 0) endLine();
  commitCandidate();

  for (size_t i = 0; i < out.size(); i++) out[i].end = i + 1 < out.size() ? out[i + 1].start : info.fileSize;
  info.preambleEnd = out.empty() ? info.fileSize : out[0].start;
  std::stable_sort(out.begin(), out.end(), [](const Located& x, const Located& y) { return before(x.e, y.e); });
  return true;
}

void putU16(uint8_t* p, const uint16_t v) { memcpy(p, &v, sizeof(v)); }
void putU32(uint8_t* p, const uint32_t v) { memcpy(p, &v, sizeof(v)); }

bool writeIndex(const std::string& cachePath, const uint32_t mdSize, const std::vector<Entry>& entries) {
  HalFile f;
  if (!Storage.openFileForWrite("XLS", indexPathFor(cachePath), f)) return false;
  uint8_t head[12];
  memcpy(head, kIndexMagic, 4);
  putU32(head + 4, mdSize);
  putU32(head + 8, static_cast<uint32_t>(entries.size()));
  if (f.write(head, sizeof(head)) != sizeof(head)) return false;
  for (const Entry& e : entries) {
    uint8_t rec[kIndexEntryBytes];
    putU16(rec, e.spine);
    putU32(rec + 2, e.a);
    putU32(rec + 6, e.b);
    rec[10] = e.incomplete ? 1 : 0;
    if (f.write(rec, sizeof(rec)) != sizeof(rec)) return false;
  }
  return true;
}

// False when the index is missing, damaged or stamped with another Markdown size.
bool readIndex(const std::string& cachePath, const uint32_t mdSize, std::vector<Entry>& out) {
  out.clear();
  HalFile f;
  const std::string path = indexPathFor(cachePath);
  if (!Storage.exists(path.c_str()) || !Storage.openFileForRead("XLS", path, f)) return false;
  uint8_t head[12];
  if (f.read(head, sizeof(head)) != static_cast<int>(sizeof(head)) || memcmp(head, kIndexMagic, 4) != 0) return false;
  uint32_t stamp = 0;
  uint32_t count = 0;
  memcpy(&stamp, head + 4, sizeof(stamp));
  memcpy(&count, head + 8, sizeof(count));
  if (stamp != mdSize || count > kMaxEntries) return false;
  out.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    uint8_t rec[kIndexEntryBytes];
    if (f.read(rec, sizeof(rec)) != static_cast<int>(sizeof(rec))) {
      out.clear();
      return false;
    }
    Entry e;
    memcpy(&e.spine, rec, sizeof(e.spine));
    memcpy(&e.a, rec + 2, sizeof(e.a));
    memcpy(&e.b, rec + 6, sizeof(e.b));
    e.incomplete = (rec[10] & 1) != 0;
    out.push_back(e);
  }
  return true;
}

// Rescans the Markdown and rewrites the index from it.
bool rebuildIndex(const std::string& mdPath, const std::string& cachePath, std::vector<Entry>& out) {
  out.clear();
  std::vector<Located> located;
  ScanInfo info;
  if (!scanMd(mdPath, located, info)) return false;
  out.reserve(located.size());
  for (const Located& l : located) out.push_back(l.e);
  if (!writeIndex(cachePath, info.fileSize, out)) LOG_ERR("XLS", "Could not write %s", indexPathFor(cachePath).c_str());
  return true;
}

void appendSanitized(std::string& out, const std::string& s) {
  for (const char c : s) out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
}

bool writeAll(HalFile& f, const std::string& s) {
  return f.write(reinterpret_cast<const uint8_t*>(s.data()), s.size()) == s.size();
}

page_translation::EntryData entryFor(const PageTranslationAnchor& anchor, const std::string& original,
                                     const std::string& translated) {
  page_translation::EntryData d;
  d.range = anchor.range;
  d.savedAt = anchor.savedAt;
  d.model = anchor.model;
  d.chapter = anchor.chapter;
  d.page = anchor.page;
  d.pageCount = anchor.pageCount;
  d.percent = anchor.percent;
  d.vertical = anchor.vertical;
  d.numbered = anchor.numbered;
  d.images = anchor.images;
  d.original = original;
  d.translated = translated;
  return d;
}

// Reads one located entry; false when it is too big or unreadable.
bool readEntry(HalFile& f, const Located& l, page_translation::EntryData& d) {
  if (l.end - l.start > kMaxEntryBytes) return false;
  std::string bytes(l.end - l.start, '\0');
  if (!f.seekSet(l.start) || f.read(bytes.data(), bytes.size()) != static_cast<int>(bytes.size())) return false;
  return page_translation::parseEntry(bytes, d);
}

// Rewrites the Markdown whole, in reading order and the current format: chapter headings go where
// the chapters change. `added` (may be null) goes in at its place, replacing the entries inside
// `*n`'s range (the same page translated again).
bool rewriteMd(const std::string& md, const std::vector<Located>& located, const std::string& title,
               const std::string& author, const std::string& lang, const page_translation::EntryData* added,
               const Entry* n) {
  const auto replaced = [&](const Located& l) { return n && l.e.spine == n->spine && l.e.a >= n->a && l.e.b <= n->b; };
  const std::string tmp = md + ".tmp";
  bool ok = true;
  {
    HalFile in;
    HalFile out;
    ok = Storage.openFileForRead("XLS", md, in) && Storage.openFileForWrite("XLS", tmp, out);
    ok = ok && writeAll(out, page_translation::renderPreamble(title, author, lang));
    std::string chapter;
    bool firstEntry = true;
    // A chapter's pictures go with its first entry only: a later page's walk back to the chapter
    // start finds the same ones when that page was translated first.
    uint16_t picturesSpine = UINT16_MAX;
    std::vector<std::string> shownPictures;
    const auto put = [&](page_translation::EntryData d) {
      if (d.range.spine != picturesSpine) {
        picturesSpine = d.range.spine;
        shownPictures.clear();
      }
      d.images.erase(std::remove_if(d.images.begin(), d.images.end(),
                                    [&](const std::string& image) {
                                      return std::find(shownPictures.begin(), shownPictures.end(), image) !=
                                             shownPictures.end();
                                    }),
                     d.images.end());
      shownPictures.insert(shownPictures.end(), d.images.begin(), d.images.end());
      // An entry without a heading of its own is in the chapter of the one before it.
      const std::string its = d.chapter.empty() ? chapter : d.chapter;
      ok = ok && writeAll(out, page_translation::renderEntry(d, firstEntry || its != chapter, lang));
      chapter = its;
      firstEntry = false;
    };
    bool written = added == nullptr;
    page_translation::EntryData d;
    for (const Located& l : located) {
      if (!ok) break;
      if (!written && !before(l.e, *n)) {
        put(*added);
        written = true;
      }
      if (!readEntry(in, l, d)) {
        LOG_ERR("XLS", "Dropped unreadable entry s=%u a=%lu", static_cast<unsigned>(l.e.spine),
                static_cast<unsigned long>(l.e.a));
        continue;
      }
      if (replaced(l)) {
        if (d.chapter.empty()) continue;
        chapter = d.chapter;  // later entries of its chapter still need to know it
        continue;
      }
      if (d.chapter.empty()) d.chapter = chapter;
      put(d);
    }
    if (ok && !written) put(*added);
  }
  if (!ok || !Storage.replaceFile(tmp.c_str(), md.c_str())) {
    LOG_ERR("XLS", "Could not rewrite %s", md.c_str());
    Storage.remove(tmp.c_str());
    return false;
  }
  return true;
}

}  // namespace

std::string PageTranslationAnchor::toStashLine() const {
  char nums[96];
  snprintf(nums, sizeof(nums), "%s\t3\t%u\t%lu\t%lu\t%u\t%u\t%u\t%u\t", kStashTag, static_cast<unsigned>(range.spine),
           static_cast<unsigned long>(range.a), static_cast<unsigned long>(range.b), static_cast<unsigned>(page),
           static_cast<unsigned>(pageCount), static_cast<unsigned>(percent), vertical ? 1u : 0u);
  std::string line = nums;
  for (const std::string* s : {&bookPath, &cachePath, &bookTitle, &bookAuthor, &chapter, &language}) {
    appendSanitized(line, *s);
    line += '\t';
  }
  // Version 3: the images, '|' between them.
  for (const std::string& image : images) {
    if (image.find('|') != std::string::npos) continue;
    appendSanitized(line, image);
    line += '|';
  }
  if (!images.empty() && line.back() == '|') line.pop_back();
  return line;
}

bool PageTranslationAnchor::takeFromStash(std::string& text, PageTranslationAnchor& out) {
  out = PageTranslationAnchor{};
  const size_t tagLen = sizeof(kStashTag) - 1;
  if (text.compare(0, tagLen, kStashTag) != 0 || text.size() <= tagLen || text[tagLen] != '\t') return false;
  const size_t nl = text.find('\n');
  if (nl == std::string::npos) return false;
  // Fields after the tag: version, 7 numbers, 5 strings (version 2: and the language; version 3:
  // and the images).
  std::vector<std::string> fields;
  fields.reserve(15);
  size_t pos = tagLen + 1;
  while (pos <= nl) {
    size_t tab = text.find('\t', pos);
    if (tab == std::string::npos || tab > nl) tab = nl;
    fields.emplace_back(text, pos, tab - pos);
    pos = tab + 1;
  }
  text.erase(0, nl + 1);
  if (!(fields.size() == 13 && fields[0] == "1") && !(fields.size() == 14 && fields[0] == "2") &&
      !(fields.size() == 15 && fields[0] == "3")) {
    return false;
  }
  const auto num = [&](const int i) { return strtoul(fields[i].c_str(), nullptr, 10); };
  out.range.spine = static_cast<uint16_t>(num(1));
  out.range.a = static_cast<uint32_t>(num(2));
  out.range.b = static_cast<uint32_t>(num(3));
  out.page = static_cast<uint16_t>(num(4));
  out.pageCount = static_cast<uint16_t>(num(5));
  out.percent = static_cast<uint8_t>(num(6));
  out.vertical = num(7) != 0;
  out.bookPath = std::move(fields[8]);
  out.cachePath = std::move(fields[9]);
  out.bookTitle = std::move(fields[10]);
  out.bookAuthor = std::move(fields[11]);
  out.chapter = std::move(fields[12]);
  if (fields.size() > 13) out.language = std::move(fields[13]);
  if (fields.size() > 14) {
    const std::string& list = fields[14];
    size_t from = 0;
    while (from < list.size()) {
      size_t bar = list.find('|', from);
      if (bar == std::string::npos) bar = list.size();
      if (bar > from) out.images.emplace_back(list, from, bar - from);
      from = bar + 1;
    }
  }
  return out.valid() && out.range.b > out.range.a;
}

std::string PageTranslationStore::mdPathFor(const std::string& bookPath) {
  return withExtension(bookPath, kMdExtension);
}

std::string PageTranslationStore::companionPath(const std::string& path) {
  if (!FsHelpers::isTranslationSidecar(path)) {
    std::string md = mdPathFor(path);
    return !md.empty() && Storage.exists(md.c_str()) ? md : std::string();
  }
  // The original's extension is not in the name: try the formats the reader translates.
  static constexpr const char* EXTENSIONS[] = {".epub",   ".kepub", ".txt", ".md", ".markdown",
                                               ".matcha", ".EPUB",  ".TXT", ".MD"};
  const std::string stem = path.substr(0, path.size() - (sizeof(kMdExtension) - 1));
  for (const char* ext : EXTENSIONS) {
    std::string book = stem + ext;
    if (Storage.exists(book.c_str())) return book;
  }
  return {};
}

void PageTranslationStore::load(const std::string& bookPath, const std::string& cachePath) {
  entries_.clear();
  const std::string md = mdPathFor(bookPath);
  if (md.empty() || cachePath.empty() || !Storage.exists(md.c_str())) return;
  uint32_t mdSize = 0;
  {
    HalFile f;
    if (!Storage.openFileForRead("XLS", md, f)) return;
    mdSize = static_cast<uint32_t>(f.size());
  }
  if (readIndex(cachePath, mdSize, entries_)) return;
  LOG_DBG("XLS", "Rebuilding index from %s", md.c_str());
  rebuildIndex(md, cachePath, entries_);
}

bool PageTranslationStore::upgrade(const std::string& bookPath, const std::string& cachePath, const std::string& title,
                                   const std::string& author, const std::string& lang) {
  const std::string md = mdPathFor(bookPath);
  if (md.empty() || lang.empty() || !Storage.exists(md.c_str())) return false;
  std::vector<Located> located;
  ScanInfo info;
  if (!scanMd(md, located, info) || located.empty() || (info.frontMatter && !info.oldFormat)) return false;
  if (!rewriteMd(md, located, title.empty() ? bookPath : title, author, lang, nullptr, nullptr)) return false;
  std::vector<Entry> entries;
  rebuildIndex(md, cachePath, entries);
  LOG_INF("XLS", "Upgraded %s to the current format (%u entries)", md.c_str(), static_cast<unsigned>(entries.size()));
  return true;
}

bool PageTranslationStore::save(const PageTranslationAnchor& anchor, const std::string& original,
                                const std::string& translated) {
  if (!anchor.valid() || translated.empty()) return false;
  const std::string md = mdPathFor(anchor.bookPath);
  const Entry& n = anchor.range;
  const page_translation::EntryData added = entryFor(anchor, original, translated);
  const std::string lang =
      anchor.language.empty() ? std::string(page_translation::guessLanguage(original)) : anchor.language;

  std::vector<Located> located;
  ScanInfo info;
  const bool exists = Storage.exists(md.c_str()) && scanMd(md, located, info);
  // An earlier translation inside this range is the same page: replaced. One that only
  // overlaps it (another layout's page) is kept.
  const auto replaced = [&](const Located& l) { return l.e.spine == n.spine && l.e.a >= n.a && l.e.b <= n.b; };
  const bool anyReplaced = std::any_of(located.begin(), located.end(), replaced);
  const bool sortsLast = std::none_of(located.begin(), located.end(), [&](const Located& l) { return before(n, l.e); });
  if (!exists) {
    HalFile f;
    if (!Storage.openFileForWrite("XLS", md, f) ||
        !writeAll(f, page_translation::renderPreamble(anchor.bookTitle.empty() ? anchor.bookPath : anchor.bookTitle,
                                                      anchor.bookAuthor, lang)) ||
        !writeAll(f, page_translation::renderEntry(added, true, lang))) {
      LOG_ERR("XLS", "Could not write %s", md.c_str());
      return false;
    }
  } else if (!anyReplaced && sortsLast && info.frontMatter && !info.oldFormat &&
             (added.images.empty() ||
              std::none_of(located.begin(), located.end(), [&](const Located& l) { return l.e.spine == n.spine; }))) {
    HalFile f;
    if (!Storage.openFileForAppend("XLS", md.c_str(), f) ||
        !writeAll(f, page_translation::renderEntry(added, added.chapter != info.lastChapter, lang))) {
      LOG_ERR("XLS", "Could not append to %s", md.c_str());
      return false;
    }
  } else if (!rewriteMd(md, located, anchor.bookTitle.empty() ? anchor.bookPath : anchor.bookTitle, anchor.bookAuthor,
                        lang, &added, &n)) {
    return false;
  }
  std::vector<Entry> entries;
  rebuildIndex(md, anchor.cachePath, entries);
  LOG_INF("XLS", "Saved s=%u a=%lu b=%lu; %u entries", static_cast<unsigned>(n.spine), static_cast<unsigned long>(n.a),
          static_cast<unsigned long>(n.b), static_cast<unsigned>(entries.size()));
  return true;
}

bool PageTranslationStore::readOverlapping(const std::string& bookPath, const uint16_t spine, const uint32_t a,
                                           const uint32_t b, std::string& original, std::string& translated,
                                           SavedTranslationInfo& info) {
  original.clear();
  translated.clear();
  info = SavedTranslationInfo{};
  const std::string md = mdPathFor(bookPath);
  std::vector<Located> located;
  ScanInfo scan;
  if (md.empty() || !Storage.exists(md.c_str()) || !scanMd(md, located, scan)) return false;
  HalFile f;
  if (!Storage.openFileForRead("XLS", md, f)) return false;
  // One entry holding the whole page is the page's translation; the pieces another layout left
  // around it would only repeat it.
  const auto whole = std::find_if(located.begin(), located.end(), [&](const Located& l) {
    return l.e.spine == spine && l.e.a <= a && l.e.b >= b && l.end - l.start <= kMaxEntryBytes;
  });
  page_translation::EntryData d;
  for (const Located& l : located) {
    if (whole != located.end() && &l != &*whole) continue;
    if (!page_translation::overlaps(l.e, spine, a, b) || !readEntry(f, l, d) || d.translated.empty()) continue;
    if (!original.empty()) original += '\n';
    original += d.original;
    if (!translated.empty()) translated += "\n\n";
    translated += page_translation::normalizeNumbering(d.translated);
    info.incomplete = info.incomplete || l.e.incomplete;
    // The newest entry names the time and model.
    if (d.savedAt >= info.savedAt) {
      info.savedAt = d.savedAt;
      if (!d.model.empty()) snprintf(info.model, sizeof(info.model), "%s", d.model.c_str());
    }
  }
  return !translated.empty();
}
