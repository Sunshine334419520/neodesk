#include "signaling_server.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "net/http.h"
#include "protocol/message.h"
#include "observability/logging.h"
#include "protocol/payloads.h"

namespace neodesk::server {
namespace {

using namespace std::chrono_literals;

std::string ErrorCodeName(ErrorCode code) {
  switch (code) {
    case ErrorCode::InvalidArgument:
      return "invalid_argument";
    case ErrorCode::Unauthorized:
      return "auth_failed";
    case ErrorCode::NotFound:
      return "not_found";
    case ErrorCode::Gone:
      return "expired";
    case ErrorCode::Conflict:
      return "conflict";
    case ErrorCode::InvalidMessage:
      return "invalid_message";
    case ErrorCode::Internal:
      return "internal";
  }
  return "internal";
}

int HttpStatusFor(ErrorCode code) {
  switch (code) {
    case ErrorCode::InvalidArgument:
    case ErrorCode::InvalidMessage:
      return 400;
    case ErrorCode::Unauthorized:
      return 401;
    case ErrorCode::NotFound:
      return 404;
    case ErrorCode::Conflict:
      return 409;
    case ErrorCode::Gone:
      return 410;
    case ErrorCode::Internal:
      return 500;
  }
  return 500;
}

void SendJson(net::TcpSocket& socket, int status, const nlohmann::json& body) {
  const std::string text = body.dump();
  (void)net::WriteHttpResponse(socket, status, "application/json", text, 5s);
}

void SendErrorJson(net::TcpSocket& socket, const Error& error) {
  SendJson(socket, HttpStatusFor(error.code),
           nlohmann::json{{"error_code", ErrorCodeName(error.code)},
                          {"error_message", error.message}});
}

bool IsWebSocketUpgrade(const std::string& head) {
  // Request head is lowercase-insensitive; check header fields.
  const std::string lowered = [&] {
    std::string result = head;
    for (char& ch : result) {
      ch = static_cast<char>(
          std::tolower(static_cast<unsigned char>(ch)));
    }
    return result;
  }();
  return lowered.find("upgrade: websocket") != std::string::npos;
}

protocol::PeerInfoPayload MakePeerInfo(
    const SignalingServer::Connection& connection) {
  protocol::PeerInfoPayload peer;
  peer.participant = connection.participant_id;
  peer.role = connection.role;
  peer.capabilities = connection.capabilities;
  return peer;
}

}  // namespace

Result<std::unique_ptr<SignalingServer>> SignalingServer::Create(
    SignalingServerOptions options) {
  auto listener = net::TcpListener::Bind(options.host, options.port);
  if (!listener) {
    return Error{ErrorCode::Internal,
                 "failed to bind signaling server: " +
                     listener.error().message};
  }
  return std::unique_ptr<SignalingServer>(
      new SignalingServer(std::move(options), std::move(*listener)));
}

SignalingServer::SignalingServer(SignalingServerOptions options,
                                 net::TcpListener listener)
    : options_(std::move(options)),
      listener_(std::move(listener)),
      registry_(options_.session_ttl) {}

SignalingServer::~SignalingServer() { Stop(); }

Result<void> SignalingServer::Start() {
  if (running_.exchange(true)) {
    return {};
  }
  accept_thread_ = std::thread([this] { AcceptLoop(); });
  return {};
}

void SignalingServer::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  listener_.Close();
  if (accept_thread_.joinable()) {
    accept_thread_.join();
  }
  std::vector<std::shared_ptr<Connection>> all_connections;
  {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    for (auto& [session, conns] : connections_) {
      all_connections.insert(all_connections.end(), conns.begin(),
                             conns.end());
    }
    connections_.clear();
  }
  for (auto& conn : all_connections) {
    if (conn && conn->ws) {
      conn->ws->Close();
    }
  }
  std::vector<std::thread> threads;
  {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    threads.swap(connection_threads_);
  }
  for (auto& thread : threads) {
    if (thread.joinable()) {
      if (thread.get_id() == std::this_thread::get_id()) {
        thread.detach();
      } else {
        thread.join();
      }
    }
  }
}

std::uint16_t SignalingServer::port() const { return listener_.port(); }

