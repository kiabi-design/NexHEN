/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

// Controller buttons and hotkey detection for the in-game menu.

#pragma once

#include <stdint.h>

namespace menu_input {

// ScePadData::buttons bits
inline constexpr uint32_t kL3 = 0x00000002;
inline constexpr uint32_t kR3 = 0x00000004;
inline constexpr uint32_t kOptions = 0x00000008;
inline constexpr uint32_t kUp = 0x00000010;
inline constexpr uint32_t kRight = 0x00000020;
inline constexpr uint32_t kDown = 0x00000040;
inline constexpr uint32_t kLeft = 0x00000080;
inline constexpr uint32_t kL2 = 0x00000100;
inline constexpr uint32_t kR2 = 0x00000200;
inline constexpr uint32_t kL1 = 0x00000400;
inline constexpr uint32_t kR1 = 0x00000800;
inline constexpr uint32_t kTriangle = 0x00001000;
inline constexpr uint32_t kCircle = 0x00002000;
inline constexpr uint32_t kCross = 0x00004000;
inline constexpr uint32_t kSquare = 0x00008000;
inline constexpr uint32_t kTouchpad = 0x00100000;

// Values of menu.preset
inline constexpr unsigned kPresetL3R3 = 0;
inline constexpr unsigned kPresetL3R3Double = 1;
inline constexpr unsigned kPresetL1R1 = 2;
inline constexpr unsigned kPresetL2R2 = 3;
inline constexpr unsigned kPresetCustom = 4;

inline constexpr unsigned kHoldMaxSeconds = 5;
inline constexpr unsigned kHotkeyMaxValue = 0x0010FFFF;
inline constexpr uint64_t kDoubleTapMs = 500;

struct Key {
  const char *id;
  uint32_t bit;
};

// The buttons a custom hotkey can be made of. PS and Share/Create are taken by
// the system, so they are not offered.
inline constexpr Key kKeys[] = {
    {"id_config_ingame_key_l3", kL3},
    {"id_config_ingame_key_r3", kR3},
    {"id_config_ingame_key_l1", kL1},
    {"id_config_ingame_key_r1", kR1},
    {"id_config_ingame_key_l2", kL2},
    {"id_config_ingame_key_r2", kR2},
    {"id_config_ingame_key_options", kOptions},
    {"id_config_ingame_key_touchpad", kTouchpad},
    {"id_config_ingame_key_up", kUp},
    {"id_config_ingame_key_down", kDown},
    {"id_config_ingame_key_left", kLeft},
    {"id_config_ingame_key_right", kRight},
    {"id_config_ingame_key_triangle", kTriangle},
    {"id_config_ingame_key_circle", kCircle},
    {"id_config_ingame_key_cross", kCross},
    {"id_config_ingame_key_square", kSquare},
};

template <typename Text> inline uint32_t key_bit(const Text &id) {
  for (const Key &key : kKeys)
    if (id == key.id)
      return key.bit;

  return 0;
}

// A custom hotkey needs at least two buttons, otherwise L3 + R3 is used.
inline uint32_t hotkey_mask(unsigned preset, uint32_t custom) {
  if (preset == kPresetL1R1)
    return kL1 | kR1;

  if (preset == kPresetL2R2)
    return kL2 | kR2;

  if (preset == kPresetCustom && __builtin_popcount(custom) >= 2)
    return custom;

  return kL3 | kR3;
}

// Feed it every pad sample; update() is true exactly once per activation.
class Combo {
public:
  bool update(uint32_t buttons, uint32_t mask, unsigned preset,
              uint32_t hold_ms, uint64_t now_ms) {
    if (!mask || (buttons & mask) != mask) {
      held_ = false;
      fired_ = false;
      return false;
    }

    const bool pressed = !held_;

    if (pressed) {
      held_ = true;
      since_ = now_ms;
    }

    if (preset == kPresetL3R3Double) {
      if (!pressed)
        return false;

      if (tapped_ && now_ms - tap_ <= kDoubleTapMs) {
        tapped_ = false;
        return true;
      }

      tapped_ = true;
      tap_ = now_ms;
      return false;
    }

    if (fired_ || now_ms - since_ < hold_ms)
      return false;

    fired_ = true;
    return true;
  }

private:
  bool held_ = false, fired_ = false, tapped_ = false;
  uint64_t since_ = 0, tap_ = 0;
};

} // namespace menu_input
