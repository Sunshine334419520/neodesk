add_library(neodesk_core STATIC
  control_lease.cpp
  session_domain.cpp
)
add_library(Neodesk::core ALIAS neodesk_core)
target_include_directories(neodesk_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_core PUBLIC NeoBase::neobase)
target_compile_features(neodesk_core PUBLIC cxx_std_20)

if(NEODESK_CORE_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_core_control_lease_test tests/control_lease_test.cpp)
  target_link_libraries(neodesk_core_control_lease_test
    PRIVATE neodesk_core NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_core_control_lease_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_core_control_lease_test)

  add_executable(neodesk_core_session_domain_test tests/session_domain_test.cpp)
  target_link_libraries(neodesk_core_session_domain_test
    PRIVATE neodesk_core NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_core_session_domain_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_core_session_domain_test)
endif()
