#pragma once

#include <ContentProtection.h>
#include <Print.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "Epub/BookMetadataCache.h"
#include "Epub/css/CssParser.h"

class ZipFile;

class Epub {
  static bool s_grayThumbs;
  static char s_grayThumbSuffix[8];
  static int s_grayThumbGammaX100;
  static int s_grayThumbDither;
  // the ncx file (EPUB 2)
  std::string tocNcxItem;
  // the nav file (EPUB 3)
  std::string tocNavItem;
  mutable int8_t pageListState = -1;  // hasPageList(): -1 unknown, 0 none, 1 present
  // where is the EPUBfile?
  std::string filepath;
  // the base path for items in the EPUB file
  std::string contentBasePath;
  // Uniq cache key based on filepath
  std::string cachePath;
  // Spine and TOC cache
  std::unique_ptr<BookMetadataCache> bookMetadataCache;
  // CSS parser for styling
  std::unique_ptr<CssParser> cssParser;
  // CSS files
  std::vector<std::string> cssFiles;
  // .txt / .md: the book is converted into XHTML part files in the cache dir, and every
  // item read (parts, images, cover) comes from SD instead of a zip.
  bool textBook = false;
  // Optional encrypted-entry accessor. Entries are decoded in memory and stay
  // encrypted at rest. Null when the accessor is not needed or unavailable.
  std::unique_ptr<freeink::content::ContentDecryptor> decryptor;
  // User-presentable reason the encrypted-entry accessor could not be opened.
  std::string protectionError;
  // Epoch seconds a protected book's loan ends; 0 = not on loan.
  int64_t loanExpiresAt = 0;

  bool openProtection();

