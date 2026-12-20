#include "protocol/payloads.h"

#include <limits>
#include <string>
#include <utility>

namespace neodesk::protocol {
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

bool ReadRequiredUint64(const nlohmann::json& object, const char* key,
                        std::uint64_t& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return false;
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

bool ReadRequiredUint32(const nlohmann::json& object, const char* key,
                        std::uint32_t& out) {
  std::uint64_t value = 0;
  if (!ReadRequiredUint64(object, key, value) ||
      value > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  out = static_cast<std::uint32_t>(value);
  return true;
}

bool ReadOptionalInt(const nlohmann::json& object, const char* key, int& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return true;
  }
  if (!it->is_number_integer()) {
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

bool ReadStringArray(const nlohmann::json& object, const char* key,
                     std::vector<std::string>& out) {
  auto it = object.find(key);
  if (it == object.end()) {
    return true;
  }
  if (!it->is_array()) {
    return false;
  }
  out.clear();
  for (const auto& item : *it) {
    if (!item.is_string()) {
      return false;
    }
    out.push_back(item.get<std::string>());
  }
  return true;
}

Result<nlohmann::json> RequireObject(const nlohmann::json& json) {
  if (!json.is_object()) {
    return InvalidMessage("payload must be a JSON object");
  }
  return json;
}

}  // namespace

nlohmann::json ToJson(const SignalSdpPayload& payload) {
  return nlohmann::json{{"sdp", payload.sdp}};
}

Result<SignalSdpPayload> ParseSignalSdpPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SignalSdpPayload payload;
  if (!ReadRequiredString(json, "sdp", payload.sdp) || payload.sdp.empty()) {
    return InvalidMessage("'sdp' must be a non-empty string");
  }
  return payload;
}

nlohmann::json ToJson(const SignalIcePayload& payload) {
  return nlohmann::json{{"mid", payload.mid},
                        {"mline_index", payload.mline_index},
                        {"candidate", payload.candidate}};
}

Result<SignalIcePayload> ParseSignalIcePayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SignalIcePayload payload;
  if (!ReadOptionalString(json, "mid", payload.mid) ||
      !ReadOptionalInt(json, "mline_index", payload.mline_index) ||
      !ReadRequiredString(json, "candidate", payload.candidate) ||
      payload.candidate.empty() || payload.mline_index < -1) {
    return InvalidMessage("invalid ICE payload");
  }
  return payload;
}

nlohmann::json ToJson(const SessionErrorPayload& payload) {
  return nlohmann::json{{"code", payload.code}, {"message", payload.message}};
}

Result<SessionErrorPayload> ParseSessionErrorPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SessionErrorPayload payload;
  if (!ReadRequiredString(json, "code", payload.code) || payload.code.empty() ||
      !ReadRequiredString(json, "message", payload.message)) {
    return InvalidMessage("invalid session error payload");
  }
  return payload;
}

nlohmann::json ToJson(const PeerInfoPayload& payload) {
  return nlohmann::json{{"participant", payload.participant},
                        {"role", payload.role},
                        {"capabilities", payload.capabilities}};
}

Result<PeerInfoPayload> ParsePeerInfoPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  PeerInfoPayload payload;
  if (!ReadRequiredString(json, "participant", payload.participant) ||
      payload.participant.empty() ||
      !ReadRequiredString(json, "role", payload.role) || payload.role.empty() ||
      !ReadStringArray(json, "capabilities", payload.capabilities)) {
    return InvalidMessage("invalid peer info payload");
  }
  return payload;
}

nlohmann::json ToJson(const SessionJoinPayload& payload) {
  return nlohmann::json{{"token", payload.token},
                        {"role", payload.role},
                        {"capabilities", payload.capabilities}};
}

Result<SessionJoinPayload> ParseSessionJoinPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SessionJoinPayload payload;
  if (!ReadRequiredString(json, "token", payload.token) ||
      payload.token.empty() || !ReadRequiredString(json, "role", payload.role) ||
      payload.role.empty() ||
      !ReadStringArray(json, "capabilities", payload.capabilities)) {
    return InvalidMessage("invalid session.join payload");
  }
  return payload;
}

