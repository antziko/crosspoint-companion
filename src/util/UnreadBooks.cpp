#include "UnreadBooks.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MangaPanel.h>
#include <Memory.h>
#include <Xtc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

#include "RecentBooksStore.h"
#include "util/BookCacheUtils.h"
#include "util/LibraryOrder.h"
#include "util/RecentBooksLine.h"

namespace unreadbooks {

namespace {
constexpr char TMP_FILE[] = "/.crosspoint/unread.tsv.tmp";
constexpr char MANGA_TMP_FILE[] = "/.crosspoint/manga.tsv.tmp";
constexpr char CACHE_DIR[] = "/.crosspoint";
constexpr int MAX_DEPTH = 8;
constexpr size_t NAME_BYTES = 256;

bool scanned = false;

bool equalsLowerAscii(const std::string_view name, const std::string_view lower) {
  return std::equal(name.begin(), name.end(), lower.begin(), lower.end(), [](const char a, const char b) {
    return (a >= 'A' && a <= 'Z' ? static_cast<char>(a + ('a' - 'A')) : a) == b;
  });
}

// Top-level folders that hold firmware data, not books. Still reachable from the File Browser.
bool isSkippedRoot(const std::string_view name) {
  constexpr std::string_view ROOTS[] = {"fonts", "dictionaries", "plugins", "sleep", "sleep-overlay"};
  for (const auto root : ROOTS) {
    if (equalsLowerAscii(name, root)) return true;
  }
  return false;
}

bool isHidden(const std::string_view name) {
  return name.empty() || name.front() == '.' || name == "System Volume Information" ||
         equalsLowerAscii(name, "$recycle.bin") || equalsLowerAscii(name, "lost.dir");
}

size_t pathHash(const std::string_view path) { return std::hash<std::string_view>{}(path); }

// The book's cache folder, as its reader creates it.
std::string cachePathOf(const std::string& path) {
  if (FsHelpers::hasXtcExtension(path)) return Xtc(path, CACHE_DIR).getCachePath();
  if (manga::MangaBook::isMangaBook(path)) return manga::MangaBook::cachePathFor(path);
  return Epub(path, CACHE_DIR).getCachePath();
}

// The walk's book paths, NUL-separated in one buffer: one large block the allocator can put in
// PSRAM, where a std::string per book (below the 4 KB SPIRAM threshold) would each take
// internal RAM.
struct PathList {
  std::string pool;
  std::vector<uint32_t> starts;
  size_t size() const { return starts.size(); }
  const char* at(const size_t i) const { return pool.c_str() + starts[i]; }
  void add(const std::string& path) {
    starts.push_back(static_cast<uint32_t>(pool.size()));
    pool += path;
    pool.push_back('\0');
  }
};

struct WalkState {
  PathList& books;
  ProgressFn progress;
  void* ctx;
  bool stopped;
  char name[NAME_BYTES];
  uint32_t visits;
};

// Reuses the handle the parent's listing gives each folder instead of reopening it by path,
// which made SdFat search the parent from its first entry for every folder (upstream #4603).
void walk(WalkState& st, HalFile& dir, const std::string& path, const int depth) {
  for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    if (st.stopped || st.books.size() >= MAX_BOOKS) break;
    if ((++st.visits & 63) == 0) {
      vTaskDelay(1);  // a large card walks for seconds
      if (st.progress && !st.progress(st.ctx, 0, 0)) {
        st.stopped = true;
        break;
      }
    }
    st.name[0] = '\0';
    entry.getName(st.name, sizeof(st.name));
    const bool isDir = entry.isDirectory();
    const size_t size = isDir ? 0 : entry.fileSize();
    const std::string_view name(st.name);
    if (isHidden(name)) continue;
    std::string child = path == "/" ? "/" + std::string(name) : path + "/" + std::string(name);
    if (isDir) {
      if (depth >= MAX_DEPTH || (depth == 0 && isSkippedRoot(name))) continue;
      // A converted manga folder is one book, not a folder of pages.
      if (manga::MangaBook::isMangaFolder(child)) {
        st.books.add(child);
        continue;
      }
      // SdFat trims these during path lookup; walk the folder the stored paths will open.
      if (name.front() == ' ' || name.back() == ' ' || name.back() == '.') {
        entry.close();
        entry = Storage.open(child.c_str());
        if (!entry || !entry.isDirectory()) continue;
      }
      walk(st, entry, child, depth + 1);
      continue;
    }
    if (size == 0 || !isBookFile(name)) continue;
    st.books.add(child);
  }
}

// Sorted path hashes of a list file's books, with each line's offset.
struct Known {
  size_t hash;
  uint32_t offset;
  bool operator<(const Known& other) const { return hash < other.hash; }
};

std::vector<Known> loadKnown(const char* file) {
  std::vector<Known> known;
  known.reserve(256);
  RecentBooksStore::scanFile(
      file,
      [](void* ctx, const recentline::Fields& fields, const uint32_t offset) {
        static_cast<std::vector<Known>*>(ctx)->push_back(Known{pathHash(fields.path), offset});
        return true;
      },
      &known);
  std::sort(known.begin(), known.end());
  return known;
}

const Known* findKnown(const std::vector<Known>& known, const size_t hash) {
  const auto it = std::lower_bound(known.begin(), known.end(), Known{hash, 0});
  return it != known.end() && it->hash == hash ? &*it : nullptr;
}

// Title, author and cover from the book itself. Builds the EPUB's metadata cache, which its
// reader then reuses; TXT/MD keep the file name (a conversion would cost the whole file).
RecentBook readMetadata(const std::string& path) {
  RecentBook book;
  book.path = path;
  if (FsHelpers::hasEpubExtension(path)) {
    auto epub = makeUniqueNoThrow<Epub>(path, CACHE_DIR);
    if (!epub) {
      LOG_ERR("UNREAD", "OOM: Epub for %s", path.c_str());
    } else if (epub->load(/*buildIfMissing=*/true, /*skipLoadingCss=*/true)) {
      book.title = epub->getTitle();
      book.author = epub->getAuthor();
      book.coverBmpPath = epub->getThumbBmpPath();
    }
  } else if (FsHelpers::hasXtcExtension(path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(path, CACHE_DIR);
    if (xtc && xtc->load()) {
      book.title = xtc->getTitle();
      book.author = xtc->getAuthor();
      book.coverBmpPath = xtc->getThumbBmpPath();
    }
  } else if (manga::MangaBook::isMangaBook(path)) {
    auto manga = makeUniqueNoThrow<manga::MangaBook>(path);
    if (manga && manga->loadMeta()) {
      book.title = manga->getTitle();
      book.author = manga->getAuthor();
    }
    if (manga) book.coverBmpPath = manga->getThumbBmpPath();
  }
  if (book.title.empty()) book.title = std::string(libraryorder::Builder::fileStem(path));
  return book;
}

bool writeLine(HalFile& out, const RecentBook& book) {
  const std::string line = recentline::encode(book.path, book.title, book.author, book.coverBmpPath);
  return out.write(reinterpret_cast<const uint8_t*>(line.data()), line.size()) == line.size();
}
}  // namespace

bool isBookFile(const std::string_view name) {
  // Firmware-written text files are not books (upstream #4509).
  constexpr std::string_view FIRMWARE_FILES[] = {"my clippings.txt", "crash_report.txt", "missing_glyphs.txt",
                                                 "oom_trace.txt", "opds_debug.txt"};
  for (const auto file : FIRMWARE_FILES) {
    if (equalsLowerAscii(name, file)) return false;
  }
  if (FsHelpers::isTranslationSidecar(name)) return false;
  return FsHelpers::hasReflowableBookExtension(name) || FsHelpers::hasXtcExtension(name) ||
         FsHelpers::hasMatchaExtension(name);
}

bool scannedThisSession() { return scanned; }

void invalidate() { scanned = false; }

bool rebuild(const ProgressFn progress, void* ctx) {
  scanned = true;
  const unsigned long start = millis();
  if (progress && !progress(ctx, 0, 0)) return false;

  PathList books;
  books.pool.reserve(16 * 1024);
  books.starts.reserve(256);
  {
    HalFile root = Storage.open("/");
    if (!root || !root.isDirectory()) {
      LOG_ERR("UNREAD", "Cannot open card root");
      return false;
    }
    auto st = makeUniqueNoThrow<WalkState>(WalkState{books, progress, ctx, false, {}, 0});
    if (!st) {
      LOG_ERR("UNREAD", "OOM: walk state");
      return false;
    }
    walk(*st, root, "/", 0);
    if (st->stopped) {
      LOG_INF("UNREAD", "Rebuild stopped during the card walk");
      return false;
    }
  }
  // Path order, so the Unread list's own order reads by folder rather than by FAT slot.
  std::sort(books.starts.begin(), books.starts.end(), [&books](const uint32_t a, const uint32_t b) {
    return strcmp(books.pool.c_str() + a, books.pool.c_str() + b) < 0;
  });
  const unsigned long walked = millis();

  // Opened = in the recent-books list (opened, maybe no page turned yet) or has progress.
  const std::vector<Known> recent = loadKnown(RecentBooksStore::HISTORY_FILE);
  const std::vector<Known> previous = loadKnown(LIST_FILE);
  const std::vector<Known> previousManga = loadKnown(MANGA_LIST_FILE);

  HalFile out;
  if (!Storage.openFileForWrite("UNREAD", TMP_FILE, out)) return false;
  HalFile mangaOut;
  if (!Storage.openFileForWrite("UNREAD", MANGA_TMP_FILE, mangaOut)) return false;
  bool ok = true;
  int mangaListed = 0;
  bool stopped = false;
  int listed = 0;
  int read = 0;
  const int total = static_cast<int>(books.size());
  for (int i = 0; i < total && ok; i++) {
    const std::string path = books.at(static_cast<size_t>(i));
    if (progress && !stopped && (i % 8 == 0) && !progress(ctx, i, total)) stopped = true;
    vTaskDelay(1);
    const size_t hash = pathHash(path);
    const bool manga = manga::MangaBook::isMangaBook(path);
    const Known* opened = findKnown(recent, hash);
    RecentBook book;
    if (opened || bookHasProgress(path)) {
      if (!manga) continue;
      // An opened volume: as the reading history names it, else as the last walk did.
      const Known* old = findKnown(previousManga, hash);
      if ((!opened || !RecentBooksStore::readAtFile(RecentBooksStore::HISTORY_FILE, opened->offset, book) ||
           book.path != path) &&
          (!old || !RecentBooksStore::readAtFile(MANGA_LIST_FILE, old->offset, book) || book.path != path)) {
        if (stopped) continue;
        book = readMetadata(path);
        read++;
      }
      ok = writeLine(mangaOut, book);
      mangaListed++;
      continue;
    }
    const Known* old = findKnown(previous, hash);
    if (!old || !RecentBooksStore::readAtFile(LIST_FILE, old->offset, book) || book.path != path) {
      // Once stopped, the rest of the card only keeps the entries it already had.
      if (stopped) continue;
      book = readMetadata(path);
      read++;
      if (progress && !progress(ctx, i, total)) stopped = true;
    }
    ok = writeLine(out, book);
    listed++;
    if (ok && manga) {
      ok = writeLine(mangaOut, book);
      mangaListed++;
    }
  }
  out.flush();
  out.close();
  mangaOut.flush();
  mangaOut.close();
  if (!ok) {
    LOG_ERR("UNREAD", "Failed to write %s", TMP_FILE);
    Storage.remove(TMP_FILE);
    Storage.remove(MANGA_TMP_FILE);
    return false;
  }
  if (progress && !stopped) progress(ctx, total, total);
  LOG_INF("UNREAD", "%d books on card, %d unread, %d manga (%d read new)%s walk=%lums total=%lums", total, listed,
          mangaListed, read, stopped ? " STOPPED" : "", walked - start, millis() - start);
  const bool mangaReplaced = Storage.replaceFile(MANGA_TMP_FILE, MANGA_LIST_FILE);
  return Storage.replaceFile(TMP_FILE, LIST_FILE) && mangaReplaced && !stopped;
}

bool forEachUnread(const RecentBooksStore::BookScanFn fn, void* ctx) {
  struct Filter {
    std::vector<Known> recent;
    RecentBooksStore::BookScanFn fn;
    void* ctx;
  } filter{loadKnown(RecentBooksStore::HISTORY_FILE), fn, ctx};
  return RecentBooksStore::scanFile(
      LIST_FILE,
      [](void* raw, const recentline::Fields& fields, const uint32_t offset) {
        auto& f = *static_cast<Filter*>(raw);
        if (findKnown(f.recent, pathHash(fields.path))) return true;
        return f.fn(f.ctx, fields, offset);
      },
      &filter);
}

bool forEachManga(const RecentBooksStore::BookScanFn fn, void* ctx) {
  return RecentBooksStore::scanFile(MANGA_LIST_FILE, fn, ctx);
}

namespace {
bool dropFrom(const char* file, const char* tmpFile, const std::string& path) {
  if (!Storage.exists(file)) return true;
  HalFile out;
  if (!Storage.openFileForWrite("UNREAD", tmpFile, out)) return false;
  struct Ctx {
    const std::string& path;
    HalFile& out;
    bool ok;
  } c{path, out, true};
  RecentBooksStore::scanFile(
      file,
      [](void* raw, const recentline::Fields& fields, uint32_t) {
        auto& ctx = *static_cast<Ctx*>(raw);
        if (fields.path == ctx.path) return true;
        const std::string line = recentline::encode(fields.path, fields.title, fields.author, fields.cover);
        ctx.ok = ctx.out.write(reinterpret_cast<const uint8_t*>(line.data()), line.size()) == line.size();
        return ctx.ok;
      },
      &c);
  out.close();
  if (!c.ok) {
    Storage.remove(tmpFile);
    return false;
  }
  return Storage.replaceFile(tmpFile, file);
}
}  // namespace

bool forget(const std::string& path) {
  const bool unread = dropFrom(LIST_FILE, TMP_FILE, path);
  return dropFrom(MANGA_LIST_FILE, MANGA_TMP_FILE, path) && unread;
}

bool markUnread(const RecentBook& shown) {
  if (shown.path.empty()) return false;
  // The list's own entry: the screen's copy can carry display decoration (the loan "Expired"
  // label in front of the author).
  RecentBook book = shown;
  struct Lookup {
    RecentBook& book;
  } lookup{book};
  RecentBooksStore::scanFile(
      RecentBooksStore::HISTORY_FILE,
      [](void* raw, const recentline::Fields& fields, uint32_t) {
        auto& l = *static_cast<Lookup*>(raw);
        if (fields.path != l.book.path) return true;
        l.book.title = std::string(fields.title);
        l.book.author = std::string(fields.author);
        l.book.coverBmpPath = std::string(fields.cover);
        return false;
      },
      &lookup);
  Storage.remove((cachePathOf(book.path) + "/progress.bin").c_str());
  RECENT_BOOKS.removeByPath(book.path);
  bool listed = false;
  struct Ctx {
    const std::string& path;
    bool& listed;
  } c{book.path, listed};
  RecentBooksStore::scanFile(
      LIST_FILE,
      [](void* raw, const recentline::Fields& fields, uint32_t) {
        auto& ctx = *static_cast<Ctx*>(raw);
        ctx.listed = fields.path == ctx.path;
        return !ctx.listed;
      },
      &c);
  if (listed) return true;
  HalFile out;
  if (!Storage.openFileForAppend("UNREAD", LIST_FILE, out)) return false;
  return writeLine(out, book);
}

}  // namespace unreadbooks
