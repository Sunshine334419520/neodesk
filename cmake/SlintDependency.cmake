# Pinned Slint C++ binary package (prebuilt runtime + slint-compiler).
#
# Using the official prebuilt package avoids requiring a Rust toolchain to build
# Slint from source. Override NEODESK_SLINT_DIR to use an already extracted
# package root (containing lib/cmake/Slint), e.g. for unsupported platforms.

include_guard(GLOBAL)

if(TARGET Slint::Slint)
  return()
endif()

include(FetchContent)

if(NOT DEFINED NEODESK_ROOT_DIR)
  cmake_path(GET CMAKE_CURRENT_LIST_DIR PARENT_PATH NEODESK_ROOT_DIR)
endif()
if(NOT DEFINED NEODESK_THIRD_PARTY_FETCH_DIR)
  set(NEODESK_THIRD_PARTY_FETCH_DIR
      "${NEODESK_ROOT_DIR}/third_party/fetch"
      CACHE PATH "Shared cache directory for FetchContent sources")
endif()

set(NEODESK_SLINT_DIR "" CACHE PATH
    "Optional path to an extracted Slint C++ package root (contains lib/cmake/Slint)")

if(NEODESK_SLINT_DIR)
  find_package(Slint CONFIG REQUIRED PATHS "${NEODESK_SLINT_DIR}/lib/cmake/Slint" NO_DEFAULT_PATH)
  set(NEODESK_SLINT_LIB_DIR "${NEODESK_SLINT_DIR}/lib" CACHE INTERNAL "")
  return()
endif()

set(_slint_version "1.19.1")
set(_slint_tag "slint-cpp-${_slint_version}")

if(APPLE)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    set(_slint_asset "Slint-cpp-1.19.1-Darwin-arm64.tar.gz")
    set(_slint_dir_name "Slint-cpp-1.19.1-Darwin-arm64")
    set(_slint_sha256 "1b8c886a8e0c06d256ca24a746c0cd2718fa9872ce87a286c3be792df7409cea")
    set(_slint_platform "darwin-arm64")
  else()
    message(FATAL_ERROR
      "No Slint 1.19.1 binary package configured for macOS ${CMAKE_SYSTEM_PROCESSOR}. "
      "Set -DNEODESK_SLINT_DIR=<extracted Slint C++ package root>.")
  endif()
elseif(UNIX AND NOT APPLE)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(_slint_asset "Slint-cpp-1.19.1-Linux-x86_64.tar.gz")
    set(_slint_dir_name "Slint-cpp-1.19.1-Linux-x86_64")
    set(_slint_sha256 "fd79df65ab912a27a8877fe1a7d1142f6569d92ac3aa8a35d1e67dfb647d9222")
    set(_slint_platform "linux-x86_64")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(_slint_asset "Slint-cpp-1.19.1-Linux-arm64.tar.gz")
    set(_slint_dir_name "Slint-cpp-1.19.1-Linux-arm64")
    set(_slint_sha256 "9e01005fc2174cdfbcef91dc3c860f9971bec4e7226107c2226dd511ffcf46b7")
    set(_slint_platform "linux-arm64")
  else()
    message(FATAL_ERROR
      "No Slint 1.19.1 binary package configured for Linux ${CMAKE_SYSTEM_PROCESSOR}. "
      "Set -DNEODESK_SLINT_DIR=<extracted Slint C++ package root>.")
  endif()
elseif(WIN32)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64|amd64)$")
    set(_slint_asset "Slint-cpp-1.19.1-win64-MSVC-AMD64.exe")
    set(_slint_dir_name "slint-cpp-1.19.1-win64-MSVC-AMD64")
    set(_slint_sha256 "0f859dad80517120094cce5acace65c4cace24bd25329f29806ad1d8c561a4be")
    set(_slint_platform "win64-msvc-amd64")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
    set(_slint_asset "Slint-cpp-1.19.1-win64-MSVC-ARM64.exe")
    set(_slint_dir_name "slint-cpp-1.19.1-win64-MSVC-ARM64")
    set(_slint_sha256 "73d31bb6d6854da803165badd8621bcd333d4a5fff6d6df2fb8bee573f618266")
    set(_slint_platform "win64-msvc-arm64")
  else()
    message(FATAL_ERROR
      "No Slint 1.19.1 binary package configured for Windows ${CMAKE_SYSTEM_PROCESSOR}. "
      "Set -DNEODESK_SLINT_DIR=<extracted Slint C++ package root>.")
  endif()
else()
  message(FATAL_ERROR "Unsupported platform for Slint binary package; set -DNEODESK_SLINT_DIR.")
endif()

message(STATUS "Slint ${_slint_version}: ${_slint_asset} (pinned)")

