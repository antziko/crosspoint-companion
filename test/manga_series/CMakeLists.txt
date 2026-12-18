add_executable(MangaSeriesTest
  MangaSeriesTest.cpp
  ${REPO_ROOT}/src/util/MangaSeries.cpp
)

target_include_directories(MangaSeriesTest PRIVATE
  ${REPO_ROOT}/src/util
)

target_link_libraries(MangaSeriesTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(MangaSeriesTest)
