#include "foreground-decoder-affinity.hpp"
#include "host-api-policy.hpp"
#include "host-common.hpp"
#include "host-memory-policy.hpp"
#include "host-props.hpp"
#include "kernel-caps.hpp"
#include "sched-policy.hpp"
#include <atomic>
#include <deque>
#include <functional>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <map>
#include <poll.h>
#include <sys/syscall.h>
#include <set>
#include <unordered_map>

#ifndef __NR_pidfd_open
#if defined(__aarch64__) || defined(__x86_64__) || defined(__arm__) || defined(__riscv)
#define __NR_pidfd_open 434
#endif
#endif

static fs::path component;
static GDBusConnection *connection;
static SdCpuTopology host_topology;
static SdCpuTopology decoder_topology;
static cpu_set_t decoder_online{};
static guint decoder_affinity_timer = 0;
static int pidfd_probe_state = -1; // -1 unknown, 0 unsupported, 1 supported
struct PeerCredentials {
  unsigned uid;
  pid_t pid;
};
static std::unordered_map<std::string, PeerCredentials> peer_credentials;
struct Entry {
  Json record;
  std::string sender;
  bool heavy = false;
  int lease = -1;
  bool cleaned = false;
  int pidfd = -1;
  guint pidfd_watch = 0;
  int wayland_fd = -1;
  guint wayland_watch = 0;
  bool cover_ready = false;
  bool gpu_busy = false;
  bool wake_lock_held = false;
  bool audio_active = false;
  bool foreground_service = false;
  bool frozen = false;
  std::string cgroup_dir;
  std::string cgroup_freeze_file;
  std::string headless_caller_pkg;
  gint64 headless_last_active_us = 0;
  bool deep_trimmed = false;
  bool tombstoned = false;
  gint64 heavy_since_us = 0;
  gint64 background_since_us = 0;
  gint64 temp_thaw_until_us = 0;
  gint64 permission_prompt_until_us = 0;
  gint64 last_frozen_us = 0;
  gint64 retired_at_us = 0;
  bool reclaim_in_flight = false;
  bool fg_trim_in_flight = false;
  int wayland_wake_streak = 0;
  SdFgTrimState fg_trim;
  SdForegroundDecoderAffinity decoder_affinity;
};
static std::map<std::string, Entry> entries;
static std::map<std::string, gint64> pending_child_until_us;
static std::map<std::string, std::string> pending_headless_caller;
struct HostNotification {
  uint32_t host_id = 0;
  std::string package;
  std::string key;
  std::string tag;
  int32_t android_id = 0;
  bool ongoing = false;
  bool was_ongoing = false;
};
static std::map<uint32_t, HostNotification> active_notifications;
static std::map<std::string, uint32_t> notif_key_to_host_id;
static std::map<std::string, std::vector<std::string>> pending_host_events;
struct CrossIntentRecord {
  std::string token;
  std::string caller_pkg;
  std::string target_pkg;
  std::string target_class;
  gint64 created_us = 0;
};
static std::map<std::string, CrossIntentRecord> cross_intents;
static int host_notif_available_cache = -1; // -1 unknown, 0 no, 1 yes
static std::deque<std::string> heavy_queue;
static std::string latest_activation;
static uint64_t activation_serial;
static constexpr size_t kMaxClipboardBytes = 1024 * 1024;
static constexpr size_t kMaxClipboardMediaBytes = 16 * 1024 * 1024;
struct SessionClipboard {
  uint64_t counter = 0;
  uint64_t seq = 0;
  std::string origin;
  std::string text;
  std::string html;
  uint64_t media_seq = 0;
  std::string media_mime;
  int media_fd = -1;
  size_t media_size = 0;
} static session_clipboard;

static std::string normalize_clip_image_mime(const std::string &raw) {
  std::string s = raw;
  auto semi = s.find(';');
  if (semi != std::string::npos) s.resize(semi);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (s == "image/png") return "image/png";
  if (s == "image/jpeg" || s == "image/jpg") return "image/jpeg";
  if (s == "image/webp") return "image/webp";
  return "";
}

static int create_sealed_memfd(const void *data, size_t len) {
  int fd = -1;
#ifdef __NR_memfd_create
  fd = static_cast<int>(syscall(__NR_memfd_create, "saildroid-clip",
                                static_cast<unsigned>(MFD_CLOEXEC | MFD_ALLOW_SEALING)));
  if (fd < 0) {
    fd = static_cast<int>(syscall(__NR_memfd_create, "saildroid-clip",
                                  static_cast<unsigned>(MFD_CLOEXEC)));
  }
#endif
  if (fd < 0) {
    std::string tmpl = "/tmp/saildroid-clip-XXXXXX";
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] == '/') {
      std::string dir = std::string(xdg) + "/saildroid";
      (void)mkdir(dir.c_str(), 0700);
      tmpl = dir + "/.clip-media-XXXXXX";
    }
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    fd = mkostemp(buf.data(), O_CLOEXEC);
    if (fd >= 0) {
      (void)fchmod(fd, 0600);
      unlink(buf.data());
    }
  }
  if (fd < 0) return -1;
  const char *p = static_cast<const char *>(data);
  size_t off = 0;
  while (off < len) {
    ssize_t n = write(fd, p + off, len - off);
    if (n > 0) off += static_cast<size_t>(n);
    else if (n < 0 && errno == EINTR) continue;
    else {
      close(fd);
      return -1;
    }
  }
  if (lseek(fd, 0, SEEK_SET) < 0) {
    close(fd);
    return -1;
  }
#ifdef F_ADD_SEALS
  (void)fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
#endif
  return fd;
}

static void clear_session_clipboard_media() {
  if (session_clipboard.media_fd >= 0) {
    close(session_clipboard.media_fd);
    session_clipboard.media_fd = -1;
  }
  session_clipboard.media_seq = 0;
  session_clipboard.media_mime.clear();
  session_clipboard.media_size = 0;
}

static std::map<std::string, guint> freeze_timers;
static std::unordered_map<std::string, gint64> last_resume_event_us;
static GDBusConnection *system_bus_conn = nullptr;
static bool host_display_interactive = true;
static bool host_tklock_locked = false;
static uint64_t host_power_seq = 0;
static guint retiring_timer_id = 0;
static guint orphan_timer_id = 0;
static guint exit_recheck_timer_id = 0;
static guint memory_pressure_timer_id = 0;
struct PendingExitCheck {
  std::string key;
  std::string launch_id;
  int attempts = 0;
};
static std::vector<PendingExitCheck> pending_exit_checks;

struct WatchToken {
  std::string key;
  std::string launch_id;
};
static void delete_watch_token(gpointer p) { delete static_cast<WatchToken *>(p); }

static gint64 env_ms(const char *name, gint64 fallback_ms) {
  const char *v = getenv(name);
  if (!v || !*v)
    return fallback_ms;
  char *end = nullptr;
  long long parsed = strtoll(v, &end, 10);
  if (!end || *end != '\0' || parsed < 0 || parsed > 600000)
    return fallback_ms;
  return static_cast<gint64>(parsed);
}
static gint64 freeze_cooldown_us() {
  return env_ms("SAILDROID_FREEZE_COOLDOWN_MS", 4000) * 1000;
}
static gint64 freeze_cover_fallback_us() {
  return env_ms("SAILDROID_FREEZE_COVER_FALLBACK_MS", 8000) * 1000;
}
static bool valid_package(const std::string &s);
static fs::path apps_dir() {
  const char *env = getenv("SAILDROID_APPS_DIR");
  if (env && env[0] == '/')
    return fs::path(env);
  return fs::path("/home/art/apps");
}
static void clear_app_tombstone_armed_if_live(const std::string &package) {
  if (!valid_package(package))
    return;
  fs::path armed = apps_dir() / package / "data/cache/.saildroid-tombstone-armed";
  struct stat st{};
  if (lstat(armed.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid()) {
    unlink(armed.c_str());
  }
}
static bool try_unlink_unlocked_lockfile(const fs::path &p) {
  struct stat lst{};
  if (lstat(p.c_str(), &lst) != 0 || !S_ISREG(lst.st_mode) || lst.st_uid != getuid())
    return false;
  int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  struct stat fst{};
  struct flock fl{};
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  bool removed = false;
  if (fstat(fd, &fst) == 0 && fst.st_dev == lst.st_dev && fst.st_ino == lst.st_ino &&
      fcntl(fd, F_SETLK, &fl) == 0) {
    removed = (unlink(p.c_str()) == 0);
  }
  close(fd);
  return removed;
}
static std::atomic<int> async_control_inflight{0};
struct AsyncControlResult {
  std::function<void(bool)> on_done;
  bool ok = false;
};
static gboolean on_async_control_done(gpointer data) {
  std::unique_ptr<AsyncControlResult> res(static_cast<AsyncControlResult *>(data));
  try {
    if (res->on_done)
      res->on_done(res->ok);
  } catch (...) {
  }
  return G_SOURCE_REMOVE;
}
static bool dispatch_control_async(Json record_copy, std::string verb,
                                   std::function<void(bool)> on_done) {
  if (async_control_inflight.load(std::memory_order_relaxed) >= 32)
    return false;
  async_control_inflight.fetch_add(1, std::memory_order_relaxed);
  try {
    std::thread([rec = std::move(record_copy), v = std::move(verb),
                 cb = std::move(on_done)]() mutable {
      bool ok = false;
      try {
        control(rec, v);
        ok = true;
      } catch (...) {
      }
      async_control_inflight.fetch_sub(1, std::memory_order_relaxed);
      if (cb) {
        auto *res = new AsyncControlResult{std::move(cb), ok};
        g_idle_add(on_async_control_done, res);
      }
    }).detach();
    return true;
  } catch (...) {
    async_control_inflight.fetch_sub(1, std::memory_order_relaxed);
    return false;
  }
}
static void prune_retired_entries(gint64 now_us) {
  constexpr gint64 kRetireTtlUs = 300LL * 1000 * 1000;
  constexpr gint64 kMinGraceUs = 10LL * 1000 * 1000;
  constexpr size_t kMaxEntries = 128;
  for (auto it = entries.begin(); it != entries.end();) {
    if (it->second.cleaned && it->second.retired_at_us > 0 &&
        (now_us - it->second.retired_at_us) >= kRetireTtlUs) {
      fs::path sp = runtime_dir() / "sessions" / (it->first + ".json");
      unlink(sp.c_str());
      it = entries.erase(it);
    } else {
      ++it;
    }
  }
  while (entries.size() > kMaxEntries) {
    auto oldest = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      if (!it->second.cleaned) continue;
      if (it->second.retired_at_us > 0 && (now_us - it->second.retired_at_us) < kMinGraceUs)
        continue;
      if (oldest == entries.end() || it->second.retired_at_us < oldest->second.retired_at_us)
        oldest = it;
    }
    if (oldest == entries.end()) break;
    fs::path sp = runtime_dir() / "sessions" / (oldest->first + ".json");
    unlink(sp.c_str());
    entries.erase(oldest);
  }
}
static gint64 thaw_cooldown_us() {
  return env_ms("SAILDROID_THAW_COOLDOWN_MS", 2000) * 1000;
}
static bool is_persistent_gms_package(const std::string &package) {
  return package == "com.google.android.gms" ||
         package == "com.google.android.gsf";
}
static bool is_unfreezable_package(const std::string &package) {
  return package.empty() || package == "org.saildroid.binder" ||
         package == "org.saildroid.manager" ||
         is_persistent_gms_package(package);
}
static bool is_entry_backgrounded(const Entry &e) {
  if (e.record.value("focused", false))
    return false;
  if (e.record.value("task_background", false))
    return true;
  if (e.record.contains("visibility") && e.record.at("visibility").is_number_integer()) {
    int vis = e.record.at("visibility").get<int>();
    if (vis == 0 || vis == 3)
      return true;
  }
  return false;
}
static bool is_window_entry(const Entry &e) {
  if (e.record.value("embedded_window", false))
    return false;
  return e.record.value("role", "") == "activity" ||
         e.record.value("window_mapped", false) ||
         !e.record.value("activity_component", "").empty();
}
static bool all_family_windows_backgrounded(const std::string &package) {
  bool has_win = false;
  for (const auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package || !alive(e.record))
      continue;
    if (is_window_entry(e)) {
      has_win = true;
      if (!is_entry_backgrounded(e))
        return false;
    }
  }
  return has_win;
}

static std::map<std::string, Entry>::iterator
find_live_activity_owner(const std::string &package,
                         const std::string &owner_launch_id = "") {
  const std::string keys[2] = {package, package + ".car"};
  for (const auto &k : keys) {
    auto it = entries.find(k);
    if (it != entries.end() && !it->second.cleaned && alive(it->second.record) &&
        it->second.record.value("role", "") == "activity") {
      if (owner_launch_id.empty() ||
          it->second.record.value("launch_id", "") == owner_launch_id) {
        return it;
      }
    }
  }
  return entries.end();
}

static void retire_entry(const std::string &key);
static void evaluate_freeze(const std::string &package);
static void thaw_family(const std::string &package, const char *reason,
                        bool foreground_transition = false);
static void ensure_retiring_timer();
static void ensure_orphan_timer();

static void cancel_freeze_timer(const std::string &package) {
  auto it = freeze_timers.find(package);
  if (it != freeze_timers.end()) {
    if (it->second)
      g_source_remove(it->second);
    freeze_timers.erase(it);
  }
}
static gboolean on_freeze_timer(gpointer data) {
  std::unique_ptr<std::string> pkg(static_cast<std::string *>(data));
  freeze_timers.erase(*pkg);
  evaluate_freeze(*pkg);
  return G_SOURCE_REMOVE;
}
static void schedule_freeze_eval(const std::string &package, guint delay_ms) {
  cancel_freeze_timer(package);
  if (is_unfreezable_package(package))
    return;
  freeze_timers[package] =
      g_timeout_add(delay_ms, on_freeze_timer, new std::string(package));
}
static void defer_evaluate_freeze(const std::string &package) {
  // Always let the caller's D-Bus reply return before any SIGSTOP can fire.
  schedule_freeze_eval(package, 25);
}
static void apply_family_tier(const std::string &package, SdSchedTier tier) {
  if (is_unfreezable_package(package))
    return;
  for (auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package || !alive(e.record))
      continue;
    sd_sched_apply_tier_with_topology(e.record.at("pid").get<pid_t>(), tier,
                                      true, host_topology);
  }
}
static bool has_focused_app(const Entry &entry) {
  return !entry.cleaned && !entry.frozen && is_window_entry(entry) &&
         !is_unfreezable_package(entry.record.value("package", "")) &&
         entry.record.value("focused", false);
}
static gboolean refresh_foreground_decoders(gpointer) {
  const auto online = sd_sched_read_online_mask();
  const bool online_changed = !CPU_EQUAL(&online, &decoder_online);
  if (online_changed) {
    cpu_set_t eligible{}, unknown{};
    CPU_AND(&eligible, &online, &host_topology.hotplug_allowed);
    CPU_AND(&unknown, &eligible, &decoder_topology.all_online);
    CPU_XOR(&unknown, &unknown, &eligible);
    if (CPU_COUNT(&unknown)) {
      auto current = sd_sched_detect_topology_from(
          "/sys/devices/system/cpu", &host_topology.hotplug_allowed, "", false);
      if (!current.uniform) decoder_topology = std::move(current);
    }
    decoder_online = online;
  }
  const auto now = static_cast<uint64_t>(g_get_monotonic_time());
  bool watch = false;
  for (auto &[key, entry] : entries) {
    const bool focused = has_focused_app(entry);
    if (!focused && !entry.decoder_affinity.tracking()) continue;
    if (entry.cleaned || !alive(entry.record)) {
      entry.decoder_affinity = {};
      continue;
    }
    const auto pid = entry.record.at("pid").get<pid_t>();
    if (focused) {
      watch = true;
      if (online_changed) {
        cpu_set_t current_allowed{};
        const auto desired = sd_sched_effective_tier_mask(
            TIER_FOREGROUND_UI, host_topology.fg_mask, online, host_topology);
        if (sd_sched_detail::read_tid_cpus_allowed(pid, &current_allowed) &&
            !sd_sched_detail::mask_contains(current_allowed, desired)) {
          sd_sched_apply_tier_with_topology(pid, TIER_FOREGROUND_UI, true, host_topology);
        }
      }
      entry.decoder_affinity.refresh(pid, now, decoder_topology, online);
    } else {
      const auto tier = is_entry_backgrounded(entry) ? TIER_BACKGROUND : TIER_FOREGROUND_UI;
      entry.decoder_affinity.clear(pid, host_topology, online, tier);
    }
  }
  if (watch) return G_SOURCE_CONTINUE;
  decoder_affinity_timer = 0;
  return G_SOURCE_REMOVE;
}
static void watch_foreground_decoders() {
  if (!decoder_affinity_timer)
    decoder_affinity_timer = g_timeout_add(1000, refresh_foreground_decoders, nullptr);
}
static void detach_entry_watches(Entry &e) {
  if (e.pidfd_watch) {
    g_source_remove(e.pidfd_watch);
    e.pidfd_watch = 0;
  }
  if (e.pidfd >= 0) {
    close(e.pidfd);
    e.pidfd = -1;
  }
  if (e.wayland_watch) {
    g_source_remove(e.wayland_watch);
    e.wayland_watch = 0;
  }
  if (e.wayland_fd >= 0) {
    close(e.wayland_fd);
    e.wayland_fd = -1;
  }
}
static int open_pidfd(pid_t pid) {
  if (pidfd_probe_state == 0)
    return -1;
#ifdef __NR_pidfd_open
  if (pidfd_probe_state < 0) {
    const char *disable = getenv("SAILDROID_DISABLE_PIDFD");
    if (disable && !strcmp(disable, "1")) {
      pidfd_probe_state = 0;
      return -1;
    }
  }
  long fd = syscall(__NR_pidfd_open, pid, 0U);
  if (fd < 0) {
    if (errno == ENOSYS)
      pidfd_probe_state = 0;
    return -1;
  }
  pidfd_probe_state = 1;
  int flags = fcntl(static_cast<int>(fd), F_GETFD);
  if (flags >= 0)
    fcntl(static_cast<int>(fd), F_SETFD, flags | FD_CLOEXEC);
  return static_cast<int>(fd);
#else
  (void)pid;
  pidfd_probe_state = 0;
  return -1;
#endif
}
static gboolean on_pidfd_exit(gint, GIOCondition, gpointer data) {
  auto *tok = static_cast<WatchToken *>(data);
  auto it = entries.find(tok->key);
  if (it != entries.end() && !it->second.cleaned &&
      it->second.record.value("launch_id", "") == tok->launch_id) {
    it->second.pidfd_watch = 0;
    retire_entry(tok->key);
  }
  return G_SOURCE_REMOVE;
}
static bool attach_pidfd(const std::string &key) {
  auto it = entries.find(key);
  if (it == entries.end() || it->second.cleaned)
    return false;
  auto &e = it->second;
  if (e.pidfd >= 0)
    return true;
  int fd = open_pidfd(e.record.at("pid").get<pid_t>());
  if (fd < 0)
    return false;
  if (!alive(e.record)) {
    close(fd);
    retire_entry(key);
    return false;
  }
  e.pidfd = fd;
  e.pidfd_watch = g_unix_fd_add_full(
      G_PRIORITY_DEFAULT, fd,
      static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
      on_pidfd_exit,
      new WatchToken{key, e.record.value("launch_id", "")},
      delete_watch_token);
  return true;
}
static gboolean on_wayland_wake(gint, GIOCondition condition, gpointer data) {
  // NEVER read() from wayland_fd: the compositor socket belongs to the client!
  auto *tok = static_cast<WatchToken *>(data);
  auto it = entries.find(tok->key);
  if (it != entries.end() && !it->second.cleaned &&
      it->second.record.value("launch_id", "") == tok->launch_id) {
    auto &e = it->second;
    e.wayland_watch = 0;
    if (!alive(e.record)) {
      retire_entry(tok->key);
      return G_SOURCE_REMOVE;
    }
    if ((condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) && e.wayland_fd >= 0) {
      close(e.wayland_fd);
      e.wayland_fd = -1;
    }
    if (!e.frozen)
      return G_SOURCE_REMOVE;
    if (!host_display_interactive)
      return G_SOURCE_REMOVE;
    thaw_family(e.record.value("package", ""), "wayland-event", false);
  }
  return G_SOURCE_REMOVE;
}

static int acquire_lease(const std::string &key) {
  int fd = open((runtime_dir() / (key + ".lock")).c_str(),
                O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0)
    throw std::runtime_error("Host lock unavailable");
  struct flock value{};
  value.l_type = F_WRLCK;
  value.l_whence = SEEK_SET;
  if (fcntl(fd, F_SETLK, &value)) {
    close(fd);
    throw std::runtime_error("Application update or uninstall is active");
  }
  return fd;
}
static const char xml[] = R"(<node><interface name='org.saildroid.HostManager1'>
 <method name='RegisterHost'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='b' direction='out'/><arg type='s' direction='out'/></method>
 <method name='GetState'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>
 <method name='WindowEvent'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='i' direction='in'/></method>
 <method name='WatchWaylandFd'><arg type='s' direction='in'/><arg type='h' direction='in'/></method>
 <method name='SetProcessFlag'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='b' direction='in'/></method>
 <method name='Freeze'><arg type='s' direction='in'/></method>
 <method name='Thaw'><arg type='s' direction='in'/></method>
 <method name='SetState'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='TryAcquireHeavy'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>
 <method name='ReleaseHeavy'><arg type='s' direction='in'/></method>
 <method name='EnsureBroker'/>
 <method name='OpenApplication'><arg type='s' direction='in'/></method>
 <method name='OpenExternalUrl'><arg type='s' direction='in'/></method>
 <method name='OpenHostSettings'><arg type='s' direction='in'/></method>
 <method name='OpenInstaller'><arg type='s' direction='in'/></method>
 <method name='NotifyPackageChanged'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='b' direction='in'/></method>
 <method name='ForceStopPackage'><arg type='s' direction='in'/><arg type='i' direction='out'/></method>
 <method name='UpdateMediaSession'>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='i' direction='in'/>
  <arg type='x' direction='in'/><arg type='x' direction='in'/><arg type='x' direction='in'/>
  <arg type='s' direction='in'/>
 </method>
 <method name='KernelCaps'><arg type='s' direction='out'/></method>
 <method name='GetApiPolicy'><arg type='s' direction='out'/></method>
 <method name='SetGlobalApiPolicy'><arg type='s' direction='in'/><arg type='i' direction='in'/><arg type='b' direction='out'/><arg type='s' direction='out'/></method>
 <method name='SetAppApiOverride'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='b' direction='out'/><arg type='s' direction='out'/></method>
 <method name='ControlRuntimeSlot'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='b' direction='out'/><arg type='s' direction='out'/></method>
 <method name='ContainerControl'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='out'/></method>
 <method name='NotificationsAvailable'><arg type='b' direction='out'/></method>
 <method name='PostNotification'>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='i' direction='in'/>
  <arg type='b' direction='in'/><arg type='u' direction='out'/>
 </method>
 <method name='CancelNotification'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='CancelAllNotifications'><arg type='s' direction='in'/></method>
 <method name='StartCrossAppIntent'>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='out'/>
 </method>
 <method name='FetchCrossAppPayload'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>
 <method name='DeliverCrossAppResult'>
  <arg type='s' direction='in'/><arg type='i' direction='in'/><arg type='s' direction='in'/>
  <arg type='b' direction='out'/>
 </method>
 <method name='ShareToHost'>
  <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>
  <arg type='s' direction='in'/><arg type='b' direction='out'/>
 </method>
 <method name='NotifyMediaFile'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>
 <method name='StartService'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='StartActivityProcess'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='StartProviderProcess'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='StartReceiverProcess'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='Activate'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='ActivateApplication'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='Close'><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='ClipboardPut'><arg type='t' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/></method>
 <method name='ClipboardGet'><arg type='t' direction='out'/><arg type='s' direction='out'/><arg type='s' direction='out'/></method>
 <method name='ClipboardPutMedia'><arg type='t' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='h' direction='in'/></method>
 <method name='ClipboardGetMedia'><arg type='t' direction='out'/><arg type='s' direction='out'/><arg type='h' direction='out'/></method>
 <method name='ReclaimMemory'><arg type='i' direction='in'/><arg type='i' direction='out'/></method>
 <signal name='StateChanged'><arg type='s'/></signal>
 <signal name='TimeZoneChanged'><arg type='s'/></signal>
 </interface></node>)";
