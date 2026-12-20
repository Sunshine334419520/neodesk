#include <slint.h>

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include <dispatch/dispatch.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "platform/screen_capture.h"
#if NEODESK_HAS_NEORTC
#include "capture_loopback.h"
#endif
#include "platform/video_surface.h"
#include "video_demo.h"

// Helper implemented in slint_helper.mm (compiled without ARC).
void* NeoSlintAppKitViewRaw(slint::Window* window);

namespace {

constexpr int kTopBarLogicalHeight = 44;

slint::SharedString ToSharedString(const std::string& text) {
  return slint::SharedString(std::string_view(text.data(), text.size()));
}

// Decodes the video file with AVFoundation into NV12 CVPixelBuffers and
// submits them to the native VideoSurface (which coalesces to the latest frame).
class VideoDecoder {
 public:
  VideoDecoder(NSString* path, neodesk::platform::VideoSurface* surface)
      : path_(path), surface_(surface) {}

  ~VideoDecoder() { Stop(); }

  void Start() {
    if (running_.exchange(true)) {
      return;
    }
    if (worker_.joinable()) {
      worker_.join();
    }
    worker_ = std::thread([this] { DecodeLoop(); });
  }

  void Stop() {
    running_.store(false);
    if (worker_.joinable()) {
      worker_.join();
    }
  }

 private:
  void DecodeLoop() {
    while (running_.load()) {
      @autoreleasepool {
        AVURLAsset* asset =
            [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path_]
                                options:nil];
        NSArray<AVAssetTrack*>* tracks =
            [asset tracksWithMediaType:AVMediaTypeVideo];
        AVAssetTrack* track = tracks.firstObject;
        if (!track) {
          std::fprintf(stderr, "metal demo: no video track in file\n");
          running_.store(false);
          break;
        }
        const float fps =
            track.nominalFrameRate > 1.0f ? track.nominalFrameRate : 30.0f;
        const auto frame_duration =
            std::chrono::duration<double>(1.0 / static_cast<double>(fps));

        NSError* error = nil;
        AVAssetReader* reader = [[AVAssetReader alloc] initWithAsset:asset
                                                              error:&error];
        if (!reader) {
          std::fprintf(stderr, "metal demo: AVAssetReader error: %s\n",
                       error ? error.localizedDescription.UTF8String : "unknown");
          running_.store(false);
          break;
        }
        NSDictionary* settings = @{
          (id)kCVPixelBufferPixelFormatTypeKey :
              @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
          (id)kCVPixelBufferMetalCompatibilityKey : @YES
        };
        AVAssetReaderTrackOutput* output =
            [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                       outputSettings:settings];
        output.alwaysCopiesSampleData = NO;
        if (![reader canAddOutput:output]) {
          std::fprintf(stderr, "metal demo: cannot add track output\n");
          running_.store(false);
          break;
        }
        [reader addOutput:output];
        if (![reader startReading]) {
          std::fprintf(stderr, "metal demo: reader startReading failed\n");
          running_.store(false);
          break;
        }

        auto next_frame_time = std::chrono::steady_clock::now();
        while (running_.load()) {
          @autoreleasepool {
            CMSampleBufferRef sample = [output copyNextSampleBuffer];
            if (!sample) {
              break;
            }
            CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
            if (image && surface_) {
              neodesk::platform::NativeVideoFrame frame;
              frame.kind = neodesk::platform::NativeFrameKind::CvPixelBuffer;
              frame.handle = static_cast<const void*>(image);
              frame.width = static_cast<int>(CVPixelBufferGetWidth(image));
              frame.height = static_cast<int>(CVPixelBufferGetHeight(image));
              surface_->SubmitFrame(frame);
            }
            CFRelease(sample);
          }
          next_frame_time +=
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  frame_duration);
          std::this_thread::sleep_until(next_frame_time);
        }
        [reader cancelReading];
        if (!running_.load()) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
    }
  }

  NSString* path_;
  neodesk::platform::VideoSurface* surface_;
  std::atomic<bool> running_{false};
  std::thread worker_;
};

