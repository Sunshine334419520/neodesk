#include "neortc/video.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "media/video_frame_buffer.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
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
  bool CopyToCpuNv12(std::uint8_t* dst_y, int dst_stride_y,
                     std::uint8_t* dst_uv, int dst_stride_uv) const override;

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

bool CpuVideoFrameBuffer::CopyToCpuNv12(std::uint8_t* dst_y, int dst_stride_y,
                                        std::uint8_t* dst_uv,
                                        int dst_stride_uv) const {
  if (format_ != PixelFormat::NV12 || planes_.size() < 2 ||
      strides_.size() < 2) {
    return false;
  }
  const int width = width_;
  const int height = height_;
  if (width <= 0 || height <= 0 || !dst_y || !dst_uv ||
      dst_stride_y < width || dst_stride_uv < width) {
    return false;
  }
  const int chroma_height = (height + 1) / 2;
  const int uv_row_bytes = ((width + 1) / 2) * 2;
  if (strides_[0] < width || strides_[1] < uv_row_bytes ||
      planes_[0].size() <
          static_cast<size_t>(strides_[0]) * static_cast<size_t>(height - 1) +
              static_cast<size_t>(width) ||
      planes_[1].size() <
          static_cast<size_t>(strides_[1]) *
                  static_cast<size_t>(chroma_height - 1) +
              static_cast<size_t>(uv_row_bytes) ||
      dst_stride_uv < uv_row_bytes) {
    return false;
  }
  for (int row = 0; row < height; ++row) {
    std::copy_n(planes_[0].data() + static_cast<size_t>(row) * strides_[0],
                width, dst_y + static_cast<size_t>(row) * dst_stride_y);
  }
  for (int row = 0; row < chroma_height; ++row) {
    std::copy_n(planes_[1].data() + static_cast<size_t>(row) * strides_[1],
                uv_row_bytes,
                dst_uv + static_cast<size_t>(row) * dst_stride_uv);
  }
  return true;
}

namespace {

#if defined(_WIN32)
// Reads a D3D11 texture back to CPU memory through a staging texture. The
// immediate context is guarded by a process-wide mutex because fallback
// conversion may be invoked from encoder/decoder threads concurrently.
struct D3D11MappedTexture {
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  std::unique_lock<std::mutex> lock;
  const uint8_t* data = nullptr;
  int row_pitch = 0;
  int width = 0;
  int height = 0;
  int texture_width = 0;
  int texture_height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool mapped = false;

  D3D11MappedTexture() : lock(ReadbackMutex()) {}
  ~D3D11MappedTexture() {
    if (mapped && context && staging) {
      context->Unmap(staging.Get(), 0);
    }
  }
  D3D11MappedTexture(const D3D11MappedTexture&) = delete;
  D3D11MappedTexture& operator=(const D3D11MappedTexture&) = delete;

 private:
  static std::mutex& ReadbackMutex() {
    static std::mutex mutex;
    return mutex;
  }
};

bool MapD3D11TextureForRead(const void* handle, int expected_width,
                            int expected_height, int subresource,
                            D3D11MappedTexture* out) {
  if (!handle || !out || expected_width <= 0 || expected_height <= 0) {
    return false;
  }
  auto* texture = static_cast<ID3D11Texture2D*>(const_cast<void*>(handle));
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  // Allow textures larger than the visible region (e.g. macroblock-padded
  // decoded frames cropped via MF_MT_MINIMUM_DISPLAY_APERTURE).
  if (static_cast<int>(desc.Width) < expected_width ||
      static_cast<int>(desc.Height) < expected_height ||
      desc.SampleDesc.Count != 1) {
    return false;
  }
  if (subresource < 0 ||
      static_cast<UINT>(subresource) >=
          std::max<UINT>(1, desc.MipLevels) * desc.ArraySize) {
    return false;
  }
  switch (desc.Format) {
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      break;
    default:
      return false;
  }
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  texture->GetDevice(device.GetAddressOf());
  if (!device) {
    return false;
  }
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  device->GetImmediateContext(context.GetAddressOf());
  if (!context) {
    return false;
  }
  D3D11_TEXTURE2D_DESC staging_desc = desc;
  staging_desc.Usage = D3D11_USAGE_STAGING;
  staging_desc.BindFlags = 0;
  staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging_desc.MiscFlags = 0;
  staging_desc.ArraySize = 1;
  staging_desc.MipLevels = 1;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&staging_desc, nullptr,
                                     staging.GetAddressOf())) ||
      !staging) {
    return false;
  }
  const UINT mip_levels = std::max<UINT>(1, desc.MipLevels);
  const UINT array_slice = static_cast<UINT>(subresource) / mip_levels;
  const UINT source_subresource = array_slice * mip_levels;
  context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture,
                                 source_subresource, nullptr);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) ||
      !mapped.pData) {
    return false;
  }
  out->staging = std::move(staging);
  out->context = std::move(context);
  out->data = static_cast<const uint8_t*>(mapped.pData);
  out->row_pitch = static_cast<int>(mapped.RowPitch);
  out->width = expected_width;
  out->height = expected_height;
  out->texture_width = static_cast<int>(desc.Width);
  out->texture_height = static_cast<int>(desc.Height);
  out->format = desc.Format;
  out->mapped = true;
  return true;
}
#endif


class NativeVideoFrameBuffer final : public internal::VideoFrameBuffer {
 public:
  NativeVideoFrameBuffer(std::string type, const void* handle,
                         std::shared_ptr<const void> ownership, int width,
                         int height, PixelFormat format,
                         std::chrono::microseconds timestamp,
                         int subresource = 0)
      : type_(std::move(type)),
        handle_(handle),
        ownership_(std::move(ownership)),
        width_(width),
        height_(height),
        format_(format),
        timestamp_(timestamp),
        subresource_(subresource) {}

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
  bool CopyToCpuNv12(std::uint8_t* dst_y, int dst_stride_y,
                     std::uint8_t* dst_uv, int dst_stride_uv) const override;

