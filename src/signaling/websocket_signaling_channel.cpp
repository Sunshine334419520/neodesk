#include "signaling/websocket_signaling_channel.h"

#include <exception>
#include <utility>

#include <nlohmann/json.hpp>

#include "net/websocket.h"
#include "protocol/message.h"
#include "protocol/payloads.h"

namespace neodesk::signaling {
namespace {

Error ToSignalingError(const net::Error& error) {
  ErrorCode code = ErrorCode::NetworkError;
  switch (error.code) {
    case net::ErrorCode::InvalidArgument:
      code = ErrorCode::InvalidArgument;
      break;
    case net::ErrorCode::Timeout:
      code = ErrorCode::Timeout;
      break;
    case net::ErrorCode::Closed:
      code = ErrorCode::Closed;
      break;
    case net::ErrorCode::Unsupported:
      code = ErrorCode::Unsupported;
      break;
    case net::ErrorCode::ProtocolError:
      code = ErrorCode::InvalidResponse;
      break;
    default:
      code = ErrorCode::NetworkError;
      break;
  }
  return Error{code, error.message};
}

Error ToSignalingError(const protocol::Error& error) {
  return Error{ErrorCode::InvalidResponse, error.message};
}

SignalingPeerInfo ToPeerInfo(const protocol::PeerInfoPayload& payload) {
  SignalingPeerInfo info;
  info.participant = payload.participant;
  info.role = payload.role;
  info.capabilities = payload.capabilities;
  return info;
}

std::string NormalizeWsUrl(std::string url) {
  auto parsed = net::ParseWebSocketUrl(url);
  if (!parsed) {
    return url;
  }
  if (parsed->path == "/") {
    return "ws://" + parsed->host + ":" + std::to_string(parsed->port) + "/ws";
  }
  return url;
}

}  // namespace

WebSocketSignalingChannel::WebSocketSignalingChannel(
    WebSocketSignalingOptions options)
    : options_(std::move(options)) {}

WebSocketSignalingChannel::~WebSocketSignalingChannel() { Close(); }

Result<std::unique_ptr<WebSocketSignalingChannel>>
WebSocketSignalingChannel::Connect(WebSocketSignalingOptions options,
                                   std::chrono::milliseconds timeout) {
  auto channel = std::unique_ptr<WebSocketSignalingChannel>(
      new WebSocketSignalingChannel(std::move(options)));
  auto opened = channel->Open(timeout);
  if (!opened) {
    return opened.error();
  }
  return channel;
}

Result<void> WebSocketSignalingChannel::Open(std::chrono::milliseconds timeout) {
  if (options_.session_id.empty() || options_.participant_id.empty() ||
      options_.token.empty() || options_.role.empty()) {
    return Error{ErrorCode::InvalidArgument,
                 "session, participant, token and role are required"};
  }
  const std::string url = NormalizeWsUrl(options_.ws_url);
  auto parsed = net::ParseWebSocketUrl(url);
  if (!parsed) {
    return Error{ErrorCode::InvalidArgument, parsed.error().message};
  }
  auto socket = net::TcpSocket::Connect(parsed->host, parsed->port, timeout);
  if (!socket) {
    return ToSignalingError(socket.error());
  }
  auto connection = std::make_shared<net::WebSocketConnection>(
      std::move(*socket), /*is_client=*/true);
  auto handshake = connection->ClientHandshake(*parsed, timeout);
  if (!handshake) {
    return ToSignalingError(handshake.error());
  }
  websocket_ = connection;

  protocol::Envelope join;
  join.type = std::string(protocol::kTypeSessionJoin);
  join.session = options_.session_id;
  join.from = options_.participant_id;
  protocol::SessionJoinPayload join_payload;
  join_payload.token = options_.token;
  join_payload.role = options_.role;
  join_payload.capabilities = options_.capabilities;
  join.payload = protocol::ToJson(join_payload);
  auto sent = websocket_->SendText(protocol::EncodeEnvelope(join));
  if (!sent) {
    return ToSignalingError(sent.error());
  }

  // Synchronous join handshake before starting the background reader.
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return Error{ErrorCode::Timeout, "timed out waiting for session.joined"};
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    auto message = websocket_->Receive(remaining);
    if (!message) {
      return ToSignalingError(message.error());
    }
    if (message->opcode != net::WebSocketOpcode::Text) {
      continue;
    }
    auto envelope = protocol::DecodeEnvelope(message->payload);
    if (!envelope) {
      return ToSignalingError(envelope.error());
    }
    if (envelope->type == protocol::kTypeSessionJoined) {
      auto joined = protocol::ParseSessionJoinedPayload(envelope->payload);
      if (!joined) {
        return ToSignalingError(joined.error());
      }
      initial_peers_.clear();
      for (const auto& peer : joined->peers) {
        initial_peers_.push_back(ToPeerInfo(peer));
      }
      connected_.store(true);
      reader_thread_ = std::thread([this] { ReaderLoop(); });
      if (options_.callbacks.on_joined) {
        options_.callbacks.on_joined(initial_peers_);
      }
      return {};
    }
    if (envelope->type == protocol::kTypeSessionError) {
      std::string code = "session_error";
      std::string text = "session join rejected";
      if (auto parsed_error =
              protocol::ParseSessionErrorPayload(envelope->payload);
          parsed_error) {
        code = parsed_error->code;
        text = parsed_error->message;
      }
      return Error{ErrorCode::ServerRejected, code + ": " + text};
    }
  }
}

