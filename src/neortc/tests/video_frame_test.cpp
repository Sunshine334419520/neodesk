#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#if defined(__APPLE__)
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

#include "media/video_frame_buffer.h"
#include "neortc/video.h"

namespace {

using neortc::ErrorCode;
using neortc::MemoryType;
using neortc::PixelFormat;
using neortc::VideoFrame;

TEST(VideoFrameTest, FromI420CopiesPlanesWithSourcePadding) {
  constexpr int width = 4;
  constexpr int height = 2;
  std::vector<uint8_t> y(12, 0);  // stride 6, 2 rows
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      y[row * 6 + col] = static_cast<uint8_t>(row * 4 + col + 1);
    }
  }
  std::vector<uint8_t> u{10, 11};
  std::vector<uint8_t> v{20, 21};

  auto result = VideoFrame::FromI420(
      width, height, y, u, v, 6, 2, 2, std::chrono::microseconds{123});
  ASSERT_TRUE(result.has_value());
  VideoFrame frame = std::move(*result);

  EXPECT_EQ(frame.width(), width);
  EXPECT_EQ(frame.height(), height);
  EXPECT_EQ(frame.format(), PixelFormat::I420);
  EXPECT_EQ(frame.memory_type(), MemoryType::Cpu);
  EXPECT_EQ(frame.timestamp(), std::chrono::microseconds{123});
  EXPECT_EQ(frame.plane_count(), 3u);

  EXPECT_EQ(frame.stride(0), 4);
  EXPECT_EQ(frame.stride(1), 2);
  EXPECT_EQ(frame.stride(2), 2);
  ASSERT_EQ(frame.plane(0).size(), 8u);
  ASSERT_EQ(frame.plane(1).size(), 2u);
  ASSERT_EQ(frame.plane(2).size(), 2u);
  EXPECT_EQ(frame.plane(0)[0], 1);
  EXPECT_EQ(frame.plane(0)[4], 5);
  EXPECT_EQ(frame.plane(0)[7], 8);
  EXPECT_EQ(frame.plane(1)[0], 10);
  EXPECT_EQ(frame.plane(1)[1], 11);
  EXPECT_EQ(frame.plane(2)[0], 20);
  EXPECT_EQ(frame.plane(2)[1], 21);

  // Source mutation after creation must not affect the frame.
  y[0] = 99;
  EXPECT_EQ(frame.plane(0)[0], 1);

  EXPECT_TRUE(frame.plane(3).empty());
  EXPECT_EQ(frame.stride(3), 0);
}

TEST(VideoFrameTest, RejectsInvalidI420Arguments) {
  std::vector<uint8_t> y(16, 0);
  std::vector<uint8_t> u(4, 0);
  std::vector<uint8_t> v(4, 0);

  auto zero = VideoFrame::FromI420(0, 4, y, u, v, 4, 2, 2,
                                   std::chrono::microseconds{0});
  ASSERT_FALSE(zero.has_value());
  EXPECT_EQ(zero.error().code, ErrorCode::InvalidArgument);

  auto small_stride = VideoFrame::FromI420(
      4, 4, y, u, v, 3, 2, 2, std::chrono::microseconds{0});
  ASSERT_FALSE(small_stride.has_value());
  EXPECT_EQ(small_stride.error().code, ErrorCode::InvalidArgument);

  auto small_data = VideoFrame::FromI420(
      4, 4, y, u, v, 4, 2, 2, std::chrono::microseconds{0});
  // Y fits (4x4=16), but U/V only have 4 bytes for 2x2 = 4 -> fits.
  EXPECT_TRUE(small_data.has_value());

  std::vector<uint8_t> y_too_small(8, 0);
  auto truncated = VideoFrame::FromI420(
      4, 4, y_too_small, u, v, 4, 2, 2, std::chrono::microseconds{0});
  ASSERT_FALSE(truncated.has_value());
  EXPECT_EQ(truncated.error().code, ErrorCode::InvalidArgument);
}

