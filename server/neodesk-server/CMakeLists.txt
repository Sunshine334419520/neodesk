add_library(neodesk_server STATIC
  session_registry.cpp
  signaling_server.cpp
)
add_library(Neodesk::server ALIAS neodesk_server)
target_include_directories(neodesk_server
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../..")
target_link_libraries(neodesk_server
  PUBLIC Neodesk::net Neodesk::protocol Neodesk::observability NeoBase::neobase nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(neodesk_server PUBLIC bcrypt)
endif()
target_compile_features(neodesk_server PUBLIC cxx_std_20)

add_executable(neodesk-server main.cpp)
target_link_libraries(neodesk-server PRIVATE neodesk_server Neodesk::observability)

option(NEODESK_SERVER_BUILD_TESTS "Build neodesk-server tests" ON)
if(NEODESK_SERVER_BUILD_TESTS)
  include(GoogleTest)
  add_executable(neodesk_server_signaling_test tests/signaling_server_test.cpp)
  target_link_libraries(neodesk_server_signaling_test
    PRIVATE neodesk_server Neodesk::signaling NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_server_signaling_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_server_signaling_test)
endif()
