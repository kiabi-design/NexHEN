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

// Mono/PUI features ported from OSM-Made/Orbis-Toolbox.

#include "config.h"
#include "ipc.h"
#include "log.h"
#include "payload.h"
#include "process.h"
#include "sdk_defs.h"
#include "system.h"
#include "system_includes.h"
#include "version.h"

#include "folders.h"
#include "mono_defs.h"
#include "mono_funcs.h"
#include "mono_helpers.h"
#include "mono_hooks.h"
#include "mono_hooks_internal.h"
#include "mono_utilities.h"
#include "nav_patch.h"
#include "overlay.h"
#include "ui.h"
#include "ingame_menu.h"

#include <cmath>
#include <sys/syscall.h>

#ifdef __ORBIS__

// Convert PUI button values to SCE_PAD button values
// PUI (PlayStation UI) uses a different button bit layout than standard SCE_PAD
static uint32_t pui_to_sce_pad_buttons(uint32_t pui_buttons) {
    uint32_t sce_buttons = 0;

    // Known mappings from pages.cpp usage:
    // PUI: Square=0x10, Triangle=0x20, L1=0x400, R1=0x800
    // SCE_PAD: Square=0x8000, Triangle=0x1000, L1=0x400, R1=0x800

    // L1 and R1 match
    if (pui_buttons & 0x400) sce_buttons |= 0x00000400; // L1
    if (pui_buttons & 0x800) sce_buttons |= 0x00000800; // R1

    // Face buttons (different bit positions)
    if (pui_buttons & 0x10) sce_buttons |= 0x00008000; // Square
    if (pui_buttons & 0x20) sce_buttons |= 0x00001000; // Triangle

    // Inferred mappings for other buttons (based on typical PUI layout):
    // PUI bits 0-3: Select, L3, R3, Start (speculative)
    if (pui_buttons & 0x01) sce_buttons |= 0x00000001; // Select
    if (pui_buttons & 0x02) sce_buttons |= 0x00000002; // L3 (matches SCE_PAD)
    if (pui_buttons & 0x04) sce_buttons |= 0x00000004; // R3 (matches SCE_PAD)
    if (pui_buttons & 0x08) sce_buttons |= 0x00000008; // Start/Options

    // PUI bits 4-7: Square, Triangle, Cross, Circle (speculative)
    if (pui_buttons & 0x40) sce_buttons |= 0x00004000; // Cross
    if (pui_buttons & 0x80) sce_buttons |= 0x00002000; // Circle

    // PUI bits 8-9: L2, R2 (speculative, may match SCE_PAD)
    if (pui_buttons & 0x100) sce_buttons |= 0x00000100; // L2
    if (pui_buttons & 0x200) sce_buttons |= 0x00000200; // R2

    // PUI bits 12-15: PS, Touchpad, etc. (speculative)
    if (pui_buttons & 0x1000) sce_buttons |= 0x00010000; // PS
    if (pui_buttons & 0x2000) sce_buttons |= 0x00020000; // Touchpad

    // D-pad (speculative - PUI may use bits 0-3 or separate bits)
    // If PUI uses bits 0-3 for D-pad, they conflict with Select/L3/R3/Start
    // Common layout: Up=0x0010, Right=0x0020, Down=0x0040, Left=0x0080 in SCE_PAD
    // We can't reliably map without knowing PUI's exact layout

    return sce_buttons;
}