TEST(VideoFrameTest, FromNV12ConvertsToI420) {
  constexpr int width = 4;
  constexpr int height = 4;
  std::vector<uint8_t> y(16);
  for (size_t i = 0; i < y.size(); ++i) {
    y[i] = static_cast<uint8_t>(i + 1);
  }
  // Two chroma rows of 4 bytes: [U0, V0, U1, V1], [U2, V2, U3, V3].
  std::vector<uint8_t> uv{1, 2, 3, 4, 5, 6, 7, 8};

  auto result = VideoFrame::FromNV12(width, height, y, uv, 4, 4,
                                     std::chrono::microseconds{50});
  ASSERT_TRUE(result.has_value());
  VideoFrame frame = std::move(*result);
  EXPECT_EQ(frame.format(), PixelFormat::NV12);
  EXPECT_EQ(frame.plane_count(), 2u);
  EXPECT_EQ(frame.plane(0)[0], 1);
  EXPECT_EQ(frame.plane(1)[0], 1);

  auto converted = frame.ToCpuI420();
  ASSERT_TRUE(converted.has_value());
  VideoFrame i420 = std::move(*converted);
  EXPECT_EQ(i420.format(), PixelFormat::I420);
  EXPECT_EQ(i420.plane_count(), 3u);
  EXPECT_EQ(i420.timestamp(), std::chrono::microseconds{50});
  ASSERT_EQ(i420.plane(0).size(), 16u);
  EXPECT_EQ(i420.plane(0)[15], 16);
  ASSERT_EQ(i420.plane(1).size(), 4u);
  ASSERT_EQ(i420.plane(2).size(), 4u);
  EXPECT_EQ(i420.plane(1)[0], 1);
  EXPECT_EQ(i420.plane(2)[0], 2);
  EXPECT_EQ(i420.plane(1)[1], 3);
  EXPECT_EQ(i420.plane(2)[1], 4);
  EXPECT_EQ(i420.plane(1)[2], 5);
  EXPECT_EQ(i420.plane(2)[2], 6);
  EXPECT_EQ(i420.plane(1)[3], 7);
  EXPECT_EQ(i420.plane(2)[3], 8);
}

TEST(VideoFrameTest, PackedRGBAAndBGRAConversion) {
  std::vector<uint8_t> black_rgba(2 * 2 * 4, 0);
  for (size_t i = 0; i < black_rgba.size(); i += 4) {
    black_rgba[i + 3] = 255;  // alpha
  }
  auto rgba = VideoFrame::FromRGBA(2, 2, black_rgba, 8,
                                   std::chrono::microseconds{7});
  ASSERT_TRUE(rgba.has_value());
  EXPECT_EQ(rgba->format(), PixelFormat::RGBA);
  EXPECT_EQ(rgba->plane_count(), 1u);
  EXPECT_EQ(rgba->stride(0), 8);
  ASSERT_EQ(rgba->plane(0).size(), 16u);

  auto converted = rgba->ToCpuI420();
  ASSERT_TRUE(converted.has_value());
  VideoFrame i420 = std::move(*converted);
  EXPECT_EQ(i420.format(), PixelFormat::I420);
  EXPECT_EQ(i420.plane_count(), 3u);
  for (uint8_t value : i420.plane(0)) {
    EXPECT_EQ(value, 16);
  }
  for (uint8_t value : i420.plane(1)) {
    EXPECT_EQ(value, 128);
  }
  for (uint8_t value : i420.plane(2)) {
    EXPECT_EQ(value, 128);
  }

  std::vector<uint8_t> white_bgra(2 * 2 * 4, 255);
  auto bgra = VideoFrame::FromBGRA(2, 2, white_bgra, 8,
                                   std::chrono::microseconds{8});
  ASSERT_TRUE(bgra.has_value());
  EXPECT_EQ(bgra->format(), PixelFormat::BGRA);
  auto white_i420_result = bgra->ToCpuI420();
  ASSERT_TRUE(white_i420_result.has_value());
  for (uint8_t value : white_i420_result->plane(0)) {
    EXPECT_EQ(value, 235);
  }
}

class FakeNativeBuffer final : public neortc::internal::VideoFrameBuffer {
 public:
  explicit FakeNativeBuffer(const void* handle) : handle_(handle) {}

