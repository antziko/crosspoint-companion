#include "Epub.h"

#include <BitmapHelpers.h>
#include <FsHelpers.h>
#include <GifImageLayout.h>
#include <GifLimitedWriter.h>
#include <GifToBmpConverter.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>
#include <SdDebugLog.h>
#include <TextBook.h>
#include <Utf8.h>
#include <ZipFile.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string_view>

#include "BookKey.h"
#include "Epub/PageList.h"
#include "Epub/converters/JpegToFramebufferConverter.h"
#include "Epub/converters/PngToFramebufferConverter.h"
#include "Epub/parsers/ContainerParser.h"
#include "Epub/parsers/ContentOpfParser.h"
#include "Epub/parsers/TocNavParser.h"
#include "Epub/parsers/TocNcxParser.h"

Epub::Epub(std::string filepath, const std::string& cacheDir)
    : filepath(std::move(filepath)), textBook(FsHelpers::hasTextBookExtension(this->filepath)) {
  // create a cache key based on the filepath
  cachePath = cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(this->filepath));
}

uint16_t Epub::readPublicationYear() {
  if (textBook) return 0;
  // Heap, not stack: both exceed the small task stack budget (see generateThumbBmpFromSource).
  auto metadata = makeUniqueNoThrow<BookMetadataCache::BookMetadata>();
  auto zip = makeUniqueNoThrow<ZipFile>(filepath);
  if (!metadata || !zip) {
    LOG_ERR("EBP", "OOM: publication year");
    return 0;
  }
  if (!zip->open()) return 0;
  std::string date;
  if (!parseContentOpf(*metadata, /*writeSpineEntries=*/false, /*metadataOnly=*/true, zip.get(), &date)) return 0;
  // First run of four digits: "2021-04-27T…", "2021", "c. 1999". Calibre writes 0101-01-01 for
  // an unknown date, which the range check drops.
  for (size_t i = 0; i + 4 <= date.size(); ++i) {
    if (!isdigit(static_cast<unsigned char>(date[i]))) continue;
    size_t n = 0;
    while (i + n < date.size() && isdigit(static_cast<unsigned char>(date[i + n]))) ++n;
    if (n == 4) {
      const int year = std::atoi(date.substr(i, 4).c_str());
      return (year >= 1000 && year <= 2999) ? static_cast<uint16_t>(year) : 0;
    }
    i += n;
  }
  return 0;
}

bool Epub::findContentOpfFile(std::string* contentOpfFile, ZipFile* sharedZip) const {
  const auto containerPath = "META-INF/container.xml";
  size_t containerSize;

  // Get file size without loading it all into heap. sharedZip lets a caller that
  // already has the archive open reuse it, instead of this reopening the file per read.
  const bool sizeFound = sharedZip ? sharedZip->getInflatedFileSize(containerPath, &containerSize)
                                   : getItemSize(containerPath, &containerSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not find or size META-INF/container.xml");
    return false;
  }

  ContainerParser containerParser(containerSize);

  if (!containerParser.setup()) {
    return false;
  }

  // Stream read (reusing your existing stream logic)
  const bool read = sharedZip ? sharedZip->readFileToStream(containerPath, containerParser, 512)
                              : readItemContentsToStream(containerPath, containerParser, 512);
  if (!read) {
    LOG_ERR("EBP", "Could not read META-INF/container.xml");
    return false;
  }

  // Extract the result
  if (containerParser.fullPath.empty()) {
    LOG_ERR("EBP", "Could not find valid rootfile in container.xml");
    return false;
  }

  *contentOpfFile = std::move(containerParser.fullPath);
  return true;
}

bool Epub::parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, const bool writeSpineEntries,
                           const bool metadataOnly, ZipFile* sharedZip, std::string* outDate,
                           const bool normalizeLookup, bool* noCoverPathFound) {
  std::string contentOpfFilePath;
  if (!findContentOpfFile(&contentOpfFilePath, sharedZip)) {
    LOG_ERR("EBP", "Could not find content.opf in zip");
    return false;
  }

  contentBasePath = contentOpfFilePath.substr(0, contentOpfFilePath.find_last_of('/') + 1);

  LOG_DBG("EBP", "Parsing content.opf: %s", contentOpfFilePath.c_str());

  if (sharedZip && normalizeLookup) sharedZip->restartMemberSearch();
  const auto normalizedPath = normalizeLookup ? FsHelpers::normalisePath(contentOpfFilePath) : std::string();
  const auto& lookupPath = normalizeLookup ? normalizedPath : contentOpfFilePath;
  size_t contentOpfSize;
  const bool sizeFound = sharedZip ? sharedZip->getInflatedFileSize(lookupPath.c_str(), &contentOpfSize)
                                   : getItemSize(contentOpfFilePath, &contentOpfSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not get size of content.opf");
    return false;
  }

  ContentOpfParser opfParser(getCachePath(), getBasePath(), contentOpfSize,
                             writeSpineEntries ? bookMetadataCache.get() : nullptr, metadataOnly);
  if (!opfParser.setup()) {
    LOG_ERR("EBP", "Could not setup content.opf parser");
    return false;
  }

  const bool opfRead = sharedZip ? sharedZip->readFileToStream(lookupPath.c_str(), opfParser, 1024, metadataOnly)
                                 : readItemContentsToStream(contentOpfFilePath, opfParser, 1024, metadataOnly);
  if (!opfRead) {
    LOG_ERR("EBP", "Could not read content.opf");
    return false;
  }

  // Grab data from opfParser into epub. Normalize titles to NFC so NFD (combining
  // mark) text renders correctly — the device fonts have no mark positioning.
  bookMetadata.title = utf8ComposeNfc(opfParser.title);
  bookMetadata.author = opfParser.author;
  bookMetadata.language = opfParser.language;
  bookMetadata.pageProgressionRtl = opfParser.pageProgressionRtl;
  bookMetadata.coverItemHref = opfParser.coverItemHref;
  if (noCoverPathFound) *noCoverPathFound = opfParser.coverItemHref.empty() && opfParser.guideCoverPageHref.empty();
  if (outDate) *outDate = std::move(opfParser.date);

  // Guide-based cover fallback: if no cover found via metadata/properties,
  // try extracting the image reference from the guide's cover page XHTML
  if (bookMetadata.coverItemHref.empty() && !opfParser.guideCoverPageHref.empty()) {
    LOG_DBG("EBP", "No cover from metadata, trying guide cover page: %s", opfParser.guideCoverPageHref.c_str());
    size_t coverPageSize;
    uint8_t* coverPageData = readItemContentsToBytes(opfParser.guideCoverPageHref, &coverPageSize, true);
    if (coverPageData) {
      const std::string coverPageHtml(reinterpret_cast<char*>(coverPageData), coverPageSize);
      free(coverPageData);

      // Determine base path of the cover page for resolving relative image references
      std::string coverPageBase;
      const auto lastSlash = opfParser.guideCoverPageHref.rfind('/');
      if (lastSlash != std::string::npos) {
        coverPageBase = opfParser.guideCoverPageHref.substr(0, lastSlash + 1);
      }

      // Search for image references: xlink:href="..." (SVG) and src="..." (img)
      std::string imageRef;
      for (const char* pattern : {"xlink:href=\"", "src=\""}) {
        auto pos = coverPageHtml.find(pattern);
        while (pos != std::string::npos) {
          pos += strlen(pattern);
          const auto endPos = coverPageHtml.find('"', pos);
          if (endPos != std::string::npos) {
            const auto ref = std::string_view{coverPageHtml}.substr(pos, endPos - pos);
            // Cover BMP generation supports JPG/PNG/GIF. Skip unsupported wrappers so a later
            // supported raster image can still be selected.
            if (FsHelpers::hasPngExtension(ref) || FsHelpers::hasJpgExtension(ref) || FsHelpers::hasGifExtension(ref)) {
              imageRef = ref;
              break;
            }
          }
          pos = coverPageHtml.find(pattern, pos);
        }
        if (!imageRef.empty()) break;
      }

      if (!imageRef.empty()) {
        bookMetadata.coverItemHref = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(coverPageBase + imageRef));
        LOG_DBG("EBP", "Found cover image from guide: %s", bookMetadata.coverItemHref.c_str());
      }
    }
  }

  bookMetadata.textReferenceHref = opfParser.textReferenceHref;

  if (!opfParser.tocNcxPath.empty()) {
    tocNcxItem = opfParser.tocNcxPath;
  }

  if (!opfParser.tocNavPath.empty()) {
    tocNavItem = opfParser.tocNavPath;
  }

  if (!opfParser.cssFiles.empty()) {
    cssFiles = opfParser.cssFiles;
  }

  LOG_DBG("EBP", "Successfully parsed content.opf");
  return true;
}

namespace {
// Marker left in the cache dir when a build could not read the book's TOC.
constexpr char TOC_RETRY_FILE[] = "/toc.retry";
// Marker for a protected book whose empty TOC was rechecked once.
constexpr char TOC_CHECKED_FILE[] = "/toc.checked";
}  // namespace

bool Epub::hasPageList() const {
  if (pageListState < 0) pageListState = PageList::exists(getCachePath()) ? 1 : 0;
  return pageListState == 1;
}

