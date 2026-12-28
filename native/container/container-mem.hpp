#pragma once
// Pure C++17 dynamic cgroup v2 + Android MemoryFactor governor for SailDroid
// high-API container slots (API 33 / API 35). Zero scripts, zero hardcoding:
// - Adapts container memory.high / memory.max in real time to host RAM + zram swap
//   headroom (reusing host-memory-policy.hpp) and active vs idle window state.
// - Supports live manual override (`--memory-limit <MB|auto>`) and instant reclaim
//   (`--memory-reclaim [MB]`) persisted in /home/art/data/settings/container-memory.json.
// - Computes dynamic Dalvik VM heap properties for container boot from host RAM.
#include "../host/host-memory-policy.hpp"
#include "../host/sched-policy.hpp"
#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace saildroid::cmem {

using Json = nlohmann::json;

struct MemoryPsiStats {
  double some_avg10 = 0.0;
  double some_avg60 = 0.0;
  double full_avg10 = 0.0;
  double full_avg60 = 0.0;
};

inline MemoryPsiStats parse_memory_pressure(const std::string &raw) {
  MemoryPsiStats st;
  std::istringstream iss(raw);
  std::string line;
  while (std::getline(iss, line)) {
    bool is_some = (line.rfind("some ", 0) == 0);
    bool is_full = (line.rfind("full ", 0) == 0);
    if (!is_some && !is_full) continue;
    std::istringstream ls(line);
    std::string tok;
    while (ls >> tok) {
      if (tok.rfind("avg10=", 0) == 0) {
        double v = std::atof(tok.c_str() + 6);
        if (is_some) st.some_avg10 = v;
        else st.full_avg10 = v;
      } else if (tok.rfind("avg60=", 0) == 0) {
        double v = std::atof(tok.c_str() + 6);
        if (is_some) st.some_avg60 = v;
        else st.full_avg60 = v;
      }
    }
  }
  return st;
}

struct MemoryStatBreakdown {
  int64_t anon_mb = 0;
  int64_t file_mb = 0;
  int64_t kernel_mb = 0;
  int64_t shmem_mb = 0;
  int64_t working_set_mb() const { return anon_mb + kernel_mb; }
};

inline MemoryStatBreakdown parse_memory_stat(const std::string &raw) {
  MemoryStatBreakdown b;
  std::istringstream iss(raw);
  std::string k;
  int64_t v = 0;
  while (iss >> k >> v) {
    if (v < 0) continue;
    int64_t mb = v / (1024LL * 1024LL);
    if (k == "anon") b.anon_mb = mb;
    else if (k == "file") b.file_mb = mb;
    else if (k == "kernel") b.kernel_mb = mb;
    else if (k == "shmem") b.shmem_mb = mb;
  }
  return b;
}

inline int64_t parse_cpu_stat_usage_usec(const std::string &raw) {
  std::istringstream iss(raw);
  std::string k;
  int64_t v = 0;
  while (iss >> k >> v) {
    if (k == "usage_usec") return v;
  }
  return 0;
}

struct MemoryPolicyConfig {
  std::string mode = "auto";  // "auto" or "manual"
  int64_t limit_mb = 0;       // used when mode == "manual" (hard max MB)
  int idle_reclaim_sec = 20;  // seconds with 0 windows before idle reclaim
  bool zram_reclaim = true;
};

struct ContainerMemoryBudget {
  int64_t high_mb = 2048;
  int64_t max_mb = 3072;
  int64_t reclaim_mb = 0;
  std::string android_factor = "NORMAL";  // NORMAL | MODERATE | LOW | CRITICAL
  bool kill_cached = false;
};

struct ContainerDalvikProps {
  int start_mb = 8;
  int growth_limit_mb = 192;
  int heap_size_mb = 384;
  int min_free_mb = 2;
  int max_free_mb = 8;
};

inline ContainerDalvikProps compute_container_dalvik_props(const SdMemInfo &mem) {
  ContainerDalvikProps p;
  if (!mem.valid) return p;
  int64_t eff = mem.effective_total_mb();
  if (eff >= 10240) {
    p.start_mb = 12;
    p.growth_limit_mb = 256;
    p.heap_size_mb = 512;
    p.min_free_mb = 4;
    p.max_free_mb = 16;
  } else if (eff >= 6144) {
    p.start_mb = 8;
    p.growth_limit_mb = 192;
    p.heap_size_mb = 384;
    p.min_free_mb = 2;
    p.max_free_mb = 8;
  } else if (eff >= 3584) {
    p.start_mb = 8;
    p.growth_limit_mb = 128;
    p.heap_size_mb = 256;
    p.min_free_mb = 2;
    p.max_free_mb = 6;
  } else {
    p.start_mb = 4;
    p.growth_limit_mb = 96;
    p.heap_size_mb = 192;
    p.min_free_mb = 1;
    p.max_free_mb = 4;
  }
  return p;
}

inline MemoryPolicyConfig load_memory_config(const std::filesystem::path &path) {
  MemoryPolicyConfig cfg;
  std::ifstream in(path);
  if (!in) return cfg;
  try {
    Json j = Json::parse(in);
    std::string m = j.value("mode", "auto");
    if (m == "manual" || m == "auto") cfg.mode = m;
    cfg.limit_mb = std::max<int64_t>(0, j.value("limit_mb", int64_t{0}));
    if (cfg.mode == "manual" && cfg.limit_mb < 512) cfg.mode = "auto";
    cfg.idle_reclaim_sec = std::clamp(j.value("idle_reclaim_sec", 20), 5, 600);
    cfg.zram_reclaim = j.value("zram_reclaim", true);
  } catch (...) {
  }
  return cfg;
}