  bool findContentOpfFile(std::string* contentOpfFile, ZipFile* sharedZip = nullptr) const;
  bool parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, bool writeSpineEntries = true,
                       bool metadataOnly = false, ZipFile* sharedZip = nullptr, std::string* outDate = nullptr,
                       bool normalizeLookup = false, bool* noCoverPathFound = nullptr);
  // thumbPath / targetWidth / targetHeight / crop are resolved by the public entry points
  // below, so the cover-fit and contain-fit variants share one decode path.
  bool generateThumbBmpForCover(const std::string& thumbPath, int targetWidth, int targetHeight, bool crop,
                                const std::string& coverImageHref) const;
  // readFailed: the TOC document exists but its contents could not be read
  // (e.g. a decrypt or inflate failure under heap pressure), as opposed to
  // being absent or unparseable.
  // sharedZip: an archive the caller keeps open across these reads (null opens one per read).
  bool parseTocNcxFile(bool* readFailed, ZipFile* sharedZip = nullptr) const;
  bool parseTocNavFile(bool* readFailed, ZipFile* sharedZip = nullptr) const;
  void discoverCssFilesFromZip(ZipFile* sharedZip = nullptr);
  bool parseCssFiles() const;
  bool loadTextBook(bool buildIfMissing);
  bool buildTextBookCache();
  bool textBookStampMatches() const;
  std::string textItemPath(const std::string& itemHref) const;
  std::string findCompanionCover() const;

 public:
  explicit Epub(std::string filepath, const std::string& cacheDir);
  ~Epub() = default;
  std::string& getBasePath() { return contentBasePath; }
  bool load(bool buildIfMissing = true, bool skipLoadingCss = false);
  // Year from the OPF's dc:date, read without building the book cache; 0 when absent or unreadable.
  uint16_t readPublicationYear();
  bool isTextBook() const { return textBook; }
  // A .txt/.md book without a cover image beside it: no thumbnail can ever be made.
  bool isTextBookWithoutCover() const { return textBook && findCompanionCover().empty(); }
  // Whether entries are read through the protected-content decryptor.
  bool isProtected() const { return decryptor != nullptr; }
  // The cover image's href in the book; empty when it names none or is not loaded.
  std::string getCoverItemHref() const;
  // Throw the cached CSS rules away and parse the stylesheets out of the EPUB again. The
  // section caches go with them: their pagination was flowed against the old rules, so keeping
  // them would reproduce the old layout no matter how good the new stylesheet is.
  // Callers holding an open section must release it first — SdFat cannot remove a directory
  // while a file inside it is open.
  bool rebuildCssCache();
  bool clearCache() const;
  void setupCacheDir() const;
  // An EPUB replaced at the same path (another size than the one recorded on its first open)
  // drops everything derived from the old file -- index, CSS, unzipped chapters, layouts, images,
  // covers -- and keeps the reading state (progress, bookmarks, highlights, stats, book settings).
  void dropCacheIfSourceChanged() const;
  const std::string& getCachePath() const;
  // Whether the book has printed page numbers (a page list, see Epub/PageList.h).
  bool hasPageList() const;
  const std::string& getPath() const;
  int64_t getLoanExpiresAt() const { return loanExpiresAt; }
  // Empty unless the encrypted-entry accessor failed to open.
  const std::string& getProtectionError() const { return protectionError; }
  const std::string& getTitle() const;
  const std::string& getAuthor() const;
  const std::string& getLanguage() const;
  // The spine declares page-progression-direction="rtl".
  bool pageProgressionRtl() const;
  std::string getCoverBmpPath(bool cropped = false) const;
  bool generateCoverBmp(bool cropped = false) const;
  std::string getThumbBmpPath() const;
  std::string getThumbBmpPath(int height) const;
  // 2-bit cover thumbnails ("thumb_<h>g.bmp") for boards that paint Home covers in gray.
  // toneStep 0..4 (2 = normal) is baked into the thumbnail and its name, so a new tone makes
  // new thumbnails; toneGammaX100 is its curve.
  static void setGrayThumbs(bool gray, int toneStep = 2, int toneGammaX100 = 100, int ditherMode = 0);
  static bool grayThumbs() { return s_grayThumbs; }
  // Converts a JPEG or PNG on the card into a cover thumbnail with the current gray-cover
  // settings. Removes the thumbnail on failure. Shared with manga covers.
  static bool convertCoverFileToThumb(const std::string& srcPath, const std::string& thumbPath, int targetWidth,
                                      int targetHeight, bool crop);
  // "" (1-bit) or "v<tone step><dither>" (gray, made the way the wallpaper is drawn).
  static const char* grayThumbSuffix() { return s_grayThumbSuffix; }
  bool generateThumbBmp(int height) const;
  // Contain-fit thumbnail: the WHOLE cover scaled to fit inside width x height, so a tile of
  // that size draws it with neither a crop nor a downscale. Distinct cache file
  // (thumb_<w>x<h>.bmp) from the cover-fit thumb_<h>.bmp, which fills its box and overflows
  // it on one axis -- the two are not interchangeable and must not share a name.
  std::string getThumbFitBmpPath(int width, int height) const;
  bool generateThumbFitBmp(int width, int height) const;
  // Forget this session's failed-thumbnail blocklist so a cover that could not be decoded
  // under heap pressure is attempted again. Needed when the user explicitly asks to rebuild
  // covers: without it a rebuild silently skips exactly the books that most need one.
  static void forgetFailedThumbs();
  // True when this thumbnail already failed this session (e.g. an expired loan): skip it.
  static bool thumbGenFailed(const std::string& thumbPath);
  // Locate the cover without building spine, TOC, or reading caches.
  bool generateThumbBmpFromSource(int height);
  uint8_t* readItemContentsToBytes(const std::string& itemHref, size_t* size = nullptr,
                                   bool trailingNullByte = false) const;
  // allowEarlyStop: a short write from `out` is treated as a polite stop (used by
  // header probes that need only the first bytes) rather than a write failure (#2611).
  // outStreamReason (optional) receives the underlying ZipFile::StreamResult cast
  // to uint8_t, so callers can report WHICH stream sub-failure occurred without
  // pulling ZipFile.h into this header. Map via ZipFile::streamResultTag().
  bool readItemContentsToStream(const std::string& itemHref, Print& out, size_t chunkSize, bool allowEarlyStop = false,
                                uint8_t* outStreamReason = nullptr) const;
  // As above, polling shouldCancel(cancelCtx) before each chunk is written; a cancel ends the
  // stream and returns false. Used by the vertical builder's image extraction.
  bool readItemContentsToStream(const std::string& itemHref, Print& out, size_t chunkSize, bool allowEarlyStop,
                                bool (*shouldCancel)(void*), void* cancelCtx) const;
  // Extract an item to a file on SD. On failure the partial file is removed.
  bool extractItemToFile(const std::string& itemHref, const std::string& destPath) const;
  bool getItemSize(const std::string& itemHref, size_t* size) const;
  // The package document's (content.opf) container path.
  bool findPackageDocument(std::string* path) const { return findContentOpfFile(path); }
  BookMetadataCache::SpineEntry getSpineItem(int spineIndex) const;
  BookMetadataCache::TocEntry getTocItem(int tocIndex) const;
  int getSpineItemsCount() const;
  int getTocItemsCount() const;
  int getSpineIndexForTocIndex(int tocIndex) const;
  int getTocIndexForSpineIndex(int spineIndex) const;
  size_t getCumulativeSpineItemSize(int spineIndex) const;
  int getSpineIndexForTextReference() const;

  size_t getBookSize() const;
  float calculateProgress(int currentSpineIndex, float currentSpineRead) const;
  CssParser* getCssParser() const { return cssParser.get(); }
  // matcha-reader's per-chapter stylesheet filter. Our CSS cache does not track rule sources,
  // so every chapter gets every rule.
  CssParser::StylesheetFilter stylesheetFilterFor(const std::string&, const std::string&) const { return {}; }
  int resolveHrefToSpineIndex(const std::string& href) const;
};
