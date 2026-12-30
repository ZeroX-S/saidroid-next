#pragma once
// Host-side Sailfish OS Deep Fusion Bridge for high-API Android containers
// (runs inside `saildroid-containerd --ime-bridge` as host defaultuser on the
// existing GLib GMainContext — zero extra daemons, zero runtime scripts):
//   1. Bidirectional Lipstick Notifications (org.freedesktop.Notifications)
//   2. SFOS Lock-Screen & Events View MPRIS2 Media Controls (org.mpris.MediaPlayer2.saildroid)
//   3. Bidirectional SFOS MainVolume2 <-> Android AudioManager volume + profiled ringer sync
//   4. SFOS NGFD linear-motor haptics (com.nokia.NonGraphicFeedback1.Backend)
//   5. Safe external URI handoff (tel: / mailto: -> /usr/bin/xdg-open via direct execv)
//   6. Bidirectional clipboard relay between SailDroidBridge and Wayland wl_data_device

#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <functional>
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
#include <gio/gio.h>
#include <glib.h>
#endif
#include <iostream>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace saildroid::cfusion {

using Json = nlohmann::json;

// ---------------------------------------------------------------------------
// Pure Unit-Testable Helpers
// ---------------------------------------------------------------------------

inline bool is_safe_external_uri(const std::string &uri) {
  if (uri.empty() || uri.size() > 1024) return false;
  for (unsigned char c : uri) {
    if (c < 0x21 || c == 0x7f) return false;  // reject whitespace & control chars
  }
  auto has_prefix_ci = [&](const char *pfx) {
    size_t n = std::strlen(pfx);
    if (uri.size() <= n) return false;
    for (size_t i = 0; i < n; ++i) {
      if (std::tolower(static_cast<unsigned char>(uri[i])) != pfx[i]) return false;
    }
    return true;
  };
  return has_prefix_ci("tel:") || has_prefix_ci("mailto:") || has_prefix_ci("sms:") ||
         has_prefix_ci("smsto:") || has_prefix_ci("geo:") || has_prefix_ci("http://") ||
         has_prefix_ci("https://");
}

struct FusionPolicyConfig {
  bool clipboard_sync_enabled = true;
  bool open_web_in_sfos_browser = false;
};

inline FusionPolicyConfig load_fusion_config(
    const std::filesystem::path &path = "/home/art/data/settings/container-fusion.json") {
  FusionPolicyConfig cfg;
  std::ifstream in(path);
  if (!in) return cfg;
  try {
    Json j = Json::parse(in);
    cfg.clipboard_sync_enabled = j.value("clipboard_sync_enabled", true);
    cfg.open_web_in_sfos_browser = j.value("open_web_in_sfos_browser", false);
  } catch (...) {
  }
  return cfg;
}

inline bool save_fusion_config(
    const FusionPolicyConfig &cfg,
    const std::filesystem::path &path = "/home/art/data/settings/container-fusion.json") {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  Json j = {
      {"schema", "saildroid-container-fusion-v1"},
      {"clipboard_sync_enabled", cfg.clipboard_sync_enabled},
      {"open_web_in_sfos_browser", cfg.open_web_in_sfos_browser},
  };
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return false;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  return ::rename(tmp.c_str(), path.c_str()) == 0;
}

inline uint32_t map_android_vol_to_sfos_step(int idx, int max_idx, uint32_t step_count) {
  if (step_count <= 1 || max_idx <= 0 || idx <= 0) return 0;
  if (idx >= max_idx) return step_count - 1;
  double frac = static_cast<double>(idx) / static_cast<double>(max_idx);
  long step = std::lround(frac * static_cast<double>(step_count - 1));
  if (step < 1) step = 1;
  if (static_cast<uint32_t>(step) >= step_count) step = static_cast<long>(step_count - 1);
  return static_cast<uint32_t>(step);
}

inline int map_sfos_step_to_android_vol(uint32_t step, uint32_t step_count, int max_idx) {
  if (step_count <= 1 || max_idx <= 0 || step == 0) return 0;
  if (step >= step_count - 1) return max_idx;
  double frac = static_cast<double>(step) / static_cast<double>(step_count - 1);
  int idx = static_cast<int>(std::lround(frac * static_cast<double>(max_idx)));
  return std::clamp(idx, 1, max_idx);
}

struct NgfVibraSpec {
  std::string event;
  int32_t duration_ms = 20;
};

inline NgfVibraSpec resolve_vibra_ngf_event(int effect, int strength, int duration_ms) {
  NgfVibraSpec out;
  if (effect >= 0) {
    switch (effect) {
      case 0: out.event = "pulldown_lock"; break;     // CLICK
      case 1: out.event = "short_vibra"; break;       // DOUBLE_CLICK
      case 2: out.event = "touch_weak"; break;        // TICK
      case 5: out.event = "touch_strong"; break;      // HEAVY_CLICK
      default:
        out.event = (strength >= 2) ? "touch_strong"
                                    : (strength == 0 ? "touch_weak" : "pulldown_lock");
        break;
    }
    out.duration_ms = std::clamp(duration_ms > 0 ? duration_ms : 20, 10, 5000);
    return out;
  }
  int clamped = std::clamp(duration_ms, 10, 5000);
  out.duration_ms = clamped;
  if (clamped <= 18) out.event = "touch_weak";
  else if (clamped <= 35) out.event = "pulldown_lock";
  else out.event = "short_vibra";
  return out;
}

inline std::string resolve_app_icon_for_pkg(const std::string &pkg, const std::string &user,
                                            const std::string &apps_dir_override = "") {
  if (pkg.empty()) return "";
  std::filesystem::path dir =
      apps_dir_override.empty()
          ? (std::filesystem::path("/home") / user / ".local/share/applications")
          : std::filesystem::path(apps_dir_override);
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) return "";
  for (const auto &ent : std::filesystem::directory_iterator(dir, ec)) {
    if (!ent.is_regular_file(ec) || ent.path().extension() != ".desktop") continue;
    std::ifstream in(ent.path());
    if (!in) continue;
    std::string line, icon;
    bool matches = false;
    while (std::getline(in, line)) {
      if (line.rfind("Icon=", 0) == 0) {
        icon = line.substr(5);
      } else if (line.find(pkg) != std::string::npos &&
                 (line.rfind("Exec=", 0) == 0 || line.rfind("X-SailDroid-Package=", 0) == 0)) {
        matches = true;
      }
    }
    if (matches && !icon.empty()) return icon;
  }
  return "";
}