static unsigned credential(const char *sender, const char *method) {
  GError *e = nullptr;
  auto v = g_dbus_connection_call_sync(
      connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", method, g_variant_new("(s)", sender),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &e);
  if (!v) {
    g_clear_error(&e);
    throw std::runtime_error("Caller credentials unavailable");
  }
  unsigned n;
  g_variant_get(v, "(u)", &n);
  g_variant_unref(v);
  return n;
}
static PeerCredentials caller_credentials(const char *sender) {
  if (!sender || !*sender)
    throw std::runtime_error("Caller credentials unavailable");
  if (sender[0] == ':') {
    auto cached = peer_credentials.find(sender);
    if (cached != peer_credentials.end())
      return cached->second;
  }
  PeerCredentials resolved{credential(sender, "GetConnectionUnixUser"),
                           static_cast<pid_t>(credential(sender, "GetConnectionUnixProcessID"))};
  if (sender[0] == ':')
    peer_credentials.emplace(sender, resolved);
  return resolved;
}
static void notify_state_changed(const std::string &key) {
  if (!connection)
    return;
  g_dbus_connection_emit_signal(connection, nullptr, OBJECT, IFACE,
                                "StateChanged", g_variant_new("(s)", key.c_str()),
                                nullptr);
}
static fs::path sessions_dir() {
  fs::path dir = runtime_dir() / "sessions";
  fs::create_directories(dir);
  chmod(dir.c_str(), 0700);
  return dir;
}
static void publish(const std::string &key, bool sync = true) {
  save_json(sessions_dir() / (key + ".json"), entries.at(key).record, sync);
  notify_state_changed(key);
}
static bool valid_package(const std::string &s) {
  return valid_package_ident(s);
}
static bool valid_process_name(const char *s) {
  if (!s || !*s)
    return false;
  auto valid_part = [](const char *p, size_t len) {
    if (len == 0)
      return false;
    for (size_t i = 0; i < len; ++i) {
      unsigned char ch = static_cast<unsigned char>(p[i]);
      if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '.'))
        return false;
    }
    return true;
  };
  const char *colon = strchr(s, ':');
  if (!colon)
    return valid_part(s, strlen(s));
  return valid_part(s, static_cast<size_t>(colon - s)) &&
         valid_part(colon + 1, strlen(colon + 1));
}
static bool zygote_enabled() {
  const char *v = getenv("SAILDROID_USE_ZYGOTE");
  // Default-enabled in M4; set SAILDROID_USE_ZYGOTE=0 to force direct cold launches.
  if (v && !strcmp(v, "0"))
    return false;
  return true;
}
static bool valid_external_url(const std::string &url) {
  if (url.empty() || url.size() > 4096)
    return false;
  for (unsigned char ch : url) {
    if (ch < 0x20 || ch == 0x7f)
      return false;
  }
  auto colon = url.find(':');
  if (colon == std::string::npos || colon == 0 || colon > 8)
    return false;
  std::string scheme = url.substr(0, colon);
  for (char &ch : scheme)
    if (ch >= 'A' && ch <= 'Z')
      ch = static_cast<char>(ch - 'A' + 'a');
  if (scheme == "http" || scheme == "https")
    return url.size() > colon + 3 && url[colon + 1] == '/' && url[colon + 2] == '/';
  if (scheme == "file")
    return url.size() > colon + 4 && url[colon + 1] == '/' &&
           url[colon + 2] == '/' && url[colon + 3] == '/';
  return scheme == "mailto" || scheme == "tel" || scheme == "sms" || scheme == "smsto";
}
static std::string decode_file_uri_path(const std::string &url) {
  if (url.size() < 8 || strncasecmp(url.c_str(), "file://", 7) != 0)
    return "";
  std::string raw = url.substr(7);
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '%' && i + 2 < raw.size() &&
        std::isxdigit(static_cast<unsigned char>(raw[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(raw[i + 2]))) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        return 10 + (c - 'A');
      };
      char ch = static_cast<char>((hex(raw[i + 1]) << 4) | hex(raw[i + 2]));
      if (ch == '\0') return "";
      out.push_back(ch);
      i += 2;
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}
static bool allowed_host_file_open(const std::string &url, std::string *canon_out) {
  std::string path = decode_file_uri_path(url);
  if (path.empty() || path[0] != '/')
    return false;
  std::error_code ec;
  fs::path canon = fs::canonical(path, ec);
  if (ec || !fs::is_regular_file(canon, ec))
    return false;
  std::string s = canon.string();
  std::string lower = s;
  for (char &c : lower)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  if ((lower.size() >= 4 && lower.compare(lower.size() - 4, 4, ".apk") == 0) ||
      (lower.size() >= 5 && (lower.compare(lower.size() - 5, 5, ".apks") == 0 ||
                             lower.compare(lower.size() - 5, 5, ".xapk") == 0 ||
                             lower.compare(lower.size() - 5, 5, ".apkm") == 0)))
    return false;
  std::string staging = (runtime_dir() / "share-staging").string() + "/";
  const char *home_env = getenv("HOME");
  std::string home_prefix = (home_env && home_env[0] == '/')
                                ? (std::string(home_env) + "/")
                                : std::string("/home/defaultuser/");
  bool ok = s.rfind(staging, 0) == 0 ||
            s.rfind("/home/art/data/shared/", 0) == 0 ||
            s.rfind(home_prefix, 0) == 0;
  if (ok && canon_out) *canon_out = s;
  return ok;
}
static bool valid_settings_page(const std::string &page) {
  if (page.size() > 128)
    return false;
  for (unsigned char ch : page) {
    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
          ch == '_' || ch == '/'))
      return false;
  }
  return true;
}
static void spawn_xdg_open(const std::string &url) {
  std::string exe = "/usr/bin/xdg-open";
  std::string arg = url;
  char *av[] = {exe.data(), arg.data(), nullptr};
  GError *e = nullptr;
  if (!g_spawn_async(nullptr, av, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr,
                     nullptr, &e)) {
    std::string msg = e ? e->message : "xdg-open launch failed";
    g_clear_error(&e);
    throw std::runtime_error(msg);
  }
}
static void spawn_host_browser(const std::string &url) {
  if (access("/usr/bin/sailfish-browser", X_OK) == 0) {
    std::string exe = "/usr/bin/sailfish-browser";
    std::string arg = url;
    char *av[] = {exe.data(), arg.data(), nullptr};
    GError *e = nullptr;
    if (g_spawn_async(nullptr, av, nullptr, G_SPAWN_DEFAULT, nullptr, nullptr,
                      nullptr, &e)) {
      std::cerr << "SDHOST_MANAGER=external_url|backend=sailfish-browser-exec\n";
      return;
    }
    g_clear_error(&e);
  }
  spawn_xdg_open(url);
  std::cerr << "SDHOST_MANAGER=external_url|backend=xdg-open\n";
}
static void open_external_url_on_host(const std::string &url) {
  if (!valid_external_url(url))
    throw std::runtime_error("Unsupported or invalid external URL");
  if (url.size() >= 7 && strncasecmp(url.c_str(), "file://", 7) == 0) {
    std::string canon;
    if (!allowed_host_file_open(url, &canon))
      throw std::runtime_error("File URI outside allowed host viewer locations");
    spawn_xdg_open(canon);
    std::cerr << "SDHOST_MANAGER=external_url|backend=xdg-open-file\n";
    return;
  }
  bool is_http = (url.size() >= 7 &&
                  (strncasecmp(url.c_str(), "http://", 7) == 0 ||
                   strncasecmp(url.c_str(), "https://", 8) == 0));
  if (is_http) {
    if (connection) {
      GVariantBuilder builder;
      g_variant_builder_init(&builder, G_VARIANT_TYPE("as"));
      g_variant_builder_add(&builder, "s", url.c_str());
      GError *e = nullptr;
      // Avoid broken D-Bus prestart activation when sailfish-browser is not
      // already running; use D-Bus when already owned, else spawn via sailjail.
      GVariant *res = g_dbus_connection_call_sync(
          connection, "org.sailfishos.browser.ui", "/ui",
          "org.sailfishos.browser.ui", "openUrl",
          g_variant_new("(as)", &builder), nullptr,
          G_DBUS_CALL_FLAGS_NO_AUTO_START, 2500, nullptr, &e);
      if (res) {
        g_variant_unref(res);
        std::cerr << "SDHOST_MANAGER=external_url|backend=sailfish-browser-dbus\n";
        return;
      }
      g_clear_error(&e);
    }
    spawn_host_browser(url);
    return;
  }
  spawn_xdg_open(url);
  std::cerr << "SDHOST_MANAGER=external_url|backend=xdg-open\n";
}
static void open_host_settings_page(const std::string &page) {
  if (!valid_settings_page(page))
    throw std::runtime_error("Invalid host settings page");
  if (!connection)
    throw std::runtime_error("Session bus unavailable");
  GError *e = nullptr;
  GVariant *res = nullptr;
  if (page.empty()) {
    res = g_dbus_connection_call_sync(
        connection, "com.jolla.settings", "/com/jolla/settings/ui",
        "com.jolla.settings.ui", "showSettings", nullptr, nullptr,
        G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, &e);
  } else if (page == "accounts") {
    res = g_dbus_connection_call_sync(
        connection, "com.jolla.settings", "/com/jolla/settings/ui",
        "com.jolla.settings.ui", "showAccounts", nullptr, nullptr,
        G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, &e);
  } else {
    res = g_dbus_connection_call_sync(
        connection, "com.jolla.settings", "/com/jolla/settings/ui",
        "com.jolla.settings.ui", "showPage",
        g_variant_new("(s)", page.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE,
        2500, nullptr, &e);
    if (!res) {
      g_clear_error(&e);
      res = g_dbus_connection_call_sync(
          connection, "com.jolla.settings", "/com/jolla/settings/ui",
          "com.jolla.settings.ui", "showSettings", nullptr, nullptr,
          G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, &e);
    }
  }
  if (!res) {
    std::string msg = e ? e->message : "Sailfish settings D-Bus failed";
    g_clear_error(&e);
    throw std::runtime_error(msg);
  }
  g_variant_unref(res);
  std::cerr << "SDHOST_MANAGER=host_settings|page="
            << (page.empty() ? "root" : page) << '\n';
}
static void launch(std::vector<std::string> args) {
  std::vector<char *> av;
  std::string exe = (component / "libexec/saildroid-app").string();
  av.push_back(exe.data());
  for (auto &s : args)
    av.push_back(s.data());
  av.push_back(nullptr);
  GError *e = nullptr;
  if (!g_spawn_async(nullptr, av.data(), nullptr, G_SPAWN_DEFAULT, nullptr,
                     nullptr, nullptr, &e)) {
    std::string s = e->message;
    g_clear_error(&e);
    throw std::runtime_error(s);
  }
}
static bool zygote_process_alive(pid_t *out_pid = nullptr) {
  fs::path pid_path = runtime_dir() / "zygote.pid";
  struct stat st{};
  if (lstat(pid_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != getuid())
    return false;
  std::ifstream in(pid_path);
  pid_t zpid = 0;
  uint64_t zticks = 0;
  in >> zpid >> zticks;
  if (zpid <= 1)
    return false;
  std::error_code ec;
  if (fs::canonical("/proc/" + std::to_string(zpid) + "/exe", ec) !=
          component / "libexec/saildroid-host" ||
      ec)
    return false;
  if (zticks > 0 && start_ticks(zpid) != zticks)
    return false;
  if (out_pid)
    *out_pid = zpid;
  return true;
}

static bool zygote_socket_connectable(const fs::path &sock_path) {
  if (sock_path.string().size() >= sizeof(sockaddr_un::sun_path))
    return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return false;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, sock_path.c_str());
  int rc = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
  int err = errno;
  close(fd);
  return rc == 0 || err == EINPROGRESS || err == EAGAIN;
}

static void ensure_zygote() {
  if (!zygote_enabled())
    return;
  // Single-active-slot RAM hygiene: do not pre-spawn the ~150 MB API 28 Zygote
  // when a high-API container slot (API 33/35) is the sole active global engine.
  if (!getenv("SAILDROID_FORCE_ZYGOTE")) {
    auto kc = saildroid::sfos::probe_kernel_caps();
    auto slots = saildroid::policy::discover_slots(kc);
    auto pol = saildroid::policy::load_api_policy();
    if (saildroid::policy::resolve_global_api(pol, slots) != 28)
      return;
  }
  if (access((component / "libexec/saildroid-app").c_str(), X_OK) != 0)
    return;
  fs::path sock_path = runtime_dir() / "zygote.sock";
  fs::path pid_path = runtime_dir() / "zygote.pid";
  struct stat st{};
  if (lstat(sock_path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) &&
      st.st_uid == getuid()) {
    if (zygote_process_alive() && zygote_socket_connectable(sock_path))
      return;
    // Remove stale/unresponsive socket from a crashed or exited zygote so it respawns cleanly.
    unlink(sock_path.c_str());
    unlink(pid_path.c_str());
    std::cerr << "SDHOST_MANAGER=zygote_stale_socket_cleaned\n";
  }
  SdHostMemoryThresholds mem_t = sd_compute_host_memory_thresholds(sd_read_meminfo());
  gint64 min_mem_mb = env_ms("SAILDROID_ZYGOTE_MIN_MEM_MB", mem_t.zygote_min_mem_mb);
  if (mem_t.effective_avail_mb < min_mem_mb)
    return;
  static gint64 last_spawn_us = 0;
  gint64 now = g_get_monotonic_time();
  if (now - last_spawn_us < 2000000)
    return;
  last_spawn_us = now;
  try {
    launch({"--zygote"});
  } catch (...) {
  }
}

static bool reclaim_idle_zygote_if_low_mem() {
  SdHostMemoryThresholds mem_t = sd_compute_host_memory_thresholds(sd_read_meminfo());
  gint64 floor_mb = env_ms("SAILDROID_ZYGOTE_RECLAIM_MB", mem_t.zygote_reclaim_mb);
  bool critical_pressure =
      (mem_t.ram_avail_mb < mem_t.critical_ram_floor_mb ||
       mem_t.effective_avail_mb < mem_t.tombstone_floor_mb);
  if (mem_t.effective_avail_mb >= floor_mb && !critical_pressure)
    return false;
  for (const auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("role", "") == "broker" || !alive(e.record))
      continue;
    // Under critical pressure, still reclaim an idle Zygote template (children
    // already forked out of it) unless an app launch is actively in progress.
    if (!critical_pressure || e.heavy)
      return false;
  }
  pid_t zpid = 0;
  if (!zygote_process_alive(&zpid))
    return false;
  kill(zpid, SIGTERM);
  unlink((runtime_dir() / "zygote.sock").c_str());
  unlink((runtime_dir() / "zygote.pid").c_str());
  std::cerr << "SDHOST_MANAGER=zygote_reclaimed|pid=" << zpid
            << "|avail_mb=" << mem_t.ram_avail_mb
            << "|eff_avail_mb=" << mem_t.effective_avail_mb
            << "|swap_free_mb=" << mem_t.swap_free_mb << '\n';
  return true;
}
static bool zygote_mounts_current_for_package(const std::vector<std::string> &args) {
  std::string pkg;
  for (size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "--package") {
      pkg = args[i + 1];
      break;
    }
  }
  if (pkg.empty() || pkg.rfind("org.saildroid.", 0) == 0)
    return true;
  struct stat data_view_root{};
  if (lstat("/data/user/0", &data_view_root) != 0 || !S_ISDIR(data_view_root.st_mode))
    return true;
  fs::path app_dir = apps_dir() / pkg;
  fs::path backing_data = app_dir / "data";
  fs::path view_data = fs::path("/data/user/0") / pkg;
  struct stat bd{}, vd{};
  if (stat(backing_data.c_str(), &bd) == 0 && S_ISDIR(bd.st_mode)) {
    if (stat(view_data.c_str(), &vd) != 0 || !S_ISDIR(vd.st_mode) ||
        bd.st_dev != vd.st_dev || bd.st_ino != vd.st_ino)
      return false;
  }
  fs::path backing_apk = app_dir / "base.apk";
  fs::path view_apk = fs::path("/data/app") / (pkg + "-1") / "base.apk";
  struct stat ba{}, va{};
  if (stat(backing_apk.c_str(), &ba) == 0 && S_ISREG(ba.st_mode)) {
    if (lstat(view_apk.c_str(), &va) != 0 || !S_ISREG(va.st_mode) ||
        ba.st_dev != va.st_dev || ba.st_ino != va.st_ino)
      return false;
  }
  return true;
}

static bool try_zygote_launch(const std::vector<std::string> &args) {
  if (!zygote_enabled())
    return false;
  if (!zygote_mounts_current_for_package(args))
    return false;
  fs::path sock_path = runtime_dir() / "zygote.sock";
  if (sock_path.string().size() >= sizeof(sockaddr_un::sun_path))
    return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return false;
  timeval timeout{2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, sock_path.c_str());
  if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    close(fd);
    if (err == ECONNREFUSED || err == EPIPE) {
      unlink(sock_path.c_str());
      unlink((runtime_dir() / "zygote.pid").c_str());
    }
    ensure_zygote();
    return false;
  }
  ucred peer{};
  socklen_t len = sizeof(peer);
  std::error_code ec;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 ||
      peer.uid != getuid() || peer.pid <= 1 ||
      fs::canonical("/proc/" + std::to_string(peer.pid) + "/exe", ec) !=
          component / "libexec/saildroid-host" || ec) {
    close(fd);
    return false;
  }
  Json payload = {{"args", args}, {"component", component.string()}};
  std::string line = payload.dump() + "\n";
  ssize_t sent = send(fd, line.data(), line.size(), MSG_NOSIGNAL);
  char reply[32]{};
  ssize_t got = (sent == static_cast<ssize_t>(line.size()))
                    ? read(fd, reply, sizeof(reply) - 1)
                    : -1;
  int read_err = errno;
  close(fd);
  if (got < 0 && (read_err == EAGAIN || read_err == EWOULDBLOCK)) {
    // An unresponsive/spinning zygote must be recycled rather than left burning CPU.
    std::cerr << "SDHOST_MANAGER=zygote_unresponsive_recycled|pid=" << peer.pid << '\n';
    kill(peer.pid, SIGTERM);
    unlink(sock_path.c_str());
    unlink((runtime_dir() / "zygote.pid").c_str());
    return false;
  }
  return got > 0 && strncmp(reply, "ok", 2) == 0;
}
struct RetiringFamily {
  Json owner;
  gint64 deadline;
  gint64 soft_term_at;
  std::string cgroup_dir;
  bool owner_grace = false;
  bool soft_term_sent = false;
};
static std::vector<RetiringFamily> retiring;

static void erase_retiring_launch(const std::string &launch_id) {
  if (launch_id.empty())
    return;
  retiring.erase(
      std::remove_if(retiring.begin(), retiring.end(),
                     [&](const RetiringFamily &rf) {
                       return rf.owner.value("launch_id", "") == launch_id;
                     }),
      retiring.end());
}

static void push_retiring_family(const Json &owner, gint64 deadline,
                                 const std::string &cgroup_dir,
                                 bool owner_grace) {
  gint64 now = g_get_monotonic_time();
  gint64 span = std::max<gint64>(0, deadline - now);
  gint64 soft_term_at = deadline - std::min<gint64>(1000000, span / 2);
  std::string lid = owner.value("launch_id", "");
  if (!lid.empty()) {
    for (auto &rf : retiring) {
      if (rf.owner.value("launch_id", "") == lid) {
        if (!owner_grace)
          rf.owner_grace = false;
        if (deadline < rf.deadline) {
          rf.deadline = deadline;
          rf.soft_term_at = soft_term_at;
        }
        if (rf.cgroup_dir.empty() && !cgroup_dir.empty())
          rf.cgroup_dir = cgroup_dir;
        return;
      }
    }
  }
  retiring.push_back({owner, deadline, soft_term_at, cgroup_dir, owner_grace, false});
}