inline bool save_memory_config(const MemoryPolicyConfig &cfg, const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  Json j = {
      {"schema", "saildroid-container-memory-v1"},
      {"mode", cfg.mode},
      {"limit_mb", cfg.limit_mb},
      {"idle_reclaim_sec", cfg.idle_reclaim_sec},
      {"zram_reclaim", cfg.zram_reclaim},
  };
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return false;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  return ::rename(tmp.c_str(), path.c_str()) == 0;
}

inline ContainerMemoryBudget compute_container_budget(const SdMemInfo &host,
                                                      int64_t container_cur_mb, bool is_idle,
                                                      const MemoryPolicyConfig &cfg) {
  ContainerMemoryBudget b;
  SdHostMemoryThresholds th = sd_compute_host_memory_thresholds(host);
  int64_t ram = std::max<int64_t>(1024, th.ram_total_mb);
  int64_t max_allowed = std::max<int64_t>(768, ram - std::max<int64_t>(256, th.tombstone_floor_mb));

  if (cfg.mode == "manual" && cfg.limit_mb >= 512) {
    b.max_mb = std::clamp<int64_t>(cfg.limit_mb, 512, max_allowed);
    b.high_mb = std::max<int64_t>(384, (b.max_mb * 85) / 100);
    if (is_idle) {
      b.high_mb = std::min<int64_t>(b.high_mb, std::max<int64_t>(512, (b.max_mb * 60) / 100));
      b.android_factor = "MODERATE";
      b.kill_cached = true;
    }
    if (container_cur_mb > b.high_mb + 64) {
      b.reclaim_mb = std::clamp<int64_t>(container_cur_mb - b.high_mb, 64, 512);
      b.android_factor = (container_cur_mb > b.max_mb) ? "CRITICAL" : "LOW";
      b.kill_cached = true;
    }
    return b;
  }

  // Auto adaptive mode: scale dynamically to host RAM + real-time MemAvailable + Swap
  int64_t hard_cap = std::clamp<int64_t>((ram * 72) / 100, 1536, max_allowed);
  int64_t active_soft_cap = std::clamp<int64_t>((ram * 60) / 100, 1536, hard_cap);
  int64_t active_floor = std::clamp<int64_t>((ram * 35) / 100, 1280, std::min<int64_t>(4096, active_soft_cap));
  int64_t idle_soft_cap = std::clamp<int64_t>((ram * 22) / 100, 640, 2048);

  // Dynamic headroom available to the container while protecting host trim_floor_mb
  int64_t dynamic_headroom =
      std::max<int64_t>(768, host.ram_avail_mb + container_cur_mb - th.trim_floor_mb);

  b.max_mb = hard_cap;
  if (is_idle) {
    b.high_mb = std::min(idle_soft_cap, dynamic_headroom);
    b.android_factor = "MODERATE";
    b.kill_cached = true;
    if (cfg.zram_reclaim && container_cur_mb > b.high_mb + 128) {
      b.reclaim_mb = std::clamp<int64_t>(container_cur_mb - b.high_mb, 128, 512);
    }
  } else {
    int fg_trim = sd_foreground_trim_level(th);
    if (fg_trim >= 15) {
      b.android_factor = "CRITICAL";
      b.kill_cached = true;
      b.high_mb = std::clamp<int64_t>(
          std::min(dynamic_headroom, std::max<int64_t>(768, (ram * 35) / 100)), 768, hard_cap);
      if (cfg.zram_reclaim && container_cur_mb > b.high_mb) {
        b.reclaim_mb = std::clamp<int64_t>(container_cur_mb - b.high_mb, 128, 512);
      }
    } else if (fg_trim >= 10) {
      b.android_factor = "LOW";
      b.kill_cached = true;
      b.high_mb = std::clamp<int64_t>(
          std::min(dynamic_headroom, std::max<int64_t>(1024, (ram * 45) / 100)), 1024, hard_cap);
      if (cfg.zram_reclaim && container_cur_mb > b.high_mb + 128) {
        b.reclaim_mb = std::clamp<int64_t>(container_cur_mb - b.high_mb, 64, 256);
      }
    } else {
      // Healthy foreground: prevent memory.high from ever ratcheting down onto
      // container_cur_mb (which would trigger synchronous kernel throttle stalls
      // and ZRAM thrashing). Guarantee comfortable headroom above current RSS,
      // while proactively sweeping empty cached (CEM) zombie processes once
      // container RSS crosses 55% of active_soft_cap.
      int64_t healthy_min = std::min<int64_t>(active_soft_cap, std::max(active_floor, container_cur_mb + 512));
      b.high_mb = std::clamp<int64_t>(std::max(healthy_min, std::min(active_soft_cap, dynamic_headroom)),
                                      healthy_min, hard_cap);
      b.android_factor = "NORMAL";
      int64_t cem_sweep_mb = std::max<int64_t>(2048, (active_soft_cap * 55) / 100);
      if (container_cur_mb >= cem_sweep_mb) {
        b.kill_cached = true;
      }
    }
  }
  return b;
}

