#include "platform/input.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <set>
#include <utility>

#include "platform/input_mapping.h"

namespace neodesk::platform {
namespace {

constexpr std::uint8_t kShiftMask = 1u << 0;
constexpr std::uint8_t kCtrlMask = 1u << 1;
constexpr std::uint8_t kAltMask = 1u << 2;
constexpr std::uint8_t kMetaMask = 1u << 3;
constexpr std::uint8_t kCapsMask = 1u << 4;

CGEventFlags ToEventFlags(std::uint8_t modifiers) {
  CGEventFlags flags = 0;
  if (modifiers & kShiftMask) flags |= kCGEventFlagMaskShift;
  if (modifiers & kCtrlMask) flags |= kCGEventFlagMaskControl;
  if (modifiers & kAltMask) flags |= kCGEventFlagMaskAlternate;
  if (modifiers & kMetaMask) flags |= kCGEventFlagMaskCommand;
  if (modifiers & kCapsMask) flags |= kCGEventFlagMaskAlphaShift;
  return flags;
}

std::uint8_t ToModifiers(NSEventModifierFlags flags) {
  std::uint8_t modifiers = 0;
  if (flags & NSEventModifierFlagShift) modifiers |= kShiftMask;
  if (flags & NSEventModifierFlagControl) modifiers |= kCtrlMask;
  if (flags & NSEventModifierFlagOption) modifiers |= kAltMask;
  if (flags & NSEventModifierFlagCommand) modifiers |= kMetaMask;
  if (flags & NSEventModifierFlagCapsLock) modifiers |= kCapsMask;
  return modifiers;
}

InputError MakeError(InputErrorCode code, std::string message) {
  return InputError{code, std::move(message)};
}

bool ValidButton(MouseButton button) {
  const auto value = static_cast<std::uint8_t>(button);
  return value >= 1 && value <= 5;
}

class MacInputInjector final : public InputInjector {
 public:
  MacInputInjector()
      : bounds_(CGDisplayBounds(CGMainDisplayID())) {
    last_point_ = CGPointMake(CGRectGetMidX(bounds_), CGRectGetMidY(bounds_));
  }

  InputResult<void> InjectMouseMove(std::uint16_t normalized_x,
                              std::uint16_t normalized_y,
                              std::uint8_t modifiers,
                              std::uint8_t buttons) override {
    (void)buttons;
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const CGPoint point = MapPoint(normalized_x, normalized_y);
    last_point_ = point;
    PostMouseLocked(kCGEventMouseMoved, point, kCGMouseButtonLeft,
                    ToEventFlags(modifiers), 0);
    return {};
  }

  InputResult<void> InjectMouseButton(bool down, MouseButton button,
                                std::uint16_t normalized_x,
                                std::uint16_t normalized_y,
                                std::uint8_t modifiers,
                                std::uint8_t buttons) override {
    if (!ValidButton(button)) {
      return MakeError(InputErrorCode::InvalidArgument, "invalid mouse button");
    }
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const CGPoint point = MapPoint(normalized_x, normalized_y);
    last_point_ = point;
    const std::uint32_t button_number = static_cast<std::uint32_t>(button) - 1;
    CGMouseButton cg_button = kCGMouseButtonLeft;
    CGEventType type = kCGEventLeftMouseDown;
    switch (button) {
      case MouseButton::Left:
        cg_button = kCGMouseButtonLeft;
        type = down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
        break;
      case MouseButton::Right:
        cg_button = kCGMouseButtonRight;
        type = down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
        break;
      case MouseButton::Middle:
        cg_button = kCGMouseButtonCenter;
        type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        break;
      case MouseButton::Back:
      case MouseButton::Forward:
        cg_button = static_cast<CGMouseButton>(button_number);
        type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        break;
    }
    PostMouseLocked(type, point, cg_button, ToEventFlags(modifiers),
                    button_number);
    const std::uint8_t bit = 1u << button_number;
    if (down) {
      pressed_buttons_ |= bit;
    } else {
      pressed_buttons_ &= static_cast<std::uint8_t>(~bit);
    }
    (void)buttons;
    return {};
  }

  InputResult<void> InjectMouseWheel(std::int32_t delta_x, std::int32_t delta_y,
                               std::uint16_t normalized_x,
                               std::uint16_t normalized_y,
                               std::uint8_t modifiers,
                               std::uint8_t buttons) override {
    (void)buttons;
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const CGPoint point = MapPoint(normalized_x, normalized_y);
    last_point_ = point;
    CGEventRef event =
        CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 2,
                                      delta_y, delta_x);
    if (!event) {
      return MakeError(InputErrorCode::Failed, "failed to create wheel event");
    }
    CGEventSetFlags(event, ToEventFlags(modifiers));
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    return {};
  }

