#pragma once

#include <cstdint>
#include <optional>

#include "neortc/types.h"

namespace neortc {

struct VideoSenderStats {
  uint64_t bytes_sent = 0;
  double bitrate_kbps = 0.0;
  double fps = 0.0;
  uint32_t frames_encoded = 0;
  uint32_t key_frames_encoded = 0;
};

struct VideoReceiverStats {
  uint64_t bytes_received = 0;
  double bitrate_kbps = 0.0;
  double fps = 0.0;
  uint32_t frames_decoded = 0;
  uint32_t frames_dropped = 0;
};

struct Stats {
  SessionState state = SessionState::Created;
  std::optional<VideoSenderStats> video_sender;
  std::optional<VideoReceiverStats> video_receiver;
};

}  // namespace neortc
