cmake_minimum_required(VERSION 3.16)
project(crosspoint_reader_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_library(crosspoint_test_common INTERFACE)
target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}
  ${REPO_ROOT}/lib
  # src/util sources are compiled by the host suite, so any lib/ header they include has to
  # resolve here too. Memory.h (makeUniqueNoThrow) is pure standard C++ with no Arduino
  # dependency, so exposing it costs the host build nothing.
  ${REPO_ROOT}/lib/Memory
)
target_compile_options(crosspoint_test_common INTERFACE
  -Wall
  -Wextra
  -pedantic
)

enable_testing()
include(GoogleTest)

add_subdirectory(streaming_json_parser)
add_subdirectory(release_json_parser)
add_subdirectory(differential_rounding)
add_subdirectory(kerning_csr)
add_subdirectory(hyphenation_eval)
add_subdirectory(reading-time-history)
add_subdirectory(book-reading-stats)
add_subdirectory(battery-history)
add_subdirectory(lookup-history)
add_subdirectory(dict-stopwords)
add_subdirectory(dict-clean-word)
add_subdirectory(dict-lookup-session)
add_subdirectory(dict-gloss)
add_subdirectory(bookmark-store)
add_subdirectory(file-window-select)
add_subdirectory(koreader-document-id)
add_subdirectory(docfragment-path)
add_subdirectory(koreader-stats-stream)
add_subdirectory(book-cache-utils)
add_subdirectory(flashcard-deck)
add_subdirectory(lookup-marks)
add_subdirectory(book-katakana-words)
add_subdirectory(utf8_compose)
add_subdirectory(opds_filename)
add_subdirectory(opds_feed_error)
add_subdirectory(opds-string-arena)
add_subdirectory(url_utils)
add_subdirectory(minibidi_arabic)
add_subdirectory(combining_marks)
add_subdirectory(credential_integrity)
add_subdirectory(xml_parser_utils)
add_subdirectory(sd-card-font-advance)
add_subdirectory(text-pool)
add_subdirectory(recent_books_line)
add_subdirectory(recent-books-store)
add_subdirectory(dict-word-select-nav)
add_subdirectory(page-token-scan)
add_subdirectory(index-term)
add_subdirectory(dict-registry-cycle)
add_subdirectory(token_boundary)
add_subdirectory(koreader_xpath_resolver)
add_subdirectory(fs_helpers)
add_subdirectory(progress_comparison)
add_subdirectory(ligature_guard)
add_subdirectory(chapter_html_slim_parser)
add_subdirectory(korean_line_breaking)
add_subdirectory(text_spacing)
add_subdirectory(word_store)
add_subdirectory(em_dash_line_breaking)
add_subdirectory(page_link)
add_subdirectory(button_press_navigation)
add_subdirectory(zip_file)
add_subdirectory(gif_support)
add_subdirectory(glyph_bitmap)
add_subdirectory(home_button)
add_subdirectory(dict-notes)
add_subdirectory(text_book)
add_subdirectory(content_opf_parser)
add_subdirectory(cjk_script)
add_subdirectory(deinflector)
add_subdirectory(dict_tabs)
add_subdirectory(reader_session)
add_subdirectory(plugin_catalog_paging)
add_subdirectory(plugin_manifest_classification)
add_subdirectory(plugin_picker_layout)
add_subdirectory(protected_paths)
add_subdirectory(css-selector-set)
add_subdirectory(css-font-face)
add_subdirectory(xtc_parser)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME confirmation_translations COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_confirmation_translations.py)
add_test(NAME translation_spacing COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_translation_spacing.py)
add_subdirectory(counter_reading)
add_subdirectory(word_lookup_suru)
add_subdirectory(word_lookup_ranking)
add_subdirectory(word_lookup_verb_stems)
add_subdirectory(word_lookup_deinflection)
add_subdirectory(page-translation-index)
add_subdirectory(vertical-layout)
