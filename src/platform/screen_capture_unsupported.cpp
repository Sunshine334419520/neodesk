#include "platform/screen_capture.h"

namespace neodesk::platform {
namespace {

ScreenCaptureError Unsupported() {
  return ScreenCaptureError{
      ScreenCaptureErrorCode::Unsupported,
      "screen capture is not implemented on this platform yet"};
}

}  // namespace

ScreenCaptureResult<std::vector<DisplayInfo>> ListDisplays() {
  return Unsupported();
}

bool HasScreenCapturePermission() { return false; }

bool RequestScreenCapturePermission() { return false; }

ScreenCaptureResult<std::unique_ptr<ScreenCapturer>> CreateScreenCapturer() {
  return Unsupported();
}

}  // namespace neodesk::platform
