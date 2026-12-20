#include "internal/validation.h"

#include <string>
#include <utility>

namespace neortc::internal {

namespace {

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

}  // namespace

Result<void> ValidateDataChannelLabel(std::string_view label) {
  if (label.empty()) {
    return InvalidArgument("data channel label must not be empty");
  }
  // SCTP DCEP limitation: the label is carried as a 16-bit length field.
  if (label.size() > 65535) {
    return InvalidArgument("data channel label exceeds 65535 bytes");
  }
  return {};
}

Result<void> ValidateDataChannelOptions(const DataChannelOptions& options) {
  if (options.max_retransmits.has_value() &&
      options.max_packet_life_time.has_value()) {
    return InvalidArgument(
        "max_retransmits and max_packet_life_time cannot both be set");
  }
  if (options.max_retransmits.has_value() && *options.max_retransmits < 0) {
    return InvalidArgument("max_retransmits must be >= 0");
  }
  if (options.max_packet_life_time.has_value() &&
      *options.max_packet_life_time < 0) {
    return InvalidArgument("max_packet_life_time must be >= 0");
  }
  return {};
}

Result<void> ValidateDataChannelCreation(std::string_view label,
                                         const DataChannelOptions& options) {
  if (auto result = ValidateDataChannelLabel(label); !result) {
    return result;
  }
  return ValidateDataChannelOptions(options);
}

Result<void> ValidateSdpDescription(const SdpDescription& desc) {
  if (desc.sdp.empty()) {
    return InvalidArgument("SDP description must not be empty");
  }
  return {};
}

Result<void> ValidateIceCandidate(const IceCandidate& candidate) {
  if (candidate.candidate.empty()) {
    return InvalidArgument("ICE candidate must not be empty");
  }
  return {};
}

Result<void> ValidateSessionConfig(const SessionConfig& config) {
  switch (config.profile) {
    case Profile::Conference:
    case Profile::RemoteDesktop:
      break;
    default:
      return InvalidArgument("unknown profile");
  }
  for (const auto& server : config.ice.servers) {
    if (server.uri.empty()) {
      return InvalidArgument("ICE server uri must not be empty");
    }
  }
  return {};
}

}  // namespace neortc::internal
