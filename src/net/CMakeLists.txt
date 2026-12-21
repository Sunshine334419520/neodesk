add_library(neodesk_net STATIC
  tcp_socket.cpp
  websocket.cpp
  http.cpp
)
add_library(Neodesk::net ALIAS neodesk_net)
target_include_directories(neodesk_net PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_net PUBLIC NeoBase::neobase)
if(WIN32)
  target_link_libraries(neodesk_net PUBLIC ws2_32)
endif()
target_compile_features(neodesk_net PUBLIC cxx_std_20)

option(NEODESK_NET_BUILD_TESTS "Build NeoDesk net tests" ON)
if(NEODESK_NET_BUILD_TESTS)
  include(GoogleTest)
  add_executable(neodesk_net_websocket_test tests/websocket_test.cpp)
  target_link_libraries(neodesk_net_websocket_test
    PRIVATE neodesk_net NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_net_websocket_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_net_websocket_test)
endif()
