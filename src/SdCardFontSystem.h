#pragma once

#include <HalStorage.h>  // HalFile (kept open for streamed TTFs)
#include <VectorFontSupport.h>
#if CROSSPOINT_VECTOR_FONTS
#include <FontPsram.h>  // PsramVector for resident TTF bytes
#endif

#include <SdCardFontManager.h>
#include <SdCardFontRegistry.h>

#include <atomic>

class GfxRenderer;

/// Facade that owns the SD card font registry, manager, and resolver logic.
/// Hides implementation details behind a single begin() + ensureLoaded() API.
class TtfEpdFont;
class EpdFontFamily;

class SdCardFontSystem {
 public:
  // Constructor and destructor are out-of-line (defined in the .cpp where TtfEpdFont is a
  // complete type) so the std::unique_ptr<TtfEpdFont> member can be constructed/destroyed
  // with only a forward declaration visible here.
  SdCardFontSystem();
  ~SdCardFontSystem();
  SdCardFontSystem(const SdCardFontSystem&) = delete;
  SdCardFontSystem& operator=(const SdCardFontSystem&) = delete;
  /// Discover SD card fonts and load user's saved selection. Call once during setup.
  /// small/ui10/ui12 are the built-in UI families a UI Font replaces and falls back to.
  void begin(GfxRenderer& renderer, const EpdFontFamily& small, const EpdFontFamily& ui10, const EpdFontFamily& ui12);

  // UI Font (Settings > Display): a vector SD family drawn at the three UI font ids. PSRAM
  // boards only — the font file is read whole into PSRAM, so no SD handle stays open.
  static constexpr bool uiFontSupported() {
#if CROSSPOINT_VECTOR_FONTS && defined(BOARD_HAS_PSRAM)
    return true;
#else
    return false;
#endif
  }
  /// Bind the UI font ids to `name` ("" = built-in). On any failure the built-ins stay bound
  /// and false is returned. The caller holds RenderLock after startup.
  bool applyUiFont(GfxRenderer& renderer, const char* name);
  // The last UIFONT log line: why the last applyUiFont refused, when it did.
  static const char* lastUiFontMessage();
  const std::string& activeUiFontName() const { return activeUiFontName_; }
  /// Load the UI Font faces the reader bars' text sizes below 8 pt need, and drop the rest.
  /// Call after applyUiFont and after a bar's text size changes; the caller holds RenderLock.
  void syncStatusBarFonts(GfxRenderer& renderer);
  /// The font id for a bar text size below 8 pt, or 0 when none is loaded (no UI Font).
  int statusBarFontId(uint8_t pointSize) const;
  /// The book's vector family at a bar text size, for a bar set to the book font; 0 when none is
  /// loaded (no PSRAM, or the book's font is built-in or .cpfont).
  int bookBarFontId(uint8_t pointSize) const;

  /// Ensure the correct SD font family is loaded for the current settings.
  /// Call before entering the reader or after settings change.
  /// Also re-discovers if the registry has been marked dirty (e.g. by web upload).
  void ensureLoaded(GfxRenderer& renderer);

  /// Resolve an SD card font ID from family name + point size. Returns the font at that
  /// exact size when it is resident, else the resident size closest to it (which is the
  /// reader-size font when that is all there is), else 0. Used by
  /// CrossPointSettings::getReaderFontId() / getDefinitionFontId().
  int resolveFontId(const char* familyName, uint8_t pointSize) const;

  /// Additively load the CURRENTLY LOADED family at one more point size, so
  /// resolveFontId() can hand out that size (the dictionary renders at its own size
  /// while following the book's family). The size is snapped to the nearest one the family
  /// actually ships — a family converted at sizes that miss the dictionary's 12/14/16/18
  /// slots would otherwise silently keep rendering definitions at the reader's size. No-op
  /// if the snapped size is already resident. Returns the font id, or 0 if the family is
  /// not the loaded one, ships nothing, or the heap cannot afford a second .cpfont's
  /// resident tables — in which case the caller keeps using the reader-size font. Not for
  /// switching families: use ensureLoaded().
  int ensureFontSize(const char* familyName, uint8_t pointSize, GfxRenderer& renderer);
  // A second extra size of the vector reader family, for flashcard text in another language
  // (Text Settings > Cards > Other Font Size). Its own face, so it never takes the dictionary
  // size's slot or a slot of the book's size table. Vector families only; 0 when unavailable.
  // releaseExtraSizes() drops it.
  int ensureCardOtherSize(const char* familyName, uint8_t pointSize, GfxRenderer& renderer);
  // The face ensureCardOtherSize() loaded for `pointSize`, or 0. Look-up only.
  int cardOtherFontId(uint8_t pointSize) const;

