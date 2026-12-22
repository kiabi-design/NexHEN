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

#include <sys/stat.h>

#define NAME "nexHEN"

#ifdef __ORBIS__

#define PLATFORM_NAME "PS4"

#define NAME_SYM NAME ""

#define FAN_TARGET_MIN 50u
#define FAN_TARGET_MAX 95u
#define FAN_TARGET_STOCK 79u

#define NEXHEN_PAYLOAD_PORT 9090

#define NEXHEN_PKG_PORT 12800

#define SHELLUI_GUARD_PORT 9029

#define DATA_DIR "/data/"

#endif

#ifdef __PROSPERO__

#define PLATFORM_NAME "PS5"

#define NAME_SYM NAME ""

#define FAN_TARGET_MIN 50
#define FAN_TARGET_MAX 95
#define FAN_TARGET_STOCK 95

#define NEXHEN_PKG_PORT 9090

#define DATA_DIR "/user/data/"
#define USER_DATA_DIR "/user/data"

#endif

#define TOOLBOX_TITLE "★ " NAME_SYM " Toolbox"

#define RPC_SERVER_PORT 8000

#define SYSTEM_TMP "/system_tmp/"
#define HEN_TMP SYSTEM_TMP NAME "/"
#define PAYLOAD_TMP HEN_TMP "payloads/"

static inline void hen_tmp_prepare() {
  mkdir(HEN_TMP, 0777);
  chmod(HEN_TMP, 0777);
  mkdir(PAYLOAD_TMP, 0777);
  chmod(PAYLOAD_TMP, 0777);
}

#define SANDBOX_DIR "/mnt/sandbox/"

#define HEN_DIRECTORY DATA_DIR NAME "/"
#define CONFIG_INI HEN_DIRECTORY "config.ini"
#define PAYLOADS_INI HEN_DIRECTORY "payloads.ini"
#define PLUGINS_INI HEN_DIRECTORY "plugins.ini"
#define UPDATE_FILE HEN_DIRECTORY "latest.elf"

#define ASSETS_DIR HEN_DIRECTORY "assets/"
#define ICONS_DIR ASSETS_DIR "icons/"

#ifdef __ORBIS__
// Cheats and plugins are shared with GoldHEN
#define GOLDHEN_DIRECTORY DATA_DIR "GoldHEN/"
#define CHEATS_DIRECTORY GOLDHEN_DIRECTORY "cheats/"
#define PLUGIN_DIR GOLDHEN_DIRECTORY "plugins/"
#else
#define CHEATS_DIRECTORY HEN_DIRECTORY "cheat/"
#define PLUGIN_DIR HEN_DIRECTORY "plugin/"
#endif
#define PAYLOAD_DIR HEN_DIRECTORY "payloads/"
#define PKGS_DIR HEN_DIRECTORY "pkg/"

#define DISC_PASS_MARKER HEN_TMP "nexhen-disc-pass"
#define CLOCK_MARKER HEN_TMP "nexhen-clock"
#define WELCOME_MARKER HEN_TMP "nexhen-welcome"
#define DAEMON_READY_MARKER HEN_TMP "daemon_ready"
#define SHELLUI_READY_MARKER HEN_TMP "shellui_ready"
#define UPDATE_PENDING_MARKER HEN_DIRECTORY "update.pending"

#ifdef __ORBIS__

#define LOGO_URI "file:///user" ICONS_DIR "logo_small.png"

#endif

#ifdef __PROSPERO__

#define DAEMON_RESTART_MARKER HEN_TMP "daemon_restart"
#define HEADSET_FILE HEN_TMP "nexhen-headset"
#define THREAD_REGISTRY HEN_TMP "shellui.threads"

#define RNPS_DUMP_DIR HEN_DIRECTORY "dumps/"

#define HOME_FOLDERS_FILE HEN_DIRECTORY "folders.json"

#define HOMEUI_NAV_ICON_DIR "/system_ex/vsh_asset/"
#define HOMEUI_NAV_ICON_FILE NAME "ic.png"
#define HOMEUI_NAV_ICON HOMEUI_NAV_ICON_DIR HOMEUI_NAV_ICON_FILE
#define HOMEUI_NAV_ITEM_ICON_1 "h1.png"
#define HOMEUI_NAV_ITEM_ICON_2 "h2.png"
#define HOMEUI_NAV_ITEM_ICON_3 "h3.png"
#define HOMEUI_NAV_ITEM_ICON_4 "h4.png"
#define HOMEUI_NAV_ITEM_ICON_5 "h5.png"

#define RNPS_SICON_NAME "nexhen_sicon"

#endif
