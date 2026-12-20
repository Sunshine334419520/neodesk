#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "client/video_presenter.h"
#include "media/video_frame_buffer.h"
#include "neortc/video.h"
#include "platform/video_surface.h"

namespace {

using neodesk::client::ToNativeVideoFrame;
using neodesk::client::VideoSurfaceSink;
using neodesk::platform::NativeVideoFrame;
using neodesk::platform::VideoSurface;
using neodesk::platform::VideoSurfaceConfig;
using neodesk::platform::VideoSurfaceStats;
using neortc::ErrorCode;
using neortc::MemoryType;
using neortc::PixelFormat;
using neortc::VideoFrame;

#if defined(__APPLE__)
constexpr std::string_view kHandleType = "cvpixelbuffer";
constexpr neodesk::platform::NativeFrameKind kKind =
    neodesk::platform::NativeFrameKind::CvPixelBuffer;
#elif defined(_WIN32)
constexpr std::string_view kHandleType = "d3d11_texture";
constexpr neodesk::platform::NativeFrameKind kKind =
    neodesk::platform::NativeFrameKind::D3D11Texture;
#else
constexpr std::string_view kHandleType = "dma_buf";
constexpr neodesk::platform::NativeFrameKind kKind =
    neodesk::platform::NativeFrameKind::DmaBuf;
#endif

class FakeNativeBuffer final : public neortc::internal::VideoFrameBuffer {
 public:
  FakeNativeBuffer(const void* handle, std::string_view handle_type,
                   int width = 1280, int height = 720)
      : handle_(handle),
        handle_type_(handle_type),
        width_(width),
        height_(height) {}

  int width() const noexcept override { return width_; }
  int height() const noexcept override { return height_; }
  PixelFormat format() const noexcept override { return PixelFormat::NV12; }
  MemoryType memory_type() const noexcept override {
    return MemoryType::Native;
  }
  std::chrono::microseconds timestamp() const noexcept override {
    return std::chrono::microseconds{100};
  }
  std::size_t plane_count() const noexcept override { return 0; }
  std::span<const uint8_t> plane(std::size_t) const noexcept override {
    return {};
  }
  int stride(std::size_t) const noexcept override { return 0; }
  neortc::Result<VideoFrame> ToCpuI420() const override {
    return neortc::Error{ErrorCode::NotSupported, "fake native buffer"};
  }
  std::string_view native_handle_type() const noexcept override {
    return handle_type_;
  }
  const void* native_handle() const noexcept override { return handle_; }

 private:
  const void* handle_;
  std::string_view handle_type_;
  int width_;
  int height_;
};

class FakeVideoSurface final : public VideoSurface {
 public:
  bool Attach(void*) override { return true; }
  void Detach() override {}
  bool IsAttached() const override { return true; }
  void SubmitFrame(const NativeVideoFrame& frame) override {
    frames.push_back(frame);
  }
  void SetConfig(const VideoSurfaceConfig& config) override { config_ = config; }
  VideoSurfaceConfig Config() const override { return config_; }
  VideoSurfaceStats Stats() const override { return {}; }

