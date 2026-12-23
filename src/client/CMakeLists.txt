add_library(neodesk_client STATIC
  video_presenter.cpp
)
add_library(Neodesk::client ALIAS neodesk_client)
target_include_directories(neodesk_client PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/.."
  "${NEODESK_SRC_DIR}/neortc/include"
)
target_include_directories(neodesk_client PRIVATE
  "${NEODESK_SRC_DIR}/neortc/src"
)
target_link_libraries(neodesk_client
  PUBLIC Neodesk::platform Neodesk::observability Neodesk::config NeoBase::neobase
  PRIVATE neortc_internal
)
target_compile_features(neodesk_client PUBLIC cxx_std_20)
if(TARGET NeoRtc::neortc)
  target_sources(neodesk_client PRIVATE controller_session.cpp)
  target_link_libraries(neodesk_client
    PUBLIC Neodesk::signaling NeoRtc::neortc
  )
  target_compile_definitions(neodesk_client PUBLIC NEODESK_CLIENT_HAVE_RTC=1)
else()
  target_compile_definitions(neodesk_client PUBLIC NEODESK_CLIENT_HAVE_RTC=0)
endif()

option(NEODESK_CLIENT_BUILD_TESTS "Build NeoDesk client tests" ON)
if(NEODESK_CLIENT_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_client_video_presenter_test
    tests/video_presenter_test.cpp)
  target_include_directories(neodesk_client_video_presenter_test PRIVATE
    "${NEODESK_SRC_DIR}/neortc/src"
  )
  target_link_libraries(neodesk_client_video_presenter_test
    PRIVATE neodesk_client neortc_internal NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_client_video_presenter_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_client_video_presenter_test)
endif()
