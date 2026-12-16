#include "HalClock.h"

#include <Logging.h>
#include <Rtc.h>
#include <WiFi.h>
#include <esp_sntp.h>
#include <stdarg.h>
#include <sys/time.h>
#include <time.h>

#include <cassert>
#include <cstring>

HalClock halClock;  // Singleton instance

// Battery-backed I2C RTC described by the board profile (X4 Pro's BM8563 at 0x51 on the
// shared touch bus -- RtcType::Pcf8563 names the register family it speaks, not the part; other
// boards carry a PCF8563/PCF85063/RX8130). X3's DS3231 keeps the bespoke Wire
// path below instead, so this object is only ever brought up on other boards.
//
// It is a *source* for the POSIX system clock, not a second read path: seeded
// once in begin() and written back after an NTP sync, which keeps getTime() and
// getDate() free of I2C while still surviving a deep sleep (a chip reset, which
// loses the system clock). Boards with no RTC have rtcAddr == 0, so begin()
// returns false without touching the bus.
static freeink::Rtc hwRtc;

// SD-log sink, installed by the owner (main.cpp). Null until then, and null in builds that
// never install one, so every trace call below is a single branch.
static void (*clkTraceSink)(const char* line) = nullptr;

void HalClock::setTraceSink(void (*sink)(const char* line)) { clkTraceSink = sink; }

