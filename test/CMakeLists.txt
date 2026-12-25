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
# GoogleTest 1.17 converts char8_t in its printer. Limit this Clang diagnostic to the dependency.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(gtest PRIVATE -Wno-character-conversion)
endif()

# Same header-only JSON library and version the firmware links (platformio.ini).
FetchContent_Declare(
  ArduinoJson
  GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
  GIT_TAG v7.4.2
)
FetchContent_MakeAvailable(ArduinoJson)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

add_library(crosspoint_test_common INTERFACE)
target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}
  ${REPO_ROOT}/src
  ${REPO_ROOT}/lib
)
target_compile_options(crosspoint_test_common INTERFACE
  -Wall
  -Wextra
  -pedantic
)

enable_testing()
include(GoogleTest)

file(GLOB OT_SHAPER_SOURCES CONFIGURE_DEPENDS ${REPO_ROOT}/lib/OtShaper/*.cpp)
set(OT_SHAPER_INCLUDE_DIR ${REPO_ROOT}/lib/OtShaper)
add_library(reader_shaping STATIC ${OT_SHAPER_SOURCES}
  ${REPO_ROOT}/lib/EpdFont/ComplexShaper.cpp ${REPO_ROOT}/lib/EpdFont/FlashBlobCache.cpp)
target_include_directories(reader_shaping PRIVATE ${REPO_ROOT}/test/complex_shaper/stubs
  ${REPO_ROOT}/lib/EpdFont ${REPO_ROOT}/lib/Utf8 ${OT_SHAPER_INCLUDE_DIR})
add_subdirectory(streaming_json_parser)
add_subdirectory(release_json_parser)
add_subdirectory(differential_rounding)
add_subdirectory(hyphenation_eval)
add_subdirectory(utf8_compose)
add_subdirectory(content_manifest)
add_subdirectory(content_store)
add_subdirectory(content_presentation)
add_subdirectory(screen_presentation)
add_subdirectory(logging)
add_subdirectory(sd_font)
add_subdirectory(sd_font_registry)
add_subdirectory(gfx_host)
add_subdirectory(hal_storage)
add_subdirectory(pocket_glance)
add_subdirectory(pocket_daily_identity)
add_subdirectory(pocket_daily_settings)
add_subdirectory(pocket_daily_learning_pack)
add_subdirectory(pocket_daily_upload_stream)
add_subdirectory(pocket_daily_staged_firmware)
add_subdirectory(publication_receipt)
add_subdirectory(ota_failure)
add_subdirectory(live_studio)
add_subdirectory(pocket_profile)
add_subdirectory(reading_progress)
add_subdirectory(reading_sync_ble)
add_subdirectory(build_failure)
add_subdirectory(reader_perf)
add_subdirectory(reader_layout)

add_subdirectory(articles)
add_subdirectory(opds_filename)
add_subdirectory(url_utils)
add_subdirectory(opds_feed_error)
add_subdirectory(html_to_plain_text)
add_subdirectory(library_text)
add_subdirectory(library_format)
add_subdirectory(library_index_file)
add_subdirectory(library_builder)
add_subdirectory(minibidi_arabic)
add_subdirectory(combining_marks)
add_subdirectory(credential_integrity)
add_subdirectory(xml_parser_utils)
add_subdirectory(token_boundary)
add_subdirectory(jpeg_scaling)
add_subdirectory(koreader_xpath_resolver)
add_subdirectory(progress_comparison)
add_subdirectory(font_cache_manager)
add_subdirectory(css_parser)
add_subdirectory(chapter_html_slim_parser)
add_subdirectory(book_metadata_cache)
add_subdirectory(korean_line_breaking)
add_subdirectory(em_dash_line_breaking)
add_subdirectory(ligature_guard)
add_subdirectory(page_link)
add_subdirectory(clipping_store)
add_subdirectory(sticky_ai)
add_subdirectory(content_opf_parser)
add_subdirectory(chapter_position)
add_subdirectory(home_button)
add_subdirectory(button_press_navigation)

add_subdirectory(inflate_stream)
add_subdirectory(zip_file)
add_subdirectory(xtc_parser)
add_subdirectory(bmp_stream_writer)
add_subdirectory(png_to_bmp)
add_subdirectory(fs_helpers)
add_subdirectory(http_header)

add_subdirectory(absolute_grayscale)

add_subdirectory(sd_card_font)
add_subdirectory(sd_allocation)
add_subdirectory(glyph_bitmap)

target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}/freeink-sdk/libs/display/FreeInkDisplay/include
  ${REPO_ROOT}/freeink-sdk/libs/font/FreeInkFont/include)
foreach(target reader_layout_test reading_position_layout_test)
  target_sources(${target} PRIVATE
    ${REPO_ROOT}/freeink-sdk/libs/font/FreeInkFont/src/FontAlloc.c
    ${REPO_ROOT}/lib/Memory/BuildScratch.cpp
    ${REPO_ROOT}/lib/miniz/src/InflateStream.cpp
    ${REPO_ROOT}/lib/miniz/src/miniz_impl.c)
  target_include_directories(${target} PRIVATE ${REPO_ROOT}/lib/miniz/src ${REPO_ROOT}/lib/miniz/third_party)
endforeach()

add_subdirectory(wifi_setup)
add_subdirectory(home_inputs)

add_subdirectory(trial_lease)

# Bounded close-delimited legacy file-list response writer.
add_subdirectory(bounded_http)

add_subdirectory(trial_reader)

add_subdirectory(book_cache_utils)
add_subdirectory(book_progress)

add_subdirectory(reader_navigation)

# CrossPoint 2.0 plugin system (shell/services adopted from upstream; see
# docs/upstream-integration-2.0.0.md).
add_subdirectory(plugin_catalog_paging)
add_subdirectory(font_manifest_reader)
add_subdirectory(font_decompressor)
add_subdirectory(plugin_manifest_classification)
add_subdirectory(plugin_picker_layout)
add_subdirectory(protected_paths)
add_subdirectory(opds_http_transport)

add_subdirectory(pocket_agenda)

add_subdirectory(reading_shelf)
add_subdirectory(reader_session)

add_subdirectory(ot_shaper)
add_subdirectory(complex_shaper)
add_subdirectory(indic_text)
add_subdirectory(flash_blob_cache)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME button_remap_release COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_button_remap_release.py)
add_test(NAME dictionary_side_button_navigation COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_dictionary_side_button_navigation.py)
add_test(NAME builtin_font_tables COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_builtin_font_tables.py)
