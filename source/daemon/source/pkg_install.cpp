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

#include "daemon.h"
#include "globals.h"
#include "log.h"
#include "pkg.h"
#include "sdk_defs.h"
#include "system.h"
#include "system_includes.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>

#ifdef __PROSPERO__

#define SHELLCORE_AUTH_ID 0x3800000000000010
#define UCRED_AUTHID_OFF 0x58

static uintptr_t g_ucred_addr = 0;
static uintptr_t g_orig_authid = 0;

static bool auth_cache_init() {
  if (g_ucred_addr && g_orig_authid)
    return true;

  g_ucred_addr = kernel_get_proc_ucred(getpid());

  if (!g_ucred_addr) {
    hen_log(ERROR, "[PKG] Could not resolve our own proc for the authid");
    return false;
  }

  kernel_copyout(g_ucred_addr + UCRED_AUTHID_OFF, &g_orig_authid,
                 sizeof(uintptr_t));

  return g_orig_authid != 0;
}

struct AuthGuard {
  bool active = false;

  AuthGuard() {
    if (!auth_cache_init())
      return;

    uintptr_t elevated = SHELLCORE_AUTH_ID;

    active = kernel_copyin(&elevated, g_ucred_addr + UCRED_AUTHID_OFF,
                           sizeof(uintptr_t)) == 0;
  }

  ~AuthGuard() {
    if (active)
      kernel_copyin(&g_orig_authid, g_ucred_addr + UCRED_AUTHID_OFF,
                    sizeof(uintptr_t));
  }
};

static int (*sceAppInstUtilInitialize_f)() = nullptr;
static int (*sceAppInstUtilInstallByPackage_f)(
    SceAppInstallMetaInfo *, SceAppInstallPkgInfo *,
    SceAppInstallPlayGoInfo *) = nullptr;
static int (*sceAppInstUtilGetInstallStatus_f)(
    const char *, SceAppInstallStatusInstalled *) = nullptr;

static int (*sceAppInstUtilPauseInstall_f)(const char *) = nullptr;
static int (*sceAppInstUtilResumeInstall_f)(const char *) = nullptr;
static int (*sceAppInstUtilCancelInstall_f)(const char *) = nullptr;

static bool is_conflict_error(uint32_t code) {
  return code == 0x80990088 || code == 0x80990015;
}

static const char *describe_error(uint32_t code) {
  if (is_conflict_error(code))
    return "Conflicts with installed title";

  if ((code & 0xFFFF0000) == 0x80B20000)
    return "Source could not be read - it must stay mounted and readable for "
           "the whole install (try copying it to internal storage)";

  return nullptr;
}

static std::string content_title_id(const std::string &cid) {
  size_t dash = cid.find('-');

  if (dash == std::string::npos)
    return "";

  size_t us = cid.find('_', dash + 1);

  if (us == std::string::npos)
    return "";

  return cid.substr(dash + 1, us - dash - 1);
}

static bool resolve_appinst(int handle, const char *name, void **out) {
  *out = (void *)find_symbol({"libSceAppInstUtil.sprx"}, name);

  if (!*out)
    sceKernelDlsym(handle, name, out);

  return *out != nullptr;
}

static void resolve_optional(int handle, const char *name, void **out,
                             const char *what) {
  if (!resolve_appinst(handle, name, out))
    hen_log(WARN, "[PKG] No %s export found (queue-level only)", what);
}

static bool g_appinst_ready = false;

