#include "ipc/rpc.h"

#include <future>
#include <utility>

#include "ipc/messages.h"

namespace neodesk::ipc {
namespace {

std::string ErrorCodeName(ErrorCode code) {
  switch (code) {
    case ErrorCode::InvalidArgument:
      return "invalid_argument";
    case ErrorCode::InvalidMessage:
      return "invalid_message";
    case ErrorCode::AuthenticationFailed:
      return "authentication_failed";
    case ErrorCode::UnsupportedVersion:
      return "unsupported_version";
    case ErrorCode::Timeout:
      return "timeout";
    case ErrorCode::RemoteError:
      return "remote_error";
    case ErrorCode::ConnectionClosed:
      return "connection_closed";
    case ErrorCode::IoError:
      return "io_error";
    case ErrorCode::NotImplemented:
      return "not_implemented";
    case ErrorCode::Internal:
      return "internal";
  }
  return "internal";
}

}  // namespace

std::shared_ptr<RpcPeer> RpcPeer::Create(std::unique_ptr<Channel> channel,
                                         Executor* executor) {
  return std::shared_ptr<RpcPeer>(new RpcPeer(std::move(channel), executor));
}

RpcPeer::RpcPeer(std::unique_ptr<Channel> channel, Executor* executor)
    : channel_(std::move(channel)), executor_(executor) {}

RpcPeer::~RpcPeer() { Stop(); }

void RpcPeer::Start() {
  if (started_.exchange(true)) {
    return;
  }
  running_.store(true);
  auto self = shared_from_this();
  reader_thread_ = std::thread([self] { self->ReaderLoop(); });
  timeout_thread_ = std::thread([self] { self->TimeoutLoop(); });
}

void RpcPeer::Stop() {
  if (!started_.load()) {
    return;
  }
  running_.store(false);
  if (channel_) {
    channel_->Close();
  }
  pending_cv_.notify_all();
  if (reader_thread_.joinable()) {
    if (reader_thread_.get_id() == std::this_thread::get_id()) {
      reader_thread_.detach();
    } else {
      reader_thread_.join();
    }
  }
  if (timeout_thread_.joinable()) {
    if (timeout_thread_.get_id() == std::this_thread::get_id()) {
      timeout_thread_.detach();
    } else {
      timeout_thread_.join();
    }
  }
  FailPending(Error{ErrorCode::ConnectionClosed, "RPC peer stopped"});
  started_.store(false);
}

void RpcPeer::RegisterMethod(std::string method, RequestHandler handler) {
  std::lock_guard<std::mutex> lock(method_mutex_);
  methods_[std::move(method)] = std::move(handler);
}

void RpcPeer::RegisterEventHandler(std::string event, EventHandler handler) {
  std::lock_guard<std::mutex> lock(event_mutex_);
  event_handlers_[std::move(event)].push_back(std::move(handler));
}

void RpcPeer::OnDisconnected(std::function<void(const Error&)> handler) {
  std::lock_guard<std::mutex> lock(disconnect_mutex_);
  on_disconnected_ = std::move(handler);
}

JsonResult RpcPeer::Call(std::string_view method, nlohmann::json params,
                         std::chrono::milliseconds timeout) {
  auto promise = std::make_shared<std::promise<JsonResult>>();
  auto future = promise->get_future();
  CallAsync(method, std::move(params), timeout,
            [promise](JsonResult result) { promise->set_value(std::move(result)); });
  return future.get();
}

void RpcPeer::CallAsync(std::string_view method, nlohmann::json params,
                        std::chrono::milliseconds timeout,
                        RequestCallback callback) {
  if (!callback) {
    return;
  }
  if (!running_.load()) {
    Dispatch([callback = std::move(callback)] {
      callback(Error{ErrorCode::ConnectionClosed, "RPC peer is not running"});
    });
    return;
  }

  auto pending = std::make_shared<Pending>();
  pending->deadline = std::chrono::steady_clock::now() + timeout;
  pending->callback = std::move(callback);
  const std::string id = NextRequestId();
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    pending_[id] = pending;
  }
  pending_cv_.notify_one();

  protocol::Envelope envelope;
  envelope.type = std::string(kTypeRequest);
  envelope.id = id;
  envelope.payload =
      ToJson(RequestPayload{std::string(method), std::move(params)});
  auto sent = channel_->Send(envelope);
  if (!sent) {
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      pending_.erase(id);
    }
    Complete(pending, Error{ErrorCode::ConnectionClosed, sent.error().message});
  }
}

void RpcPeer::SendEvent(std::string_view event, nlohmann::json params) {
  protocol::Envelope envelope;
  envelope.type = std::string(kTypeEvent);
  envelope.payload =
      ToJson(EventPayload{std::string(event), std::move(params)});
  SendEnvelope(envelope);
}

void RpcPeer::SendEnvelope(const protocol::Envelope& envelope) {
  if (channel_) {
    (void)channel_->Send(envelope);
  }
}

std::string RpcPeer::NextRequestId() {
  return "rpc-" + std::to_string(next_id_.fetch_add(1));
}

void RpcPeer::Dispatch(std::function<void()> task) {
  if (!task) {
    return;
  }
  if (executor_) {
    executor_->Post(std::move(task));
  } else {
    task();
  }
}

void RpcPeer::Complete(const std::shared_ptr<Pending>& pending,
                       JsonResult result) {
  if (!pending || pending->completed.exchange(true)) {
    return;
  }
  auto callback = std::move(pending->callback);
  if (!callback) {
    return;
  }
  Dispatch([callback = std::move(callback), result = std::move(result)]() mutable {
    callback(std::move(result));
  });
}

