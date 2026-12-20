#include "neortc/video.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "media/video_frame_buffer.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#endif

namespace neortc {

namespace {

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

bool ValidDimensions(int width, int height) {
  return width > 0 && height > 0 &&
         width <= std::numeric_limits<int>::max() / 4 &&
         height <= std::numeric_limits<int>::max() / 4;
}

Result<std::vector<uint8_t>> CopyPlane(std::span<const uint8_t> source,
                                       int rows, int row_bytes, int stride,
                                       const char* name) {
  if (rows <= 0 || row_bytes <= 0) {
    return InvalidArgument(std::string(name) + ": invalid plane dimensions");
  }
  if (stride < row_bytes) {
    return InvalidArgument(std::string(name) +
                           ": stride is smaller than row bytes");
  }
  const auto required =
      static_cast<size_t>(stride) * static_cast<size_t>(rows - 1) +
      static_cast<size_t>(row_bytes);
  if (source.size() < required) {
    return InvalidArgument(std::string(name) + ": plane data too small");
  }
  std::vector<uint8_t> copied(static_cast<size_t>(rows) *
                              static_cast<size_t>(row_bytes));
  for (int row = 0; row < rows; ++row) {
    const uint8_t* src =
        source.data() + static_cast<size_t>(row) * static_cast<size_t>(stride);
    uint8_t* dst = copied.data() + static_cast<size_t>(row) *
                                       static_cast<size_t>(row_bytes);
    std::copy_n(src, row_bytes, dst);
  }
  return copied;
}

uint8_t ClampByte(int value) {
  return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

// BT.601 limited-range RGB -> YUV for fallback conversion.
uint8_t RgbToY(int r, int g, int b) {
  return ClampByte(16 + ((66 * r + 129 * g + 25 * b + 128) >> 8));
}
uint8_t RgbToU(int r, int g, int b) {
  return ClampByte(128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8));
}
uint8_t RgbToV(int r, int g, int b) {
  return ClampByte(128 + ((112 * r - 94 * g - 18 * b + 128) >> 8));
}

}  // namespace

// Backing implementation for CPU VideoFrames.
class CpuVideoFrameBuffer final : public internal::VideoFrameBuffer {
 public:
  CpuVideoFrameBuffer(int width, int height, PixelFormat format,
                      std::chrono::microseconds timestamp,
                      std::vector<std::vector<uint8_t>> planes,
                      std::vector<int> strides)
      : width_(width),
        height_(height),
        format_(format),
        timestamp_(timestamp),
        planes_(std::move(planes)),
        strides_(std::move(strides)) {}

  int width() const noexcept override { return width_; }
  int height() const noexcept override { return height_; }
  PixelFormat format() const noexcept override { return format_; }
  MemoryType memory_type() const noexcept override {
    return MemoryType::Cpu;
  }
  std::chrono::microseconds timestamp() const noexcept override {
    return timestamp_;
  }

  std::size_t plane_count() const noexcept override { return planes_.size(); }

  std::span<const uint8_t> plane(std::size_t index) const noexcept override {
    if (index >= planes_.size()) {
      return {};
    }
    const auto& buffer = planes_[index];
    return std::span<const uint8_t>(buffer.data(), buffer.size());
  }

  int stride(std::size_t index) const noexcept override {
    if (index >= strides_.size()) {
      return 0;
    }
    return strides_[index];
  }

  Result<VideoFrame> ToCpuI420() const override;

