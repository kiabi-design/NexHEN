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
#include "log.h"
#include "process.h"
#include "shellui.h"
#include "system.h"
#include "system_includes.h"

#ifdef __ORBIS__

#include <sys/proc.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>

namespace {

// scePadRead and scePadReadState are too short to be detoured and called
// through a trampoline. Their Ext variants do the same work once the value in
// their first instruction is zeroed, so the public function jumps to a stub
// that calls the Ext one. This is the method of the gamepad_helper plugin.
struct Target {
  const char *name, *ext;
  uint8_t opcode; // mov ecx/edx, imm32 at the start of the Ext function
  uint8_t zero[5];
  const uint8_t *stub;
  size_t size;
};

constexpr Target targets[] = {
    {"scePadReadState", "scePadReadStateExt", 0xba,
     {0x31, 0xd2, 0x90, 0x90, 0x90}, pad_block::kStateStub,
     sizeof(pad_block::kStateStub)},
    {"scePadRead", "scePadReadExt", 0xb9, {0x31, 0xc9, 0x90, 0x90, 0x90},
     pad_block::kReadStub, sizeof(pad_block::kReadStub)},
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

// A game that could not be released. It stays stopped, and cannot even be
// closed, until the detach goes through.
pid_t stuck_pid = -1;
pid_t failed_pid = -1; // hooking did not work; do not touch this game again

// Where the last request got to; the in-game menu shows it.
std::string note = "not tried";

std::string failure(const char *step) {
  return std::string(step) + " errno=" + std::to_string(errno);
}

bool release_stuck() {
  if (stuck_pid <= 0)
    return true;

  for (const auto &p : proc_list())
    if (p.process_id == stuck_pid && (p.flags & P_TRACED) &&
        pt_detach(stuck_pid, 0))
      return false;

  int status = 0;

  waitpid(stuck_pid, &status, WNOHANG);
  stuck_pid = -1;

  return true;
}

bool exiting(const process_info &p) {
  return p.flags & (P_PPWAIT | P_WEXIT | P_WKILLED);
}

// Attaching to a game that is starting, closing, suspended or already traced
// can leave it hung.
bool attachable(const process_info &p) {
  return p.process_id > 0 && !exiting(p) && !(p.flags & P_INEXEC) &&
         (p.state == SRUN || p.state == SSLEEP) &&
         !(p.flags & (P_TRACED | P_STOPPED));
}

// One attempt only; a timeout means the attach is still pending.
bool attach(pid_t pid) {
  if (!pt_attach(pid))
    return true;

  if (errno == ETIMEDOUT) {
    stuck_pid = pid;
    failed_pid = pid;
  }

  return false;
}

void detach(pid_t pid) {
  if (pt_detach(pid, 0)) {
    hen_log(ERROR, "[PadBlock] PID %d: detach failed: %s", (int)pid,
            strerror(errno));
    stuck_pid = pid;
  }
}

bool write_flag(pid_t pid, uint8_t value) {
  return !pt_copyin(pid, &value, flag_address, sizeof(value));
}

// A page the 5 byte jump at `from` can reach.
intptr_t map_near(pid_t pid, uintptr_t from) {
  const uintptr_t page = from & ~(uintptr_t)(PAGE_SIZE - 1);

  for (int64_t step = 1; step <= 15; ++step) {
    for (int direction : {1, -1}) {
      const int64_t hint = (int64_t)page + direction * step * 0x4000000;

      if (hint <= 0)
        continue;

      const intptr_t candidate =
          pt_mmap(pid, hint, PAGE_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

      if (candidate == -1)
        continue;

      const int64_t distance = candidate - (int64_t)from;

      if (distance > -0x7fff0000LL && distance < 0x7fff0000LL)
        return candidate;

      pt_munmap(pid, candidate, PAGE_SIZE);
    }
  }

  return -1;
}

// The process must be attached. The hooks stay for the life of the game; only
// the flag changes afterwards.
bool install(pid_t pid) {
  constexpr size_t kTargets = sizeof(targets) / sizeof(targets[0]);
  uint32_t library = 0;

  if (kernel_dynlib_handle(pid, "libScePad.sprx", &library)) {
    note = "no libScePad";
    return false;
  }

  intptr_t entry[kTargets]{}, ext[kTargets]{};

  // Everything is checked before the first byte of the game is changed.
  for (size_t i = 0; i < kTargets; ++i) {
    entry[i] = kernel_dynlib_dlsym(pid, library, targets[i].name);
    ext[i] = kernel_dynlib_dlsym(pid, library, targets[i].ext);

    uint8_t code[5]{};

    if (entry[i] <= 0 || ext[i] <= 0 ||
        pt_copyout(pid, ext[i], code, sizeof(code))) {
      note = std::string("missing ") + targets[i].ext;
      return false;
    }

    if (code[0] != targets[i].opcode &&
        memcmp(code, targets[i].zero, sizeof(code))) {
      char bytes[64];

      snprintf(bytes, sizeof(bytes), "ext bytes %02x %02x %02x %02x %02x",
               code[0], code[1], code[2], code[3], code[4]);
      note = bytes;
      hen_log(WARN, "[PadBlock] %s: unexpected %s", targets[i].ext, bytes);

      return false;
    }
  }

  const intptr_t flag = pt_mmap(pid, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const intptr_t code = map_near(pid, entry[0]);

  if (flag == -1 || code == -1) {
    note = failure("mmap failed");
    return false;
  }

  for (size_t i = 0; i < kTargets; ++i) {
    uint8_t stub[kStubSlot]{};
    const uint64_t target = ext[i];
    const uint64_t flag_at = flag;

    memcpy(stub, targets[i].stub, targets[i].size);
    memcpy(stub + pad_block::kTrampolineAt, &target, sizeof(target));
    memcpy(stub + pad_block::kFlagAt, &flag_at, sizeof(flag_at));

    if (pt_copyin(pid, stub, code + i * kStubSlot, targets[i].size)) {
      note = failure("stub write failed");
      return false;
    }
  }

  if (pt_mprotect(pid, code, PAGE_SIZE, PROT_READ | PROT_EXEC)) {
    note = failure("mprotect failed");
    return false;
  }

  unsigned installed = 0;

  for (size_t i = 0; i < kTargets; ++i) {
    const int64_t distance =
        (int64_t)(code + i * kStubSlot) - (int64_t)(entry[i] + 5);

    if (distance < INT32_MIN || distance > INT32_MAX) {
      note = "stub out of reach";
      continue;
    }

    uint8_t jump[5] = {0xe9};
    const int32_t relative = (int32_t)distance;

    memcpy(jump + 1, &relative, sizeof(relative));

    // The Ext function first: the stub depends on it.
    if (pt_copyin(pid, targets[i].zero, ext[i], sizeof(targets[i].zero)) ||
        pt_copyin(pid, jump, entry[i], sizeof(jump))) {
      note = failure("patch failed");
      continue;
    }

    ++installed;
  }

  flag_address = flag;

  if (installed)
    note = "hooked " + std::to_string(installed) + "/" +
           std::to_string(kTargets);

  hen_log(INFO, "[PadBlock] PID %d: %u pad function(s) hooked", (int)pid,
          installed);

  return installed != 0;
}

void release_locked() {
  if (!release_stuck())
    return;

  process_info game{};

  for (const auto &p : proc_list())
    if (p.process_id == hooked_pid)
      game = p;

  // The game is gone or going, and its hooks with it.
  if (game.process_id <= 0 || exiting(game)) {
    hooked_pid = -1;
    blocked = false;
    return;
  }

  if (!attachable(game) || !attach(hooked_pid))
    return; // the watchdog tries again

  if (write_flag(hooked_pid, 0))
    blocked = false;

  detach(hooked_pid);
}

void watchdog() {
  for (;;) {
    sleep(1);

    std::lock_guard<std::mutex> guard(block_lock);

    release_stuck();

    if (blocked && now_ms() - heartbeat > kHeartbeatTimeoutMs)
      release_locked();

    if (!blocked && stuck_pid <= 0) {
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

  if (game.process_id <= 0 || game.tid == SHELLUI_TID) {
    note = "game process not found";
    return false;
  }

  heartbeat = now_ms();

  const bool same =
      hooked_pid == game.process_id && hooked_app == (int)game.app_id;

  if (blocked && same)
    return true;

  uint32_t library = 0;

  if (!release_stuck()) {
    note = "game stuck in trace";
    return false;
  }

  if (failed_pid == game.process_id)
    return false; // the note still says why

  if (!attachable(game)) {
    note = "game busy state=" + std::to_string(game.state) +
           " flags=" + std::to_string(game.flags);
    return false;
  }

  // Checked without attaching: a game that is still loading has no libScePad.
  if (kernel_dynlib_handle(game.process_id, "libScePad.sprx", &library)) {
    note = "no libScePad";
    return false;
  }

  if (attach(game.process_id)) {
    if (!same) {
      blocked = false;
      hooked_pid = -1;

      if (install(game.process_id)) {
        hooked_pid = game.process_id;
        hooked_app = game.app_id;
      } else {
        failed_pid = game.process_id;
      }
    }

    if (hooked_pid == game.process_id) {
      blocked = write_flag(game.process_id, 1);

      if (!blocked)
        note = failure("flag write failed");
    }

    detach(game.process_id);
  } else {
    note = failure("attach failed");
  }

  if ((blocked || stuck_pid > 0) && !watchdog_running) {
    watchdog_running = true;
    std::thread(watchdog).detach();
  }

  return blocked;
}

std::string pad_block_note() {
  std::lock_guard<std::mutex> guard(block_lock);

  return note;
}

#else

bool pad_block_set(bool) { return false; }
std::string pad_block_note() { return "PS4 only"; }

#endif
