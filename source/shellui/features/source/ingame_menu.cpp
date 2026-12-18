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

#include "config.h"
#include "ipc.h"
#include "log.h"
#include "sdk_defs.h"
#include "shellui.h"
#include "i18n.h"
#include "system_includes.h"

#include "mono_defs.h"
#include "mono_funcs.h"
#include "mono_hooks.h"
#include "mono_utilities.h"

#include "ingame_menu.h"
#include "overlay.h"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <chrono>

using namespace overlay_detail;

namespace {

// PUI classes
MonoClass* panel_class() { return pui_class(pui_ui2, "Panel"); }
MonoClass* label_class() { return pui_class(pui_ui2, "Label"); }
MonoClass* button_class() { return pui_class(pui_ui2, "Button"); }
MonoClass* toggle_class() { return pui_class(pui_ui2, "ToggleSwitch"); }
MonoClass* widget_class() { return pui_class(pui_ui2, "Widget"); }

// Widget handles
uint32_t g_root_handle = 0;
uint32_t g_panel_handle = 0;
uint32_t g_tab_panel_handle = 0;
uint32_t g_list_panel_handle = 0;

// Tab buttons
uint32_t g_tab_buttons[INGAME_MENU_TAB_COUNT] = {0, 0};

// List items (max 64)
static constexpr int MAX_ITEMS = 64;
uint32_t g_item_panels[MAX_ITEMS] = {0};
uint32_t g_item_labels[MAX_ITEMS] = {0};
uint32_t g_item_toggles[MAX_ITEMS] = {0};

// State
InGameMenuState g_state{};
std::mutex g_state_mutex;
std::atomic<bool> g_widgets_built{false};
std::atomic<bool> g_refresh_needed{true};
std::atomic<uint64_t> g_last_input_time{0};

// Colors (matching overlay style)
constexpr float kPanelBgR = 0.0f, kPanelBgG = 0.0f, kPanelBgB = 0.0f, kPanelBgA = 0.85f;
constexpr float kAccentR = 1.0f, kAccentG = 0.0f, kAccentB = 1.0f, kAccentA = 1.0f;
constexpr float kTextR = 1.0f, kTextG = 1.0f, kTextB = 1.0f, kTextA = 1.0f;
constexpr float kDimTextR = 0.6f, kDimTextG = 0.6f, kDimTextB = 0.6f, kDimTextA = 1.0f;
constexpr float kSelectedBgR = 1.0f, kSelectedBgG = 0.0f, kSelectedBgB = 1.0f, kSelectedBgA = 0.3f;

// Layout constants
constexpr float kPanelWidth = 600.0f;
constexpr float kPanelHeight = 500.0f;
constexpr float kTabHeight = 50.0f;
constexpr float kItemHeight = 40.0f;
constexpr float kPadding = 16.0f;
constexpr float kTabIndicatorHeight = 3.0f;

// Timing
uint64_t get_time_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void set_text(uint32_t handle, const char* text) {
    MonoObject* label = handle_target(handle);
    if (label) {
        Set_Property(label_class(), label, "Text", mono_string_new(Root_Domain, text));
    }
}

void set_visible(uint32_t handle, bool visible) {
    MonoObject* widget = handle_target(handle);
    if (widget) {
        Set_Property(widget_class(), widget, "Visible", visible);
    }
}

void set_enabled(uint32_t handle, bool enabled) {
    MonoObject* widget = handle_target(handle);
    if (widget) {
        Set_Property(widget_class(), widget, "Enabled", enabled);
    }
}

MonoObject* create_panel(const char* name, float x, float y, float w, float h,
                         float r, float g, float b, float a) {
    MonoClass* klass = panel_class();
    void* args[] = { mono_string_new(Root_Domain, name) };
    MonoRoot panel(invoke_managed(klass, mono_class_get_method_from_name(klass, ".ctor", 1), nullptr, args));
    
    if (!panel.get()) return nullptr;
    
    Set_Property(klass, panel.get(), "X", x);
    Set_Property(klass, panel.get(), "Y", y);
    Set_Property(klass, panel.get(), "Width", w);
    Set_Property(klass, panel.get(), "Height", h);
    
    MonoObject* color = create_ui_color(r, g, b, a);
    Set_Property_Invoke(klass, panel.get(), "BackgroundColor", color);
    
    return panel.get();
}

MonoObject* create_label(const char* name, float x, float y, const char* text,
                         int font_size, bool bold, float r, float g, float b, float a) {
    MonoClass* klass = label_class();
    void* args[] = { mono_string_new(Root_Domain, name) };
    MonoRoot label(invoke_managed(klass, mono_class_get_method_from_name(klass, ".ctor", 1), nullptr, args));
    
    if (!label.get()) return nullptr;
    
    Set_Property(klass, label.get(), "X", x);
    Set_Property(klass, label.get(), "Y", y);
    Set_Property(klass, label.get(), "Text", mono_string_new(Root_Domain, text));
    
    MonoObject* font = create_ui_font(font_size, bold ? 1 : 0, 0);
    Set_Property(klass, label.get(), "Font", font);
    
    MonoObject* color = create_ui_color(r, g, b, a);
    Set_Property_Invoke(klass, label.get(), "TextColor", color);
    
    return label.get();
}

MonoObject* create_toggle(const char* name, float x, float y, bool initial_state) {
    MonoClass* klass = toggle_class();
    void* args[] = { mono_string_new(Root_Domain, name) };
    MonoRoot toggle(invoke_managed(klass, mono_class_get_method_from_name(klass, ".ctor", 1), nullptr, args));
    
    if (!toggle.get()) return nullptr;
    
    Set_Property(klass, toggle.get(), "X", x);
    Set_Property(klass, toggle.get(), "Y", y);
    Set_Property(klass, toggle.get(), "IsOn", initial_state);
    
    return toggle.get();
}

bool attach_widget(uint32_t& handle, MonoObject* widget, uint32_t parent = 0) {
    if (!widget) return false;
    
    handle = keep(widget);
    uint32_t parent_handle = parent ? parent : g_panel_handle;
    
    return widget_append_child(handle_target(parent_handle), handle_target(handle));
}

void forget_widget(uint32_t& handle) {
    if (handle) {
        remove_widget(&handle);
        handle = 0;
    }
}

void forget_all_widgets() {
    forget_widget(g_root_handle);
    forget_widget(g_panel_handle);
    forget_widget(g_tab_panel_handle);
    forget_widget(g_list_panel_handle);
    
    for (int i = 0; i < INGAME_MENU_TAB_COUNT; i++) {
        forget_widget(g_tab_buttons[i]);
    }
    
    for (int i = 0; i < MAX_ITEMS; i++) {
        forget_widget(g_item_panels[i]);
        forget_widget(g_item_labels[i]);
        forget_widget(g_item_toggles[i]);
    }
    
    g_widgets_built = false;
}

void build_widgets(MonoObject* scene_root) {
    forget_all_widgets();
    
    // Main panel (centered)
    float screen_w = Get_Property<float>(widget_class(), scene_root, "Width");
    float screen_h = Get_Property<float>(widget_class(), scene_root, "Height");
    
    float panel_x = (screen_w - kPanelWidth) / 2.0f;
    float panel_y = (screen_h - kPanelHeight) / 2.0f;
    
    // Root panel
    MonoObject* root_panel = create_panel("ingame_menu_root", panel_x, panel_y, kPanelWidth, kPanelHeight,
                                          kPanelBgR, kPanelBgG, kPanelBgB, kPanelBgA);
    if (!root_panel) return;
    g_root_handle = keep(root_panel);
    widget_append_child(scene_root, handle_target(g_root_handle));
    
    // Accent bar (left side)
    MonoObject* accent = create_panel("ingame_menu_accent", 0, 0, kTabIndicatorHeight, kPanelHeight,
                                      kAccentR, kAccentG, kAccentB, kAccentA);
    if (accent) attach_widget(g_panel_handle, accent, g_root_handle);
    
    // Title
    MonoObject* title = create_label("ingame_menu_title", kPadding + 10, kPadding, 
                                     "nexHEN In-Game Menu", 24, true,
                                     kAccentR, kAccentG, kAccentB, kAccentA);
    if (title) {
        uint32_t title_handle = keep(title);
        widget_append_child(handle_target(g_root_handle), handle_target(title_handle));
    }
    
    // Tab panel
    MonoObject* tab_panel = create_panel("ingame_menu_tabs", 0, kTabHeight, kPanelWidth, kTabHeight,
                                         0.1f, 0.1f, 0.1f, 0.5f);
    if (tab_panel) attach_widget(g_tab_panel_handle, tab_panel, g_root_handle);
    
    // Tab buttons
    const char* tab_names[INGAME_MENU_TAB_COUNT] = { tr("Plugins"), tr("Cheats") };
    float tab_width = kPanelWidth / INGAME_MENU_TAB_COUNT;
    
    for (int i = 0; i < INGAME_MENU_TAB_COUNT; i++) {
        MonoObject* btn = create_label(
            std::string("ingame_menu_tab_" + std::to_string(i)).c_str(),
            i * tab_width, 0, tab_names[i], 18, false,
            kTextR, kTextG, kTextB, kTextA
        );
        if (btn) {
            // Make it act like a button
            Set_Property(label_class(), btn, "Width", tab_width);
            Set_Property(label_class(), btn, "Height", kTabHeight);
            Set_Property(label_class(), btn, "TextAlignment", 1); // Center
            attach_widget(g_tab_buttons[i], btn, g_tab_panel_handle);
        }
    }
    
    // List panel (below tabs)
    float list_y = kTabHeight * 2;
    float list_h = kPanelHeight - list_y - kPadding;
    MonoObject* list_panel = create_panel("ingame_menu_list", 0, list_y, kPanelWidth, list_h,
                                          0.05f, 0.05f, 0.05f, 0.3f);
    if (list_panel) attach_widget(g_list_panel_handle, list_panel, g_root_handle);
    
    // Close hint
    MonoObject* hint = create_label("ingame_menu_hint", kPadding, kPanelHeight - kPadding - 20,
                                    tr("○ Close  △ Refresh  ◄/► Tabs  ▲/▼ Navigate  ✕ Toggle"),
                                    14, false, kDimTextR, kDimTextG, kDimTextB, kDimTextA);
    if (hint) {
        uint32_t hint_handle = keep(hint);
        widget_append_child(handle_target(g_root_handle), handle_target(hint_handle));
    }
    
    g_widgets_built = true;
    g_refresh_needed = true;
    hen_log(PASS, "[InGameMenu] Widgets built");
}

void refresh_list() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    
    if (!g_widgets_built) return;
    
