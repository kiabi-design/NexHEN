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
#include "mono_hooks.h"

#include <string>

void open_debug_settings();

#ifdef __ORBIS__

extern unsigned resource_hook, start_settings_hook;
extern unsigned topmenu_string_hook, topmenu_image_hook;
extern unsigned pad_event_hook;
extern unsigned home_pending;
extern unsigned settings_press_hook, settings_create_hook;
extern unsigned option_quit_hook, option_build_hook, option_add_hook;
extern unsigned menu_add_hook, menu_insert_hook;
extern unsigned power_terminate_hook;
extern void (*option_add)(MonoObject *, MonoString *, uint64_t, uint64_t,
                          MonoString *, MonoString *);

void sync_debug_gates();
void run_shortcut();
MonoObject *resource_stream_detour(MonoObject *instance, MonoString *name);
uint64_t pad_event_detour(uint64_t event, uint64_t b, uint64_t c, uint64_t d,
                          uint64_t e, uint64_t f);
uint64_t option_quit_detour(MonoObject *factory, MonoString *title);
uint64_t option_build_detour(MonoObject *factory);
void option_add_detour(MonoObject *factory, MonoString *label, uint64_t first,
                       uint64_t second, MonoString *title, MonoString *uri);
uint64_t menu_add_detour(MonoObject *manager, MonoObject *element,
                         MonoString *where);
uint64_t menu_insert_detour(MonoObject *manager, MonoObject *element,
                            MonoString *where);
void power_terminate_detour();
void ps_plus_launch_detour(MonoObject *);
MonoString *ps_plus_launch_url_detour(MonoObject *);
void start_settings_detour(MonoObject *instance);
MonoString *top_menu_string_detour(MonoString *name, MonoObject *list);
void top_menu_image_detour(void *a, void *b, MonoString *uri, void *d, void *e,
                           void *f);
void settings_press_detour(MonoObject *instance, MonoObject *element,
                           MonoObject *event);
void settings_create_detour(MonoObject *instance, MonoObject *element,
                            MonoObject *event);
void on_render_detour(MonoObject *instance);

#endif

#ifdef __PROSPERO__

const char *toolbox_refresh_key();
bool our_settings_page();
void rescan_storage_for(const std::string &page);

#endif
