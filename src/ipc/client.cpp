#include "ipc/client.h"

#include <algorithm>
#include <utility>

#include "ipc/channel.h"
#include "ipc/local_socket.h"

namespace neodesk::ipc {

Result<std::unique_ptr<IpcClient>> IpcClient::Create(Options options) {
  if (options.socket_path.empty()) {
    return Error{ErrorCode::InvalidArgument, "socket path must not be empty"};
  }
  return std::unique_ptr<IpcClient>(new IpcClient(std::move(options)));
}

IpcClient::IpcClient(Options options) : options_(std::move(options)) {}

IpcClient::~IpcClient() { Stop(); }

void IpcClient::Start() {
  if (running_.exchange(true)) {
    return;
  }
  manager_thread_ = std::thread([this] { RunLoop(); });
}

void IpcClient::Stop() {
  running_.store(false);
  wait_cv_.notify_all();
  if (manager_thread_.joinable()) {
    manager_thread_.join();
  }
  {
    std::lock_guard<std::mutex> lock(peer_mutex_);
    peer_.reset();
  }
  connected_.store(false);
}

std::shared_ptr<RpcPeer> IpcClient::CurrentPeer() const {
  std::lock_guard<std::mutex> lock(peer_mutex_);
  return peer_;
}

void IpcClient::Dispatch(std::function<void()> task) {
  if (!task) {
    return;
  }
  if (options_.executor) {
    options_.executor->Post(std::move(task));
  } else {
    task();
  }
}

void IpcClient::WaitBackoff(std::chrono::milliseconds delay) {
  if (!options_.reconnect.enabled) {
    running_.store(false);
    return;
  }
  std::unique_lock<std::mutex> lock(wait_mutex_);
  wait_cv_.wait_for(lock, delay, [this] { return !running_.load(); });
}

void IpcClient::ApplyRegisteredHandlers(const std::shared_ptr<RpcPeer>& peer) {
  std::lock_guard<std::mutex> lock(handler_mutex_);
  for (const auto& [method, handler] : methods_) {
    peer->RegisterMethod(method, handler);
  }
  for (const auto& [event, handlers] : event_handlers_) {
    for (const auto& handler : handlers) {
      peer->RegisterEventHandler(event, handler);
    }
  }
}

void IpcClient::RunLoop() {
  auto delay = options_.reconnect.initial_delay;
  while (running_.load()) {
    auto connection = LocalConnection::Connect(options_.socket_path);
    if (!connection) {
      WaitBackoff(delay);
      delay = std::min(options_.reconnect.max_delay,
                       std::chrono::milliseconds(static_cast<long long>(
                           delay.count() * options_.reconnect.multiplier)));
      continue;
    }
    auto channel = std::make_unique<Channel>(std::move(*connection));
    auto handshake = PerformClientHandshake(*channel, options_.handshake);
    if (!handshake) {
      channel->Close();
      WaitBackoff(delay);
      delay = std::min(options_.reconnect.max_delay,
                       std::chrono::milliseconds(static_cast<long long>(
                           delay.count() * options_.reconnect.multiplier)));
      continue;
    }

    auto peer = RpcPeer::Create(std::move(channel), options_.executor);
    ApplyRegisteredHandlers(peer);
    peer->OnDisconnected([this](const Error& error) {
      {
        std::lock_guard<std::mutex> lock(wait_mutex_);
        disconnect_requested_ = true;
        disconnect_error_ = error;
      }
      wait_cv_.notify_all();
    });
    peer->Start();

    {
      std::lock_guard<std::mutex> lock(wait_mutex_);
      disconnect_requested_ = false;
    }
    {
      std::lock_guard<std::mutex> lock(peer_mutex_);
      peer_ = peer;
    }
    connected_.store(true);
    delay = options_.reconnect.initial_delay;

    std::function<void()> connected_cb;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      connected_cb = on_connected_;
    }
    Dispatch(std::move(connected_cb));

    Error disconnect_error{ErrorCode::ConnectionClosed, "disconnected"};
    {
      std::unique_lock<std::mutex> lock(wait_mutex_);
      wait_cv_.wait(lock, [this] {
        return !running_.load() || disconnect_requested_;
      });
      disconnect_error = disconnect_error_;
    }

    {
      std::lock_guard<std::mutex> lock(peer_mutex_);
      peer_.reset();
    }
    connected_.store(false);
    peer->Stop();
    if (!running_.load()) {
      break;
    }

    std::function<void(const Error&)> disconnected_cb;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      disconnected_cb = on_disconnected_;
    }
    if (disconnected_cb) {
      Dispatch([cb = std::move(disconnected_cb), disconnect_error] {
        cb(disconnect_error);
      });
    }
    WaitBackoff(delay);
    delay = std::min(options_.reconnect.max_delay,
                     std::chrono::milliseconds(static_cast<long long>(
                         delay.count() * options_.reconnect.multiplier)));
  }
}

void IpcClient::RegisterMethod(std::string method, RequestHandler handler) {
  {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    methods_[method] = handler;
  }
  if (auto peer = CurrentPeer(); peer) {
    peer->RegisterMethod(std::move(method), std::move(handler));
  }
}

void IpcClient::RegisterEventHandler(std::string event, EventHandler handler) {
  {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    event_handlers_[event].push_back(handler);
  }
  if (auto peer = CurrentPeer(); peer) {
    peer->RegisterEventHandler(std::move(event), std::move(handler));
  }
}

void IpcClient::OnConnected(std::function<void()> handler) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  on_connected_ = std::move(handler);
}

void IpcClient::OnDisconnected(std::function<void(const Error&)> handler) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  on_disconnected_ = std::move(handler);
}

JsonResult IpcClient::Call(std::string_view method, nlohmann::json params,
                           std::chrono::milliseconds timeout) {
  auto peer = CurrentPeer();
  if (!peer) {
    return Error{ErrorCode::ConnectionClosed, "IPC client is not connected"};
  }
  return peer->Call(method, std::move(params), timeout);
}

void IpcClient::CallAsync(std::string_view method, nlohmann::json params,
                          std::chrono::milliseconds timeout,
                          RequestCallback callback) {
  auto peer = CurrentPeer();
  if (!peer) {
    if (callback) {
      Dispatch([callback = std::move(callback)] {
        callback(Error{ErrorCode::ConnectionClosed,
                       "IPC client is not connected"});
      });
    }
    return;
  }
  peer->CallAsync(method, std::move(params), timeout, std::move(callback));
}

void IpcClient::SendEvent(std::string_view event, nlohmann::json params) {
  if (auto peer = CurrentPeer(); peer) {
    peer->SendEvent(event, std::move(params));
  }
}

}  // namespace neodesk::ipc
