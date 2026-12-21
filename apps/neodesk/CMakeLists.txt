add_executable(neodesk main.cpp)
target_link_libraries(neodesk PRIVATE Neodesk::ui Neodesk::ipc Neodesk::platform)
set_target_properties(neodesk PROPERTIES
  BUILD_RPATH "${NEODESK_SLINT_LIB_DIR}"
)
neodesk_copy_slint_runtime(neodesk)
