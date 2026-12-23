#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "protocol/input_event.h"

namespace {

using neodesk::protocol::DecodeInputEvent;
using neodesk::protocol::EncodeInputEvent;
using neodesk::protocol::ErrorCode;
using neodesk::protocol::InputEvent;
using neodesk::protocol::InputEventType;
using neodesk::protocol::MouseButton;
using neodesk::protocol::kButtonForwardMask;
using neodesk::protocol::kButtonLeftMask;
using neodesk::protocol::kButtonRightMask;
using neodesk::protocol::kInputEventVersion;
using neodesk::protocol::kModifierAlt;
using neodesk::protocol::kModifierCapsLock;
using neodesk::protocol::kModifierCtrl;
using neodesk::protocol::kModifierMeta;
using neodesk::protocol::kModifierShift;

InputEvent BaseEvent(InputEventType type) {
  InputEvent event;
  event.type = type;
  event.modifiers = kModifierShift | kModifierCtrl;
  event.buttons = kButtonLeftMask | kButtonRightMask;
  event.sequence = 0x01020304;
  event.timestamp_us = 0x0102030405060708ULL;
  event.x = 0x1234;
  event.y = 0xABCD;
  return event;
}

TEST(InputEventTest, MouseMoveGoldenBytes) {
  InputEvent event = BaseEvent(InputEventType::MouseMove);
  auto encoded = EncodeInputEvent(event);
  ASSERT_TRUE(encoded.has_value());
  const std::vector<std::uint8_t> expected = {
      kInputEventVersion, 1, static_cast<std::uint8_t>(kModifierShift | kModifierCtrl),
      static_cast<std::uint8_t>(kButtonLeftMask | kButtonRightMask),
      0x04, 0x03, 0x02, 0x01,
      0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
      0x34, 0x12, 0xCD, 0xAB,
  };
  EXPECT_EQ(*encoded, expected);

  auto decoded = DecodeInputEvent(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->type, InputEventType::MouseMove);
  EXPECT_EQ(decoded->modifiers, event.modifiers);
  EXPECT_EQ(decoded->buttons, event.buttons);
  EXPECT_EQ(decoded->sequence, event.sequence);
  EXPECT_EQ(decoded->timestamp_us, event.timestamp_us);
  EXPECT_EQ(decoded->x, event.x);
  EXPECT_EQ(decoded->y, event.y);
}

TEST(InputEventTest, MouseButtonEvents) {
  for (auto type :
       {InputEventType::MouseButtonDown, InputEventType::MouseButtonUp}) {
    InputEvent event = BaseEvent(type);
    event.button = MouseButton::Right;
    auto encoded = EncodeInputEvent(event);
    ASSERT_TRUE(encoded.has_value());
    ASSERT_EQ(encoded->size(), 24u);
    EXPECT_EQ((*encoded)[16], static_cast<std::uint8_t>(MouseButton::Right));
    EXPECT_EQ((*encoded)[17], 0);
    EXPECT_EQ((*encoded)[20], 0x34);
    EXPECT_EQ((*encoded)[22], 0xCD);

    auto decoded = DecodeInputEvent(*encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->type, type);
    EXPECT_EQ(decoded->button, MouseButton::Right);
    EXPECT_EQ(decoded->x, 0x1234);
    EXPECT_EQ(decoded->y, 0xABCD);
  }
}

TEST(InputEventTest, MouseWheelWithNegativeDeltas) {
  InputEvent event = BaseEvent(InputEventType::MouseWheel);
  event.wheel_delta_x = -1;
  event.wheel_delta_y = 120;
  auto encoded = EncodeInputEvent(event);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_EQ(encoded->size(), 32u);
  auto decoded = DecodeInputEvent(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->wheel_delta_x, -1);
  EXPECT_EQ(decoded->wheel_delta_y, 120);
  EXPECT_EQ(decoded->x, 0x1234);
  EXPECT_EQ(decoded->y, 0xABCD);
}

TEST(InputEventTest, KeyEvents) {
  for (auto type : {InputEventType::KeyDown, InputEventType::KeyUp}) {
    InputEvent event = BaseEvent(type);
    event.modifiers = kModifierAlt | kModifierMeta | kModifierCapsLock;
    event.key_code = 0x00070004;       // USB HID usage 'a'
    event.text_codepoint = 0x00000061; // 'a'
    auto encoded = EncodeInputEvent(event);
    ASSERT_TRUE(encoded.has_value());
    ASSERT_EQ(encoded->size(), 24u);
    auto decoded = DecodeInputEvent(*encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->type, type);
    EXPECT_EQ(decoded->modifiers, event.modifiers);
    EXPECT_EQ(decoded->key_code, 0x00070004u);
    EXPECT_EQ(decoded->text_codepoint, 0x61u);
  }
}

TEST(InputEventTest, EncodeRejectsInvalidFields) {
  InputEvent bad_modifier = BaseEvent(InputEventType::MouseMove);
  bad_modifier.modifiers = 0x80;
  auto r1 = EncodeInputEvent(bad_modifier);
  ASSERT_FALSE(r1.has_value());
  EXPECT_EQ(r1.error().code, ErrorCode::InvalidArgument);

  InputEvent bad_buttons = BaseEvent(InputEventType::MouseMove);
  bad_buttons.buttons = kButtonForwardMask | 0x40;
  auto r2 = EncodeInputEvent(bad_buttons);
  ASSERT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().code, ErrorCode::InvalidArgument);

  InputEvent bad_button = BaseEvent(InputEventType::MouseButtonDown);
  bad_button.button = static_cast<MouseButton>(0);
  auto r3 = EncodeInputEvent(bad_button);
  ASSERT_FALSE(r3.has_value());
  EXPECT_EQ(r3.error().code, ErrorCode::InvalidArgument);

