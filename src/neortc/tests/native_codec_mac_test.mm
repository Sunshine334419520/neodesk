#include <gtest/gtest.h>

#if defined(__APPLE__)

#import <CoreFoundation/CoreFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "media/video_frame_buffer.h"
#include "neortc/neortc.h"

namespace {

using namespace std::chrono_literals;

class PairedTransport final : public neortc::SignalingTransport {
 public:
  void set_peer(PairedTransport* peer) { peer_ = peer; }

  void Start(ReceiveCallback on_message) override {
    on_message_ = std::move(on_message);
  }

  void Send(neortc::SignalMessage message) override {
    if (peer_ && peer_->on_message_) {
      peer_->on_message_(std::move(message));
    }
  }

 private:
  ReceiveCallback on_message_;
  PairedTransport* peer_ = nullptr;
};

class CollectingSink final : public neortc::VideoSink {
 public:
  void OnFrame(const neortc::VideoFrame& frame) override {
    std::lock_guard<std::mutex> lock(mutex_);
    frames_.push_back(frame);
    cv_.notify_all();
  }
  bool Wait(int count, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] {
      return static_cast<int>(frames_.size()) >= count;
    });
  }
  std::optional<neortc::VideoFrame> frame_at(std::size_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index >= frames_.size()) {
      return std::nullopt;
    }
    return frames_[index];
  }
  std::size_t count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return frames_.size();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<neortc::VideoFrame> frames_;
};

CFDictionaryRef CreatePixelBufferAttributes() {
  CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  if (!attrs) {
    return nullptr;
  }
  int format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  CFNumberRef format_number = CFNumberCreate(
      kCFAllocatorDefault, kCFNumberIntType, &format);
  CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey,
                       format_number);
  CFRelease(format_number);
  CFMutableDictionaryRef io_surface = CFDictionaryCreateMutable(
      kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
      &kCFTypeDictionaryValueCallBacks);
  CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey,
                       io_surface);
  CFRelease(io_surface);
  CFDictionarySetValue(attrs, kCVPixelBufferMetalCompatibilityKey,
                       kCFBooleanTrue);
  return attrs;
}

std::optional<neortc::VideoFrame> CreateNativeNv12Frame(int width, int height,
                                                        int frame_index) {
  CFDictionaryRef attrs = CreatePixelBufferAttributes();
  if (!attrs) {
    return std::nullopt;
  }
  CVPixelBufferRef pixel_buffer = nullptr;
  const CVReturn create_result = CVPixelBufferCreate(
      kCFAllocatorDefault, static_cast<size_t>(width),
      static_cast<size_t>(height),
      kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &pixel_buffer);
  CFRelease(attrs);
  if (create_result != kCVReturnSuccess || !pixel_buffer) {
    return std::nullopt;
  }
  if (CVPixelBufferLockBaseAddress(pixel_buffer, 0) != kCVReturnSuccess) {
    CVPixelBufferRelease(pixel_buffer);
    return std::nullopt;
  }
  auto* y = static_cast<uint8_t*>(
      CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
  auto* uv = static_cast<uint8_t*>(
      CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
  const size_t y_stride =
      CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0);
  const size_t uv_stride =
      CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1);
  for (int row = 0; row < height; ++row) {
    for (int col = 0; col < width; ++col) {
      // Alternating 16px bars shifting with frame_index; adjacent 16px
      // halves are always opposite values.
      const bool bar = ((col + frame_index * 8) / 16) % 2 == 0;
      y[static_cast<size_t>(row) * y_stride + col] = bar ? 220 : 40;
    }
  }
  for (int row = 0; row < (height + 1) / 2; ++row) {
    for (int col = 0; col < width; ++col) {
      uv[static_cast<size_t>(row) * uv_stride + col] = 128;
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);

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
  native.format = neortc::PixelFormat::NV12;
  native.timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch());
  auto frame = neortc::VideoFrame::FromNative(native);
  if (!frame) {
    return std::nullopt;
  }
  return std::move(*frame);
}