// Formats into a stack buffer and hands one line to the sink. 128 bytes: the longest line
// here is the server list, and the resource protocol caps locals at 256.
static void clkTrace(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void clkTrace(const char* fmt, ...) {
  if (clkTraceSink == nullptr) return;
  char line[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  clkTraceSink(line);
}

// Earliest plausible "real" UTC epoch (2020-01-01). The system clock starts at
// ~0 (1970) on a cold boot and only jumps past this once NTP delivers a packet.
static constexpr time_t MIN_VALID_EPOCH = 1577836800L;

// X4 has no battery-backed RTC chip. The ESP RTC-backed POSIX clock may survive a
// software reset, but to be robust we also stash the last-known epoch here.
// RTC_NOINIT survives ESP.restart() (the silent heap-defrag reboot) but is cleared
// on power loss — exactly the lifetime we want for an approximate carry-over time.
RTC_NOINIT_ATTR uint32_t halClockSavedEpoch;
RTC_NOINIT_ATTR uint32_t halClockSavedMagic;
static constexpr uint32_t HALCLOCK_EPOCH_MAGIC = 0x7B105AFE;

// DS3231 register layout (BCD encoded):
//   0x00: Seconds  (bits 6-4 = tens, bits 3-0 = ones)
//   0x01: Minutes  (bits 6-4 = tens, bits 3-0 = ones)
//   0x02: Hours    (bit 6 = 12/24 mode, bits 5-4 = tens, bits 3-0 = ones)

static uint8_t bcdToDec(uint8_t bcd) { return ((bcd >> 4) * 10) + (bcd & 0x0F); }
static uint8_t decToBcd(uint8_t dec) { return ((dec / 10) << 4) | (dec % 10); }

// Adopt the hardware RTC's time as the POSIX system clock. Returns false when the
// board has no RTC, the read fails, or the RTC reports its oscillator stopped --
// i.e. it has never been set, so the value would be meaningless.
static bool seedSystemClockFromHwRtc() {
  freeink::Rtc::DateTime dt;
  if (!hwRtc.present() || !hwRtc.now(dt)) return false;

  // The RTC holds UTC (that is what the NTP write-back stores). Converted here by
  // civil-date arithmetic rather than mktime(), whose result depends on TZ -- which
  // is unset this early on a cold boot and UTC0 only once configTzTime() has run.
  // (timegm() is not declared by this newlib.) Days-from-civil, epoch 1970-01-01.
  int y = static_cast<int>(dt.year);
  const unsigned m = dt.month;
  y -= (m <= 2) ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153U * (m + (m > 2 ? -3U : 9U)) + 2U) / 5U + dt.day - 1U;
  const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
  const int64_t days = static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
  const time_t epoch =
      static_cast<time_t>(days * 86400 + dt.hour * 3600 + static_cast<int64_t>(dt.minute) * 60 + dt.second);
  if (epoch <= MIN_VALID_EPOCH) return false;

  const struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
  settimeofday(&tv, nullptr);
  return true;
}

// Persist a freshly NTP-synced UTC time into the hardware RTC. Also clears the
// oscillator-stopped flag, so a never-set RTC starts being trusted from here on.
static void writeSystemClockToHwRtc(const struct tm& utc) {
  if (!hwRtc.present()) return;

  freeink::Rtc::DateTime dt;
  dt.year = static_cast<uint16_t>(1900 + utc.tm_year);
  dt.month = static_cast<uint8_t>(utc.tm_mon + 1);
  dt.day = static_cast<uint8_t>(utc.tm_mday);
  dt.hour = static_cast<uint8_t>(utc.tm_hour);
  dt.minute = static_cast<uint8_t>(utc.tm_min);
  dt.second = static_cast<uint8_t>(utc.tm_sec);
  dt.weekday = static_cast<uint8_t>(utc.tm_wday);  // both are 0=Sunday
  if (hwRtc.set(dt)) {
    LOG_INF("CLK", "Hardware RTC set to %04u-%02u-%02u %02u:%02u:%02u UTC", (unsigned)dt.year, (unsigned)dt.month,
            (unsigned)dt.day, (unsigned)dt.hour, (unsigned)dt.minute, (unsigned)dt.second);
  } else {
    LOG_ERR("CLK", "Hardware RTC write failed (time still valid until the next boot)");
    clkTrace("hw rtc write FAILED");
  }
}

void HalClock::begin() {
  if (!gpio.deviceIsX3()) {
    _available = false;
    // Every board but X3 keeps wall-clock time in the POSIX system clock. Bring the
    // board's own RTC up first (a no-op where there isn't one) so an NTP sync later
    // in the session has somewhere to write, then seed the system clock from the
    // best source available.
    hwRtc.begin();
    // Separate from _available on purpose: _available gates the DS3231 read/write path
    // below, which this chip is not on. hasHardwareRtc() folds the two, so the sync-policy
    // callers (WifiSelectionActivity, KOReaderSyncActivity) see the RTC that is really here.
    _hwRtcPresent = hwRtc.present();

    // Source priority, best-kept time first.
    //
    // The battery-backed RTC wins whenever there is one (X4 Pro's BM8563). It is
    // the only source here that genuinely kept time: the IDF's POSIX clock rides
    // RTC_SLOW_CLK, which is the internal ~150kHz RC oscillator on these boards --
    // several percent off and temperature-dependent. Auto-sleep is a deep sleep,
    // i.e. a chip reset, so begin() re-runs on every wake; adopting the POSIX
    // clock there re-seeds from the previous already-drifted value and the error
    // compounds across a reading session. Every successful NTP sync writes back
    // into the chip (writeSystemClockToHwRtc), so it stays current.
    //
    // seedSystemClockFromHwRtc() is a no-op returning false where no such chip
    // exists (X4, and the C3 boards generally), so those fall through to the two
    // software-reset paths below unchanged: prefer the IDF RTC-backed POSIX clock
    // if it is still valid, otherwise the epoch stashed in RTC_NOINIT before the
    // silent heap-defrag restart. Either way the home top-bar clock keeps showing
    // instead of vanishing.
    if (seedSystemClockFromHwRtc()) {
      // Clock is up immediately and offline -- no NTP sync needed
      // (maybeStartBackgroundNtpSync() in main.cpp sees a valid clock and skips
      // powering the radio).
      _ntpConfigured = true;
      LOG_INF("CLK", "Seeded system clock from the hardware RTC");
      clkTrace("boot seeded from hw rtc epoch=%ld", (long)time(nullptr));
    } else if (time(nullptr) > MIN_VALID_EPOCH) {
      _ntpConfigured = true;
      LOG_INF("CLK", "Adopted RTC-preserved system time after reset");
    } else if (halClockSavedMagic == HALCLOCK_EPOCH_MAGIC && halClockSavedEpoch > MIN_VALID_EPOCH) {
      const struct timeval tv = {.tv_sec = static_cast<time_t>(halClockSavedEpoch), .tv_usec = 0};
      settimeofday(&tv, nullptr);
      _ntpConfigured = true;
      LOG_INF("CLK", "Restored system time from RTC_NOINIT after reset");
    }
    // Consume the stash so it's only valid for the immediate next boot (the ~2s
    // silent restart). A deep sleep can last hours — its elapsed time is unknown
    // without an RTC — so a leftover epoch must NOT be restored on a later wake;
    // that path re-syncs NTP instead (see the QuickResume block in main.cpp).
    halClockSavedMagic = 0;
    return;
  }

  // I2C is already initialised by HalPowerManager::begin() for X3 (Wire.begin on
  // SDA20/SCL0) — the shared bus for the DS3231, QMI8658 and BQ27220. begin()
  // runs before halClock.begin() in main.cpp, so the bus is up here.
  // Probe the DS3231 by reading the seconds register.
  Wire.beginTransmission(I2C_ADDR_DS3231);
  Wire.write(DS3231_SEC_REG);
  if (Wire.endTransmission(false) != 0) {
    LOG_INF("CLK", "DS3231 RTC not found");
    _available = false;
    return;
  }
  Wire.requestFrom(I2C_ADDR_DS3231, (uint8_t)1);
  if (Wire.available() < 1) {
    _available = false;
    return;
  }
  Wire.read();  // discard — just testing connectivity

  _available = true;
  LOG_INF("CLK", "DS3231 RTC found");

  // Prime the cache with an initial read
  uint8_t h, m;
  getTime(h, m);
}

void HalClock::persistTimeAcrossReboot() const {
  // X3 keeps time in the DS3231 across resets; nothing to stash.
  if (_available) return;
  const time_t now = time(nullptr);
  if (now <= MIN_VALID_EPOCH) return;  // never synced this session — nothing to carry over
  halClockSavedEpoch = static_cast<uint32_t>(now);
  halClockSavedMagic = HALCLOCK_EPOCH_MAGIC;
}

namespace {
// UTC calendar -> Unix epoch, no timezone involvement (newlib has no timegm).
// Days-from-civil per Howard Hinnant's algorithm.
time_t epochFromUtc(const struct tm& utc) {
  int y = utc.tm_year + 1900;
  const int m = utc.tm_mon + 1;
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153u * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2u) / 5u + utc.tm_mday - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const long days = static_cast<long>(era) * 146097L + static_cast<long>(doe) - 719468L;
  return static_cast<time_t>(days) * 86400 + utc.tm_hour * 3600L + utc.tm_min * 60L + utc.tm_sec;
}
}  // namespace