    int count = (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) ? g_state.plugin_count : g_state.cheat_count;
    InGamePluginEntry* plugins = g_state.plugins;
    InGameCheatEntry* cheats = g_state.cheats;
    
    // Hide all items first
    for (int i = 0; i < MAX_ITEMS; i++) {
        set_visible(g_item_panels[i], false);
        set_visible(g_item_labels[i], false);
        set_visible(g_item_toggles[i], false);
    }
    
    // Show items for current tab
    for (int i = 0; i < count && i < MAX_ITEMS; i++) {
        // Item background panel
        float item_y = i * (kItemHeight + 4) + kPadding;
        MonoObject* item_panel = create_panel(
            std::string("item_bg_" + std::to_string(i)).c_str(),
            kPadding, item_y, kPanelWidth - kPadding * 2, kItemHeight,
            (i == g_state.selected_index) ? kSelectedBgR : 0.15f,
            (i == g_state.selected_index) ? kSelectedBgG : 0.15f,
            (i == g_state.selected_index) ? kSelectedBgB : 0.15f,
            (i == g_state.selected_index) ? kSelectedBgA : 0.5f
        );
        if (item_panel) {
            uint32_t handle = keep(item_panel);
            widget_append_child(handle_target(g_list_panel_handle), handle_target(handle));
            g_item_panels[i] = handle;
        }
        
        // Item label
        const char* name = (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) ? 
                           plugins[i].name : cheats[i].name;
        MonoObject* label = create_label(
            std::string("item_label_" + std::to_string(i)).c_str(),
            kPadding + 10, item_y + 4, name, 16, false,
            kTextR, kTextG, kTextB, kTextA
        );
        if (label) {
            uint32_t handle = keep(label);
            widget_append_child(handle_target(g_list_panel_handle), handle_target(handle));
            g_item_labels[i] = handle;
        }
        
        // Toggle switch
        bool enabled = (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) ?
                       plugins[i].loaded : cheats[i].enabled;
        MonoObject* toggle = create_toggle(
            std::string("item_toggle_" + std::to_string(i)).c_str(),
            kPanelWidth - kPadding - 80, item_y + 4, enabled
        );
        if (toggle) {
            uint32_t handle = keep(toggle);
            widget_append_child(handle_target(g_list_panel_handle), handle_target(handle));
            g_item_toggles[i] = handle;
        }
        
        // Description for cheats
        if (g_state.current_tab == INGAME_MENU_TAB_CHEATS && cheats[i].description[0]) {
            MonoObject* desc = create_label(
                std::string("item_desc_" + std::to_string(i)).c_str(),
                kPadding + 10, item_y + 22, cheats[i].description, 12, false,
                kDimTextR, kDimTextG, kDimTextB, kDimTextA
            );
            if (desc) {
                uint32_t handle = keep(desc);
                widget_append_child(handle_target(g_list_panel_handle), handle_target(handle));
            }
        }
    }
    