struct PresentationState {
  neodesk::platform::VideoSurface* surface = nullptr;
  slint::Window* slint_window = nullptr;
  VideoDemoWindow* window = nullptr;
  std::string video_path;
  std::shared_ptr<VideoDecoder> decoder;
  std::unique_ptr<neodesk::platform::ScreenCapturer> capturer;
#if NEODESK_HAS_NEORTC
  std::unique_ptr<CaptureLoopback> loopback;
#endif
  bool attached = false;
  bool status_updated = false;
};

void StartVideo(PresentationState* state, const std::string& path) {
  if (state->decoder) {
    state->decoder->Stop();
  }
  state->video_path = path;
  state->status_updated = false;
  NSString* ns_path = [NSString stringWithUTF8String:path.c_str()];
  state->decoder = std::make_shared<VideoDecoder>(ns_path, state->surface);
  state->window->set_status(
      ToSharedString(std::string("Loading ") + path));
  state->decoder->Start();
}

bool StartScreenCapture(PresentationState* state) {
  if (!neodesk::platform::HasScreenCapturePermission()) {
    if (!neodesk::platform::RequestScreenCapturePermission()) {
      const std::string message =
          "Screen Recording permission required: System Settings > Privacy & "
          "Security > Screen Recording";
      state->window->set_status(ToSharedString(message));
      std::fprintf(stderr, "metal capture: %s\n", message.c_str());
      return false;
    }
  }
  auto capturer_result = neodesk::platform::CreateScreenCapturer();
  if (!capturer_result) {
    state->window->set_status(
        ToSharedString("Screen capture error: " +
                       capturer_result.error().message));
    std::fprintf(stderr, "metal capture: create failed: %s\n",
                 capturer_result.error().message.c_str());
    return false;
  }
  neodesk::platform::ScreenCaptureConfig config;
  config.max_width = 1280;
  config.max_height = 720;
  config.max_fps = 30;
  auto* surface = state->surface;
  auto started = (*capturer_result)
                     ->Start(
                         config,
                         [surface](const neodesk::platform::ScreenFrame& frame) {
                           neodesk::platform::NativeVideoFrame native;
                           native.kind = frame.native_kind;
                           native.handle = frame.native_handle;
                           native.width = frame.width;
                           native.height = frame.height;
                           surface->SubmitFrame(native);
                         },
                         [](const neodesk::platform::ScreenCaptureError& err) {
                           std::fprintf(stderr, "metal capture error: %s\n",
                                        err.message.c_str());
                         });
  if (!started) {
    const std::string message =
        "Failed to start screen capture: " + started.error().message;
    state->window->set_status(ToSharedString(message));
    std::fprintf(stderr, "metal capture: %s\n", message.c_str());
    return false;
  }
  state->capturer = std::move(*capturer_result);
  state->video_path = "live screen capture";
  state->status_updated = false;
  state->window->set_status(ToSharedString("Live screen capture starting..."));
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  const char* video_path = nullptr;
  bool smoke = false;
  bool capture = false;
  bool loopback = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--smoke") == 0) {
      smoke = true;
    } else if (std::strcmp(argv[i], "--capture") == 0) {
      capture = true;
    } else if (std::strcmp(argv[i], "--loopback") == 0) {
      loopback = true;
    } else if (!video_path) {
      video_path = argv[i];
    }
  }

  slint::select_backend({.backend = "winit", .renderer = "skia"});

  auto window = VideoDemoWindow::create();
  window->set_status(
      ToSharedString("Select a local video file to play (loops)"));

  auto surface = neodesk::platform::CreateNativeVideoSurface();
  neodesk::platform::VideoSurfaceConfig surface_config;
  surface_config.top_inset_logical = kTopBarLogicalHeight;
  surface_config.fit = neodesk::platform::VideoFit::Contain;
  surface_config.vsync = true;
  surface->SetConfig(surface_config);

  PresentationState state;
  state.surface = surface.get();
  state.slint_window = &window->window();
  state.window = window.operator->();
  PresentationState* state_ptr = &state;

  window->on_open_video([state_ptr]() {
    dispatch_async(dispatch_get_main_queue(), ^{
      @autoreleasepool {
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = NO;
        // All files selectable (case-insensitive .mp4/.MP4, any container);
        // AVFoundation validates whether a video track exists.
        if ([panel runModal] == NSModalResponseOK && panel.URL &&
            panel.URL.path) {
          std::string path = panel.URL.path.UTF8String;
          if (!path.empty()) {
            StartVideo(state_ptr, path);
          }
        }
      }
    });
  });

