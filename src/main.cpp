#include <Arduino.h>
#include <BitmapHelpers.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <InflateReader.h>
#include <Logging.h>
#include <Memory.h>
#include <MissingGlyphLog.h>
#include <SPI.h>
#include <SdDebugLog.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <nvs.h>
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
#include <BuiltinFontsShared.generated.h>
#else
// Builds and runs, but without the shared tables, compact glyphs or the boot font check.
#warning "share_builtin_tables.py did not run; built-in fonts are unpacked and use more flash"
#include <builtinFonts/all.h>
#endif
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_rtc_time.h>

#include <cstring>
#include <ctime>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "KOReaderCredentialStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SettingsPersistence.h"
#include "SilentRestart.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/boot_sleep/SleepImageReviewActivity.h"
#include "activities/reader/EpubReaderTranslationActivity.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/NtpBgState.h"
#include "network/WifiEventLog.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "util/BatteryLog.h"
#include "util/ButtonNavigator.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/HangTrace.h"
#include "util/PluginEvents.h"
#include "util/ReaderStatusBar.h"
#include "util/ScreenCalibration.h"
#include "util/ScreenRefresh.h"
#include "util/ScreenshotUtil.h"
#include "util/SysTaskStacks.h"
#include "util/Timezones.h"
#include "util/TouchDiag.h"

#if FREEINK_DRIVER_UC8279C
namespace freeink {
uint8_t ucVcomFromHistory(uint8_t fallback);  // SDK UcVcom.h (driver-private header)
}  // namespace freeink
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
DictionaryRegistry dictionaryRegistry;
#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) also runs on the Arduino loop task. The
// default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font parsing. This
// runtime override applies even with the prebuilt (dio_opi) core, where
// CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored. Vector-font boards
// only: without TTF the stock loop stack has always sufficed, and non-PSRAM boards need the
// 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());

// Power-button double click timing, shared by the X4 Pro frontlight toggle and the
// button boards' powerDoubleClickAction.
namespace {
constexpr unsigned long POWER_DOUBLE_CLICK_MS = 500;
// Back's window is shorter: a single Back in the reader waits it out before leaving the book.
// Matches the Home key's double tap (HomeButtonInput::DOUBLE_TAP_MS).
constexpr unsigned long BACK_DOUBLE_CLICK_MS = 350;
// How long the frontlight toast stays up. Matches the other toast sites in the firmware
// (DictionaryDefinitionActivity, EpubReaderActivity): long enough to read two words.
constexpr unsigned long FRONTLIGHT_TOAST_MS = 900;
constexpr unsigned long POWER_CLICK_MAX_HOLD_MS = 300;
constexpr unsigned long X4PRO_RECOVERY_SETTLE_MS = 20;
constexpr unsigned long DEFAULT_RECOVERY_SETTLE_MS = 500;
}  // namespace
static unsigned long lastX4ProPowerClickAt = 0;

// Forced past the per-context gate (the reader never enables it); sdCardLogging still gates.
static void logBatteryTrace(const char* line) {
  const bool wasEnabled = SdDebugLog::isEnabled();
  SdDebugLog::setEnabled(true);
  SdDebugLog::log("BAT", "%s", line);
  SdDebugLog::setEnabled(wasEnabled);
}

static unsigned long allowSleepAt = 0;
// A wake hold must never become an in-app power-button action. Boot may finish while the
// button is still held, so swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;

// Fonts
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(14, &notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(12, &notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(16, &notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(18, &notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(8, &smallFont);

// Dictionary pronunciation faces, one per built-in reader size (DictionaryDefinitionActivity
// picks the one whose x-height is closest to the body font's).
EpdFont ipa12Font(&ipa_12_regular);
EpdFontFamily ipa12FontFamily(12, &ipa12Font);
EpdFont ipa14Font(&ipa_14_regular);
EpdFontFamily ipa14FontFamily(14, &ipa14Font);
EpdFont ipaFont(&ipa_16_regular);
EpdFontFamily ipaFontFamily(16, &ipaFont);
EpdFont ipa18Font(&ipa_18_regular);
EpdFontFamily ipa18FontFamily(18, &ipa18Font);

EpdFont ui10MediumFont(&ubuntu_10_medium);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(10, &ui10MediumFont, &ui10BoldFont);

EpdFont ui12MediumFont(&ubuntu_12_medium);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(12, &ui12MediumFont, &ui12BoldFont);

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootSettingsCategory;  // SettingsSection for SETTINGS target
RTC_NOINIT_ATTR uint32_t silentRebootHomeItem;          // HomeMenuItem for HOME target
// LIVE frontlight state carried across the reboot. SETTINGS.frontlightOn is the saved
// PREFERENCE and legitimately diverges from the live state — a wake with Restore Light on
// Wake off leaves the light off while the saved "was on" preference is kept — so the live
// bit rides here instead of being re-derived. Cleared with the magic in setup().
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
// Sleep-frame dwell marker for the ghosting trace. RTC_DATA is zeroed on a cold boot and
// retained across deep sleep, and POSIX time is RTC-backed so it keeps advancing while the
// chip is off -- together they answer the one question a sleep frame raises: it is painted in
// milliseconds but then has to hold for hours with the panel unpowered, and any ghost report
// is only readable against how long it actually held. 0 = no sleep since power-on.
RTC_DATA_ATTR uint32_t sleepFrameEpochS;

constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 2;      // settings (section in silentRebootSettingsCategory)
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 3;  // File Transfer > Join Network
constexpr uint32_t SILENT_REBOOT_TARGET_TRANSLATE = 4;     // page translation (text stashed on SD)
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_TRANSLATE;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;  // bit 0 of silentRebootPayload

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag.
                   // Quick Resume repaints the saved frame; a custom sleep image paints
                   // nothing and leaves the retained image up.
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

// Power the modem all the way down before a soft reset. Callers only WiFi.disconnect()
// (radio left on); leaving it alive across ESP.restart() hangs early boot on X4 — the
// reader's heavy SD/section load after the reboot tips it over, so the device sticks on
// the "Loading" frame. Deep-sleep teardown does this same WIFI_OFF and resumes cleanly.
static void wifiPowerDownForReboot() {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
}

// Every silent-restart entry point arms the reboot through here, so the modem teardown
// and the live-light capture cannot drift apart as targets are added.
static void armSilentReboot(const uint32_t target) {
  wifiPowerDownForReboot();
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

void silentRestart(const HomeMenuItem homeItem) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  silentRebootHomeItem = static_cast<uint32_t>(homeItem);
  LOG_DBG("MAIN", "Silent restart (target=home,item=%d)", static_cast<int>(homeItem));
  // E-ink retains the previous frame until Home's first paint lands (~2-3s).
  // Without an overlay, users don't see the reboot and fire input through to
  // Home. Select on the default selectorIndex=0 then opens the most-recent
  // book, looking like a trampoline back to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  ESP.restart();
}

void silentRestartToReader() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_READER);
  LOG_DBG("MAIN", "Silent restart (target=reader)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  // Deliberately not armSilentReboot(): that tears the modem down and captures the live
  // light for an invisible reboot. Here the panel has already been handed a popup and the
  // USB peripheral is about to be switched back: only the target and the live light matter.
  silentRebootTarget = SILENT_REBOOT_TARGET_HOME;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  silentRebootHomeItem = static_cast<uint32_t>(HomeMenuItem::NONE);
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void silentRestartToSettings(const SettingsSection section) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_SETTINGS);
  silentRebootSettingsCategory = static_cast<uint32_t>(section);
  LOG_DBG("MAIN", "Silent restart (target=settings,section=%d)", static_cast<int>(section));
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  ESP.restart();
}

void silentRestartToTranslation() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_TRANSLATE);
  LOG_DBG("MAIN", "Silent restart (target=translate)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  ESP.restart();
}

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
  // A software reset would cycle the touch/frontlight rails; those boards go into
  // Join Network without the fresh-heap reboot.
  if (gpio.hasTouch()) return;
  armSilentReboot(SILENT_REBOOT_TARGET_JOIN_NETWORK);
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  halClock.persistTimeAcrossReboot();  // X4: carry NTP-synced time across the soft reset
  delay(50);
  ESP.restart();
}

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";
constexpr char FONT_CHECK_STAMP_FILE[] = "/.crosspoint/fontchk.txt";

