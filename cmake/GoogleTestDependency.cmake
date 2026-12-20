# Pinned GoogleTest dependency for NeoDesk / NeoBase / NeoRtc tests.
#
# Shared by cmake/Dependencies.cmake (top-level build) and by standalone
# neobase/neortc CMake projects when their tests are enabled.

include_guard(GLOBAL)

if(NOT TARGET GTest::gtest_main)
  include(FetchContent)
  include("${CMAKE_CURRENT_LIST_DIR}/DependencyUtils.cmake")

  if(NOT DEFINED NEODESK_ROOT_DIR)
    cmake_path(GET CMAKE_CURRENT_LIST_DIR PARENT_PATH NEODESK_ROOT_DIR)
  endif()
  if(NOT DEFINED NEODESK_THIRD_PARTY_FETCH_DIR)
    set(NEODESK_THIRD_PARTY_FETCH_DIR
        "${NEODESK_ROOT_DIR}/third_party/fetch"
        CACHE PATH "Shared cache directory for FetchContent sources")
  endif()

  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

  neodesk_try_use_cached_git_source(GOOGLETEST
    "${NEODESK_THIRD_PARTY_FETCH_DIR}/googletest-src"
    "063de7e9578f82b369302001269680b4b1553359")
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.18.0  # commit 063de7e9578f82b369302001269680b4b1553359
    GIT_SHALLOW    TRUE
    GIT_PROGRESS   TRUE
    SOURCE_DIR     "${NEODESK_THIRD_PARTY_FETCH_DIR}/googletest-src"
    BINARY_DIR     "${CMAKE_BINARY_DIR}/_deps/googletest-build"
  )
  FetchContent_MakeAvailable(googletest)
endif()