static bool proc_environ_matches_launch(pid_t pid, const std::string &launch_id,
                                        bool match_app_id) {
  if (launch_id.empty() || pid <= 1)
    return false;
  std::string dir = "/proc/" + std::to_string(pid);
  struct stat st{};
  if (stat(dir.c_str(), &st) != 0 || st.st_uid != getuid())
    return false;
  int fd = open((dir + "/environ").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  std::string buf;
  char chunk[4096];
  ssize_t n;
  while (buf.size() < 65536 && (n = read(fd, chunk, sizeof(chunk))) > 0) {
    buf.append(chunk, static_cast<size_t>(n));
  }
  close(fd);
  if (buf.empty())
    return false;
  const std::string host_tok = "SAILDROID_HOST_LAUNCH_ID=" + launch_id;
  const std::string app_tok =
      match_app_id ? ("SAILDROID_APP_LAUNCH_ID=" + launch_id) : std::string();
  size_t pos = 0;
  while (pos < buf.size()) {
    size_t end = buf.find('\0', pos);
    if (end == std::string::npos)
      end = buf.size();
    size_t len = end - pos;
    if ((len == host_tok.size() && buf.compare(pos, len, host_tok) == 0) ||
        (!app_tok.empty() && len == app_tok.size() &&
         buf.compare(pos, len, app_tok) == 0)) {
      return true;
    }
    pos = end + 1;
  }
  return false;
}

static void reap_helpers() {
  std::unordered_map<pid_t, std::string> live_pid_to_lid;
  for (const auto &[k, e] : entries) {
    if (!e.cleaned && e.record.contains("pid") &&
        e.record.at("pid").is_number_integer() && alive(e.record)) {
      live_pid_to_lid[e.record.at("pid").get<pid_t>()] =
          e.record.value("launch_id", "");
    }
  }
  const pid_t self_pid = getpid();
  const gint64 now = g_get_monotonic_time();
  for (auto it = retiring.begin(); it != retiring.end();) {
    const auto &r = it->owner;
    pid_t group = r.at("pid");
    std::string lid = r.value("launch_id", "");
    bool is_activity = (r.value("role", "") == "activity");
    bool reused = false;
    try {
      if (fs::exists("/proc/" + std::to_string(group)) &&
          start_ticks(group) != r.at("start_ticks").get<uint64_t>())
        reused = true;
    } catch (...) {
      reused = true;
    }
    bool owner_alive = !reused && alive(r);
    bool members = false;
    if (owner_alive) {
      members = true;
      if (now >= it->deadline) {
        signal_owned(r, SIGCONT);
        signal_owned(r, SIGKILL);
      } else if (it->owner_grace && !it->soft_term_sent &&
                 now >= it->soft_term_at) {
        it->soft_term_sent = true;
        kill(group, SIGCONT);
        kill(group, SIGTERM);
      }
    }
    bool reap_children = !owner_alive || !it->owner_grace || now >= it->deadline;
    if (reap_children) {
      std::set<pid_t> matched_children;
      auto consider_child = [&](pid_t pid) {
        if (pid <= 1 || pid == self_pid || pid == group)
          return;
        auto lit = live_pid_to_lid.find(pid);
        if (lit != live_pid_to_lid.end() && lit->second != lid)
          return;
        matched_children.insert(pid);
      };
      if (!it->cgroup_dir.empty()) {
        std::ifstream cg_in(it->cgroup_dir + "/cgroup.procs");
        pid_t cg_pid = 0;
        while (cg_in >> cg_pid) {
          consider_child(cg_pid);
        }
      }
      std::error_code proc_ec;
      for (auto &path : fs::directory_iterator("/proc", proc_ec)) {
        std::string name = path.path().filename();
        if (name.empty() || name.find_first_not_of("0123456789") != name.npos)
          continue;
        pid_t pid = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
        if (pid <= 1 || pid == self_pid || pid == group)
          continue;
        if (matched_children.count(pid))
          continue;
        auto lit = live_pid_to_lid.find(pid);
        if (lit != live_pid_to_lid.end() && lit->second != lid)
          continue;
        bool same_pgid = (!reused && getpgid(pid) == group);
        if (same_pgid ||
            (!lid.empty() && proc_environ_matches_launch(pid, lid, is_activity))) {
          matched_children.insert(pid);
        }
      }
      for (pid_t pid : matched_children) {
        try {
          Json child{{"pid", pid},
                     {"start_ticks", start_ticks(pid)},
                     {"boot", boot_id()}};
          if (!alive(child))
            continue;
          members = true;
          // Pre-thaw stopped helpers so SIGTERM is delivered immediately.
          kill(pid, SIGCONT);
          kill(pid, now < it->deadline ? SIGTERM : SIGKILL);
        } catch (...) {
        }
      }
    }
    if (!members) {
      if (!it->cgroup_dir.empty()) {
        fs::path cg_dir(it->cgroup_dir);
        if (cg_dir.filename().string().rfind("saildroid-inst-", 0) == 0) {
          rmdir(cg_dir.c_str());
        }
      }
      it = retiring.erase(it);
    } else {
      ++it;
    }
  }
}
static gboolean retiring_monitor(gpointer) {
  try {
    reap_helpers();
  } catch (const std::exception &e) {
    std::cerr << "SDHOST_MANAGER=monitor_error|" << e.what() << '\n';
  }
  if (retiring.empty()) {
    prune_retired_entries(g_get_monotonic_time());
    retiring_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}
static void ensure_retiring_timer() {
  if (!retiring.empty() && !retiring_timer_id)
    retiring_timer_id = g_timeout_add(250, retiring_monitor, nullptr);
}
static gboolean orphan_monitor(gpointer) {
  bool any_monitored = false;
  try {
    std::vector<std::string> dead;
    for (auto &[key, value] : entries) {
      if (value.cleaned)
        continue;
      if (value.pidfd >= 0)
        continue;
      if (!alive(value.record))
        dead.push_back(key);
      else
        any_monitored = true;
    }
    for (const auto &k : dead)
      retire_entry(k);
  } catch (const std::exception &e) {
    std::cerr << "SDHOST_MANAGER=orphan_error|" << e.what() << '\n';
  }
  if (!any_monitored) {
    orphan_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}
static void ensure_orphan_timer() {
  if (orphan_timer_id)
    return;
  for (const auto &[key, value] : entries) {
    if (!value.cleaned && value.pidfd < 0) {
      guint interval_ms =
          static_cast<guint>(std::max<gint64>(50, env_ms("SAILDROID_ORPHAN_POLL_MS", 1000)));
      orphan_timer_id = g_timeout_add(interval_ms, orphan_monitor, nullptr);
      return;
    }
  }
}
static gboolean exit_recheck_monitor(gpointer) {
  for (auto it = pending_exit_checks.begin(); it != pending_exit_checks.end();) {
    auto found = entries.find(it->key);
    if (found == entries.end() || found->second.cleaned ||
        found->second.record.value("launch_id", "") != it->launch_id) {
      it = pending_exit_checks.erase(it);
      continue;
    }
    if (!alive(found->second.record)) {
      std::string k = it->key;
      it = pending_exit_checks.erase(it);
      retire_entry(k);
      continue;
    }
    if (++it->attempts >= 20) {
      // Peer closed D-Bus but kept running; fall back to orphan check if needed.
      found->second.sender.clear();
      ensure_orphan_timer();
      it = pending_exit_checks.erase(it);
    } else {
      ++it;
    }
  }
  if (pending_exit_checks.empty()) {
    exit_recheck_timer_id = 0;
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static bool is_activity_only_host_event(const std::string &payload) {
  return payload.rfind("cross_intent:", 0) == 0 ||
         payload.rfind("cross_result:", 0) == 0 ||
         payload.rfind("notif_click:", 0) == 0;
}

static bool is_launch_trigger_host_event(const std::string &payload) {
  return payload.rfind("cross_intent:", 0) == 0 ||
         payload.rfind("notif_click:", 0) == 0;
}

static void thaw_entry(Entry &e);
static void cancel_ongoing_host_notifications(const std::string &package);
static void clear_mpris_for_package(const std::string &pkg);
static void reap_idle_headless_entries();
static bool ensure_instance_cgroup(Entry &e, const std::string &instance_key);

static void retire_entry(const std::string &key) {
  auto it = entries.find(key);
  if (it == entries.end() || it->second.cleaned)
    return;
  auto &value = it->second;
  auto &r = value.record;
  std::string package = r.value("package", "");
  std::string role = r.value("role", "");
  std::string prev_state = r.value("state", "");
  bool was_closing = r.value("close_requested", false);
  bool was_tombstoned = value.tombstoned;
  pid_t dead_pid = r.value("pid", 0);
  std::string saved_cg_dir = value.cgroup_dir;
  if (saved_cg_dir.empty() && !value.cgroup_freeze_file.empty()) {
    saved_cg_dir = fs::path(value.cgroup_freeze_file).parent_path().string();
  }
  if (!value.cgroup_freeze_file.empty()) {
    thaw_entry(value);
  }
  value.cgroup_dir.clear();
  r.erase("cgroup_dir");
  value.cleaned = true;
  value.retired_at_us = g_get_monotonic_time();
  value.reclaim_in_flight = false;
  value.fg_trim_in_flight = false;
  value.heavy = false;
  value.frozen = false;
  detach_entry_watches(value);
  if (value.lease >= 0) {
    close(value.lease);
    value.lease = -1;
  }
  heavy_queue.erase(
      std::remove(heavy_queue.begin(), heavy_queue.end(), key),
      heavy_queue.end());
  r["state"] = was_tombstoned ? "tombstoned" : "exited";
  r["exit_reason"] = was_tombstoned ? "tombstoned-low-memory" : "process-ended";
  r["exit_code"] = nullptr;
  r["frozen"] = false;
  r["tombstoned"] = was_tombstoned;
  std::cerr << "SDHOST_MANAGER=exited|package=" << package
            << "|pid=" << dead_pid << "|role=" << role
            << "|prev_state=" << prev_state
            << "|closing=" << (was_closing ? 1 : 0)
            << "|reason=" << r.at("exit_reason").get<std::string>() << '\n';
  publish(key, true);
  erase_retiring_launch(r.value("launch_id", ""));
  push_retiring_family(r, g_get_monotonic_time() + 1500000, saved_cg_dir, false);
  reap_helpers();
  ensure_retiring_timer();
  for (auto field : {"socket", "ready_file"})
    if (r.contains(field) && r.at(field).is_string()) {
      fs::path path = r.at(field).get<std::string>();
      struct stat info;
      fs::path app_rt = runtime_dir() / "apps" / package;
      if ((path.parent_path() == runtime_dir() || (!package.empty() && path.parent_path() == app_rt)) &&
          !lstat(path.c_str(), &info) && info.st_uid == getuid() &&
          ((std::string(field) == "socket" && S_ISSOCK(info.st_mode)) ||
           (std::string(field) == "ready_file" && S_ISREG(info.st_mode))))
        unlink(path.c_str());
    }
  {
    std::string lid = r.value("launch_id", "");
    if (!package.empty() && !lid.empty()) {
      fs::path wl_sock = runtime_dir() / "apps" / package /
                         ("wl-" + lid.substr(0, 20) + ".sock");
      struct stat winfo;
      if (!lstat(wl_sock.c_str(), &winfo) && winfo.st_uid == getuid() &&
          S_ISSOCK(winfo.st_mode))
        unlink(wl_sock.c_str());
    }
  }
  bool other_live_activity = false;
  if (!package.empty()) {
    for (const auto &[k, e] : entries) {
      if (!e.cleaned && e.record.value("package", "") == package &&
          e.record.value("role", "") == "activity" && alive(e.record)) {
        other_live_activity = true;
        break;
      }
    }
  }
  if (r.value("role", "") == "activity") {
    pending_child_until_us.erase(package);
    std::string dead_lid = r.value("launch_id", "");
    for (auto &[child, service] : entries) {
      if (service.cleaned || service.record.value("role", "") != "service")
        continue;
      bool matches_owner =
          !dead_lid.empty() &&
          service.record.value("owner_launch_id", "") == dead_lid;
      bool matches_pkg_leftover =
          !package.empty() && !other_live_activity &&
          !is_persistent_gms_package(package) &&
          service.record.value("package", "") == package;
      if (!matches_owner && !matches_pkg_leftover)
        continue;
      if (service.frozen) {
        thaw_entry(service);
      }
      service.record["close_requested"] = true;
      signal_owned(service.record, SIGCONT);
      Json svc_rec = service.record;
      std::string child_key = child;
      std::string svc_lid = svc_rec.value("launch_id", "");
      push_retiring_family(svc_rec, g_get_monotonic_time() + 1200000,
                           service.cgroup_dir, true);
      if (!dispatch_control_async(svc_rec, "close", [child_key, svc_lid, svc_rec](bool ok) {
            if (!ok) {
              auto eit = entries.find(child_key);
              if (eit != entries.end() && !eit->second.cleaned &&
                  eit->second.record.value("launch_id", "") == svc_lid) {
                signal_owned(eit->second.record, SIGTERM);
              } else {
                signal_owned(svc_rec, SIGTERM);
              }
            }
          })) {
        signal_owned(service.record, SIGTERM);
      }
    }
    ensure_retiring_timer();
    if (!package.empty() && !other_live_activity &&
        !is_persistent_gms_package(package)) {
      cancel_ongoing_host_notifications(package);
    }
    if (!package.empty()) {
      auto pit = pending_host_events.find(package);
      if (pit != pending_host_events.end() && !pit->second.empty()) {
        if (was_closing && !was_tombstoned) {
          bool should_relaunch = false;
          for (const auto &ev : pit->second) {
            if (is_launch_trigger_host_event(ev)) {
              should_relaunch = true;
              break;
            }
          }
          if (should_relaunch && valid_package(package) &&
              package.rfind("org.saildroid.", 0) != 0) {
            std::cerr << "SDHOST_MANAGER=relaunch_pending_event|package=" << package << '\n';
            std::vector<std::string> req = {"--package", package};
            if (!try_zygote_launch(req))
              launch(std::move(req));
          }
        } else if (!was_tombstoned) {
          // Drop stale cross-app intents after an unexpected main-process crash
          // so a later manual launch does not replay a failing handoff.
          auto &q = pit->second;
          q.erase(std::remove_if(q.begin(), q.end(), is_activity_only_host_event), q.end());
          if (q.empty())
            pending_host_events.erase(pit);
        }
      }
    }
    reap_idle_headless_entries();
  }
  if (!package.empty()) {
    bool any_live = false;
    for (const auto &[k, e] : entries)
      if (!e.cleaned && e.record.value("package", "") == package && alive(e.record))
        any_live = true;
    if (!any_live) {
      cancel_freeze_timer(package);
      last_resume_event_us.erase(package);
      cancel_ongoing_host_notifications(package);
      clear_mpris_for_package(package);
    } else
      evaluate_freeze(package);
  }
}

static bool write_cgroup_value(const std::string &path, const std::string &val) {
  int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  ssize_t n = write(fd, val.data(), val.size());
  close(fd);
  return n == static_cast<ssize_t>(val.size());
}

static bool ensure_instance_cgroup(Entry &e, const std::string &instance_key) {
  const auto &caps = sd_kernel_caps();
  if (!caps.has_cgroup_v2_freeze || caps.cgroup_v2_freeze_path.empty())
    return false;
  if (!e.record.contains("pid") || !e.record.at("pid").is_number_integer())
    return false;
  pid_t pid = e.record.at("pid").get<pid_t>();
  if (pid <= 1)
    return false;
  fs::path parent = fs::path(caps.cgroup_v2_freeze_path).parent_path();
  fs::path app_cg;
  if (!e.cgroup_dir.empty()) {
    app_cg = e.cgroup_dir;
  } else {
    // Per-generation leaf cgroup keeps process trees (including setsid/setpgid
    // descendants) contained and avoids colliding with an immediate relaunch.
    std::string safe_key = instance_key;
    for (char &ch : safe_key) {
      if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '_' || ch == '-'))
        ch = '_';
    }
    if (safe_key.size() > 72) {
      safe_key = safe_key.substr(0, 48) + "-" + sha(instance_key).substr(0, 16);
    }
    std::string lid = e.record.value("launch_id", "");
    std::string suffix = lid.empty() ? "" : ("-" + lid.substr(0, std::min<size_t>(12, lid.size())));
    app_cg = parent / ("saildroid-inst-" + safe_key + suffix);
  }
  std::error_code ec;
  bool created_dir = false;
  if (!fs::exists(app_cg, ec)) {
    if (!fs::create_directory(app_cg, ec))
      return false;
    created_dir = true;
  }
  std::string procs_file = (app_cg / "cgroup.procs").string();
  if (!write_cgroup_value(procs_file, std::to_string(pid))) {
    if (created_dir) rmdir(app_cg.c_str());
    return false;
  }
  if (getpgid(pid) == pid) {
    for (auto &ent : fs::directory_iterator("/proc", ec)) {
      std::string name = ent.path().filename().string();
      if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos)
        continue;
      pid_t member = static_cast<pid_t>(std::strtol(name.c_str(), nullptr, 10));
      if (member <= 1 || member == pid || member == getpid())
        continue;
      if (getpgid(member) == pid) {
        (void)write_cgroup_value(procs_file, std::to_string(member));
      }
    }
  }
  e.cgroup_dir = app_cg.string();
  e.record["cgroup_dir"] = e.cgroup_dir;
  return true;
}

static bool try_cgroup_freeze_entry(Entry &e, const std::string &instance_key) {
  if (!ensure_instance_cgroup(e, instance_key))
    return false;
  fs::path app_cg(e.cgroup_dir);
  std::string freeze_file = (app_cg / "cgroup.freeze").string();
  if (!write_cgroup_value(freeze_file, "1")) {
    return false;
  }
  e.cgroup_freeze_file = freeze_file;
  e.record["cgroup_freeze_file"] = freeze_file;
  return true;
}

static void freeze_entry(Entry &e, const std::string &instance_key) {
  if (try_cgroup_freeze_entry(e, instance_key)) {
    e.record["freeze_backend"] = "cgroup-v2";
  } else {
    e.cgroup_freeze_file.clear();
    e.record.erase("cgroup_freeze_file");
    signal_owned(e.record, SIGSTOP);
    e.record["freeze_backend"] = "sigstop";
  }
  e.frozen = true;
  e.record["frozen"] = true;
}

static void thaw_entry(Entry &e) {
  std::string cg_file = e.cgroup_freeze_file;
  if (cg_file.empty() && e.record.contains("cgroup_freeze_file") &&
      e.record.at("cgroup_freeze_file").is_string()) {
    cg_file = e.record.at("cgroup_freeze_file").get<std::string>();
  }
  if (!cg_file.empty()) {
    bool thawed = write_cgroup_value(cg_file, "0");
    std::error_code ec;
    if (thawed || !fs::exists(cg_file, ec)) {
      e.cgroup_freeze_file.clear();
      e.record.erase("cgroup_freeze_file");
      fs::path cg_dir = fs::path(cg_file).parent_path();
      if (!alive(e.record) &&
          cg_dir.filename().string().rfind("saildroid-inst-", 0) == 0) {
        rmdir(cg_dir.c_str());
      }
    }
  }
  signal_owned(e.record, SIGCONT);
  e.frozen = false;
  e.record["frozen"] = false;
}

static std::string format_power_event(const char *kind) {
  return std::string("event ") + kind + ":" + std::to_string(host_power_seq) +
         ":" + (host_display_interactive ? "1" : "0") + ":" +
         (host_tklock_locked ? "1" : "0");
}

static void dispatch_family_resume_event(const std::string &package, bool force) {
  if (is_unfreezable_package(package))
    return;
  gint64 now = g_get_monotonic_time();
  if (!force) {
    auto it = last_resume_event_us.find(package);
    if (it != last_resume_event_us.end() && (now - it->second) < 500000)
      return;
  }
  std::vector<Json> targets;
  for (const auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package || !alive(e.record))
      continue;
    if (e.record.value("role", "") == "broker" ||
        e.record.value("close_requested", false) ||
        e.record.value("state", "") != "art-running")
      continue;
    targets.push_back(e.record);
  }
  if (targets.empty())
    return;
  last_resume_event_us[package] = now;
  std::string verb = format_power_event("host_resume");
  for (auto &rec : targets) {
    dispatch_control_async(std::move(rec), verb, nullptr);
  }
}

static bool parse_mce_display_interactive(const char *state, bool &out) {
  if (!state)
    return false;
  if (!strcmp(state, "on") || !strcmp(state, "dim") || !strcmp(state, "power up")) {
    out = true;
    return true;
  }
  if (!strcmp(state, "off") || !strcmp(state, "lpm_on") ||
      !strcmp(state, "lpm_off") || !strcmp(state, "power down")) {
    out = false;
    return true;
  }
  return false;
}

static bool parse_mce_tklock_locked(const char *mode, bool &out) {
  if (!mode)
    return false;
  if (!strcmp(mode, "unlocked")) {
    out = false;
    return true;
  }
  if (!strcmp(mode, "locked") || !strncmp(mode, "locked-", 7)) {
    out = true;
    return true;
  }
  return false;
}

static void update_host_power_state(bool interactive, bool locked) {
  if (interactive == host_display_interactive && locked == host_tklock_locked)
    return;
  bool prev_interactive = host_display_interactive;
  host_display_interactive = interactive;
  host_tklock_locked = locked;
  ++host_power_seq;
  std::cerr << "SDHOST_MANAGER=power_state|interactive="
            << (interactive ? 1 : 0) << "|locked=" << (locked ? 1 : 0)
            << "|seq=" << host_power_seq << '\n';
  if (interactive != prev_interactive) {
    for (auto &[k, e] : entries) {
      if (e.cleaned || !e.frozen || !alive(e.record))
        continue;
      if (!interactive) {
        if (e.wayland_watch) {
          g_source_remove(e.wayland_watch);
          e.wayland_watch = 0;
        }
      } else if (e.wayland_fd >= 0 && !e.wayland_watch) {
        e.wayland_watch = g_unix_fd_add_full(
            G_PRIORITY_DEFAULT, e.wayland_fd,
            static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
            on_wayland_wake,
            new WatchToken{k, e.record.value("launch_id", "")},
            delete_watch_token);
      }
    }
  }
  std::string verb = format_power_event("host_power");
  for (const auto &[k, e] : entries) {
    // Never wake frozen background families on display/lock transitions; they
    // receive the current state via host_resume when brought to foreground.
    if (e.cleaned || e.frozen || !alive(e.record))
      continue;
    if (e.record.value("role", "") == "broker" ||
        e.record.value("close_requested", false) ||
        e.record.value("state", "") != "art-running")
      continue;
    dispatch_control_async(e.record, verb, nullptr);
  }
}

static void on_mce_signal(GDBusConnection *, const gchar *, const gchar *,
                          const gchar *, const gchar *signal_name,
                          GVariant *parameters, gpointer) {
  if (!signal_name || !parameters ||
      !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(s)")))
    return;
  const char *value = nullptr;
  g_variant_get(parameters, "(&s)", &value);
  if (!strcmp(signal_name, "display_status_ind")) {
    bool interactive = host_display_interactive;
    if (parse_mce_display_interactive(value, interactive))
      update_host_power_state(interactive, host_tklock_locked);
  } else if (!strcmp(signal_name, "tklock_mode_ind")) {
    bool locked = host_tklock_locked;
    if (parse_mce_tklock_locked(value, locked))
      update_host_power_state(host_display_interactive, locked);
  }
}

static void init_mce_power_monitor() {
  GError *err = nullptr;
  system_bus_conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
  if (!system_bus_conn) {
    g_clear_error(&err);
    return;
  }
  g_dbus_connection_signal_subscribe(
      system_bus_conn, "com.nokia.mce", "com.nokia.mce.signal",
      "display_status_ind", "/com/nokia/mce/signal", nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, on_mce_signal, nullptr, nullptr);
  g_dbus_connection_signal_subscribe(
      system_bus_conn, "com.nokia.mce", "com.nokia.mce.signal",
      "tklock_mode_ind", "/com/nokia/mce/signal", nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, on_mce_signal, nullptr, nullptr);
  GVariant *owner = g_dbus_connection_call_sync(
      system_bus_conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "GetNameOwner",
      g_variant_new("(s)", "com.nokia.mce"), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &err);
  if (!owner) {
    g_clear_error(&err);
    return;
  }
  g_variant_unref(owner);
  GVariant *disp = g_dbus_connection_call_sync(
      system_bus_conn, "com.nokia.mce", "/com/nokia/mce/request",
      "com.nokia.mce.request", "get_display_status", nullptr,
      G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &err);
  if (disp) {
    const char *v = nullptr;
    g_variant_get(disp, "(&s)", &v);
    parse_mce_display_interactive(v, host_display_interactive);
    g_variant_unref(disp);
  } else {
    g_clear_error(&err);
  }
  GVariant *lock = g_dbus_connection_call_sync(
      system_bus_conn, "com.nokia.mce", "/com/nokia/mce/request",
      "com.nokia.mce.request", "get_tklock_mode", nullptr,
      G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &err);
  if (lock) {
    const char *v = nullptr;
    g_variant_get(lock, "(&s)", &v);
    parse_mce_tklock_locked(v, host_tklock_locked);
    g_variant_unref(lock);
  } else {
    g_clear_error(&err);
  }
}

static void thaw_family(const std::string &package, const char *reason,
                        bool foreground_transition) {
  if (package.empty())
    return;
  bool had_timer = freeze_timers.count(package) > 0;
  cancel_freeze_timer(package);
  gint64 now = g_get_monotonic_time();
  bool is_wl_wake = !strcmp(reason, "wayland-event");
  gint64 cooldown = thaw_cooldown_us();
  if (is_wl_wake) {
    // Background Wayland wakes only need enough time for sdwindow to drain the
    // socket (and send WindowEvent visibility=1 if tapped to foreground).
    // Never hold background map/video families unfrozen for 30s on streak!
    const char *explicit_thaw = getenv("SAILDROID_THAW_COOLDOWN_MS");
    gint64 base_drain = (explicit_thaw && *explicit_thaw) ? cooldown : 500000;
    int max_streak = 0;
    for (auto &[key, e] : entries) {
      if (e.cleaned || e.record.value("package", "") != package)
        continue;
      if (e.frozen) {
        if (e.last_frozen_us > 0 && (now - e.last_frozen_us) < 10LL * 1000 * 1000)
          e.wayland_wake_streak = std::min(e.wayland_wake_streak + 1, 3);
        else
          e.wayland_wake_streak = 0;
        if (e.wayland_wake_streak > max_streak)
          max_streak = e.wayland_wake_streak;
      }
    }
    cooldown = std::min<gint64>(1500000, base_drain + static_cast<gint64>(max_streak) * 250000);
  }
  bool any_thawed = false;
  for (auto &[key, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package)
      continue;
    if (foreground_transition)
      e.wayland_wake_streak = 0;
    if (e.wayland_watch) {
      g_source_remove(e.wayland_watch);
      e.wayland_watch = 0;
    }
    if (!alive(e.record))
      continue;
    if (e.frozen) {
      thaw_entry(e);
      if (foreground_transition) {
        e.deep_trimmed = false;
        e.record["memory_trimmed"] = false;
      }
      e.temp_thaw_until_us = now + cooldown;
      publish(key, false);
      any_thawed = true;
    } else if (had_timer || !strcmp(reason, "wayland-event")) {
      if (foreground_transition) {
        e.deep_trimmed = false;
        e.record["memory_trimmed"] = false;
      }
      e.temp_thaw_until_us = std::max(e.temp_thaw_until_us, now + cooldown);
    }
  }
  if (any_thawed) {
    std::cerr << "SDHOST_MANAGER=family_thawed|package=" << package
              << "|reason=" << reason << '\n';
  }
  if (foreground_transition) {
    apply_family_tier(package, TIER_FOREGROUND_UI);
    dispatch_family_resume_event(package, any_thawed);
  } else if (is_wl_wake && any_thawed) {
    apply_family_tier(package, TIER_BACKGROUND);
  }
  if (any_thawed || had_timer || !strcmp(reason, "wayland-event")) {
    evaluate_freeze(package);
  }
}

static void evaluate_freeze(const std::string &package) {
  if (is_unfreezable_package(package))
    return;
  gint64 now = g_get_monotonic_time();
  gint64 cooldown = freeze_cooldown_us();
  gint64 cover_fallback = freeze_cover_fallback_us();

  std::vector<std::string> family_keys;
  bool has_window = false;
  bool all_already_frozen = true;
  gint64 wait_until_us = 0;

  auto pending_it = pending_child_until_us.find(package);
  if (pending_it != pending_child_until_us.end()) {
    if (pending_it->second > now)
      wait_until_us = std::max(wait_until_us, pending_it->second);
    else
      pending_child_until_us.erase(pending_it);
  }

  for (auto &[key, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package)
      continue;
    if (!alive(e.record))
      continue;
    family_keys.push_back(key);
    if (!e.frozen)
      all_already_frozen = false;
    std::string role = e.record.value("role", "");
    if (role == "broker")
      return;
    if (e.record.value("state", "") != "art-running")
      return;
    if (e.heavy || e.record.value("close_requested", false))
      return;
    if (e.gpu_busy || e.wake_lock_held || e.audio_active || e.foreground_service)
      return;
    if (e.permission_prompt_until_us > now)
      wait_until_us = std::max(wait_until_us, e.permission_prompt_until_us);
    else if (e.permission_prompt_until_us != 0) {
      e.permission_prompt_until_us = 0;
      e.record["permission_prompt"] = false;
    }
    if (e.temp_thaw_until_us > now)
      wait_until_us = std::max(wait_until_us, e.temp_thaw_until_us);
    if (is_window_entry(e)) {
      has_window = true;
      // The native startup icon can be mapped while Android is still drawing.
      if (!e.record.value("first_frame_seen", false) ||
          !is_entry_backgrounded(e) || e.background_since_us <= 0)
        return;
      if (e.record.value("window_mapped", false) && e.wayland_fd < 0)
        return;
      gint64 required = e.cover_ready ? cooldown : std::max(cooldown, cover_fallback);
      gint64 ready_at = e.background_since_us + required;
      if (ready_at > now)
        wait_until_us = std::max(wait_until_us, ready_at);
    }
  }

  if (family_keys.empty() || !has_window || all_already_frozen)
    return;

  if (wait_until_us > now) {
    guint delay_ms = static_cast<guint>((wait_until_us - now + 999) / 1000);
    if (delay_ms < 1)
      delay_ms = 1;
    schedule_freeze_eval(package, delay_ms);
    return;
  }

  // Pre-freeze Wayland socket check: abort if any compositor event is queued.
  for (const auto &key : family_keys) {
    auto &e = entries.at(key);
    if (e.wayland_fd >= 0) {
      struct pollfd pfd {
        e.wayland_fd, POLLIN, 0
      };
      int pr = poll(&pfd, 1, 0);
      if (pr != 0) {
        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
          close(e.wayland_fd);
          e.wayland_fd = -1;
          return;
        }
        gint64 drain_us = std::min<gint64>(thaw_cooldown_us(), 350000);
        e.temp_thaw_until_us = now + drain_us;
        schedule_freeze_eval(package, static_cast<guint>((drain_us + 999) / 1000));
        return;
      }
    }
  }

  cancel_freeze_timer(package);
  size_t frozen_count = 0;
  for (const auto &key : family_keys) {
    auto &e = entries.at(key);
    if (e.cleaned || !alive(e.record))
      continue;
    freeze_entry(e, key);
    e.last_frozen_us = now;
    if (host_display_interactive && e.wayland_fd >= 0 && !e.wayland_watch) {
      e.wayland_watch = g_unix_fd_add_full(
          G_PRIORITY_DEFAULT, e.wayland_fd,
          static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
          on_wayland_wake,
          new WatchToken{key, e.record.value("launch_id", "")},
          delete_watch_token);
    }
    publish(key, false);
    ++frozen_count;
  }
  if (frozen_count > 0) {
    std::cerr << "SDHOST_MANAGER=family_frozen|package=" << package
              << "|entries=" << frozen_count << '\n';
  }
}

static bool arm_app_tombstone_marker(const std::string &package) {
  if (!valid_package(package))
    return false;
  fs::path cache_dir = apps_dir() / package / "data/cache";
  std::error_code ec;
  if (!fs::exists(cache_dir, ec)) {
    fs::create_directories(cache_dir, ec);
  }
  struct stat st{};
  if (lstat(cache_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != getuid())
    return false;
  fs::path snap = cache_dir / ".saildroid-tombstone-v1.bin";
  struct stat sst{};
  if (lstat(snap.c_str(), &sst) != 0 || !S_ISREG(sst.st_mode) ||
      sst.st_uid != getuid())
    return false;
  fs::path armed = cache_dir / ".saildroid-tombstone-armed";
  int fd = open(armed.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0)
    return false;
  close(fd);
  return true;
}

static int reclaim_background_memory(gint64 explicit_target_mb, bool allow_tombstone) {
  SdHostMemoryThresholds mem_t = sd_compute_host_memory_thresholds(sd_read_meminfo());
  gint64 trim_floor_mb = std::max<gint64>(
      explicit_target_mb, env_ms("SAILDROID_LOWMEM_TRIM_MB", mem_t.trim_floor_mb));
  gint64 tombstone_floor_mb =
      env_ms("SAILDROID_LOWMEM_TOMBSTONE_MB", mem_t.tombstone_floor_mb);
  gint64 avail_mb = mem_t.ram_avail_mb;
  gint64 eff_avail_mb = mem_t.effective_avail_mb;
  if (eff_avail_mb >= trim_floor_mb && avail_mb >= mem_t.critical_ram_floor_mb)
    return 0;

  int actions = 0;

  // Step 1: Retire orphaned or disposable (:sandboxed_process*) background service
  // processes of frozen families while preserving bound services (e.g. :MSF) whose
  // parent activity process is still alive and frozen (0% CPU).
  std::vector<std::string> idle_services;
  for (const auto &[k, e] : entries) {
    if (e.cleaned || !e.frozen || e.record.value("role", "") != "service")
      continue;
    if (e.foreground_service || e.audio_active || e.wake_lock_held || e.gpu_busy)
      continue;
    if (!alive(e.record))
      continue;
    std::string svc_pkg = e.record.value("package", "");
    std::string owner_lid = e.record.value("owner_launch_id", "");
    std::string proc_name = e.record.value("process", "");
    bool disposable_child =
        proc_name.find(":sandboxed_process") != std::string::npos ||
        proc_name.find(":privileged_process") != std::string::npos;
    bool owner_alive =
        find_live_activity_owner(svc_pkg, owner_lid) != entries.end();
    if (owner_alive && !disposable_child)
      continue;
    idle_services.push_back(k);
  }
  for (const auto &svc_key : idle_services) {
    auto it = entries.find(svc_key);
    if (it == entries.end() || it->second.cleaned || it->second.reclaim_in_flight)
      continue;
    it->second.record["close_requested"] = true;
    it->second.reclaim_in_flight = true;
    thaw_entry(it->second);
    Json rec_copy = it->second.record;
    std::string lid = rec_copy.value("launch_id", "");
    push_retiring_family(rec_copy, g_get_monotonic_time() + 3000000,
                         it->second.cgroup_dir, true);
    ensure_retiring_timer();
    if (!dispatch_control_async(rec_copy, "close", [svc_key, lid, rec_copy](bool ok) {
          auto eit = entries.find(svc_key);
          if (eit != entries.end() && !eit->second.cleaned &&
              eit->second.record.value("launch_id", "") == lid) {
            eit->second.reclaim_in_flight = false;
            if (!ok) signal_owned(eit->second.record, SIGTERM);
          } else if (!ok) {
            signal_owned(rec_copy, SIGTERM);
          }
        })) {
      it->second.reclaim_in_flight = false;
      signal_owned(it->second.record, SIGTERM);
    }
    ++actions;
  }

  // Step 2 (Tier A): Deep-trim oldest LRU frozen background apps while keeping them resident!
  struct Candidate {
    std::string key;
    std::string package;
    gint64 bg_since;
    bool trimmed;
  };
  std::vector<Candidate> candidates;
  for (const auto &[k, e] : entries) {
    std::string pkg = e.record.value("package", "");
    if (e.cleaned || !e.frozen || is_unfreezable_package(pkg))
      continue;
    if (e.record.value("role", "") != "activity" || !alive(e.record))
      continue;
    if (e.foreground_service || e.audio_active || e.wake_lock_held || e.gpu_busy)
      continue;
    candidates.push_back({k, pkg, e.background_since_us, e.deep_trimmed});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate &lhs, const Candidate &rhs) {
              return lhs.bg_since < rhs.bg_since;
            });

  for (const auto &cand : candidates) {
    if (cand.trimmed)
      continue;
    auto it = entries.find(cand.key);
    if (it == entries.end() || it->second.cleaned || it->second.reclaim_in_flight)
      continue;
    it->second.reclaim_in_flight = true;
    thaw_family(cand.package, "lowmem-tier-a-trim", false);
    Json rec_copy = it->second.record;
    std::string key = cand.key;
    std::string pkg = cand.package;
    std::string lid = rec_copy.value("launch_id", "");
    gint64 swap_free_mb = mem_t.swap_free_mb;
    bool dispatched = dispatch_control_async(
        std::move(rec_copy), "trim 80",
        [key, pkg, lid, avail_mb, eff_avail_mb, swap_free_mb, trim_floor_mb](bool ok) {
          auto eit = entries.find(key);
          if (eit == entries.end() || eit->second.cleaned ||
              eit->second.record.value("launch_id", "") != lid)
            return;
          eit->second.reclaim_in_flight = false;
          if (ok) {
            eit->second.deep_trimmed = true;
            eit->second.record["memory_trimmed"] = true;
            publish(key, false);
            std::cerr << "SDHOST_MANAGER=lowmem_trimmed|package=" << pkg
                      << "|avail_mb=" << avail_mb
                      << "|eff_avail_mb=" << eff_avail_mb
                      << "|swap_free_mb=" << swap_free_mb
                      << "|trim_floor_mb=" << trim_floor_mb << '\n';
          }
        });
    if (dispatched) {
      ++actions;
    } else {
      it->second.reclaim_in_flight = false;
    }
    if (explicit_target_mb <= 0)
      break; // Pace background trims one family per tick unless explicitly requested.
  }

  // Step 3 (Tier B Emergency Tombstone): Only when effective headroom < tombstone_floor_mb
  // (or physical RAM drops below critical floor) and an already-trimmed frozen app can hibernate cleanly.
  mem_t = sd_compute_host_memory_thresholds(sd_read_meminfo());
  avail_mb = mem_t.ram_avail_mb;
  eff_avail_mb = mem_t.effective_avail_mb;
  bool critical_ram = avail_mb < mem_t.critical_ram_floor_mb;
  if (allow_tombstone && actions == 0 &&
      (eff_avail_mb < tombstone_floor_mb || critical_ram) &&
      candidates.size() >= 1) {
    for (const auto &oldest : candidates) {
      auto it = entries.find(oldest.key);
      if (it == entries.end() || it->second.cleaned || !it->second.deep_trimmed ||
          it->second.reclaim_in_flight)
        continue;
      bool armed = arm_app_tombstone_marker(oldest.package);
      if (!armed && !critical_ram)
        continue;
      it->second.tombstoned = armed;
      it->second.record["tombstoned"] = armed;
      it->second.record["close_requested"] = true;
      it->second.reclaim_in_flight = true;
      thaw_family(oldest.package, "lowmem-tier-b-tombstone", false);
      Json rec_copy = it->second.record;
      std::string key = oldest.key;
      std::string lid = rec_copy.value("launch_id", "");
      push_retiring_family(rec_copy, g_get_monotonic_time() + 3000000,
                           it->second.cgroup_dir, true);
      ensure_retiring_timer();
      if (!dispatch_control_async(rec_copy, "close", [key, lid, rec_copy](bool ok) {
            auto eit = entries.find(key);
            if (eit != entries.end() && !eit->second.cleaned &&
                eit->second.record.value("launch_id", "") == lid) {
              eit->second.reclaim_in_flight = false;
              if (!ok) {
                signal_owned(eit->second.record, SIGCONT);
                signal_owned(eit->second.record, SIGTERM);
              }
            } else if (!ok) {
              signal_owned(rec_copy, SIGCONT);
              signal_owned(rec_copy, SIGTERM);
            }
          })) {
        it->second.reclaim_in_flight = false;
        signal_owned(it->second.record, SIGCONT);
        signal_owned(it->second.record, SIGTERM);
      }
      std::cerr << "SDHOST_MANAGER=lowmem_tombstoned|package=" << oldest.package
                << "|armed=" << (armed ? "true" : "false")
                << "|avail_mb=" << avail_mb
                << "|eff_avail_mb=" << eff_avail_mb
                << "|swap_free_mb=" << mem_t.swap_free_mb
                << "|tombstone_floor_mb=" << tombstone_floor_mb << '\n';
      ++actions;
      break;
    }
  }
  return actions;
}

static int reclaim_foreground_memory() {
  SdHostMemoryThresholds mem_t = sd_compute_host_memory_thresholds(sd_read_meminfo());
  int level = sd_foreground_trim_level(mem_t);
  gint64 now = g_get_monotonic_time();
  SdFgTrimConfig cfg{};
  cfg.critical_cooldown_us =
      env_ms("SAILDROID_FG_TRIM_CRITICAL_COOLDOWN_MS", 30000) * 1000;
  cfg.low_cooldown_us =
      env_ms("SAILDROID_FG_TRIM_LOW_COOLDOWN_MS", 60000) * 1000;
  cfg.escalate_cooldown_us =
      env_ms("SAILDROID_FG_TRIM_ESCALATE_COOLDOWN_MS", 5000) * 1000;
  int actions = 0;
  for (auto &[k, e] : entries) {
    bool reset_streak = false;
    if (level <= 0) {
      sd_should_dispatch_fg_trim(e.fg_trim, mem_t, level, now, cfg, &reset_streak);
      continue;
    }
    std::string pkg = e.record.value("package", "");
    if (e.cleaned || e.frozen || e.fg_trim_in_flight || is_unfreezable_package(pkg))
      continue;
    std::string role = e.record.value("role", "");
    bool is_fg_target = false;
    if (role == "activity") {
      is_fg_target = !is_entry_backgrounded(e);
    } else if (role == "service" && !e.record.value("activity_component", "").empty()) {
      auto owner_it = find_live_activity_owner(pkg, e.record.value("owner_launch_id", ""));
      bool owner_fg = owner_it != entries.end() && !owner_it->second.cleaned &&
                      !owner_it->second.frozen && !is_entry_backgrounded(owner_it->second);
      is_fg_target = owner_fg && !is_entry_backgrounded(e);
    }
    if (!is_fg_target || !alive(e.record))
      continue;
    if (e.record.value("state", "") != "art-running")
      continue;
    if (!e.record.contains("socket") || !e.record.at("socket").is_string() ||
        e.record.at("socket").get<std::string>().empty())
      continue;
    if (!sd_should_dispatch_fg_trim(e.fg_trim, mem_t, level, now, cfg, &reset_streak))
      continue;
    e.fg_trim_in_flight = true;
    Json rec_copy = e.record;
    std::string key = k;
    std::string lid = rec_copy.value("launch_id", "");
    gint64 ram_avail_mb = mem_t.ram_avail_mb;
    gint64 eff_avail_mb = mem_t.effective_avail_mb;
    gint64 swap_free_mb = mem_t.swap_free_mb;
    if (dispatch_control_async(
            std::move(rec_copy), "trim " + std::to_string(level),
            [key, pkg, lid, level, ram_avail_mb, eff_avail_mb, swap_free_mb, now,
             reset_streak](bool ok) {
              auto eit = entries.find(key);
              if (eit == entries.end() || eit->second.cleaned ||
                  eit->second.record.value("launch_id", "") != lid)
                return;
              eit->second.fg_trim_in_flight = false;
              sd_record_fg_trim(eit->second.fg_trim, level, ram_avail_mb, now,
                                ok ? reset_streak : false);
              if (ok) {
                std::cerr << "SDHOST_MANAGER=lowmem_fg_trimmed|package=" << pkg
                          << "|level=" << level
                          << "|streak=" << eit->second.fg_trim.streak
                          << "|avail_mb=" << ram_avail_mb
                          << "|eff_avail_mb=" << eff_avail_mb
                          << "|swap_free_mb=" << swap_free_mb << '\n';
              }
            })) {
      ++actions;
    } else {
      e.fg_trim_in_flight = false;
    }
  }
  return actions;
}

static void reap_idle_headless_entries() {
  const gint64 idle_us = env_ms("SAILDROID_HEADLESS_IDLE_MS", 30000) * 1000;
  if (idle_us <= 0)
    return;
  const gint64 fast_idle_us = std::min<gint64>(idle_us, 5000000);
  const gint64 now = g_get_monotonic_time();
  bool any_ui_live = false;
  for (const auto &[k, e] : entries) {
    if (e.cleaned || !alive(e.record))
      continue;
    std::string pkg = e.record.value("package", "");
    if (pkg == "org.saildroid.binder" || pkg == "org.saildroid.manager")
      continue;
    if (e.record.value("role", "") == "activity") {
      any_ui_live = true;
      break;
    }
  }
  std::vector<std::string> to_close;
  for (auto &[k, e] : entries) {
    if (e.cleaned || !alive(e.record))
      continue;
    if (e.record.value("role", "") != "service" ||
        !e.record.value("headless", false) ||
        !e.record.value("owner_launch_id", "").empty() ||
        e.record.value("close_requested", false))
      continue;
    std::string pkg = e.record.value("package", "");
    if (is_persistent_gms_package(pkg) || pkg == "org.saildroid.binder" ||
        pkg == "org.saildroid.manager")
      continue;
    if (e.foreground_service || e.audio_active || e.wake_lock_held ||
        e.gpu_busy || e.record.value("window_mapped", false))
      continue;
    if (e.headless_last_active_us <= 0)
      e.headless_last_active_us = now;
    gint64 idle_for = now - e.headless_last_active_us;
    bool caller_exited = !e.headless_caller_pkg.empty() &&
                         find_live_activity_owner(e.headless_caller_pkg) == entries.end();
    gint64 limit = (!any_ui_live || caller_exited) ? fast_idle_us : idle_us;
    if (idle_for >= limit) {
      to_close.push_back(k);
    }
  }
  for (const auto &k : to_close) {
    auto it = entries.find(k);
    if (it == entries.end() || it->second.cleaned ||
        it->second.record.value("close_requested", false))
      continue;
    auto &e = it->second;
    std::string pkg = e.record.value("package", "");
    if (e.frozen)
      thaw_entry(e);
    e.record["close_requested"] = true;
    e.record["state"] = "closing";
    publish(k, false);
    Json rec_copy = e.record;
    std::string lid = rec_copy.value("launch_id", "");
    push_retiring_family(rec_copy, now + 3000000, e.cgroup_dir, true);
    ensure_retiring_timer();
    std::cerr << "SDHOST_MANAGER=headless_idle_retired|package=" << pkg
              << "|key=" << k << "|ui_live=" << (any_ui_live ? 1 : 0) << '\n';
    if (!dispatch_control_async(rec_copy, "close", [k, lid, rec_copy](bool ok) {
          if (!ok) {
            auto eit = entries.find(k);
            if (eit != entries.end() && !eit->second.cleaned &&
                eit->second.record.value("launch_id", "") == lid) {
              signal_owned(eit->second.record, SIGTERM);
            } else {
              signal_owned(rec_copy, SIGTERM);
            }
          }
        })) {
      signal_owned(e.record, SIGTERM);
    }
  }
}

static gboolean memory_pressure_monitor(gpointer) {
  try {
    prune_retired_entries(g_get_monotonic_time());
    reap_idle_headless_entries();
    bool any_frozen_app = false;
    for (const auto &[k, e] : entries) {
      if (!e.cleaned && e.frozen && e.record.value("role", "") == "activity") {
        any_frozen_app = true;
        break;
      }
    }
    int bg_actions = 0;
    if (any_frozen_app) {
      bg_actions = reclaim_background_memory(0, true);
    }
    reclaim_idle_zygote_if_low_mem();
    if (bg_actions == 0) {
      reclaim_foreground_memory();
    }
  } catch (const std::exception &ex) {
    std::cerr << "SDHOST_MANAGER=lowmem_monitor_error|" << ex.what() << '\n';
  }
  return G_SOURCE_CONTINUE;
}

static bool host_notifications_available() {
  if (!connection)
    return false;
  if (host_notif_available_cache >= 0)
    return host_notif_available_cache == 1;
  GError *e = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", "org.freedesktop.Notifications"),
      G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &e);
  if (res) {
    gboolean owned = FALSE;
    g_variant_get(res, "(b)", &owned);
    g_variant_unref(res);
    host_notif_available_cache = owned ? 1 : 0;
    return owned != FALSE;
  }
  g_clear_error(&e);
  host_notif_available_cache = 0;
  return false;
}

