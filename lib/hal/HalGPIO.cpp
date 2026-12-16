#include <BatteryMonitor.h>
#include <HalGPIO.h>
#include <Logging.h>
#include <PowerManager.h>
#include <Preferences.h>
#include <SPI.h>
#include <Wire.h>
#include <XteinkDetect.h>
#include <esp_rtc_time.h>
#include <esp_sleep.h>
#include <soc/usb_serial_jtag_struct.h>

#include <atomic>

// Global HalGPIO instance
HalGPIO gpio;

namespace X3GPIO {

bool readI2CReg16LE(uint8_t addr, uint8_t reg, uint16_t* outValue) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) {
    while (Wire.available()) {
      Wire.read();
    }
    return false;
  }
  const uint8_t lo = Wire.read();
  const uint8_t hi = Wire.read();
  *outValue = (static_cast<uint16_t>(hi) << 8) | lo;
  return true;
}

bool readBQ27220CurrentMA(int16_t* outCurrent) {
  uint16_t raw = 0;
  if (!readI2CReg16LE(I2C_ADDR_BQ27220, BQ27220_CUR_REG, &raw)) {
    return false;
  }
  *outCurrent = static_cast<int16_t>(raw);
  return true;
}

}  // namespace X3GPIO

namespace {
constexpr char HW_NAMESPACE[] = "cphw";
constexpr char NVS_KEY_DEV_OVERRIDE[] = "dev_ovr";  // 0=auto, 1=x4, 2=x3
constexpr char NVS_KEY_DEV_CACHED[] = "dev_det";    // 0=unknown, 1=x4, 2=x3

enum class NvsDeviceValue : uint8_t { Unknown = 0, X4 = 1, X3 = 2 };

NvsDeviceValue readNvsDeviceValue(const char* key, NvsDeviceValue defaultValue) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, true)) {
    return defaultValue;
  }
  const uint8_t raw = prefs.getUChar(key, static_cast<uint8_t>(defaultValue));
  prefs.end();
  if (raw > static_cast<uint8_t>(NvsDeviceValue::X3)) {
    return defaultValue;
  }
  return static_cast<NvsDeviceValue>(raw);
}

void writeNvsDeviceValue(const char* key, NvsDeviceValue value) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, false)) {
    return;
  }
  prefs.putUChar(key, static_cast<uint8_t>(value));
  prefs.end();
}

HalGPIO::DeviceType nvsToDeviceType(NvsDeviceValue value) {
  return value == NvsDeviceValue::X3 ? HalGPIO::DeviceType::X3 : HalGPIO::DeviceType::X4;
}

HalGPIO::DeviceType detectDeviceTypeWithFingerprint() {
  // Explicit override for recovery/support:
  // 0 = auto, 1 = force X4, 2 = force X3
  const NvsDeviceValue overrideValue = readNvsDeviceValue(NVS_KEY_DEV_OVERRIDE, NvsDeviceValue::Unknown);
  if (overrideValue == NvsDeviceValue::X3 || overrideValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Device override active: %s", overrideValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(overrideValue);
  }

  const NvsDeviceValue cachedValue = readNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::Unknown);
  if (cachedValue == NvsDeviceValue::X3 || cachedValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Using cached device type: %s", cachedValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(cachedValue);
  }

  // No cache yet: use FreeInk's canonical two-pass X3 fingerprint and persist
  // only confirmed results. Inconclusive probes deliberately remain uncached.
  uint8_t score1 = 0;
  uint8_t score2 = 0;
  const freeink::XteinkVerdict verdict = freeink::detectXteinkVerdict(&score1, &score2);
  LOG_INF("HW", "Xteink probe scores: pass1=%u pass2=%u verdict=%u", score1, score2, static_cast<unsigned>(verdict));

  if (verdict == freeink::XteinkVerdict::X3Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X3);
    return HalGPIO::DeviceType::X3;
  }

  if (verdict == freeink::XteinkVerdict::X4Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X4);
    return HalGPIO::DeviceType::X4;
  }

  // Conservative fallback for first boot with inconclusive probes.
  return HalGPIO::DeviceType::X4;
}

}  // namespace

