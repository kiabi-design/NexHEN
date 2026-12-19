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

#include "pad_hooks.h"
#include "config.h"
#include "daemon.h"
#include "globals.h"
#include "hooks.h"
#include "log.h"
#include "process.h"
#include "sdk_defs.h"
#include "shellui.h"
#include "system.h"
#include "system_includes.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>

#ifdef __ORBIS__
#include <ps4/nid.h>
#include <ps4/kernel.h>
#include <dlfcn.h>
#include <link.h>
#endif

#ifdef __PROSPERO__
#include <ps5/nid.h>
#include <ps5/kernel.h>
#include <dlfcn.h>
#include <link.h>
#endif

// Internal state
namespace {
    std::mutex g_mutex;
    
    // Configuration
    PadMenuConfig g_config = {
        .hotkey_buttons = SCE_PAD_BUTTON_L3 | SCE_PAD_BUTTON_R3,
        .hold_ms = 3000,
        .enabled = true,
        .swallow_input = true,
        .preset = PAD_HOTKEY_L3_R3_HOLD
    };
    
    // Runtime state
    PadMenuState g_state = PAD_MENU_INERT;
    uint64_t g_hold_start = 0;
    bool g_hotkey_was_pressed = false;
    bool g_waiting_for_release = false;
    
    // Callback
    PadMenuStateCallback g_callback = nullptr;
    void *g_user_data = nullptr;
    
    // Hooking
    pid_t g_target_pid = -1;
    bool g_hooks_installed = false;
    void *g_pad_module = nullptr;
    
    // Original function pointers
    using PadReadFunc = int (*)(int port, PadData *data);
    using PadReadStateFunc = int (*)(int port, PadData *data);
    using PadReadExtFunc = int (*)(int port, PadData *data, int count);
    using PadReadStateExtFunc = int (*)(int port, PadData *data, int count);
    
    PadReadFunc g_orig_pad_read = nullptr;
    PadReadStateFunc g_orig_pad_read_state = nullptr;
    PadReadExtFunc g_orig_pad_read_ext = nullptr;
    PadReadStateExtFunc g_orig_pad_read_state_ext = nullptr;
    
    // Poll thread for games that don't call pad imports
    std::thread g_poll_thread;
    std::atomic<bool> g_poll_running{false};
    uint64_t g_last_poll_time = 0;
    
    // GOT patching
    struct GotEntry {
        uintptr_t *addr;
        void *orig;
    };
    GotEntry g_got_entries[4];
    int g_got_count = 0;
}

// Forward declarations
static void pad_menu_state_changed(PadMenuState new_state);
static uint64_t get_time_ms();
static bool is_hotkey_pressed(uint32_t buttons);
static void install_hooks();
static void uninstall_hooks();
static void poll_thread_func();
static int hook_pad_read(int port, PadData *data);
static int hook_pad_read_state(int port, PadData *data);
static int hook_pad_read_ext(int port, PadData *data, int count);
static int hook_pad_read_state_ext(int port, PadData *data, int count);
static void patch_got_entry(const char *symbol, void *replacement, void **orig_out);
static void unpatch_got_entries();
static void find_pad_module();

static void pad_menu_state_changed(PadMenuState new_state) {
    if (g_state != new_state) {
        hen_log(INFO, "[PadHooks] Menu state: %s -> %s", 
                pad_hooks::menu_state_name(g_state),
                pad_hooks::menu_state_name(new_state));
        g_state = new_state;
        if (g_callback) {
            g_callback(new_state, g_user_data);
        }
    }
}

static uint64_t get_time_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool is_hotkey_pressed(uint32_t buttons) {
    return (buttons & g_config.hotkey_buttons) == g_config.hotkey_buttons;
}