void RpcPeer::FailPending(const Error& error) {
  std::unordered_map<std::string, std::shared_ptr<Pending>> pending;
  {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    pending.swap(pending_);
  }
  for (auto& [id, entry] : pending) {
    (void)id;
    Complete(entry, JsonResult{error});
  }
}

void RpcPeer::ReaderLoop() {
  while (running_.load()) {
    auto received = channel_->Receive();
    if (!received) {
      if (!running_.load()) {
        break;
      }
      running_.store(false);
      pending_cv_.notify_all();
      Error error{ErrorCode::ConnectionClosed, "IPC connection closed"};
      FailPending(error);
      std::function<void(const Error&)> handler;
      {
        std::lock_guard<std::mutex> lock(disconnect_mutex_);
        handler = on_disconnected_;
      }
      if (handler) {
        // Delivered directly on the reader thread (not via Executor) so
        // reconnection managers are not blocked on a UI executor.
        handler(error);
      }
      break;
    }
    HandleEnvelope(*received);
  }
}

void RpcPeer::TimeoutLoop() {
  for (;;) {
    std::vector<std::shared_ptr<Pending>> expired;
    {
      std::unique_lock<std::mutex> lock(pending_mutex_);
      if (!running_.load()) {
        return;
      }
      if (pending_.empty()) {
        pending_cv_.wait(lock, [this] {
          return !running_.load() || !pending_.empty();
        });
        continue;
      }
      auto earliest = std::chrono::steady_clock::time_point::max();
      for (const auto& [id, entry] : pending_) {
        (void)id;
        if (entry->deadline < earliest) {
          earliest = entry->deadline;
        }
      }
      const auto now = std::chrono::steady_clock::now();
      if (earliest > now) {
        pending_cv_.wait_until(lock, earliest);
        continue;
      }
      for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second->deadline <= now) {
          expired.push_back(it->second);
          it = pending_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& entry : expired) {
      Complete(entry, Error{ErrorCode::Timeout, "RPC request timed out"});
    }
  }
}

void RpcPeer::HandleEnvelope(const protocol::Envelope& envelope) {
  if (envelope.type == kTypeRequest) {
    auto request = ParseRequestPayload(envelope.payload);
    ResponsePayload response;
    if (!request) {
      if (!envelope.id.empty()) {
        response.ok = false;
        response.error_code = "invalid_request";
        response.error_message = request.error().message;
        protocol::Envelope reply;
        reply.type = std::string(kTypeResponse);
        reply.id = envelope.id;
        reply.payload = ToJson(response);
        SendEnvelope(reply);
      }
      return;
    }
    RequestHandler handler;
    {
      std::lock_guard<std::mutex> lock(method_mutex_);
      auto it = methods_.find(request->method);
      if (it != methods_.end()) {
        handler = it->second;
      }
    }
    if (!handler) {
      response.ok = false;
      response.error_code = "method_not_found";
      response.error_message = "unknown IPC method: " + request->method;
      protocol::Envelope reply;
      reply.type = std::string(kTypeResponse);
      reply.id = envelope.id;
      reply.payload = ToJson(response);
      SendEnvelope(reply);
      return;
    }
    auto self = shared_from_this();
    Dispatch([self, id = envelope.id, handler = std::move(handler),
              params = std::move(request->params)]() mutable {
      auto result = handler(params);
      ResponsePayload reply_payload;
      if (result) {
        reply_payload.ok = true;
        reply_payload.result = std::move(*result);
      } else {
        reply_payload.ok = false;
        reply_payload.error_code = ErrorCodeName(result.error().code);
        reply_payload.error_message = result.error().message;
      }
      protocol::Envelope reply;
      reply.type = std::string(kTypeResponse);
      reply.id = id;
      reply.payload = ToJson(reply_payload);
      self->SendEnvelope(reply);
    });
    return;
  }

  if (envelope.type == kTypeResponse) {
    auto response = ParseResponsePayload(envelope.payload);
    if (!response) {
      return;
    }
    std::shared_ptr<Pending> pending;
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      auto it = pending_.find(envelope.id);
      if (it != pending_.end()) {
        pending = it->second;
        pending_.erase(it);
      }
    }
    if (!pending) {
      return;
    }
    if (response->ok) {
      Complete(pending, JsonResult{std::move(response->result)});
    } else {
      Error error{ErrorCode::RemoteError,
                  response->error_code + ": " + response->error_message};
      Complete(pending, JsonResult{error});
    }
    return;
  }

  if (envelope.type == kTypeEvent) {
    auto event = ParseEventPayload(envelope.payload);
    if (!event) {
      return;
    }
    std::vector<EventHandler> handlers;
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      auto exact = event_handlers_.find(event->event);
      if (exact != event_handlers_.end()) {
        handlers.insert(handlers.end(), exact->second.begin(),
                        exact->second.end());
      }
      if (event->event != "*") {
        auto wildcard = event_handlers_.find("*");
        if (wildcard != event_handlers_.end()) {
          handlers.insert(handlers.end(), wildcard->second.begin(),
                          wildcard->second.end());
        }
      }
    }
    if (handlers.empty()) {
      return;
    }
    auto self = shared_from_this();
    Dispatch([self, handlers = std::move(handlers),
              params = std::move(event->params)]() mutable {
      for (const auto& handler : handlers) {
        handler(params);
      }
    });
    return;
  }
  // Other message types are ignored at the RPC layer.
}

}  // namespace neodesk::ipc