// Proves the built-in glyph records (compacted by share_builtin_tables.py) expand, index and
// point at their bitmaps exactly as the originals did. Runs once per firmware build, keyed by
// the ELF hash. The result goes to the SD log (FONTCHK) and to FONT_CHECK_STAMP_FILE, which a
// failed check leaves unstamped so it repeats on every boot.
static void checkBuiltinFontsOncePerBuild() {
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
  constexpr size_t BUILD_ID_CHARS = 16;
  char build[BUILD_ID_CHARS + 1] = {};
  esp_app_get_elf_sha256(build, sizeof(build));
  char stamp[BUILD_ID_CHARS + 1] = {};
  if (Storage.readFileToBuffer(FONT_CHECK_STAMP_FILE, stamp, sizeof(stamp), BUILD_ID_CHARS) == BUILD_ID_CHARS &&
      strcmp(stamp, build) == 0) {
    return;
  }

  const unsigned long startMs = millis();
  const BuiltinFontCheckResult result = checkBuiltinFonts(
      builtin_font_check::FACES, sizeof(builtin_font_check::FACES) / sizeof(builtin_font_check::FACES[0]));
  const unsigned long elapsedMs = millis() - startMs;

  char line[160];
  if (result.ok) {
    snprintf(line, sizeof(line), "%s ok faces=%u glyphs=%u ms=%lu", build, static_cast<unsigned>(result.faces),
             static_cast<unsigned>(result.glyphs), elapsedMs);
  } else {
    snprintf(line, sizeof(line), "BAD build=%s face=%s check=%s glyph=%u expected=%u got=%u", build, result.face,
             result.check, static_cast<unsigned>(result.glyph), static_cast<unsigned>(result.expected),
             static_cast<unsigned>(result.actual));
    LOG_ERR("FONTCHK", "%s", line);
  }
  // Forced past the per-context gate, as logBatteryTrace does; sdCardLogging still gates.
  const bool wasEnabled = SdDebugLog::isEnabled();
  SdDebugLog::setEnabled(true);
  SdDebugLog::log("FONTCHK", "%s", line);
  SdDebugLog::setEnabled(wasEnabled);
  Storage.writeFile(FONT_CHECK_STAMP_FILE, line);
#endif
}

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

constexpr pluginevents::DrainLimits SLEEP_DRAIN_LIMITS{4, 15000};

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now -- over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it; the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is skipped on low battery. The join has a 10 s deadline and the drain runs
// within SLEEP_DRAIN_LIMITS; blocking SDK DNS/TCP connect can exceed its
// deadline. A failed join or delivery keeps the previous image, and queued
// events retry on the next drain (at-least-once).
static void deliverSleepPluginEvents() {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // The reader's own reader.exit only fires later, inside goToSleep(), after
  // this drain. Carry the book and progress on sleep.enter itself so a sync
  // handler bound to it pushes current progress on THIS connection.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only sleep.enter:
  // reader.session is queued while reading and delivered on this same sleep.
  if (!pluginevents::wantsConnectAny()) return;
  if (powerManager.getBatteryPercentage() < 20) return;
  const auto cred = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!cred) return;

  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  const unsigned long joinDeadline = millis() + 10000;
  while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
    delay(100);
  }
  if (WiFi.status() == WL_CONNECTED) {
    trustedtime::startSync();
    pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
  } else {
    LOG_DBG("MAIN", "Sleep-event WiFi join timed out; deferring delivery");
  }
}

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  // Light off first: plugin delivery below can hold the device awake for up to 15 s.
  // SETTINGS.frontlightOn keeps the preference for wake.
  if (Frontlight.present()) Frontlight.setOn(false);

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  deliverSleepPluginEvents();

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep it
  // there until the first real reader/home paint replaces it instead of overwriting
  // it with the splash.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  activityManager.goToSleep(fromTimeout);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame left by an earlier sleep must not replace the
    // selected sleep screen during wake by painting the old reader page over it.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  BatteryLog::onSleep(gpio.isUsbConnectedCached());

  halTiltSensor.deepSleep();
  const unsigned long panelOffStartMs = millis();
  display.deepSleep();
  sleepFrameEpochS = static_cast<uint32_t>(time(nullptr));
  SdDebugLog::log("SLP", "panel deepSleep ms=%lu epoch=%lu", millis() - panelOffStartMs,
                  static_cast<unsigned long>(sleepFrameEpochS));
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio);
}

void setupDisplayAndFonts(bool seamless = false) {
  display.begin(seamless);
  // After display.begin(): on the X3 it re-selects the board profile, which would
  // drop a calibration applied earlier.
  screencal::loadAndApply();
  if (BoardConfig::isX4Pro()) {
    // Only the X4 Pro's driver reports measured image gray levels; the others report
    // even spacing and keep the X4-tuned dither thresholds.
    uint8_t levels[4];
    display.imageGrayLevels(levels);
    setPanelGrayLevels(levels);
  }
  renderer.begin();
  activityManager.begin();
  // Let the theme ask which screen is in the foreground without components/ including
  // activities/ (captureless lambda -> plain function pointer, no std::function).
  UITheme::setTopBarPolicy(+[]() { return activityManager.foregroundKeepsTopBar(); });
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  // Layout's OOM choke points (the word arena, the TextBlock arena) call reclaimHeap() and
  // retry once before dropping content. releaseCache() is the variant that actually gives the
  // heap back -- it frees the SD fonts' mini arenas and kern/ligature tables, which is exactly
  // the block size a layout allocation is short of. Both it and clearCache() deliberately
  // PRESERVE the per-font advance table: evicting that mid-paragraph would make the rest of
  // the same layout pass measure 0-width advances. Skipped while the font cache is scanning,
  // since that pass is accumulating the very data it would drop.
  heapReclaimHook = [](size_t) {
    if (!fontCacheManager.isScanning()) fontCacheManager.releaseCache();
  };
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  // Names the screen that drew a missing glyph; the SD report only knows the reader's page.
  MissingGlyphLog::onNew = [](const uint32_t cp) {
    const char* act = activityManager.foregroundName();
    SdDebugLog::log("GLYPH", "miss U+%04lX act=%s", static_cast<unsigned long>(cp), act ? act : "-");
  };
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);
  renderer.insertFont(IPA_12_FONT_ID, ipa12FontFamily);
  renderer.insertFont(IPA_14_FONT_ID, ipa14FontFamily);
  renderer.insertFont(IPA_FONT_ID, ipaFontFamily);
  renderer.insertFont(IPA_18_FONT_ID, ipa18FontFamily);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer, smallFontFamily, ui10FontFamily, ui12FontFamily);

  LOG_DBG("MAIN", "Fonts setup");
}

