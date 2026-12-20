#include "ipc/messages.h"

#include <limits>
#include <string>
#include <utility>

namespace neodesk::ipc {
namespace {

Error InvalidMessage(std::string message) {
  return Error{ErrorCode::InvalidMessage, std::move(message)};
}

bool ReadRequiredString(const nlohmann::json& object, const char* key,
                        std::string& out) {
  auto it = object.find(key);
  if (it == object.end() || !it->is_string()) {
    return false;
  }
  out = it->get<std::string>();
  return true;
}

bool ReadOptionalString(const nlohmann::json& object, const char* key,
                        std::string& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return true;
  }
  if (!it->is_string()) {
    return false;
  }
  out = it->get<std::string>();
  return true;
}

bool ReadRequiredInt(const nlohmann::json& object, const char* key, int& out) {
  auto it = object.find(key);
  if (it == object.end() || !it->is_number_integer()) {
    return false;
  }
  const auto value = it->get<std::int64_t>();
  if (value < std::numeric_limits<int>::min() ||
      value > std::numeric_limits<int>::max()) {
    return false;
  }
  out = static_cast<int>(value);
  return true;
}

bool ReadRequiredBool(const nlohmann::json& object, const char* key,
                      bool& out) {
  auto it = object.find(key);
  if (it == object.end() || !it->is_boolean()) {
    return false;
  }
  out = it->get<bool>();
  return true;
}

bool ReadOptionalUint64(const nlohmann::json& object, const char* key,
                        std::uint64_t& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return true;
  }
  if (it->is_number_unsigned()) {
    out = it->get<std::uint64_t>();
    return true;
  }
  if (it->is_number_integer()) {
    const auto value = it->get<std::int64_t>();
    if (value < 0) {
      return false;
    }
    out = static_cast<std::uint64_t>(value);
    return true;
  }
  return false;
}

bool ReadOptionalJson(const nlohmann::json& object, const char* key,
                      nlohmann::json& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return true;
  }
  out = *it;
  return true;
}

}  // namespace

nlohmann::json ToJson(const HelloPayload& payload) {
  return nlohmann::json{{"protocol_version", payload.protocol_version},
                        {"client", payload.client},
                        {"pid", payload.pid},
                        {"token", payload.token}};
}

Result<HelloPayload> ParseHelloPayload(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("hello payload must be a JSON object");
  }
  HelloPayload payload;
  if (!ReadRequiredInt(json, "protocol_version", payload.protocol_version) ||
      payload.protocol_version <= 0 ||
      !ReadRequiredString(json, "client", payload.client) ||
      payload.client.empty() || !ReadOptionalUint64(json, "pid", payload.pid) ||
      !ReadRequiredString(json, "token", payload.token)) {
    return InvalidMessage("invalid hello payload");
  }
  return payload;
}

nlohmann::json ToJson(const HelloAckPayload& payload) {
  return nlohmann::json{{"protocol_version", payload.protocol_version},
                        {"server", payload.server},
                        {"accepted", payload.accepted},
                        {"error_code", payload.error_code},
                        {"error_message", payload.error_message}};
}

Result<HelloAckPayload> ParseHelloAckPayload(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("hello_ack payload must be a JSON object");
  }
  HelloAckPayload payload;
  if (!ReadRequiredInt(json, "protocol_version", payload.protocol_version) ||
      payload.protocol_version <= 0 ||
      !ReadRequiredString(json, "server", payload.server) ||
      payload.server.empty() ||
      !ReadRequiredBool(json, "accepted", payload.accepted) ||
      !ReadOptionalString(json, "error_code", payload.error_code) ||
      !ReadOptionalString(json, "error_message", payload.error_message)) {
    return InvalidMessage("invalid hello_ack payload");
  }
  if (!payload.accepted && payload.error_code.empty()) {
    return InvalidMessage("rejected hello_ack requires error_code");
  }
  return payload;
}

nlohmann::json ToJson(const RequestPayload& payload) {
  return nlohmann::json{{"method", payload.method}, {"params", payload.params}};
}

Result<RequestPayload> ParseRequestPayload(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("request payload must be a JSON object");
  }
  RequestPayload payload;
  if (!ReadRequiredString(json, "method", payload.method) ||
      payload.method.empty() || !ReadOptionalJson(json, "params", payload.params)) {
    return InvalidMessage("invalid request payload");
  }
  return payload;
}

nlohmann::json ToJson(const ResponsePayload& payload) {
  return nlohmann::json{{"ok", payload.ok},
                        {"result", payload.result},
                        {"error_code", payload.error_code},
                        {"error_message", payload.error_message}};
}

Result<ResponsePayload> ParseResponsePayload(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("response payload must be a JSON object");
  }
  ResponsePayload payload;
  if (!ReadRequiredBool(json, "ok", payload.ok) ||
      !ReadOptionalJson(json, "result", payload.result) ||
      !ReadOptionalString(json, "error_code", payload.error_code) ||
      !ReadOptionalString(json, "error_message", payload.error_message)) {
    return InvalidMessage("invalid response payload");
  }
  if (!payload.ok && payload.error_code.empty()) {
    return InvalidMessage("error response requires error_code");
  }
  return payload;
}

nlohmann::json ToJson(const EventPayload& payload) {
  return nlohmann::json{{"event", payload.event}, {"params", payload.params}};
}

Result<EventPayload> ParseEventPayload(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("event payload must be a JSON object");
  }
  EventPayload payload;
  if (!ReadRequiredString(json, "event", payload.event) ||
      payload.event.empty() || !ReadOptionalJson(json, "params", payload.params)) {
    return InvalidMessage("invalid event payload");
  }
  return payload;
}

}  // namespace neodesk::ipc
