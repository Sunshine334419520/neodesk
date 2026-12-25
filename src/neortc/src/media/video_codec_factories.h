#pragma once

#include <memory>

#include "api/video_codecs/video_decoder_factory.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "neortc/types.h"

namespace neortc::internal {

std::unique_ptr<webrtc::VideoEncoderFactory> CreateNeoVideoEncoderFactory(
    const VideoCodecConfig& config, const neortc::NativeDevice& gpu_device);
std::unique_ptr<webrtc::VideoDecoderFactory> CreateNeoVideoDecoderFactory(
    const VideoCodecConfig& config, const neortc::NativeDevice& gpu_device);

}  // namespace neortc::internal