nlohmann::json ToJson(const SessionJoinedPayload& payload) {
  nlohmann::json peers = nlohmann::json::array();
  for (const auto& peer : payload.peers) {
    peers.push_back(ToJson(peer));
  }
  return nlohmann::json{{"session", payload.session},
                        {"participant", payload.participant},
                        {"role", payload.role},
                        {"peers", std::move(peers)}};
}

Result<SessionJoinedPayload> ParseSessionJoinedPayload(
    const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SessionJoinedPayload payload;
  if (!ReadRequiredString(json, "session", payload.session) ||
      payload.session.empty() ||
      !ReadRequiredString(json, "participant", payload.participant) ||
      payload.participant.empty() ||
      !ReadRequiredString(json, "role", payload.role) || payload.role.empty()) {
    return InvalidMessage("invalid session.joined payload");
  }
  auto peers = json.find("peers");
  if (peers != json.end()) {
    if (!peers->is_array()) {
      return InvalidMessage("'peers' must be an array");
    }
    for (const auto& item : *peers) {
      auto parsed = ParsePeerInfoPayload(item);
      if (!parsed) {
        return parsed.error();
      }
      payload.peers.push_back(std::move(*parsed));
    }
  }
  return payload;
}

nlohmann::json ToJson(const SessionPeerLeftPayload& payload) {
  return nlohmann::json{{"participant", payload.participant}};
}

Result<SessionPeerLeftPayload> ParseSessionPeerLeftPayload(
    const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  SessionPeerLeftPayload payload;
  if (!ReadRequiredString(json, "participant", payload.participant) ||
      payload.participant.empty()) {
    return InvalidMessage("invalid session.peer_left payload");
  }
  return payload;
}

nlohmann::json ToJson(const LeaseGrantPayload& payload) {
  return nlohmann::json{{"holder", payload.holder},
                        {"epoch", payload.epoch},
                        {"ttl_ms", payload.ttl_ms}};
}

Result<LeaseGrantPayload> ParseLeaseGrantPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  LeaseGrantPayload payload;
  if (!ReadRequiredString(json, "holder", payload.holder) ||
      payload.holder.empty() ||
      !ReadRequiredUint64(json, "epoch", payload.epoch) ||
      !ReadRequiredUint32(json, "ttl_ms", payload.ttl_ms) ||
      payload.ttl_ms == 0) {
    return InvalidMessage("invalid lease grant payload");
  }
  return payload;
}

nlohmann::json ToJson(const LeaseEpochPayload& payload) {
  return nlohmann::json{{"epoch", payload.epoch}};
}

Result<LeaseEpochPayload> ParseLeaseEpochPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  LeaseEpochPayload payload;
  if (!ReadRequiredUint64(json, "epoch", payload.epoch)) {
    return InvalidMessage("invalid lease epoch payload");
  }
  return payload;
}

nlohmann::json ToJson(const LeaseRenewPayload& payload) {
  return nlohmann::json{{"epoch", payload.epoch}, {"ttl_ms", payload.ttl_ms}};
}

Result<LeaseRenewPayload> ParseLeaseRenewPayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  LeaseRenewPayload payload;
  if (!ReadRequiredUint64(json, "epoch", payload.epoch) ||
      !ReadRequiredUint32(json, "ttl_ms", payload.ttl_ms) ||
      payload.ttl_ms == 0) {
    return InvalidMessage("invalid lease renew payload");
  }
  return payload;
}

nlohmann::json ToJson(const LeaseRevokePayload& payload) {
  return nlohmann::json{{"epoch", payload.epoch}, {"reason", payload.reason}};
}

Result<LeaseRevokePayload> ParseLeaseRevokePayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  LeaseRevokePayload payload;
  if (!ReadRequiredUint64(json, "epoch", payload.epoch) ||
      !ReadRequiredString(json, "reason", payload.reason) ||
      payload.reason.empty()) {
    return InvalidMessage("invalid lease revoke payload");
  }
  return payload;
}

nlohmann::json ToJson(const VideoConfigPayload& payload) {
  return nlohmann::json{{"mode", payload.mode}};
}

Result<VideoConfigPayload> ParseVideoConfigPayload(
    const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  VideoConfigPayload payload;
  if (!ReadRequiredString(json, "mode", payload.mode) ||
      (payload.mode != "auto" && payload.mode != "1080p" &&
       payload.mode != "720p" && payload.mode != "480p")) {
    return InvalidMessage("invalid video config payload");
  }
  return payload;
}

}  // namespace neodesk::protocol