// Touch controllers whose INT pulses while a report is pending: GT911 (unless the
// INT-wake build owns the pin as a level wake source) and the Picco TMA525C.
#define CROSSPOINT_TOUCH_EDGE_LATCH ((FREEINK_TOUCH_GT911 && !FREEINK_GT911_INT_WAKE) || FREEINK_TOUCH_TMA525C)

#if CROSSPOINT_TOUCH_EDGE_LATCH
namespace {
// Set by the ISR, cleared by consumeTouchEdge() in one atomic exchange so an
// edge arriving between the read and the clear is never lost.
std::atomic<bool> s_touchEdge{false};
void IRAM_ATTR onTouchEdge() { s_touchEdge.store(true, std::memory_order_relaxed); }
}  // namespace
#endif

bool HalGPIO::consumeTouchEdge() {
#if CROSSPOINT_TOUCH_EDGE_LATCH
  return s_touchEdge.exchange(false, std::memory_order_relaxed);
#else
  return false;
#endif
}

void HalGPIO::begin() {
#if FREEINK_MCU_C3
  _deviceType = detectDeviceTypeWithFingerprint();
  BoardConfig::selectDevice(deviceIsX3() ? BoardConfig::Board::XteinkX3 : BoardConfig::Board::XteinkX4);
#else
  _deviceType = DeviceType::X4;
#endif

  // Resolve the per-batch controller before SPI owns the display pins. FreeInk
  // checks the OEM hw_calib/screenType value first, then falls back to its
  // two-pass display-bus probe. Runs on every MCU family: the probe reads its
  // pins from BoardConfig::ACTIVE, so it covers the S3 X4 Pro (SSD1677 ->
  // UC8179/UC8279 batches) as well as the C3 X3/X4, and is a no-op on builds
  // without a probe-capable profile. Must follow selectDevice() above so the
  // probe uses the running board's display pins.
  freeink::applyXteinkDisplayController();

#ifdef CROSSPOINT_DISPLAY_SPI_HZ
  // Bring-up lever for a panel that stalls on BUSY. The X4 Pro profile clocks the
  // panel at 20 MHz where the OEM firmware uses 5 MHz; BoardConfig.h's own note
  // says to drop back if artifacts appear. Set in platformio.local.ini to test a
  // slower clock without editing the SDK.
  BoardConfig::ACTIVE.displaySpiHz = CROSSPOINT_DISPLAY_SPI_HZ;
#endif

#if FREEINK_MCU_C3
  // X3's facade keys panel selection off the sibling board profile, so preserve
  // a detected UC8279 through setDisplayX3().
  if (deviceIsX3() && BoardConfig::ACTIVE.displayController == BoardConfig::DisplayController::UC8279) {
    BoardConfig::selectDevice(BoardConfig::Board::XteinkX3Uc8279);
  }

  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);

  if (deviceIsX4()) {
    pinMode(BAT_GPIO0, INPUT);
    pinMode(UART0_RXD, INPUT);
  }
#endif
  LOG_INF("HW", "Display controller: %u (variant=%02X)", static_cast<unsigned>(BoardConfig::ACTIVE.displayController),
          BoardConfig::ACTIVE.displayControllerVariant);
  inputMgr.begin();
#if CROSSPOINT_TOUCH_EDGE_LATCH
  // Latch the touch INT edge so the idle loop can end its sleep slice on a
  // touch (consumeTouchEdge), as it does on a button.
  {
    const auto controller = BoardConfig::ACTIVE.touch.controller;
    bool latch = false;
#if FREEINK_TOUCH_GT911 && !FREEINK_GT911_INT_WAKE
    latch |= controller == BoardConfig::TouchController::Gt911;
#endif
#if FREEINK_TOUCH_TMA525C
    latch |= controller == BoardConfig::TouchController::Tma525c;
#endif
    if (latch && inputMgr.hasTouch() && BoardConfig::ACTIVE.touch.irq >= 0) {
      attachInterrupt(digitalPinToInterrupt(BoardConfig::ACTIVE.touch.irq), onTouchEdge, CHANGE);
    }
  }
