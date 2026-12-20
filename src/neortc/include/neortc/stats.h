#pragma once

#include <cstdint>
#include <optional>

#include "neortc/types.h"

namespace neortc {

struct VideoSenderStats {
  uint64_t bytes_sent = 0;
  uint64_t packets_sent = 0;
  uint64_t retransmitted_packets_sent = 0;
  double bitrate_kbps = 0.0;
  double target_bitrate_kbps = 0.0;
  double available_send_bitrate_kbps = 0.0;
  double rtt_ms = 0.0;
  double packet_loss_percent = 0.0;
  double fps = 0.0;
  double total_encode_time_ms = 0.0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t frames_encoded = 0;
  uint32_t key_frames_encoded = 0;
  uint32_t nack_count = 0;
  uint32_t pli_count = 0;
};

struct VideoReceiverStats {
  uint64_t bytes_received = 0;
  uint64_t packets_received = 0;
  double bitrate_kbps = 0.0;
  double fps = 0.0;
  double jitter_ms = 0.0;
  double packet_loss_percent = 0.0;
  double rtt_ms = 0.0;
  double total_decode_time_ms = 0.0;
  double jitter_buffer_delay_ms = 0.0;
  uint32_t frame_width = 0;
  uint32_t frame_height = 0;
  uint32_t packets_lost = 0;
  uint32_t frames_decoded = 0;
  uint32_t frames_dropped = 0;
  uint32_t key_frames_decoded = 0;
  uint32_t nack_count = 0;
  uint32_t pli_count = 0;
};

struct Stats {
  SessionState state = SessionState::Created;
  std::optional<VideoSenderStats> video_sender;
  std::optional<VideoReceiverStats> video_receiver;
};

}  // namespace neortc