void HalClock::setTimezone(const char* posixTz) {
  setenv("TZ", posixTz && posixTz[0] != '\0' ? posixTz : "UTC0", 1);
  tzset();
  // Drop both read caches so the next read resolves under the new rule.
  _lastPollMs = 0;
  _lastDatePollMs = 0;
}

// Every board keeps UTC: the DS3231 is written from gmtime in syncFromNTP(), and the
// POSIX clock is configured with UTC0. Local time is therefore purely a TZ question,
// which is what lets a zone with DST be correct year-round.
bool HalClock::utcEpoch(time_t& out) const {
  if (!_available) {
    if (!isPosixTimeValid()) return false;
    out = time(nullptr);
    return true;
  }
  uint8_t hour, minute;
  uint8_t dayOfWeek, date, month;
  uint16_t year;
  if (!getUtcTime(hour, minute) || !getUtcDate(dayOfWeek, date, month, year)) return false;
  struct tm utc = {};
  utc.tm_year = static_cast<int>(year) - 1900;
  utc.tm_mon = static_cast<int>(month) - 1;
  utc.tm_mday = static_cast<int>(date);
  utc.tm_hour = static_cast<int>(hour);
  utc.tm_min = static_cast<int>(minute);
  out = epochFromUtc(utc);
  return true;
}