 private:
  int width_ = 0;
  int height_ = 0;
  PixelFormat format_ = PixelFormat::I420;
  std::chrono::microseconds timestamp_{0};
  std::vector<std::vector<uint8_t>> planes_;
  std::vector<int> strides_;
};

Result<VideoFrame> CpuVideoFrameBuffer::ToCpuI420() const {
  if (format_ == PixelFormat::I420) {
    return detail::VideoFrameAccess::Wrap(
        std::make_shared<CpuVideoFrameBuffer>(width_, height_, format_,
                                              timestamp_, planes_, strides_));
  }

  const int width = width_;
  const int height = height_;
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;

  std::vector<uint8_t> y_plane(static_cast<size_t>(width) * height);
  std::vector<uint8_t> u_plane(static_cast<size_t>(chroma_width) * chroma_height,
                               128);
  std::vector<uint8_t> v_plane(static_cast<size_t>(chroma_width) * chroma_height,
                               128);

  if (format_ == PixelFormat::NV12) {
    const auto& y_src = planes_[0];
    const auto& uv_src = planes_[1];
    std::copy(y_src.begin(), y_src.end(), y_plane.begin());
    const int uv_stride = strides_[1];
    for (int cy = 0; cy < chroma_height; ++cy) {
      const uint8_t* row =
          uv_src.data() + static_cast<size_t>(cy) * uv_stride;
      for (int cx = 0; cx < chroma_width; ++cx) {
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = row[cx * 2];
        v_plane[dst] = row[cx * 2 + 1];
      }
    }
  } else {
    // RGBA or BGRA -> I420 (2x2 box chroma, BT.601 limited range).
    const auto& src = planes_[0];
    const int src_stride = strides_[0];
    const bool is_bgra = format_ == PixelFormat::BGRA;
    for (int row = 0; row < height; ++row) {
      const uint8_t* line = src.data() + static_cast<size_t>(row) * src_stride;
      for (int col = 0; col < width; ++col) {
        const uint8_t* p = line + col * 4;
        const int r = is_bgra ? p[2] : p[0];
        const int g = p[1];
        const int b = is_bgra ? p[0] : p[2];
        y_plane[static_cast<size_t>(row) * width + col] = RgbToY(r, g, b);
      }
    }
    for (int cy = 0; cy < chroma_height; ++cy) {
      for (int cx = 0; cx < chroma_width; ++cx) {
        int sum_r = 0, sum_g = 0, sum_b = 0, count = 0;
        for (int dy = 0; dy < 2; ++dy) {
          const int y = cy * 2 + dy;
          if (y >= height) break;
          for (int dx = 0; dx < 2; ++dx) {
            const int x = cx * 2 + dx;
            if (x >= width) break;
            const uint8_t* p =
                src.data() + static_cast<size_t>(y) * src_stride + x * 4;
            sum_r += is_bgra ? p[2] : p[0];
            sum_g += p[1];
            sum_b += is_bgra ? p[0] : p[2];
            ++count;
          }
        }
        const int r = sum_r / count;
        const int g = sum_g / count;
        const int b = sum_b / count;
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = RgbToU(r, g, b);
        v_plane[dst] = RgbToV(r, g, b);
      }
    }
  }

  std::vector<std::vector<uint8_t>> planes;
  planes.push_back(std::move(y_plane));
  planes.push_back(std::move(u_plane));
  planes.push_back(std::move(v_plane));
  std::vector<int> strides{width, chroma_width, chroma_width};
  return detail::VideoFrameAccess::Wrap(std::make_shared<CpuVideoFrameBuffer>(
      width, height, PixelFormat::I420, timestamp_, std::move(planes),
      std::move(strides)));
}

namespace {

class NativeVideoFrameBuffer final : public internal::VideoFrameBuffer {
 public:
  NativeVideoFrameBuffer(std::string type, const void* handle,
                         std::shared_ptr<const void> ownership, int width,
                         int height, PixelFormat format,
                         std::chrono::microseconds timestamp)
      : type_(std::move(type)),
        handle_(handle),
        ownership_(std::move(ownership)),
        width_(width),
        height_(height),
        format_(format),
        timestamp_(timestamp) {}

  int width() const noexcept override { return width_; }
  int height() const noexcept override { return height_; }
  PixelFormat format() const noexcept override { return format_; }
  MemoryType memory_type() const noexcept override {
    return MemoryType::Native;
  }
  std::chrono::microseconds timestamp() const noexcept override {
    return timestamp_;
  }
  std::size_t plane_count() const noexcept override { return 0; }
  std::span<const uint8_t> plane(std::size_t) const noexcept override {
    return {};
  }
  int stride(std::size_t) const noexcept override { return 0; }
  Result<VideoFrame> ToCpuI420() const override;