static bool appinst_init() {
  if (g_appinst_ready)
    return true;

  int handle = sceKernelLoadStartModule(
      "/system/common/lib/libSceAppInstUtil.sprx", 0, 0, 0, 0, 0);

  if (handle < 0) {
    hen_log(ERROR, "[PKG] libSceAppInstUtil load failed: 0x%X", handle);
    return false;
  }

  resolve_appinst(handle, "sceAppInstUtilInitialize",
                  (void **)&sceAppInstUtilInitialize_f);
  resolve_appinst(handle, "sceAppInstUtilInstallByPackage",
                  (void **)&sceAppInstUtilInstallByPackage_f);
  resolve_appinst(handle, "sceAppInstUtilGetInstallStatus",
                  (void **)&sceAppInstUtilGetInstallStatus_f);

  if (!sceAppInstUtilInitialize_f)
    hen_log(FAIL, "[PKG] Missing sceAppInstUtilInitialize");

  if (!sceAppInstUtilInstallByPackage_f)
    hen_log(FAIL, "[PKG] Missing sceAppInstUtilInstallByPackage");

  if (!sceAppInstUtilGetInstallStatus_f)
    hen_log(FAIL, "[PKG] Missing sceAppInstUtilGetInstallStatus");

  if (!sceAppInstUtilInitialize_f || !sceAppInstUtilInstallByPackage_f ||
      !sceAppInstUtilGetInstallStatus_f)
    return false;

  int ret = sceAppInstUtilInitialize_f();

  if (ret) {
    hen_log(ERROR, "[PKG] sceAppInstUtilInitialize failed: 0x%08X", ret);
    return false;
  }

  resolve_optional(handle, "sceAppInstUtilPauseInstall",
                   (void **)&sceAppInstUtilPauseInstall_f, "pause");
  resolve_optional(handle, "sceAppInstUtilResumeInstall",
                   (void **)&sceAppInstUtilResumeInstall_f, "resume");
  resolve_optional(handle, "sceAppInstUtilCancelInstall",
                   (void **)&sceAppInstUtilCancelInstall_f, "cancel");

  g_appinst_ready = true;

  return true;
}

static int appinst_install(const std::string &uri, const std::string &name,
                           std::string &content_id_out) {
  if (!appinst_init())
    return -1;

  SceAppInstallPlayGoInfo *playgo =
      (SceAppInstallPlayGoInfo *)calloc(1, sizeof(SceAppInstallPlayGoInfo));

  if (!playgo) {
    hen_log(ERROR, "[PKG] PlayGoInfo alloc failed");
    return -1;
  }

  SceAppInstallPkgInfo pkg_info{};

  SceAppInstallMetaInfo meta{};

  meta.uri = uri.c_str();
  meta.ex_uri = "";
  meta.playgo_scenario_id = "";
  meta.content_id = "";
  meta.content_name = name.c_str();
  meta.icon_url = "";

  int ret;

  {
    AuthGuard auth;

    ret = sceAppInstUtilInstallByPackage_f(&meta, &pkg_info, playgo);
  }

  free(playgo);

  if (ret) {
    hen_log(ERROR, "[PKG] InstallByPackage failed for %s: 0x%08X", uri.c_str(),
            ret);
    return ret;
  }

  pkg_info.content_id[SCE_APP_INSTALL_CONTENT_ID_SIZE - 1] = '\0';
  content_id_out = pkg_info.content_id;

  hen_log(INFO, "[PKG] Install started: %s (content_id %s)", uri.c_str(),
          content_id_out.c_str());

  return 0;
}

static int appinst_status(const std::string &content_id,
                          std::string &status_out, double *pct,
                          std::string *err, uint32_t *err_code) {
  SceAppInstallStatusInstalled st{};

  int ret;

  {
    AuthGuard auth;

    ret = sceAppInstUtilGetInstallStatus_f(content_id.c_str(), &st);
  }

  if (ret)
    return ret;

  st.status[sizeof(st.status) - 1] = '\0';
  status_out = st.status;

  if (st.total_size)
    *pct = (double)st.downloaded_size / (double)st.total_size * 100.0;

  if (st.error_info.error_code) {
    *err_code = (uint32_t)st.error_info.error_code;
    st.error_info.description[sizeof(st.error_info.description) - 1] = '\0';
    st.error_info.type[sizeof(st.error_info.type) - 1] = '\0';

    const char *hint = describe_error((uint32_t)st.error_info.error_code);

    char b[220];

    if (hint)
      snprintf(b, sizeof(b), "%s (0x%08X)", hint, st.error_info.error_code);
    else if (st.error_info.description[0])
      snprintf(b, sizeof(b), "0x%08X: %s", st.error_info.error_code,
               st.error_info.description);
    else
      snprintf(b, sizeof(b), "Error 0x%08X", st.error_info.error_code);

    *err = b;

    hen_log(ERROR,
            "[PKG] install error in phase '%s': code=0x%08X type=%s "
            "desc=%s (%llu/%llu bytes, promote %u%%)",
            st.status, st.error_info.error_code, st.error_info.type,
            st.error_info.description, (unsigned long long)st.downloaded_size,
            (unsigned long long)st.total_size, st.promote_progress);

    return 0;
  }

  if (!strcmp(st.status, "error"))
    *err = "Install error";

  return 0;
}

