#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "net/error.h"
#include "net/tcp_socket.h"

namespace neodesk::net {

enum class WebSocketOpcode : std::uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

struct WebSocketMessage {
  WebSocketOpcode opcode = WebSocketOpcode::Text;
  std::string payload;
};

struct WebSocketUrl {
  std::string host;
  std::uint16_t port = 0;
  std::string path = "/";
  bool tls = false;
};

Result<WebSocketUrl> ParseWebSocketUrl(std::string_view url);
Result<WebSocketUrl> ParseHttpUrl(std::string_view url);

class WebSocketConnection final {
 public:
  WebSocketConnection(TcpSocket socket, bool is_client);

  WebSocketConnection(const WebSocketConnection&) = delete;
  WebSocketConnection& operator=(const WebSocketConnection&) = delete;

  Result<void> ClientHandshake(const WebSocketUrl& url,
                               std::chrono::milliseconds timeout);
  Result<void> ServerHandshake(std::chrono::milliseconds timeout);
  // Performs server handshake using an already-read HTTP request head.
  Result<void> ServerHandshakeFromHead(std::string_view head,
                                       std::chrono::milliseconds timeout);

  Result<void> SendText(std::string_view text);
  Result<void> SendBinary(std::span<const std::uint8_t> data);
  Result<void> SendPing(std::string_view payload = {});
  Result<void> SendPong(std::string_view payload = {});
  Result<void> SendClose(std::uint16_t code = 1000,
                         std::string_view reason = {});

  // Returns the next complete data message. Handles Ping (auto Pong) and Close
  // internally; a Close frame yields ErrorCode::Closed.
  Result<WebSocketMessage> Receive(std::chrono::milliseconds timeout);

  void Close();
  bool IsOpen() const { return !closed_.load(); }

 private:
  struct Frame {
    bool fin = true;
    WebSocketOpcode opcode = WebSocketOpcode::Text;
    std::string payload;
  };

  Result<void> WriteFrame(WebSocketOpcode opcode, std::string_view payload);
  Result<Frame> ReadFrame(std::chrono::milliseconds timeout);
  Result<void> WriteHttp(std::string_view data,
                         std::chrono::milliseconds timeout);

  TcpSocket socket_;
  const bool is_client_;
  std::mutex write_mutex_;
  std::atomic<bool> closed_{false};
  std::atomic<bool> close_sent_{false};
};

Result<std::unique_ptr<WebSocketConnection>> ConnectWebSocket(
    std::string_view url, std::chrono::milliseconds timeout);

}  // namespace neodesk::net
