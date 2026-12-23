#include "platform/screen_capture.h"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace neodesk::platform {

struct ScreenCaptureState {
  std::atomic<bool> running{false};
  std::atomic<bool> failed{false};
  std::atomic<std::uint64_t> captured_frames{0};
  std::atomic<std::uint64_t> delivered_frames{0};
  std::atomic<std::uint64_t> dropped_frames{0};
  std::mutex config_mutex;
  ScreenCaptureConfig config;
  int output_width = 0;
  int output_height = 0;
  ScreenFrameCallback on_frame;
  ScreenCaptureErrorCallback on_error;
};

}  // namespace neodesk::platform

namespace {

using neodesk::platform::ScreenCaptureError;
using neodesk::platform::ScreenCaptureErrorCallback;
using neodesk::platform::ScreenCaptureErrorCode;
using neodesk::platform::ScreenCaptureResult;
using neodesk::platform::ScreenCaptureState;
using neodesk::platform::ScreenFrame;
using neodesk::platform::ScreenFrameCallback;
using neodesk::platform::ScreenFrameFormat;

ScreenCaptureError MakeError(ScreenCaptureErrorCode code,
                             std::string message) {
  return ScreenCaptureError{code, std::move(message)};
}

std::string DescribeNSError(NSError* error) {
  if (!error) {
    return "unknown error";
  }
  const char* description = error.localizedDescription.UTF8String;
  return description ? std::string(description) : "unknown error";
}

ScreenFrameFormat ToFrameFormat(OSType pixel_format) {
  if (pixel_format == kCVPixelFormatType_32BGRA) {
    return ScreenFrameFormat::Bgra8;
  }
  return ScreenFrameFormat::Nv12;
}

bool IsSupportedPixelFormat(OSType pixel_format) {
  return pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
         pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
         pixel_format == kCVPixelFormatType_32BGRA;
}

void DeliverSampleBuffer(const std::shared_ptr<ScreenCaptureState>& state,
                         CMSampleBufferRef sample_buffer) {
  if (!state || !state->running.load(std::memory_order_acquire) ||
      !sample_buffer) {
    return;
  }
  CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample_buffer);
  if (!image) {
    state->dropped_frames.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  CVPixelBufferRef pixel_buffer = static_cast<CVPixelBufferRef>(image);
  const OSType pixel_format = CVPixelBufferGetPixelFormatType(pixel_buffer);
  if (!IsSupportedPixelFormat(pixel_format)) {
    state->dropped_frames.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch());

  ScreenFrame frame;
  frame.format = ToFrameFormat(pixel_format);
  frame.native_kind = neodesk::platform::NativeFrameKind::CvPixelBuffer;
  frame.native_handle = static_cast<const void*>(pixel_buffer);
  // Retain the CVPixelBuffer for the lifetime of the frame.
  auto* retained = const_cast<void*>(static_cast<const void*>(CFRetain(image)));
  frame.buffer_ref = std::shared_ptr<const void>(
      retained, [](const void* pointer) {
        if (pointer) {
          CFRelease(pointer);
        }
      });
  frame.width = static_cast<int>(CVPixelBufferGetWidth(pixel_buffer));
  frame.height = static_cast<int>(CVPixelBufferGetHeight(pixel_buffer));
  frame.stride_y =
      static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
  if (CVPixelBufferGetPlaneCount(pixel_buffer) > 1) {
    frame.stride_uv =
        static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
  }
  frame.frame_index =
      state->captured_frames.fetch_add(1, std::memory_order_relaxed) + 1;
  frame.timestamp = now;

  {
    std::lock_guard<std::mutex> lock(state->config_mutex);
    frame.display_id = state->config.display_id;
  }

  ScreenFrameCallback callback;
  {
    // Callbacks are installed once before Start and remain immutable while
    // running; reading here is safe because Stop() joins the output queue.
    callback = state->on_frame;
  }
  if (callback) {
    callback(frame);
    state->delivered_frames.fetch_add(1, std::memory_order_relaxed);
  } else {
    state->dropped_frames.fetch_add(1, std::memory_order_relaxed);
  }
}

void ReportStreamError(const std::shared_ptr<ScreenCaptureState>& state,
                       NSError* error) {
  if (!state) {
    return;
  }
  if (!state->running.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  state->failed.store(true, std::memory_order_release);
  ScreenCaptureErrorCallback callback;
  {
    callback = state->on_error;
  }
  if (callback) {
    callback(MakeError(ScreenCaptureErrorCode::Failed,
                       "screen capture stream stopped: " +
                           DescribeNSError(error)));
  }
}

struct DisplayGeometry {
  CGDirectDisplayID display_id = 0;
  int pixel_width = 0;
  int pixel_height = 0;
  int output_width = 0;
  int output_height = 0;
};

bool ResolveDisplay(const neodesk::platform::ScreenCaptureConfig& config,
                    const std::vector<neodesk::platform::DisplayInfo>& displays,
                    DisplayGeometry* geometry,
                    ScreenCaptureError* error) {
  CGDirectDisplayID target = CGMainDisplayID();
  if (!config.display_id.empty()) {
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed =
        std::strtoul(config.display_id.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' ||
        parsed > std::numeric_limits<CGDirectDisplayID>::max()) {
      *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                         "display_id must be a decimal CGDirectDisplayID");
      return false;
    }
    target = static_cast<CGDirectDisplayID>(parsed);
  }

  const neodesk::platform::DisplayInfo* selected = nullptr;
  for (const auto& display : displays) {
    if (display.id == std::to_string(target)) {
      selected = &display;
      break;
    }
  }
  if (!selected) {
    *error = MakeError(ScreenCaptureErrorCode::NotFound,
                       "requested display is not available");
    return false;
  }

  int out_w = selected->pixel_width;
  int out_h = selected->pixel_height;
  if (out_w <= 0 || out_h <= 0) {
    *error = MakeError(ScreenCaptureErrorCode::Failed,
                       "display has invalid pixel dimensions");
    return false;
  }
  double scale = 1.0;
  if (config.max_width > 0) {
    scale = std::min(scale, static_cast<double>(config.max_width) / out_w);
  }
  if (config.max_height > 0) {
    scale = std::min(scale, static_cast<double>(config.max_height) / out_h);
  }
  out_w = static_cast<int>(std::lround(out_w * scale));
  out_h = static_cast<int>(std::lround(out_h * scale));
  out_w = std::max(2, out_w & ~1);
  out_h = std::max(2, out_h & ~1);

  geometry->display_id = target;
  geometry->pixel_width = selected->pixel_width;
  geometry->pixel_height = selected->pixel_height;
  geometry->output_width = out_w;
  geometry->output_height = out_h;
  return true;
}

bool ValidateConfig(const neodesk::platform::ScreenCaptureConfig& config,
                    ScreenCaptureError* error) {
  if (config.max_fps <= 0 || config.max_fps > 240) {
    *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_fps must be between 1 and 240");
    return false;
  }
  if (config.max_width < 0 || config.max_height < 0) {
    *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_width and max_height must be non-negative");
    return false;
  }
  if (config.pixel_format != ScreenFrameFormat::Nv12 &&
      config.pixel_format != ScreenFrameFormat::Bgra8) {
    *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "unsupported pixel format");
    return false;
  }
  if (config.max_width > 0 && config.max_width < 2) {
    *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_width must be at least 2 when set");
    return false;
  }
  if (config.max_height > 0 && config.max_height < 2) {
    *error = MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "max_height must be at least 2 when set");
    return false;
  }
  return true;
}

}  // namespace

