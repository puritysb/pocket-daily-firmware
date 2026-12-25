# Same decoder pin as platformio.ini; build only its unmodified host source.
FetchContent_Declare(jpegdec
  GIT_REPOSITORY https://github.com/bitbank2/JPEGDEC.git
  GIT_TAG 86282979224c8a32fd51e091ed5a35b0c699a52b
  SOURCE_SUBDIR src)
FetchContent_MakeAvailable(jpegdec)

add_library(jpegdec_host STATIC ${jpegdec_SOURCE_DIR}/src/JPEGDEC.cpp)
target_include_directories(jpegdec_host SYSTEM PUBLIC ${jpegdec_SOURCE_DIR}/src)
target_include_directories(jpegdec_host PRIVATE stubs)
target_compile_definitions(jpegdec_host PUBLIC __LINUX__)

set(converters ${REPO_ROOT}/lib/Epub/Epub/converters)
add_executable(JpegScalingTest JpegScalingTest.cpp
  ${converters}/JpegToFramebufferConverter.cpp
  ${converters}/ImageToFramebufferDecoder.cpp)
target_include_directories(JpegScalingTest BEFORE PRIVATE . stubs
  ${REPO_ROOT}/lib/Epub ${REPO_ROOT}/lib/GfxRenderer ${REPO_ROOT}/lib/Memory)
target_link_libraries(JpegScalingTest PRIVATE crosspoint_test_common jpegdec_host GTest::gtest_main)
gtest_discover_tests(JpegScalingTest)
