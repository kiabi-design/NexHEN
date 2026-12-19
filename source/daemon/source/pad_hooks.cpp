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
#include "system.h"
#include "system_includes.h"
#include "shellui.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <cstring>

#ifdef __ORBIS__
#include <ps4/nid.h>
#include <ps4/kernel.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef __PROSPERO__
#include <ps5/nid.h>
#include <ps5/kernel.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#endif

// Machine code for the hook function (x86-64, System V AMD64 ABI)
// Arguments: RDI = port, RSI = PadData*
// This hook function:
// 1. Saves callee-saved registers (RBX, R12-R15)
// 2. Saves data pointer (RSI) to R13
// 3. Calls the original function via trampoline (RDI/RSI already correct)
// 3. Checks pad data for hotkey combo
// 4. If detected, writes 1 to shared memory flag
// 5. Restores registers and returns
static const uint8_t g_hook_code[] = {
    0x53,                   // push rbx
    0x41, 0x54,             // push r12
    0x41, 0x55,             // push r13
    0x41, 0x56,             // push r14
    0x41, 0x57,             // push r15
    0x48, 0x8d, 0x1d, 0x00, 0xff, 0xff, 0xff,  // lea rbx, [rip - 0x100] (context)
    0x48, 0x8b, 0x23,       // mov r12, [rbx] (trampoline)
    0x49, 0x89, 0xf5,       // mov r13, rsi (save data pointer)
    0xff, 0xd4,             // call r12 (trampoline, RDI=port, RSI=data preserved)
    0x85, 0xc0,             // test eax, eax
    0x78, 0x19,             // js skip_check (jump 25 bytes) - error returns negative
    0x4c, 0x8b, 0x73, 0x08, // mov r14, [rbx + 8] (shared_mem)
    0x44, 0x8b, 0x7b, 0x10, // mov r15d, [rbx + 0x10] (hotkey_buttons)
    0x45, 0x8b, 0x45, 0x00, // mov r12d, [r13] (PadData.buttons at offset 0)
    0x44, 0x21, 0xf8,       // and eax, r15d
    0x44, 0x39, 0xf8,       // cmp eax, r15d
    0x75, 0x05,             // jne skip_check (jump 5 bytes)
    0x41, 0xc6, 0x04, 0x24, 0x01, // mov byte [r14], 1 (set flag)
    // skip_check:
    0x41, 0x5f,             // pop r15
    0x41, 0x5e,             // pop r14
    0x41, 0x5d,             // pop r13
    0x41, 0x5c,             // pop r12
    0x5b,                   // pop rbx
    0xc3                    // ret
};

static_assert(sizeof(g_hook_code) <= 0x100, "Hook code too large for context offset");

// Context layout in the game process memory
struct HookContext {
    uintptr_t trampoline;      // offset 0 - set by detour_function
    uintptr_t shared_mem;      // offset 8 - address of flag in game process
    uint32_t hotkey_buttons;   // offset 16
    uint32_t hold_ms;          // offset 20
    uint8_t  padding[0x100 - 24];  // pad to 0x100
    uint8_t  hook_code[sizeof(g_hook_code)];  // hook function at offset 0x100
};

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

    // Allocated memory in game process
    struct HookInfo {
        const char *name;
        uintptr_t func_addr;
        uintptr_t context_addr;
        struct detour_hook hook;
    };

    // We'll hook multiple pad functions
    static constexpr const char *g_pad_function_names[] = {
        "scePadRead",
        "scePadReadState",
        "scePadReadExt",
        "scePadReadStateExt"
    };
    static constexpr int g_max_hooks = sizeof(g_pad_function_names) / sizeof(g_pad_function_names[0]);

    HookInfo g_hooks[g_max_hooks];
    int g_num_hooks = 0;
    uintptr_t g_flag_addr = 0;  // Shared flag address

    // Poll thread
    std::thread g_poll_thread;
    std::atomic<bool> g_poll_running{false};
}

// Forward declarations
static void pad_menu_state_changed(PadMenuState new_state);
static bool is_hotkey_pressed(uint32_t buttons);
static void install_hooks();
static void uninstall_hooks();
static void poll_thread_func();
static bool allocate_game_memory(pid_t pid, uintptr_t *ctx_addr, uintptr_t *flag_addr);
static void free_game_memory(pid_t pid);
static uintptr_t find_pad_function(pid_t pid, const char *name);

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

static bool is_hotkey_pressed(uint32_t buttons) {
    return (buttons & g_config.hotkey_buttons) == g_config.hotkey_buttons;
}