#endif
}

void HalGPIO::update() {
  inputMgr.update();
  uint8_t pressed = 0;
  uint8_t released = 0;
  uint8_t level = 0;
  for (uint8_t i = 0; i <= BTN_POWER; i++) {
    const uint8_t bit = 1 << i;
    if (inputMgr.wasPressed(i)) pressed |= bit;
    if (inputMgr.wasReleased(i)) released |= bit;
    if (inputMgr.isPressed(i)) level |= bit;
  }
  pressedMask = pressed | pumpedPressed;
  releasedMask = released | pumpedReleased;
  levelMask = level;
  pumpedPressed = 0;
  pumpedReleased = 0;
  updateUsbState(millis());
}

void HalGPIO::dropEdges(const uint8_t buttonIndex) {
  if (buttonIndex > BTN_POWER) return;
  const auto keep = static_cast<uint8_t>(~(1u << buttonIndex));
  pressedMask &= keep;
  releasedMask &= keep;
}

void HalGPIO::pumpButtons() {
  // Touch boards: sample the touch controller only. A full update() here would clear the
  // frame's touch one-shots; pumpTouch() parks its edges for the next update() instead.
  if (inputMgr.hasTouch()) {
    inputMgr.pumpTouch();
    return;
  }
  inputMgr.update();
  for (uint8_t i = 0; i <= BTN_POWER; i++) {
    const uint8_t bit = 1 << i;
    if (inputMgr.wasPressed(i)) pumpedPressed |= bit;
    if (inputMgr.wasReleased(i)) pumpedReleased |= bit;
  }
}

void HalGPIO::updateUsbState(const unsigned long now) {
  // SOF-based host-link sampling (see the member comment). A cheap register
  // read, so it runs at its own short cadence on both devices and is never
  // behind the I2C throttle below — a fresh enumeration must cancel light
  // sleep within a poll or two, or the next slice kills the CDC link again.
  if (sofLastSampleMs == 0 || now - sofLastSampleMs >= SOF_SAMPLE_MS) {
    const auto sof = static_cast<uint16_t>(USB_SERIAL_JTAG.fram_num.sof_frame_index);
    usbSofActive = (sof != lastSofFrameIndex);
    lastSofFrameIndex = sof;
    sofLastSampleMs = now;
  }

  // Throttle the X3's I2C-based USB detection; see USB_POLL_X3_MS. First call
  // (usbLastPollMs == 0) always polls so boot state is correct. The combined
  // verdict below is still recomputed every call so a SOF-detected attach is
  // not held back by the throttle window.
  if (usbLastPollMs == 0 || !deviceIsX3() || now - usbLastPollMs >= USB_POLL_X3_MS) {
    usbLastPollMs = now;
    usbElectricalConnected = isUsbElectricalConnected();
  }
  const bool connected = usbSofActive || usbElectricalConnected;
  usbStateChanged = (connected != lastUsbConnected);
  lastUsbConnected = connected;
}

void HalGPIO::pollUsbState() {
  // Wait out the SOF sample floor so the comparison sees a real frame delta:
  // two reads inside one USB frame compare equal and read as "no host".
  const unsigned long elapsed = millis() - sofLastSampleMs;
  if (sofLastSampleMs != 0 && elapsed < SOF_SAMPLE_MS) {
    delay(SOF_SAMPLE_MS - elapsed);
  }
  updateUsbState(millis());
}

bool HalGPIO::wasUsbStateChanged() const { return usbStateChanged; }