    // Update tab button highlights
    for (int i = 0; i < INGAME_MENU_TAB_COUNT; i++) {
        MonoObject* btn = handle_target(g_tab_buttons[i]);
        if (btn) {
            if (i == g_state.current_tab) {
                Set_Property(label_class(), btn, "TextColor", 
                    create_ui_color(kAccentR, kAccentG, kAccentB, kAccentA));
            } else {
                Set_Property(label_class(), btn, "TextColor", 
                    create_ui_color(kDimTextR, kDimTextG, kDimTextB, kDimTextA));
            }
        }
    }
    
    g_refresh_needed = false;
}

std::string ipc_list_plugins() {
    std::string response;
    if (ipc_send(LIST, {LIST_PLUGINS}, response)) {
        return response;
    }
    return "";
}

std::string ipc_list_cheats() {
    std::string response;
    if (ipc_send(LIST, {LIST_CHEATS, true}, response)) { // true = refresh
        return response;
    }
    return "";
}

bool ipc_set_plugin(const char* path, bool enabled) {
    std::string response;
    return ipc_send(SET_PLUGIN, {-1, path, enabled, ""}, response);
}

bool ipc_toggle_cheat(int index) {
    std::string response;
    return ipc_send(ACTION, {ACTION_CHEAT_TOGGLE, index}, response);
}