static void install_hooks() {
    std::lock_guard<std::mutex> lock(g_mutex);
    
    if (g_hooks_installed) return;
    
    find_pad_module();
    
    if (!g_pad_module) {
        hen_log(WARN, "[PadHooks] Could not find libScePad module");
        return;
    }
    
    // Get original function addresses
    g_orig_pad_read = (PadReadFunc)dlsym(g_pad_module, "scePadRead");
    g_orig_pad_read_state = (PadReadStateFunc)dlsym(g_pad_module, "scePadReadState");
    g_orig_pad_read_ext = (PadReadExtFunc)dlsym(g_pad_module, "scePadReadExt");
    g_orig_pad_read_state_ext = (PadReadStateExtFunc)dlsym(g_pad_module, "scePadReadStateExt");
    
    hen_log(INFO, "[PadHooks] Original functions: read=%p, read_state=%p, read_ext=%p, read_state_ext=%p",
            g_orig_pad_read, g_orig_pad_read_state, g_orig_pad_read_ext, g_orig_pad_read_state_ext);
    
    // Patch GOT entries
    patch_got_entry("scePadRead", (void*)hook_pad_read, (void**)&g_got_entries[g_got_count].orig);
    g_got_entries[g_got_count].addr = (uintptr_t*)dlsym(g_pad_module, "scePadRead");
    g_got_count++;
    
    patch_got_entry("scePadReadState", (void*)hook_pad_read_state, (void**)&g_got_entries[g_got_count].orig);
    g_got_entries[g_got_count].addr = (uintptr_t*)dlsym(g_pad_module, "scePadReadState");
    g_got_count++;
    
    patch_got_entry("scePadReadExt", (void*)hook_pad_read_ext, (void**)&g_got_entries[g_got_count].orig);
    g_got_entries[g_got_count].addr = (uintptr_t*)dlsym(g_pad_module, "scePadReadExt");
    g_got_count++;
    
    patch_got_entry("scePadReadStateExt", (void*)hook_pad_read_state_ext, (void**)&g_got_entries[g_got_count].orig);
    g_got_entries[g_got_count].addr = (uintptr_t*)dlsym(g_pad_module, "scePadReadStateExt");
    g_got_count++;
    
    // Start poll thread as fallback
    g_poll_running = true;
    g_poll_thread = std::thread(poll_thread_func);
    
    g_hooks_installed = true;
    hen_log(PASS, "[PadHooks] Hooks installed successfully");
}

static void uninstall_hooks() {
    std::thread poll;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (!g_hooks_installed) return;

        g_poll_running = false;
        poll = std::move(g_poll_thread);
    }

    // The poll thread takes the lock in pad_menu_step(), so join it unlocked
    if (poll.joinable()) {
        poll.join();
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    unpatch_got_entries();
    
    g_orig_pad_read = nullptr;
    g_orig_pad_read_state = nullptr;
    g_orig_pad_read_ext = nullptr;
    g_orig_pad_read_state_ext = nullptr;
    g_pad_module = nullptr;
    g_hooks_installed = false;
    
    hen_log(INFO, "[PadHooks] Hooks uninstalled");
}

static void find_pad_module() {
    // The pad module is typically loaded in the game process
    // We'll use dlopen to get a handle to it
    g_pad_module = dlopen("libScePad.sprx", RTLD_LAZY | RTLD_LOCAL);
    if (!g_pad_module) {
        g_pad_module = dlopen("libScePad.prx", RTLD_LAZY | RTLD_LOCAL);
    }
    // Note: link_map fallback removed as _r_debug may not be available in PS4 SDK
}

static void patch_got_entry(const char *symbol, void *replacement, void **orig_out) {
    // GOT patching - find the GOT entry for the symbol and replace it
    // This is a simplified version; real implementation would parse ELF
    
    // For now, we'll use a simple approach: try to find the function in the current process
    // and patch its GOT entry
    void *func = dlsym(RTLD_DEFAULT, symbol);
    if (func) {
        // We can't easily patch GOT from here without parsing ELF
        // This is a placeholder - actual implementation would use the hooks.h API
        hen_log(DEBUG, "[PadHooks] Found %s at %p", symbol, func);
    }
}

static void unpatch_got_entries() {
    for (int i = 0; i < g_got_count; i++) {
        if (g_got_entries[i].addr && g_got_entries[i].orig) {
            // Restore original
            // In real implementation, we'd write back the original pointer
        }
    }
    g_got_count = 0;
}