bool Epub::parseTocNcxFile(bool* readFailed, ZipFile* sharedZip) const {
  // the ncx file should have been specified in the content.opf file
  if (tocNcxItem.empty()) {
    LOG_DBG("EBP", "No ncx file specified");
    return false;
  }

  LOG_DBG("EBP", "Parsing toc ncx file: %s", tocNcxItem.c_str());

  size_t ncxSize;
  if (sharedZip) sharedZip->restartMemberSearch();
  const auto path = sharedZip ? FsHelpers::normalisePath(tocNcxItem) : std::string();
  const bool sizeFound =
      sharedZip ? sharedZip->getInflatedFileSize(path.c_str(), &ncxSize) : getItemSize(tocNcxItem, &ncxSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not get size of toc ncx file");
    return false;
  }

  TocNcxParser ncxParser(contentBasePath, ncxSize, bookMetadataCache.get());

  if (!ncxParser.setup()) {
    LOG_ERR("EBP", "Could not setup toc ncx parser");
    return false;
  }

  // Stream the decompressed NCX straight into the parser instead of round-tripping
  // through a temp file on the SD card (decompress -> write -> reopen -> reread -> delete).
  const bool read = sharedZip ? sharedZip->readFileToStream(path.c_str(), ncxParser, 1024)
                              : readItemContentsToStream(tocNcxItem, ncxParser, 1024);
  if (!read) {
    LOG_ERR("EBP", "Could not read toc ncx file");
    *readFailed = true;
    return false;
  }

  LOG_DBG("EBP", "Parsed TOC items");
  return true;
}

bool Epub::parseTocNavFile(bool* readFailed, ZipFile* sharedZip) const {
  // the nav file should have been specified in the content.opf file (EPUB 3)
  if (tocNavItem.empty()) {
    LOG_DBG("EBP", "No nav file specified");
    return false;
  }

  LOG_DBG("EBP", "Parsing toc nav file: %s", tocNavItem.c_str());

  size_t navSize;
  if (sharedZip) sharedZip->restartMemberSearch();
  const auto path = sharedZip ? FsHelpers::normalisePath(tocNavItem) : std::string();
  const bool sizeFound =
      sharedZip ? sharedZip->getInflatedFileSize(path.c_str(), &navSize) : getItemSize(tocNavItem, &navSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not get size of toc nav file");
    return false;
  }

  // Note: We can't use `contentBasePath` here as the nav file may be in a different folder to the content.opf
  // and the HTMLX nav file will have hrefs relative to itself
  const std::string navContentBasePath = tocNavItem.substr(0, tocNavItem.find_last_of('/') + 1);
  TocNavParser navParser(navContentBasePath, navSize, bookMetadataCache.get());

  if (!navParser.setup()) {
    LOG_ERR("EBP", "Could not setup toc nav parser");
    return false;
  }

  // Stream the decompressed nav document straight into the parser instead of round-tripping
  // through a temp file on the SD card (decompress -> write -> reopen -> reread -> delete).
  const bool read = sharedZip ? sharedZip->readFileToStream(path.c_str(), navParser, 1024)
                              : readItemContentsToStream(tocNavItem, navParser, 1024);
  if (!read) {
    LOG_ERR("EBP", "Could not read toc nav file");
    *readFailed = true;
    return false;
  }

  LOG_DBG("EBP", "Parsed TOC nav items");
  return true;
}

void Epub::discoverCssFilesFromZip(ZipFile* sharedZip) {
  const std::string& opfDir = contentBasePath;
  ZipFile localZip(filepath);
  auto& zf = sharedZip ? *sharedZip : localZip;

  if (!zf.enumerateFilePaths([&](std::string_view filePath) {
        if (!opfDir.empty() && filePath.find(opfDir) != 0) {
          return;
        }

        if (!FsHelpers::hasCssExtension(filePath)) {
          return;
        }

        if (std::find(cssFiles.begin(), cssFiles.end(), filePath) != cssFiles.end()) {
          return;
        }

        LOG_DBG("EBP", "Discovered CSS file via ZIP enumeration: %.*s", (int)filePath.size(), filePath.data());
        cssFiles.push_back(std::string{filePath});
      })) {
    LOG_ERR("EBP", "Failed to enumerate ZIP file paths for CSS discovery");
  }
}