struct CpuQosPlan {
  std::string tier = "foreground";
  std::string cpuset;
  std::string cpu_max = "max 100000";
  // Linux cgroup v2 `cpu.uclamp.max` accepts "max" or percentage 0.00..100.00 (NOT 0..1024!).
  std::string uclamp_max_pct = "max";
};

// Pure topology-driven CPU / thermal QoS planner (zero SoC/device hardcoding):
// - Mirrors native Android PowerHAL: grants full all-core `foreground_boost` for ~3s on app
//   launch/resume, then settles steady-state foreground onto `little | mid` (`no_prime`) at
//   58% uclamp (peak performance-per-watt sweet spot, preventing prime-core 1.05V leakage/heat
//   before the chassis ever warms up!).
// - On uniform CPUs (where `little | mid` is empty or `topo.uniform`), falls back safely to
//   `all_online` and relies on `cpu.uclamp.max` + `cpu.max` bandwidth capping.
inline CpuQosPlan compute_cpu_qos_plan(const SdCpuTopology &topo, bool clamp_bg,
                                       uint32_t thermal_level, bool launch_boost = false) {
  CpuQosPlan plan;
  cpu_set_t cool_fg{};
  CPU_ZERO(&cool_fg);
  for (int c = 0; c < CPU_SETSIZE; ++c) {
    if (CPU_ISSET(c, &topo.little) || CPU_ISSET(c, &topo.mid)) {
      CPU_SET(c, &cool_fg);
    }
  }
  const bool asym = !topo.uniform && (CPU_COUNT(&cool_fg) > 0);
  const cpu_set_t &no_prime = asym ? cool_fg : topo.all_online;
  // Prefer pure efficiency little cores (`topo.little`) for background/critical clamp so
  // minimized Switcher/screen-off workloads never wake high-wattage mid/prime clusters.
  const cpu_set_t &eff_set =
      (!topo.uniform && CPU_COUNT(&topo.little) > 0)
          ? topo.little
          : ((CPU_COUNT(&topo.bg_mask) > 0) ? topo.bg_mask : topo.all_online);

  if (clamp_bg) {
    plan.tier = "background";
    plan.cpuset = sd_sched_format_cpu_list(eff_set);
    plan.cpu_max = "100000 100000";  // 1.0 efficiency core max while minimized/screen-off
    plan.uclamp_max_pct = "35";
    return plan;
  }
  if (thermal_level >= 4) {
    plan.tier = "thermal_critical";
    plan.cpuset = sd_sched_format_cpu_list(eff_set);
    plan.cpu_max = "150000 100000";
    plan.uclamp_max_pct = "38";
  } else if (thermal_level == 3) {
    plan.tier = "thermal_severe";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "220000 100000";
    plan.uclamp_max_pct = "45";
  } else if (thermal_level == 2) {
    plan.tier = "thermal_moderate";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "260000 100000";
    plan.uclamp_max_pct = "55";
  } else if (thermal_level == 1) {
    plan.tier = "thermal_light";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "300000 100000";
    plan.uclamp_max_pct = "65";
  } else if (launch_boost) {
    plan.tier = "foreground_boost";
    plan.cpuset = sd_sched_format_cpu_list(topo.all_online);
    plan.cpu_max = "max 100000";
    plan.uclamp_max_pct = "max";
  } else {
    plan.tier = "foreground";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = asym ? "280000 100000" : "max 100000";
    plan.uclamp_max_pct = asym ? "58" : "75";
  }
  return plan;
}

// ---------------- Host-Driven Per-App Sub-Cgroup Background Freezer ----------------

struct BgFreezeSnapshot {
  bool enabled = true;
  std::string fg_pkg;
  int64_t fg_age_ms = 0;
  bool audio_active = false;
  bool nav_active = false;
  std::set<std::string> candidate_bg_pkgs;
  std::set<std::string> exempt_pkgs;
};

inline std::string sanitize_app_cgroup_name(const std::string &pkg) {
  if (pkg.size() < 3 || pkg.size() > 120 || pkg.find('.') == std::string::npos) return {};
  for (char c : pkg) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_';
    if (!ok) return {};
  }
  return "app-" + pkg;
}

// Extract base Android package name from `/proc/<pid>/cmdline` (`argv[0]` before `\0` or `:`).
// Returns empty for native daemons (`/system/bin/...`), `zygote*`, `system_server`, `android`,
// `com.android.*`, and `org.saildroid.*` so core OS/bridge services are NEVER touched.
inline std::string extract_android_base_pkg_from_cmdline(const std::string &raw_cmdline) {
  if (raw_cmdline.empty() || raw_cmdline[0] == '/' || raw_cmdline[0] == '<') return {};
  size_t end = raw_cmdline.find('\0');
  std::string arg0 = (end == std::string::npos) ? raw_cmdline : raw_cmdline.substr(0, end);
  size_t sp = arg0.find_first_of(" \t\r\n");
  if (sp != std::string::npos) arg0.resize(sp);
  size_t col = arg0.find(':');
  std::string base = (col == std::string::npos) ? arg0 : arg0.substr(0, col);
  if (sanitize_app_cgroup_name(base).empty()) return {};
  if (base == "android" || base.rfind("com.android.", 0) == 0 ||
      base.rfind("org.saildroid.", 0) == 0 || base.rfind("com.google.android.gms", 0) == 0 ||
      base.rfind("com.google.android.webview", 0) == 0) {
    return {};
  }
  return base;
}