  InputResult<void> InjectMouseMoveRelative(std::int32_t delta_x,
                                            std::int32_t delta_y,
                                            std::uint8_t modifiers,
                                            std::uint8_t buttons) override {
    (void)buttons;
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    if (delta_x == 0 && delta_y == 0) {
      return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    CGPoint current = CurrentCursorPointLocked();
    current.x = std::clamp(current.x + static_cast<double>(delta_x),
                           bounds_.origin.x,
                           bounds_.origin.x + bounds_.size.width);
    current.y = std::clamp(current.y + static_cast<double>(delta_y),
                           bounds_.origin.y,
                           bounds_.origin.y + bounds_.size.height);
    last_point_ = current;
    PostMouseLocked(kCGEventMouseMoved, current, kCGMouseButtonLeft,
                    ToEventFlags(modifiers), 0);
    return {};
  }

  InputResult<void> InjectMouseButtonRelative(bool down, MouseButton button,
                                              std::uint8_t modifiers,
                                              std::uint8_t buttons) override {
    if (!ValidButton(button)) {
      return MakeError(InputErrorCode::InvalidArgument, "invalid mouse button");
    }
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const CGPoint point = CurrentCursorPointLocked();
    last_point_ = point;
    const std::uint32_t button_number = static_cast<std::uint32_t>(button) - 1;
    CGMouseButton cg_button = kCGMouseButtonLeft;
    CGEventType type = kCGEventLeftMouseDown;
    switch (button) {
      case MouseButton::Left:
        cg_button = kCGMouseButtonLeft;
        type = down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
        break;
      case MouseButton::Right:
        cg_button = kCGMouseButtonRight;
        type = down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
        break;
      case MouseButton::Middle:
        cg_button = kCGMouseButtonCenter;
        type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        break;
      case MouseButton::Back:
      case MouseButton::Forward:
        cg_button = static_cast<CGMouseButton>(button_number);
        type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        break;
    }
    PostMouseLocked(type, point, cg_button, ToEventFlags(modifiers),
                    button_number);
    const std::uint8_t bit = 1u << button_number;
    if (down) {
      pressed_buttons_ |= bit;
    } else {
      pressed_buttons_ &= static_cast<std::uint8_t>(~bit);
    }
    (void)buttons;
    return {};
  }

  InputResult<void> InjectMouseWheelRelative(std::int32_t delta_x,
                                             std::int32_t delta_y,
                                             std::uint8_t modifiers,
                                             std::uint8_t buttons) override {
    (void)buttons;
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    CGEventRef event =
        CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 2,
                                      delta_y, delta_x);
    if (!event) {
      return MakeError(InputErrorCode::Failed, "failed to create wheel event");
    }
    CGEventSetFlags(event, ToEventFlags(modifiers));
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
    return {};
  }

  InputResult<void> InjectKey(bool down, std::uint32_t hid_usage,
                        std::uint32_t text_codepoint,
                        std::uint8_t modifiers) override {
    if (!HasInputInjectionPermission()) {
      return MakeError(InputErrorCode::PermissionDenied,
                       "Accessibility permission is required for input injection");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    PostKeyLocked(down, hid_usage, text_codepoint, modifiers);
    if (down) {
      pressed_keys_.insert(hid_usage);
    } else {
      pressed_keys_.erase(hid_usage);
    }
    return {};
  }

  void ReleaseAll() override {
    if (!HasInputInjectionPermission()) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::uint32_t hid : pressed_keys_) {
      PostKeyLocked(false, hid, 0, 0);
    }
    pressed_keys_.clear();
    static constexpr MouseButton kButtons[] = {
        MouseButton::Left, MouseButton::Right, MouseButton::Middle,
        MouseButton::Back, MouseButton::Forward};
    for (MouseButton button : kButtons) {
      const std::uint8_t bit =
          1u << (static_cast<std::uint8_t>(button) - 1);
      if ((pressed_buttons_ & bit) == 0) {
        continue;
      }
      const std::uint32_t button_number =
          static_cast<std::uint32_t>(button) - 1;
      CGMouseButton cg_button = kCGMouseButtonLeft;
      CGEventType type = kCGEventLeftMouseUp;
      switch (button) {
        case MouseButton::Left:
          cg_button = kCGMouseButtonLeft;
          type = kCGEventLeftMouseUp;
          break;
        case MouseButton::Right:
          cg_button = kCGMouseButtonRight;
          type = kCGEventRightMouseUp;
          break;
        case MouseButton::Middle:
          cg_button = kCGMouseButtonCenter;
          type = kCGEventOtherMouseUp;
          break;
        case MouseButton::Back:
        case MouseButton::Forward:
          cg_button = static_cast<CGMouseButton>(button_number);
          type = kCGEventOtherMouseUp;
          break;
      }
      PostMouseLocked(type, last_point_, cg_button, 0, button_number);
    }
    pressed_buttons_ = 0;
  }