static uint64_t pub_u64(const std::string &pub, const char *key, bool *found) {
  if (found)
    *found = false;

  size_t klen = strlen(key);

  for (size_t pos = 0; pos < pub.size();) {
    size_t comma = pub.find(',', pos);
    size_t end = comma == std::string::npos ? pub.size() : comma;

    size_t eq = pub.find('=', pos);

    if (eq != std::string::npos && eq < end && eq - pos == klen &&
        pub.compare(pos, klen, key) == 0) {
      if (found)
        *found = true;

      return strtoull(pub.c_str() + eq + 1, nullptr, 10);
    }

    if (comma == std::string::npos)
      break;

    pos = comma + 1;
  }

  return 0;
}

static uint64_t pkg_declared_size(const std::string &path) {
  const std::string pub = sfo_text(read_package_sfo(path), "PUBTOOLINFO");

  bool have = false;
  uint64_t mib = pub_u64(pub, "img0_l0_size", &have);

  if (!have)
    return 0;

  mib += pub_u64(pub, "img0_l1_size", nullptr);

  return mib * 1048576ull;
}

bool run_install(int id, const std::string &target, const std::string &label) {
  if (!target.starts_with("http")) {
    uint64_t declared = pkg_declared_size(target);
    size_t actual = fsize(target.c_str());

    const uint64_t slack = 16ull << 20;

    if (declared && actual != (size_t)-1 &&
        (uint64_t)actual + slack < declared) {
      char m[224];

      snprintf(m, sizeof(m),
               "Incomplete package: %llu MiB present, %llu MiB expected "
               "(%llu MiB missing) - the download did not finish",
               (unsigned long long)((uint64_t)actual >> 20),
               (unsigned long long)(declared >> 20),
               (unsigned long long)((declared - (uint64_t)actual) >> 20));

      hen_log(INFO, "[PKG] %s: %s", label.c_str(), m);
      set_state(id, QState::Error, m);
      notify("Incomplete package: %s", label.c_str());

      return false;
    }
  }

  std::string content_id;
  bool finished = false;

  int irc = appinst_install(target, label, content_id);

  if (irc) {
    set_state(id, QState::Error,
              is_conflict_error((uint32_t)irc)
                  ? "Conflicts with installed title"
                  : "Install failed to start");
    notify("Install failed: %s (0x%08X)", label.c_str(), (uint32_t)irc);
    return false;
  }

  double last_pct = 0;
  std::string last_status;
  int misses = 0;

  bool preexisting = false;
  bool engaged = false;
  bool first_poll = true;
  double first_pct = 0;
  int idle_polls = 0;
  uint32_t conflict_code = 0;

  while (item_exists(id) && !stopping) {
    bool want_cancel = false, want_pause = false;

    item_requests(id, &want_cancel, &want_pause);

    if (want_cancel) {
      if (sceAppInstUtilCancelInstall_f) {
        AuthGuard auth;

        sceAppInstUtilCancelInstall_f(content_id.c_str());
      }

      remove_item(id);
      hen_log(INFO, "[PKG] Cancelled %s", label.c_str());
      break;
    }

    if (want_pause) {
      if (sceAppInstUtilPauseInstall_f) {
        AuthGuard auth;

        sceAppInstUtilPauseInstall_f(content_id.c_str());
      }

      set_state(id, QState::Paused,
                sceAppInstUtilPauseInstall_f
                    ? ""
                    : "Paused (console keeps downloading)");

      if (!wait_while_paused(id))
        continue;

      if (sceAppInstUtilResumeInstall_f) {
        AuthGuard auth;

        sceAppInstUtilResumeInstall_f(content_id.c_str());
      }

      set_state(id, QState::Installing);
      continue;
    }

    double pct = last_pct;
    std::string status, err;

    conflict_code = 0;

    int ret = appinst_status(content_id, status, &pct, &err, &conflict_code);

    if (!is_conflict_error(conflict_code))
      conflict_code = 0;

    if (ret) {
      if (engaged && (last_status == "promoting" || last_status == "playable" ||
                      last_pct >= 99.0)) {
        set_state(id, QState::Done);
        finished = true;
        break;
      }

      if (++misses >= 15) {
        hen_log(ERROR, "[PKG] Lost status for %s after %s (%.1f%%): 0x%08X",
                label.c_str(),
                last_status.empty() ? "no status" : last_status.c_str(),
                last_pct, ret);
        set_state(id, QState::Error, "Lost track of install");
        notify("Install failed: %s (0x%08X)", label.c_str(), (uint32_t)ret);
        break;
      }

      sleep(1);
      continue;
    }

    misses = 0;

    if (!err.empty()) {
      if (conflict_code)
        hen_log(WARN, "[PKG] Conflict 0x%08X for %s (title %s)", conflict_code,
                label.c_str(), content_title_id(content_id).c_str());

      set_state(id, QState::Error, err);
      notify("Install failed: %s (0x%08X)", label.c_str(), conflict_code);
      break;
    }

    if (first_poll) {
      first_poll = false;
      preexisting = (status == "playable");
      first_pct = pct;

      if (preexisting)
        hen_log(WARN,
                "[PKG] %s targets installed content at %.1f%% - waiting "
                "for the update to start",
                label.c_str(), pct);
    }

    if (status == "transferring" || status == "promoting" ||
        pct > first_pct + 0.01)
      engaged = true;

    if (!engaged && ++idle_polls > (preexisting ? 15 : 60)) {
      if (preexisting) {
        hen_log(INFO,
                "[PKG] %s handed to the console - update progress is "
                "not reported through GetInstallStatus",
                label.c_str());
        set_state(id, QState::Done,
                  "Handed to console - watch Downloads for progress");
        break;
      }

      std::string want = content_title_id(content_id);

      hen_log(FAIL,
              "[PKG] %s never started (status '%s', stuck at %.1f%%) - the "
              "console has no %s to update",
              label.c_str(), status.c_str(), first_pct, want.c_str());

      set_state(id, QState::Error,
                want.empty() ? "Install never started"
                             : want + " is not installed");
      notify("Needs %s installed to apply %s", want.c_str(), label.c_str());
      break;
    }

    if (engaged)
      idle_polls = 0;

    last_pct = pct;
    last_status = status;
    set_pct(id, pct);

    if (status == "playable" && (engaged || !preexisting)) {
      set_state(id, QState::Done);
      finished = true;
      break;
    }

    sleep(1);
  }

  return finished;
}

