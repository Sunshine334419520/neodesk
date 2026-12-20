#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ipc/error.h"
#include "ipc/executor.h"
#include "ipc/handshake.h"
#include "ipc/rpc.h"

namespace neodesk::ipc {

struct ReconnectPolicy {
  bool enabled = true;
  std::chrono::milliseconds initial_delay{100};
  std::chrono::milliseconds max_delay{5000};
  double multiplier = 2.0;
};

// Reconnecting IPC client: connects, performs handshake, runs an RpcPeer, and
// automatically reconnects with exponential backoff when disconnected.
class IpcClient {
 public:
  struct Options {
    std::string socket_path;
    ClientHandshakeConfig handshake;
    ReconnectPolicy reconnect;
    Executor* executor = nullptr;
  };

  static Result<std::unique_ptr<IpcClient>> Create(Options options);
  ~IpcClient();

  IpcClient(const IpcClient&) = delete;
  IpcClient& operator=(const IpcClient&) = delete;

  void Start();
  void Stop();
  bool IsConnected() const { return connected_.load(); }

  void RegisterMethod(std::string method, RequestHandler handler);
  void RegisterEventHandler(std::string event, EventHandler handler);
  void OnConnected(std::function<void()> handler);
  void OnDisconnected(std::function<void(const Error&)> handler);

  JsonResult Call(std::string_view method, nlohmann::json params,
                  std::chrono::milliseconds timeout);
  void CallAsync(std::string_view method, nlohmann::json params,
                 std::chrono::milliseconds timeout, RequestCallback callback);
  void SendEvent(std::string_view event, nlohmann::json params);

 private:
  explicit IpcClient(Options options);

  void RunLoop();
  void WaitBackoff(std::chrono::milliseconds delay);
  void Dispatch(std::function<void()> task);
  std::shared_ptr<RpcPeer> CurrentPeer() const;
  void ApplyRegisteredHandlers(const std::shared_ptr<RpcPeer>& peer);

  Options options_;
  mutable std::mutex peer_mutex_;
  std::shared_ptr<RpcPeer> peer_;
  std::atomic<bool> running_{false};
  std::atomic<bool> connected_{false};
  std::thread manager_thread_;

  std::mutex wait_mutex_;
  std::condition_variable wait_cv_;
  bool disconnect_requested_ = false;
  Error disconnect_error_{ErrorCode::ConnectionClosed, "disconnected"};

  std::mutex handler_mutex_;
  std::unordered_map<std::string, RequestHandler> methods_;
  std::unordered_map<std::string, std::vector<EventHandler>> event_handlers_;

  std::mutex callback_mutex_;
  std::function<void()> on_connected_;
  std::function<void(const Error&)> on_disconnected_;
};

}  // namespace neodesk::ipc