bool Epub::parseCssFiles() const {
  // Maximum CSS file size we'll attempt to parse (uncompressed)
  // Larger files risk memory exhaustion on ESP32
  constexpr size_t MAX_CSS_FILE_SIZE = 128 * 1024;  // 128KB
  // Minimum heap required before attempting CSS parsing.
  //
  // This was 64 KB, which is more than the device usually HAS: a book opened at 63,492 free
  // (largest block 45,044 — heap that is objectively plentiful) had its only stylesheet skipped
  // and rendered with rules=0, and because the empty result was then cached, permanently.
  // The number was never a measurement of what the parse costs. CssParser budgets itself to
  // CSS_CACHE_BYTE_BUDGET (12 KB), bails per-rule via processRuleBlockWithStyle when the store
  // cannot grow, and has its own MIN_FREE_HEAP_FOR_CSS (4 KB) hard floor — three graceful
  // degradations that this all-or-nothing gate pre-empted. It only needs to cover the temp
  // extract plus the first rules; below that the inner guards do a better job.
  constexpr size_t MIN_HEAP_FOR_CSS_PARSING = 24 * 1024;  // 24KB

  if (cssFiles.empty()) {
    LOG_DBG("EBP", "No CSS files to parse, but CssParser created for inline styles");
  }

  LOG_DBG("EBP", "CSS files to parse: %zu", cssFiles.size());

  // See if we have a cached version of the CSS rules
  if (cssParser->hasCache()) {
    LOG_DBG("EBP", "CSS cache exists, skipping parseCssFiles");
    // A cache written by an earlier, unluckier run is reused verbatim and never re-parsed, so
    // its existence is itself diagnostic — record it alongside how many files it was built from.
    SdDebugLog::log("CSS", "cache hit, skipping parse (files=%u)", (unsigned)cssFiles.size());
    return false;
  }

  // No cache yet - parse CSS files. Trace heap to SD: a CSS-heavy book on the X3
  // (no serial) can exhaust the heap mid-parse and abort in the rule store — the
  // per-file snapshot below shows the depletion leading up to it.
  SdDebugLog::setEnabled(true);

  // Some converters emit one byte-identical stylesheet per chapter (100+ .css
  // entries), and each parse costs a zip locate plus an SD extract round-trip.
  // Map every CSS path to its central-directory (CRC32, compressed size) in a
  // single scan and parse only the first of each identical pair. Rules merge
  // into one global set, so dropping exact duplicates cannot lose styles. A
  // path that never matches a directory entry keeps key 0 and always parses.
  std::vector<uint64_t> dedupKeys(cssFiles.size(), 0);
  if (cssFiles.size() > 1) {
    std::unordered_map<std::string, size_t> pathToIndex;
    pathToIndex.reserve(cssFiles.size());
    for (size_t i = 0; i < cssFiles.size(); i++) {
      pathToIndex.emplace(FsHelpers::normalisePath(cssFiles[i]), i);
    }
    ZipFile(filepath).enumerateFileEntries([&](std::string_view entryPath, uint32_t crc32, uint32_t compressedSize) {
      if (!FsHelpers::hasCssExtension(entryPath)) {
        return;
      }
      const auto it = pathToIndex.find(std::string{entryPath});
      if (it != pathToIndex.end()) {
        dedupKeys[it->second] = (static_cast<uint64_t>(crc32) << 32) | compressedSize;
      }
    });
  }
  std::vector<uint64_t> seenKeys;
  seenKeys.reserve(cssFiles.size());
  size_t skippedDuplicates = 0;
  // A stylesheet dropped for want of heap, size or I/O — as opposed to one parsed to few rules.
  // The difference decides whether the result is worth caching: a transient shortage must not
  // be frozen into a permanently unstyled book.
  bool resourceSkip = false;

  // No cache yet - parse CSS files
  for (size_t cssIndex = 0; cssIndex < cssFiles.size(); cssIndex++) {
    const auto& cssPath = cssFiles[cssIndex];
    const uint64_t dedupKey = dedupKeys[cssIndex];
    if (dedupKey != 0) {
      if (std::find(seenKeys.begin(), seenKeys.end(), dedupKey) != seenKeys.end()) {
        skippedDuplicates++;
        continue;
      }
      seenKeys.push_back(dedupKey);
    }
    LOG_DBG("EBP", "Parsing CSS file: %s", cssPath.c_str());

    // Check heap before parsing - CSS parsing allocates heavily
    const uint32_t freeHeap = ESP.getFreeHeap();
    SdDebugLog::log("CSS", "parse file=%s free=%u largest=%u", cssPath.c_str(), (unsigned)freeHeap,
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (freeHeap < MIN_HEAP_FOR_CSS_PARSING) {
      LOG_ERR("EBP", "Insufficient heap for CSS parsing (%u bytes free, need %zu), skipping: %s", freeHeap,
              MIN_HEAP_FOR_CSS_PARSING, cssPath.c_str());
      resourceSkip = true;
      continue;
    }

    // Check CSS file size before decompressing - skip files that are too large
    size_t cssFileSize = 0;
    if (getItemSize(cssPath, &cssFileSize)) {
      if (cssFileSize > MAX_CSS_FILE_SIZE) {
        LOG_ERR("EBP", "CSS file too large (%zu bytes > %zu max), skipping: %s", cssFileSize, MAX_CSS_FILE_SIZE,
                cssPath.c_str());
        resourceSkip = true;
        continue;
      }
    }

    // Extract CSS file to temp location
    const auto tmpCssPath = getCachePath() + "/.tmp.css";
    HalFile tempCssFile;
    if (!Storage.openFileForWrite("EBP", tmpCssPath, tempCssFile)) {
      LOG_ERR("EBP", "Could not create temp CSS file");
      resourceSkip = true;
      continue;
    }
    if (!readItemContentsToStream(cssPath, tempCssFile, 1024)) {
      LOG_ERR("EBP", "Could not read CSS file: %s", cssPath.c_str());
      // Explicitly close() file before calling Storage.remove()
      tempCssFile.close();
      Storage.remove(tmpCssPath.c_str());
      resourceSkip = true;
      continue;
    }
    // Explicitly close() file before reopening for reading
    tempCssFile.close();

    // Parse the CSS file
    if (!Storage.openFileForRead("EBP", tmpCssPath, tempCssFile)) {
      LOG_ERR("EBP", "Could not open temp CSS file for reading");
      Storage.remove(tmpCssPath.c_str());
      resourceSkip = true;
      continue;
    }
    const size_t cssDirEnd = cssPath.find_last_of('/');
    const std::string_view cssDir =
        cssDirEnd == std::string::npos ? std::string_view{} : std::string_view(cssPath).substr(0, cssDirEnd + 1);
    cssParser->loadFromStream(tempCssFile, cssDir);
    // Explicitly close() file before calling Storage.remove()
    tempCssFile.close();
    Storage.remove(tmpCssPath.c_str());
  }

  // Caching nothing is better than caching a nothing. hasCache() is the only test that decides
  // whether a stylesheet is ever parsed again, so an empty cache written after a resource skip
  // makes a transient shortage permanent — the book stays unstyled through every reopen and
  // every re-pagination. Leaving no cache costs a re-parse per open until one succeeds.
  if (resourceSkip && cssParser->ruleCount() == 0) {
    SdDebugLog::log("CSS", "not cached: every stylesheet skipped (files=%u) - will retry on next open",
                    (unsigned)cssFiles.size());
    LOG_ERR("EBP", "No CSS rules parsed and stylesheets were skipped - not caching");
    cssParser->clear();
    return false;
  }

  // Families the book does not embed select nothing: their rules would only cost heap.
  cssParser->dropUnembeddedFamilies();
  if (!cssParser->saveFontFaces()) {
    LOG_ERR("EBP", "Failed to save @font-face rules");
  }

  // Save to cache for next time
  if (!cssParser->saveToCache()) {
    LOG_ERR("EBP", "Failed to save CSS rules to cache");
    cssParser->clear();
    return false;
  }

  LOG_DBG("EBP", "Loaded %zu CSS style rules from %zu files (%zu identical duplicates skipped)", cssParser->ruleCount(),
          cssFiles.size(), skippedDuplicates);
  cssParser->clear();
  return true;
}

bool Epub::rebuildCssCache() {
  if (!cssParser || !bookMetadataCache) {
    LOG_ERR("EBP", "rebuildCssCache() before a successful load()");
    return false;
  }
  if (textBook) return true;  // generated parts carry no stylesheets

  cssParser->clear();
  cssParser->deleteCache();

  BookMetadataCache::BookMetadata cachedMetadata = bookMetadataCache->coreMetadata;
  if (!parseContentOpf(cachedMetadata, /*writeSpineEntries=*/false)) {
    LOG_ERR("EBP", "Could not parse content.opf from cached bookMetadata for CSS files");
    // continue anyway - book will work without CSS and we'll still load any inline style CSS
  } else {
    discoverCssFilesFromZip();
  }

  // Hand the spine/TOC map back for the duration of the parse: building the rule store is the
  // heap peak of the whole session, and the map is reloaded from the same cache file right after.
  bookMetadataCache.reset();
  const bool cssCached = parseCssFiles();
  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (!bookMetadataCache) {
    LOG_ERR("EBP", "OOM: BookMetadataCache after CSS rebuild");
    return false;
  }
  if (!bookMetadataCache->load()) {
    LOG_ERR("EBP", "Failed to reload cache after CSS rebuild");
    return false;
  }

  // Only when a new stylesheet actually landed. If the parse produced nothing cacheable the
  // rules are unchanged, so discarding the pagination would re-flow every chapter to exactly
  // the same result — on every open, since without a cache this path runs again next time.
  if (cssCached) {
    Storage.removeDir((cachePath + "/sections").c_str());
    Storage.removeDir((cachePath + "/vsections").c_str());  // vertical layouts, same rules
  }
  return true;
}

// load in the meta data for the epub file
// Opens the optional encrypted-entry accessor. A null result without an error
// means normal ZIP reads should be used. A hard error refuses the open with a
// user-presentable reason.
bool Epub::openProtection() {
  std::string err;
  decryptor = freeink::content::openProtectedBook(filepath, err);
  if (!err.empty()) {
    LOG_ERR("EBP", "protected content unavailable: %s", err.c_str());
    protectionError = err;
    return false;
  }
  if (decryptor) {
    LOG_DBG("EBP", "protected content; on-read access path open");
    if (!bookkey::readExpiry(filepath, &loanExpiresAt)) loanExpiresAt = 0;
  }
  return true;
}

bool Epub::load(const bool buildIfMissing, const bool skipLoadingCss) {
  LOG_DBG("EBP", "Loading ePub: %s", filepath.c_str());

  // Initialize spine/TOC cache
  bookMetadataCache.reset(new BookMetadataCache(cachePath));
  // Always create CssParser - needed for inline style parsing even without CSS files
  cssParser.reset(new CssParser(cachePath));

  if (textBook) return loadTextBook(buildIfMissing);
  if (!openProtection()) return false;
  // Only a real open: a metadata-only load must not empty the cache it was asked to read.
  if (buildIfMissing) dropCacheIfSourceChanged();

  // The last build could not read the TOC; drop its index so this open retries.
  if (buildIfMissing && Storage.exists((cachePath + TOC_RETRY_FILE).c_str())) {
    LOG_DBG("EBP", "Rebuilding book index: TOC was unreadable last time");
    Storage.remove((cachePath + "/book.bin").c_str());
    Storage.remove((cachePath + TOC_RETRY_FILE).c_str());
  }

  // Try to load existing cache first
  bool cacheLoaded = bookMetadataCache->load();
  // A protected book indexed with no chapters may predate a TOC that failed to
  // decrypt; rebuild once. The marker stops a repeat for a book that has none.
  if (cacheLoaded && buildIfMissing && decryptor && bookMetadataCache->getTocCount() == 0 &&
      !Storage.exists((cachePath + TOC_CHECKED_FILE).c_str())) {
    LOG_DBG("EBP", "Rebuilding book index: protected book cached without a TOC");
    bookMetadataCache.reset(new BookMetadataCache(cachePath));  // closes book.bin
    Storage.remove((cachePath + "/book.bin").c_str());
    HalFile marker;
    Storage.openFileForWrite("EBP", cachePath + TOC_CHECKED_FILE, marker);
    cacheLoaded = false;
  }
  if (cacheLoaded) {
    if (!skipLoadingCss) {
      // Rebuild CSS cache when missing or when cache version changed (loadFromCache removes stale file)
      if (!cssParser->hasCache() || !cssParser->loadFromCache()) {
        LOG_DBG("EBP", "CSS rules cache missing or stale, attempting to parse CSS files");
        if (!rebuildCssCache()) {
          return false;
        }
      }
    }
    // Release the resolved CSS rule map: it is only needed transiently while building
    // section caches, and createSectionFile reloads it from cache on demand then clears it after
    // each build. Holding it resident pins tens of KB (and its scattered rule-deque nodes cap the
    // largest free block) for the whole reading session (more on warm resume into an already-cached
    // chapter, where createSectionFile never runs to clear it).
    cssParser->clear();
    LOG_DBG("EBP", "Loaded ePub: %s", filepath.c_str());
    return true;
  }

  // If we didn't load from cache above and we aren't allowed to build, fail now
  if (!buildIfMissing) {
    return false;
  }

  // Cache doesn't exist or is invalid, build it
  LOG_DBG("EBP", "Cache not found, building spine/TOC cache");
  setupCacheDir();

  const uint32_t indexingStart = millis();

  // Begin building cache - stream entries to disk immediately
  if (!bookMetadataCache->beginWrite()) {
    LOG_ERR("EBP", "Could not begin writing cache");
    return false;
  }

  // Keep size lookups and reads on the same open archive. Protected
  // entries still go through the content decryptor.
  ZipFile zip(filepath);
  ZipFile* sharedZip = !decryptor && zip.open() ? &zip : nullptr;

  // OPF Pass
  const uint32_t opfStart = millis();
  BookMetadataCache::BookMetadata bookMetadata;
  if (!bookMetadataCache->beginContentOpfPass()) {
    LOG_ERR("EBP", "Could not begin writing content.opf pass");
    return false;
  }
  if (!parseContentOpf(bookMetadata, true, false, sharedZip, nullptr, /*normalizeLookup=*/sharedZip != nullptr)) {
    LOG_ERR("EBP", "Could not parse content.opf");
    return false;
  }
  discoverCssFilesFromZip(sharedZip);
  if (!bookMetadataCache->endContentOpfPass()) {
    LOG_ERR("EBP", "Could not end writing content.opf pass");
    return false;
  }
  LOG_DBG("EBP", "OPF pass completed in %lu ms", millis() - opfStart);

  // TOC Pass - try EPUB 3 nav first, fall back to NCX
  const uint32_t tocStart = millis();
  if (!bookMetadataCache->beginTocPass()) {
    LOG_ERR("EBP", "Could not begin writing toc pass");
    return false;
  }

  bool tocParsed = false;
  bool tocReadFailed = false;

  // Try EPUB 3 nav document first (preferred)
  if (!tocNavItem.empty()) {
    LOG_DBG("EBP", "Attempting to parse EPUB 3 nav document");
    tocParsed = parseTocNavFile(&tocReadFailed, sharedZip);
  }

  // Fall back to NCX if nav parsing failed or wasn't available
  if (!tocParsed && !tocNcxItem.empty()) {
    LOG_DBG("EBP", "Falling back to NCX TOC");
    tocParsed = parseTocNcxFile(&tocReadFailed, sharedZip);
  }

  if (!tocParsed) {
    LOG_ERR("EBP", "Warning: Could not parse any TOC format");
    // Continue anyway - book will work without TOC
  }

  if (!bookMetadataCache->endTocPass()) {
    LOG_ERR("EBP", "Could not end writing toc pass");
    return false;
  }
  if (sharedZip) zip.close();
  LOG_DBG("EBP", "TOC pass completed in %lu ms", millis() - tocStart);

  // Close the cache files
  if (!bookMetadataCache->endWrite()) {
    LOG_ERR("EBP", "Could not end writing cache");
    return false;
  }

  // Build final book.bin
  const uint32_t buildStart = millis();
  if (!bookMetadataCache->buildBookBin(filepath, bookMetadata)) {
    LOG_ERR("EBP", "Could not update mappings and sizes");
    return false;
  }
  LOG_DBG("EBP", "buildBookBin completed in %lu ms", millis() - buildStart);
  LOG_DBG("EBP", "Total indexing completed in %lu ms", millis() - indexingStart);

  if (!bookMetadataCache->cleanupTmpFiles()) {
    LOG_DBG("EBP", "Could not cleanup tmp files - ignoring");
  }

  if (!skipLoadingCss) {
    // Parse CSS before reloading book.bin to leave more heap for CSS rule-table growth.
    bookMetadataCache.reset();
    parseCssFiles();
    Storage.removeDir((cachePath + "/sections").c_str());
    Storage.removeDir((cachePath + "/vsections").c_str());  // vertical layouts, same rules
  }

  // Reload the cache from disk so it's in the correct state
  bookMetadataCache.reset(new BookMetadataCache(cachePath));
  if (!bookMetadataCache->load()) {
    LOG_ERR("EBP", "Failed to reload cache after writing");
    return false;
  }

  // A TOC that exists but could not be read is a transient failure; keep this
  // session's index (book.bin stays open while loaded) and mark it for a
  // rebuild on the next open rather than serving an empty chapter list for good.
  if (!tocParsed && tocReadFailed) {
    LOG_ERR("EBP", "TOC unreadable - book index will be rebuilt on next open");
    HalFile marker;
    Storage.openFileForWrite("EBP", cachePath + TOC_RETRY_FILE, marker);
  }

  LOG_DBG("EBP", "Loaded ePub: %s", filepath.c_str());
  return true;
}

bool Epub::clearCache() const {
  if (!Storage.exists(cachePath.c_str())) {
    LOG_DBG("EPB", "Cache does not exist, no action needed");
    return true;
  }

  if (!Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("EPB", "Failed to clear cache");
    return false;
  }

  LOG_DBG("EPB", "Cache cleared successfully");
  return true;
}

void Epub::setupCacheDir() const {
  if (Storage.exists(cachePath.c_str())) {
    return;
  }

  Storage.mkdir(cachePath.c_str());
}

const std::string& Epub::getCachePath() const { return cachePath; }

const std::string& Epub::getPath() const { return filepath; }

const std::string& Epub::getTitle() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return blank;
  }

  return bookMetadataCache->coreMetadata.title;
}

