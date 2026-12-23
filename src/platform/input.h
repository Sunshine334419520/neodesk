#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "neobase/result.h"

namespace neodesk::platform {

enum class InputErrorCode {
  InvalidArgument,
  PermissionDenied,
  Unsupported,
  Failed,
};

struct InputError {
  InputErrorCode code = InputErrorCode::Failed;
  std::string message;

  friend bool operator==(const InputError&, const InputError&) = default;
};

template <class T>
using InputResult = neobase::Result<T, InputError>;

enum class MouseButton : std::uint8_t {
  Left = 1,
  Right = 2,
  Middle = 3,
  Back = 4,
  Forward = 5,
};

// macOS: Accessibility (CGEventPost) permission. Windows: always true for a
// user-session process (UIPI still applies to elevated target windows).
bool HasInputInjectionPermission();
bool RequestInputInjectionPermission();
// Controller-side input capture permission (macOS: Input Monitoring /
// listen-event access). Local in-window capture works without it, but we
// request it automatically when control is requested/granted. Windows window
// subclass capture needs no permission and reports true.
bool HasInputCapturePermission();
bool RequestInputCapturePermission();

// Host-side input injector (macOS CGEventPost, Windows SendInput). Thread-safe.
class InputInjector {
 public:
  virtual ~InputInjector() = default;

  virtual InputResult<void> InjectMouseMove(std::uint16_t normalized_x,
                                      std::uint16_t normalized_y,
                                      std::uint8_t modifiers,
                                      std::uint8_t buttons) = 0;
  virtual InputResult<void> InjectMouseButton(bool down, MouseButton button,
                                        std::uint16_t normalized_x,
                                        std::uint16_t normalized_y,
                                        std::uint8_t modifiers,
                                        std::uint8_t buttons) = 0;
  virtual InputResult<void> InjectMouseWheel(std::int32_t delta_x,
                                       std::int32_t delta_y,
                                       std::uint16_t normalized_x,
                                       std::uint16_t normalized_y,
                                       std::uint8_t modifiers,
                                       std::uint8_t buttons) = 0;
  // Relative mouse mode (used by games / pointer-locked sessions). Deltas use
  // screen coordinates: positive x right, positive y down.
  virtual InputResult<void> InjectMouseMoveRelative(std::int32_t delta_x,
                                                    std::int32_t delta_y,
                                                    std::uint8_t modifiers,
                                                    std::uint8_t buttons) {
    (void)delta_x;
    (void)delta_y;
    (void)modifiers;
    (void)buttons;
    return InputError{InputErrorCode::Unsupported,
                      "relative mouse injection is not supported"};
  }
  virtual InputResult<void> InjectMouseButtonRelative(bool down,
                                                      MouseButton button,
                                                      std::uint8_t modifiers,
                                                      std::uint8_t buttons) {
    (void)down;
    (void)button;
    (void)modifiers;
    (void)buttons;
    return InputError{InputErrorCode::Unsupported,
                      "relative mouse injection is not supported"};
  }
  virtual InputResult<void> InjectMouseWheelRelative(std::int32_t delta_x,
                                                     std::int32_t delta_y,
                                                     std::uint8_t modifiers,
                                                     std::uint8_t buttons) {
    (void)delta_x;
    (void)delta_y;
    (void)modifiers;
    (void)buttons;
    return InputError{InputErrorCode::Unsupported,
                      "relative mouse injection is not supported"};
  }
  virtual InputResult<void> InjectKey(bool down, std::uint32_t hid_usage,
                                std::uint32_t text_codepoint,
                                std::uint8_t modifiers) = 0;
  // Releases any keys/buttons currently held down (lease revoke/disconnect).
  virtual void ReleaseAll() = 0;
};

InputResult<std::unique_ptr<InputInjector>> CreateInputInjector();

struct CapturedInputEvent {
  enum class Type {
    MouseMove,
    MouseButtonDown,
    MouseButtonUp,
    MouseWheel,
    KeyDown,
    KeyUp,
  };

  Type type = Type::MouseMove;
  // Optional OS event timestamp in microseconds on a monotonic clock; 0 when
  // unavailable (callers fall back to receipt time).
  std::uint64_t timestamp_us = 0;
  // Coordinates in points relative to the window content view top-left.
  double window_x = 0.0;
  double window_y = 0.0;
  double window_width = 0.0;
  double window_height = 0.0;
  // Relative movement delta for MouseMove events (positive x right, positive
  // y down). Only used in relative mouse mode.
  double delta_x = 0.0;
  double delta_y = 0.0;
  MouseButton button = MouseButton::Left;
  std::int32_t wheel_delta_x = 0;
  std::int32_t wheel_delta_y = 0;
  std::uint32_t hid_usage = 0;
  std::uint32_t text_codepoint = 0;
  std::uint8_t modifiers = 0;
  std::uint8_t buttons = 0;
};

// Controller-side local input capture (macOS NSEvent local monitor, Windows
// HWND subclass). Callbacks are invoked on the UI/main thread.
class InputCapture {
 public:
  using Callback = std::function<void(const CapturedInputEvent&)>;
  virtual ~InputCapture() = default;

  virtual InputResult<void> Start(Callback on_event) = 0;
  virtual void Stop() = 0;
  virtual void SetEnabled(bool enabled) = 0;
  virtual bool IsEnabled() const = 0;
  // Restricts capture to events from a specific native window view
  // (NSView* on macOS, HWND on Windows). Pass nullptr to capture from the key
  // window.
  virtual void SetTargetWindow(void* native_window_view) = 0;
  // Enables/disables pointer-locked relative mouse mode. Platforms should
  // disassociate/confine the local pointer while active.
  virtual void SetRelativeMode(bool enabled) { (void)enabled; }
};

InputResult<std::unique_ptr<InputCapture>> CreateInputCapture();

}  // namespace neodesk::platform
