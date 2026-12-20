#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "platform/screen_capture.h"

#if defined(__APPLE__)
#include <CoreVideo/CoreVideo.h>
#endif

namespace {

using namespace std::chrono_literals;
using neodesk::platform::CreateScreenCapturer;
using neodesk::platform::HasScreenCapturePermission;
using neodesk::platform::ListDisplays;
using neodesk::platform::ScreenCaptureConfig;
using neodesk::platform::ScreenCaptureErrorCode;
using neodesk::platform::ScreenCapturer;
using neodesk::platform::ScreenFrame;
using neodesk::platform::ScreenFrameFormat;

TEST(ScreenCaptureTest, ListDisplaysHasValidGeometry) {
  auto displays = ListDisplays();
#if !defined(__APPLE__)
  ASSERT_FALSE(displays.has_value());
  EXPECT_EQ(displays.error().code, ScreenCaptureErrorCode::Unsupported);
  return;
#else
  ASSERT_TRUE(displays.has_value()) << displays.error().message;
  ASSERT_FALSE(displays->empty());
  int primary_count = 0;
  for (const auto& display : *displays) {
    EXPECT_FALSE(display.id.empty());
    EXPECT_FALSE(display.name.empty());
    EXPECT_GT(display.width, 0);
    EXPECT_GT(display.height, 0);
    EXPECT_GT(display.pixel_width, 0);
    EXPECT_GT(display.pixel_height, 0);
    EXPECT_GT(display.scale_factor, 0.0);
    if (display.primary) {
      ++primary_count;
    }
  }
  EXPECT_EQ(primary_count, 1);
#endif
}

TEST(ScreenCaptureTest, RejectsInvalidStartArguments) {
  auto capturer_result = CreateScreenCapturer();
#if !defined(__APPLE__)
  ASSERT_FALSE(capturer_result.has_value());
  EXPECT_EQ(capturer_result.error().code,
            ScreenCaptureErrorCode::Unsupported);
  return;
#else
  ASSERT_TRUE(capturer_result.has_value())
      << capturer_result.error().message;
  auto capturer = std::move(*capturer_result);

  ScreenCaptureConfig config;
  // Empty callback.
  auto result = capturer->Start(config, {});
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ScreenCaptureErrorCode::InvalidArgument);

  auto noop = [](const ScreenFrame&) {};
  config.max_fps = 0;
  result = capturer->Start(config, noop);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ScreenCaptureErrorCode::InvalidArgument);

  config = ScreenCaptureConfig{};
  config.max_width = -1;
  result = capturer->Start(config, noop);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ScreenCaptureErrorCode::InvalidArgument);

  config = ScreenCaptureConfig{};
  config.display_id = "not-a-number";
  result = capturer->Start(config, noop);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().code, ScreenCaptureErrorCode::InvalidArgument);

  config = ScreenCaptureConfig{};
  config.display_id = "4294967295";
  result = capturer->Start(config, noop);
  ASSERT_FALSE(result.has_value());
  EXPECT_TRUE(result.error().code == ScreenCaptureErrorCode::NotFound ||
              result.error().code == ScreenCaptureErrorCode::PermissionDenied);
  EXPECT_FALSE(capturer->IsRunning());
#endif
}

#if defined(__APPLE__)
TEST(ScreenCaptureTest, CapturesScreenFramesWhenPermitted) {
  if (!HasScreenCapturePermission()) {
    GTEST_SKIP() << "Screen Recording permission is not granted";
  }
  auto capturer_result = CreateScreenCapturer();
  ASSERT_TRUE(capturer_result.has_value())
      << capturer_result.error().message;
  auto capturer = std::move(*capturer_result);

  std::mutex mutex;
  std::condition_variable cv;
  std::vector<ScreenFrame> frames;
  std::atomic<int> errors{0};
  ScreenCaptureConfig config;
  config.max_width = 640;
  config.max_height = 360;
  config.max_fps = 15;
  config.pixel_format = ScreenFrameFormat::Nv12;

  auto start = capturer->Start(
      config,
      [&](const ScreenFrame& frame) {
        std::lock_guard<std::mutex> lock(mutex);
        if (frames.size() < 4) {
          frames.push_back(frame);
        }
        cv.notify_all();
      },
      [&](const neodesk::platform::ScreenCaptureError&) {
        errors.fetch_add(1);
      });
  ASSERT_TRUE(start.has_value()) << start.error().message;
  EXPECT_TRUE(capturer->IsRunning());

  auto duplicate = capturer->Start(config, [](const ScreenFrame&) {});
  ASSERT_FALSE(duplicate.has_value());
  EXPECT_EQ(duplicate.error().code, ScreenCaptureErrorCode::InvalidState);

  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait_for(lock, 8s, [&] { return !frames.empty(); });
  }
  capturer->Stop();
  capturer->Stop();
  EXPECT_FALSE(capturer->IsRunning());

  ASSERT_FALSE(frames.empty()) << "no frame received within timeout";
  const ScreenFrame& frame = frames.front();
  EXPECT_EQ(frame.format, ScreenFrameFormat::Nv12);
  EXPECT_EQ(frame.native_kind,
            neodesk::platform::NativeFrameKind::CvPixelBuffer);
  EXPECT_GT(frame.width, 0);
  EXPECT_GT(frame.height, 0);
  EXPECT_LE(frame.width, 640);
  EXPECT_LE(frame.height, 360);
  EXPECT_EQ(frame.width % 2, 0);
  EXPECT_EQ(frame.height % 2, 0);
  EXPECT_GT(frame.stride_y, 0);
  EXPECT_GT(frame.frame_index, 0u);
  EXPECT_NE(frame.timestamp.count(), 0);
  EXPECT_FALSE(frame.display_id.empty());
  ASSERT_NE(frame.native_handle, nullptr);
  ASSERT_NE(frame.buffer_ref, nullptr);
  EXPECT_EQ(frame.buffer_ref.get(), frame.native_handle);

  CVPixelBufferRef pixel_buffer =
      static_cast<CVPixelBufferRef>(const_cast<void*>(frame.native_handle));
  EXPECT_EQ(static_cast<int>(CVPixelBufferGetWidth(pixel_buffer)), frame.width);
  EXPECT_EQ(static_cast<int>(CVPixelBufferGetHeight(pixel_buffer)),
            frame.height);
  EXPECT_EQ(CVPixelBufferGetPixelFormatType(pixel_buffer),
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  EXPECT_EQ(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0), frame.stride_y);
  EXPECT_EQ(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1), frame.stride_uv);
  EXPECT_TRUE(CVPixelBufferGetIOSurface(pixel_buffer) != nullptr);

  const auto stats = capturer->Stats();
  EXPECT_GE(stats.captured_frames, frames.size());
  EXPECT_GE(stats.delivered_frames, frames.size());
  EXPECT_EQ(stats.width, frame.width);
  EXPECT_EQ(stats.height, frame.height);
  EXPECT_EQ(stats.configured_fps, 15.0);
  EXPECT_EQ(errors.load(), 0);
}
#endif

}  // namespace
