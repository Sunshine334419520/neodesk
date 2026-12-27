cmake_minimum_required(VERSION 3.20)
project(NeoRtc VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT DEFINED NEODESK_ROOT_DIR)
  cmake_path(GET CMAKE_CURRENT_SOURCE_DIR PARENT_PATH _neodesk_src_dir)
  cmake_path(GET _neodesk_src_dir PARENT_PATH NEODESK_ROOT_DIR)
endif()

option(NEORT_C_BUILD_WEBRTC_LIB
       "Build the NeoRtc library linked against libwebrtc" ON)
option(NEORT_C_AUTO_FETCH_WEBRTC
       "Fetch, patch and build the pinned upstream WebRTC as part of the build" ON)
set(NEORT_C_WEBRTC_DIR "" CACHE PATH
    "Cache directory for WebRTC source, depot_tools and build artifacts")

if(NOT NEORT_C_WEBRTC_DIR)
  if(DEFINED ENV{NEORT_C_WEBRTC_DIR} AND NOT "$ENV{NEORT_C_WEBRTC_DIR}" STREQUAL "")
    set(NEORT_C_WEBRTC_DIR "$ENV{NEORT_C_WEBRTC_DIR}")
  else()
    set(NEORT_C_WEBRTC_DIR "${NEODESK_ROOT_DIR}/third_party/webrtc")
  endif()
endif()

if(NOT TARGET NeoBase::neobase)
  add_subdirectory("${NEODESK_ROOT_DIR}/src/neobase" "${CMAKE_CURRENT_BINARY_DIR}/_deps/neobase")
endif()

if(NEORT_C_BUILD_WEBRTC_LIB)
  include(cmake/WebRTC.cmake)
endif()

