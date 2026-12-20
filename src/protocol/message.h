#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "protocol/error.h"

namespace neodesk::protocol {

inline constexpr int kProtocolVersion = 1;
inline constexpr std::size_t kMaxJsonMessageBytes = 256 * 1024;

// Unified JSON envelope used for signaling WS and the control DataChannel.
struct Envelope {
  int version = kProtocolVersion;
  std::string type;
  std::string id;
  std::string session;
  std::string from;
  std::string to;
  std::uint64_t seq = 0;
  nlohmann::json payload = nlohmann::json::object();
};

Result<Envelope> DecodeEnvelope(std::string_view json);
std::string EncodeEnvelope(const Envelope& envelope);

}  // namespace neodesk::protocol
