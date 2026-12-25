#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "neortc/error.h"
#include "neortc/video.h"

namespace neortc::internal {
class VideoFrameBuffer;
}

namespace neortc::detail {

// Internal bridge between public VideoFrame and platform/engine buffers.
// Not part of the public API.
struct VideoFrameAccess {
  static VideoFrame Wrap(
      std::shared_ptr<const internal::VideoFrameBuffer> buffer,
      VideoFrameTiming timing = {});
  static std::shared_ptr<const internal::VideoFrameBuffer> Unwrap(
      const VideoFrame& frame) noexcept;
};

}  // namespace neortc::detail

namespace neortc::internal {

// Immutable backing buffer for a VideoFrame.
//
// CPU buffers provide planes/strides; native buffers (e.g. CVPixelBuffer,
// ID3D11Texture2D, DMA-BUF) expose opaque platform handles through
// native_handle_type()/native_handle() and override ToCpuI420() if conversion
// is available.
class VideoFrameBuffer {
 public:
  virtual ~VideoFrameBuffer() = default;

  virtual int width() const noexcept = 0;
  virtual int height() const noexcept = 0;
  virtual PixelFormat format() const noexcept = 0;
  virtual MemoryType memory_type() const noexcept = 0;
  virtual std::chrono::microseconds timestamp() const noexcept = 0;

  virtual std::size_t plane_count() const noexcept = 0;
  virtual std::span<const uint8_t> plane(std::size_t index) const noexcept = 0;
  virtual int stride(std::size_t index) const noexcept = 0;

  virtual Result<VideoFrame> ToCpuI420() const = 0;

  // Optional fast CPU fallback for NV12 consumers (for example a Media
  // Foundation encoder that cannot consume native GPU surfaces): copy the
  // frame directly into caller-owned CPU Y/UV planes without allocating an
  // intermediate frame or converting through I420. Returns false when the
  // frame cannot provide NV12 data; destination contents are undefined then.
  virtual bool CopyToCpuNv12(std::uint8_t* dst_y, int dst_stride_y,
                             std::uint8_t* dst_uv,
                             int dst_stride_uv) const {
    (void)dst_y;
    (void)dst_stride_y;
    (void)dst_uv;
    (void)dst_stride_uv;
    return false;
  }

  // Native-handle access for platform renderers. Type tag is an opaque
  // identifier chosen by the platform adapter (e.g. "cvpixelbuffer",
  // "iosurface", "d3d11_texture", "dma_buf").
  virtual std::string_view native_handle_type() const noexcept { return {}; }
  virtual const void* native_handle() const noexcept { return nullptr; }
  // Optional subresource/slice index for native texture arrays (0 for
  // regular single-slice textures).
  virtual int native_subresource() const noexcept { return 0; }
};

}  // namespace neortc::internal