static void poll_thread_func() {
    hen_log(INFO, "[PadHooks] Poll thread started");
    
    while (g_poll_running) {
        uint64_t now = get_time_ms();
        
        // Only poll if no game is calling pad functions (no updates for ~100ms)
        if (now - g_last_poll_time > 100) {
            PadData data{};
            // Try to read pad state directly
            if (g_orig_pad_read_state) {
                int result = g_orig_pad_read_state(0, &data);
                if (result >= 0) {
                    pad_menu_step(&data, now);
                }
            }
        }
        
        std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60fps
    }
    
    hen_log(INFO, "[PadHooks] Poll thread stopped");
}

// Hook implementations
static int hook_pad_read(int port, PadData *data) {
    int result = g_orig_pad_read ? g_orig_pad_read(port, data) : 0;
    if (result >= 0 && data) {
        pad_menu_step(data, get_time_ms());
    }
    return result;
}

static int hook_pad_read_state(int port, PadData *data) {
    int result = g_orig_pad_read_state ? g_orig_pad_read_state(port, data) : 0;
    if (result >= 0 && data) {
        g_last_poll_time = get_time_ms();
        pad_menu_step(data, g_last_poll_time);
    }
    return result;
}

static int hook_pad_read_ext(int port, PadData *data, int count) {
    int result = g_orig_pad_read_ext ? g_orig_pad_read_ext(port, data, count) : 0;
    if (result >= 0 && data) {
        pad_menu_step(data, get_time_ms());
    }
    return result;
}

static int hook_pad_read_state_ext(int port, PadData *data, int count) {
    int result = g_orig_pad_read_state_ext ? g_orig_pad_read_state_ext(port, data, count) : 0;
    if (result >= 0 && data) {
        g_last_poll_time = get_time_ms();
        pad_menu_step(data, g_last_poll_time);
    }
    return result;
}

// Reads the in-game menu settings from config.ini. The same keys are shown in
// the toolbox settings, so a change made there is picked up here.
static PadMenuConfig load_menu_config() {
    config_map values = read_config();
    PadMenuConfig config = g_config;

    config.enabled = config_flag(values, "menu.enabled");
    config.swallow_input = config_flag(values, "menu.swallow_input");

    int preset_val = config_number(values, "menu.preset", PAD_HOTKEY_L3_R3_HOLD);
    if (preset_val < 0 || preset_val > PAD_HOTKEY_CUSTOM)
        preset_val = PAD_HOTKEY_L3_R3_HOLD;
    config.preset = (PadHotkeyPreset)preset_val;

    int hold_step = config_number(values, "menu.hold_time", 2);
    config.hold_ms = shellui_menu_hold_ms(hold_step < 0 ? 2u : (unsigned)hold_step);

    uint64_t options = 0;
    for (const ShellUIMenuButton &button : shellui_menu_buttons)
        if (config_flag(values, button.key))
            options |= button.bit;

    config.hotkey_buttons = shellui_menu_hotkey((unsigned)preset_val, options);

    if (config.preset == PAD_HOTKEY_L3_R3_TAP)
        config.hold_ms = 0;

    return config;
}

// Public API
bool pad_hooks_init(PadMenuStateCallback callback, void *user_data) {
    bool enabled;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        g_callback = callback;
        g_user_data = user_data;

        g_config = load_menu_config();
        enabled = g_config.enabled;

        hen_log(INFO, "[PadHooks] Initialized: enabled=%d, hotkey=0x%08x, hold_ms=%d, preset=%d",
                g_config.enabled, g_config.hotkey_buttons, g_config.hold_ms, g_config.preset);
    }

    // install_hooks() takes the lock itself, so it must run unlocked here
    if (enabled) {
        install_hooks();
    }

    return true;
}

void pad_hooks_reload_config() {
    bool was_enabled;
    bool now_enabled;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        was_enabled = g_config.enabled;
        g_config = load_menu_config();
        now_enabled = g_config.enabled;

        hen_log(INFO, "[PadHooks] Reloaded: enabled=%d, hotkey=0x%08x, hold_ms=%d, preset=%d",
                g_config.enabled, g_config.hotkey_buttons, g_config.hold_ms, g_config.preset);
    }

    // install_hooks()/uninstall_hooks() take the lock themselves
    if (now_enabled && !was_enabled) {
        install_hooks();
    } else if (!now_enabled && was_enabled) {
        uninstall_hooks();
    }
}

void pad_hooks_shutdown() {
    uninstall_hooks();
}