bool HalGPIO::readBatteryTempDeciC(int16_t& out) const {
  if (!deviceIsX3()) return false;
  uint16_t raw = 0;
  if (!X3GPIO::readI2CReg16LE(I2C_ADDR_BQ27220, BQ27220_TEMP_REG, &raw)) return false;
  out = static_cast<int16_t>(static_cast<int32_t>(raw) - 2732);
  return true;
}

void HalGPIO::prepareForDeepSleep() {
  if (!inputMgr.prepareForDeepSleep()) LOG_ERR("GPIO", "Failed to put touch controller to sleep");
}

bool HalGPIO::isPressed(uint8_t buttonIndex) const {
  return buttonIndex <= BTN_POWER && (levelMask >> buttonIndex) & 1;
}

bool HalGPIO::wasPressed(uint8_t buttonIndex) const {
  return buttonIndex <= BTN_POWER && (pressedMask >> buttonIndex) & 1;
}

bool HalGPIO::wasAnyPressed() const { return pressedMask != 0; }

bool HalGPIO::wasReleased(uint8_t buttonIndex) const {
  return buttonIndex <= BTN_POWER && (releasedMask >> buttonIndex) & 1;
}

bool HalGPIO::wasAnyReleased() const { return releasedMask != 0; }

bool HalGPIO::isDebouncePending() const { return inputMgr.isDebouncePending(); }

bool HalGPIO::rawInputActive() {
  if (inputMgr.isPowerButtonPhysicallyPressed()) return true;
  InputManager::ButtonAdcSample g1{}, g2{};
  inputMgr.readButtonAdc(g1, g2);
  // The Xteink ladder idles at the ADC full-scale rail (~4095); every button band sits below 3900.
  constexpr int kIdleRailMin = 4000;
  return (g1.raw >= 0 && g1.raw < kIdleRailMin) || (g2.raw >= 0 && g2.raw < kIdleRailMin);
}

unsigned long HalGPIO::getHeldTime() const { return inputMgr.getHeldTime(); }

unsigned long HalGPIO::getPowerButtonHeldTime() const { return inputMgr.getPowerButtonHeldTime(); }

bool HalGPIO::hasTouch() const { return inputMgr.hasTouch(); }

bool HalGPIO::isTouchContactDown() const { return inputMgr.isTouchPressed(); }

bool HalGPIO::hasHomeKey() const { return BoardConfig::hasHomeKey(); }

bool HalGPIO::wasHomeKeyPressed() const { return inputMgr.wasHomeKeyPressed(); }

bool HalGPIO::wasHomeKeyTapped() const { return inputMgr.wasHomeKeyTapped(); }

bool HalGPIO::wasHomeKeyLongPressed() const { return inputMgr.wasHomeKeyLongPressed(); }

bool HalGPIO::wasTouchTap(float& nx, float& ny) const { return inputMgr.wasTouchTap(nx, ny); }

bool HalGPIO::wasTouchDown(float& nx, float& ny) const { return inputMgr.wasTouchPressedAt(nx, ny); }

bool HalGPIO::wasTouchReleased() const { return inputMgr.wasTouchReleased(); }

bool HalGPIO::isTouchTapCandidate(float& nx, float& ny, unsigned long& heldMs) const {
  return inputMgr.isTouchTapCandidate(nx, ny, heldMs);
}

bool HalGPIO::isTouchHeldAt(float& nx, float& ny) const { return inputMgr.isTouchHeldAt(nx, ny); }

bool HalGPIO::isTouchContactAt(float& nx, float& ny) const { return inputMgr.isTouchContactAt(nx, ny); }

bool HalGPIO::wasTouchLongPress(float& nx, float& ny) const { return inputMgr.wasTouchLongPress(nx, ny); }

void HalGPIO::suppressTouchContact() { inputMgr.suppressTouchContact(); }

unsigned long HalGPIO::lastTouchHeldMs() const { return inputMgr.lastTouchHeldMs(); }

