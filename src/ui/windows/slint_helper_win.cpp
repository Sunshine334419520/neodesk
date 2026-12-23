#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <dwmapi.h>
#include <slint.h>

namespace {

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaUseImmersiveDarkModeBefore20H1 = 19;

}  // namespace

void* NeoSlintWin32HwndRaw(slint::Window* window) {
  if (!window) {
    return nullptr;
  }
  return static_cast<void*>(window->win32_hwnd());
}

bool NeoSlintConfigureWindow(slint::Window* window, bool dark, bool resizable) {
  if (!window) {
    return false;
  }
  HWND hwnd = window->win32_hwnd();
  if (!hwnd) {
    return false;
  }
  if (dark) {
    const BOOL enabled = TRUE;
    (void)DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &enabled,
                                sizeof(enabled));
    (void)DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkModeBefore20H1,
                                &enabled, sizeof(enabled));
  }
  if (resizable) {
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR desired = style | WS_THICKFRAME | WS_MAXIMIZEBOX;
    if (desired != style) {
      SetWindowLongPtrW(hwnd, GWL_STYLE, desired);
      SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                       SWP_FRAMECHANGED);
    }
  }
  return true;
}

void NeoSlintFocusWindow(slint::Window* window) {
  if (!window) {
    return;
  }
  HWND hwnd = window->win32_hwnd();
  if (!hwnd) {
    return;
  }
  if (IsIconic(hwnd)) {
    ShowWindow(hwnd, SW_RESTORE);
  }
  SetForegroundWindow(hwnd);
}

bool NeoSlintWindowIsActive(slint::Window* window) {
  if (!window) {
    return false;
  }
  HWND hwnd = window->win32_hwnd();
  return hwnd && GetForegroundWindow() == hwnd;
}
