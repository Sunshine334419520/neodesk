#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "neortc/error.h"
#include "neortc/subscription.h"

namespace neortc {

enum class Codec { H264, VP8, VP9, AV1 };
enum class PixelFormat { I420, NV12, RGBA, BGRA };
enum class MemoryType { Cpu, Native };

namespace detail {
struct VideoFrameAccess;
}

// Per-frame timing metadata captured on the receiving device, expressed in
// local steady-clock microseconds. Zero means unavailable.
struct VideoFrameTiming {
  std::int64_t capture_timestamp_us = 0;
  std::int64_t receive_timestamp_us = 0;
  std::int64_t decode_start_us = 0;
  std::int64_t decode_finish_us = 0;
};

class VideoFrame;

// Opaque platform-native frame description used to wrap GPU buffers (for
// example a ScreenCaptureKit CVPixelBuffer) as a NeoRtc VideoFrame.
// `ownership` keeps the native handle alive for the lifetime of the frame.
struct NativeVideoBuffer {
  // Platform handle type: "cvpixelbuffer" on macOS (future: "d3d11_texture",
  // "dma_buf").
  std::string type;
  const void* handle = nullptr;
  std::shared_ptr<const void> ownership;
  int width = 0;
  int height = 0;
  PixelFormat format = PixelFormat::NV12;
  std::chrono::microseconds timestamp{0};
  // Optional native subresource/slice selector (Windows D3D11 texture arrays:
  // index into the texture array when MipLevels == 1; 0 for regular textures).
  int subresource = 0;
};

// Immutable, reference-counted frame. Holds either CPU planes or an opaque
// platform-native buffer (CVPixelBuffer/IOSurface, D3D11 texture, DMA-BUF...).
class VideoFrame {
 public:
  static Result<VideoFrame> FromNative(const NativeVideoBuffer& buffer);
  VideoFrame(const VideoFrame&) noexcept;
  VideoFrame(VideoFrame&&) noexcept;
  VideoFrame& operator=(const VideoFrame&) noexcept;
  VideoFrame& operator=(VideoFrame&&) noexcept;
  ~VideoFrame();

  static Result<VideoFrame> FromI420(
      int width, int height, std::span<const uint8_t> y,
      std::span<const uint8_t> u, std::span<const uint8_t> v, int stride_y,
      int stride_u, int stride_v, std::chrono::microseconds timestamp);

  static Result<VideoFrame> FromNV12(
      int width, int height, std::span<const uint8_t> y,
      std::span<const uint8_t> uv, int stride_y, int stride_uv,
      std::chrono::microseconds timestamp);

  static Result<VideoFrame> FromRGBA(
      int width, int height, std::span<const uint8_t> data, int stride,
      std::chrono::microseconds timestamp);

  static Result<VideoFrame> FromBGRA(
      int width, int height, std::span<const uint8_t> data, int stride,
      std::chrono::microseconds timestamp);

  int width() const noexcept;
  int height() const noexcept;
  PixelFormat format() const noexcept;
  MemoryType memory_type() const noexcept;
  std::chrono::microseconds timestamp() const noexcept;
  // Receiver-side timing metadata (empty/zero for locally produced frames
  // unless explicitly populated).
  VideoFrameTiming timing() const noexcept;

  // CPU plane access. Precondition: memory_type() == Cpu and index < plane_count.
  // Use stride(index) for the row pitch; zero-copy decoded CPU buffers may use
  // padded strides larger than the visible row width.
  std::size_t plane_count() const noexcept;
  std::span<const uint8_t> plane(size_t index) const noexcept;
  int stride(size_t index) const noexcept;

  // Convert a native frame to CPU I420 (fallback path).
  Result<VideoFrame> ToCpuI420() const;

 private:
  struct Impl;
  explicit VideoFrame(std::shared_ptr<const Impl> impl) noexcept;
  std::shared_ptr<const Impl> impl_;

  friend struct detail::VideoFrameAccess;
};

class VideoSink {
 public:
  virtual ~VideoSink() = default;
  virtual void OnFrame(const VideoFrame& frame) = 0;
};

struct VideoPublishOptions {
  Codec codec = Codec::H264;
  bool screen_content = true;
  std::optional<int> max_bitrate_kbps;
  std::optional<int> max_framerate;
};

class VideoPublisher {
 public:
  enum class PushResult { Accepted, Dropped, Closed };
  virtual ~VideoPublisher() = default;
  virtual PushResult PushFrame(VideoFrame frame) = 0;
  virtual void RequestKeyFrame() = 0;
};

class RemoteVideoTrack {
 public:
  virtual ~RemoteVideoTrack() = default;
  virtual void Subscribe(VideoSink& sink) = 0;
  virtual void Unsubscribe() = 0;
  virtual void RequestKeyFrame() = 0;
};

}  // namespace neortc