  int width() const noexcept override { return 640; }
  int height() const noexcept override { return 360; }
  PixelFormat format() const noexcept override { return PixelFormat::NV12; }
  MemoryType memory_type() const noexcept override {
    return MemoryType::Native;
  }
  std::chrono::microseconds timestamp() const noexcept override {
    return std::chrono::microseconds{456};
  }
  std::size_t plane_count() const noexcept override { return 0; }
  std::span<const uint8_t> plane(std::size_t) const noexcept override {
    return {};
  }
  int stride(std::size_t) const noexcept override { return 0; }
  neortc::Result<VideoFrame> ToCpuI420() const override {
    return neortc::Error{ErrorCode::NotSupported, "native conversion deferred"};
  }
  std::string_view native_handle_type() const noexcept override {
    return "test-native";
  }
  const void* native_handle() const noexcept override { return handle_; }

 private:
  const void* handle_;
};

TEST(VideoFrameTest, NativeBufferWrapAndUnwrap) {
  int marker = 0;
  auto buffer = std::make_shared<FakeNativeBuffer>(&marker);
  VideoFrame frame = neortc::detail::VideoFrameAccess::Wrap(buffer);

  EXPECT_EQ(frame.width(), 640);
  EXPECT_EQ(frame.height(), 360);
  EXPECT_EQ(frame.format(), PixelFormat::NV12);
  EXPECT_EQ(frame.memory_type(), MemoryType::Native);
  EXPECT_EQ(frame.timestamp(), std::chrono::microseconds{456});
  EXPECT_EQ(frame.plane_count(), 0u);
  EXPECT_TRUE(frame.plane(0).empty());
  EXPECT_EQ(frame.stride(0), 0);
  EXPECT_TRUE((frame.plane(3).empty()));

  auto unwrapped = neortc::detail::VideoFrameAccess::Unwrap(frame);
  ASSERT_EQ(unwrapped, buffer);
  EXPECT_EQ(unwrapped->native_handle_type(), "test-native");
  EXPECT_EQ(unwrapped->native_handle(), &marker);

  auto converted = frame.ToCpuI420();
  ASSERT_FALSE(converted.has_value());
  EXPECT_EQ(converted.error().code, ErrorCode::NotSupported);
}

#if defined(_WIN32)
TEST(VideoFrameTest, NativeD3D11TextureConvertsToCpuI420) {
  using Microsoft::WRL::ComPtr;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                 nullptr, 0, D3D11_SDK_VERSION,
                                 device.GetAddressOf(), &level,
                                 context.GetAddressOf());
  ASSERT_TRUE(SUCCEEDED(hr) && device && context);
  constexpr int width = 4;
  constexpr int height = 2;
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  ComPtr<ID3D11Texture2D> texture;
  hr = device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
  ASSERT_TRUE(SUCCEEDED(hr) && texture);
  std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 255);
  context->UpdateSubresource(texture.Get(), 0, nullptr, pixels.data(),
                             width * 4, 0);

  ComPtr<ID3D11Texture2D> keep = texture;
  std::shared_ptr<const void> ownership(
      keep.Get(), [keep](const void*) mutable { keep.Reset(); });
  neortc::NativeVideoBuffer native;
  native.type = "d3d11_texture";
  native.handle = texture.Get();
  native.ownership = ownership;
  native.width = width;
  native.height = height;
  native.format = PixelFormat::BGRA;
  native.timestamp = std::chrono::microseconds{321};

  auto frame = VideoFrame::FromNative(native);
  ASSERT_TRUE(frame.has_value()) << frame.error().message;
  auto converted = frame->ToCpuI420();
  ASSERT_TRUE(converted.has_value()) << converted.error().message;
  EXPECT_EQ(converted->format(), PixelFormat::I420);
  EXPECT_EQ(converted->width(), width);
  EXPECT_EQ(converted->height(), height);
  ASSERT_EQ(converted->plane(0).size(), static_cast<size_t>(width * height));
  for (uint8_t y : converted->plane(0)) {
    EXPECT_EQ(y, 235);
  }
  for (uint8_t u : converted->plane(1)) {
    EXPECT_EQ(u, 128);
  }
  for (uint8_t v : converted->plane(2)) {
    EXPECT_EQ(v, 128);
  }
  auto internal = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(internal, nullptr);
  std::vector<uint8_t> nv12_y(width * height);
  std::vector<uint8_t> nv12_uv(width * (height / 2));
  EXPECT_FALSE(internal->CopyToCpuNv12(nv12_y.data(), width, nv12_uv.data(),
                                       width));
}

