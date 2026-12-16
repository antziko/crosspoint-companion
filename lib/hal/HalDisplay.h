#pragma once
#include <Arduino.h>
#include <EInkDisplay.h>

class HalDisplay {
 public:
  // Controller of the driver chosen at boot (null if the driver does not say).
  const char* controllerName() const { return einkDisplay.getControllerName(); }
  // True while book pages are presented; panels with a reading waveform use it.
  void setReaderRefresh(bool reading) { einkDisplay.setReaderRefresh(reading); }
  // True asks text-overlay gray passes for every gray level (image pages).
  void setDarkHeldDrive(uint8_t mode) { einkDisplay.setDarkHeldDrive(mode); }
  void setOverlayFullTone(bool fullTone) { einkDisplay.setOverlayFullTone(fullTone); }
  void setFastFrames(uint8_t frames) { einkDisplay.setFastFrames(frames); }
  void setGrayLutTest(uint8_t mode) { einkDisplay.setGrayLutTest(mode); }
  // True when the panel joins the B/W base and the gray planes in one waveform (X4 Pro
  // one-pass text AA while reading): the base is stashed, displayGrayBuffer() commits both.
  using GrayscaleMode = freeink::GrayscaleMode;
  // What a gray pass in `mode` can do on this panel; supported() is false when it has none.
  freeink::GrayscaleCapabilities grayscaleCapabilities(GrayscaleMode mode = GrayscaleMode::Overlay) const {
    return einkDisplay.grayscaleCapabilities(mode);
  }
  bool combinedGrayscaleBase() const {
    return einkDisplay.grayscaleCapabilities().base == freeink::GrayscaleBase::Combined;
  }

  // Constructor with pin configuration
  HalDisplay();

  // Destructor
  ~HalDisplay();

  // Refresh modes
  enum RefreshMode {
    FULL_REFRESH,  // Full refresh with complete waveform
    HALF_REFRESH,  // Half refresh (1720ms) - balanced quality and speed
    FAST_REFRESH,  // Fast refresh using custom LUT
    // Clean full-frame repaint: same panel waveform as HALF_REFRESH, but WITHOUT the X3
    // resync the three methods below force on every HALF. Use it to erase a popup or toast
    // this code drew — the case where the panel needs every pixel driven from scratch, but
    // not the cover-transition-grade deep sync.
    //
    // Why it is a distinct mode rather than a flag: the X3 branches test `== HALF_REFRESH`
    // explicitly, so a separate value bypasses them by construction and no existing HALF
    // caller changes behaviour. On X4 and every non-X3 board this IS HALF_REFRESH, because
    // the branch never fired there.
    //
    // Cost on X3, measured (opds_debug.txt, dictionary definition first paint): the forced
    // resync runs three panel passes for 3203ms; this runs one.
    SCRUB_REFRESH
  };

  // Pass seamless=true on any path where the panel already shows the
  // content it should after begin() returns (silent reboot's popup,
  // sleep-wake with a restored buffer). Skips the wakeup-gated
  // requestResync() and defuses the SDK's X3 _x3InitialFullSyncsRemaining
  // counter; otherwise the first two paints get promoted to FULL
  // (~770ms each on X3).
  void begin(bool seamless = false);

  // Display dimensions
  static constexpr uint16_t DISPLAY_WIDTH = EInkDisplay::DISPLAY_WIDTH;
  static constexpr uint16_t DISPLAY_HEIGHT = EInkDisplay::DISPLAY_HEIGHT;
  static constexpr uint16_t DISPLAY_WIDTH_BYTES = DISPLAY_WIDTH / 8;
  static constexpr uint32_t BUFFER_SIZE = DISPLAY_WIDTH_BYTES * DISPLAY_HEIGHT;

  // Frame buffer operations
  void clearScreen(uint8_t color = 0xFF) const;
  void drawImage(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                 bool fromProgmem = false) const;
  void drawImageTransparent(const uint8_t* imageData, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                            bool fromProgmem = false) const;

