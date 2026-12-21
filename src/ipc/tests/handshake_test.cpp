#include <gtest/gtest.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "ipc/channel.h"
#include "ipc/handshake.h"
#include "ipc/local_socket.h"

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using neodesk::ipc::Channel;
using neodesk::ipc::ClientHandshakeConfig;
using neodesk::ipc::ErrorCode;
using neodesk::ipc::LocalConnection;
using neodesk::ipc::LocalEndpoint;
using neodesk::ipc::PerformClientHandshake;
using neodesk::ipc::PerformServerHandshake;
using neodesk::ipc::ServerHandshakeConfig;
using neodesk::ipc::ServerHandshakeResult;

struct ChannelPair {
  std::unique_ptr<Channel> client;
  std::unique_ptr<Channel> server;
};

ChannelPair MakeChannelPair(const std::string& name) {
  const std::string path =
      (std::filesystem::temp_directory_path() /
       ("neodesk-handshake-" + std::to_string(TestProcessId()) + "-" + name))
          .string();
  auto endpoint_result = LocalEndpoint::Listen(path);
  EXPECT_TRUE(endpoint_result.has_value()) << endpoint_result.error().message;
  std::unique_ptr<LocalEndpoint> endpoint = std::move(*endpoint_result);

  std::unique_ptr<Channel> server_channel;
  std::thread accept_thread([&] {
    auto accepted = endpoint->Accept();
    EXPECT_TRUE(accepted.has_value()) << accepted.error().message;
    if (accepted) {
      server_channel = std::make_unique<Channel>(std::move(*accepted));
    }
  });

  auto client_conn = LocalConnection::Connect(path);
  EXPECT_TRUE(client_conn.has_value()) << client_conn.error().message;
  accept_thread.join();
  endpoint->Close();
  auto client_channel = std::make_unique<Channel>(std::move(*client_conn));
  return {std::move(client_channel), std::move(server_channel)};
}

ServerHandshakeConfig ServerConfig() {
  ServerHandshakeConfig config;
  config.server_name = "hostd";
  config.expected_token = "secret-token";
  config.timeout = std::chrono::milliseconds{500};
  return config;
}

ClientHandshakeConfig ClientConfig() {
  ClientHandshakeConfig config;
  config.client_name = "neodesk-ui";
  config.pid = 1234;
  config.token = "secret-token";
  config.timeout = std::chrono::milliseconds{500};
  return config;
}

TEST(IpcHandshakeTest, SuccessfulHandshake) {
  auto pair = MakeChannelPair("ok.sock");
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  ServerHandshakeResult result;
  std::thread server_thread([&] {
    auto r = PerformServerHandshake(*pair.server, ServerConfig());
    ASSERT_TRUE(r.has_value()) << r.error().message;
    if (r) {
      result = *r;
    }
  });
  auto client_status = PerformClientHandshake(*pair.client, ClientConfig());
  ASSERT_TRUE(client_status.has_value()) << client_status.error().message;
  server_thread.join();
  EXPECT_EQ(result.client_name, "neodesk-ui");
  EXPECT_EQ(result.pid, 1234u);
}

TEST(IpcHandshakeTest, RejectsWrongToken) {
  auto pair = MakeChannelPair("bad-token.sock");
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  neodesk::ipc::Result<void> server_result =
      neodesk::ipc::Error{ErrorCode::Internal, "not run"};
  std::thread server_thread([&] {
    auto r = PerformServerHandshake(*pair.server, ServerConfig());
    server_result = r ? neodesk::ipc::Result<void>{}
                      : neodesk::ipc::Result<void>{r.error()};
  });
  ClientHandshakeConfig config = ClientConfig();
  config.token = "wrong-token";
  auto client_result = PerformClientHandshake(*pair.client, config);
  ASSERT_FALSE(client_result.has_value());
  EXPECT_EQ(client_result.error().code, ErrorCode::AuthenticationFailed);
  server_thread.join();
  ASSERT_FALSE(server_result.has_value());
  EXPECT_EQ(server_result.error().code, ErrorCode::AuthenticationFailed);
}

TEST(IpcHandshakeTest, RejectsVersionMismatch) {
  auto pair = MakeChannelPair("bad-version.sock");
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  neodesk::ipc::Result<void> server_result =
      neodesk::ipc::Error{ErrorCode::Internal, "not run"};
  std::thread server_thread([&] {
    auto r = PerformServerHandshake(*pair.server, ServerConfig());
    server_result = r ? neodesk::ipc::Result<void>{}
                      : neodesk::ipc::Result<void>{r.error()};
  });
  ClientHandshakeConfig config = ClientConfig();
  config.protocol_version = 2;
  auto client_result = PerformClientHandshake(*pair.client, config);
  ASSERT_FALSE(client_result.has_value());
  EXPECT_EQ(client_result.error().code, ErrorCode::UnsupportedVersion);
  server_thread.join();
  ASSERT_FALSE(server_result.has_value());
  EXPECT_EQ(server_result.error().code, ErrorCode::UnsupportedVersion);
}

TEST(IpcHandshakeTest, RejectsUnexpectedFirstMessage) {
  auto pair = MakeChannelPair("bad-first.sock");
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  std::thread server_thread([&] {
    auto r = PerformServerHandshake(*pair.server, ServerConfig());
    EXPECT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::InvalidMessage);
  });

  neodesk::protocol::Envelope envelope;
  envelope.type = "ipc.request";
  envelope.payload = {{"method", "host.status"}};
  ASSERT_TRUE(pair.client->Send(envelope).has_value());
  pair.client->Close();
  server_thread.join();
}

TEST(IpcHandshakeTest, ServerTimesOutWhenClientSilent) {
  auto pair = MakeChannelPair("timeout.sock");
  ASSERT_NE(pair.client, nullptr);
  ASSERT_NE(pair.server, nullptr);

  ServerHandshakeConfig config = ServerConfig();
  config.timeout = std::chrono::milliseconds{50};
  auto result = PerformServerHandshake(*pair.server, config);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ErrorCode::Timeout);
  pair.client->Close();
}

}  // namespace
