cmake_minimum_required(VERSION 3.16)
project(pdui_host LANGUAGES C CXX)
get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
# Single host archive; no GoogleTest or device-only dependencies.
add_library(pdui_host STATIC
  PocketUIHost.cpp HostChecksums.cpp HostHome.cpp HostReaderLayout.cpp
  ${REPO_ROOT}/src/components/themes/HeaderPainter.cpp
  ${REPO_ROOT}/src/pocket_daily/preview/LayoutInputs.cpp
  ${REPO_ROOT}/src/pocket_daily/PocketGlance.cpp
  ${REPO_ROOT}/src/pocket_daily/PocketAgenda.cpp
  ${REPO_ROOT}/freeink-sdk/libs/ui/FreeInkUI/src/FreeInkUI.cpp
  ${REPO_ROOT}/src/pocket_daily/home/HomeDrawing.cpp
  ${REPO_ROOT}/src/pocket_daily/home/HomeRenderer.cpp
  ${REPO_ROOT}/src/pocket_daily/daily_message.cpp
  ${REPO_ROOT}/src/pocket_daily/PocketProfile.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentCard.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentManifest.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentPageRenderer.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentImageRenderer.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentImage.cpp
  ${REPO_ROOT}/src/pocket_daily/ContentTextLayout.cpp
  ${REPO_ROOT}/lib/GfxRenderer/GfxRenderer.cpp
  ${REPO_ROOT}/lib/GfxRenderer/FontCacheManager.cpp
  ${REPO_ROOT}/lib/GfxRenderer/Bitmap.cpp
  ${REPO_ROOT}/lib/GfxRenderer/BitmapHelpers.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFont.cpp
  ${REPO_ROOT}/lib/EpdFont/EpdFontFamily.cpp
  ${REPO_ROOT}/lib/EpdFont/SdCardFont.cpp
  ${REPO_ROOT}/lib/EpdFont/FontDecompressor.cpp
  ${REPO_ROOT}/lib/InflateReader/InflateReader.cpp
  ${REPO_ROOT}/lib/uzlib/src/tinflate.c
  ${REPO_ROOT}/lib/Utf8/Utf8.cpp
  ${REPO_ROOT}/lib/MiniBidi/BidiUtils.cpp
  ${REPO_ROOT}/lib/MiniBidi/minibidi.c)
target_compile_features(pdui_host PUBLIC cxx_std_20)
set_target_properties(pdui_host PROPERTIES CXX_EXTENSIONS OFF POSITION_INDEPENDENT_CODE ON)
target_include_directories(pdui_host PUBLIC include hal ${REPO_ROOT} ${REPO_ROOT}/src ${REPO_ROOT}/lib
  ${REPO_ROOT}/lib/GfxRenderer ${REPO_ROOT}/lib/EpdFont ${REPO_ROOT}/lib/Utf8
  ${REPO_ROOT}/lib/Memory ${REPO_ROOT}/lib/MiniBidi ${REPO_ROOT}/lib/InflateReader
  ${REPO_ROOT}/lib/uzlib/src)
find_package(ZLIB REQUIRED)
target_compile_options(pdui_host PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(pdui_host PUBLIC ZLIB::ZLIB)
# Generated built-in font headers omit a trailing optional field.
set_source_files_properties(HostHome.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)

target_include_directories(pdui_host PUBLIC
  ${REPO_ROOT}/freeink-sdk/libs/display/FreeInkDisplay/include
  ${REPO_ROOT}/freeink-sdk/libs/font/FreeInkFont/include)
target_sources(pdui_host PRIVATE
  ${REPO_ROOT}/freeink-sdk/libs/font/FreeInkFont/src/FontAlloc.c
  ${REPO_ROOT}/lib/Memory/BuildScratch.cpp)

# Keep project warnings enabled for host code while consuming the pinned SDK as an external dependency.
target_include_directories(pdui_host SYSTEM PUBLIC
  ${REPO_ROOT}/freeink-sdk/libs/ui/FreeInkUI/include
  ${REPO_ROOT}/freeink-sdk/libs/assets/Icons/include)

file(GLOB OT_SHAPER_SOURCES CONFIGURE_DEPENDS ${REPO_ROOT}/lib/OtShaper/*.cpp)
target_sources(pdui_host PRIVATE ${OT_SHAPER_SOURCES}
  ${REPO_ROOT}/lib/EpdFont/ComplexShaper.cpp ${REPO_ROOT}/lib/EpdFont/FlashBlobCache.cpp)
target_include_directories(pdui_host PRIVATE ${REPO_ROOT}/lib/OtShaper)
set_source_files_properties(${REPO_ROOT}/lib/EpdFont/ComplexShaper.cpp PROPERTIES
  COMPILE_DEFINITIONS POCKET_HOST_RENDERER)