  /// Drop additively-loaded sizes from ensureFontSize(), keeping the reader-size font and the
  /// CJK UI fallback sizes. Each extra .cpfont holds session-lifetime per-style tables
  /// (intervals, glyph metadata, kern classes, advance table) in the middle of the heap, so a
  /// dictionary-only size left resident permanently costs contiguous blocks the next book build
  /// needs. Call when leaving the reader; ensureFontSize() reloads on the next lookup, under its
  /// own heap gate.
  void releaseExtraSizes(GfxRenderer& renderer);

  /// SD-log where PSRAM and internal heap stand, with the cache bytes of every TTF face
  /// (temporary diagnostic: MEM: fonts <tag>).
  void logFontMemory(const char* tag) const;

  /// Free the PSRAM block caches behind the streamed TTF sources (under FreeType's lock, so no
  /// read is in flight). Reads then go to SD as before. Called when PSRAM runs short.
  void releaseFontBlockCaches();

  /// Drop the book-size copies of the reader TTF (BookFontSizes), so the next layout loads the
  /// sizes it needs afresh. Call under the render lock when a book setting changes which sizes
  /// its lines use.
  void releaseBookSizes(GfxRenderer& renderer);

  /// Load an arbitrary SD font family (NOT the current selection) so a settings
  /// preview can render it, returning its font ID (0 on failure). The manager holds
  /// one family resident, so this unloads the current one; call ensureLoaded() to
  /// restore the user's selection afterwards. No-op fast path if already loaded.
  int loadFamilyForPreview(const char* familyName, uint8_t pointSize, GfxRenderer& renderer);

  /// Unload the currently resident SD font family (interval / kern / glyph-metadata
  /// tables, ~10KB+ for a 4-style family) and unregister it from the renderer. Used to
  /// reclaim contiguous heap before a heap-critical operation (the font-download HTTPS
  /// handshake + redirect header parse). Safe when no SD font is needed on screen; call
  /// ensureLoaded() — or just reboot, as FontDownloadActivity does — to restore it.
  void unloadFonts(GfxRenderer& renderer) { manager_.unloadAll(renderer); }

  /// Access the registry (e.g. for settings UI to enumerate available fonts).
  const SdCardFontRegistry& registry() const { return registry_; }

  /// Non-const access to the registry (for FontInstaller).
  SdCardFontRegistry& registry() { return registry_; }

  /// Mark the registry as needing re-discovery.
  /// Thread-safe: can be called from the web server task.
  void markRegistryDirty() { registryDirty_.store(true, std::memory_order_release); }

  /// If the registry is dirty, re-scan the SD card now and clear the flag.
  /// Used by the web UI so uploaded/deleted fonts appear in the list
  /// without waiting for the reader activity to run ensureLoaded().
  void refreshIfDirty() {
    if (registryDirty_.exchange(false, std::memory_order_acquire)) {
      registry_.discover();
    }
  }