# Non-WebRTC internal infrastructure, built and tested without libwebrtc.
add_library(neortc_internal STATIC
  src/internal/task_queue.cpp
  src/internal/event_dispatcher.cpp
  src/internal/signaling_connector.cpp
  src/internal/validation.cpp
  src/media/video_frame.cpp
)
target_include_directories(neortc_internal
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(neortc_internal PUBLIC NeoBase::neobase)
if(APPLE)
  target_link_libraries(neortc_internal PRIVATE
    "-framework CoreVideo"
    "-framework CoreFoundation"
  )
elseif(WIN32)
  target_link_libraries(neortc_internal PRIVATE d3d11)
endif()
target_compile_features(neortc_internal PUBLIC cxx_std_20)

if(NEORT_C_BUILD_WEBRTC_LIB)
  add_library(neortc STATIC
    src/neortc.cpp
    src/engine/executor_impl.cpp
    src/engine/frame_converter.cpp
    src/engine/runtime_impl.cpp
    src/engine/session_core.cpp
    src/engine/session_impl.cpp
    src/engine/data_channel_impl.cpp
    src/engine/video_track_source.cpp
    src/engine/remote_video_track_impl.cpp
    src/media/hardware_video_codec.cpp
    src/media/video_codec_factories.cpp
  )
  if(APPLE)
    enable_language(OBJCXX)
    target_sources(neortc PRIVATE src/media/hardware_video_codec_mac.mm)
    set_source_files_properties(src/media/hardware_video_codec_mac.mm
      PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  elseif(WIN32)
    target_sources(neortc PRIVATE src/media/hardware_video_codec_win.cpp)
  else()
    target_sources(neortc PRIVATE src/media/hardware_video_codec_stub.cpp)
  endif()
  add_library(NeoRtc::neortc ALIAS neortc)
  target_include_directories(neortc
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${NEORT_C_WEBRTC_SRC_DIR}"
      "${NEORT_C_WEBRTC_GEN_DIR}"
      "${NEORT_C_WEBRTC_SRC_DIR}/third_party/abseil-cpp"
      "${NEORT_C_WEBRTC_SRC_DIR}/third_party/libyuv/include"
  )
  target_link_libraries(neortc
    PUBLIC NeoBase::neobase
    PRIVATE neortc_internal "${NEORT_C_WEBRTC_ARTIFACT}"
  )
  target_compile_features(neortc PUBLIC cxx_std_20)
  add_dependencies(neortc neortc_fetch_webrtc)

  # Match the release GN configuration used to build libwebrtc so inline
  # WebRTC header layouts/assertions stay ABI-compatible.
  target_compile_definitions(neortc PRIVATE
    NDEBUG
    WEBRTC_HAVE_SCTP
    WEBRTC_ENABLE_PROTOBUF=1
    WEBRTC_STRICT_FIELD_TRIALS=0
    WEBRTC_USE_H264
    RTC_ENABLE_VP9
    RTC_ENABLE_H265
    ABSL_ALLOCATOR_NOTHROW=1
    WEBRTC_NON_STATIC_TRACE_EVENT_HANDLERS=0
  )
  if(NOT WIN32)
    target_compile_definitions(neortc PRIVATE WEBRTC_POSIX)
  endif()
  if(APPLE)
    target_compile_definitions(neortc PRIVATE WEBRTC_MAC)
    target_compile_options(neortc PRIVATE
      "-fno-rtti"
      "-Wno-nullability-completeness"
      "-Wno-abstract-final-class"
    )
    target_link_libraries(neortc PRIVATE
      "-framework Accelerate"
      "-framework AudioToolbox"
      "-framework AVFoundation"
      "-framework CoreAudio"
      "-framework CoreFoundation"
      "-framework CoreGraphics"
      "-framework CoreMedia"
      "-framework CoreVideo"
      "-framework Foundation"
      "-framework Security"
      "-framework SystemConfiguration"
      "-framework VideoToolbox"
    )
  elseif(UNIX)
    target_compile_definitions(neortc PRIVATE WEBRTC_LINUX)
    target_link_libraries(neortc PRIVATE dl pthread)
  elseif(WIN32)
    target_compile_definitions(neortc PRIVATE WEBRTC_WIN NOMINMAX)
    target_link_libraries(neortc PRIVATE
      advapi32
      amstrmid
      bcrypt
      crypt32
      d3d11
      dmoguids
      dxgi
      dxguid
      iphlpapi
      mfplat
      mfuuid
      msdmo
      ole32
      secur32
      shlwapi
      strmiids
      user32
      winmm
      wmcodecdspuuid
      ws2_32
    )
  endif()
endif()

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(_neortc_default_build_tests ON)
else()
  set(_neortc_default_build_tests OFF)
endif()
option(NEORT_C_BUILD_TESTS "Build NeoRtc tests" ${_neortc_default_build_tests})

if(NEORT_C_BUILD_TESTS)
  if(NOT TARGET GTest::gtest_main)
    include("${NEODESK_ROOT_DIR}/cmake/GoogleTestDependency.cmake")
  endif()
  include(GoogleTest)
  enable_testing()

  # These tests link neortc_internal (no libwebrtc), so they do not trigger the WebRTC build.
  function(neortc_add_gtest target)
    add_executable(${target} ${ARGN})
    target_include_directories(${target} PRIVATE include src tests)
    target_link_libraries(${target} PRIVATE neortc_internal NeoBase::neobase GTest::gtest_main)
    target_compile_features(${target} PRIVATE cxx_std_20)
    gtest_discover_tests(${target})
  endfunction()

  neortc_add_gtest(neortc_error_result_test tests/error_result_test.cpp)
  neortc_add_gtest(neortc_api_smoke_test tests/api_smoke_test.cpp)
  neortc_add_gtest(neortc_task_queue_test tests/task_queue_test.cpp)
  neortc_add_gtest(neortc_event_dispatcher_test tests/event_dispatcher_test.cpp)
  neortc_add_gtest(neortc_video_frame_test tests/video_frame_test.cpp)
  neortc_add_gtest(neortc_validation_test tests/validation_test.cpp)
  neortc_add_gtest(neortc_signal_test tests/signal_test.cpp)
  neortc_add_gtest(neortc_signaling_connector_test tests/signaling_connector_test.cpp)
  neortc_add_gtest(neortc_state_machine_test tests/state_machine_test.cpp)

  if(NEORT_C_BUILD_WEBRTC_LIB)
    add_executable(neortc_engine_loopback_test tests/engine_loopback_test.cpp)
    target_include_directories(neortc_engine_loopback_test PRIVATE
      include src tests)
    target_link_libraries(neortc_engine_loopback_test
      PRIVATE neortc NeoBase::neobase GTest::gtest_main)
    target_compile_features(neortc_engine_loopback_test PRIVATE cxx_std_20)
    gtest_discover_tests(neortc_engine_loopback_test)

    if(WIN32)
      add_executable(neortc_native_codec_win_test
        tests/native_codec_win_test.cpp)
      target_include_directories(neortc_native_codec_win_test PRIVATE
        include src tests)
      target_link_libraries(neortc_native_codec_win_test
        PRIVATE neortc NeoBase::neobase GTest::gtest_main)
      target_compile_features(neortc_native_codec_win_test PRIVATE cxx_std_20)
      gtest_discover_tests(neortc_native_codec_win_test)
    endif()

    if(APPLE)
      enable_language(OBJCXX)
      add_executable(neortc_native_codec_mac_test
        tests/native_codec_mac_test.mm)
      set_source_files_properties(tests/native_codec_mac_test.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
      target_include_directories(neortc_native_codec_mac_test PRIVATE
        include src tests)
      target_link_libraries(neortc_native_codec_mac_test
        PRIVATE neortc NeoBase::neobase GTest::gtest_main
          "-framework CoreFoundation"
          "-framework CoreVideo"
          "-framework Foundation"
          "-framework Metal")
      target_compile_features(neortc_native_codec_mac_test PRIVATE cxx_std_20)
      gtest_discover_tests(neortc_native_codec_mac_test)
    endif()

    add_executable(neortc_frame_converter_test tests/frame_converter_test.cpp)
    target_include_directories(neortc_frame_converter_test PRIVATE
      include src tests
      "${NEORT_C_WEBRTC_SRC_DIR}"
      "${NEORT_C_WEBRTC_GEN_DIR}"
      "${NEORT_C_WEBRTC_SRC_DIR}/third_party/abseil-cpp"
      "${NEORT_C_WEBRTC_SRC_DIR}/third_party/libyuv/include")
    target_compile_definitions(neortc_frame_converter_test PRIVATE
      NDEBUG
      WEBRTC_HAVE_SCTP
      WEBRTC_ENABLE_PROTOBUF=1
      WEBRTC_STRICT_FIELD_TRIALS=0
      WEBRTC_USE_H264
      RTC_ENABLE_VP9
      RTC_ENABLE_H265
      ABSL_ALLOCATOR_NOTHROW=1
      WEBRTC_NON_STATIC_TRACE_EVENT_HANDLERS=0)
    if(WIN32)
      target_compile_definitions(neortc_frame_converter_test PRIVATE WEBRTC_WIN)
    elseif(APPLE)
      target_compile_definitions(neortc_frame_converter_test PRIVATE WEBRTC_MAC WEBRTC_POSIX)
    else()
      target_compile_definitions(neortc_frame_converter_test PRIVATE WEBRTC_POSIX)
    endif()
    target_link_libraries(neortc_frame_converter_test
      PRIVATE neortc NeoBase::neobase GTest::gtest_main)
    target_compile_features(neortc_frame_converter_test PRIVATE cxx_std_20)
    gtest_discover_tests(neortc_frame_converter_test)
  endif()
endif()
