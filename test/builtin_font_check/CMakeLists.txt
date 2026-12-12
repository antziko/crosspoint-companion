find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Runs share_builtin_tables.py on the real built-in fonts, as the firmware build does, and checks
# the generated faces with the same BuiltinFontCheck the device runs at boot.
set(BUILTIN_FONT_SRC ${REPO_ROOT}/lib/EpdFont/builtinFonts)
set(BUILTIN_FONT_GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
set(BUILTIN_FONT_SCRIPT ${REPO_ROOT}/lib/EpdFont/scripts/share_builtin_tables.py)
file(GLOB BUILTIN_FONT_HEADERS ${BUILTIN_FONT_SRC}/*.h)
add_custom_command(
  OUTPUT ${BUILTIN_FONT_GEN}/BuiltinFontsShared.generated.h
  COMMAND ${Python3_EXECUTABLE} ${BUILTIN_FONT_SCRIPT} ${BUILTIN_FONT_SRC} ${BUILTIN_FONT_GEN}
  DEPENDS ${BUILTIN_FONT_SCRIPT} ${BUILTIN_FONT_HEADERS}
  COMMENT "Sharing and compacting built-in font tables"
)
add_custom_target(builtin_font_check_gen DEPENDS ${BUILTIN_FONT_GEN}/BuiltinFontsShared.generated.h)

add_executable(BuiltinFontCheckTest
  BuiltinFontCheckTest.cpp
  ${REPO_ROOT}/lib/EpdFont/BuiltinFontCheck.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFont.cpp
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
)
add_dependencies(BuiltinFontCheckTest builtin_font_check_gen)
target_include_directories(BuiltinFontCheckTest PRIVATE
  ${BUILTIN_FONT_GEN}
  ${REPO_ROOT}/lib/EpdFont
  ${REPO_ROOT}/lib/Utf8
)
target_link_libraries(BuiltinFontCheckTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(BuiltinFontCheckTest)
