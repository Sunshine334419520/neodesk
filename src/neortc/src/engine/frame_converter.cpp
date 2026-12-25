#include "engine/frame_converter.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "api/make_ref_counted.h"
#include "api/scoped_refptr.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame_buffer.h"
#include "media/video_frame_buffer.h"
#include "api/units/timestamp.h"
#include "rtc_base/time_utils.h"
#include "system_wrappers/include/clock.h"
#include "system_wrappers/include/ntp_time.h"

namespace neortc::internal {
namespace {

using neortc::Error;
using neortc::ErrorCode;
using neortc::MemoryType;
using neortc::PixelFormat;
using neortc::Result;
using neortc::VideoFrame;

int64_t SteadyNowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int64_t ToWebRtcSteadyUs(std::chrono::microseconds capture_timestamp) {
  const int64_t offset =
      static_cast<int64_t>(webrtc::TimeMicros()) - SteadyNowUs();
  if (capture_timestamp.count() > 0) {
    return capture_timestamp.count() + offset;
  }
  return static_cast<int64_t>(webrtc::TimeMicros());
}

int64_t UtcToLocalSteadyUs(int64_t utc_us) {
  const int64_t system_now_us =
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  return SteadyNowUs() + (utc_us - system_now_us);
}

webrtc::scoped_refptr<webrtc::I420Buffer> FrameToI420Buffer(
    const VideoFrame& frame) {
  Result<VideoFrame> i420 = frame.ToCpuI420();
  if (!i420) {
    return nullptr;
  }
  if (i420->width() <= 0 || i420->height() <= 0 ||
      i420->plane_count() < 3) {
    return nullptr;
  }
  const int width = i420->width();
  const int height = i420->height();
  const std::span<const uint8_t> y = i420->plane(0);
  const std::span<const uint8_t> u = i420->plane(1);
  const std::span<const uint8_t> v = i420->plane(2);
  const int stride_y = i420->stride(0);
  const int stride_u = i420->stride(1);
  const int stride_v = i420->stride(2);
  if (stride_y <= 0 || stride_u <= 0 || stride_v <= 0 || y.empty() ||
      u.empty() || v.empty()) {
    return nullptr;
  }
  return webrtc::I420Buffer::Copy(
      width, height, y.data(), stride_y, u.data(), stride_u, v.data(),
      stride_v);
}

// Zero-copy adapters for CPU frames so WebRTC encoders receive the original
// I420/NV12 planes without an unnecessary copy or color conversion.
class I420FrameBufferAdapter : public webrtc::I420BufferInterface {
 public:
  explicit I420FrameBufferAdapter(
      std::shared_ptr<const neortc::internal::VideoFrameBuffer> source)
      : source_(std::move(source)) {}

  int width() const override { return source_ ? source_->width() : 0; }
  int height() const override { return source_ ? source_->height() : 0; }

  const uint8_t* DataY() const override {
    return source_ ? source_->plane(0).data() : nullptr;
  }
  const uint8_t* DataU() const override {
    return source_ ? source_->plane(1).data() : nullptr;
  }
  const uint8_t* DataV() const override {
    return source_ ? source_->plane(2).data() : nullptr;
  }
  int StrideY() const override { return source_ ? source_->stride(0) : 0; }
  int StrideU() const override { return source_ ? source_->stride(1) : 0; }
  int StrideV() const override { return source_ ? source_->stride(2) : 0; }

  std::string storage_representation() const override {
    return "NeoRtcCpuI420";
  }

 private:
  std::shared_ptr<const neortc::internal::VideoFrameBuffer> source_;
};

class Nv12FrameBufferAdapter : public webrtc::NV12BufferInterface {
 public:
  explicit Nv12FrameBufferAdapter(
      std::shared_ptr<const neortc::internal::VideoFrameBuffer> source)
      : source_(std::move(source)) {}

  int width() const override { return source_ ? source_->width() : 0; }
  int height() const override { return source_ ? source_->height() : 0; }

  int StrideY() const override { return source_ ? source_->stride(0) : 0; }
  int StrideUV() const override { return source_ ? source_->stride(1) : 0; }
  const uint8_t* DataY() const override {
    return source_ ? source_->plane(0).data() : nullptr;
  }
  const uint8_t* DataUV() const override {
    return source_ ? source_->plane(1).data() : nullptr;
  }

  webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override {
    if (!source_) {
      return nullptr;
    }
    const VideoFrame frame =
        neortc::detail::VideoFrameAccess::Wrap(source_);
    return FrameToI420Buffer(frame);
  }

  std::string storage_representation() const override {
    return "NeoRtcCpuNV12";
  }