TEST(VideoFrameTest, NativeD3D11Nv12CopyToCpuNv12) {
  using Microsoft::WRL::ComPtr;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                 nullptr, 0, D3D11_SDK_VERSION,
                                 device.GetAddressOf(), &level,
                                 context.GetAddressOf());
  ASSERT_TRUE(SUCCEEDED(hr) && device && context);
  constexpr int width = 4;
  constexpr int height = 4;
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_NV12;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = 0;
  ComPtr<ID3D11Texture2D> texture;
  hr = device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
  if (FAILED(hr) || !texture) {
    GTEST_SKIP() << "WARP does not support NV12 textures";
  }
  std::vector<uint8_t> nv12(static_cast<size_t>(width) * height * 3 / 2, 0);
  for (int i = 0; i < width * height; ++i) {
    nv12[static_cast<size_t>(i)] = static_cast<uint8_t>(i + 1);
  }
  for (int i = 0; i < width * (height / 2); ++i) {
    nv12[static_cast<size_t>(width * height + i)] =
        static_cast<uint8_t>(100 + i);
  }
  context->UpdateSubresource(texture.Get(), 0, nullptr, nv12.data(), width,
                             0);

  ComPtr<ID3D11Texture2D> keep = texture;
  std::shared_ptr<const void> ownership(
      keep.Get(), [keep](const void*) mutable { keep.Reset(); });
  neortc::NativeVideoBuffer native;
  native.type = "d3d11_texture";
  native.handle = texture.Get();
  native.ownership = ownership;
  native.width = width;
  native.height = height;
  native.format = PixelFormat::NV12;

  auto frame = VideoFrame::FromNative(native);
  ASSERT_TRUE(frame.has_value()) << frame.error().message;
  auto internal = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(internal, nullptr);
  std::vector<uint8_t> out_y(width * height);
  std::vector<uint8_t> out_uv(width * (height / 2));
  ASSERT_TRUE(internal->CopyToCpuNv12(out_y.data(), width, out_uv.data(),
                                      width));
  for (int i = 0; i < width * height; ++i) {
    EXPECT_EQ(out_y[static_cast<size_t>(i)], nv12[static_cast<size_t>(i)]);
  }
  for (int i = 0; i < width * (height / 2); ++i) {
    EXPECT_EQ(out_uv[static_cast<size_t>(i)],
              nv12[static_cast<size_t>(width * height + i)]);
  }
}