inline bool is_app_notifications_muted(
    const std::string &pkg,
    const std::string &apps_data_dir = "/home/art/data/apps") {
  if (pkg.empty()) return false;
  std::error_code ec;
  // Primary source written by SailDroid Manager (InstallerActivity.writeAppNotificationsEnabled)
  std::filesystem::path prop =
      std::filesystem::path(apps_data_dir) / pkg / ".saildroid-notifications.properties";
  if (std::filesystem::is_regular_file(prop, ec)) {
    std::ifstream in(prop);
    std::string line;
    while (std::getline(in, line)) {
      if (line.rfind("enabled=", 0) == 0) {
        std::string v = line.substr(8);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        if (v == "false" || v == "FALSE" || v == "0") return true;
        return false;
      }
    }
  }
  return false;
}

inline std::string sanitize_notif_text(const std::string &raw, size_t max_len) {
  std::string out;
  out.reserve(std::min(raw.size(), max_len));
  for (unsigned char c : raw) {
    if (out.size() >= max_len) break;
    if (c == '\r' || c == '\n' || c == '\t') out.push_back(' ');
    else if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
// Read SFOS Ambience color_scheme via libdconf.so.1 (0=dark, 1=light, -1=unknown)
inline int read_sfos_color_scheme() {
  using ClientNewFn = void *(*)();
  using ClientReadFn = GVariant *(*)(void *, const char *);
  static void *lib = nullptr;
  static ClientNewFn fn_new = nullptr;
  static ClientReadFn fn_read = nullptr;
  static bool init = false;
  if (!init) {
    init = true;
    lib = ::dlopen("libdconf.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
      fn_new = reinterpret_cast<ClientNewFn>(::dlsym(lib, "dconf_client_new"));
      fn_read = reinterpret_cast<ClientReadFn>(::dlsym(lib, "dconf_client_read"));
    }
  }
  if (!fn_new || !fn_read) return -1;
  void *cli = fn_new();
  if (!cli) return -1;
  int scheme = -1;
  if (GVariant *v = fn_read(cli, "/desktop/jolla/theme/color_scheme")) {
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) {
      scheme = static_cast<int>(g_variant_get_int32(v));
    }
    g_variant_unref(v);
  }
  g_object_unref(cli);
  return scheme;
}

// ---------------------------------------------------------------------------
// Live SFOS Fusion Bridge (GLib GMainContext + D-Bus + Unix Socket)
// ---------------------------------------------------------------------------

static constexpr const char *kMprisBusName = "org.mpris.MediaPlayer2.saildroid";
static constexpr const char *kMprisObjPath = "/org/mpris/MediaPlayer2";
static constexpr const char *kMprisIntrospectXml = R"(
<node>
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
  <property name='PlaybackStatus' type='s' access='read'/>
  <property name='Metadata' type='a{sv}' access='read'/>
  <property name='Volume' type='d' access='readwrite'/>
  <property name='Position' type='x' access='read'/>
  <property name='Rate' type='d' access='readwrite'/>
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

struct ActiveNotif {
  uint32_t host_id = 0;
  std::string key;
  std::string pkg;
};

struct MediaSnapshot {
  bool active = false;
  bool playing = false;
  std::string pkg;
  std::string app = "SailDroid";
  std::string title;
  std::string artist;
  std::string album;
  int64_t duration_us = 0;
  int64_t position_us = 0;
};

class SfosFusionBridge {
 public:
  using CtrlEmitFn = std::function<void(const Json &)>;

  GDBusConnection *session_bus = nullptr;
  GDBusConnection *system_bus = nullptr;
  GDBusConnection *pa_conn = nullptr;
  GMainContext *ctx = nullptr;
  std::string sock_path;
  std::string host_user = "defaultuser";
  uid_t uid = 100000;
  CtrlEmitFn emit_ctrl;

  std::atomic<bool> stop{false};
  int listen_fd = -1;
  int stop_efd = -1;
  std::thread accept_thr;

  std::mutex client_mu;
  std::condition_variable client_cv;
  std::set<int> active_client_fds;
  int active_client_threads = 0;
  int guest_svc_fd = -1;
  int fp_hal_fd = -1;
  std::atomic<bool> clipboard_sync_enabled{true};

  // Ambience live dark/light theme subscription
  guint sub_ambience = 0;
  guint sub_dconf = 0;
  int last_color_scheme = -1;

  // SFOS Fingerprint (`org.sailfishos.fingerprint1`) state (accessed on GMainContext thread)
  guint sub_fp_signals = 0;
  bool fp_auth_active = false;
  std::vector<std::string> fp_keys_cache;

  // Notification mappings (accessed on GMainContext thread)
  std::map<std::string, uint32_t> key_to_host_id;
  std::map<uint32_t, ActiveNotif> host_id_to_notif;
  guint sub_notif_action = 0;
  guint sub_notif_closed = 0;

  // MPRIS2 state (accessed on GMainContext thread)
  MediaSnapshot media;
  guint mpris_reg_root = 0;
  guint mpris_reg_player = 0;
  guint mpris_name_id = 0;
  bool mpris_name_owned = false;

  // MainVolume2 & profiled state (accessed on GMainContext thread)
  guint sub_vol_steps = 0;
  guint sub_profiled = 0;
  uint32_t sfos_vol_step = 6;
  uint32_t sfos_vol_count = 12;
  bool sfos_vol_known = false;
  uint32_t last_guest_vol_step = 0xffffffffu;
  int64_t last_guest_vol_us = 0;

  // NGFD vibrator state
  uint32_t active_vibra_id = 0;
  int64_t last_vibra_us = 0;

  void start(GMainContext *main_ctx, GDBusConnection *sess, const std::string &fusion_sock,
             uid_t u, const std::string &uname, CtrlEmitFn ctrl_cb) {
    stop.store(false);
    stop_efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ctx = main_ctx;
    session_bus = sess;
    pa_conn = nullptr;
    sock_path = fusion_sock;
    uid = u;
    host_user = uname.empty() ? "defaultuser" : uname;
    emit_ctrl = std::move(ctrl_cb);

    GError *err = nullptr;
    system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (err) g_clear_error(&err);

    setup_notification_signals();
    setup_mpris_objects();
    setup_volume_and_profile_signals();
    setup_ambience_and_fingerprint_signals();
    {
      auto fcfg = load_fusion_config();
      clipboard_sync_enabled.store(fcfg.clipboard_sync_enabled);
    }

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(sock_path).parent_path(), ec);
    ::unlink(sock_path.c_str());
    listen_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd >= 0) {
      struct sockaddr_un addr{};
      addr.sun_family = AF_UNIX;
      std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
      if (::bind(listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0 &&
          ::listen(listen_fd, 16) == 0) {
        (void)::chmod(sock_path.c_str(), 0666);
        accept_thr = std::thread([this]() { run_accept_loop(); });
        std::cerr << "SAILDROID_FUSION=listening|sock=" << sock_path << "\n";
      } else {
        ::close(listen_fd);
        listen_fd = -1;
      }
    }
  }

  void shutdown() {
    stop.store(true);
    if (stop_efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(stop_efd, &one, sizeof(one));
      (void)wn;
    }
    if (listen_fd >= 0) {
      ::shutdown(listen_fd, SHUT_RDWR);
      ::close(listen_fd);
      listen_fd = -1;
    }
    if (accept_thr.joinable()) accept_thr.join();
    {
      std::unique_lock<std::mutex> lk(client_mu);
      for (int fd : active_client_fds) {
        ::shutdown(fd, SHUT_RDWR);
      }
      guest_svc_fd = -1;
      fp_hal_fd = -1;
      client_cv.wait(lk, [this]() { return active_client_threads == 0; });
    }
    if (stop_efd >= 0) {
      ::close(stop_efd);
      stop_efd = -1;
    }
    if (!sock_path.empty()) ::unlink(sock_path.c_str());

    if (session_bus) {
      if (sub_notif_action) g_dbus_connection_signal_unsubscribe(session_bus, sub_notif_action);
      if (sub_notif_closed) g_dbus_connection_signal_unsubscribe(session_bus, sub_notif_closed);
      if (sub_profiled) g_dbus_connection_signal_unsubscribe(session_bus, sub_profiled);
      if (sub_ambience) g_dbus_connection_signal_unsubscribe(session_bus, sub_ambience);
      if (sub_dconf) g_dbus_connection_signal_unsubscribe(session_bus, sub_dconf);
      if (mpris_reg_root) g_dbus_connection_unregister_object(session_bus, mpris_reg_root);
      if (mpris_reg_player) g_dbus_connection_unregister_object(session_bus, mpris_reg_player);
      release_mpris_name();
      for (const auto &[hid, _] : host_id_to_notif) {
        g_dbus_connection_call(session_bus, "org.freedesktop.Notifications",
                               "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                               "CloseNotification", g_variant_new("(u)", hid), nullptr,
                               G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr, nullptr);
      }
    }
    if (pa_conn) {
      if (sub_vol_steps) g_dbus_connection_signal_unsubscribe(pa_conn, sub_vol_steps);
      g_object_unref(pa_conn);
      pa_conn = nullptr;
    }
    if (system_bus) {
      if (fp_auth_active) {
        fp_auth_active = false;
        g_dbus_connection_call(system_bus, "org.sailfishos.fingerprint1",
                               "/org/sailfishos/fingerprint1", "org.sailfishos.fingerprint1",
                               "Abort", nullptr, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 400,
                               nullptr, nullptr, nullptr);
      }
      if (sub_fp_signals) g_dbus_connection_signal_unsubscribe(system_bus, sub_fp_signals);
      g_object_unref(system_bus);
      system_bus = nullptr;
    }
    sub_notif_action = sub_notif_closed = sub_profiled = sub_vol_steps = 0;
    sub_ambience = sub_dconf = sub_fp_signals = 0;
    mpris_reg_root = mpris_reg_player = 0;
    key_to_host_id.clear();
    host_id_to_notif.clear();
  }

  void send_to_guest(const Json &msg) {
    std::string line = msg.dump() + "\n";
    std::lock_guard<std::mutex> lk(client_mu);
    if (guest_svc_fd < 0) return;
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(guest_svc_fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }

  // Called from host-ctrl reader when Wayland wl_data_device receives host SFOS clipboard text.
  void forward_host_clipboard(const std::string &text) {
    if (text.empty() || !clipboard_sync_enabled.load()) return;
    send_to_guest(Json{{"op", "clip_host"}, {"text", text}});
  }

  void set_clipboard_sync_enabled(bool enabled) { clipboard_sync_enabled.store(enabled); }

  void send_to_fp_hal(const Json &msg) {
    std::string line = msg.dump() + "\n";
    std::lock_guard<std::mutex> lk(client_mu);
    if (fp_hal_fd < 0) return;
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(fp_hal_fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }

  // Trigger a crisp SFOS NGFD haptic tick from host-side gestures (e.g. BackGesture arm).
  void trigger_haptic(int effect = 0, int strength = 2, int ms = 18) {
    if (!ctx || stop.load()) return;
    g_main_context_invoke(
        ctx, dispatch_on_main,
        new DispatchJob{this, -1,
                        Json{{"op", "vibra_effect"}, {"effect", effect}, {"strength", strength},
                             {"ms", ms}}});
  }

  // Forward a clicked notification's PendingIntent action to Android AFTER containerd has
  // woken & focused the container so deep-link activities open reliably without being clobbered.
  void trigger_notif_action(const std::string &key, const std::string &pkg) {
    if (key.empty() || stop.load()) return;
    send_to_guest(Json{{"op", "notif_action"}, {"key", key}, {"pkg", pkg}});
  }

 private:
  void run_accept_loop() {
    while (!stop.load()) {
      struct pollfd pfds[2] = {{listen_fd, POLLIN, 0}, {stop_efd, POLLIN, 0}};
      int r = ::poll(pfds, stop_efd >= 0 ? 2 : 1, -1);
      if (r < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (r == 0 || stop.load() || !(pfds[0].revents & POLLIN)) break;
      int cfd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd < 0) continue;
      {
        std::lock_guard<std::mutex> lk(client_mu);
        if (stop.load()) {
          ::close(cfd);
          break;
        }
        active_client_fds.insert(cfd);
        ++active_client_threads;
      }
      std::thread([this, cfd]() { handle_client_fd(cfd); }).detach();
    }
  }

  struct DispatchJob {
    SfosFusionBridge *self;
    int fd;
    Json req;
  };

  static gboolean dispatch_on_main(gpointer user_data) {
    auto *job = static_cast<DispatchJob *>(user_data);
    job->self->handle_guest_json(job->fd, job->req);
    delete job;
    return G_SOURCE_REMOVE;
  }

  void handle_client_fd(int cfd) {
    std::string buf;
    char tmp[4096];
    while (!stop.load()) {
      struct pollfd pfds[2] = {{cfd, POLLIN, 0}, {stop_efd, POLLIN, 0}};
      int pr = ::poll(pfds, stop_efd >= 0 ? 2 : 1, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0 || stop.load() || !(pfds[0].revents & POLLIN)) break;
      ssize_t n = ::read(cfd, tmp, sizeof(tmp));
      if (n <= 0) break;
      buf.append(tmp, static_cast<size_t>(n));
      if (buf.size() > 512 * 1024) {
        buf.clear();
        break;
      }
      size_t nl = 0;
      while ((nl = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (line.empty()) continue;
        try {
          Json req = Json::parse(line);
          std::string rop = req.value("op", "");
          if (rop == "fusion_hello") {
            std::lock_guard<std::mutex> lk(client_mu);
            guest_svc_fd = cfd;
          } else if (rop == "fp_hello" || rop == "fp_query" || rop == "fp_auth") {
            std::lock_guard<std::mutex> lk(client_mu);
            fp_hal_fd = cfd;
          }
          if (ctx) {
            g_main_context_invoke(ctx, dispatch_on_main, new DispatchJob{this, cfd, std::move(req)});
          }
        } catch (...) {
        }
      }
    }
    {
      std::lock_guard<std::mutex> lk(client_mu);
      if (guest_svc_fd == cfd) guest_svc_fd = -1;
      if (fp_hal_fd == cfd) fp_hal_fd = -1;
      active_client_fds.erase(cfd);
      --active_client_threads;
    }
    ::close(cfd);
    client_cv.notify_all();
  }

  void handle_guest_json(int /*fd*/, const Json &req) {
    std::string op = req.value("op", "");
    if (op == "fusion_hello") {
      std::cerr << "SAILDROID_FUSION=guest_connected\n";
      auto fcfg = load_fusion_config();
      clipboard_sync_enabled.store(fcfg.clipboard_sync_enabled);
      query_and_push_sfos_volume();
      query_and_push_profiled();
      sync_ambience_color_scheme(true);
      send_to_guest(Json{{"op", "lock_statusbar"}});
    } else if (op == "notif_post") {
      handle_notif_post(req);
    } else if (op == "notif_remove") {
      handle_notif_remove(req.value("key", ""));
    } else if (op == "media_state") {
      handle_media_state(req);
    } else if (op == "vol_guest") {
      handle_guest_volume(req.value("idx", -1), req.value("max", 15));
    } else if (op == "clip_guest") {
      if (!clipboard_sync_enabled.load()) return;
      std::string txt = req.value("text", "");
      if (!txt.empty() && emit_ctrl) {
        emit_ctrl(Json{{"op", "clip_guest"}, {"text", txt}});
      }
    } else if (op == "vibra_on") {
      handle_vibra(-1, 1, req.value("ms", 25));
    } else if (op == "vibra_effect") {
      handle_vibra(req.value("effect", 0), req.value("strength", 1), req.value("ms", 20));
    } else if (op == "vibra_off") {
      handle_vibra_off();
    } else if (op == "open_uri") {
      handle_open_uri(req.value("uri", ""));
    } else if (op == "fp_hello" || op == "fp_query") {
      handle_fp_query();
    } else if (op == "fp_auth") {
      handle_fp_auth();
    } else if (op == "fp_cancel") {
      handle_fp_cancel();
    }
  }

  // --- 1. Lipstick Notifications ---

  static void on_notif_action_signal(GDBusConnection *, const gchar *, const gchar *,
                                     const gchar *, const gchar *, GVariant *params,
                                     gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    guint32 hid = 0;
    const gchar *act = "";
    g_variant_get(params, "(u&s)", &hid, &act);
    auto it = self->host_id_to_notif.find(hid);
    if (it == self->host_id_to_notif.end()) return;
    std::string pkg = it->second.pkg;
    std::string key = it->second.key;
    std::cerr << "SAILDROID_FUSION=notif_clicked|pkg=" << pkg << "|hid=" << hid << "\n";
    if (self->emit_ctrl && !pkg.empty()) {
      // Let containerd wake/focus the target app slot first and then bounce back `notif_fire`
      // so the PendingIntent opens the exact deep-link Activity on an awake container.
      self->emit_ctrl(Json{{"op", "notif_open"}, {"pkg", pkg}, {"key", key}});
    } else {
      self->send_to_guest(Json{{"op", "notif_action"}, {"key", key}, {"pkg", pkg}});
    }
  }

  static void on_notif_closed_signal(GDBusConnection *, const gchar *, const gchar *,
                                     const gchar *, const gchar *, GVariant *params,
                                     gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    guint32 hid = 0;
    guint32 reason = 0;
    g_variant_get(params, "(uu)", &hid, &reason);
    auto it = self->host_id_to_notif.find(hid);
    if (it == self->host_id_to_notif.end()) return;
    std::string key = it->second.key;
    self->key_to_host_id.erase(key);
    self->host_id_to_notif.erase(it);
    // reason == 2: dismissed by user -> propagate cancelNotification to Android
    if (reason == 2) {
      self->send_to_guest(Json{{"op", "notif_dismiss"}, {"key", key}});
    }
  }

  void setup_notification_signals() {
    if (!session_bus) return;
    sub_notif_action = g_dbus_connection_signal_subscribe(
        session_bus, "org.freedesktop.Notifications", "org.freedesktop.Notifications",
        "ActionInvoked", "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        on_notif_action_signal, this, nullptr);
    sub_notif_closed = g_dbus_connection_signal_subscribe(
        session_bus, "org.freedesktop.Notifications", "org.freedesktop.Notifications",
        "NotificationClosed", "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        on_notif_closed_signal, this, nullptr);
  }

  void handle_notif_post(const Json &req) {
    if (!session_bus) return;
    std::string pkg = req.value("pkg", "");
    std::string key = req.value("key", "");
    if (pkg.empty() || key.empty()) return;
    if (is_app_notifications_muted(pkg)) return;

    std::string app = sanitize_notif_text(req.value("app", pkg), 80);
    std::string title = sanitize_notif_text(req.value("title", app), 160);
    std::string body = sanitize_notif_text(req.value("body", ""), 480);
    bool ongoing = req.value("ongoing", false);
    int prio = req.value("priority", 0);
    if (title.empty() && body.empty()) return;

    std::string icon = resolve_app_icon_for_pkg(pkg, host_user);
    uint32_t replaces_id = 0;
    if (auto it = key_to_host_id.find(key); it != key_to_host_id.end()) {
      replaces_id = it->second;
    }

    GVariantBuilder actions;
    g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&actions, "s", "default");
    g_variant_builder_add(&actions, "s", "Open");

    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    bool show_preview = (!ongoing && prio >= 0);
    const char *cat = (prio >= 1 && show_preview) ? "x-nemo.messaging.im" : "x-saildroid.notification";
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string(cat));
    g_variant_builder_add(&hints, "{sv}", "x-nemo-user-removable", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&hints, "{sv}", "x-nemo-priority",
                          g_variant_new_int32(show_preview ? (prio >= 1 ? 100 : 50) : 10));
    if (show_preview) {
      g_variant_builder_add(&hints, "{sv}", "x-nemo-preview-summary",
                            g_variant_new_string(title.c_str()));
      if (!body.empty()) {
        g_variant_builder_add(&hints, "{sv}", "x-nemo-preview-body",
                              g_variant_new_string(body.c_str()));
      }
      if (prio >= 1) {
        g_variant_builder_add(&hints, "{sv}", "x-nemo-feedback", g_variant_new_string("chat_exists"));
        g_variant_builder_add(&hints, "{sv}", "x-nemo-display-on", g_variant_new_boolean(TRUE));
      }
    }
    guchar urg = (!show_preview || prio < 0) ? 0 : (prio >= 1 ? 2 : 1);
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(urg));
    g_variant_builder_add(&hints, "{sv}", "resident", g_variant_new_boolean(ongoing ? TRUE : FALSE));

    gint32 timeout_ms = show_preview ? (prio >= 1 ? 3000 : 2500) : -1;
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        session_bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", "Notify",
        g_variant_new("(susssasa{sv}i)", app.c_str(), replaces_id, icon.c_str(), title.c_str(),
                      body.c_str(), &actions, &hints, timeout_ms),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
    if (!res) {
      if (err) g_clear_error(&err);
      return;
    }
    guint32 hid = 0;
    g_variant_get(res, "(u)", &hid);
    g_variant_unref(res);
    if (hid != 0) {
      if (replaces_id != 0 && replaces_id != hid) host_id_to_notif.erase(replaces_id);
      key_to_host_id[key] = hid;
      host_id_to_notif[hid] = ActiveNotif{hid, key, pkg};
      std::cerr << "SAILDROID_FUSION=notif_posted|pkg=" << pkg << "|hid=" << hid << "\n";
    }
  }

  void handle_notif_remove(const std::string &key) {
    auto it = key_to_host_id.find(key);
    if (it == key_to_host_id.end()) return;
    uint32_t hid = it->second;
    key_to_host_id.erase(it);
    host_id_to_notif.erase(hid);
    if (session_bus && hid != 0) {
      g_dbus_connection_call(session_bus, "org.freedesktop.Notifications",
                             "/org/freedesktop/Notifications", "org.freedesktop.Notifications",
                             "CloseNotification", g_variant_new("(u)", hid), nullptr,
                             G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr, nullptr);
    }
  }

  // --- 2. MPRIS2 Lock-Screen & Events View Media Controls ---

  GVariant *build_mpris_metadata() const {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    std::string tid = std::string("/org/saildroid/track/") + (media.pkg.empty() ? "0" : "1");
    g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(tid.c_str()));
    if (!media.title.empty()) {
      g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(media.title.c_str()));
    }
    if (!media.artist.empty()) {
      GVariantBuilder ar;
      g_variant_builder_init(&ar, G_VARIANT_TYPE("as"));
      g_variant_builder_add(&ar, "s", media.artist.c_str());
      g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_builder_end(&ar));
    }
    if (!media.album.empty()) {
      g_variant_builder_add(&b, "{sv}", "xesam:album", g_variant_new_string(media.album.c_str()));
    }
    if (media.duration_us > 0) {
      g_variant_builder_add(&b, "{sv}", "mpris:length", g_variant_new_int64(media.duration_us));
    }
    return g_variant_builder_end(&b);
  }

  const char *playback_status_str() const {
    if (!media.active) return "Stopped";
    return media.playing ? "Playing" : "Paused";
  }

  static void mpris_method_call(GDBusConnection *, const gchar *, const gchar *,
                                const gchar *iface_name, const gchar *method_name, GVariant *,
                                GDBusMethodInvocation *inv, gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    std::string iface = iface_name ? iface_name : "";
    std::string m = method_name ? method_name : "";
    if (iface == "org.mpris.MediaPlayer2" && m == "Raise") {
      if (self->emit_ctrl && !self->media.pkg.empty()) {
        self->emit_ctrl(Json{{"op", "notif_open"}, {"pkg", self->media.pkg}});
      }
    } else if (iface == "org.mpris.MediaPlayer2.Player") {
      if (m == "Play" || m == "Pause" || m == "PlayPause" || m == "Next" || m == "Previous" ||
          m == "Stop") {
        self->send_to_guest(Json{{"op", "media_ctrl"}, {"cmd", m}});
      }
    }
    g_dbus_method_invocation_return_value(inv, nullptr);
  }

  static GVariant *mpris_get_prop(GDBusConnection *, const gchar *, const gchar *,
                                  const gchar *iface_name, const gchar *prop_name, GError **,
                                  gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    std::string iface = iface_name ? iface_name : "";
    std::string p = prop_name ? prop_name : "";
    if (iface == "org.mpris.MediaPlayer2") {
      if (p == "CanQuit" || p == "HasTrackList") return g_variant_new_boolean(FALSE);
      if (p == "CanRaise") return g_variant_new_boolean(!self->media.pkg.empty() ? TRUE : FALSE);
      if (p == "Identity") return g_variant_new_string(self->media.app.c_str());
      if (p == "DesktopEntry") return g_variant_new_string("saildroid");
      if (p == "SupportedUriSchemes" || p == "SupportedMimeTypes") {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        return g_variant_builder_end(&b);
      }
    } else if (iface == "org.mpris.MediaPlayer2.Player") {
      if (p == "PlaybackStatus") return g_variant_new_string(self->playback_status_str());
      if (p == "Metadata") return self->build_mpris_metadata();
      if (p == "Volume") {
        double v = (self->sfos_vol_count > 1)
                       ? static_cast<double>(self->sfos_vol_step) /
                             static_cast<double>(self->sfos_vol_count - 1)
                       : 1.0;
        return g_variant_new_double(std::clamp(v, 0.0, 1.0));
      }
      if (p == "Position") return g_variant_new_int64(self->media.position_us);
      if (p == "Rate" || p == "MinimumRate" || p == "MaximumRate") return g_variant_new_double(1.0);
      if (p == "CanSeek") return g_variant_new_boolean(FALSE);
      if (p == "CanGoNext" || p == "CanGoPrevious" || p == "CanPlay" || p == "CanPause" ||
          p == "CanControl") {
        return g_variant_new_boolean(self->media.active ? TRUE : FALSE);
      }
    }
    return nullptr;
  }

  void setup_mpris_objects() {
    if (!session_bus) return;
    GError *err = nullptr;
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kMprisIntrospectXml, &err);
    if (!node) {
      if (err) g_clear_error(&err);
      return;
    }
    static const GDBusInterfaceVTable vt = {mpris_method_call, mpris_get_prop, nullptr, {nullptr}};
    mpris_reg_root = g_dbus_connection_register_object(session_bus, kMprisObjPath,
                                                       node->interfaces[0], &vt, this, nullptr, &err);
    if (err) g_clear_error(&err);
    mpris_reg_player = g_dbus_connection_register_object(session_bus, kMprisObjPath,
                                                         node->interfaces[1], &vt, this, nullptr, &err);
    if (err) g_clear_error(&err);
    g_dbus_node_info_unref(node);
  }

  void ensure_mpris_name() {
    if (!session_bus || mpris_name_owned) return;
    mpris_name_owned = true;
    mpris_name_id = g_bus_own_name_on_connection(
        session_bus, kMprisBusName, G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT, nullptr, nullptr,
        nullptr, nullptr);
  }

  void release_mpris_name() {
    if (mpris_name_id != 0) {
      g_bus_unown_name(mpris_name_id);
      mpris_name_id = 0;
    }
    mpris_name_owned = false;
  }

  void handle_media_state(const Json &req) {
    media.active = req.value("active", false);
    media.playing = req.value("playing", false);
    media.pkg = req.value("pkg", "");
    media.app = req.value("app", "SailDroid");
    media.title = req.value("title", "");
    media.artist = req.value("artist", "");
    media.album = req.value("album", "");
    media.duration_us = req.value("duration_ms", 0LL) * 1000LL;
    media.position_us = req.value("position_ms", 0LL) * 1000LL;

    if (!session_bus) return;
    if (media.active) ensure_mpris_name();
    else release_mpris_name();

    GVariantBuilder ch, inv;
    g_variant_builder_init(&ch, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&ch, "{sv}", "PlaybackStatus", g_variant_new_string(playback_status_str()));
    g_variant_builder_add(&ch, "{sv}", "Metadata", build_mpris_metadata());
    g_variant_builder_add(&ch, "{sv}", "CanPlay", g_variant_new_boolean(media.active ? TRUE : FALSE));
    g_variant_builder_add(&ch, "{sv}", "CanPause", g_variant_new_boolean(media.active ? TRUE : FALSE));
    g_variant_builder_add(&ch, "{sv}", "CanGoNext", g_variant_new_boolean(media.active ? TRUE : FALSE));
    g_variant_builder_add(&ch, "{sv}", "CanGoPrevious",
                          g_variant_new_boolean(media.active ? TRUE : FALSE));
    g_variant_builder_add(&ch, "{sv}", "CanControl",
                          g_variant_new_boolean(media.active ? TRUE : FALSE));
    g_variant_builder_init(&inv, G_VARIANT_TYPE("as"));
    g_dbus_connection_emit_signal(
        session_bus, nullptr, kMprisObjPath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &ch, &inv), nullptr);
  }

  // --- 3. Bidirectional SFOS MainVolume2 <-> Android AudioManager + profiled ---

  static void on_mainvolume_steps_updated(GDBusConnection *, const gchar *, const gchar *,
                                          const gchar *, const gchar *, GVariant *params,
                                          gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    guint32 cnt = 0, cur = 0;
    g_variant_get(params, "(uu)", &cnt, &cur);
    if (cnt <= 1) return;
    self->sfos_vol_count = cnt;
    self->sfos_vol_step = cur;
    self->sfos_vol_known = true;
    int64_t now = g_get_monotonic_time();
    if (cur == self->last_guest_vol_step && (now - self->last_guest_vol_us) < 700000) return;
    self->send_to_guest(Json{{"op", "vol_sync"}, {"step", cur}, {"count", cnt}});
  }

  static void on_profiled_changed(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                  const gchar *, GVariant *params, gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    gboolean changed = FALSE, active = FALSE;
    const gchar *prof = "";
    g_variant_get(params, "(bb&s@a(sss))", &changed, &active, &prof, nullptr);
    if (!active || !prof) return;
    std::string mode = (std::strcmp(prof, "silent") == 0) ? "silent" : "normal";
    self->send_to_guest(Json{{"op", "ringer_sync"}, {"mode", mode}});
  }

  bool ensure_pa_conn() {
    if (pa_conn && g_dbus_connection_is_closed(pa_conn)) {
      if (sub_vol_steps) {
        g_dbus_connection_signal_unsubscribe(pa_conn, sub_vol_steps);
        sub_vol_steps = 0;
      }
      g_object_unref(pa_conn);
      pa_conn = nullptr;
    }
    if (!pa_conn) {
      std::string pa_sock = "/run/user/" + std::to_string(uid) + "/pulse/dbus-socket";
      gchar *pa_esc = g_dbus_address_escape_value(pa_sock.c_str());
      std::string paddr = std::string("unix:path=") + (pa_esc ? pa_esc : pa_sock);
      g_free(pa_esc);
      GError *perr = nullptr;
      pa_conn = g_dbus_connection_new_for_address_sync(
          paddr.c_str(), G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, &perr);
      if (perr) g_clear_error(&perr);
      if (pa_conn) {
        g_dbus_connection_set_exit_on_close(pa_conn, FALSE);
        sub_vol_steps = g_dbus_connection_signal_subscribe(
            pa_conn, nullptr, "com.Meego.MainVolume2", "StepsUpdated", "/com/meego/mainvolume2",
            nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_mainvolume_steps_updated, this, nullptr);
        GError *lerr = nullptr;
        GVariantBuilder arr;
        g_variant_builder_init(&arr, G_VARIANT_TYPE("ao"));
        GVariant *r = g_dbus_connection_call_sync(
            pa_conn, nullptr, "/org/pulseaudio/core1", "org.PulseAudio.Core1", "ListenForSignal",
            g_variant_new("(sao)", "com.Meego.MainVolume2.StepsUpdated", &arr), nullptr,
            G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &lerr);
        if (r) g_variant_unref(r);
        if (lerr) g_clear_error(&lerr);
      }
    }
    return pa_conn != nullptr;
  }

  void setup_volume_and_profile_signals() {
    if (ensure_pa_conn()) {
      query_and_push_sfos_volume();
    }
    if (session_bus) {
      sub_profiled = g_dbus_connection_signal_subscribe(
          session_bus, "com.nokia.profiled", "com.nokia.profiled", "profile_changed",
          "/com/nokia/profiled", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_profiled_changed, this,
          nullptr);
    }
  }

  void query_and_push_sfos_volume() {
    if (!ensure_pa_conn()) return;
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        pa_conn, nullptr, "/com/meego/mainvolume2", "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "com.Meego.MainVolume2"), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
    if (!res) {
      if (err) g_clear_error(&err);
      return;
    }
    GVariant *dict = g_variant_get_child_value(res, 0);
    GVariantIter it;
    const gchar *k = nullptr;
    GVariant *v = nullptr;
    g_variant_iter_init(&it, dict);
    while (g_variant_iter_next(&it, "{&sv}", &k, &v)) {
      if (std::strcmp(k, "StepCount") == 0 && g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        sfos_vol_count = g_variant_get_uint32(v);
      } else if (std::strcmp(k, "CurrentStep") == 0 &&
                 g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        sfos_vol_step = g_variant_get_uint32(v);
        sfos_vol_known = true;
      }
      g_variant_unref(v);
    }
    g_variant_unref(dict);
    g_variant_unref(res);
    if (sfos_vol_known && sfos_vol_count > 1) {
      send_to_guest(Json{{"op", "vol_sync"}, {"step", sfos_vol_step}, {"count", sfos_vol_count}});
    }
  }

  void query_and_push_profiled() {
    if (!session_bus) return;
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        session_bus, "com.nokia.profiled", "/com/nokia/profiled", "com.nokia.profiled",
        "get_profile", nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 600,
        nullptr, &err);
    if (!res) {
      if (err) g_clear_error(&err);
      return;
    }
    const gchar *prof = "";
    g_variant_get(res, "(&s)", &prof);
    std::string mode = (prof && std::strcmp(prof, "silent") == 0) ? "silent" : "normal";
    g_variant_unref(res);
    send_to_guest(Json{{"op", "ringer_sync"}, {"mode", mode}});
  }

  void handle_guest_volume(int idx, int max_idx) {
    if (!ensure_pa_conn() || idx < 0 || max_idx <= 0 || sfos_vol_count <= 1) return;
    uint32_t step = map_android_vol_to_sfos_step(idx, max_idx, sfos_vol_count);
    if (sfos_vol_known && step == sfos_vol_step) return;
    sfos_vol_step = step;
    sfos_vol_known = true;
    last_guest_vol_step = step;
    last_guest_vol_us = g_get_monotonic_time();
    g_dbus_connection_call(
        pa_conn, nullptr, "/com/meego/mainvolume2", "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "com.Meego.MainVolume2", "CurrentStep", g_variant_new_uint32(step)),
        nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
  }

  // --- 4. SFOS NGFD Linear-Motor Haptics ---

  void handle_vibra(int effect, int strength, int duration_ms) {
    if (!system_bus) return;
    int64_t now = g_get_monotonic_time();
    if (now - last_vibra_us < 35000) return;  // anti-flood guard
    last_vibra_us = now;

    NgfVibraSpec spec = resolve_vibra_ngf_event(effect, strength, duration_ms);
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a(sv)"));
    g_variant_builder_add(&props, "(sv)", "media.vibra", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&props, "(sv)", "media.audio", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&props, "(sv)", "vibra.duration", g_variant_new_int32(spec.duration_ms));

    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        system_bus, "com.nokia.NonGraphicFeedback1.Backend", "/com/nokia/NonGraphicFeedback1",
        "com.nokia.NonGraphicFeedback1.Backend", "Play",
        g_variant_new("(sa(sv))", spec.event.c_str(), &props), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, &err);
    if (res) {
      guint32 eid = 0;
      g_variant_get(res, "(u)", &eid);
      active_vibra_id = eid;
      g_variant_unref(res);
    } else if (err) {
      g_clear_error(&err);
    }
  }

  void handle_vibra_off() {
    if (!system_bus || active_vibra_id == 0) return;
    uint32_t eid = active_vibra_id;
    active_vibra_id = 0;
    g_dbus_connection_call(
        system_bus, "com.nokia.NonGraphicFeedback1.Backend", "/com/nokia/NonGraphicFeedback1",
        "com.nokia.NonGraphicFeedback1.Backend", "Stop", g_variant_new("(u)", eid), nullptr,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr, nullptr);
  }

  // --- 5. External URI Handoff (tel: / mailto: -> SFOS xdg-open) ---

  void handle_open_uri(const std::string &uri) {
    if (!is_safe_external_uri(uri)) return;
    std::cerr << "SAILDROID_FUSION=open_uri|scheme=" << uri.substr(0, uri.find(':')) << "\n";
    pid_t pid = ::fork();
    if (pid == 0) {
      if (::fork() == 0) {
        const char *argv[] = {"/usr/bin/xdg-open", uri.c_str(), nullptr};
        ::execv("/usr/bin/xdg-open", const_cast<char *const *>(argv));
        _exit(127);
      }
      _exit(0);
    }
    if (pid > 0) {
      int st = 0;
      (void)::waitpid(pid, &st, 0);
    }
  }

  // --- 6. Live SFOS Ambience Dark/Light Theme Sync + SFOS Fingerprint1 Bridge ---

  void sync_ambience_color_scheme(bool force_emit) {
    int cs = read_sfos_color_scheme();
    if (cs != 0 && cs != 1) return;
    if (!force_emit && cs == last_color_scheme) return;
    last_color_scheme = cs;
    if (emit_ctrl) emit_ctrl(Json{{"op", "theme_sync"}, {"dark", cs == 0}});
  }

  static void on_ambience_changed_signal(GDBusConnection *, const gchar *, const gchar *,
                                         const gchar *, const gchar *, GVariant *,
                                         gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    self->sync_ambience_color_scheme(false);
  }

  static int map_sfos_fp_acquired(const std::string &s) {
    if (s == "FPACQUIRE_GOOD" || s == "FPACQUIRE_WAITING_FOR_INPUT") return 0;
    if (s == "FPACQUIRE_PARTIAL") return 1;
    if (s == "FPACQUIRE_INSUFFICIENT") return 2;
    if (s == "FPACQUIRE_IMAGER_DIRTY") return 3;
    if (s == "FPACQUIRE_TOO_SLOW") return 4;
    if (s == "FPACQUIRE_TOO_FAST") return 5;
    return -1;
  }

  static int map_sfos_fp_error(const std::string &s) {
    if (s == "FPERROR_HW_UNAVAILABLE") return 1;
    if (s == "FPERROR_UNABLE_TO_PROCESS") return 2;
    if (s == "FPERROR_TIMEOUT") return 3;
    if (s == "FPERROR_NO_SPACE") return 4;
    if (s == "FPERROR_CANCELED") return 5;
    if (s == "FPERROR_UNABLE_TO_REMOVE") return 6;
    if (s == "FPERROR_LOCKOUT") return 7;
    if (s == "FPERROR_LOCKOUT_PERMANENT") return 9;
    return 5;
  }

  int resolve_fp_id_for_key(const std::string &key) const {
    for (size_t i = 0; i < fp_keys_cache.size(); ++i) {
      if (fp_keys_cache[i] == key) return static_cast<int>(i + 1);
    }
    return 1;
  }

  static void on_fp_dbus_signal(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                const gchar *sig_name, GVariant *params, gpointer user_data) {
    auto *self = static_cast<SfosFusionBridge *>(user_data);
    if (!self || !sig_name) return;
    std::string sig(sig_name);
    if (sig == "Added" || sig == "Removed") {
      self->handle_fp_query();
      return;
    }
    if (!self->fp_auth_active) return;

    std::string arg_s;
    if (params && g_variant_n_children(params) >= 1) {
      GVariant *c0 = g_variant_get_child_value(params, 0);
      if (c0) {
        if (g_variant_is_of_type(c0, G_VARIANT_TYPE_STRING)) {
          const gchar *s = g_variant_get_string(c0, nullptr);
          if (s) arg_s = s;
        }
        g_variant_unref(c0);
      }
    }

    if (sig == "Identified" || sig == "Verified") {
      self->fp_auth_active = false;
      int fid = arg_s.empty() ? 1 : self->resolve_fp_id_for_key(arg_s);
      self->send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "authenticated"}, {"fid", fid}});
    } else if (sig == "Failed" || sig == "VerificationFailed") {
      self->send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "failed"}});
    } else if (sig == "Aborted") {
      self->fp_auth_active = false;
      self->send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "error"}, {"code", 5}});
    } else if (sig == "AcquisitionInfo") {
      int acq = map_sfos_fp_acquired(arg_s);
      if (acq >= 0 && arg_s != "FPACQUIRE_WAITING_FOR_INPUT") {
        self->send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "acquired"}, {"code", acq}});
      }
    } else if (sig == "ErrorInfo") {
      self->fp_auth_active = false;
      self->send_to_fp_hal(
          Json{{"op", "fp_event"}, {"event", "error"}, {"code", map_sfos_fp_error(arg_s)}});
    }
  }

  void setup_ambience_and_fingerprint_signals() {
    if (session_bus) {
      sub_ambience = g_dbus_connection_signal_subscribe(
          session_bus, "com.jolla.ambienced", "com.jolla.ambienced", "contentChanged",
          "/com/jolla/ambienced", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_ambience_changed_signal,
          this, nullptr);
      sub_dconf = g_dbus_connection_signal_subscribe(
          session_bus, nullptr, "ca.desrt.dconf.Writer", "Notify", nullptr, nullptr,
          G_DBUS_SIGNAL_FLAGS_NONE, on_ambience_changed_signal, this, nullptr);
    }
    if (system_bus) {
      sub_fp_signals = g_dbus_connection_signal_subscribe(
          system_bus, "org.sailfishos.fingerprint1", "org.sailfishos.fingerprint1", nullptr,
          "/org/sailfishos/fingerprint1", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_fp_dbus_signal,
          this, nullptr);
    }
  }

  void handle_fp_query() {
    fp_keys_cache.clear();
    if (system_bus) {
      GError *err = nullptr;
      GVariant *res = g_dbus_connection_call_sync(
          system_bus, "org.sailfishos.fingerprint1", "/org/sailfishos/fingerprint1",
          "org.sailfishos.fingerprint1", "GetAll", nullptr, G_VARIANT_TYPE("(as)"),
          G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, &err);
      if (res) {
        GVariant *arr = g_variant_get_child_value(res, 0);
        GVariantIter it;
        const gchar *k = nullptr;
        g_variant_iter_init(&it, arr);
        while (g_variant_iter_next(&it, "&s", &k)) {
          if (k && k[0]) fp_keys_cache.emplace_back(k);
        }
        g_variant_unref(arr);
        g_variant_unref(res);
      } else if (err) {
        g_clear_error(&err);
      }
    }
    Json ids = Json::array();
    for (size_t i = 0; i < fp_keys_cache.size() && i < 8; ++i) {
      ids.push_back(static_cast<int>(i + 1));
    }
    send_to_fp_hal(Json{{"op", "fp_templates"}, {"ids", ids}});
  }

  void handle_fp_auth() {
    if (!system_bus) {
      send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "error"}, {"code", 1}});
      return;
    }
    if (fp_keys_cache.empty()) handle_fp_query();
    if (fp_auth_active) {
      g_dbus_connection_call_sync(
          system_bus, "org.sailfishos.fingerprint1", "/org/sailfishos/fingerprint1",
          "org.sailfishos.fingerprint1", "Abort", nullptr, nullptr,
          G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, nullptr, nullptr);
    }
    fp_auth_active = true;
    GError *err = nullptr;
    GVariant *res = g_dbus_connection_call_sync(
        system_bus, "org.sailfishos.fingerprint1", "/org/sailfishos/fingerprint1",
        "org.sailfishos.fingerprint1", "Identify", nullptr, G_VARIANT_TYPE("(i)"),
        G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &err);
    if (!res) {
      if (err) g_clear_error(&err);
      fp_auth_active = false;
      send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "error"}, {"code", 1}});
      return;
    }
    gint32 rc = 0;
    g_variant_get(res, "(i)", &rc);
    g_variant_unref(res);
    if (rc != 0) {
      fp_auth_active = false;
      send_to_fp_hal(Json{{"op", "fp_event"}, {"event", "error"}, {"code", 2}});
    }
  }

  void handle_fp_cancel() {
    fp_auth_active = false;
    if (!system_bus) return;
    g_dbus_connection_call(
        system_bus, "org.sailfishos.fingerprint1", "/org/sailfishos/fingerprint1",
        "org.sailfishos.fingerprint1", "Abort", nullptr, nullptr,
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr, nullptr);
  }
};
#endif  // SAILDROID_ENABLE_MALIIT_GDBUS

}  // namespace saildroid::cfusion
