#include "signaling/control_plane_client.h"

#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "net/http.h"
#include "net/websocket.h"

namespace neodesk::signaling {
namespace {

Error NetworkError(const net::Error& error) {
  ErrorCode code = ErrorCode::NetworkError;
  switch (error.code) {
    case net::ErrorCode::Timeout:
      code = ErrorCode::Timeout;
      break;
    case net::ErrorCode::InvalidArgument:
      code = ErrorCode::InvalidArgument;
      break;
    case net::ErrorCode::Unsupported:
      code = ErrorCode::Unsupported;
      break;
    case net::ErrorCode::Closed:
      code = ErrorCode::Closed;
      break;
    default:
      code = ErrorCode::NetworkError;
      break;
  }
  return Error{code, error.message};
}

Error FromHttpErrorResponse(const net::HttpResponse& response) {
  std::string code = "server_error";
  std::string message = "HTTP " + std::to_string(response.status);
  try {
    auto json = nlohmann::json::parse(response.body);
    if (json.is_object()) {
      code = json.value("error_code", code);
      message = json.value("error_message", message);
    }
  } catch (...) {
  }
  return Error{ErrorCode::ServerRejected, code + ": " + message};
}

}  // namespace

ControlPlaneClient::ControlPlaneClient(std::string base_url)
    : base_url_(std::move(base_url)) {
  while (!base_url_.empty() && base_url_.back() == '/') {
    base_url_.pop_back();
  }
}

Result<ControlPlaneClient> ControlPlaneClient::FromServerUrl(
    const std::string& server_url) {
  auto parsed = net::ParseWebSocketUrl(server_url);
  if (!parsed) {
    return Error{ErrorCode::InvalidArgument,
                 "invalid server URL: " + parsed.error().message};
  }
  if (parsed->tls) {
    return Error{ErrorCode::Unsupported, "wss:// is not implemented"};
  }
  std::string base = "http://" + parsed->host + ":" +
                     std::to_string(parsed->port);
  return ControlPlaneClient(std::move(base));
}

Result<CreateSessionResult> ControlPlaneClient::CreateSession(
    const std::string& host_id, const std::string& host_name,
    const std::vector<std::string>& capabilities,
    std::chrono::milliseconds timeout,
    const std::string& pairing_code) const {
  if (host_id.empty()) {
    return Error{ErrorCode::InvalidArgument, "host_id must not be empty"};
  }
  nlohmann::json body = {{"host_id", host_id},
                         {"host_name", host_name},
                         {"capabilities", capabilities}};
  if (!pairing_code.empty()) {
    body["pairing_code"] = pairing_code;
  }
  auto response = net::SendHttpRequest("POST", base_url_ + "/api/v1/sessions",
                                       body.dump(), "application/json", timeout);
  if (!response) {
    return NetworkError(response.error());
  }
  if (response->status < 200 || response->status >= 300) {
    return FromHttpErrorResponse(*response);
  }
  try {
    auto json = nlohmann::json::parse(response->body);
    CreateSessionResult result;
    if (!json.is_object() || !json.contains("session_id") ||
        !json["session_id"].is_string() || !json.contains("pairing_code") ||
        !json["pairing_code"].is_string() || !json.contains("host_token") ||
        !json["host_token"].is_string()) {
      return Error{ErrorCode::InvalidResponse,
                   "create session response missing fields"};
    }
    result.session_id = json["session_id"].get<std::string>();
    result.pairing_code = json["pairing_code"].get<std::string>();
    result.host_token = json["host_token"].get<std::string>();
    result.expires_in_sec = json.value("expires_in_sec", 0u);
    return result;
  } catch (const std::exception& error) {
    return Error{ErrorCode::InvalidResponse,
                 std::string("invalid response JSON: ") + error.what()};
  }
}

Result<JoinSessionResult> ControlPlaneClient::JoinSession(
    const std::string& pairing_code, const std::string& participant_id,
    const std::string& display_name,
    std::chrono::milliseconds timeout) const {
  if (pairing_code.empty() || participant_id.empty()) {
    return Error{ErrorCode::InvalidArgument,
                 "pairing_code and participant_id are required"};
  }
  nlohmann::json body = {{"pairing_code", pairing_code},
                         {"participant_id", participant_id},
                         {"display_name", display_name}};
  auto response =
      net::SendHttpRequest("POST", base_url_ + "/api/v1/sessions/join",
                           body.dump(), "application/json", timeout);
  if (!response) {
    return NetworkError(response.error());
  }
  if (response->status < 200 || response->status >= 300) {
    return FromHttpErrorResponse(*response);
  }
  try {
    auto json = nlohmann::json::parse(response->body);
    if (!json.is_object() || !json.contains("session_id") ||
        !json.contains("participant_id") || !json.contains("token")) {
      return Error{ErrorCode::InvalidResponse,
                   "join session response missing fields"};
    }
    JoinSessionResult result;
    result.session_id = json["session_id"].get<std::string>();
    result.participant_id = json["participant_id"].get<std::string>();
    result.token = json["token"].get<std::string>();
    result.role = json.value("role", "controller");
    result.host_id = json.value("host_id", "");
    result.host_name = json.value("host_name", "");
    return result;
  } catch (const std::exception& error) {
    return Error{ErrorCode::InvalidResponse,
                 std::string("invalid response JSON: ") + error.what()};
  }
}

}  // namespace neodesk::signaling
