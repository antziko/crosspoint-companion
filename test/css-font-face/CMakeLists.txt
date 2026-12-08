add_executable(CssFontFaceTest
  CssFontFaceTest.cpp
  ${REPO_ROOT}/lib/Epub/Epub/css/CssParser.cpp
  ${REPO_ROOT}/lib/Epub/Epub/FontObfuscation.cpp
)

target_include_directories(CssFontFaceTest PRIVATE
  ${REPO_ROOT}/test/chapter_html_slim_parser/stubs
  ${REPO_ROOT}/lib
  ${REPO_ROOT}/lib/Epub
  ${REPO_ROOT}/lib/Epub/Epub/css
  ${REPO_ROOT}/lib/Memory
  ${REPO_ROOT}/lib/XmlParserUtils
)

# font-family and @font-face are parsed on PSRAM builds only.
target_compile_definitions(CssFontFaceTest PRIVATE CSS_PARSE_FONT_FAMILIES)

target_link_libraries(CssFontFaceTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
  expat
)

gtest_discover_tests(CssFontFaceTest)