static uintptr_t find_pad_function(pid_t pid, const char *name) {
    // Find libScePad.sprx in the game process
    unsigned handle = 0;
    dynlib_obj_t module;

    if (kernel_dynlib_handle(pid, "libScePad.sprx", &handle)) {
        hen_log(DEBUG, "[PadHooks] libScePad.sprx not found in PID %d", (int)pid);
        return 0;
    }

    if (kernel_dynlib_obj(pid, handle, &module)) {
        hen_log(DEBUG, "[PadHooks] Failed to get libScePad module info in PID %d", (int)pid);
        return 0;
    }

    uintptr_t addr = kernel_dynlib_dlsym(pid, handle, name);
    if (!addr) {
        hen_log(DEBUG, "[PadHooks] %s not found in libScePad (PID %d)", name, (int)pid);
    } else {
        hen_log(INFO, "[PadHooks] Found %s at 0x%lx in PID %d", name, (unsigned long)addr, (int)pid);
    }

    return addr;
}

static bool allocate_game_memory(pid_t pid, uintptr_t *ctx_addr, uintptr_t *flag_addr) {
    // Allocate memory for HookContext (with executable permissions for hook code)
    const size_t ctx_size = sizeof(HookContext);
    intptr_t ctx_mem = pt_mmap(pid, 0, ctx_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (ctx_mem == -1) {
        hen_log(ERROR, "[PadHooks] Failed to allocate hook context in PID %d: errno=%d", (int)pid, errno);
        return false;
    }

    // Allocate memory for flag byte
    intptr_t flag_mem = pt_mmap(pid, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (flag_mem == -1) {
        hen_log(ERROR, "[PadHooks] Failed to allocate flag memory in PID %d: errno=%d", (int)pid, errno);
        pt_munmap(pid, ctx_mem, ctx_size);
        return false;
    }

    *ctx_addr = (uintptr_t)ctx_mem;
    *flag_addr = (uintptr_t)flag_mem;

    hen_log(INFO, "[PadHooks] Allocated hook context at 0x%lx, flag at 0x%lx in PID %d",
            (unsigned long)ctx_mem, (unsigned long)flag_mem, (int)pid);

    return true;
}

static void free_game_memory(pid_t pid) {
    // Free all hook contexts
    for (int i = 0; i < g_num_hooks; i++) {
        if (g_hooks[i].context_addr) {
            pt_munmap(pid, g_hooks[i].context_addr, sizeof(HookContext));
            g_hooks[i].context_addr = 0;
        }
    }
    if (g_flag_addr) {
        pt_munmap(pid, g_flag_addr, PAGE_SIZE);
        g_flag_addr = 0;
    }
    g_num_hooks = 0;
}

static void install_hooks() {
    std::lock_guard<std::mutex> lock(g_mutex);

    if (g_hooks_installed || g_target_pid <= 0) return;

    pid_t pid = g_target_pid;

    // Allocate memory in game process for shared flag
    if (!allocate_game_memory(pid, &g_hooks[0].context_addr, &g_flag_addr)) {
        // allocate_game_memory sets context_addr to the allocated context, we use the first one for flag
        return;
    }

    // For simplicity, we'll allocate separate contexts for each hook
    // But share the same flag address
    g_num_hooks = 0;

    for (int i = 0; i < g_max_hooks; i++) {
        const char *func_name = g_pad_function_names[i];
        uintptr_t func_addr = find_pad_function(pid, func_name);

        if (!func_addr) {
            hen_log(DEBUG, "[PadHooks] %s not found in game process, skipping", func_name);
            continue;
        }

        // Allocate memory for this hook's context
        uintptr_t context_addr = 0;
        uintptr_t dummy_flag = 0;
        if (!allocate_game_memory(pid, &context_addr, &dummy_flag)) {
            hen_log(WARN, "[PadHooks] Failed to allocate memory for %s hook", func_name);
            continue;
        }

        // Prepare hook context
        HookContext ctx = {};
        ctx.shared_mem = g_flag_addr;
        ctx.hotkey_buttons = g_config.hotkey_buttons;
        ctx.hold_ms = g_config.hold_ms;
        memcpy(ctx.hook_code, g_hook_code, sizeof(g_hook_code));

        // Write hook context to game process
        if (pt_copyin(pid, &ctx, context_addr, sizeof(HookContext))) {
            hen_log(ERROR, "[PadHooks] Failed to write hook context for %s to PID %d: errno=%d", func_name, (int)pid, errno);
            continue;
        }

        // Hook function address is at context + 0x100
        uintptr_t hook_func_addr = context_addr + 0x100;

        // Set up detour hook
        struct detour_hook hook = {};
        hook.original.address = func_addr;
        hook.original.hook_len = MIN_HOOK_LENGTH;
        hook.destination = hook_func_addr;

        // Install hook using detour_function
        if (!detour_function(pid, &hook)) {
            hen_log(ERROR, "[PadHooks] detour_function failed for %s in PID %d: errno=%d", func_name, (int)pid, errno);
            continue;
        }

        // Commit the detour
        if (commit_detour(pid, &hook)) {
            hen_log(ERROR, "[PadHooks] commit_detour failed for %s in PID %d: errno=%d", func_name, (int)pid, errno);
            restore_detour(pid, &hook);
            release_detour(pid, &hook);
            continue;
        }

        // Update trampoline address in hook context (set by detour_function)
        if (pt_copyin(pid, &hook.trampoline, context_addr, sizeof(uintptr_t))) {
            hen_log(WARN, "[PadHooks] Failed to update trampoline in hook context for %s: errno=%d", func_name, errno);
        }

        // Store hook info
        g_hooks[g_num_hooks].name = func_name;
        g_hooks[g_num_hooks].func_addr = func_addr;
        g_hooks[g_num_hooks].context_addr = context_addr;
        g_hooks[g_num_hooks].hook = hook;
        g_num_hooks++;

        hen_log(INFO, "[PadHooks] Hooked %s at 0x%lx (hook at 0x%lx, trampoline at 0x%lx)",
                func_name, (unsigned long)func_addr, (unsigned long)hook_func_addr, (unsigned long)hook.trampoline);
    }

    if (g_num_hooks == 0) {
        hen_log(WARN, "[PadHooks] No pad functions hooked");
        free_game_memory(pid);
        return;
    }

    g_hooks_installed = true;
    hen_log(PASS, "[PadHooks] %d hooks installed successfully in PID %d", g_num_hooks, (int)pid);
}

static void uninstall_hooks() {
    std::lock_guard<std::mutex> lock(g_mutex);

    if (!g_hooks_installed || g_target_pid <= 0) return;

    pid_t pid = g_target_pid;

    // Restore all hooks
    for (int i = 0; i < g_num_hooks; i++) {
        struct detour_hook &hook = g_hooks[i].hook;

        // Restore the original function
        if (restore_detour(pid, &hook)) {
            hen_log(WARN, "[PadHooks] restore_detour failed for %s: errno=%d", g_hooks[i].name, errno);
        }

        // Release the detour resources
        if (release_detour(pid, &hook)) {
            hen_log(WARN, "[PadHooks] release_detour failed for %s: errno=%d", g_hooks[i].name, errno);
        }
    }

    free_game_memory(pid);
    g_hooks_installed = false;
    hen_log(INFO, "[PadHooks] Hooks uninstalled from PID %d", (int)pid);
}

static void poll_thread_func() {
    hen_log(INFO, "[PadHooks] Poll thread started for PID %d", (int)g_target_pid);

    while (g_poll_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60fps

        if (g_target_pid <= 0 || !g_hooks_installed) {
            continue;
        }

        // Poll the flag in game process memory
        uint8_t flag = 0;
        if (!pt_copyout(g_target_pid, g_flag_addr, &flag, sizeof(flag))) {
            if (flag) {
                // Hotkey detected in game process!
                // Clear the flag
                uint8_t zero = 0;
                pt_copyin(g_target_pid, &zero, g_flag_addr, sizeof(zero));

                // Trigger menu open via callback
                pad_menu_state_changed(PAD_MENU_ACTIVE);

                // Send command to ShellUI to open in-game menu
                if (shellui_open_ingame_menu() == 0) {
                    hen_log(INFO, "[PadHooks] Sent open in-game menu command to ShellUI");
                } else {
                    hen_log(WARN, "[PadHooks] Failed to send open in-game menu command to ShellUI");
                }

                hen_log(INFO, "[PadHooks] Hotkey detected in game process, opening menu");
            }
        }
    }

    hen_log(INFO, "[PadHooks] Poll thread stopped");
}

// Public API
bool pad_hooks_init(PadMenuStateCallback callback, void *user_data) {
    std::lock_guard<std::mutex> lock(g_mutex);

    g_callback = callback;
    g_user_data = user_data;

    // Load config
    config_map values = read_config();
    g_config.enabled = config_flag(values, "menu.enabled");
    g_config.hotkey_buttons = config_number(values, "menu.hotkey", SCE_PAD_BUTTON_L3 | SCE_PAD_BUTTON_R3);
    g_config.hold_ms = config_number(values, "menu.hold_ms", 3000);
    g_config.swallow_input = config_flag(values, "menu.swallow_input");

    int preset_val = config_number(values, "menu.preset", PAD_HOTKEY_L3_R3_HOLD);
    g_config.preset = (PadHotkeyPreset)preset_val;

    // Apply preset defaults if using preset
    switch (g_config.preset) {
        case PAD_HOTKEY_L3_R3_HOLD:
            g_config.hotkey_buttons = SCE_PAD_BUTTON_L3 | SCE_PAD_BUTTON_R3;
            g_config.hold_ms = 3000;
            break;
        case PAD_HOTKEY_L3_R3_TAP:
            g_config.hotkey_buttons = SCE_PAD_BUTTON_L3 | SCE_PAD_BUTTON_R3;
            g_config.hold_ms = 0;
            break;
        case PAD_HOTKEY_L1_R1_HOLD:
            g_config.hotkey_buttons = SCE_PAD_BUTTON_L1 | SCE_PAD_BUTTON_R1;
            g_config.hold_ms = 3000;
            break;
        case PAD_HOTKEY_L2_R2_HOLD:
            g_config.hotkey_buttons = SCE_PAD_BUTTON_L2 | SCE_PAD_BUTTON_R2;
            g_config.hold_ms = 3000;
            break;
        case PAD_HOTKEY_CUSTOM:
            // Use configured values
            break;
    }

    hen_log(INFO, "[PadHooks] Initialized: enabled=%d, hotkey=0x%08x, hold_ms=%d, preset=%d",
            g_config.enabled, g_config.hotkey_buttons, g_config.hold_ms, g_config.preset);

    if (g_config.enabled) {
        // Hooks will be installed when game starts (via pad_hooks_on_game_change)
        g_poll_running = true;
        g_poll_thread = std::thread(poll_thread_func);
    }

    return true;
}

void pad_hooks_shutdown() {
    g_poll_running = false;
    if (g_poll_thread.joinable()) {
        g_poll_thread.join();
    }
    uninstall_hooks();
}

bool pad_menu_step(const PadData *pad_data, uint64_t timestamp_ms) {
    // This is now only used by the shellui's pad detection (fallback)
    // The main detection happens in the game process hook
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
                    g_hold_start = timestamp_ms;
                    g_hotkey_was_pressed = true;
                } else if (g_config.hold_ms > 0) {
                    if (timestamp_ms - g_hold_start >= g_config.hold_ms) {
                        pad_menu_state_changed(PAD_MENU_ACTIVE);
                        g_waiting_for_release = true;
                    }
                } else {
                    pad_menu_state_changed(PAD_MENU_ACTIVE);
                    g_waiting_for_release = true;
                }
            } else {
                g_hotkey_was_pressed = false;
                if (g_config.hold_ms == 0 && g_waiting_for_release) {
                    g_waiting_for_release = false;
                }
            }
            break;
        }

        case PAD_MENU_READY: {
            if (!hotkey_pressed) {
                g_waiting_for_release = false;
                g_hotkey_was_pressed = false;
            }
            break;
        }

        case PAD_MENU_ACTIVE: {
            // Menu is open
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
    set_config_int("menu.hotkey", buttons);
    set_config_int("menu.hold_ms", hold_ms);
    set_config_int("menu.preset", preset);

    // Update hook contexts if installed
    if (g_hooks_installed && g_target_pid > 0) {
        for (int i = 0; i < g_num_hooks; i++) {
            uintptr_t context_addr = g_hooks[i].context_addr;
            // Update hotkey_buttons in context
            if (pt_copyin(g_target_pid, &buttons, context_addr + 16, sizeof(uint32_t))) {
                hen_log(WARN, "[PadHooks] Failed to update hotkey in %s hook context: errno=%d", g_hooks[i].name, errno);
            }
            // Update hold_ms in context
            if (pt_copyin(g_target_pid, &hold_ms, context_addr + 20, sizeof(uint32_t))) {
                hen_log(WARN, "[PadHooks] Failed to update hold_ms in %s hook context: errno=%d", g_hooks[i].name, errno);
            }
        }
    }

    hen_log(INFO, "[PadHooks] Hotkey changed: buttons=0x%08x, hold_ms=%d, preset=%d",
            buttons, hold_ms, preset);
}

void pad_menu_get_config(PadMenuConfig *config) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (config) *config = g_config;
}

void pad_menu_set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_mutex);

    if (g_config.enabled != enabled) {
        g_config.enabled = enabled;
        set_config_bool("menu.enabled", enabled ? 1 : 0, *(bool*)&enabled);

        if (enabled) {
            if (g_target_pid > 0) {
                install_hooks();
            }
            if (!g_poll_running) {
                g_poll_running = true;
                g_poll_thread = std::thread(poll_thread_func);
            }
        } else {
            uninstall_hooks();
            g_poll_running = false;
            if (g_poll_thread.joinable()) {
                g_poll_thread.join();
            }
            pad_menu_state_changed(PAD_MENU_INERT);
        }
    }
}

void pad_hooks_on_game_change(pid_t new_pid) {
    std::lock_guard<std::mutex> lock(g_mutex);

    if (g_target_pid != new_pid) {
        hen_log(INFO, "[PadHooks] Game changed: %d -> %d", g_target_pid, new_pid);

        if (g_hooks_installed) {
            uninstall_hooks();
        }

        g_target_pid = new_pid;

        if (g_config.enabled && g_target_pid > 0) {
            install_hooks();
        }
    }
}