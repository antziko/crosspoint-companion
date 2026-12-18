#include <gtest/gtest.h>

#include "MangaSeries.h"

using namespace mangaseries;

TEST(MangaSeries, FolderTwoLevelsDeepIsTheSeries) {
  EXPECT_EQ(seriesFolder("/manga/kingdom-raw/kingdom-897.matcha"), "/manga/kingdom-raw");
  EXPECT_EQ(seriesName("/manga/kingdom-raw/kingdom-897.matcha"), "kingdom-raw");
  EXPECT_EQ(volumeName("/manga/kingdom-raw/kingdom-897.matcha"), "kingdom-897");
}

TEST(MangaSeries, LooseAndRootVolumesHaveNoSeries) {
  EXPECT_EQ(seriesKey("/manga/oneshot.matcha"), 0u);
  EXPECT_EQ(seriesKey("/oneshot.matcha"), 0u);
  EXPECT_TRUE(seriesName("/manga/oneshot.matcha").empty());
  EXPECT_EQ(volumeName("/manga/oneshot.matcha"), "oneshot");
}

TEST(MangaSeries, OnlyMangaPathsAreVolumes) {
  EXPECT_EQ(seriesKey("/books/austen/emma.epub"), 0u);
  EXPECT_TRUE(isVolumePath("/manga/kingdom-raw/kingdom-1"));  // converted folder
  EXPECT_TRUE(isVolumePath("/manga/kingdom-raw/kingdom-1/"));
  EXPECT_TRUE(isVolumePath("/m/s/v.MATCHA"));
  EXPECT_FALSE(isVolumePath("/m/s/v.txt"));
  EXPECT_EQ(seriesFolder("/manga/kingdom-raw/kingdom-1/"), "/manga/kingdom-raw");
}

TEST(MangaSeries, KeyFoldsCaseAndSeparatesFolders) {
  EXPECT_NE(seriesKey("/manga/kingdom-raw/a.matcha"), 0u);
  EXPECT_EQ(seriesKey("/manga/kingdom-raw/a.matcha"), seriesKey("/Manga/Kingdom-Raw/b.matcha"));
  EXPECT_NE(seriesKey("/manga/kingdom-raw/a.matcha"), seriesKey("/manga/onepiece/a.matcha"));
}

TEST(MangaSeries, VolumeNumberIsTheLastDigitRun) {
  EXPECT_EQ(volumeNumber("/m/s/kingdom-897.matcha"), 897u);
  EXPECT_EQ(volumeNumber("/m/s/v2-ch015.matcha"), 15u);
  EXPECT_EQ(volumeNumber("/m/s/kingdom 12 (raw).matcha"), 12u);
  EXPECT_EQ(volumeNumber("/m/s/special.matcha"), UINT32_MAX);
}

TEST(MangaSeries, CachePathIsHex) {
  EXPECT_EQ(cachePath(0x1a2bu), "/.crosspoint/series_00001a2b");
}
