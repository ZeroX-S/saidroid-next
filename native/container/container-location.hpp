#pragma once
// Pure C++17 Sailfish OS Geoclue -> Android 13/15 multi-client location hub.
// Bridges live SFOS Geoclue fixes (Hybris GNSS/AGNSS + Mlsdb) simultaneously to:
//   1. Android official NetworkLocationProvider & FusedLocationProvider (SailDroidBridge.apk)
//   2. Android native android.hardware.gnss@1.0::IGnss/default HAL (saildroid-gnss-hal)
// Zero idle GPS drain (strict client reference counting), automatic navigation
// exemption into ContainerPowerController while fine location is active, and
// honest timestamped last-known SFOS fix caching for indoor warm-start.

#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace saildroid::cloc {

using Json = nlohmann::json;

struct LocationFix {
  bool valid = false;
  std::string source;  // "hybris" | "mlsdb" | "cached"
  double lat = 0.0;
  double lon = 0.0;
  bool has_alt = false;
  double alt = 0.0;
  double acc = 25.0;
  bool has_speed = false;
  double speed = 0.0;
  bool has_bearing = false;
  double bearing = 0.0;
  int sats = 0;
  int64_t time_ms = 0;
};

inline bool is_coarse_geoip_fix(const std::string &src, double acc) {
  return acc >= 10000.0 || (src == "beacondb" && acc >= 5000.0);
}

inline bool is_valid_fix(const LocationFix &f) {
  if (!std::isfinite(f.lat) || !std::isfinite(f.lon) || !std::isfinite(f.acc)) return false;
  if (f.lat < -90.0 || f.lat > 90.0 || f.lon < -180.0 || f.lon > 180.0) return false;
  if (std::fabs(f.lat) < 1e-6 && std::fabs(f.lon) < 1e-6) return false;
  if (is_coarse_geoip_fix(f.source, f.acc)) return false;
  return true;
}

inline LocationFix load_cached_fix(const std::filesystem::path &path) {
  LocationFix f;
  std::ifstream in(path);
  if (!in) return f;
  try {
    Json j = Json::parse(in);
    std::string orig_src = j.value("source", "cached");
    double raw_acc = j.value("acc", 100.0);
    if (is_coarse_geoip_fix(orig_src, raw_acc)) return f;
    f.lat = j.value("lat", 0.0);
    f.lon = j.value("lon", 0.0);
    f.has_alt = j.value("has_alt", false);
    f.alt = j.value("alt", 0.0);
    f.acc = std::max(20.0, raw_acc);
    f.time_ms = j.value("time_ms", int64_t{0});
    f.source = "cached";
    f.valid = is_valid_fix(f);
  } catch (...) {
  }
  return f;
}

inline void save_cached_fix(const LocationFix &f, const std::filesystem::path &path) {
  if (!f.valid || !is_valid_fix(f)) return;
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  Json j = {{"schema", "saildroid-last-location-v1"},
            {"source", f.source},
            {"lat", f.lat},
            {"lon", f.lon},
            {"has_alt", f.has_alt},
            {"alt", f.alt},
            {"acc", f.acc},
            {"time_ms", f.time_ms}};
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  (void)::rename(tmp.c_str(), path.c_str());
}

class ContainerLocationHub {
 public:
  using GeoclueCtrlFn = std::function<void(bool active, uint32_t interval_ms, bool fine)>;
  using NavActiveFn = std::function<void(uint32_t nav_sessions)>;

  std::filesystem::path cache_path = "/home/art/data/settings/last-known-location.json";