  std::string_view native_handle_type() const noexcept override {
    return type_;
  }
  const void* native_handle() const noexcept override { return handle_; }

 private:
  std::string type_;
  const void* handle_ = nullptr;
  std::shared_ptr<const void> ownership_;
  int width_ = 0;
  int height_ = 0;
  PixelFormat format_ = PixelFormat::NV12;
  std::chrono::microseconds timestamp_{0};
};

Result<VideoFrame> NativeVideoFrameBuffer::ToCpuI420() const {
#if defined(__APPLE__)
  if (type_ != "cvpixelbuffer" || !handle_) {
    return Error{ErrorCode::NotSupported,
                 "native frame is not a CVPixelBuffer"};
  }
  CVPixelBufferRef pixel_buffer =
      static_cast<CVPixelBufferRef>(const_cast<void*>(handle_));
  if (CVPixelBufferLockBaseAddress(pixel_buffer,
                                   kCVPixelBufferLock_ReadOnly) !=
      kCVReturnSuccess) {
    return Error{ErrorCode::Internal,
                 "failed to lock CVPixelBuffer for CPU conversion"};
  }
  struct UnlockGuard {
    CVPixelBufferRef buffer;
    ~UnlockGuard() {
      CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    }
  } unlock{pixel_buffer};

  const int width = width_;
  const int height = height_;
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;
  std::vector<uint8_t> y_plane(static_cast<size_t>(width) * height);
  std::vector<uint8_t> u_plane(static_cast<size_t>(chroma_width) * chroma_height,
                               128);
  std::vector<uint8_t> v_plane(static_cast<size_t>(chroma_width) * chroma_height,
                               128);

  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
      pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
    const uint8_t* y_src =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(
            pixel_buffer, 0));
    const uint8_t* uv_src =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(
            pixel_buffer, 1));
    const int y_stride =
        static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
    const int uv_stride =
        static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
    if (!y_src || !uv_src) {
      return Error{ErrorCode::Internal, "CVPixelBuffer plane is null"};
    }
    for (int row = 0; row < height; ++row) {
      std::copy_n(y_src + static_cast<size_t>(row) * y_stride, width,
                  y_plane.data() + static_cast<size_t>(row) * width);
    }
    for (int cy = 0; cy < chroma_height; ++cy) {
      const uint8_t* row =
          uv_src + static_cast<size_t>(cy) * uv_stride;
      for (int cx = 0; cx < chroma_width; ++cx) {
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = row[cx * 2];
        v_plane[dst] = row[cx * 2 + 1];
      }
    }
  } else if (pixel_format == kCVPixelFormatType_32BGRA) {
    const uint8_t* src =
        static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
    const int src_stride =
        static_cast<int>(CVPixelBufferGetBytesPerRow(pixel_buffer));
    if (!src) {
      return Error{ErrorCode::Internal, "CVPixelBuffer base address is null"};
    }
    for (int row = 0; row < height; ++row) {
      const uint8_t* line = src + static_cast<size_t>(row) * src_stride;
      for (int col = 0; col < width; ++col) {
        const uint8_t* p = line + col * 4;
        const int b = p[0];
        const int g = p[1];
        const int r = p[2];
        y_plane[static_cast<size_t>(row) * width + col] = RgbToY(r, g, b);
      }
    }
    for (int cy = 0; cy < chroma_height; ++cy) {
      for (int cx = 0; cx < chroma_width; ++cx) {
        int sum_r = 0, sum_g = 0, sum_b = 0, count = 0;
        for (int dy = 0; dy < 2; ++dy) {
          const int y = cy * 2 + dy;
          if (y >= height) break;
          for (int dx = 0; dx < 2; ++dx) {
            const int x = cx * 2 + dx;
            if (x >= width) break;
            const uint8_t* p =
                src + static_cast<size_t>(y) * src_stride + x * 4;
            sum_b += p[0];
            sum_g += p[1];
            sum_r += p[2];
            ++count;
          }
        }
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = RgbToU(sum_r / count, sum_g / count, sum_b / count);
        v_plane[dst] = RgbToV(sum_r / count, sum_g / count, sum_b / count);
      }
    }
  } else {
    return Error{ErrorCode::NotSupported,
                 "unsupported CVPixelBuffer pixel format"};
  }

  std::vector<std::vector<uint8_t>> planes;
  planes.push_back(std::move(y_plane));
  planes.push_back(std::move(u_plane));
  planes.push_back(std::move(v_plane));
  std::vector<int> strides{width, chroma_width, chroma_width};
  return detail::VideoFrameAccess::Wrap(std::make_shared<CpuVideoFrameBuffer>(
      width, height, PixelFormat::I420, timestamp_, std::move(planes),
      std::move(strides)));
