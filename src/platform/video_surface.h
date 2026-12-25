#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace neodesk::platform {

enum class NativeFrameKind {
  CvPixelBuffer,  // macOS: CVPixelBufferRef (IOSurface-backed)
  CpuI420,        // CPU planar I420; surface copies/upload before returning
  D3D11Texture,   // Windows: ID3D11Texture2D*
  DmaBuf,         // Linux: DMA-BUF fd/descriptor (planned)
  CpuPacked,      // CPU packed pixels described by ScreenFrame::data
};

// Borrowed frame handle for one SubmitFrame() call. The surface retains or
// copies whatever it needs before returning. For CpuI420 the plane pointers
// are only valid during SubmitFrame().
struct NativeVideoFrame {
  NativeFrameKind kind = NativeFrameKind::CvPixelBuffer;
  const void* handle = nullptr;
  int width = 0;
  int height = 0;
  // Producer monotonic timestamp (microseconds) used to correlate the frame
  // with a later presentation callback; 0 if unknown. This is the time the
  // frame was submitted to the surface.
  std::uint64_t timestamp_us = 0;
  // Local monotonic timing propagated from the RTC receiver (microseconds).
  std::int64_t capture_timestamp_us = 0;
  std::int64_t receive_timestamp_us = 0;
  std::int64_t decode_start_us = 0;
  std::int64_t decode_finish_us = 0;

  // Optional native subresource/slice index (Windows D3D11 texture arrays;
  // 0 for regular single-slice textures).
  int subresource = 0;

  // CpuI420 planes.
  const uint8_t* y = nullptr;
  const uint8_t* u = nullptr;
  const uint8_t* v = nullptr;
  int stride_y = 0;
  int stride_u = 0;
  int stride_v = 0;
};

enum class VideoFit {
  Contain,  // letterbox inside the content area (preserve aspect)
  Cover,    // fill the content area, cropping overflow (preserve aspect)
  Fill,     // stretch to the content area
};

struct VideoSurfaceConfig {
  // Insets in logical/Slint pixels (e.g. reserve a top bar for Slint UI).
  int top_inset_logical = 0;
  int right_inset_logical = 0;
  int bottom_inset_logical = 0;
  int left_inset_logical = 0;
  VideoFit fit = VideoFit::Contain;
  bool vsync = true;
};

// Invoked when the GPU has actually presented a frame. Platform backends emit
// this from a naturally cross-platform completion primitive (Metal command
// buffer completion, D3D fence, Vulkan fence/swapchain). Callback may run on a
// backend thread; implementations must be thread-safe.
struct PresentedFrameInfo {
  std::uint64_t frame_timestamp_us = 0;
  std::int64_t presented_at_us = 0;
  std::int64_t capture_timestamp_us = 0;
  std::int64_t receive_timestamp_us = 0;
  std::int64_t decode_start_us = 0;
  std::int64_t decode_finish_us = 0;
};

struct VideoSurfaceStats {
  std::uint64_t submitted_frames = 0;
  std::uint64_t rendered_frames = 0;
  std::uint64_t dropped_frames = 0;
  std::uint64_t skipped_invisible_frames = 0;
  std::uint64_t drawable_timeout_frames = 0;
  int width = 0;
  int height = 0;
};

// Native GPU video surface composited behind the transparent Slint UI.
//
// Threading:
//  - SubmitFrame() is thread-safe and coalesces to the newest frame.
//  - Attach()/Detach()/SetConfig() must be called on the UI/main thread.
//  - Callbacks never block the submitting (decode) thread.
class VideoSurface {
 public:
  virtual ~VideoSurface() = default;

  // native_window_view: platform native view (NSView* on macOS, HWND on
  // Windows). Idempotent.
  virtual bool Attach(void* native_window_view) = 0;
  virtual void Detach() = 0;
  virtual bool IsAttached() const = 0;

  virtual void SubmitFrame(const NativeVideoFrame& frame) = 0;

  virtual void SetConfig(const VideoSurfaceConfig& config) = 0;
  virtual VideoSurfaceConfig Config() const = 0;

  using PresentationCallback = std::function<void(const PresentedFrameInfo&)>;
  virtual void SetPresentationCallback(PresentationCallback callback) {
    (void)callback;
  }

  virtual VideoSurfaceStats Stats() const = 0;

  // Optional native GPU device backing this surface ("d3d11" on Windows).
  // Borrowed pointer; valid while the surface stays attached with the same
  // device. Used by the app to configure zero-copy hardware codecs.
  virtual std::string NativeDeviceType() const { return {}; }
  virtual void* NativeDeviceHandle() const { return nullptr; }
};

// Platform native implementation (Metal on macOS, D3D11 on Windows).
std::unique_ptr<VideoSurface> CreateNativeVideoSurface();

}  // namespace neodesk::platform
