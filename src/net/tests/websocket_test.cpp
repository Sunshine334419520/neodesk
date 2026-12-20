#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "net/http.h"
#include "net/websocket.h"

namespace {

using namespace std::chrono_literals;
using neodesk::net::ConnectWebSocket;
using neodesk::net::SendHttpRequest;
using neodesk::net::ReadHttpRequest;
using neodesk::net::TcpListener;
using neodesk::net::WebSocketConnection;
using neodesk::net::WebSocketOpcode;
using neodesk::net::WriteHttpResponse;

TEST(NetTest, ParsesUrls) {
  auto ws = neodesk::net::ParseWebSocketUrl("ws://127.0.0.1:8080/ws?x=1");
  ASSERT_TRUE(ws.has_value()) << ws.error().message;
  EXPECT_EQ(ws->host, "127.0.0.1");
  EXPECT_EQ(ws->port, 8080);
  EXPECT_EQ(ws->path, "/ws?x=1");
  EXPECT_FALSE(ws->tls);

  auto bad = neodesk::net::ParseWebSocketUrl("wss://example.com/ws");
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, neodesk::net::ErrorCode::Unsupported);
}

TEST(NetTest, WebSocketTextBinaryAndPing) {
  auto listener_result = TcpListener::Bind("127.0.0.1", 0);
  ASSERT_TRUE(listener_result.has_value()) << listener_result.error().message;
  auto listener = std::move(*listener_result);
  const std::uint16_t port = listener.port();

  std::atomic<bool> server_ok{false};
  std::string server_error;
  std::thread server([&]() {
    auto socket = listener.Accept();
    if (!socket) {
      server_error = socket.error().message;
      return;
    }
    WebSocketConnection connection(std::move(*socket), /*is_client=*/false);
    auto handshake = connection.ServerHandshake(3s);
    if (!handshake) {
      server_error = handshake.error().message;
      return;
    }
    for (;;) {
      auto message = connection.Receive(5s);
      if (!message) {
        server_ok = message.error().code == neodesk::net::ErrorCode::Closed;
        if (!server_ok) {
          server_error = message.error().message;
        }
        return;
      }
      if (message->opcode == WebSocketOpcode::Text) {
        (void)connection.SendText("echo:" + message->payload);
      } else if (message->opcode == WebSocketOpcode::Binary) {
        (void)connection.SendBinary(std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(message->payload.data()),
            message->payload.size()));
      }
    }
  });

  auto client_result =
      ConnectWebSocket("ws://127.0.0.1:" + std::to_string(port) + "/ws", 3s);
  ASSERT_TRUE(client_result.has_value()) << client_result.error().message;
  auto client = std::move(*client_result);

  ASSERT_TRUE(client->SendText("hello").has_value());
  auto echo = client->Receive(3s);
  ASSERT_TRUE(echo.has_value()) << echo.error().message;
  EXPECT_EQ(echo->opcode, WebSocketOpcode::Text);
  EXPECT_EQ(echo->payload, "echo:hello");

  const std::string payload(100000, 'x');
  ASSERT_TRUE(client->SendBinary(std::span<const std::uint8_t>(
                                     reinterpret_cast<const std::uint8_t*>(
                                         payload.data()),
                                     payload.size()))
                  .has_value());
  auto binary = client->Receive(5s);
  ASSERT_TRUE(binary.has_value()) << binary.error().message;
  EXPECT_EQ(binary->opcode, WebSocketOpcode::Binary);
  EXPECT_EQ(binary->payload, payload);

  // Ping is answered by the peer and Receive continues waiting for data.
  ASSERT_TRUE(client->SendPing("ping").has_value());
  ASSERT_TRUE(client->SendText("after-ping").has_value());
  auto after_ping = client->Receive(3s);
  ASSERT_TRUE(after_ping.has_value()) << after_ping.error().message;
  EXPECT_EQ(after_ping->payload, "echo:after-ping");

  (void)client->SendClose(1000, "bye");
  auto closed = client->Receive(1s);
  EXPECT_FALSE(closed.has_value());
  client->Close();
  server.join();
  EXPECT_TRUE(server_ok.load()) << server_error;
}

TEST(NetTest, HttpRequestResponse) {
  auto listener_result = TcpListener::Bind("127.0.0.1", 0);
  ASSERT_TRUE(listener_result.has_value());
  auto listener = std::move(*listener_result);
  const std::uint16_t port = listener.port();

  std::thread server([&]() {
    auto socket = listener.Accept();
    if (!socket) {
      return;
    }
    auto request = ReadHttpRequest(*socket, 3s);
    if (!request) {
      return;
    }
    EXPECT_EQ(request->method, "POST");
    EXPECT_EQ(request->path, "/api/v1/echo");
    EXPECT_EQ(request->body, "{\"x\":1}");
    (void)WriteHttpResponse(*socket, 201, "application/json",
                            "{\"ok\":true}", 3s);
  });

  auto response = SendHttpRequest(
      "POST", "http://127.0.0.1:" + std::to_string(port) + "/api/v1/echo",
      "{\"x\":1}", "application/json", 3s);
  ASSERT_TRUE(response.has_value()) << response.error().message;
  EXPECT_EQ(response->status, 201);
  EXPECT_EQ(response->body, "{\"ok\":true}");
  server.join();
}

}  // namespace
