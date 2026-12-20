#include "protocol/message.h"

#include <utility>

namespace neodesk::protocol {
namespace {

Error InvalidMessage(std::string message) {
  return Error{ErrorCode::InvalidMessage, std::move(message)};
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

}  // namespace

Result<Envelope> DecodeEnvelope(std::string_view json_text) {
  if (json_text.size() > kMaxJsonMessageBytes) {
    return InvalidMessage("message exceeds size limit");
  }
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(json_text.begin(), json_text.end());
  } catch (const nlohmann::json::exception& error) {
    return InvalidMessage(std::string("invalid JSON: ") + error.what());
  }
  if (!root.is_object()) {
    return InvalidMessage("envelope must be a JSON object");
  }

  Envelope envelope;
  auto version_it = root.find("v");
  if (version_it == root.end() || !version_it->is_number_integer()) {
    return InvalidMessage("missing or invalid 'v' field");
  }
  const auto version_value = version_it->get<std::int64_t>();
  if (version_value != kProtocolVersion) {
    return Error{ErrorCode::UnsupportedVersion,
                 "unsupported protocol version"};
  }
  envelope.version = static_cast<int>(version_value);

  auto type_it = root.find("type");
  if (type_it == root.end() || !type_it->is_string() ||
      type_it->get<std::string>().empty()) {
    return InvalidMessage("missing or invalid 'type' field");
  }
  envelope.type = type_it->get<std::string>();

  if (!ReadOptionalString(root, "id", envelope.id) ||
      !ReadOptionalString(root, "session", envelope.session) ||
      !ReadOptionalString(root, "from", envelope.from) ||
      !ReadOptionalString(root, "to", envelope.to) ||
      !ReadOptionalUint64(root, "seq", envelope.seq)) {
    return InvalidMessage("invalid envelope field type");
  }

  auto payload_it = root.find("payload");
  if (payload_it != root.end()) {
    if (!payload_it->is_object()) {
      return InvalidMessage("'payload' must be a JSON object");
    }
    envelope.payload = *payload_it;
  } else {
    envelope.payload = nlohmann::json::object();
  }
  return envelope;
}

std::string EncodeEnvelope(const Envelope& envelope) {
  nlohmann::json root = nlohmann::json::object();
  root["v"] = envelope.version;
  root["type"] = envelope.type;
  if (!envelope.id.empty()) {
    root["id"] = envelope.id;
  }
  if (!envelope.session.empty()) {
    root["session"] = envelope.session;
  }
  if (!envelope.from.empty()) {
    root["from"] = envelope.from;
  }
  if (!envelope.to.empty()) {
    root["to"] = envelope.to;
  }
  if (envelope.seq != 0) {
    root["seq"] = envelope.seq;
  }
  root["payload"] =
      envelope.payload.is_object() ? envelope.payload : nlohmann::json::object();
  return root.dump();
}

}  // namespace neodesk::protocol
