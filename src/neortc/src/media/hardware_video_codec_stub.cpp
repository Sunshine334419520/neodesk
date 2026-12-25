#include "media/hardware_video_codec.h"

namespace neortc::internal {

HardwareCodecInfo QueryPlatformHardwareH264Info() { return {}; }

std::unique_ptr<webrtc::VideoEncoder> CreatePlatformHardwareH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)env;
  (void)format;
  (void)gpu_device;
  return nullptr;
}

std::unique_ptr<webrtc::VideoDecoder> CreatePlatformHardwareH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  (void)env;
  (void)format;
  (void)gpu_device;
  return nullptr;
}

}  // namespace neortc::internal
