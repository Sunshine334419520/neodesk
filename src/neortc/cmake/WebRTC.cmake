# Import the pinned WebRTC static library for NeoRtc.
#
# By default the build triggers tools/bootstrap_webrtc.py, which downloads
# depot_tools and the pinned WebRTC checkout into NEORT_C_WEBRTC_DIR, applies
# neortc/patches/*.patch and builds the complete `webrtc` static library.
# Set NEORT_C_AUTO_FETCH_WEBRTC=OFF to require an already prepared cache dir.

if(NOT NEORT_C_WEBRTC_DIR)
  message(FATAL_ERROR "NEORT_C_WEBRTC_DIR must be set")
endif()

if(APPLE)
  set(_neortc_os mac)
elseif(WIN32)
  set(_neortc_os win)
else()
  set(_neortc_os linux)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
  set(_neortc_arch arm64)
else()
  set(_neortc_arch x64)
endif()

set(NEORT_C_PLATFORM_TAG "${_neortc_os}-${_neortc_arch}")
set(NEORT_C_WEBRTC_OUT_REL "out/neortc-${NEORT_C_PLATFORM_TAG}")
if(WIN32)
  set(_neortc_webrtc_lib_name "webrtc.lib")
else()
  set(_neortc_webrtc_lib_name "libwebrtc.a")
endif()
set(NEORT_C_WEBRTC_ARTIFACT
    "${NEORT_C_WEBRTC_DIR}/artifacts/${NEORT_C_PLATFORM_TAG}/${_neortc_webrtc_lib_name}")
set(NEORT_C_WEBRTC_STAMP "${NEORT_C_WEBRTC_DIR}/.neortc/webrtc.stamp")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB NEORT_C_PATCH_FILES CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/patches/*.patch")

if(NEORT_C_AUTO_FETCH_WEBRTC)
  add_custom_command(
    OUTPUT "${NEORT_C_WEBRTC_STAMP}"
    BYPRODUCTS "${NEORT_C_WEBRTC_ARTIFACT}"
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/bootstrap_webrtc.py"
            --cache-dir "${NEORT_C_WEBRTC_DIR}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/bootstrap_webrtc.py"
      "${CMAKE_CURRENT_SOURCE_DIR}/webrtc.version"
      ${NEORT_C_PATCH_FILES}
    COMMENT "Preparing pinned WebRTC for NeoRtc (first run downloads and builds WebRTC)"
    VERBATIM
    USES_TERMINAL
  )
  add_custom_target(neortc_fetch_webrtc DEPENDS "${NEORT_C_WEBRTC_STAMP}")
else()
  add_custom_target(neortc_fetch_webrtc)
endif()

set(NEORT_C_WEBRTC_SRC_DIR "${NEORT_C_WEBRTC_DIR}/src")
set(NEORT_C_WEBRTC_GEN_DIR "${NEORT_C_WEBRTC_DIR}/src/${NEORT_C_WEBRTC_OUT_REL}/gen")