TEST(VideoFrameTest, NativeD3D11Nv12CroppedTextureArrayReadback) {
  using Microsoft::WRL::ComPtr;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  D3D_FEATURE_LEVEL level{};
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                 nullptr, 0, D3D11_SDK_VERSION,
                                 device.GetAddressOf(), &level,
                                 context.GetAddressOf());
  ASSERT_TRUE(SUCCEEDED(hr) && device && context);
  constexpr int width = 8;
  constexpr int visible_height = 6;
  constexpr int texture_height = 8;
  constexpr int array_size = 2;
  constexpr int selected_slice = 1;

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = texture_height;
  desc.MipLevels = 1;
  desc.ArraySize = array_size;
  desc.Format = DXGI_FORMAT_NV12;
  desc.SampleDesc.Count = 1;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = 0;
  ComPtr<ID3D11Texture2D> texture;
  hr = device->CreateTexture2D(&desc, nullptr, texture.GetAddressOf());
  if (FAILED(hr) || !texture) {
    GTEST_SKIP() << "WARP does not support NV12 texture arrays";
  }

  constexpr size_t plane_size =
      static_cast<size_t>(width) * texture_height;
  constexpr size_t uv_size = static_cast<size_t>(width) * (texture_height / 2);
  std::vector<uint8_t> slice_data(plane_size + uv_size, 0);
  for (int row = 0; row < texture_height; ++row) {
    for (int col = 0; col < width; ++col) {
      slice_data[static_cast<size_t>(row) * width + col] =
          static_cast<uint8_t>(16 + row * width + col);
    }
  }
  for (int row = 0; row < texture_height / 2; ++row) {
    for (int col = 0; col < width / 2; ++col) {
      const size_t index = plane_size + static_cast<size_t>(row) * width +
                           static_cast<size_t>(col) * 2;
      slice_data[index] = static_cast<uint8_t>(50 + row * 4 + col);
      slice_data[index + 1] = static_cast<uint8_t>(150 + row * 4 + col);
    }
  }
  for (int slice = 0; slice < array_size; ++slice) {
    const UINT subresource = D3D11CalcSubresource(0, slice, 1);
    const uint8_t* source =
        slice == selected_slice ? slice_data.data() : nullptr;
    if (slice == selected_slice) {
      context->UpdateSubresource(texture.Get(), subresource, nullptr, source,
                                 width, 0);
    }
  }
  {
    // Clear the non-selected slice so reading the wrong subresource is
    // detectable.
    std::vector<uint8_t> zero(plane_size + uv_size, 0);
    context->UpdateSubresource(texture.Get(), D3D11CalcSubresource(0, 0, 1),
                               nullptr, zero.data(), width, 0);
  }

  ComPtr<ID3D11Texture2D> keep = texture;
  std::shared_ptr<const void> ownership(
      keep.Get(), [keep](const void*) mutable { keep.Reset(); });
  neortc::NativeVideoBuffer native;
  native.type = "d3d11_texture";
  native.handle = texture.Get();
  native.ownership = ownership;
  native.width = width;
  native.height = visible_height;
  native.format = PixelFormat::NV12;
  native.subresource = selected_slice;

  auto frame = VideoFrame::FromNative(native);
  ASSERT_TRUE(frame.has_value()) << frame.error().message;
  ASSERT_EQ(frame->width(), width);
  ASSERT_EQ(frame->height(), visible_height);

  auto internal = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(internal, nullptr);
  std::vector<uint8_t> out_y(width * visible_height);
  std::vector<uint8_t> out_uv(width * (visible_height / 2));
  ASSERT_TRUE(internal->CopyToCpuNv12(out_y.data(), width, out_uv.data(),
                                      width));
  for (int row = 0; row < visible_height; ++row) {
    for (int col = 0; col < width; ++col) {
      EXPECT_EQ(out_y[static_cast<size_t>(row) * width + col],
                slice_data[static_cast<size_t>(row) * width + col]);
    }
  }
  for (int row = 0; row < visible_height / 2; ++row) {
    for (int col = 0; col < width; ++col) {
      EXPECT_EQ(
          out_uv[static_cast<size_t>(row) * width + col],
          slice_data[plane_size + static_cast<size_t>(row) * width + col]);
    }
  }

  auto converted = frame->ToCpuI420();
  ASSERT_TRUE(converted.has_value()) << converted.error().message;
  EXPECT_EQ(converted->width(), width);
  EXPECT_EQ(converted->height(), visible_height);
  for (int row = 0; row < visible_height; ++row) {
    for (int col = 0; col < width; ++col) {
      EXPECT_EQ(
          converted->plane(0)[static_cast<size_t>(row) * width + col],
          slice_data[static_cast<size_t>(row) * width + col]);
    }
  }
  for (int row = 0; row < visible_height / 2; ++row) {
    for (int col = 0; col < width / 2; ++col) {
      const size_t src =
          plane_size + static_cast<size_t>(row) * width +
          static_cast<size_t>(col) * 2;
      const size_t dst =
          static_cast<size_t>(row) * (width / 2) + col;
      EXPECT_EQ(converted->plane(1)[dst], slice_data[src]);
      EXPECT_EQ(converted->plane(2)[dst], slice_data[src + 1]);
    }
  }
}
#endif