// In-game menu trigger handling
static void handle_ingame_menu_trigger() {
  static bool initialized = false;
  static bool menu_enabled = true;
  static int menu_hotkey = 6;        // L3 + R3 = 0x0006
  static int menu_hold_ms = 3000;
  static int menu_preset = 0;
  static bool menu_swallow_input = true;
  static uint32_t prev_buttons = 0;
  static int hold_frame_count = 0;
  static bool was_held = false;
  static int config_reload_frame = 0;

  if (!initialized) {
    config_map cfg = read_config();
    menu_enabled = config_flag(cfg, "menu.enabled");
    menu_hotkey = config_number(cfg, "menu.hotkey", 6);
    menu_hold_ms = config_number(cfg, "menu.hold_ms", 3000);
    menu_preset = config_number(cfg, "menu.preset", 0);
    menu_swallow_input = config_flag(cfg, "menu.swallow_input");
    initialized = true;
  }

  // Reload config periodically (every 60 frames ~ 1 second) to pick up runtime changes
  if (++config_reload_frame >= 60) {
    config_reload_frame = 0;
    config_map cfg = read_config();
    menu_enabled = config_flag(cfg, "menu.enabled");
    menu_hotkey = config_number(cfg, "menu.hotkey", 6);
    menu_hold_ms = config_number(cfg, "menu.hold_ms", 3000);
    menu_preset = config_number(cfg, "menu.preset", 0);
    menu_swallow_input = config_flag(cfg, "menu.swallow_input");
  }

  if (!menu_enabled)
    return;

  uint32_t buttons = read_pad_buttons_down();

  // If menu is open, handle menu navigation
  if (ingame_menu_is_open()) {
    // Convert PUI buttons to SCE_PAD buttons for ingame_menu_handle_pad
    uint32_t sce_buttons = pui_to_sce_pad_buttons(buttons);
    uint32_t sce_prev_buttons = pui_to_sce_pad_buttons(prev_buttons);

    // Call ingame_menu_handle_pad to handle navigation (tabs, toggles, close)
    // This returns true if input was consumed by the menu
    bool consumed = ingame_menu_handle_pad(sce_buttons, sce_prev_buttons);

    // If input was consumed and swallow_input is enabled, we could swallow here
    // Note: Proper kernel-level swallowing requires daemon pad_hooks integration
    (void)consumed; // Suppress unused warning for now

    prev_buttons = buttons;
    return;
  }

  // Menu is closed - check for hotkey trigger
  // Convert PUI buttons to SCE_PAD for hotkey check (config hotkey is in SCE_PAD format)
  uint32_t sce_buttons = pui_to_sce_pad_buttons(buttons);
  uint32_t sce_prev_buttons = pui_to_sce_pad_buttons(prev_buttons);

  // Check if the configured hotkey combo is currently pressed
  bool combo_pressed = (sce_buttons & menu_hotkey) == menu_hotkey;

  // For tap preset (preset 1), trigger on press (not hold)
  // For hold presets (0, 2, 3), trigger after hold_ms
  bool trigger = false;

  if (menu_preset == 1) { // PRESET_L3_R3_TAP
    // Tap: trigger on rising edge (just pressed)
    trigger = combo_pressed && !(sce_prev_buttons & menu_hotkey);
  } else {
    // Hold: trigger after hold_ms
    if (combo_pressed) {
      // Combo is being held
      hold_frame_count++;
      int hold_frames = (menu_hold_ms + 15) / 16; // ~16ms per frame at 60fps
      if (hold_frame_count >= hold_frames) {
        trigger = true;
        was_held = true;
      }
    } else {
      // Combo released
      hold_frame_count = 0;
      was_held = false;
    }
  }

  if (trigger) {
    ingame_menu_open();
    hen_log(INFO, "[InGameMenu] Triggered by button combo 0x%04x (preset %d)", menu_hotkey, menu_preset);
  }

  prev_buttons = buttons;
}

