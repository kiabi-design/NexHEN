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

/* Command terminal. A small text server for typing nexHEN commands from a
 * phone or PC (Termux, netcat, telnet, PuTTY):
 *
 *   nc <console ip> 2324
 *
 * It runs while the Shell Server service is on, serves one client at a time
 * and only accepts connections from private, link-local and loopback
 * addresses. Settings are changed through the same IPC command the toolbox
 * uses, so every value is checked the same way. */

#include "config.h"
#include "daemon.h"
#include "globals.h"
#include "ipc.h"
#include "log.h"
#include "payload.h"
#include "system.h"
#include "system_includes.h"
#include "version.h"

#include <climits>
#include <poll.h>
#include <sstream>
#include <time.h>

#define TERMINAL_PORT 2324
#define TERMINAL_LINE_MAX 256
#define TERMINAL_CHECK_SECONDS 2
#define TERMINAL_LOG_BYTES 32768
#define TERMINAL_LOG_LINES 100

static std::atomic_bool terminal_stopping{true};
static pthread_t terminal_thread;
static bool terminal_started = false;

static bool terminal_enabled() { return config_enabled("services.shsrv"); }

static long now_seconds() {
  timespec now{};

  clock_gettime(CLOCK_MONOTONIC, &now);

  return (long)now.tv_sec;
}

/* host byte order */
static bool private_address(uint32_t a) {
  return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 16) == 0xC0A8 ||
         (a >> 20) == 0xAC1 || (a >> 16) == 0xA9FE;
}

static void send_text(int fd, const std::string &text) {
  std::string out;

  out.reserve(text.size() + 16);

  for (char ch : text) {
    if (ch == '\n')
      out += '\r';

    out += ch;
  }

  send_all(fd, out.data(), out.size());
}

static std::vector<std::string> split_words(const std::string &line) {
  std::istringstream in(line);
  std::vector<std::string> words;
  std::string word;

  while (in >> word)
    words.push_back(word);

  return words;
}

/* Collects typed characters into lines and drops telnet negotiation. */
struct LineReader {
  int state = 0;
  bool last_cr = false;
  std::string line;

  bool feed(unsigned char b) {
    switch (state) {
    case 1:
      state = b >= 251 && b <= 254 ? 2 : b == 250 ? 3 : 0;
      return false;
    case 2:
      state = 0;
      return false;
    case 3:
      if (b == 255)
        state = 4;
      return false;
    case 4:
      state = b == 240 ? 0 : 3;
      return false;
    }

    if (b == 255) {
      state = 1;
      return false;
    }

    if (b == '\r') {
      last_cr = true;
      return true;
    }

    if (b == '\n') {
      if (last_cr) {
        last_cr = false;
        return false;
      }

      return true;
    }

    last_cr = false;

    if (b == 0)
      return false;

    if (b == 8 || b == 127) {
      if (!line.empty())
        line.pop_back();

      return false;
    }

    if (b == 3) {
      line.clear();
      return false;
    }

    if (b >= 32 && line.size() < TERMINAL_LINE_MAX)
      line += (char)b;

    return false;
  }
};

static const char *help_text() {
  return "Commands:\n"
         "  help                 this list\n"
         "  version              nexHEN version and build\n"
         "  ttl                  show the TTL in the kernel and the setting\n"
         "  ttl <1-255>          set the TTL (65 = phone hotspot) and verify it\n"
         "  ttl off              back to the system TTL\n"
         "  config list          every setting\n"
         "  config get <key>     one setting, e.g. network.ttl_mode\n"
         "  config set <key> <v> change a setting (true/false or a number)\n"
         "  sysctl list <prefix> kernel parameters that start with a name,\n"
         "                       e.g. sysctl list net.inet.ip (* = all)\n"
         "  sysctl get <name>    read one numeric kernel parameter\n"
         "  services             each service, its setting and port\n"
         "  log [n]              last n lines of the daemon log (default 20)\n"
         "  restart shellui      reload ShellUI\n"
         "  restart daemon       restart nexHEN (this session ends)\n"
         "  clear                clear the screen\n"
         "  exit                 close the session\n";
}

static std::string ttl_report() {
  int kernel = 0;
  std::string error;
  const bool have = ttl_kernel_value(kernel, error);
  const int wanted = ttl_configured();
  std::string out;

  out += "Kernel TTL : " + (have ? std::to_string(kernel) : "cannot read") + "\n";

  if (!have)
    out += error + "\n";

  out += "Setting    : " +
         (wanted ? std::to_string(wanted) : std::string("Off (system default)")) +
         "\n";

  if (!have)
    out += "Result     : unknown\n";
  else if (!wanted)
    out += "Result     : Off, the system value is used\n";
  else if (kernel == wanted)
    out += "Result     : OK, the kernel uses the setting\n";
  else
    out += "Result     : MISMATCH, the kernel is at " + std::to_string(kernel) +
           " but the setting is " + std::to_string(wanted) + "\n";

  return out;
}

