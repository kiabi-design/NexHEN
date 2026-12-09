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

/* PS4 does not resolve these sysctls by name (sysctlbyname fails with
 * ENOENT), so they are addressed by number first: net.inet.ip.ttl is
 * CTL_NET, PF_INET, IPPROTO_IP, IPCTL_DEFTTL and net.inet6.ip6.hlim is
 * CTL_NET, PF_INET6, IPPROTO_IPV6, IPV6CTL_DEFHLIM. The name is the fallback. */
static const int ttl_mib_v4[4] = {4, 2, 0, 3};
static const int ttl_mib_v6[4] = {4, 28, 41, 3};

static std::mutex ttl_mutex;
static bool ttl_managed;

static bool read_value(const int *mib, const char *name, int &value,
                       std::string &error) {
  size_t length = sizeof(value);

  if (!sysctl(mib, 4, &value, &length, nullptr, 0))
    return true;

  const int by_number = errno;

  length = sizeof(value);

  if (!sysctlbyname(name, &value, &length, nullptr, 0))
    return true;

  error = "Cannot read " + std::string(name) + " (by number: " +
          strerror(by_number) + "; by name: " + strerror(errno) + ")";

  return false;
}

static bool write_value(const int *mib, const char *name, int value) {
  if (!sysctl(mib, 4, nullptr, nullptr, &value, sizeof(value)))
    return true;

  return !sysctlbyname(name, nullptr, nullptr, &value, sizeof(value));
}

static bool read_ttl(int &value, std::string &error) {
  return read_value(ttl_mib_v4, TTL_MIB_V4, value, error);
}

static bool write_ttl(int value, std::string &error) {
  int verified = 0;

  if (!write_value(ttl_mib_v4, TTL_MIB_V4, value)) {
    error = "Cannot set " TTL_MIB_V4 " to " + std::to_string(value) + ": " +
            std::string(strerror(errno));
    return false;
  }

  /* IPv6 is best effort; some firmware has no hop limit knob. */
  write_value(ttl_mib_v6, TTL_MIB_V6, value);

  if (!read_ttl(verified, error))
    return false;

  if (verified != value) {
    error = "Kernel kept " TTL_MIB_V4 " at " + std::to_string(verified) +
            " instead of " + std::to_string(value);
    return false;
  }

  return true;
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

  if (!read_ttl(current, error))
    return false;

  /* With the setting off, only undo a change nexHEN made itself, unless the
   * person has just switched it off and asked for the stock value back. */
  if (!target && !ttl_managed && !restore_stock)
    return true;

  const int wanted = target ? target : TTL_STOCK;

  if (current != wanted) {
    if (!write_ttl(wanted, error))
      return false;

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

int ttl_configured() { return configured_ttl(); }

bool ttl_kernel_value(int &value, std::string &error) {
  std::lock_guard<std::mutex> guard(ttl_mutex);

  return read_ttl(value, error);
}

/* 0 turns the setting off; 64, 65 and 128 pick their toolbox presets; any
 * other value from 1 to 255 is stored as the custom TTL. `saved` tells the
 * caller whether the choice reached config.ini even if applying it failed. */
bool ttl_set_value(int value, bool &saved, std::string &error) {
  saved = false;

  if (value < 0 || value > 255) {
    error = "TTL must be 0 (off) or 1 to 255";
    return false;
  }

  unsigned mode = TTL_MODE_CUSTOM;

  if (value == 0)
    mode = TTL_MODE_OFF;
  else if (value == 65)
    mode = TTL_MODE_65;
  else if (value == 64)
    mode = TTL_MODE_64;
  else if (value == 128)
    mode = TTL_MODE_128;

  if ((mode == TTL_MODE_CUSTOM && !set_config_int("network.ttl_custom", value)) ||
      !set_config_int("network.ttl_mode", (int)mode)) {
    error = "Cannot save config.ini";
    return false;
  }

  saved = true;

  return apply_ttl(true, error);
}