  InputEvent unknown_type = BaseEvent(InputEventType::MouseMove);
  unknown_type.type = static_cast<InputEventType>(99);
  auto r4 = EncodeInputEvent(unknown_type);
  ASSERT_FALSE(r4.has_value());
  EXPECT_EQ(r4.error().code, ErrorCode::InvalidArgument);
}

TEST(InputEventTest, RelativeMouseEvents) {
  InputEvent move = BaseEvent(InputEventType::MouseMoveRelative);
  move.delta_x = -17;
  move.delta_y = 42;
  auto encoded = EncodeInputEvent(move);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_EQ(encoded->size(), 24u);
  auto decoded = DecodeInputEvent(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->type, InputEventType::MouseMoveRelative);
  EXPECT_EQ(decoded->delta_x, -17);
  EXPECT_EQ(decoded->delta_y, 42);

  for (auto type : {InputEventType::MouseButtonDownRelative,
                    InputEventType::MouseButtonUpRelative}) {
    InputEvent button = BaseEvent(type);
    button.button = MouseButton::Middle;
    auto button_bytes = EncodeInputEvent(button);
    ASSERT_TRUE(button_bytes.has_value());
    ASSERT_EQ(button_bytes->size(), 20u);
    auto button_decoded = DecodeInputEvent(*button_bytes);
    ASSERT_TRUE(button_decoded.has_value());
    EXPECT_EQ(button_decoded->type, type);
    EXPECT_EQ(button_decoded->button, MouseButton::Middle);
  }

  InputEvent wheel = BaseEvent(InputEventType::MouseWheelRelative);
  wheel.delta_x = 3;
  wheel.delta_y = -4;
  auto wheel_bytes = EncodeInputEvent(wheel);
  ASSERT_TRUE(wheel_bytes.has_value());
  auto wheel_decoded = DecodeInputEvent(*wheel_bytes);
  ASSERT_TRUE(wheel_decoded.has_value());
  EXPECT_EQ(wheel_decoded->delta_x, 3);
  EXPECT_EQ(wheel_decoded->delta_y, -4);
}

TEST(InputEventTest, DecodeRejectsInvalidBytes) {
  InputEvent event = BaseEvent(InputEventType::MouseMove);
  auto encoded = EncodeInputEvent(event);
  ASSERT_TRUE(encoded.has_value());

  // Too short.
  std::vector<std::uint8_t> short_bytes(encoded->begin(), encoded->begin() + 8);
  auto short_result = DecodeInputEvent(short_bytes);
  ASSERT_FALSE(short_result.has_value());
  EXPECT_EQ(short_result.error().code, ErrorCode::InvalidMessage);

  // Wrong version.
  auto bad_version = *encoded;
  bad_version[0] = 2;
  auto bad_version_result = DecodeInputEvent(bad_version);
  ASSERT_FALSE(bad_version_result.has_value());
  EXPECT_EQ(bad_version_result.error().code, ErrorCode::UnsupportedVersion);

  // Unknown type.
  auto bad_type = *encoded;
  bad_type[1] = 9;
  auto bad_type_result = DecodeInputEvent(bad_type);
  ASSERT_FALSE(bad_type_result.has_value());
  EXPECT_EQ(bad_type_result.error().code, ErrorCode::InvalidMessage);

  // Length mismatch: MouseMove is 20 bytes.
  auto too_long = *encoded;
  too_long.push_back(0);
  auto too_long_result = DecodeInputEvent(too_long);
  ASSERT_FALSE(too_long_result.has_value());
  EXPECT_EQ(too_long_result.error().code, ErrorCode::InvalidMessage);

  // Unknown modifier bits.
  auto bad_modifiers = *encoded;
  bad_modifiers[2] = 0x80;
  auto bad_modifiers_result = DecodeInputEvent(bad_modifiers);
  ASSERT_FALSE(bad_modifiers_result.has_value());
  EXPECT_EQ(bad_modifiers_result.error().code, ErrorCode::InvalidMessage);

  // Invalid button enum.
  InputEvent button = BaseEvent(InputEventType::MouseButtonDown);
  button.button = MouseButton::Left;
  auto button_encoded = EncodeInputEvent(button);
  ASSERT_TRUE(button_encoded.has_value());
  auto bad_button = *button_encoded;
  bad_button[16] = 6;
  auto bad_button_result = DecodeInputEvent(bad_button);
  ASSERT_FALSE(bad_button_result.has_value());
  EXPECT_EQ(bad_button_result.error().code, ErrorCode::InvalidMessage);

  // Non-zero reserved bytes.
  auto bad_reserved = *button_encoded;
  bad_reserved[18] = 1;
  auto bad_reserved_result = DecodeInputEvent(bad_reserved);
  ASSERT_FALSE(bad_reserved_result.has_value());
  EXPECT_EQ(bad_reserved_result.error().code, ErrorCode::InvalidMessage);

  // MouseWheel reserved bytes.
  InputEvent wheel = BaseEvent(InputEventType::MouseWheel);
  auto wheel_encoded = EncodeInputEvent(wheel);
  ASSERT_TRUE(wheel_encoded.has_value());
  auto bad_wheel_reserved = *wheel_encoded;
  bad_wheel_reserved[31] = 1;
  auto bad_wheel_result = DecodeInputEvent(bad_wheel_reserved);
  ASSERT_FALSE(bad_wheel_result.has_value());
  EXPECT_EQ(bad_wheel_result.error().code, ErrorCode::InvalidMessage);
}

}  // namespace
