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

/* Connection sharing TTL. Sets the IP time-to-live the console puts on
 * outgoing packets, through the net.inet.ip.ttl and net.inet6.ip6.hlim
 * sysctls, and keeps it applied: the value is checked every few seconds so it
 * comes back after rest mode or a network change. */

#include "config.h"
#include "daemon.h"
#include "globals.h"
#include "log.h"
#include "shellui.h"
#include "system_includes.h"

#include <time.h>

#define TTL_POLL_SECONDS 5
#define TTL_MIB_V4 "net.inet.ip.ttl"
#define TTL_MIB_V6 "net.inet6.ip6.hlim"

static std::mutex ttl_mutex;
static bool ttl_managed;

static bool read_ttl(int &value) {
  size_t length = sizeof(value);

  return !sysctlbyname(TTL_MIB_V4, &value, &length, nullptr, 0);
}

static bool write_ttl(int value) {
  int verified = 0;

  if (sysctlbyname(TTL_MIB_V4, nullptr, nullptr, &value, sizeof(value)))
    return false;

  /* IPv6 is best effort; some firmware has no hop limit knob. */
  sysctlbyname(TTL_MIB_V6, nullptr, nullptr, &value, sizeof(value));

  return read_ttl(verified) && verified == value;
}

/* 0 means "leave the system's own value alone". */
static int configured_ttl() {
  const config_map settings = read_config();

  switch (config_number(settings, "network.ttl_mode", TTL_MODE_OFF)) {
  case TTL_MODE_65:
    return 65;
  case TTL_MODE_64:
    return 64;
  case TTL_MODE_128:
    return 128;
  case TTL_MODE_CUSTOM: {
    int custom = config_number(settings, "network.ttl_custom", 65);

    return custom >= 1 && custom <= 255 ? custom : 65;
  }
  default:
    return 0;
  }
}

bool apply_ttl(bool restore_stock, std::string &error) {
  std::lock_guard<std::mutex> guard(ttl_mutex);

  const int target = configured_ttl();
  int current = 0;

  if (!read_ttl(current)) {
    error = "Cannot read " TTL_MIB_V4 ": " + std::string(strerror(errno));
    return false;
  }

  /* With the setting off, only undo a change nexHEN made itself, unless the
   * person has just switched it off and asked for the stock value back. */
  if (!target && !ttl_managed && !restore_stock)
    return true;

  const int wanted = target ? target : TTL_STOCK;

  if (current != wanted) {
    if (!write_ttl(wanted)) {
      error = "Cannot set " TTL_MIB_V4 " to " + std::to_string(wanted) + ": " +
              std::string(strerror(errno));
      return false;
    }

    hen_log(PASS, "[TTL] %d -> %d; verified", current, wanted);
  }

  ttl_managed = target != 0;

  return true;
}

void update_ttl_control() {
  static time_t next;
  static std::string reported;

  timespec now{};

  clock_gettime(CLOCK_MONOTONIC, &now);

  if (now.tv_sec < next)
    return;

  next = now.tv_sec + TTL_POLL_SECONDS;

  std::string error;

  if (!apply_ttl(false, error) && error != reported)
    hen_log(INFO, "[TTL] %s", error.c_str());

  reported = error;
}