bool HalClock::localTime(struct tm& out) const {
  time_t utc;
  if (!utcEpoch(utc)) return false;
  localtime_r(&utc, &out);
  return true;
}

bool HalClock::getTime(uint8_t& hour, uint8_t& minute) const {
  struct tm local;
  if (!localTime(local)) return false;
  hour = static_cast<uint8_t>(local.tm_hour);
  minute = static_cast<uint8_t>(local.tm_min);
  return true;
}

bool HalClock::getUtcTime(uint8_t& hour, uint8_t& minute) const {
  if (!_available) {
    if (!isPosixTimeValid()) return false;
    // X4: read POSIX system clock set by NTP (async SNTP may have completed after syncFromNTP() timed out)
    time_t now = time(nullptr);
    struct tm t;
    gmtime_r(&now, &t);
    hour = static_cast<uint8_t>(t.tm_hour);
    minute = static_cast<uint8_t>(t.tm_min);
    return true;
  }

  const unsigned long now = millis();
  if (_lastPollMs != 0 && (now - _lastPollMs) < CLOCK_POLL_MS) {
    hour = _cachedHour;
    minute = _cachedMinute;
    return true;
  }

  // Read 3 bytes starting at register 0x00: seconds, minutes, hours
  Wire.beginTransmission(I2C_ADDR_DS3231);
  Wire.write(DS3231_SEC_REG);
  if (Wire.endTransmission(false) != 0) {
    if (!_hasCachedTime) return false;
    _lastPollMs = now;
    hour = _cachedHour;
    minute = _cachedMinute;
    return true;
  }
  Wire.requestFrom(I2C_ADDR_DS3231, (uint8_t)3);
  if (Wire.available() < 3) {
    if (!_hasCachedTime) return false;
    _lastPollMs = now;
    hour = _cachedHour;
    minute = _cachedMinute;
    return true;
  }

  Wire.read();  // seconds — not needed
  const uint8_t rawMin = Wire.read();
  const uint8_t rawHour = Wire.read();

  _cachedMinute = bcdToDec(rawMin & 0x7F);
  // Handle 12/24h mode: bit 6 high = 12h mode
  if (rawHour & 0x40) {
    // 12h mode: bit 5 = PM, bits 4-0 = hours (1-12)
    uint8_t h12 = bcdToDec(rawHour & 0x1F);
    bool pm = rawHour & 0x20;
    if (h12 == 12) h12 = 0;
    _cachedHour = pm ? (h12 + 12) : h12;
  } else {
    // 24h mode: bits 5-0 = hours (0-23)
    _cachedHour = bcdToDec(rawHour & 0x3F);
  }
  _lastPollMs = now;
  _hasCachedTime = true;

  hour = _cachedHour;
  minute = _cachedMinute;
  return true;
}

bool HalClock::formatTime(char* buf, size_t bufSize, bool use12Hour, TimeSeparator separator) const {
  const char* gap = separator == TimeSeparator::Thin ? "\xE2\x80\x89" : separator == TimeSeparator::Space ? " " : "";
  if (bufSize < (use12Hour ? 9u : 6u) + 2 * strlen(gap)) return false;
  struct tm local;
  if (!localTime(local)) return false;

  if (use12Hour) {
    const bool pm = local.tm_hour >= 12;
    int hour12 = local.tm_hour % 12;
    if (hour12 == 0) hour12 = 12;
    snprintf(buf, bufSize, "%d%s:%s%02d %s", hour12, gap, gap, local.tm_min, pm ? "PM" : "AM");
  } else {
    snprintf(buf, bufSize, "%02d%s:%s%02d", local.tm_hour, gap, gap, local.tm_min);
  }
  return true;
}