@interface NeoScreenCaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithState:
    (std::shared_ptr<neodesk::platform::ScreenCaptureState>)state;
@end

@implementation NeoScreenCaptureOutput {
  std::shared_ptr<neodesk::platform::ScreenCaptureState> _state;
}

- (instancetype)initWithState:
    (std::shared_ptr<neodesk::platform::ScreenCaptureState>)state {
  self = [super init];
  if (self) {
    _state = std::move(state);
  }
  return self;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
  (void)stream;
  if (type != SCStreamOutputTypeScreen) {
    return;
  }
  DeliverSampleBuffer(_state, sampleBuffer);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  (void)stream;
  ReportStreamError(_state, error);
}

@end

namespace neodesk::platform {
namespace {

class MacScreenCapturer final : public ScreenCapturer {
 public:
  MacScreenCapturer() = default;
  ~MacScreenCapturer() override { Stop(); }

  ScreenCaptureResult<void> Start(const ScreenCaptureConfig& config,
                                  ScreenFrameCallback on_frame,
                                  ScreenCaptureErrorCallback on_error,
                                  ScreenCursorCallback) override {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (running_.load()) {
      return MakeError(ScreenCaptureErrorCode::InvalidState,
                       "screen capture is already running");
    }
    if (!on_frame) {
      return MakeError(ScreenCaptureErrorCode::InvalidArgument,
                       "frame callback must not be empty");
    }
    ScreenCaptureError error;
    if (!ValidateConfig(config, &error)) {
      return error;
    }
    if (!HasScreenCapturePermission()) {
      return MakeError(
          ScreenCaptureErrorCode::PermissionDenied,
          "Screen Recording permission is not granted for this process");
    }

    auto displays = ListDisplays();
    if (!displays) {
      return displays.error();
    }
    DisplayGeometry geometry;
    if (!ResolveDisplay(config, *displays, &geometry, &error)) {
      return error;
    }

    auto state = std::make_shared<ScreenCaptureState>();
    state->config = config;
    state->config.display_id = std::to_string(geometry.display_id);
    state->output_width = geometry.output_width;
    state->output_height = geometry.output_height;
    state->on_frame = std::move(on_frame);
    state->on_error = std::move(on_error);

    dispatch_queue_t queue =
        dispatch_queue_create("com.neodesk.hostd.screencapture",
                              DISPATCH_QUEUE_SERIAL);

    __block SCShareableContent* content = nil;
    __block NSError* content_error = nil;
    dispatch_semaphore_t content_sem = dispatch_semaphore_create(0);
    [SCShareableContent
        getShareableContentWithCompletionHandler:^(
            SCShareableContent* shareable_content, NSError* ns_error) {
          content = shareable_content;
          content_error = ns_error;
          dispatch_semaphore_signal(content_sem);
        }];
    const dispatch_time_t timeout =
        dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC);
    if (dispatch_semaphore_wait(content_sem, timeout) != 0) {
      return MakeError(ScreenCaptureErrorCode::Timeout,
                       "timed out enumerating shareable displays");
    }
    if (!content) {
      return MakeError(ScreenCaptureErrorCode::Failed,
                       "failed to enumerate shareable displays: " +
                           DescribeNSError(content_error));
    }

