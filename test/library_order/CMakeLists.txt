add_executable(LibraryOrderTest
  LibraryOrderTest.cpp
  ${REPO_ROOT}/src/util/LibraryOrder.cpp
  ${REPO_ROOT}/src/util/MangaSeries.cpp
  ${REPO_ROOT}/lib/LibraryText/LibraryText.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)

target_include_directories(LibraryOrderTest PRIVATE
  ${REPO_ROOT}/src/util
  ${REPO_ROOT}/lib/LibraryText
  ${REPO_ROOT}/lib/Utf8
)

target_link_libraries(LibraryOrderTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(LibraryOrderTest)