void on_render_detour(MonoObject *instance) {
  MonoHookScope active;

  ((void (*)(MonoObject *))api->ui_trampoline)(instance);

  static unsigned frames;
  static int initialized;

  if (__atomic_load_n(&api->ui_stop, __ATOMIC_ACQUIRE)) {
    if (!api->ui_clean) {
      remove_title_ids();
      release_toolbox_shortcut();
      refresh_quick_menu(true);
      remove_info_panel();
      remove_game_overlay();
      restore_version_string();

      for (auto &handle : payload_elements)
        release_handle(&handle);

      for (auto &handle : package_elements)
        release_handle(&handle);

      for (auto &handle : overlay_list_elements)
        release_handle(&handle);

      for (unsigned i = 0; i < SHELLUI_INTEGER_COUNT; ++i)
        release_slider_row(i);

      for (auto &handle : setting_elements)
        release_handle(&handle);

      __atomic_store_n(&api->ui_clean, 1, __ATOMIC_RELEASE);
    }
  } else {
    update_quick_menu();

    sync_slider_rows();
    handle_pad_buttons();
    handle_ingame_menu_trigger();
    run_shortcut();
    sync_footer_hints();
    sync_debug_row();
    run_clock_pass();

    if (debug_notice_accepted())
      open_debug_settings();

    if (!initialized) {
      set_version_string((display_version() + " (" NAME " " + version_name +
                          "b" + build_number + ")")
                             .c_str());
      run_disc_pass();
      initialized = 1;
    }

    unsigned options = shellui_options();

    update_info_panel(options & SHELLUI_OPTION_OVERLAY);

    if ((frames++ % 15) == 0) {
      sync_debug_gates();
      refresh_toolbox_shortcut();
      refresh_quick_menu();
      update_game_overlay();
      sync_setting_elements();

      if (options & SHELLUI_OPTION_TITLE_IDS)
        update_title_ids();
      else
        remove_title_ids();
    } else {
      if (game_overlay_settling())
        update_game_overlay();

      if (options & SHELLUI_OPTION_TITLE_IDS)
        place_title_ids();
    }
  }
}

#endif

#ifdef __PROSPERO__

static const char *refresh_key_for_page(const std::string &id) {
  if (id == "id_debug_settings")
    return open_page == "cheats" ? "cheats" : toolbox_refresh_key();

  if (id == "id_cheats")
    return "cheats";

  if (id == "id_payload_list")
    return "payload_list";

  if (id == "id_auto_payloads")
    return "auto_payloads";

  if (id == "id_plugins")
    return "plugins";

  if (id == "id_package_installer")
    return "pkg";

  if (id == "id_pkg_queue")
    return "pkg_queue";

  if (id == kOverlayOrderPage)
    return "overlay_order";

  if (id == kFolderSortPage)
    return kFolderSortKey;

  static std::string keyed;

  if (id.starts_with(kPluginAutoPage)) {
    keyed = kPluginAutoFile + id.substr(strlen(kPluginAutoPage));
    return keyed.c_str();
  }

  return nullptr;
}

static std::string auto_payload_name(const std::string &id) {
  for (const xml_file_ident &entry : xml_files)
    if (entry.ident == id && entry.auto_load && !entry.plugin)
      return entry.file;

  return std::string();
}

std::string focused_item_id() {
  MonoClass *klass = settings_class("UIManager");

  if (!klass)
    return std::string();

  MonoObject *manager = Get_Property<MonoObject *>(klass, nullptr, "Instance");

  if (!manager)
    return std::string();

  MonoClass *focused_class =
      find_method_class(manager, "GetFocusedMenuItem", 0);

  if (!focused_class)
    return std::string();

  MonoObject *focused = Invoke<MonoObject *>(pui_img, focused_class, manager,
                                             "GetFocusedMenuItem");

  return focused ? get_property_value(focused, "Id") : std::string();
}

static bool remove_focused_queue_entry() {
  std::string id = focused_item_id();

  for (const pkg_file_ident &row : pkg_queue_rows) {
    if (row.ident != id)
      continue;

    return ipc_send(ACTION, {(int32_t)ACTION_PKG_QUEUE_REMOVE, row.full_path});
  }

  return false;
}

static bool move_focused_payload(MonoObject *page, int delta) {
  std::string name = auto_payload_name(focused_item_id());

  if (name.empty())
    return false;

  std::vector<std::string> names;

  for (const xml_file_ident &entry : xml_files)
    if (entry.auto_load && !entry.plugin)
      names.push_back(entry.file);

  auto found = std::find(names.begin(), names.end(), name);

  if (found == names.end())
    return false;

  size_t index = (size_t)(found - names.begin());

  if (delta < 0 ? index == 0 : index + 1 >= names.size())
    return false;

  size_t target = (size_t)((int)index + delta);

  std::swap(names[index], names[target]);

  if (!save_order(names))
    return false;

  pending_focus = kAutoPayloadPrefix + std::to_string(target + 1);

  queue_page_refresh(page, "auto_payloads");

  return true;
}

