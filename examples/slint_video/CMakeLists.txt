if(NOT APPLE)
  return()
endif()

add_executable(slint_video main.mm)
slint_target_sources(slint_video video_demo.slint EDITION 1.19)
target_compile_options(slint_video PRIVATE "-fobjc-arc")
target_link_libraries(slint_video PRIVATE
  Slint::Slint
  "-framework AVFoundation"
  "-framework CoreMedia"
  "-framework CoreVideo"
  "-framework OpenGL"
  "-framework AppKit"
  "-framework CoreFoundation"
)
set_target_properties(slint_video PROPERTIES
  BUILD_RPATH "${NEODESK_SLINT_LIB_DIR}"
)
