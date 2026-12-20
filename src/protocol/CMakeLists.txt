add_library(neodesk_protocol STATIC
  message.cpp
  payloads.cpp
  input_event.cpp
)
add_library(Neodesk::protocol ALIAS neodesk_protocol)
target_include_directories(neodesk_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(neodesk_protocol PUBLIC NeoBase::neobase nlohmann_json::nlohmann_json)
target_compile_features(neodesk_protocol PUBLIC cxx_std_20)

if(NEODESK_PROTOCOL_BUILD_TESTS)
  include(GoogleTest)

  add_executable(neodesk_protocol_message_test tests/message_test.cpp)
  target_link_libraries(neodesk_protocol_message_test
    PRIVATE neodesk_protocol NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_protocol_message_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_protocol_message_test)

  add_executable(neodesk_protocol_input_event_test tests/input_event_test.cpp)
  target_link_libraries(neodesk_protocol_input_event_test
    PRIVATE neodesk_protocol NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_protocol_input_event_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_protocol_input_event_test)

  add_executable(neodesk_protocol_payloads_test tests/payloads_test.cpp)
  target_link_libraries(neodesk_protocol_payloads_test
    PRIVATE neodesk_protocol NeoBase::neobase GTest::gtest_main)
  target_compile_features(neodesk_protocol_payloads_test PRIVATE cxx_std_20)
  gtest_discover_tests(neodesk_protocol_payloads_test)
endif()
