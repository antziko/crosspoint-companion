add_executable(MatchaContainerTest
  MatchaContainerTest.cpp
  ${REPO_ROOT}/lib/MatchaContainer/MatchaContainer.cpp
)

target_include_directories(MatchaContainerTest PRIVATE
  ${REPO_ROOT}/lib/MatchaContainer
)

target_link_libraries(MatchaContainerTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(MatchaContainerTest)
