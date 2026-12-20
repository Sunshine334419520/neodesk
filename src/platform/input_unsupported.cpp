#include "platform/input.h"

namespace neodesk::platform {

bool HasInputInjectionPermission() { return false; }
bool RequestInputInjectionPermission() { return false; }
bool HasInputCapturePermission() { return false; }
bool RequestInputCapturePermission() { return false; }

InputResult<std::unique_ptr<InputInjector>> CreateInputInjector() {
  return InputError{InputErrorCode::Unsupported,
                    "input injection is not implemented on this platform yet"};
}

InputResult<std::unique_ptr<InputCapture>> CreateInputCapture() {
  return InputError{InputErrorCode::Unsupported,
                    "input capture is not implemented on this platform yet"};
}

}  // namespace neodesk::platform