 private:
  CGPoint MapPoint(std::uint16_t normalized_x,
                   std::uint16_t normalized_y) const {
    const double fx = static_cast<double>(normalized_x) / 65535.0;
    const double fy = static_cast<double>(normalized_y) / 65535.0;
    return CGPointMake(bounds_.origin.x + fx * bounds_.size.width,
                       bounds_.origin.y + fy * bounds_.size.height);
  }

  CGPoint CurrentCursorPointLocked() const {
    CGEventRef event = CGEventCreate(nullptr);
    if (!event) {
      return last_point_;
    }
    const CGPoint point = CGEventGetLocation(event);
    CFRelease(event);
    return point;
  }

  void PostMouseLocked(CGEventType type, CGPoint point, CGMouseButton button,
                       CGEventFlags flags, std::uint32_t button_number) {
    CGEventRef event =
        CGEventCreateMouseEvent(nullptr, type, point, button);
    if (!event) {
      return;
    }
    CGEventSetFlags(event, flags);
    if (type == kCGEventOtherMouseDown || type == kCGEventOtherMouseUp) {
      CGEventSetIntegerValueField(event, kCGMouseEventButtonNumber,
                                  static_cast<std::int64_t>(button_number));
    }
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
  }

  void PostKeyLocked(bool down, std::uint32_t hid_usage,
                     std::uint32_t text_codepoint, std::uint8_t modifiers) {
    std::uint16_t mac_keycode = 0;
    const bool mapped = HidToMacKeyCode(hid_usage, &mac_keycode);
    if (mapped) {
      CGEventRef event = CGEventCreateKeyboardEvent(nullptr, mac_keycode, down);
      if (event) {
        CGEventSetFlags(event, ToEventFlags(modifiers));
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
      }
      return;
    }
    if (text_codepoint == 0) {
      return;
    }
    UniChar chars[2];
    CFIndex length = 0;
    if (text_codepoint <= 0xFFFF) {
      chars[0] = static_cast<UniChar>(text_codepoint);
      length = 1;
    } else if (text_codepoint <= 0x10FFFF) {
      const std::uint32_t value = text_codepoint - 0x10000;
      chars[0] = static_cast<UniChar>(0xD800 + (value >> 10));
      chars[1] = static_cast<UniChar>(0xDC00 + (value & 0x3FF));
      length = 2;
    } else {
      return;
    }
    CGEventRef event = CGEventCreateKeyboardEvent(nullptr, 0, down);
    if (!event) {
      return;
    }
    CGEventSetFlags(event, ToEventFlags(modifiers));
    CGEventKeyboardSetUnicodeString(event, length, chars);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
  }

  std::mutex mutex_;
  CGRect bounds_;
  CGPoint last_point_{0.0, 0.0};
  std::set<std::uint32_t> pressed_keys_;
  std::uint8_t pressed_buttons_ = 0;
};

class MacInputCapture final : public InputCapture {
 public:
  ~MacInputCapture() override { Stop(); }

  InputResult<void> Start(Callback on_event) override {
    if (!on_event) {
      return MakeError(InputErrorCode::InvalidArgument,
                       "input event callback must not be empty");
    }
    if (monitor_ != nil) {
      return MakeError(InputErrorCode::Failed,
                       "input capture already started");
    }
    callback_ = std::move(on_event);
    enabled_.store(false);
    NSEventMask mask =
        NSEventMaskMouseMoved | NSEventMaskLeftMouseDown |
        NSEventMaskLeftMouseUp | NSEventMaskLeftMouseDragged |
        NSEventMaskRightMouseDown | NSEventMaskRightMouseUp |
        NSEventMaskRightMouseDragged | NSEventMaskOtherMouseDown |
        NSEventMaskOtherMouseUp | NSEventMaskOtherMouseDragged |
        NSEventMaskScrollWheel | NSEventMaskKeyDown | NSEventMaskKeyUp |
        NSEventMaskFlagsChanged;
    MacInputCapture* self = this;
    monitor_ = [NSEvent
        addLocalMonitorForEventsMatchingMask:mask
                                     handler:^NSEvent*(NSEvent* event) {
                                       self->HandleEvent(event);
                                       return event;
                                     }];
    if (monitor_ == nil) {
      callback_ = nullptr;
      return MakeError(InputErrorCode::Failed,
                       "failed to install local event monitor");
    }
    for (NSWindow* window in NSApp.windows) {
      window.acceptsMouseMovedEvents = YES;
    }
    return {};
  }

