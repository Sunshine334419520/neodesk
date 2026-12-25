#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include "api/video/video_frame.h"
#include "neortc/video.h"

namespace neortc::internal {

class VideoFrameBuffer;

// Converts a NeoRtc frame into a WebRTC video frame for encoding.
// Native frames are wrapped as kNative VideoFrameBuffer and converted lazily
// via ToI420() when a software encoder requests planar data. Optional
// RTP/color-space metadata is copied onto the resulting WebRTC frame (used by
// native decoder output paths).
Result<webrtc::VideoFrame> ToWebRtcVideoFrame(
    const neortc::VideoFrame& frame,
    std::optional<std::uint32_t> rtp_timestamp = std::nullopt,
    std::optional<webrtc::ColorSpace> color_space = std::nullopt);

// Converts a decoded WebRTC video frame into a NeoRtc frame. Native buffers
// produced by NeoRtc are preserved without copying; I420 buffers are wrapped
// without copying; other formats are converted to I420 first.
Result<neortc::VideoFrame> FromWebRtcVideoFrame(const webrtc::VideoFrame& frame);

// Returns the original NeoRtc native buffer when the WebRTC frame was created
// from a NeoRtc native VideoFrame. Returns nullptr for CPU frames and for
// frames produced by WebRTC itself.
std::shared_ptr<const VideoFrameBuffer> GetNeoRtcNativeSource(
    const webrtc::VideoFrame& frame);

}  // namespace neortc::internal
