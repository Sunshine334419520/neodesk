#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "protocol/error.h"

namespace neodesk::protocol {

inline constexpr std::uint8_t kInputEventVersion = 1;
inline constexpr std::size_t kMaxInputEventBytes = 32;
inline constexpr std::size_t kInputEventHeaderBytes = 16;

enum class InputEventType : std::uint8_t {
  MouseMove = 1,
  MouseButtonDown = 2,
  MouseButtonUp = 3,
  MouseWheel = 4,
  KeyDown = 5,
  KeyUp = 6,
  MouseMoveRelative = 7,
  MouseButtonDownRelative = 8,
  MouseButtonUpRelative = 9,
  MouseWheelRelative = 10,
};

inline constexpr std::uint8_t kModifierShift = 1u << 0;
inline constexpr std::uint8_t kModifierCtrl = 1u << 1;
inline constexpr std::uint8_t kModifierAlt = 1u << 2;
inline constexpr std::uint8_t kModifierMeta = 1u << 3;
inline constexpr std::uint8_t kModifierCapsLock = 1u << 4;
inline constexpr std::uint8_t kKnownModifierMask = 0x1Fu;

inline constexpr std::uint8_t kButtonLeftMask = 1u << 0;
inline constexpr std::uint8_t kButtonRightMask = 1u << 1;
inline constexpr std::uint8_t kButtonMiddleMask = 1u << 2;
inline constexpr std::uint8_t kButtonBackMask = 1u << 3;
inline constexpr std::uint8_t kButtonForwardMask = 1u << 4;
inline constexpr std::uint8_t kKnownButtonMask = 0x1Fu;

enum class MouseButton : std::uint8_t {
  Left = 1,
  Right = 2,
  Middle = 3,
  Back = 4,
  Forward = 5,
};

// Binary input event (little-endian). See docs/protocol/v0.md section 5.
struct InputEvent {
  InputEventType type = InputEventType::MouseMove;
  std::uint8_t modifiers = 0;
  std::uint8_t buttons = 0;
  std::uint32_t sequence = 0;
  std::uint64_t timestamp_us = 0;

  // Mouse coordinates normalized to [0, 65535] over the remote virtual desktop.
  std::uint16_t x = 0;
  std::uint16_t y = 0;
  std::int32_t wheel_delta_x = 0;
  std::int32_t wheel_delta_y = 0;
  // Relative mouse deltas (screen coordinates: +x right, +y down).
  std::int32_t delta_x = 0;
  std::int32_t delta_y = 0;
  MouseButton button = MouseButton::Left;

  // Keyboard fields (v0 key_code = USB HID Usage ID).
  std::uint32_t key_code = 0;
  std::uint32_t text_codepoint = 0;
};

Result<std::vector<std::uint8_t>> EncodeInputEvent(const InputEvent& event);
Result<InputEvent> DecodeInputEvent(std::span<const std::uint8_t> bytes);

}  // namespace neodesk::protocol
