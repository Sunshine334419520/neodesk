#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "ipc/error.h"
#include "ipc/executor.h"
#include "ipc/handshake.h"
#include "ipc/local_socket.h"
#include "ipc/rpc.h"

namespace neodesk::ipc {

// Local IPC server: accepts connections, performs handshake, and runs an
// RpcPeer per client. Registered methods/events are shared by all clients.
class IpcServer {
 public:
  struct Options {
    std::string socket_path;
    ServerHandshakeConfig handshake;
    Executor* executor = nullptr;
  };

  static Result<std::unique_ptr<IpcServer>> Create(Options options);
  ~IpcServer();

  IpcServer(const IpcServer&) = delete;
  IpcServer& operator=(const IpcServer&) = delete;

  void Start();
  void Stop();

  void RegisterMethod(std::string method, RequestHandler handler);
  void RegisterEventHandler(std::string event, EventHandler handler);
  // Called (via Executor if provided) with the peer of each accepted client.
  void SetClientConnectedHandler(
      std::function<void(std::shared_ptr<RpcPeer>)> handler);

  void BroadcastEvent(std::string_view event, nlohmann::json params);
  std::size_t ClientCount() const;

 private:
  explicit IpcServer(Options options);

  void AcceptLoop();
  void HandleConnection(std::unique_ptr<LocalConnection> connection);
  void Dispatch(std::function<void()> task);
  void RemovePeer(const std::shared_ptr<RpcPeer>& peer);

  Options options_;
  std::unique_ptr<LocalEndpoint> endpoint_;
  std::atomic<bool> running_{false};
  std::thread accept_thread_;
  std::vector<std::thread> connection_threads_;

  mutable std::mutex peers_mutex_;
  std::vector<std::shared_ptr<RpcPeer>> peers_;

  std::mutex handler_mutex_;
  std::unordered_map<std::string, RequestHandler> methods_;
  std::unordered_map<std::string, std::vector<EventHandler>> event_handlers_;

  std::mutex callback_mutex_;
  std::function<void(std::shared_ptr<RpcPeer>)> client_connected_;
};

}  // namespace neodesk::ipc