  bool start(const std::string &sock_path, GeoclueCtrlFn geoclue_ctrl, NavActiveFn nav_cb) {
    shutdown();
    sock_path_ = sock_path;
    geoclue_ctrl_ = std::move(geoclue_ctrl);
    nav_cb_ = std::move(nav_cb);
    stop_.store(false);
    stop_efd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    last_fix_ = load_cached_fix(cache_path);

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(sock_path).parent_path(), ec);
    ::unlink(sock_path.c_str());
    lfd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd_ < 0) return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(lfd_, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
        ::chmod(sock_path.c_str(), 0666) != 0 || ::listen(lfd_, 8) != 0) {
      ::close(lfd_);
      lfd_ = -1;
      ::unlink(sock_path.c_str());
      return false;
    }

    accept_thread_ = std::thread([this]() { run_accept_loop(); });
    return true;
  }

  // Called by containerd ctrl_thread whenever the defaultuser Geoclue worker pushes a real fix.
  void on_host_fix(const Json &msg) {
    LocationFix f;
    f.source = msg.value("source", "hybris");
    f.lat = msg.value("lat", 0.0);
    f.lon = msg.value("lon", 0.0);
    f.has_alt = msg.value("has_alt", false);
    f.alt = msg.value("alt", 0.0);
    f.acc = msg.value("acc", 25.0);
    f.has_speed = msg.value("has_speed", false);
    f.speed = msg.value("speed", 0.0);
    f.has_bearing = msg.value("has_bearing", false);
    f.bearing = msg.value("bearing", 0.0);
    f.sats = msg.value("sats", 0);
    f.time_ms = msg.value("time_ms", static_cast<int64_t>(::time(nullptr)) * 1000LL);
    f.valid = is_valid_fix(f);
    if (!f.valid) return;

    std::string line = build_fix_line(f);
    std::vector<int> targets;
    {
      std::lock_guard<std::mutex> lk(mu_);
      last_fix_ = f;
      if (f.source == "hybris" || f.source == "mlsdb") {
        last_hw_fix_epoch_ = ::time(nullptr);
      }
      ++fix_count_;
      for (const auto &[fd, c] : clients_) {
        if (!c.active) continue;
        // Hardware GNSS clients (allow_cached == false) only receive real GNSS fixes
        if (!c.allow_cached && f.source != "hybris") continue;
        targets.push_back(fd);
      }
    }
    save_cached_fix(f, cache_path);
    for (int fd : targets) send_line_best_effort(fd, line);
  }

  void set_paused(bool paused) {
    bool call_ctrl = false, want_active = false, want_fine = false;
    uint32_t min_iv = 1000, nav_cnt = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (paused_ == paused) return;
      paused_ = paused;
      reconcile_geoclue_locked(call_ctrl, want_active, min_iv, want_fine, nav_cnt);
    }
    if (call_ctrl) {
      if (geoclue_ctrl_) geoclue_ctrl_(want_active, min_iv, want_fine);
      if (nav_cb_) nav_cb_(nav_cnt > 0 ? 1u : 0u);
    }
  }

  Json status_json() {
    std::lock_guard<std::mutex> lk(mu_);
    int act = 0;
    for (const auto &[_, c] : clients_) {
      if (c.active && !c.low_power) ++act;
    }
    return Json{{"clients_connected", static_cast<int>(clients_.size())},
                {"active_requests", act},
                {"geoclue_active", geoclue_running_},
                {"paused", paused_},
                {"has_fix", last_fix_.valid},
                {"last_source", last_fix_.source},
                {"fix_count", fix_count_}};
  }

  void shutdown() {
    stop_.store(true);
    if (stop_efd_ >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(stop_efd_, &one, sizeof(one));
      (void)wn;
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      for (const auto &[fd, _] : clients_) {
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
      }
      clients_.clear();
      if (geoclue_running_) {
        geoclue_running_ = false;
        if (geoclue_ctrl_) geoclue_ctrl_(false, 0, false);
        if (nav_cb_) nav_cb_(0);
      }
    }
    if (lfd_ >= 0) {
      ::shutdown(lfd_, SHUT_RDWR);
      ::close(lfd_);
      lfd_ = -1;
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    {
      std::thread wt;
      {
        std::lock_guard<std::mutex> lk(mu_);
        wt = std::move(wifi_thread_);
        wifi_loop_running_ = false;
      }
      if (wt.joinable()) wt.join();
    }
    if (stop_efd_ >= 0) {
      ::close(stop_efd_);
      stop_efd_ = -1;
    }
    if (!sock_path_.empty()) {
      ::unlink(sock_path_.c_str());
      sock_path_.clear();
    }
  }

  ~ContainerLocationHub() { shutdown(); }

 private:
  struct ClientInfo {
    bool active = false;
    bool fine = false;
    bool low_power = false;
    bool allow_cached = true;
    std::string role;  // "network" | "fused" | "gnss"
    uint32_t interval_ms = 1000;
  };

  // Read-only dump of host Wi-Fi kernel scan cache (falling back to one on-demand scan only if
  // kernel cache is empty) with explicit /usr/sbin PATH for systemd service environments.
  static Json scan_host_wifi_aps() {
    Json aps = Json::array();
    struct Ap {
      std::string mac;
      int rssi = -100;
    };
    std::vector<Ap> found;
    auto collect_from_cmd = [&](const char *cmd) {
      FILE *fp = ::popen(cmd, "r");
      if (!fp) return;
      char line[512];
      Ap cur;
      bool in_bss = false;
      while (std::fgets(line, sizeof(line), fp)) {
        if (std::strncmp(line, "BSS ", 4) == 0 && std::strlen(line) >= 21) {
          if (in_bss && cur.mac.size() == 17) found.push_back(cur);
          cur = Ap{};
          cur.mac.assign(line + 4, 17);
          in_bss = true;
        } else if (in_bss) {
          const char *sp = std::strstr(line, "signal:");
          if (sp) {
            cur.rssi = static_cast<int>(std::strtod(sp + 7, nullptr));
          }
        }
      }
      if (in_bss && cur.mac.size() == 17) found.push_back(cur);
      ::pclose(fp);
    };
    collect_from_cmd(
        "PATH=/usr/local/sbin:/usr/sbin:/sbin:/usr/bin:/bin iw dev wlan0 scan dump 2>/dev/null");
    if (found.size() < 2) {
      collect_from_cmd(
          "PATH=/usr/local/sbin:/usr/sbin:/sbin:/usr/bin:/bin iw dev wlan0 scan 2>/dev/null");
    }
    std::sort(found.begin(), found.end(),
              [](const Ap &a, const Ap &b) { return a.rssi > b.rssi; });
    std::vector<std::string> seen;
    for (const auto &ap : found) {
      if (std::find(seen.begin(), seen.end(), ap.mac) != seen.end()) continue;
      seen.push_back(ap.mac);
      aps.push_back({{"mac", ap.mac}, {"rssi", ap.rssi}});
      if (aps.size() >= 20) break;
    }
    return aps;
  }

  void trigger_indoor_wifi_fallback_async() {
    std::thread prev_wt;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (paused_ || wifi_loop_running_) return;
      std::time_t now = ::time(nullptr);
      if (last_hw_fix_epoch_ > 0 && (now - last_hw_fix_epoch_) < 45) return;
      prev_wt = std::move(wifi_thread_);
      wifi_loop_running_ = true;
    }
    if (prev_wt.joinable()) prev_wt.join();
    int efd = stop_efd_;
    std::thread wt([this, efd]() {
      // Event-driven initial 1.2s wait (cancelled immediately via stop_efd_ on shutdown)
      // so hardware GNSS has first chance outdoors; continues refreshing every 20s ONLY while
      // an active non-low-power location client is open and GNSS has no outdoor lock (zero idle
      // timers or wakeups when no app requests location!).
      int wait_ms = 1200;
      for (;;) {
        if (efd >= 0) {
          struct pollfd ep{efd, POLLIN, 0};
          if (::poll(&ep, 1, wait_ms) > 0) break;
        }
        if (stop_.load()) break;
        int net_fd = -1;
        {
          std::lock_guard<std::mutex> lk(mu_);
          std::time_t tnow = ::time(nullptr);
          bool hw_fresh = (last_hw_fix_epoch_ > 0 && (tnow - last_hw_fix_epoch_) < 45);
          bool any_real_req = false;
          for (const auto &[fd, c] : clients_) {
            if (c.active && !c.low_power) any_real_req = true;
            if (c.role == "network") net_fd = fd;
          }
          if (paused_ || hw_fresh || !any_real_req || net_fd < 0) {
            wifi_loop_running_ = false;
            return;
          }
        }
        Json aps = scan_host_wifi_aps();
        if (!aps.empty()) {
          std::string msg = Json{{"op", "wifi_scan"}, {"aps", aps}}.dump() + "\n";
          send_line_best_effort(net_fd, msg);
        }
        wait_ms = 20000;
      }
      std::lock_guard<std::mutex> lk(mu_);
      wifi_loop_running_ = false;
    });
    std::lock_guard<std::mutex> lk(mu_);
    wifi_thread_ = std::move(wt);
  }

  static std::string build_fix_line(const LocationFix &f) {
    Json j = {{"op", "fix"},
              {"source", f.source},
              {"lat", f.lat},
              {"lon", f.lon},
              {"has_alt", f.has_alt},
              {"alt", f.alt},
              {"acc", f.acc},
              {"has_speed", f.has_speed},
              {"speed", f.speed},
              {"has_bearing", f.has_bearing},
              {"bearing", f.bearing},
              {"sats", f.sats},
              {"time_ms", f.time_ms}};
    return j.dump() + "\n";
  }

  static void send_line_best_effort(int fd, const std::string &line) {
    size_t off = 0;
    while (off < line.size()) {
      ssize_t n = ::send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }

  void reconcile_geoclue_locked(bool &call_ctrl, bool &want_active, uint32_t &min_iv,
                                bool &want_fine, uint32_t &nav_cnt) {
    call_ctrl = false;
    want_active = false;
    want_fine = false;
    min_iv = 5000;
    nav_cnt = 0;
    if (!paused_) {
      for (const auto &[_, c] : clients_) {
        if (!c.active || c.low_power) continue;
        want_active = true;
        if (c.fine) want_fine = true;
        if (c.role == "gnss" && c.fine && c.interval_ms <= 2000) ++nav_cnt;
        if (c.interval_ms < min_iv) min_iv = c.interval_ms;
      }
    }
    if (want_active != geoclue_running_ ||
        (want_active && (want_fine != geoclue_fine_ || min_iv != geoclue_iv_))) {
      geoclue_running_ = want_active;
      geoclue_fine_ = want_fine;
      geoclue_iv_ = min_iv;
      call_ctrl = true;
    }
  }

  void handle_client(int cfd) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      clients_[cfd] = ClientInfo{};
    }
    std::string buf;
    char tmp[2048];
    while (!stop_.load()) {
      struct pollfd pfds[2] = {{cfd, POLLIN, 0}, {stop_efd_, POLLIN, 0}};
      int pr = ::poll(pfds, stop_efd_ >= 0 ? 2 : 1, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0 || stop_.load() || !(pfds[0].revents & POLLIN)) break;
      ssize_t n = ::read(cfd, tmp, sizeof(tmp));
      if (n <= 0) break;
      buf.append(tmp, static_cast<size_t>(n));
      size_t nl = 0;
      while ((nl = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (line.empty()) continue;
        try {
          Json req = Json::parse(line);
          std::string op = req.value("op", "");
          if (op == "hello") {
            std::lock_guard<std::mutex> lk(mu_);
            clients_[cfd].role = req.value("role", "");
            clients_[cfd].allow_cached = req.value("allow_cached", true);
            continue;
          }
          if (op == "net_fix") {
            LocationFix nf;
            nf.source = req.value("source", "beacondb");
            nf.lat = req.value("lat", 0.0);
            nf.lon = req.value("lon", 0.0);
            nf.acc = std::max(15.0, req.value("acc", 500.0));
            nf.time_ms = static_cast<int64_t>(::time(nullptr)) * 1000LL;
            nf.valid = is_valid_fix(nf);
            if (nf.valid) {
              std::string fline = build_fix_line(nf);
              std::vector<int> targets;
              {
                std::lock_guard<std::mutex> lk(mu_);
                std::time_t now = ::time(nullptr);
                if (last_hw_fix_epoch_ == 0 || (now - last_hw_fix_epoch_) >= 45) {
                  last_fix_ = nf;
                  ++fix_count_;
                  for (const auto &[fd, c] : clients_) {
                    if (fd != cfd && c.active && c.allow_cached) targets.push_back(fd);
                  }
                }
              }
              save_cached_fix(nf, cache_path);
              for (int tfd : targets) send_line_best_effort(tfd, fline);
            }
            continue;
          }

          bool call_ctrl = false, want_active = false, want_fine = false;
          bool trigger_fallback = false;
          uint32_t min_iv = 1000, nav_cnt = 0;
          std::string warm_line;
          {
            std::lock_guard<std::mutex> lk(mu_);
            auto &c = clients_[cfd];
            if (op == "start") {
              int64_t raw_iv = req.value("interval_ms", int64_t{1000});
              c.active = true;
              c.low_power = (raw_iv > 60000);
              c.fine = req.value("fine", true) && !c.low_power;
              c.allow_cached = req.value("allow_cached", true);
              if (req.contains("role")) c.role = req.value("role", c.role);
              c.interval_ms = static_cast<uint32_t>(std::clamp<int64_t>(raw_iv, 500, 30000));
              if (!c.low_power) trigger_fallback = true;
              if (c.allow_cached && last_fix_.valid) {
                LocationFix warm = last_fix_;
                warm.acc = std::max(warm.acc, 120.0);
                warm.time_ms = static_cast<int64_t>(::time(nullptr)) * 1000LL;
                warm_line = build_fix_line(warm);
              }
            } else if (op == "stop") {
              c.active = false;
              c.fine = false;
              c.low_power = false;
            }
            reconcile_geoclue_locked(call_ctrl, want_active, min_iv, want_fine, nav_cnt);
          }
          if (!warm_line.empty()) send_line_best_effort(cfd, warm_line);
          if (call_ctrl) {
            if (geoclue_ctrl_) geoclue_ctrl_(want_active, min_iv, want_fine);
            if (nav_cb_) nav_cb_(nav_cnt > 0 ? 1u : 0u);
          }
          if (trigger_fallback) trigger_indoor_wifi_fallback_async();
        } catch (...) {
        }
      }
    }

    bool call_ctrl = false, want_active = false, want_fine = false;
    uint32_t min_iv = 1000, nav_cnt = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      clients_.erase(cfd);
      reconcile_geoclue_locked(call_ctrl, want_active, min_iv, want_fine, nav_cnt);
    }
    ::close(cfd);
    if (call_ctrl) {
      if (geoclue_ctrl_) geoclue_ctrl_(want_active, min_iv, want_fine);
      if (nav_cb_) nav_cb_(nav_cnt > 0 ? 1u : 0u);
    }
  }

  void run_accept_loop() {
    while (!stop_.load()) {
      struct pollfd pfds[2] = {{lfd_, POLLIN, 0}, {stop_efd_, POLLIN, 0}};
      int pr = ::poll(pfds, stop_efd_ >= 0 ? 2 : 1, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0 || stop_.load() || !(pfds[0].revents & POLLIN)) break;
      int cfd = ::accept4(lfd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd < 0) continue;
      std::thread(&ContainerLocationHub::handle_client, this, cfd).detach();
    }
  }

  std::string sock_path_;
  int lfd_ = -1;
  int stop_efd_ = -1;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::map<int, ClientInfo> clients_;
  bool paused_ = false;
  bool geoclue_running_ = false;
  bool geoclue_fine_ = false;
  uint32_t geoclue_iv_ = 1000;
  std::time_t last_hw_fix_epoch_ = 0;
  bool wifi_loop_running_ = false;
  LocationFix last_fix_;
  uint64_t fix_count_ = 0;
  GeoclueCtrlFn geoclue_ctrl_;
  NavActiveFn nav_cb_;
  std::thread accept_thread_;
  std::thread wifi_thread_;
};

}  // namespace saildroid::cloc
