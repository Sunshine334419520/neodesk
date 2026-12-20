#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "ipc/error.h"

namespace neodesk::ipc {

inline constexpr int kIpcProtocolVersion = 1;

inline constexpr std::string_view kTypeHello = "ipc.hello";
inline constexpr std::string_view kTypeHelloAck = "ipc.hello_ack";
inline constexpr std::string_view kTypeRequest = "ipc.request";
inline constexpr std::string_view kTypeResponse = "ipc.response";
inline constexpr std::string_view kTypeEvent = "ipc.event";

struct HelloPayload {
  int protocol_version = kIpcProtocolVersion;
  std::string client;
  std::uint64_t pid = 0;
  std::string token;
};

struct HelloAckPayload {
  int protocol_version = kIpcProtocolVersion;
  std::string server;
  bool accepted = false;
  std::string error_code;
  std::string error_message;
};

struct RequestPayload {
  std::string method;
  nlohmann::json params = nlohmann::json::object();
};

struct ResponsePayload {
  bool ok = false;
  nlohmann::json result = nlohmann::json::object();
  std::string error_code;
  std::string error_message;
};

struct EventPayload {
  std::string event;
  nlohmann::json params = nlohmann::json::object();
};

nlohmann::json ToJson(const HelloPayload& payload);
Result<HelloPayload> ParseHelloPayload(const nlohmann::json& json);

nlohmann::json ToJson(const HelloAckPayload& payload);
Result<HelloAckPayload> ParseHelloAckPayload(const nlohmann::json& json);

nlohmann::json ToJson(const RequestPayload& payload);
Result<RequestPayload> ParseRequestPayload(const nlohmann::json& json);

nlohmann::json ToJson(const ResponsePayload& payload);
Result<ResponsePayload> ParseResponsePayload(const nlohmann::json& json);

nlohmann::json ToJson(const EventPayload& payload);
Result<EventPayload> ParseEventPayload(const nlohmann::json& json);

}  // namespace neodesk::ipc
