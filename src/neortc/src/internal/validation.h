#pragma once

#include <string_view>

#include "neortc/data_channel.h"
#include "neortc/error.h"
#include "neortc/signaling.h"
#include "neortc/types.h"

namespace neortc::internal {

// Pure validation helpers shared by the engine implementation.

Result<void> ValidateDataChannelLabel(std::string_view label);
Result<void> ValidateDataChannelOptions(const DataChannelOptions& options);
Result<void> ValidateDataChannelCreation(std::string_view label,
                                         const DataChannelOptions& options);

Result<void> ValidateSdpDescription(const SdpDescription& desc);
Result<void> ValidateIceCandidate(const IceCandidate& candidate);
Result<void> ValidateSessionConfig(const SessionConfig& config);

}  // namespace neortc::internal
