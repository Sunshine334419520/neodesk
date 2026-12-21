add_executable(slint_hello main.cpp)
slint_target_sources(slint_hello hello.slint EDITION 1.19)
target_link_libraries(slint_hello PRIVATE Slint::Slint)
set_target_properties(slint_hello PROPERTIES
  BUILD_RPATH "${NEODESK_SLINT_LIB_DIR}"
)
neodesk_copy_slint_runtime(slint_hello)