const std::string& Epub::getAuthor() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return blank;
  }

  return bookMetadataCache->coreMetadata.author;
}

bool Epub::pageProgressionRtl() const {
  return bookMetadataCache && bookMetadataCache->isLoaded() && bookMetadataCache->coreMetadata.pageProgressionRtl;
}

const std::string& Epub::getLanguage() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return blank;
  }

  return bookMetadataCache->coreMetadata.language;
}

std::string Epub::getCoverBmpPath(bool cropped) const {
  const auto coverFileName = std::string("cover") + (cropped ? "_crop" : "");
  return cachePath + "/" + coverFileName + ".bmp";
}

namespace {
// GIF covers convert from a temporary copy on SD, like the JPG/PNG ones; one at a time, since
// every caller shares the .cover.gif path.
StaticSemaphore_t gifGenerationMutexStorage;
const SemaphoreHandle_t gifGenerationMutex = xSemaphoreCreateMutexStatic(&gifGenerationMutexStorage);

void removeGifTemporaryFile(const std::string& path) {
  if (!Storage.remove(path.c_str()) && Storage.exists(path.c_str())) {
    LOG_ERR("EBP", "Failed to remove GIF temporary file: %s", path.c_str());
  }
}

bool extractGifCover(const Epub& epub, const std::string& href, const std::string& path) {
  HalFile file;
  if (!Storage.openFileForWrite("EBP", path, file)) {
    LOG_ERR("EBP", "Failed to create GIF extraction file: %s", path.c_str());
    return false;
  }
  GifLimitedWriter limited(file, GifCommon::MAX_FILE_BYTES);
  bool success = epub.readItemContentsToStream(href, limited, 1024);
  success = file.close() && success;
  if (!success) {
    LOG_ERR("EBP", "GIF extraction failed, exceeded byte limit, or could not close: %s", path.c_str());
    removeGifTemporaryFile(path);
  }
  return success;
}

// thumbWidth/thumbHeight > 0 make a 1-bit thumbnail; otherwise a full cover, cropped or fitted.
bool generateGifBmp(const Epub& epub, const std::string& href, const std::string& bmpPath, const bool cropped,
                    const int thumbWidth = 0, const int thumbHeight = 0) {
  if (!gifGenerationMutex || xSemaphoreTake(gifGenerationMutex, portMAX_DELAY) != pdTRUE) {
    LOG_ERR("EBP", "Failed to lock GIF cache generation");
    return false;
  }
  struct Unlock {
    ~Unlock() { xSemaphoreGive(gifGenerationMutex); }
  } unlock;
  // Another caller may have completed this cache while we waited.
  if (Storage.exists(bmpPath.c_str())) return true;

  const auto gifTempPath = epub.getCachePath() + "/.cover.gif";
  const auto bmpTempPath = bmpPath + ".tmp";
  if (!extractGifCover(epub, href, gifTempPath)) return false;

  HalFile gifFile;
  if (!Storage.openFileForRead("EBP", gifTempPath, gifFile)) {
    LOG_ERR("EBP", "Failed to open extracted GIF: %s", gifTempPath.c_str());
    removeGifTemporaryFile(gifTempPath);
    return false;
  }
  HalFile bmpFile;
  if (!Storage.openFileForWrite("EBP", bmpTempPath, bmpFile)) {
    LOG_ERR("EBP", "Failed to create GIF BMP: %s", bmpPath.c_str());
    gifFile.close();
    removeGifTemporaryFile(gifTempPath);
    removeGifTemporaryFile(bmpTempPath);
    return false;
  }

  bool success = thumbHeight > 0
                     ? GifToBmpConverter::gifFileTo1BitBmpStreamWithSize(gifFile, bmpFile, thumbWidth, thumbHeight)
                     : GifToBmpConverter::gifFileToBmpStream(gifFile, bmpFile, cropped);
  const bool sourceClosed = gifFile.close();
  const bool outputClosed = bmpFile.close();
  success = success && sourceClosed && outputClosed;
  removeGifTemporaryFile(gifTempPath);
  if (success && !Storage.rename(bmpTempPath.c_str(), bmpPath.c_str())) {
    LOG_ERR("EBP", "Failed to publish GIF BMP: %s", bmpPath.c_str());
    success = false;
  }
  if (!success) removeGifTemporaryFile(bmpTempPath);
  return success;
}
}  // namespace

bool Epub::generateCoverBmp(bool cropped) const {
  // Already generated, return true
  if (Storage.exists(getCoverBmpPath(cropped).c_str())) {
    return true;
  }

  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "Cannot generate cover BMP, cache not loaded");
    return false;
  }

  const auto coverImageHref = bookMetadataCache->coreMetadata.coverItemHref;
  if (coverImageHref.empty()) {
    LOG_ERR("EBP", "No known cover image");
    return false;
  }

  if (FsHelpers::hasJpgExtension(coverImageHref)) {
    LOG_DBG("EBP", "Generating BMP from JPG cover image (%s mode)", cropped ? "cropped" : "fit");
    const auto coverJpgTempPath = getCachePath() + "/.cover.jpg";

    HalFile coverJpg;
    if (!Storage.openFileForWrite("EBP", coverJpgTempPath, coverJpg)) {
      return false;
    }
    // DIAG (latent, mirrors generateThumbBmp): this path has no FrameBufferLoan,
    // so its inflate window and JPEGDEC alloc still ride the fragmented normal
    // heap. Not observed failing yet; trace the otherwise-discarded extraction
    // result so a sleep-cover failure is attributable from opds_debug.txt.
    uint8_t extractReason = 0;
    const bool extractOk = readItemContentsToStream(coverImageHref, coverJpg, 1024, false, &extractReason);
    SdDebugLog::log("EBP", "cover jpg extract %s reason=%s free=%u largest=%u", extractOk ? "ok" : "FAIL",
                    ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(extractReason)),
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() file before reopening for reading
    coverJpg.close();

    if (!Storage.openFileForRead("EBP", coverJpgTempPath, coverJpg)) {
      return false;
    }

    HalFile coverBmp;
    if (!Storage.openFileForWrite("EBP", getCoverBmpPath(cropped), coverBmp)) {
      return false;
    }
    const bool success = JpegToBmpConverter::jpegFileToBmpStream(coverJpg, coverBmp, cropped);
    // Explicitly close() files before calling Storage.remove()
    coverJpg.close();
    coverBmp.close();
    Storage.remove(coverJpgTempPath.c_str());

    if (!success) {
      LOG_ERR("EBP", "Failed to generate BMP from cover image");
      Storage.remove(getCoverBmpPath(cropped).c_str());
    }
    LOG_DBG("EBP", "Generated BMP from JPG cover image, success: %s", success ? "yes" : "no");
    return success;
  }

  if (FsHelpers::hasPngExtension(coverImageHref)) {
    LOG_DBG("EBP", "Generating BMP from PNG cover image (%s mode)", cropped ? "cropped" : "fit");
    const auto coverPngTempPath = getCachePath() + "/.cover.png";

    HalFile coverPng;
    if (!Storage.openFileForWrite("EBP", coverPngTempPath, coverPng)) {
      return false;
    }
    // DIAG: see note in the JPG branch above. Same discarded return value; trace
    // the PNG sleep-cover extraction result + reason + heap.
    uint8_t extractReason = 0;
    const bool extractOk = readItemContentsToStream(coverImageHref, coverPng, 1024, false, &extractReason);
    SdDebugLog::log("EBP", "cover png extract %s reason=%s free=%u largest=%u", extractOk ? "ok" : "FAIL",
                    ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(extractReason)),
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() file before reopening for reading
    coverPng.close();

    if (!Storage.openFileForRead("EBP", coverPngTempPath, coverPng)) {
      return false;
    }

    HalFile coverBmp;
    if (!Storage.openFileForWrite("EBP", getCoverBmpPath(cropped), coverBmp)) {
      return false;
    }
    const bool success = PngToBmpConverter::pngFileToBmpStream(coverPng, coverBmp, cropped);
    // Explicitly close() files before calling Storage.remove()
    coverPng.close();
    coverBmp.close();
    Storage.remove(coverPngTempPath.c_str());

    if (!success) {
      LOG_ERR("EBP", "Failed to generate BMP from PNG cover image");
      Storage.remove(getCoverBmpPath(cropped).c_str());
    }
    LOG_DBG("EBP", "Generated BMP from PNG cover image, success: %s", success ? "yes" : "no");
    return success;
  }

  if (FsHelpers::hasGifExtension(coverImageHref)) {
    return generateGifBmp(*this, coverImageHref, getCoverBmpPath(cropped), cropped);
  }

  if (textBook && FsHelpers::hasBmpExtension(coverImageHref)) {
    // A companion .bmp is already in the display format: copy it as-is.
    HalFile coverBmp;
    if (!Storage.openFileForWrite("EBP", getCoverBmpPath(cropped), coverBmp)) return false;
    const bool copied = readItemContentsToStream(coverImageHref, coverBmp, 1024);
    coverBmp.close();
    if (!copied) Storage.remove(getCoverBmpPath(cropped).c_str());
    return copied;
  }

  LOG_ERR("EBP", "Cover image is not a supported format, skipping");
  return false;
}