 private:
  // Load the active SD family at the built-in UI point sizes and register each
  // as a size-matched CJK fallback for the corresponding UI font, so CJK book
  // titles/list rows render at the same size as the surrounding Latin UI text.
  // No-op when no SD family is loaded. Safe to call repeatedly (sizes already
  // loaded are reused).
  void setupUiFallbacks(GfxRenderer& renderer);
  // The family setupUiFallbacks() last registered. A font preview loads another family in its
  // place (unloadAll clears every fallback), so a later ensureLoaded() that finds the wanted
  // family already resident must re-register them rather than return early.
  std::string uiFallbacksFamily_;

#if CROSSPOINT_VECTOR_FONTS
  // --- Vector (.ttf/.otf) font path (FreeInkFont via TtfEpdFont) -------------
  // Load/refresh the selected TTF family at the current reader size, register
  // it with the renderer, and track it so ensureSdCardFontReady() rebuilds its
  // glyph set per page. registryWasDirty forces a reload even if unchanged.
  void loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, bool registryWasDirty);
  // loadTtfFamily's body at an explicit size, touching no settings (also serves the font preview).
  void loadTtfFace(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, bool registryWasDirty, uint8_t size);
  // Unregister + free the active TTF font (and its UI-size fallbacks), if any.
  void unloadTtf(GfxRenderer& renderer);
  // Drop the dictionary-size face from ensureFontSize(), if any.
  void releaseTtfDict(GfxRenderer& renderer);
  void releaseTtfCardOther(GfxRenderer& renderer);
  // Extra sizes of the reader TTF for a book's own text sizes (BookFontSizes). loadBookSize loads
  // one and returns its font id (0 when it cannot); resetBookSizes frees them all and points the
  // size table at the reader face as it is now.
  int loadBookSize(uint8_t pt);
  static int loadBookSizeThunk(void* ctx, uint8_t pt);
  void resetBookSizes(GfxRenderer& renderer);
  // Register the loaded TTF at each built-in UI size as a script fallback, so UI
  // text (book titles, list rows, menus, status bar) in scripts the built-in
  // fonts lack renders in the chosen TTF. Mirrors setupUiFallbacks for .cpfont.
  void setupTtfUiFallbacks(GfxRenderer& renderer);
  // Open one style source file (resident if small, streamed if large) into
  // ttfSources_[style]. Returns false on open/read failure.
  bool openTtfSource(uint8_t style, const std::string& path);
  // Register every present source with `font` (shared bytes / file handles).
  void addTtfSources(TtfEpdFont& font);
  // Close/free all style sources.
  void freeTtfSources();
  // ReadFn for streamed sources: serves the PSRAM prefix cache first, SD after.
  static unsigned long prefixRead(void* ctx, unsigned long offset, unsigned char* buffer, unsigned long count);
#endif  // CROSSPOINT_VECTOR_FONTS

  SdCardFontRegistry registry_;
  SdCardFontManager manager_;
  std::atomic<bool> registryDirty_{false};

  // Extra .cpfont sizes of the reader family for a book's own text sizes (BookFontSizes), on every
  // board. syncCpBookSizes points the size table at the resident reader .cpfont; the ids are kept
  // through releaseExtraSizes (dictionary exit) and unloaded by releaseBookSizes.
  void syncCpBookSizes(GfxRenderer& renderer);
  void unloadCpBookSizes(GfxRenderer& renderer);
  int loadCpBookSize(uint8_t pt);
  static int loadCpBookSizeThunk(void* ctx, uint8_t pt);
  static uint8_t snapCpBookSizeThunk(void* ctx, uint8_t pt);
  static constexpr int MAX_CP_BOOK_SIZES = 3;
  int cpBookIds_[MAX_CP_BOOK_SIZES] = {};
  int cpBookCount_ = 0;
  int cpBookReaderId_ = 0;  // the reader .cpfont the size table serves; 0 = none
  GfxRenderer* cpBookRenderer_ = nullptr;

