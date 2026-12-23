#include "platform/windows/win_util.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "platform/input.h"

namespace neodesk::platform {
namespace {

constexpr std::uint8_t kShiftMask = 1u << 0;
constexpr std::uint8_t kCtrlMask = 1u << 1;
constexpr std::uint8_t kAltMask = 1u << 2;
constexpr std::uint8_t kMetaMask = 1u << 3;
constexpr std::uint8_t kCapsMask = 1u << 4;

InputError MakeError(InputErrorCode code, std::string message) {
  return InputError{code, std::move(message)};
}

bool ValidButton(MouseButton button) {
  const auto value = static_cast<std::uint8_t>(button);
  return value >= 1 && value <= 5;
}

struct HidVk {
  std::uint16_t hid;
  std::uint16_t vk;
};

constexpr HidVk kHidVk[] = {
    {0x04, 'A'}, {0x05, 'B'}, {0x06, 'C'}, {0x07, 'D'}, {0x08, 'E'},
    {0x09, 'F'}, {0x0A, 'G'}, {0x0B, 'H'}, {0x0C, 'I'}, {0x0D, 'J'},
    {0x0E, 'K'}, {0x0F, 'L'}, {0x10, 'M'}, {0x11, 'N'}, {0x12, 'O'},
    {0x13, 'P'}, {0x14, 'Q'}, {0x15, 'R'}, {0x16, 'S'}, {0x17, 'T'},
    {0x18, 'U'}, {0x19, 'V'}, {0x1A, 'W'}, {0x1B, 'X'}, {0x1C, 'Y'},
    {0x1D, 'Z'},
    {0x1E, '1'}, {0x1F, '2'}, {0x20, '3'}, {0x21, '4'}, {0x22, '5'},
    {0x23, '6'}, {0x24, '7'}, {0x25, '8'}, {0x26, '9'}, {0x27, '0'},
    {0x28, VK_RETURN}, {0x29, VK_ESCAPE}, {0x2A, VK_BACK},
    {0x2B, VK_TAB}, {0x2C, VK_SPACE},
    {0x2D, VK_OEM_MINUS}, {0x2E, VK_OEM_PLUS}, {0x2F, VK_OEM_4},
    {0x30, VK_OEM_6}, {0x31, VK_OEM_5},
    {0x33, VK_OEM_1}, {0x34, VK_OEM_7}, {0x35, VK_OEM_3},
    {0x36, VK_OEM_COMMA}, {0x37, VK_OEM_PERIOD}, {0x38, VK_OEM_2},
    {0x39, VK_CAPITAL},
    {0x3A, VK_F1}, {0x3B, VK_F2}, {0x3C, VK_F3}, {0x3D, VK_F4},
    {0x3E, VK_F5}, {0x3F, VK_F6}, {0x40, VK_F7}, {0x41, VK_F8},
    {0x42, VK_F9}, {0x43, VK_F10}, {0x44, VK_F11}, {0x45, VK_F12},
    {0x46, VK_SNAPSHOT}, {0x47, VK_SCROLL}, {0x48, VK_PAUSE},
    {0x49, VK_INSERT}, {0x4A, VK_HOME}, {0x4B, VK_PRIOR},
    {0x4C, VK_DELETE}, {0x4D, VK_END}, {0x4E, VK_NEXT},
    {0x4F, VK_RIGHT}, {0x50, VK_LEFT}, {0x51, VK_DOWN}, {0x52, VK_UP},
    {0x53, VK_NUMLOCK}, {0x54, VK_DIVIDE}, {0x55, VK_MULTIPLY},
    {0x56, VK_SUBTRACT}, {0x57, VK_ADD}, {0x58, VK_RETURN},
    {0x59, VK_NUMPAD1}, {0x5A, VK_NUMPAD2}, {0x5B, VK_NUMPAD3},
    {0x5C, VK_NUMPAD4}, {0x5D, VK_NUMPAD5}, {0x5E, VK_NUMPAD6},
    {0x5F, VK_NUMPAD7}, {0x60, VK_NUMPAD8}, {0x61, VK_NUMPAD9},
    {0x62, VK_NUMPAD0}, {0x63, VK_DECIMAL},
    {0x64, VK_OEM_102}, {0x65, VK_APPS},
    {0x68, VK_F13}, {0x69, VK_F14}, {0x6A, VK_F15}, {0x6B, VK_F16},
    {0x6C, VK_F17}, {0x6D, VK_F18}, {0x6E, VK_F19}, {0x6F, VK_F20},
    {0x70, VK_F21}, {0x71, VK_F22}, {0x72, VK_F23}, {0x73, VK_F24},
    {0xE0, VK_LCONTROL}, {0xE1, VK_LSHIFT}, {0xE2, VK_LMENU},
    {0xE3, VK_LWIN}, {0xE4, VK_RCONTROL}, {0xE5, VK_RSHIFT},
    {0xE6, VK_RMENU}, {0xE7, VK_RWIN},
};

std::uint16_t VkFromHid(std::uint32_t hid_usage) {
  for (const auto& entry : kHidVk) {
    if (entry.hid == hid_usage) {
      return entry.vk;
    }
  }
  return 0;
}

std::uint32_t HidFromVk(UINT vk, UINT scan_code, bool extended) {
  switch (vk) {
    case VK_SHIFT:
      return scan_code == 0x36 ? 0xE5u : 0xE1u;
    case VK_LSHIFT:
      return 0xE1u;
    case VK_RSHIFT:
      return 0xE5u;
    case VK_CONTROL:
      return extended ? 0xE4u : 0xE0u;
    case VK_LCONTROL:
      return 0xE0u;
    case VK_RCONTROL:
      return 0xE4u;
    case VK_MENU:
      return extended ? 0xE6u : 0xE2u;
    case VK_LMENU:
      return 0xE2u;
    case VK_RMENU:
      return 0xE6u;
    case VK_LWIN:
      return 0xE3u;
    case VK_RWIN:
      return 0xE7u;
    case VK_RETURN:
      return extended ? 0x58u : 0x28u;
    case VK_INSERT:
      return extended ? 0x49u : 0x62u;
    case VK_DELETE:
      return extended ? 0x4Cu : 0x63u;
    case VK_HOME:
      return extended ? 0x4Au : 0x5Fu;
    case VK_END:
      return extended ? 0x4Du : 0x59u;
    case VK_PRIOR:
      return extended ? 0x4Bu : 0x61u;
    case VK_NEXT:
      return extended ? 0x4Eu : 0x5Bu;
    case VK_LEFT:
      return extended ? 0x50u : 0x5Cu;
    case VK_RIGHT:
      return extended ? 0x4Fu : 0x5Eu;
    case VK_UP:
      return extended ? 0x52u : 0x60u;
    case VK_DOWN:
      return extended ? 0x51u : 0x5Au;
    case VK_CLEAR:
      return extended ? 0u : 0x5Du;
    case VK_DIVIDE:
      return 0x54u;
    default:
      break;
  }
  for (const auto& entry : kHidVk) {
    if (entry.vk == vk && entry.hid < 0xE0) {
      return entry.hid;
    }
  }
  return 0;
}

std::uint8_t CurrentModifiers() {
  std::uint8_t modifiers = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000) modifiers |= kShiftMask;
  if (GetKeyState(VK_CONTROL) & 0x8000) modifiers |= kCtrlMask;
  if (GetKeyState(VK_MENU) & 0x8000) modifiers |= kAltMask;
  if ((GetKeyState(VK_LWIN) & 0x8000) |
      (GetKeyState(VK_RWIN) & 0x8000)) {
    modifiers |= kMetaMask;
  }
  if (GetKeyState(VK_CAPITAL) & 0x0001) modifiers |= kCapsMask;
  return modifiers;
}

std::uint32_t Utf16Units(std::uint32_t codepoint, WORD out[2]) {
  if (codepoint <= 0xFFFF) {
    out[0] = static_cast<WORD>(codepoint);
    return 1;
  }
  if (codepoint <= 0x10FFFF) {
    const std::uint32_t value = codepoint - 0x10000;
    out[0] = static_cast<WORD>(0xD800 + (value >> 10));
    out[1] = static_cast<WORD>(0xDC00 + (value & 0x3FF));
    return 2;
  }
  return 0;
}

class WinInputInjector final : public InputInjector {
 public:
  InputResult<void> InjectMouseMove(std::uint16_t normalized_x,
                                    std::uint16_t normalized_y, std::uint8_t,
                                    std::uint8_t) override {
    std::lock_guard<std::mutex> lock(mutex_);
    INPUT input = MouseMoveInput(normalized_x, normalized_y);
    return SendInputs(&input, 1);
  }

