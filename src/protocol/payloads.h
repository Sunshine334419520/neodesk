#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "protocol/error.h"

namespace neodesk::protocol {

inline constexpr std::string_view kTypeSignalOffer = "signal.offer";
inline constexpr std::string_view kTypeSignalAnswer = "signal.answer";
inline constexpr std::string_view kTypeSignalIce = "signal.ice";
inline constexpr std::string_view kTypeSessionError = "session.error";
inline constexpr std::string_view kTypeSessionJoin = "session.join";
inline constexpr std::string_view kTypeSessionJoined = "session.joined";
inline constexpr std::string_view kTypeSessionPeerJoined = "session.peer_joined";
inline constexpr std::string_view kTypeSessionPeerLeft = "session.peer_left";
inline constexpr std::string_view kTypeSessionLeave = "session.leave";

inline constexpr std::string_view kTypeLeaseRequest = "control.lease.request";
inline constexpr std::string_view kTypeLeaseGrant = "control.lease.grant";
inline constexpr std::string_view kTypeLeaseDeny = "control.lease.deny";
inline constexpr std::string_view kTypeLeaseRenew = "control.lease.renew";
inline constexpr std::string_view kTypeLeaseRelease = "control.lease.release";
inline constexpr std::string_view kTypeLeaseRevoke = "control.lease.revoke";
inline constexpr std::string_view kTypeLeaseState = "control.lease.state";
inline constexpr std::string_view kTypeVideoConfig = "control.video.config";
inline constexpr std::string_view kTypeCursorMode = "control.cursor.mode";
inline constexpr std::string_view kTypeCursorShape = "control.cursor.shape";
inline constexpr std::string_view kTypeCursorState = "control.cursor.state";

struct SignalSdpPayload {
  std::string sdp;
};

struct SignalIcePayload {
  std::string mid;
  int mline_index = -1;
  std::string candidate;
};

struct SessionErrorPayload {
  std::string code;
  std::string message;
};

struct PeerInfoPayload {
  std::string participant;
  std::string role;
  std::vector<std::string> capabilities;
};

struct SessionJoinPayload {
  std::string token;
  std::string role;
  std::vector<std::string> capabilities;
};

struct SessionJoinedPayload {
  std::string session;
  std::string participant;
  std::string role;
  std::vector<PeerInfoPayload> peers;
};

struct SessionPeerLeftPayload {
  std::string participant;
};

struct LeaseGrantPayload {
  std::string holder;
  std::uint64_t epoch = 0;
  std::uint32_t ttl_ms = 0;
};

struct LeaseEpochPayload {
  std::uint64_t epoch = 0;
};

struct LeaseRenewPayload {
  std::uint64_t epoch = 0;
  std::uint32_t ttl_ms = 0;
};

struct LeaseRevokePayload {
  std::uint64_t epoch = 0;
  std::string reason;
};

struct VideoConfigPayload {
  // "auto" (adaptive, default), "1080p", "720p", "480p".
  std::string mode = "auto";
};

struct CursorModePayload {
  // "embedded": cursor is already part of the video frame.
  // "separate": cursor shape/state are sent as independent messages.
  std::string mode = "embedded";
};

struct CursorShapePayload {
  std::uint64_t id = 0;
  int width = 0;
  int height = 0;
  int hotspot_x = 0;
  int hotspot_y = 0;
  // BGRA8 straight-alpha bitmap, width * height * 4 bytes.
  std::vector<std::uint8_t> bgra;
};

struct CursorStatePayload {
  // x/y are the top-left of the cursor bitmap in display-local pixels.
  bool visible = false;
  int x = 0;
  int y = 0;
  int display_width = 0;
  int display_height = 0;
  std::uint64_t shape_id = 0;
};

// Base64 helpers shared by cursor shape payloads and tests.
std::string EncodeBase64(std::span<const std::uint8_t> data);
Result<std::vector<std::uint8_t>> DecodeBase64(std::string_view text);

nlohmann::json ToJson(const SignalSdpPayload& payload);
Result<SignalSdpPayload> ParseSignalSdpPayload(const nlohmann::json& json);

nlohmann::json ToJson(const SignalIcePayload& payload);
Result<SignalIcePayload> ParseSignalIcePayload(const nlohmann::json& json);

nlohmann::json ToJson(const SessionErrorPayload& payload);
Result<SessionErrorPayload> ParseSessionErrorPayload(const nlohmann::json& json);

nlohmann::json ToJson(const PeerInfoPayload& payload);
Result<PeerInfoPayload> ParsePeerInfoPayload(const nlohmann::json& json);

nlohmann::json ToJson(const SessionJoinPayload& payload);
Result<SessionJoinPayload> ParseSessionJoinPayload(const nlohmann::json& json);

nlohmann::json ToJson(const SessionJoinedPayload& payload);
Result<SessionJoinedPayload> ParseSessionJoinedPayload(const nlohmann::json& json);

nlohmann::json ToJson(const SessionPeerLeftPayload& payload);
Result<SessionPeerLeftPayload> ParseSessionPeerLeftPayload(
    const nlohmann::json& json);

nlohmann::json ToJson(const LeaseGrantPayload& payload);
Result<LeaseGrantPayload> ParseLeaseGrantPayload(const nlohmann::json& json);

nlohmann::json ToJson(const LeaseEpochPayload& payload);
Result<LeaseEpochPayload> ParseLeaseEpochPayload(const nlohmann::json& json);

nlohmann::json ToJson(const LeaseRenewPayload& payload);
Result<LeaseRenewPayload> ParseLeaseRenewPayload(const nlohmann::json& json);

nlohmann::json ToJson(const LeaseRevokePayload& payload);
Result<LeaseRevokePayload> ParseLeaseRevokePayload(const nlohmann::json& json);

nlohmann::json ToJson(const VideoConfigPayload& payload);
Result<VideoConfigPayload> ParseVideoConfigPayload(const nlohmann::json& json);

nlohmann::json ToJson(const CursorModePayload& payload);
Result<CursorModePayload> ParseCursorModePayload(const nlohmann::json& json);

nlohmann::json ToJson(const CursorShapePayload& payload);
Result<CursorShapePayload> ParseCursorShapePayload(const nlohmann::json& json);

nlohmann::json ToJson(const CursorStatePayload& payload);
Result<CursorStatePayload> ParseCursorStatePayload(const nlohmann::json& json);

}  // namespace neodesk::protocol