  void displayBuffer(RefreshMode mode = RefreshMode::FAST_REFRESH, bool turnOffScreen = false);
  // Non-blocking refresh (shadow-free): starts the panel waveform and returns
  // while the panel refreshes on its own. The framebuffer must stay untouched
  // until waitRefreshComplete(), and the caller must rebuild the differential
  // baseline before the next differential update (the tiled grayscale cleanup
  // does). Panels without deferral fall back to a blocking refresh.
  void displayBufferAsync(RefreshMode mode = RefreshMode::FAST_REFRESH);
  // Block until a pending deferred refresh completes (no-op when none is).
  void waitRefreshComplete();
  // True when displayBufferAsync() genuinely overlaps (panel driver defers);
  // false where it falls back to a blocking refresh.
  bool supportsAsyncRefresh() const;
  // True when an ordinary deferred B/W refresh is suitable as the base for a
  // grayscale pass. X3 needs its controller-specific grayscale base waveform.
  bool supportsAsyncGrayscaleBase() const;
  void refreshDisplay(RefreshMode mode = RefreshMode::FAST_REFRESH, bool turnOffScreen = false);
  // Push only the rectangle (x,y,w,h) — native panel coordinates, x and w must
  // be multiples of 8. On X4 this is a true sub-rectangle refresh that leaves the
  // rest of the panel untouched; on X3 it falls back to a full FAST_REFRESH.
  // EXPERIMENTAL: safe for single isolated refreshes; avoid rapid consecutive calls.
  void displayWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool turnOffScreen = false);

  // Output polarity. The framebuffer stays in normal polarity; inversion is applied by
  // the display driver on the way to the panel, so night mode costs no extra buffer.
  void setInverted(bool inverted);
  bool toggleInverted();
  bool isInverted() const;

  // Power management
  void deepSleep();
  // How light the panel's four image gray levels look (black, dark, light, white; 0-255).
  void imageGrayLevels(uint8_t levels[4]) const { einkDisplay.imageGrayLevels(levels); }
  // Measures and records VCOM_DC where the panel supports it (EEGO A4). Takes
  // several seconds and disturbs the image on screen: redraw afterwards.
  void refreshVcom() { einkDisplay.refreshVcom(); }
#if FREEINK_DEVICE_EEGO_A4
  uint8_t calibrateVcom() { return einkDisplay.calibrateVcom(); }
#endif
  // Park the panel's analog domain (its DC-DC / driver rails) while nothing is queued,
  // leaving the controller's logic and RAM up so the next paint only pays a power-on.
  // No-op on panels that already power down after each refresh. The image on the glass
  // is unaffected -- e-ink holds without power; what it removes is the standing bias
  // that sets image retention when one frame is displayed for a long time.
  void controllerIdle();

  // Install the slice hook that replaces the BUSY poll delay on proven-long
  // waits (see EpdBus::setBusyWaitSliceHook for the contract)
  void setBusyWaitSliceHook(bool (*sliceHook)(int8_t busyPin, uint8_t busyLevel));

  // Access to frame buffer
  uint8_t* getFrameBuffer() const;

  // Lend the framebuffer's ~48 KB STORAGE to a memory-hungry phase (chapter
  // builds) without freeing it: the allocation never moves, so repeated loans
  // cannot fragment the heap (free+realloc measurably did). No display calls
  // between lend and return; the panel keeps its last refreshed image. The
  // buffer comes back white — redraw fully. Returns nullptr if already lent.
  uint8_t* lendFrameBufferStorage(uint32_t* sizeOut);
  void returnFrameBufferStorage();

  // X3 grayscale preconditioning (OEM "AA-pre-BW(mid)" settle pass), windowed
  // to the gray region in physical panel coordinates (no-arg = full frame).
  // Call after the BW base frame is displayed and before the grayscale planes
  // are written; no-op on X4. See EInkDisplay::preconditionGrayscale.
  void preconditionGrayscale();
  void preconditionGrayscale(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows. On X3, HALF fallback first requests a resync to match
  // displayBuffer(HALF); FAST fallback keeps the OEM differential base waveform
  // ("AA-pre-BW(mid)"). Other panels display normally with `fallback` mode.
  void displayGrayscaleBase(RefreshMode fallback = HALF_REFRESH, bool turnOffScreen = false);
  // Starts a gray pass in `mode`. Absolute and Direct paint nothing here: the two planes that
  // follow carry every level (black=00, dark=01, light=10, white=11 in MSB/LSB). False when the
  // panel has no such mode.
  bool displayGrayscaleBase(GrayscaleMode mode, RefreshMode fallback = HALF_REFRESH, bool turnOffScreen = false);

  void copyGrayscaleBuffers(const uint8_t* lsbBuffer, const uint8_t* msbBuffer);
  void copyGrayscaleLsbBuffers(const uint8_t* lsbBuffer);
  void copyGrayscaleMsbBuffers(const uint8_t* msbBuffer);
  void cleanupGrayscaleBuffers(const uint8_t* bwBuffer);

  void displayGrayBuffer(bool turnOffScreen = false);

  // Tiled grayscale: stream one band of a plane (lsbPlane selects LSB/MSB RAM)
  // straight to the controller; supportsStripGrayscale() gates the path. See
  // EInkDisplay::writeGrayscalePlaneStrip.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* rows, uint16_t yStart, uint16_t numRows);
  bool supportsStripGrayscale() const;

  // True when running on the X3 (UC81xx) panel.
  bool isX3Mode() const;

  // Runtime geometry passthrough
  uint16_t getDisplayWidth() const;
  uint16_t getDisplayHeight() const;
  uint16_t getDisplayWidthBytes() const;
  uint32_t getBufferSize() const;

 private:
  EInkDisplay einkDisplay;
};

extern HalDisplay display;
