#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// A manga series is the folder its volumes sit in: /manga/kingdom-raw/kingdom-897.matcha is volume
// "kingdom-897" of series "kingdom-raw". A volume needs two folder levels, so loose files in a
// collection folder (/manga/oneshot.matcha) stay stand-alone. Pure string work; host-tested.
namespace mangaseries {

// A .matcha file, or a path with no extension (a converted manga folder; the only folder books).
bool isVolumePath(std::string_view path);
// The series folder of a volume ("/manga/kingdom-raw"), or empty when it has none.
std::string_view seriesFolder(std::string_view path);
// Identity of a series folder: FNV-1a over the ASCII-folded path (exFAT is case-insensitive). 0 = none.
uint32_t seriesKey(std::string_view path);
// "kingdom-raw" for a volume of that series; empty without one.
std::string_view seriesName(std::string_view path);
// The file name without folder or ".matcha": "kingdom-897".
std::string_view volumeName(std::string_view path);
// The last run of digits in the volume name (897); UINT32_MAX when it has none.
uint32_t volumeNumber(std::string_view path);
// Where the series' summed reading stats live.
std::string cachePath(uint32_t key);

}  // namespace mangaseries