#if NEODESK_HAS_NEORTC
  if (loopback) {
    state_ptr->loopback = CaptureLoopback::Start(
        *surface, [](const std::string& error) {
          std::fprintf(stderr, "metal loopback error: %s\n", error.c_str());
        });
    if (state_ptr->loopback) {
      state_ptr->video_path = "capture -> H264 loopback";
      state_ptr->status_updated = false;
      window->set_status(ToSharedString(
          "Loopback: ScreenCaptureKit -> NeoRtc H264 -> decode -> Metal"));
    } else {
      window->set_status(
          ToSharedString("Loopback failed to start (see stderr)"));
    }
  } else
#endif
  if (capture) {
    StartScreenCapture(state_ptr);
  } else if (video_path && *video_path) {
    StartVideo(state_ptr, video_path);
  }

  // Attach the native video surface once Slint's NSView exists.
  dispatch_queue_t main_queue = dispatch_get_main_queue();
  dispatch_source_t attach_timer =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, main_queue);
  dispatch_source_set_timer(
      attach_timer, dispatch_time(DISPATCH_TIME_NOW, 0),
      static_cast<uint64_t>(30) * NSEC_PER_MSEC, NSEC_PER_MSEC);
  dispatch_source_set_event_handler(attach_timer, ^{
    if (state_ptr->attached) {
      return;
    }
    NSView* view =
        (__bridge NSView*)NeoSlintAppKitViewRaw(state_ptr->slint_window);
    if (view && state_ptr->surface->Attach((__bridge void*)view)) {
      state_ptr->attached = true;
      std::fprintf(stderr, "metal demo: native video surface attached\n");
      dispatch_source_cancel(attach_timer);
    }
  });
  dispatch_resume(attach_timer);

  // Lightweight status update (no per-frame UI redraws).
  slint::Timer status_timer;
  status_timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(100), [&] {
    if (state.status_updated) {
      return;
    }
    const auto stats = surface->Stats();
    if (stats.submitted_frames == 0 || stats.width <= 0 || stats.height <= 0) {
      return;
    }
    state.status_updated = true;
    window->set_status(ToSharedString(
        (loopback
             ? std::string("Loopback H264  ")
             : (capture ? std::string("Capturing live screen  ")
                        : (std::string("Playing ") + state.video_path + "  "))) +
        std::to_string(stats.width) + "x" + std::to_string(stats.height) +
        "  (ScreenCaptureKit -> NeoRtc H264 -> decode -> Metal)"));
  });

  if (smoke) {
    slint::Timer::single_shot(std::chrono::milliseconds(2500), [] {
      slint::quit_event_loop();
    });
  }

  window->run();
  if (state.decoder) {
    state.decoder->Stop();
  }
#if NEODESK_HAS_NEORTC
  state.loopback.reset();
#endif
  if (state.capturer) {
    state.capturer->Stop();
    const auto capture_stats = state.capturer->Stats();
    std::fprintf(stderr,
                 "metal capture: stats captured=%llu delivered=%llu %dx%d\n",
                 static_cast<unsigned long long>(capture_stats.captured_frames),
                 static_cast<unsigned long long>(capture_stats.delivered_frames),
                 capture_stats.width, capture_stats.height);
    state.capturer.reset();
  }
  dispatch_source_cancel(attach_timer);
  status_timer.stop();
  const auto stats = surface->Stats();
  std::fprintf(stderr,
               "metal demo: stats submitted=%llu rendered=%llu dropped=%llu "
               "invisible=%llu timeout=%llu\n",
               static_cast<unsigned long long>(stats.submitted_frames),
               static_cast<unsigned long long>(stats.rendered_frames),
               static_cast<unsigned long long>(stats.dropped_frames),
               static_cast<unsigned long long>(stats.skipped_invisible_frames),
               static_cast<unsigned long long>(stats.drawable_timeout_frames));
  surface->Detach();
  surface.reset();
  std::fprintf(stderr, "metal demo: exited\n");
  return 0;
}