    SCDisplay* target_display = nil;
    for (SCDisplay* display in content.displays) {
      if (display.displayID == geometry.display_id) {
        target_display = display;
        break;
      }
    }
    if (!target_display) {
      return MakeError(ScreenCaptureErrorCode::NotFound,
                       "requested display is not shareable");
    }

    SCContentFilter* filter =
        [[SCContentFilter alloc] initWithDisplay:target_display
                                excludingWindows:@[]];
    SCStreamConfiguration* stream_config = [[SCStreamConfiguration alloc] init];
    stream_config.width = static_cast<size_t>(geometry.output_width);
    stream_config.height = static_cast<size_t>(geometry.output_height);
    stream_config.minimumFrameInterval =
        CMTimeMake(1, static_cast<int32_t>(config.max_fps));
    stream_config.pixelFormat =
        config.pixel_format == ScreenFrameFormat::Bgra8
            ? kCVPixelFormatType_32BGRA
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    stream_config.showsCursor = config.capture_cursor ? YES : NO;
    stream_config.queueDepth = 4;
    stream_config.capturesAudio = NO;

    NeoScreenCaptureOutput* output =
        [[NeoScreenCaptureOutput alloc] initWithState:state];
    SCStream* stream = [[SCStream alloc] initWithFilter:filter
                                          configuration:stream_config
                                               delegate:output];
    NSError* add_error = nil;
    if (![stream addStreamOutput:output
                            type:SCStreamOutputTypeScreen
              sampleHandlerQueue:queue
                           error:&add_error]) {
      return MakeError(ScreenCaptureErrorCode::Failed,
                       "failed to add screen stream output: " +
                           DescribeNSError(add_error));
    }

    state->running.store(true, std::memory_order_release);
    __block NSError* start_error = nil;
    dispatch_semaphore_t start_sem = dispatch_semaphore_create(0);
    [stream startCaptureWithCompletionHandler:^(NSError* ns_error) {
      start_error = ns_error;
      dispatch_semaphore_signal(start_sem);
    }];
    if (dispatch_semaphore_wait(start_sem, timeout) != 0 || start_error) {
      state->running.store(false, std::memory_order_release);
      NSError* remove_error = nil;
      [stream removeStreamOutput:output
                            type:SCStreamOutputTypeScreen
                           error:&remove_error];
      if (start_error) {
        return MakeError(ScreenCaptureErrorCode::Failed,
                         "failed to start screen capture: " +
                             DescribeNSError(start_error));
      }
      return MakeError(ScreenCaptureErrorCode::Timeout,
                       "timed out starting screen capture");
    }

    state_ = state;
    stream_ = stream;
    output_ = output;
    queue_ = queue;
    config_ = config;
    running_.store(true, std::memory_order_release);
    return {};
  }