#endif

#ifdef __ORBIS__

constexpr uint32_t bgft_task_missing = 0x80990019;
constexpr int missing_polls = 3;

static struct Backend {
  int (*init)(BgftHeap *) = nullptr;
  int (*term)() = nullptr;
  int (*local)(BgftParamEx *, int *) = nullptr;
  int (*remote)(BgftParam *, int *) = nullptr;
  int (*start)(int) = nullptr;
  int (*progress)(int, BgftProgress *) = nullptr;

  int (*pause)(int) = nullptr;
  int (*resume)(int) = nullptr;
  int (*stop)(int) = nullptr;
  int (*unregister)(int) = nullptr;
  bool ready = false;
  BgftHeap memory{MAP_FAILED, 1024 * 1024};
} backend;

static std::string error_text(const char *operation, int code) {
  char out[160];

  snprintf(out, sizeof(out), "%s: 0x%08x", operation, (unsigned)code);

  std::string result(out);

  if ((uint32_t)code == 0x80990088 || (uint32_t)code == 0x80990015)
    result = "Conflicts with installed title";

  if ((uint32_t)code == 0x80990086)
    result += " (already in the system download queue)";

  return result;
}

template <typename T>
static bool resolve(uint32_t handle, const char *name, T &fn,
                    std::string &error) {
  void *address = nullptr;
  int rc = sceKernelDlsym(handle, name, &address);

  if (rc || !address) {
    error = error_text(name, rc);
    return false;
  }

  fn = reinterpret_cast<T>(address);

  return true;
}

