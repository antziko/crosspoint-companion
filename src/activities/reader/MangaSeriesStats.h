#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct BookReadingStats;

// Summed reading stats of a manga series (util/MangaSeries.h), kept in the series' cache folder in
// the files a volume uses (stats.bin, book_time_history.bin, book_daily.bin) plus volumes.bin, the
// cache-path hashes of the volumes counted.
namespace MangaSeriesStats {

// Loads the series stats into `out`. The first time (no stats.bin yet) it builds them from the
// volumes already read in `seriesFolder`, so past reading counts. Reads the SD card.
void ensure(const std::string& seriesCache, const std::string& seriesFolder, BookReadingStats& out);
// Counts `volumeCache` among the series' volumes (once). Returns how many volumes are counted.
uint16_t noteVolume(const std::string& seriesCache, const std::string& volumeCache);
// Volumes counted so far, plus `volumeCache` (the open volume) when it is not counted yet.
uint16_t volumeCount(const std::string& seriesCache, const std::string& volumeCache);
// The cache-path hashes of the volumes counted in the series (volumes.bin).
void volumeHashes(const std::string& seriesCache, std::vector<uint32_t>& out);
// The hash volumes.bin keys a volume's cache path ("/.crosspoint/manga_<n>") by.
uint32_t volumeHash(const std::string& volumeCache);

}  // namespace MangaSeriesStats
