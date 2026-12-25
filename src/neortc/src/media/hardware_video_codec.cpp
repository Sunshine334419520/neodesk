#include "media/hardware_video_codec.h"

#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "modules/video_coding/codecs/h264/include/h264.h"
#include "modules/video_coding/include/video_error_codes.h"

namespace neortc::internal {
namespace {

class FallbackVideoEncoder final : public webrtc::VideoEncoder {
 public:
  FallbackVideoEncoder(const webrtc::Environment& env,
                       webrtc::SdpVideoFormat format,
                       std::unique_ptr<webrtc::VideoEncoder> hardware)
      : env_(env),
        format_(std::move(format)),
        hardware_(std::move(hardware)) {}

  ~FallbackVideoEncoder() override { Release(); }

  void SetFecControllerOverride(
      webrtc::FecControllerOverride* override) override {
    if (active_) {
      active_->SetFecControllerOverride(override);
    }
  }

  int InitEncode(const webrtc::VideoCodec* codec_settings,
                 const webrtc::VideoEncoder::Settings& settings) override {
    if (active_) {
      active_->Release();
      active_ = nullptr;
    }
    if (!hardware_failed_ && hardware_) {
      const int rc = hardware_->InitEncode(codec_settings, settings);
      if (rc == WEBRTC_VIDEO_CODEC_OK) {
        active_ = hardware_.get();
        if (callback_) {
          active_->RegisterEncodeCompleteCallback(callback_);
        }
        return rc;
      }
      hardware_failed_ = true;
      hardware_->Release();
      hardware_.reset();
    }
    if (!software_) {
      software_ = webrtc::CreateH264Encoder(
          env_, webrtc::H264EncoderSettings::Parse(format_));
    }
    if (!software_) {
      return WEBRTC_VIDEO_CODEC_ERROR;
    }
    const int rc = software_->InitEncode(codec_settings, settings);
    if (rc == WEBRTC_VIDEO_CODEC_OK) {
      active_ = software_.get();
      if (callback_) {
        active_->RegisterEncodeCompleteCallback(callback_);
      }
    }
    return rc;
  }

  int32_t RegisterEncodeCompleteCallback(
      webrtc::EncodedImageCallback* callback) override {
    callback_ = callback;
    if (active_) {
      return active_->RegisterEncodeCompleteCallback(callback);
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    int32_t rc = WEBRTC_VIDEO_CODEC_OK;
    if (active_) {
      rc = active_->Release();
      active_ = nullptr;
    }
    return rc;
  }

  int32_t Encode(
      const webrtc::VideoFrame& frame,
      const std::vector<webrtc::VideoFrameType>* frame_types) override {
    if (!active_) {
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    return active_->Encode(frame, frame_types);
  }

  void SetRates(const RateControlParameters& parameters) override {
    if (active_) {
      active_->SetRates(parameters);
    }
  }

  void SetComplexity(
      std::span<const webrtc::VideoCodecComplexity> complexity_by_spatial_layer,
      ComplexityControlMode complexity_control_mode) override {
    if (active_) {
      active_->SetComplexity(complexity_by_spatial_layer,
                             complexity_control_mode);
    }
  }

  webrtc::VideoEncoder::EncoderInfo GetEncoderInfo() const override {
    if (active_) {
      return active_->GetEncoderInfo();
    }
    if (hardware_ && !hardware_failed_) {
      return hardware_->GetEncoderInfo();
    }
    webrtc::VideoEncoder::EncoderInfo info;
    info.implementation_name = "H264";
    return info;
  }

 private:
  const webrtc::Environment& env_;
  webrtc::SdpVideoFormat format_;
  std::unique_ptr<webrtc::VideoEncoder> hardware_;
  std::unique_ptr<webrtc::VideoEncoder> software_;
  webrtc::VideoEncoder* active_ = nullptr;
  webrtc::EncodedImageCallback* callback_ = nullptr;
  bool hardware_failed_ = false;
};

class FallbackVideoDecoder final : public webrtc::VideoDecoder {
 public:
  FallbackVideoDecoder(std::unique_ptr<webrtc::VideoDecoder> hardware)
      : hardware_(std::move(hardware)) {}

  ~FallbackVideoDecoder() override { Release(); }

  bool Configure(const Settings& settings) override {
    if (active_) {
      active_->Release();
      active_ = nullptr;
    }
    if (!hardware_failed_ && hardware_) {
      if (hardware_->Configure(settings)) {
        active_ = hardware_.get();
        if (callback_) {
          active_->RegisterDecodeCompleteCallback(callback_);
        }
        return true;
      }
      hardware_failed_ = true;
      hardware_->Release();
      hardware_.reset();
    }
    if (!software_) {
      software_ = webrtc::H264Decoder::Create();
    }
    if (!software_ || !software_->Configure(settings)) {
      return false;
    }
    active_ = software_.get();
    if (callback_) {
      active_->RegisterDecodeCompleteCallback(callback_);
    }
    return true;
  }

  int32_t RegisterDecodeCompleteCallback(
      webrtc::DecodedImageCallback* callback) override {
    callback_ = callback;
    if (active_) {
      return active_->RegisterDecodeCompleteCallback(callback);
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Decode(const webrtc::EncodedImage& input_image, bool missing_frames,
                 int64_t render_time_ms) override {
    if (!active_) {
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }
    return active_->Decode(input_image, missing_frames, render_time_ms);
  }

  int32_t Release() override {
    int32_t rc = WEBRTC_VIDEO_CODEC_OK;
    if (active_) {
      rc = active_->Release();
      active_ = nullptr;
    }
    return rc;
  }

  DecoderInfo GetDecoderInfo() const override {
    if (active_) {
      return active_->GetDecoderInfo();
    }
    if (hardware_ && !hardware_failed_) {
      return hardware_->GetDecoderInfo();
    }
    DecoderInfo info;
    info.implementation_name = "H264";
    return info;
  }

  const char* ImplementationName() const override {
    if (active_) {
      return active_->ImplementationName();
    }
    if (hardware_ && !hardware_failed_) {
      return hardware_->ImplementationName();
    }
    return "H264";
  }

 private:
  std::unique_ptr<webrtc::VideoDecoder> hardware_;
  std::unique_ptr<webrtc::VideoDecoder> software_;
  webrtc::VideoDecoder* active_ = nullptr;
  webrtc::DecodedImageCallback* callback_ = nullptr;
  bool hardware_failed_ = false;
};

}  // namespace

std::unique_ptr<webrtc::VideoEncoder> CreateHardwareOrFallbackH264Encoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  auto hardware = CreatePlatformHardwareH264Encoder(env, format, gpu_device);
  return std::make_unique<FallbackVideoEncoder>(env, format,
                                                std::move(hardware));
}

std::unique_ptr<webrtc::VideoDecoder> CreateHardwareOrFallbackH264Decoder(
    const webrtc::Environment& env, const webrtc::SdpVideoFormat& format,
    const neortc::NativeDevice& gpu_device) {
  auto hardware = CreatePlatformHardwareH264Decoder(env, format, gpu_device);
  return std::make_unique<FallbackVideoDecoder>(std::move(hardware));
}

}  // namespace neortc::internal
