#include "protocol/payloads.h"

#include <array>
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

bool ReadRequiredBool(const nlohmann::json& object, const char* key, bool& out) {
  auto it = object.find(key);
  if (it == object.end() || !it->is_boolean()) {
    return false;
  }
  out = it->get<bool>();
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


namespace {

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int Base64Value(char ch) {
  if (ch >= 'A' && ch <= 'Z') return ch - 'A';
  if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
  if (ch >= '0' && ch <= '9') return ch - '0' + 52;
  if (ch == '+') return 62;
  if (ch == '/') return 63;
  return -1;
}

}  // namespace

std::string EncodeBase64(std::span<const std::uint8_t> data) {
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= data.size()) {
    const std::uint32_t value = (static_cast<std::uint32_t>(data[i]) << 16) |
                                (static_cast<std::uint32_t>(data[i + 1]) << 8) |
                                static_cast<std::uint32_t>(data[i + 2]);
    out.push_back(kBase64Alphabet[(value >> 18) & 0x3F]);
    out.push_back(kBase64Alphabet[(value >> 12) & 0x3F]);
    out.push_back(kBase64Alphabet[(value >> 6) & 0x3F]);
    out.push_back(kBase64Alphabet[value & 0x3F]);
    i += 3;
  }
  const size_t remaining = data.size() - i;
  if (remaining == 1) {
    const std::uint32_t value = static_cast<std::uint32_t>(data[i]) << 16;
    out.push_back(kBase64Alphabet[(value >> 18) & 0x3F]);
    out.push_back(kBase64Alphabet[(value >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (remaining == 2) {
    const std::uint32_t value = (static_cast<std::uint32_t>(data[i]) << 16) |
                                (static_cast<std::uint32_t>(data[i + 1]) << 8);
    out.push_back(kBase64Alphabet[(value >> 18) & 0x3F]);
    out.push_back(kBase64Alphabet[(value >> 12) & 0x3F]);
    out.push_back(kBase64Alphabet[(value >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

Result<std::vector<std::uint8_t>> DecodeBase64(std::string_view text) {
  if (text.size() % 4 != 0) {
    return InvalidMessage("base64 length must be a multiple of 4");
  }
  std::vector<std::uint8_t> out;
  out.reserve((text.size() / 4) * 3);
  for (size_t i = 0; i < text.size(); i += 4) {
    const int a = Base64Value(text[i]);
    const int b = Base64Value(text[i + 1]);
    const char c = text[i + 2];
    const char d = text[i + 3];
    if (a < 0 || b < 0) {
      return InvalidMessage("invalid base64 character");
    }
    int cval = 0;
    int dval = 0;
    bool pad_c = false;
    bool pad_d = false;
    if (c == '=') {
      if (d != '=' || i + 4 != text.size()) {
        return InvalidMessage("invalid base64 padding");
      }
      pad_c = true;
      pad_d = true;
    } else {
      cval = Base64Value(c);
      if (cval < 0) {
        return InvalidMessage("invalid base64 character");
      }
      if (d == '=') {
        if (i + 4 != text.size()) {
          return InvalidMessage("invalid base64 padding");
        }
        pad_d = true;
      } else {
        dval = Base64Value(d);
        if (dval < 0) {
          return InvalidMessage("invalid base64 character");
        }
      }
    }
    const std::uint32_t value =
        (static_cast<std::uint32_t>(a) << 18) |
        (static_cast<std::uint32_t>(b) << 12) |
        (static_cast<std::uint32_t>(cval) << 6) |
        static_cast<std::uint32_t>(dval);
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFF));
    if (!pad_c) {
      out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
    }
    if (!pad_d) {
      out.push_back(static_cast<std::uint8_t>(value & 0xFF));
    }
  }
  return out;
}

nlohmann::json ToJson(const CursorModePayload& payload) {
  return nlohmann::json{{"mode", payload.mode}};
}

Result<CursorModePayload> ParseCursorModePayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  CursorModePayload payload;
  if (!ReadRequiredString(json, "mode", payload.mode) ||
      (payload.mode != "embedded" && payload.mode != "separate")) {
    return InvalidMessage("cursor mode must be 'embedded' or 'separate'");
  }
  return payload;
}

nlohmann::json ToJson(const CursorShapePayload& payload) {
  return nlohmann::json{
      {"id", payload.id},
      {"width", payload.width},
      {"height", payload.height},
      {"hotspot_x", payload.hotspot_x},
      {"hotspot_y", payload.hotspot_y},
      {"bgra_b64", EncodeBase64(payload.bgra)}};
}

Result<CursorShapePayload> ParseCursorShapePayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  CursorShapePayload payload;
  std::uint64_t id = 0;
  int width = 0;
  int height = 0;
  int hotspot_x = 0;
  int hotspot_y = 0;
  if (!ReadRequiredUint64(json, "id", id) || id == 0 ||
      !ReadRequiredInt(json, "width", width) ||
      !ReadRequiredInt(json, "height", height) ||
      !ReadRequiredInt(json, "hotspot_x", hotspot_x) ||
      !ReadRequiredInt(json, "hotspot_y", hotspot_y)) {
    return InvalidMessage("invalid cursor shape payload");
  }
  if (width <= 0 || height <= 0 || width > 128 || height > 128 ||
      hotspot_x < 0 || hotspot_x > width || hotspot_y < 0 ||
      hotspot_y > height) {
    return InvalidMessage("cursor shape dimensions or hotspot out of range");
  }
  std::string encoded;
  if (!ReadRequiredString(json, "bgra_b64", encoded)) {
    return InvalidMessage("missing cursor bitmap data");
  }
  auto decoded = DecodeBase64(encoded);
  if (!decoded) {
    return decoded.error();
  }
  if (decoded->size() != static_cast<size_t>(width) * height * 4) {
    return InvalidMessage("cursor bitmap size mismatch");
  }
  payload.id = id;
  payload.width = width;
  payload.height = height;
  payload.hotspot_x = hotspot_x;
  payload.hotspot_y = hotspot_y;
  payload.bgra = std::move(*decoded);
  return payload;
}

nlohmann::json ToJson(const CursorStatePayload& payload) {
  return nlohmann::json{
      {"visible", payload.visible},
      {"x", payload.x},
      {"y", payload.y},
      {"display_width", payload.display_width},
      {"display_height", payload.display_height},
      {"shape_id", payload.shape_id}};
}

Result<CursorStatePayload> ParseCursorStatePayload(const nlohmann::json& json) {
  if (auto object = RequireObject(json); !object) {
    return object.error();
  }
  CursorStatePayload payload;
  if (!ReadRequiredBool(json, "visible", payload.visible) ||
      !ReadRequiredInt(json, "x", payload.x) ||
      !ReadRequiredInt(json, "y", payload.y) ||
      !ReadRequiredInt(json, "display_width", payload.display_width) ||
      !ReadRequiredInt(json, "display_height", payload.display_height) ||
      !ReadRequiredUint64(json, "shape_id", payload.shape_id)) {
    return InvalidMessage("invalid cursor state payload");
  }
  if (payload.display_width <= 0 || payload.display_height <= 0) {
    return InvalidMessage("invalid cursor display dimensions");
  }
  return payload;
}
}  // namespace neodesk::protocol