bool Epub::s_grayThumbs = false;
char Epub::s_grayThumbSuffix[8] = "";
int Epub::s_grayThumbGammaX100 = 100;
int Epub::s_grayThumbDither = 0;

void Epub::setGrayThumbs(const bool gray, const int toneStep, const int toneGammaX100, const int ditherMode) {
  s_grayThumbs = gray;
  s_grayThumbGammaX100 = gray ? toneGammaX100 : 100;
  s_grayThumbDither = ditherMode;
  if (!gray) {
    s_grayThumbSuffix[0] = '\0';
  } else {
    snprintf(s_grayThumbSuffix, sizeof(s_grayThumbSuffix), "v%d%d", toneStep, ditherMode);
  }
}

std::string Epub::getThumbBmpPath() const { return cachePath + "/thumb_[HEIGHT].bmp"; }
std::string Epub::getThumbBmpPath(int height) const {
  return cachePath + "/thumb_" + std::to_string(height) + s_grayThumbSuffix + ".bmp";
}

std::string Epub::getThumbFitBmpPath(const int width, const int height) const {
  return cachePath + "/thumb_" + std::to_string(width) + "x" + std::to_string(height) + s_grayThumbSuffix + ".bmp";
}

// Thumb paths that failed to generate this session (e.g. cover too large to decode
// in the currently-available heap). Cover-thumb generation inflates + decodes the
// full cover JPEG/PNG — heavy and heap-hungry — and the home screen re-attempts it
// on every visit. Without this, a book whose cover can't be decoded churns the heap
// (and fragments it) on every home render. Session-only: cleared on reboot, so a
// fresh-heap boot retries once. Not persisted to SD (avoids locking out a cover that
// only failed transiently under fragmentation).
static std::set<std::string> s_failedThumbGen;

// Historical thumbnail shape: a height*0.6 x height box, filled (crop=true) so the file
// overflows the box on whichever axis the cover is longer. getThumbBmpPath keys it by height.
static int coverFitThumbWidth(const int height) { return static_cast<int>(height * 0.6f); }

void Epub::forgetFailedThumbs() { s_failedThumbGen.clear(); }
bool Epub::thumbGenFailed(const std::string& thumbPath) { return s_failedThumbGen.count(thumbPath) != 0; }

bool Epub::generateThumbBmp(int height) const {
  // Already generated, return true
  if (Storage.exists(getThumbBmpPath(height).c_str())) {
    return true;
  }

  // Already failed this session — don't re-run the heavy decode and churn the heap.
  if (s_failedThumbGen.count(getThumbBmpPath(height)) != 0) {
    return false;
  }

  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "Cannot generate thumb BMP, cache not loaded");
    return false;
  }

  return generateThumbBmpForCover(getThumbBmpPath(height), coverFitThumbWidth(height), height, /*crop=*/true,
                                  bookMetadataCache->coreMetadata.coverItemHref);
}

bool Epub::generateThumbFitBmp(const int width, const int height) const {
  const std::string thumbPath = getThumbFitBmpPath(width, height);
  if (Storage.exists(thumbPath.c_str())) {
    return true;
  }
  if (s_failedThumbGen.count(thumbPath) != 0) {
    return false;
  }
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "Cannot generate fit thumb BMP, cache not loaded");
    return false;
  }
  return generateThumbBmpForCover(thumbPath, width, height, /*crop=*/false,
                                  bookMetadataCache->coreMetadata.coverItemHref);
}

bool Epub::generateThumbBmpFromSource(int height) {
  if (Storage.exists(getThumbBmpPath(height).c_str())) return true;
  if (s_failedThumbGen.count(getThumbBmpPath(height)) != 0) return false;
  if (textBook) {
    const std::string cover = findCompanionCover();
    if (cover.empty()) return false;
    setupCacheDir();
    return generateThumbBmpForCover(getThumbBmpPath(height), coverFitThumbWidth(height), height, /*crop=*/true,
                                    cover.substr(1));
  }
  // Parser input and metadata outlive parsing but exceed the small task stack budget.
  auto metadata = makeUniqueNoThrow<BookMetadataCache::BookMetadata>();
  auto zip = makeUniqueNoThrow<ZipFile>(filepath);
  if (!metadata || !zip) {
    LOG_ERR("EBP", "OOM: cover metadata");
    return false;
  }
  if (!zip->open()) {
    LOG_ERR("EBP", "Could not open EPUB for cover metadata");
    return false;
  }
  bool noCoverPathFound = false;
  if (!parseContentOpf(*metadata, /*writeSpineEntries=*/false, /*metadataOnly=*/false, zip.get(),
                       /*outDate=*/nullptr, /*normalizeLookup=*/false, &noCoverPathFound)) {
    s_failedThumbGen.insert(getThumbBmpPath(height));  // don't retry this session
    return false;
  }
  zip.reset();
  if (noCoverPathFound) {
    // The book declares no cover: an empty thumbnail stops every later Home visit from
    // re-reading the package. Readers of the thumb fail its header and draw the placeholder.
    // A guide cover page whose image could not be resolved is not marked: that can be transient.
    setupCacheDir();
    HalFile marker;
    if (!Storage.openFileForWrite("EBP", getThumbBmpPath(height), marker)) {
      LOG_ERR("EBP", "Could not cache missing thumbnail");
    }
    return false;
  }
  // The cover of a protected book is encrypted like everything else.
  // An expired or unreadable loan: not marked on the card (a renewed loan can draw it), only
  // skipped for the rest of this session.
  if (!decryptor && !openProtection()) {
    s_failedThumbGen.insert(getThumbBmpPath(height));
    return false;
  }
  setupCacheDir();
  return generateThumbBmpForCover(getThumbBmpPath(height), coverFitThumbWidth(height), height, /*crop=*/true,
                                  metadata->coverItemHref);
}