static std::string ttl_command(const std::vector<std::string> &words) {
  if (words.size() == 1 || (words.size() == 2 && words[1] == "check"))
    return ttl_report();

  if (words.size() != 2)
    return "Usage: ttl [1-255 | off | check]\n";

  int value = 0;

  if (words[1] != "off") {
    char *stop = nullptr;
    long parsed = strtol(words[1].c_str(), &stop, 10);

    if (stop == words[1].c_str() || *stop || parsed < 1 || parsed > 255)
      return "TTL must be a number from 1 to 255, or off\n";

    value = (int)parsed;
  }

  bool saved = false;
  std::string error;
  const bool applied = ttl_set_value(value, saved, error);
  std::string out;

  if (applied)
    out += value ? "TTL set to " + std::to_string(value) + " and verified\n"
                 : std::string("TTL turned off; the system value is back\n");
  else if (saved)
    out += "Saved, but not applied: " + error + "\n";
  else
    out += "Error: " + error + "\n";

  return out + ttl_report() +
         "New connections use the new TTL; restart the app to be sure.\n";
}

static bool parse_value(const std::string &text, int &value) {
  const std::string lower = lower_text(text);

  if (lower == "true" || lower == "on" || lower == "yes") {
    value = 1;
    return true;
  }

  if (lower == "false" || lower == "off" || lower == "no") {
    value = 0;
    return true;
  }

  char *stop = nullptr;
  long parsed = strtol(text.c_str(), &stop, 10);

  if (stop == text.c_str() || *stop || parsed < INT_MIN || parsed > INT_MAX)
    return false;

  value = (int)parsed;

  return true;
}

static std::string config_command(const std::vector<std::string> &words) {
  if (words.size() == 2 && words[1] == "list") {
    std::string out;

    for (const auto &entry : read_config())
      out += entry.first + " = " + entry.second + "\n";

    return out;
  }

  if (words.size() == 3 && words[1] == "get") {
    const config_map values = read_config();
    auto found = values.find(words[2]);

    return found == values.end() ? "No such setting: " + words[2] + "\n"
                                 : words[2] + " = " + found->second + "\n";
  }

  if (words.size() == 4 && words[1] == "set") {
    int value = 0;

    if (!parse_value(words[3], value))
      return "The value must be true, false or a whole number\n";

    std::string response;
    const bool ok =
        ipc_send(SET_SETTING, {std::string(words[2]), (int32_t)value}, &response);

    return (ok ? "OK: " + words[2] + " = " : std::string("Error: ")) +
           (response.empty() ? std::string(ok ? std::to_string(value) : "failed")
                             : response) +
           "\n";
  }

  return "Usage: config list | config get <key> | config set <key> <value>\n";
}

#define SYSCTL_MAX_NAME 24
#define SYSCTL_WALK_LIMIT 30000
#define SYSCTL_LIST_LINES 80

/* Walks the kernel's parameter tree under net (CTL_NET = 4) with the
 * sysctl.next and sysctl.name meta calls, so the real names can be seen even
 * when a lookup by name fails. */
static bool sysctl_next(const int *oid, size_t length, int *next,
                        size_t &next_length) {
  int mib[2 + SYSCTL_MAX_NAME];

  mib[0] = 0;
  mib[1] = 2;
  memcpy(mib + 2, oid, length * sizeof(int));

  size_t bytes = SYSCTL_MAX_NAME * sizeof(int);

  if (sysctl(mib, (u_int)(length + 2), next, &bytes, nullptr, 0))
    return false;

  next_length = bytes / sizeof(int);

  return next_length > 0;
}

static bool sysctl_oid_name(const int *oid, size_t length, std::string &name) {
  int mib[2 + SYSCTL_MAX_NAME];
  char buffer[256];
  size_t bytes = sizeof(buffer) - 1;

  mib[0] = 0;
  mib[1] = 1;
  memcpy(mib + 2, oid, length * sizeof(int));

  if (sysctl(mib, (u_int)(length + 2), buffer, &bytes, nullptr, 0))
    return false;

  buffer[bytes < sizeof(buffer) ? bytes : sizeof(buffer) - 1] = 0;
  name = buffer;

  return true;
}