void WebSocketSignalingChannel::Start(MessageHandler on_message) {
  std::vector<std::string> pending;
  {
    std::lock_guard<std::mutex> lock(delivery_mutex_);
    on_message_ = std::move(on_message);
    if (on_message_ && handlers_.empty()) {
      pending.swap(pending_signal_messages_);
    }
  }
  if (on_message_) {
    for (const auto& text : pending) {
      on_message_(text);
    }
  }
}

int WebSocketSignalingChannel::AddSignalHandler(MessageHandler handler) {
  int id = 0;
  MessageHandler invoke;
  std::vector<std::string> pending;
  {
    std::lock_guard<std::mutex> lock(delivery_mutex_);
    id = next_handler_id_++;
    handlers_[id] = handler;
    if (handler && !on_message_ && handlers_.size() == 1) {
      pending.swap(pending_signal_messages_);
      invoke = std::move(handler);
    }
  }
  if (invoke) {
    for (const auto& text : pending) {
      invoke(text);
    }
  }
  return id;
}

void WebSocketSignalingChannel::RemoveSignalHandler(int id) {
  std::lock_guard<std::mutex> lock(delivery_mutex_);
  handlers_.erase(id);
}

void WebSocketSignalingChannel::Send(std::string_view text) {
  if (!websocket_ || !connected_.load()) {
    InvokeError(Error{ErrorCode::Closed, "signaling channel is not connected"});
    return;
  }
  auto sent = websocket_->SendText(text);
  if (!sent) {
    connected_.store(false);
    InvokeError(ToSignalingError(sent.error()));
  }
}

void WebSocketSignalingChannel::Close() {
  if (closing_.exchange(true)) {
    return;
  }
  connected_.store(false);
  if (websocket_) {
    (void)websocket_->SendClose(1000, "closing");
    websocket_->Close();
  }
  if (reader_thread_.joinable()) {
    if (reader_thread_.get_id() == std::this_thread::get_id()) {
      reader_thread_.detach();
    } else {
      reader_thread_.join();
    }
  }
}

void WebSocketSignalingChannel::InvokeError(const Error& error) {
  if (options_.callbacks.on_error) {
    options_.callbacks.on_error(error);
  }
}

void WebSocketSignalingChannel::DeliverSignalText(std::string text) {
  std::vector<MessageHandler> targets;
  {
    std::lock_guard<std::mutex> lock(delivery_mutex_);
    if (on_message_) {
      targets.push_back(on_message_);
    }
    for (const auto& [id, handler] : handlers_) {
      (void)id;
      if (handler) {
        targets.push_back(handler);
      }
    }
    if (targets.empty()) {
      pending_signal_messages_.push_back(std::move(text));
      return;
    }
  }
  for (const auto& handler : targets) {
    handler(text);
  }
}

void WebSocketSignalingChannel::ReaderLoop() {
  while (connected_.load() && !closing_.load()) {
    auto message = websocket_->Receive(std::chrono::milliseconds{0});
    if (!message) {
      if (closing_.load()) {
        return;
      }
      connected_.store(false);
      InvokeError(ToSignalingError(message.error()));
      if (options_.callbacks.on_disconnected) {
        options_.callbacks.on_disconnected();
      }
      return;
    }
    if (message->opcode != net::WebSocketOpcode::Text) {
      continue;
    }
    auto envelope = protocol::DecodeEnvelope(message->payload);
    if (!envelope) {
      InvokeError(ToSignalingError(envelope.error()));
      continue;
    }
    if (envelope->type == protocol::kTypeSignalOffer ||
        envelope->type == protocol::kTypeSignalAnswer ||
        envelope->type == protocol::kTypeSignalIce) {
      DeliverSignalText(std::move(message->payload));
      continue;
    }
    if (envelope->type == protocol::kTypeSessionPeerJoined) {
      auto peer = protocol::ParsePeerInfoPayload(envelope->payload);
      if (peer && options_.callbacks.on_peer_joined) {
        options_.callbacks.on_peer_joined(ToPeerInfo(*peer));
      }
      continue;
    }
    if (envelope->type == protocol::kTypeSessionPeerLeft) {
      auto left = protocol::ParseSessionPeerLeftPayload(envelope->payload);
      if (left && options_.callbacks.on_peer_left) {
        options_.callbacks.on_peer_left(left->participant);
      }
      continue;
    }
    if (envelope->type == protocol::kTypeSessionError) {
      auto parsed_error =
          protocol::ParseSessionErrorPayload(envelope->payload);
      if (parsed_error) {
        InvokeError(Error{ErrorCode::ServerRejected,
                          parsed_error->code + ": " + parsed_error->message});
      }
      continue;
    }
  }
}

}  // namespace neodesk::signaling