#else
  return Error{ErrorCode::NotSupported,
               "native frame conversion is not implemented on this platform"};
#endif
}

}  // namespace

struct VideoFrame::Impl {
  std::shared_ptr<const internal::VideoFrameBuffer> buffer;
  VideoFrameTiming timing;
};

namespace detail {

VideoFrame VideoFrameAccess::Wrap(
    std::shared_ptr<const internal::VideoFrameBuffer> buffer,
    VideoFrameTiming timing) {
  auto impl = std::make_shared<VideoFrame::Impl>();
  impl->buffer = std::move(buffer);
  impl->timing = timing;
  return VideoFrame(std::move(impl));
}

std::shared_ptr<const internal::VideoFrameBuffer> VideoFrameAccess::Unwrap(
    const VideoFrame& frame) noexcept {
  if (!frame.impl_) {
    return nullptr;
  }
  return frame.impl_->buffer;
}

}  // namespace detail

VideoFrame::VideoFrame(const VideoFrame&) noexcept = default;
VideoFrame::VideoFrame(VideoFrame&&) noexcept = default;
VideoFrame& VideoFrame::operator=(const VideoFrame&) noexcept = default;
VideoFrame& VideoFrame::operator=(VideoFrame&&) noexcept = default;
VideoFrame::~VideoFrame() = default;

VideoFrame::VideoFrame(std::shared_ptr<const Impl> impl) noexcept
    : impl_(std::move(impl)) {}

Result<VideoFrame> VideoFrame::FromNative(const NativeVideoBuffer& buffer) {
  if (buffer.type.empty() || !buffer.handle || !buffer.ownership) {
    return InvalidArgument(
        "native video buffer requires type, handle and ownership");
  }
  if (!ValidDimensions(buffer.width, buffer.height)) {
    return InvalidArgument("native frame dimensions must be positive");
  }
  if (buffer.format != PixelFormat::NV12 &&
      buffer.format != PixelFormat::BGRA &&
      buffer.format != PixelFormat::I420) {
    return InvalidArgument("unsupported native frame format");
  }
  return detail::VideoFrameAccess::Wrap(std::make_shared<NativeVideoFrameBuffer>(
      buffer.type, buffer.handle, buffer.ownership, buffer.width,
      buffer.height, buffer.format, buffer.timestamp));
}

Result<VideoFrame> VideoFrame::FromI420(
    int width, int height, std::span<const uint8_t> y,
    std::span<const uint8_t> u, std::span<const uint8_t> v, int stride_y,
    int stride_u, int stride_v, std::chrono::microseconds timestamp) {
  if (!ValidDimensions(width, height)) {
    return InvalidArgument("I420 frame dimensions must be positive");
  }
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;

  auto y_plane = CopyPlane(y, height, width, stride_y, "I420 Y plane");
  if (!y_plane) return y_plane.error();
  auto u_plane =
      CopyPlane(u, chroma_height, chroma_width, stride_u, "I420 U plane");
  if (!u_plane) return u_plane.error();
  auto v_plane =
      CopyPlane(v, chroma_height, chroma_width, stride_v, "I420 V plane");
  if (!v_plane) return v_plane.error();

  std::vector<std::vector<uint8_t>> planes;
  planes.push_back(std::move(*y_plane));
  planes.push_back(std::move(*u_plane));
  planes.push_back(std::move(*v_plane));
  std::vector<int> strides{width, chroma_width, chroma_width};
  return detail::VideoFrameAccess::Wrap(std::make_shared<CpuVideoFrameBuffer>(
      width, height, PixelFormat::I420, timestamp, std::move(planes),
      std::move(strides)));
}

