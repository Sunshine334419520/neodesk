#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/tcp_socket.h"
#include "net/websocket.h"
#include "protocol/message.h"
#include "server/neodesk-server/session_registry.h"
#include "server/neodesk-server/server_error.h"

namespace neodesk::server {

struct SignalingServerOptions {
  std::string host = "0.0.0.0";
  std::uint16_t port = 8080;
  std::chrono::milliseconds session_ttl{600000};
};

class SignalingServer {
 public:
  static Result<std::unique_ptr<SignalingServer>> Create(
      SignalingServerOptions options);
  ~SignalingServer();

  SignalingServer(const SignalingServer&) = delete;
  SignalingServer& operator=(const SignalingServer&) = delete;

  Result<void> Start();
  void Stop();
  std::uint16_t port() const;
  SessionRegistry& registry() { return registry_; }

  struct Connection {
    std::shared_ptr<net::WebSocketConnection> ws;
    std::string session_id;
    std::string participant_id;
    std::string role;
    std::vector<std::string> capabilities;
    bool joined = false;
  };

 private:

  SignalingServer(SignalingServerOptions options, net::TcpListener listener);
  void AcceptLoop();
  void HandleSocket(net::TcpSocket socket);
  void HandleHttp(net::TcpSocket& socket, std::string head);
  void HandleWebSocket(const std::shared_ptr<Connection>& conn);
  bool HandleEnvelope(const std::shared_ptr<Connection>& conn,
                      const std::string& text);
  bool HandleJoin(const std::shared_ptr<Connection>& conn,
                  const protocol::Envelope& envelope);
  void UnregisterConnection(const std::shared_ptr<Connection>& conn);
  void SendText(const std::shared_ptr<Connection>& conn,
                std::string_view text);
  void SendEnvelope(const std::shared_ptr<Connection>& conn,
                    const protocol::Envelope& envelope);
  void SendError(const std::shared_ptr<Connection>& conn,
                 const std::string& code, const std::string& message);

  SignalingServerOptions options_;
  net::TcpListener listener_;
  SessionRegistry registry_;
  std::atomic<bool> running_{false};
  std::thread accept_thread_;
  std::mutex threads_mutex_;
  std::vector<std::thread> connection_threads_;
  std::mutex connections_mutex_;
  std::map<std::string, std::vector<std::shared_ptr<Connection>>> connections_;
};

}  // namespace neodesk::server