  InputResult<void> InjectMouseButton(bool down, MouseButton button,
                                      std::uint16_t normalized_x,
                                      std::uint16_t normalized_y, std::uint8_t,
                                      std::uint8_t) override {
    if (!ValidButton(button)) {
      return MakeError(InputErrorCode::InvalidArgument,
                       "invalid mouse button");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    INPUT inputs[2];
    inputs[0] = MouseMoveInput(normalized_x, normalized_y);
    inputs[1] = MouseButtonInput(down, button);
    const auto result = SendInputs(inputs, 2);
    if (result) {
      const std::uint8_t bit =
          static_cast<std::uint8_t>(1u << (static_cast<std::uint8_t>(button) - 1));
      if (down) {
        pressed_buttons_ |= bit;
      } else {
        pressed_buttons_ &= static_cast<std::uint8_t>(~bit);
      }
    }
    return result;
  }

  InputResult<void> InjectMouseWheel(std::int32_t delta_x, std::int32_t delta_y,
                                     std::uint16_t normalized_x,
                                     std::uint16_t normalized_y, std::uint8_t,
                                     std::uint8_t) override {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<INPUT> inputs;
    inputs.push_back(MouseMoveInput(normalized_x, normalized_y));
    if (delta_y != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_WHEEL;
      input.mi.mouseData = static_cast<DWORD>(delta_y * WHEEL_DELTA);
      inputs.push_back(input);
    }
    if (delta_x != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
      input.mi.mouseData = static_cast<DWORD>(delta_x * WHEEL_DELTA);
      inputs.push_back(input);
    }
    if (inputs.size() == 1) {
      return SendInputs(inputs.data(), 1);
    }
    return SendInputs(inputs.data(), static_cast<UINT>(inputs.size()));
  }

  InputResult<void> InjectMouseMoveRelative(std::int32_t delta_x,
                                            std::int32_t delta_y,
                                            std::uint8_t, std::uint8_t) override {
    if (delta_x == 0 && delta_y == 0) {
      return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = delta_x;
    input.mi.dy = delta_y;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    return SendInputs(&input, 1);
  }

  InputResult<void> InjectMouseButtonRelative(bool down, MouseButton button,
                                              std::uint8_t, std::uint8_t) override {
    if (!ValidButton(button)) {
      return MakeError(InputErrorCode::InvalidArgument,
                       "invalid mouse button");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    INPUT input = MouseButtonInput(down, button);
    const auto result = SendInputs(&input, 1);
    if (result) {
      const std::uint8_t bit =
          static_cast<std::uint8_t>(1u << (static_cast<std::uint8_t>(button) - 1));
      if (down) {
        pressed_buttons_ |= bit;
      } else {
        pressed_buttons_ &= static_cast<std::uint8_t>(~bit);
      }
    }
    return result;
  }

  InputResult<void> InjectMouseWheelRelative(std::int32_t delta_x,
                                             std::int32_t delta_y,
                                             std::uint8_t, std::uint8_t) override {
    std::vector<INPUT> inputs;
    if (delta_y != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_WHEEL;
      input.mi.mouseData = static_cast<DWORD>(delta_y * WHEEL_DELTA);
      inputs.push_back(input);
    }
    if (delta_x != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
      input.mi.mouseData = static_cast<DWORD>(delta_x * WHEEL_DELTA);
      inputs.push_back(input);
    }
    if (inputs.empty()) {
      return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return SendInputs(inputs.data(), static_cast<UINT>(inputs.size()));
  }

  InputResult<void> InjectKey(bool down, std::uint32_t hid_usage,
                              std::uint32_t text_codepoint,
                              std::uint8_t) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint16_t vk = VkFromHid(hid_usage);
    if (vk != 0) {
      const auto result = SendVirtualKey(static_cast<UINT>(vk), down,
                                         hid_usage == 0x58);
      if (result) {
        if (down) {
          pressed_hid_.insert(hid_usage);
        } else {
          pressed_hid_.erase(hid_usage);
        }
      }
      return result;
    }
    if (text_codepoint == 0) {
      return {};
    }
    WORD units[2] = {0, 0};
    const std::uint32_t count = Utf16Units(text_codepoint, units);
    if (count == 0) {
      return MakeError(InputErrorCode::InvalidArgument,
                       "invalid unicode code point");
    }
    std::vector<INPUT> inputs;
    inputs.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
      INPUT input{};
      input.type = INPUT_KEYBOARD;
      input.ki.wScan = units[i];
      input.ki.dwFlags = KEYEVENTF_UNICODE |
                         (down ? 0 : KEYEVENTF_KEYUP);
      inputs.push_back(input);
    }
    const auto result =
        SendInputs(inputs.data(), static_cast<UINT>(inputs.size()));
    if (result) {
      if (down) {
        pressed_text_.insert(text_codepoint);
      } else {
        pressed_text_.erase(text_codepoint);
      }
    }
    return result;
  }

  void ReleaseAll() override {
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::uint32_t hid : pressed_hid_) {
      (void)SendVirtualKey(VkFromHid(hid), false, hid == 0x58);
    }
    pressed_hid_.clear();
    for (std::uint32_t codepoint : pressed_text_) {
      WORD units[2] = {0, 0};
      const std::uint32_t count = Utf16Units(codepoint, units);
      for (std::uint32_t i = 0; i < count; ++i) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wScan = units[i];
        input.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        (void)SendInputs(&input, 1);
      }
    }
    pressed_text_.clear();
    static constexpr MouseButton kButtons[] = {
        MouseButton::Left, MouseButton::Right, MouseButton::Middle,
        MouseButton::Back, MouseButton::Forward};
    for (MouseButton button : kButtons) {
      const std::uint8_t bit =
          static_cast<std::uint8_t>(1u << (static_cast<std::uint8_t>(button) - 1));
      if ((pressed_buttons_ & bit) == 0) {
        continue;
      }
      INPUT input = MouseButtonInput(false, button);
      (void)SendInputs(&input, 1);
    }
    pressed_buttons_ = 0;
  }