static bool path_has_dir_prefix(const std::string &canon, const std::string &prefix) {
  if (prefix.empty() || canon.size() < prefix.size())
    return false;
  if (canon.compare(0, prefix.size(), prefix) != 0)
    return false;
  return canon.size() == prefix.size() || canon[prefix.size()] == '/';
}

static bool valid_notif_icon_path(const std::string &path, const std::string &owner_pkg = "") {
  if (path.empty() || path.size() > 512)
    return false;
  if (path.find("..") != std::string::npos || path.find('\n') != std::string::npos)
    return false;
  if (path.rfind("icon-", 0) == 0 && path.find('/') == std::string::npos) {
    return true;
  }
  if (path[0] != '/')
    return false;
  std::error_code ec;
  fs::path canon_p = fs::canonical(path, ec);
  if (ec)
    return false;
  std::string canon = canon_p.string();
  std::string run_prefix = (runtime_dir() / "notif-icons").string();
  if (path_has_dir_prefix(canon, run_prefix) ||
      path_has_dir_prefix(canon, "/usr/share/icons")) {
    return true;
  }
  const std::string apps_root = apps_dir().string();
  if (!owner_pkg.empty()) {
    std::string pkg_prefix = (apps_dir() / owner_pkg).string();
    if (path_has_dir_prefix(canon, pkg_prefix))
      return true;
  } else if (path_has_dir_prefix(canon, apps_root)) {
    return true;
  }
  return false;
}

static std::string sanitize_notif_text(const std::string &raw, size_t max_len) {
  std::string out;
  out.reserve(std::min(raw.size(), max_len));
  for (size_t i = 0; i < raw.size() && out.size() < max_len; ++i) {
    unsigned char ch = static_cast<unsigned char>(raw[i]);
    if (ch == '\0')
      continue;
    if (ch < 0x20 && ch != '\n' && ch != '\t')
      out.push_back(' ');
    else
      out.push_back(static_cast<char>(ch));
  }
  return out;
}

static bool send_host_event_now(const std::string &package,
                                const std::string &payload,
                                const std::string &preferred_instance = "") {
  if (payload.empty() || payload.size() > 14000 ||
      payload.find('\n') != std::string::npos)
    return false;
  const bool activity_only = is_activity_only_host_event(payload);
  auto act_it = entries.end();
  if (!preferred_instance.empty()) {
    auto pref = entries.find(preferred_instance);
    if (pref != entries.end() && !pref->second.cleaned &&
        alive(pref->second.record) &&
        pref->second.record.value("package", "") == package &&
        pref->second.record.value("role", "") == "activity") {
      act_it = pref;
    }
  }
  if (act_it == entries.end())
    act_it = find_live_activity_owner(package);
  if (act_it != entries.end() && !act_it->second.cleaned &&
      alive(act_it->second.record) &&
      act_it->second.record.value("role", "") == "activity" &&
      !act_it->second.record.value("close_requested", false) &&
      (!activity_only || act_it->second.record.value("state", "") == "art-running")) {
    try {
      thaw_family(package, "host-event", false);
      std::string reply = control(act_it->second.record, "event " + payload);
      if (reply.rfind("delivered", 0) == 0)
        return true;
    } catch (...) {
    }
  }
  if (activity_only)
    return false;
  for (auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package || !alive(e.record) ||
        e.record.value("close_requested", false))
      continue;
    try {
      thaw_family(package, "host-event-svc", false);
      std::string reply = control(e.record, "event " + payload);
      if (reply.rfind("delivered", 0) == 0)
        return true;
    } catch (...) {
    }
  }
  return false;
}

static void queue_or_send_host_event(const std::string &package,
                                     const std::string &payload,
                                     bool launch_if_absent,
                                     const std::string &preferred_instance = "") {
  if (send_host_event_now(package, payload, preferred_instance))
    return;
  auto &q = pending_host_events[package];
  if (q.size() >= 16)
    q.erase(q.begin());
  q.push_back(payload);
  if (launch_if_absent && valid_package(package) &&
      package.rfind("org.saildroid.", 0) != 0) {
    auto act_it = entries.find(package);
    if (act_it != entries.end() && act_it->second.tombstoned) {
      act_it->second.tombstoned = false;
      act_it->second.record["tombstoned"] = false;
      // Preserve .saildroid-tombstone-armed when cold-relaunching so the app restores its stack;
      // only drop it if the previous instance is still alive and didn't exit yet.
      if (!act_it->second.cleaned && alive(act_it->second.record))
        clear_app_tombstone_armed_if_live(package);
    }
    bool has_live_activity = act_it != entries.end() && !act_it->second.cleaned &&
                             alive(act_it->second.record) &&
                             act_it->second.record.value("role", "") == "activity";
    if (!has_live_activity) {
      std::vector<std::string> req = {"--package", package};
      if (!try_zygote_launch(req))
        launch(std::move(req));
    }
  }
}

static void flush_pending_host_events(const std::string &package) {
  auto it = pending_host_events.find(package);
  if (it == pending_host_events.end() || it->second.empty())
    return;
  auto queued = std::move(it->second);
  pending_host_events.erase(it);
  std::vector<std::string> remaining;
  for (const auto &ev : queued) {
    if (!send_host_event_now(package, ev))
      remaining.push_back(ev);
  }
  if (!remaining.empty()) {
    auto &q = pending_host_events[package];
    for (const auto &ev : q) {
      if (remaining.size() >= 16) break;
      remaining.push_back(ev);
    }
    q = std::move(remaining);
  }
}

static std::unordered_map<std::string, gint64> notif_last_preview_us;

static bool is_package_focused(const std::string &package) {
  for (const auto &[k, e] : entries) {
    if (e.cleaned || e.record.value("package", "") != package || !alive(e.record))
      continue;
    if (has_focused_app(e) || e.record.value("window_focus", false))
      return true;
  }
  return false;
}

static uint32_t post_host_notification(
    const std::string &package, const std::string &key, const std::string &tag,
    int32_t android_id, const std::string &app_name, const std::string &title,
    const std::string &body, const std::string &icon_path,
    const std::string &channel_id, int32_t priority, int32_t progress,
    int32_t progress_max, bool ongoing) {
  if (!valid_package(package) || key.empty() || key.size() > 256 ||
      key.find('\n') != std::string::npos)
    throw std::runtime_error("Invalid notification identity");
  if (!host_notifications_available())
    return 0;

  std::string composite = package + "\x1f" + key;
  uint32_t replaces_id = 0;
  bool prev_was_ongoing = false;
  auto existing = notif_key_to_host_id.find(composite);
  if (existing != notif_key_to_host_id.end()) {
    replaces_id = existing->second;
    auto act_it = active_notifications.find(replaces_id);
    if (act_it != active_notifications.end())
      prev_was_ongoing = act_it->second.was_ongoing;
  }

  const bool is_update = (replaces_id != 0);
  const bool is_progress = (progress_max > 0);
  const bool app_focused = is_package_focused(package);
  const gint64 now_us = g_get_monotonic_time();

  // Only show intrusive Lipstick top popups for genuinely new, non-ongoing,
  // non-progress, normal/high-priority notifications from background apps.
  // Ongoing services, download progress updates, in-place refreshes, low
  // priority alerts, and notifications from the currently focused app go
  // silently to Sailfish Events View so they never obstruct active app UI.
  bool show_preview = !ongoing && !is_progress && !is_update && priority >= 0 && !app_focused;
  if (show_preview) {
    auto last_it = notif_last_preview_us.find(package);
    if (last_it != notif_last_preview_us.end() && priority < 1 &&
        (now_us - last_it->second) < 6 * G_USEC_PER_SEC) {
      show_preview = false;
    } else {
      notif_last_preview_us[package] = now_us;
    }
  }

  std::string safe_app = sanitize_notif_text(app_name.empty() ? package : app_name, 128);
  std::string safe_title = sanitize_notif_text(title, 256);
  std::string safe_body = sanitize_notif_text(body, 1024);
  if (progress_max > 0 && progress > 0 && progress < progress_max &&
      safe_body.find('%') == std::string::npos) {
    int pct = std::clamp(
        static_cast<int>((static_cast<long long>(progress) * 100LL) / progress_max),
        0, 100);
    if (!safe_body.empty())
      safe_body += " (" + std::to_string(pct) + "%)";
    else
      safe_body = std::to_string(pct) + "%";
  }
  std::string safe_icon = valid_notif_icon_path(icon_path) ? icon_path : "";
  if (safe_icon.empty()) {
    fs::path app_icon = apps_dir() / package / "icon.png";
    if (fs::is_regular_file(app_icon))
      safe_icon = app_icon.string();
  }

  GVariantBuilder actions;
  g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
  g_variant_builder_add(&actions, "s", "default");
  g_variant_builder_add(&actions, "s", "Open");

  GVariantBuilder hints;
  g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
  // Never use x-nemo.system-update (Lipstick EventsViewList excludes it from
  // notificationList/housekeeping/Clear All) or x-nemo-progress >= 0 (which
  // hardcodes LipstickNotification::isUserRemovable() == false).
  const char *category = (priority >= 1 && show_preview)
                             ? "x-nemo.messaging.im"
                             : "x-saildroid.notification";
  g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string(category));
  g_variant_builder_add(&hints, "{sv}", "x-nemo-user-removable",
                        g_variant_new_boolean(TRUE));
  g_variant_builder_add(&hints, "{sv}", "x-nemo-priority",
                        g_variant_new_int32(show_preview ? (priority >= 1 ? 100 : 50) : 10));
  if (show_preview) {
    g_variant_builder_add(&hints, "{sv}", "x-nemo-preview-summary",
                          g_variant_new_string(safe_title.c_str()));
    if (!safe_body.empty()) {
      g_variant_builder_add(&hints, "{sv}", "x-nemo-preview-body",
                            g_variant_new_string(safe_body.c_str()));
    }
    if (priority >= 1) {
      g_variant_builder_add(&hints, "{sv}", "x-nemo-feedback",
                            g_variant_new_string("chat_exists"));
      g_variant_builder_add(&hints, "{sv}", "x-nemo-display-on",
                            g_variant_new_boolean(TRUE));
    }
  }
  guchar urgency = (!show_preview || priority < 0) ? 0 : (priority >= 1 ? 2 : 1);
  g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(urgency));
  g_variant_builder_add(&hints, "{sv}", "resident",
                        g_variant_new_boolean(ongoing ? TRUE : FALSE));
  if (!channel_id.empty() && channel_id.size() <= 128) {
    g_variant_builder_add(&hints, "{sv}", "x-saildroid-channel",
                          g_variant_new_string(channel_id.c_str()));
  }

  gint32 expire_timeout = show_preview ? (priority >= 1 ? 3000 : 2500) : -1;
  GError *e = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      connection, "org.freedesktop.Notifications",
      "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
      "Notify",
      g_variant_new("(susssasa{sv}i)", safe_app.c_str(), replaces_id,
                    safe_icon.c_str(), safe_title.c_str(), safe_body.c_str(),
                    &actions, &hints, expire_timeout),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &e);
  if (!res) {
    std::string msg = e ? e->message : "Host Notify failed";
    g_clear_error(&e);
    std::cerr << "SDNOTIF=host_notify_failed|package=" << package << "|error=" << msg << '\n';
    return 0;
  }
  guint32 host_id = 0;
  g_variant_get(res, "(u)", &host_id);
  g_variant_unref(res);
  if (host_id == 0)
    return 0;

  if (replaces_id != 0 && replaces_id != host_id)
    active_notifications.erase(replaces_id);
  active_notifications[host_id] =
      HostNotification{host_id, package, key, tag, android_id, ongoing,
                       ongoing || prev_was_ongoing};
  notif_key_to_host_id[composite] = host_id;

  // Brief wakeup grace for background/IM service notifications so IPC completes
  // before the family re-enters low-power freeze.
  gint64 now = g_get_monotonic_time();
  for (auto &[k, entry] : entries) {
    if (!entry.cleaned && entry.record.value("package", "") == package) {
      entry.temp_thaw_until_us = std::max(entry.temp_thaw_until_us, now + 2500000);
    }
  }
  defer_evaluate_freeze(package);
  std::cerr << "SDNOTIF=posted|package=" << package << "|id=" << android_id
            << "|host_id=" << host_id << "|ongoing=" << (ongoing ? "true" : "false")
            << "|preview=" << (show_preview ? "true" : "false")
            << "|focused=" << (app_focused ? "true" : "false")
            << "|update=" << (is_update ? "true" : "false")
            << '\n';
  return host_id;
}