void parse_plugins_xml(const std::string& xml) {
    tinyxml2::XMLDocument doc;
    if (doc.Parse(xml.c_str()) != tinyxml2::XML_SUCCESS) return;
    
    tinyxml2::XMLElement* root = doc.FirstChildElement("plugins");
    if (!root) return;
    
    g_state.plugin_count = 0;
    for (tinyxml2::XMLElement* plugin = root->FirstChildElement("plugin"); 
         plugin && g_state.plugin_count < 64; 
         plugin = plugin->NextSiblingElement("plugin")) {
        
        InGamePluginEntry& entry = g_state.plugins[g_state.plugin_count];
        entry.loaded = plugin->BoolAttribute("loaded");
        entry.elf = plugin->BoolAttribute("elf");
        entry.auto_all = plugin->BoolAttribute("auto_all");
        
        strncpy(entry.name, plugin->Attribute("name") ?: "", sizeof(entry.name) - 1);
        strncpy(entry.path, plugin->Attribute("path") ?: "", sizeof(entry.path) - 1);
        strncpy(entry.auto_titles, plugin->Attribute("auto_titles") ?: "", sizeof(entry.auto_titles) - 1);
        
        g_state.plugin_count++;
    }
    
    // Get title ID
    const char* tid = root->Attribute("title_id");
    if (tid) strncpy(g_state.current_tid, tid, sizeof(g_state.current_tid) - 1);
}

void parse_cheats_xml(const std::string& xml) {
    tinyxml2::XMLDocument doc;
    if (doc.Parse(xml.c_str()) != tinyxml2::XML_SUCCESS) return;
    
    tinyxml2::XMLElement* root = doc.FirstChildElement("cheats");
    if (!root) return;
    
    g_state.cheat_count = 0;
    for (tinyxml2::XMLElement* cheat = root->FirstChildElement("cheat"); 
         cheat && g_state.cheat_count < 64; 
         cheat = cheat->NextSiblingElement("cheat")) {
        
        InGameCheatEntry& entry = g_state.cheats[g_state.cheat_count];
        entry.enabled = cheat->BoolAttribute("enabled");
        entry.index = g_state.cheat_count;
        
        strncpy(entry.name, cheat->Attribute("name") ?: "", sizeof(entry.name) - 1);
        strncpy(entry.description, cheat->Attribute("description") ?: "", sizeof(entry.description) - 1);
        strncpy(entry.file, cheat->Attribute("file") ?: "", sizeof(entry.file) - 1);
        
        g_state.cheat_count++;
    }
}

void refresh_from_daemon() {
    if (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) {
        std::string xml = ipc_list_plugins();
        if (!xml.empty()) {
            parse_plugins_xml(xml);
        }
    } else {
        std::string xml = ipc_list_cheats();
        if (!xml.empty()) {
            parse_cheats_xml(xml);
        }
    }
    g_state.last_refresh = get_time_ms();
    g_refresh_needed = true;
}

} // anonymous namespace

// Public API

void ingame_menu_init() {
    g_state = InGameMenuState{};
    g_state.current_tab = INGAME_MENU_TAB_PLUGINS;
    g_state.selected_index = 0;
    g_state.last_refresh = get_time_ms();
    hen_log(INFO, "[InGameMenu] Initialized");
}