bool HalGPIO::wasSwipe(float& nxStart, float& nyStart, float& nxEnd, float& nyEnd) const {
  return inputMgr.wasSwipe(nxStart, nyStart, nxEnd, nyEnd);
}

bool HalGPIO::wasTouchActivity() const { return inputMgr.wasTouchActivity(); }

void HalGPIO::setSharedConfirmPowerShortPressEmitsPower(const bool enabled) {
  InputManager::setSharedConfirmPowerShortPressEmitsPower(enabled);
}

bool HalGPIO::hasButton(const uint8_t buttonIndex) const {
  const auto& b = BoardConfig::ACTIVE.input;
  switch (buttonIndex) {
    case BTN_BACK:
      return b.back != BoardConfig::PIN_UNASSIGNED;
    case BTN_CONFIRM:
      return b.confirm != BoardConfig::PIN_UNASSIGNED;
    case BTN_LEFT:
      return b.left != BoardConfig::PIN_UNASSIGNED;
    case BTN_RIGHT:
      return b.right != BoardConfig::PIN_UNASSIGNED;
    case BTN_UP:
      return b.up != BoardConfig::PIN_UNASSIGNED;
    case BTN_DOWN:
      return b.down != BoardConfig::PIN_UNASSIGNED;
    case BTN_POWER:
      return b.power != BoardConfig::PIN_UNASSIGNED;
    default:
      return false;
  }
}

bool HalGPIO::hasEdgeSideButtons() const {
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4Pro;
}

bool HalGPIO::isXteinkDevice() const {
  // XteinkX3Uc8279 is the same board as XteinkX3 with a UC8279 panel controller
  // (see BoardConfig XTEINK_X3_UC8279) — it must count as an Xteink device too.
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4;
}

bool HalGPIO::verifyPowerButtonWakeup() {
  // Boards without a power button (or M5Paper's latch circuit) cannot verify a hold; treat
  // the wake as valid. M5Paper v1.1 joins them: the classic ESP32's reset-to-setup() latency
  // exceeds a normal wheel click, so a click wake is always released before this samples and
  // verification would re-sleep on every wake. Its wheel has hard external pull-ups, so the
  // ghost-wake debounce this implements is not needed there.
  if (BoardConfig::isPaperMono() || BoardConfig::isM5PaperV11() || BoardConfig::ACTIVE.input.power < 0) {
    return true;
  }
#if defined(FREEINK_DEVICE_M5PAPER) && FREEINK_DEVICE_M5PAPER
  return true;
#endif
  // Waking takes a deliberate HOLD, not a tap: poll the pad until POWER_WAKE_HOLD_MS of
  // unbroken press has passed, and report false the moment it reads released. The caller
  // runs this before the frontlight and the panel come up, so a tap (in a bag, in a
  // pocket) returns to deep sleep without lighting anything.
  //
  // The threshold mirrors the hold the sleep gesture asks for
  // (CrossPointSettings::getPowerButtonDuration()), so one press length means "change
  // power state" in both directions; it is a constant because settings are not loaded
  // this early.
  //
  // On an Xteink cold boot the button is what powers the chip until firmware latches it,
  // so the time from power-on to here (bootloader, image check, early setup) was already
  // held and counts toward the hold. The RTC counter starts at power-on; on a deep-sleep
  // wake it has been running through the sleep, so it is only trusted on POWERON.
  // MIN_POLL_MS keeps a short check of its own so a press that is already releasing
  // still reads as a tap.
  constexpr unsigned long POWER_WAKE_HOLD_MS = 400;
  constexpr unsigned long MIN_POLL_MS = 100;
  // One released sample mid-hold can be contact bounce; confirm it before giving up.
  constexpr unsigned long RELEASE_CONFIRM_MS = 8;
  wakeHold = WakeHoldTiming{};
  if (esp_reset_reason() == ESP_RST_POWERON && coldBootImpliesPowerButton()) {
    wakeHold.preSetupMs = static_cast<unsigned long>(esp_rtc_get_time_us() / 1000);
  }
  wakeHold.requiredMs =
      wakeHold.preSetupMs >= POWER_WAKE_HOLD_MS - MIN_POLL_MS ? MIN_POLL_MS : POWER_WAKE_HOLD_MS - wakeHold.preSetupMs;
  if (!inputMgr.isPowerButtonPhysicallyPressed()) return false;  // already released: a tap
  const unsigned long holdStart = millis();
  while (millis() - holdStart < wakeHold.requiredMs) {
    delay(2);
    inputMgr.update();  // keep the debouncer (and the power-button press timestamps) warm
    if (!inputMgr.isPowerButtonPhysicallyPressed()) {
      delay(RELEASE_CONFIRM_MS);
      if (!inputMgr.isPowerButtonPhysicallyPressed()) {
        wakeHold.polledMs = millis() - holdStart;
        return false;
      }
    }
  }
  wakeHold.polledMs = millis() - holdStart;
  return inputMgr.isPowerButtonPhysicallyPressed();
}

