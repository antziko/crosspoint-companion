#include "PageGlyphSnapshot.h"

#include <VectorFontSupport.h>

#if CROSSPOINT_VECTOR_FONTS

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <TtfEpdFont.h>
#include <Utf8.h>

#include <algorithm>
#include <cstring>

namespace PageGlyphSnapshot {
namespace {

constexpr char FILE_NAME[] = "/pageglyphs.bin";
constexpr uint32_t MAGIC = 0x31534750;  // "PGS1"
// Bump when the record layout changes. Bitmap changes are caught by TtfEpdFont::contentKey().
constexpr uint16_t VERSION = 1;
// Header: magic, version, section count, payload length, payload FNV-1a.
constexpr size_t HEADER_BYTES = 4 + 2 + 2 + 4 + 4;
// Section: fontId, contentKey, record count.
constexpr size_t SECTION_HEADER_BYTES = 4 + 4 + 2;
// Record: style, codepoint, advanceX, width, height, left, top, dataLength, then the bitmap.
constexpr size_t RECORD_BYTES = 1 + 4 + 2 + 1 + 1 + 1 + 1 + 2;
// A page of large CJK glyphs is about 40 KB; anything bigger is not a snapshot of one page.
constexpr size_t MAX_FILE_BYTES = 128 * 1024;

uint32_t fnv1a(const uint8_t* p, const size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

// Fixed-capacity little-endian writer; a write past the end marks it full and is dropped.
struct Writer {
  uint8_t* buf;
  size_t cap;
  size_t len;
  bool room(const size_t n) const { return len + n <= cap; }
  template <typename T>
  void put(const T value) {
    memcpy(buf + len, &value, sizeof(T));
    len += sizeof(T);
  }
  template <typename T>
  void putAt(const size_t at, const T value) {
    memcpy(buf + at, &value, sizeof(T));
  }
};

template <typename T>
bool take(const uint8_t*& p, const uint8_t* end, T& value) {
  if (static_cast<size_t>(end - p) < sizeof(T)) return false;
  memcpy(&value, p, sizeof(T));
  p += sizeof(T);
  return true;
}

struct SaveCtx {
  Writer* out;
  uint8_t style;
  uint16_t count;
};

void addRecord(void* ctx, const uint32_t cp, const EpdGlyph& glyph, const uint8_t* bitmap) {
  auto& c = *static_cast<SaveCtx*>(ctx);
  const uint16_t length = bitmap ? glyph.dataLength : 0;
  if (c.count == UINT16_MAX || !c.out->room(RECORD_BYTES + length)) return;
  c.out->put(c.style);
  c.out->put(cp);
  c.out->put(glyph.advanceX);
  c.out->put(glyph.width);
  c.out->put(glyph.height);
  c.out->put(glyph.left);
  c.out->put(glyph.top);
  c.out->put(length);
  if (length) {
    memcpy(c.out->buf + c.out->len, bitmap, length);
    c.out->len += length;
  }
  c.count++;
}

TtfEpdFont* fontFor(const std::map<int, TtfEpdFont*>& fonts, const int fontId) {
  const auto it = fonts.find(fontId);
  return it == fonts.end() ? nullptr : it->second;
}

// True when the file on the card already holds exactly this payload.
bool unchanged(const std::string& path, const uint8_t* header) {
  HalFile file;
  if (!Storage.exists(path.c_str()) || !Storage.openFileForRead("PGS", path, file)) return false;
  uint8_t old[HEADER_BYTES];
  return file.read(old, HEADER_BYTES) == static_cast<int>(HEADER_BYTES) && memcmp(old, header, HEADER_BYTES) == 0;
}

}  // namespace

void addText(std::vector<Glyph>& glyphs, const int fontId, const uint8_t styleMask, const char* utf8) {
  if (utf8 == nullptr) return;
  for (const auto* p = reinterpret_cast<const unsigned char*>(utf8); *p != '\0';) {
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (cp == ' ') continue;
    for (uint8_t style = 0; style < 4; ++style) {
      if (styleMask & (1u << style)) glyphs.push_back({fontId, style, cp});
    }
  }
}

void save(const std::string& cachePath, std::vector<Glyph>& glyphs, const std::map<int, TtfEpdFont*>& fonts) {
  const unsigned long t0 = millis();
  std::sort(glyphs.begin(), glyphs.end(), [](const Glyph& a, const Glyph& b) {
    if (a.fontId != b.fontId) return a.fontId < b.fontId;
    if (a.style != b.style) return a.style < b.style;
    return a.codepoint < b.codepoint;
  });
  glyphs.erase(std::unique(glyphs.begin(), glyphs.end(),
                           [](const Glyph& a, const Glyph& b) {
                             return a.fontId == b.fontId && a.style == b.style && a.codepoint == b.codepoint;
                           }),
               glyphs.end());

  auto buf = makeUniqueNoThrow<uint8_t[]>(MAX_FILE_BYTES);
  if (!buf) {
    LOG_ERR("PGS", "OOM: %u bytes", static_cast<unsigned>(MAX_FILE_BYTES));
    return;
  }
  Writer out{buf.get(), MAX_FILE_BYTES, HEADER_BYTES};
  std::vector<uint32_t> cps;
  cps.reserve(256);
  uint16_t sections = 0;
  uint32_t total = 0;
  for (size_t i = 0; i < glyphs.size();) {
    const int fontId = glyphs[i].fontId;
    size_t end = i;
    while (end < glyphs.size() && glyphs[end].fontId == fontId) ++end;
    const TtfEpdFont* font = fontFor(fonts, fontId);
    if (font && out.room(SECTION_HEADER_BYTES)) {
      const size_t sectionAt = out.len;
      out.put(static_cast<int32_t>(fontId));
      out.put(font->contentKey());
      out.put(uint16_t{0});
      SaveCtx ctx{&out, 0, 0};
      for (size_t s = i; s < end;) {
        ctx.style = glyphs[s].style;
        cps.clear();
        for (; s < end && glyphs[s].style == ctx.style; ++s) cps.push_back(glyphs[s].codepoint);
        font->visitCachedGlyphs(ctx.style, cps.data(), cps.size(), &addRecord, &ctx);
      }
      if (ctx.count == 0) {
        out.len = sectionAt;
      } else {
        out.putAt(sectionAt + SECTION_HEADER_BYTES - 2, ctx.count);
        sections++;
        total += ctx.count;
      }
    }
    i = end;
  }
  if (sections == 0) return;
  const uint32_t payloadLen = static_cast<uint32_t>(out.len - HEADER_BYTES);
  out.putAt(0, MAGIC);
  out.putAt(4, VERSION);
  out.putAt(6, sections);
  out.putAt(8, payloadLen);
  out.putAt(12, fnv1a(buf.get() + HEADER_BYTES, payloadLen));

  const std::string path = cachePath + FILE_NAME;
  if (unchanged(path, buf.get())) {
    SdDebugLog::log("PGS", "unchanged glyphs=%u bytes=%u", static_cast<unsigned>(total),
                    static_cast<unsigned>(out.len));
    return;
  }
  HalFile file;
  if (!Storage.openFileForWrite("PGS", path, file)) return;
  if (file.write(buf.get(), out.len) != out.len) {
    LOG_ERR("PGS", "Short write, removing snapshot");
    file.close();
    Storage.remove(path.c_str());
    return;
  }
  SdDebugLog::log("PGS", "saved glyphs=%u bytes=%u ms=%lu", static_cast<unsigned>(total),
                  static_cast<unsigned>(out.len), millis() - t0);
}

int restore(const std::string& cachePath, const std::map<int, TtfEpdFont*>& fonts) {
  const unsigned long t0 = millis();
  const std::string path = cachePath + FILE_NAME;
  if (!Storage.exists(path.c_str())) return 0;
  HalFile file;
  if (!Storage.openFileForRead("PGS", path, file)) return 0;
  const size_t size = file.fileSize();
  if (size < HEADER_BYTES || size > MAX_FILE_BYTES) return 0;
  auto buf = makeUniqueNoThrow<uint8_t[]>(size);
  if (!buf) {
    LOG_ERR("PGS", "OOM: %u bytes", static_cast<unsigned>(size));
    return 0;
  }
  if (file.read(buf.get(), size) != static_cast<int>(size)) return 0;

  const uint8_t* p = buf.get();
  const uint8_t* const end = p + size;
  uint32_t magic, payloadLen, hash;
  uint16_t version, sections;
  if (!take(p, end, magic) || !take(p, end, version) || !take(p, end, sections) || !take(p, end, payloadLen) ||
      !take(p, end, hash) || magic != MAGIC || version != VERSION || payloadLen != size - HEADER_BYTES ||
      hash != fnv1a(p, payloadLen)) {
    SdDebugLog::log("PGS", "rejected size=%u", static_cast<unsigned>(size));
    return 0;
  }

  int restored = 0;
  int skipped = 0;
  for (uint16_t s = 0; s < sections; ++s) {
    int32_t fontId;
    uint32_t contentKey;
    uint16_t count;
    if (!take(p, end, fontId) || !take(p, end, contentKey) || !take(p, end, count)) break;
    TtfEpdFont* font = fontFor(fonts, fontId);
    // A changed font file, size, weight or bit depth draws different bitmaps: skip the section.
    const bool usable = font && contentKey == font->contentKey();
    bool full = false;
    for (uint16_t i = 0; i < count; ++i) {
      uint8_t style;
      uint32_t cp;
      EpdGlyph glyph{};
      if (!take(p, end, style) || !take(p, end, cp) || !take(p, end, glyph.advanceX) || !take(p, end, glyph.width) ||
          !take(p, end, glyph.height) || !take(p, end, glyph.left) || !take(p, end, glyph.top) ||
          !take(p, end, glyph.dataLength) || static_cast<size_t>(end - p) < glyph.dataLength) {
        return restored;  // cannot happen past the hash check; kept as a bound
      }
      const uint8_t* bitmap = glyph.dataLength ? p : nullptr;
      p += glyph.dataLength;
      if (!usable || full) {
        skipped++;
        continue;
      }
      // Stops filling this font once its cache is full: the rest fault in as usual.
      if (font->restoreGlyph(style, cp, glyph, bitmap)) {
        restored++;
      } else {
        full = true;
        skipped++;
      }
    }
  }
  SdDebugLog::log("PGS", "restored glyphs=%d skipped=%d bytes=%u ms=%lu", restored, skipped,
                  static_cast<unsigned>(size), millis() - t0);
  return restored;
}

}  // namespace PageGlyphSnapshot

#else

namespace PageGlyphSnapshot {
void addText(std::vector<Glyph>&, int, uint8_t, const char*) {}
void save(const std::string&, std::vector<Glyph>&, const std::map<int, TtfEpdFont*>&) {}
int restore(const std::string&, const std::map<int, TtfEpdFont*>&) { return 0; }
}  // namespace PageGlyphSnapshot

#endif
