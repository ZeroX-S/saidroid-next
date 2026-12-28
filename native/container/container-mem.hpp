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
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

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

class ContainerMemoryController {
 public:
  using ExecFn = std::function<void(const std::vector<std::string> &)>;
  using OpenWinFn = std::function<int()>;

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
  bool bg_cpu_clamped = false;
  uint32_t last_thermal_level = 0;
  ExecFn guest_exec;
  OpenWinFn query_open_windows;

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

  bool start(const std::string &slot_id, pid_t init_pid, ExecFn exec_fn, OpenWinFn open_fn) {
    shutdown();
    stop.store(false);
    guest_exec = std::move(exec_fn);
    query_open_windows = std::move(open_fn);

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
      bg_cpu_clamped = false;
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
        apply_cpu_qos_locked(bg_clamp || in_idle_mode, thermal_level);
      }
    }
    if (was_frozen != is_frozen) loop_cv.notify_all();
  }

  void notify_active() {
    wake_active.store(true);
    {
      std::lock_guard<std::mutex> lk(mu);
      if (in_idle_mode || bg_cpu_clamped) {
        in_idle_mode = false;
        bg_cpu_clamped = false;
        apply_cpu_qos_locked(false, last_thermal_level);
        apply_step_locked(false, true);
      }
    }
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
      std::error_code ec;
      std::filesystem::remove(cgroup_dir, ec);
      cgroup_dir.clear();
    }
    cgroup_ready = false;
  }

  ~ContainerMemoryController() { shutdown(); }

 private:
  void apply_cpu_qos_locked(bool clamp_bg, uint32_t thermal_level) {
    if (!cgroup_ready) return;
    const SdCpuTopology &topo = sd_sched_cached_topology();
    std::string cpus_str;
    std::string cpu_max_str = "max 100000";
    std::string uclamp_max = "max";
    if (clamp_bg) {
      cpu_qos_tier = "background";
      cpus_str = sd_sched_format_cpu_list(topo.bg_mask);
      cpu_max_str = "150000 100000";  // cap background/exempt-doze at 1.5 cores
      uclamp_max = "512";
    } else if (thermal_level >= 3) {
      cpu_qos_tier = "thermal_throttled";
      cpus_str = sd_sched_format_cpu_list(topo.all_online);
      cpu_max_str = "max 100000";
      uclamp_max = (thermal_level >= 4) ? "550" : "720";
    } else {
      cpu_qos_tier = "foreground";
      cpus_str = sd_sched_format_cpu_list(topo.all_online);
      cpu_max_str = "max 100000";
      uclamp_max = "max";
    }
    if (!cpus_str.empty()) (void)write_text(cgroup_dir / "cpuset.cpus", cpus_str);
    (void)write_text(cgroup_dir / "cpu.max", cpu_max_str);
    (void)write_text(cgroup_dir / "cpu.uclamp.max", uclamp_max);
  }

  Json status_json_locked() {
    SdMemInfo host = sd_read_meminfo();
    MemoryPsiStats psi{};
    MemoryStatBreakdown mstat{};
    int64_t cpu_usec = 0;
    std::string cpuset_eff;
    if (cgroup_ready) {
      last_cur_mb = read_bytes_mb(cgroup_dir / "memory.current");
      last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
      mstat = parse_memory_stat(read_file_text(cgroup_dir / "memory.stat"));
      psi = parse_memory_pressure(read_file_text(cgroup_dir / "memory.pressure"));
      cpu_usec = parse_cpu_stat_usage_usec(read_file_text(cgroup_dir / "cpu.stat"));
      cpuset_eff = read_file_text(cgroup_dir / "cpuset.cpus.effective");
      while (!cpuset_eff.empty() &&
             (cpuset_eff.back() == '\n' || cpuset_eff.back() == '\r' || cpuset_eff.back() == ' ')) {
        cpuset_eff.pop_back();
      }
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
        {"frozen", frozen.load()},
        {"memory_factor", last_applied_factor},
        {"psi_some_avg10", psi.some_avg10},
        {"psi_full_avg10", psi.full_avg10},
        {"cpu_usage_ms", cpu_usec / 1000LL},
        {"cpu_qos_tier", cpu_qos_tier},
        {"cpuset_effective", cpuset_eff},
        {"cpu_bg_mask", sd_sched_format_cpu_list(topo.bg_mask)},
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
      if (wake_active.exchange(false)) idle_ticks = 0;

      auto uptime_sec = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - started_at)
                            .count();
      int open_w = query_open_windows ? query_open_windows() : 1;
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
      bool now_idle = (open_w == 0 && idle_ticks >= idle_sec_cfg);
      if (reclaim_cooldown > 0) reclaim_cooldown -= 3;

      std::string want_factor;
      bool want_kill_cached = false;
      ExecFn exec_copy;
      {
        std::lock_guard<std::mutex> lk(mu);
        bool was_idle = in_idle_mode;
        in_idle_mode = now_idle;
        if (was_idle != now_idle) {
          apply_cpu_qos_locked(now_idle || bg_cpu_clamped, last_thermal_level);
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
