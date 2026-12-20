#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "ipc/channel.h"
#include "ipc/error.h"
#include "ipc/messages.h"

namespace neodesk::ipc {

struct ServerHandshakeConfig {
  std::string server_name = "hostd";
  std::string expected_token;
  int protocol_version = kIpcProtocolVersion;
  std::chrono::milliseconds timeout{5000};
};

struct ClientHandshakeConfig {
  std::string client_name = "neodesk-ui";
  std::uint64_t pid = 0;
  std::string token;
  int protocol_version = kIpcProtocolVersion;
  std::chrono::milliseconds timeout{5000};
};

struct ServerHandshakeResult {
  std::string client_name;
  std::uint64_t pid = 0;
};

// Blocking handshake helpers. Both sides must use the same protocol_version
// and token. On success timeouts are reset to 0 (blocking).
Result<ServerHandshakeResult> PerformServerHandshake(
    Channel& channel, const ServerHandshakeConfig& config);

Result<void> PerformClientHandshake(Channel& channel,
                                    const ClientHandshakeConfig& config);

}  // namespace neodesk::ipc
