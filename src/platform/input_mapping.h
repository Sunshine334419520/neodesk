#pragma once

#include <cstdint>

namespace neodesk::platform {

// macOS virtual keycode <-> USB HID Usage ID (keyboard page 0x07).
std::uint32_t MacKeyCodeToHid(std::uint16_t mac_keycode);
bool HidToMacKeyCode(std::uint32_t hid_usage, std::uint16_t* mac_keycode);

}  // namespace neodesk::platform
