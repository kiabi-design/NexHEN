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

#pragma once

#include <cstdint>
#include <functional>

#ifdef __cplusplus
extern "C" {
#endif

// Pad button bitmasks (PS4/PS5 standard)
#define SCE_PAD_BUTTON_SELECT     0x00000001
#define SCE_PAD_BUTTON_L3         0x00000002
#define SCE_PAD_BUTTON_R3         0x00000004
#define SCE_PAD_BUTTON_START      0x00000008
#define SCE_PAD_BUTTON_UP         0x00000010
#define SCE_PAD_BUTTON_RIGHT      0x00000020
#define SCE_PAD_BUTTON_DOWN       0x00000040
#define SCE_PAD_BUTTON_LEFT       0x00000080
#define SCE_PAD_BUTTON_L2         0x00000100
#define SCE_PAD_BUTTON_R2         0x00000200
#define SCE_PAD_BUTTON_L1         0x00000400
#define SCE_PAD_BUTTON_R1         0x00000800
#define SCE_PAD_BUTTON_TRIANGLE   0x00001000
#define SCE_PAD_BUTTON_CIRCLE     0x00002000
#define SCE_PAD_BUTTON_CROSS      0x00004000
#define SCE_PAD_BUTTON_SQUARE     0x00008000
#define SCE_PAD_BUTTON_PS         0x00010000
#define SCE_PAD_BUTTON_TOUCHPAD   0x00020000

// Hotkey presets
typedef enum {
    PAD_HOTKEY_L3_R3_HOLD = 0,    // L3 + R3 held (default)
    PAD_HOTKEY_L3_R3_TAP,         // L3 + R3 double tap
    PAD_HOTKEY_L1_R1_HOLD,        // L1 + R1 held
    PAD_HOTKEY_L2_R2_HOLD,        // L2 + R2 held
    PAD_HOTKEY_CUSTOM             // Custom combination
} PadHotkeyPreset;

// Menu state
typedef enum {
    PAD_MENU_INERT = 0,    // Not active, not ready
    PAD_MENU_READY,        // Hotkey detected, waiting for release
    PAD_MENU_ACTIVE,       // Menu is open
    PAD_MENU_LIMITED       // Limited functionality
} PadMenuState;

// Pad data structure (matches ScePadData)
typedef struct {
    uint32_t buttons;
    uint8_t lx, ly;
    uint8_t rx, ry;
    uint8_t lt, rt;
    uint8_t reserved[6];
} PadData;

// Configuration for the pad menu
typedef struct {
    uint32_t hotkey_buttons;    // Buttons that trigger the menu
    uint32_t hold_ms;           // Hold time in milliseconds (0 = tap)
    bool enabled;               // Whether the menu system is enabled
    bool swallow_input;         // Swallow input while menu is open
    PadHotkeyPreset preset;     // Preset used
} PadMenuConfig;

// Callback when menu state changes
typedef void (*PadMenuStateCallback)(PadMenuState state, void *user_data);

// Initialize pad hooks
// Returns true on success
bool pad_hooks_init(PadMenuStateCallback callback = nullptr, void *user_data = nullptr);

// Shutdown pad hooks
void pad_hooks_shutdown();

// Process pad input - call this from the hooked scePadReadState/Read
// Returns true if input was swallowed (menu is open)
bool pad_menu_step(const PadData *pad_data, uint64_t timestamp_ms);

// Get current menu state
PadMenuState pad_menu_get_state();

// Check if menu is currently open
bool pad_menu_is_open();

// Re-read the menu settings from config.ini (call after menu.* changed)
void pad_hooks_reload_config();

// Set menu hotkey configuration
void pad_menu_set_hotkey(uint32_t buttons, uint32_t hold_ms, PadHotkeyPreset preset);

// Get current hotkey configuration
void pad_menu_get_config(PadMenuConfig *config);

// Set menu enabled/disabled
void pad_menu_set_enabled(bool enabled);

// Notify that game process has changed (for re-hooking)
void pad_hooks_on_game_change(pid_t new_pid);

#ifdef __cplusplus
}
#endif

// C++ API
#ifdef __cplusplus
namespace pad_hooks {

struct HotkeyCombo {
    uint32_t buttons = 0;
    uint32_t hold_ms = 3000;
    PadHotkeyPreset preset = PAD_HOTKEY_L3_R3_HOLD;
    
    bool operator==(const HotkeyCombo& other) const {
        return buttons == other.buttons && hold_ms == other.hold_ms && preset == other.preset;
    }
    bool operator!=(const HotkeyCombo& other) const { return !(*this == other); }
};

inline const char* hotkey_preset_name(PadHotkeyPreset preset) {
    switch (preset) {
        case PAD_HOTKEY_L3_R3_HOLD: return "L3 + R3 (Hold 3s)";
        case PAD_HOTKEY_L3_R3_TAP: return "L3 + R3 (Double Tap)";
        case PAD_HOTKEY_L1_R1_HOLD: return "L1 + R1 (Hold 3s)";
        case PAD_HOTKEY_L2_R2_HOLD: return "L2 + R2 (Hold 3s)";
        case PAD_HOTKEY_CUSTOM: return "Custom";
        default: return "Unknown";
    }
}

inline const char* menu_state_name(PadMenuState state) {
    switch (state) {
        case PAD_MENU_INERT: return "Inert";
        case PAD_MENU_READY: return "Ready";
        case PAD_MENU_ACTIVE: return "Active";
        case PAD_MENU_LIMITED: return "Limited";
        default: return "Unknown";
    }
}

} // namespace pad_hooks
#endif