static bool move_focused_overlay_row(MonoObject *page, int delta) {
  const std::string id = focused_item_id();
  const int slot = overlay_row_number(id) - 1;
  const int target = slot + delta;

  if (slot < 0 || target < 0 || slot >= (int)overlay_row_count ||
      target >= (int)overlay_row_count)
    return false;

  unsigned rows[overlay_row_count];

  overlay_order_rows(overlay_settings().order, rows);
  std::swap(rows[slot], rows[target]);

  const unsigned code = overlay_order_code(rows);

  if (!ipc_send(SET_SETTING, {"overlay.order", (int32_t)code}))
    return false;

  pending_focus = kOverlayRowPrefix + std::to_string(target + 1);

  queue_page_refresh(page, "overlay_order");

  return true;
}

static bool move_focused_folder_game(MonoObject *page, int delta) {
  const std::string id = focused_item_id();

  if (!id.starts_with(kFolderSlotPrefix))
    return false;

  int target = folder_draft_swap(
      (int)std::strtoul(id.c_str() + strlen(kFolderSlotPrefix), nullptr, 10),
      delta);

  if (target < 0)
    return false;

  pending_focus = kFolderSlotPrefix + std::to_string(target);
  queue_page_refresh(page, kFolderSortKey);

  return true;
}

static void poll_hint_buttons() {
  if (refresh_manager || !our_settings_page())
    return;

  int down = read_pad_buttons_down();

  if (!(down & (kPadSquare | kPadTriangle | kPadL1 | kPadR1)))
    return;

  MonoObject *page = current_setting_page();

  if (!page)
    return;

  const char *key = refresh_key_for_page(get_property_value(page, "Id"));

  if (!key)
    return;

  if (down & kPadSquare) {
    if (strcmp(key, "pkg_queue") == 0 && remove_focused_queue_entry())
      queue_page_refresh(page, key);

    return;
  }

  if (down & (kPadL1 | kPadR1)) {
    if (strcmp(key, "auto_payloads") == 0)
      move_focused_payload(page, (down & kPadL1) ? -1 : 1);
    else if (strcmp(key, "overlay_order") == 0)
      move_focused_overlay_row(page, (down & kPadL1) ? -1 : 1);
    else if (strcmp(key, kFolderSortKey) == 0)
      move_focused_folder_game(page, (down & kPadL1) ? -1 : 1);
    else if (strcmp(key, "cheats") == 0 &&
             step_cheat_tab((down & kPadL1) ? -1 : 1))
      queue_page_refresh(page, key);

    return;
  }

  if (strcmp(key, kFolderSortKey) == 0)
    return;

  if (strcmp(key, "cheats") == 0)
    ipc_send(LIST, {(int32_t)LIST_CHEATS, true});

  rescan_storage_for(key);
  queue_page_refresh(page, key);
}

void on_render_detour(MonoObject *Instance) {
  if (!OnRender_orig)
    return;

  flush_sliders();
  run_pending_folder_edit();

  align_right_hints();
  poll_hint_buttons();
  run_pending_page_refresh();
  sync_debug_row();
  run_clock_pass();

  if (debug_notice_accepted())
    open_debug_settings();

  static bool disc_pass_done = false;

  if (!disc_pass_done) {
    disc_pass_done = true;
    run_disc_pass();
  }

  if (!Game)
    return OnRender_orig(Instance);

  run_pending_app_reloads();

  static int wait = 0;

  if (wait > 0) {
    wait--;

    if (game_overlay_settling())
      update_game_overlay();

    return OnRender_orig(Instance);
  }

  update_game_overlay();
  update_info_panel(overlay_settings().options & SHELLUI_OPTION_OVERLAY);

  wait = 60;
  OnRender_orig(Instance);
}

#endif
