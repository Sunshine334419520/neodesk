#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#endif

#include "platform/video_surface.h"

namespace {

using neodesk::platform::CreateNativeVideoSurface;
using neodesk::platform::NativeFrameKind;
using neodesk::platform::NativeVideoFrame;
using neodesk::platform::VideoFit;
using neodesk::platform::VideoSurfaceConfig;

TEST(PlatformVideoSurfaceTest, ConfigAndStatsRoundTrip) {
  auto surface = CreateNativeVideoSurface();
  if (!surface) {
    GTEST_SKIP() << "native video surface is not available on this platform";
  }
  VideoSurfaceConfig config;
  config.left_inset_logical = 4;
  config.top_inset_logical = 8;
  config.right_inset_logical = 12;
  config.bottom_inset_logical = 16;
  config.fit = VideoFit::Cover;
  config.vsync = false;
  surface->SetConfig(config);
  const VideoSurfaceConfig actual = surface->Config();
  EXPECT_EQ(actual.left_inset_logical, 4);
  EXPECT_EQ(actual.top_inset_logical, 8);
  EXPECT_EQ(actual.right_inset_logical, 12);
  EXPECT_EQ(actual.bottom_inset_logical, 16);
  EXPECT_EQ(actual.fit, VideoFit::Cover);
  EXPECT_FALSE(actual.vsync);

  const auto initial = surface->Stats();
  EXPECT_EQ(initial.submitted_frames, 0u);
  EXPECT_EQ(initial.rendered_frames, 0u);

  constexpr int kWidth = 16;
  constexpr int kHeight = 16;
  std::vector<std::uint8_t> y(static_cast<size_t>(kWidth) * kHeight, 128);
  std::vector<std::uint8_t> u(static_cast<size_t>(kWidth / 2) * (kHeight / 2),
                              128);
  std::vector<std::uint8_t> v(u.size(), 128);
  NativeVideoFrame frame;
  frame.kind = NativeFrameKind::CpuI420;
  frame.width = kWidth;
  frame.height = kHeight;
  frame.timestamp_us = 42;
  frame.y = y.data();
  frame.u = u.data();
  frame.v = v.data();
  frame.stride_y = kWidth;
  frame.stride_u = kWidth / 2;
  frame.stride_v = kWidth / 2;
  surface->SubmitFrame(frame);
  const auto after = surface->Stats();
  EXPECT_EQ(after.submitted_frames, 1u);
  EXPECT_EQ(after.width, kWidth);
  EXPECT_EQ(after.height, kHeight);
  surface->Detach();
}

#if defined(__APPLE__)
TEST(PlatformVideoSurfaceTest, SubmitsNativeCvPixelBufferFrame) {
  auto surface = CreateNativeVideoSurface();
  ASSERT_NE(surface, nullptr);
  constexpr int kWidth = 16;
  constexpr int kHeight = 16;
  CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  ASSERT_NE(attrs, nullptr);
  int format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  CFNumberRef format_number =
      CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &format);
  CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, format_number);
  CFRelease(format_number);
  CFMutableDictionaryRef io_surface = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, io_surface);
  CFRelease(io_surface);
  CFDictionarySetValue(attrs, kCVPixelBufferMetalCompatibilityKey,
                       kCFBooleanTrue);
  CVPixelBufferRef pixel_buffer = nullptr;
  ASSERT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, kWidth, kHeight,
                                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                attrs, &pixel_buffer),
            kCVReturnSuccess);
  CFRelease(attrs);
  ASSERT_NE(pixel_buffer, nullptr);

  NativeVideoFrame frame;
  frame.kind = NativeFrameKind::CvPixelBuffer;
  frame.handle = pixel_buffer;
  frame.width = kWidth;
  frame.height = kHeight;
  frame.timestamp_us = 77;
  surface->SubmitFrame(frame);
  // The surface retains the buffer, so the caller can release its reference
  // immediately after SubmitFrame returns.
  CVPixelBufferRelease(pixel_buffer);

  const auto stats = surface->Stats();
  EXPECT_EQ(stats.submitted_frames, 1u);
  EXPECT_EQ(stats.dropped_frames, 0u);
  EXPECT_EQ(stats.width, kWidth);
  EXPECT_EQ(stats.height, kHeight);
  surface->Detach();
}
#endif

}  // namespace