static void cancel_host_notification(const std::string &package,
                                     const std::string &key) {
  std::string composite = package + "\x1f" + key;
  auto it = notif_key_to_host_id.find(composite);
  if (it == notif_key_to_host_id.end())
    return;
  uint32_t host_id = it->second;
  notif_key_to_host_id.erase(it);
  active_notifications.erase(host_id);
  if (connection && host_id != 0) {
    g_dbus_connection_call(
        connection, "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
        "CloseNotification", g_variant_new("(u)", host_id), nullptr,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr, nullptr);
  }
}

static void cancel_all_host_notifications(const std::string &package) {
  std::vector<std::string> keys;
  for (const auto &[hid, hn] : active_notifications) {
    if (hn.package == package)
      keys.push_back(hn.key);
  }
  for (const auto &k : keys)
    cancel_host_notification(package, k);
}

static void cancel_ongoing_host_notifications(const std::string &package) {
  std::vector<std::string> keys;
  for (const auto &[hid, hn] : active_notifications) {
    if (hn.package == package && (hn.ongoing || hn.was_ongoing))
      keys.push_back(hn.key);
  }
  for (const auto &k : keys)
    cancel_host_notification(package, k);
}

static void on_host_notification_signal(GDBusConnection *, const gchar *,
                                        const gchar *, const gchar *,
                                        const gchar *signal_name,
                                        GVariant *parameters, gpointer) {
  if (!signal_name || !parameters)
    return;
  if (!strcmp(signal_name, "ActionInvoked")) {
    guint32 host_id = 0;
    const char *action_key = "";
    g_variant_get(parameters, "(u&s)", &host_id, &action_key);
    auto it = active_notifications.find(host_id);
    if (it == active_notifications.end())
      return;
    std::string pkg = it->second.package;
    std::string key = it->second.key;
    std::cerr << "SDNOTIF=action_invoked|package=" << pkg
              << "|host_id=" << host_id << "|action=" << action_key << '\n';
    thaw_family(pkg, "notif-click", true);
    auto app_it = entries.find(pkg);
    if (app_it != entries.end() && !app_it->second.cleaned &&
        alive(app_it->second.record)) {
      latest_activation = pkg;
      app_it->second.record["activation_serial"] = ++activation_serial;
      publish(pkg, false);
      try {
        control(app_it->second.record, "activate");
      } catch (...) {
      }
      queue_or_send_host_event(pkg, "notif_click:" + key, false);
    } else {
      queue_or_send_host_event(pkg, "notif_click:" + key, true);
    }
  } else if (!strcmp(signal_name, "NotificationClosed")) {
    guint32 host_id = 0;
    guint32 reason = 0;
    g_variant_get(parameters, "(uu)", &host_id, &reason);
    auto it = active_notifications.find(host_id);
    if (it != active_notifications.end()) {
      std::string pkg = it->second.package;
      std::string key = it->second.key;
      std::string composite = pkg + "\x1f" + key;
      auto ki = notif_key_to_host_id.find(composite);
      if (ki != notif_key_to_host_id.end() && ki->second == host_id)
        notif_key_to_host_id.erase(ki);
      active_notifications.erase(it);
      // Sync user-initiated dismissal (reason=2) back to a live app without
      // launching closed apps so deleteIntent fires and active list stays aligned.
      if (reason == 2 && !pkg.empty() && !key.empty()) {
        auto act_it = find_live_activity_owner(pkg);
        if (act_it != entries.end() && !act_it->second.cleaned &&
            alive(act_it->second.record) &&
            !act_it->second.record.value("close_requested", false) &&
            act_it->second.record.value("state", "") == "art-running") {
          thaw_family(pkg, "notif-dismiss", false);
          dispatch_control_async(act_it->second.record,
                                 "event notif_dismissed:" + key, nullptr);
        } else {
          for (auto &[ek, ee] : entries) {
            if (!ee.cleaned && ee.record.value("package", "") == pkg &&
                alive(ee.record) && !ee.record.value("close_requested", false) &&
                ee.record.value("state", "") == "art-running") {
              thaw_family(pkg, "notif-dismiss-svc", false);
              dispatch_control_async(ee.record,
                                     "event notif_dismissed:" + key, nullptr);
              break;
            }
          }
        }
      }
    }
  }
}

static bool valid_cross_token(const std::string &token) {
  if (token.empty() || token.size() > 96)
    return false;
  for (unsigned char ch : token) {
    if (!(std::isalnum(ch) || ch == '-' || ch == '_'))
      return false;
  }
  return true;
}

static fs::path cross_intent_dir() {
  fs::path d = runtime_dir() / "intents";
  std::error_code ec;
  if (!fs::exists(d, ec)) {
    fs::create_directories(d, ec);
    chmod(d.c_str(), 0700);
  }
  return d;
}

static void write_private_payload(const fs::path &path, const std::string &data) {
  fs::path tmp = path;
  tmp += ".tmp";
  int fd = open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0)
    throw std::runtime_error("Cannot store cross-app intent payload");
  size_t written = 0;
  while (written < data.size()) {
    ssize_t n = write(fd, data.data() + written, data.size() - written);
    if (n <= 0) {
      close(fd);
      unlink(tmp.c_str());
      throw std::runtime_error("Failed writing cross-app intent payload");
    }
    written += static_cast<size_t>(n);
  }
  close(fd);
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    throw std::runtime_error("Failed committing cross-app intent payload");
  }
}

static std::string start_cross_app_intent(const std::string &caller_pkg,
                                          const std::string &target_pkg,
                                          const std::string &target_class,
                                          const std::string &intent_json,
                                          const std::string &req_token) {
  if (!valid_package(caller_pkg) || !valid_package(target_pkg) ||
      target_pkg.rfind("org.saildroid.", 0) == 0)
    throw std::runtime_error("Invalid cross-app intent package");
  if (intent_json.size() > 65536)
    throw std::runtime_error("Cross-app intent payload too large");
  std::string token = valid_cross_token(req_token) ? req_token : nonce();

  gint64 now = g_get_monotonic_time();
  for (auto it = cross_intents.begin(); it != cross_intents.end();) {
    if (now - it->second.created_us > 300 * G_USEC_PER_SEC) {
      std::error_code ec;
      fs::remove(cross_intent_dir() / (it->first + ".json"), ec);
      fs::remove(cross_intent_dir() / ("res-" + it->first + ".json"), ec);
      it = cross_intents.erase(it);
    } else {
      ++it;
    }
  }
  // Perf #8: prune orphaned tmpfs intent payload files older than 10 minutes.
  {
    std::error_code ec;
    time_t now_wall = time(nullptr);
    for (const auto &entry : fs::directory_iterator(cross_intent_dir(), ec)) {
      if (ec) break;
      struct stat st{};
      if (lstat(entry.path().c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          now_wall - st.st_mtime > 600) {
        unlink(entry.path().c_str());
      }
    }
  }
  if (cross_intents.size() >= 64)
    cross_intents.erase(cross_intents.begin());
  cross_intents[token] =
      CrossIntentRecord{token, caller_pkg, target_pkg, target_class, now};

  Json wrapper = {{"token", token},
                  {"callerPackage", caller_pkg},
                  {"targetPackage", target_pkg},
                  {"targetClass", target_class},
                  {"intent", intent_json}};
  write_private_payload(cross_intent_dir() / (token + ".json"), wrapper.dump());

  thaw_family(target_pkg, "cross-intent", true);
  auto app_it = entries.find(target_pkg);
  if (app_it != entries.end() && !app_it->second.cleaned &&
      alive(app_it->second.record) &&
      app_it->second.record.value("role", "") == "activity" &&
      !app_it->second.record.value("close_requested", false)) {
    latest_activation = target_pkg;
    app_it->second.record["activation_serial"] = ++activation_serial;
    publish(target_pkg, false);
    try {
      control(app_it->second.record, "activate");
    } catch (...) {
    }
    queue_or_send_host_event(target_pkg, "cross_intent:" + token, false);
  } else {
    queue_or_send_host_event(target_pkg, "cross_intent:" + token, true);
  }
  std::cerr << "SDCROSS_INTENT=started|caller=" << caller_pkg
            << "|target=" << target_pkg << "|token=" << token << '\n';
  return token;
}

static void open_installer_on_host(const std::string &apk_path,
                                   const std::string &caller_pkg,
                                   bool privileged) {
  if (apk_path.empty() || apk_path[0] != '/' || apk_path.size() > 4096)
    throw std::runtime_error("Invalid APK path");
  for (unsigned char ch : apk_path) {
    if (ch < 0x20 || ch == 0x7f)
      throw std::runtime_error("Invalid control character in APK path");
  }
  std::error_code ec;
  fs::path canonical = fs::canonical(apk_path, ec);
  bool is_reg = !ec && fs::is_regular_file(canonical, ec);
  bool is_dir = !ec && fs::is_directory(canonical, ec);
  if (ec || (!is_reg && !is_dir))
    throw std::runtime_error("APK source is not a regular file or split directory");
  std::string canon_str = canonical.string();
  const std::string apps_prefix = apps_dir().string() + "/";
  if (!privileged && canon_str.rfind(apps_prefix, 0) == 0) {
    std::string own_prefix = apps_prefix + caller_pkg + "/";
    if (caller_pkg.empty() || canon_str.rfind(own_prefix, 0) != 0)
      throw std::runtime_error("APK path belongs to another application");
  }
  auto check_zip_file = [](const fs::path &p, uintmax_t *size_out) {
    std::error_code fec;
    if (fs::is_symlink(p, fec) || !fs::is_regular_file(p, fec)) return false;
    uintmax_t fsz = fs::file_size(p, fec);
    if (fec || fsz < 64 || fsz > (2ULL << 30)) return false;
    unsigned char magic[4] = {};
    std::ifstream in(p, std::ios::binary);
    if (!in || !in.read(reinterpret_cast<char *>(magic), 4)) return false;
    if (!(magic[0] == 0x50 && magic[1] == 0x4b && magic[2] == 0x03 && magic[3] == 0x04))
      return false;
    if (size_out) *size_out = fsz;
    return true;
  };
  if (is_reg) {
    uintmax_t sz = 0;
    if (!check_zip_file(canonical, &sz))
      throw std::runtime_error("File is not a valid APK archive");
  } else {
    uintmax_t total_sz = 0;
    size_t valid_count = 0;
    for (const auto &entry : fs::directory_iterator(canonical, ec)) {
      if (ec) break;
      uintmax_t fsz = 0;
      if (check_zip_file(entry.path(), &fsz)) {
        total_sz += fsz;
        valid_count++;
        if (total_sz > (2ULL << 30))
          throw std::runtime_error("Split APK directory exceeds size limit");
      }
    }
    if (valid_count == 0)
      throw std::runtime_error("Split APK directory contains no valid APK files");
  }
  thaw_family("org.saildroid.manager", "open-installer", true);
  auto mgr_it = entries.find("org.saildroid.manager");
  if (mgr_it != entries.end() && !mgr_it->second.cleaned &&
      alive(mgr_it->second.record)) {
    GError *uri_err = nullptr;
    gchar *uri = g_filename_to_uri(canon_str.c_str(), nullptr, &uri_err);
    if (uri) {
      std::string req = "open " + std::string(uri);
      g_free(uri);
      bool delivered = false;
      try {
        delivered = (control(mgr_it->second.record, req) == "requested\n");
      } catch (...) {
      }
      if (delivered) {
        latest_activation = "org.saildroid.manager";
        mgr_it->second.record["activation_serial"] = ++activation_serial;
        publish("org.saildroid.manager", false);
        try {
          control(mgr_it->second.record, "activate");
        } catch (...) {
        }
        std::cerr << "SDHOST_MANAGER=open_installer|mode=warm|caller="
                  << (caller_pkg.empty() ? "unknown" : caller_pkg)
                  << "|path=" << canon_str << '\n';
        return;
      }
    } else {
      g_clear_error(&uri_err);
    }
  }
  std::vector<std::string> req = {"--manager", "--install", canon_str};
  launch(std::move(req));
  std::cerr << "SDHOST_MANAGER=open_installer|mode=cold|caller="
            << (caller_pkg.empty() ? "unknown" : caller_pkg)
            << "|path=" << canon_str << '\n';
}

static void notify_package_changed_on_host(const std::string &pkg,
                                           const std::string &action,
                                           bool replacing) {
  if (!valid_package(pkg) || pkg.rfind("org.saildroid.", 0) == 0)
    throw std::runtime_error("Invalid changed package");
  if (action != "android.intent.action.PACKAGE_ADDED" &&
      action != "android.intent.action.PACKAGE_REPLACED" &&
      action != "android.intent.action.PACKAGE_REMOVED") {
    throw std::runtime_error("Unsupported package broadcast action");
  }
  std::string payload = "pkg_changed:" + action + ":" + (replacing ? "1:" : "0:") + pkg;
  std::set<std::string> targets;
  for (const auto &[key, entry] : entries) {
    if (entry.cleaned || !alive(entry.record))
      continue;
    std::string p = entry.record.value("package", "");
    if (p.empty() || p == pkg || p.rfind("org.saildroid.", 0) == 0)
      continue;
    targets.insert(p);
  }
  for (const std::string &target : targets) {
    thaw_family(target, "pkg-changed", false);
    gint64 now = g_get_monotonic_time();
    for (auto &[k, entry] : entries) {
      if (!entry.cleaned && entry.record.value("package", "") == target) {
        entry.temp_thaw_until_us = std::max(entry.temp_thaw_until_us, now + 2500000);
      }
    }
    queue_or_send_host_event(target, payload, false);
    defer_evaluate_freeze(target);
  }
  std::cerr << "SDHOST_MANAGER=pkg_changed|action=" << action
            << "|package=" << pkg << "|replacing=" << (replacing ? "true" : "false")
            << "|targets=" << targets.size() << '\n';
}

// ---------------------------------------------------------------------------
// MPRIS2 bridge (org.mpris.MediaPlayer2.saildroid) for Sailfish Lockscreen,
// Events View media controls, and Bluetooth AVRCP (mpris-proxy).
// ---------------------------------------------------------------------------
struct MprisState {
  bool name_owned = false;
  bool objects_registered = false;
  std::string package;
  std::string owner_instance;
  std::string app_name;
  std::string title;
  std::string artist;
  std::string album;
  std::string art_url;
  std::string status = "Stopped"; // "Playing" | "Paused" | "Stopped"
  int64_t duration_us = 0;
  int64_t position_us = 0;
  int64_t position_updated_mono_us = 0;
  int64_t actions_mask = 0;
  uint64_t track_seq = 1;
};
static MprisState mpris_state;
static constexpr const char *MPRIS_BUS = "org.mpris.MediaPlayer2.saildroid";
static constexpr const char *MPRIS_OBJECT = "/org/mpris/MediaPlayer2";
static const char mpris_xml[] = R"(<node>
 <interface name='org.mpris.MediaPlayer2'>
  <method name='Raise'/>
  <method name='Quit'/>
  <property name='CanQuit' type='b' access='read'/>
  <property name='CanRaise' type='b' access='read'/>
  <property name='HasTrackList' type='b' access='read'/>
  <property name='Identity' type='s' access='read'/>
  <property name='DesktopEntry' type='s' access='read'/>
  <property name='SupportedUriSchemes' type='as' access='read'/>
  <property name='SupportedMimeTypes' type='as' access='read'/>
 </interface>
 <interface name='org.mpris.MediaPlayer2.Player'>
  <method name='Next'/>
  <method name='Previous'/>
  <method name='Pause'/>
  <method name='PlayPause'/>
  <method name='Stop'/>
  <method name='Play'/>
  <method name='Seek'><arg name='Offset' type='x' direction='in'/></method>
  <method name='SetPosition'><arg name='TrackId' type='o' direction='in'/><arg name='Position' type='x' direction='in'/></method>
  <method name='OpenUri'><arg name='Uri' type='s' direction='in'/></method>
  <signal name='Seeked'><arg name='Position' type='x'/></signal>
  <property name='PlaybackStatus' type='s' access='read'/>
  <property name='LoopStatus' type='s' access='readwrite'/>
  <property name='Rate' type='d' access='readwrite'/>
  <property name='Shuffle' type='b' access='readwrite'/>
  <property name='Metadata' type='a{sv}' access='read'/>
  <property name='Volume' type='d' access='readwrite'/>
  <property name='Position' type='x' access='read'/>
  <property name='MinimumRate' type='d' access='read'/>
  <property name='MaximumRate' type='d' access='read'/>
  <property name='CanGoNext' type='b' access='read'/>
  <property name='CanGoPrevious' type='b' access='read'/>
  <property name='CanPlay' type='b' access='read'/>
  <property name='CanPause' type='b' access='read'/>
  <property name='CanSeek' type='b' access='read'/>
  <property name='CanControl' type='b' access='read'/>
 </interface>
</node>)";

static GVariant *build_mpris_metadata() {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  std::string track_id = "/org/saildroid/track/" + std::to_string(mpris_state.track_seq);
  g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(track_id.c_str()));
  if (mpris_state.duration_us > 0) {
    g_variant_builder_add(&b, "{sv}", "mpris:length", g_variant_new_int64(mpris_state.duration_us));
  }
  if (!mpris_state.title.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(mpris_state.title.c_str()));
  } else if (!mpris_state.app_name.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(mpris_state.app_name.c_str()));
  }
  if (!mpris_state.artist.empty()) {
    GVariantBuilder artists;
    g_variant_builder_init(&artists, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&artists, "s", mpris_state.artist.c_str());
    g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_builder_end(&artists));
  }
  if (!mpris_state.album.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:album", g_variant_new_string(mpris_state.album.c_str()));
  }
  if (!mpris_state.art_url.empty()) {
    g_variant_builder_add(&b, "{sv}", "mpris:artUrl", g_variant_new_string(mpris_state.art_url.c_str()));
  }
  return g_variant_builder_end(&b);
}

static int64_t current_mpris_position_us() {
  int64_t pos = mpris_state.position_us;
  if (mpris_state.status == "Playing" && mpris_state.position_updated_mono_us > 0) {
    int64_t delta = g_get_monotonic_time() - mpris_state.position_updated_mono_us;
    if (delta > 0) pos += delta;
  }
  if (pos < 0) pos = 0;
  if (mpris_state.duration_us > 0 && pos > mpris_state.duration_us)
    pos = mpris_state.duration_us;
  return pos;
}

static void mpris_emit_seeked(int64_t pos_us) {
  if (!connection || !mpris_state.objects_registered)
    return;
  g_dbus_connection_emit_signal(
      connection, nullptr, MPRIS_OBJECT, "org.mpris.MediaPlayer2.Player",
      "Seeked", g_variant_new("(x)", (gint64)pos_us), nullptr);
}

static bool mpris_has_action(int64_t bit) {
  return mpris_state.actions_mask == 0 || (mpris_state.actions_mask & bit) != 0;
}

