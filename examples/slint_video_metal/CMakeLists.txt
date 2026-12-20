if(NOT APPLE)
  return()
endif()

add_executable(slint_video_metal main.mm slint_helper.mm)
slint_target_sources(slint_video_metal video_demo.slint EDITION 1.19)
set_source_files_properties(main.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
set_source_files_properties(slint_helper.mm PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
target_link_libraries(slint_video_metal PRIVATE
  Slint::Slint
  Neodesk::platform
  "-framework AppKit"
  "-framework AVFoundation"
  "-framework CoreMedia"
  "-framework CoreVideo"
  "-framework CoreFoundation"
)
if(TARGET NeoRtc::neortc)
  target_sources(slint_video_metal PRIVATE capture_loopback.cpp)
  target_link_libraries(slint_video_metal PRIVATE
    NeoRtc::neortc
    Neodesk::client
  )
  target_compile_definitions(slint_video_metal PRIVATE NEODESK_HAS_NEORTC=1)
else()
  target_compile_definitions(slint_video_metal PRIVATE NEODESK_HAS_NEORTC=0)
endif()
set_target_properties(slint_video_metal PROPERTIES
  BUILD_RPATH "${NEODESK_SLINT_LIB_DIR}"
)
