#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "neobase/result.h"
#include "platform/video_surface.h"

namespace neodesk::platform {

enum class ScreenCaptureErrorCode {
  InvalidArgument,
  InvalidState,
  PermissionDenied,
  NotFound,
  Unsupported,
  Timeout,
  Failed,
};

struct ScreenCaptureError {
  ScreenCaptureErrorCode code = ScreenCaptureErrorCode::Failed;
  std::string message;

  friend bool operator==(const ScreenCaptureError&, const ScreenCaptureError&) =
      default;
};

template <class T>
using ScreenCaptureResult = neobase::Result<T, ScreenCaptureError>;

enum class ScreenFrameFormat {
  Nv12,   // two-plane NV12 CVPixelBuffer (420v / 420f)
  Bgra8,  // packed BGRA8 CVPixelBuffer
};

struct DisplayInfo {
  // Platform identifier (macOS: decimal CGDirectDisplayID).
  std::string id;
  std::string name;
  // Desktop bounds in platform desktop coordinates (macOS: points; Windows:
  // physical pixels with a per-monitor DPI aware process).
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  // Native backing-store pixel dimensions.
  int pixel_width = 0;
  int pixel_height = 0;
  double scale_factor = 1.0;
  bool primary = false;
};

// One captured frame.
//
// The native handle is owned by buffer_ref; copy the ScreenFrame to extend
// the lifetime of the underlying CVPixelBuffer. The handle is borrowed for the
// duration of the callback if callers only inspect the frame synchronously.
//
// Windows DXGI capture with prefer_native_gpu_frames=true delivers a pooled
// D3D11 NV12 texture (NativeFrameKind::D3D11Texture): `native_handle` is an
// ID3D11Texture2D* kept alive by `buffer_ref`, `data` is null and stride
// fields are zero. If the native path is unavailable it falls back to CPU
// frames described below.
//
// CPU-backed frames set `data` to packed pixels owned by `buffer_ref`: for
// Bgra8 one BGRA8 image with `data_stride` bytes per row; for Nv12 the Y plane
// at `data` (stride_y) followed by the interleaved UV plane at
// data + stride_y * height (stride_uv, height/2 rows).
struct ScreenFrame {
  ScreenFrameFormat format = ScreenFrameFormat::Nv12;
  NativeFrameKind native_kind = NativeFrameKind::CvPixelBuffer;
  const void* native_handle = nullptr;
  std::shared_ptr<const void> buffer_ref;
  const std::uint8_t* data = nullptr;
  int data_stride = 0;
  int width = 0;
  int height = 0;
  int stride_y = 0;
  int stride_uv = 0;
  std::uint64_t frame_index = 0;
  // Host monotonic receive timestamp (steady_clock since epoch).
  std::chrono::microseconds timestamp{0};
  std::string display_id;
};

struct ScreenCaptureConfig {
  // Empty selects the primary display.
  std::string display_id;
  // Downscale cap in pixels; 0 disables the limit on that axis.
  int max_width = 1920;
  int max_height = 1080;
  int max_fps = 30;
  bool capture_cursor = true;
  ScreenFrameFormat pixel_format = ScreenFrameFormat::Nv12;
  // Windows DXGI: deliver pooled GPU-native D3D11 NV12 textures when the
  // VideoProcessor path and texture pool are available. When false, or when
  // the GPU path is unavailable / capture_cursor is enabled, CPU frames are
  // delivered as before.
  bool prefer_native_gpu_frames = false;
};

struct ScreenCaptureStats {
  std::uint64_t captured_frames = 0;
  std::uint64_t delivered_frames = 0;
  std::uint64_t dropped_frames = 0;
  int width = 0;
  int height = 0;
  double configured_fps = 0.0;
};

// Independent cursor update emitted by capturers that can report the pointer
// separately from the desktop image (Windows DXGI). Coordinates are in
// display-local pixels matching the oriented display; bgra is populated only
// when the shape changes (or on the first report).
struct ScreenCursor {
  bool visible = false;
  int x = 0;
  int y = 0;
  int display_width = 0;
  int display_height = 0;
  std::uint64_t shape_id = 0;
  int width = 0;
  int height = 0;
  int hotspot_x = 0;
  int hotspot_y = 0;
  std::vector<std::uint8_t> bgra;  // width * height * 4, straight alpha
};

using ScreenFrameCallback = std::function<void(const ScreenFrame& frame)>;
using ScreenCaptureErrorCallback =
    std::function<void(const ScreenCaptureError& error)>;
using ScreenCursorCallback = std::function<void(const ScreenCursor& cursor)>;

// Enumerates capturable displays without requiring Screen Recording permission.
ScreenCaptureResult<std::vector<DisplayInfo>> ListDisplays();

// Screen Recording TCC permission helpers (macOS; always true on Windows).
bool HasScreenCapturePermission();
// May display the system permission prompt on macOS; returns the immediate result.
bool RequestScreenCapturePermission();

// Abstract screen capturer. Start() is synchronous and validates/starts the
// stream; frame callbacks are delivered on the capturer's internal thread and
// must not block. Stop() must not be called from a frame/error callback.
class ScreenCapturer {
 public:
  virtual ~ScreenCapturer() = default;

  virtual ScreenCaptureResult<void> Start(
      const ScreenCaptureConfig& config, ScreenFrameCallback on_frame,
      ScreenCaptureErrorCallback on_error = {},
      ScreenCursorCallback on_cursor = {}) = 0;
  virtual void Stop() = 0;
  virtual bool IsRunning() const = 0;
  virtual ScreenCaptureConfig Config() const = 0;
  virtual ScreenCaptureStats Stats() const = 0;

  // Optional native GPU device used for native frames ("d3d11" on Windows).
  // Borrowed pointer; valid while the capturer is running. Empty/null when
  // frames are CPU-backed or unsupported.
  virtual std::string NativeDeviceType() const { return {}; }
  virtual void* NativeDeviceHandle() const { return nullptr; }
};

// Platform implementation (ScreenCaptureKit on macOS, DXGI Desktop Duplication
// on Windows). Other platforms return Unsupported until implemented.
ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> CreateScreenCapturer();

}  // namespace neodesk::platform