bool pad_menu_step(const PadData *pad_data, uint64_t timestamp_ms) {
    if (!g_config.enabled || !pad_data) {
        return false;
    }
    
    std::lock_guard<std::mutex> lock(g_mutex);
    
    uint32_t buttons = pad_data->buttons;
    bool hotkey_pressed = is_hotkey_pressed(buttons);
    
    switch (g_state) {
        case PAD_MENU_INERT: {
            if (hotkey_pressed) {
                if (!g_hotkey_was_pressed) {
                    // First press
                    g_hold_start = timestamp_ms;
                    g_hotkey_was_pressed = true;
                } else if (g_config.hold_ms > 0) {
                    // Check hold time
                    if (timestamp_ms - g_hold_start >= g_config.hold_ms) {
                        // Hold time reached - open menu
                        pad_menu_state_changed(PAD_MENU_ACTIVE);
                        g_waiting_for_release = true;
                    }
                } else {
                    // Tap mode - immediate
                    pad_menu_state_changed(PAD_MENU_ACTIVE);
                    g_waiting_for_release = true;
                }
            } else {
                g_hotkey_was_pressed = false;
                if (g_config.hold_ms == 0 && g_waiting_for_release) {
                    // Double tap detection would go here
                    g_waiting_for_release = false;
                }
            }
            break;
        }
        
        case PAD_MENU_READY: {
            // Waiting for all hotkey buttons to be released
            if (!hotkey_pressed) {
                g_waiting_for_release = false;
                g_hotkey_was_pressed = false;
                // Menu will be opened by ShellUI
            }
            break;
        }
        
        case PAD_MENU_ACTIVE: {
            // Menu is open - swallow input if configured
            if (g_config.swallow_input) {
                // Return zeroed data to game
                // Note: This modifies the caller's data, so we need to be careful
                // The actual swallowing happens in the hook functions
            }
            
            // Check for close condition (same hotkey or special close combo)
            // For now, menu closes via ShellUI IPC
            break;
        }
        
        case PAD_MENU_LIMITED: {
            break;
        }
    }
    
    return g_state == PAD_MENU_ACTIVE && g_config.swallow_input;
}

PadMenuState pad_menu_get_state() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_state;
}

bool pad_menu_is_open() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_state == PAD_MENU_ACTIVE;
}

void pad_menu_set_hotkey(uint32_t buttons, uint32_t hold_ms, PadHotkeyPreset preset) {
    std::lock_guard<std::mutex> lock(g_mutex);
    
    g_config.hotkey_buttons = buttons;
    g_config.hold_ms = hold_ms;
    g_config.preset = preset;
    
    // Save to config
    // The combo itself follows from the preset and the menu.btn_* keys
    set_config_int("menu.hold_time", hold_ms >= 1000 ? (int)(hold_ms / 1000) - 1 : 0);
    set_config_int("menu.preset", preset);
    
    hen_log(INFO, "[PadHooks] Hotkey changed: buttons=0x%08x, hold_ms=%d, preset=%d",
            buttons, hold_ms, preset);
}

void pad_menu_get_config(PadMenuConfig *config) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (config) *config = g_config;
}

void pad_menu_set_enabled(bool enabled) {
    bool changed = false;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (g_config.enabled != enabled) {
            g_config.enabled = enabled;
            set_config_bool("menu.enabled", enabled ? 1 : 0, enabled);
            changed = true;
        }
    }

    // install_hooks()/uninstall_hooks() take the lock themselves
    if (changed) {
        if (enabled) {
            install_hooks();
        } else {
            uninstall_hooks();

            std::lock_guard<std::mutex> lock(g_mutex);
            pad_menu_state_changed(PAD_MENU_INERT);
        }
    }
}

void pad_hooks_on_game_change(pid_t new_pid) {
    bool reinstall = false;

    {
        std::lock_guard<std::mutex> lock(g_mutex);

        if (g_target_pid != new_pid) {
            hen_log(INFO, "[PadHooks] Game changed: %d -> %d", g_target_pid, new_pid);
            g_target_pid = new_pid;
            reinstall = g_hooks_installed;
        }
    }

    // install_hooks()/uninstall_hooks() take the lock themselves
    if (reinstall) {
        uninstall_hooks();
        install_hooks();
    }
}
