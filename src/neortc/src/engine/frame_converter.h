#pragma once

#include "api/video/video_frame.h"
#include "neortc/video.h"

namespace neortc::internal {

// Converts a NeoRtc frame into a WebRTC video frame for encoding.
// Native frames are wrapped as kNative VideoFrameBuffer and converted lazily
// via ToI420() when a software encoder requests planar data.
Result<webrtc::VideoFrame> ToWebRtcVideoFrame(const neortc::VideoFrame& frame);

// Converts a decoded WebRTC video frame into a NeoRtc frame. I420 buffers are
// wrapped without copying; other formats are converted to I420 first.
Result<neortc::VideoFrame> FromWebRtcVideoFrame(const webrtc::VideoFrame& frame);

}  // namespace neortc::internal
