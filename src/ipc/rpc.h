#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "ipc/channel.h"
#include "ipc/error.h"
#include "ipc/executor.h"
#include "protocol/message.h"

namespace neodesk::ipc {

using JsonResult = Result<nlohmann::json>;
using RequestHandler =
    std::function<JsonResult(const nlohmann::json& params)>;
using RequestCallback = std::function<void(JsonResult)>;
using EventHandler = std::function<void(const nlohmann::json& params)>;

// Bidirectional JSON-RPC peer over one connected Channel.
//
// - Incoming ipc.request envelopes are dispatched by method name to
//   registered handlers; responses use the same Envelope.id.
// - Outgoing Call/CallAsync send ipc.request and correlate responses by id.
// - Incoming ipc.event envelopes are dispatched by event name ("*" wildcard).
// - Callbacks are posted to the injected Executor if present, otherwise run
//   on the reader/timeout thread. Handlers and callbacks must not block on
//   the same peer in a way that requires the reader thread to progress.
class RpcPeer final : public std::enable_shared_from_this<RpcPeer> {
 public:
  static std::shared_ptr<RpcPeer> Create(std::unique_ptr<Channel> channel,
                                         Executor* executor = nullptr);
  ~RpcPeer();

  RpcPeer(const RpcPeer&) = delete;
  RpcPeer& operator=(const RpcPeer&) = delete;

  void Start();
  void Stop();
  bool IsRunning() const { return running_.load(); }

  void RegisterMethod(std::string method, RequestHandler handler);
  void RegisterEventHandler(std::string event, EventHandler handler);
  // Invoked directly on the IPC reader thread when the peer disconnects.
  void OnDisconnected(std::function<void(const Error&)> handler);

  // Blocking call with timeout.
  JsonResult Call(std::string_view method, nlohmann::json params,
                  std::chrono::milliseconds timeout);

  // Non-blocking call; callback invoked exactly once (response/timeout/close).
  void CallAsync(std::string_view method, nlohmann::json params,
                 std::chrono::milliseconds timeout, RequestCallback callback);

  // Fire-and-forget event.
  void SendEvent(std::string_view event, nlohmann::json params);

 private:
  RpcPeer(std::unique_ptr<Channel> channel, Executor* executor);

  struct Pending {
    std::chrono::steady_clock::time_point deadline;
    RequestCallback callback;
    std::atomic<bool> completed{false};
  };

  void ReaderLoop();
  void TimeoutLoop();
  void HandleEnvelope(const protocol::Envelope& envelope);
  void Complete(const std::shared_ptr<Pending>& pending, JsonResult result);
  void FailPending(const Error& error);
  void Dispatch(std::function<void()> task);
  std::string NextRequestId();
  void SendEnvelope(const protocol::Envelope& envelope);

  std::unique_ptr<Channel> channel_;
  Executor* executor_ = nullptr;
  std::thread reader_thread_;
  std::thread timeout_thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> started_{false};
  std::atomic<std::uint64_t> next_id_{1};

  std::mutex method_mutex_;
  std::unordered_map<std::string, RequestHandler> methods_;

  std::mutex event_mutex_;
  std::unordered_map<std::string, std::vector<EventHandler>> event_handlers_;

  std::mutex disconnect_mutex_;
  std::function<void(const Error&)> on_disconnected_;

  std::mutex pending_mutex_;
  std::condition_variable pending_cv_;
  std::unordered_map<std::string, std::shared_ptr<Pending>> pending_;
};

}  // namespace neodesk::ipc
