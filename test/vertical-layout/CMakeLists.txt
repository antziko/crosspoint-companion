add_executable(VerticalLayoutTest
  VerticalLayoutTest.cpp
  ${REPO_ROOT}/lib/Epub/Epub/VerticalLayout.cpp
  ${REPO_ROOT}/lib/Epub/Epub/VerticalParsedText.cpp
  ${REPO_ROOT}/lib/Epub/Epub/Kinsoku.cpp
  ${REPO_ROOT}/lib/Epub/Epub/BookFontMap.cpp
  ${REPO_ROOT}/src/activities/reader/VerticalClipCells.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)

# stubs/ must precede lib/ so the host GfxRenderer, Arduino and Logging stubs win.
target_include_directories(VerticalLayoutTest PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/stubs
  ${REPO_ROOT}/lib/Epub
  ${REPO_ROOT}/lib/Epub/Epub
  ${REPO_ROOT}/lib/EpdFont
  ${REPO_ROOT}/lib/Utf8
  ${REPO_ROOT}/src/activities/reader
)

target_link_libraries(VerticalLayoutTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(VerticalLayoutTest)