 private:
  std::shared_ptr<const neortc::internal::VideoFrameBuffer> source_;
};

// Wraps a native NeoRtc frame for WebRTC. The underlying buffer is kept alive
// by the NeoRtc frame; ToI420() converts lazily for software encoders.
class NativeWebRtcFrameBuffer : public webrtc::VideoFrameBuffer {
 public:
  explicit NativeWebRtcFrameBuffer(
      std::shared_ptr<const neortc::internal::VideoFrameBuffer> source)
      : source_(std::move(source)) {}

  Type type() const override { return Type::kNative; }
  int width() const override { return source_ ? source_->width() : 0; }
  int height() const override { return source_ ? source_->height() : 0; }

  webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override {
    if (!source_) {
      return nullptr;
    }
    const VideoFrame frame = neortc::detail::VideoFrameAccess::Wrap(source_);
    return FrameToI420Buffer(frame);
  }

  std::string storage_representation() const override {
    return "NeoRtcNativeFrame";
  }

  const std::shared_ptr<const neortc::internal::VideoFrameBuffer>& source()
      const {
    return source_;
  }

 private:
  std::shared_ptr<const neortc::internal::VideoFrameBuffer> source_;
};

class WebRtcI420FrameBuffer
    : public neortc::internal::VideoFrameBuffer,
      public std::enable_shared_from_this<WebRtcI420FrameBuffer> {
 public:
  WebRtcI420FrameBuffer(webrtc::scoped_refptr<webrtc::VideoFrameBuffer> owner,
                        const webrtc::I420BufferInterface* i420,
                        std::chrono::microseconds timestamp)
      : owner_(std::move(owner)), i420_(i420), timestamp_(timestamp) {}

  int width() const noexcept override { return i420_->width(); }
  int height() const noexcept override { return i420_->height(); }
  PixelFormat format() const noexcept override { return PixelFormat::I420; }
  MemoryType memory_type() const noexcept override { return MemoryType::Cpu; }
  std::chrono::microseconds timestamp() const noexcept override {
    return timestamp_;
  }
  std::size_t plane_count() const noexcept override { return 3; }

  std::span<const uint8_t> plane(std::size_t index) const noexcept override {
    switch (index) {
      case 0:
        return std::span<const uint8_t>(
            i420_->DataY(),
            static_cast<size_t>(i420_->StrideY()) * i420_->height());
      case 1:
        return std::span<const uint8_t>(
            i420_->DataU(), static_cast<size_t>(i420_->StrideU()) *
                                i420_->ChromaHeight());
      case 2:
        return std::span<const uint8_t>(
            i420_->DataV(), static_cast<size_t>(i420_->StrideV()) *
                                i420_->ChromaHeight());
      default:
        return {};
    }
  }

  int stride(std::size_t index) const noexcept override {
    switch (index) {
      case 0:
        return i420_->StrideY();
      case 1:
        return i420_->StrideU();
      case 2:
        return i420_->StrideV();
      default:
        return 0;
    }
  }

  Result<VideoFrame> ToCpuI420() const override {
    return VideoFrame::FromI420(
        width(), height(), plane(0), plane(1), plane(2), stride(0), stride(1),
        stride(2), timestamp_);
  }

 private:
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> owner_;
  const webrtc::I420BufferInterface* i420_ = nullptr;
  std::chrono::microseconds timestamp_{0};
};

}  // namespace

Result<webrtc::VideoFrame> ToWebRtcVideoFrame(
    const VideoFrame& frame, std::optional<std::uint32_t> rtp_timestamp,
    std::optional<webrtc::ColorSpace> color_space) {
  auto buffer = neortc::detail::VideoFrameAccess::Unwrap(frame);
  if (!buffer) {
    return Error{ErrorCode::InvalidState, "video frame is empty"};
  }
  if (buffer->width() <= 0 || buffer->height() <= 0) {
    return Error{ErrorCode::InvalidArgument,
                 "video frame has invalid dimensions"};
  }

  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> webrtc_buffer;
  if (buffer->memory_type() == MemoryType::Native) {
    webrtc_buffer =
        webrtc::make_ref_counted<NativeWebRtcFrameBuffer>(std::move(buffer));
  } else if (buffer->format() == PixelFormat::I420 &&
             buffer->plane_count() >= 3) {
    webrtc_buffer = webrtc::make_ref_counted<I420FrameBufferAdapter>(
        std::move(buffer));
  } else if (buffer->format() == PixelFormat::NV12 &&
             buffer->plane_count() >= 2) {
    webrtc_buffer = webrtc::make_ref_counted<Nv12FrameBufferAdapter>(
        std::move(buffer));
  } else {
    webrtc::scoped_refptr<webrtc::I420Buffer> i420 =
        FrameToI420Buffer(frame);
    if (!i420) {
      return Error{ErrorCode::NotSupported,
                   "failed to convert CPU video frame to I420"};
    }
    webrtc_buffer = std::move(i420);
  }

  const int64_t capture_us = ToWebRtcSteadyUs(frame.timestamp());
  const int64_t capture_ntp_ms =
      webrtc::Clock::GetRealTimeClock()
          ->ConvertTimestampToNtpTime(webrtc::Timestamp::Micros(capture_us))
          .ToMs();
  webrtc::VideoFrame::Builder builder;
  builder.set_video_frame_buffer(webrtc_buffer)
      .set_timestamp_us(capture_us)
      .set_ntp_time_ms(capture_ntp_ms)
      .set_rotation(webrtc::kVideoRotation_0);
  if (rtp_timestamp.has_value()) {
    builder.set_rtp_timestamp(*rtp_timestamp);
  }
  if (color_space.has_value()) {
    builder.set_color_space(*color_space);
  }
  return builder.build();
}

namespace {

neortc::VideoFrameTiming ExtractFrameTiming(const webrtc::VideoFrame& frame) {
  neortc::VideoFrameTiming timing;
  const int64_t webrtc_to_steady_us =
      SteadyNowUs() - static_cast<int64_t>(webrtc::TimeMicros());
  if (!frame.packet_infos().empty()) {
    int64_t earliest_receive_us = 0;
    bool has_capture = false;
    for (const auto& info : frame.packet_infos()) {
      const int64_t receive_us = info.receive_time().us();
      if (receive_us > 0 &&
          (earliest_receive_us == 0 || receive_us < earliest_receive_us)) {
        earliest_receive_us = receive_us;
      }
      if (!has_capture && info.absolute_capture_time().has_value() &&
          info.absolute_capture_time()->absolute_capture_timestamp != 0) {
        const int64_t utc_us =
            webrtc::Clock::NtpToUtc(webrtc::NtpTime(
                info.absolute_capture_time()->absolute_capture_timestamp))
                .us();
        if (utc_us > 0) {
          timing.capture_timestamp_us = UtcToLocalSteadyUs(utc_us);
          has_capture = true;
        }
      }
    }
    if (earliest_receive_us > 0) {
      timing.receive_timestamp_us =
          earliest_receive_us + webrtc_to_steady_us;
    }
  }
  if (frame.processing_time().has_value()) {
    timing.decode_start_us =
        frame.processing_time()->start.us() + webrtc_to_steady_us;
    timing.decode_finish_us =
        frame.processing_time()->finish.us() + webrtc_to_steady_us;
  }
  return timing;
}

}  // namespace

Result<VideoFrame> FromWebRtcVideoFrame(const webrtc::VideoFrame& frame) {
  const neortc::VideoFrameTiming timing = ExtractFrameTiming(frame);
  // Preserve native frames (for example a decoded D3D11/CVPixelBuffer frame
  // wrapped by a custom decoder) instead of forcing an I420 conversion.
  if (auto native = GetNeoRtcNativeSource(frame)) {
    return neortc::detail::VideoFrameAccess::Wrap(std::move(native), timing);
  }
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buffer =
      frame.video_frame_buffer();
  if (!buffer || buffer->width() <= 0 || buffer->height() <= 0) {
    return Error{ErrorCode::InvalidState, "empty WebRTC video frame"};
  }
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> owner = buffer;
  const webrtc::I420BufferInterface* i420 = nullptr;
  if (buffer->type() == webrtc::VideoFrameBuffer::Type::kI420) {
    i420 = buffer->GetI420();
  }
  if (!i420) {
    webrtc::scoped_refptr<webrtc::I420BufferInterface> converted =
        buffer->ToI420();
    if (!converted) {
      return Error{ErrorCode::NotSupported,
                   "failed to convert decoded frame to I420"};
    }
    owner = converted;
    i420 = converted.get();
  }
  const std::chrono::microseconds timestamp{frame.timestamp_us()};
  auto neo_buffer = std::make_shared<WebRtcI420FrameBuffer>(
      std::move(owner), i420, timestamp);
  return neortc::detail::VideoFrameAccess::Wrap(std::move(neo_buffer), timing);
}

std::shared_ptr<const VideoFrameBuffer> GetNeoRtcNativeSource(
    const webrtc::VideoFrame& frame) {
  webrtc::scoped_refptr<webrtc::VideoFrameBuffer> buffer =
      frame.video_frame_buffer();
  if (!buffer || buffer->type() != webrtc::VideoFrameBuffer::Type::kNative ||
      buffer->storage_representation() != "NeoRtcNativeFrame") {
    return nullptr;
  }
  auto* native = static_cast<NativeWebRtcFrameBuffer*>(buffer.get());
  return native->source();
}

}  // namespace neortc::internal