void SignalingServer::AcceptLoop() {
  while (running_.load()) {
    auto accepted = listener_.Accept(100ms);
    if (!accepted) {
      if (!running_.load()) {
        break;
      }
      continue;
    }
    if (!running_.load()) {
      break;
    }
    std::lock_guard<std::mutex> lock(threads_mutex_);
    connection_threads_.emplace_back(
        [this, socket = std::move(*accepted)]() mutable {
          HandleSocket(std::move(socket));
        });
  }
}

void SignalingServer::HandleSocket(net::TcpSocket socket) {
  auto head = socket.ReadHttpHead(32 * 1024, 5s);
  if (!head) {
    return;
  }
  if (IsWebSocketUpgrade(*head)) {
    auto connection = std::make_shared<Connection>();
    connection->ws = std::make_shared<net::WebSocketConnection>(
        std::move(socket), /*is_client=*/false);
    auto handshake = connection->ws->ServerHandshakeFromHead(*head, 5s);
    if (!handshake) {
      return;
    }
    HandleWebSocket(connection);
    return;
  }
  net::TcpSocket http_socket = std::move(socket);
  // ReadHttpRequestFromHead needs the socket; we already moved it; restructure:
  // This branch is handled by HandleHttp below using the socket passed by
  // value; see HandleHttp implementation.
  HandleHttp(http_socket, std::move(*head));
}

void SignalingServer::HandleHttp(net::TcpSocket& socket, std::string head) {
  auto request = net::ReadHttpRequestFromHead(socket, std::move(head), 5s);
  if (!request) {
    SendJson(socket, 400,
             nlohmann::json{{"error_code", "invalid_message"},
                            {"error_message", request.error().message}});
    return;
  }
  if (request->method == "GET" && request->path == "/health") {
    SendJson(socket, 200, nlohmann::json{{"status", "ok"}});
    return;
  }
  if (request->method == "POST" && request->path == "/api/v1/sessions") {
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->body);
    } catch (const std::exception& error) {
      SendErrorJson(socket,
                    Error{ErrorCode::InvalidMessage,
                          std::string("invalid JSON body: ") + error.what()});
      return;
    }
    if (!body.is_object()) {
      SendErrorJson(socket,
                    Error{ErrorCode::InvalidMessage, "body must be an object"});
      return;
    }
    const std::string host_id = body.value("host_id", "");
    const std::string host_name = body.value("host_name", "");
    std::vector<std::string> capabilities;
    if (body.contains("capabilities") && body["capabilities"].is_array()) {
      for (const auto& capability : body["capabilities"]) {
        if (capability.is_string()) {
          capabilities.push_back(capability.get<std::string>());
        }
      }
    }
    if (capabilities.empty()) {
      capabilities = {"view", "control"};
    }
    const std::string requested_code = body.value("pairing_code", "");
    auto created =
        registry_.CreateSession(host_id, host_name, capabilities,
                                requested_code);
    if (!created) {
      SendErrorJson(socket, created.error());
      return;
    }
    neodesk::observability::Info(
        "server", "session.created", "Pairing session created",
        {{"session_id", created->session_id},
         {"host_id", host_id},
         {"host_name", host_name}});
    SendJson(socket, 201,
             nlohmann::json{{"session_id", created->session_id},
                            {"pairing_code", created->pairing_code},
                            {"host_token", created->host_token},
                            {"expires_in_sec", created->expires_in_sec}});
    return;
  }
  if (request->method == "POST" && request->path == "/api/v1/sessions/join") {
    nlohmann::json body;
    try {
      body = nlohmann::json::parse(request->body);
    } catch (const std::exception& error) {
      SendErrorJson(socket,
                    Error{ErrorCode::InvalidMessage,
                          std::string("invalid JSON body: ") + error.what()});
      return;
    }
    if (!body.is_object()) {
      SendErrorJson(socket,
                    Error{ErrorCode::InvalidMessage, "body must be an object"});
      return;
    }
    auto joined = registry_.JoinByCode(body.value("pairing_code", ""),
                                       body.value("participant_id", ""),
                                       body.value("display_name", ""));
    if (!joined) {
      neodesk::observability::Warn(
          "server", "session.join_rejected", "Pairing join rejected",
          {{"error", joined.error().message}});
      SendErrorJson(socket, joined.error());
      return;
    }
    neodesk::observability::Info(
        "server", "session.joined", "Participant joined session",
        {{"session_id", joined->session_id},
         {"participant_id", joined->participant_id},
         {"role", joined->role}});
    SendJson(socket, 200,
             nlohmann::json{{"session_id", joined->session_id},
                            {"participant_id", joined->participant_id},
                            {"token", joined->token},
                            {"role", joined->role},
                            {"host_id", joined->host_id},
                            {"host_name", joined->host_name}});
    return;
  }
  SendErrorJson(socket,
                Error{ErrorCode::InvalidArgument, "unknown HTTP endpoint"});
}

