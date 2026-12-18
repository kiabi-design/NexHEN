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
#include <string>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif

// Menu tabs
typedef enum {
    INGAME_MENU_TAB_PLUGINS = 0,
    INGAME_MENU_TAB_CHEATS,
    INGAME_MENU_TAB_COUNT
} InGameMenuTab;

// Plugin entry from daemon
typedef struct {
    char name[256];
    char path[512];
    bool loaded;
    bool elf;
    bool auto_all;
    char auto_titles[1024];
} InGamePluginEntry;

// Cheat entry from daemon
typedef struct {
    int index;
    char name[256];
    char description[512];
    char file[256];
    bool enabled;
} InGameCheatEntry;

// Menu state
typedef struct {
    bool open;
    InGameMenuTab current_tab;
    int selected_index;
    int plugin_count;
    int cheat_count;
    InGamePluginEntry plugins[64];
    InGameCheatEntry cheats[64];
    char current_tid[16];
    char current_game_name[128];
    uint64_t last_refresh;
} InGameMenuState;

// Initialize in-game menu
void ingame_menu_init();

// Shutdown in-game menu
void ingame_menu_shutdown();

// Update menu (call each frame)
void ingame_menu_update();

// Render menu (call from overlay thread)
void ingame_menu_render();

// Handle pad input
// Returns true if input was consumed
bool ingame_menu_handle_pad(uint32_t buttons, uint32_t prev_buttons);

// Open/close menu
void ingame_menu_open();
void ingame_menu_close();
bool ingame_menu_is_open();

// Refresh plugin/cheat lists from daemon
void ingame_menu_refresh();

// Get current menu state
const InGameMenuState* ingame_menu_get_state();

#ifdef __cplusplus
}
#endif

// C++ API
#ifdef __cplusplus
namespace ingame_menu {

inline const char* tab_name(InGameMenuTab tab) {
    switch (tab) {
        case INGAME_MENU_TAB_PLUGINS: return "Plugins";
        case INGAME_MENU_TAB_CHEATS: return "Cheats";
        default: return "Unknown";
    }
}

} // namespace ingame_menu
#endif