// X4 has no RTC chip, so the system clock is lost on every full boot / deep-sleep
// wake. When any clock-dependent feature is enabled — home top-bar clock/date,
// reader status-bar clock/date — and a WiFi network is saved, silently reconnect
// and sync NTP in a background task so the clock fills in shortly after boot, on
// both quick-resume and splash boots. A valid clock is also what lets reading
// sessions get dated (BookReadingStats), so enabling the status-bar clock/date is
// enough to make X4 stats land on the timeline/heatmap instead of "Undated". No-op
// on X3 (hardware RTC), when time is already valid, when every clock feature is off,
// or when no WiFi network is saved (so non-clock users never power the radio).
// Forced past the per-context gate like logBatteryTrace: the reader-bound start runs in
// setup(), before boot turns the SD log on. sdCardLogging still gates.
static void logNtpBg(const char* why, const bool started) {
  const bool wasEnabled = SdDebugLog::isEnabled();
  SdDebugLog::setEnabled(true);
  SdDebugLog::log("NTP", "bg %s %s t=%lu free=%u largest=%u", started ? "start" : "skip", why, millis(),
                  (unsigned)ESP.getFreeHeap(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  SdDebugLog::setEnabled(wasEnabled);
}

static void maybeStartBackgroundNtpSync(const char* why) {
  if (halClock.hasHardwareRtc() || halClock.isSystemTimeValid()) return;  // X3/X4 Pro: not needed, no log
  const auto showsTime = [](const auto& slots) {
    for (const auto item : slots) {
      if (readerStatusBarItemNeedsClock(item)) return true;
    }
    return false;
  };
  if (!showsTime(SETTINGS.headerStatusBar.slots) && !showsTime(SETTINGS.topStatusBar.slots) &&
      !showsTime(SETTINGS.bottomStatusBar.slots)) {
    logNtpBg("no-clock-shown", false);
    return;
  }
  WIFI_STORE.loadFromFile();
  const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
  if (lastSsid.empty()) {
    logNtpBg("no-saved-wifi", false);
    return;
  }
  // esp_wifi_init that fails for lack of heap does not fail cleanly: its own deinit path
  // panics (xQueueGiveMutexRecursive, X4 at free=52580 largest=49140). Never start below
  // the floor; the clock just stays unset this boot.
  static constexpr uint32_t WIFI_INIT_MIN_FREE = 70000;
  if (ESP.getFreeHeap() < WIFI_INIT_MIN_FREE) {
    logNtpBg("low-heap", false);
    return;
  }
  logNtpBg(why, true);
  NtpBg::startedThisBoot = true;
  // Bring the Wi-Fi driver up here on the caller's task, not inside ntp_bg: its long-lived
  // blocks are then taken before whatever the caller allocates next, instead of whenever the
  // task first gets scheduled. The task's own WiFi.mode() call is then a no-op.
  WiFi.mode(WIFI_STA);

  struct NtpBgCtx {
    char ssid[33];
    char pass[65];
  };
  static NtpBgCtx ntpBgCtx;
  strncpy(ntpBgCtx.ssid, lastSsid.c_str(), sizeof(ntpBgCtx.ssid) - 1);
  ntpBgCtx.ssid[sizeof(ntpBgCtx.ssid) - 1] = '\0';
  ntpBgCtx.pass[0] = '\0';
  // Snapshot by value: findCredential now returns an optional copy taken under
  // the store's mutex, so nothing here aliases the live credential vector.
  if (const auto cred = WIFI_STORE.findCredential(lastSsid)) {
    strncpy(ntpBgCtx.pass, cred->password.c_str(), sizeof(ntpBgCtx.pass) - 1);
    ntpBgCtx.pass[sizeof(ntpBgCtx.pass) - 1] = '\0';
  }
  // Published for the whole WiFi lifetime (begin .. WIFI_OFF) so the reader-open
  // path can detect the heap-fragmenting window and wait/cancel before loading a
  // book. Set before xTaskCreate so there is no gap where WiFi is coming up but
  // `active` is still false. See src/network/NtpBgState.h.
  NtpBg::cancel = false;
  NtpBg::active = true;
  xTaskCreate(
      [](void* arg) {
        const auto* ctx = static_cast<NtpBgCtx*>(arg);
        WiFi.mode(WIFI_STA);
        if (ctx->pass[0]) {
          WiFi.begin(ctx->ssid, ctx->pass);
        } else {
          WiFi.begin(ctx->ssid);
        }
        for (int i = 0; i < 80 && WiFi.status() != WL_CONNECTED && !NtpBg::cancel; ++i) {
          vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (WiFi.status() == WL_CONNECTED) {
          // Heap profiling: radio-up vs radio-off pair below measures the WiFi
          // stack's true footprint outside any activity lifecycle (boot-time sync).
          SdDebugLog::log("MEM", "ntp wifi-up free=%u largest=%u", (unsigned)ESP.getFreeHeap(),
                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
          // This task owns the connection, so wait out a slow SNTP packet
          // (Problem A) before tearing WiFi down — longer than the 5s UI default.
          // NtpBg::cancel cuts the wait short when the user opens a book.
          halClock.syncFromNTP(20000, &NtpBg::cancel);
          WiFi.disconnect(true);
          WiFi.mode(WIFI_OFF);
          SdDebugLog::log("MEM", "ntp wifi-off free=%u largest=%u", (unsigned)ESP.getFreeHeap(),
                          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        } else {
          // Never connected (or cancelled mid-connect): still drop the radio so the
          // STA stack's heap is released before we clear `active`.
          WiFi.disconnect(true);
          WiFi.mode(WIFI_OFF);
        }
        NtpBg::active = false;  // heap recovered — reader gate may proceed
        vTaskDelete(nullptr);
      },
      "ntp_bg", 4096, &ntpBgCtx, 1, nullptr);
}

static bool openTranslationAfterRestart(std::string text) {
  // The stash's first line carries where the translation is saved (none from an older build).
  PageTranslationAnchor anchor;
  PageTranslationAnchor::takeFromStash(text, anchor);
  if (text.empty()) return false;
  auto translation = makeUniqueNoThrow<EpubReaderTranslationActivity>(renderer, mappedInputManager, std::move(text), "",
                                                                      /*resumedAfterRestart=*/true,
                                                                      StrId::STR_TRANSLATE_PAGE, std::move(anchor));
  if (!translation) {
    LOG_ERR("MAIN", "OOM: EpubReaderTranslationActivity; resuming the reader");
    return false;
  }
  activityManager.replaceActivity(std::move(translation));
  return true;
}

void setup() {
  // Assert the board power-latch rails first thing (before the serial init
  // delay) so the device stays on after the user releases the power button
  // (#2481, new-SDK power model). Idempotent with powerManager.begin() below,
  // which configures the peripheral rails; this only holds the main latch.
  BoardConfig::holdPowerRails();
  HangTrace::capturePreviousBoot();
#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Earliest possible Serial setup. The 250 ms stall before begin() lets the
  // USB Serial/JTAG peripheral finish power-on and lets the host complete USB
  // enumeration before we touch the CDC state — otherwise cold boot races
  // and the host has to be physically replugged for logs to flow. Warm reboot
  // worked without the delay because USB was already enumerated.
  // Development builds only: it buys reliable early logs, and release builds
  // should not pay a quarter second of boot for them. It also sits ahead of the
  // power-button wake check, so a shorter boot samples a still-held button.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  HalSystem::begin();
  // checkPanic() clears the watchdog capture marker after a successful SD dump, so
  // latch the boot classification here for the activity route further down.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();

  // Reserve the shared 32KB DEFLATE inflate window now, while the heap is pristine,
  // so it is guaranteed contiguous (the §59 "out of bounds" guarantee). Held on the
  // heap rather than BSS so it can be released for a TLS handshake (KOReader sync),
  // with the post-sync reboot re-running this on a fresh heap. Non-fatal on failure:
  // inflate falls back to per-call malloc (pre-reservation behaviour).
  if (!InflateReader::ensureWindow()) {
    LOG_ERR("MAIN", "Inflate window reservation failed; inflate will fall back to malloc");
  }

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  // Clamp to a real section; RTC_NOINIT can hold garbage on cold boot (End = the section list).
  const auto snapshotSettingsSection = (isSilentReboot && silentRebootSettingsCategory < SETTINGS_SECTION_COUNT)
                                           ? static_cast<SettingsSection>(silentRebootSettingsCategory)
                                           : SettingsSection::End;
  const auto snapshotHomeItem = (isSilentReboot && snapshotTarget == SILENT_REBOOT_TARGET_HOME &&
                                 silentRebootHomeItem <= static_cast<uint32_t>(HomeMenuItem::SETTINGS_MENU))
                                    ? static_cast<HomeMenuItem>(silentRebootHomeItem)
                                    : HomeMenuItem::NONE;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootSettingsCategory = 0;
  silentRebootPayload = 0;

  gpio.begin();
  powerManager.begin();

  // SAMPLE the wake hold here and nowhere later. The check asks whether the power button is
  // STILL physically held, and behind Storage.begin() + loadFromFile() a real press has long
  // since been released -- keeping the call this early is what makes it mean anything.
  // The DECISION is deferred to the wake switch below, once SETTINGS has loaded: with Short
  // Power Button Press = Sleep a single click is a legitimate wake, and that is a setting.
  const auto bootWakeupReason = gpio.getWakeupReason();
  const bool wakeHoldVerified =
      bootWakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.verifyPowerButtonWakeup();

  halTiltSensor.begin();
  // Give the clock path an SD trace before it runs. HalClock cannot reach SdDebugLog itself
  // (lib/hal -> SdDebugLog -> lib/hal), which is why an NTP failure used to leave nothing on
  // the card and the failure screen could only say "check serial output".
  //
  // Installed here rather than at the SdDebugLog::setEnabled() below so the ordering stays
  // right if that ever moves earlier. It does mean HalClock::begin()'s own boot line lands
  // while logging is still disabled and is dropped -- the lines that matter (sync start / ok
  // / timeout) all come from a user opening Clock Sync, long after setup.
  HalClock::setTraceSink([](const char* line) { SdDebugLog::log("CLK", "%s", line); });
  HalPowerManager::setBatteryTraceSink(logBatteryTrace);
  halClock.begin();

  // First of two USB samples (second below, before display bring-up): the SOF
  // verdict needs two samples a frame apart, and it must be settled before the
  // first refresh — the boot paint's light-sleep slices would otherwise kill a
  // live CDC link whenever the charge-based check reads false (full battery,
  // data-only cable). See HalGPIO::pollUsbState().
  gpio.pollUsbState();

  // Light-sleep through the render task's e-ink BUSY wait (0.3-2 s of pure pin
  // polling) in short slices, waking exactly on the BUSY pin's completion level
  // (falls back to plain polling when WiFi/USB blocks light sleep)
  display.setBusyWaitSliceHook(
      [](int8_t busyPin, uint8_t busyLevel) { return powerManager.onEinkBusyWaitSlice(busyPin, busyLevel); });

  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  // A crash during an SD write resets the chip but not the card, which can be left stuck in
  // that write and ignore the probe. Where the board switches the SD rail (X3: GPIO13), each
  // retry first cuts the card's power, which is the only reset such a card answers. Failing
  // here also skips the crash report written below. A missing card costs ~1.5 s more.
  bool sdReady = Storage.begin();
  for (int attempt = 1; !sdReady && attempt < 4; ++attempt) {
    LOG_ERR("MAIN", "SD card init attempt %d failed, retrying", attempt);
#if !FREEINK_SD_SDMMC
    const int8_t sdPower = BoardConfig::ACTIVE.sd.powerEnable;
    if (sdPower >= 0) {
      pinMode(sdPower, OUTPUT);
      digitalWrite(sdPower, BoardConfig::ACTIVE.sd.powerActiveHigh ? LOW : HIGH);
      delay(300);  // Storage.begin() powers the rail back up
    }
#endif
    delay(200);
    sdReady = Storage.begin();
  }
  if (!sdReady) {
    LOG_ERR("MAIN", "SD card initialization failed");
    gpio.pollUsbState();  // settle the USB verdict before the error paint (see above)
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  HalSystem::checkPanic();

  // Development-only: confirm the constexpr persistence table still matches SettingsList.h.
  // Runs before the first load so any drift is logged above the values it would affect.
  // Compiles to nothing in gh_release. Free heap here is ~200 KB, so building the full
  // settings list for the comparison is free.
  verifySettingsPersistenceTable();

#if FREEINK_CAP_TOUCH
  // Boards with no Confirm key (X4 Pro) reach Confirm only through the power click, so
  // PWR_CONFIRM is their factory default: without it a fresh device can move a list
  // selection but never act on it — including in the SD firmware recovery picker, which
  // has no touch path. Set BEFORE the load so an explicit choice still wins; fromJson()
  // takes the current field value as each key's default.
  if (BoardConfig::ACTIVE.input.confirm == BoardConfig::PIN_UNASSIGNED &&
      !BoardConfig::ACTIVE.touch.synthesizeConfirm &&
      BoardConfig::ACTIVE.inputStyle == BoardConfig::InputStyle::DigitalButtons) {
    SETTINGS.shortPwrBtn = CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM;
  }
#endif
  // Frontlight boards: a power double click toggles the light unless the user chose otherwise.
  if (BoardConfig::isX4Pro() || BoardConfig::isEegoA4()) {
    SETTINGS.powerDoubleClickAction = static_cast<uint8_t>(HomeButtonAction::ToggleFrontlight);
  }
  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  // Apply the SD-logging toggle now that settings are loaded (default off). Governs
  // the boot-done MEM line below and all later SdDebugLog::log() calls.
  SdDebugLog::setMasterEnabled(SETTINGS.sdCardLogging != 0);

  // Close the sleep trace from the other side. Read this against the paint durations the
  // SLP lines recorded on the way in: a ghost that needs hours to appear is the frame
  // relaxing, one that is there on a short dwell is a clean that never took.
  //
  // setEnabled() around it, and restored: SdDebugLog's per-context flag is still false here —
  // nothing turns it on until line ~826, 278 lines further down this same setup(). Without
  // this the line is silently dropped, which is exactly what happened: five X4 Pro sleeps
  // produced `panel deepSleep ... epoch=` on the way in and not one `wake` on the way out.
  // The master switch (SETTINGS.sdCardLogging, set immediately above) still gates it.
  //
  // Both epochs are printed, not just the difference, so the line is self-checking: POSIX time
  // is RTC-backed and keeps running through deep sleep, but if it ever is not, a nonsense
  // `now=` says so instead of a plausible-looking dwell.
  if (sleepFrameEpochS != 0) {
    const uint32_t nowS = static_cast<uint32_t>(time(nullptr));
    const bool traceWasEnabled = SdDebugLog::isEnabled();
    SdDebugLog::setEnabled(true);
    int16_t tempDeciC = 0;
    const bool haveTemp = gpio.readBatteryTempDeciC(tempDeciC);
    SdDebugLog::log("SLP", "wake reason=%d dwellSec=%ld slept=%lu now=%lu tempC=%s%d.%d usb=%d",
                    static_cast<int>(bootWakeupReason), static_cast<long>(nowS - sleepFrameEpochS),
                    static_cast<unsigned long>(sleepFrameEpochS), static_cast<unsigned long>(nowS),
                    haveTemp ? "" : "na:", tempDeciC / 10, std::abs(tempDeciC % 10), gpio.isUsbConnected() ? 1 : 0);
    SdDebugLog::setEnabled(traceWasEnabled);
    sleepFrameEpochS = 0;
  }

  // Judge the wake hold HERE, at the first point SETTINGS is readable and before anything
  // user-visible is brought up: a press that did not survive verifyPowerButtonWakeup()'s
  // hold is a tap, and a tap must cost nothing the user can see. Deciding this further
  // down (after Frontlight.begin()) is what made an accidental click flash the frontlight
  // for the length of an aborted boot. With Short Power Button Press = Sleep a single
  // click is a legitimate wake, which is the one thing here that needs the settings load.
  if (bootWakeupReason == HalGPIO::WakeupReason::PowerButton && !wakeHoldVerified &&
      SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP) {
    LOG_DBG("MAIN", "Power-button wake not held through verification, sleeping");
    Storage.prepareForDeepSleep();
    powerManager.startDeepSleep(gpio);
  }
  // Subscribe to STA disconnect events for the whole session: a drop during an OPDS
  // transfer or a KOSync round is invisible otherwise, and every request after it
  // spends ~29s in DNS timeouts and link-down waits before anything names the cause.
  WifiEventLog::begin();
  APP_STATE.loadFromFile();
  RECENT_BOOKS.loadFromFile();

  // Seed runtime active orientation from the global default. Readers override
  // this per-book; non-reader UI keeps it mirroring the global setting.
  APP_STATE.activeOrientation = SETTINGS.orientation;

  // Brightness and warmth are always restored. A normal wake starts with the light off
  // unless Restore Light on Wake is enabled; a silent maintenance reboot replays the LIVE
  // state captured at restart, so it neither goes dark mid-session nor lights up against
  // the user's wake preference. Reading SETTINGS.frontlightOn here instead would get the
  // saved preference, which diverges from the live state after a no-restore wake. Inert on
  // boards without a frontlight.
  const bool restoreLightOn =
      isSilentReboot ? silentRebootLightOn : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);

  // Clamp lookup history cap to a valid step in [MIN, UNLIMITED] (UNLIMITED is the
  // top sentinel = no eviction).
  if (SETTINGS.lookupHistoryCap < CrossPointSettings::HIST_CAP_MIN ||
      SETTINGS.lookupHistoryCap > CrossPointSettings::HIST_CAP_UNLIMITED ||
      SETTINGS.lookupHistoryCap % CrossPointSettings::HIST_CAP_STEP != 0) {
    SETTINGS.lookupHistoryCap = CrossPointSettings::HIST_CAP_DEFAULT;
  }
  // Validate the stored dictionary path still exists on the SD card.
  Dictionary::isValidDictionary();
  // Discover installed dictionaries for the settings UI (device + web). Mirrors sdFontSystem.begin().
  dictionaryRegistry.discover();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Restore the clock floor before any trustedNow() (event timestamps, loan expiry).
  trustedtime::init();

  const auto wakeupReason = gpio.getWakeupReason();
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // The hold was sampled right after powerManager.begin() and judged right after the
      // settings load above; a wake that reaches here passed it.
      wakePowerReleasePending = true;
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // If USB power caused a cold boot, go back to sleep
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PAPERMONO
      // X4 Pro and EEGO A4 must stay awake so USB Serial/JTAG stays available after leaving USB
      // Drive and reconnecting the cable; Paper Mono has no armable GPIO wake (its button is behind the
      // PMIC). Sleeping either here strands the device in a USB-replug boot loop.
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Recovery firmware mode: hold a side button together with the power button at boot to skip
  // directly to the SD-card firmware update screen. Useful on devices where USB flashing has
  // been locked down (e.g. recent X3 firmware). X4 Pro uses BTN_DOWN because its BTN_UP is
  // GPIO0, a boot-strap pin that must not be held during reset; its plain digital buttons also
  // debounce in 5 ms rather than needing the legacy Xteink settling window.
  bool recoveryFirmwareMode = false;
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // Refresh the cached button state a few times — isPressed() needs ~half a second to settle
    // after boot per the HalGPIO contract. Use a millis-based deadline so we always wait the full
    // settle window even if the loop body takes longer than expected on slow boots.
    const unsigned long settleMs = BoardConfig::isX4Pro() ? X4PRO_RECOVERY_SETTLE_MS : DEFAULT_RECOVERY_SETTLE_MS;
    const unsigned long settleStart = millis();
    while (millis() - settleStart < settleMs) {
      gpio.update();
      delay(10);
    }
    const uint8_t recoveryButton = BoardConfig::isX4Pro() ? HalGPIO::BTN_DOWN : HalGPIO::BTN_UP;
    if (gpio.isPressed(recoveryButton)) {
      recoveryFirmwareMode = true;
      LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)", BoardConfig::isX4Pro() ? "DOWN" : "UP");
    }
  }

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag. Otherwise a
  // stale flag (e.g. a battery pull between enterDeepSleep's save and the wake) could
  // suppress the splash on a cold boot, leaving the panel blank until the first paint.
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const BootResume resume = isSilentReboot                             ? BootResume::Silent
                            : isSleepWake && !APP_STATE.showBootScreen ? BootResume::SplashlessWake
                                                                       : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  // Splashless wake that restores no frame paints nothing before the first activity render,
  // so the panel still shows the sleep image. The reader path already forces a scrub via
  // allowFastInitialReaderRefresh=false; Home needs telling explicitly.
  bool needsWakeRefresh = false;

  // Second USB sample (first one right after powerManager.begin()): settles the
  // SOF host-link verdict before the first refresh can slice-sleep.
  gpio.pollUsbState();

  // X4 (no RTC) loses the time on every sleep/boot: background-sync NTP if the clock is on.
  // Started BEFORE the display, fonts and first screen allocate: Wi-Fi up while the review
  // screen decoded left the heap's largest block at ~26 KB for the whole session against
  // ~80 KB without it. A silent reboot keeps the time it had.
  if (resume != BootResume::Silent) maybeStartBackgroundNtpSync("boot-early");

  setupDisplayAndFonts(resume != BootResume::Splash);
  checkBuiltinFontsOncePerBuild();

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save before any
      // painting so a hang in the blocking paint path can't strand us in a
      // splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
      } else {
        // No frame file: every non-Quick-Resume sleep mode deliberately leaves none
        // (enterDeepSleep removes any stale one), and the panel still holds that mode's
        // retained image. Painting nothing here is the point — the first reader/home
        // paint replaces it. But it has to replace it with a mode that clears the glass:
        // a FAST diff is computed against a framebuffer the panel no longer matches, so
        // the sleep image survives underneath. The reader gets that from
        // allowFastInitialReaderRefresh staying false; Home is told via goHome() below.
        needsWakeRefresh = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
#if FREEINK_DEVICE_EEGO_A4
      // The A4 splash logo otherwise shows through the first Home selection.
      needsWakeRefresh = BoardConfig::isEegoA4();
#endif
      break;
  }

  // On-wake wallpaper review: a random /sleep-folder image was shown entering the last
  // sleep, the feature is on, the file still exists, and it is not already kept. Only the
  // normal home/reader branches below honour this (recovery/panic/silent route earlier).
  const bool reviewSleepImage = SETTINGS.reviewSleepImageOnWake && !APP_STATE.lastSleepImagePath.empty() &&
                                !FsHelpers::isKeptSleepImage(APP_STATE.lastSleepImagePath) &&
                                Storage.exists(APP_STATE.lastSleepImagePath.c_str());

  // Consume (read + delete) the translation stash before routing, so a later silent reboot can
  // never replay a stale one.
  std::string translateStashText;
  if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_TRANSLATE) {
    translateStashText = Storage.readFile(translateStashPath().c_str()).c_str();
    Storage.remove(translateStashPath().c_str());
  }

  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    auto recovery = makeUniqueNoThrow<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true);
    if (recovery) {
      activityManager.replaceActivity(std::move(recovery));
    } else {
      // Recovery mode is the user's way out of a bad flash; falling back to home at least
      // leaves a usable device instead of aborting the boot.
      LOG_ERR("MAIN", "OOM: SdFirmwareUpdateActivity (recovery); going home");
      activityManager.goHome();
    }
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_TRANSLATE &&
             !translateStashText.empty() && openTranslationAfterRestart(std::move(translateStashText))) {
    // Restarted to run a translation on a fresh heap; its exit restarts into the reader.
  } else if (resume == BootResume::Silent &&
             (snapshotTarget == SILENT_REBOOT_TARGET_READER || snapshotTarget == SILENT_REBOOT_TARGET_TRANSLATE) &&
             !APP_STATE.openEpubPath.empty()) {
    // Also the fallback for a translation whose stash was missing: land back in the book.
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way into File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Return to the settings section the user was in before the WiFi reboot.
    activityManager.goToSettings(snapshotSettingsSection);
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome(snapshotHomeItem);
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    // Nothrow: an OOM here would abort during boot, which reads to the user as a bricked
    // device. Skipping the review and going home loses nothing but the sleep image.
    auto review = reviewSleepImage ? makeUniqueNoThrow<SleepImageReviewActivity>(
                                         renderer, mappedInputManager, APP_STATE.lastSleepImagePath,
                                         /*resumeToReader=*/false, std::string())
                                   : nullptr;
    if (review) {
      activityManager.replaceActivity(std::move(review));
    } else {
      if (reviewSleepImage) LOG_ERR("MAIN", "OOM: SleepImageReviewActivity; going home");
      activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
    }
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    // Review first, then resume the book (the review activity routes onward). Nothrow: on OOM
    // go straight to the book rather than aborting the boot.
    auto review = reviewSleepImage ? makeUniqueNoThrow<SleepImageReviewActivity>(renderer, mappedInputManager,
                                                                                 APP_STATE.lastSleepImagePath,
                                                                                 /*resumeToReader=*/true, path)
                                   : nullptr;
    if (review) {
      activityManager.replaceActivity(std::move(review));
    } else {
      if (reviewSleepImage) LOG_ERR("MAIN", "OOM: SleepImageReviewActivity; opening the book directly");
      activityManager.goToReader(path, allowFastInitialReaderRefresh);
    }
  }

  if (resume == BootResume::Silent &&
      (snapshotTarget == SILENT_REBOOT_TARGET_READER || snapshotTarget == SILENT_REBOOT_TARGET_TRANSLATE)) {
    // Seamless boot skips the panel clear, so the first reader paint (fast refresh) would
    // ghost the pre-reboot frame — the KOReader sync "Progress found" screen bleeding
    // through whitish under the page. Force one HALF_REFRESH to wipe it (clears the stale
    // frame without FULL's hard black/white flash).
    renderer.forceCleanRefreshNextPaint();
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  // Don't block here waiting for the power button to come up: with a custom sleep
  // image the panel is already showing useful content, and spinning in setup() just
  // delays the first real paint. loop() consumes the release instead, via
  // wakePowerReleasePending.
  allowSleepAt = millis() + 2000;

  // Heap profiling baseline: free heap once boot is fully done (fonts, SD, first
  // activity entered). Every later MEM line in the trace diffs against this.
  SdDebugLog::setEnabled(true);
  // cfg names the custom_sdkconfig build; tmrStk/svcStk are the shrunk system task stacks
  // as configured/unused bytes.
  SdDebugLog::log(
      "MEM", "boot-done %s free=%u largest=%u minEver=%u cfg wifiIram=%d rxIram=%d tmrStk=%d/%u svcStk=%d/%u",
      gpio.deviceIsX3() ? "X3" : "X4", (unsigned)ESP.getFreeHeap(),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), (unsigned)ESP.getMinFreeHeap(),
      SysTaskStacks::WIFI_IRAM, SysTaskStacks::WIFI_RX_IRAM, CONFIG_ESP_TIMER_TASK_STACK_SIZE,
      SysTaskStacks::espTimerHeadroom(), CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH, SysTaskStacks::timerServiceHeadroom());
  if (bootWakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // preSetup = power-on to the hold check; ready = power-on to here (0 = not a cold boot).
    const auto& hold = gpio.wakeHoldTiming();
    const unsigned long readyMs = hold.preSetupMs > 0 ? static_cast<unsigned long>(esp_rtc_get_time_us() / 1000) : 0;
    SdDebugLog::log("WAKE", "hold preSetup=%lu polled=%lu required=%lu ready=%lu", hold.preSetupMs, hold.polledMs,
                    hold.requiredMs, readyMs);
  }
  HangTrace::reportPreviousBoot();
  HangTrace::startLoopWatch();
}