  void Stop() override {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    running_.store(false, std::memory_order_release);
    if (state_) {
      state_->running.store(false, std::memory_order_release);
    }
    if (!stream_) {
      return;
    }
    @autoreleasepool {
      NSError* remove_error = nil;
      [stream_ removeStreamOutput:output_
                             type:SCStreamOutputTypeScreen
                            error:&remove_error];
      dispatch_semaphore_t stop_sem = dispatch_semaphore_create(0);
      [stream_ stopCaptureWithCompletionHandler:^(NSError* ns_error) {
        (void)ns_error;
        dispatch_semaphore_signal(stop_sem);
      }];
      dispatch_semaphore_wait(
          stop_sem, dispatch_time(DISPATCH_TIME_NOW, 5LL * NSEC_PER_SEC));
      if (queue_) {
        dispatch_sync(queue_, ^{
        });
      }
    }
    stream_ = nil;
    output_ = nil;
    queue_ = nil;
    // Keep state_ alive so Stats()/Config() remain queryable after Stop().
    if (state_) {
      state_->on_frame = {};
      state_->on_error = {};
    }
  }

  bool IsRunning() const override { return running_.load(); }

  ScreenCaptureConfig Config() const override {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    return config_;
  }

  ScreenCaptureStats Stats() const override {
    ScreenCaptureStats stats;
    std::shared_ptr<ScreenCaptureState> state;
    {
      std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
      state = state_;
    }
    if (!state) {
      return stats;
    }
    stats.captured_frames =
        state->captured_frames.load(std::memory_order_relaxed);
    stats.delivered_frames =
        state->delivered_frames.load(std::memory_order_relaxed);
    stats.dropped_frames =
        state->dropped_frames.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> config_lock(state->config_mutex);
    stats.width = state->output_width;
    stats.height = state->output_height;
    stats.configured_fps = state->config.max_fps;
    return stats;
  }

 private:
  mutable std::mutex lifecycle_mutex_;
  std::atomic<bool> running_{false};
  std::shared_ptr<ScreenCaptureState> state_;
  SCStream* stream_ = nil;
  NeoScreenCaptureOutput* output_ = nil;
  dispatch_queue_t queue_ = nil;
  ScreenCaptureConfig config_;
};

}  // namespace

ScreenCaptureResult<std::vector<DisplayInfo>> ListDisplays() {
  CGDirectDisplayID display_ids[32];
  uint32_t count = 0;
  const CGError result =
      CGGetActiveDisplayList(32, display_ids, &count);
  if (result != kCGErrorSuccess) {
    return MakeError(ScreenCaptureErrorCode::Failed,
                     "failed to enumerate displays from CoreGraphics");
  }
  if (count == 0) {
    return MakeError(ScreenCaptureErrorCode::NotFound,
                     "no active displays found");
  }
  std::vector<DisplayInfo> displays;
  displays.reserve(count);
  const CGDirectDisplayID main_display = CGMainDisplayID();
  for (uint32_t i = 0; i < count; ++i) {
    const CGDirectDisplayID display_id = display_ids[i];
    if (!CGDisplayIsActive(display_id)) {
      continue;
    }
    const CGRect bounds = CGDisplayBounds(display_id);
    int pixel_width = 0;
    int pixel_height = 0;
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id)) {
      pixel_width = static_cast<int>(CGDisplayModeGetPixelWidth(mode));
      pixel_height = static_cast<int>(CGDisplayModeGetPixelHeight(mode));
      CGDisplayModeRelease(mode);
    }
    if (pixel_width <= 0 || pixel_height <= 0) {
      pixel_width = static_cast<int>(CGDisplayPixelsWide(display_id));
      pixel_height = static_cast<int>(CGDisplayPixelsHigh(display_id));
    }
    DisplayInfo info;
    info.id = std::to_string(display_id);
    info.name = "Display " + info.id;
    info.x = static_cast<int>(std::lround(bounds.origin.x));
    info.y = static_cast<int>(std::lround(bounds.origin.y));
    info.width = static_cast<int>(std::lround(bounds.size.width));
    info.height = static_cast<int>(std::lround(bounds.size.height));
    info.pixel_width = pixel_width;
    info.pixel_height = pixel_height;
    info.scale_factor =
        info.width > 0 ? static_cast<double>(pixel_width) / info.width : 1.0;
    info.primary = display_id == main_display;
    displays.push_back(std::move(info));
  }
  if (displays.empty()) {
    return MakeError(ScreenCaptureErrorCode::NotFound,
                     "no active displays found");
  }
  return displays;
}

bool HasScreenCapturePermission() { return CGPreflightScreenCaptureAccess(); }

bool RequestScreenCapturePermission() {
  return CGRequestScreenCaptureAccess();
}

ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> CreateScreenCapturer() {
  return std::unique_ptr<ScreenCapturer>(std::make_unique<MacScreenCapturer>());
}

}  // namespace neodesk::platform
