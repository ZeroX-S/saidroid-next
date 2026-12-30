#include "host-api-policy.hpp"
#include "host-common.hpp"
#include "host-locale.hpp"
#include "../compat/runtime-loader-env.h"
#include "host-memory-policy.hpp"
#include "host-thread-identity.hpp"
#include "instrumentation-policy.hpp"
#include "app-filesystem-policy.hpp"
#include "kernel-caps.hpp"
#include "sched-policy.hpp"
#include <atomic>
#include <condition_variable>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <gio/gunixfdlist.h>
#include <linux/capability.h>
#include <mutex>
#include <pthread.h>
#include <pwd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>
#include <utility>
int sd_art_main(int, char **);
int sd_zygote_main(const fs::path &root, int argc, char **argv);
int sd_manager_main(const fs::path &);
static GDBusConnection *bus;
static std::string instance;
static bool registered;
static bool is_fg_activity_subprocess;
static constexpr const char *kStableRoot = "/home/art/current";
// Monotonic startup markers. Java's System.nanoTime() uses the same clock, so
// SDHOST=phase and SDSTARTUP=phase lines can be merged into one timeline.
static long long launch_mono_ms = -1;
static long long monotonic_ms() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
extern "C" void sd_host_phase(const char *name) {
  if (!registered)
    return;
  long long now = monotonic_ms();
  fprintf(stderr, "SDHOST=phase|name=%s|mono_ms=%lld|since_launch_ms=%lld\n",
          name, now, launch_mono_ms >= 0 ? now - launch_mono_ms : -1);
}
static void state(const std::string &value) {
  auto v = call(bus, "SetState",
                g_variant_new("(ss)", instance.c_str(), value.c_str()));
  g_variant_unref(v);
}
extern "C" void sd_host_window_event(const char *event, int value) {
  if (!registered || !bus)
    return;
  g_dbus_connection_call(bus, BUS, OBJECT, IFACE, "WindowEvent",
                         g_variant_new("(ssi)", instance.c_str(), event, value),
                         nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
                         nullptr, nullptr);
}
static std::atomic<int> tracked_wayland_fd{-1};
static void close_tracked_wayland_in_child() {
  int fd = tracked_wayland_fd.exchange(-1, std::memory_order_relaxed);
  if (fd >= 0) {
    struct stat st{};
    if (fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode))
      close(fd);
  }
}
static void ensure_wayland_atfork() {
  static std::once_flag once;
  std::call_once(once, [] {
    pthread_atfork(nullptr, nullptr, close_tracked_wayland_in_child);
  });
}
extern "C" void sd_host_watch_wayland_fd(int wl_fd) {
  if (wl_fd >= 0) {
    tracked_wayland_fd.store(wl_fd, std::memory_order_release);
    ensure_wayland_atfork();
  }
  if (!registered || !bus || wl_fd < 0)
    return;
  int dup_fd = fcntl(wl_fd, F_DUPFD_CLOEXEC, 0);
  if (dup_fd < 0)
    return;
  GUnixFDList *fd_list = g_unix_fd_list_new();
  GError *err = nullptr;
  gint idx = g_unix_fd_list_append(fd_list, dup_fd, &err);
  close(dup_fd);
  if (idx < 0) {
    g_clear_error(&err);
    g_object_unref(fd_list);
    return;
  }
  GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(
      bus, BUS, OBJECT, IFACE, "WatchWaylandFd",
      g_variant_new("(sh)", instance.c_str(), idx), nullptr,
      G_DBUS_CALL_FLAGS_NONE, 2000, fd_list, nullptr, nullptr, &err);
  if (reply)
    g_variant_unref(reply);
  else
    g_clear_error(&err);
  g_object_unref(fd_list);
}
extern "C" void sd_host_set_process_flag(const char *flag, int active) {
  if (!registered || !bus || !flag || !*flag)
    return;
  g_dbus_connection_call(
      bus, BUS, OBJECT, IFACE, "SetProcessFlag",
      g_variant_new("(ssb)", instance.c_str(), flag, active ? TRUE : FALSE),
      nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr, nullptr);
}
extern "C" void sd_host_audio_active_delta(int delta) {
  static std::atomic<int> refs{0};
  if (delta > 0) {
    if (refs.fetch_add(delta, std::memory_order_acq_rel) == 0)
      sd_host_set_process_flag("audio-active", 1);
  } else if (delta < 0) {
    int prev = refs.fetch_add(delta, std::memory_order_acq_rel);
    if (prev + delta <= 0) {
      if (prev + delta < 0)
        refs.store(0, std::memory_order_release);
      if (prev > 0)
        sd_host_set_process_flag("audio-active", 0);
    }
  }
}
static std::atomic<bool> heavy_held{false};
extern "C" void sd_host_release_heavy() {
  if (!registered || !bus)
    return;
  if (!heavy_held.exchange(false, std::memory_order_acq_rel))
    return;
  try {
    auto v = call(bus, "ReleaseHeavy", g_variant_new("(s)", instance.c_str()));
    g_variant_unref(v);
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=lease_error|" << e.what() << '\n';
  }
}
extern "C" void sd_host_java_ready() {
  if (!registered)
    return;
  try {
    state("art-running");
    std::cerr << "SDHOST=lifecycle_ready|pid=" << getpid()
              << "|key=" << instance << '\n';
    sd_host_release_heavy();
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=lease_error|" << e.what() << '\n';
  }
}
namespace {
struct StateWakeup {
  std::mutex mutex;
  std::condition_variable cv;
  uint64_t serial = 0;
  GDBusConnection *conn = nullptr;
  guint filter_id = 0;
  static constexpr const char *kMatchRule =
      "type='signal',interface='org.saildroid.HostManager1',"
      "member='StateChanged',path='/org/saildroid/HostManager'";
  static GDBusMessage *on_filter(GDBusConnection *, GDBusMessage *msg,
                                 gboolean incoming, gpointer data) {
    if (incoming &&
        g_dbus_message_get_message_type(msg) == G_DBUS_MESSAGE_TYPE_SIGNAL &&
        g_strcmp0(g_dbus_message_get_interface(msg), IFACE) == 0 &&
        g_strcmp0(g_dbus_message_get_member(msg), "StateChanged") == 0) {
      auto *self = static_cast<StateWakeup *>(data);
      std::lock_guard<std::mutex> lock(self->mutex);
      ++self->serial;
      self->cv.notify_all();
    }
    return msg;
  }
  explicit StateWakeup(GDBusConnection *c) : conn(c) {
    if (conn) {
      filter_id = g_dbus_connection_add_filter(conn, on_filter, this, nullptr);
      GError *err = nullptr;
      auto r = g_dbus_connection_call_sync(
          conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
          "org.freedesktop.DBus", "AddMatch", g_variant_new("(s)", kMatchRule),
          nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
      if (r)
        g_variant_unref(r);
      else
        g_clear_error(&err);
    }
  }
  ~StateWakeup() {
    if (conn && filter_id) {
      g_dbus_connection_remove_filter(conn, filter_id);
      GError *err = nullptr;
      auto r = g_dbus_connection_call_sync(
          conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
          "org.freedesktop.DBus", "RemoveMatch",
          g_variant_new("(s)", kMatchRule), nullptr, G_DBUS_CALL_FLAGS_NONE,
          1000, nullptr, &err);
      if (r)
        g_variant_unref(r);
      else
        g_clear_error(&err);
    }
  }
  void wait_up_to_ms(uint64_t seen, int ms) {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait_for(lock, std::chrono::milliseconds(ms),
                [&] { return serial != seen; });
  }
  uint64_t current() {
    std::lock_guard<std::mutex> lock(mutex);
    return serial;
  }
};
} // namespace
extern "C" int sd_host_prepare_art() {
  if (!registered)
    return 0;
  try {
    state("window-ready");
    if (instance != "org.saildroid.binder") {
      // Only request the private Binder registry here. Its own ART boot runs
      // in its own process while this application creates its VM and
      // initializes the framework; Java waits for readiness through
      // sd_host_wait_broker() immediately before its first Binder use.
      auto v = call(bus, "EnsureBroker", nullptr);
      g_variant_unref(v);
      sd_host_phase("broker_requested");
      bool acquired = false;
      std::unique_ptr<StateWakeup> wakeup;
      const bool fg_activity = is_fg_activity_subprocess;
      auto admission_deadline =
          std::chrono::steady_clock::now() +
          (fg_activity ? std::chrono::milliseconds(120) : std::chrono::seconds(30));
      while (std::chrono::steady_clock::now() < admission_deadline) {
        uint64_t seen = wakeup ? wakeup->current() : 0;
        auto r = call(bus, "TryAcquireHeavy",
                      g_variant_new("(s)", instance.c_str()));
        gboolean ok;
        g_variant_get(r, "(b)", &ok);
        g_variant_unref(r);
        if (ok) {
          acquired = true;
          heavy_held.store(true, std::memory_order_release);
          break;
        }
        if (!wakeup) {
          wakeup = std::make_unique<StateWakeup>(bus);
          continue;
        }
        wakeup->wait_up_to_ms(seen, fg_activity ? 15 : 50);
      }
      if (!acquired && !fg_activity)
        throw std::runtime_error("ART startup admission deadline expired");
      sd_host_phase(acquired ? "admission_acquired" : "admission_fg_bypass");
    }
    state("art-starting");
    sd_label_host_workers();
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=prepare_failed|" << e.what() << '\n';
    return 125;
  }
}
// Called from Java (HostApi.awaitBroker) before the first private Binder
// transaction. Idempotent: later callers return immediately once ready.
extern "C" int sd_host_wait_broker() {
  if (!registered || instance == "org.saildroid.binder")
    return 0;
  static std::mutex wait_mutex;
  static bool broker_ready = false;
  std::lock_guard<std::mutex> once(wait_mutex);
  if (broker_ready)
    return 0;
  try {
    sd_host_phase("broker_wait_start");
    // Re-request once: the registry may have exited since prepare.
    auto v = call(bus, "EnsureBroker", nullptr);
    g_variant_unref(v);
    bool ready = false;
    std::unique_ptr<StateWakeup> wakeup;
    auto broker_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(20);
    static constexpr int kPollMs[] = {1, 2, 5, 15, 50};
    size_t poll_idx = 0;
    while (std::chrono::steady_clock::now() < broker_deadline) {
      uint64_t seen = wakeup ? wakeup->current() : 0;
      auto r =
          call(bus, "GetState", g_variant_new("(s)", "org.saildroid.binder"));
      const char *t;
      g_variant_get(r, "(&s)", &t);
      Json broker = Json::parse(t);
      g_variant_unref(r);
      try {
        if (alive(broker) &&
            read_text(broker.at("ready_file").get<std::string>()) ==
                std::to_string(broker.at("pid").get<int>()) &&
            control(broker, "activate") == "requested\n") {
          ready = true;
          break;
        }
      } catch (...) {
      }
      if (!wakeup) {
        wakeup = std::make_unique<StateWakeup>(bus);
        continue;
      }
      int wait_ms = kPollMs[poll_idx < (sizeof(kPollMs) / sizeof(kPollMs[0]) - 1)
                                ? poll_idx++
                                : (sizeof(kPollMs) / sizeof(kPollMs[0]) - 1)];
      wakeup->wait_up_to_ms(seen, wait_ms);
    }
    if (!ready)
      throw std::runtime_error("Binder startup deadline expired");
    broker_ready = true;
    sd_label_host_workers();
    sd_host_phase("broker_ready");
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=broker_wait_failed|" << e.what() << '\n';
    return 125;
  }
}
static void trusted(const fs::path &p) {
  struct stat s;
  if (lstat(p.c_str(), &s) || s.st_uid != 0 || (s.st_mode & 022) ||
      S_ISLNK(s.st_mode))
    throw std::runtime_error("Untrusted component path: " + p.string());
}
static fs::path own_root() {
  auto root = fs::canonical("/proc/self/exe").parent_path().parent_path();
  trusted(root);
  trusted(root / "runtime.json");
  int api = read_json(root / "runtime.json").value("api", 0);
  if (!saildroid::policy::is_supported_api(api))
    throw std::runtime_error("Unsupported SailDroid runtime API");
  return root;
}
static void permissions() {
  uid_t uid = getuid();
  if (!uid || geteuid() != uid)
    throw std::runtime_error("Run as ordinary phone user");
  rlimit lim{};
  getrlimit(RLIMIT_NICE, &lim);
  if (lim.rlim_cur < 40) {
    rlimit requested{40, 40};
    if (setrlimit(RLIMIT_NICE, &requested))
      throw std::runtime_error("Scheduling capability unavailable");
  }
  // Match Android API 28 zygote (rlimit nofile 32768 32768). Sailfish OS
  // The inherited soft limit of 1024 can exhaust file descriptors during
  // parallel asset extraction even when the hard limit is 32768.
  rlimit nofile{};
  if (getrlimit(RLIMIT_NOFILE, &nofile) == 0) {
    constexpr rlim_t kTargetNofile = 32768;
    rlim_t target = (nofile.rlim_max == RLIM_INFINITY || nofile.rlim_max > kTargetNofile)
                        ? kTargetNofile
                        : nofile.rlim_max;
    if (nofile.rlim_cur != RLIM_INFINITY && nofile.rlim_cur < target) {
      rlimit req{target, nofile.rlim_max};
      if (setrlimit(RLIMIT_NOFILE, &req) != 0 && nofile.rlim_max > nofile.rlim_cur) {
        rlimit fallback{nofile.rlim_max, nofile.rlim_max};
        (void)setrlimit(RLIMIT_NOFILE, &fallback);
      }
    }
  }
  __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct caps[2]{};
  if (syscall(SYS_capset, &header, caps) ||
      prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    throw std::runtime_error("Cannot drop capabilities");
}
static void env(const char *key, const std::string &value) {
  if (setenv(key, value.c_str(), 1))
    throw std::runtime_error("Cannot set runtime environment");
}
static bool runtime_preload_ready(const fs::path &root) {
  const char *preload_root = getenv("SAILDROID_PRELOAD_ROOT");
  if (!preload_root || fs::path(preload_root) != root)
    return false;
  const char *tunables = getenv("GLIBC_TUNABLES");
  if (!tunables || !strstr(tunables, "glibc.pthread.rseq=0"))
    return false;
  const char *disable_malloc = getenv("SAILDROID_DISABLE_MALLOC_TUNING");
  if (!(disable_malloc && !strcmp(disable_malloc, "1")) &&
      !strstr(tunables, "glibc.malloc.arena_max="))
    return false;
  if (!dlsym(RTLD_DEFAULT, "bionic_dlopen"))
    return false;
  return true;
}
static void collect_host_sandbox_extra_paths(std::vector<std::string> &ro,
                                             std::vector<std::string> &rw) {
  auto is_std_lib = [](const std::string &p) {
    return p.rfind("/usr/lib", 0) == 0 || p.rfind("/lib", 0) == 0 ||
           p.rfind("/opt/saildroid", 0) == 0 || p.rfind("/home/art", 0) == 0;
  };
  auto is_root_dir = [](const fs::path &p) {
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == 0 && (st.st_mode & 022) == 0;
  };
  auto add_unique = [](std::vector<std::string> &vec, const std::string &p) {
    if (p.size() <= 1 || p[0] != '/') return;
    if (std::find(vec.begin(), vec.end(), p) == vec.end()) vec.push_back(p);
  };
  auto add_prefix_with_lib_parent = [&](const std::string &dir) {
    if (dir.size() <= 1 || dir[0] != '/' || is_std_lib(dir)) return;
    fs::path p(dir);
    if (!is_root_dir(p)) return;
    std::string fn = p.filename().string();
    fs::path root_p = (fn == "lib" || fn == "lib64") ? p.parent_path() : p;
    if (root_p != "/" && is_root_dir(root_p)) add_unique(ro, root_p.string());
    else add_unique(ro, p.string());
  };
  std::error_code ec;
  fs::path ld_dir("/etc/ld.so.conf.d");
  if (fs::is_directory(ld_dir, ec) && !ec) {
    for (const auto &ent : fs::directory_iterator(ld_dir, ec)) {
      if (ec) break;
      if (!ent.is_regular_file(ec) || ent.path().extension() != ".conf") continue;
      struct stat st{};
      if (stat(ent.path().c_str(), &st) != 0 || st.st_uid != 0 || (st.st_mode & 022)) continue;
      std::ifstream in(ent.path());
      std::string line;
      while (std::getline(in, line)) {
        size_t s = line.find_first_not_of(" \t\r\n");
        if (s == std::string::npos || line[s] != '/') continue;
        size_t e = line.find_last_not_of(" \t\r\n");
        std::string dir = line.substr(s, e - s + 1);
        add_prefix_with_lib_parent(dir);
        if (!getenv("SAILDROID_HOST_EGL_DIR") && !is_std_lib(dir) &&
            is_root_dir(dir) && access((fs::path(dir) / "libEGL.so.1").c_str(), F_OK) == 0) {
          setenv("SAILDROID_HOST_EGL_DIR", dir.c_str(), 0);
        }
      }
    }
  }
  if (const char *dri = getenv("LIBGL_DRIVERS_PATH"); dri && dri[0] == '/') {
    std::string d(dri);
    auto col = d.find(':');
    if (col != std::string::npos) d.resize(col);
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    if (d.size() > 4 && d.compare(d.size() - 4, 4, "/dri") == 0) d.resize(d.size() - 4);
    add_prefix_with_lib_parent(d);
  }
  if (const char *vk = getenv("VK_ICD_FILENAMES"); vk && vk[0] == '/') {
    std::string s(vk);
    size_t pos = 0;
    while (pos < s.size()) {
      size_t col = s.find(':', pos);
      std::string item = s.substr(pos, col == std::string::npos ? std::string::npos : col - pos);
      if (item.size() > 1 && item[0] == '/') {
        fs::path p = fs::path(item).parent_path();
        while (p != "/" && (p.filename() == "icd.d" || p.filename() == "vulkan" || p.filename() == "share")) {
          p = p.parent_path();
        }
        if (p != "/" && p != "/usr" && p != "/etc") add_prefix_with_lib_parent(p.string());
      }
      if (col == std::string::npos) break;
      pos = col + 1;
    }
  }
  fs::path mnt_dir("/mnt");
  if (fs::is_directory(mnt_dir, ec) && !ec) {
    for (const auto &ent : fs::directory_iterator(mnt_dir, ec)) {
      if (ec) break;
      std::string fn = ent.path().filename().string();
      if (fn.size() > 4 && fn.compare(fn.size() - 4, 4, "-hal") == 0 && is_root_dir(ent.path())) {
        add_unique(ro, ent.path().string());
      }
    }
  }
  fs::path run_dir("/run");
  if (fs::is_directory(run_dir, ec) && !ec) {
    for (const auto &ent : fs::directory_iterator(run_dir, ec)) {
      if (ec) break;
      std::string fn = ent.path().filename().string();
      if ((fn == "droidmedia" ||
           (fn.size() > 11 && fn.compare(fn.size() - 11, 11, "-droidmedia") == 0)) &&
          ent.is_directory(ec)) {
        add_unique(rw, ent.path().string());
      }
    }
  }
  if (const char *bs = getenv("SAILDROID_CODEC_BROKER_SOCKET"); bs && bs[0] == '/') {
    fs::path bp = fs::path(bs).parent_path();
    if (bp != "/" && fs::is_directory(bp, ec)) add_unique(rw, bp.string());
  }
  fs::path conf("/etc/saildroid/sandbox-paths.conf");
  struct stat cst{};
  if (stat(conf.c_str(), &cst) == 0 && S_ISREG(cst.st_mode) && cst.st_uid == 0 && !(cst.st_mode & 022)) {
    std::ifstream in(conf);
    std::string line;
    while (std::getline(in, line)) {
      size_t s = line.find_first_not_of(" \t\r\n");
      if (s == std::string::npos || line[s] == '#') continue;
      size_t e = line.find_last_not_of(" \t\r\n");
      std::string entry = line.substr(s, e - s + 1);
      if (entry.rfind("ro:/", 0) == 0 && entry.find("..") == std::string::npos) {
        add_unique(ro, entry.substr(3));
      } else if (entry.rfind("rw:/", 0) == 0 && entry.find("..") == std::string::npos) {
        add_unique(rw, entry.substr(3));
      }
    }
  }
}
static void load_missing_host_gpu_env() {
  std::error_code ec;
  fs::path env_dir("/usr/lib/environment.d");
  if (!fs::is_directory(env_dir, ec) || ec)
    return;
  std::vector<fs::path> files;
  for (const auto &entry : fs::directory_iterator(env_dir, ec)) {
    if (ec) break;
    if (entry.is_regular_file(ec) && entry.path().extension() == ".conf")
      files.push_back(entry.path());
  }
  std::sort(files.begin(), files.end());
  for (const auto &file : files) {
    struct stat st{};
    if (stat(file.c_str(), &st) != 0 || st.st_uid != 0 || (st.st_mode & 022))
      continue;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      size_t start = 0;
      while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
      size_t end = line.size();
      while (end > start && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r' || line[end - 1] == '\n')) --end;
      if (start >= end || line[start] == '#') continue;
      std::string s = line.substr(start, end - start);
      size_t eq = s.find('=');
      if (eq == std::string::npos || eq == 0) continue;
      std::string key = s.substr(0, eq);
      std::string val = s.substr(eq + 1);
      if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                              (val.front() == '\'' && val.back() == '\''))) {
        val = val.substr(1, val.size() - 2);
      }
      bool allow = (key.rfind("MESA_", 0) == 0 || key.rfind("GALLIUM_", 0) == 0 ||
                    key.rfind("LIBGL_", 0) == 0 || key.rfind("VK_", 0) == 0 ||
                    key == "SOUP_FORCE_HTTP1");
      if (allow && !getenv(key.c_str())) {
        setenv(key.c_str(), val.c_str(), 0);
      }
    }
  }
}
static void environment(const fs::path &root) {
  auto account = getpwuid(getuid());
  if (!account)
    throw std::runtime_error("User account unavailable");
  load_missing_host_gpu_env();
  env("HOME", account->pw_dir);
  env("USER", account->pw_name);
  env("LOGNAME", account->pw_name);
  env("ANDROID_ROOT", root);
  env("ANDROID_DATA", "/home/art/data");
  sd_clear_loader_environment(root.c_str());
  env("ICU_DATA", root / "usr/icu");
  env("SD_BUILD_PROP", root / "build.prop");
  env("BIONIC_TRANSLATION_CONFIG_DIR", root / "linker-config");
  env("SAILDROID_STRICT_LINK", "1");
  // The Android linker resolves allocator/mapper hooks while loading libui.
  // Publish the component's gralloc wrappers before that first resolution.
  trusted(root / "lib/libsdtexture-host.so");
  trusted(root / "lib/libsdcompat.so");
  std::string preload = (root / "lib/libsdtexture-host.so").string() + ":" +
                        (root / "lib/libsdcompat.so").string() + ":";
  if (fs::exists(root / "lib/libpthread_bio.so.0"))
    preload += (root / "lib/libpthread_bio.so.0").string() + ":";
  if (fs::exists(root / "lib/libsdstrictmath-fdlibm.so")) {
    trusted(root / "lib/libsdstrictmath-fdlibm.so");
    preload += (root / "lib/libsdstrictmath-fdlibm.so").string() + ":";
  }
  if (fs::exists(root / "lib/libsdcharacter-icu63.so")) {
    for (auto name : {"libicudata.so.63", "libicuuc.so.63", "libsdcharacter-icu63.so"}) {
      auto path = root / "lib" / name;
      trusted(path);
      preload += path.string() + ":";
    }
  }
  fs::path dl_bio_path = root / "lib/linker/libdl_bio.so.0";
  if (fs::exists(dl_bio_path) && !fs::is_symlink(dl_bio_path)) {
    trusted(dl_bio_path);
  } else {
    dl_bio_path = root / "lib/libdl_bio.so.0";
  }
  preload += dl_bio_path.string() + ":libresolv.so.2";
  env("LD_PRELOAD", preload);
  // glibc >= 2.35 registers rseq per thread on Linux >= 4.18, which Chromium's
  // Android BaselinePolicyAndroid rejects (!BUILDFLAG(IS_ANDROID) guard).
  // Also cap glibc malloc arenas and pin mmap/trim thresholds to prevent
  // multi-hundred-MB native RSS retention on 100+ thread Android games.
  const char *disable_malloc = getenv("SAILDROID_DISABLE_MALLOC_TUNING");
  bool tune_malloc = !(disable_malloc && !strcmp(disable_malloc, "1"));
  const char *existing_tunables = getenv("GLIBC_TUNABLES");
  std::string tunables = (existing_tunables && existing_tunables[0])
                             ? std::string(existing_tunables)
                             : std::string();
  auto ensure_tunable = [&](const char *prefix, const char *kv) {
    if (tunables.find(prefix) != std::string::npos)
      return;
    if (!tunables.empty())
      tunables.push_back(':');
    tunables += kv;
  };
  ensure_tunable("glibc.pthread.rseq=", "glibc.pthread.rseq=0");
  if (tune_malloc) {
    ensure_tunable("glibc.malloc.arena_max=", "glibc.malloc.arena_max=4");
    ensure_tunable("glibc.malloc.mmap_threshold=", "glibc.malloc.mmap_threshold=262144");
    ensure_tunable("glibc.malloc.trim_threshold=", "glibc.malloc.trim_threshold=262144");
  }
  env("GLIBC_TUNABLES", tunables);
  for (auto key : {"SAILDROID_HEADLESS", "SAILDROID_STARTUP_ICON",
                   "SAILDROID_CONTROL_SOCKET", "SAILDROID_APP_LAUNCH_ID",
                   "SAILDROID_PACKAGE", "SAILDROID_DATA_DIR", "SAILDROID_DESKTOP_ID",
                   "SAILDROID_PRELOAD_ROOT"})
    unsetenv(key);
  env("SAILDROID_HWUI", "1");
  env("EGL_PLATFORM", "wayland");
  env("HYBRIS_EGLPLATFORM", "wayland");
  struct stat storage_stat{}, backing_stat{};
  const char *external_storage =
      (stat("/storage/emulated/0", &storage_stat) == 0 &&
       S_ISDIR(storage_stat.st_mode) && access("/storage/emulated/0", R_OK | X_OK) == 0 &&
       stat("/home/art/data/shared", &backing_stat) == 0 &&
       storage_stat.st_dev == backing_stat.st_dev && storage_stat.st_ino == backing_stat.st_ino)
          ? "/storage/emulated/0" : "/home/art/data/shared";
  env("EXTERNAL_STORAGE", external_storage);
  env("XDG_RUNTIME_DIR", "/run/user/" + std::to_string(getuid()));
  const char *proj_mode = getenv("SAILDROID_PROJECTION");
  const bool is_proj = proj_mode && !strcmp(proj_mode, "1");
  if (!is_proj) {
    const char *cur_w = getenv("SAILDROID_DISPLAY_WIDTH");
    const char *cur_h = getenv("SAILDROID_DISPLAY_HEIGHT");
    if (!cur_w || !*cur_w || !cur_h || !*cur_h) {
      int detected_w = 0, detected_h = 0;
      std::error_code drm_ec;
      if (fs::is_directory("/sys/class/drm", drm_ec)) {
        auto read_trim = [](const fs::path &p) -> std::string {
          std::ifstream in(p);
          std::string s;
          if (std::getline(in, s)) {
            while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' '))
              s.pop_back();
          }
          return s;
        };
        int best_rank = 999;
        std::string best_name;
        for (const auto &entry : fs::directory_iterator("/sys/class/drm", drm_ec)) {
          std::string cname = entry.path().filename().string();
          std::string lower = cname;
          for (char &ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
          // Never pick virtual/writeback DRM connectors (e.g. Qualcomm SDE card0-Virtual-1 4096x2160)
          if (lower.find("virtual") != std::string::npos ||
              lower.find("writeback") != std::string::npos) {
            continue;
          }
          fs::path modes_file = entry.path() / "modes";
          if (!fs::is_regular_file(modes_file, drm_ec)) continue;
          std::string enabled_st = read_trim(entry.path() / "enabled");
          std::string conn_st = read_trim(entry.path() / "status");
          if (conn_st == "disconnected") continue;
          bool is_enabled = (enabled_st == "enabled");
          bool is_connected = (conn_st == "connected");
          if (!is_enabled && !is_connected && !enabled_st.empty()) continue;
          bool is_internal = (lower.find("-dsi-") != std::string::npos ||
                              lower.find("-edp-") != std::string::npos ||
                              lower.find("-lvds-") != std::string::npos ||
                              lower.find("-dpi-") != std::string::npos);
          int rank = (is_enabled ? 0 : 10) + (is_internal ? 0 : 5) + (is_connected ? 0 : 2);
          std::ifstream mf(modes_file);
          std::string line;
          if (std::getline(mf, line)) {
            auto xpos = line.find('x');
            if (xpos != std::string::npos && xpos > 0 && xpos + 1 < line.size()) {
              try {
                int mw = std::stoi(line.substr(0, xpos));
                int mh = std::stoi(line.substr(xpos + 1));
                if (mw >= 240 && mw <= 4096 && mh >= 240 && mh <= 4096) {
                  if (rank < best_rank || (rank == best_rank && cname < best_name)) {
                    best_rank = rank;
                    best_name = cname;
                    detected_w = mw;
                    detected_h = mh;
                  }
                }
              } catch (...) {}
            }
          }
        }
      }
      if (detected_w > 0 && detected_h > 0) {
        env("SAILDROID_DISPLAY_WIDTH", std::to_string(detected_w));
        env("SAILDROID_DISPLAY_HEIGHT", std::to_string(detected_h));
      }
    }
    const char *cur_dpi = getenv("SAILDROID_DISPLAY_DENSITY");
    if (!cur_dpi || !*cur_dpi) {
      // Pure SFOS host boundary: read only SailDroid's SFOS-derived device-props,
      // never probing Halium /android/* partitions.
      static const char *const kPropFiles[] = {
          "/opt/saildroid/device-props/system-build.prop",
      };
      int detected_dpi = 0;
      for (const char *pf : kPropFiles) {
        std::ifstream f(pf);
        if (!f.is_open()) continue;
        std::string line;
        while (std::getline(f, line)) {
          if (line.rfind("ro.sf.lcd_density=", 0) == 0) {
            try {
              int v = std::stoi(line.substr(18));
              if (v >= 120 && v <= 640) {
                detected_dpi = v;
                break;
              }
            } catch (...) {}
          }
        }
        if (detected_dpi > 0) break;
      }
      if (detected_dpi > 0) {
        env("SAILDROID_DISPLAY_DENSITY", std::to_string(detected_dpi));
      }
    }
  }
  const char *custom_wl = getenv("SAILDROID_WAYLAND_DISPLAY");
  if (custom_wl && *custom_wl) {
    env("WAYLAND_DISPLAY", custom_wl);
  } else {
    const char *proj = getenv("SAILDROID_PROJECTION");
    const char *existing_wl = getenv("WAYLAND_DISPLAY");
    if (proj && !strcmp(proj, "1") && existing_wl && *existing_wl) {
      env("WAYLAND_DISPLAY", existing_wl);
    } else {
      env("WAYLAND_DISPLAY", "../../display/wayland-0");
    }
  }
}
static bool valid(const std::string &s) {
  return valid_package_ident(s);
}
static fs::path app_runtime_dir(const std::string &package) {
  fs::path dir = runtime_dir() / "apps" / package;
  fs::create_directories(dir);
  chmod(dir.c_str(), 0700);
  return dir;
}
static std::string ensure_flat_apk_link(const std::string &package,
                                        const std::string &apk_path) {
  if (package.empty() || package.rfind("org.saildroid.", 0) == 0)
    return apk_path;
  std::error_code ec;
  fs::path real_apk(apk_path);
  fs::path ver_dir = real_apk.parent_path();
  fs::path versions_dir = ver_dir.parent_path();
  if (real_apk.filename() != "base.apk" || versions_dir.filename() != "versions")
    return apk_path;
  fs::path app_dir = versions_dir.parent_path();
  if (app_dir.filename() != package)
    return apk_path;
  std::string rel_ver = "versions/" + ver_dir.filename().string();
  std::string want_apk_target = rel_ver + "/base.apk";
  std::string want_oat_target = rel_ver + "/oat";
  auto sync_link = [&](const fs::path &link_path, const std::string &target) -> bool {
    std::error_code lec;
    if (fs::is_symlink(link_path, lec) && !lec) {
      fs::path cur = fs::read_symlink(link_path, lec);
      if (!lec && cur.string() == target)
        return true;
    }
    fs::path tmp = link_path.string() + ".tmp." + std::to_string(getpid());
    fs::remove(tmp, lec);
    if (symlink(target.c_str(), tmp.c_str()) != 0)
      return false;
    if (rename(tmp.c_str(), link_path.c_str()) != 0) {
      fs::remove(tmp, lec);
      return false;
    }
    return true;
  };
  if (fs::is_directory(ver_dir / "oat", ec) && !ec) {
    (void)sync_link(app_dir / "oat", want_oat_target);
  }
  fs::path flat_apk = app_dir / "base.apk";
  if (sync_link(flat_apk, want_apk_target))
    return flat_apk.string();
  return apk_path;
}
static std::string prepare_app_jit_profile(const std::string &package) {
  try {
    fs::path prof_dir = fs::path("/home/art/data/cur_profile") / package;
    fs::create_directories(prof_dir);
    chmod(prof_dir.c_str(), 0700);
    fs::path prof_file = prof_dir / "primary.prof";
    int pfd = open(prof_file.c_str(),
                   O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (pfd >= 0) {
      close(pfd);
      return prof_file.string();
    }
  } catch (...) {
  }
  return {};
}
// A zygote can predate an install or still hold an old bind after reinstall.
static fs::path app_data_view(const std::string &package, const fs::path &backing) {
  fs::path android = fs::path("/data/user/0") / package;
  if (backing == fs::path("/home/art/apps") / package / "data" &&
      sd_same_app_data(backing.c_str(), android.c_str()))
    return android;
  return backing;
}

static bool sd_same_regular_file(const char *backing, const char *view) {
  struct stat src{}, dst{};
  return !stat(backing, &src) && S_ISREG(src.st_mode) &&
         !lstat(view, &dst) && S_ISREG(dst.st_mode) &&
         src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
}

static std::string app_apk_view(const std::string &package,
                                const std::string &real_apk) {
  std::string flat = ensure_flat_apk_link(package, real_apk);
  if (package.empty() || package.rfind("org.saildroid.", 0) == 0)
    return flat;
  fs::path android = fs::path("/data/app") / (package + "-1") / "base.apk";
  if (sd_same_regular_file(real_apk.c_str(), android.c_str()))
    return android.string();
  return flat;
}

static std::string app_native_view(const std::string &package,
                                   const std::string &real_native) {
  if (package.empty() || package.rfind("org.saildroid.", 0) == 0)
    return real_native;
  fs::path android = fs::path("/data/app") / (package + "-1") / "lib/arm64";
  if (sd_same_app_data(real_native.c_str(), android.c_str()))
    return android.string();
  return real_native;
}

static std::string app_split_apks_view(const std::string &package,
                                       const Json &splits) {
  if (!splits.is_array() || splits.empty())
    return {};
  std::string out;
  for (const auto &item : splits) {
    if (!item.is_string())
      continue;
    std::string sp = item.get<std::string>();
    if (sp.empty())
      continue;
    if (!package.empty() && package.rfind("org.saildroid.", 0) != 0) {
      fs::path fname = fs::path(sp).filename();
      if (!fname.empty()) {
        fs::path android = fs::path("/data/app") / (package + "-1") / fname;
        if (sd_same_regular_file(sp.c_str(), android.c_str()))
          sp = android.string();
      }
    }
    if (!out.empty())
      out += ':';
    out += sp;
  }
  return out;
}

static Json app_record(const std::string &name) {
  if (!valid(name) || name == "android" || name.rfind("org.saildroid.", 0) == 0)
    throw std::runtime_error("Invalid installed application");
  fs::path app = "/home/art/apps/" + name;
  if (fs::is_symlink(app) ||
      fs::canonical(app).parent_path() != fs::canonical("/home/art/apps"))
    throw std::runtime_error("Application directory escaped");
  std::string raw_record = read_text(app / "record.json");
  Json r = Json::parse(raw_record);
  r["_record_sha256"] = sha(raw_record);
  if (r.at("package") != name)
    throw std::runtime_error("Application record differs");
  fs::path canon_app = fs::canonical(app);
  for (auto key : {"apk", "native", "icon", "data"}) {
    auto p = fs::canonical(r.at(key).get<std::string>());
    auto relative = p.lexically_relative(canon_app);
    if (relative.empty() || *relative.begin() == "..")
      throw std::runtime_error("Application path escaped");
  }
  if (r.contains("splitApks") && r.at("splitApks").is_array()) {
    const auto &splits = r.at("splitApks");
    if (r.contains("splitNames") && (!r.at("splitNames").is_array() ||
                                     r.at("splitNames").size() != splits.size()))
      throw std::runtime_error("Application splitNames mismatch");
    for (const auto &item : splits) {
      if (!item.is_string())
        throw std::runtime_error("Invalid split APK path");
      auto p = fs::canonical(item.get<std::string>());
      if (!fs::is_regular_file(p))
        throw std::runtime_error("Split APK is not a regular file");
      auto relative = p.lexically_relative(canon_app);
      if (relative.empty() || *relative.begin() == "..")
        throw std::runtime_error("Split APK path escaped");
    }
  }
  return r;
}
static std::string join_json_string_array(const Json &arr) {
  if (!arr.is_array()) return {};
  std::string out;
  for (const auto &item : arr) {
    if (!item.is_string()) continue;
    std::string s = item.get<std::string>();
    if (s.empty()) continue;
    if (!out.empty()) out.push_back(':');
    out += s;
  }
  return out;
}
static void connect_manager(const fs::path &root) {
  GError *e = nullptr;
  bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &e);
  if (!bus)
    throw std::runtime_error(e ? e->message : "No session bus");
  auto ping = [&]() {
    GError *error = nullptr;
    auto v = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", BUS),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &error);
    gboolean present = false;
    if (v) {
      g_variant_get(v, "(b)", &present);
      g_variant_unref(v);
    }
    g_clear_error(&error);
    return present;
  };
  if (ping()) {
    sd_label_host_workers();
    return;
  }
  int guard = open((runtime_dir() / "host-manager.lock").c_str(),
                   O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (guard < 0 || flock(guard, LOCK_EX))
    throw std::runtime_error("Manager startup lock unavailable");
  if (!ping()) {
    bool dbus_activated = false;
    std::error_code root_ec;
    fs::path stable_canon = fs::canonical(kStableRoot, root_ec);
    if (!root_ec && stable_canon == fs::canonical(root, root_ec) && !root_ec) {
      GError *act_err = nullptr;
      GVariant *act_res = g_dbus_connection_call_sync(
          bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
          "org.freedesktop.DBus", "StartServiceByName",
          g_variant_new("(su)", BUS, (guint32)0), G_VARIANT_TYPE("(u)"),
          G_DBUS_CALL_FLAGS_NONE, 4000, nullptr, &act_err);
      if (act_res) {
        guint32 code = 0;
        g_variant_get(act_res, "(u)", &code);
        g_variant_unref(act_res);
        dbus_activated = (code == 1 || code == 2);
      }
      g_clear_error(&act_err);
    }
    if (!dbus_activated) {
      std::string exe = (root / "libexec/saildroid-app").string();
      char *av[] = {exe.data(), (char *)"--session", nullptr};
      if (!g_spawn_async(nullptr, av, nullptr,
                         (GSpawnFlags)(G_SPAWN_STDOUT_TO_DEV_NULL |
                                       G_SPAWN_STDERR_TO_DEV_NULL),
                         [](gpointer) { if (setsid() < 0) _exit(127); },
                         nullptr, nullptr, &e)) {
        close(guard);
        throw std::runtime_error(e ? e->message : "Cannot start manager");
      }
    }
  }
  bool ready = false;
  for (int i = 0; i < 100; i++) {
    if (ping()) {
      try {
        auto v = call(bus, "GetState", g_variant_new("(s)", ""), nullptr, 500);
        g_variant_unref(v);
        ready = true;
        break;
      } catch (...) {
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  flock(guard, LOCK_UN);
  close(guard);
  if (!ready)
    throw std::runtime_error("Native manager did not become ready");
  sd_label_host_workers();
}
static void preload_hybris_platform_backends() {
  if (access("/usr/libexec/droid-hybris", F_OK) != 0)
    return;
  std::string plat = "wayland";
  if (const char *env_plat = getenv("EGL_PLATFORM")) {
    std::string candidate(env_plat);
    if (!candidate.empty() && candidate.find('/') == std::string::npos &&
        candidate.find("..") == std::string::npos)
      plat = std::move(candidate);
  }
  // Eagerly resolve libhybris graphics backends before any app thread or app
  // native library loads so GOT/RELRO pages cannot be flipped to PROT_READ
  // mid-dlopen (e.g. by in-process scanners issuing raw syscalls). Handles stay
  // intentionally resident and CoW-shared across zygote-forked children.
  // Load libwayland-client.so.0 first so its wl_*_interface tables relocate
  // against itself rather than libwayland-server.so.0 (which appears earlier
  // in eglplatform_wayland.so's DT_NEEDED list).
  for (const char *soname : {"libwayland-client.so.0", "libEGL.so.1",
                             "libGLESv2.so.2", "libwayland-egl.so.1",
                             "libvulkan.so.1"}) {
    (void)dlopen(soname, RTLD_NOW | RTLD_LOCAL);
  }
  const std::string plugins[] = {"eglplatform_" + plat + ".so",
                                 "vulkanplatform_" + plat + ".so"};
  for (const char *dir : {"/usr/lib64/libhybris", "/usr/lib/libhybris"}) {
    for (const auto &plugin : plugins) {
      std::string path = std::string(dir) + "/" + plugin;
      if (access(path.c_str(), R_OK) == 0)
        (void)dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
  }
  (void)dlerror();
}
static void verify_native_preload_owners(const fs::path &root) {
  if (fs::exists(root / "lib/libsdstrictmath-fdlibm.so")) {
    Dl_info owner{};
    void *entry = dlsym(RTLD_DEFAULT, "ieee_exp");
    if (!entry || !dladdr(entry, &owner) || !owner.dli_fname ||
        fs::canonical(owner.dli_fname) != root / "lib/libsdstrictmath-fdlibm.so")
      throw std::runtime_error("StrictMath native implementation owner differs");
    std::cerr << "SDHOST=native_math|backend=fdlibm|byte_order=little"
                 "|owner=component-private|host_libc_math=unchanged\n";
  }
  if (fs::exists(root / "lib/libsdcharacter-icu63.so")) {
    Dl_info owner{}, icu_owner{};
    void *entry = dlsym(RTLD_DEFAULT, "_Z21Character_getTypeImplP7_JNIEnvP7_jclassi");
    void *version_entry = dlsym(RTLD_DEFAULT, "u_getVersion_63");
    void *unicode_entry = dlsym(RTLD_DEFAULT, "u_getUnicodeVersion_63");
    if (!entry || !dladdr(entry, &owner) || !owner.dli_fname ||
        fs::canonical(owner.dli_fname) != root / "lib/libsdcharacter-icu63.so" ||
        !version_entry || !unicode_entry || !dladdr(version_entry, &icu_owner) ||
        !icu_owner.dli_fname ||
        fs::canonical(icu_owner.dli_fname) != root / "lib/libicuuc.so.63")
      throw std::runtime_error("Character native implementation owner differs");
    unsigned char version[4]{}, unicode[4]{};
    reinterpret_cast<void (*)(unsigned char *)>(version_entry)(version);
    reinterpret_cast<void (*)(unsigned char *)>(unicode_entry)(unicode);
    if (version[0] != 63 || version[1] != 2 || unicode[0] != 11 || unicode[1] != 0)
      throw std::runtime_error("Character native Unicode data version differs");
    std::cerr << "SDHOST=native_character|backend=icu63|owner=component-private"
              << "|unicode=" << unsigned(unicode[0]) << '.' << unsigned(unicode[1])
              << "|jni_registration=original\n";
  }
}
static void apply_app_sandbox(const fs::path &root, const Json &manifest,
                              const std::string &package,
                              const fs::path &data_dir) {
  if (chdir("/") != 0)
    throw std::runtime_error("Cannot establish Android application working directory");
  std::cerr << "SDHOST=app_working_directory|cwd=/|scope=application-process\n";
  unsetenv("SAILDROID_PM_PARTS");
  if (manifest.contains("private_commands")) {
    auto commands = manifest.at("private_commands");
    if (commands.at("schema") != "saildroid-private-commands-v1")
      throw std::runtime_error("Unsupported private application commands");
    trusted(root / "bin");
    const auto &listed = commands.at(std::string("commands"));
    if (!listed.is_array()) throw std::runtime_error("Invalid private command manifest");
    // Older component manifests only name Toybox. Validate any private
    // commands added by the sealed component overlay as well.
    for (const char *name : {"touch", "getprop", "pm"}) {
      const auto path = root / "bin" / name;
      bool required = false;
      for (const auto &entry : listed)
        if (entry.get<std::string>() == name) required = true;
      if (!required && !fs::exists(path)) continue;
      trusted(path);
      if (fs::canonical(path) != path || !fs::is_regular_file(path) || access(path.c_str(), X_OK))
        throw std::runtime_error("Invalid private application command");
    }
    env("PATH", (root / "bin").string() + ":/usr/bin:/bin:/system/bin");
    std::cerr << "SDHOST=app_commands|owner=component-private|scope=application-process\n";
  } else {
    env("PATH", "/usr/bin:/bin:/system/bin");
  }
  SdSandboxPolicyConfig cfg;
  collect_host_sandbox_extra_paths(cfg.extra_ro_paths, cfg.extra_rw_paths);
  std::string data_str = data_dir.string();
  std::string root_str = root.string();
  cfg.package_name = package.c_str();
  cfg.app_data_dir = data_str.c_str();
  cfg.runtime_root = root_str.c_str();
  cfg.exempt = (package == "org.saildroid.manager");
  if (!cfg.exempt) {
    const auto &kcaps = sd_kernel_caps();
    (void)sd_high_kernel_ns_sandbox_ready(kcaps.has_unpriv_userns,
                                          kcaps.has_binderfs);
  }
  auto configure_path_guard =
      reinterpret_cast<void (*)(const char *, const char *)>(
          dlsym(RTLD_DEFAULT, "sd_path_sandbox_configure"));
  if (configure_path_guard) {
    configure_path_guard(package.c_str(), data_str.c_str());
  }
  SdSeccompAllowRange inline_ranges[24];
  int trap_uname = 0;
  bool inline_active = false;
  bool sigsys_active = false;
  bool inline_out_of_proc = false;
  std::string host_exe_str = (root / "libexec/saildroid-host").string();
  const char *disable_inline = getenv("SAILDROID_DISABLE_INLINE_SYSCALL_TRAP");
  if (!cfg.exempt && !(disable_inline && disable_inline[0] == '1')) {
    auto prepare_inline = reinterpret_cast<int (*)(SdSeccompAllowRange *, size_t, int *)>(
        dlsym(RTLD_DEFAULT, "sd_prepare_seccomp_inline_trap"));
    auto start_sup = reinterpret_cast<int (*)(int)>(
        dlsym(RTLD_DEFAULT, "sd_start_seccomp_inline_supervisor"));
    auto spawn_sup = reinterpret_cast<int (*)(const char *, const char *, const char *, int *, pid_t *)>(
        dlsym(RTLD_DEFAULT, "sd_spawn_seccomp_inline_supervisor"));
    auto handoff_sup = reinterpret_cast<int (*)(int, pid_t, int)>(
        dlsym(RTLD_DEFAULT, "sd_handoff_seccomp_inline_supervisor"));
    if (prepare_inline && (start_sup || (spawn_sup && handoff_sup))) {
      int n = prepare_inline(inline_ranges, 24, &trap_uname);
      if (n > 0 || n == SD_INLINE_USE_SIGSYS) {
        cfg.inline_trap.install_sigsys = reinterpret_cast<int (*)(const sock_fprog *)>(
            dlsym(RTLD_DEFAULT, "sd_install_sigsys_inline_trap"));
        cfg.inline_trap.use_sigsys = n == SD_INLINE_USE_SIGSYS;
        cfg.inline_trap.sigsys_active = &sigsys_active;
        cfg.inline_trap.allow_ranges = inline_ranges;
        cfg.inline_trap.allow_range_count = n > 0 ? static_cast<size_t>(n) : 0;
        cfg.inline_trap.trap_uname = (trap_uname != 0);
        cfg.inline_supervisor_exe = host_exe_str.c_str();
        cfg.spawn_inline_supervisor = spawn_sup;
        cfg.handoff_inline_supervisor = handoff_sup;
        cfg.start_inline_supervisor = start_sup;
        cfg.inline_supervisor_active = &inline_active;
        cfg.inline_supervisor_out_of_proc = &inline_out_of_proc;
      }
    }
  }
  SdSandboxTier tier = sd_install_adaptive_filesystem_sandbox(cfg);
  if (tier == SdSandboxTier::None)
    throw std::runtime_error("Cannot enforce Android app hardlink restriction");
  const char *tier_name =
      cfg.exempt ? "exempt"
                 : (tier == SdSandboxTier::Tier1Landlock ? "tier1-landlock"
                                                         : "tier2-seccomp-path");
  std::cerr << "SDHOST=app_filesystem_policy|hardlinks=denied|errno=EACCES"
               "|existing_threads=synchronized|scope=application-process|tier="
            << tier_name << "|path_guard="
            << (configure_path_guard ? (cfg.exempt ? "exempt" : "configured")
                                     : "skipped")
            << "|inline_trap="
            << (sigsys_active ? "sigsys-trap" : inline_active ? (inline_out_of_proc ? "user-notif-proc" : "user-notif") : "none")
            << "|ranges=" << cfg.inline_trap.allow_range_count
            << "|trap_uname=" << (cfg.inline_trap.trap_uname ? 1 : 0)
            << '\n';
}
int sd_host_post_fork_setup(
    const fs::path &root, const std::vector<std::string> &req_args,
    std::vector<std::pair<std::string, std::string>> &java_props,
    bool &out_debuggable) {
  try {
    launch_mono_ms = monotonic_ms();
    bus = nullptr;
    registered = false;
    heavy_held.store(false, std::memory_order_relaxed);

    std::string package, service, activity, provider, receiver, process, owner, desktop;
    bool headless = false;
    fs::path requested_root;
    for (size_t i = 0; i < req_args.size(); ++i) {
      const std::string &a = req_args[i];
      auto value = [&]() -> const std::string & {
        if (++i >= req_args.size())
          throw std::runtime_error("Missing Zygote launch argument");
        return req_args[i];
      };
      if (a == "--package")
        package = value();
      else if (a == "--headless")
        headless = true;
      else if (a == "--service")
        service = value();
      else if (a == "--activity-process")
        activity = value();
      else if (a == "--provider-process")
        provider = value();
      else if (a == "--receiver-process")
        receiver = value();
      else if (a == "--process")
        process = value();
      else if (a == "--owner-launch")
        owner = value();
      else if (a == "--desktop-token")
        desktop = value();
      else if (a == "--component")
        requested_root = value();
      else
        throw std::runtime_error("Unsupported Zygote launch option: " + a);
    }
    if (!requested_root.empty() && fs::canonical(requested_root) != root)
      throw std::runtime_error("Component identity differs");
    if (package.empty())
      throw std::runtime_error("Missing package");
    is_fg_activity_subprocess = !activity.empty();

    const char *proj_env = getenv("SAILDROID_PROJECTION");
    const bool is_car_projection = (proj_env && !strcmp(proj_env, "1") && process.empty() && package.rfind("org.saildroid.", 0) != 0);
    instance =
        package +
        (is_car_projection ? ".car" : (process.empty() ? "" : ".service." + sha(process).substr(0, 16)));
    connect_manager(root);
    Json app = app_record(package);
    std::string id = "org.saildroid.app.p" + sha(package).substr(0, 20),
                launch = nonce(),
                role = (process.empty() && !headless) ? "activity" : "service";
    if (setsid() < 0 && getpgrp() != getpid())
      throw std::runtime_error("Cannot establish host process group");
    fs::path app_rt = app_runtime_dir(package);
    const char *wl_env = getenv("SAILDROID_WAYLAND_DISPLAY");
    std::string current_wl = (wl_env && *wl_env) ? std::string(wl_env) : std::string("../../display/wayland-0");
    Json record = {{"package", package},
                   {"role", role},
                   {"headless", headless},
                   {"service", service},
                   {"activity_component", activity},
                   {"provider_component", provider},
                   {"receiver_component", receiver},
                   {"process_name", process.empty() ? package : process},
                   {"launch_id", launch},
                   {"owner_launch_id", owner},
                   {"component", root.string()},
                   {"app_id", id},
                   {"wayland_display", current_wl},
                   {"socket", (app_rt /
                               ("window-" + launch.substr(0, 20) + ".sock"))
                                  .string()}};
    fs::path logdir = "/home/art/data/logs/" + package;
    fs::create_directories(logdir);
    chmod(logdir.c_str(), 0700);
    auto log = logdir / ("native-" + launch + ".log");
    record["log"] = log.string();
    if (app.contains("_record_sha256"))
      record["app_record_sha256"] = app.at("_record_sha256");

    auto v =
        call(bus, "RegisterHost",
             g_variant_new("(ss)", instance.c_str(), record.dump().c_str()));
    gboolean accepted;
    const char *text;
    g_variant_get(v, "(b&s)", &accepted, &text);
    Json result = Json::parse(text);
    g_variant_unref(v);
    if (!accepted) {
      if (role == "activity") {
        for (int i = 0; i < 100; i++) {
          try {
            if (result.value("headless", false)) {
              std::string rep = control(result, "event open_main");
              if (rep.rfind("delivered", 0) == 0) {
                std::cerr << "SDHOST=existing_request|kind=promote-headless|pid=" << result.at("pid") << "|same_host=true\n";
                return 1;
              }
            }
            auto activated = call(
                bus, "ActivateApplication",
                g_variant_new("(ss)", instance.c_str(),
                              result.at("launch_id").get<std::string>().c_str()));
            g_variant_unref(activated);
            return 1; // Duplicate activation handled cleanly.
          } catch (...) {
          }
          if (!alive(result))
            break;
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
      }
      return 1;
    }
    registered = true;
    struct stat prev_log_st{};
    bool have_prev_log = (fstat(STDERR_FILENO, &prev_log_st) == 0 &&
                          S_ISREG(prev_log_st.st_mode));
    int fd = open(log.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
      throw std::runtime_error("Cannot open host log");
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (have_prev_log) {
      if (DIR *fds = opendir("/proc/self/fd")) {
        int dir_fd = dirfd(fds);
        while (struct dirent *ent = readdir(fds)) {
          char *end = nullptr;
          long k = strtol(ent->d_name, &end, 10);
          if (!end || *end != '\0' || k <= 2 || k == dir_fd || k == fd)
            continue;
          struct stat kst{};
          if (fstat(static_cast<int>(k), &kst) == 0 &&
              kst.st_dev == prev_log_st.st_dev &&
              kst.st_ino == prev_log_st.st_ino) {
            int flags = fcntl(static_cast<int>(k), F_GETFD);
            if (dup2(fd, static_cast<int>(k)) >= 0 && flags >= 0 &&
                (flags & FD_CLOEXEC)) {
              fcntl(static_cast<int>(k), F_SETFD, flags);
            }
          }
        }
        closedir(fds);
      }
    }
    close(fd);
    std::cerr << "SDHOST=registered|pid=" << getpid()
              << "|start_ticks=" << start_ticks(getpid())
              << "|component=" << root << "|launch=" << launch
              << "|zygote=true\n";
    std::cerr << "SDHOST=phase|name=launch|mono_ms=" << launch_mono_ms
              << "|since_launch_ms=0\n";
    sd_host_phase("registered");
    verify_native_preload_owners(root);

    if (role == "activity" && package != "org.saildroid.manager" &&
        package != "org.saildroid.binder") {
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      int eff_api = saildroid::policy::resolve_app_api(package, pol, slots);
      if (eff_api == 33) {
        std::string slot_id = saildroid::policy::slot_id_for_api(eff_api);
        fs::path contd = root / "libexec/saildroid-containerd";
        if (fs::is_regular_file(contd)) {
          std::cerr << "SDHOST=slot_route|package=" << package
                    << "|api=" << eff_api << "|slot=" << slot_id
                    << "|engine=aosp-container\n";
          std::string apk_path = app.value("apk", "");
          state("container-routed");
          // Single-active-slot enforcement: never silently fall back to API 28 when
          // a container slot is selected, preventing dual-runtime memory/state conflicts.
          execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(),
                "--launch", package.c_str(), "--apk", apk_path.c_str(),
                "--desktop-id", id.c_str(), nullptr);
          std::cerr << "SDHOST=slot_route_failed|slot=" << slot_id
                    << "|errno=" << errno << '\n';
          _exit(127);
        }
        std::cerr << "SDHOST=slot_route_missing_daemon|slot=" << slot_id << '\n';
        _exit(127);
      }
    }
    fs::path data = app.at("data").get<std::string>();
    if (fs::create_directories(data)) chmod(data.c_str(), 0700);
    for (auto child : {"cache", "files", "code_cache", "device-protected"}) {
      if (fs::create_directories(data / child)) chmod((data / child).c_str(), 0700);
    }
    sd_clear_loader_environment(root.c_str());
    for (auto key : {"SAILDROID_HEADLESS", "SAILDROID_STARTUP_ICON",
                     "SAILDROID_DESKTOP_ID"})
      unsetenv(key);
    env("SAILDROID_PACKAGE", package);
    data = app_data_view(package, data);
    env("SAILDROID_DATA_DIR", data);
    env("SAILDROID_CONTROL_SOCKET", record.at("socket"));
    env("SAILDROID_APP_LAUNCH_ID", process.empty() ? launch : owner);
    env("SAILDROID_HOST_INSTANCE", instance);
    env("SAILDROID_HOST_LAUNCH_ID", launch);
    if (role == "activity") {
      env("SAILDROID_DESKTOP_ID", id);
      if (app.contains("icon"))
        env("SAILDROID_STARTUP_ICON", app.at("icon"));
    } else {
      env("SAILDROID_HEADLESS", "1");
    }

    out_debuggable = app.value("debuggable", false);
    java_props.clear();
    java_props.emplace_back("saidroid.package", package);
    java_props.emplace_back(
        "saidroid.apk",
        app_apk_view(package, app.at("apk").get<std::string>()));
    if (app.contains("splitApks") && app.at("splitApks").is_array() && !app.at("splitApks").empty()) {
      std::string joined_apks = app_split_apks_view(package, app.at("splitApks"));
      if (!joined_apks.empty())
        java_props.emplace_back("saidroid.split.apks", joined_apks);
      if (app.contains("splitNames")) {
        std::string joined_names = join_json_string_array(app.at("splitNames"));
        if (!joined_names.empty())
          java_props.emplace_back("saidroid.split.names", joined_names);
      }
    }
    java_props.emplace_back("saidroid.native",
                            app_native_view(package, app.at("native").get<std::string>()));
    java_props.emplace_back("saidroid.data", data.string());
    java_props.emplace_back("saidroid.package.debuggable",
                            out_debuggable ? "true" : "false");
    std::string prof = prepare_app_jit_profile(package);
    if (!prof.empty())
      java_props.emplace_back("saidroid.profile", prof);
    if (headless) {
      java_props.emplace_back("saidroid.headless", "true");
    }
    if (!service.empty()) {
      java_props.emplace_back("saidroid.service", service);
      java_props.emplace_back("saidroid.process", process);
    }
    if (!activity.empty()) {
      java_props.emplace_back("saidroid.activity", activity);
      java_props.emplace_back("saidroid.process", process);
    }
    if (!provider.empty()) {
      java_props.emplace_back("saidroid.provider", provider);
      java_props.emplace_back("saidroid.process", process);
    }
    if (!receiver.empty()) {
      java_props.emplace_back("saidroid.receiver", receiver);
      java_props.emplace_back("saidroid.process", process);
    }

    Json manifest = read_json(root / "runtime.json");
    apply_app_sandbox(root, manifest, package, data);
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=zygote_child_failed|" << e.what() << '\n';
    return 125;
  }
}
extern "C" void sd_host_notify_exited() {
  if (registered && bus) {
    try {
      state("exited");
    } catch (...) {
    }
  }
}
static void print_limits() {
  rlimit l;
  getrlimit(RLIMIT_NICE, &l);
  std::cout << "{\"uid\":" << getuid() << ",\"nice_limit\":" << l.rlim_cur
            << ",\"effective_capabilities\":0,\"no_new_privs\":"
            << prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) << "}\n";
}
static std::vector<std::string> build_common_art_args(const fs::path &root,
                                                      const Json &manifest,
                                                      bool app_heap_policy,
                                                      size_t *hidden_api_slot,
                                                      const std::vector<std::string> &locale_options) {
  std::string boot, locations;
  for (auto &j : manifest.at("boot_jars")) {
    fs::path path = fs::canonical(root / j.get<std::string>());
    auto relative = path.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
      throw std::runtime_error("Boot entry escaped");
    trusted(path);
    if (!boot.empty())
      boot += ':';
    boot += path.string();
    if (!locations.empty())
      locations += ':';
    locations += std::string(kStableRoot) + "/" + j.get<std::string>();
  }
  auto hidden_api = manifest.value("hidden_api", Json::object());
  if (!hidden_api.empty()) {
    if (hidden_api.at("schema") != "saildroid-hiddenapi-v1" ||
        hidden_api.at("policy") != "enabled" ||
        !hidden_api.at("platform_runtime_boot").get<bool>())
      throw std::runtime_error("Unsupported platform hidden API policy");
    auto platform_runtime = fs::canonical(root / "lib/runtime.jar");
    trusted(platform_runtime);
    boot += ':' + platform_runtime.string();
    locations += std::string(":") + kStableRoot + "/lib/runtime.jar";
  }
  std::vector<std::string> args = {
      (root / "libexec/saildroid-app").string(),
      "-Xnoimage-dex2oat",
      "-Xbootclasspath:" + boot,
      "-Xbootclasspath-locations:" + locations,
      "-Djava.library.path=" + (root / "lib").string() + ":" +
          (root / "android-libs").string() + ":/home/art/lib",
      "-Dsaidroid.bridge.library=" + (root / "lib/libsdbridge.so").string(),
      "-Dsaidroid.window.library=" + (root / "lib/libsdwindow.so").string(),
      "-Dsaidroid.ime.library=" + (root / "lib/libsdmaliit.so").string(),
      "-Dsaidroid.native.runtime=" + (root / "android-libs").string(),
      // Background freeze (SIGSTOP / cgroup.freeze) pauses all app threads while
      // CLOCK_MONOTONIC continues advancing; extend ART's 10s monotonic watchdogs
      // to 7 days so thawing a frozen app never triggers false ThreadList
      // suspension SIGABRT or FinalizerWatchdogDaemon TimeoutException.
      "-XX:ThreadSuspendTimeout=604800000",
      "-XX:FinalizerTimeoutMs=604800000",
      // Host-built ART defaults kDefaultGenerateDebugInfo=true, which writes
      // /tmp/jit-<pid>.dump and /tmp/perf-<pid>.map for every JIT-compiled
      // method. Disable it for both app and helper/manager VMs.
      "-Xcompiler-option",
      "--no-generate-debug-info"};
  args.insert(args.end(), locale_options.begin(), locale_options.end());
  sd_append_art_locale(args);
  if (app_heap_policy) {
    SdArtHeapPolicy baseline{};
    if (manifest.contains("art_heap_policy")) {
      const auto &policy = manifest.at("art_heap_policy");
      if (policy.at("schema") != "saidroid-art-heap-policy-v1")
        throw std::runtime_error("Unsupported ART heap policy");
      baseline.initial_mb = policy.at("initial_mb").get<int>();
      baseline.min_free_mb = policy.at("min_free_mb").get<int>();
      baseline.max_free_mb = policy.at("max_free_mb").get<int>();
      if (policy.contains("max_mb"))
        baseline.max_mb = policy.at("max_mb").get<int>();
      baseline.target_utilization = policy.at("target_utilization").get<double>();
      baseline.source = "runtime-json";
    }
    if (baseline.initial_mb < 2 || baseline.initial_mb > 256 ||
        baseline.min_free_mb < 1 || baseline.max_free_mb < baseline.min_free_mb ||
        baseline.max_free_mb > 128 || baseline.max_mb < 128 ||
        baseline.max_mb > 2048 || baseline.max_mb < baseline.initial_mb ||
        baseline.target_utilization < 0.1 || baseline.target_utilization > 0.95)
      throw std::runtime_error("Unsupported ART heap policy values");
    SdMemInfo meminfo = sd_read_meminfo();
    SdArtHeapPolicy eff = sd_compute_art_heap_policy(meminfo, baseline, true);
    setenv("SAILDROID_EFFECTIVE_HEAP_MAX_MB", std::to_string(eff.max_mb).c_str(), 1);
    setenv("SAILDROID_EFFECTIVE_HEAP_GROWTH_MB",
           std::to_string(eff.growth_limit_mb).c_str(), 1);
    setenv("SAILDROID_EFFECTIVE_HEAP_START_MB",
           std::to_string(eff.initial_mb).c_str(), 1);
    setenv("SAILDROID_EFFECTIVE_LOW_RAM", eff.low_ram ? "true" : "false", 1);
    char utilization[32];
    snprintf(utilization, sizeof(utilization), "%.2f", eff.target_utilization);
    long ncpu = std::max(sysconf(_SC_NPROCESSORS_CONF),
                         sysconf(_SC_NPROCESSORS_ONLN));
    unsigned par_gc = (ncpu >= 6) ? 4u : (ncpu >= 4 ? 3u : 2u);
    unsigned conc_gc = (ncpu >= 6) ? 2u : 1u;
    args.push_back("-Xms" + std::to_string(eff.initial_mb) + "m");
    args.push_back("-Xmx" + std::to_string(eff.max_mb) + "m");
    args.push_back("-XX:HeapMinFree=" + std::to_string(eff.min_free_mb) + "m");
    args.push_back("-XX:HeapMaxFree=" + std::to_string(eff.max_free_mb) + "m");
    args.push_back(std::string("-XX:HeapTargetUtilization=") + utilization);
    args.push_back("-XX:ParallelGCThreads=" + std::to_string(par_gc));
    args.push_back("-XX:ConcGCThreads=" + std::to_string(conc_gc));
    args.push_back("-XX:FastClassNotFoundException=true");
    args.push_back("-Xjitthreshold:2000");
    args.push_back("-Xjitwarmupthreshold:1000");
    args.push_back(eff.ram_total_mb >= 6144 ? "-Xjitmaxsize:64m" : "-Xjitmaxsize:32m");
    args.push_back("-Xjitsaveprofilinginfo");
    std::cerr << "SDHOST=heap_policy|initial_mb=" << eff.initial_mb
              << "|min_free_mb=" << eff.min_free_mb
              << "|max_free_mb=" << eff.max_free_mb
              << "|max_mb=" << eff.max_mb
              << "|growth_mb=" << eff.growth_limit_mb
              << "|par_gc=" << par_gc
              << "|conc_gc=" << conc_gc
              << "|target=" << utilization
              << "|ram_mb=" << eff.ram_total_mb
              << "|swap_mb=" << eff.swap_total_mb
              << "|effective_mb=" << eff.effective_total_mb
              << "|source=" << eff.source << '\n';
  }
  if (manifest.contains("private_art_agent")) {
    auto art_library = fs::canonical(root / "lib/libart.so");
    trusted(art_library);
    args.push_back("-Dsaidroid.art.library=" + art_library.string());
  }
  if (hidden_api_slot)
    *hidden_api_slot = args.size();
  if (!hidden_api.empty())
    args.push_back("-Xhidden-api-policy:enabled");
  if (manifest.value("binder_device", Json()).is_string())
    args.push_back("-Dsaidroid.binder.driver=" +
                   manifest.at("binder_device").get<std::string>());
  return args;
}
int main(int argc, char **argv) {
  // The launcher stage records its start; the re-executed runtime stage
  // reports it so startup phases are relative to the user's launch.
  if (const char *launch = getenv("SAILDROID_LAUNCH_MONO_MS")) {
    char *end = nullptr;
    long long value = strtoll(launch, &end, 10);
    if (end && *end == '\0' && value > 0 && value <= monotonic_ms())
      launch_mono_ms = value;
    unsetenv("SAILDROID_LAUNCH_MONO_MS");
  }
  if (launch_mono_ms < 0)
    launch_mono_ms = monotonic_ms();
  try {
    if (argc == 4 && !strcmp(argv[1], "--codec-probe")) {
      // A fresh process, before ART, Binder, or any media threads exist.
      auto library = own_root() / "lib/libsdmediaplayer-host.so";
      trusted(library);
      void *media = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
      auto probe = media ? reinterpret_cast<void (*)(const char *, const char *)>(
          dlsym(media, "sd_codec_probe_child")) : nullptr;
      if (probe) probe(argv[2], argv[3]);
      _exit(126);
    }
    if (argc == 6 && std::string(argv[1]) == "--seccomp-supervisor") {
      pid_t target_pid = static_cast<pid_t>(strtol(argv[2], nullptr, 10));
      int sock_fd = static_cast<int>(strtol(argv[3], nullptr, 10));
      auto root = own_root();
      std::string compat_path = (root / "lib/libsdcompat.so").string();
      void *h = dlopen(compat_path.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (!h) _exit(126);
      auto run_sup = reinterpret_cast<int (*)(pid_t, int, const char *, const char *)>(
          dlsym(h, "sd_run_seccomp_supervisor_process"));
      if (!run_sup) _exit(126);
      _exit(run_sup(target_pid, sock_fd, argv[4], argv[5]));
    }
    permissions();
    if (argc == 2 && std::string(argv[1]) == "--print-limits") {
      print_limits();
      return 0;
    }
    if (argc >= 3 && std::string(argv[1]) == "--aot-idle") {
      int idx = (std::string(argv[2]) == "--") ? 3 : 2;
      if (idx >= argc)
        throw std::runtime_error("Missing command for --aot-idle");
      auto root = own_root();
      std::error_code ec;
      fs::path expected = fs::canonical(root / "compiler/bin/dex2oat", ec);
      fs::path requested = fs::canonical(fs::path(argv[idx]), ec);
      if (ec || expected.empty() || requested != expected)
        throw std::runtime_error("AOT idle only allows built-in dex2oat");
      struct rlimit zero_nice = {0, 0};
      (void)setrlimit(RLIMIT_NICE, &zero_nice);
      sd_sched_apply_tier(0, TIER_AOT_IDLE, false);
      execv(expected.c_str(), &argv[idx]);
      throw std::runtime_error("AOT idle exec failed");
    }
    auto root = own_root();
    std::string package, service, activity, provider, receiver, process, action, owner, install, desktop, instrumentation;
    bool manager = false, broker = false, runtime = false, session = false, zygote = false, headless = false;
    fs::path requested_root;
    std::vector<std::string> locale_options;
    for (int i = 1; i < argc; i++) {
      std::string a = argv[i];
      auto value = [&]() {
        if (++i >= argc)
          throw std::runtime_error("Missing argument");
        return std::string(argv[i]);
      };
      if (a == "--package")
        package = value();
      else if (sd_locale_option(a))
        locale_options.push_back(a);
      else if (a == "--instrument-request")
        instrumentation = value();
      else if (a == "--manager")
        manager = true;
      else if (a == "--broker")
        broker = true;
      else if (a == "--zygote")
        zygote = true;
      else if (a == "--headless")
        headless = true;
      else if (a == "--service")
        service = value();
      else if (a == "--activity-process")
        activity = value();
      else if (a == "--provider-process")
        provider = value();
      else if (a == "--receiver-process")
        receiver = value();
      else if (a == "--process")
        process = value();
      else if (a == "--owner-launch")
        owner = value();
      else if (a == "--desktop-token")
        desktop = value();
      else if (a == "--component")
        requested_root = value();
      else if (a == "--install")
        install = value();
      else if (a == "--runtime")
        runtime = true;
      else if (a == "--session")
        session = true;
      else if (a == "--status" || a == "--is-running" || a == "--close" ||
               a == "--dump-threads")
        action = a;
      else if (a == "--debug-log")
        env("SAILDROID_ANDROID_LOG_STDERR", "1");
      else if (a == "--projection") {
        env("SAILDROID_PROJECTION", "1");
        env("SAILDROID_USE_ZYGOTE", "0");
      } else if (a == "--wayland-display") {
        std::string wd = value();
        env("SAILDROID_WAYLAND_DISPLAY", wd);
        env("SAILDROID_PROJECTION", "1");
        env("SAILDROID_USE_ZYGOTE", "0");
      } else if (a == "--display-size" || a == "--resolution") {
        std::string sz = value();
        auto x = sz.find('x');
        if (x == std::string::npos) x = sz.find('X');
        if (x == std::string::npos || x == 0 || x + 1 >= sz.size())
          throw std::runtime_error("Invalid " + a + ", expected WxH: " + sz);
        int w = std::stoi(sz.substr(0, x));
        int h = std::stoi(sz.substr(x + 1));
        if (w < 240 || w > 4096 || h < 240 || h > 4096)
          throw std::runtime_error("Display dimensions out of range [240..4096]: " + sz);
        env("SAILDROID_DISPLAY_WIDTH", std::to_string(w));
        env("SAILDROID_DISPLAY_HEIGHT", std::to_string(h));
      } else if (a == "--display-density" || a == "--dpi") {
        std::string raw_dpi = value();
        int dpi = std::stoi(raw_dpi);
        if (dpi < 120 || dpi > 640)
          throw std::runtime_error("Display density out of range [120..640]: " + raw_dpi);
        env("SAILDROID_DISPLAY_DENSITY", std::to_string(dpi));
      } else if (a == "--timing") {
        env("SAILDROID_FRAME_TIMING", "1");
      } else if (a == "--opt-in-ns-sandbox") {
        env("SAILDROID_OPT_IN_NS_SANDBOX", "1");
      } else if (a.empty() || a[0] != '-') {
        if (!install.empty())
          throw std::runtime_error("Only one APK source is accepted");
        install = a;
      } else
        throw std::runtime_error("Unknown host option: " + a);
    }
    is_fg_activity_subprocess = !activity.empty();
    if (session) {
      sd_clear_loader_environment(root.c_str());
      int fd =
          open((runtime_dir() / "host-manager.log").c_str(),
               O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0)
        throw std::runtime_error("Cannot open manager log");
      dup2(fd, 1);
      dup2(fd, 2);
      close(fd);
      return sd_manager_main(root);
    }
    if (zygote) {
      if (!runtime && runtime_preload_ready(root)) {
        environment(root);
        runtime = true;
      }
      if (!runtime) {
        environment(root);
        std::string host_exe = (root / "libexec/saildroid-host").string();
        char *raw[] = {host_exe.data(), (char *)"--zygote", (char *)"--runtime",
                       nullptr};
        execv(raw[0], raw);
        throw std::runtime_error("Zygote environment exec failed");
      }
      signal(SIGPIPE, SIG_IGN);
      signal(SIGCHLD, SIG_IGN);
      sigset_t art_sigset;
      sigemptyset(&art_sigset);
      sigaddset(&art_sigset, SIGQUIT);
      sigaddset(&art_sigset, SIGUSR1);
      pthread_sigmask(SIG_BLOCK, &art_sigset, nullptr);
      int zlog = open((runtime_dir() / "zygote.log").c_str(),
                      O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                      0600);
      if (zlog >= 0) {
        dup2(zlog, STDOUT_FILENO);
        dup2(zlog, STDERR_FILENO);
        close(zlog);
      }
      Json manifest = read_json(root / "runtime.json");
      std::vector<std::string> args =
          build_common_art_args(root, manifest, true, nullptr, locale_options);
      args.push_back("-Xzygote");
      args.push_back("-cp");
      args.push_back((root / "lib/runtime.jar").string());
      args.push_back("SdRuntime");
      std::vector<char *> raw;
      for (auto &s : args)
        raw.push_back(s.data());
      raw.push_back(nullptr);
      sd_clear_loader_environment(root.c_str());
      preload_hybris_platform_backends();
      return sd_zygote_main(root, static_cast<int>(args.size()), raw.data());
    }
    if (requested_root.empty())
      requested_root = root;
    if (fs::canonical(requested_root) != root)
      throw std::runtime_error("Component identity differs");
    if ((!package.empty()) + (int)manager + (int)broker != 1)
      throw std::runtime_error("Select one host role");
    if (manager)
      package = "org.saildroid.manager";
    if (broker)
      package = "org.saildroid.binder";
    if (!instrumentation.empty() && (manager || broker || !service.empty() || !activity.empty() || !provider.empty() || !receiver.empty() || !install.empty()))
      throw std::runtime_error("Instrumentation requires its own application host");
    if (!desktop.empty() && (desktop != package || !service.empty() || !activity.empty() || !provider.empty() || !receiver.empty() || broker))
      throw std::runtime_error("Desktop identity differs");
    if (!install.empty() && !manager)
      throw std::runtime_error("Only installer accepts APKs");
    if (!service.empty() && (!valid_component(service) || process.empty() ||
                             (owner.empty() && !headless && action.empty())))
      throw std::runtime_error("Service ownership required");
    if (!activity.empty() && (!valid_component(activity) || !service.empty() || process.empty() ||
                              (owner.empty() && action.empty())))
      throw std::runtime_error("Activity process ownership required");
    if (!install.empty()) {
      std::string source = install;
      if (source.rfind("file:", 0) == 0) {
        GError *error = nullptr;
        gchar *host = nullptr;
        gchar *path = g_filename_from_uri(source.c_str(), &host, &error);
        if (!path || (host && *host && strcmp(host, "localhost"))) {
          g_free(host);
          g_free(path);
          g_clear_error(&error);
          throw std::runtime_error("Select a local APK file");
        }
        source = path;
        g_free(host);
        g_free(path);
      } else if (source.find("://") != source.npos)
        throw std::runtime_error("Select a local APK file");
      fs::path path = fs::canonical(source);
      if (!fs::is_regular_file(path) && !fs::is_directory(path))
        throw std::runtime_error("APK source is not a regular file or split directory");
      install = path.string();
      if (install.size() > 16000)
        throw std::runtime_error("APK source is too long");
    }
    if (!provider.empty() && (!valid_component(provider) || !service.empty() || !activity.empty() || process.empty() ||
                              (owner.empty() && !headless && action.empty())))
      throw std::runtime_error("Provider process ownership required");
    if (!receiver.empty() && (!valid_component(receiver) || !service.empty() || !activity.empty() || !provider.empty() || process.empty() ||
                              (owner.empty() && !headless && action.empty())))
      throw std::runtime_error("Receiver process ownership required");
    const char *proj_env = getenv("SAILDROID_PROJECTION");
    const bool is_car_projection = (proj_env && !strcmp(proj_env, "1") && process.empty() && package.rfind("org.saildroid.", 0) != 0);
    instance =
        package +
        (is_car_projection ? ".car" : (process.empty() ? "" : ".service." + sha(process).substr(0, 16)));
    if (broker && action.empty()) {
      connect_manager(root);
      fs::path broker_exe = root / "libexec/saildroid-binder-broker";
      trusted(broker_exe);
      Json manifest = read_json(root / "runtime.json");
      std::string binder_dev = "/home/art/runtime/binder/binder";
      if (manifest.value("binder_device", Json()).is_string())
        binder_dev = manifest.at("binder_device").get<std::string>();
      std::string id = "org.saildroid.app.p" + sha(package).substr(0, 20),
                  launch = nonce();
      if (setsid() < 0 && getpgrp() != getpid())
        throw std::runtime_error("Cannot establish host process group");
      fs::path app_rt = app_runtime_dir(package);
      Json record = {{"package", package},
                     {"role", "broker"},
                     {"service", ""},
                     {"activity_component", ""},
                     {"provider_component", ""},
                     {"receiver_component", ""},
                     {"process_name", package},
                     {"launch_id", launch},
                     {"owner_launch_id", ""},
                     {"component", root.string()},
                     {"app_id", id},
                     {"socket", (app_rt /
                                 ("window-" + launch.substr(0, 20) + ".sock"))
                                    .string()},
                     {"ready_file",
                      (app_rt /
                       ("registry-ready-" + launch.substr(0, 20)))
                          .string()}};
      fs::path logdir = "/home/art/data/logs/" + package;
      fs::create_directories(logdir);
      chmod(logdir.c_str(), 0700);
      auto log = logdir / ("native-" + launch + ".log");
      record["log"] = log.string();
      auto v =
          call(bus, "RegisterHost",
               g_variant_new("(ss)", instance.c_str(), record.dump().c_str()));
      gboolean accepted;
      const char *text;
      g_variant_get(v, "(b&s)", &accepted, &text);
      g_variant_unref(v);
      if (!accepted)
        return 0;
      registered = true;
      int fd = open(log.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
      if (fd < 0)
        throw std::runtime_error("Cannot open host log");
      dup2(fd, STDOUT_FILENO);
      dup2(fd, STDERR_FILENO);
      close(fd);
      std::cerr << "SDHOST=registered|pid=" << getpid()
                << "|start_ticks=" << start_ticks(getpid())
                << "|component=" << root << "|launch=" << launch << '\n';
      std::cerr << "SDHOST=phase|name=launch|mono_ms=" << launch_mono_ms
                << "|since_launch_ms=0\n";
      sd_host_phase("registered");
      state("art-running");
      std::cerr << "SDHOST=lifecycle_ready|pid=" << getpid()
                << "|key=" << instance << '\n';
      std::cerr.flush();
      fflush(stdout);
      fflush(stderr);
      if (DIR *dir = opendir("/proc/self/fd")) {
        int dir_fd = dirfd(dir);
        while (struct dirent *ent = readdir(dir)) {
          char *end = nullptr;
          long f = strtol(ent->d_name, &end, 10);
          if (end && *end == '\0' && f > 2 && f != dir_fd)
            close(static_cast<int>(f));
        }
        closedir(dir);
      }
      sd_clear_loader_environment(root.c_str());
      env("SAILDROID_CONTROL_SOCKET", record.at("socket"));
      env("SAILDROID_READY_FILE", record.at("ready_file"));
      env("SAILDROID_BINDER_DEVICE", binder_dev);
      std::string argv0 = "org.saildroid.binder";
      char *raw[] = {argv0.data(), nullptr};
      execv(broker_exe.c_str(), raw);
      fprintf(stderr, "SDHOST=broker_exec_failed|errno=%d\n", errno);
      _exit(125);
    }
    // Fast-path direct handoff for high-API container slot (API 33):
    // bypass API 28 LD_PRELOAD re-exec, HostManager1/Zygote spawn, and libhybris
    // dlopen completely (~200ms faster tap launch, zero ~150 MB API 28 Zygote RAM).
    if (!runtime && !manager && !broker && !session && !zygote && action.empty() &&
        process.empty() && !headless && instrumentation.empty() && !package.empty() &&
        package != "org.saildroid.manager" && package != "org.saildroid.binder") {
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      int eff_api = saildroid::policy::resolve_app_api(package, pol, slots);
      if (eff_api == 33) {
        std::string slot_id = saildroid::policy::slot_id_for_api(eff_api);
        fs::path contd = root / "libexec/saildroid-containerd";
        if (fs::is_regular_file(contd)) {
          Json app = app_record(package);
          std::string id = "org.saildroid.app.p" + sha(package).substr(0, 20);
          std::string apk_path = app.value("apk", "");
          bool from_launcher =
              !desktop.empty() && !isatty(STDIN_FILENO) && getenv("SSH_CONNECTION") == nullptr;
          if (from_launcher) {
            execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(),
                  "--launch", package.c_str(), "--apk", apk_path.c_str(),
                  "--desktop-id", id.c_str(), "--from-launcher", nullptr);
          } else {
            execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(),
                  "--launch", package.c_str(), "--apk", apk_path.c_str(),
                  "--desktop-id", id.c_str(), nullptr);
          }
          _exit(127);
        }
        _exit(127);
      }
    }
    if (!runtime && action.empty()) {
      if (runtime_preload_ready(root)) {
        environment(root);
        runtime = true;
      } else {
        environment(root);
        std::vector<std::string> args;
        args.emplace_back((root / "libexec/saildroid-host").string());
        for (int i = 1; i < argc; i++)
          args.emplace_back(argv[i]);
        args.emplace_back("--runtime");
        std::vector<char *> raw;
        for (auto &s : args)
          raw.push_back(s.data());
        raw.push_back(nullptr);
        env("SAILDROID_LAUNCH_MONO_MS", std::to_string(launch_mono_ms));
        execv(raw[0], raw.data());
        throw std::runtime_error("Host environment exec failed");
      }
    }
    if (runtime && action.empty() && !broker && !session) {
      signal(SIGPIPE, SIG_IGN);
      sigset_t art_sigset;
      sigemptyset(&art_sigset);
      sigaddset(&art_sigset, SIGQUIT);
      sigaddset(&art_sigset, SIGUSR1);
      pthread_sigmask(SIG_BLOCK, &art_sigset, nullptr);
    }
    connect_manager(root);
    if (!action.empty()) {
      auto v = call(bus, "GetState", g_variant_new("(s)", instance.c_str()));
      const char *t;
      g_variant_get(v, "(&s)", &t);
      Json r = Json::parse(t);
      g_variant_unref(v);
      bool live = alive(r);
      if (action == "--is-running")
        return live ? 0 : 1;
      if (action == "--status") {
        r["running"] = live;
        std::cout << r.dump() << '\n';
        return 0;
      }
      if (!live)
        return 0;
      if (action == "--dump-threads") {
        try {
          auto tv = call(bus, "Thaw", g_variant_new("(s)", instance.c_str()));
          g_variant_unref(tv);
        } catch (...) {
        }
        signal_owned(r, SIGCONT);
        std::cout << control(r, "dump") << '\n';
        return 0;
      }
      v = call(bus, "Close",
               g_variant_new("(ss)", instance.c_str(),
                             r.at("launch_id").get<std::string>().c_str()));
      g_variant_unref(v);
      for (int i = 0; i < 160 && alive(r); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      if (alive(r)) {
        signal_owned(r, SIGCONT);
        signal_owned(r, SIGTERM);
        for (int i = 0; i < 60 && alive(r); i++)
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (alive(r))
        throw std::runtime_error("Host did not close");
      return 0;
    }
    Json app =
        (manager || broker)
            ? Json{{"package", package},
                   {"apk", (root / "share/manager.apk").string()},
                   {"native", (root / "empty-libs").string()},
                   {"icon", (root / "share/icons/saildroid.png").string()},
                   {"data", broker ? "/home/art/data/binder"
                                   : "/home/art/data/manager"}}
            : app_record(package);
    std::string id = "org.saildroid.app.p" + sha(package).substr(0, 20),
                launch = nonce(),
                role = broker                          ? "broker"
                       : (process.empty() && !headless) ? "activity"
                                                        : "service";
    if (setsid() < 0 && getpgrp() != getpid())
      throw std::runtime_error("Cannot establish host process group");
    fs::path app_rt = app_runtime_dir(package);
    const char *wl_env = getenv("SAILDROID_WAYLAND_DISPLAY");
    std::string current_wl = (wl_env && *wl_env) ? std::string(wl_env) : std::string("../../display/wayland-0");
    Json record = {{"package", package},
                   {"role", role},
                   {"headless", headless},
                   {"service", service},
                   {"activity_component", activity},
                   {"provider_component", provider},
                   {"receiver_component", receiver},
                   {"process_name", process.empty() ? package : process},
                   {"launch_id", launch},
                   {"owner_launch_id", owner},
                   {"component", root.string()},
                   {"app_id", id},
                   {"wayland_display", current_wl},
                   {"socket", (app_rt /
                               ("window-" + launch.substr(0, 20) + ".sock"))
                                  .string()}};
    fs::path logdir = "/home/art/data/logs/" + package;
    fs::create_directories(logdir);
    chmod(logdir.c_str(), 0700);
    auto log = logdir / ("native-" + launch + ".log");
    record["log"] = log.string();
    if (app.contains("_record_sha256"))
      record["app_record_sha256"] = app.at("_record_sha256");
    if (broker)
      record["ready_file"] =
          (app_rt / ("registry-ready-" + launch.substr(0, 20))).string();
    auto v =
        call(bus, "RegisterHost",
             g_variant_new("(ss)", instance.c_str(), record.dump().c_str()));
    gboolean accepted;
    const char *text;
    g_variant_get(v, "(b&s)", &accepted, &text);
    Json result = Json::parse(text);
    g_variant_unref(v);
    if (!accepted) {
      if (role == "activity") {
        std::string request = "activate";
        if (!install.empty()) {
          GError *error = nullptr;
          gchar *uri = g_filename_to_uri(install.c_str(), nullptr, &error);
          if (!uri) {
            std::string reason =
                error ? error->message : "Cannot encode local APK URI";
            g_clear_error(&error);
            throw std::runtime_error(reason);
          }
          request = "open " + std::string(uri);
          g_free(uri);
          if (request.size() > 16380)
            throw std::runtime_error("APK request is too long");
        }
        for (int i = 0; i < (install.empty() ? 100 : 800); i++) {
          try {
            if(install.empty()){
              if (result.value("headless", false)) {
                std::string rep = control(result, "event open_main");
                if (rep.rfind("delivered", 0) == 0) {
                  std::cerr << "SDHOST=existing_request|kind=promote-headless|pid=" << result.at("pid") << "|same_host=true\n";
                  return 0;
                }
              } else {
                auto activated=call(bus,"ActivateApplication",g_variant_new("(ss)",instance.c_str(),result.at("launch_id").get<std::string>().c_str()));
                g_variant_unref(activated);
                std::cerr << "SDHOST=existing_request|kind=activate-family|pid=" << result.at("pid") << "|same_host=true\n";
                return 0;
              }
            }
            if (control(result, request) == "requested\n") {
              try {
                auto activated = call(bus, "ActivateApplication",
                                      g_variant_new("(ss)", instance.c_str(),
                                                    result.at("launch_id").get<std::string>().c_str()));
                g_variant_unref(activated);
              } catch (...) {
              }
              std::cerr << "SDHOST=existing_request|kind="
                        << (install.empty() ? "activate" : "open-apk")
                        << "|pid=" << result.at("pid") << "|same_host=true\n";
              return 0;
            }
          } catch (...) {
          }
          if (!alive(result))
            throw std::runtime_error("Previous host ended");
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        throw std::runtime_error("Previous window not ready");
      }
      return 0;
    }
    registered = true;
    int fd = open(log.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
      throw std::runtime_error("Cannot open host log");
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    close(fd);
    std::cerr << "SDHOST=registered|pid=" << getpid()
              << "|start_ticks=" << start_ticks(getpid())
              << "|component=" << root << "|launch=" << launch << '\n';
    std::cerr << "SDHOST=phase|name=launch|mono_ms=" << launch_mono_ms
              << "|since_launch_ms=0\n";
    sd_host_phase("registered");
    verify_native_preload_owners(root);
    if (!broker)
      preload_hybris_platform_backends();
    if (role == "activity" && package != "org.saildroid.manager" &&
        package != "org.saildroid.binder") {
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      int eff_api = saildroid::policy::resolve_app_api(package, pol, slots);
      if (eff_api == 33) {
        std::string slot_id = saildroid::policy::slot_id_for_api(eff_api);
        fs::path contd = root / "libexec/saildroid-containerd";
        if (fs::is_regular_file(contd)) {
          std::cerr << "SDHOST=slot_route|package=" << package
                    << "|api=" << eff_api << "|slot=" << slot_id
                    << "|engine=aosp-container\n";
          std::string apk_path = app.value("apk", "");
          state("container-routed");
          // Single-active-slot enforcement: never silently fall back to API 28 when
          // a container slot is selected, preventing dual-runtime memory/state conflicts.
          execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(),
                "--launch", package.c_str(), "--apk", apk_path.c_str(),
                "--desktop-id", id.c_str(), nullptr);
          std::cerr << "SDHOST=slot_route_failed|slot=" << slot_id
                    << "|errno=" << errno << '\n';
          _exit(127);
        }
        std::cerr << "SDHOST=slot_route_missing_daemon|slot=" << slot_id << '\n';
        _exit(127);
      }
    }
    fs::path data = app.at("data").get<std::string>();
    if (fs::create_directories(data)) chmod(data.c_str(), 0700);
    for (auto child : {"cache", "files", "code_cache", "device-protected"}) {
      if (fs::create_directories(data / child)) chmod((data / child).c_str(), 0700);
    }
    env("SAILDROID_PACKAGE", package);
    if (!manager && !broker) data = app_data_view(package, data);
    env("SAILDROID_DATA_DIR", data);
    env("SAILDROID_CONTROL_SOCKET", record.at("socket"));
    env("SAILDROID_APP_LAUNCH_ID", process.empty() ? launch : owner);
    env("SAILDROID_HOST_INSTANCE", instance);
    env("SAILDROID_HOST_LAUNCH_ID", launch);
    if (role == "activity" && instrumentation.empty()) {
      env("SAILDROID_DESKTOP_ID", id);
      if (app.contains("icon"))
        env("SAILDROID_STARTUP_ICON", app.at("icon"));
    } else
      env("SAILDROID_HEADLESS", "1");
    if (broker)
      env("SAILDROID_READY_FILE", record.at("ready_file"));
    Json manifest = read_json(root / "runtime.json");
    auto hidden_api = manifest.value("hidden_api", Json::object());
    size_t hidden_api_option = 0;
    std::vector<std::string> args =
        build_common_art_args(root, manifest, !broker && !manager, &hidden_api_option, locale_options);
    args.push_back("-Dsaidroid.package=" + package);
    args.push_back("-Dsaidroid.apk=" +
                   app_apk_view(package, app.at("apk").get<std::string>()));
    if (app.contains("splitApks") && app.at("splitApks").is_array() && !app.at("splitApks").empty()) {
      std::string joined_apks = app_split_apks_view(package, app.at("splitApks"));
      if (!joined_apks.empty())
        args.push_back("-Dsaidroid.split.apks=" + joined_apks);
      if (app.contains("splitNames")) {
        std::string joined_names = join_json_string_array(app.at("splitNames"));
        if (!joined_names.empty())
          args.push_back("-Dsaidroid.split.names=" + joined_names);
      }
    }
    args.push_back("-Dsaidroid.native=" +
                   app_native_view(package, app.at("native").get<std::string>()));
    args.push_back("-Dsaidroid.data=" + data.string());
    if (!broker && !manager) {
      std::string prof = prepare_app_jit_profile(package);
      if (!prof.empty())
        args.push_back("-Dsaidroid.profile=" + prof);
    }
    bool debuggable=app.value("debuggable",false);
    args.push_back(std::string("-Dsaidroid.package.debuggable=")+(debuggable?"true":"false"));
    if(debuggable){args.push_back("-Xcompiler-option");args.push_back("--debuggable");}
    if (headless) {
      args.push_back("-Dsaidroid.headless=true");
    }
    if (!service.empty()) {
      args.push_back("-Dsaidroid.service=" + service);
      args.push_back("-Dsaidroid.process=" + process);
    }
    if (!activity.empty()) {
      args.push_back("-Dsaidroid.activity=" + activity);
      args.push_back("-Dsaidroid.process=" + process);
    }
    if (!provider.empty()) {
      args.push_back("-Dsaidroid.provider=" + provider);
      args.push_back("-Dsaidroid.process=" + process);
    }
    if (!receiver.empty()) {
      args.push_back("-Dsaidroid.receiver=" + receiver);
      args.push_back("-Dsaidroid.process=" + process);
    }
    if (!install.empty())
      args.push_back("-Dsaidroid.install.source=" + install);
    if (!instrumentation.empty()) {
      auto request=fs::canonical(instrumentation), owner_data=fs::canonical(data);
      auto relative=request.lexically_relative(owner_data);
      if(relative.empty()||*relative.begin()==".."||!fs::is_regular_file(request)||fs::file_size(request)>65536)
        throw std::runtime_error("Instrumentation request escaped private application data");
      auto request_bytes=read_text(request);
      auto configuration=Json::parse(request_bytes);
      if(!instrumentation_hidden_api_checks(configuration,request_bytes,root,package,app.at("apk").get<std::string>())) {
        if(hidden_api.empty())throw std::runtime_error("Component has no explicit hidden API policy");
        args.at(hidden_api_option)="-Xhidden-api-policy:disabled";
      }
      if(configuration.contains("network_proxy")) {
        auto proxy=configuration.at("network_proxy");
        if(proxy.at("type")!="socks5" || !proxy.at("host").is_string() ||
           !proxy.at("port").is_number_integer())
          throw std::runtime_error("Invalid instrumentation network proxy");
        std::string address=proxy.at("host");
        auto parsed=g_inet_address_new_from_string(address.c_str());
        int port=proxy.at("port").get<int>();
        bool valid=parsed&&g_inet_address_get_family(parsed)==G_SOCKET_FAMILY_IPV4&&
          !g_inet_address_get_is_any(parsed)&&!g_inet_address_get_is_multicast(parsed)&&
          port>=1024&&port<=65535;
        if(parsed)g_object_unref(parsed);
        if(!valid)throw std::runtime_error("Invalid instrumentation SOCKS endpoint");
        args.push_back("-DsocksProxyHost="+address);
        args.push_back("-DsocksProxyPort="+std::to_string(port));
        args.push_back("-DsocksProxyVersion=5");
        args.push_back("-Dsaidroid.network.socks.enabled=true");
        std::cerr<<"SDHOST=instrumentation_network_proxy|type=socks5|host="<<address
                 <<"|port="<<port<<"|scope=process-only|tls=unchanged\n";
      }
      args.push_back("-Dsaidroid.instrumentation.request="+request.string());
    }
    args.push_back("-cp");
    args.push_back((root / "lib/runtime.jar").string());
    args.push_back(broker ? "SdBinderRegistry" : "SdRuntime");
    std::vector<char *> raw;
    for (auto &s : args)
      raw.push_back(s.data());
    raw.push_back(nullptr);
    if (!broker && !manager) {
      apply_app_sandbox(root, manifest, package, data);
    }
    sd_clear_loader_environment(root.c_str());
    int rc = sd_art_main(args.size(), raw.data());
    state("exited");
    return rc;
  } catch (const std::exception &e) {
    std::cerr << "SDHOST=failed|" << e.what() << '\n';
    return 125;
  }
}