TEST(NativeCodecMacTest, NativeCvPixelBufferLoopbackAndMetalCompatibility) {
  neortc::RuntimeConfig host_config;
  neortc::RuntimeConfig controller_config;
  auto host_runtime_result = neortc::Runtime::Create(host_config);
  ASSERT_TRUE(host_runtime_result.has_value())
      << host_runtime_result.error().message;
  auto controller_runtime_result =
      neortc::Runtime::Create(controller_config);
  ASSERT_TRUE(controller_runtime_result.has_value())
      << controller_runtime_result.error().message;

  neortc::SessionConfig session_config;
  session_config.profile = neortc::Profile::RemoteDesktop;
  auto host_result = (*host_runtime_result)->CreateSession(session_config);
  ASSERT_TRUE(host_result.has_value()) << host_result.error().message;
  auto controller_result =
      (*controller_runtime_result)->CreateSession(session_config);
  ASSERT_TRUE(controller_result.has_value())
      << controller_result.error().message;
  auto host = std::move(*host_result);
  auto controller = std::move(*controller_result);

  std::mutex mutex;
  std::condition_variable cv;
  bool host_connected = false;
  bool controller_connected = false;
  std::vector<std::string> errors;
  auto host_state_sub = host->OnStateChanged([&](neortc::SessionState state) {
    std::lock_guard<std::mutex> lock(mutex);
    if (state == neortc::SessionState::Connected) {
      host_connected = true;
    }
    cv.notify_all();
  });
  auto controller_state_sub =
      controller->OnStateChanged([&](neortc::SessionState state) {
        std::lock_guard<std::mutex> lock(mutex);
        if (state == neortc::SessionState::Connected) {
          controller_connected = true;
        }
        cv.notify_all();
      });
  auto host_error_sub = host->OnError([&](const neortc::Error& err) {
    std::lock_guard<std::mutex> lock(mutex);
    errors.push_back(err.message);
    cv.notify_all();
  });
  auto controller_error_sub =
      controller->OnError([&](const neortc::Error& err) {
        std::lock_guard<std::mutex> lock(mutex);
        errors.push_back(err.message);
        cv.notify_all();
      });

  neortc::VideoPublishOptions publish_options;
  publish_options.codec = neortc::Codec::H264;
  publish_options.screen_content = true;
  publish_options.max_bitrate_kbps = 2000;
  publish_options.max_framerate = 30;
  auto publisher_result = host->PublishVideo(publish_options);
  ASSERT_TRUE(publisher_result.has_value())
      << publisher_result.error().message;
  auto publisher = std::move(*publisher_result);

  CollectingSink sink;
  std::atomic<bool> remote_track_received{false};
  auto track_sub = controller->OnRemoteVideoTrack(
      [&](neortc::RemoteVideoTrack& track) {
        remote_track_received.store(true);
        track.Subscribe(sink);
      });

  PairedTransport host_transport;
  PairedTransport controller_transport;
  host_transport.set_peer(&controller_transport);
  controller_transport.set_peer(&host_transport);
  ASSERT_TRUE(controller->Connect(controller_transport,
                                  neortc::SignalingRole::Answerer)
                  .has_value());
  ASSERT_TRUE(
      host->Connect(host_transport, neortc::SignalingRole::Offerer)
          .has_value());

  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 15s, [&] {
      return (host_connected && controller_connected) || !errors.empty();
    }));
  }
  ASSERT_TRUE(errors.empty()) << errors.front();
  {
    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 10s, [&] {
      return remote_track_received.load() || !errors.empty();
    }));
  }
  ASSERT_TRUE(remote_track_received.load());

  constexpr int width = 320;
  constexpr int height = 180;
  int pushed = 0;
  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (std::chrono::steady_clock::now() < deadline && sink.count() < 2) {
    auto frame = CreateNativeNv12Frame(width, height, pushed);
    ASSERT_TRUE(frame.has_value());
    auto push = publisher->PushFrame(std::move(*frame));
    EXPECT_NE(push, neortc::VideoPublisher::PushResult::Closed);
    if (pushed % 10 == 0) {
      publisher->RequestKeyFrame();
    }
    ++pushed;
    std::this_thread::sleep_for(33ms);
  }
  ASSERT_TRUE(sink.Wait(2, 3s))
      << "no decoded native frames, errors="
      << (errors.empty() ? "none" : errors.front());
  {
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_TRUE(errors.empty()) << (errors.empty() ? "" : errors.front());
  }

  auto frame = sink.frame_at(0);
  ASSERT_TRUE(frame.has_value());
  EXPECT_EQ(frame->width(), width);
  EXPECT_EQ(frame->height(), height);
  EXPECT_EQ(frame->memory_type(), neortc::MemoryType::Native);
  EXPECT_EQ(frame->format(), neortc::PixelFormat::NV12);
  EXPECT_EQ(frame->plane_count(), 0u);
  auto internal = neortc::detail::VideoFrameAccess::Unwrap(*frame);
  ASSERT_NE(internal, nullptr);
  EXPECT_EQ(internal->native_handle_type(), "cvpixelbuffer");
  ASSERT_NE(internal->native_handle(), nullptr);

  CVPixelBufferRef pixel_buffer = static_cast<CVPixelBufferRef>(
      const_cast<void*>(internal->native_handle()));
  EXPECT_EQ(static_cast<int>(CVPixelBufferGetWidth(pixel_buffer)), width);
  EXPECT_EQ(static_cast<int>(CVPixelBufferGetHeight(pixel_buffer)), height);
  const OSType format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  EXPECT_TRUE(format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
              format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
  // Zero-copy display requires an IOSurface-backed, Metal-compatible buffer.
  EXPECT_NE(CVPixelBufferGetIOSurface(pixel_buffer), nullptr);

  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  if (device) {
    CVMetalTextureCacheRef texture_cache = nullptr;
    ASSERT_EQ(CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device,
                                        nullptr, &texture_cache),
              kCVReturnSuccess);
    ASSERT_NE(texture_cache, nullptr);
    const int y_w =
        static_cast<int>(CVPixelBufferGetWidthOfPlane(pixel_buffer, 0));
    const int y_h =
        static_cast<int>(CVPixelBufferGetHeightOfPlane(pixel_buffer, 0));
    const int uv_w =
        static_cast<int>(CVPixelBufferGetWidthOfPlane(pixel_buffer, 1));
    const int uv_h =
        static_cast<int>(CVPixelBufferGetHeightOfPlane(pixel_buffer, 1));
    CVMetalTextureRef y_metal = nullptr;
    CVMetalTextureRef uv_metal = nullptr;
    EXPECT_EQ(CVMetalTextureCacheCreateTextureFromImage(
                  kCFAllocatorDefault, texture_cache, pixel_buffer, nullptr,
                  MTLPixelFormatR8Unorm, static_cast<size_t>(y_w),
                  static_cast<size_t>(y_h), 0, &y_metal),
              kCVReturnSuccess);
    EXPECT_EQ(CVMetalTextureCacheCreateTextureFromImage(
                  kCFAllocatorDefault, texture_cache, pixel_buffer, nullptr,
                  MTLPixelFormatRG8Unorm, static_cast<size_t>(uv_w),
                  static_cast<size_t>(uv_h), 1, &uv_metal),
              kCVReturnSuccess);
    EXPECT_NE(y_metal, nullptr);
    EXPECT_NE(uv_metal, nullptr);
    if (y_metal) {
      EXPECT_NE(CVMetalTextureGetTexture(y_metal), nil);
      CFRelease(y_metal);
    }
    if (uv_metal) {
      EXPECT_NE(CVMetalTextureGetTexture(uv_metal), nil);
      CFRelease(uv_metal);
    }
    CFRelease(texture_cache);
  }

  // Keep the first frame alive while more frames are decoded: the native
  // ownership must retain the CVPixelBuffer so VideoToolbox cannot recycle it.
  for (int i = 0; i < 6; ++i) {
    auto more = CreateNativeNv12Frame(width, height, pushed++);
    ASSERT_TRUE(more.has_value());
    (void)publisher->PushFrame(std::move(*more));
    std::this_thread::sleep_for(33ms);
  }
  EXPECT_EQ(static_cast<int>(CVPixelBufferGetWidth(pixel_buffer)), width);
  EXPECT_NE(CVPixelBufferGetIOSurface(pixel_buffer), nullptr);

  // CPU fallback conversion of the decoded native frame must preserve the
  // visible moving-bar pattern.
  auto cpu_frame = frame->ToCpuI420();
  ASSERT_TRUE(cpu_frame.has_value()) << cpu_frame.error().message;
  EXPECT_EQ(cpu_frame->format(), neortc::PixelFormat::I420);
  EXPECT_EQ(cpu_frame->memory_type(), neortc::MemoryType::Cpu);
  ASSERT_EQ(cpu_frame->width(), width);
  ASSERT_EQ(cpu_frame->height(), height);
  const auto luma = cpu_frame->plane(0);
  ASSERT_GE(luma.size(), static_cast<size_t>(width * height));
  int diff_sum = 0;
  int diff_count = 0;
  for (int row = 2; row < height - 2; row += 4) {
    for (int col = 0; col < 16; ++col) {
      const int a = luma[static_cast<size_t>(row) * width + col];
      const int b = luma[static_cast<size_t>(row) * width + col + 16];
      diff_sum += std::max(a, b) - std::min(a, b);
      ++diff_count;
    }
  }
  ASSERT_GT(diff_count, 0);
  EXPECT_GT(diff_sum / diff_count, 80);

  host->Close();
  controller->Close();
}

}  // namespace

#endif  // __APPLE__