set(_slint_cache_source_dir
    "${NEODESK_THIRD_PARTY_FETCH_DIR}/${_slint_tag}-${_slint_platform}")

# Reuse the extracted prebuilt package across build dirs when present.
if(WIN32)
  if(NOT EXISTS "${_slint_cache_source_dir}/lib/cmake/Slint/SlintConfig.cmake")
    set(_slint_installer "${NEODESK_THIRD_PARTY_FETCH_DIR}/${_slint_asset}")
    if(NOT EXISTS "${_slint_installer}")
      message(STATUS "Downloading Slint ${_slint_version} Windows installer")
      file(DOWNLOAD
        "https://github.com/slint-ui/slint/releases/download/v${_slint_version}/${_slint_asset}"
        "${_slint_installer}"
        EXPECTED_HASH SHA256=${_slint_sha256}
        TLS_VERIFY ON
        STATUS _slint_download_status
      )
      list(GET _slint_download_status 0 _slint_download_code)
      if(NOT _slint_download_code EQUAL 0)
        list(GET _slint_download_status 1 _slint_download_error)
        message(FATAL_ERROR "Failed to download Slint Windows package: ${_slint_download_error}")
      endif()
    else()
      file(SHA256 "${_slint_installer}" _slint_installer_hash)
      if(NOT _slint_installer_hash STREQUAL _slint_sha256)
        message(FATAL_ERROR
          "Cached Slint Windows installer hash mismatch: ${_slint_installer}")
      endif()
    endif()
    message(STATUS "Extracting Slint ${_slint_version} Windows package")
    if(EXISTS "${_slint_cache_source_dir}")
      file(REMOVE_RECURSE "${_slint_cache_source_dir}")
    endif()
    file(TO_NATIVE_PATH "${_slint_cache_source_dir}" _slint_native_dir)
    execute_process(
      COMMAND "${_slint_installer}" /S "/D=${_slint_native_dir}"
      RESULT_VARIABLE _slint_install_result
    )
    if(NOT _slint_install_result EQUAL 0)
      message(FATAL_ERROR
        "Slint Windows installer failed with exit code ${_slint_install_result}")
    endif()
  endif()
  set(_slint_package_root "${_slint_cache_source_dir}")
  if(NOT EXISTS "${_slint_package_root}/lib/cmake/Slint/SlintConfig.cmake")
    message(FATAL_ERROR "Slint package extraction failed: ${_slint_package_root}")
  endif()
  message(STATUS "Using cached Slint package: ${_slint_package_root}")
else()
  if(EXISTS "${_slint_cache_source_dir}/lib/cmake/Slint/SlintConfig.cmake")
    set(_slint_package_root "${_slint_cache_source_dir}")
    message(STATUS "Using cached Slint package: ${_slint_package_root}")
  else()
    set(_slint_url
        "https://github.com/slint-ui/slint/releases/download/v${_slint_version}/${_slint_asset}")
    FetchContent_Declare(
      slint_cpp_prebuilt
      URL "${_slint_url}"
      URL_HASH "SHA256=${_slint_sha256}"
      SOURCE_DIR "${_slint_cache_source_dir}"
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(slint_cpp_prebuilt)

    set(_slint_package_root "${slint_cpp_prebuilt_SOURCE_DIR}")
    if(NOT EXISTS "${_slint_package_root}/lib/cmake/Slint/SlintConfig.cmake" AND
       EXISTS "${slint_cpp_prebuilt_SOURCE_DIR}/${_slint_dir_name}/lib/cmake/Slint/SlintConfig.cmake")
      set(_slint_package_root "${slint_cpp_prebuilt_SOURCE_DIR}/${_slint_dir_name}")
    endif()
    if(NOT EXISTS "${_slint_package_root}/lib/cmake/Slint/SlintConfig.cmake")
      message(FATAL_ERROR "Slint package extraction failed: ${_slint_package_root}")
    endif()
  endif()
endif()

find_package(Slint CONFIG REQUIRED PATHS "${_slint_package_root}/lib/cmake/Slint" NO_DEFAULT_PATH)
set(NEODESK_SLINT_LIB_DIR "${_slint_package_root}/lib" CACHE INTERNAL "")
if(WIN32)
  set(NEODESK_SLINT_RUNTIME_DLL
      "${_slint_package_root}/lib/slint_cpp.dll" CACHE INTERNAL "")
  function(neodesk_copy_slint_runtime target)
    if(NEODESK_SLINT_RUNTIME_DLL)
      add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${NEODESK_SLINT_RUNTIME_DLL}"
                "$<TARGET_FILE_DIR:${target}>")
    endif()
  endfunction()
else()
  function(neodesk_copy_slint_runtime target)
  endfunction()
endif()
