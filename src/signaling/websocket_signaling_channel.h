#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "signaling/error.h"
#include "signaling/signaling_transport.h"

namespace neodesk::net {
class WebSocketConnection;
}

namespace neodesk::signaling {

struct SignalingPeerInfo {
  std::string participant;
  std::string role;
  std::vector<std::string> capabilities;
};

struct SignalingCallbacks {
  std::function<void(const std::vector<SignalingPeerInfo>& peers)> on_joined;
  std::function<void(const SignalingPeerInfo& peer)> on_peer_joined;
  std::function<void(const std::string& participant)> on_peer_left;
  std::function<void(const Error& error)> on_error;
  std::function<void()> on_disconnected;
};

struct WebSocketSignalingOptions {
  std::string ws_url;  // ws://host:port/ws (path defaults to /ws if omitted)
  std::string session_id;
  std::string participant_id;
  std::string token;
  std::string role;
  std::vector<std::string> capabilities;
  SignalingCallbacks callbacks;
};

// WebSocket-backed signaling channel with session.join authentication.
// - Connect() performs the WS upgrade + session.join handshake synchronously
//   and returns after session.joined (or an error).
// - Incoming signal.* envelopes are delivered to the TextChannel handler
//   (buffered until Start() is called).
// - peer presence events and errors are delivered through SignalingCallbacks
//   on the internal reader thread.
class WebSocketSignalingChannel final : public TextChannel {
 public:
  static Result<std::unique_ptr<WebSocketSignalingChannel>> Connect(
      WebSocketSignalingOptions options,
      std::chrono::milliseconds timeout = std::chrono::milliseconds{5000});

  ~WebSocketSignalingChannel() override;

  WebSocketSignalingChannel(const WebSocketSignalingChannel&) = delete;
  WebSocketSignalingChannel& operator=(const WebSocketSignalingChannel&) = delete;

  // TextChannel.
  void Send(std::string_view text) override;
  void Start(MessageHandler on_message) override;

  // Additional signal.* handlers, all invoked for incoming signal envelopes.
  // Used by the multi-controller host to demultiplex per peer. Returns a
  // registration id for RemoveSignalHandler.
  int AddSignalHandler(MessageHandler handler);
  void RemoveSignalHandler(int id);

  void Close();
  bool IsConnected() const { return connected_.load(); }
  const std::vector<SignalingPeerInfo>& initial_peers() const {
    return initial_peers_;
  }
  const std::string& session_id() const { return options_.session_id; }
  const std::string& participant_id() const { return options_.participant_id; }

 private:
  explicit WebSocketSignalingChannel(WebSocketSignalingOptions options);
  Result<void> Open(std::chrono::milliseconds timeout);
  void ReaderLoop();
  void DeliverSignalText(std::string text);
  void InvokeError(const Error& error);

  WebSocketSignalingOptions options_;
  std::shared_ptr<net::WebSocketConnection> websocket_;
  std::vector<SignalingPeerInfo> initial_peers_;

  std::thread reader_thread_;
  std::atomic<bool> connected_{false};
  std::atomic<bool> closing_{false};

  std::mutex handshake_mutex_;
  std::condition_variable handshake_cv_;
  bool handshake_done_ = false;
  Result<void> handshake_result_;

  std::mutex delivery_mutex_;
  MessageHandler on_message_;
  std::map<int, MessageHandler> handlers_;
  int next_handler_id_ = 1;
  std::vector<std::string> pending_signal_messages_;
};

}  // namespace neodesk::signaling