 private:
  struct DesktopGeometry {
    RECT primary{};
    int virtual_x = 0;
    int virtual_y = 0;
    int virtual_w = 1;
    int virtual_h = 1;
  };

  static DesktopGeometry Geometry() {
    DesktopGeometry geometry;
    HMONITOR primary_monitor =
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(primary_monitor, &info)) {
      geometry.primary = info.rcMonitor;
    } else {
      geometry.primary = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
                              GetSystemMetrics(SM_CYSCREEN)};
    }
    geometry.virtual_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    geometry.virtual_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    geometry.virtual_w = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    geometry.virtual_h = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
    return geometry;
  }

  static INPUT MouseMoveInput(std::uint16_t normalized_x,
                              std::uint16_t normalized_y) {
    const DesktopGeometry geometry = Geometry();
    const double fx = static_cast<double>(normalized_x) / 65535.0;
    const double fy = static_cast<double>(normalized_y) / 65535.0;
    const double primary_w =
        std::max(1L, geometry.primary.right - geometry.primary.left);
    const double primary_h =
        std::max(1L, geometry.primary.bottom - geometry.primary.top);
    const double px = geometry.primary.left + fx * (primary_w - 1.0);
    const double py = geometry.primary.top + fy * (primary_h - 1.0);
    const double vx =
        (px - geometry.virtual_x) * 65535.0 / (geometry.virtual_w - 1.0);
    const double vy =
        (py - geometry.virtual_y) * 65535.0 / (geometry.virtual_h - 1.0);
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = static_cast<LONG>(
        std::clamp(std::lround(vx), 0L, 65535L));
    input.mi.dy = static_cast<LONG>(
        std::clamp(std::lround(vy), 0L, 65535L));
    input.mi.dwFlags =
        MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    return input;
  }

  static INPUT MouseButtonInput(bool down, MouseButton button) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    switch (button) {
      case MouseButton::Left:
        input.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        break;
      case MouseButton::Right:
        input.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        break;
      case MouseButton::Middle:
        input.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        break;
      case MouseButton::Back:
        input.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        input.mi.mouseData = XBUTTON1;
        break;
      case MouseButton::Forward:
        input.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        input.mi.mouseData = XBUTTON2;
        break;
    }
    return input;
  }

  static InputResult<void> SendInputs(const INPUT* inputs, UINT count) {
    if (count == 0) {
      return {};
    }
    const UINT sent = SendInput(count, const_cast<INPUT*>(inputs),
                                sizeof(INPUT));
    if (sent != count) {
      const DWORD error = GetLastError();
      return MakeError(InputErrorCode::Failed,
                       "SendInput failed: " + win::FormatHresult(
                                                  HRESULT_FROM_WIN32(error)));
    }
    return {};
  }

  static InputResult<void> SendVirtualKey(UINT vk, bool down,
                                          bool force_extended) {
    if (vk == 0) {
      return {};
    }
    const HKL layout = GetKeyboardLayout(0);
    const UINT vsc = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, layout);
    WORD scan = static_cast<WORD>(vsc & 0xFF);
    const bool extended =
        force_extended || ((vsc >> 8) == 0xE0) || ((vsc >> 8) == 0xE1);
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    if (scan != 0) {
      input.ki.wScan = scan;
      input.ki.dwFlags = KEYEVENTF_SCANCODE |
                         (extended ? KEYEVENTF_EXTENDEDKEY : 0) |
                         (down ? 0 : KEYEVENTF_KEYUP);
    } else {
      input.ki.wVk = static_cast<WORD>(vk);
      input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    }
    return SendInputs(&input, 1);
  }

  std::mutex mutex_;
  std::set<std::uint32_t> pressed_hid_;
  std::set<std::uint32_t> pressed_text_;
  std::uint8_t pressed_buttons_ = 0;
};

