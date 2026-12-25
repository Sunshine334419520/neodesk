#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "engine/frame_converter.h"
#include "media/video_frame_buffer.h"
#include "neortc/video.h"

namespace {

using neortc::ErrorCode;
using neortc::MemoryType;
using neortc::PixelFormat;
using neortc::VideoFrame;

class FakeNativeBuffer final : public neortc::internal::VideoFrameBuffer {
 public:
  explicit FakeNativeBuffer(const void* handle) : handle_(handle) {}

  int width() const noexcept override { return 320; }
  int height() const noexcept override { return 180; }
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
    return neortc::Error{ErrorCode::NotSupported, "not needed in test"};
  }
  std::string_view native_handle_type() const noexcept override {
    return "test-native";
  }
  const void* native_handle() const noexcept override { return handle_; }

 private:
  const void* handle_;
};

TEST(FrameConverterTest, NativeFrameSurvivesWebRtcRoundTrip) {
  int marker = 0;
  auto buffer = std::make_shared<FakeNativeBuffer>(&marker);
  neortc::VideoFrame neo =
      neortc::detail::VideoFrameAccess::Wrap(buffer);
  ASSERT_EQ(neo.memory_type(), MemoryType::Native);

  auto webrtc_result = neortc::internal::ToWebRtcVideoFrame(
      neo, std::uint32_t{1234}, webrtc::ColorSpace());
  ASSERT_TRUE(webrtc_result.has_value()) << webrtc_result.error().message;
  EXPECT_EQ(webrtc_result->rtp_timestamp(), 1234u);
  EXPECT_TRUE(webrtc_result->color_space().has_value());
  ASSERT_TRUE(webrtc_result->video_frame_buffer() != nullptr);
  EXPECT_EQ(webrtc_result->video_frame_buffer()->type(),
            webrtc::VideoFrameBuffer::Type::kNative);

  auto back_result =
      neortc::internal::FromWebRtcVideoFrame(*webrtc_result);
  ASSERT_TRUE(back_result.has_value()) << back_result.error().message;
  const neortc::VideoFrame& back = *back_result;
  EXPECT_EQ(back.memory_type(), MemoryType::Native);
  EXPECT_EQ(back.width(), 320);
  EXPECT_EQ(back.height(), 180);
  EXPECT_EQ(back.format(), PixelFormat::NV12);
  EXPECT_EQ(back.timestamp(), std::chrono::microseconds{456});
  auto unwrapped = neortc::detail::VideoFrameAccess::Unwrap(back);
  ASSERT_EQ(unwrapped, buffer);
  EXPECT_EQ(unwrapped->native_handle_type(), "test-native");
  EXPECT_EQ(unwrapped->native_handle(), &marker);
}

TEST(FrameConverterTest, CpuI420FrameStillWrapsWithoutConversion) {
  constexpr int width = 4;
  constexpr int height = 2;
  std::vector<uint8_t> y(width * height, 42);
  std::vector<uint8_t> u((width / 2) * (height / 2), 77);
  std::vector<uint8_t> v((width / 2) * (height / 2), 99);
  auto neo_result = VideoFrame::FromI420(
      width, height, y, u, v, width, width / 2, width / 2,
      std::chrono::microseconds{55});
  ASSERT_TRUE(neo_result.has_value());

  auto webrtc_result =
      neortc::internal::ToWebRtcVideoFrame(*neo_result);
  ASSERT_TRUE(webrtc_result.has_value()) << webrtc_result.error().message;
  auto back_result =
      neortc::internal::FromWebRtcVideoFrame(*webrtc_result);
  ASSERT_TRUE(back_result.has_value()) << back_result.error().message;
  EXPECT_EQ(back_result->memory_type(), MemoryType::Cpu);
  EXPECT_EQ(back_result->format(), PixelFormat::I420);
  EXPECT_EQ(back_result->width(), width);
  EXPECT_EQ(back_result->height(), height);
  ASSERT_EQ(back_result->plane(0).size(),
            static_cast<std::size_t>(width * height));
  EXPECT_EQ(back_result->plane(0)[0], 42);
  EXPECT_EQ(back_result->plane(1)[0], 77);
  EXPECT_EQ(back_result->plane(2)[0], 99);
}

}  // namespace