Result<VideoFrame> VideoFrame::FromNV12(
    int width, int height, std::span<const uint8_t> y,
    std::span<const uint8_t> uv, int stride_y, int stride_uv,
    std::chrono::microseconds timestamp) {
  if (!ValidDimensions(width, height)) {
    return InvalidArgument("NV12 frame dimensions must be positive");
  }
  const int chroma_width = (width + 1) / 2;
  const int uv_row_bytes = chroma_width * 2;
  const int chroma_height = (height + 1) / 2;

  auto y_plane = CopyPlane(y, height, width, stride_y, "NV12 Y plane");
  if (!y_plane) return y_plane.error();
  auto uv_plane =
      CopyPlane(uv, chroma_height, uv_row_bytes, stride_uv, "NV12 UV plane");
  if (!uv_plane) return uv_plane.error();

  std::vector<std::vector<uint8_t>> planes;
  planes.push_back(std::move(*y_plane));
  planes.push_back(std::move(*uv_plane));
  std::vector<int> strides{width, uv_row_bytes};
  return detail::VideoFrameAccess::Wrap(std::make_shared<CpuVideoFrameBuffer>(
      width, height, PixelFormat::NV12, timestamp, std::move(planes),
      std::move(strides)));
}

namespace {

Result<VideoFrame> MakePackedFrame(PixelFormat format, int width, int height,
                                   std::span<const uint8_t> data, int stride,
                                   std::chrono::microseconds timestamp) {
  if (!ValidDimensions(width, height)) {
    return InvalidArgument("packed frame dimensions must be positive");
  }
  const int row_bytes = width * 4;
  auto plane = CopyPlane(data, height, row_bytes, stride, "packed RGBA plane");
  if (!plane) return plane.error();
  std::vector<std::vector<uint8_t>> planes;
  planes.push_back(std::move(*plane));
  std::vector<int> strides{row_bytes};
  return detail::VideoFrameAccess::Wrap(std::make_shared<CpuVideoFrameBuffer>(
      width, height, format, timestamp, std::move(planes), std::move(strides)));
}

}  // namespace

Result<VideoFrame> VideoFrame::FromRGBA(
    int width, int height, std::span<const uint8_t> data, int stride,
    std::chrono::microseconds timestamp) {
  return MakePackedFrame(PixelFormat::RGBA, width, height, data, stride,
                         timestamp);
}

Result<VideoFrame> VideoFrame::FromBGRA(
    int width, int height, std::span<const uint8_t> data, int stride,
    std::chrono::microseconds timestamp) {
  return MakePackedFrame(PixelFormat::BGRA, width, height, data, stride,
                         timestamp);
}

int VideoFrame::width() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->width() : 0;
}
int VideoFrame::height() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->height() : 0;
}
PixelFormat VideoFrame::format() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->format() : PixelFormat::I420;
}
MemoryType VideoFrame::memory_type() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->memory_type()
                                  : MemoryType::Cpu;
}
std::chrono::microseconds VideoFrame::timestamp() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->timestamp()
                                  : std::chrono::microseconds{0};
}

VideoFrameTiming VideoFrame::timing() const noexcept {
  return impl_ ? impl_->timing : VideoFrameTiming{};
}

std::size_t VideoFrame::plane_count() const noexcept {
  return (impl_ && impl_->buffer) ? impl_->buffer->plane_count() : 0;
}

std::span<const uint8_t> VideoFrame::plane(size_t index) const noexcept {
  if (!impl_ || !impl_->buffer) {
    return {};
  }
  return impl_->buffer->plane(index);
}

int VideoFrame::stride(size_t index) const noexcept {
  if (!impl_ || !impl_->buffer) {
    return 0;
  }
  return impl_->buffer->stride(index);
}

Result<VideoFrame> VideoFrame::ToCpuI420() const {
  if (!impl_ || !impl_->buffer) {
    return Error{ErrorCode::InvalidState, "empty frame"};
  }
  return impl_->buffer->ToCpuI420();
}

}  // namespace neortc
