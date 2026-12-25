#pragma once

#include <memory>

#include "api/environment/environment.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_encoder.h"
#include "neortc/types.h"

namespace neortc::internal {

struct HardwareCodecInfo {
  bool encoder_available = false;
  bool decoder_available = false;
};

// Platform hardware H.264 support (Media Foundation on Windows, VideoToolbox
// on macOS). Returning false does not make hardware creation fail: the factory
// wrapper still falls back to the software codec.
HardwareCodecInfo QueryPlatformHardwareH264Info();

std::unique_ptr<webrtc::VideoEncoder> CreatePlatformHardwareH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device);
std::unique_ptr<webrtc::VideoDecoder> CreatePlatformHardwareH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device);

// Wraps the platform hardware codec and automatically falls back to WebRTC's
// software H.264 implementation if hardware initialization/configuration
// fails.
std::unique_ptr<webrtc::VideoEncoder> CreateHardwareOrFallbackH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device);
std::unique_ptr<webrtc::VideoDecoder> CreateHardwareOrFallbackH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device);

}  // namespace neortc::internal
