add_library(neodesk_config STATIC
  config.cpp
)
add_library(Neodesk::config ALIAS neodesk_config)
target_include_directories(neodesk_config PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_config
  PUBLIC NeoBase::neobase
  PRIVATE nlohmann_json::nlohmann_json
)
target_compile_features(neodesk_config PUBLIC cxx_std_20)

option(NEODESK_CONFIG_BUILD_TESTS "Build NeoDesk config tests" ON)
if(NEODESK_CONFIG_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_config_test tests/config_test.cpp)
  target_link_libraries(neodesk_config_test
    PRIVATE neodesk_config NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_config_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_config_test)
endif()
