# Centralized third-party dependency declarations for NeoDesk.
#
# Conventions:
# - Every dependency must be pinned to an exact commit hash (or a verified
#   release artifact with a checksum).
# - Fetched sources are cached under third_party/fetch/ (gitignored) and shared
#   across build directories. Use FETCHCONTENT_SOURCE_DIR_<NAME> to point at a
#   local checkout when needed.
# - Third-party headers must not leak into NeoBase/NeoRtc public headers.
# - WebRTC is NOT managed here; see neortc/tools/bootstrap_webrtc.py.

include_guard(GLOBAL)

include(FetchContent)
include("${CMAKE_CURRENT_LIST_DIR}/DependencyUtils.cmake")

if(NOT DEFINED NEODESK_ROOT_DIR)
  set(NEODESK_ROOT_DIR "${CMAKE_SOURCE_DIR}")
endif()

set(NEODESK_THIRD_PARTY_FETCH_DIR
    "${NEODESK_ROOT_DIR}/third_party/fetch"
    CACHE PATH "Shared cache directory for FetchContent sources")
set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
set(FETCHCONTENT_QUIET OFF)

# ---------------------------------------------------------------------------
# spdlog — logging library (compiled static, uses bundled fmt)
# Pin: v1.17.0
# ---------------------------------------------------------------------------
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE_HO OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS_HO OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

neodesk_try_use_cached_git_source(SPDLOG
  "${NEODESK_THIRD_PARTY_FETCH_DIR}/spdlog-src"
  "79524ddd08a4ec981b7fea76afd08ee05f83755d")
FetchContent_Declare(
  spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG        v1.17.0  # commit 79524ddd08a4ec981b7fea76afd08ee05f83755d
  GIT_SHALLOW    TRUE
  GIT_PROGRESS   TRUE
  # Cache sources across build dirs, but keep build artifacts inside the build tree.
  SOURCE_DIR     "${NEODESK_THIRD_PARTY_FETCH_DIR}/spdlog-src"
  BINARY_DIR     "${CMAKE_BINARY_DIR}/_deps/spdlog-build"
)
FetchContent_MakeAvailable(spdlog)

# ---------------------------------------------------------------------------
# GoogleTest (+ GoogleMock) — unit/loopback tests, run via CTest
# Pin: v1.18.0
# ---------------------------------------------------------------------------
include("${CMAKE_CURRENT_LIST_DIR}/GoogleTestDependency.cmake")

# ---------------------------------------------------------------------------
# Slint C++ binary package — UI (prebuilt runtime + slint-compiler)
# Pin: v1.19.1
# ---------------------------------------------------------------------------
include("${CMAKE_CURRENT_LIST_DIR}/SlintDependency.cmake")

# ---------------------------------------------------------------------------
# nlohmann/json — JSON for signaling / protocol / config
# Pin: v3.12.0 (header-only, use the small official include.zip release asset)
# ---------------------------------------------------------------------------
set(_neodesk_json_dir "${NEODESK_THIRD_PARTY_FETCH_DIR}/nlohmann-json-3.12.0")
if(NOT EXISTS "${_neodesk_json_dir}/include/nlohmann/json.hpp")
  message(STATUS "Downloading nlohmann/json v3.12.0 include.zip")
  file(MAKE_DIRECTORY "${_neodesk_json_dir}")
  file(DOWNLOAD
    "https://github.com/nlohmann/json/releases/download/v3.12.0/include.zip"
    "${_neodesk_json_dir}/include.zip"
    EXPECTED_HASH SHA256=b8cb0ef2dd7f57f18933997c9934bb1fa962594f701cd5a8d3c2c80541559372
    TLS_VERIFY ON
    STATUS _neodesk_json_download_status
  )
  list(GET _neodesk_json_download_status 0 _neodesk_json_download_code)
  if(NOT _neodesk_json_download_code EQUAL 0)
    list(GET _neodesk_json_download_status 1 _neodesk_json_download_error)
    message(FATAL_ERROR "Failed to download nlohmann/json: ${_neodesk_json_download_error}")
  endif()
  file(ARCHIVE_EXTRACT INPUT "${_neodesk_json_dir}/include.zip"
       DESTINATION "${_neodesk_json_dir}")
endif()
if(NOT TARGET nlohmann_json::nlohmann_json)
  add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED GLOBAL)
  set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_neodesk_json_dir}/include")
endif()

# ---------------------------------------------------------------------------
# CLI11 — command-line parsing for hostd and tools
# Pin: v2.7.2 (header-only, use the small official source release asset)
# ---------------------------------------------------------------------------
set(_neodesk_cli11_dir "${NEODESK_THIRD_PARTY_FETCH_DIR}/cli11-2.7.2")
set(_neodesk_cli11_root "${_neodesk_cli11_dir}/CLI11-2.7.2-Source")
if(NOT EXISTS "${_neodesk_cli11_root}/include/CLI/CLI.hpp")
  message(STATUS "Downloading CLI11 v2.7.2 source tarball")
  file(MAKE_DIRECTORY "${_neodesk_cli11_dir}")
  file(DOWNLOAD
    "https://github.com/CLIUtils/CLI11/releases/download/v2.7.2/CLI11-2.7.2-Source.tar.gz"
    "${_neodesk_cli11_dir}/CLI11-2.7.2-Source.tar.gz"
    EXPECTED_HASH SHA256=0cb0ef44c4c7129ea972505ee81e6d09c71b2e7fe59ca3a13c47d8a994d682b2
    TLS_VERIFY ON
    STATUS _neodesk_cli11_download_status
  )
  list(GET _neodesk_cli11_download_status 0 _neodesk_cli11_download_code)
  if(NOT _neodesk_cli11_download_code EQUAL 0)
    list(GET _neodesk_cli11_download_status 1 _neodesk_cli11_download_error)
    message(FATAL_ERROR "Failed to download CLI11: ${_neodesk_cli11_download_error}")
  endif()
  file(ARCHIVE_EXTRACT INPUT "${_neodesk_cli11_dir}/CLI11-2.7.2-Source.tar.gz"
       DESTINATION "${_neodesk_cli11_dir}")
endif()
if(NOT TARGET CLI11::CLI11)
  add_library(CLI11::CLI11 INTERFACE IMPORTED GLOBAL)
  set_target_properties(CLI11::CLI11 PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${_neodesk_cli11_root}/include")
endif()
