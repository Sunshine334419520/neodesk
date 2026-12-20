add_library(neodesk_signaling STATIC
  signaling_transport.cpp
  control_plane_client.cpp
  websocket_signaling_channel.cpp
)
add_library(Neodesk::signaling ALIAS neodesk_signaling)
target_include_directories(neodesk_signaling
  PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${NEODESK_SRC_DIR}/neortc/include"
)
target_link_libraries(neodesk_signaling
  PUBLIC Neodesk::protocol Neodesk::net NeoBase::neobase
)
target_compile_features(neodesk_signaling PUBLIC cxx_std_20)

if(NEODESK_SIGNALING_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_signaling_transport_test
    tests/signaling_transport_test.cpp)
  target_link_libraries(neodesk_signaling_transport_test
    PRIVATE neodesk_signaling NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_signaling_transport_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_signaling_transport_test)

  if(TARGET neortc_internal)
    add_executable(neodesk_signaling_loopback_test
      tests/signaling_loopback_test.cpp)
    target_include_directories(neodesk_signaling_loopback_test PRIVATE
      "${NEODESK_SRC_DIR}/neortc/src"
      "${NEODESK_SRC_DIR}/neortc/tests"
    )
    target_link_libraries(neodesk_signaling_loopback_test
      PRIVATE neodesk_signaling neortc_internal NeoBase::neobase GTest::gtest_main)
    target_compile_features(neodesk_signaling_loopback_test PRIVATE cxx_std_20)
    gtest_discover_tests(neodesk_signaling_loopback_test)
  endif()
endif()
