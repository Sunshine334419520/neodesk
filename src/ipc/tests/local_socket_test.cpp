#include <gtest/gtest.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "ipc/channel.h"
#include "ipc/local_socket.h"
#include "protocol/message.h"

namespace {

int TestProcessId() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

using neodesk::ipc::Channel;
using neodesk::ipc::ErrorCode;
using neodesk::ipc::LocalConnection;
using neodesk::ipc::LocalEndpoint;
using neodesk::protocol::Envelope;

std::string TempSocketPath(const char* name) {
  return (std::filesystem::temp_directory_path() /
          (std::string("neodesk-test-") + std::to_string(TestProcessId()) + "-" +
           name))
      .string();
}

TEST(LocalSocketTest, SendReceiveFrames) {
  const std::string path = TempSocketPath("frames.sock");
  auto endpoint_result = LocalEndpoint::Listen(path);
  ASSERT_TRUE(endpoint_result.has_value()) << endpoint_result.error().message;
  auto endpoint = std::move(*endpoint_result);

  std::unique_ptr<LocalConnection> server_conn;
  std::thread accept_thread([&] {
    auto accepted = endpoint->Accept();
    ASSERT_TRUE(accepted.has_value());
    server_conn = std::move(*accepted);
  });

  auto client_result = LocalConnection::Connect(path);
  ASSERT_TRUE(client_result.has_value()) << client_result.error().message;
  auto client = std::move(*client_result);
  accept_thread.join();
  ASSERT_NE(server_conn, nullptr);

  ASSERT_TRUE(client->SendFrame("ping").has_value());
  auto received = server_conn->ReceiveFrame();
  ASSERT_TRUE(received.has_value());
  EXPECT_EQ(*received, "ping");

  ASSERT_TRUE(server_conn->SendFrame("pong").has_value());
  auto reply = client->ReceiveFrame();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(*reply, "pong");

  client->Shutdown();
  auto closed = client->ReceiveFrame();
  ASSERT_FALSE(closed.has_value());
  EXPECT_EQ(closed.error().code, ErrorCode::ConnectionClosed);

  server_conn.reset();
  endpoint->Close();
}

TEST(LocalSocketTest, ChannelEnvelopeRoundTrip) {
  const std::string path = TempSocketPath("channel.sock");
  auto endpoint_result = LocalEndpoint::Listen(path);
  ASSERT_TRUE(endpoint_result.has_value());
  auto endpoint = std::move(*endpoint_result);

  std::unique_ptr<Channel> server_channel;
  std::thread accept_thread([&] {
    auto accepted = endpoint->Accept();
    ASSERT_TRUE(accepted.has_value());
    server_channel = std::make_unique<Channel>(std::move(*accepted));
  });

  auto client_conn = LocalConnection::Connect(path);
  ASSERT_TRUE(client_conn.has_value());
  auto client_channel = std::make_unique<Channel>(std::move(*client_conn));
  accept_thread.join();
  ASSERT_NE(server_channel, nullptr);

  Envelope request;
  request.type = "ipc.request";
  request.id = "req-1";
  request.payload = {{"method", "host.status"}};
  ASSERT_TRUE(client_channel->Send(request).has_value());

  auto received = server_channel->Receive();
  ASSERT_TRUE(received.has_value()) << received.error().message;
  EXPECT_EQ(received->type, "ipc.request");
  EXPECT_EQ(received->id, "req-1");
  EXPECT_EQ(received->payload.at("method").get<std::string>(), "host.status");

  Envelope response;
  response.type = "ipc.response";
  response.id = "req-1";
  response.payload = {{"ok", true}};
  ASSERT_TRUE(server_channel->Send(response).has_value());
  auto reply = client_channel->Receive();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->id, "req-1");
  EXPECT_TRUE(reply->payload.at("ok").get<bool>());

  client_channel->Close();
  server_channel->Close();
  endpoint->Close();
}

TEST(LocalSocketTest, ListenFailsOnTooLongPath) {
  const std::string path = "/tmp/" + std::string(200, 'a') + ".sock";
  auto endpoint = LocalEndpoint::Listen(path);
  ASSERT_FALSE(endpoint.has_value());
  EXPECT_EQ(endpoint.error().code, ErrorCode::InvalidArgument);
}

}  // namespace
