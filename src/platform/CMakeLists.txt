add_library(neodesk_platform STATIC
  input_mapping.cpp
)
add_library(Neodesk::platform ALIAS neodesk_platform)
target_include_directories(neodesk_platform
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/.."
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(neodesk_platform PUBLIC NeoBase::neobase)
target_compile_features(neodesk_platform PUBLIC cxx_std_20)

if(APPLE)
  target_sources(neodesk_platform PRIVATE
    macos/video_surface_metal.mm
    macos/screen_capture_screencapturekit.mm
    macos/input_mac.mm
  )
  set_source_files_properties(
    macos/video_surface_metal.mm
    macos/screen_capture_screencapturekit.mm
    macos/input_mac.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_link_libraries(neodesk_platform PUBLIC
    "-framework AppKit"
    "-framework CoreGraphics"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework Foundation"
    "-framework Metal"
    "-framework QuartzCore"
    "-framework CoreFoundation"
    "-framework ScreenCaptureKit"
  )
elseif(WIN32)
  target_sources(neodesk_platform PRIVATE
    windows/screen_capture_dxgi.cpp
    windows/input_win.cpp
    windows/video_surface_d3d11.cpp
  )
  target_link_libraries(neodesk_platform PUBLIC
    d3d11
    d3dcompiler
    dxgi
    dwmapi
    comctl32
    shcore
    user32
    gdi32
  )
else()
  target_sources(neodesk_platform PRIVATE
    screen_capture_unsupported.cpp
    input_unsupported.cpp
    video_surface_unsupported.cpp
  )
endif()

option(NEODESK_PLATFORM_BUILD_TESTS "Build NeoDesk platform tests" ON)
if(NEODESK_PLATFORM_BUILD_TESTS)
  include(GoogleTest)
  add_executable(neodesk_platform_screen_capture_test
    tests/screen_capture_test.cpp)
  target_link_libraries(neodesk_platform_screen_capture_test
    PRIVATE neodesk_platform NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_platform_screen_capture_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_platform_screen_capture_test)

  add_executable(neodesk_platform_input_test tests/input_test.cpp)
  target_link_libraries(neodesk_platform_input_test
    PRIVATE neodesk_platform NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_platform_input_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_platform_input_test)

  add_executable(neodesk_platform_video_surface_test
    tests/video_surface_test.cpp)
  target_link_libraries(neodesk_platform_video_surface_test
    PRIVATE neodesk_platform NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_platform_video_surface_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_platform_video_surface_test)
endif()
