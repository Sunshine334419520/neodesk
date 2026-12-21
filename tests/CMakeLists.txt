add_executable(spdlog_smoke smoke/spdlog_smoke.cpp)
target_link_libraries(spdlog_smoke PRIVATE spdlog::spdlog)
add_test(NAME spdlog_smoke COMMAND spdlog_smoke)

add_executable(deps_smoke smoke/deps_smoke.cpp)
target_link_libraries(deps_smoke PRIVATE nlohmann_json::nlohmann_json CLI11::CLI11)
add_test(NAME deps_smoke COMMAND deps_smoke)

add_executable(slint_smoke smoke/slint_smoke.cpp)
slint_target_sources(slint_smoke smoke/slint_smoke.slint EDITION 1.19)
target_link_libraries(slint_smoke PRIVATE Slint::Slint)
set_target_properties(slint_smoke PROPERTIES
  BUILD_RPATH "${NEODESK_SLINT_LIB_DIR}"
)
neodesk_copy_slint_runtime(slint_smoke)
add_test(NAME slint_smoke COMMAND slint_smoke)
set_tests_properties(slint_smoke PROPERTIES TIMEOUT 20)