  std::string_view native_handle_type() const noexcept override {
    return type_;
  }
  const void* native_handle() const noexcept override { return handle_; }
  int native_subresource() const noexcept override { return subresource_; }

 private:
  std::string type_;
  const void* handle_ = nullptr;
  std::shared_ptr<const void> ownership_;
  int width_ = 0;
  int height_ = 0;
  PixelFormat format_ = PixelFormat::NV12;
  std::chrono::microseconds timestamp_{0};
  int subresource_ = 0;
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
#elif defined(_WIN32)
  if (type_ != "d3d11_texture" || !handle_) {
    return Error{ErrorCode::NotSupported,
                 "native frame is not a D3D11 texture"};
  }
  D3D11MappedTexture mapped;
  if (!MapD3D11TextureForRead(handle_, width_, height_, subresource_,
                              &mapped)) {
    return Error{ErrorCode::Internal,
                 "failed to read back D3D11 texture to CPU"};
  }
  const int width = width_;
  const int height = height_;
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;
  if (mapped.row_pitch <= 0) {
    return Error{ErrorCode::Internal, "invalid D3D11 texture row pitch"};
  }
  std::vector<uint8_t> y_plane(static_cast<size_t>(width) * height);
  std::vector<uint8_t> u_plane(
      static_cast<size_t>(chroma_width) * chroma_height, 128);
  std::vector<uint8_t> v_plane(
      static_cast<size_t>(chroma_width) * chroma_height, 128);

  if (mapped.format == DXGI_FORMAT_NV12) {
    if (mapped.row_pitch < width) {
      return Error{ErrorCode::Internal, "NV12 texture row pitch too small"};
    }
    const uint8_t* y_src = mapped.data;
    const int y_stride = mapped.row_pitch;
    const uint8_t* uv_src =
        mapped.data + static_cast<size_t>(y_stride) * mapped.texture_height;
    for (int row = 0; row < height; ++row) {
      std::copy_n(y_src + static_cast<size_t>(row) * y_stride, width,
                  y_plane.data() + static_cast<size_t>(row) * width);
    }
    for (int cy = 0; cy < chroma_height; ++cy) {
      const uint8_t* row =
          uv_src + static_cast<size_t>(cy) * y_stride;
      for (int cx = 0; cx < chroma_width; ++cx) {
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = row[cx * 2];
        v_plane[dst] = row[cx * 2 + 1];
      }
    }
  } else {
    // BGRA/RGBA format (sRGB variants share the same memory layout).
    if (mapped.row_pitch < width * 4) {
      return Error{ErrorCode::Internal, "packed texture row pitch too small"};
    }
    const bool is_bgra = mapped.format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                         mapped.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const uint8_t* src = mapped.data;
    const int src_stride = mapped.row_pitch;
    for (int row = 0; row < height; ++row) {
      const uint8_t* line = src + static_cast<size_t>(row) * src_stride;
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
                src + static_cast<size_t>(y) * src_stride + x * 4;
            sum_b += is_bgra ? p[0] : p[2];
            sum_g += p[1];
            sum_r += is_bgra ? p[2] : p[0];
            ++count;
          }
        }
        const size_t dst = static_cast<size_t>(cy) * chroma_width + cx;
        u_plane[dst] = RgbToU(sum_r / count, sum_g / count, sum_b / count);
        v_plane[dst] = RgbToV(sum_r / count, sum_g / count, sum_b / count);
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
#else
  return Error{ErrorCode::NotSupported,
               "native frame conversion is not implemented on this platform"};
#endif
}

bool NativeVideoFrameBuffer::CopyToCpuNv12(std::uint8_t* dst_y,
                                           int dst_stride_y,
                                           std::uint8_t* dst_uv,
                                           int dst_stride_uv) const {
#if defined(_WIN32)
  if (type_ != "d3d11_texture" || !handle_ || !dst_y || !dst_uv) {
    return false;
  }
  D3D11MappedTexture mapped;
  if (!MapD3D11TextureForRead(handle_, width_, height_, subresource_,
                              &mapped) ||
      mapped.format != DXGI_FORMAT_NV12) {
    return false;
  }
  const int width = width_;
  const int height = height_;
  const int chroma_height = (height + 1) / 2;
  if (mapped.row_pitch < width || dst_stride_y < width ||
      dst_stride_uv < width) {
    return false;
  }
  for (int row = 0; row < height; ++row) {
    std::copy_n(mapped.data + static_cast<size_t>(row) * mapped.row_pitch,
                width, dst_y + static_cast<size_t>(row) * dst_stride_y);
  }
  const uint8_t* uv_src =
      mapped.data + static_cast<size_t>(mapped.row_pitch) * mapped.texture_height;
  for (int row = 0; row < chroma_height; ++row) {
    std::copy_n(uv_src + static_cast<size_t>(row) * mapped.row_pitch, width,
                dst_uv + static_cast<size_t>(row) * dst_stride_uv);
  }
  return true;
#else
  (void)dst_y;
  (void)dst_stride_y;
  (void)dst_uv;
  (void)dst_stride_uv;
  return false;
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
  if (buffer.subresource < 0) {
    return InvalidArgument("native frame subresource must not be negative");
  }
  return detail::VideoFrameAccess::Wrap(std::make_shared<NativeVideoFrameBuffer>(
      buffer.type, buffer.handle, buffer.ownership, buffer.width,
      buffer.height, buffer.format, buffer.timestamp, buffer.subresource));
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
