add_executable(BookKatakanaWordsTest
  BookKatakanaWordsTest.cpp
  ${REPO_ROOT}/src/util/BookKatakanaWords.cpp
)

# Shares the real-file HalStorage stub with test/dict-lookup-session (listed first so it wins).
target_include_directories(BookKatakanaWordsTest PRIVATE
  ${REPO_ROOT}/test/dict-lookup-session/stubs
  ${REPO_ROOT}/src
  ${REPO_ROOT}/lib/Epub   # Epub/RubyGlossary.h: SpanKey, hashText, longestKeyAt
  ${REPO_ROOT}/lib/Utf8   # util/CjkScript.h
)

target_link_libraries(BookKatakanaWordsTest PRIVATE
  GTest::gtest_main
  crosspoint_test_common
)

gtest_discover_tests(BookKatakanaWordsTest)