  void Stop() override {
    SetRelativeMode(false);
    if (monitor_ != nil) {
      [NSEvent removeMonitor:monitor_];
      monitor_ = nil;
    }
    enabled_.store(false);
    callback_ = nullptr;
  }

  void SetEnabled(bool enabled) override { enabled_.store(enabled); }
  bool IsEnabled() const override { return enabled_.load(); }
  void SetRelativeMode(bool enabled) override {
    if (relative_mode_ == enabled) {
      return;
    }
    relative_mode_ = enabled;
    CGAssociateMouseAndMouseCursorPosition(enabled ? false : true);
  }
  void SetTargetWindow(void* native_window_view) override {
    NSView* view = native_window_view
                       ? (__bridge NSView*)native_window_view
                       : nil;
    target_window_ = view ? view.window : nil;
  }

 private:
  void HandleEvent(NSEvent* event) {
    if (!enabled_.load() || !callback_) {
      return;
    }
    @autoreleasepool {
      NSWindow* window = event.window ? event.window : NSApp.keyWindow;
      if (!window) {
        window = NSApp.mainWindow;
      }
      if (target_window_ && window != target_window_) {
        return;
      }
      NSView* content_view = window ? window.contentView : nil;
      if (!content_view) {
        return;
      }
      NSRect bounds = content_view.bounds;
      if (bounds.size.width <= 0 || bounds.size.height <= 0) {
        return;
      }
      const NSPoint location = [event locationInWindow];
      const double x = location.x - bounds.origin.x;
      const double y_top = bounds.size.height - (location.y - bounds.origin.y);
      CapturedInputEvent captured;
      const double event_seconds = event.timestamp;
      if (event_seconds > 0.0) {
        captured.timestamp_us = static_cast<std::uint64_t>(
            std::llround(event_seconds * 1000000.0));
      }
      captured.window_x = std::max(0.0, std::min(static_cast<double>(bounds.size.width), x));
      captured.window_y = std::max(0.0, std::min(static_cast<double>(bounds.size.height), y_top));
      captured.window_width = bounds.size.width;
      captured.window_height = bounds.size.height;
      if (event.type == NSEventTypeMouseMoved ||
          event.type == NSEventTypeLeftMouseDragged ||
          event.type == NSEventTypeRightMouseDragged ||
          event.type == NSEventTypeOtherMouseDragged) {
        captured.delta_x = event.deltaX;
        // NSEvent deltaY is positive when moving up; protocol uses y-down.
        captured.delta_y = -event.deltaY;
      }
      const NSEventModifierFlags flags =
          event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
      captured.modifiers = ToModifiers(flags);
      captured.buttons = buttons_;

      switch (event.type) {
        case NSEventTypeMouseMoved:
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeRightMouseDragged:
        case NSEventTypeOtherMouseDragged:
          captured.type = CapturedInputEvent::Type::MouseMove;
          break;
        case NSEventTypeLeftMouseDown:
        case NSEventTypeRightMouseDown:
        case NSEventTypeOtherMouseDown: {
          MouseButton button = MouseButton::Left;
          if (event.type == NSEventTypeRightMouseDown) {
            button = MouseButton::Right;
          } else if (event.type == NSEventTypeOtherMouseDown) {
            const NSInteger number = event.buttonNumber;
            button = number == 2   ? MouseButton::Middle
                     : number == 3 ? MouseButton::Back
                     : number == 4 ? MouseButton::Forward
                                   : MouseButton::Middle;
          }
          buttons_ |= static_cast<std::uint8_t>(
              1u << (static_cast<std::uint8_t>(button) - 1));
          captured.buttons = buttons_;
          captured.button = button;
          captured.type = CapturedInputEvent::Type::MouseButtonDown;
          break;
        }
        case NSEventTypeLeftMouseUp:
        case NSEventTypeRightMouseUp:
        case NSEventTypeOtherMouseUp: {
          MouseButton button = MouseButton::Left;
          if (event.type == NSEventTypeRightMouseUp) {
            button = MouseButton::Right;
          } else if (event.type == NSEventTypeOtherMouseUp) {
            const NSInteger number = event.buttonNumber;
            button = number == 2   ? MouseButton::Middle
                     : number == 3 ? MouseButton::Back
                     : number == 4 ? MouseButton::Forward
                                   : MouseButton::Middle;
          }
          buttons_ &= static_cast<std::uint8_t>(
              ~(1u << (static_cast<std::uint8_t>(button) - 1)));
          captured.buttons = buttons_;
          captured.button = button;
          captured.type = CapturedInputEvent::Type::MouseButtonUp;
          break;
        }
        case NSEventTypeScrollWheel: {
          const double dx = event.scrollingDeltaX;
          const double dy = event.scrollingDeltaY;
          if (event.hasPreciseScrollingDeltas) {
            captured.wheel_delta_x = static_cast<std::int32_t>(std::lround(dx));
            captured.wheel_delta_y = static_cast<std::int32_t>(std::lround(dy));
          } else {
            captured.wheel_delta_x = static_cast<std::int32_t>(std::lround(dx));
            captured.wheel_delta_y = static_cast<std::int32_t>(std::lround(dy));
          }
          if (captured.wheel_delta_x == 0 && captured.wheel_delta_y == 0) {
            return;
          }
          captured.type = CapturedInputEvent::Type::MouseWheel;
          break;
        }
        case NSEventTypeKeyDown:
        case NSEventTypeKeyUp: {
          captured.hid_usage = MacKeyCodeToHid(event.keyCode);
          NSString* characters = [event characters];
          if (characters.length > 0) {
            const unichar first = [characters characterAtIndex:0];
            if (CFStringIsSurrogateHighCharacter(first) &&
                characters.length > 1) {
              const unichar second = [characters characterAtIndex:1];
              captured.text_codepoint = CFStringGetLongCharacterForSurrogatePair(
                  first, second);
            } else if (!CFStringIsSurrogateLowCharacter(first)) {
              captured.text_codepoint = first;
            }
          }
          if (captured.hid_usage == 0 && captured.text_codepoint == 0) {
            return;
          }
          captured.type = event.type == NSEventTypeKeyDown
                              ? CapturedInputEvent::Type::KeyDown
                              : CapturedInputEvent::Type::KeyUp;
          break;
        }
        case NSEventTypeFlagsChanged: {
          const std::uint16_t keycode = event.keyCode;
          std::uint8_t flag_bit = 0;
          std::uint32_t hid = 0;
          NSEventModifierFlags flag = 0;
          switch (keycode) {
            case 0x38:
            case 0x3C:
              flag = NSEventModifierFlagShift;
              flag_bit = kShiftMask;
              hid = MacKeyCodeToHid(keycode);
              break;
            case 0x3B:
            case 0x3E:
              flag = NSEventModifierFlagControl;
              flag_bit = kCtrlMask;
              hid = MacKeyCodeToHid(keycode);
              break;
            case 0x3A:
            case 0x3D:
              flag = NSEventModifierFlagOption;
              flag_bit = kAltMask;
              hid = MacKeyCodeToHid(keycode);
              break;
            case 0x37:
            case 0x36:
              flag = NSEventModifierFlagCommand;
              flag_bit = kMetaMask;
              hid = MacKeyCodeToHid(keycode);
              break;
            case 0x39:
              flag = NSEventModifierFlagCapsLock;
              flag_bit = kCapsMask;
              hid = MacKeyCodeToHid(keycode);
              break;
            default:
              return;
          }
          if (hid == 0) {
            return;
          }
          const bool down = (flags & flag) != 0;
          captured.hid_usage = hid;
          captured.type = down ? CapturedInputEvent::Type::KeyDown
                               : CapturedInputEvent::Type::KeyUp;
          (void)flag_bit;
          break;
        }
        default:
          return;
      }
      if (callback_) {
        callback_(captured);
      }
    }
  }

  id monitor_ = nil;
  __weak NSWindow* target_window_ = nil;
  std::atomic<bool> enabled_{false};
  bool relative_mode_ = false;
  Callback callback_;
  std::uint8_t buttons_ = 0;
};

}  // namespace

bool HasInputInjectionPermission() { return CGPreflightPostEventAccess(); }

bool RequestInputInjectionPermission() { return CGRequestPostEventAccess(); }

bool HasInputCapturePermission() { return CGPreflightListenEventAccess(); }

bool RequestInputCapturePermission() { return CGRequestListenEventAccess(); }

InputResult<std::unique_ptr<InputInjector>> CreateInputInjector() {
  return std::unique_ptr<InputInjector>(new MacInputInjector());
}

InputResult<std::unique_ptr<InputCapture>> CreateInputCapture() {
  return std::unique_ptr<InputCapture>(new MacInputCapture());
}

}  // namespace neodesk::platform