bool HalClock::writeTimeToRTC(uint8_t hour, uint8_t minute, uint8_t second) {
  assert(hour < 24);
  assert(minute < 60);
  assert(second < 60);
  Wire.beginTransmission(I2C_ADDR_DS3231);
  Wire.write(DS3231_SEC_REG);    // Start at register 0x00
  Wire.write(decToBcd(second));  // 0x00: Seconds
  Wire.write(decToBcd(minute));  // 0x01: Minutes
  Wire.write(decToBcd(hour));    // 0x02: Hours (24h mode, bit 6 = 0)
  if (Wire.endTransmission() != 0) {
    LOG_ERR("CLK", "Failed to write time to DS3231");
    return false;
  }

  // Invalidate cache so next read fetches fresh data
  _lastPollMs = 0;
  _cachedHour = hour;
  _cachedMinute = minute;
  _hasCachedTime = true;
  return true;
}

bool HalClock::getDate(uint8_t& dayOfWeek, uint8_t& date, uint8_t& month, uint16_t& year) const {
  struct tm local;
  if (!localTime(local)) return false;
  dayOfWeek = static_cast<uint8_t>(local.tm_wday + 1);  // tm_wday: 0=Sunday; DS3231: 1=Sunday
  date = static_cast<uint8_t>(local.tm_mday);
  month = static_cast<uint8_t>(local.tm_mon + 1);
  year = static_cast<uint16_t>(1900 + local.tm_year);
  return true;
}

bool HalClock::getUtcDate(uint8_t& dayOfWeek, uint8_t& date, uint8_t& month, uint16_t& year) const {
  if (!_available) {
    if (!isPosixTimeValid()) return false;
    // X4: read POSIX system clock set by NTP (async SNTP may have completed after syncFromNTP() timed out)
    time_t now = time(nullptr);
    struct tm t;
    gmtime_r(&now, &t);
    dayOfWeek = static_cast<uint8_t>(t.tm_wday + 1);  // tm_wday: 0=Sunday; DS3231: 1=Sunday
    date = static_cast<uint8_t>(t.tm_mday);
    month = static_cast<uint8_t>(t.tm_mon + 1);
    year = static_cast<uint16_t>(1900 + t.tm_year);
    return true;
  }

  const unsigned long now = millis();
  if (_hasCachedDate && _lastDatePollMs != 0 && (now - _lastDatePollMs) < CLOCK_POLL_MS) {
    dayOfWeek = _cachedDayOfWeek;
    date = _cachedDate;
    month = _cachedMonth;
    year = _cachedYear;
    return true;
  }

  // Read 4 bytes starting at DS3231_DOW_REG: day-of-week, date, month, year
  Wire.beginTransmission(I2C_ADDR_DS3231);
  Wire.write(DS3231_DOW_REG);
  if (Wire.endTransmission(false) != 0) {
    if (!_hasCachedDate) return false;
    dayOfWeek = _cachedDayOfWeek;
    date = _cachedDate;
    month = _cachedMonth;
    year = _cachedYear;
    return true;
  }
  Wire.requestFrom(I2C_ADDR_DS3231, (uint8_t)4);
  if (Wire.available() < 4) {
    if (!_hasCachedDate) return false;
    dayOfWeek = _cachedDayOfWeek;
    date = _cachedDate;
    month = _cachedMonth;
    year = _cachedYear;
    return true;
  }

  const uint8_t rawDow = Wire.read();   // 0x03: day-of-week
  const uint8_t rawDate = Wire.read();  // 0x04: date
  const uint8_t rawMon = Wire.read();   // 0x05: month (bit 7 = century)
  const uint8_t rawYear = Wire.read();  // 0x06: year (0-99)

  _cachedDayOfWeek = bcdToDec(rawDow & 0x07);
  _cachedDate = bcdToDec(rawDate & 0x3F);
  _cachedMonth = bcdToDec(rawMon & 0x1F);
  _cachedYear = 2000 + bcdToDec(rawYear);
  _hasCachedDate = true;
  _lastDatePollMs = now;

  dayOfWeek = _cachedDayOfWeek;
  date = _cachedDate;
  month = _cachedMonth;
  year = _cachedYear;
  return true;
}