// delay() counts ticks, and the tick stops while onEinkBusyWaitSlice() light-sleeps
// the chip (millis() is RTC-corrected on wake; the tick is not). A delay(10) mid-refresh
// would stretch to ~210 ms and starve button sampling. millis() stays honest.
static void delayWallClock(const unsigned long ms) {
  const unsigned long deadline = millis() + ms;
  while (static_cast<long>(millis() - deadline) < 0) {
    vTaskDelay(1);
  }
}

// Returns the new state, which toggleFrontlightWithFeedback() shows in a toast.
static bool toggleFrontlight() {
  if (!Frontlight.present()) return false;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
  return lightOn;
}

// Toggle plus the acknowledgement every gesture-driven toggle owes the user: a toast naming
// the new state, and a repaint so the status bar / header frontlight indicator follows it
// (BaseTheme reserves that icon only while the light is lit, so the layout only settles on a
// re-render). Shared by the power double-click and the Home key's ToggleFrontlight action --
// both are blind gestures with no on-screen control to look at.
//
// Must be called outside any RenderLock and from the main loop, not the render task.
static void toggleFrontlightWithFeedback() {
  if (!Frontlight.present()) return;
  const bool lightOn = toggleFrontlight();

  // Say which way it went. The lamp is the primary feedback, but it is easy to miss in daylight
  // and these gestures have no other acknowledgement -- a gesture that did nothing and one that
  // toggled a light you cannot see look identical.
  //
  // Composed from the two existing strings rather than adding "Frontlight On" as one: same shape
  // as the Touch toggle tile (FrontlightPanelActivity.cpp:415).
  char msg[64];
  snprintf(msg, sizeof(msg), "%s %s", tr(STR_FRONTLIGHT),
           I18N.get(lightOn ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF));
  {
    RenderLock lock;  // drawPopup refreshes internally; do not paint under the render task
    GUI.drawPopup(renderer, msg);
    activityManager.holdForReading(FRONTLIGHT_TOAST_MS);
  }
  // No forceCleanRefreshNextPaint() here, unlike the other toast sites: this gesture is used
  // often, and a SCRUB per toggle would cost a full black/white flash every time the light goes
  // on or off. The repaint below drives the popup's pixels back differentially, which is the same
  // trade every page turn already makes.
  activityManager.notifyFramebufferInvalidated();
  activityManager.requestUpdate();
}