void SignalingServer::HandleWebSocket(
    const std::shared_ptr<Connection>& conn) {
  while (running_.load()) {
    auto message = conn->ws->Receive(std::chrono::milliseconds{0});
    if (!message) {
      break;
    }
    if (message->opcode != net::WebSocketOpcode::Text) {
      continue;
    }
    if (!HandleEnvelope(conn, message->payload)) {
      break;
    }
  }
  UnregisterConnection(conn);
  if (conn->ws) {
    conn->ws->Close();
  }
}

bool SignalingServer::HandleEnvelope(const std::shared_ptr<Connection>& conn,
                                     const std::string& text) {
  auto decoded = protocol::DecodeEnvelope(text);
  if (!decoded) {
    SendError(conn, "invalid_message", decoded.error().message);
    return conn->joined;
  }
  if (!conn->joined) {
    if (decoded->type != protocol::kTypeSessionJoin) {
      SendError(conn, "not_joined", "session.join is required first");
      return false;
    }
    return HandleJoin(conn, *decoded);
  }
  if (!decoded->session.empty() && decoded->session != conn->session_id) {
    SendError(conn, "invalid_session", "session id mismatch");
    return true;
  }
  if (decoded->type == protocol::kTypeSessionLeave) {
    return false;
  }
  if (decoded->type == protocol::kTypeSignalOffer ||
      decoded->type == protocol::kTypeSignalAnswer ||
      decoded->type == protocol::kTypeSignalIce) {
    protocol::Envelope forwarded = *decoded;
    forwarded.session = conn->session_id;
    forwarded.from = conn->participant_id;
    std::vector<std::shared_ptr<Connection>> targets;
    {
      std::lock_guard<std::mutex> lock(connections_mutex_);
      auto session_it = connections_.find(conn->session_id);
      if (session_it == connections_.end()) {
        return false;
      }
      for (const auto& peer : session_it->second) {
        if (!peer || peer == conn) {
          continue;
        }
        if (!forwarded.to.empty() && peer->participant_id != forwarded.to) {
          continue;
        }
        targets.push_back(peer);
      }
    }
    if (targets.empty() && !forwarded.to.empty()) {
      SendError(conn, "peer_not_found", "target participant is not connected");
      return true;
    }
    for (const auto& target : targets) {
      SendEnvelope(target, forwarded);
    }
    return true;
  }
  SendError(conn, "invalid_message", "unsupported message type");
  return true;
}

