#include "MangaSeriesStats.h"

#include <Arduino.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MangaPanel.h>
#include <Memory.h>
#include <SdDebugLog.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "BookReadingStats.h"
#include "DailyReadingLog.h"
#include "ReadingTimeHistory.h"

namespace MangaSeriesStats {
namespace {

constexpr uint8_t VOLUMES_VERSION = 1;
constexpr uint16_t MAX_VOLUMES = 500;
constexpr size_t NAME_BYTES = 256;

uint32_t pathHash(const std::string& path) {
  uint32_t h = 2166136261u;
  for (const char c : path) {
    h ^= static_cast<uint8_t>(c);
    h *= 16777619u;
  }
  return h;
}

std::string volumesPath(const std::string& seriesCache) { return seriesCache + "/volumes.bin"; }

void readVolumes(const std::string& seriesCache, std::vector<uint32_t>& out) {
  out.clear();
  HalFile f;
  if (!Storage.openFileForRead("MSER", volumesPath(seriesCache).c_str(), f)) return;
  uint8_t version = 0;
  uint16_t count = 0;
  if (f.read(&version, 1) != 1 || version != VOLUMES_VERSION) return;
  if (f.read(&count, sizeof(count)) != static_cast<int>(sizeof(count))) return;
  count = std::min(count, MAX_VOLUMES);
  out.resize(count);
  const int want = static_cast<int>(count * sizeof(uint32_t));
  if (count > 0 && f.read(out.data(), count * sizeof(uint32_t)) != want) out.clear();
}

void writeVolumes(const std::string& seriesCache, const std::vector<uint32_t>& volumes) {
  HalFile f;
  if (!Storage.openFileForWrite("MSER", volumesPath(seriesCache).c_str(), f)) {
    LOG_ERR("MSER", "Could not write volumes.bin");
    return;
  }
  const uint8_t version = VOLUMES_VERSION;
  const uint16_t count = static_cast<uint16_t>(std::min<size_t>(volumes.size(), MAX_VOLUMES));
  f.write(&version, 1);
  f.write(reinterpret_cast<const uint8_t*>(&count), sizeof(count));
  if (count > 0) f.write(reinterpret_cast<const uint8_t*>(volumes.data()), count * sizeof(uint32_t));
}

// Sums every read volume in `seriesFolder` into a fresh series.
void backfill(const std::string& seriesCache, const std::string& seriesFolder, BookReadingStats& out) {
  const unsigned long startMs = millis();
  out = BookReadingStats{};
  std::vector<uint32_t> volumes;
  // Merged per-day seconds over the newest volume's window: u32 so sums do not saturate early.
  auto merged = makeUniqueNoThrow<uint32_t[]>(DailyReadingLog::DAYS);
  auto slots = makeUniqueNoThrow<uint16_t[]>(DailyReadingLog::DAYS);
  auto name = makeUniqueNoThrow<char[]>(NAME_BYTES);
  if (!merged || !slots || !name) {
    LOG_ERR("MSER", "OOM: series backfill");
    return;
  }
  memset(merged.get(), 0, DailyReadingLog::DAYS * sizeof(uint32_t));
  uint32_t anchor = 0;
  uint32_t paceWeighted = 0;
  uint32_t paceSamples = 0;

  HalFile dir = Storage.open(seriesFolder.c_str());
  if (dir && dir.isDirectory()) {
    for (auto file = dir.openNextFile(); file && volumes.size() < MAX_VOLUMES; file = dir.openNextFile()) {
      file.getName(name.get(), NAME_BYTES);
      if (name[0] == '.') continue;
      const std::string path = seriesFolder + "/" + name.get();
      const bool isDir = file.isDirectory();
      file.close();
      if (isDir ? !manga::MangaBook::isMangaFolder(path) : !FsHelpers::hasMatchaExtension(path)) continue;
      const std::string cache = manga::MangaBook::cachePathFor(path);
      if (!Storage.exists((cache + "/stats.bin").c_str())) continue;
      const BookReadingStats vol = BookReadingStats::load(cache);
      if (vol.totalReadingSeconds == 0) continue;
      volumes.push_back(pathHash(cache));
      out.totalReadingSeconds += vol.totalReadingSeconds;
      out.unattributedSeconds += vol.unattributedSeconds;
      if (vol.lastReadDayIndex > out.lastReadDayIndex ||
          (vol.lastReadDayIndex == out.lastReadDayIndex &&
           vol.lastReadHour * 60 + vol.lastReadMinute > out.lastReadHour * 60 + out.lastReadMinute)) {
        out.lastReadDayIndex = vol.lastReadDayIndex;
        out.lastReadHour = vol.lastReadHour;
        out.lastReadMinute = vol.lastReadMinute;
      }
      paceWeighted += static_cast<uint32_t>(vol.avgSecondsPerForwardPage) * vol.paceSampleCount;
      paceSamples += vol.paceSampleCount;

      uint32_t volAnchor = 0;
      if (!DailyReadingLog::readAll((cache + "/book_daily.bin").c_str(), volAnchor, slots.get())) continue;
      // Re-anchor the merged ring on the newest day seen; days that fall out of the window drop.
      if (volAnchor > anchor) {
        const uint32_t shift = std::min<uint32_t>(volAnchor - anchor, DailyReadingLog::DAYS);
        for (uint32_t i = 0; i < shift; i++) merged[(volAnchor - i) % DailyReadingLog::DAYS] = 0;
        anchor = volAnchor;
      }
      for (uint32_t back = 0; back < DailyReadingLog::DAYS && back <= volAnchor; back++) {
        const uint32_t day = volAnchor - back;
        if (anchor - day >= DailyReadingLog::DAYS) break;
        merged[day % DailyReadingLog::DAYS] += slots[day % DailyReadingLog::DAYS];
      }
    }
  }
  if (paceSamples > 0) {
    out.avgSecondsPerForwardPage = static_cast<uint16_t>(paceWeighted / paceSamples);
    out.paceSampleCount = static_cast<uint16_t>(std::min<uint32_t>(paceSamples, UINT16_MAX));
  }

  // The dated history, replayed oldest day first so it is a live history (not a merged display copy).
  auto history = makeUniqueNoThrow<ReadingTimeHistory>();
  if (history && anchor > 0) {
    const uint32_t oldest = anchor >= DailyReadingLog::DAYS - 1 ? anchor - (DailyReadingLog::DAYS - 1) : 0;
    for (uint32_t day = oldest; day <= anchor; day++) {
      const uint32_t secs = merged[day % DailyReadingLog::DAYS];
      if (secs == 0) continue;
      uint16_t year = 0;
      uint8_t month = 0;
      uint8_t dayOfMonth = 0;
      readingHistoryDateFromDayIndex(day, year, month, dayOfMonth);
      // Day index 0 is 2000-01-01, a Saturday; recordDay takes the DS3231 day (1 = Sunday .. 7).
      const uint8_t dayOfWeek = static_cast<uint8_t>((day + 6) % 7 + 1);
      history->recordDay(year, month, dayOfMonth, dayOfWeek, secs);
    }
    ReadingTimeHistory::save(seriesCache + "/book_time_history.bin", *history);
  }
  if (anchor > 0) {
    for (uint32_t i = 0; i < DailyReadingLog::DAYS; i++) {
      slots[i] = static_cast<uint16_t>(std::min<uint32_t>(merged[i], DailyReadingLog::MAX_SECONDS));
    }
    DailyReadingLog::writeAll((seriesCache + "/book_daily.bin").c_str(), anchor, slots.get());
  }
  writeVolumes(seriesCache, volumes);
  out.save(seriesCache);
  SdDebugLog::log("MANGA", "series backfill vols=%u secs=%lu ms=%lu", static_cast<unsigned>(volumes.size()),
                  static_cast<unsigned long>(out.totalReadingSeconds), static_cast<unsigned long>(millis() - startMs));
}

}  // namespace

// "series_<key>--<folder name>.txt" next to the series folder, as a volume's label: Reading Stats
// names the series from it.
void writeLabel(const std::string& seriesCache, const std::string& seriesFolder) {
  const size_t slash = seriesFolder.rfind('/');
  const std::string folderName = slash == std::string::npos ? seriesFolder : seriesFolder.substr(slash + 1);
  char nameBuf[80];
  FsHelpers::sanitizePathComponentForFat32(folderName.c_str(), nameBuf, sizeof(nameBuf));
  if (nameBuf[0] == '\0') return;
  const std::string labelPath = seriesCache + "--" + nameBuf + ".txt";
  if (Storage.exists(labelPath.c_str())) return;
  HalFile label;
  Storage.openFileForWrite("MSER", labelPath, label);  // empty: the name carries it
}

void ensure(const std::string& seriesCache, const std::string& seriesFolder, BookReadingStats& out) {
  writeLabel(seriesCache, seriesFolder);
  if (Storage.exists((seriesCache + "/stats.bin").c_str())) {
    out = BookReadingStats::load(seriesCache);
    return;
  }
  Storage.mkdir(seriesCache.c_str());
  backfill(seriesCache, seriesFolder, out);
}

void volumeHashes(const std::string& seriesCache, std::vector<uint32_t>& out) { readVolumes(seriesCache, out); }

uint32_t volumeHash(const std::string& volumeCache) { return pathHash(volumeCache); }

uint16_t noteVolume(const std::string& seriesCache, const std::string& volumeCache) {
  std::vector<uint32_t> volumes;
  volumes.reserve(MAX_VOLUMES);
  readVolumes(seriesCache, volumes);
  const uint32_t h = pathHash(volumeCache);
  if (std::find(volumes.begin(), volumes.end(), h) == volumes.end() && volumes.size() < MAX_VOLUMES) {
    volumes.push_back(h);
    writeVolumes(seriesCache, volumes);
  }
  return static_cast<uint16_t>(volumes.size());
}

uint16_t volumeCount(const std::string& seriesCache, const std::string& volumeCache) {
  std::vector<uint32_t> volumes;
  readVolumes(seriesCache, volumes);
  const bool counted = std::find(volumes.begin(), volumes.end(), pathHash(volumeCache)) != volumes.end();
  return static_cast<uint16_t>(volumes.size() + (counted ? 0 : 1));
}

}  // namespace MangaSeriesStats