bool Epub::generateThumbBmpForCover(const std::string& thumbPath, const int targetWidth, const int targetHeight,
                                    const bool crop, const std::string& coverImageHref) const {
  if (coverImageHref.empty()) {
    LOG_DBG("EBP", "No known cover image for thumbnail");
  } else if (FsHelpers::hasJpgExtension(coverImageHref)) {
    LOG_DBG("EBP", "Generating thumb BMP from JPG cover image");
    const auto coverJpgTempPath = getCachePath() + "/.cover.jpg";

    HalFile coverJpg;
    if (!Storage.openFileForWrite("EBP", coverJpgTempPath, coverJpg)) {
      return false;
    }
    // DIAG (X3 cover regression): the return value of this inflate-to-temp was
    // previously discarded, so a failed cover extraction produced an empty
    // .cover.jpg and surfaced only as JPEGDEC "open failed err=4" downstream.
    // Trace the extraction result + reason + heap so the failure is attributable
    // (expect reason=INFLATEINIT when the 32KB streaming window can't malloc on a
    // fragmented home heap). Enabled via SdDebugLog by HomeActivity::loadRecentCovers.
    uint8_t extractReason = 0;
    const bool extractOk = readItemContentsToStream(coverImageHref, coverJpg, 1024, false, &extractReason);
    SdDebugLog::log("EBP", "thumb jpg extract %s reason=%s free=%u largest=%u", extractOk ? "ok" : "FAIL",
                    ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(extractReason)),
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() file before reopening for reading
    coverJpg.close();

    if (!Storage.openFileForRead("EBP", coverJpgTempPath, coverJpg)) {
      return false;
    }

    HalFile thumbBmp;
    if (!Storage.openFileForWrite("EBP", thumbPath, thumbBmp)) {
      return false;
    }
    // 1-bit BMP for fast home screen rendering (no gray passes needed); 2-bit for gray covers.
    const uint32_t convertStartMs = millis();
    const ScopedPixelTone tone(s_grayThumbs ? s_grayThumbGammaX100 : 100);
    // The cover's own curve, as a book picture of it would get (classifyImageTone).
    const X4Tone curve = s_grayThumbs ? JpegToFramebufferConverter::probeTone(coverJpgTempPath) : X4Tone::Brighten;
    if (s_grayThumbs) SdDebugLog::log("EBP", "thumb jpg curve=%d", static_cast<int>(curve));
    const ScopedWallpaperGray wallpaper(s_grayThumbs ? s_grayThumbDither : -1, curve);
    const bool success =
        s_grayThumbs
            ? JpegToBmpConverter::jpegFileToBmpStreamWithSize(coverJpg, thumbBmp, targetWidth, targetHeight, crop)
            : JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(coverJpg, thumbBmp, targetWidth, targetHeight, crop);
    SdDebugLog::log("EBP", "thumb jpg convert %s %ux%u ms=%lu free=%u largest=%u", success ? "ok" : "FAIL", targetWidth,
                    targetHeight, static_cast<unsigned long>(millis() - convertStartMs), (unsigned)ESP.getFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() files before calling Storage.remove()
    coverJpg.close();
    thumbBmp.close();
    Storage.remove(coverJpgTempPath.c_str());

    if (!success) {
      LOG_ERR("EBP", "Failed to generate thumb BMP from JPG cover image");
      Storage.remove(thumbPath.c_str());
      s_failedThumbGen.insert(thumbPath);  // don't retry this session
    }
    LOG_DBG("EBP", "Generated thumb BMP from JPG cover image, success: %s", success ? "yes" : "no");
    return success;
  } else if (FsHelpers::hasPngExtension(coverImageHref)) {
    LOG_DBG("EBP", "Generating thumb BMP from PNG cover image");
    const auto coverPngTempPath = getCachePath() + "/.cover.png";

    HalFile coverPng;
    if (!Storage.openFileForWrite("EBP", coverPngTempPath, coverPng)) {
      return false;
    }
    // DIAG (X3 cover regression): see note in the JPG branch above. Same discarded
    // return value; trace the PNG cover extraction result + reason + heap.
    uint8_t extractReason = 0;
    const bool extractOk = readItemContentsToStream(coverImageHref, coverPng, 1024, false, &extractReason);
    SdDebugLog::log("EBP", "thumb png extract %s reason=%s free=%u largest=%u", extractOk ? "ok" : "FAIL",
                    ZipFile::streamResultTag(static_cast<ZipFile::StreamResult>(extractReason)),
                    (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() file before reopening for reading
    coverPng.close();

    if (!Storage.openFileForRead("EBP", coverPngTempPath, coverPng)) {
      return false;
    }

    HalFile thumbBmp;
    if (!Storage.openFileForWrite("EBP", thumbPath, thumbBmp)) {
      return false;
    }
    const uint32_t convertStartMs = millis();
    const ScopedPixelTone tone(s_grayThumbs ? s_grayThumbGammaX100 : 100);
    // The cover's own curve, as a book picture of it would get (classifyImageTone).
    const X4Tone curve = s_grayThumbs ? PngToFramebufferConverter::probeTone(coverPngTempPath) : X4Tone::Brighten;
    if (s_grayThumbs) SdDebugLog::log("EBP", "thumb png curve=%d", static_cast<int>(curve));
    const ScopedWallpaperGray wallpaper(s_grayThumbs ? s_grayThumbDither : -1, curve);
    const bool success =
        s_grayThumbs
            ? PngToBmpConverter::pngFileToBmpStreamWithSize(coverPng, thumbBmp, targetWidth, targetHeight, crop)
            : PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(coverPng, thumbBmp, targetWidth, targetHeight, crop);
    SdDebugLog::log("EBP", "thumb png convert %s %ux%u ms=%lu free=%u largest=%u", success ? "ok" : "FAIL", targetWidth,
                    targetHeight, static_cast<unsigned long>(millis() - convertStartMs), (unsigned)ESP.getFreeHeap(),
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    // Explicitly close() files before calling Storage.remove()
    coverPng.close();
    thumbBmp.close();
    Storage.remove(coverPngTempPath.c_str());

    if (!success) {
      LOG_ERR("EBP", "Failed to generate thumb BMP from PNG cover image");
      Storage.remove(thumbPath.c_str());
      s_failedThumbGen.insert(thumbPath);  // don't retry this session
    }
    LOG_DBG("EBP", "Generated thumb BMP from PNG cover image, success: %s", success ? "yes" : "no");
    return success;
  } else if (FsHelpers::hasGifExtension(coverImageHref)) {
    // The GIF converter fits inside the target box; it has no crop-to-fill.
    (void)crop;
    const bool success = generateGifBmp(*this, coverImageHref, thumbPath, false, targetWidth, targetHeight);
    if (!success) s_failedThumbGen.insert(thumbPath);  // don't retry this session
    return success;
  } else {
    LOG_ERR("EBP", "Cover image is not a supported format, skipping thumbnail");
  }

  // Write an empty bmp file to avoid generation attempts in the future
  HalFile thumbBmp;
  Storage.openFileForWrite("EBP", thumbPath, thumbBmp);
  return false;
}

uint8_t* Epub::readItemContentsToBytes(const std::string& itemHref, size_t* size, const bool trailingNullByte) const {
  if (itemHref.empty()) {
    LOG_DBG("EBP", "Failed to read item, empty href");
    return nullptr;
  }

  if (textBook) {
    HalFile file;
    if (!Storage.openFileForRead("EBP", textItemPath(itemHref), file)) return nullptr;
    const size_t len = file.size();
    auto* buf = static_cast<uint8_t*>(malloc(len + (trailingNullByte ? 1 : 0)));
    if (!buf) {
      LOG_ERR("EBP", "OOM: %u bytes for %s", static_cast<unsigned>(len), itemHref.c_str());
      return nullptr;
    }
    if (file.read(buf, len) != static_cast<int>(len)) {
      free(buf);
      return nullptr;
    }
    if (trailingNullByte) buf[len] = 0;
    if (size) *size = len;
    return buf;
  }

  const std::string path = FsHelpers::normalisePath(itemHref);

  // Decode encrypted entries on demand in memory.
  if (decryptor && decryptor->isEncrypted(path)) {
    const size_t plainSize = decryptor->decryptedSize(path);
    if (plainSize > SIZE_MAX - (trailingNullByte ? 1 : 0)) return nullptr;
    const size_t total = plainSize + (trailingNullByte ? 1 : 0);
    // malloc, not makeUniqueNoThrow: the caller owns the buffer and free()s it.
    auto* content = static_cast<uint8_t*>(malloc(total > 0 ? total : 1));
    if (!content) {
      LOG_ERR("EBP", "insufficient memory for %s (%u bytes)", path.c_str(), static_cast<unsigned>(total));
      return nullptr;
    }
    struct BufferSink {
      uint8_t* data;
      size_t capacity;
      size_t written;
    } state{content, plainSize, 0};
    auto append = [](void* context, const uint8_t* data, size_t len) {
      auto* target = static_cast<BufferSink*>(context);
      if (len > target->capacity - target->written) return false;
      memcpy(target->data + target->written, data, len);
      target->written += len;
      return true;
    };
    if (!decryptor->decryptToSink(path, append, &state) || state.written != plainSize) {
      free(content);
      LOG_ERR("EBP", "content read failed for %s", path.c_str());
      return nullptr;
    }
    if (trailingNullByte) content[plainSize] = 0;
    if (size) *size = plainSize;
    return content;
  }

  const auto content = ZipFile(filepath).readFileToMemory(path.c_str(), size, trailingNullByte);
  if (!content) {
    LOG_DBG("EBP", "Failed to read item %s", path.c_str());
    return nullptr;
  }

  return content;
}

namespace {
// Forwards to the real sink until the cancel hook fires, then refuses the write, which ends the
// stream (a short write is a failed write when early stop is off).
class CancellablePrint : public Print {
 public:
  CancellablePrint(Print& out, bool (*shouldCancel)(void*), void* ctx)
      : out(out), shouldCancel(shouldCancel), ctx(ctx) {}
  size_t write(const uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* buffer, const size_t size) override {
    if (shouldCancel && shouldCancel(ctx)) return 0;
    return out.write(buffer, size);
  }

 private:
  Print& out;
  bool (*shouldCancel)(void*);
  void* ctx;
};
}  // namespace

bool Epub::readItemContentsToStream(const std::string& itemHref, Print& out, const size_t chunkSize,
                                    const bool allowEarlyStop, bool (*shouldCancel)(void*), void* cancelCtx) const {
  CancellablePrint sink(out, shouldCancel, cancelCtx);
  return readItemContentsToStream(itemHref, sink, chunkSize, allowEarlyStop);
}

bool Epub::readItemContentsToStream(const std::string& itemHref, Print& out, const size_t chunkSize,
                                    const bool allowEarlyStop, uint8_t* outStreamReason) const {
  if (itemHref.empty()) {
    LOG_DBG("EBP", "Failed to read item, empty href");
    if (outStreamReason) *outStreamReason = static_cast<uint8_t>(ZipFile::StreamResult::NotFound);
    return false;
  }

  if (textBook) {
    HalFile file;
    if (!Storage.openFileForRead("EBP", textItemPath(itemHref), file)) {
      if (outStreamReason) *outStreamReason = static_cast<uint8_t>(ZipFile::StreamResult::NotFound);
      return false;
    }
    auto chunk = makeUniqueNoThrow<uint8_t[]>(chunkSize);
    if (!chunk) {
      LOG_ERR("EBP", "OOM: %u byte stream chunk", static_cast<unsigned>(chunkSize));
      return false;
    }
    int n;
    while ((n = file.read(chunk.get(), chunkSize)) > 0) {
      if (out.write(chunk.get(), static_cast<size_t>(n)) != static_cast<size_t>(n)) return allowEarlyStop;
    }
    if (outStreamReason) *outStreamReason = static_cast<uint8_t>(ZipFile::StreamResult::Ok);
    return n == 0;
  }

  const std::string path = FsHelpers::normalisePath(itemHref);

  if (decryptor && decryptor->isEncrypted(path)) {
    struct StreamSink {
      Print* out;
      bool stopped;
    } sink{&out, false};
    auto append = [](void* context, const uint8_t* data, size_t len) {
      auto* target = static_cast<StreamSink*>(context);
      if (target->out->write(data, len) == len) return true;
      target->stopped = true;
      return false;
    };
    bool ok = decryptor->decryptToSink(path, append, &sink);
    // A consumer that has read what it needs (e.g. an image-size probe) stops
    // the stream; like the zip and text paths, that is success when allowed.
    if (!ok && sink.stopped && allowEarlyStop) ok = true;
    if (!ok) LOG_ERR("EBP", "content read failed for %s", path.c_str());
    if (outStreamReason) {
      *outStreamReason = static_cast<uint8_t>(ok ? ZipFile::StreamResult::Ok : ZipFile::StreamResult::ShortRead);
    }
    return ok;
  }

  ZipFile::StreamResult res = ZipFile::StreamResult::Ok;
  const bool ok = ZipFile(filepath).readFileToStream(path.c_str(), out, chunkSize, allowEarlyStop, &res);
  if (outStreamReason) *outStreamReason = static_cast<uint8_t>(res);
  return ok;
}

bool Epub::extractItemToFile(const std::string& itemHref, const std::string& destPath) const {
  HalFile out;
  if (!Storage.openFileForWrite("EBP", destPath, out)) {
    return false;
  }
  // Small chunks: this runs during a page render, often beside a chapter build, and the inflate
  // needs two contiguous blocks of this size.
  const bool ok = readItemContentsToStream(itemHref, out, 1024);
  out.flush();
  out.close();
  if (!ok) {
    Storage.remove(destPath.c_str());
  }
  return ok;
}

bool Epub::getItemSize(const std::string& itemHref, size_t* size) const {
  if (textBook) {
    HalFile file;
    if (!Storage.openFileForRead("EBP", textItemPath(itemHref), file)) return false;
    if (size) *size = file.size();
    return true;
  }
  const std::string path = FsHelpers::normalisePath(itemHref);
  if (decryptor && decryptor->isEncrypted(path)) {
    if (size) *size = decryptor->decryptedSize(path);
    return true;
  }
  return ZipFile(filepath).getInflatedFileSize(path.c_str(), size);
}

int Epub::getSpineItemsCount() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }
  return bookMetadataCache->getSpineCount();
}

size_t Epub::getCumulativeSpineItemSize(const int spineIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }
  uint32_t cached = 0;
  if (bookMetadataCache->tryGetCumulativeSize(spineIndex, cached)) {
    return cached;
  }
  // Cache absent (allocation failed at load) — pay the seek + read as before.
  return getSpineItem(spineIndex).cumulativeSize;
}

BookMetadataCache::SpineEntry Epub::getSpineItem(const int spineIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineItem called but cache not loaded");
    return {};
  }

  if (spineIndex < 0 || spineIndex >= bookMetadataCache->getSpineCount()) {
    LOG_ERR("EBP", "getSpineItem index:%d is out of range", spineIndex);
    return bookMetadataCache->getSpineEntry(0);
  }

  return bookMetadataCache->getSpineEntry(spineIndex);
}