void ingame_menu_shutdown() {
    // Widgets will be cleaned up when scene changes
    hen_log(INFO, "[InGameMenu] Shutdown");
}

void ingame_menu_update() {
    if (!g_state.open) return;
    
    MonoRoot root(scene_root("Game"));
    if (!root.get()) return;
    
    if (!g_widgets_built) {
        build_widgets(root.get());
    }
    
    if (g_refresh_needed) {
        refresh_list();
    }
    
    // Ensure widgets are parented to current scene root
    if (handle_target(g_root_handle) != root.get()) {
        widget_append_child(root.get(), handle_target(g_root_handle));
    }
}

void ingame_menu_render() {
    // Called from overlay thread - update is handled in ingame_menu_update
}

bool ingame_menu_handle_pad(uint32_t buttons, uint32_t prev_buttons) {
    if (!g_state.open) return false;
    
    uint64_t now = get_time_ms();
    g_last_input_time = now;
    
    uint32_t pressed = buttons & ~prev_buttons;
    uint32_t released = prev_buttons & ~buttons;
    
    // Close menu: Circle or Options
    if (pressed & (SCE_PAD_BUTTON_CIRCLE | SCE_PAD_BUTTON_START)) {
        ingame_menu_close();
        return true;
    }
    
    // Refresh: Triangle
    if (pressed & SCE_PAD_BUTTON_TRIANGLE) {
        refresh_from_daemon();
        return true;
    }
    
    // Tabs: Left/Right or L1/R1
    if (pressed & (SCE_PAD_BUTTON_LEFT | SCE_PAD_BUTTON_L1)) {
        g_state.current_tab = (InGameMenuTab)((g_state.current_tab + INGAME_MENU_TAB_COUNT - 1) % INGAME_MENU_TAB_COUNT);
        g_state.selected_index = 0;
        g_refresh_needed = true;
        return true;
    }
    
    if (pressed & (SCE_PAD_BUTTON_RIGHT | SCE_PAD_BUTTON_R1)) {
        g_state.current_tab = (InGameMenuTab)((g_state.current_tab + 1) % INGAME_MENU_TAB_COUNT);
        g_state.selected_index = 0;
        g_refresh_needed = true;
        return true;
    }
    
    // Navigation: Up/Down
    int count = (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) ? g_state.plugin_count : g_state.cheat_count;
    
    if (pressed & SCE_PAD_BUTTON_UP) {
        g_state.selected_index = (g_state.selected_index + count - 1) % count;
        g_refresh_needed = true;
        return true;
    }
    
    if (pressed & SCE_PAD_BUTTON_DOWN) {
        g_state.selected_index = (g_state.selected_index + 1) % count;
        g_refresh_needed = true;
        return true;
    }
    
    // Toggle: Cross
    if (pressed & SCE_PAD_BUTTON_CROSS) {
        if (g_state.current_tab == INGAME_MENU_TAB_PLUGINS) {
            if (g_state.selected_index >= 0 && g_state.selected_index < g_state.plugin_count) {
                InGamePluginEntry& plugin = g_state.plugins[g_state.selected_index];
                bool new_state = !plugin.loaded;
                if (ipc_set_plugin(plugin.path, new_state)) {
                    plugin.loaded = new_state;
                    g_refresh_needed = true;
                }
            }
        } else {
            if (g_state.selected_index >= 0 && g_state.selected_index < g_state.cheat_count) {
                InGameCheatEntry& cheat = g_state.cheats[g_state.selected_index];
                if (ipc_toggle_cheat(cheat.index)) {
                    cheat.enabled = !cheat.enabled;
                    g_refresh_needed = true;
                }
            }
        }
        return true;
    }
    
    return false;
}

void ingame_menu_open() {
    if (g_state.open) return;
    
    g_state.open = true;
    g_state.selected_index = 0;
    g_refresh_needed = true;
    
    // Refresh data from daemon
    refresh_from_daemon();
    
    hen_log(INFO, "[InGameMenu] Opened");
}

void ingame_menu_close() {
    if (!g_state.open) return;
    
    g_state.open = false;
    
    // Hide widgets
    MonoRoot root(scene_root("Game"));
    if (root.get() && g_widgets_built) {
        forget_all_widgets();
    }
    
    hen_log(INFO, "[InGameMenu] Closed");
}

bool ingame_menu_is_open() {
    return g_state.open;
}

void ingame_menu_refresh() {
    refresh_from_daemon();
}

const InGameMenuState* ingame_menu_get_state() {
    return &g_state;
}
