#include "media/video_codec_factories.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "api/environment/environment.h"
#include "api/video/resolution.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_open_h264_adapter.h"
#include "api/video_codecs/video_encoder_factory_template.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_encoder_factory_template_open_h264_adapter.h"
#include "media/base/media_constants.h"
#include "media/hardware_video_codec.h"

namespace neortc::internal {
namespace {

using SoftwareEncoderFactory = webrtc::VideoEncoderFactoryTemplate<
    webrtc::OpenH264EncoderTemplateAdapter,
    webrtc::LibvpxVp8EncoderTemplateAdapter,
    webrtc::LibvpxVp9EncoderTemplateAdapter>;

using SoftwareDecoderFactory = webrtc::VideoDecoderFactoryTemplate<
    webrtc::OpenH264DecoderTemplateAdapter,
    webrtc::LibvpxVp8DecoderTemplateAdapter,
    webrtc::LibvpxVp9DecoderTemplateAdapter>;

class NeoVideoEncoderFactory final : public webrtc::VideoEncoderFactory {
 public:
  NeoVideoEncoderFactory(bool prefer_hardware_h264,
                         neortc::NativeDevice gpu_device)
      : software_(std::make_unique<SoftwareEncoderFactory>()),
        prefer_hardware_h264_(prefer_hardware_h264),
        gpu_device_(std::move(gpu_device)) {}

  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
    return software_->GetSupportedFormats();
  }

  std::unique_ptr<webrtc::VideoEncoder> Create(
      const webrtc::Environment& env,
      const webrtc::SdpVideoFormat& format) override {
    if (prefer_hardware_h264_ &&
        format.name == webrtc::kH264CodecName) {
      auto encoder =
          CreateHardwareOrFallbackH264Encoder(env, format, gpu_device_);
      if (encoder) {
        return encoder;
      }
    }
    return software_->Create(env, format);
  }

  CodecSupport QueryCodecSupport(
      const webrtc::SdpVideoFormat& format,
      std::optional<std::string> scalability_mode,
      std::optional<webrtc::Resolution> resolution) const override {
    return software_->QueryCodecSupport(format, std::move(scalability_mode),
                                        resolution);
  }

 private:
  std::unique_ptr<SoftwareEncoderFactory> software_;
  const bool prefer_hardware_h264_ = true;
  neortc::NativeDevice gpu_device_;
};

class NeoVideoDecoderFactory final : public webrtc::VideoDecoderFactory {
 public:
  NeoVideoDecoderFactory(bool prefer_hardware_h264,
                         neortc::NativeDevice gpu_device)
      : software_(std::make_unique<SoftwareDecoderFactory>()),
        prefer_hardware_h264_(prefer_hardware_h264),
        gpu_device_(std::move(gpu_device)) {}

  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
    return software_->GetSupportedFormats();
  }

  std::unique_ptr<webrtc::VideoDecoder> Create(
      const webrtc::Environment& env,
      const webrtc::SdpVideoFormat& format) override {
    if (prefer_hardware_h264_ &&
        format.name == webrtc::kH264CodecName) {
      auto decoder =
          CreateHardwareOrFallbackH264Decoder(env, format, gpu_device_);
      if (decoder) {
        return decoder;
      }
    }
    return software_->Create(env, format);
  }

 private:
  std::unique_ptr<SoftwareDecoderFactory> software_;
  const bool prefer_hardware_h264_ = true;
  neortc::NativeDevice gpu_device_;
};

}  // namespace

std::unique_ptr<webrtc::VideoEncoderFactory> CreateNeoVideoEncoderFactory(
    const VideoCodecConfig& config, const neortc::NativeDevice& gpu_device) {
  return std::make_unique<NeoVideoEncoderFactory>(config.hardware_encoder,
                                                  gpu_device);
}

std::unique_ptr<webrtc::VideoDecoderFactory> CreateNeoVideoDecoderFactory(
    const VideoCodecConfig& config, const neortc::NativeDevice& gpu_device) {
  return std::make_unique<NeoVideoDecoderFactory>(config.hardware_decoder,
                                                  gpu_device);
}

}  // namespace neortc::internal
