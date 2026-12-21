add_library(neodesk_ipc STATIC
  framing.cpp
  channel.cpp
  messages.cpp
  handshake.cpp
  rpc.cpp
  client.cpp
  server.cpp
  endpoint_paths.cpp
)
if(WIN32)
  target_sources(neodesk_ipc PRIVATE
    local_socket_win.cpp
    win_security.cpp
  )
  target_link_libraries(neodesk_ipc PUBLIC advapi32 bcrypt)
else()
  target_sources(neodesk_ipc PRIVATE local_socket.cpp)
endif()
add_library(Neodesk::ipc ALIAS neodesk_ipc)
target_include_directories(neodesk_ipc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_ipc PUBLIC Neodesk::protocol NeoBase::neobase)
target_compile_features(neodesk_ipc PUBLIC cxx_std_20)

if(NEODESK_IPC_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_ipc_framing_test tests/framing_test.cpp)
  target_link_libraries(neodesk_ipc_framing_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_framing_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_framing_test)

  add_executable(neodesk_ipc_local_socket_test tests/local_socket_test.cpp)
  target_link_libraries(neodesk_ipc_local_socket_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_local_socket_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_local_socket_test)

  add_executable(neodesk_ipc_messages_test tests/messages_test.cpp)
  target_link_libraries(neodesk_ipc_messages_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_messages_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_messages_test)

  add_executable(neodesk_ipc_handshake_test tests/handshake_test.cpp)
  target_link_libraries(neodesk_ipc_handshake_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_handshake_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_handshake_test)

  add_executable(neodesk_ipc_rpc_client_test tests/rpc_client_test.cpp)
  target_link_libraries(neodesk_ipc_rpc_client_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_rpc_client_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_rpc_client_test)

  add_executable(neodesk_ipc_endpoint_paths_test tests/endpoint_paths_test.cpp)
  target_link_libraries(neodesk_ipc_endpoint_paths_test
    PRIVATE neodesk_ipc NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_ipc_endpoint_paths_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_ipc_endpoint_paths_test)
endif()