#if defined(__APPLE__)
TEST(VideoFrameTest, NativeCvPixelBufferConvertsToCpuI420) {
  constexpr int width = 4;
  constexpr int height = 2;
  CVPixelBufferRef pixel_buffer = nullptr;
  ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, width, height,
                                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                nullptr, &pixel_buffer),
            kCVReturnSuccess);
  ASSERT_NE(pixel_buffer, nullptr);

  ASSERT_EQ(CVPixelBufferLockBaseAddress(pixel_buffer, 0), kCVReturnSuccess);
  auto* y_plane =
      static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
  auto* uv_plane =
      static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
  const size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
  const size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      y_plane[row * y_stride + col] = static_cast<uint8_t>(row * 4 + col + 1);
    }
  }
  for (int col = 0; col < width / 2; ++col) {
    uv_plane[col * 2] = 11;
    uv_plane[col * 2 + 1] = 22;
  }
  ASSERT_EQ(CVPixelBufferUnlockBaseAddress(pixel_buffer, 0), kCVReturnSuccess);

  std::shared_ptr<const void> ownership(
      pixel_buffer, [](const void* pointer) {
        CVPixelBufferRelease(
            static_cast<CVPixelBufferRef>(const_cast<void*>(pointer)));
      });
  neortc::NativeVideoBuffer native;
  native.type = "cvpixelbuffer";
  native.handle = pixel_buffer;
  native.ownership = ownership;
  native.width = width;
  native.height = height;
  native.format = PixelFormat::NV12;
  native.timestamp = std::chrono::microseconds{789};

  auto frame = VideoFrame::FromNative(native);
  ASSERT_TRUE(frame.has_value()) << frame.error().message;
  EXPECT_EQ(frame->width(), width);
  EXPECT_EQ(frame->height(), height);
  EXPECT_EQ(frame->format(), PixelFormat::NV12);
  EXPECT_EQ(frame->memory_type(), MemoryType::Native);
  EXPECT_EQ(frame->timestamp(), std::chrono::microseconds{789});
  auto buffer = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(buffer, nullptr);
  EXPECT_EQ(buffer->native_handle_type(), "cvpixelbuffer");
  EXPECT_EQ(buffer->native_handle(), pixel_buffer);

  auto converted = frame->ToCpuI420();
  ASSERT_TRUE(converted.has_value()) << converted.error().message;
  EXPECT_EQ(converted->format(), PixelFormat::I420);
  ASSERT_EQ(converted->plane(0).size(), 8u);
  EXPECT_EQ(converted->plane(0)[0], 1);
  EXPECT_EQ(converted->plane(0)[7], 8);
  ASSERT_EQ(converted->plane(1).size(), 2u);
  EXPECT_EQ(converted->plane(1)[0], 11);
  EXPECT_EQ(converted->plane(1)[1], 11);
  ASSERT_EQ(converted->plane(2).size(), 2u);
  EXPECT_EQ(converted->plane(2)[0], 22);
  EXPECT_EQ(converted->plane(2)[1], 22);
}

TEST(VideoFrameTest, FromNativeRejectsInvalidInput) {
  neortc::NativeVideoBuffer native;
  EXPECT_FALSE(VideoFrame::FromNative(native).has_value());
}
#endif

TEST(VideoFrameTest, MovedFromFrameIsEmpty) {
  std::vector<uint8_t> y(4, 1);
  std::vector<uint8_t> u(1, 2);
  std::vector<uint8_t> v(1, 3);
  auto result = VideoFrame::FromI420(
      2, 2, y, u, v, 2, 1, 1, std::chrono::microseconds{0});
  ASSERT_TRUE(result.has_value());
  VideoFrame frame = std::move(*result);
  VideoFrame moved = std::move(frame);

  EXPECT_EQ(frame.width(), 0);
  EXPECT_EQ(frame.height(), 0);
  EXPECT_EQ(frame.plane_count(), 0u);
  EXPECT_TRUE(frame.plane(0).empty());
  EXPECT_EQ(frame.stride(0), 0);
  auto failed = frame.ToCpuI420();
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error().code, ErrorCode::InvalidState);
  EXPECT_EQ(moved.width(), 2);
}

}  // namespace