BookMetadataCache::TocEntry Epub::getTocItem(const int tocIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_DBG("EBP", "getTocItem called but cache not loaded");
    return {};
  }

  if (tocIndex < 0 || tocIndex >= bookMetadataCache->getTocCount()) {
    LOG_DBG("EBP", "getTocItem index:%d is out of range", tocIndex);
    return {};
  }

  return bookMetadataCache->getTocEntry(tocIndex);
}

int Epub::getTocItemsCount() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }

  return bookMetadataCache->getTocCount();
}

// work out the section index for a toc index
int Epub::getSpineIndexForTocIndex(const int tocIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineIndexForTocIndex called but cache not loaded");
    return 0;
  }

  if (tocIndex < 0 || tocIndex >= bookMetadataCache->getTocCount()) {
    LOG_ERR("EBP", "getSpineIndexForTocIndex: tocIndex %d out of range", tocIndex);
    return 0;
  }

  const int spineIndex = bookMetadataCache->getTocEntry(tocIndex).spineIndex;
  if (spineIndex < 0) {
    LOG_DBG("EBP", "Section not found for TOC index %d", tocIndex);
    return 0;
  }

  return spineIndex;
}

int Epub::getTocIndexForSpineIndex(const int spineIndex) const { return getSpineItem(spineIndex).tocIndex; }

size_t Epub::getBookSize() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded() || bookMetadataCache->getSpineCount() == 0) {
    return 0;
  }
  return getCumulativeSpineItemSize(getSpineItemsCount() - 1);
}

int Epub::getSpineIndexForTextReference() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineIndexForTextReference called but cache not loaded");
    return 0;
  }
  LOG_DBG("EBP", "Core Metadata: cover(%d)=%s, textReference(%d)=%s",
          bookMetadataCache->coreMetadata.coverItemHref.size(), bookMetadataCache->coreMetadata.coverItemHref.c_str(),
          bookMetadataCache->coreMetadata.textReferenceHref.size(),
          bookMetadataCache->coreMetadata.textReferenceHref.c_str());

  if (bookMetadataCache->coreMetadata.textReferenceHref.empty()) {
    // there was no textReference in epub, so we return 0 (the first chapter)
    return 0;
  }

  // loop through spine items to get the correct index matching the text href
  for (size_t i = 0; i < getSpineItemsCount(); i++) {
    if (getSpineItem(i).href == bookMetadataCache->coreMetadata.textReferenceHref) {
      LOG_DBG("EBP", "Text reference %s found at index %d", bookMetadataCache->coreMetadata.textReferenceHref.c_str(),
              i);
      return i;
    }
  }
  // This should not happen, as we checked for empty textReferenceHref earlier
  LOG_DBG("EBP", "Section not found for text reference");
  return 0;
}

// Calculate progress in book (returns 0.0-1.0)
float Epub::calculateProgress(const int currentSpineIndex, const float currentSpineRead) const {
  const size_t bookSize = getBookSize();
  if (bookSize == 0) {
    return 0.0f;
  }
  const size_t prevChapterSize = (currentSpineIndex >= 1) ? getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
  const size_t curChapterSize = getCumulativeSpineItemSize(currentSpineIndex) - prevChapterSize;
  const float sectionProgSize = currentSpineRead * static_cast<float>(curChapterSize);
  const float totalProgress = static_cast<float>(prevChapterSize) + sectionProgSize;
  return totalProgress / static_cast<float>(bookSize);
}

int Epub::resolveHrefToSpineIndex(const std::string& href) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return -1;

  // Split before decoding so escaped '#' characters in filenames stay part of the path.
  const size_t hashPos = href.find('#');
  const std::string rawTarget = hashPos != std::string::npos ? href.substr(0, hashPos) : href;
  const std::string target = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(rawTarget));

  // Same-file reference (anchor-only)
  if (target.empty()) return -1;

  // Extract just the filename for comparison
  size_t targetSlash = target.find_last_of('/');
  std::string targetFilename = (targetSlash != std::string::npos) ? target.substr(targetSlash + 1) : target;

  // An exact path match anywhere beats the first filename-only match.
  int filenameMatch = -1;
  for (int i = 0; i < getSpineItemsCount(); i++) {
    const auto& spineHref = getSpineItem(i).href;
    if (spineHref == target) return i;
    if (filenameMatch != -1) continue;
    const size_t spineSlash = spineHref.find_last_of('/');
    if (spineHref.compare(spineSlash == std::string::npos ? 0 : spineSlash + 1, std::string::npos, targetFilename) == 0)
      filenameMatch = i;
  }
  return filenameMatch;
}

// ---- Text books (.txt / .md) ----

namespace {

constexpr char TEXT_STAMP_FILE[] = "/text.stamp";
constexpr char TEXT_PARTS_DIR[] = "/parts";
// TOC rows kept in RAM until the spine pass is written; deeper headings are dropped first.
constexpr size_t MAX_TEXT_TOC = 1024;

class FileSource final : public textbook::Source {
 public:
  explicit FileSource(HalFile& file) : file(file) {}
  int read(uint8_t* buf, const size_t size) override { return file.read(buf, size); }
  bool rewind() override { return file.seek(0); }

 private:
  HalFile& file;
};

class PartFileSink final : public textbook::Sink {
 public:
  struct TocRow {
    uint8_t level;
    uint16_t part;
    std::string title;
    std::string anchor;
  };

  explicit PartFileSink(std::string dir) : dir(std::move(dir)) {
    sizes.reserve(32);
    toc.reserve(32);
  }

  bool beginPart(const uint16_t index) override {
    current = 0;
    return Storage.openFileForWrite("EBP", dir + "/" + textbook::partHref(index), file);
  }
  bool write(const char* data, const size_t len) override {
    current += len;
    return file.write(reinterpret_cast<const uint8_t*>(data), len) == len;
  }
  bool endPart() override {
    file.flush();
    file.close();
    sizes.push_back(current);
    return true;
  }
  void addToc(const uint8_t level, const std::string& title, const uint16_t part, const std::string& anchor) override {
    if (toc.size() < MAX_TEXT_TOC) toc.push_back({level, part, title, anchor});
  }

  std::vector<uint32_t> sizes;
  std::vector<TocRow> toc;

 private:
  std::string dir;
  HalFile file;
  uint32_t current = 0;
};

uint32_t sourceSizeOf(const std::string& path) {
  HalFile file;
  return Storage.openFileForRead("EBP", path, file) ? static_cast<uint32_t>(file.size()) : 0;
}

constexpr char SOURCE_SIZE_FILE[] = "/source.size";
// Stored after the size: covers and thumbnails made before this format are drawn again.
// 1: PNG covers take gray as (77 R + 150 G + 29 B) / 256, as book pictures do.
constexpr uint8_t COVER_FORMAT = 1;

// The cover BMPs (cover*.bmp) and thumbnails (thumb_*); they are made again on demand.
void removeCoverFiles(const std::string& cachePath) {
  std::vector<std::string> covers;
  covers.reserve(8);
  {
    HalFile dir = Storage.open(cachePath.c_str());
    if (dir && dir.isDirectory()) {
      for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
        char name[96];
        if (entry.isDirectory() || entry.getName(name, sizeof(name)) == 0) continue;
        const size_t len = strlen(name);
        const bool coverBmp = strncmp(name, "cover", 5) == 0 && len > 4 && strcmp(name + len - 4, ".bmp") == 0;
        if (coverBmp || strncmp(name, "thumb_", 6) == 0) covers.emplace_back(name);
      }
    }
  }
  for (const auto& name : covers) Storage.remove((cachePath + "/" + name).c_str());
}