static std::string sysctl_command(const std::vector<std::string> &words) {
  if (words.size() == 3 && words[1] == "get") {
    int value = 0;
    size_t length = sizeof(value);

    if (sysctlbyname(words[2].c_str(), &value, &length, nullptr, 0))
      return "Cannot read " + words[2] + ": " + std::string(strerror(errno)) +
             "\n";

    return words[2] + " = " + std::to_string(value) + "\n";
  }

  if (words.size() == 3 && words[1] == "list") {
    const std::string &prefix = words[2];
    const bool everything = prefix == "*";
    int oid[SYSCTL_MAX_NAME] = {1};
    size_t length = 1;
    int shown = 0, walked = 0, under_net = 0, last_error = 0;
    std::string out;

    while (walked < SYSCTL_WALK_LIMIT) {
      int next[SYSCTL_MAX_NAME];
      size_t next_length = 0;

      if (!sysctl_next(oid, length, next, next_length)) {
        last_error = errno;
        break;
      }

      walked++;
      memcpy(oid, next, next_length * sizeof(int));
      length = next_length;

      std::string name;

      if (!sysctl_oid_name(oid, length, name))
        continue;

      if (name.compare(0, 4, "net.") == 0)
        under_net++;

      if (!everything && name.compare(0, prefix.size(), prefix) != 0)
        continue;

      std::string numbers;

      for (size_t i = 0; i < length; ++i)
        numbers += (i ? "." : "") + std::to_string(oid[i]);

      if (shown++ < SYSCTL_LIST_LINES)
        out += name + "  [" + numbers + "]\n";
    }

    std::string summary = "Walked " + std::to_string(walked) +
                          " parameters, " + std::to_string(under_net) +
                          " of them under net. ";

    if (walked >= SYSCTL_WALK_LIMIT)
      summary += "Stopped at the walk limit.";
    else if (last_error && last_error != ENOENT)
      summary += "The walk ended: " + std::string(strerror(last_error)) + ".";
    else
      summary += "End of the tree.";

    if (!shown)
      return "Nothing starts with " + prefix + ". " + summary + "\n";

    if (shown > SYSCTL_LIST_LINES)
      out += "... " + std::to_string(shown - SYSCTL_LIST_LINES) +
             " more; use a longer prefix\n";

    return out + summary + "\n";
  }

  return "Usage: sysctl list <prefix> | sysctl get <name>\n";
}

static std::string services_command() {
  const config_map values = read_config();
  std::string out;

  for (const service_definition &service : service_payloads) {
    auto found = values.find(std::string("services.") + service.key);
    const bool on = found != values.end() && (found->second == "true" ||
                                              found->second == "1" ||
                                              found->second == "on");
    char line[96];

    snprintf(line, sizeof(line), "%-8s setting %-5s port %-5u %s\n", service.key,
             on ? "on" : "off", (unsigned)service.port,
             port_open(service.port) ? "open" : "closed");
    out += line;
  }

  return out;
}

static std::string log_command(const std::vector<std::string> &words) {
  size_t count = 20;

  if (words.size() > 1) {
    long parsed = strtol(words[1].c_str(), nullptr, 10);

    if (parsed < 1)
      return "Usage: log [number of lines]\n";

    count = (size_t)parsed > TERMINAL_LOG_LINES ? TERMINAL_LOG_LINES
                                                : (size_t)parsed;
  }

  FILE *file = fopen(HEN_DIRECTORY "logs/daemon.txt", "r");

  if (!file)
    return "The daemon log cannot be opened\n";

  fseek(file, 0, SEEK_END);

  long size = ftell(file);
  long start = size > TERMINAL_LOG_BYTES ? size - TERMINAL_LOG_BYTES : 0;
  std::string text;

  fseek(file, start, SEEK_SET);

  char buffer[1024];
  size_t got;

  while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0)
    text.append(buffer, got);

  fclose(file);

  if (start > 0) {
    size_t cut = text.find('\n');

    text.erase(0, cut == std::string::npos ? text.size() : cut + 1);
  }

  std::vector<std::string> lines;
  std::istringstream in(text);
  std::string line;

  while (std::getline(in, line))
    lines.push_back(line);

  std::string out;

  for (size_t i = lines.size() > count ? lines.size() - count : 0;
       i < lines.size(); ++i)
    out += lines[i] + "\n";

  return out.empty() ? "The log is empty\n" : out;
}

static std::string restart_command(const std::vector<std::string> &words) {
  if (words.size() != 2 || (words[1] != "shellui" && words[1] != "daemon"))
    return "Usage: restart shellui | restart daemon\n";

  const bool daemon = words[1] == "daemon";
  std::string response;
  const bool ok =
      ipc_send(ACTION,
               {(int32_t)(daemon ? ACTION_RESTART_DAEMON
                                 : ACTION_RESTART_SHELLUI)},
               &response);

  if (!ok)
    return "Error: " + (response.empty() ? std::string("failed") : response) +
           "\n";

  return daemon ? "Restarting nexHEN; this session ends\n"
                : "Reloading ShellUI\n";
}

