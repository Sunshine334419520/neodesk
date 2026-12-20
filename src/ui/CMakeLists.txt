add_library(neodesk_ui STATIC
  host_ui.cpp
)
add_library(Neodesk::ui ALIAS neodesk_ui)
slint_target_sources(neodesk_ui
  slint/components.slint
  slint/main_window.slint
  EDITION 1.19
)
target_include_directories(neodesk_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_ui
  PUBLIC Neodesk::ipc Neodesk::client Neodesk::platform Neodesk::observability NeoBase::neobase Slint::Slint
)
target_compile_features(neodesk_ui PUBLIC cxx_std_20)

if(APPLE)
  target_sources(neodesk_ui PRIVATE macos/slint_helper.mm)
  set_source_files_properties(macos/slint_helper.mm
    PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
endif()