bool SignalingServer::HandleJoin(const std::shared_ptr<Connection>& conn,
                                 const protocol::Envelope& envelope) {
  auto payload = protocol::ParseSessionJoinPayload(envelope.payload);
  if (!payload) {
    SendError(conn, "invalid_message", payload.error().message);
    return false;
  }
  if (envelope.session.empty() || envelope.from.empty()) {
    SendError(conn, "invalid_message", "session.join requires session and from");
    return false;
  }
  auto auth = registry_.Authenticate(envelope.session, envelope.from,
                                     payload->token, payload->role);
  if (!auth) {
    neodesk::observability::Warn(
        "server", "ws.join_rejected", "WebSocket join rejected",
        {{"session_id", envelope.session},
         {"participant_id", envelope.from},
         {"role", payload->role},
         {"error", auth.error().message}});
    SendError(conn, auth.error().code == ErrorCode::Unauthorized
                       ? "auth_failed"
                       : "invalid_state",
              auth.error().message);
    return false;
  }
  conn->session_id = envelope.session;
  conn->participant_id = auth->participant_id;
  conn->role = auth->role;
  conn->capabilities = payload->capabilities;

  std::vector<std::shared_ptr<Connection>> existing_peers;
  {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    auto& session_connections = connections_[conn->session_id];
    for (const auto& peer : session_connections) {
      if (peer &&
          (peer->participant_id == conn->participant_id ||
           (conn->role == "host" && peer->role == "host"))) {
        neodesk::observability::Warn(
            "server", "ws.already_joined", "Duplicate WebSocket join",
            {{"session_id", conn->session_id},
             {"participant_id", conn->participant_id},
             {"role", conn->role}});
        SendError(conn, "already_joined",
                  "participant or host is already connected");
        return false;
      }
    }
    existing_peers = session_connections;
    session_connections.push_back(conn);
  }
  conn->joined = true;
  neodesk::observability::Info(
      "server", "ws.joined", "WebSocket participant joined",
      {{"session_id", conn->session_id},
       {"participant_id", conn->participant_id},
       {"role", conn->role}});

  protocol::SessionJoinedPayload joined;
  joined.session = conn->session_id;
  joined.participant = conn->participant_id;
  joined.role = conn->role;
  for (const auto& peer : existing_peers) {
    joined.peers.push_back(MakePeerInfo(*peer));
  }
  protocol::Envelope joined_envelope;
  joined_envelope.type = std::string(protocol::kTypeSessionJoined);
  joined_envelope.session = conn->session_id;
  joined_envelope.to = conn->participant_id;
  joined_envelope.payload = protocol::ToJson(joined);
  SendEnvelope(conn, joined_envelope);

  const protocol::PeerInfoPayload new_peer = MakePeerInfo(*conn);
  for (const auto& peer : existing_peers) {
    protocol::Envelope peer_joined;
    peer_joined.type = std::string(protocol::kTypeSessionPeerJoined);
    peer_joined.session = conn->session_id;
    peer_joined.from = conn->participant_id;
    peer_joined.to = peer->participant_id;
    peer_joined.payload = protocol::ToJson(new_peer);
    SendEnvelope(peer, peer_joined);
  }
  return true;
}

void SignalingServer::UnregisterConnection(
    const std::shared_ptr<Connection>& conn) {
  if (!conn || !conn->joined) {
    return;
  }
  conn->joined = false;
  const std::string session_id = conn->session_id;
  const bool host_left = conn->role == "host";
  std::vector<std::shared_ptr<Connection>> remaining;
  {
    std::lock_guard<std::mutex> lock(connections_mutex_);
    auto it = connections_.find(session_id);
    if (it == connections_.end()) {
      if (host_left) {
        registry_.EndSession(session_id);
      }
      return;
    }
    auto& list = it->second;
    list.erase(std::remove(list.begin(), list.end(), conn), list.end());
    remaining = list;
    if (list.empty()) {
      connections_.erase(it);
    }
  }
  neodesk::observability::Info(
      "server", "ws.disconnected", "WebSocket participant disconnected",
      {{"session_id", session_id},
       {"participant_id", conn->participant_id},
       {"role", conn->role}});
  if (host_left) {
    registry_.EndSession(session_id);
    neodesk::observability::Info("server", "session.ended",
                                 "Session ended (host left)",
                                 {{"session_id", session_id}});
  }
  protocol::SessionPeerLeftPayload left{conn->participant_id};
  protocol::Envelope envelope;
  envelope.type = std::string(protocol::kTypeSessionPeerLeft);
  envelope.session = conn->session_id;
  envelope.from = conn->participant_id;
  envelope.to = "";
  envelope.payload = protocol::ToJson(left);
  for (const auto& peer : remaining) {
    SendEnvelope(peer, envelope);
  }
}

void SignalingServer::SendText(const std::shared_ptr<Connection>& conn,
                               std::string_view text) {
  if (conn && conn->ws) {
    (void)conn->ws->SendText(text);
  }
}

void SignalingServer::SendEnvelope(const std::shared_ptr<Connection>& conn,
                                   const protocol::Envelope& envelope) {
  SendText(conn, protocol::EncodeEnvelope(envelope));
}

void SignalingServer::SendError(const std::shared_ptr<Connection>& conn,
                                const std::string& code,
                                const std::string& message) {
  protocol::Envelope envelope;
  envelope.type = std::string(protocol::kTypeSessionError);
  if (conn) {
    envelope.session = conn->session_id;
  }
  protocol::SessionErrorPayload payload{code, message};
  envelope.payload = protocol::ToJson(payload);
  SendEnvelope(conn, envelope);
}

}  // namespace neodesk::server
