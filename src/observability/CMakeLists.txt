add_library(neodesk_observability STATIC
  logging.cpp
  metrics.cpp
)
add_library(Neodesk::observability ALIAS neodesk_observability)
target_include_directories(neodesk_observability PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_observability
  PUBLIC nlohmann_json::nlohmann_json
  PRIVATE spdlog::spdlog
)
target_compile_features(neodesk_observability PUBLIC cxx_std_20)

option(NEODESK_OBSERVABILITY_BUILD_TESTS "Build NeoDesk observability tests" ON)
if(NEODESK_OBSERVABILITY_BUILD_TESTS)
  include(GoogleTest)
  add_executable(neodesk_observability_test tests/observability_test.cpp)
  target_link_libraries(neodesk_observability_test
    PRIVATE neodesk_observability GTest::gtest_main)
  target_compile_features(neodesk_observability_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_observability_test)
endif()