static std::string run_command(const std::string &line, bool &quit) {
  const std::vector<std::string> words = split_words(line);

  if (words.empty())
    return "";

  const std::string &name = words[0];

  if (name == "help" || name == "?")
    return help_text();

  if (name == "version")
    return std::string("nexHEN ") + version_name + " build " + build_number +
           " (" PLATFORM_NAME ")\n";

  if (name == "ttl")
    return ttl_command(words);

  if (name == "config")
    return config_command(words);

  if (name == "sysctl")
    return sysctl_command(words);

  if (name == "services")
    return services_command();

  if (name == "log")
    return log_command(words);

  if (name == "restart")
    return restart_command(words);

  if (name == "clear")
    return "\033[2J\033[H";

  if (name == "exit" || name == "quit") {
    quit = true;
    return "Bye\n";
  }

  return "Unknown command: " + name + ". Type help.\n";
}

static void run_session(int fd) {
  static const char *const prompt = "nexHEN> ";
  LineReader reader;
  long next_check = 0;
  char buffer[256];

  send_text(fd, std::string("nexHEN terminal ") + version_name + " build " +
                    build_number + " (" PLATFORM_NAME ")\nType help.\n");
  send_text(fd, prompt);

  while (!terminal_stopping) {
    if (now_seconds() >= next_check) {
      if (!terminal_enabled()) {
        send_text(fd, "\nShell Server was turned off; closing\n");
        return;
      }

      next_check = now_seconds() + TERMINAL_CHECK_SECONDS;
    }

    pollfd p{fd, POLLIN, 0};
    int ready = poll(&p, 1, 500);

    if (ready < 0) {
      if (errno == EINTR)
        continue;

      return;
    }

    if (!ready)
      continue;

    ssize_t got = recv(fd, buffer, sizeof(buffer), 0);

    if (got <= 0)
      return;

    for (ssize_t i = 0; i < got; ++i) {
      if (!reader.feed((unsigned char)buffer[i]))
        continue;

      const std::string line = trim_text(reader.line);
      bool quit = false;

      reader.line.clear();

      if (!line.empty())
        hen_log(INFO, "[Terminal] > %s", line.c_str());

      const std::string output = run_command(line, quit);

      if (!output.empty())
        send_text(fd, output);

      if (quit)
        return;

      send_text(fd, prompt);
    }
  }
}

static void *terminal_listener(void *) {
  int listener = -1;
  long next_check = 0;
  bool enabled = false, complained = false;

  while (!terminal_stopping) {
    if (now_seconds() >= next_check) {
      enabled = terminal_enabled();
      next_check = now_seconds() + TERMINAL_CHECK_SECONDS;
    }

    if (enabled && listener < 0) {
      listener = listen_on(INADDR_ANY, TERMINAL_PORT, 2);

      if (listener >= 0) {
        hen_log(PASS, "[Terminal] Listening on port %d", TERMINAL_PORT);
        complained = false;
      } else if (!complained) {
        hen_log(ERROR, "[Terminal] Cannot listen on %d: %s", TERMINAL_PORT,
                strerror(errno));
        complained = true;
      }
    } else if (!enabled && listener >= 0) {
      close(listener);
      listener = -1;
      hen_log(INFO, "[Terminal] Stopped listening");
    }

    if (listener < 0) {
      usleep(500000);
      continue;
    }

    pollfd p{listener, POLLIN, 0};

    if (poll(&p, 1, 500) <= 0)
      continue;

    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    int client = accept(listener, reinterpret_cast<sockaddr *>(&peer), &length);

    if (client < 0)
      continue;

    if (!private_address(ntohl(peer.sin_addr.s_addr))) {
      send_text(client, "Only local network clients are accepted\n");
      hen_log(INFO, "[Terminal] Refused a connection from outside the local "
                    "network");
      close(client);
      continue;
    }

    hen_log(INFO, "[Terminal] Client connected");
    run_session(client);
    close(client);
    hen_log(INFO, "[Terminal] Client disconnected");
  }

  if (listener >= 0)
    close(listener);

  return nullptr;
}

bool start_terminal() {
  if (!terminal_stopping)
    return true;

  terminal_stopping = false;
  terminal_started = !pthread_create(&terminal_thread, nullptr,
                                     terminal_listener, nullptr);

  if (!terminal_started) {
    terminal_stopping = true;
    hen_log(ERROR, "[Terminal] Could not start the terminal thread");
  }

  return terminal_started;
}

void stop_terminal() {
  terminal_stopping = true;

  if (terminal_started)
    pthread_join(terminal_thread, nullptr);

  terminal_started = false;
}