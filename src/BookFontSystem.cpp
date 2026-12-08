#include "BookFontSystem.h"

#if CROSSPOINT_VECTOR_FONTS

#include <Arduino.h>
#include <Epub.h>
#include <Epub/FontObfuscation.h>
#include <Epub/blocks/EmbeddedFonts.h>
#include <Epub/css/CssParser.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <Print.h>
#include <SdDebugLog.h>
#include <TtfEpdFont.h>
#include <esp_heap_caps.h>
#include <wolfssl/wolfcrypt/hash.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"

BookFontSystem bookFontSystem;

namespace {

// Fonts past this are skipped: large CJK faces belong on the SD font path, which streams.
constexpr size_t MAX_FONT_BYTES = 4 * 1024 * 1024;
// PSRAM left free after a font file is read in: the reader face's glyph cache, images and the
// dictionary live there too.
constexpr size_t PSRAM_HEADROOM = 3 * 1024 * 1024;
// One size: its FT_Size and glyph arena, with room to spare.
constexpr size_t SIZE_PSRAM_BYTES = 1024 * 1024;
constexpr size_t GLYPH_CACHE_BYTES = 128 * 1024;
constexpr char ENCRYPTION_MANIFEST[] = "META-INF/encryption.xml";

// Print sink that fills a preallocated buffer, failing once it is full.
class BufferPrint final : public Print {
 public:
  BufferPrint(uint8_t* data, const size_t capacity) : data_(data), capacity_(capacity) {}
  size_t write(const uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* buffer, const size_t size) override {
    if (size > capacity_ - used_) return 0;
    memcpy(data_ + used_, buffer, size);
    used_ += size;
    return size;
  }
  size_t used() const { return used_; }

 private:
  uint8_t* data_;
  size_t capacity_;
  size_t used_ = 0;
};

void sha1(const uint8_t* data, const size_t len, uint8_t out[20]) {
  wc_ShaHash(data, static_cast<word32>(len), out);
}

}  // namespace

BookFontSystem::BookFontSystem() = default;
BookFontSystem::~BookFontSystem() = default;

void BookFontSystem::sync(const std::shared_ptr<Epub>& epub, GfxRenderer& renderer) {
  const uint8_t readerPt = SETTINGS.getReaderFontSize();
  if (epub_ == epub && renderer_ == &renderer && readerPt_ == readerPt) return;
  if (epub_ != epub) {
    close();
    epub_ = epub;
    renderer_ = &renderer;

    std::vector<CssFontFace> faces;
    if (!epub || !CssParser::loadFontFaces(epub->getCachePath(), faces) || faces.empty()) {
      epub_.reset();
      return;
    }
    families_.reserve(faces.size());
    for (CssFontFace& face : faces) {
      auto family = std::find_if(families_.begin(), families_.end(),
                                 [&face](const Family& candidate) { return candidate.hash == face.family; });
      if (family == families_.end()) {
        families_.emplace_back();
        family = families_.end() - 1;
        family->hash = face.family;
      }
      const uint8_t role = (face.bold ? TtfEpdFont::Bold : 0) | (face.italic ? TtfEpdFont::Italic : 0);
      if (family->hrefs[role].empty()) {
        family->hrefs[role] = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(face.href));
      }
    }
    // TtfEpdFont needs a regular source; a family declared only in other styles uses its first.
    for (Family& family : families_) {
      for (auto& href : family.hrefs) {
        if (family.hrefs[TtfEpdFont::Regular].empty()) std::swap(family.hrefs[TtfEpdFont::Regular], href);
      }
    }
    LOG_DBG("BKF", "%u embedded font families", static_cast<unsigned>(families_.size()));
  } else {
    unloadSizes();
  }
  renderer_ = &renderer;
  readerPt_ = readerPt;
  EmbeddedFonts::install(EmbeddedFonts::Loader{this, &loadThunk, &coversThunk}, readerPt);
}

void BookFontSystem::unloadSizes() {
  EmbeddedFonts::clear();
  for (const auto& loaded : loaded_) {
    renderer_->unregisterTtfFont(loaded.fontId);
    renderer_->removeFont(loaded.fontId);
  }
  loaded_.clear();
}

void BookFontSystem::close() {
  if (renderer_) unloadSizes();
  EmbeddedFonts::clear();
  families_.clear();
  obfuscated_.clear();
  uniqueIdentifier_.clear();
  obfuscationRead_ = false;
  epub_.reset();
  readerPt_ = 0;
}

int BookFontSystem::loadThunk(void* ctx, const uint32_t family, const uint8_t pt) {
  return static_cast<BookFontSystem*>(ctx)->load(family, pt);
}

bool BookFontSystem::coversThunk(void* ctx, const int fontId, const uint32_t cp) {
  const auto& self = *static_cast<BookFontSystem*>(ctx);
  for (const auto& loaded : self.loaded_) {
    if (loaded.fontId == fontId) return loaded.font->family().hasCodepoint(cp);
  }
  return false;
}

int BookFontSystem::fontIdFor(const uint32_t family, const uint8_t pointSize) {
  uint32_t hash = 2166136261u;
  for (int shift = 0; shift < 32; shift += 8) {
    hash ^= static_cast<uint8_t>(family >> shift);
    hash *= 16777619u;
  }
  hash ^= pointSize;
  hash *= 16777619u;
  hash ^= 0x424B4600u;  // "BKF\0" salt keeps book fonts apart from reader and SD font ids
  const int id = static_cast<int>(hash);
  return id != 0 ? id : 1;
}

