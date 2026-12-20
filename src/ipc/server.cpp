#include "ipc/server.h"

#include <algorithm>
#include <utility>

#include "ipc/channel.h"

namespace neodesk::ipc {

Result<std::unique_ptr<IpcServer>> IpcServer::Create(Options options) {
  auto endpoint = LocalEndpoint::Listen(options.socket_path);
  if (!endpoint) {
    return Error{endpoint.error().code, endpoint.error().message};
  }
  auto server = std::unique_ptr<IpcServer>(new IpcServer(std::move(options)));
  server->endpoint_ = std::move(*endpoint);
  return server;
}

IpcServer::IpcServer(Options options) : options_(std::move(options)) {}

IpcServer::~IpcServer() { Stop(); }

void IpcServer::Start() {
  if (running_.exchange(true)) {
    return;
  }
  accept_thread_ = std::thread([this] { AcceptLoop(); });
}

void IpcServer::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  // Wake up a blocked accept() by connecting to our own endpoint.
  if (endpoint_) {
    auto wake = LocalConnection::Connect(endpoint_->path());
    (void)wake;
  }
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  for (auto& thread : connection_threads_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
  connection_threads_.clear();
  std::vector<std::shared_ptr<RpcPeer>> peers;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    peers.swap(peers_);
  }
  for (auto& peer : peers) {
    peer->Stop();
  }
  if (endpoint_) {
    endpoint_->Close();
  }
}

void IpcServer::RegisterMethod(std::string method, RequestHandler handler) {
  std::vector<std::shared_ptr<RpcPeer>> peers;
  {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    methods_[method] = handler;
  }
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    peers = peers_;
  }
  for (auto& peer : peers) {
    peer->RegisterMethod(method, handler);
  }
}

void IpcServer::RegisterEventHandler(std::string event, EventHandler handler) {
  {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    event_handlers_[event].push_back(handler);
  }
  std::vector<std::shared_ptr<RpcPeer>> peers;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    peers = peers_;
  }
  for (auto& peer : peers) {
    peer->RegisterEventHandler(event, handler);
  }
}

void IpcServer::SetClientConnectedHandler(
    std::function<void(std::shared_ptr<RpcPeer>)> handler) {
  std::lock_guard<std::mutex> lock(callback_mutex_);
  client_connected_ = std::move(handler);
}

void IpcServer::BroadcastEvent(std::string_view event, nlohmann::json params) {
  std::vector<std::shared_ptr<RpcPeer>> peers;
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    peers = peers_;
  }
  for (auto& peer : peers) {
    peer->SendEvent(event, params);
  }
}

std::size_t IpcServer::ClientCount() const {
  std::lock_guard<std::mutex> lock(peers_mutex_);
  return peers_.size();
}

void IpcServer::Dispatch(std::function<void()> task) {
  if (!task) {
    return;
  }
  if (options_.executor) {
    options_.executor->Post(std::move(task));
  } else {
    task();
  }
}

void IpcServer::RemovePeer(const std::shared_ptr<RpcPeer>& peer) {
  std::lock_guard<std::mutex> lock(peers_mutex_);
  peers_.erase(std::remove(peers_.begin(), peers_.end(), peer), peers_.end());
}

void IpcServer::AcceptLoop() {
  while (running_.load()) {
    auto accepted = endpoint_->Accept();
    if (!accepted) {
      if (!running_.load()) {
        break;
      }
      continue;
    }
    if (!running_.load()) {
      break;
    }
    connection_threads_.emplace_back(
        [this, connection = std::move(*accepted)]() mutable {
          HandleConnection(std::move(connection));
        });
  }
}

void IpcServer::HandleConnection(
    std::unique_ptr<LocalConnection> connection) {
  auto channel = std::make_unique<Channel>(std::move(connection));
  auto handshake = PerformServerHandshake(*channel, options_.handshake);
  if (!handshake) {
    channel->Close();
    return;
  }
  auto peer = RpcPeer::Create(std::move(channel), options_.executor);
  {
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
  std::weak_ptr<RpcPeer> weak = peer;
  peer->OnDisconnected([this, weak](const Error&) {
    if (auto locked = weak.lock()) {
      RemovePeer(locked);
    }
  });
  peer->Start();
  {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    peers_.push_back(peer);
  }

  std::function<void(std::shared_ptr<RpcPeer>)> callback;
  {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    callback = client_connected_;
  }
  if (callback) {
    Dispatch([callback = std::move(callback), peer] { callback(peer); });
  }
}

}  // namespace neodesk::ipc