#if CROSSPOINT_VECTOR_FONTS
  struct TtfSource {
    // Resident form: the whole file. Streamed form: a PSRAM prefix cache of the
    // file head (cmap/loca/hmtx) — empty when PSRAM couldn't fund it.
    freeink::font::PsramVector<uint8_t> bytes;
    HalFile file;  // open handle (streamed form)
    // Streamed form: PSRAM block cache for reads past the prefix (glyf outlines), 4-way set
    // associative, least recently used out. Every read comes from FreeType under FtFont's
    // library lock, so the cache needs none of its own. Empty when PSRAM could not fund it.
    uint8_t* blocks = nullptr;
    uint32_t* blockTag = nullptr;  // block index + 1; 0 = empty
    uint32_t* blockUse = nullptr;  // useClock at last hit
    uint32_t blockSets = 0;
    uint32_t useClock = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;
    bool streamed = false;
    // Streamed bold/italic sources defer the prefix read to their first read (warmStreamedSource):
    // a page with no bold never pays the ~0.4 s 1 MB read at book open.
    bool warmPending = false;
    uint8_t style = 0;  // 0=regular, 1=bold, 2=italic, 3=bold-italic
    unsigned long size = 0;
    bool present = false;
    int8_t blob = -1;  // resident form held in blobs_ (shared with the UI font), else in `bytes`
  };
  // Read the streamed source's prefix into PSRAM (and, when `withBlockCache`, set up its block cache).
  static void warmStreamedSource(TtfSource& s, bool withBlockCache);
  // prefixRead's path past the prefix when the source has a block cache.
  static unsigned long blockRead(TtfSource& s, unsigned long offset, unsigned char* buffer, unsigned long count);

  // Active TTF font (at most one reader-size vector family loaded at a time).
  std::unique_ptr<TtfEpdFont> ttf_;
  // Up to 4 style sources: 0=regular (required), 1=bold, 2=italic, 3=bold-italic.
  TtfSource ttfSources_[4];
  std::string ttfFamily_;     // loaded vector family name ("" = none)
  int ttfFontId_ = 0;         // renderer font id for ttf_ (0 = none)
  uint8_t ttfPointSize_ = 0;  // size ttf_ was built at
  int8_t ttfTextWeight_ = 0;  // text weight ttf_ (and ttfDict_) were built at
  // UI-size TTF fallbacks (share ttfSources_); parallel to their renderer font ids.
  std::vector<std::unique_ptr<TtfEpdFont>> ttfUi_;
  std::vector<int> ttfUiIds_;
  // Dictionary-size face from ensureFontSize() (shares ttfSources_); 0 id = none.
  std::unique_ptr<TtfEpdFont> ttfDict_;
  int ttfDictId_ = 0;
  uint8_t ttfDictSize_ = 0;
  // Flashcard other-language size from ensureCardOtherSize() (shares ttfSources_); 0 id = none.
  std::unique_ptr<TtfEpdFont> ttfCardOther_;
  int ttfCardOtherId_ = 0;
  uint8_t ttfCardOtherSize_ = 0;
  // Book-size faces from loadBookSize() (share ttfSources_); parallel to their renderer font ids.
  std::vector<std::unique_ptr<TtfEpdFont>> ttfBook_;
  std::vector<int> ttfBookIds_;
  // The renderer the size table loads into (set by resetBookSizes).
  GfxRenderer* bookSizeRenderer_ = nullptr;

  struct PsramFree {
    void operator()(uint8_t* p) const;
  };
  // A whole font file resident in PSRAM, shared by path: the UI font and the book font
  // naming the same file hold one copy. Freed when the last holder releases it.
  struct FontBlob {
    std::unique_ptr<uint8_t, PsramFree> data;
    uint32_t len = 0;
    uint8_t refs = 0;
    std::string path;
  };
  static constexpr int kMaxBlobs = 6;  // UI regular + bold, book's 4 styles
  FontBlob blobs_[kMaxBlobs];
  int findBlob(const char* path, size_t len) const;
  // Returns the blob holding `path` (reading it from `f` when none does yet), -1 on failure.
  int acquireBlob(const char* path, HalFile& f, size_t len);
  void releaseBlob(int8_t& index);

  bool loadUiFont(GfxRenderer& renderer, const char* name);
  void unloadUiFont(GfxRenderer& renderer);
  // Resident regular (0) and bold (1) files of the UI font, as blobs_ indices; the faces borrow them.
  int8_t uiBlob_[2] = {-1, -1};
  // One face per UI font id (small, UI 10, UI 12), and the id each one's built-in moved to.
  std::unique_ptr<TtfEpdFont> uiTtf_[3];
  int uiBuiltinIds_[3] = {};
  // Reader bar faces below the built-in 8 pt, index = point size - kBarMinPt. They borrow uiBlob_.
  static constexpr uint8_t kBarMinPt = 6;
  static constexpr int kBarFaceCount = 2;
  std::unique_ptr<TtfEpdFont> barTtf_[kBarFaceCount];
  int barIds_[kBarFaceCount] = {};
  void unloadStatusBarFonts(GfxRenderer& renderer);
  void dropStatusBarFace(GfxRenderer& renderer, int index);
  // Gives each bar face the book family's CJK at its own size, as setupUiFallbacks does for the UI ids.
  void registerStatusBarFallbacks(GfxRenderer& renderer);
  // The same for a vector (.ttf) book family: one book-font face per bar face, sharing ttfSources_.
  std::unique_ptr<TtfEpdFont> ttfBar_[kBarFaceCount];
  int ttfBarIds_[kBarFaceCount] = {};
  void bindTtfBarFallbacks(GfxRenderer& renderer);
  void dropTtfBarFallback(GfxRenderer& renderer, int index);
  // Book-font faces for bars set to the book font, one per distinct bar text size (share ttfSources_).
  std::unique_ptr<TtfEpdFont> ttfBarBook_[2];
  int ttfBarBookIds_[2] = {};
  uint8_t ttfBarBookPt_[2] = {};
  void syncBookBarFaces(GfxRenderer& renderer);
  void dropBookBarFace(GfxRenderer& renderer, int index);
#endif  // CROSSPOINT_VECTOR_FONTS
  const EpdFontFamily* builtinUi_[3] = {};
  std::string activeUiFontName_;
};

// Global SD card font system instance (defined in main.cpp).
extern SdCardFontSystem sdFontSystem;