constexpr UINT_PTR kInputCaptureSubclassId = 0x4E44534B;  // 'NDSK'

class WinInputCapture final : public InputCapture {
 public:
  ~WinInputCapture() override { Stop(); }

  InputResult<void> Start(Callback on_event) override {
    if (!on_event) {
      return MakeError(InputErrorCode::InvalidArgument,
                       "input event callback must not be empty");
    }
    if (started_) {
      return MakeError(InputErrorCode::Failed,
                       "input capture already started");
    }
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback_ = std::move(on_event);
    }
    started_ = true;
    enabled_.store(false);
    buttons_ = 0;
    wheel_accum_x_ = 0;
    wheel_accum_y_ = 0;
    InstallSubclass();
    return {};
  }

  void Stop() override {
    SetRelativeMode(false);
    RemoveSubclass();
    started_ = false;
    enabled_.store(false);
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback_ = nullptr;
    }
  }

  void SetEnabled(bool enabled) override { enabled_.store(enabled); }

  bool IsEnabled() const override { return enabled_.load(); }

  void SetRelativeMode(bool enabled) override {
    relative_mode_.store(enabled);
    if (!enabled) {
      ClipCursor(nullptr);
      return;
    }
    if (target_ && IsWindow(target_)) {
      RECT client{};
      if (GetClientRect(target_, &client)) {
        POINT top_left{client.left, client.top};
        POINT bottom_right{client.right, client.bottom};
        ClientToScreen(target_, &top_left);
        ClientToScreen(target_, &bottom_right);
        RECT screen{top_left.x, top_left.y, bottom_right.x, bottom_right.y};
        ClipCursor(&screen);
        POINT center{(top_left.x + bottom_right.x) / 2,
                     (top_left.y + bottom_right.y) / 2};
        SetCursorPos(center.x, center.y);
      }
    }
  }

  void SetTargetWindow(void* native_window_view) override {
    HWND hwnd = reinterpret_cast<HWND>(native_window_view);
    if (hwnd == target_) {
      return;
    }
    if (started_) {
      RemoveSubclass();
    }
    target_ = hwnd;
    if (started_) {
      InstallSubclass();
    }
  }

 private:
  static LRESULT CALLBACK SubclassProc(HWND hwnd, UINT message, WPARAM wparam,
                                       LPARAM lparam, UINT_PTR id,
                                       DWORD_PTR ref_data) {
    auto* self = reinterpret_cast<WinInputCapture*>(ref_data);
    if (self && id == kInputCaptureSubclassId) {
      self->HandleMessage(hwnd, message, wparam, lparam);
      if (message == WM_NCDESTROY && self->target_ == hwnd) {
        self->subclassed_ = false;
        self->target_ = nullptr;
      }
    }
    return DefSubclassProc(hwnd, message, wparam, lparam);
  }

  void InstallSubclass() {
    if (!target_ || !IsWindow(target_) || subclassed_) {
      return;
    }
    if (SetWindowSubclass(target_, &SubclassProc, kInputCaptureSubclassId,
                          reinterpret_cast<DWORD_PTR>(this))) {
      subclassed_ = true;
    }
  }

  void RemoveSubclass() {
    if (subclassed_ && target_ && IsWindow(target_)) {
      RemoveWindowSubclass(target_, &SubclassProc, kInputCaptureSubclassId);
    }
    subclassed_ = false;
  }

  void HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (!enabled_.load()) {
      return;
    }
    Callback callback;
    {
      std::lock_guard<std::mutex> lock(callback_mutex_);
      callback = callback_;
    }
    if (!callback) {
      return;
    }
    RECT client{};
    if (!GetClientRect(hwnd, &client)) {
      return;
    }
    const double width = client.right - client.left;
    const double height = client.bottom - client.top;
    if (width <= 0.0 || height <= 0.0) {
      return;
    }
    auto fill_position = [&](CapturedInputEvent& event, POINT point) {
      event.window_x = std::clamp(static_cast<double>(point.x), 0.0, width);
      event.window_y = std::clamp(static_cast<double>(point.y), 0.0, height);
      event.window_width = width;
      event.window_height = height;
      event.timestamp_us = win::SteadyNowUs();
      event.modifiers = CurrentModifiers();
      event.buttons = buttons_;
    };

    switch (message) {
      case WM_MOUSEMOVE: {
        CapturedInputEvent event;
        event.type = CapturedInputEvent::Type::MouseMove;
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        fill_position(event, point);
        if (relative_mode_.load()) {
          const int center_x = static_cast<int>(width) / 2;
          const int center_y = static_cast<int>(height) / 2;
          const int dx = point.x - center_x;
          const int dy = point.y - center_y;
          if (dx == 0 && dy == 0) {
            break;
          }
          event.delta_x = static_cast<double>(dx);
          event.delta_y = static_cast<double>(dy);
          event.window_x = center_x;
          event.window_y = center_y;
          POINT center_screen{center_x, center_y};
          ClientToScreen(hwnd, &center_screen);
          SetCursorPos(center_screen.x, center_screen.y);
        }
        callback(event);
        break;
      }
      case WM_LBUTTONDOWN:
      case WM_LBUTTONUP:
      case WM_RBUTTONDOWN:
      case WM_RBUTTONUP:
      case WM_MBUTTONDOWN:
      case WM_MBUTTONUP:
      case WM_XBUTTONDOWN:
      case WM_XBUTTONUP: {
        MouseButton button = MouseButton::Left;
        const bool down = message == WM_LBUTTONDOWN ||
                          message == WM_RBUTTONDOWN ||
                          message == WM_MBUTTONDOWN ||
                          message == WM_XBUTTONDOWN;
        if (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP) {
          button = MouseButton::Left;
        } else if (message == WM_RBUTTONDOWN || message == WM_RBUTTONUP) {
          button = MouseButton::Right;
        } else if (message == WM_MBUTTONDOWN || message == WM_MBUTTONUP) {
          button = MouseButton::Middle;
        } else {
          const WORD xbutton = GET_XBUTTON_WPARAM(wparam);
          button = xbutton == XBUTTON1 ? MouseButton::Back
                                       : MouseButton::Forward;
        }
        const std::uint8_t bit =
            static_cast<std::uint8_t>(1u << (static_cast<std::uint8_t>(button) - 1));
        if (down) {
          buttons_ |= bit;
        } else {
          buttons_ &= static_cast<std::uint8_t>(~bit);
        }
        CapturedInputEvent event;
        event.type = down ? CapturedInputEvent::Type::MouseButtonDown
                          : CapturedInputEvent::Type::MouseButtonUp;
        event.button = button;
        fill_position(event, POINT{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
        callback(event);
        break;
      }
      case WM_MOUSEWHEEL:
      case WM_MOUSEHWHEEL: {
        POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd, &point);
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        std::int32_t lines = 0;
        if (message == WM_MOUSEWHEEL) {
          wheel_accum_y_ += delta;
          lines = wheel_accum_y_ / WHEEL_DELTA;
          wheel_accum_y_ -= lines * WHEEL_DELTA;
        } else {
          wheel_accum_x_ += delta;
          lines = wheel_accum_x_ / WHEEL_DELTA;
          wheel_accum_x_ -= lines * WHEEL_DELTA;
        }
        if (lines == 0) {
          break;
        }
        CapturedInputEvent event;
        event.type = CapturedInputEvent::Type::MouseWheel;
        if (message == WM_MOUSEWHEEL) {
          event.wheel_delta_y = lines;
        } else {
          event.wheel_delta_x = lines;
        }
        fill_position(event, point);
        callback(event);
        break;
      }
      case WM_KEYDOWN:
      case WM_SYSKEYDOWN:
      case WM_KEYUP:
      case WM_SYSKEYUP: {
        const UINT vk = static_cast<UINT>(wparam);
        if (vk == VK_PROCESSKEY) {
          break;
        }
        const UINT scan_code = static_cast<UINT>((lparam >> 16) & 0xFF);
        const bool extended = (lparam & (1LL << 24)) != 0;
        const std::uint32_t hid = HidFromVk(vk, scan_code, extended);
        if (hid == 0) {
          break;
        }
        const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
        CapturedInputEvent event;
        event.type = down ? CapturedInputEvent::Type::KeyDown
                          : CapturedInputEvent::Type::KeyUp;
        event.hid_usage = hid;
        fill_position(event, POINT{0, 0});
        callback(event);
        break;
      }
      default:
        break;
    }
  }

  std::mutex callback_mutex_;
  Callback callback_;
  std::atomic<bool> enabled_{false};
  std::atomic<bool> relative_mode_{false};
  bool started_ = false;
  bool subclassed_ = false;
  HWND target_ = nullptr;
  std::uint8_t buttons_ = 0;
  int wheel_accum_x_ = 0;
  int wheel_accum_y_ = 0;
};

}  // namespace

bool HasInputInjectionPermission() { return true; }

bool RequestInputInjectionPermission() { return true; }

bool HasInputCapturePermission() { return true; }

bool RequestInputCapturePermission() { return true; }

InputResult<std::unique_ptr<InputInjector>> CreateInputInjector() {
  return std::unique_ptr<InputInjector>(new WinInputInjector());
}

InputResult<std::unique_ptr<InputCapture>> CreateInputCapture() {
  return std::unique_ptr<InputCapture>(new WinInputCapture());
}

}  // namespace neodesk::platform
