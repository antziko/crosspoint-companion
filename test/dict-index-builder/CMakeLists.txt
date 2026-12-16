add_executable(DictIndexBuilderTest
  DictIndexBuilderTest.cpp
  ${REPO_ROOT}/src/util/DictIndexBuilder.cpp
)

# Host stand-ins for <HalStorage.h> and <Logging.h> come first.
target_include_directories(DictIndexBuilderTest BEFORE PRIVATE
  ${REPO_ROOT}/test/common/dict_stubs
  ${REPO_ROOT}/src/util
)

target_compile_definitions(DictIndexBuilderTest PRIVATE
  DICT_FIXTURES="${REPO_ROOT}/test/dictionaries"
)

target_link_libraries(DictIndexBuilderTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(DictIndexBuilderTest)