void BookFontSystem::readObfuscation() {
  if (obfuscationRead_) return;
  obfuscationRead_ = true;
  size_t size = 0;
  if (!epub_->getItemSize(ENCRYPTION_MANIFEST, &size) || size == 0) return;
  FontObfuscation::ManifestReader manifest;
  if (!manifest.setup() || !epub_->readItemContentsToStream(ENCRYPTION_MANIFEST, manifest, 1024) ||
      !manifest.finish()) {
    LOG_ERR("BKF", "Cannot read %s", ENCRYPTION_MANIFEST);
    return;
  }
  if (manifest.entries.empty()) return;
  obfuscated_.reserve(manifest.entries.size());
  for (auto& entry : manifest.entries) {
    obfuscated_.push_back({FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(entry.uri)),
                           static_cast<uint8_t>(entry.method)});
  }
  std::string opfPath;
  FontObfuscation::IdentifierReader identifier;
  // The reader stops at </metadata>: an early stop is not a failure.
  if (!epub_->findPackageDocument(&opfPath) || !identifier.setup() ||
      !epub_->readItemContentsToStream(opfPath, identifier, 1024, /*allowEarlyStop=*/true) || !identifier.finish()) {
    LOG_ERR("BKF", "Cannot read the package identifier");
    return;
  }
  uniqueIdentifier_ = identifier.identifier();
  LOG_DBG("BKF", "%u obfuscated resources", static_cast<unsigned>(obfuscated_.size()));
}

bool BookFontSystem::readFamilyBytes(Family& family) {
  if (family.bytesLoaded) return !family.bytes[TtfEpdFont::Regular].empty();
  family.bytesLoaded = true;
  readObfuscation();
  for (int role = 0; role < 4; ++role) {
    const std::string& href = family.hrefs[role];
    if (href.empty()) continue;
    size_t size = 0;
    if (!epub_->getItemSize(href, &size) || size == 0 || size > MAX_FONT_BYTES) {
      LOG_ERR("BKF", "Skipping font %s (%u bytes)", href.c_str(), static_cast<unsigned>(size));
      continue;
    }
    // PsramAlloc aborts on OOM, so only allocate what PSRAM can hold with room to spare.
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < size + PSRAM_HEADROOM ||
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < size + 256 * 1024) {
      SdDebugLog::log("BKF", "no PSRAM for %s (%u bytes): free=%u largest=%u", href.c_str(),
                      static_cast<unsigned>(size), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
      continue;
    }
    auto& bytes = family.bytes[role];
    bytes.resize(size);
    BufferPrint sink(bytes.data(), size);
    if (!epub_->readItemContentsToStream(href, sink, 4096) || sink.used() != size) {
      LOG_ERR("BKF", "Failed to read font %s", href.c_str());
      freeink::font::PsramVector<uint8_t>().swap(bytes);
      continue;
    }
    const auto obfuscated = std::find_if(obfuscated_.begin(), obfuscated_.end(),
                                         [&href](const Obfuscated& entry) { return entry.uri == href; });
    if (obfuscated != obfuscated_.end()) {
      const auto method = static_cast<FontObfuscation::Method>(obfuscated->method);
      uint8_t key[FontObfuscation::MAX_KEY];
      const size_t keyLen = FontObfuscation::deriveKey(method, uniqueIdentifier_, &sha1, key);
      if (keyLen == 0) {
        LOG_ERR("BKF", "No key for obfuscated font %s", href.c_str());
        freeink::font::PsramVector<uint8_t>().swap(bytes);
        continue;
      }
      FontObfuscation::apply(method, key, keyLen, bytes.data(), bytes.size());
    }
  }
  return !family.bytes[TtfEpdFont::Regular].empty();
}

int BookFontSystem::load(const uint32_t familyHash, const uint8_t pt) {
  if (!epub_ || !renderer_) return 0;
  const int fontId = fontIdFor(familyHash, pt);
  for (const auto& loaded : loaded_) {
    if (loaded.fontId == fontId) return fontId;
  }
  auto family = std::find_if(families_.begin(), families_.end(),
                             [familyHash](const Family& candidate) { return candidate.hash == familyHash; });
  if (family == families_.end() || !readFamilyBytes(*family)) return 0;
  if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < SIZE_PSRAM_BYTES + 1024 * 1024) {
    SdDebugLog::log("BKF", "size %upt skipped: psram free=%u", pt,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
  }

  const unsigned long startMs = millis();
  auto font = makeUniqueNoThrow<TtfEpdFont>();
  if (!font) {
    LOG_ERR("BKF", "OOM: TtfEpdFont @%upt", pt);
    return 0;
  }
  for (int role = 0; role < 4; ++role) {
    const auto& bytes = family->bytes[role];
    if (!bytes.empty()) font->addResidentSource(static_cast<uint8_t>(role), bytes.data(), bytes.size());
  }
  if (!font->load(pt, /*twoBit=*/true, GLYPH_CACHE_BYTES, /*maxGlyphs=*/512)) {
    LOG_ERR("BKF", "Embedded font %08x failed to load at %upt", static_cast<unsigned>(familyHash), pt);
    return 0;
  }
  font->build(" ");
  if (loaded_.empty()) loaded_.reserve(EmbeddedFonts::MAX_FONTS);
  renderer_->insertFont(fontId, font->family());
  renderer_->registerTtfFont(fontId, font.get());
  loaded_.push_back({fontId, std::move(font)});
  SdDebugLog::log("BKF", "font %08x @%upt id=%d ms=%lu psram free=%u", static_cast<unsigned>(familyHash), pt, fontId,
                  millis() - startMs, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  return fontId;
}

#endif  // CROSSPOINT_VECTOR_FONTS
