#include "ipc/handshake.h"

#include <string>
#include <utility>

namespace neodesk::ipc {
namespace {

bool ConstantTimeEquals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(
        static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]));
  }
  return diff == 0;
}

protocol::Envelope MakeEnvelope(std::string_view type,
                                const nlohmann::json& payload) {
  protocol::Envelope envelope;
  envelope.type = std::string(type);
  envelope.payload = payload;
  return envelope;
}

void SendReject(Channel& channel, const ServerHandshakeConfig& config,
                const std::string& error_code, const std::string& message) {
  HelloAckPayload ack;
  ack.protocol_version = config.protocol_version;
  ack.server = config.server_name;
  ack.accepted = false;
  ack.error_code = error_code;
  ack.error_message = message;
  (void)channel.Send(MakeEnvelope(kTypeHelloAck, ToJson(ack)));
}

Result<void> SetHandshakeTimeouts(Channel& channel,
                                  std::chrono::milliseconds timeout) {
  if (timeout.count() > 0) {
    return channel.SetTimeouts(timeout, timeout);
  }
  return {};
}

Result<void> ResetTimeouts(Channel& channel) {
  return channel.SetTimeouts(std::chrono::milliseconds{0},
                             std::chrono::milliseconds{0});
}

}  // namespace

Result<ServerHandshakeResult> PerformServerHandshake(
    Channel& channel, const ServerHandshakeConfig& config) {
  if (auto result = SetHandshakeTimeouts(channel, config.timeout); !result) {
    return result.error();
  }
  auto received = channel.Receive();
  if (!received) {
    return received.error();
  }
  if (received->type != kTypeHello) {
    return Error{ErrorCode::InvalidMessage, "expected ipc.hello message"};
  }
  auto hello = ParseHelloPayload(received->payload);
  if (!hello) {
    return hello.error();
  }
  if (hello->protocol_version != config.protocol_version) {
    SendReject(channel, config, "unsupported_version",
               "protocol version mismatch");
    return Error{ErrorCode::UnsupportedVersion, "protocol version mismatch"};
  }
  if (!ConstantTimeEquals(hello->token, config.expected_token)) {
    SendReject(channel, config, "auth_failed", "invalid local IPC token");
    return Error{ErrorCode::AuthenticationFailed, "invalid local IPC token"};
  }

  HelloAckPayload ack;
  ack.protocol_version = config.protocol_version;
  ack.server = config.server_name;
  ack.accepted = true;
  auto send = channel.Send(MakeEnvelope(kTypeHelloAck, ToJson(ack)));
  if (!send) {
    return send.error();
  }
  if (auto result = ResetTimeouts(channel); !result) {
    return result.error();
  }
  ServerHandshakeResult result;
  result.client_name = hello->client;
  result.pid = hello->pid;
  return result;
}

Result<void> PerformClientHandshake(Channel& channel,
                                    const ClientHandshakeConfig& config) {
  if (auto result = SetHandshakeTimeouts(channel, config.timeout); !result) {
    return result.error();
  }
  HelloPayload hello;
  hello.protocol_version = config.protocol_version;
  hello.client = config.client_name;
  hello.pid = config.pid;
  hello.token = config.token;
  auto send = channel.Send(MakeEnvelope(kTypeHello, ToJson(hello)));
  if (!send) {
    return send.error();
  }
  auto received = channel.Receive();
  if (!received) {
    return received.error();
  }
  if (received->type != kTypeHelloAck) {
    return Error{ErrorCode::InvalidMessage, "expected ipc.hello_ack message"};
  }
  auto ack = ParseHelloAckPayload(received->payload);
  if (!ack) {
    return ack.error();
  }
  if (ack->protocol_version != config.protocol_version) {
    return Error{ErrorCode::UnsupportedVersion, "protocol version mismatch"};
  }
  if (!ack->accepted) {
    if (ack->error_code == "auth_failed") {
      return Error{ErrorCode::AuthenticationFailed, ack->error_message};
    }
    if (ack->error_code == "unsupported_version") {
      return Error{ErrorCode::UnsupportedVersion, ack->error_message};
    }
    return Error{ErrorCode::InvalidMessage,
                 ack->error_message.empty() ? ack->error_code
                                            : ack->error_message};
  }
  if (auto result = ResetTimeouts(channel); !result) {
    return result.error();
  }
  return {};
}

}  // namespace neodesk::ipc
