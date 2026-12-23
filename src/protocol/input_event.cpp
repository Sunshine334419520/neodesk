#include "protocol/input_event.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace neodesk::protocol {
namespace {

Error InvalidArgument(std::string message) {
  return Error{ErrorCode::InvalidArgument, std::move(message)};
}

Error InvalidMessage(std::string message) {
  return Error{ErrorCode::InvalidMessage, std::move(message)};
}

void WriteU8(std::vector<std::uint8_t>& out, std::uint8_t value) {
  out.push_back(value);
}
void WriteU16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value & 0xFF));
  out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
}
void WriteU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF));
  }
}
void WriteU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF));
  }
}
void WriteI32(std::vector<std::uint8_t>& out, std::int32_t value) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  WriteU32(out, bits);
}

std::uint16_t ReadU16(std::span<const std::uint8_t> bytes, std::size_t offset) {
  return static_cast<std::uint16_t>(bytes[offset]) |
         static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1])
                                    << 8);
}
std::uint32_t ReadU32(std::span<const std::uint8_t> bytes, std::size_t offset) {
  std::uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(bytes[offset + i]) << (8 * i);
  }
  return value;
}
std::uint64_t ReadU64(std::span<const std::uint8_t> bytes, std::size_t offset) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(bytes[offset + i]) << (8 * i);
  }
  return value;
}
std::int32_t ReadI32(std::span<const std::uint8_t> bytes, std::size_t offset) {
  const std::uint32_t bits = ReadU32(bytes, offset);
  std::int32_t value = 0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

bool ValidButton(MouseButton button) {
  switch (button) {
    case MouseButton::Left:
    case MouseButton::Right:
    case MouseButton::Middle:
    case MouseButton::Back:
    case MouseButton::Forward:
      return true;
  }
  return false;
}

std::size_t EncodedSize(InputEventType type) {
  switch (type) {
    case InputEventType::MouseMove:
      return 20;
    case InputEventType::MouseButtonDown:
    case InputEventType::MouseButtonUp:
      return 24;
    case InputEventType::MouseWheel:
      return 32;
    case InputEventType::KeyDown:
    case InputEventType::KeyUp:
      return 24;
    case InputEventType::MouseMoveRelative:
      return 24;
    case InputEventType::MouseButtonDownRelative:
    case InputEventType::MouseButtonUpRelative:
      return 20;
    case InputEventType::MouseWheelRelative:
      return 24;
  }
  return 0;
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeInputEvent(const InputEvent& event) {
  const std::size_t size = EncodedSize(event.type);
  if (size == 0) {
    return InvalidArgument("unknown input event type");
  }
  if ((event.modifiers & ~kKnownModifierMask) != 0) {
    return InvalidArgument("unknown modifier bits set");
  }
  if ((event.buttons & ~kKnownButtonMask) != 0) {
    return InvalidArgument("unknown mouse button bits set");
  }
  switch (event.type) {
    case InputEventType::MouseButtonDown:
    case InputEventType::MouseButtonUp:
    case InputEventType::MouseButtonDownRelative:
    case InputEventType::MouseButtonUpRelative:
      if (!ValidButton(event.button)) {
        return InvalidArgument("invalid mouse button");
      }
      break;
    default:
      break;
  }

  std::vector<std::uint8_t> out;
  out.reserve(size);
  WriteU8(out, kInputEventVersion);
  WriteU8(out, static_cast<std::uint8_t>(event.type));
  WriteU8(out, event.modifiers);
  WriteU8(out, event.buttons);
  WriteU32(out, event.sequence);
  WriteU64(out, event.timestamp_us);

  switch (event.type) {
    case InputEventType::MouseMove:
      WriteU16(out, event.x);
      WriteU16(out, event.y);
      break;
    case InputEventType::MouseButtonDown:
    case InputEventType::MouseButtonUp:
      WriteU8(out, static_cast<std::uint8_t>(event.button));
      WriteU8(out, 0);
      WriteU8(out, 0);
      WriteU8(out, 0);
      WriteU16(out, event.x);
      WriteU16(out, event.y);
      break;
    case InputEventType::MouseWheel:
      WriteI32(out, event.wheel_delta_x);
      WriteI32(out, event.wheel_delta_y);
      WriteU16(out, event.x);
      WriteU16(out, event.y);
      WriteU32(out, 0);
      break;
    case InputEventType::KeyDown:
    case InputEventType::KeyUp:
      WriteU32(out, event.key_code);
      WriteU32(out, event.text_codepoint);
      break;
    case InputEventType::MouseMoveRelative:
      WriteI32(out, event.delta_x);
      WriteI32(out, event.delta_y);
      break;
    case InputEventType::MouseButtonDownRelative:
    case InputEventType::MouseButtonUpRelative:
      WriteU8(out, static_cast<std::uint8_t>(event.button));
      WriteU8(out, 0);
      WriteU8(out, 0);
      WriteU8(out, 0);
      break;
    case InputEventType::MouseWheelRelative:
      WriteI32(out, event.delta_x);
      WriteI32(out, event.delta_y);
      break;
  }
  return out;
}

Result<InputEvent> DecodeInputEvent(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kInputEventHeaderBytes) {
    return InvalidMessage("input event too short");
  }
  if (bytes[0] != kInputEventVersion) {
    return Error{ErrorCode::UnsupportedVersion,
                 "unsupported input event version"};
  }
  const auto raw_type = static_cast<InputEventType>(bytes[1]);
  const std::size_t expected_size = EncodedSize(raw_type);
  if (expected_size == 0) {
    return InvalidMessage("unknown input event type");
  }
  if (bytes.size() != expected_size) {
    return InvalidMessage("input event length mismatch");
  }
  const auto modifiers = bytes[2];
  const auto buttons = bytes[3];
  if ((modifiers & ~kKnownModifierMask) != 0 ||
      (buttons & ~kKnownButtonMask) != 0) {
    return InvalidMessage("unknown modifier or button bits set");
  }

  InputEvent event;
  event.type = raw_type;
  event.modifiers = modifiers;
  event.buttons = buttons;
  event.sequence = ReadU32(bytes, 4);
  event.timestamp_us = ReadU64(bytes, 8);

  switch (event.type) {
    case InputEventType::MouseMove:
      event.x = ReadU16(bytes, 16);
      event.y = ReadU16(bytes, 18);
      break;
    case InputEventType::MouseButtonDown:
    case InputEventType::MouseButtonUp: {
      event.button = static_cast<MouseButton>(bytes[16]);
      if (!ValidButton(event.button)) {
        return InvalidMessage("invalid mouse button");
      }
      if (bytes[17] != 0 || bytes[18] != 0 || bytes[19] != 0) {
        return InvalidMessage("non-zero reserved bytes");
      }
      event.x = ReadU16(bytes, 20);
      event.y = ReadU16(bytes, 22);
      break;
    }
    case InputEventType::MouseWheel:
      event.wheel_delta_x = ReadI32(bytes, 16);
      event.wheel_delta_y = ReadI32(bytes, 20);
      event.x = ReadU16(bytes, 24);
      event.y = ReadU16(bytes, 26);
      if (ReadU32(bytes, 28) != 0) {
        return InvalidMessage("non-zero reserved bytes");
      }
      break;
    case InputEventType::KeyDown:
    case InputEventType::KeyUp:
      event.key_code = ReadU32(bytes, 16);
      event.text_codepoint = ReadU32(bytes, 20);
      break;
    case InputEventType::MouseMoveRelative:
      event.delta_x = ReadI32(bytes, 16);
      event.delta_y = ReadI32(bytes, 20);
      break;
    case InputEventType::MouseButtonDownRelative:
    case InputEventType::MouseButtonUpRelative: {
      event.button = static_cast<MouseButton>(bytes[16]);
      if (!ValidButton(event.button)) {
        return InvalidMessage("invalid mouse button");
      }
      if (bytes[17] != 0 || bytes[18] != 0 || bytes[19] != 0) {
        return InvalidMessage("non-zero reserved bytes");
      }
      break;
    }
    case InputEventType::MouseWheelRelative:
      event.delta_x = ReadI32(bytes, 16);
      event.delta_y = ReadI32(bytes, 20);
      break;
  }
  return event;
}

}  // namespace neodesk::protocol