// Extracted images (img_*), and with thumbs the cover thumbnails. Names are collected first:
// removing entries while the directory is being walked is not safe.
void removeExtractedFiles(const std::string& cachePath, const bool thumbs) {
  std::vector<std::string> extracted;
  extracted.reserve(32);
  {
    HalFile dir = Storage.open(cachePath.c_str());
    if (dir && dir.isDirectory()) {
      for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
        char name[96];
        if (entry.isDirectory() || entry.getName(name, sizeof(name)) == 0) continue;
        if (strncmp(name, "img_", 4) == 0 || (thumbs && strncmp(name, "thumb_", 6) == 0)) extracted.emplace_back(name);
      }
    }
  }
  for (const auto& name : extracted) Storage.remove((cachePath + "/" + name).c_str());
}

}  // namespace

void Epub::dropCacheIfSourceChanged() const {
  const uint32_t size = sourceSizeOf(filepath);
  if (size == 0) return;
  const std::string stampPath = cachePath + SOURCE_SIZE_FILE;
  bool stamped = false;
  uint32_t stampedSize = 0;
  uint8_t stampedCovers = 0;  // stamps from before the cover format have none
  if (Storage.exists(stampPath.c_str())) {
    HalFile stamp;
    uint8_t data[5] = {};
    const int got = Storage.openFileForRead("EBP", stampPath, stamp) ? stamp.read(data, sizeof(data)) : 0;
    if (got >= 4) {
      stampedSize = data[0] | (data[1] << 8) | (data[2] << 16) | (static_cast<uint32_t>(data[3]) << 24);
      stamped = true;
      if (got == 5) stampedCovers = data[4];
    }
  }
  if (stamped && stampedSize == size && stampedCovers == COVER_FORMAT) return;
  if (stamped && stampedSize == size) {
    SdDebugLog::log("EBP", "cover format %u -> %u: covers and thumbnails dropped", stampedCovers, COVER_FORMAT);
    removeCoverFiles(cachePath);
  }

  // No stamp: a cache from before the stamp existed, or a first open. It is taken as current.
  if (stamped && stampedSize != size) {
    LOG_INF("EBP", "Book replaced (%u -> %u bytes): dropping its derived caches", static_cast<unsigned>(stampedSize),
            static_cast<unsigned>(size));
    SdDebugLog::log("EBP", "book replaced %u -> %u bytes: derived caches dropped", static_cast<unsigned>(stampedSize),
                    static_cast<unsigned>(size));
    static constexpr const char* FILES[] = {"/book.bin",   "/css_rules.cache", "/cover.bmp",
                                            "/.cover.jpg", "/.cover.png",      "/.cover.gif",
                                            "/wlscan.bin", TOC_RETRY_FILE,     TOC_CHECKED_FILE};
    for (const char* name : FILES) {
      const std::string path = cachePath + name;
      if (Storage.exists(path.c_str())) Storage.remove(path.c_str());
    }
    static constexpr const char* DIRS[] = {"/html", "/sections", "/vsections"};
    for (const char* name : DIRS) {
      const std::string path = cachePath + name;
      if (Storage.exists(path.c_str())) Storage.removeDir(path.c_str());
    }
    removeExtractedFiles(cachePath, true);
    removeCoverFiles(cachePath);
  }

  setupCacheDir();
  HalFile stamp;
  if (Storage.openFileForWrite("EBP", stampPath, stamp)) {
    const uint8_t data[5] = {static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8),
                             static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24), COVER_FORMAT};
    stamp.write(data, sizeof(data));
  }
}

std::string Epub::textItemPath(const std::string& itemHref) const {
  if (textbook::isPartHref(itemHref)) return cachePath + TEXT_PARTS_DIR + "/" + itemHref;
  return "/" + FsHelpers::normalisePath(itemHref);
}

std::string Epub::getCoverItemHref() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return {};
  return bookMetadataCache->coreMetadata.coverItemHref;
}

std::string Epub::findCompanionCover() const {
  const std::string folder = FsHelpers::extractFolderPath(filepath);
  const std::string prefix = folder == "/" ? "" : folder;
  const std::string baseName = FsHelpers::getFileNameWithoutExtension(filepath);
  static constexpr const char* EXTENSIONS[] = {".jpg", ".jpeg", ".png", ".bmp", ".JPG", ".JPEG", ".PNG", ".BMP"};
  static constexpr const char* COVER_NAMES[] = {"cover", "Cover", "COVER"};
  for (const char* ext : EXTENSIONS) {
    const std::string path = prefix + "/" + baseName + ext;
    if (Storage.exists(path.c_str())) return path;
  }
  for (const char* name : COVER_NAMES) {
    for (const char* ext : EXTENSIONS) {
      const std::string path = prefix + "/" + name + ext;
      if (Storage.exists(path.c_str())) return path;
    }
  }
  return "";
}

// The stamp ties the parts to the converter version and the source size, so an edited
// .md/.txt (or a converter change) rebuilds instead of showing stale text.
bool Epub::textBookStampMatches() const {
  HalFile stamp;
  uint8_t data[5];
  if (!Storage.openFileForRead("EBP", cachePath + TEXT_STAMP_FILE, stamp) || stamp.read(data, 5) != 5) return false;
  const uint32_t size = data[1] | (data[2] << 8) | (data[3] << 16) | (static_cast<uint32_t>(data[4]) << 24);
  return data[0] == textbook::CONVERTER_VERSION && size == sourceSizeOf(filepath);
}

bool Epub::loadTextBook(const bool buildIfMissing) {
  // A metadata-only load (buildIfMissing=false) may read a stale cache: titles and covers
  // survive an edit, and the next real open rebuilds the parts.
  if ((!buildIfMissing || textBookStampMatches()) && bookMetadataCache->load()) {
    cssParser->clear();
    LOG_DBG("EBP", "Loaded text book: %s", filepath.c_str());
    return true;
  }
  if (!buildIfMissing) return false;

  bookMetadataCache.reset();
  if (!buildTextBookCache()) return false;
  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (!bookMetadataCache || !bookMetadataCache->load()) {
    LOG_ERR("EBP", "Failed to load text book cache");
    return false;
  }
  return true;
}

bool Epub::buildTextBookCache() {
  const uint32_t start = millis();
  LOG_INF("TXB", "Converting %s (free=%u largest=%u)", filepath.c_str(), static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));

  // Progress and bookmarks live in the same dir and must survive a rebuild; only the
  // derived layout goes.
  setupCacheDir();
  Storage.remove((cachePath + TEXT_STAMP_FILE).c_str());
  Storage.remove((cachePath + "/book.bin").c_str());
  Storage.removeDir((cachePath + TEXT_PARTS_DIR).c_str());
  Storage.removeDir((cachePath + "/sections").c_str());
  Storage.removeDir((cachePath + "/vsections").c_str());  // vertical layouts, same rules
  Storage.removeDir((cachePath + "/html").c_str());       // the parts' copies the sections build from
  removeExtractedFiles(cachePath, false);                 // named by part and position, which the edit moved
  Storage.mkdir((cachePath + TEXT_PARTS_DIR).c_str());

  auto sink = makeUniqueNoThrow<PartFileSink>(cachePath + TEXT_PARTS_DIR);
  if (!sink) {
    LOG_ERR("TXB", "OOM: part sink");
    return false;
  }
  textbook::Result result;
  {
    HalFile source;
    if (!Storage.openFileForRead("TXB", filepath, source)) return false;
    FileSource src(source);
    const std::string title = utf8ComposeNfc(FsHelpers::getFileNameWithoutExtension(filepath));
    if (FsHelpers::hasMarkdownExtension(filepath)) {
      result = textbook::convertMarkdown(src, *sink, title, FsHelpers::extractFolderPath(filepath));
    } else {
      result = textbook::convertTxt(src, *sink, title);
    }
  }
  if (!result.ok || sink->sizes.empty()) {
    LOG_ERR("TXB", "Conversion failed: %s", filepath.c_str());
    return false;
  }

  BookMetadataCache cache(cachePath);
  BookMetadataCache::BookMetadata metadata;
  metadata.title = utf8ComposeNfc(result.title);
  metadata.author = utf8ComposeNfc(result.author);
  metadata.language = result.language;
  const std::string cover = findCompanionCover();
  if (!cover.empty()) metadata.coverItemHref = cover.substr(1);  // root-relative, like image hrefs

  bool ok = cache.beginWrite() && cache.beginContentOpfPass();
  for (uint16_t i = 0; ok && i < sink->sizes.size(); i++) cache.createSpineEntry(textbook::partHref(i));
  ok = ok && cache.endContentOpfPass() && cache.beginTocPass();
  for (size_t i = 0; ok && i < sink->toc.size(); i++) {
    const auto& row = sink->toc[i];
    cache.createTocEntry(row.title, textbook::partHref(row.part), row.anchor, row.level);
  }
  ok = ok && cache.endTocPass() && cache.endWrite() && cache.buildBookBin(filepath, metadata, &sink->sizes);
  cache.cleanupTmpFiles();
  if (!ok) {
    LOG_ERR("TXB", "Could not write book.bin for %s", filepath.c_str());
    return false;
  }

  HalFile stamp;
  if (Storage.openFileForWrite("TXB", cachePath + TEXT_STAMP_FILE, stamp)) {
    const uint32_t size = sourceSizeOf(filepath);
    const uint8_t data[5] = {textbook::CONVERTER_VERSION, static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8),
                             static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24)};
    stamp.write(data, sizeof(data));
  }
  LOG_INF("TXB", "Converted %u parts, %u toc in %lu ms (free=%u largest=%u)", static_cast<unsigned>(sink->sizes.size()),
          static_cast<unsigned>(sink->toc.size()), millis() - start, static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  return true;
}
