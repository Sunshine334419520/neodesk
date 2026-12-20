#pragma once

#include <functional>
#include <memory>
#include <string>

#include "platform/video_surface.h"

// Runs a local screen-capture -> NeoRtc (H264) -> decode -> VideoSurface
// loopback for the demo window.
class CaptureLoopback final {
 public:
  using ErrorCallback = std::function<void(const std::string&)>;

  static std::unique_ptr<CaptureLoopback> Start(
      neodesk::platform::VideoSurface& surface, ErrorCallback on_error);
  ~CaptureLoopback();

  CaptureLoopback(const CaptureLoopback&) = delete;
  CaptureLoopback& operator=(const CaptureLoopback&) = delete;

  struct Impl;

 private:
  explicit CaptureLoopback(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