bool HalClock::getLocalDateTime(uint8_t& dayOfWeek, uint8_t& date, uint8_t& month, uint16_t& year, uint8_t& hour,
                                uint8_t& minute) const {
  struct tm local;
  if (!localTime(local)) return false;
  dayOfWeek = static_cast<uint8_t>(local.tm_wday + 1);  // tm_wday: 0=Sunday; DS3231: 1=Sunday
  date = static_cast<uint8_t>(local.tm_mday);
  month = static_cast<uint8_t>(local.tm_mon + 1);
  year = static_cast<uint16_t>(1900 + local.tm_year);
  hour = static_cast<uint8_t>(local.tm_hour);
  minute = static_cast<uint8_t>(local.tm_min);
  return true;
}

bool HalClock::formatDate(char* buf, size_t bufSize, uint8_t dateFormat) const {
  if (!buf || bufSize < 4) return false;
  struct tm local;
  if (!localTime(local)) return false;

  const unsigned ud = static_cast<unsigned>(local.tm_mday);
  const unsigned umo = static_cast<unsigned>(local.tm_mon + 1);
  const int wd = local.tm_wday;  // 0=Sunday

  static const char* const kMonthNames[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static const char* const kDowNames[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

  const char* mon = (umo >= 1 && umo <= 12) ? kMonthNames[umo - 1] : "???";
  const char* dow3 = (wd >= 0 && wd <= 6) ? kDowNames[wd] : "???";

  switch (dateFormat) {
    default:
    case 0:
      snprintf(buf, bufSize, "%u %s", ud, mon);
      break;  // 30 Jun
    case 1:
      snprintf(buf, bufSize, "%s, %u %s", dow3, ud, mon);
      break;  // Mon, 30 Jun
    case 2:
      snprintf(buf, bufSize, "%02u/%02u", ud, umo);
      break;  // 30/06
    case 3:
      snprintf(buf, bufSize, "%s, %02u/%02u", dow3, ud, umo);
      break;  // Mon, 30/06
  }
  return true;
}

bool HalClock::writeDateToRTC(uint8_t dayOfWeek, uint8_t date, uint8_t month, uint16_t year) {
  Wire.beginTransmission(I2C_ADDR_DS3231);
  Wire.write(DS3231_DOW_REG);
  Wire.write(decToBcd(dayOfWeek));
  Wire.write(decToBcd(date));
  Wire.write(decToBcd(month));
  Wire.write(decToBcd(static_cast<uint8_t>(year % 100)));
  if (Wire.endTransmission() != 0) {
    LOG_ERR("CLK", "Failed to write date to DS3231");
    return false;
  }
  _lastDatePollMs = 0;  // Invalidate date poll timer so next getDate() reads fresh
  _cachedDayOfWeek = dayOfWeek;
  _cachedDate = date;
  _cachedMonth = month;
  _cachedYear = year;
  _hasCachedDate = true;
  return true;
}

bool HalClock::syncFromNTP(uint32_t maxWaitMs, const volatile bool* abortFlag, bool (*shouldAbort)(void* ctx),
                           void* ctx) {
  if (WiFi.status() != WL_CONNECTED) {
    LOG_ERR("CLK", "WiFi not connected, cannot sync NTP");
    clkTrace("sync abort: wifi not connected");
    return false;
  }

  LOG_INF("CLK", "Starting NTP sync...");
  clkTrace("sync start waitMs=%lu hwRtc=%d valid=%d", (unsigned long)maxWaitMs, hasHardwareRtc() ? 1 : 0,
           isPosixTimeValid() ? 1 : 0);
  // Resolve the servers HERE, on this task, and hand configTzTime() IP literals.
  //
  // Passing hostnames makes SNTP own a DNS query: sntp_request() calls dns_gethostbyname() and,
  // when the poll below expires without a packet, we walk away leaving that query parked in
  // DNS_STATE_ASKING with retry timers armed for the rest of the session. Later, the first
  // hostname resolution by anything else (a KOSync TLS connect, say) reaches
  // NetworkManager::hostByName, whose hasGlobalV4/V6 statics flip on the first call after an IP
  // is acquired and take the dns_clear_cache() branch -- a raw lwip core call made with NO
  // LOCK_TCPIP_CORE(). dns_clear_cache aborts the parked query via dns_call_found, which invokes
  // sntp_dns_found(addr=NULL), which retries sntp_request -> dns_gethostbyname -> dns_alloc_pcb
  // -> udp_new_ip_type -> LWIP_ASSERT_CORE_LOCKED() -> panic. That is the
  // "assert failed: udp_new_ip_type ... Required to lock TCPIP core functionality!" crash.
  //
  // dns_gethostbyname() short-circuits on ipaddr_aton() for a literal and returns ERR_OK without
  // enqueuing anything, so with IPs SNTP never allocates a DNS entry at all -- not on the first
  // request, not on a retry, not after a TTL expiry. Our own hostByName() call below also becomes
  // the first resolution after WiFi comes up, so the statics flip (and dns_clear_cache runs)
  // while the DNS table is still empty and there is no callback to fire.
  //
  // static, not stack: lwip's sntp_setservername() stores the POINTER, not a copy, and
  // sntp_request re-reads it on every retry. A stack buffer would leave lwip dereferencing a dead
  // frame. 96 bytes of DRAM; a heap buffer could never be freed.
  //
  // Each slot latches only on SUCCESS. A slot that failed to resolve keeps its hostname (exactly
  // today's behaviour, so never worse) and is retried on the next sync -- the failure is usually
  // "this network's DNS was not up yet", not something permanent, and leaving it latched would
  // keep the hostname in SNTP's hands for the rest of the boot.
  static constexpr size_t kNtpServerLen = 48;  // INET6_ADDRSTRLEN is 46 and CONFIG_LWIP_IPV6=y
  static char ntpPrimary[kNtpServerLen] = "pool.ntp.org";
  static char ntpSecondary[kNtpServerLen] = "time.nist.gov";
  static bool ntpPrimaryIsIp = false;
  static bool ntpSecondaryIsIp = false;
  struct NtpSlot {
    char* name;
    bool* resolved;
  };
  const NtpSlot slots[2] = {{ntpPrimary, &ntpPrimaryIsIp}, {ntpSecondary, &ntpSecondaryIsIp}};
  for (const NtpSlot& slot : slots) {
    if (*slot.resolved) continue;
    IPAddress ip;
    if (WiFi.hostByName(slot.name, ip)) {
      snprintf(slot.name, kNtpServerLen, "%s", ip.toString().c_str());
      *slot.resolved = true;
    } else {
      LOG_ERR("CLK", "NTP host '%s' did not resolve; using the name", slot.name);
      clkTrace("dns miss host=%s", slot.name);
    }
  }
  // Serial-only: SdDebugLog cannot be reached from lib/hal (it would close a dependency cycle,
  // lib/hal -> SdDebugLog -> lib/hal). On the USB-locked X3 the on-device evidence that this
  // worked is the absence of the panic plus a completed KOSYNC leg in opds_debug.txt.
  LOG_INF("CLK", "NTP servers: %s (ip=%d), %s (ip=%d)", ntpPrimary, ntpPrimaryIsIp ? 1 : 0, ntpSecondary,
          ntpSecondaryIsIp ? 1 : 0);
  clkTrace("servers %s(ip=%d) %s(ip=%d)", ntpPrimary, ntpPrimaryIsIp ? 1 : 0, ntpSecondary, ntpSecondaryIsIp ? 1 : 0);
  // configTzTime overwrites the process TZ, and UTC0 is what the rest of this class
  // expects the clock to keep -- but the display rule has to come back afterwards.
  const char* tzBefore = getenv("TZ");
  char savedTz[64] = {0};
  if (tzBefore) snprintf(savedTz, sizeof(savedTz), "%s", tzBefore);
  configTzTime("UTC0", ntpPrimary, ntpSecondary);
  // Mark configured so isPosixTimeValid() / getTime() / getDate() pick up the async SNTP
  // result even if we time out below before the first packet arrives.
  _ntpConfigured = true;

  // Poll for SNTP completion in 100ms steps up to maxWaitMs.
  const int maxAttempts = static_cast<int>(maxWaitMs / 100);
  for (int i = 0; i < maxAttempts; i++) {
    if ((abortFlag && *abortFlag) || (shouldAbort && shouldAbort(ctx))) {
      // Caller requested teardown (e.g. user is opening a book). _ntpConfigured
      // stays set, so a late SNTP packet is still adopted by isPosixTimeValid().
      LOG_INF("CLK", "NTP sync aborted by caller");
      clkTrace("sync aborted by caller after %dms", i * 100);
      setTimezone(savedTz);
      return false;
    }
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
      time_t now = time(nullptr);
      struct tm timeinfo;
      gmtime_r(&now, &timeinfo);

      if (_available) {
        // X3: persist time and date to DS3231 hardware RTC
        if (!writeTimeToRTC(timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec)) {
          return false;
        }
        LOG_INF("CLK", "RTC set to %02d:%02d:%02d UTC", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);

        // tm_wday is 0=Sunday, DS3231 uses 1-based (1=Sunday)
        const uint8_t dow = static_cast<uint8_t>(timeinfo.tm_wday + 1);
        const uint8_t day = static_cast<uint8_t>(timeinfo.tm_mday);
        const uint8_t mon = static_cast<uint8_t>(timeinfo.tm_mon + 1);
        const uint16_t yr = static_cast<uint16_t>(1900 + timeinfo.tm_year);
        if (!writeDateToRTC(dow, day, mon, yr)) {
          LOG_ERR("CLK", "NTP time synced but date write failed (non-fatal)");
        } else {
          LOG_INF("CLK", "RTC date set to %04u-%02u-%02u", (unsigned)yr, (unsigned)mon, (unsigned)day);
        }
      } else {
        // X4: POSIX system clock already set by configTzTime/SNTP
        LOG_INF("CLK", "System clock set to %02d:%02d:%02d UTC", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
        clkTrace("sync ok after %dms epoch=%ld", i * 100, (long)now);
        // Push it into the board's battery-backed RTC (X4 Pro's BM8563) so the
        // time outlives this power cycle. No-op on boards without one.
        writeSystemClockToHwRtc(timeinfo);
      }
      setTimezone(savedTz);
      return true;
    }
    delay(100);
  }

  // SNTP not yet complete — _ntpConfigured is set so async completion will be
  // picked up by isPosixTimeValid() on the next clock read.
  LOG_INF("CLK", "NTP sync pending (SNTP still in progress)");
  clkTrace("sync timeout after %lums, sntp still pending", (unsigned long)maxWaitMs);
  setTimezone(savedTz);  // the rule survives a sync that never landed
  return false;
}
