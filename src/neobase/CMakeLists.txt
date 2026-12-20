cmake_minimum_required(VERSION 3.20)
project(NeoBase VERSION 0.1.0 LANGUAGES CXX)

if(NOT DEFINED NEODESK_ROOT_DIR)
  cmake_path(GET CMAKE_CURRENT_SOURCE_DIR PARENT_PATH _neodesk_src_dir)
  cmake_path(GET _neodesk_src_dir PARENT_PATH NEODESK_ROOT_DIR)
endif()

add_library(neobase INTERFACE)
add_library(NeoBase::neobase ALIAS neobase)
target_include_directories(neobase INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_compile_features(neobase INTERFACE cxx_std_20)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(_neobase_default_build_tests ON)
else()
  set(_neobase_default_build_tests OFF)
endif()

option(NEOBASE_BUILD_TESTS "Build NeoBase tests" ${_neobase_default_build_tests})

if(NEOBASE_BUILD_TESTS)
  if(NOT TARGET GTest::gtest_main)
    include("${NEODESK_ROOT_DIR}/cmake/GoogleTestDependency.cmake")
  endif()
  include(GoogleTest)
  enable_testing()

  add_executable(neobase_result_test tests/result_test.cpp)
  target_link_libraries(neobase_result_test PRIVATE neobase GTest::gtest_main)
  target_compile_features(neobase_result_test PRIVATE cxx_std_20)
  gtest_discover_tests(neobase_result_test)
endif()