  std::vector<NativeVideoFrame> frames;
  VideoSurfaceConfig config_;
};

TEST(VideoPresenterTest, ConvertsNativeFrameForPlatformSurface) {
  int marker = 0;
  auto buffer =
      std::make_shared<FakeNativeBuffer>(&marker, kHandleType, 1920, 1080);
  VideoFrame frame = neortc::detail::VideoFrameAccess::Wrap(buffer);

  auto native = ToNativeVideoFrame(frame);
  ASSERT_TRUE(native.has_value()) << native.error().message;
  EXPECT_EQ(native->kind, kKind);
  EXPECT_EQ(native->handle, &marker);
  EXPECT_EQ(native->width, 1920);
  EXPECT_EQ(native->height, 1080);
}

TEST(VideoPresenterTest, ConvertsCpuI420FrameForUpload) {
  std::vector<uint8_t> y(4, 1);
  std::vector<uint8_t> u(1, 2);
  std::vector<uint8_t> v(1, 3);
  auto frame = VideoFrame::FromI420(2, 2, y, u, v, 2, 1, 1,
                                    std::chrono::microseconds{0});
  ASSERT_TRUE(frame.has_value());

  auto native = ToNativeVideoFrame(*frame);
  ASSERT_TRUE(native.has_value()) << native.error().message;
  EXPECT_EQ(native->kind, neodesk::platform::NativeFrameKind::CpuI420);
  EXPECT_EQ(native->width, 2);
  EXPECT_EQ(native->height, 2);
  ASSERT_NE(native->y, nullptr);
  ASSERT_NE(native->u, nullptr);
  ASSERT_NE(native->v, nullptr);
  EXPECT_EQ(native->y[0], 1);
  EXPECT_EQ(native->u[0], 2);
  EXPECT_EQ(native->v[0], 3);
  EXPECT_EQ(native->stride_y, 2);
  EXPECT_EQ(native->stride_u, 1);
  EXPECT_EQ(native->stride_v, 1);
}

TEST(VideoPresenterTest, RejectsUnsupportedCpuFormat) {
  std::vector<uint8_t> rgba(16, 200);
  auto frame = VideoFrame::FromRGBA(2, 2, rgba, 8,
                                    std::chrono::microseconds{0});
  ASSERT_TRUE(frame.has_value());

  auto native = ToNativeVideoFrame(*frame);
  ASSERT_FALSE(native.has_value());
  EXPECT_EQ(native.error().code, ErrorCode::NotSupported);
}

TEST(VideoPresenterTest, RejectsUnknownHandleTypeAndNullHandle) {
  int marker = 0;
  auto wrong_type = neortc::detail::VideoFrameAccess::Wrap(
      std::make_shared<FakeNativeBuffer>(&marker, "unknown-buffer", 640, 480));
  auto wrong = ToNativeVideoFrame(wrong_type);
  ASSERT_FALSE(wrong.has_value());
  EXPECT_EQ(wrong.error().code, ErrorCode::NotSupported);

  auto null_handle = neortc::detail::VideoFrameAccess::Wrap(
      std::make_shared<FakeNativeBuffer>(nullptr, kHandleType, 640, 480));
  auto null_result = ToNativeVideoFrame(null_handle);
  ASSERT_FALSE(null_result.has_value());
  EXPECT_EQ(null_result.error().code, ErrorCode::InvalidState);

  auto zero_size = neortc::detail::VideoFrameAccess::Wrap(
      std::make_shared<FakeNativeBuffer>(&marker, kHandleType, 0, 480));
  auto zero_result = ToNativeVideoFrame(zero_size);
  ASSERT_FALSE(zero_result.has_value());
  EXPECT_EQ(zero_result.error().code, ErrorCode::InvalidArgument);
}

TEST(VideoPresenterTest, SinkForwardsNativeFramesAndSkipsCpuFrames) {
  FakeVideoSurface surface;
  VideoSurfaceSink sink(surface);

  int first = 1;
  int second = 2;
  VideoFrame native1 = neortc::detail::VideoFrameAccess::Wrap(
      std::make_shared<FakeNativeBuffer>(&first, kHandleType, 800, 600));
  VideoFrame native2 = neortc::detail::VideoFrameAccess::Wrap(
      std::make_shared<FakeNativeBuffer>(&second, kHandleType, 1024, 768));
  std::vector<uint8_t> rgba(16, 200);
  auto cpu = VideoFrame::FromRGBA(2, 2, rgba, 8,
                                  std::chrono::microseconds{0});
  ASSERT_TRUE(cpu.has_value());

  sink.OnFrame(native1);
  sink.OnFrame(*cpu);
  sink.OnFrame(native2);

  ASSERT_EQ(surface.frames.size(), 2u);
  EXPECT_EQ(surface.frames[0].handle, &first);
  EXPECT_EQ(surface.frames[0].width, 800);
  EXPECT_EQ(surface.frames[1].handle, &second);
  EXPECT_EQ(surface.frames[1].width, 1024);

  const auto stats = sink.stats();
  EXPECT_EQ(stats.submitted_frames, 2u);
  EXPECT_EQ(stats.skipped_frames, 1u);
}

}  // namespace