// X4 Pro / EEGO A4: a double click of POWER toggles the frontlight. Returns true when the
// release was consumed as the second click, so the caller skips the configured
// short-press action for it.
static bool handleX4ProFrontlightDoubleClick() {
  if (!MappedInputManager::powerLightDoubleClickEnabled() || !gpio.wasReleased(HalGPIO::BTN_POWER)) {
    return false;
  }

  const unsigned long now = millis();
  // A long hold is the sleep gesture, never half of a double click.
  if (gpio.getPowerButtonHeldTime() > POWER_CLICK_MAX_HOLD_MS) {
    lastX4ProPowerClickAt = 0;
    return false;
  }

  if (lastX4ProPowerClickAt == 0 || now - lastX4ProPowerClickAt > POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = now;
    return false;
  }

  lastX4ProPowerClickAt = 0;
  toggleFrontlightWithFeedback();
  return true;
}

// A double click of POWER runs powerDoubleClickAction (other than the frontlight toggle), raised
// through the Home-key action dispatch. A single click is held until the window passes and
// only then handed on as MappedInputManager::wasPowerShortPress(), so a double click never
// also fires the Short Power Button action. Returns true when that deferred single click
// is a SLEEP press, which the caller carries out.
static unsigned long lastPowerClickAt = 0;
static bool handlePowerDoubleClick() {
  mappedInputManager.setPowerShortPressFrame(false);
  if (!mappedInputManager.powerDoubleClickEnabled()) {
    lastPowerClickAt = 0;
    return false;
  }

  const unsigned long now = millis();
  bool shortPress = false;
  if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
    if (gpio.getPowerButtonHeldTime() > POWER_CLICK_MAX_HOLD_MS) {
      // Too long to be half of a double click: an ordinary short press, now.
      lastPowerClickAt = 0;
      shortPress = true;
    } else if (lastPowerClickAt != 0 && now - lastPowerClickAt <= POWER_DOUBLE_CLICK_MS) {
      lastPowerClickAt = 0;
      mappedInputManager.raiseHomeButtonAction(static_cast<HomeButtonAction>(SETTINGS.powerDoubleClickAction));
    } else {
      lastPowerClickAt = now;
    }
  } else if (lastPowerClickAt != 0 && now - lastPowerClickAt > POWER_DOUBLE_CLICK_MS) {
    lastPowerClickAt = 0;
    shortPress = true;
  }

  if (!shortPress) return false;
  mappedInputManager.setPowerShortPressFrame(true);
  return SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP;
}

