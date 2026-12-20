#pragma once

#include <atomic>
#include <cstdint>

#include "neortc/error.h"
#include "neortc/video.h"
#include "platform/video_surface.h"

namespace neodesk::client {

// Maps a native neortc::VideoFrame to a borrowed platform::NativeVideoFrame.
// The returned handle is only valid while the source VideoFrame is alive.
// Native platform buffers and CPU I420 frames are supported; other CPU formats
// and unknown native handle types return NotSupported.
neortc::Result<platform::NativeVideoFrame> ToNativeVideoFrame(
    const neortc::VideoFrame& frame);

// VideoSink adapter that forwards decoded frames to a VideoSurface. Native
// platform frames and CPU I420 frames are submitted; other formats are skipped
// and counted.
class VideoSurfaceSink final : public neortc::VideoSink {
 public:
  struct Stats {
    std::uint64_t submitted_frames = 0;
    std::uint64_t skipped_frames = 0;
  };

  explicit VideoSurfaceSink(platform::VideoSurface& surface);

  void OnFrame(const neortc::VideoFrame& frame) override;
  Stats stats() const noexcept;

 private:
  platform::VideoSurface& surface_;
  std::atomic<std::uint64_t> submitted_frames_{0};
  std::atomic<std::uint64_t> skipped_frames_{0};
};

}  // namespace neodesk::client