static void mpris_emit_properties_changed(bool include_root) {
  if (!connection || !mpris_state.objects_registered)
    return;
  if (include_root) {
    GVariantBuilder root_changed, root_invalid;
    g_variant_builder_init(&root_changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_init(&root_invalid, G_VARIANT_TYPE("as"));
    std::string ident = mpris_state.app_name.empty() ? "SailDroid" : mpris_state.app_name;
    g_variant_builder_add(&root_changed, "{sv}", "Identity", g_variant_new_string(ident.c_str()));
    g_dbus_connection_emit_signal(
        connection, nullptr, MPRIS_OBJECT, "org.freedesktop.DBus.Properties",
        "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2", &root_changed, &root_invalid),
        nullptr);
  }
  GVariantBuilder changed, invalid;
  g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_init(&invalid, G_VARIANT_TYPE("as"));
  bool active = !mpris_state.package.empty() && mpris_state.status != "Stopped";
  g_variant_builder_add(&changed, "{sv}", "PlaybackStatus",
                        g_variant_new_string(mpris_state.status.c_str()));
  g_variant_builder_add(&changed, "{sv}", "Metadata", build_mpris_metadata());
  g_variant_builder_add(&changed, "{sv}", "CanPlay",
                        g_variant_new_boolean(active && mpris_has_action(4 | 512) ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanPause",
                        g_variant_new_boolean(active && mpris_has_action(2 | 512) ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanGoNext",
                        g_variant_new_boolean(active && mpris_has_action(32) ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanGoPrevious",
                        g_variant_new_boolean(active && mpris_has_action(16) ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanSeek",
                        g_variant_new_boolean(active && mpris_has_action(256) ? TRUE : FALSE));
  g_variant_builder_add(&changed, "{sv}", "CanControl",
                        g_variant_new_boolean(active ? TRUE : FALSE));
  g_dbus_connection_emit_signal(
      connection, nullptr, MPRIS_OBJECT, "org.freedesktop.DBus.Properties",
      "PropertiesChanged",
      g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &changed, &invalid),
      nullptr);
}

static void mpris_set_bus_claimed(bool want) {
  if (!connection || mpris_state.name_owned == want)
    return;
  GError *e = nullptr;
  if (want) {
    GVariant *res = g_dbus_connection_call_sync(
        connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", MPRIS_BUS, 4u), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &e);
    if (res) {
      unsigned r = 0;
      g_variant_get(res, "(u)", &r);
      g_variant_unref(res);
      mpris_state.name_owned = (r == 1 || r == 4);
    } else {
      g_clear_error(&e);
    }
  } else {
    GVariant *res = g_dbus_connection_call_sync(
        connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "ReleaseName",
        g_variant_new("(s)", MPRIS_BUS), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &e);
    if (res) g_variant_unref(res);
    else g_clear_error(&e);
    mpris_state.name_owned = false;
  }
}

static void clear_mpris_for_package(const std::string &pkg) {
  if (mpris_state.package.empty() || mpris_state.package != pkg)
    return;
  mpris_state.package.clear();
  mpris_state.owner_instance.clear();
  mpris_state.app_name.clear();
  mpris_state.title.clear();
  mpris_state.artist.clear();
  mpris_state.album.clear();
  mpris_state.art_url.clear();
  mpris_state.status = "Stopped";
  mpris_state.duration_us = 0;
  mpris_state.position_us = 0;
  mpris_state.position_updated_mono_us = 0;
  mpris_state.actions_mask = 0;
  mpris_emit_properties_changed(true);
  mpris_set_bus_claimed(false);
  std::cerr << "SDMPRIS=cleared|package=" << pkg << '\n';
}

static void update_mpris_media_session(const std::string &pkg, const std::string &app_name,
                                       const std::string &title, const std::string &artist,
                                       const std::string &album, int32_t pb_state,
                                       int64_t duration_us, int64_t position_us,
                                       int64_t actions_mask, const std::string &art_url,
                                       const std::string &owner_instance = "") {
  if (!valid_package(pkg))
    return;
  std::string next_status = "Stopped";
  if (pb_state == 3 /* STATE_PLAYING */) next_status = "Playing";
  else if (pb_state == 2 /* STATE_PAUSED */ || pb_state == 6 /* STATE_BUFFERING */) next_status = "Paused";

  if (next_status == "Stopped") {
    if (mpris_state.package == pkg)
      clear_mpris_for_package(pkg);
    return;
  }
  bool owner_changed = (mpris_state.package != pkg);
  bool track_changed = owner_changed || mpris_state.title != title || mpris_state.artist != artist;
  mpris_state.package = pkg;
  mpris_state.owner_instance = owner_instance;
  mpris_state.app_name = sanitize_notif_text(app_name.empty() ? pkg : app_name, 96);
  mpris_state.title = sanitize_notif_text(title, 192);
  mpris_state.artist = sanitize_notif_text(artist, 192);
  mpris_state.album = sanitize_notif_text(album, 192);
  if (art_url.size() <= 2048 &&
      (art_url.rfind("http://", 0) == 0 || art_url.rfind("https://", 0) == 0 ||
       art_url.rfind("file://", 0) == 0)) {
    mpris_state.art_url = art_url;
  } else {
    mpris_state.art_url.clear();
  }
  mpris_state.status = next_status;
  mpris_state.duration_us = duration_us > 0 ? duration_us : 0;
  mpris_state.position_us = position_us > 0 ? position_us : 0;
  mpris_state.position_updated_mono_us = g_get_monotonic_time();
  mpris_state.actions_mask = actions_mask;
  if (track_changed)
    mpris_state.track_seq++;
  mpris_set_bus_claimed(true);
  mpris_emit_properties_changed(owner_changed);
  std::cerr << "SDMPRIS=updated|package=" << pkg << "|status=" << next_status
            << "|owned=" << (mpris_state.name_owned ? "true" : "false") << '\n';
}

static void mpris_dispatch_command(const std::string &cmd) {
  if (mpris_state.package.empty())
    return;
  std::string pkg = mpris_state.package;
  thaw_family(pkg, "mpris-cmd", false);
  gint64 now = g_get_monotonic_time();
  for (auto &[k, entry] : entries) {
    if (!entry.cleaned && entry.record.value("package", "") == pkg) {
      entry.temp_thaw_until_us = std::max(entry.temp_thaw_until_us, now + 3000000);
    }
  }
  queue_or_send_host_event(pkg, "media_cmd:" + cmd, false, mpris_state.owner_instance);
  defer_evaluate_freeze(pkg);
  std::cerr << "SDMPRIS=command|package=" << pkg << "|cmd=" << cmd << '\n';
}

static void mpris_method_call(GDBusConnection *, const gchar *, const gchar *,
                              const gchar *interface_name, const gchar *method_name,
                              GVariant *parameters, GDBusMethodInvocation *invocation, gpointer) {
  std::string iface = interface_name ? interface_name : "";
  std::string method = method_name ? method_name : "";
  if (iface == "org.mpris.MediaPlayer2") {
    if (method == "Raise" && !mpris_state.package.empty()) {
      std::string pkg = mpris_state.package;
      thaw_family(pkg, "mpris-raise", true);
      auto it = entries.end();
      if (!mpris_state.owner_instance.empty()) {
        auto pref = entries.find(mpris_state.owner_instance);
        if (pref != entries.end() && !pref->second.cleaned && alive(pref->second.record))
          it = pref;
      }
      if (it == entries.end())
        it = find_live_activity_owner(pkg);
      if (it != entries.end() && !it->second.cleaned && alive(it->second.record)) {
        try { control(it->second.record, "activate"); } catch (...) {}
      }
    }
    g_dbus_method_invocation_return_value(invocation, nullptr);
    return;
  }
  if (iface == "org.mpris.MediaPlayer2.Player") {
    if (method == "Play") mpris_dispatch_command("play");
    else if (method == "Pause") mpris_dispatch_command("pause");
    else if (method == "PlayPause") mpris_dispatch_command("play_pause");
    else if (method == "Next") mpris_dispatch_command("next");
    else if (method == "Previous") mpris_dispatch_command("previous");
    else if (method == "Stop") mpris_dispatch_command("stop");
    else if (method == "Seek" && parameters) {
      gint64 offset_us = 0;
      g_variant_get(parameters, "(x)", &offset_us);
      int64_t target_us = current_mpris_position_us() + offset_us;
      if (target_us < 0) target_us = 0;
      if (mpris_state.duration_us > 0 && target_us > mpris_state.duration_us)
        target_us = mpris_state.duration_us;
      mpris_state.position_us = target_us;
      mpris_state.position_updated_mono_us = g_get_monotonic_time();
      mpris_emit_seeked(target_us);
      mpris_dispatch_command("seek:" + std::to_string(target_us / 1000));
    } else if (method == "SetPosition" && parameters) {
      const char *track_id = nullptr;
      gint64 pos_us = 0;
      g_variant_get(parameters, "(&ox)", &track_id, &pos_us);
      int64_t target_us = pos_us < 0 ? 0 : pos_us;
      if (mpris_state.duration_us > 0 && target_us > mpris_state.duration_us)
        target_us = mpris_state.duration_us;
      mpris_state.position_us = target_us;
      mpris_state.position_updated_mono_us = g_get_monotonic_time();
      mpris_emit_seeked(target_us);
      mpris_dispatch_command("seek:" + std::to_string(target_us / 1000));
    }
    g_dbus_method_invocation_return_value(invocation, nullptr);
    return;
  }
  g_dbus_method_invocation_return_value(invocation, nullptr);
}

static GVariant *mpris_get_property(GDBusConnection *, const gchar *, const gchar *,
                                    const gchar *interface_name, const gchar *property_name,
                                    GError **, gpointer) {
  std::string iface = interface_name ? interface_name : "";
  std::string prop = property_name ? property_name : "";
  if (iface == "org.mpris.MediaPlayer2") {
    if (prop == "CanQuit") return g_variant_new_boolean(FALSE);
    if (prop == "CanRaise") return g_variant_new_boolean(!mpris_state.package.empty() ? TRUE : FALSE);
    if (prop == "HasTrackList") return g_variant_new_boolean(FALSE);
    if (prop == "Identity") {
      std::string ident = mpris_state.app_name.empty() ? "SailDroid" : mpris_state.app_name;
      return g_variant_new_string(ident.c_str());
    }
    if (prop == "DesktopEntry") return g_variant_new_string("saildroid");
    if (prop == "SupportedUriSchemes" || prop == "SupportedMimeTypes") {
      GVariantBuilder empty;
      g_variant_builder_init(&empty, G_VARIANT_TYPE("as"));
      return g_variant_builder_end(&empty);
    }
  } else if (iface == "org.mpris.MediaPlayer2.Player") {
    bool active = !mpris_state.package.empty() && mpris_state.status != "Stopped";
    if (prop == "PlaybackStatus") return g_variant_new_string(mpris_state.status.c_str());
    if (prop == "LoopStatus") return g_variant_new_string("None");
    if (prop == "Rate" || prop == "MinimumRate" || prop == "MaximumRate" || prop == "Volume")
      return g_variant_new_double(1.0);
    if (prop == "Shuffle") return g_variant_new_boolean(FALSE);
    if (prop == "CanSeek") return g_variant_new_boolean(active && mpris_has_action(256) ? TRUE : FALSE);
    if (prop == "Position") return g_variant_new_int64(current_mpris_position_us());
    if (prop == "Metadata") return build_mpris_metadata();
    if (prop == "CanPlay") return g_variant_new_boolean(active && mpris_has_action(4 | 512) ? TRUE : FALSE);
    if (prop == "CanPause") return g_variant_new_boolean(active && mpris_has_action(2 | 512) ? TRUE : FALSE);
    if (prop == "CanGoNext") return g_variant_new_boolean(active && mpris_has_action(32) ? TRUE : FALSE);
    if (prop == "CanGoPrevious") return g_variant_new_boolean(active && mpris_has_action(16) ? TRUE : FALSE);
    if (prop == "CanControl") return g_variant_new_boolean(active ? TRUE : FALSE);
  }
  return nullptr;
}

static void register_mpris_objects() {
  if (!connection || mpris_state.objects_registered)
    return;
  GError *e = nullptr;
  GDBusNodeInfo *mnode = g_dbus_node_info_new_for_xml(mpris_xml, &e);
  if (!mnode) {
    g_clear_error(&e);
    return;
  }
  static const GDBusInterfaceVTable mpris_vtable = {
      mpris_method_call, mpris_get_property, nullptr, {nullptr}};
  bool ok1 = g_dbus_connection_register_object(
                 connection, MPRIS_OBJECT, mnode->interfaces[0], &mpris_vtable,
                 nullptr, nullptr, &e) != 0;
  if (!ok1) g_clear_error(&e);
  bool ok2 = g_dbus_connection_register_object(
                 connection, MPRIS_OBJECT, mnode->interfaces[1], &mpris_vtable,
                 nullptr, nullptr, &e) != 0;
  if (!ok2) g_clear_error(&e);
  g_dbus_node_info_unref(mnode);
  mpris_state.objects_registered = (ok1 && ok2);
}

static int32_t force_stop_package_on_host(const std::string &pkg) {
  if (!valid_package(pkg) || pkg.rfind("org.saildroid.", 0) == 0)
    throw std::runtime_error("Cannot force-stop system or invalid package");
  thaw_family(pkg, "force-stop", false);
  std::vector<std::string> targets;
  for (const auto &[k, e] : entries) {
    if (!e.cleaned && e.record.value("package", "") == pkg) {
      targets.push_back(k);
    }
  }
  int32_t stopped = 0;
  for (const auto &k : targets) {
    auto it = entries.find(k);
    if (it == entries.end() || it->second.cleaned)
      continue;
    if (alive(it->second.record)) {
      signal_owned(it->second.record, SIGCONT);
      signal_owned(it->second.record, SIGTERM);
      stopped++;
    }
    retire_entry(k);
  }
  cancel_all_host_notifications(pkg);
  clear_mpris_for_package(pkg);
  pending_host_events.erase(pkg);
  // Also force-stop the package inside the active high-API container slot (api33).
  fs::path contd = component / "libexec/saildroid-containerd";
  if (fs::is_regular_file(contd)) {
    for (const char *slot : {"api33"}) {
      if (saildroid::policy::is_container_slot_running(slot)) {
        pid_t cp = fork();
        if (cp == 0) {
          execl(contd.c_str(), contd.c_str(), "--slot", slot, "--exec",
                "/system/bin/am", "force-stop", pkg.c_str(), nullptr);
          _exit(127);
        }
        if (cp > 0) {
          int st = 0;
          waitpid(cp, &st, 0);
          stopped++;
        }
      }
    }
  }
  std::cerr << "SDHOST_MANAGER=force_stopped|package=" << pkg
            << "|entries=" << targets.size() << "|signaled=" << stopped << '\n';
  return static_cast<int32_t>(targets.size());
}

// Stop all user apps running on the lightweight API 28 process engine (preserving
// internal SailDroid host services like org.saildroid.manager / org.saildroid.binder)
// so only one Android API engine is ever active at a time.
static int32_t stop_all_api28_user_apps() {
  std::set<std::string> pkgs;
  for (const auto &[k, e] : entries) {
    if (e.cleaned) continue;
    std::string pkg = e.record.value("package", "");
    if (!pkg.empty() && pkg.rfind("org.saildroid.", 0) != 0) {
      pkgs.insert(pkg);
    }
  }
  int32_t stopped_procs = 0;
  for (const auto &pkg : pkgs) {
    thaw_family(pkg, "api-slot-switch", false);
    std::vector<std::string> targets;
    for (const auto &[k, e] : entries) {
      if (!e.cleaned && e.record.value("package", "") == pkg) {
        targets.push_back(k);
      }
    }
    for (const auto &k : targets) {
      auto it = entries.find(k);
      if (it == entries.end() || it->second.cleaned) continue;
      if (alive(it->second.record)) {
        signal_owned(it->second.record, SIGCONT);
        signal_owned(it->second.record, SIGTERM);
        stopped_procs++;
      }
      retire_entry(k);
    }
    cancel_all_host_notifications(pkg);
    clear_mpris_for_package(pkg);
    pending_host_events.erase(pkg);
  }
  // Also terminate idle API 28 Zygote when leaving API 28 so ~150 MB RAM is immediately freed
  // (org.saildroid.manager & org.saildroid.binder stay intact so Manager keeps responding).
  fs::path zpid_path = runtime_dir() / "zygote.pid";
  fs::path zsock_path = runtime_dir() / "zygote.sock";
  {
    std::ifstream zin(zpid_path);
    pid_t zpid = 0;
    if ((zin >> zpid) && zpid > 1 && kill(zpid, 0) == 0) {
      kill(zpid, SIGTERM);
      ++stopped_procs;
    }
    unlink(zsock_path.c_str());
    unlink(zpid_path.c_str());
  }
  if (!pkgs.empty() || stopped_procs > 0) {
    std::cerr << "SDHOST_MANAGER=stopped_api28_apps|packages=" << pkgs.size()
              << "|signaled=" << stopped_procs << '\n';
  }
  return stopped_procs;
}

static void stop_other_container_slots(int keep_api, bool wait_exit) {
  fs::path contd = component / "libexec/saildroid-containerd";
  if (!fs::is_regular_file(contd)) return;
  for (const char *other : {"api33"}) {
    if (saildroid::policy::api_for_slot_id(other) != keep_api &&
        saildroid::policy::is_container_slot_running(other)) {
      pid_t cp = fork();
      if (cp == 0) {
        execl(contd.c_str(), contd.c_str(), "--slot", other, "--stop", nullptr);
        _exit(127);
      }
      if (cp > 0 && wait_exit) {
        int st = 0;
        waitpid(cp, &st, 0);
      }
    }
  }
}

static std::string fetch_cross_app_payload(const std::string &token) {
  if (!valid_cross_token(token))
    return "";
  fs::path p = cross_intent_dir() / (token + ".json");
  struct stat st{};
  if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
      st.st_size > 131072)
    return "";
  std::ifstream in(p, std::ios::binary);
  if (!in)
    return "";
  std::string data((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  in.close();
  unlink(p.c_str());
  return data;
}

static bool deliver_cross_app_result(const std::string &token, int32_t result_code,
                                     const std::string &result_json) {
  if (!valid_cross_token(token) || result_json.size() > 65536)
    return false;
  auto it = cross_intents.find(token);
  if (it == cross_intents.end())
    return false;
  std::string caller_pkg = it->second.caller_pkg;
  cross_intents.erase(it);
  Json wrapper = {{"token", token},
                  {"resultCode", result_code},
                  {"intent", result_json}};
  write_private_payload(cross_intent_dir() / ("res-" + token + ".json"),
                        wrapper.dump());
  thaw_family(caller_pkg, "cross-result", true);
  auto app_it = entries.find(caller_pkg);
  if (app_it != entries.end() && !app_it->second.cleaned &&
      alive(app_it->second.record) &&
      app_it->second.record.value("role", "") == "activity" &&
      !app_it->second.record.value("close_requested", false)) {
    latest_activation = caller_pkg;
    app_it->second.record["activation_serial"] = ++activation_serial;
    publish(caller_pkg, false);
    try {
      control(app_it->second.record, "activate");
    } catch (...) {
    }
    queue_or_send_host_event(caller_pkg, "cross_result:" + token, false);
  }
  std::cerr << "SDCROSS_INTENT=result|caller=" << caller_pkg
            << "|result_code=" << result_code << "|token=" << token << '\n';
  return true;
}

static bool allowed_share_path(const std::string &raw_path, const std::string &caller_pkg,
                               std::string &canon_out) {
  if (raw_path.empty() || raw_path[0] != '/' || raw_path.size() > 1024)
    return false;
  std::error_code ec;
  fs::path canon_p = fs::canonical(raw_path, ec);
  if (ec || !fs::is_regular_file(canon_p, ec) || ec)
    return false;
  std::string canon = canon_p.string();
  if (access(canon.c_str(), R_OK) != 0)
    return false;
  std::vector<std::string> allowed_roots = {
      (runtime_dir() / "share-staging").string(),
      "/home/art/data/shared",
  };
  if (!caller_pkg.empty()) {
    allowed_roots.push_back((apps_dir() / caller_pkg / "data").string());
  }
  if (const char *home = getenv("HOME"); home && home[0] == '/') {
    std::string hs(home);
    for (const char *sub : {"/Pictures", "/Videos", "/Downloads", "/Music", "/Documents", "/android_storage"}) {
      allowed_roots.push_back(hs + sub);
    }
  }
  for (const auto &root : allowed_roots) {
    fs::path root_canon = fs::weakly_canonical(root, ec);
    if (!ec && path_has_dir_prefix(canon, root_canon.string())) {
      canon_out = std::move(canon);
      return true;
    }
  }
  return false;
}

static bool share_to_sailfish_host(const std::string &title,
                                   const std::string &mime_type,
                                   const std::string &text,
                                   const std::string &files_json,
                                   const std::string &caller_pkg) {
  if (!connection)
    return false;
  std::vector<std::string> files;
  if (!files_json.empty()) {
    try {
      Json arr = Json::parse(files_json);
      if (arr.is_array()) {
        for (const auto &item : arr) {
          if (!item.is_string())
            continue;
          std::string canon;
          if (allowed_share_path(item.get<std::string>(), caller_pkg, canon)) {
            files.push_back(std::move(canon));
          }
        }
      }
    } catch (...) {
    }
  }
  std::string safe_title = sanitize_notif_text(title.empty() ? "Share" : title, 128);
  std::string safe_mime = mime_type.empty() ? "text/plain" : mime_type;

  GVariantBuilder resources;
  g_variant_builder_init(&resources, G_VARIANT_TYPE("av"));
  if (!files.empty()) {
    for (const auto &f : files) {
      g_variant_builder_add(&resources, "v", g_variant_new_string(f.c_str()));
    }
  } else if (!text.empty()) {
    GVariantBuilder item;
    g_variant_builder_init(&item, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&item, "{sv}", "type", g_variant_new_string(safe_mime.c_str()));
    g_variant_builder_add(&item, "{sv}", "data", g_variant_new_string(text.c_str()));
    g_variant_builder_add(&item, "{sv}", "name", g_variant_new_string(safe_title.c_str()));
    g_variant_builder_add(&resources, "v", g_variant_builder_end(&item));
  } else {
    g_variant_builder_clear(&resources);
    return false;
  }

  GVariantBuilder cfg;
  g_variant_builder_init(&cfg, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&cfg, "{sv}", "title", g_variant_new_string(safe_title.c_str()));
  g_variant_builder_add(&cfg, "{sv}", "mimeType", g_variant_new_string(safe_mime.c_str()));
  g_variant_builder_add(&cfg, "{sv}", "resources", g_variant_builder_end(&resources));

  GError *e = nullptr;
  GVariant *res = g_dbus_connection_call_sync(
      connection, "org.sailfishos.share", "/", "org.sailfishos.share", "share",
      g_variant_new("(@a{sv})", g_variant_builder_end(&cfg)), nullptr,
      G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, &e);
  if (res) {
    g_variant_unref(res);
    std::cerr << "SDSHARE=dispatched|backend=sailfish-share|mime=" << safe_mime
              << "|files=" << files.size() << '\n';
    return true;
  }
  g_clear_error(&e);
  if (!files.empty()) {
    try {
      spawn_xdg_open("file://" + files.front());
      std::cerr << "SDSHARE=dispatched|backend=xdg-open|mime=" << safe_mime << '\n';
      return true;
    } catch (...) {
    }
  }
  return false;
}

static std::string percent_encode_file_uri(const std::string &path) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out = "file://";
  out.reserve(path.size() + 16);
  for (unsigned char ch : path) {
    if (std::isalnum(ch) || ch == '/' || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('%');
      out.push_back(hex[ch >> 4]);
      out.push_back(hex[ch & 0xF]);
    }
  }
  return out;
}

static bool notify_tracker3_media_file(const std::string &path) {
  if (!connection || path.empty() || path[0] != '/' ||
      path.find("..") != std::string::npos || path.size() > 1024)
    return false;
  const char *home = getenv("HOME");
  if (!home || !*home)
    return false;
  std::error_code ec;
  fs::path canon_p = fs::canonical(path, ec);
  if (ec)
    return false;
  std::string canon = canon_p.string();
  std::string home_str(home);
  if (!path_has_dir_prefix(canon, home_str + "/Pictures") &&
      !path_has_dir_prefix(canon, home_str + "/Videos") &&
      !path_has_dir_prefix(canon, home_str + "/Music") &&
      !path_has_dir_prefix(canon, home_str + "/Downloads") &&
      !path_has_dir_prefix(canon, "/home/art/data/shared")) {
    return false;
  }
  std::string uri = percent_encode_file_uri(canon);
  GVariantBuilder graphs, flags;
  g_variant_builder_init(&graphs, G_VARIANT_TYPE("as"));
  g_variant_builder_init(&flags, G_VARIANT_TYPE("as"));
  g_dbus_connection_call(
      connection, "org.freedesktop.Tracker3.Miner.Files.Control",
      "/org/freedesktop/Tracker3/Miner/Files/Index",
      "org.freedesktop.Tracker3.Miner.Files.Index", "IndexLocation",
      g_variant_new("(sasas)", uri.c_str(), &graphs, &flags), nullptr,
      G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, nullptr, nullptr);
  std::cerr << "SDMEDIASTORE=tracker3_notified|uri=" << uri << '\n';
  return true;
}

static std::string caller_package_for_pid(pid_t pid, bool *can_read_clipboard_out = nullptr) {
  if (can_read_clipboard_out)
    *can_read_clipboard_out = false;
  bool any_window_focus = false;
  for (const auto &[k, e] : entries) {
    if (!e.cleaned && alive(e.record) &&
        (has_focused_app(e) || e.record.value("window_focus", false))) {
      any_window_focus = true;
      break;
    }
  }
  for (const auto &[key, entry] : entries) {
    if (entry.cleaned || !alive(entry.record))
      continue;
    if (entry.record.value("pid", -1) == pid) {
      if (can_read_clipboard_out) {
        bool focused = has_focused_app(entry) || entry.record.value("window_focus", false);
        bool backgrounded = entry.frozen || entry.record.value("task_background", false);
        *can_read_clipboard_out = any_window_focus ? focused : !backgrounded;
      }
      return entry.record.value("package", "");
    }
  }
  return "";
}

static bool is_privileged_host_caller(const std::string &caller_pkg) {
  return caller_pkg.empty() || caller_pkg == "org.saildroid.manager";
}

static void dispatch(GDBusConnection *, const gchar *sender, const gchar *,
                     const gchar *, const gchar *method, GVariant *params,
                     GDBusMethodInvocation *reply, gpointer) {
  try {
    auto caller = caller_credentials(sender);
    if (caller.uid != getuid())
      throw std::runtime_error("Caller UID differs");
    pid_t pid = caller.pid;
    bool caller_focused = false;
    std::string caller_pkg = caller_package_for_pid(pid, &caller_focused);
    const char *a = "", *b = "", *c = "";
    std::string m = method;
    Json out;
    if (m == "ClipboardPut") {
      guint64 in_seq = 0;
      const char *origin = "", *clip_text = "", *clip_html = "";
      g_variant_get(params, "(t&s&s&s)", &in_seq, &origin, &clip_text,
                    &clip_html);
      std::string pkg = origin;
      if (!pkg.empty() && !valid_package(pkg))
        throw std::runtime_error("Invalid clipboard origin package");
      if (!is_privileged_host_caller(caller_pkg) && !pkg.empty() && pkg != caller_pkg)
        throw std::runtime_error("Clipboard origin package differs from caller");
      std::string t = clip_text, h = clip_html;
      if (t.size() + h.size() > kMaxClipboardBytes)
        throw std::runtime_error("Clipboard payload exceeds 1 MiB");
      uint64_t next = ++session_clipboard.counter;
      if (in_seq == 0) {
        session_clipboard.seq = 0;
        session_clipboard.origin = std::move(pkg);
        session_clipboard.text.clear();
        session_clipboard.html.clear();
        clear_session_clipboard_media();
      } else {
        session_clipboard.seq = next;
        session_clipboard.origin = std::move(pkg);
        session_clipboard.text = std::move(t);
        session_clipboard.html = std::move(h);
      }
      g_dbus_method_invocation_return_value(reply, nullptr);
      return;
    }
    if (m == "ClipboardGet") {
      if (!is_privileged_host_caller(caller_pkg) && !caller_focused) {
        g_dbus_method_invocation_return_value(
            reply, g_variant_new("(tss)", (guint64)0, "", ""));
        return;
      }
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(tss)", (guint64)session_clipboard.seq,
                               session_clipboard.text.c_str(),
                               session_clipboard.html.c_str()));
      return;
    }
    if (m == "ClipboardPutMedia") {
      guint64 in_seq = 0;
      const char *origin = "", *raw_mime = "";
      gint32 fd_index = -1;
      g_variant_get(params, "(t&s&sh)", &in_seq, &origin, &raw_mime, &fd_index);
      std::string pkg = origin;
      if (!pkg.empty() && !valid_package(pkg))
        throw std::runtime_error("Invalid clipboard media origin package");
      if (!is_privileged_host_caller(caller_pkg) && !pkg.empty() && pkg != caller_pkg)
        throw std::runtime_error("Clipboard media origin package differs from caller");
      if (in_seq == 0) {
        clear_session_clipboard_media();
        g_dbus_method_invocation_return_value(reply, nullptr);
        return;
      }
      std::string mime = normalize_clip_image_mime(raw_mime);
      if (mime.empty())
        throw std::runtime_error("Unsupported clipboard media MIME type");
      GDBusMessage *msg = g_dbus_method_invocation_get_message(reply);
      GUnixFDList *fd_list = msg ? g_dbus_message_get_unix_fd_list(msg) : nullptr;
      if (!fd_list || fd_index < 0 || fd_index >= g_unix_fd_list_get_length(fd_list))
        throw std::runtime_error("Missing clipboard media file descriptor");
      GError *fd_err = nullptr;
      int src_fd = g_unix_fd_list_get(fd_list, fd_index, &fd_err);
      if (src_fd < 0) {
        std::string em = fd_err ? fd_err->message : "Invalid clipboard media FD";
        g_clear_error(&fd_err);
        throw std::runtime_error(em);
      }
      (void)lseek(src_fd, 0, SEEK_SET);
      std::vector<char> bytes;
      bytes.reserve(65536);
      char buf[16384];
      bool too_large = false;
      for (;;) {
        ssize_t n = read(src_fd, buf, sizeof(buf));
        if (n > 0) {
          if (bytes.size() + static_cast<size_t>(n) > kMaxClipboardMediaBytes) {
            too_large = true;
            break;
          }
          bytes.insert(bytes.end(), buf, buf + n);
        } else if (n == 0) {
          break;
        } else if (errno == EINTR) {
          continue;
        } else {
          close(src_fd);
          throw std::runtime_error("Failed reading clipboard media FD");
        }
      }
      close(src_fd);
      if (too_large)
        throw std::runtime_error("Clipboard media payload exceeds 16 MiB");
      if (bytes.empty())
        throw std::runtime_error("Clipboard media payload is empty");
      int stored_fd = create_sealed_memfd(bytes.data(), bytes.size());
      if (stored_fd < 0)
        throw std::runtime_error("Failed allocating clipboard media store");
      clear_session_clipboard_media();
      session_clipboard.media_seq = ++session_clipboard.counter;
      session_clipboard.media_mime = std::move(mime);
      session_clipboard.media_fd = stored_fd;
      session_clipboard.media_size = bytes.size();
      g_dbus_method_invocation_return_value(reply, nullptr);
      return;
    }
    if (m == "ClipboardGetMedia") {
      bool allowed = is_privileged_host_caller(caller_pkg) || caller_focused;
      int out_fd = -1;
      guint64 out_seq = 0;
      std::string out_mime;
      if (allowed && session_clipboard.media_seq > 0 && session_clipboard.media_fd >= 0) {
        out_fd = fcntl(session_clipboard.media_fd, F_DUPFD_CLOEXEC, 3);
        if (out_fd >= 0) {
          (void)lseek(out_fd, 0, SEEK_SET);
          out_seq = session_clipboard.media_seq;
          out_mime = session_clipboard.media_mime;
        }
      }
      if (out_fd < 0) {
        out_fd = create_sealed_memfd("", 0);
        out_seq = 0;
        out_mime.clear();
      }
      GUnixFDList *fd_list = g_unix_fd_list_new();
      GError *fd_err = nullptr;
      gint idx = (out_fd >= 0) ? g_unix_fd_list_append(fd_list, out_fd, &fd_err) : -1;
      if (out_fd >= 0) close(out_fd);
      if (idx < 0) {
        std::string em = fd_err ? fd_err->message : "Failed attaching clipboard media FD";
        g_clear_error(&fd_err);
        g_object_unref(fd_list);
        throw std::runtime_error(em);
      }
      g_dbus_method_invocation_return_value_with_unix_fd_list(
          reply, g_variant_new("(tsh)", out_seq, out_mime.c_str(), idx), fd_list);
      g_object_unref(fd_list);
      return;
    }
    if (m == "ReclaimMemory") {
      gint32 target_mb = 0;
      g_variant_get(params, "(i)", &target_mb);
      int count = reclaim_background_memory(
          std::clamp<gint64>(target_mb, 0, 1024), false);
      g_dbus_method_invocation_return_value(reply, g_variant_new("(i)", count));
      return;
    }
    if (m == "RegisterHost") {
      g_variant_get(params, "(&s&s)", &a, &b);
      std::string key = a;
      Json r = Json::parse(b);
      std::string package = r.at("package"), role = r.at("role");
      if (!valid_package(package) || key.find('/') != key.npos ||
          key.size() > 200)
        throw std::runtime_error("Invalid host identity");
      if (fs::canonical("/proc/" + std::to_string(pid) + "/exe") !=
          component / "libexec/saildroid-host")
        throw std::runtime_error("Host executable differs");
      // A new launch can beat exit retirement after its predecessor exits.
      // Retire that generation, including its services, before overwriting the
      // per-package entry with the new lease.
      if (entries.count(key) && !alive(entries[key].record))
        retire_entry(key);
      if (entries.count(key) && alive(entries[key].record)) {
        if (entries[key].record.at("pid") == pid) {
          entries[key].sender = sender;
          std::string same = entries[key].record.dump();
          g_dbus_method_invocation_return_value(
              reply, g_variant_new("(bs)", true, same.c_str()));
          return;
        }
        std::string existing = entries[key].record.dump();
        if (role == "activity") {
          thaw_family(package, "register-dup", true);
          if (entries[key].record.value("headless", false)) {
            entries[key].record["role"] = "activity";
            entries[key].record["headless"] = false;
            entries[key].headless_caller_pkg.clear();
          }
          latest_activation = key;
          entries[key].record["activation_serial"] = ++activation_serial;
          publish(key, false);
        }
        g_dbus_method_invocation_return_value(
            reply, g_variant_new("(bs)", false, existing.c_str()));
        return;
      }
      if (role == "service") {
        std::string owner_lid = r.value("owner_launch_id", "");
        bool headless_standalone = r.value("headless", false) && owner_lid.empty();
        if (headless_standalone) {
          if (!fs::is_regular_file(apps_dir() / package / "record.json"))
            throw std::runtime_error("Standalone headless package not installed");
          thaw_family(package, "headless-register", false);
        } else {
          auto owner_it = find_live_activity_owner(package, owner_lid);
          if (owner_it == entries.end())
            throw std::runtime_error("Service owner ended");
          if (r.at("component") != owner_it->second.record.at("component"))
            throw std::runtime_error("Service component differs");
          thaw_family(package, "service-register", false);
        }
      }
      r["pid"] = pid;
      r["start_ticks"] = start_ticks(pid);
      r["boot"] = boot_id();
      r["schema"] = 3;
      r["state"] = "starting";
      r["supervisor_pid"] = nullptr;
      r["process_group"] = pid;
      r["frozen"] = false;
      if (entries.count(key)) {
        detach_entry_watches(entries[key]);
        if (entries[key].lease >= 0) {
          close(entries[key].lease);
          entries[key].lease = -1;
        }
      }
      int lease = acquire_lease(key);
      if (r.contains("app_record_sha256")) {
        try {
          if (sha(read_text(apps_dir() / package /
                            "record.json")) !=
              r.at("app_record_sha256").get<std::string>())
            throw std::runtime_error(
                "Application installation changed during launch");
        } catch (...) {
          close(lease);
          throw;
        }
      }
      if (role == "activity") {
        latest_activation = key;
        r["activation_serial"] = ++activation_serial;
      }
      Entry entry;
      entry.record = r;
      entry.sender = sender;
      entry.lease = lease;
      entry.headless_last_active_us = g_get_monotonic_time();
      if (role == "service" && r.value("headless", false) &&
          r.value("owner_launch_id", "").empty()) {
        auto hcit = pending_headless_caller.find(package);
        if (hcit != pending_headless_caller.end()) {
          entry.headless_caller_pkg = hcit->second;
          pending_headless_caller.erase(hcit);
        }
      }
      entries[key] = std::move(entry);
      if (role != "broker")
        (void)ensure_instance_cgroup(entries[key], key);
      if (!attach_pidfd(key))
        ensure_orphan_timer();
      pending_child_until_us.erase(package);
      if (role == "activity")
        apply_family_tier(package, TIER_FOREGROUND_UI);
      else if (!r.value("activity_component", "").empty())
        sd_sched_apply_tier_with_topology(pid, TIER_FOREGROUND_UI, true, host_topology);
      publish(key, true);
      std::string result = entries.at(key).record.dump();
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(bs)", true, result.c_str()));
      return;
    }
    if (m == "EnsureBroker") {
      auto it = entries.find("org.saildroid.binder");
      bool exists = it != entries.end() && alive(it->second.record);
      static gint64 started = 0;
      if (!exists && g_get_monotonic_time() - started > 2000000) {
        started = g_get_monotonic_time();
        launch({"--broker"});
      }
    } else if (m == "OpenApplication") {
      g_variant_get(params, "(&s)", &a);
      if (!valid_package(a) || std::string(a).rfind("org.saildroid.", 0) == 0)
        throw std::runtime_error("Invalid application");
      auto existing_it = entries.find(a);
      if (existing_it != entries.end() && existing_it->second.tombstoned) {
        existing_it->second.tombstoned = false;
        existing_it->second.record["tombstoned"] = false;
        // Keep .saildroid-tombstone-armed on disk for cold relaunch restoration;
        // only remove it if the process is still alive (stale marker).
        if (!existing_it->second.cleaned && alive(existing_it->second.record))
          clear_app_tombstone_armed_if_live(a);
      }
      if (existing_it != entries.end() && !existing_it->second.cleaned &&
          alive(existing_it->second.record) &&
          existing_it->second.record.value("headless", false)) {
        thaw_family(a, "open-headless-app", true);
        existing_it->second.record["role"] = "activity";
        existing_it->second.record["headless"] = false;
        existing_it->second.headless_caller_pkg.clear();
        latest_activation = a;
        existing_it->second.record["activation_serial"] = ++activation_serial;
        publish(a, true);
        dispatch_control_async(existing_it->second.record, "event open_main", nullptr);
      } else {
        thaw_family(a, "open-app", true);
        std::vector<std::string> req = {"--package", a};
        if (!try_zygote_launch(req))
          launch(std::move(req));
      }
    } else if (m == "OpenExternalUrl") {
      g_variant_get(params, "(&s)", &a);
      open_external_url_on_host(a);
    } else if (m == "OpenHostSettings") {
      g_variant_get(params, "(&s)", &a);
      open_host_settings_page(a);
    } else if (m == "OpenInstaller") {
      g_variant_get(params, "(&s)", &a);
      open_installer_on_host(a, caller_pkg, is_privileged_host_caller(caller_pkg));
    } else if (m == "NotifyPackageChanged") {
      gboolean replacing = FALSE;
      g_variant_get(params, "(&s&sb)", &a, &b, &replacing);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("Package change broadcast requires manager privilege");
      notify_package_changed_on_host(a, b, replacing != FALSE);
    } else if (m == "ForceStopPackage") {
      g_variant_get(params, "(&s)", &a);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("ForceStopPackage requires manager privilege");
      gint32 count = force_stop_package_on_host(a);
      // Also stop matching package inside the active container slot.
      for (const char *slot_name : {"api33"}) {
        if (saildroid::policy::is_container_slot_running(slot_name)) {
          int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
          if (cfd >= 0) {
            struct timeval tv{5, 0};
            ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            sockaddr_un caddr{};
            caddr.sun_family = AF_UNIX;
            std::strncpy(caddr.sun_path, "/run/saildroid/containerd.sock", sizeof(caddr.sun_path) - 1);
            if (::connect(cfd, reinterpret_cast<struct sockaddr *>(&caddr), sizeof(caddr)) == 0) {
              std::string payload =
                  Json{{"action", "force_stop"}, {"slot_id", slot_name}, {"package", a}}.dump() + "\n";
              (void)::send(cfd, payload.data(), payload.size(), MSG_NOSIGNAL);
              char buf[512];
              ssize_t rn = ::recv(cfd, buf, sizeof(buf) - 1, 0);
              if (rn > 0) {
                buf[rn] = '\0';
                try {
                  auto j = Json::parse(buf);
                  if (j.value("stopped", false)) count++;
                } catch (...) {
                }
              }
            }
            ::close(cfd);
          }
        }
      }
      g_dbus_method_invocation_return_value(reply, g_variant_new("(i)", count));
      return;
    } else if (m == "UpdateMediaSession") {
      const char *mpkg = "", *mapp = "", *mtitle = "", *martist = "", *malbum = "", *mart_url = "";
      gint32 mstate = 0;
      gint64 mdur = 0, mpos = 0, mact = 0;
      g_variant_get(params, "(&s&s&s&s&sixxx&s)", &mpkg, &mapp, &mtitle, &martist,
                    &malbum, &mstate, &mdur, &mpos, &mact, &mart_url);
      if (!is_privileged_host_caller(caller_pkg) && caller_pkg != mpkg)
        throw std::runtime_error("Media session package differs from caller");
      std::string mpris_instance;
      for (const auto &[k, entry] : entries) {
        if (!entry.cleaned && alive(entry.record) &&
            entry.record.at("pid") == pid &&
            entry.record.value("package", "") == mpkg) {
          if (entry.record.value("role", "") == "activity") {
            mpris_instance = k;
            break;
          }
          std::string olid = entry.record.value("owner_launch_id", "");
          if (!olid.empty()) {
            auto owner_it = find_live_activity_owner(mpkg, olid);
            if (owner_it != entries.end()) {
              mpris_instance = owner_it->first;
              break;
            }
          }
        }
      }
      update_mpris_media_session(mpkg, mapp, mtitle, martist, malbum, mstate,
                                 mdur, mpos, mact, mart_url, mpris_instance);
    } else if (m == "KernelCaps") {
      std::string caps_json = sd_kernel_caps().to_json().dump();
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(s)", caps_json.c_str()));
      return;
    } else if (m == "GetApiPolicy") {
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      std::string snap = saildroid::policy::build_policy_snapshot_json(kc, pol, slots).dump();
      g_dbus_method_invocation_return_value(reply, g_variant_new("(s)", snap.c_str()));
      return;
    } else if (m == "SetGlobalApiPolicy") {
      const char *mode_c = "";
      gint32 req_api = 0;
      g_variant_get(params, "(&si)", &mode_c, &req_api);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("SetGlobalApiPolicy requires manager privilege");
      std::string mode = mode_c ? mode_c : "";
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      bool ok = false;
      std::string detail;
      if (mode != "auto" && mode != "manual") {
        detail = "Unsupported global_mode (expected auto|manual)";
      } else if (mode == "manual" && !saildroid::policy::is_supported_api(req_api)) {
        detail = "Unsupported API tier (expected 28|33)";
      } else {
        bool eligible = true;
        if (mode == "manual") {
          for (const auto &s : slots) {
            if (s.spec.api == req_api) {
              if (!s.kernel_eligible) {
                eligible = false;
                detail = s.block_reason;
              } else if (!s.installed) {
                eligible = false;
                detail = "槽位 " + std::string(s.spec.slot_id) + " 尚未安装";
              }
            }
          }
        }
        if (eligible) {
          pol.global_mode = mode;
          if (mode == "manual") pol.manual_api = req_api;
          pol.per_app.clear();
          if (saildroid::policy::save_api_policy(pol)) {
            ok = true;
            int eff = saildroid::policy::resolve_global_api(pol, slots);
            // Enforce strict single-active-slot mutual exclusion:
            // stop any non-active container slot synchronously, and stop all API 28
            // user apps + idle Zygote whenever switching to a high-API container slot.
            stop_other_container_slots(eff, true);
            int32_t stopped_28 = (eff != 28) ? stop_all_api28_user_apps() : 0;
            detail = "已切换为单一引擎 API " + std::to_string(eff) +
                     (stopped_28 > 0 ? "（已停止旧 API 28 应用）" : "（已自动互斥清理其他引擎）");
            out = Json{{"event", "api_policy_changed"}, {"effective_global_api", eff}};
          } else {
            detail = "Failed writing api-policy.json";
          }
        }
      }
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(bs)", ok ? TRUE : FALSE, detail.c_str()));
      if (!out.is_null())
        notify_state_changed("api_policy");
      return;
    } else if (m == "SetAppApiOverride") {
      const char *pkg_c = "", *ov_c = "";
      g_variant_get(params, "(&s&s)", &pkg_c, &ov_c);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("SetAppApiOverride requires manager privilege");
      std::string pkg = pkg_c ? pkg_c : "";
      std::string ov = ov_c ? ov_c : "";
      auto kc = saildroid::sfos::probe_kernel_caps();
      auto slots = saildroid::policy::discover_slots(kc);
      auto pol = saildroid::policy::load_api_policy();
      int eff = saildroid::policy::resolve_global_api(pol, slots);
      bool ok = false;
      std::string detail;
      if (!saildroid::policy::valid_package_name(pkg)) {
        detail = "Invalid package name";
      } else if (ov == "auto" || std::atoi(ov.c_str()) == eff) {
        pol.per_app.clear();
        ok = saildroid::policy::save_api_policy(pol);
        detail = ok ? ("当前已统一使用全局 API " + std::to_string(eff))
                    : "Failed writing api-policy.json";
        if (ok) {
          out = Json{{"event", "app_api_changed"}, {"package", pkg}, {"override", "auto"}};
        }
      } else {
        ok = false;
        detail = "当前仅允许同时启用一个 API 引擎（API " + std::to_string(eff) +
                 "），请在「引擎」页统一切换全局 API";
      }
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(bs)", ok ? TRUE : FALSE, detail.c_str()));
      if (!out.is_null())
        notify_state_changed("api_policy");
      return;
    } else if (m == "ControlRuntimeSlot") {
      const char *slot_c = "", *act_c = "";
      g_variant_get(params, "(&s&s)", &slot_c, &act_c);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("ControlRuntimeSlot requires manager privilege");
      std::string slot_id = slot_c ? slot_c : "";
      std::string action = act_c ? act_c : "";
      int api = saildroid::policy::api_for_slot_id(slot_id);
      bool ok = false;
      std::string detail;
      if (api == 0 || api == 28) {
        detail = "仅高版本容器槽位 (api33) 需要启停控制，API 28 为按需无常驻进程";
      } else if (action != "start" && action != "stop" && action != "status") {
        detail = "Unsupported slot action (expected start|stop|status)";
      } else if (action == "status") {
        ok = true;
        detail = saildroid::policy::is_container_slot_running(slot_id) ? "running" : "stopped";
      } else {
        auto kc = saildroid::sfos::probe_kernel_caps();
        auto slots = saildroid::policy::discover_slots(kc);
        bool ready = false;
        for (const auto &s : slots) {
          if (s.spec.slot_id == slot_id) {
            if (!s.kernel_eligible) detail = s.block_reason;
            else if (!s.installed) detail = "槽位 " + slot_id + " 尚未安装";
            else ready = true;
          }
        }
        fs::path contd = component / "libexec/saildroid-containerd";
        if (ready && !fs::is_regular_file(contd)) {
          ready = false;
          detail = "容器监督器 saildroid-containerd 未安装";
        }
        if (ready) {
          if (action == "start") {
            // Strict single-active-slot mutual exclusion: stop any other container
            // slot and all running API 28 user apps, and align global API to this slot.
            stop_other_container_slots(api, true);
            (void)stop_all_api28_user_apps();
            auto pol = saildroid::policy::load_api_policy();
            pol.global_mode = "manual";
            pol.manual_api = api;
            pol.per_app.clear();
            (void)saildroid::policy::save_api_policy(pol);
            out = Json{{"event", "api_policy_changed"}, {"effective_global_api", api}};
          }
          pid_t cp = fork();
          if (cp == 0) {
            std::string flag = (action == "start") ? "--start" : "--stop";
            execl(contd.c_str(), contd.c_str(), "--slot", slot_id.c_str(), flag.c_str(), nullptr);
            _exit(127);
          }
          if (cp > 0) {
            int st = 0;
            waitpid(cp, &st, 0);
            ok = (WIFEXITED(st) && WEXITSTATUS(st) == 0);
            detail = ok ? (action == "start" ? "容器槽位已启动并设为唯一生效引擎" : "容器槽位已停止")
                        : ("容器槽位操作失败 (rc=" + std::to_string(WEXITSTATUS(st)) + ")");
          }
        }
      }
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(bs)", ok ? TRUE : FALSE, detail.c_str()));
      if (!out.is_null())
        notify_state_changed("api_policy");
      return;
    } else if (m == "ContainerControl") {
      const char *slot_c = "", *req_c = "";
      g_variant_get(params, "(&s&s)", &slot_c, &req_c);
      if (!is_privileged_host_caller(caller_pkg))
        throw std::runtime_error("ContainerControl requires manager privilege");
      std::string slot_id = slot_c ? slot_c : "";
      std::string req_raw = req_c ? req_c : "{}";
      Json rep;
      try {
        int api = saildroid::policy::api_for_slot_id(slot_id);
        if (api != 33) {
          rep = Json{{"ok", false}, {"detail", "Unsupported container slot"}};
        } else {
          Json req = Json::parse(req_raw);
          std::string act = req.value("action", "");
          static const std::set<std::string> kAllowed = {
              "status", "apps_status", "memory_status", "memory_set",
              "memory_reclaim", "power_status", "power_set", "power_freeze",
              "power_thaw", "autostart_status", "autostart_set",
              "fusion_status", "fusion_set", "force_stop", "clear_cache",
              "uninstall", "app_perms", "app_logs", "set_app_notifications",
              "open_app_settings", "start", "stop", "slot_install_start",
              "slot_install_check", "slot_install_status", "slot_install_cancel",
              "slot_remove"};
          if (kAllowed.count(act) == 0) {
            rep = Json{{"ok", false}, {"detail", "Unsupported container action"}};
          } else {
            req["slot_id"] = slot_id;
            int cfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (cfd < 0) {
              rep = Json{{"ok", false}, {"detail", "containerd socket() failed"}};
            } else {
              int tsec = (act == "start" || act == "stop" || act == "uninstall" ||
                          act == "slot_install_check" || act == "slot_remove")
                             ? 45
                             : 10;
              struct timeval tv{tsec, 0};
              ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
              ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
              sockaddr_un caddr{};
              caddr.sun_family = AF_UNIX;
              std::strncpy(caddr.sun_path, "/run/saildroid/containerd.sock",
                           sizeof(caddr.sun_path) - 1);
              if (::connect(cfd, reinterpret_cast<struct sockaddr *>(&caddr), sizeof(caddr)) != 0) {
                rep = Json{{"ok", false}, {"daemon_offline", true}, {"detail", "saildroid-containerd 未运行"}};
              } else {
                std::string wire = req.dump() + "\n";
                size_t off = 0;
                bool sent = true;
                while (off < wire.size()) {
                  ssize_t wn = ::send(cfd, wire.data() + off, wire.size() - off, MSG_NOSIGNAL);
                  if (wn < 0 && errno == EINTR) continue;
                  if (wn <= 0) { sent = false; break; }
                  off += static_cast<size_t>(wn);
                }
                std::string resp_line;
                if (sent) {
                  char buf[4096];
                  while (resp_line.size() < 256 * 1024) {
                    ssize_t rn = ::recv(cfd, buf, sizeof(buf), 0);
                    if (rn < 0 && errno == EINTR) continue;
                    if (rn <= 0) break;
                    resp_line.append(buf, static_cast<size_t>(rn));
                    auto nl = resp_line.find('\n');
                    if (nl != std::string::npos) {
                      resp_line.resize(nl);
                      break;
                    }
                  }
                }
                if (resp_line.empty()) {
                  rep = Json{{"ok", false}, {"detail", "containerd empty response"}};
                } else {
                  rep = Json::parse(resp_line);
                }
              }
              ::close(cfd);
            }
          }
        }
      } catch (const std::exception &ex) {
        rep = Json{{"ok", false}, {"detail", ex.what()}};
      }
      std::string out_s = rep.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      g_dbus_method_invocation_return_value(reply, g_variant_new("(s)", out_s.c_str()));
      return;
    } else if (m == "NotificationsAvailable") {
      gboolean avail = host_notifications_available() ? TRUE : FALSE;
      g_dbus_method_invocation_return_value(reply, g_variant_new("(b)", avail));
      return;
    } else if (m == "PostNotification") {
      const char *pkg = "", *nkey = "", *ntag = "", *app_name = "",
                 *title = "", *body = "", *icon_path = "", *chan = "";
      gint32 aid = 0, prio = 0, prog = 0, prog_max = 0;
      gboolean ongoing = FALSE;
      g_variant_get(params, "(&s&s&si&s&s&s&s&siiib)", &pkg, &nkey, &ntag,
                    &aid, &app_name, &title, &body, &icon_path, &chan, &prio,
                    &prog, &prog_max, &ongoing);
      if (!is_privileged_host_caller(caller_pkg) && caller_pkg != pkg)
        throw std::runtime_error("Notification package differs from caller");
      std::string checked_icon = valid_notif_icon_path(icon_path, pkg) ? icon_path : "";
      guint32 hid = post_host_notification(
          pkg, nkey, ntag, aid, app_name, title, body, checked_icon, chan, prio,
          prog, prog_max, ongoing != FALSE);
      g_dbus_method_invocation_return_value(reply, g_variant_new("(u)", hid));
      return;
    } else if (m == "CancelNotification") {
      g_variant_get(params, "(&s&s)", &a, &b);
      if (!is_privileged_host_caller(caller_pkg) && caller_pkg != a)
        throw std::runtime_error("Notification package differs from caller");
      cancel_host_notification(a, b);
    } else if (m == "CancelAllNotifications") {
      g_variant_get(params, "(&s)", &a);
      if (!is_privileged_host_caller(caller_pkg) && caller_pkg != a)
        throw std::runtime_error("Notification package differs from caller");
      cancel_all_host_notifications(a);
    } else if (m == "StartCrossAppIntent") {
      const char *caller_pkg_arg = "", *target_pkg = "", *target_cls = "",
                 *intent_json = "", *req_tok = "";
      g_variant_get(params, "(&s&s&s&s&s)", &caller_pkg_arg, &target_pkg,
                    &target_cls, &intent_json, &req_tok);
      if (!is_privileged_host_caller(caller_pkg) && caller_pkg != caller_pkg_arg)
        throw std::runtime_error("Cross-app intent caller differs");
      std::string tok = start_cross_app_intent(
          caller_pkg_arg, target_pkg, target_cls, intent_json, req_tok);
      g_dbus_method_invocation_return_value(reply,
                                            g_variant_new("(s)", tok.c_str()));
      return;
    } else if (m == "FetchCrossAppPayload") {
      g_variant_get(params, "(&s)", &a);
      std::string payload = fetch_cross_app_payload(a);
      g_dbus_method_invocation_return_value(
          reply, g_variant_new("(s)", payload.c_str()));
      return;
    } else if (m == "DeliverCrossAppResult") {
      const char *tok = "", *res_json = "";
      gint32 res_code = 0;
      g_variant_get(params, "(&si&s)", &tok, &res_code, &res_json);
      gboolean ok =
          deliver_cross_app_result(tok, res_code, res_json) ? TRUE : FALSE;
      g_dbus_method_invocation_return_value(reply, g_variant_new("(b)", ok));
      return;
    } else if (m == "ShareToHost") {
      const char *title = "", *mime = "", *text = "", *files_json = "";
      g_variant_get(params, "(&s&s&s&s)", &title, &mime, &text, &files_json);
      gboolean ok =
          share_to_sailfish_host(title, mime, text, files_json, caller_pkg) ? TRUE : FALSE;
      g_dbus_method_invocation_return_value(reply, g_variant_new("(b)", ok));
      return;
    } else if (m == "NotifyMediaFile") {
      g_variant_get(params, "(&s)", &a);
      gboolean ok = notify_tracker3_media_file(a) ? TRUE : FALSE;
      g_dbus_method_invocation_return_value(reply, g_variant_new("(b)", ok));
      return;
    } else if (m == "StartService" || m == "StartActivityProcess" || m == "StartProviderProcess" || m == "StartReceiverProcess") {
      g_variant_get(params, "(&s&s&s)", &a, &b, &c);
      if (!valid_package(a) || !valid_component(b) || !valid_process_name(c))
        throw std::runtime_error("Invalid service identity");
      auto it = entries.end();
      bool caller_owned = false;
      const std::string owner_keys[2] = {std::string(a), std::string(a) + ".car"};
      for (const auto &ok : owner_keys) {
        auto cand = entries.find(ok);
        if (cand != entries.end() && !cand->second.cleaned &&
            alive(cand->second.record) && cand->second.record.at("pid") == pid) {
          it = cand;
          caller_owned = true;
          break;
        }
      }
      if (!caller_owned) {
        for (auto &[key, entry] : entries) {
          if (!entry.cleaned && alive(entry.record) &&
              entry.record.at("pid") == pid &&
              entry.record.value("package", "") == a) {
            std::string olid = entry.record.value("owner_launch_id", "");
            if (!olid.empty()) {
              auto cand = find_live_activity_owner(a, olid);
              if (cand != entries.end()) {
                it = cand;
                caller_owned = true;
                break;
              }
            }
          }
        }
      }
      if (it == entries.end())
        it = find_live_activity_owner(a);
      bool cross_pkg_allowed =
          !caller_owned && m != "StartActivityProcess" &&
          (!caller_pkg.empty() || is_privileged_host_caller(caller_pkg)) &&
          fs::is_regular_file(apps_dir() / std::string(a) / "record.json");
      if (!caller_owned && !cross_pkg_allowed) {
        if (it == entries.end() || !alive(it->second.record))
          throw std::runtime_error("Service application owner ended");
        throw std::runtime_error(
            "Service caller differs from application family");
      }
      if (it != entries.end() && alive(it->second.record)) {
        thaw_family(a, "start-child", m == "StartActivityProcess");
        if (std::string(c) == std::string(a)) {
          // Target package's main process is already running as the activity owner.
          g_dbus_method_invocation_return_value(reply, nullptr);
          return;
        }
        pending_child_until_us[a] = g_get_monotonic_time() + 3000000;
        std::vector<std::string> req = {
            "--package",
            a,
            m == "StartService"           ? "--service"
            : m == "StartActivityProcess" ? "--activity-process"
            : m == "StartReceiverProcess" ? "--receiver-process"
                                          : "--provider-process",
            b,
            "--process",
            c,
            "--owner-launch",
            it->second.record.at("launch_id"),
            "--component",
            it->second.record.at("component")};
        if (!try_zygote_launch(req))
          launch(std::move(req));
      } else if (cross_pkg_allowed) {
        // Standalone headless spawn for cross-package exported service/provider/receiver
        // (e.g. microG com.google.android.gms / com.android.vending).
        if (std::string(c) == std::string(a)) {
          auto head_it = entries.find(a);
          if (head_it != entries.end() && !head_it->second.cleaned && alive(head_it->second.record)) {
            head_it->second.headless_last_active_us = g_get_monotonic_time();
            if (!caller_pkg.empty())
              head_it->second.headless_caller_pkg = caller_pkg;
            thaw_family(a, "start-headless-existing", false);
            g_dbus_method_invocation_return_value(reply, nullptr);
            return;
          }
          if (!caller_pkg.empty())
            pending_headless_caller[std::string(a)] = caller_pkg;
          thaw_family(a, "start-headless-main", false);
          pending_child_until_us[a] = g_get_monotonic_time() + 3000000;
          std::vector<std::string> req = {
              "--package", a, "--headless", "--component", component.string()};
          if (!try_zygote_launch(req))
            launch(std::move(req));
        } else {
          std::string svc_key = std::string(a) + ".service." + sha(c).substr(0, 16);
          auto svc_it = entries.find(svc_key);
          if (svc_it != entries.end() && !svc_it->second.cleaned && alive(svc_it->second.record)) {
            svc_it->second.headless_last_active_us = g_get_monotonic_time();
            if (!caller_pkg.empty())
              svc_it->second.headless_caller_pkg = caller_pkg;
            thaw_family(a, "start-headless-svc-existing", false);
            g_dbus_method_invocation_return_value(reply, nullptr);
            return;
          }
          if (!caller_pkg.empty())
            pending_headless_caller[std::string(a)] = caller_pkg;
          thaw_family(a, "start-headless-svc", false);
          pending_child_until_us[a] = g_get_monotonic_time() + 3000000;
          std::vector<std::string> req = {
              "--package",
              a,
              m == "StartService"           ? "--service"
              : m == "StartReceiverProcess" ? "--receiver-process"
                                            : "--provider-process",
              b,
              "--process",
              c,
              "--headless",
              "--component",
              component.string()};
          if (!try_zygote_launch(req))
            launch(std::move(req));
        }
      } else {
        throw std::runtime_error("Service application owner ended");
      }
    } else {
      int number = 0;
      gint32 fd_index = -1;
      gboolean flag_active = FALSE;
      if (m == "WindowEvent")
        g_variant_get(params, "(&s&si)", &a, &b, &number);
      else if (m == "WatchWaylandFd")
        g_variant_get(params, "(&sh)", &a, &fd_index);
      else if (m == "SetProcessFlag")
        g_variant_get(params, "(&s&sb)", &a, &b, &flag_active);
      else if (m == "SetState" || m == "Close" || m == "Activate" || m == "ActivateApplication")
        g_variant_get(params, "(&s&s)", &a, &b);
      else
        g_variant_get(params, "(&s)", &a);
      auto it = entries.find(a);
      if (m == "GetState") {
        if (it != entries.end() && !it->second.cleaned && !alive(it->second.record))
          retire_entry(a);
        Json record = it == entries.end() ? Json::object() : it->second.record;
        record["running"] = alive(record);
        std::string result = record.dump();
        g_dbus_method_invocation_return_value(
            reply, g_variant_new("(s)", result.c_str()));
        return;
      }
      if (it == entries.end() || !alive(it->second.record)) {
        if (it != entries.end() && !it->second.cleaned)
          retire_entry(a);
        throw std::runtime_error("Host no longer exists");
      }
      auto &host = it->second;
      if (m == "Freeze") {
        if (!is_privileged_host_caller(caller_pkg) &&
            host.record.value("package", "") != caller_pkg)
          throw std::runtime_error("Cannot freeze another application");
        std::string pkg = host.record.value("package", "");
        cancel_freeze_timer(pkg);
        for (auto &[k, e] : entries) {
          if (e.cleaned || !alive(e.record) || e.record.value("role", "") == "broker")
            continue;
          if (e.record.value("package", "") != pkg)
            continue;
          if (!e.frozen) {
            freeze_entry(e, k);
            e.last_frozen_us = g_get_monotonic_time();
            publish(k, false);
          }
        }
        g_dbus_method_invocation_return_value(reply, nullptr);
        return;
      }
      if (m == "Thaw") {
        thaw_family(host.record.value("package", ""), "explicit-thaw", false);
        g_dbus_method_invocation_return_value(reply, nullptr);
        return;
      }
      if ((m == "Close" || m == "Activate" || m == "ActivateApplication") &&
          host.record.value("launch_id", "") != b)
        throw std::runtime_error("Host generation differs");
      if (m == "ActivateApplication") {
        thaw_family(host.record.value("package", ""), "activate-app", true);
        auto selected=it;
        latest_activation=selected->first;
        selected->second.record["activation_serial"]=++activation_serial;
        publish(selected->first, false);control(selected->second.record,"activate");
      } else if (m == "Activate") {
        thaw_family(host.record.value("package", ""), "activate", true);
        latest_activation = a;
        host.record["activation_serial"] = ++activation_serial;
        publish(a, false);
        control(host.record, "activate");
      } else if (m == "Close") {
        if (!is_privileged_host_caller(caller_pkg) &&
            host.record.value("package", "") != caller_pkg)
          throw std::runtime_error("Cannot close another application");
        host.record["close_requested"] = true;
        host.record["state"] = "closing";
        thaw_family(host.record.value("package", ""), "close", false);
        publish(a, true);
        gint64 close_grace_us = env_ms("SAILDROID_CLOSE_GRACE_MS", 4000) * 1000;
        push_retiring_family(host.record, g_get_monotonic_time() + close_grace_us,
                             host.cgroup_dir, true);
        ensure_retiring_timer();
        try {
          control(host.record, "close");
        } catch (...) {
          signal_owned(host.record, SIGCONT);
          signal_owned(host.record, SIGTERM);
        }
      } else {
        if (host.record.at("pid") != pid ||
            (host.sender != sender && !host.sender.empty()))
          throw std::runtime_error("Host lease differs");
        if (host.sender.empty())
          host.sender = sender;
        std::string pkg = host.record.value("package", "");
        if (m == "WatchWaylandFd") {
          GDBusMessage *msg = g_dbus_method_invocation_get_message(reply);
          GUnixFDList *fd_list = msg ? g_dbus_message_get_unix_fd_list(msg) : nullptr;
          if (!fd_list)
            throw std::runtime_error("Missing Wayland FD list");
          GError *fd_err = nullptr;
          int new_fd = g_unix_fd_list_get(fd_list, fd_index, &fd_err);
          if (new_fd < 0) {
            std::string reason = fd_err ? fd_err->message : "Invalid Wayland FD";
            g_clear_error(&fd_err);
            throw std::runtime_error(reason);
          }
          int fl = fcntl(new_fd, F_GETFD);
          if (fl >= 0)
            fcntl(new_fd, F_SETFD, fl | FD_CLOEXEC);
          if (host.wayland_watch) {
            g_source_remove(host.wayland_watch);
            host.wayland_watch = 0;
          }
          if (host.wayland_fd >= 0)
            close(host.wayland_fd);
          host.wayland_fd = new_fd;
          host.record["wayland_watched"] = true;
          defer_evaluate_freeze(pkg);
        } else if (m == "SetProcessFlag") {
          std::string flag = b;
          bool active = flag_active != FALSE;
          if (flag == "wake-lock") {
            host.wake_lock_held = active;
            host.record["wake_lock_held"] = active;
          } else if (flag == "audio-active") {
            host.audio_active = active;
            host.record["audio_active"] = active;
          } else if (flag == "foreground-service") {
            host.foreground_service = active;
            host.record["foreground_service"] = active;
          } else if (flag == "permission-prompt") {
            host.permission_prompt_until_us =
                active ? (g_get_monotonic_time() + 75 * G_USEC_PER_SEC) : 0;
            host.record["permission_prompt"] = active;
          } else {
            throw std::runtime_error("Invalid process flag");
          }
          publish(a, false);
          if (active)
            thaw_family(pkg, flag.c_str(), false);
          else
            defer_evaluate_freeze(pkg);
        } else if (m == "WindowEvent") {
          std::string event = b;
          bool was_bg = is_entry_backgrounded(host);
          if (event == "focus")
            host.record["focused"] = number != 0;
          else if (event == "visibility")
            host.record["visibility"] = number;
          else if (event == "first-frame") {
            if (was_bg && !host.record.value("first_frame_seen", false))
              host.background_since_us = g_get_monotonic_time();
            host.record["first_frame_seen"] = true;
          } else if (event == "task-background")
            host.record["task_background"] = number != 0;
          else if (event == "cover-ready") {
            host.cover_ready = number != 0;
            host.record["cover_ready"] = host.cover_ready;
          } else if (event == "gpu-busy") {
            host.gpu_busy = number != 0;
            host.record["gpu_busy"] = host.gpu_busy;
          } else if (event == "mapped") {
            if (!host.record.value("embedded_window", false)) {
            bool newly_mapped = !host.record.value("window_mapped", false);
            host.record["window_mapped"] = true;
            if (host.record.value("headless", false) && a == pkg) {
              host.record["role"] = "activity";
              host.record["headless"] = false;
              host.headless_caller_pkg.clear();
            }
            auto selected = entries.find(latest_activation);
            if (newly_mapped && host.record.value("role", "") == "service" &&
                selected != entries.end() &&
                selected->second.record.value("package", "") ==
                    host.record.value("package", "") &&
                (selected->second.record.value("launch_id", "") ==
                     host.record.value("owner_launch_id", "") ||
                 selected->second.record.value("owner_launch_id", "") ==
                     host.record.value("owner_launch_id", ""))) {
              latest_activation = a;
              host.record["activation_serial"] = ++activation_serial;
            }
            if (newly_mapped && latest_activation != a && entries.count(latest_activation) &&
                alive(entries[latest_activation].record))
              try {
                thaw_family(entries[latest_activation].record.value("package", ""),
                            "activate", true);
                control(entries[latest_activation].record, "activate");
              } catch (...) {
              }
            }
          } else if (event == "closing") {
            if (number != 0) {
              host.record["close_requested"] = true;
              host.record["state"] = "closing";
              thaw_family(pkg, "window-closing", false);
              bool has_other_window = false;
              for (const auto &[ok, oe] : entries) {
                if (ok == a || oe.cleaned || !alive(oe.record))
                  continue;
                if (oe.record.value("package", "") == pkg &&
                    oe.record.value("window_mapped", false) &&
                    !oe.record.value("embedded_window", false)) {
                  has_other_window = true;
                  break;
                }
              }
              if (!is_persistent_gms_package(pkg) && !has_other_window) {
                gint64 close_grace_us =
                    env_ms("SAILDROID_CLOSE_GRACE_MS", 4000) * 1000;
                push_retiring_family(host.record,
                                     g_get_monotonic_time() + close_grace_us,
                                     host.cgroup_dir, true);
                ensure_retiring_timer();
              }
              publish(a, true);
              g_dbus_method_invocation_return_value(reply, nullptr);
              return;
            }
          } else if (event == "embedded") {
            host.record["embedded_window"] = number != 0;
            if (number != 0)
              host.record["window_mapped"] = false;
          } else if (event == "unmapped") {
            host.record["window_mapped"] = false;
            host.record["focused"] = false;
            host.record["visibility"] = 0;
            host.record["task_background"] = true;
            if (host.record.value("close_requested", false)) {
              host.record["close_requested"] = false;
              if (host.record.value("state", "") == "closing")
                host.record["state"] = "art-running";
              erase_retiring_launch(host.record.value("launch_id", ""));
            }
          } else
            throw std::runtime_error("Invalid window event");
          bool now_bg = is_entry_backgrounded(host);
          if (now_bg && !was_bg) {
            host.background_since_us = g_get_monotonic_time();
            if (all_family_windows_backgrounded(pkg) &&
                !(host.permission_prompt_until_us > g_get_monotonic_time()))
              apply_family_tier(pkg, TIER_BACKGROUND);
          } else if (!now_bg && was_bg) {
            host.background_since_us = 0;
            thaw_family(pkg, "foreground", true);
          } else if (!now_bg && (event == "focus" && number != 0)) {
            host.background_since_us = 0;
            thaw_family(pkg, "focus", true);
          }
          if (has_focused_app(host)) watch_foreground_decoders();
          publish(a, false);
          if (now_bg)
            defer_evaluate_freeze(pkg);
        } else if (m == "SetState") {
          std::string s = b;
          if (s != "window-ready" && s != "art-starting" &&
              s != "art-running" && s != "container-routed" &&
              s != "closing" && s != "exited")
            throw std::runtime_error("Invalid lifecycle state");
          host.record["state"] = s;
          publish(a, s == "art-running" || s == "closing" || s == "exited");
          if (s == "art-running") {
            flush_pending_host_events(pkg);
            defer_evaluate_freeze(pkg);
          }
          else if (s == "closing")
            thaw_family(pkg, "closing", false);
        } else if (m == "TryAcquireHeavy") {
          std::string key = a;
          gint64 now_heavy = g_get_monotonic_time();
          gint64 heavy_max_us = env_ms("SAILDROID_HEAVY_MAX_MS", 6000) * 1000;
          heavy_queue.erase(
              std::remove_if(heavy_queue.begin(), heavy_queue.end(),
                             [&](const std::string &q) {
                               auto qit = entries.find(q);
                               return qit == entries.end() || qit->second.cleaned ||
                                      !alive(qit->second.record);
                             }),
              heavy_queue.end());
          if (std::find(heavy_queue.begin(), heavy_queue.end(), key) ==
                  heavy_queue.end() &&
              !host.heavy)
            heavy_queue.push_back(key);
          bool free = true;
          for (auto &[k, e] : entries) {
            if (!e.heavy)
              continue;
            if (!alive(e.record) ||
                (heavy_max_us > 0 && e.heavy_since_us > 0 &&
                 now_heavy - e.heavy_since_us > heavy_max_us)) {
              e.heavy = false;
              e.heavy_since_us = 0;
              continue;
            }
            if (k != a)
              free = false;
          }
          if (!heavy_queue.empty() && heavy_queue.front() != key && !host.heavy)
            free = false;
          if (free) {
            host.heavy = true;
            host.heavy_since_us = now_heavy;
            if (!heavy_queue.empty() && heavy_queue.front() == key)
              heavy_queue.pop_front();
          }
          g_dbus_method_invocation_return_value(reply,
                                                g_variant_new("(b)", free));
          return;
        } else if (m == "ReleaseHeavy") {
          host.heavy = false;
          host.heavy_since_us = 0;
          notify_state_changed(a);
          defer_evaluate_freeze(pkg);
        } else
          throw std::runtime_error("Unknown method");
      }
    }
    g_dbus_method_invocation_return_value(reply, nullptr);
  } catch (const std::exception &e) {
    g_dbus_method_invocation_return_dbus_error(reply, "org.saildroid.Error",
                                               e.what());
  }
}
static void on_name_owner_changed(GDBusConnection *, const gchar *,
                                  const gchar *, const gchar *, const gchar *,
                                  GVariant *parameters, gpointer) {
  const char *name = "", *old_owner = "", *new_owner = "";
  g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
  if (name && name[0] == ':' && (!new_owner || !*new_owner)) {
    peer_credentials.erase(name);
    std::vector<std::string> retire_now;
    for (auto &[key, entry] : entries) {
      if (entry.cleaned || entry.sender != name)
        continue;
      if (entry.pidfd >= 0)
        continue;
      if (!alive(entry.record)) {
        retire_now.push_back(key);
      } else {
        pending_exit_checks.push_back(
            {key, entry.record.value("launch_id", ""), 0});
        if (!exit_recheck_timer_id)
          exit_recheck_timer_id = g_timeout_add(25, exit_recheck_monitor, nullptr);
      }
    }
    for (const auto &k : retire_now)
      retire_entry(k);
  }
}
int sd_manager_main(const fs::path &root) {
  component = root;
  host_topology = sd_sched_detect_topology();
  decoder_topology = host_topology;
  GError *e = nullptr;
  connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &e);
  if (!connection)
    throw std::runtime_error(e ? e->message : "Session bus unavailable");
  g_dbus_connection_signal_subscribe(
      connection, "org.freedesktop.DBus", "org.freedesktop.DBus",
      "NameOwnerChanged", "/org/freedesktop/DBus", nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE, on_name_owner_changed, nullptr, nullptr);
  g_dbus_connection_signal_subscribe(
      connection, "org.freedesktop.Notifications",
      "org.freedesktop.Notifications", nullptr,
      "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      on_host_notification_signal, nullptr, nullptr);
  auto result = g_dbus_connection_call_sync(
      connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
      "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", BUS, 4u),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &e);
  if (!result)
    throw std::runtime_error("Manager name request failed");
  unsigned owned;
  g_variant_get(result, "(u)", &owned);
  g_variant_unref(result);
  if (owned != 1)
    return 0;
  auto info = g_dbus_node_info_new_for_xml(xml, &e);
  static const GDBusInterfaceVTable vtable = {
      dispatch, nullptr, nullptr, {nullptr}};
  if (!g_dbus_connection_register_object(connection, OBJECT,
                                         info->interfaces[0], &vtable, nullptr,
                                         nullptr, &e))
    throw std::runtime_error("Manager registration failed");
  register_mpris_objects();
  save_json(runtime_dir() / "host-manager.state",
            Json{{"pid", getpid()},
                 {"start_ticks", start_ticks(getpid())},
                 {"boot", boot_id()},
                 {"component", component.string()},
                 {"role", "session"}},
            true);
  // Re-adopt only matching host identities from this component after a manager
  // restart (read exclusively from manager-owned sessions/ directory).
  std::set<std::string> live_launch_ids;
  std::set<std::string> live_keys;
  std::error_code sweep_ec;
  size_t swept_files = 0;
  for (auto &p : fs::directory_iterator(sessions_dir(), sweep_ec))
    if (p.path().extension() == ".json") {
      auto key = p.path().stem().string();
      bool adopted = false;
      try {
        auto r = read_json(p.path());
        if (r.value("schema", 0) == 3 &&
            r.value("component", "") == component && alive(r)) {
          Entry entry;
          entry.record = r;
          entry.lease = acquire_lease(key);
          entry.frozen = r.value("frozen", false);
          if (r.contains("cgroup_dir") && r.at("cgroup_dir").is_string()) {
            entry.cgroup_dir = r.at("cgroup_dir").get<std::string>();
          }
          if (r.contains("cgroup_freeze_file") && r.at("cgroup_freeze_file").is_string()) {
            entry.cgroup_freeze_file = r.at("cgroup_freeze_file").get<std::string>();
            if (entry.cgroup_dir.empty())
              entry.cgroup_dir = fs::path(entry.cgroup_freeze_file).parent_path().string();
          }
          entry.headless_last_active_us = g_get_monotonic_time();
          if (entry.frozen) {
            // wayland_fd is lost across restart; thaw so the app cannot stay stuck frozen.
            thaw_entry(entry);
          }
          uint64_t serial = r.value("activation_serial", uint64_t(0));
          if (serial > activation_serial) {
            activation_serial = serial;
            latest_activation = key;
          }
          std::string lid = r.value("launch_id", "");
          if (!lid.empty()) live_launch_ids.insert(lid.substr(0, 20));
          live_keys.insert(key);
          entries[key] = std::move(entry);
          attach_pidfd(key);
          adopted = true;
        }
      } catch (...) {
      }
      if (!adopted) {
        if (unlink(p.path().c_str()) == 0) ++swept_files;
        fs::path lock_p = runtime_dir() / (key + ".lock");
        if (lock_p.filename() != "host-manager.lock" && try_unlink_unlocked_lockfile(lock_p))
          ++swept_files;
      }
    }
  fs::path apps_rt = runtime_dir() / "apps";
  for (auto &pkg_dir : fs::directory_iterator(apps_rt, sweep_ec)) {
    if (!pkg_dir.is_directory(sweep_ec)) continue;
    for (auto &item : fs::directory_iterator(pkg_dir.path(), sweep_ec)) {
      std::string fn = item.path().filename().string();
      std::string prefix;
      if (fn.rfind("window-", 0) == 0 && fn.size() > 12 && fn.compare(fn.size() - 5, 5, ".sock") == 0)
        prefix = fn.substr(7, fn.size() - 12);
      else if (fn.rfind("wl-", 0) == 0 && fn.size() > 8 && fn.compare(fn.size() - 5, 5, ".sock") == 0)
        prefix = fn.substr(3, fn.size() - 8);
      else
        continue;
      if (live_launch_ids.count(prefix.substr(0, 20))) continue;
      struct stat st;
      if (!lstat(item.path().c_str(), &st) && st.st_uid == getuid() && S_ISSOCK(st.st_mode)) {
        if (unlink(item.path().c_str()) == 0) ++swept_files;
      }
    }
  }
  for (auto &item : fs::directory_iterator(runtime_dir(), sweep_ec)) {
    std::string fn = item.path().filename().string();
    if (fn == "host-manager.lock" || fn.size() <= 5 || fn.compare(fn.size() - 5, 5, ".lock") != 0)
      continue;
    std::string k = fn.substr(0, fn.size() - 5);
    if (live_keys.count(k)) continue;
    if (try_unlink_unlocked_lockfile(item.path())) ++swept_files;
  }
  const auto &sweep_caps = sd_kernel_caps();
  if (sweep_caps.has_cgroup_v2_freeze && !sweep_caps.cgroup_v2_freeze_path.empty()) {
    fs::path cg_parent = fs::path(sweep_caps.cgroup_v2_freeze_path).parent_path();
    for (auto &cg_ent : fs::directory_iterator(cg_parent, sweep_ec)) {
      if (!cg_ent.is_directory(sweep_ec)) continue;
      if (cg_ent.path().filename().string().rfind("saildroid-inst-", 0) == 0) {
        if (rmdir(cg_ent.path().c_str()) == 0) ++swept_files;
      }
    }
  }
  if (swept_files > 0) {
    std::cerr << "SDHOST_MANAGER=startup_sweep|removed=" << swept_files << '\n';
  }
  sd_host_props::init(connection);
  init_mce_power_monitor();
  if (std::any_of(entries.begin(), entries.end(), [](const auto &item) { return has_focused_app(item.second); }))
    watch_foreground_decoders();
  ensure_orphan_timer();
  if (!memory_pressure_timer_id) {
    guint mem_poll_ms = static_cast<guint>(
        std::max<gint64>(1000, env_ms("SAILDROID_LOWMEM_POLL_MS", 3000)));
    memory_pressure_timer_id =
        g_timeout_add(mem_poll_ms, memory_pressure_monitor, nullptr);
  }
  ensure_zygote();
  std::cerr << sd_kernel_caps().summary() << '\n';
  std::cerr << "SDHOST_MANAGER=ready|pid=" << getpid()
            << "|cpu_source=" << host_topology.capacity_source
            << "|cpus=" << host_topology.online_count
            << "|uniform=" << (host_topology.uniform ? "true" : "false")
            << '\n';
  g_main_loop_run(g_main_loop_new(nullptr, false));
  return 0;
}