// Pure deterministic per-app background freeze eligibility predicate:
// - Never freezes during the 3.0s post-launch/switch transition window (`fg_age_ms < 3000`)
//   so Android `onPause` / `onStop` / `send-trim-memory` finish cleanly without Binder stalls.
// - Never freezes `fg_pkg` or any `TOP_APP` (`min_oom_score_adj < 100`) behind system_server.
// - Exempts user-whitelisted apps and perceptible background audio/navigation apps
//   (`(audio_active || nav_active) && min_oom_score_adj <= 200`, e.g. music player / GPS nav).
inline bool should_freeze_background_app(const std::string &pkg, int min_oom_score_adj,
                                         const BgFreezeSnapshot &snap) {
  if (!snap.enabled || pkg.empty()) return false;
  if (snap.fg_age_ms < 3000) return false;
  if (!snap.fg_pkg.empty() && pkg == snap.fg_pkg) return false;
  if (min_oom_score_adj < 100) return false;
  if (snap.candidate_bg_pkgs.count(pkg) == 0) return false;
  if (snap.exempt_pkgs.count(pkg) > 0) return false;
  if ((snap.audio_active || snap.nav_active) && min_oom_score_adj <= 200) return false;
  return true;
}

class ContainerMemoryController {
 public:
  using ExecFn = std::function<void(const std::vector<std::string> &)>;
  using OpenWinFn = std::function<int()>;
  using BgIdleCbFn = std::function<void(bool bg_idle)>;
  using BgFreezePolicyFn = std::function<BgFreezeSnapshot()>;

  std::filesystem::path config_path = "/home/art/data/settings/container-memory.json";
  std::filesystem::path cgroup_dir;
  std::atomic<bool> stop{false};
  std::atomic<bool> wake_active{false};
  std::atomic<bool> frozen{false};
  std::condition_variable loop_cv;
  std::thread gov_thread;
  std::mutex mu;
  MemoryPolicyConfig cfg;
  ContainerMemoryBudget last_budget;
  std::string last_applied_factor = "NORMAL";
  std::string cpu_qos_tier = "foreground";
  int64_t last_cur_mb = 0;
  int64_t last_swap_mb = 0;
  bool cgroup_ready = false;
  bool in_idle_mode = false;
  bool no_live_fg_clamp = false;
  bool bg_cpu_clamped = false;
  bool launch_boost_active = false;
  std::chrono::steady_clock::time_point launch_boost_until{};
  uint32_t last_thermal_level = 0;
  ExecFn guest_exec;
  OpenWinFn query_open_windows;
  OpenWinFn query_live_windows;
  BgIdleCbFn on_bg_idle_cb;
  BgFreezePolicyFn query_bg_freeze_policy;

