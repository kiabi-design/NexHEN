/*
Copyright (C) 2025 etaHEN / LightningMods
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

#include "globals.h"
#include "log.h"
#include "sdk_defs.h"
#include "system.h"
#include "system_includes.h"

#include "daemon.h"

DECLARE_ASSET(ca_roots_pem)

#define DOWNLOAD_LIMIT (64u * 1024u * 1024u)

struct download_sink {
  int file;
  std::string *text;
  size_t total;
  bool failed;
};

template <typename T>
static bool resolve(int handle, const char *name, T &function,
                    bool required = true) {
  void *address = nullptr;

  if (handle >= 0)
    sceKernelDlsym(handle, name, &address);

  if (!address && handle >= 0) {
    char nid[12] = {};

    nid_encode(name, nid);
    address = (void *)kernel_dynlib_resolve(getpid(), (uint32_t)handle, nid);
  }

  for (int other = 1; !address && other < 200; ++other)
    sceKernelDlsym(other, name, &address);

  if (!address) {
    if (required)
      hen_log(FAIL, "[HTTP] %s is missing", name);

    return false;
  }

  function = reinterpret_cast<T>(address);

  return true;
}

static size_t on_download_data(char *data, size_t size, size_t count,
                               void *user) {
  download_sink *sink = static_cast<download_sink *>(user);
  size_t bytes = size * count;

  if (sink->total + bytes > DOWNLOAD_LIMIT) {
    hen_log(ERROR, "[HTTP] Download is larger than the %u byte limit",
            (unsigned)DOWNLOAD_LIMIT);
    sink->failed = true;
    return 0;
  }

  if (sink->text) {
    sink->text->append(data, bytes);
    sink->total += bytes;

    return bytes;
  }

  if (!write_all(sink->file, data, bytes)) {
    hen_log(ERROR, "[HTTP] Download write failed after %zu bytes: errno=%d",
            sink->total, errno);
    sink->failed = true;
    return 0;
  }

  sink->total += bytes;

  return bytes;
}

static std::mutex download_lock;

#define SCE_HTTP_VERSION_1_1 2
#define SCE_HTTP_METHOD_GET 0
#define SCE_HTTP_MAX_REDIRECTS 5
#define SCE_HTTP_TIMEOUT_RESOLVE (10u * 1000u * 1000u)
#define SCE_HTTP_TIMEOUT_CONNECT (30u * 1000u * 1000u)
#define SCE_HTTP_TIMEOUT_IO (60u * 1000u * 1000u)
#define SCE_NET_POOL_SIZE (128 * 1024)
#define SCE_SSL_POOL_SIZE (512 * 1024)
#define SCE_HTTP_POOL_SIZE (512 * 1024)
#define SCE_HTTP_HEADER_MAX (64 * 1024)

struct ssl_data {
  char *ptr;
  size_t size;
};

struct sce_http_api {
  int context = -1;

  int (*net_init)() = nullptr;
  int (*net_pool_create)(const char *, int, int) = nullptr;
  int (*ssl_init)(size_t) = nullptr;
  int (*http_init)(int, int, size_t) = nullptr;
  int (*create_template)(int, const char *, int, int) = nullptr;
  int (*delete_template)(int) = nullptr;
  int (*create_connection)(int, const char *, int) = nullptr;
  int (*delete_connection)(int) = nullptr;
  int (*create_request)(int, int, const char *, uint64_t) = nullptr;
  int (*delete_request)(int) = nullptr;
  int (*send_request)(int, const void *, size_t) = nullptr;
  int (*status_code)(int, int *) = nullptr;
  int (*read_data)(int, void *, size_t) = nullptr;
  int (*response_header)(int, const char *, const char **, size_t *) = nullptr;
  int (*auto_redirect)(int, int) = nullptr;
  int (*ssl_callback)(int, void *, void *) = nullptr;
  int (*header_max)(int, size_t) = nullptr;
  int (*resolve_timeout)(int, uint32_t) = nullptr;
  int (*connect_timeout)(int, uint32_t) = nullptr;
  int (*send_timeout)(int, uint32_t) = nullptr;
  int (*recv_timeout)(int, uint32_t) = nullptr;
  int (*load_cert)(int, int, const ssl_data **, const ssl_data *,
                   const ssl_data *) = nullptr;
};

static std::vector<std::string> pem_entries(const char *pem, size_t size) {
  static const char begin[] = "-----BEGIN CERTIFICATE-----";
  static const char end[] = "-----END CERTIFICATE-----";

  std::vector<std::string> entries;
  std::string_view text(pem, size);
  size_t position = 0;

  while ((position = text.find(begin, position)) != std::string_view::npos) {
    size_t stop = text.find(end, position);

    if (stop == std::string_view::npos)
      break;

    stop += sizeof(end) - 1;

    if (stop < text.size() && text[stop] == '\n')
      ++stop;

    entries.emplace_back(text.substr(position, stop - position));
    position = stop;
  }

  return entries;
}

static void trust_bundle(const sce_http_api &api) {
  static std::vector<std::string> certificates;
  static std::vector<ssl_data> data;
  static std::vector<const ssl_data *> list;

  if (!api.load_cert)
    return;

  certificates =
      pem_entries((const char *)ca_roots_pem_start, ca_roots_pem_size);

  for (auto &pem : certificates) {
    data.push_back({pem.data(), pem.size()});
  }

  for (const ssl_data &entry : data)
    list.push_back(&entry);

  int rc = api.load_cert(api.context, (int)list.size(), list.data(), nullptr,
                         nullptr);

  if (rc < 0)
    hen_log(WARN, "[HTTP] Loading %zu trusted roots failed (0x%x)", list.size(),
            (unsigned)rc);
}

static int accept_certificate() { return 0; }

static const sce_http_api *sce_http_client() {
  static sce_http_api api;
  static bool attempted = false;
  static bool ready = false;

  if (attempted)
    return ready ? &api : nullptr;

  attempted = true;

  static const struct {
    uint32_t id;
    const char *name;
  } modules[] = {
      {0x8000001c, "libSceNet.sprx"},
      {0x80000009, "libSceNetCtl.sprx"},
      {0x8000000b, "libSceSsl.sprx"},
      {0x8000000a, "libSceHttp.sprx"},
  };

  int handles[4] = {-1, -1, -1, -1};

  for (unsigned i = 0; i < 4; ++i) {
    uint32_t handle = 0;

    if (kernel_dynlib_handle(getpid(), modules[i].name, &handle)) {
      int rc = sceSysmoduleLoadModuleInternal(modules[i].id);

      if (rc)
        hen_log(WARN, "[HTTP] sysmodule 0x%x did not load (0x%x)",
                modules[i].id, (unsigned)rc);
    }

    if (!kernel_dynlib_handle(getpid(), modules[i].name, &handle))
      handles[i] = (int)handle;
  }

  int net = handles[0];
  int ssl = handles[2];
  int http = handles[3];

  if (!resolve(net, "sceNetInit", api.net_init) ||
      !resolve(net, "sceNetPoolCreate", api.net_pool_create) ||
      !resolve(ssl, "sceSslInit", api.ssl_init) ||
      !resolve(http, "sceHttpInit", api.http_init) ||
      !resolve(http, "sceHttpCreateTemplate", api.create_template) ||
      !resolve(http, "sceHttpDeleteTemplate", api.delete_template) ||
      !resolve(http, "sceHttpCreateConnectionWithURL", api.create_connection) ||
      !resolve(http, "sceHttpDeleteConnection", api.delete_connection) ||
      !resolve(http, "sceHttpCreateRequestWithURL", api.create_request) ||
      !resolve(http, "sceHttpDeleteRequest", api.delete_request) ||
      !resolve(http, "sceHttpSendRequest", api.send_request) ||
      !resolve(http, "sceHttpGetStatusCode", api.status_code) ||
      !resolve(http, "sceHttpReadData", api.read_data))
    return nullptr;

  resolve(http, "sceHttpGetResponseHeader", api.response_header, false);

  resolve(http, "sceHttpSetAutoRedirect", api.auto_redirect, false);
  resolve(http, "sceHttpsSetSslCallback", api.ssl_callback, false);
  resolve(http, "sceHttpSetResponseHeaderMaxSize", api.header_max, false);
  resolve(http, "sceHttpSetResolveTimeOut", api.resolve_timeout, false);
  resolve(http, "sceHttpSetConnectTimeOut", api.connect_timeout, false);
  resolve(http, "sceHttpSetSendTimeOut", api.send_timeout, false);
  resolve(http, "sceHttpSetRecvTimeOut", api.recv_timeout, false);
  resolve(http, "sceHttpsLoadCert", api.load_cert, false);

  api.net_init();

  int pool = api.net_pool_create(NAME, SCE_NET_POOL_SIZE, 0);

  if (pool < 0) {
    hen_log(ERROR, "[HTTP] sceNetPoolCreate failed (0x%x)", (unsigned)pool);
    return nullptr;
  }

  int tls = api.ssl_init(SCE_SSL_POOL_SIZE);

  if (tls < 0) {
    hen_log(ERROR, "[HTTP] sceSslInit failed (0x%x)", (unsigned)tls);
    return nullptr;
  }

  api.context = api.http_init(pool, tls, SCE_HTTP_POOL_SIZE);

  if (api.context < 0) {
    hen_log(ERROR, "[HTTP] sceHttpInit failed (0x%x)", (unsigned)api.context);
    return nullptr;
  }

  trust_bundle(api);

  ready = true;

  return &api;
}

static std::string redirect_target(const std::string &from,
                                   const std::string &location) {
  if (location.starts_with("http://") || location.starts_with("https://"))
    return location;

  size_t scheme = from.find("://");

  if (scheme == std::string::npos)
    return location;

  size_t host_end = from.find('/', scheme + 3);
  std::string origin =
      host_end == std::string::npos ? from : from.substr(0, host_end);

  if (location.starts_with("/"))
    return origin + location;

  return origin + "/" + location;
}

static bool run_sce_download(const sce_http_api *api, const char *source,
                             download_sink &sink) {
  std::string url = source;

  for (int hop = 0; hop <= SCE_HTTP_MAX_REDIRECTS; ++hop) {
    int tmpl =
        api->create_template(api->context, NAME, SCE_HTTP_VERSION_1_1, 1);
    int connection = -1;
    int request = -1;
    int status = 0;
    int result = tmpl;
    std::string next;
    bool done = false;

    if (tmpl >= 0) {
      if (api->auto_redirect)
        api->auto_redirect(tmpl, api->response_header ? 0 : 1);

      if (api->header_max)
        api->header_max(tmpl, SCE_HTTP_HEADER_MAX);

      if (api->ssl_callback)
        api->ssl_callback(tmpl, reinterpret_cast<void *>(&accept_certificate),
                          nullptr);

      connection = api->create_connection(tmpl, url.c_str(), 0);
      result = connection;
    }

    if (connection >= 0) {
      request =
          api->create_request(connection, SCE_HTTP_METHOD_GET, url.c_str(), 0);
      result = request;
    }

    if (request >= 0) {
      if (api->resolve_timeout)
        api->resolve_timeout(request, SCE_HTTP_TIMEOUT_RESOLVE);

      if (api->connect_timeout)
        api->connect_timeout(request, SCE_HTTP_TIMEOUT_CONNECT);

      if (api->send_timeout)
        api->send_timeout(request, SCE_HTTP_TIMEOUT_IO);

      if (api->recv_timeout)
        api->recv_timeout(request, SCE_HTTP_TIMEOUT_IO);

      result = api->send_request(request, nullptr, 0);
    }

    if (request >= 0 && result >= 0) {
      result = api->status_code(request, &status);

      if (result >= 0 && status >= 300 && status < 400) {
        const char *value = nullptr;
        size_t length = 0;

        if (api->response_header &&
            api->response_header(request, "Location", &value, &length) >= 0 &&
            value && length)
          next =
              redirect_target(url, std::string(value, strnlen(value, length)));
        else
          status = -1;
      } else if (result >= 0 && status == 200) {
        char buffer[0x4000];
        int count;

        while ((count = api->read_data(request, buffer, sizeof(buffer))) > 0) {
          if (on_download_data(buffer, 1, (size_t)count, &sink) !=
              (size_t)count) {
            result = -1;
            break;
          }
        }

        if (count < 0)
          result = count;

        done = result >= 0;
      }
    }

    if (request >= 0)
      api->delete_request(request);

    if (connection >= 0)
      api->delete_connection(connection);

    if (tmpl >= 0)
      api->delete_template(tmpl);

    if (done && sink.total)
      return true;

    if (!next.empty() && result >= 0) {
      url = next;
      continue;
    }

    hen_log(ERROR, "[HTTP] %s failed (status %d, code 0x%x)", url.c_str(),
            status, (unsigned)result);

    return false;
  }

  hen_log(ERROR, "[HTTP] %s redirected too many times", source);

  return false;
}
static bool perform_download(const char *url, download_sink &sink) {
  const sce_http_api *api = sce_http_client();

  return api && run_sce_download(api, url, sink);
}

bool Downloader::fetch(const char *url, const char *path, bool quiet) {
  std::lock_guard<std::mutex> guard(download_lock);

  int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);

  if (file < 0) {
    hen_log(ERROR, "[HTTP] Could not open %s", path);
    return false;
  }

  download_sink sink{file, nullptr, 0, false};
  bool ok = perform_download(url, sink);

  close(file);

  if (!ok) {
    remove(path);
    return false;
  }

  return true;
}

bool Downloader::fetch_text(const char *url, std::string &text) {
  std::lock_guard<std::mutex> guard(download_lock);

  text.clear();

  download_sink sink{-1, &text, 0, false};

  if (perform_download(url, sink))
    return true;

  text.clear();

  return false;
}

static bool download_to(const char *url, const char *path) {
  Downloader downloader;

  return downloader.fetch(url, path, false);
}

static std::atomic<bool> update_running{false};
static std::string update_source;

static void *update_thread(void *) {
  std::string url = update_source;
  std::string message;

  hen_log(INFO, "[Update] Downloading %s", url.c_str());
  notify("Downloading the latest " NAME_SYM "...");

  if (!download_to(url.c_str(), UPDATE_FILE ".tmp")) {
    notify("The update download failed");
  } else if (!apply_update(UPDATE_FILE ".tmp", message)) {
    hen_log(INFO, "[Update] %s", message.c_str());
    notify("%s", message.c_str());
    remove(UPDATE_FILE ".tmp");
  }

  update_running = false;

  return nullptr;
}

bool start_update(const std::string &url, std::string &message) {
  if (!url.empty() && !url.starts_with("http://") &&
      !url.starts_with("https://")) {
    message = "Expected an http or https link";
    return false;
  }

  if (update_running.exchange(true)) {
    message = "An update is already running";
    return false;
  }

  update_source = url.empty() ? UPDATE_URL : url;

  pthread_t thread;

  if (pthread_create(&thread, nullptr, update_thread, nullptr) != 0) {
    update_running = false;
    hen_log(ERROR, "[Update] Could not start the update thread");
    message = "Could not start the update thread";

    return false;
  }

  pthread_detach(thread);
  message = "Downloading " + update_source;

  return true;
}
