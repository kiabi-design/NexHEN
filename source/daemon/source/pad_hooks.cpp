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
#include "daemon.h"
#include "hooks.h"
#include "log.h"
#include "process.h"
#include "shellui.h"
#include "system.h"
#include "system_includes.h"

#ifdef __ORBIS__

#include <thread>
#include <time.h>

namespace {

struct Target {
  const char *name;
  const uint8_t *stub;
  size_t size;
};

constexpr Target targets[] = {
    {"scePadReadState", pad_block::kStateStub, sizeof(pad_block::kStateStub)},
    {"scePadReadStateExt", pad_block::kStateStub,
     sizeof(pad_block::kStateStub)},
    {"scePadRead", pad_block::kReadStub, sizeof(pad_block::kReadStub)},
    {"scePadReadExt", pad_block::kReadStub, sizeof(pad_block::kReadStub)},
};

constexpr size_t kStubSlot = 128;
constexpr uint64_t kHeartbeatTimeoutMs = 5000;

static_assert(sizeof(pad_block::kStateStub) <= kStubSlot &&
                  sizeof(pad_block::kReadStub) <= kStubSlot,
              "stub slot too small");

std::mutex block_lock;
pid_t hooked_pid = -1;
int hooked_app = -1;
uintptr_t flag_address;
bool blocked;
bool watchdog_running;
uint64_t heartbeat;

uint64_t now_ms() {
  struct timespec ts {};

  clock_gettime(CLOCK_MONOTONIC, &ts);

  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool attach(pid_t pid) {
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (!pt_attach(pid))
      return true;

    usleep(20000);
  }

  return false;
}

void detach(pid_t pid) {
  if (pt_detach(pid, 0))
    hen_log(ERROR, "[PadBlock] PID %d: detach failed: %s", (int)pid,
            strerror(errno));
}

bool write_flag(pid_t pid, uint8_t value) {
  return !pt_copyin(pid, &value, flag_address, sizeof(value));
}

// The process must be attached. The hooks stay for the life of the game; only
// the flag changes afterwards.
bool install(pid_t pid) {
  uint32_t library = 0;

  if (kernel_dynlib_handle(pid, "libScePad.sprx", &library)) {
    hen_log(WARN, "[PadBlock] PID %d has no libScePad", (int)pid);
    return false;
  }

  const intptr_t flag = pt_mmap(pid, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const intptr_t code = pt_mmap(pid, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  if (flag == -1 || code == -1)
    return false;

  detour_hook hooks[sizeof(targets) / sizeof(targets[0])]{};
  uintptr_t seen[sizeof(targets) / sizeof(targets[0])]{};
  unsigned prepared = 0;

  for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
    const intptr_t address =
        kernel_dynlib_dlsym(pid, library, targets[i].name);

    if (address <= 0)
      continue;

    seen[i] = address;

    bool duplicate = false;

    for (size_t j = 0; j < i; ++j)
      duplicate = duplicate || seen[j] == seen[i];

    if (duplicate)
      continue;

    detour_hook &hook = hooks[prepared];

    hook = {};
    hook.original.address = address;
    hook.destination = code + i * kStubSlot;

    if (!detour_function(pid, &hook)) {
      hen_log(WARN, "[PadBlock] Cannot hook %s: errno=%d", targets[i].name,
              errno);
      continue;
    }

    uint8_t stub[kStubSlot]{};
    const uint64_t trampoline = hook.trampoline;
    const uint64_t flag_at = flag;

    memcpy(stub, targets[i].stub, targets[i].size);
    memcpy(stub + pad_block::kTrampolineAt, &trampoline, sizeof(trampoline));
    memcpy(stub + pad_block::kFlagAt, &flag_at, sizeof(flag_at));

    if (pt_copyin(pid, stub, hook.destination, targets[i].size)) {
      release_detour(pid, &hook);
      continue;
    }

    ++prepared;
  }

  if (!prepared || pt_mprotect(pid, code, PAGE_SIZE, PROT_READ | PROT_EXEC))
    return false;

  unsigned installed = 0;

  for (unsigned i = 0; i < prepared; ++i)
    if (!commit_detour(pid, &hooks[i]))
      ++installed;

  flag_address = flag;
  hen_log(INFO, "[PadBlock] PID %d: %u pad function(s) hooked", (int)pid,
          installed);

  return installed != 0;
}

void release_locked() {
  if (kill(hooked_pid, 0)) { // the game is gone, and its hooks with it
    hooked_pid = -1;
    blocked = false;
    return;
  }

  if (!attach(hooked_pid))
    return; // the watchdog tries again

  if (write_flag(hooked_pid, 0))
    blocked = false;

  detach(hooked_pid);
}

void watchdog() {
  for (;;) {
    sleep(1);

    std::lock_guard<std::mutex> guard(block_lock);

    if (blocked && now_ms() - heartbeat > kHeartbeatTimeoutMs)
      release_locked();

    if (!blocked) {
      watchdog_running = false;
      return;
    }
  }
}

} // namespace

bool pad_block_set(bool wanted) {
  std::lock_guard<std::mutex> guard(block_lock);

  if (!wanted) {
    if (blocked)
      release_locked();

    return !blocked;
  }

  const process_info game = front_app();

  if (game.process_id <= 0 || game.tid == SHELLUI_TID)
    return false;

  heartbeat = now_ms();

  const bool same =
      hooked_pid == game.process_id && hooked_app == (int)game.app_id;

  if (blocked && same)
    return true;

  if (!attach(game.process_id))
    return false;

  if (!same) {
    blocked = false;
    hooked_pid = -1;

    if (install(game.process_id)) {
      hooked_pid = game.process_id;
      hooked_app = game.app_id;
    }
  }

  if (hooked_pid == game.process_id)
    blocked = write_flag(game.process_id, 1);

  detach(game.process_id);

  if (blocked && !watchdog_running) {
    watchdog_running = true;
    std::thread(watchdog).detach();
  }

  return blocked;
}

#else

bool pad_block_set(bool) { return false; }

#endif