  static std::string read_file_text(const std::filesystem::path &p) {
    std::ifstream in(p);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

  static int64_t read_bytes_mb(const std::filesystem::path &p) {
    std::ifstream in(p);
    if (!in) return 0;
    std::string s;
    in >> s;
    if (s == "max" || s.empty()) return -1;
    try {
      return std::stoll(s) / (1024LL * 1024LL);
    } catch (...) {
      return 0;
    }
  }

  static bool write_text(const std::filesystem::path &p, const std::string &v) {
    std::ofstream out(p, std::ios::trunc);
    if (!out) return false;
    out << v;
    out.flush();
    return static_cast<bool>(out);
  }

  bool start(const std::string &slot_id, pid_t init_pid, ExecFn exec_fn, OpenWinFn open_fn,
             OpenWinFn live_fn = nullptr, BgIdleCbFn bg_idle_cb = nullptr,
             BgFreezePolicyFn bg_freeze_fn = nullptr) {
    shutdown();
    stop.store(false);
    guest_exec = std::move(exec_fn);
    query_open_windows = std::move(open_fn);
    query_live_windows = std::move(live_fn);
    on_bg_idle_cb = std::move(bg_idle_cb);
    query_bg_freeze_policy = std::move(bg_freeze_fn);

    {
      std::lock_guard<std::mutex> lk(mu);
      cfg = load_memory_config(config_path);
      cgroup_dir = std::filesystem::path("/sys/fs/cgroup") / ("saildroid-slot-" + slot_id);
      std::error_code ec;
      std::filesystem::create_directories(cgroup_dir, ec);
      cgroup_ready = std::filesystem::is_regular_file(cgroup_dir / "memory.max", ec);
      if (cgroup_ready && init_pid > 1) {
        (void)write_text(cgroup_dir / "cgroup.procs", std::to_string(init_pid));
      }
      frozen.store(false);
      in_idle_mode = false;
      no_live_fg_clamp = false;
      bg_cpu_clamped = false;
      launch_boost_active = true;
      launch_boost_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
      last_thermal_level = 0;
      apply_cpu_qos_locked(false, 0);
      apply_step_locked(false, true);
    }

    gov_thread = std::thread([this]() { run_loop(); });
    return cgroup_ready;
  }

  void set_power_qos(bool is_frozen, bool bg_clamp, uint32_t thermal_level) {
    bool was_frozen = frozen.exchange(is_frozen);
    {
      std::lock_guard<std::mutex> lk(mu);
      bg_cpu_clamped = bg_clamp;
      last_thermal_level = thermal_level;
      if (!is_frozen) {
        apply_cpu_qos_locked(bg_clamp || in_idle_mode || no_live_fg_clamp, thermal_level);
      }
    }
    if (was_frozen != is_frozen) loop_cv.notify_all();
  }

  // Synchronous <0.2ms thaw of a frozen background app sub-cgroup before launch/stop/uninstall.
  void thaw_app(const std::string &pkg) {
    std::string sub = sanitize_app_cgroup_name(pkg);
    if (sub.empty()) return;
    std::lock_guard<std::mutex> lk(mu);
    if (!cgroup_ready || cgroup_dir.empty()) return;
    thaw_sub_cgroup_locked(cgroup_dir / sub);
  }

  void thaw_all_apps() {
    std::lock_guard<std::mutex> lk(mu);
    if (!cgroup_ready || cgroup_dir.empty()) return;
    thaw_all_sub_cgroups_locked();
  }

  void notify_active() {
    wake_active.store(true);
    BgIdleCbFn cb_copy;
    bool exited_bg = false;
    {
      std::lock_guard<std::mutex> lk(mu);
      exited_bg = no_live_fg_clamp || in_idle_mode;
      in_idle_mode = false;
      no_live_fg_clamp = false;
      bg_cpu_clamped = false;
      launch_boost_active = true;
      launch_boost_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
      apply_cpu_qos_locked(false, last_thermal_level);
      if (exited_bg) {
        apply_step_locked(false, true);
        cb_copy = on_bg_idle_cb;
      }
    }
    if (exited_bg && cb_copy) cb_copy(false);
    loop_cv.notify_all();
  }

  Json set_policy(const std::string &mode, int64_t limit_mb) {
    std::lock_guard<std::mutex> lk(mu);
    if (mode == "auto") {
      cfg.mode = "auto";
      cfg.limit_mb = 0;
    } else if (mode == "manual") {
      if (limit_mb < 512) {
        return Json{{"ok", false}, {"detail", "Manual memory limit must be >= 512 MB"}};
      }
      cfg.mode = "manual";
      cfg.limit_mb = limit_mb;
    } else {
      return Json{{"ok", false}, {"detail", "Unsupported memory mode: " + mode}};
    }
    (void)save_memory_config(cfg, config_path);
    apply_step_locked(in_idle_mode, true);
    return status_json_locked();
  }

  Json reclaim_now(int64_t target_mb = 0) {
    int64_t before_mb = 0;
    ExecFn exec_copy;
    std::filesystem::path cg;
    bool cg_ok = false;
    {
      std::lock_guard<std::mutex> lk(mu);
      cg = cgroup_dir;
      cg_ok = cgroup_ready;
      exec_copy = guest_exec;
      if (cg_ok) before_mb = read_bytes_mb(cg / "memory.current");
    }
    if (exec_copy) {
      exec_copy({"/system/bin/am", "kill-all"});
      exec_copy({"/system/bin/am", "memory-factor", "set", "LOW"});
    }
    int64_t req_mb = target_mb > 0 ? target_mb : std::clamp<int64_t>(before_mb / 3, 128, 512);
    bool kernel_reclaimed = false;
    if (cg_ok && req_mb > 0) {
      kernel_reclaimed =
          write_text(cg / "memory.reclaim", std::to_string(req_mb * 1024LL * 1024LL));
    }
    if (exec_copy) {
      exec_copy({"/system/bin/am", "memory-factor", "reset"});
    }
    std::lock_guard<std::mutex> lk(mu);
    int64_t after_mb = cg_ok ? read_bytes_mb(cg / "memory.current") : 0;
    last_cur_mb = after_mb;
    if (cg_ok) last_swap_mb = read_bytes_mb(cg / "memory.swap.current");
    Json st = status_json_locked();
    st["reclaimed_mb"] = std::max<int64_t>(0, before_mb - after_mb);
    st["before_mb"] = before_mb;
    st["after_mb"] = after_mb;
    st["kernel_reclaim_ok"] = kernel_reclaimed;
    return st;
  }

  Json status_json() {
    std::lock_guard<std::mutex> lk(mu);
    return status_json_locked();
  }

  void shutdown() {
    stop.store(true);
    loop_cv.notify_all();
    if (gov_thread.joinable()) gov_thread.join();
    std::lock_guard<std::mutex> lk(mu);
    if (!cgroup_dir.empty()) {
      thaw_all_sub_cgroups_locked();
      std::error_code ec;
      std::filesystem::remove(cgroup_dir, ec);
      cgroup_dir.clear();
    }
    cgroup_ready = false;
  }

  ~ContainerMemoryController() { shutdown(); }

 private:
  static std::vector<int> read_cgroup_pids(const std::filesystem::path &procs_file) {
    std::vector<int> out;
    std::ifstream in(procs_file);
    int p = 0;
    while (in >> p) {
      if (p > 1) out.push_back(p);
    }
    return out;
  }

  static bool read_proc_uid_and_oom(int pid, uint32_t &uid_out, int &oom_out) {
    uid_out = 0;
    oom_out = 0;
    std::ifstream st("/proc/" + std::to_string(pid) + "/status");
    if (!st) return false;
    std::string line;
    bool got_uid = false;
    while (std::getline(st, line)) {
      if (line.rfind("Uid:", 0) == 0) {
        std::istringstream iss(line.substr(4));
        if (iss >> uid_out) got_uid = true;
        break;
      }
    }
    if (!got_uid) return false;
    std::ifstream oom("/proc/" + std::to_string(pid) + "/oom_score_adj");
    if (!(oom >> oom_out)) oom_out = 0;
    return true;
  }

  void thaw_sub_cgroup_locked(const std::filesystem::path &sub_dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(sub_dir, ec)) return;
    (void)write_text(sub_dir / "cgroup.freeze", "0");
    for (int p : read_cgroup_pids(sub_dir / "cgroup.procs")) {
      (void)write_text(cgroup_dir / "cgroup.procs", std::to_string(p));
    }
    std::filesystem::remove(sub_dir, ec);
  }