// Boards without a Home key: a double click of BACK over the reader runs backDoubleClickAction,
// raised through the Home-key action dispatch. A single click's release is hidden until the window
// passes and only then handed on, so a double click never also leaves the book. Only presses that
// began over the reader count: a release left over from a closing child screen passes straight on.
static unsigned long lastBackClickAt = 0;
static bool backPressOverReader = false;
static void handleBackDoubleClick() {
  mappedInputManager.setBackClickFrame(false, false);
  if (!mappedInputManager.backDoubleClickEnabled() || !activityManager.isReaderInForeground()) {
    lastBackClickAt = 0;
    backPressOverReader = false;
    return;
  }

  const unsigned long now = millis();
  if (mappedInputManager.wasPressed(MappedInputManager::Button::Back)) backPressOverReader = true;
  if (mappedInputManager.wasReleased(MappedInputManager::Button::Back)) {
    // A long hold is the reader's highlight gesture, not half of a double click.
    if (!backPressOverReader || gpio.getHeldTime() > POWER_CLICK_MAX_HOLD_MS) {
      backPressOverReader = false;
      return;
    }
    backPressOverReader = false;
    mappedInputManager.setBackClickFrame(true, false);
    if (lastBackClickAt != 0 && now - lastBackClickAt <= BACK_DOUBLE_CLICK_MS) {
      lastBackClickAt = 0;
      const auto action = static_cast<HomeButtonAction>(SETTINGS.backDoubleClickAction);
      if (action == HomeButtonAction::Footnotes && !activityManager.foregroundHasFootnoteAction()) {
        // No footnote on this page and none to return from: the click means Back after all.
        mappedInputManager.setBackClickFrame(false, true);
      } else {
        mappedInputManager.raiseHomeButtonAction(action);
      }
    } else {
      lastBackClickAt = now;
    }
  } else if (lastBackClickAt != 0 && now - lastBackClickAt > BACK_DOUBLE_CLICK_MS) {
    lastBackClickAt = 0;
    mappedInputManager.setBackClickFrame(false, true);
  }
}

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;
  HangTrace::mark(HangTrace::Loop, HangTrace::LoopTop);
  HangTrace::pollLiveStall();

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  // Through the mapped manager, not gpio directly: it clears the long-press latch.
  mappedInputManager.update();
  TouchDiag::frame(mappedInputManager, activityManager.foregroundName());

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host: its filesystem is detached, so nothing
    // below may run. Screenshots, the sleep path, shortcuts and the tilt sensor all reach a
    // storage user eventually, and the volume they would open no longer exists.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host attached, so a slower loop is safe. The activity times the handoff out
      // itself rather than letting deep sleep happen with storage detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  halTiltSensor.update(SETTINGS.tiltPageTurn, APP_STATE.activeOrientation, activityManager.isReaderActivity());

  // SD tripwire fired (HalStorage::guardTripped): writes are already refused; tell the user
  // once, so they check the card before more sessions pile onto a damaged filesystem.
  static bool sdGuardNotified = false;
  if (!sdGuardNotified && Storage.guardTripped()) {
    sdGuardNotified = true;
    RenderLock lock;
    GUI.drawPopup(renderer, tr(STR_SD_GUARD_TRIPPED));
    activityManager.holdForReading(4000);
    activityManager.requestUpdate();
  }

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) {
      // Start and end only: the step machine is internal to the SDK, but a run that
      // lasts seconds means it unlocked the gauge and entered CONFIG UPDATE.
      static unsigned long capStartMs = 0;
      if (capStartMs == 0) capStartMs = millis() | 1;
      gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
      if (!gaugeCapacityPending) {
        char line[64];
        snprintf(line, sizeof(line), "cap load t=%lu..%lu", capStartMs, millis());
        logBatteryTrace(line);
      }
    }
  }

  BatteryLog::noteActivity(activityManager.isReaderActivity(), WiFi.getMode() != WIFI_MODE_NULL);
  if (BatteryLog::due(gpio.isUsbConnectedCached())) {
    // Same lock as the capacity load: the sample reads the gauge the themes also read.
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) BatteryLog::tick(gpio.isUsbConnectedCached());
  }

  // The EEGO driver ignores the power-off request, so the fix would only cost async refreshes.
  renderer.setFadingFix(SETTINGS.fadingFix && !BoardConfig::isEegoA4());
  activityManager.syncCleanGapScrub();

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Flush any OOM events captured by the operator-new trace to SD (no-op unless a
  // TRACE_OOM_ALLOC build recorded one). This is the only safe context to do the
  // SD write — never from inside the allocation path. Throttled; runs on X3+X4.
  static unsigned long lastOomDrain = 0;
  if (millis() - lastOomDrain >= 1000) {
    HalSystem::drainOomTrace();
    lastOomDrain = millis();
  }

  // EEGO A4 diagnostic: Display > Night Panel Test + Clean Refresh Test, pushed every loop so
  // every screen refreshes with them. Clean: A one pass, B inverse + target, C-E a short/medium/
  // long push toward the inverse + target. The SD log names the pair whenever it changes, so the
  // GFX refresh timings after it belong to that test.
  if (BoardConfig::isEegoA4()) {
    const uint8_t night = SETTINGS.nightHeldDrive < 4 ? SETTINGS.nightHeldDrive : 3;
    const uint8_t clean = SETTINGS.cleanRefreshTest < 5 ? SETTINGS.cleanRefreshTest : 0;
    const uint8_t speed = SETTINGS.fastSpeedTest < 4 ? SETTINGS.fastSpeedTest : 0;
    static constexpr uint8_t kFastFrames[4] = {0, 36, 30, 24};
    const uint8_t grayLut = SETTINGS.grayLutTest < 4 ? SETTINGS.grayLutTest : 0;
    static int lastLogged = -1;
    if (lastLogged != ((night * 8 + clean) * 4 + speed) * 4 + grayLut) {
      lastLogged = ((night * 8 + clean) * 4 + speed) * 4 + grayLut;
      // Median of the recorded VCOM_DC readings (0 = fewer than three yet, 0x3c used).
#if FREEINK_DRIVER_UC8279C
      const uint8_t vcom = freeink::ucVcomFromHistory(0);
#else
      const uint8_t vcom = 0xff;
#endif
      SdDebugLog::log("DISP", "panel test night=%c clean=%c speed=%c frames=%u gray=%c vcomMeasured=0x%02x",
                      'A' + night, 'A' + clean, 'A' + speed, static_cast<unsigned>(kFastFrames[speed]), 'A' + grayLut,
                      static_cast<unsigned>(vcom));
    }
    display.setDarkHeldDrive(static_cast<uint8_t>(night | (clean << 5)));
    display.setFastFrames(kFastFrames[speed]);
    display.setGrayLutTest(grayLut);
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      bool handled = true;
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
      } else if (cmd == "SDLOG") {
        // Streams the SD debug log, for boards whose USB is serial only.
        HalFile file;
        auto buf = makeUniqueNoThrow<uint8_t[]>(1024);
        if (!buf || !Storage.openFileForRead("SDLOG", SdDebugLog::PATH, file)) {
          logSerial.printf("SDLOG_START:0\nSDLOG_END\n");
        } else {
          logSerial.printf("SDLOG_START:%u\n", static_cast<unsigned>(file.fileSize()));
          int n;
          while ((n = file.read(buf.get(), 1024)) > 0) {
            logSerial.write(buf.get(), n);
            vTaskDelay(1);
          }
          logSerial.printf("\nSDLOG_END\n");
        }
      } else {
        handled = false;
      }
      // Raw print, not LOG_*: debugging_monitor.py keys on this ack to report
      // command success, so it must survive LOG_LEVEL=0 builds. Commands
      // compiled out of this build report unknown.
      logSerial.printf(handled ? "CMDACK:%s\n" : "CMDERR:unknown:%s\n", cmd.c_str());
    }
  }

  // Check for any user activity (button press or release) or active background work
  static unsigned long lastActivityTime = millis();
  if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || halTiltSensor.hadActivity() ||
      activityManager.preventAutoSleep()) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  // Let wake continue as soon as its hold has been verified. The release can arrive
  // after setup, so drop its edge rather than letting it become a page turn, a forced
  // refresh, or any other short power-button action. Only the power edge: a click on the
  // first screen, pumped while setup() painted it, lands in this same frame.
  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    wakePowerReleasePending = false;
    gpio.dropEdges(HalGPIO::BTN_POWER);
    // One physical key: a release inside its hold window is reported as a Confirm click.
    if (BoardConfig::ACTIVE.inputStyle == BoardConfig::InputStyle::DigitalConfirmPowerHold) {
      gpio.dropEdges(HalGPIO::BTN_CONFIRM);
    }
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  // Power + Back, or Power + the down/right side key (the X4 Pro has no Back key).
  if (gpio.isPressed(HalGPIO::BTN_POWER) && (gpio.isPressed(HalGPIO::BTN_BACK) || gpio.isPressed(HalGPIO::BTN_DOWN))) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        // Confirm first so a mistaken Power+Back doesn't silently save a screenshot.
        // The modal waits for the combo to release, so on return the buttons are up;
        // the post-combo handler below resets the latch on the next iteration. A board with
        // no front buttons (X4 Pro) has no Confirm/Back to answer it with, so it saves at once.
        if (!mappedInputManager.hasFrontButtons() || ScreenshotUtil::confirmScreenshot(renderer, mappedInputManager)) {
          ScreenshotUtil::takeScreenshot(renderer);
        }
      }
    }
    return;
  }
  if (screenshotComboActive) {
    // The side key's release must not turn a page either.
    if (gpio.isPressed(HalGPIO::BTN_POWER) || gpio.isPressed(HalGPIO::BTN_DOWN)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER) || gpio.wasReleased(HalGPIO::BTN_DOWN)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  // Power + the up/left side key goes Home from every screen, whatever the Home key and
  // gestures are mapped to. Until both keys are up the loop stops here, so neither the page
  // key's turn nor Power's short-press action (or the X4 Pro light double-click) sees the
  // releases; Home follows on the next frame.
  static bool homeComboActive = false;
  const bool pageKeyDown = gpio.isPressed(HalGPIO::BTN_UP);
  if (gpio.isPressed(HalGPIO::BTN_POWER) && pageKeyDown) {
    if (!homeComboActive) {
      homeComboActive = true;
      LOG_INF("MAIN", "Power + up/left side key: going Home");
      activityManager.requestHome();
    }
    return;
  }
  if (homeComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER) || pageKeyDown) return;
    homeComboActive = false;
    return;  // this frame carries the last release
  }

  // Deferred manual sleep: an activity asked us to sleep on a later iteration (e.g. the
  // reader's "sync before sleep" flow, after the user chose Skip or the sync completed).
  if (APP_STATE.requestManualSleep) {
    APP_STATE.requestManualSleep = false;
    enterDeepSleep(false);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // True while the power-button double-click can toggle the frontlight, which is
  // what the deferrals below exist to protect. Mirrors the predicate at the top of
  // handleX4ProFrontlightDoubleClick(): with the setting off there is no click window
  // to keep open, so a short press sleeps immediately as on any other board.
  //
  // Declared here rather than beside the click handling because this fork
  // evaluates the sleep-hold guard below BEFORE it calls
  // handleX4ProFrontlightDoubleClick(); upstream calls the handler first.
  const bool x4ProDoubleClickPwrLight = MappedInputManager::powerLightDoubleClickEnabled();

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // A hold that woke the device must be released before it can count as a new in-app
  // long press. Otherwise a user who keeps holding after wake would put the device
  // straight back to sleep once allowSleepAt expires.
  static bool powerReleasedSinceWake = false;
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  // On X4 Pro with SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  // The button-board power double click needs the same allowance.
  const bool awaitingClickWindow = (x4ProDoubleClickPwrLight || mappedInputManager.powerDoubleClickEnabled()) &&
                                   SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                   gpio.getPowerButtonHeldTime() <= POWER_CLICK_MAX_HOLD_MS;

  if (!awaitingClickWindow && powerReleasedSinceWake && millis() >= allowSleepAt &&
      gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_BACK)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    // Offer the gesture to the active activity first. The reader may intercept it to show a
    // "sync before sleep" prompt instead of sleeping immediately. The prompt opens at the
    // threshold like sleep does; the still-held press is handled as a wake hold, so its
    // release is dropped instead of answering the prompt, and holding on cannot re-enter this
    // branch. Without a prompt, sleep starts at the threshold; startDeepSleep() waits for the
    // release before arming wake.
    if (activityManager.wantsManualSleepPrompt()) {
      wakePowerReleasePending = true;
      powerReleasedSinceWake = false;
      allowSleepAt = millis() + 2000;
      if (activityManager.onManualSleepRequested()) {
        return;  // activity took over the gesture; it will request sleep later if appropriate
      }
    }
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // X4 Pro frontlight double-click. Runs before the short-press actions below so
  // the second click toggles the light instead of also firing them.
  if (handleX4ProFrontlightDoubleClick()) {
    lastActivityTime = millis();
    return;
  }
#if FREEINK_CAP_TOUCH
  // A single X4 Pro power click becomes Confirm only after the frontlight
  // double-click window expires without a second click.
  mappedInputManager.setPowerConfirmClickFrame(false);
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM && x4ProDoubleClickPwrLight) {
    if (lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > POWER_DOUBLE_CLICK_MS) {
      lastX4ProPowerClickAt = 0;
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
    // A release held too long to be a double-click candidate (but still within
    // the normal Confirm press duration) never reaches handleX4ProFrontlightDoubleClick's
    // click tracking above, so it needs its own Confirm check here.
    if (mappedInputManager.wasReleased(MappedInputManager::Button::Power) &&
        gpio.getPowerButtonHeldTime() > POWER_CLICK_MAX_HOLD_MS &&
        gpio.getPowerButtonHeldTime() <= SETTINGS.getPowerButtonDuration()) {
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
  }
#endif

  handleBackDoubleClick();

  if (handlePowerDoubleClick()) {
    lastActivityTime = millis();
    // A click sleep, released already: the reader may still ask first (summary, sync).
    if (activityManager.wantsManualSleepPrompt() && activityManager.onManualSleepRequested()) return;
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // The frontlight double click defers every other single-click action the same way: hand the
  // click on as wasPowerShortPress() once its window passes, or at once for a release too long to
  // be half of a double click. Confirm and Sleep have their own handling here.
#if FREEINK_CAP_TOUCH
  constexpr bool kConfirmHandled = true;
#else
  constexpr bool kConfirmHandled = false;
#endif
  if (x4ProDoubleClickPwrLight && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP &&
      !(kConfirmHandled && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM)) {
    if (lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > POWER_DOUBLE_CLICK_MS) {
      lastX4ProPowerClickAt = 0;
      mappedInputManager.setPowerShortPressFrame(true);
    } else if (gpio.wasReleased(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > POWER_CLICK_MAX_HOLD_MS) {
      mappedInputManager.setPowerShortPressFrame(true);
    }
  }

  // Same deferral for SLEEP: getPowerButtonDuration() drops to 10ms so a quick
  // tap sleeps the device, which otherwise fires on button-down and never lets
  // a second click land. Sleep only once the double-click window has passed.
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP && x4ProDoubleClickPwrLight &&
      lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = 0;
    if (activityManager.wantsManualSleepPrompt() && activityManager.onManualSleepRequested()) return;
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlightWithFeedback();
  }

  // Show/hide the reader status bar as the user has configured it -- one gesture for the whole
  // band, rather than walking the individual Customise Status Bar rows. Handled here, not in
  // EpubReaderActivity::runReaderAction(), so the EPUB, TXT and XTC readers share one dispatch;
  // they all draw the band through BaseTheme::drawReaderStatusBar, which is where the flag is read.
  // Reader-gated because there is no status bar elsewhere: the bottom band on other screens is
  // the button hints, whose height feeds getNumberOfItemsPerPage() and would reflow every list.
  if ((mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleStatusBar ||
       mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleTopBar) &&
      activityManager.isReaderActivity()) {
    ReaderStatusBar::toggle(mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleTopBar);
    activityManager.requestUpdate();
  }

  // Short power press set to Go Home. A button board has no Confirm choice, so its list shows Go
  // Home in Confirm's slot (SettingsList.h).
#if FREEINK_CAP_TOUCH
  constexpr uint8_t kShortPwrGoHome = CrossPointSettings::SHORT_PWRBTN::GO_HOME;
#else
  constexpr uint8_t kShortPwrGoHome = CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM;
#endif
  if (SETTINGS.shortPwrBtn == kShortPwrGoHome && mappedInputManager.wasPowerShortPress() &&
      activityManager.canJumpHome()) {
    activityManager.goHome();
  }

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasPowerShortPress())) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    // Whole-page ghost clear, then re-render (requestUpdate re-runs the active activity's
    // render()). Shared with the reader's Confirm/Home hold — see util/ScreenRefresh.h for the
    // mode tradeoff and the render-lock contract.
    refreshScreenNow(renderer);
    // The re-render is mandatory in every mode, and load-bearing in the default one: HALF hands
    // the scrub to the repaint rather than pushing a blank frame, so this IS the clean. The
    // FAST and FULL branches blank the framebuffer instead, so any activity holding
    // differential state must drop it first or that render restores pixels they just wiped.
    // Outside any RenderLock: this only flips flags.
    activityManager.notifyFramebufferInvalidated();
    activityManager.requestUpdate();
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  if (gpio.wasUsbStateChanged()) {
    activityManager.requestUpdate();
  }

  const unsigned long activityStartTime = millis();
  HangTrace::mark(HangTrace::Loop, HangTrace::LoopActivity);
  activityManager.loop();
  HangTrace::mark(HangTrace::Loop, HangTrace::LoopIdle);
  const unsigned long activityDuration = millis() - activityStartTime;
  // Time blocked in the activity (e.g. a synchronous download) is not idle
  // time, so it is not counted toward auto-sleep.
  lastActivityTime += activityDuration;

  // Global "hold = Refresh Screen", for every screen that does not run the hold itself.
  //
  // The reader has its own case in EpubReaderActivity::runHoldAction(), because it also has to
  // suppress the page turn the release would otherwise make. Everywhere else -- Home, the file
  // browser, settings, the browsers -- there was no way to clear ghosting short of the power
  // button's short press, which on the X4 Pro is already contended (wake hold, sleep hold,
  // frontlight double-click, optionally Confirm).
  //
  // Runs AFTER activityManager.loop() and stands down when the active screen has already
  // consulted a hold this frame, so a screen that owns the gesture keeps it (hold-to-delete on
  // the bookmark lists, hold-to-pin in Font Family, and the rest -- see holdWasQueried). Read
  // the flag BEFORE getHeldTime() below, which would otherwise set it itself.
  //
  // On a home-key board (X4 Pro) the capacitive Home hold is the trigger and there is no
  // conflict at all: wasHomeKeyHold() has exactly two other callers and both are in the reader.
  // Elsewhere it is the Confirm hold. Latched so one hold fires once, and the release is
  // swallowed so the screen underneath does not also take it as a tap.
  static bool globalRefreshFired = false;
  if (SETTINGS.holdConfirmAction == CrossPointSettings::HOLD_CONFIRM_REFRESH_SCREEN &&
      !activityManager.isReaderActivity()) {
    const bool screenOwnsHold = mappedInputManager.holdWasQueried();
    const bool homeKeyHold = mappedInputManager.hasHomeKey() && mappedInputManager.wasHomeKeyHold();
    const bool confirmHold = !mappedInputManager.hasHomeKey() &&
                             mappedInputManager.isPressed(MappedInputManager::Button::Confirm) &&
                             mappedInputManager.getHeldTime() >= Dictionary::LONG_PRESS_MS;
    if (!screenOwnsHold && !globalRefreshFired && (homeKeyHold || confirmHold)) {
      globalRefreshFired = true;
      if (confirmHold) mappedInputManager.suppressNextRelease(MappedInputManager::Button::Confirm);
      refreshScreenNow(renderer);
      activityManager.notifyFramebufferInvalidated();
      activityManager.requestUpdate();
    }
  }
  // Re-arm on release. The home-key hold is an edge event and self-clears, but the Confirm one
  // is a level test that would keep matching for as long as the finger stays down.
  if (!mappedInputManager.isPressed(MappedInputManager::Button::Confirm)) globalRefreshFired = false;

  // Stand the panel's analog rails down once the glass has been still for a moment.
  //
  // Nothing else ever does. On the UC8279 parts powerOnIfNeeded() is `if (_isScreenOn) return`
  // and POF is issued only for an explicit turn-off (the sunlight fading fix) or at deep sleep,
  // so the DC-DC stays energised from the first paint after boot until the device sleeps: a whole
  // reading session of standing bias across one static frame, which is the stress that sets image
  // retention. The vendor sequence powers down after every refresh for exactly that reason, and
  // that is all `fadingFix` does -- at the price of the async refresh path
  // (GfxRenderer::supportsAsyncRefresh is `!fadingFix`). Parking on idle instead buys the same
  // DC hygiene for the 99% of a session that is idle, keeps async page turns, and costs one
  // power-on on the next paint.
  //
  // 5 s, not longer: a burst of page turns is sub-second apart so it never thrashes, while a page
  // actually being read parks almost immediately -- and it is the integral of rail-time over a
  // static image that matters, so most of the win is in the first few seconds. Panels whose driver
  // does not implement controllerIdle() no-op here.
  //
  // Under the render lock because the render task owns the panel bus; peek() first so a loop
  // iteration never blocks behind a 1.5 s waveform just to issue a power-off.
  static constexpr unsigned long kPanelIdleParkMs = 5000;
  if (renderer.panelRailsUp() && renderer.msSinceLastPaint() >= kPanelIdleParkMs && !RenderLock::peek()) {
    RenderLock lock;
    const unsigned long parkStart = millis();
    renderer.parkPanelIdle();
    LOG_DBG("GFX", "Panel rails parked in %lu ms", millis() - parkStart);
  }

  // Body complete: releases the slice hook's yield (see onEinkBusyWaitSlice).
  powerManager.noteMainLoopIteration();

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    const unsigned long idleMs = millis() - lastActivityTime;
    if (idleMs >= HalPowerManager::IDLE_LIGHT_SLEEP_MS) {
      // Idle: light-sleep between input polls instead of busy-delaying (same poll cadence).
      // Race-to-sleep: run the brief wake windows at normal clock, not LOW_POWER_FREQ.
      // The board's sleep-floor current is paid per-millisecond regardless of CPU
      // speed, so finishing the per-wake work ~16x faster and returning to sleep
      // costs less charge than stretching the window at 10 MHz (measured at 10 MHz:
      // 8.8 mA for 4.5 ms per wake). The downclock below only serves the pre-sleep
      // 100 Hz delay-poll phase. The lightSleep()-rejected fallback delay() then
      // also runs at normal clock, but that only happens when USB (externally
      // powered), WiFi, or a render Lock (full speed wanted anyway) is active.
      powerManager.setPowerSaving(false);
      if (gpio.isDebouncePending() || gpio.consumeTouchEdge()) {
        // A raw button-state change is mid-debounce: commitment needs a second
        // matching sample, so poll again quickly instead of sleeping a slice —
        // a tap shorter than the 50 ms cadence would otherwise land in a single
        // sample and be dropped, and every press would commit a slice late.
        delayWallClock(10);
      } else if (!powerManager.lightSleep(gpio)) {
        // Light sleep declined = a render Lock, USB, or WiFi is active — the
        // chip is at full clock anyway, so poll at 100 Hz. A 50 ms cadence
        // here dropped sub-slice power taps (a press needs two samples >=5 ms
        // apart to commit), which made short-press sleep flaky during renders
        // — exactly when a render Lock forces this fallback.
        delayWallClock(10);
      }
    } else {
      // Response window after recent input: keep 100 Hz polling for snappy interaction,
      // but downclock once rapid-input bursts have settled — renders re-raise the clock
      // via HalPowerManager::Lock, so full speed only serves loop bookkeeping here
      if (idleMs >= HalPowerManager::IDLE_DOWNCLOCK_MS) {
        powerManager.setPowerSaving(true);
      }
      delayWallClock(10);
    }
  }
}
