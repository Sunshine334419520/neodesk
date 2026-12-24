add_library(neodesk_hostd STATIC
  hostd_service.cpp
  identity.cpp
  pairing_code.cpp
)
add_library(Neodesk::hostd ALIAS neodesk_hostd)
target_include_directories(neodesk_hostd PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_hostd
  PUBLIC Neodesk::ipc Neodesk::core Neodesk::config Neodesk::protocol Neodesk::platform Neodesk::observability NeoBase::neobase
  PRIVATE nlohmann_json::nlohmann_json
)
if(WIN32)
  target_link_libraries(neodesk_hostd PRIVATE bcrypt)
endif()
target_compile_features(neodesk_hostd PUBLIC cxx_std_20)
if(TARGET NeoRtc::neortc)
  target_sources(neodesk_hostd PRIVATE host_session.cpp frame_scheduler.cpp)
  target_link_libraries(neodesk_hostd
    PUBLIC Neodesk::net Neodesk::signaling NeoRtc::neortc
  )
  target_compile_definitions(neodesk_hostd PUBLIC NEODESK_HOSTD_HAVE_RTC=1)
else()
  target_compile_definitions(neodesk_hostd PUBLIC NEODESK_HOSTD_HAVE_RTC=0)
endif()

option(NEODESK_HOSTD_BUILD_TESTS "Build NeoDesk hostd tests" ON)
if(NEODESK_HOSTD_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_hostd_service_test tests/hostd_service_test.cpp)
  target_link_libraries(neodesk_hostd_service_test
    PRIVATE neodesk_hostd NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_hostd_service_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_hostd_service_test)

  add_executable(neodesk_hostd_identity_test tests/identity_test.cpp)
  target_link_libraries(neodesk_hostd_identity_test
    PRIVATE neodesk_hostd NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_hostd_identity_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_hostd_identity_test)

  if(TARGET NeoRtc::neortc)
    add_executable(neodesk_hostd_real_session_test
      tests/hostd_real_session_test.cpp)
    target_include_directories(neodesk_hostd_real_session_test PRIVATE
      "${NEODESK_ROOT_DIR}")
    target_link_libraries(neodesk_hostd_real_session_test
      PRIVATE neodesk_hostd Neodesk::client Neodesk::server Neodesk::signaling
              Neodesk::platform NeoBase::neobase GTest::gtest_main)
    target_compile_features(neodesk_hostd_real_session_test PRIVATE cxx_std_20)
    gtest_discover_tests(neodesk_hostd_real_session_test)

    add_executable(neodesk_hostd_frame_scheduler_test
      tests/frame_scheduler_test.cpp)
    target_link_libraries(neodesk_hostd_frame_scheduler_test
      PRIVATE neodesk_hostd NeoBase::neobase GTest::gtest_main)
    target_compile_features(neodesk_hostd_frame_scheduler_test PRIVATE cxx_std_20)
    gtest_discover_tests(neodesk_hostd_frame_scheduler_test)
  endif()
endif()
