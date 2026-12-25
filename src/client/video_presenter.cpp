#include "client/video_presenter.h"

#include <chrono>
#include <string_view>

#include "media/video_frame_buffer.h"
#include "neortc/video.h"

namespace neodesk::client {
namespace {

#if defined(__APPLE__)
constexpr platform::NativeFrameKind kPlatformFrameKind =
    platform::NativeFrameKind::CvPixelBuffer;
constexpr std::string_view kPlatformHandleType = "cvpixelbuffer";
#elif defined(_WIN32)
constexpr platform::NativeFrameKind kPlatformFrameKind =
    platform::NativeFrameKind::D3D11Texture;
constexpr std::string_view kPlatformHandleType = "d3d11_texture";
#elif defined(__linux__)
constexpr platform::NativeFrameKind kPlatformFrameKind =
    platform::NativeFrameKind::DmaBuf;
constexpr std::string_view kPlatformHandleType = "dma_buf";
#endif

}  // namespace

neortc::Result<platform::NativeVideoFrame> ToNativeVideoFrame(
    const neortc::VideoFrame& frame) {
  auto buffer = neortc::detail::VideoFrameAccess::Unwrap(frame);
  if (!buffer) {
    return neortc::Error{neortc::ErrorCode::InvalidState,
                         "video frame is empty"};
  }
  if (buffer->memory_type() != neortc::MemoryType::Native) {
    if (frame.format() == neortc::PixelFormat::I420 &&
        frame.plane_count() >= 3 && !frame.plane(0).empty() &&
        !frame.plane(1).empty() && !frame.plane(2).empty() &&
        frame.stride(0) > 0 && frame.stride(1) > 0 && frame.stride(2) > 0) {
      platform::NativeVideoFrame native;
      native.kind = platform::NativeFrameKind::CpuI420;
      native.width = frame.width();
      native.height = frame.height();
      native.timestamp_us = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
      native.y = frame.plane(0).data();
      native.u = frame.plane(1).data();
      native.v = frame.plane(2).data();
      native.stride_y = frame.stride(0);
      native.stride_u = frame.stride(1);
      native.stride_v = frame.stride(2);
      return native;
    }
    return neortc::Error{neortc::ErrorCode::NotSupported,
                         "CPU video frame format cannot be presented directly"};
  }
  const void* handle = buffer->native_handle();
  if (!handle) {
    return neortc::Error{neortc::ErrorCode::InvalidState,
                         "native video frame has a null handle"};
  }
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
  if (buffer->native_handle_type() != kPlatformHandleType) {
    return neortc::Error{
        neortc::ErrorCode::NotSupported,
        "native video frame handle type is not supported by the platform "
        "surface"};
  }
  if (buffer->width() <= 0 || buffer->height() <= 0) {
    return neortc::Error{neortc::ErrorCode::InvalidArgument,
                         "native video frame has invalid dimensions"};
  }
  platform::NativeVideoFrame native;
  native.kind = kPlatformFrameKind;
  native.handle = handle;
  native.width = buffer->width();
  native.height = buffer->height();
  native.subresource = buffer->native_subresource();
  native.timestamp_us = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  return native;
#else
  (void)handle;
  return neortc::Error{neortc::ErrorCode::NotSupported,
                       "native video surfaces are not implemented on this "
                       "platform"};
#endif
}

VideoSurfaceSink::VideoSurfaceSink(platform::VideoSurface& surface)
    : surface_(surface) {}

void VideoSurfaceSink::OnFrame(const neortc::VideoFrame& frame) {
  auto native = ToNativeVideoFrame(frame);
  if (!native) {
    skipped_frames_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const auto timing = frame.timing();
  native->capture_timestamp_us = timing.capture_timestamp_us;
  native->receive_timestamp_us = timing.receive_timestamp_us;
  native->decode_start_us = timing.decode_start_us;
  native->decode_finish_us = timing.decode_finish_us;
  surface_.SubmitFrame(*native);
  submitted_frames_.fetch_add(1, std::memory_order_relaxed);
}

VideoSurfaceSink::Stats VideoSurfaceSink::stats() const noexcept {
  Stats stats;
  stats.submitted_frames =
      submitted_frames_.load(std::memory_order_relaxed);
  stats.skipped_frames = skipped_frames_.load(std::memory_order_relaxed);
  return stats;
}

}  // namespace neodesk::client