bool HalGPIO::isUsbConnected() const {
  // Recent SOF activity means an enumerated host regardless of what the
  // electrical check says (false at boot until update() has sampled twice).
  return usbSofActive || isUsbElectricalConnected();
}

bool HalGPIO::isUsbElectricalConnected() const {
  if (deviceIsX3()) {
    // X3: infer USB/charging via BQ27220 Current() register (0x0C, signed mA).
    // Positive current means charging. Misses a data-only cable and a full
    // battery — the SOF check in update() covers those.
    for (uint8_t attempt = 0; attempt < 2; ++attempt) {
      int16_t currentMa = 0;
      if (X3GPIO::readBQ27220CurrentMA(&currentMa)) {
        return currentMa > 0;
      }
      delay(2);
    }
    return false;
  }
  if (BoardConfig::ACTIVE.usbDetect >= 0) {
    return digitalRead(BoardConfig::ACTIVE.usbDetect) == HIGH;
  }
  // No digital USB-detect line (e.g. Sticky, whose PWR_IN_VOLT is an analog
  // divider): infer external power from charging state instead. BatteryMonitor
  // picks the board's best source — charger IC status, gauge Current() sign, or
  // a /STAT pin — and reports false on boards with no battery telemetry at all.
  // Caveat: charge termination at 100% reads as "not connected".
  static const BatteryMonitor battery;
  return battery.isCharging();
}

bool HalGPIO::coldBootImpliesPowerButton() const {
  // Xteink-style power topology: the power button energizes the rail until
  // firmware latches it, so a no-USB POWERON can only be a still-held button
  // boot, and plugging USB into an off device should charge-sleep, not boot.
  // Everything else boots on any cold boot: boards with no USB detection at
  // all (M5Paper v1.1, PaperColor, Murphy, de-link) would misread USB and
  // post-flash boots as battery button boots, and STAT-only boards like the
  // EEGO A4 misread them the same way once the charger terminates at 100%
  // (STAT inactive reads as "no USB").
  return isXteinkDevice() || BoardConfig::isPaperMono() || BoardConfig::isSticky();
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  const auto wakeupCause = esp_sleep_get_wakeup_cause();
  const auto resetReason = esp_reset_reason();

  const bool usbConnected = isUsbConnected();

  if (resetReason == ESP_RST_DEEPSLEEP &&
      (wakeupCause == ESP_SLEEP_WAKEUP_GPIO || wakeupCause == ESP_SLEEP_WAKEUP_EXT1)) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && !usbConnected &&
      coldBootImpliesPowerButton()) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_UNKNOWN && usbConnected) {
    return WakeupReason::AfterFlash;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && usbConnected) {
    return WakeupReason::AfterUSBPower;
  }
  return WakeupReason::Other;
}