  void thaw_all_sub_cgroups_locked() {
    std::error_code ec;
    if (cgroup_dir.empty() || !std::filesystem::is_directory(cgroup_dir, ec)) return;
    std::vector<std::filesystem::path> subs;
    for (const auto &ent : std::filesystem::directory_iterator(cgroup_dir, ec)) {
      if (ent.is_directory(ec) && ent.path().filename().string().rfind("app-", 0) == 0) {
        subs.push_back(ent.path());
      }
    }
    for (const auto &sd : subs) thaw_sub_cgroup_locked(sd);
  }

  std::vector<std::string> list_frozen_bg_apps_locked() const {
    std::vector<std::string> out;
    std::error_code ec;
    if (!cgroup_ready || cgroup_dir.empty() || !std::filesystem::is_directory(cgroup_dir, ec)) {
      return out;
    }
    for (const auto &ent : std::filesystem::directory_iterator(cgroup_dir, ec)) {
      if (!ent.is_directory(ec)) continue;
      std::string fn = ent.path().filename().string();
      if (fn.rfind("app-", 0) != 0 || fn.size() <= 4) continue;
      std::ifstream fz(ent.path() / "cgroup.freeze");
      int v = 0;
      if ((fz >> v) && v == 1 && !read_cgroup_pids(ent.path() / "cgroup.procs").empty()) {
        out.push_back(fn.substr(4));
      }
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  void reconcile_app_freezes_locked(const BgFreezeSnapshot &snap) {
    std::error_code ec;
    if (!cgroup_ready || cgroup_dir.empty() || !std::filesystem::is_directory(cgroup_dir, ec)) {
      return;
    }
    if (!snap.enabled) {
      thaw_all_sub_cgroups_locked();
      return;
    }

    struct PkgProcGroup {
      std::vector<int> root_pids;
      int min_oom = 1000;
      bool has_any = false;
    };
    std::map<std::string, PkgProcGroup> by_pkg;

    auto scan_pid = [&](int pid, bool in_root) {
      uint32_t uid = 0;
      int oom = 0;
      if (!read_proc_uid_and_oom(pid, uid, oom) || uid < 10000u) return;
      std::string cmd = read_file_text("/proc/" + std::to_string(pid) + "/cmdline");
      std::string pkg = extract_android_base_pkg_from_cmdline(cmd);
      if (pkg.empty()) return;
      auto &g = by_pkg[pkg];
      g.has_any = true;
      g.min_oom = std::min(g.min_oom, oom);
      if (in_root) g.root_pids.push_back(pid);
    };

    // 1. Inspect existing app-* sub-cgroups: prune dead ones & thaw any no longer eligible
    std::vector<std::pair<std::string, std::filesystem::path>> existing_subs;
    for (const auto &ent : std::filesystem::directory_iterator(cgroup_dir, ec)) {
      if (!ent.is_directory(ec)) continue;
      std::string fn = ent.path().filename().string();
      if (fn.rfind("app-", 0) == 0 && fn.size() > 4) {
        existing_subs.push_back({fn.substr(4), ent.path()});
      }
    }
    for (const auto &[pkg, sdir] : existing_subs) {
      auto pids = read_cgroup_pids(sdir / "cgroup.procs");
      if (pids.empty()) {
        (void)write_text(sdir / "cgroup.freeze", "0");
        std::filesystem::remove(sdir, ec);
        continue;
      }
      for (int p : pids) scan_pid(p, false);
    }

    // 2. Scan main container cgroup.procs for un-frozen background user app processes
    if (!snap.candidate_bg_pkgs.empty() && snap.fg_age_ms >= 3000) {
      for (int p : read_cgroup_pids(cgroup_dir / "cgroup.procs")) {
        scan_pid(p, true);
      }
    }

    // 3. Thaw ineligible existing sub-cgroups immediately
    for (const auto &[pkg, sdir] : existing_subs) {
      int min_oom = by_pkg.count(pkg) ? by_pkg[pkg].min_oom : 700;
      // Keep already-frozen background candidates frozen even across subsequent app switches
      // (`fg_age_ms < 3000`) UNLESS `pkg` itself became foreground/exempt/audio-perceptible!
      BgFreezeSnapshot keep_snap = snap;
      keep_snap.fg_age_ms = std::max<int64_t>(keep_snap.fg_age_ms, 3000);
      if (!should_freeze_background_app(pkg, min_oom, keep_snap)) {
        thaw_sub_cgroup_locked(sdir);
      }
    }

    // 4. Move newly eligible parked background app PIDs into app-<pkg> and set cgroup.freeze=1
    if (snap.fg_age_ms < 3000) return;
    for (const auto &[pkg, g] : by_pkg) {
      if (!g.has_any || g.root_pids.empty()) continue;
      if (!should_freeze_background_app(pkg, g.min_oom, snap)) continue;
      std::string sub_name = sanitize_app_cgroup_name(pkg);
      if (sub_name.empty()) continue;
      std::filesystem::path sdir = cgroup_dir / sub_name;
      std::filesystem::create_directories(sdir, ec);
      if (!std::filesystem::is_regular_file(sdir / "cgroup.freeze", ec)) continue;
      for (int p : g.root_pids) {
        (void)write_text(sdir / "cgroup.procs", std::to_string(p));
      }
      (void)write_text(sdir / "cgroup.freeze", "1");
    }
  }

  void apply_cpu_qos_locked(bool clamp_bg, uint32_t thermal_level) {
    if (!cgroup_ready) return;
    if (launch_boost_active && std::chrono::steady_clock::now() >= launch_boost_until) {
      launch_boost_active = false;
    }
    const SdCpuTopology &topo = sd_sched_cached_topology();
    CpuQosPlan plan = compute_cpu_qos_plan(topo, clamp_bg, thermal_level, launch_boost_active);
    cpu_qos_tier = plan.tier;
    if (!plan.cpuset.empty()) (void)write_text(cgroup_dir / "cpuset.cpus", plan.cpuset);
    (void)write_text(cgroup_dir / "cpu.max", plan.cpu_max);
    (void)write_text(cgroup_dir / "cpu.uclamp.max", plan.uclamp_max_pct);
  }

  Json status_json_locked() {
    SdMemInfo host = sd_read_meminfo();
    MemoryPsiStats psi{};
    MemoryStatBreakdown mstat{};
    int64_t cpu_usec = 0;
    std::string cpuset_eff;
    std::string uclamp_eff;
    std::string cpu_max_eff;
    auto trim_tail = [](std::string &s) {
      while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
        s.pop_back();
      }
    };
    if (cgroup_ready) {
      last_cur_mb = read_bytes_mb(cgroup_dir / "memory.current");
      last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
      mstat = parse_memory_stat(read_file_text(cgroup_dir / "memory.stat"));
      psi = parse_memory_pressure(read_file_text(cgroup_dir / "memory.pressure"));
      cpu_usec = parse_cpu_stat_usage_usec(read_file_text(cgroup_dir / "cpu.stat"));
      cpuset_eff = read_file_text(cgroup_dir / "cpuset.cpus.effective");
      uclamp_eff = read_file_text(cgroup_dir / "cpu.uclamp.max");
      cpu_max_eff = read_file_text(cgroup_dir / "cpu.max");
      trim_tail(cpuset_eff);
      trim_tail(uclamp_eff);
      trim_tail(cpu_max_eff);
    }
    const SdCpuTopology &topo = sd_sched_cached_topology();
    int64_t live_high = cgroup_ready ? read_bytes_mb(cgroup_dir / "memory.high") : last_budget.high_mb;
    int64_t live_max = cgroup_ready ? read_bytes_mb(cgroup_dir / "memory.max") : last_budget.max_mb;
    return Json{
        {"ok", true},
        {"cgroup_active", cgroup_ready},
        {"mode", cfg.mode},
        {"limit_mb", cfg.limit_mb},
        {"current_mb", last_cur_mb},
        {"anon_mb", mstat.anon_mb},
        {"file_mb", mstat.file_mb},
        {"kernel_mb", mstat.kernel_mb},
        {"shmem_mb", mstat.shmem_mb},
        {"working_set_mb", mstat.working_set_mb()},
        {"swap_mb", last_swap_mb},
        {"high_mb", live_high},
        {"max_mb", live_max},
        {"idle_mode", in_idle_mode},
        {"no_live_fg_clamp", no_live_fg_clamp},
        {"frozen", frozen.load()},
        {"memory_factor", last_applied_factor},
        {"psi_some_avg10", psi.some_avg10},
        {"psi_full_avg10", psi.full_avg10},
        {"cpu_usage_ms", cpu_usec / 1000LL},
        {"cpu_qos_tier", cpu_qos_tier},
        {"cpuset_effective", cpuset_eff},
        {"uclamp_max_effective", uclamp_eff},
        {"cpu_max_effective", cpu_max_eff},
        {"cpu_bg_mask", sd_sched_format_cpu_list(topo.bg_mask)},
        {"frozen_bg_apps", list_frozen_bg_apps_locked()},
        {"host_total_mb", host.ram_total_mb},
        {"host_avail_mb", host.ram_avail_mb},
        {"host_swap_free_mb", host.swap_free_mb},
    };
  }

  void apply_step_locked(bool is_idle, bool allow_reclaim) {
    SdMemInfo host = sd_read_meminfo();
    if (cgroup_ready) {
      last_cur_mb = read_bytes_mb(cgroup_dir / "memory.current");
      last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
    }
    ContainerMemoryBudget b = compute_container_budget(host, last_cur_mb, is_idle, cfg);
    last_budget = b;
    if (cgroup_ready) {
      (void)write_text(cgroup_dir / "memory.high", std::to_string(b.high_mb * 1024LL * 1024LL));
      (void)write_text(cgroup_dir / "memory.max", std::to_string(b.max_mb * 1024LL * 1024LL));
      if (allow_reclaim && b.reclaim_mb > 0) {
        (void)write_text(cgroup_dir / "memory.reclaim",
                         std::to_string(b.reclaim_mb * 1024LL * 1024LL));
      }
    }
  }

  void run_loop() {
    int idle_ticks = 0;
    int no_live_ticks = 0;
    int reclaim_cooldown = 0;
    auto started_at = std::chrono::steady_clock::now();
    while (!stop.load()) {
      {
        std::unique_lock<std::mutex> lk(mu);
        if (frozen.load()) {
          // True zero-wakeup standby while container is kernel-frozen!
          loop_cv.wait(lk, [this]() { return stop.load() || !frozen.load(); });
          if (stop.load()) break;
          continue;
        }
        loop_cv.wait_for(lk, std::chrono::seconds(3), [this]() {
          return stop.load() || wake_active.load() || frozen.load();
        });
      }
      if (stop.load()) break;
      if (frozen.load()) continue;
      if (wake_active.exchange(false)) {
        idle_ticks = 0;
        no_live_ticks = 0;
      }

      auto uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - started_at)
                            .count();
      int open_w = query_open_windows ? query_open_windows() : 1;
      int live_w = query_live_windows ? query_live_windows() : open_w;
      int idle_sec_cfg = 20;
      {
        std::lock_guard<std::mutex> lk(mu);
        idle_sec_cfg = cfg.idle_reclaim_sec;
      }
      if (open_w == 0 && uptime_sec >= 45) {
        idle_ticks += 3;
      } else {
        idle_ticks = 0;
      }
      if (live_w == 0 && uptime_sec >= 25) {
        no_live_ticks += 3;
      } else {
        no_live_ticks = 0;
      }
      bool now_idle = (open_w == 0 && idle_ticks >= idle_sec_cfg);
      bool now_no_live_fg = (live_w == 0 && no_live_ticks >= 3);
      if (reclaim_cooldown > 0) reclaim_cooldown -= 3;

      BgFreezeSnapshot fz_snap;
      bool has_fz_policy = false;
      if (query_bg_freeze_policy) {
        fz_snap = query_bg_freeze_policy();
        has_fz_policy = true;
      }

      std::string want_factor;
      bool want_kill_cached = false;
      bool notify_bg_changed = false;
      bool bg_idle_state = false;
      ExecFn exec_copy;
      BgIdleCbFn bg_cb_copy;
      {
        std::lock_guard<std::mutex> lk(mu);
        bool was_idle = in_idle_mode;
        bool was_no_live = no_live_fg_clamp;
        bool boost_expired =
            launch_boost_active && (std::chrono::steady_clock::now() >= launch_boost_until);
        in_idle_mode = now_idle;
        no_live_fg_clamp = now_no_live_fg;
        if (was_idle != now_idle || was_no_live != now_no_live_fg || boost_expired) {
          apply_cpu_qos_locked(now_idle || now_no_live_fg || bg_cpu_clamped, last_thermal_level);
          notify_bg_changed = (was_no_live != now_no_live_fg);
          bg_idle_state = now_no_live_fg;
          bg_cb_copy = on_bg_idle_cb;
        }
        if (has_fz_policy) {
          reconcile_app_freezes_locked(fz_snap);
        }
        bool do_reclaim = (reclaim_cooldown <= 0);
        apply_step_locked(now_idle, do_reclaim);
        if (last_budget.android_factor != last_applied_factor) {
          want_factor = last_budget.android_factor;
          last_applied_factor = want_factor;
        }
        // Run `am kill-all` (reaps empty cached CEM processes only; never kills active
        // foreground apps) on idle entry, high swap buildup, or budget pressure,
        // rate-limited by reclaim_cooldown to avoid tight fork loops.
        bool high_swap_sweep = (!now_idle && do_reclaim && last_swap_mb >= 256);
        bool trigger_kill = (last_budget.kill_cached &&
                             ((now_idle && !was_idle) ||
                              (do_reclaim && (last_budget.reclaim_mb > 0 || !now_idle)))) ||
                            high_swap_sweep;
        if (trigger_kill || (do_reclaim && last_budget.reclaim_mb > 0)) {
          reclaim_cooldown = now_idle ? 60 : (last_budget.reclaim_mb > 0 ? 15 : 45);
        }
        want_kill_cached = trigger_kill;
        exec_copy = guest_exec;
      }
      if (notify_bg_changed && bg_cb_copy) {
        bg_cb_copy(bg_idle_state);
      }
      if (exec_copy) {
        if (!want_factor.empty()) {
          if (want_factor == "NORMAL") {
            exec_copy({"/system/bin/am", "memory-factor", "reset"});
          } else {
            exec_copy({"/system/bin/am", "memory-factor", "set", want_factor});
          }
        }
        if (want_kill_cached) {
          exec_copy({"/system/bin/am", "kill-all"});
        }
      }
    }
  }
};

}  // namespace saildroid::cmem
