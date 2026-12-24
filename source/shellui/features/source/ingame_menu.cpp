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
#include "i18n.h"
#include "ipc.h"
#include "log.h"
#include "sdk_defs.h"
#include "shellui.h"
#include "system_includes.h"

#include "mono_defs.h"
#include "mono_funcs.h"
#include "mono_helpers.h"
#include "mono_hooks.h"
#include "mono_utilities.h"

#include "ingame_menu.h"
#include "ingame_menu_art.h"
#include "menu_input.h"
#include "overlay.h"
#include "overlay_internal.h"

#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <tinyxml2.h>

namespace {

using namespace menu_input;

uint64_t now_ms() {
  struct timespec ts {};

  clock_gettime(CLOCK_MONOTONIC, &ts);

  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---------------------------------------------------------------- controller

// PUI's UIGamePad only sees input meant for ShellUI, never the game's, so the
// pad is read through libScePad directly.
struct Pad {
  int (*set_privilege)(int);
  int (*get_handle)(int, int, int);
  int (*open)(int, int, int, const void *);
  int (*read_state)(int, void *);
  int (*foreground_user)(int *);
  bool resolved, failed_logged;
  int user = -1, handle = -1;
  uint64_t next_check;
};

Pad pad;

template <typename T> void resolve(int module, const char *name, T &out) {
  void *address = nullptr;

  if (module >= 0 && !sceKernelDlsym(module, name, &address))
    out = reinterpret_cast<T>(address);
}

bool load_pad_library() {
  if (pad.resolved)
    return pad.read_state != nullptr;

  pad.resolved = true;

  const int lib =
      sceKernelLoadStartModule("libScePad.sprx", 0, nullptr, 0, 0, 0);
  const int users =
      sceKernelLoadStartModule("libSceUserService.sprx", 0, nullptr, 0, 0, 0);
  int (*init)(void) = nullptr;

  resolve(lib, "scePadInit", init);
  resolve(lib, "scePadSetProcessPrivilege", pad.set_privilege);
  resolve(lib, "scePadGetHandle", pad.get_handle);
  resolve(lib, "scePadOpen", pad.open);
  resolve(lib, "scePadReadState", pad.read_state);
  resolve(users, "sceUserServiceGetForegroundUser", pad.foreground_user);

  if (!pad.get_handle || !pad.open || !pad.foreground_user)
    pad.read_state = nullptr;

  if (!pad.read_state) {
    hen_log(FAIL, "[InGameMenu] libScePad unavailable (pad=%d user=%d)", lib,
            users);
    return false;
  }

  if (init)
    init(); // ShellUI has usually done this already

  if (pad.set_privilege)
    hen_log(INFO, "[InGameMenu] scePadSetProcessPrivilege = 0x%x",
            (unsigned)pad.set_privilege(1));

  return true;
}

uint32_t read_buttons(uint64_t now) {
  if (!load_pad_library())
    return 0;

  if (now >= pad.next_check) {
    pad.next_check = now + 1000;

    int user = -1;

    if (!pad.foreground_user(&user) && user != -1 &&
        (user != pad.user || pad.handle < 0)) {
      pad.user = user;
      pad.handle = pad.get_handle(user, 0, 0);

      if (pad.handle < 0)
        pad.handle = pad.open(user, 0, 0, nullptr);

      if (pad.handle >= 0 || !pad.failed_logged)
        hen_log(INFO, "[InGameMenu] Pad handle for user 0x%x = 0x%x",
                (unsigned)user, (unsigned)pad.handle);

      pad.failed_logged = pad.handle < 0;
    }
  }

  if (pad.handle < 0)
    return 0;

  alignas(8) uint8_t data[512] = {}; // larger than ScePadData on both consoles

  if (pad.read_state(pad.handle, data) < 0) {
    pad.handle = -1;
    return 0;
  }

  uint32_t buttons = 0;

  memcpy(&buttons, data, sizeof(buttons));

  return buttons;
}

// ------------------------------------------------------------------ settings

struct Settings {
  bool enabled, block;
  unsigned preset;
  uint32_t mask, hold_ms;
};

Settings settings{};
uint64_t settings_until;

void refresh_settings(uint64_t now) {
  if (now < settings_until)
    return;

  settings_until = now + 500;

#ifdef __ORBIS__
  // ShellUI on PS4 gets its settings pushed by the daemon
  settings.enabled = shellui_options() & SHELLUI_OPTION_INGAME_MENU;
  settings.block = shellui_options() & SHELLUI_OPTION_INGAME_BLOCK;
#else
  settings.enabled = config_enabled("menu.enabled");
#endif
  settings.preset = number_setting(SHELLUI_NUMBER_MENU_PRESET);
  settings.mask = hotkey_mask(settings.preset,
                              number_setting(SHELLUI_NUMBER_MENU_HOTKEY));
  settings.hold_ms = number_setting(SHELLUI_NUMBER_MENU_HOLD) * 1000;
}

// ---------------------------------------------------------------------- data

enum Tab { kPlugins, kCheats, kTabs };

struct Entry {
  std::string name;
  bool on;
  int index; // cheat index
};

bool is_open;
unsigned open_requested;
int tab, selected, scroll, game_pid = -1;
std::vector<Entry> entries;
std::string status;
bool dirty;

void load_plugins() {
  std::string xml;

  if (!ipc_send(LIST, {(int32_t)LIST_PLUGINS}, &xml)) {
    status = tr("Cannot reach the daemon");
    return;
  }

  tinyxml2::XMLDocument doc;

  if (doc.Parse(xml.c_str()) != tinyxml2::XML_SUCCESS)
    return;

  tinyxml2::XMLElement *root = doc.FirstChildElement("plugins");

  if (!root)
    return;

  game_pid = root->IntAttribute("pid", -1);

  for (auto *item = root->FirstChildElement("plugin"); item;
       item = item->NextSiblingElement("plugin")) {
    const char *name = item->Attribute("name");

    if (name)
      entries.push_back({name, item->BoolAttribute("loaded"), -1});
  }
}

void load_cheats(bool rescan) {
  std::string text;

  if (!ipc_send(LIST, {(int32_t)LIST_CHEATS, rescan}, &text)) {
    status = tr("Cannot reach the daemon");
    return;
  }

  // one cheat per line: index \t enabled \t name \t description \t file
  for (size_t at = 0; at < text.size();) {
    size_t end = text.find('\n', at);

    if (end == std::string::npos)
      end = text.size();

    const std::string line = text.substr(at, end - at);
    const size_t first = line.find('\t');
    const size_t second =
        first == std::string::npos ? first : line.find('\t', first + 1);

    at = end + 1;

    if (second == std::string::npos)
      continue;

    const size_t third = line.find('\t', second + 1);

    entries.push_back(
        {line.substr(second + 1, third == std::string::npos
                                     ? third
                                     : third - second - 1),
         line.compare(first + 1, second - first - 1, "1") == 0,
         atoi(line.c_str())});
  }
}

void reload(bool rescan) {
  entries.clear();

  if (tab == kPlugins)
    load_plugins();
  else
    load_cheats(rescan);

  if (selected >= (int)entries.size())
    selected = entries.empty() ? 0 : (int)entries.size() - 1;

  dirty = true;
}

void toggle_selected() {
  if (selected < 0 || selected >= (int)entries.size())
    return;

  const Entry entry = entries[selected];
  status.clear();

  if (tab == kPlugins) {
    if (!ipc_send(SET_PLUGIN, {(int32_t)game_pid, entry.name, !entry.on}))
      status = tr("Could not switch the plugin");
  } else if (!ipc_send(ACTION, {(int32_t)ACTION_CHEAT_TOGGLE,
                                (int32_t)entry.index})) {
    status = tr("That cheat could not be applied");
  }

  reload(false);
}

// ------------------------------------------------------------ input blocking

bool blocking;

// PS4 only (settings.block is never set on PS5). The daemon hooks the game's
// pad functions. The release waits until the buttons are up so that the press
// which closed the menu does not reach the game.
void update_blocking(uint32_t buttons) {
#ifdef __ORBIS__
  if (is_open && settings.block)
    blocking = true;
  else if (!(buttons & 0x7FFFFFFF))
    blocking = false;

  request_pad_block(blocking);

  if (!is_open)
    return;

  // Diagnostic line, kept until blocking is confirmed on the console.
  const std::string line =
      "Block: " + (settings.block ? pad_block_reply() : std::string("off"));

  // Only a failure is worth screen space.
  const bool failed = line.rfind("Block: FAIL", 0) == 0;

  if (status.empty() || status.rfind("Block: ", 0) == 0) {
    const std::string wanted = failed ? line : std::string();

    if (status != wanted) {
      status = wanted;
      dirty = true;
    }
  }
#endif
}

// ------------------------------------------------------------------- drawing

constexpr int kRows = 7;
constexpr float kWidth = 440.0f, kRowHeight = 40.0f, kListTop = 92.0f;
constexpr float kHeight = kListTop + kRows * kRowHeight + 66.0f; // = panel art
constexpr float kMargin = 36.0f; // distance from the top right corner

uint32_t root_handle;
std::vector<uint32_t> widgets;
// The first widgets (background, icons) stay on screen between redraws, so
// their pictures are not loaded again on every button press.
size_t fixed_widgets;

void clear_widgets(bool attached) {
  for (uint32_t &handle : widgets) {
    if (attached)
      remove_widget(&handle);
    else
      release_handle(&handle);
  }

  widgets.clear();
  release_handle(&root_handle);
}

void add(MonoObject *root, MonoObject *widget) {
  if (!widget)
    return;

  uint32_t handle = keep(widget);

  if (widget_append_child(root, handle_target(handle)))
    widgets.push_back(handle);
  else
    release_handle(&handle);
}

void box(MonoObject *root, float x, float y, float w, float h, float r, float g,
         float b, float a) {
  char name[32];

  snprintf(name, sizeof(name), "nx_igm_%u", (unsigned)widgets.size());
  add(root, create_panel(name, x, y, w, h, r, g, b, a));
}

void text(MonoObject *root, float x, float y, const std::string &value,
          int size, float r, float g, float b) {
  char name[32];

  snprintf(name, sizeof(name), "nx_igm_%u", (unsigned)widgets.size());
  add(root, create_label(name, x, y, value.c_str(),
                         create_ui_font(size, 0, 0), 0, 0, r, g, b, 1.0f));
}

// Cuts long names on a UTF-8 boundary.
std::string shortened(const std::string &value, size_t limit) {
  size_t at = 0, letters = 0;

  while (at < value.size() && letters < limit) {
    ++at;

    while (at < value.size() && (value[at] & 0xC0) == 0x80)
      ++at;

    ++letters;
  }

  return at < value.size() ? value.substr(0, at) + "..." : value;
}

// Removes everything drawn after the fixed widgets.
void clear_rows() {
  while (widgets.size() > fixed_widgets) {
    remove_widget(&widgets.back());
    widgets.pop_back();
  }
}

// ShellUI loads pictures from files, so the built-in art is written out once.
void write_art() {
  static bool written;

  if (written)
    return;

  written = true;
  mkdir(ICONS_DIR, 0777);

  for (const auto &art : menu_art::kArt) {
    const std::string path = std::string(ICONS_DIR) + art.file;
    FILE *file = fopen(path.c_str(), "wb");

    if (!file || fwrite(art.data, 1, art.size, file) != art.size)
      hen_log(ERROR, "[InGameMenu] Cannot write %s", path.c_str());

    if (file)
      fclose(file);
  }
}

// A picture, or a plain rectangle if it cannot be loaded.
void image(MonoObject *root, float x, float y, float w, float h,
           menu_art::Id id, float r, float g, float b) {
  char name[32];

  snprintf(name, sizeof(name), "nx_igm_%u", (unsigned)widgets.size());

  const std::string uri =
      std::string("file:///user" ICONS_DIR) + menu_art::kArt[id].file;
  MonoObject *picture = create_image(name, x, y, w, h, uri.c_str());

  if (picture)
    add(root, picture);
  else
    box(root, x, y, w, h, r, g, b, 1.0f);
}

void hint(MonoObject *root, float x, float y, menu_art::Id id,
          const char *label) {
  image(root, x, y, 22.0f, 22.0f, id, 0.2f, 0.22f, 0.28f);
  text(root, x + 30, y + 1, label, 15, 0.75f, 0.8f, 0.88f);
}

void draw(MonoObject *root) {
  float screen_w = Get_Property<float>(widget_class(), root, "Width");

  if (screen_w < 640.0f)
    screen_w = kScreenWidth;

  const float x = screen_w - kWidth - kMargin;
  const float y = kMargin;

  if (widgets.empty()) {
    root_handle = keep(root);
    write_art();

    image(root, x, y, kWidth, kHeight, menu_art::a_panel, 0.06f, 0.09f, 0.17f);
    text(root, x + 18, y + 12, tr("nexHEN In-Game Menu"), 20, 0.5f, 0.78f,
         1.0f);
    image(root, x + 14, y + 54, 32.0f, 20.0f, menu_art::a_l1, 0.2f, 0.22f, 0.28f);
    image(root, x + kWidth - 46, y + 54, 32.0f, 20.0f, menu_art::a_r1, 0.2f,
          0.22f, 0.28f);

    const float footer = y + kHeight - 34;

    hint(root, x + 16, footer, menu_art::a_cross, tr("Toggle"));
    hint(root, x + 166, footer, menu_art::a_circle, tr("Close"));
    hint(root, x + 306, footer, menu_art::a_triangle, tr("Refresh"));
    fixed_widgets = widgets.size();
  }

  const char *names[kTabs] = {tr("Plugins"), tr("Cheats")};

  for (int i = 0; i < kTabs; ++i) {
    const float left = x + 52 + i * 146.0f;
    const bool active = i == tab;

    if (active)
      image(root, left, y + 49, 190.0f, 30.0f, menu_art::a_tab, 0.0f, 0.44f,
            0.82f);

    text(root, left + 56, y + 53, names[i], 17, active ? 1.0f : 0.6f,
         active ? 1.0f : 0.66f, active ? 1.0f : 0.76f);
  }

  if (selected < scroll)
    scroll = selected;

  if (selected >= scroll + kRows)
    scroll = selected - kRows + 1;

  for (int row = 0; row < kRows && scroll + row < (int)entries.size(); ++row) {
    const Entry &entry = entries[scroll + row];
    const float top = y + kListTop + row * kRowHeight;

    if (scroll + row == selected)
      image(root, x + 8, top, 424.0f, 36.0f, menu_art::a_row, 0.0f, 0.3f,
            0.6f);

    text(root, x + 20, top + 8, shortened(entry.name, 30), 17, 1.0f, 1.0f,
         1.0f);
    image(root, x + kWidth - 68, top + 5, 48.0f, 26.0f,
          entry.on ? menu_art::a_on : menu_art::a_off, entry.on ? 0.0f : 0.32f,
          entry.on ? 0.5f : 0.35f, entry.on ? 0.92f : 0.42f);
  }

  if (entries.empty())
    text(root, x + 20, y + kListTop + 8,
         tr(tab == kPlugins ? "No plugins found"
                            : "No cheats for this game"),
         17, 0.6f, 0.7f, 0.85f);

  if ((int)entries.size() > kRows)
    text(root, x + kWidth - 76, y + 16,
         trf("%u of %u", (unsigned)(selected + 1), (unsigned)entries.size()),
         14, 0.6f, 0.7f, 0.85f);

  if (!status.empty())
    text(root, x + 18, y + kHeight - 66, status, 13, 1.0f, 0.55f, 0.45f);
}

void present() {
  MonoRoot root(scene_root("Game"));

  if (!root.get())
    return;

  const bool same = root_handle && handle_target(root_handle) == root.get();

  if (!dirty && same)
    return;

  if (same)
    clear_rows();
  else
    clear_widgets(false);

  draw(root.get());
  dirty = false;
}

// ---------------------------------------------------------------------- menu

void open_menu() {
  if (is_open)
    return;

  if (overlay_detail::running_app() <= 0) {
    ui_notify(tr("The in-game menu only opens while a game is running"));
    return;
  }

  tab = kPlugins;
  selected = scroll = 0;
  status.clear();
  is_open = true;
  reload(false);
  hen_log(INFO, "[InGameMenu] Opened");
}

void navigate(uint32_t pressed) {
  const int count = (int)entries.size();

  if (pressed & kCircle) {
    ingame_menu_close();
  } else if (pressed & (kLeft | kRight | kL1 | kR1)) {
    tab = tab == kPlugins ? kCheats : kPlugins;
    selected = scroll = 0;
    status.clear();
    reload(tab == kCheats);
  } else if (pressed & kTriangle) {
    status.clear();
    reload(true);
  } else if ((pressed & (kUp | kDown)) && count) {
    selected = (selected + (pressed & kUp ? count - 1 : 1)) % count;
    dirty = true;
  } else if (pressed & kCross) {
    toggle_selected();
  }
}

} // namespace

void ingame_menu_frame() {
  static menu_input::Combo combo;
  static uint32_t previous;
  static uint64_t next_app_check;

  const uint64_t now = now_ms();

  refresh_settings(now);

  const bool requested =
      __atomic_exchange_n(&open_requested, 0, __ATOMIC_ACQ_REL);

  if (!settings.enabled) {
    ingame_menu_close();

    if (blocking)
      update_blocking(read_buttons(now));

    return;
  }

  const uint32_t buttons = read_buttons(now);
  const bool fired = combo.update(buttons, settings.mask, settings.preset,
                                  settings.hold_ms, now);
  const uint32_t pressed = buttons & ~previous;

  previous = buttons;

  if (fired) {
    hen_log(INFO, "[InGameMenu] Hotkey 0x%x", (unsigned)settings.mask);

    if (is_open)
      ingame_menu_close();
    else
      open_menu();
  } else if (requested) {
    open_menu();
  } else if (is_open && (buttons & settings.mask) != settings.mask) {
    navigate(pressed);
  }

  if (is_open && now >= next_app_check) {
    next_app_check = now + 1000;

    if (overlay_detail::running_app() <= 0)
      ingame_menu_close();
  }

  update_blocking(buttons);

  if (is_open)
    present();
}

void ingame_menu_request_open() {
  __atomic_store_n(&open_requested, 1u, __ATOMIC_RELEASE);
}

void ingame_menu_close() {
  if (!is_open)
    return;

  is_open = false;

  MonoRoot root(scene_root("Game"));

  clear_widgets(root.get() && root_handle &&
                handle_target(root_handle) == root.get());
  entries.clear();
  hen_log(INFO, "[InGameMenu] Closed");
}

bool ingame_menu_is_open() { return is_open; }
