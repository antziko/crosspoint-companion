#pragma once

#include <VectorFontSupport.h>

#if CROSSPOINT_VECTOR_FONTS

#include <FontPsram.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class Epub;
class GfxRenderer;
class TtfEpdFont;

// Fonts embedded in the open EPUB through @font-face (CssParser's css_fonts.cache). A family's
// files are read from the book into PSRAM, de-obfuscated, the first time layout asks for it;
// each size is a TtfEpdFont over those bytes. Serves EmbeddedFonts, which the layout and the
// renderer use. PSRAM boards only.
class BookFontSystem {
 public:
  BookFontSystem();
  ~BookFontSystem();
  BookFontSystem(const BookFontSystem&) = delete;
  BookFontSystem& operator=(const BookFontSystem&) = delete;

  // Serve `epub`'s embedded fonts at the reader's current size. Under the render lock. A new book
  // or a new reader size drops the loaded sizes; a family's bytes stay while the book is open.
  void sync(const std::shared_ptr<Epub>& epub, GfxRenderer& renderer);
  // Unregister every font and free the font bytes. Under the render lock.
  void close();

 private:
  struct Family {
    uint32_t hash = 0;
    std::string hrefs[4];                          // by TtfEpdFont::Style; empty = absent
    freeink::font::PsramVector<uint8_t> bytes[4];  // font files, empty = absent
    bool bytesLoaded = false;                      // read attempted
  };
  struct Loaded {
    int fontId;
    std::unique_ptr<TtfEpdFont> font;
  };
  struct Obfuscated {
    std::string uri;
    uint8_t method;
  };

  static int loadThunk(void* ctx, uint32_t family, uint8_t pt);
  static bool coversThunk(void* ctx, int fontId, uint32_t cp);
  static int fontIdFor(uint32_t family, uint8_t pointSize);
  int load(uint32_t family, uint8_t pt);
  bool readFamilyBytes(Family& family);
  void readObfuscation();
  void unloadSizes();

  std::shared_ptr<Epub> epub_;
  GfxRenderer* renderer_ = nullptr;
  uint8_t readerPt_ = 0;
  std::vector<Family> families_;
  std::vector<Loaded> loaded_;
  std::vector<Obfuscated> obfuscated_;
  std::string uniqueIdentifier_;
  bool obfuscationRead_ = false;
};

extern BookFontSystem bookFontSystem;

#endif  // CROSSPOINT_VECTOR_FONTS