template <typename T>
static void resolve_optional(uint32_t handle, const char *name, T &fn,
                             const char *what) {
  std::string ignored;

  if (!resolve(handle, name, fn, ignored))
    hen_log(WARN, "[PKG] No %s export found (queue-level only)", what);
}

static bool init_backend(std::string &error) {
  if (backend.ready)
    return true;

  uint32_t handle = 0;

  if (kernel_dynlib_handle(getpid(), "libSceBgft.sprx", &handle)) {
    int rc = sceSysmoduleLoadModuleInternal(0x8000002a);

    if (rc || kernel_dynlib_handle(getpid(), "libSceBgft.sprx", &handle)) {
      error = error_text("Load BGFT", rc);
      return false;
    }
  }

  if (!resolve(handle, "sceBgftServiceInit", backend.init, error) ||
      !resolve(handle, "sceBgftServiceTerm", backend.term, error) ||
      !resolve(handle, "sceBgftServiceIntDownloadRegisterTaskByStorageEx",
               backend.local, error) ||
      !resolve(handle, "sceBgftServiceIntDebugDownloadRegisterPkg",
               backend.remote, error) ||
      !resolve(handle, "sceBgftServiceDownloadStartTask", backend.start,
               error) ||
      !resolve(handle, "sceBgftServiceDownloadGetProgress", backend.progress,
               error))
    return false;

  backend.memory.heap =
      mmap(nullptr, backend.memory.size, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  if (backend.memory.heap == MAP_FAILED) {
    error = "Cannot allocate BGFT heap";
    return false;
  }

  int rc = backend.init(&backend.memory);

  if (rc) {
    munmap(backend.memory.heap, backend.memory.size);
    backend.memory.heap = MAP_FAILED;
    error = error_text("Initialize BGFT", rc);

    return false;
  }

  resolve_optional(handle, "sceBgftServiceDownloadPauseTask", backend.pause,
                   "pause");
  resolve_optional(handle, "sceBgftServiceDownloadResumeTask", backend.resume,
                   "resume");
  resolve_optional(handle, "sceBgftServiceDownloadStopTask", backend.stop,
                   "cancel");
  resolve_optional(handle, "sceBgftServiceIntDownloadUnregisterTask",
                   backend.unregister, "unregister");
  backend.ready = true;

  return true;
}

static bool local_info(std::string &path, uint64_t &size, std::string &content,
                       std::string &error) {
  char canonical[PATH_MAX];

  if (!realpath(path.c_str(), canonical)) {
    error = "Package path: " + std::string(strerror(errno));
    return false;
  }

  path = canonical;

  if (!valid_target(path)) {
    error = "Invalid package path";
    return false;
  }

  int fd = open(path.c_str(), O_RDONLY);

  if (fd < 0) {
    error = "Open package: " + std::string(strerror(errno));
    return false;
  }

  struct stat st {};

  unsigned char header[0x438]{};
  bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0x2000 &&
            read_all(fd, header, sizeof(header)) == sizeof(header);

  close(fd);

  uint64_t declared = 0;

  for (unsigned i = 0x430; i < 0x438; ++i)
    declared = (declared << 8) | header[i];

  // flatz/ps4_remote_pkg_installer/pkg.h
  if (!ok ||
      memcmp(header,
             "\x7f"
             "CNT",
             4) ||
      declared != (uint64_t)st.st_size) {
    error = "Invalid or incomplete PS4 PKG (header/file size mismatch)";
    return false;
  }

  content.assign(reinterpret_cast<char *>(header + 0x40), 36);

  for (unsigned char c : content)
    if (!(isalnum(c) || c == '-' || c == '_')) {
      error = "Invalid package content ID";
      return false;
    }

  size = declared;

  return true;
}

bool run_install(int id, const std::string &target, const std::string &label) {
  auto fail = [&](const std::string &message) {
    hen_log(INFO, "[PKG] %s: %s", label.c_str(), message.c_str());
    set_state(id, QState::Error, message);
    notify("Install failed: %s", label.c_str());

    return false;
  };

  std::string path = target, content, error;
  uint64_t size = 0;

  if (!remote_target(target) && !local_info(path, size, content, error))
    return fail(error);

  if (!init_backend(error))
    return fail(error);

  int user = 0;
  int rc = sceUserServiceGetForegroundUser(&user);

  if (rc < 0) {
    user_service_params params{0x100};

    sceUserServiceInitialize(&params);
    rc = sceUserServiceGetForegroundUser(&user);
  }

  if (rc < 0)
    return fail(error_text("Get foreground user", rc));

  std::string name = label.substr(label.find_last_of('/') + 1).substr(0, 255);

  if (name.empty())
    name = "Package";

  BgftParamEx params{};

  params.param = {user, 5,   content.c_str(), path.c_str(), "", name.c_str(),
                  "",   "",  0x10000,         "0",          "", "",
                  "",   size};

  int task = -1;

  rc = remote_target(target) ? backend.remote(&params.param, &task)
                             : backend.local(&params, &task);

  if (rc || task < 0)
    return fail(error_text("Register package", rc));

  rc = backend.start(task);

  if (rc)
    return fail(error_text("Start package", rc));

  hen_log(INFO, "[PKG] Install started: %s (task %d)", target.c_str(), task);

  int misses = 0, missing = 0;

  while (item_exists(id) && !stopping) {
    bool want_cancel = false, want_pause = false;

    item_requests(id, &want_cancel, &want_pause);

    if (want_cancel) {
      if (backend.stop)
        backend.stop(task);

      if (backend.unregister)
        backend.unregister(task);

      remove_item(id);
      hen_log(INFO, "[PKG] Cancelled %s", label.c_str());

      return false;
    }

    if (want_pause) {
      if (backend.pause)
        backend.pause(task);

      set_state(id, QState::Paused,
                backend.pause ? "" : "Paused (console keeps downloading)");

      if (!wait_while_paused(id))
        continue;

      if (backend.resume)
        backend.resume(task);

      set_state(id, QState::Installing);
      continue;
    }

    BgftProgress p{};

    rc = backend.progress(task, &p);

    if (rc) {
      if ((uint32_t)rc == bgft_task_missing && ++missing >= missing_polls) {
        remove_item(id);
        hen_log(INFO, "[PKG] %s was cancelled in system Downloads; removed",
                label.c_str());
        return false;
      }

      if (++misses >= 15)
        return fail("Lost track of install");

      sleep(1);
      continue;
    }

    if (p.error)
      return fail(error_text("Install error", p.error));

    misses = missing = 0;

    uint64_t total = p.length_total ? p.length_total : p.length;
    uint64_t sent = p.length_total ? p.transferred_total : p.transferred;

    set_pct(id, total ? std::min(100.0, 100.0 * (double)sent / total) : 0);

    if (total && sent >= total && p.copying == 100 &&
        (!p.count || p.index + uint64_t(1) >= p.count)) {
      set_state(id, QState::Done);
      hen_log(PASS, "[PKG] Installed %s", label.c_str());
      return true;
    }

    sleep(1);
  }

  return false;
}

void stop_pkg_backend() {
  if (backend.ready) {
    int rc = backend.term();

    if (!rc)
      munmap(backend.memory.heap, backend.memory.size);
    else
      hen_log(INFO, "[PKG] BGFT termination: 0x%08x", rc);

    backend.ready = false;
  }
}

#endif
