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
#include <poll.h>
#include <sched.h>
#include <set>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/eventfd.h>
#include <sys/inotify.h>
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
    p.start_mb = 16;
    p.growth_limit_mb = 384;
    p.heap_size_mb = 512;
    p.min_free_mb = 8;
    p.max_free_mb = 32;
  } else if (eff >= 6144) {
    p.start_mb = 12;
    p.growth_limit_mb = 256;
    p.heap_size_mb = 512;
    p.min_free_mb = 6;
    p.max_free_mb = 24;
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
                                                      const MemoryPolicyConfig &cfg,
                                                      int64_t working_set_mb = -1) {
  ContainerMemoryBudget b;
  const int64_t eff_ws_mb = (working_set_mb >= 0) ? working_set_mb : container_cur_mb;
  SdHostMemoryThresholds th = sd_compute_host_memory_thresholds(host);
  int64_t ram = std::max<int64_t>(1024, th.ram_total_mb);
  int64_t max_allowed = std::max<int64_t>(768, ram - std::max<int64_t>(256, th.tombstone_floor_mb));

  if (cfg.mode == "manual" && cfg.limit_mb >= 512) {
    b.max_mb = std::clamp<int64_t>(cfg.limit_mb, 512, max_allowed);
    b.high_mb = std::max<int64_t>(384, std::min<int64_t>(b.max_mb - 64, (b.max_mb * 92) / 100));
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
      if (eff_ws_mb >= cem_sweep_mb) {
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
  // Linux cgroup v2 `cpu.uclamp.max` / `cpu.uclamp.min` accept "max" or percentage 0.00..100.00.
  std::string uclamp_max_pct = "max";
  std::string uclamp_min_pct = "0";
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
  // Asymmetric ARMv9 ISA safety (e.g. little Cortex-A510 cores are 64-bit-only while mid
  // Cortex-A710 cores expose `/sys/devices/system/cpu/aarch32_el0`): NEVER produce a container
  // `cpuset.cpus` mask with zero AArch32-capable cores when `topo.aarch32_el0` is non-empty,
  // otherwise any 32-bit guest binary (`mediaserver`, `zygote32`, 32-bit apps) loses all legal
  // CPUs and triggers a SIGILL -> `crash_dump32` cascade. Include the single lowest-capacity
  // online `aarch32_el0` CPU while keeping `cpu.max` + `cpu.uclamp.max` tightly capped.
  auto ensure_aarch32_compat = [&](cpu_set_t mask) -> cpu_set_t {
    if (CPU_COUNT(&topo.aarch32_el0) == 0 || CPU_COUNT(&mask) == 0) return mask;
    cpu_set_t inter{};
    CPU_ZERO(&inter);
    CPU_AND(&inter, &mask, &topo.aarch32_el0);
    if (CPU_COUNT(&inter) > 0) return mask;
    int best_cpu = -1;
    double best_cap = 1e300;
    for (const auto &ci : topo.cpus) {
      if (ci.cpu >= 0 && ci.cpu < CPU_SETSIZE && CPU_ISSET(ci.cpu, &topo.aarch32_el0)) {
        if (best_cpu < 0 || ci.capacity < best_cap) {
          best_cpu = ci.cpu;
          best_cap = ci.capacity;
        }
      }
    }
    if (best_cpu < 0) {
      for (int c = 0; c < CPU_SETSIZE; ++c) {
        if (CPU_ISSET(c, &topo.aarch32_el0)) {
          best_cpu = c;
          break;
        }
      }
    }
    if (best_cpu >= 0) CPU_SET(best_cpu, &mask);
    return mask;
  };
  const cpu_set_t no_prime = ensure_aarch32_compat(asym ? cool_fg : topo.all_online);
  // Prefer pure efficiency little cores (`topo.little`) for background/critical clamp so
  // minimized Switcher/screen-off workloads never wake high-wattage mid/prime clusters, plus
  // 1 lowest-capacity AArch32 core on asymmetric-ISA SoCs.
  const cpu_set_t raw_eff =
      (!topo.uniform && CPU_COUNT(&topo.little) > 0)
          ? topo.little
          : ((CPU_COUNT(&topo.bg_mask) > 0) ? topo.bg_mask : topo.all_online);
  const cpu_set_t eff_set = ensure_aarch32_compat(raw_eff);

  if (clamp_bg) {
    plan.tier = "background";
    plan.cpuset = sd_sched_format_cpu_list(eff_set);
    plan.cpu_max = "200000 100000";  // 2.0 efficiency cores max so system_server onStop never stalls
    plan.uclamp_max_pct = "50";
    return plan;
  }
  if (thermal_level >= 4) {
    plan.tier = "thermal_critical";
    plan.cpuset = sd_sched_format_cpu_list(eff_set);
    plan.cpu_max = "180000 100000";
    plan.uclamp_max_pct = "38";
  } else if (thermal_level == 3) {
    plan.tier = "thermal_severe";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "300000 100000";
    plan.uclamp_max_pct = "48";
  } else if (thermal_level == 2) {
    plan.tier = "thermal_moderate";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "450000 100000";
    plan.uclamp_max_pct = "60";
  } else if (launch_boost) {
    plan.tier = "foreground_boost";
    plan.cpuset = sd_sched_format_cpu_list(topo.all_online);
    plan.cpu_max = "max 100000";
    plan.uclamp_max_pct = "max";
    plan.uclamp_min_pct = "55";
  } else if (thermal_level == 1) {
    plan.tier = "thermal_light";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "max 100000";
    plan.uclamp_max_pct = "82";
  } else {
    plan.tier = "foreground";
    plan.cpuset = sd_sched_format_cpu_list(no_prime);
    plan.cpu_max = "max 100000";
    plan.uclamp_max_pct = "max";
  }
  return plan;
}

// ---------------- Host-Driven Per-App Sub-Cgroup Background Freezer ----------------

struct BgFreezeSnapshot {
  bool enabled = true;
  bool freeze_untracked_orphans = false;
  bool reap_untracked_orphans = false;
  std::string fg_pkg;
  int64_t fg_age_ms = 0;
  bool audio_active = false;
  bool nav_active = false;
  std::set<std::string> candidate_bg_pkgs;
  std::set<std::string> evictable_card_pkgs;
  std::set<std::string> exempt_pkgs;
};

inline bool is_system_exempt_android_pkg(const std::string &base) {
  return base == "android" || base.rfind("com.android.", 0) == 0 ||
         base.rfind("android.process.", 0) == 0 || base.rfind("android.ext.", 0) == 0 ||
         base.rfind("org.saildroid.", 0) == 0 || base.rfind("com.google.android.gms", 0) == 0 ||
         base.rfind("com.google.android.webview", 0) == 0;
}

struct PackagesListCatalog {
  std::map<uint32_t, std::string> user_uid_to_pkg;
  std::set<uint32_t> system_uids;
};

// Parse AOSP `/data/system/packages.list` (`<pkg> <uid> <dbg> <dataDir> [<seinfo> ... <origin>]`):
// Classifies `@system` partition packages and privileged/platform/media/network_stack SELinux
// domains into `system_uids` so core providers (such as `MediaProvider` `android.process.media`,
// `ContactsProvider` `android.process.acore`, and ROM platform services) are never frozen or
// reaped as 3rd-party orphans, with zero ROM/app hardcoding.
inline PackagesListCatalog parse_packages_list_catalog(const std::string &raw) {
  PackagesListCatalog cat;
  std::istringstream iss(raw);
  std::string line;
  while (std::getline(iss, line)) {
    std::istringstream ls(line);
    std::vector<std::string> toks;
    std::string t;
    while (ls >> t) toks.push_back(std::move(t));
    if (toks.size() < 2) continue;
    const std::string &pkg = toks[0];
    uint32_t uid = 0;
    try {
      unsigned long v = std::stoul(toks[1]);
      if (v > 0xffffffffUL) continue;
      uid = static_cast<uint32_t>(v);
    } catch (...) {
      continue;
    }
    if (uid < 10000u || uid > 19999u) continue;
    const std::string &seinfo = (toks.size() >= 5) ? toks[4] : std::string();
    const std::string &last_tok = toks.back();
    bool is_sys = is_system_exempt_android_pkg(pkg) || (last_tok == "@system") ||
                  (seinfo.find(":privapp:") != std::string::npos) ||
                  (seinfo.rfind("platform:", 0) == 0) || (seinfo.rfind("media:", 0) == 0) ||
                  (seinfo.rfind("network_stack:", 0) == 0) ||
                  (seinfo.rfind("sdk_sandbox:", 0) == 0);
    if (is_sys) {
      cat.system_uids.insert(uid);
      cat.user_uid_to_pkg.erase(uid);
    } else if (cat.system_uids.count(uid) == 0) {
      cat.user_uid_to_pkg[uid] = pkg;
    }
  }
  return cat;
}

inline std::map<uint32_t, std::string> parse_packages_list_uid_map(const std::string &raw) {
  return parse_packages_list_catalog(raw).user_uid_to_pkg;
}

// Dynamic RAM-proportional hot-frozen retention pool:
// Frozen apps inside `app-<pkg>/cgroup.freeze=1` consume 0.00% CPU and 0 kernel timer wakeups,
// and resume instantaneously (<80ms) without Zygote cold restart. Scale hot-frozen capacity
// directly from host RAM (~1 frozen app per 480 MB host RAM, e.g. 23 on 11.2 GB RAM) while
// relying on real memory/ZRAM/PSI watermarks (`plan_lru_cold_evictions`) to evict oldest
// state-saved apps immediately whenever actual memory pressure rises.
inline int compute_max_hot_frozen_apps(int64_t host_ram_total_mb) {
  return std::clamp<int>(static_cast<int>(std::max<int64_t>(1024, host_ram_total_mb) / 480), 4, 32);
}

struct LruEvictCandidate {
  std::string pkg;
  uint64_t last_active_ms = 0;
  int64_t approx_rss_mb = 128;
};

// Pure deterministic 4-tier LRU cold-eviction planner:
// Selects the oldest hot-frozen Switcher background apps to cold-evict (freeing 100% of
// their RAM + ZRAM + KGSL GPU DMA-BUFs via `make-uid-idle` + `SIGKILL` while preserving
// their Switcher Cover cards and Android ActivityTaskManager savedInstanceState) when:
//   - alive Switcher background app count exceeds `max_hot_apps`, OR
//   - container memory exceeds `soft_evict_mb` (78% of `high_mb`), OR
//   - container swap exceeds 640 MB or host available RAM dips near `trim_floor_mb`.
inline std::vector<std::string> plan_lru_cold_evictions(
    const std::vector<LruEvictCandidate> &alive_bg_candidates, int max_hot_apps,
    int64_t container_cur_mb, int64_t budget_high_mb, int64_t container_swap_mb,
    int64_t host_avail_mb, int64_t host_trim_floor_mb, bool prelaunch_headroom = false) {
  std::vector<std::string> victims;
  if (alive_bg_candidates.empty()) return victims;

  std::vector<LruEvictCandidate> sorted = alive_bg_candidates;
  std::sort(sorted.begin(), sorted.end(), [](const LruEvictCandidate &a, const LruEvictCandidate &b) {
    if (a.last_active_ms != b.last_active_ms) return a.last_active_ms < b.last_active_ms;
    return a.pkg < b.pkg;
  });

  int eff_max_hot = std::max(1, prelaunch_headroom ? (max_hot_apps - 1) : max_hot_apps);
  int64_t soft_mb = std::max<int64_t>(768, (budget_high_mb * (prelaunch_headroom ? 72 : 78)) / 100);
  int64_t hard_mb = std::max<int64_t>(896, (budget_high_mb * 88) / 100);
  int min_hot_floor =
      (container_cur_mb > hard_mb && (prelaunch_headroom || budget_high_mb <= 3200))
          ? 0
          : ((container_cur_mb > hard_mb || host_avail_mb < host_trim_floor_mb + 192) ? 1 : 2);

  int remaining = static_cast<int>(sorted.size());
  int64_t est_cur_mb = container_cur_mb;
  int64_t est_avail_mb = host_avail_mb;
  int64_t est_swap_mb = container_swap_mb;

  for (const auto &c : sorted) {
    bool over_count = (remaining > eff_max_hot);
    bool over_mem = (est_cur_mb > soft_mb) || (est_swap_mb > 640) ||
                    (est_avail_mb < host_trim_floor_mb + (prelaunch_headroom ? 512 : 350));
    if (!over_count && !over_mem) break;
    if (!over_count && remaining <= min_hot_floor) break;

    victims.push_back(c.pkg);
    --remaining;
    int64_t freed = std::max<int64_t>(96, c.approx_rss_mb);
    est_cur_mb = std::max<int64_t>(0, est_cur_mb - freed);
    est_avail_mb += freed;
    est_swap_mb = std::max<int64_t>(0, est_swap_mb - freed / 3);
  }
  return victims;
}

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
  if (is_system_exempt_android_pkg(base)) {
    return {};
  }
  return base;
}

// Pure deterministic per-app background freeze eligibility predicate:
// - Never freezes `fg_pkg` or any `TOP_APP` (`min_oom_score_adj < 100`) behind system_server.
// - Never freezes a tracked Switcher app mid-`onPause`/`onStop` before `ActivityClient.activityStopped`
//   has completed in `system_server` (`stop_settled` via `wm_on_stop_called` + Binder settle or
//   `min_oom_score_adj >= 700` after 3s grace, or fallback 12s after Android's 10s `STOP_TIMEOUT`).
// - Exempts user-whitelisted apps and perceptible background audio/navigation apps.
inline bool should_freeze_background_app(const std::string &pkg, int min_oom_score_adj,
                                         const BgFreezeSnapshot &snap,
                                         bool stop_settled = false,
                                         uint64_t bg_idle_age_ms = 30000ULL) {
  if (!snap.enabled || pkg.empty()) return false;
  if (!snap.fg_pkg.empty() && pkg == snap.fg_pkg) return false;
  if (min_oom_score_adj < 100) return false;
  const bool is_tracked_card = (snap.candidate_bg_pkgs.count(pkg) > 0);
  if (!snap.freeze_untracked_orphans && !is_tracked_card) return false;
  if (snap.exempt_pkgs.count(pkg) > 0) return false;
  if ((snap.audio_active || snap.nav_active) && min_oom_score_adj <= 200) return false;
  if (is_tracked_card) {
    if (!stop_settled) {
      if (!snap.fg_pkg.empty() && snap.fg_age_ms < 3000) return false;
      if (bg_idle_age_ms < 3000) return false;
      if (min_oom_score_adj < 700 && bg_idle_age_ms < 12000) return false;
    }
  } else {
    if (!snap.fg_pkg.empty() && snap.fg_age_ms < 3000) return false;
  }
  return true;
}

class ContainerMemoryController {
 public:
  using ExecFn = std::function<void(const std::vector<std::string> &)>;
  using OpenWinFn = std::function<int()>;
  using BgIdleCbFn = std::function<void(bool bg_idle)>;
  using BgFreezePolicyFn = std::function<BgFreezeSnapshot()>;
  using EvictPkgFn = std::function<void(const std::string &pkg)>;

  std::filesystem::path config_path = "/home/art/data/settings/container-memory.json";
  std::filesystem::path cgroup_dir;
  std::filesystem::path slot_data_dir;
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
  EvictPkgFn on_evict_pkg;

  static uint64_t steady_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }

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
             BgFreezePolicyFn bg_freeze_fn = nullptr,
             const std::filesystem::path &data_dir_path = {}, EvictPkgFn evict_fn = nullptr) {
    shutdown();
    stop.store(false);
    guest_exec = std::move(exec_fn);
    query_open_windows = std::move(open_fn);
    query_live_windows = std::move(live_fn);
    on_bg_idle_cb = std::move(bg_idle_cb);
    query_bg_freeze_policy = std::move(bg_freeze_fn);
    on_evict_pkg = std::move(evict_fn);

    {
      std::lock_guard<std::mutex> lk(mu);
      cfg = load_memory_config(config_path);
      slot_data_dir = data_dir_path;
      uid_to_pkg_.clear();
      system_uids_.clear();
      pkgs_list_mtime_ = std::filesystem::file_time_type::min();
      last_active_ms_.clear();
      bg_entered_ms_.clear();
      state_saved_pkgs_.clear();
      state_saved_at_ms_.clear();
      orphan_ticks_.clear();
      cold_evicted_pkgs_.clear();
      cold_evict_count_ = 0;
      oom_kill_event_count_ = 0;
      orphan_reap_count_ = 0;
      cgroup_dir = std::filesystem::path("/sys/fs/cgroup") / ("saildroid-slot-" + slot_id);
      std::error_code ec;
      std::filesystem::create_directories(cgroup_dir, ec);
      cgroup_ready = std::filesystem::is_regular_file(cgroup_dir / "memory.max", ec);
      if (cgroup_ready && init_pid > 1) {
        (void)write_text(cgroup_dir / "cgroup.procs", std::to_string(init_pid));
      }
      open_kernel_pressure_fds_locked();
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
    if (was_frozen != is_frozen) {
      signal_wake_efd();
      loop_cv.notify_all();
    }
  }

  // Record MRU activity timestamp for `pkg` and clear its cold-evicted / stopped markers.
  void touch_app_activity(const std::string &pkg) {
    if (pkg.empty()) return;
    std::lock_guard<std::mutex> lk(mu);
    last_active_ms_[pkg] = steady_ms();
    bg_entered_ms_.erase(pkg);
    state_saved_pkgs_.erase(pkg);
    state_saved_at_ms_.erase(pkg);
    cold_evicted_pkgs_.erase(pkg);
    orphan_ticks_.erase(pkg);
  }

  // Event-driven notification from guest EventLog (`wm_on_stop_called` / `wm_stop_activity`):
  // `pkg` has completed `onStop()` (`writeWmOnStopCalled` precedes `ActivityClient.activityStopped`
  // by ~2-20ms in `ActivityThread.handleStopActivity`), so record timestamp and allow immediate
  // freeze as soon as `system_server` demotes `oom_score_adj >= 700` or after a 650ms IPC settle.
  void notify_app_stopped(const std::string &pkg) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu);
      state_saved_pkgs_.insert(pkg);
      if (state_saved_at_ms_.count(pkg) == 0) {
        state_saved_at_ms_[pkg] = steady_ms();
      }
    }
    signal_wake_efd();
    loop_cv.notify_all();
  }

  // Event-driven notification from guest EventLog (`am_proc_died` / `am_kill`):
  // Cleans up any frozen sub-cgroup immediately and records background OOM/LMKD kills.
  void notify_app_died(const std::string &pkg, int oom_adj, bool is_bg_card) {
    if (pkg.empty()) return;
    {
      std::lock_guard<std::mutex> lk(mu);
      std::string sub = sanitize_app_cgroup_name(pkg);
      if (!sub.empty() && cgroup_ready && !cgroup_dir.empty()) {
        auto pids = read_cgroup_pids(cgroup_dir / sub / "cgroup.procs");
        if (pids.empty()) thaw_sub_cgroup_locked(cgroup_dir / sub);
      }
      if (is_bg_card && oom_adj >= 100) {
        cold_evicted_pkgs_.insert(pkg);
        ++oom_kill_event_count_;
      }
    }
    signal_wake_efd();
    loop_cv.notify_all();
  }

  // Fast <0.2ms host-side check (zero nsenter fork!) returning true if `pkg` currently has
  // its main UI Android process (excluding `:push` / `:locationservice` background service
  // subprocesses) alive in either `saildroid-slot-<id>` or `app-<pkg>`.
  bool is_app_alive(const std::string &pkg) {
    if (pkg.empty()) return false;
    std::lock_guard<std::mutex> lk(mu);
    if (!cgroup_ready || cgroup_dir.empty()) return false;
    refresh_uid_map_locked();
    auto is_main_ui_pid = [&](int p) -> bool {
      std::string cmd = read_file_text("/proc/" + std::to_string(p) + "/cmdline");
      size_t nul = cmd.find('\0');
      std::string arg0 = (nul == std::string::npos) ? cmd : cmd.substr(0, nul);
      while (!arg0.empty() && (arg0.back() == ' ' || arg0.back() == '\t')) arg0.pop_back();
      if (arg0.find(':') != std::string::npos) return false;
      if (arg0 == pkg) return true;
      uint32_t uid = 0;
      int oom = 0;
      int64_t rss_mb = 0;
      if (!read_proc_uid_oom_rss(p, uid, oom, rss_mb) || uid < 10000u) return false;
      return !arg0.empty() && resolve_pkg_for_proc_locked(p, uid) == pkg;
    };
    std::string sub = sanitize_app_cgroup_name(pkg);
    if (!sub.empty()) {
      for (int p : read_cgroup_pids(cgroup_dir / sub / "cgroup.procs")) {
        if (is_main_ui_pid(p)) return true;
      }
    }
    for (int p : read_cgroup_pids(cgroup_dir / "cgroup.procs")) {
      if (is_main_ui_pid(p)) return true;
    }
    return false;
  }

  // Proactive Pre-Launch Admission Check: before cold-starting a heavy app across a 15-20 app
  // Switcher session, evict oldest frozen LRU apps if memory/hot-count exceeds soft watermarks
  // so Zygote fork + Activity launch never stalls on `memory.high` or ZRAM thrash.
  int evict_for_prelaunch(const std::string &incoming_pkg) {
    std::vector<std::string> victims;
    EvictPkgFn evict_cb;
    {
      std::unique_lock<std::mutex> lk(mu);
      if (!cgroup_ready || !query_bg_freeze_policy) return 0;
      lk.unlock();
      BgFreezeSnapshot snap = query_bg_freeze_policy();
      lk.lock();
      snap.fg_pkg = incoming_pkg;
      victims = collect_and_evict_lru_locked(snap, true);
      evict_cb = on_evict_pkg;
    }
    if (evict_cb) {
      for (const auto &vp : victims) evict_cb(vp);
    }
    return static_cast<int>(victims.size());
  }

  // Synchronous <0.2ms thaw of a frozen background app sub-cgroup before launch/stop/uninstall.
  void thaw_app(const std::string &pkg) {
    std::string sub = sanitize_app_cgroup_name(pkg);
    if (sub.empty()) return;
    std::lock_guard<std::mutex> lk(mu);
    bg_entered_ms_.erase(pkg);
    state_saved_pkgs_.erase(pkg);
    state_saved_at_ms_.erase(pkg);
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
    signal_wake_efd();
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

  // Lightweight non-disruptive cgroup v2 page-cache/anon reclaim used right after
  // silent boot-resident pre-warm completes (zero `am kill-all` / zero guest wakeups).
  int64_t reclaim_cold_boot_cache(int64_t target_mb = 384) {
    std::lock_guard<std::mutex> lk(mu);
    if (!cgroup_ready || cgroup_dir.empty()) return 0;
    int64_t before_mb = read_bytes_mb(cgroup_dir / "memory.current");
    int64_t req_mb = target_mb > 0 ? target_mb : std::clamp<int64_t>(before_mb / 3, 128, 512);
    if (req_mb > 0) {
      (void)write_text(cgroup_dir / "memory.reclaim", std::to_string(req_mb * 1024LL * 1024LL));
    }
    int64_t after_mb = read_bytes_mb(cgroup_dir / "memory.current");
    last_cur_mb = after_mb;
    last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
    return std::max<int64_t>(0, before_mb - after_mb);
  }

  // Fast <0.5ms host-side package & running-process snapshot from `/data/system/packages.list`
  // + container cgroup `/proc/<pid>` — zero `nsenter` forks and NEVER thaws a frozen container!
  void snapshot_user_packages(std::vector<std::string> &installed_out,
                              std::vector<std::string> &running_out) {
    installed_out.clear();
    running_out.clear();
    std::lock_guard<std::mutex> lk(mu);
    refresh_uid_map_locked();
    std::set<std::string> inst_set;
    for (const auto &[uid, pkg] : uid_to_pkg_) {
      (void)uid;
      if (!pkg.empty() && !is_system_exempt_android_pkg(pkg)) {
        inst_set.insert(pkg);
      }
    }
    installed_out.assign(inst_set.begin(), inst_set.end());
    if (!cgroup_ready || cgroup_dir.empty()) return;
    auto by_pkg = scan_all_user_app_procs_locked();
    for (const auto &[pkg, grp] : by_pkg) {
      if (grp.has_any && !pkg.empty() && !is_system_exempt_android_pkg(pkg)) {
        running_out.push_back(pkg);
      }
    }
  }

  Json status_json() {
    std::lock_guard<std::mutex> lk(mu);
    return status_json_locked();
  }

  void shutdown() {
    stop.store(true);
    signal_wake_efd();
    loop_cv.notify_all();
    if (gov_thread.joinable()) gov_thread.join();
    std::lock_guard<std::mutex> lk(mu);
    close_kernel_pressure_fds_locked();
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

  static bool read_proc_uid_oom_rss(int pid, uint32_t &uid_out, int &oom_out, int64_t &rss_mb_out) {
    uid_out = 0;
    oom_out = 0;
    rss_mb_out = 0;
    std::ifstream st("/proc/" + std::to_string(pid) + "/status");
    if (!st) return false;
    std::string line;
    bool got_uid = false;
    int64_t rss_kb = 0;
    int64_t swap_kb = 0;
    while (std::getline(st, line)) {
      if (line.rfind("Uid:", 0) == 0) {
        std::istringstream iss(line.substr(4));
        if (iss >> uid_out) got_uid = true;
      } else if (line.rfind("RssAnon:", 0) == 0) {
        std::istringstream iss(line.substr(8));
        iss >> rss_kb;
      } else if (line.rfind("VmSwap:", 0) == 0) {
        std::istringstream iss(line.substr(7));
        iss >> swap_kb;
      }
    }
    if (!got_uid) return false;
    rss_mb_out = (rss_kb + swap_kb) / 1024LL;
    std::ifstream oom("/proc/" + std::to_string(pid) + "/oom_score_adj");
    if (!(oom >> oom_out)) oom_out = 0;
    return true;
  }

  void refresh_uid_map_locked() {
    if (slot_data_dir.empty()) return;
    std::error_code ec;
    std::filesystem::path pl = slot_data_dir / "system/packages.list";
    if (!std::filesystem::is_regular_file(pl, ec)) return;
    auto mt = std::filesystem::last_write_time(pl, ec);
    if (ec || mt == pkgs_list_mtime_) return;
    pkgs_list_mtime_ = mt;
    auto cat = parse_packages_list_catalog(read_file_text(pl));
    uid_to_pkg_ = std::move(cat.user_uid_to_pkg);
    system_uids_ = std::move(cat.system_uids);
  }

  std::string resolve_pkg_for_proc_locked(int pid, uint32_t uid) const {
    if (system_uids_.count(uid) > 0) return {};
    auto it = uid_to_pkg_.find(uid);
    if (it != uid_to_pkg_.end()) return it->second;
    std::string cmd = read_file_text("/proc/" + std::to_string(pid) + "/cmdline");
    return extract_android_base_pkg_from_cmdline(cmd);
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

  struct PkgProcGroup {
    std::vector<int> root_pids;
    std::vector<int> all_pids;
    int min_oom = 1000;
    int64_t rss_mb = 0;
    bool has_any = false;
  };

  std::map<std::string, PkgProcGroup> scan_all_user_app_procs_locked() {
    refresh_uid_map_locked();
    std::map<std::string, PkgProcGroup> by_pkg;
    std::set<int> live_crash_dumps;
    uint64_t now_ms = steady_ms();
    std::error_code ec;
    auto scan_pid = [&](int pid, bool in_root) {
      std::string comm = read_file_text("/proc/" + std::to_string(pid) + "/comm");
      while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();
      if (comm == "crash_dump32" || comm == "crash_dump64") {
        // Real Android tombstone dumps complete in <0.5s; reap any hung crash_dump (>8s)
        // immediately so stalled ptrace/debuggerd children can never accumulate in RAM.
        auto [cit, inserted] = crash_dump_first_seen_ms_.emplace(pid, now_ms);
        if (!inserted && now_ms >= cit->second && (now_ms - cit->second) >= 8000ULL) {
          (void)::kill(pid, SIGKILL);
          ++orphan_reap_count_;
          return;
        }
        live_crash_dumps.insert(pid);
        return;
      }
      uint32_t uid = 0;
      int oom = 0;
      int64_t rss_mb = 0;
      if (!read_proc_uid_oom_rss(pid, uid, oom, rss_mb) || uid < 10000u) return;
      std::string pkg = resolve_pkg_for_proc_locked(pid, uid);
      if (pkg.empty() || is_system_exempt_android_pkg(pkg)) return;
      auto &g = by_pkg[pkg];
      g.has_any = true;
      g.min_oom = std::min(g.min_oom, oom);
      g.rss_mb += rss_mb;
      g.all_pids.push_back(pid);
      if (in_root) g.root_pids.push_back(pid);
    };

    for (const auto &ent : std::filesystem::directory_iterator(cgroup_dir, ec)) {
      if (!ent.is_directory(ec)) continue;
      std::string fn = ent.path().filename().string();
      if (fn.rfind("app-", 0) != 0 || fn.size() <= 4) continue;
      auto pids = read_cgroup_pids(ent.path() / "cgroup.procs");
      if (pids.empty()) {
        (void)write_text(ent.path() / "cgroup.freeze", "0");
        std::filesystem::remove(ent.path(), ec);
        continue;
      }
      for (int p : pids) scan_pid(p, false);
    }
    for (int p : read_cgroup_pids(cgroup_dir / "cgroup.procs")) {
      scan_pid(p, true);
    }
    for (auto it = crash_dump_first_seen_ms_.begin(); it != crash_dump_first_seen_ms_.end();) {
      if (live_crash_dumps.count(it->first) == 0) it = crash_dump_first_seen_ms_.erase(it);
      else ++it;
    }
    return by_pkg;
  }

  void kill_pkg_pids_locked(const std::string &pkg, const std::vector<int> &pids) {
    std::string sub = sanitize_app_cgroup_name(pkg);
    if (!sub.empty()) thaw_sub_cgroup_locked(cgroup_dir / sub);
    for (int p : pids) {
      if (p > 1) (void)::kill(p, SIGKILL);
    }
  }

  std::vector<std::string> collect_and_evict_lru_locked(const BgFreezeSnapshot &snap,
                                                        bool prelaunch_headroom) {
    std::vector<std::string> evicted;
    if (!cgroup_ready || cgroup_dir.empty()) return evicted;
    auto by_pkg = scan_all_user_app_procs_locked();
    if (by_pkg.empty()) return evicted;

    SdMemInfo host = sd_read_meminfo();
    SdHostMemoryThresholds th = sd_compute_host_memory_thresholds(host);
    last_cur_mb = read_bytes_mb(cgroup_dir / "memory.current");
    last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
    MemoryStatBreakdown mstat = parse_memory_stat(read_file_text(cgroup_dir / "memory.stat"));
    int64_t eff_ws_mb = mstat.working_set_mb() > 0 ? mstat.working_set_mb() : last_cur_mb;
    int max_hot = compute_max_hot_frozen_apps(host.ram_total_mb);

    uint64_t now_ms = steady_ms();
    std::vector<LruEvictCandidate> cands;
    for (const auto &[pkg, g] : by_pkg) {
      if (!g.has_any || pkg == snap.fg_pkg) continue;
      if (snap.exempt_pkgs.count(pkg) > 0) continue;
      if ((snap.audio_active || snap.nav_active) && snap.exempt_pkgs.empty() && g.min_oom <= 200) {
        continue;
      }
      if (snap.evictable_card_pkgs.count(pkg) == 0) continue;
      uint64_t ts = last_active_ms_.count(pkg) ? last_active_ms_[pkg] : 1ULL;
      // Event-driven state-saved gate: evict immediately once `wm_on_stop_called` confirmed
      // `haveState == true` (`state_saved_pkgs_`), or after fallback 3.0s post-foreground drain.
      if (!snap.fg_pkg.empty() && state_saved_pkgs_.count(pkg) == 0 &&
          last_active_ms_.count(pkg) > 0 && now_ms > ts && (now_ms - ts) < 3000ULL) {
        continue;
      }
      cands.push_back(LruEvictCandidate{pkg, ts, std::max<int64_t>(96, g.rss_mb)});
    }
    auto victims = plan_lru_cold_evictions(cands, max_hot, eff_ws_mb, last_budget.high_mb,
                                           last_swap_mb, host.ram_avail_mb, th.trim_floor_mb,
                                           prelaunch_headroom);
    for (const auto &vp : victims) {
      auto it = by_pkg.find(vp);
      if (it == by_pkg.end()) continue;
      kill_pkg_pids_locked(vp, it->second.all_pids);
      cold_evicted_pkgs_.insert(vp);
      ++cold_evict_count_;
      evicted.push_back(vp);
    }
    return evicted;
  }

  std::vector<std::string> reconcile_app_freezes_and_evictions_locked(const BgFreezeSnapshot &snap) {
    std::vector<std::string> notify_evicted;
    std::error_code ec;
    if (!cgroup_ready || cgroup_dir.empty() || !std::filesystem::is_directory(cgroup_dir, ec)) {
      return notify_evicted;
    }
    if (!snap.enabled) {
      thaw_all_sub_cgroups_locked();
      return notify_evicted;
    }
    if (!snap.fg_pkg.empty()) {
      last_active_ms_[snap.fg_pkg] = steady_ms();
      bg_entered_ms_.erase(snap.fg_pkg);
      state_saved_pkgs_.erase(snap.fg_pkg);
      state_saved_at_ms_.erase(snap.fg_pkg);
      cold_evicted_pkgs_.erase(snap.fg_pkg);
      orphan_ticks_.erase(snap.fg_pkg);
    }

    auto by_pkg = scan_all_user_app_procs_locked();

    // 1. Reap untracked orphan 3rd-party background processes (e.g. silent :widgetProcess /
    //    :pushservice or leftover services when all Switcher cards were closed):
    //    - Immediately when 0 apps/cards are open (`fg_pkg.empty() && candidate_bg_pkgs.empty()`)
    //    - After 4 governor ticks (~12s) while other apps are open without a Switcher card.
    if (snap.reap_untracked_orphans) {
      bool zero_cards_open = snap.fg_pkg.empty() && snap.candidate_bg_pkgs.empty();
      for (auto it = orphan_ticks_.begin(); it != orphan_ticks_.end();) {
        if (by_pkg.count(it->first) == 0 || it->first == snap.fg_pkg ||
            snap.candidate_bg_pkgs.count(it->first) > 0) {
          it = orphan_ticks_.erase(it);
        } else {
          ++it;
        }
      }
      for (auto &[pkg, g] : by_pkg) {
        if (!g.has_any || pkg == snap.fg_pkg) continue;
        if (snap.candidate_bg_pkgs.count(pkg) > 0 || snap.exempt_pkgs.count(pkg) > 0) continue;
        if ((snap.audio_active || snap.nav_active) && snap.exempt_pkgs.empty() && g.min_oom <= 200) {
          continue;
        }
        int &ticks = orphan_ticks_[pkg];
        ++ticks;
        if (zero_cards_open || ticks >= 4) {
          kill_pkg_pids_locked(pkg, g.all_pids);
          g.has_any = false;
          g.root_pids.clear();
          g.all_pids.clear();
          orphan_ticks_.erase(pkg);
          ++orphan_reap_count_;
          notify_evicted.push_back(pkg);
        }
      }
    }

    // 2. Thaw any existing app-* sub-cgroups that became foreground/exempt
    for (const auto &ent : std::filesystem::directory_iterator(cgroup_dir, ec)) {
      if (!ent.is_directory(ec)) continue;
      std::string fn = ent.path().filename().string();
      if (fn.rfind("app-", 0) != 0 || fn.size() <= 4) continue;
      std::string pkg = fn.substr(4);
      int min_oom = by_pkg.count(pkg) ? by_pkg[pkg].min_oom : 700;
      BgFreezeSnapshot keep_snap = snap;
      keep_snap.fg_age_ms = std::max<int64_t>(keep_snap.fg_age_ms, 3000);
      if (!by_pkg.count(pkg) || !by_pkg[pkg].has_any ||
          !should_freeze_background_app(pkg, min_oom, keep_snap, true, 30000ULL)) {
        thaw_sub_cgroup_locked(ent.path());
      }
    }

    // 3. Move newly eligible background app PIDs into app-<pkg>, set cgroup.freeze=1, and
    //    proactively reclaim cold pages into ZRAM so hot-frozen apps consume minimal physical RAM
    //    while resuming in <80ms! Never freeze before `ActivityClient.activityStopped()` settles.
    uint64_t freeze_now_ms = steady_ms();
    for (auto it = bg_entered_ms_.begin(); it != bg_entered_ms_.end();) {
      if (by_pkg.count(it->first) == 0 || !by_pkg[it->first].has_any || it->first == snap.fg_pkg) {
        it = bg_entered_ms_.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto &[pkg, g] : by_pkg) {
      if (!g.has_any || g.root_pids.empty() || pkg == snap.fg_pkg) continue;
      if (bg_entered_ms_.count(pkg) == 0) {
        bg_entered_ms_[pkg] = freeze_now_ms;
      }
      uint64_t bg_idle_age_ms =
          (freeze_now_ms >= bg_entered_ms_[pkg]) ? (freeze_now_ms - bg_entered_ms_[pkg]) : 0ULL;
      bool stop_settled = false;
      if (state_saved_pkgs_.count(pkg) > 0) {
        uint64_t saved_at = state_saved_at_ms_.count(pkg) ? state_saved_at_ms_[pkg] : 0ULL;
        uint64_t since_saved_ms = (freeze_now_ms >= saved_at) ? (freeze_now_ms - saved_at) : 0ULL;
        stop_settled = (g.min_oom >= 700) || (since_saved_ms >= 650ULL);
      }
      if (!should_freeze_background_app(pkg, g.min_oom, snap, stop_settled, bg_idle_age_ms)) {
        continue;
      }
      state_saved_at_ms_.erase(pkg);
      std::string sub_name = sanitize_app_cgroup_name(pkg);
      if (sub_name.empty()) continue;
      std::filesystem::path sdir = cgroup_dir / sub_name;
      std::filesystem::create_directories(sdir, ec);
      if (!std::filesystem::is_regular_file(sdir / "cgroup.freeze", ec)) continue;
      for (int p : g.root_pids) {
        (void)write_text(sdir / "cgroup.procs", std::to_string(p));
      }
      (void)write_text(sdir / "cgroup.freeze", "1");
      if (g.rss_mb >= 96) {
        int64_t soft_zram_bytes = std::min<int64_t>(g.rss_mb / 2, 160) * 1024LL * 1024LL;
        (void)write_text(sdir / "memory.reclaim", std::to_string(soft_zram_bytes));
      }
    }

    // 4. 4-Tier LRU Cold Eviction of oldest parked/deferred Switcher apps when over hot-pool / soft RAM cap
    if (!snap.evictable_card_pkgs.empty()) {
      auto lru_victims = collect_and_evict_lru_locked(snap, false);
      notify_evicted.insert(notify_evicted.end(), lru_victims.begin(), lru_victims.end());
    }
    return notify_evicted;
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
    // Write uclamp.min=0 BEFORE lowering uclamp.max, and uclamp.max=max BEFORE raising uclamp.min
    // so kernel `uclamp.min <= uclamp.max` invariantalways holds!
    if (plan.uclamp_min_pct == "0") {
      (void)write_text(cgroup_dir / "cpu.uclamp.min", "0");
      (void)write_text(cgroup_dir / "cpu.uclamp.max", plan.uclamp_max_pct);
    } else {
      (void)write_text(cgroup_dir / "cpu.uclamp.max", plan.uclamp_max_pct);
      (void)write_text(cgroup_dir / "cpu.uclamp.min", plan.uclamp_min_pct);
    }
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
        {"cold_evicted_apps", std::vector<std::string>(cold_evicted_pkgs_.begin(), cold_evicted_pkgs_.end())},
        {"cold_evict_count", cold_evict_count_},
        {"oom_kill_event_count", oom_kill_event_count_},
        {"orphan_reap_count", orphan_reap_count_},
        {"max_hot_frozen_apps", compute_max_hot_frozen_apps(host.ram_total_mb)},
        {"host_total_mb", host.ram_total_mb},
        {"host_avail_mb", host.ram_avail_mb},
        {"host_swap_free_mb", host.swap_free_mb},
    };
  }

  void apply_step_locked(bool is_idle, bool allow_reclaim) {
    SdMemInfo host = sd_read_meminfo();
    int64_t ws_mb = -1;
    if (cgroup_ready) {
      last_cur_mb = read_bytes_mb(cgroup_dir / "memory.current");
      last_swap_mb = read_bytes_mb(cgroup_dir / "memory.swap.current");
      MemoryStatBreakdown mstat = parse_memory_stat(read_file_text(cgroup_dir / "memory.stat"));
      if (mstat.working_set_mb() > 0) ws_mb = mstat.working_set_mb();
    }
    ContainerMemoryBudget b = compute_container_budget(host, last_cur_mb, is_idle, cfg, ws_mb);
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

  void signal_wake_efd() {
    int efd = wake_efd_.load();
    if (efd >= 0) {
      uint64_t one = 1;
      ssize_t wn = ::write(efd, &one, sizeof(one));
      (void)wn;
    }
  }

  void open_kernel_pressure_fds_locked() {
    close_kernel_pressure_fds_locked();
    int efd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    wake_efd_.store(efd);
    if (!cgroup_ready || cgroup_dir.empty()) return;

    // Register Linux cgroup v2 PSI trigger ("some 50000 1000000" -> 50ms memory stall in 1s)
    // so kernel wakes poll(POLLPRI) in <1ms on real memory pressure without polling overhead.
    int pfd = ::open((cgroup_dir / "memory.pressure").c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (pfd >= 0) {
      static constexpr char kPsiTrigger[] = "some 50000 1000000";
      if (::write(pfd, kPsiTrigger, sizeof(kPsiTrigger)) > 0) {
        psi_fd_ = pfd;
      } else {
        ::close(pfd);
      }
    }

    // Watch `memory.events` (`high`, `max`, `oom`, `oom_kill`) via kernel inotify.
    int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd >= 0) {
      if (::inotify_add_watch(ifd, (cgroup_dir / "memory.events").c_str(), IN_MODIFY) >= 0) {
        mem_events_ifd_ = ifd;
      } else {
        ::close(ifd);
      }
    }
  }

  void close_kernel_pressure_fds_locked() {
    int efd = wake_efd_.exchange(-1);
    if (efd >= 0) ::close(efd);
    if (psi_fd_ >= 0) {
      ::close(psi_fd_);
      psi_fd_ = -1;
    }
    if (mem_events_ifd_ >= 0) {
      ::close(mem_events_ifd_);
      mem_events_ifd_ = -1;
    }
  }

  void run_loop() {
    // Pin memory/freezer housekeeping thread onto non-prime background cores so /proc
    // scanning never wakes the high-voltage prime core.
    {
      const SdCpuTopology &topo = sd_sched_cached_topology();
      if (CPU_COUNT(&topo.bg_mask) > 0) {
        (void)::sched_setaffinity(0, sizeof(cpu_set_t), &topo.bg_mask);
      }
    }
    int idle_ticks = 0;
    int no_live_ticks = 0;
    int reclaim_cooldown = 0;
    auto started_at = std::chrono::steady_clock::now();
    auto last_eval_at = started_at;
    while (!stop.load()) {
      int efd_snap = -1;
      int psi_snap = -1;
      int ifd_snap = -1;
      int wait_ms = -1;
      {
        std::unique_lock<std::mutex> lk(mu);
        if (frozen.load()) {
          // True zero-wakeup standby while container is kernel-frozen!
          loop_cv.wait(lk, [this]() { return stop.load() || !frozen.load(); });
          if (stop.load()) break;
          last_eval_at = std::chrono::steady_clock::now();
          continue;
        }
        efd_snap = wake_efd_.load();
        psi_snap = psi_fd_;
        ifd_snap = mem_events_ifd_;
        if (launch_boost_active) {
          auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         launch_boost_until - std::chrono::steady_clock::now())
                         .count();
          wait_ms = static_cast<int>(std::clamp<int64_t>(rem, 25, 3000));
        } else if (!in_idle_mode) {
          wait_ms = 5000;
        } else {
          // Settled idle with 0 open windows: TRUE ZERO WAKEUPS (-1) — wakes strictly on
          // kernel PSI (`POLLPRI`), `memory.events` (`inotify`), or lifecycle `eventfd`!
          wait_ms = -1;
        }
        if (!state_saved_at_ms_.empty()) {
          uint64_t now_ms = steady_ms();
          for (const auto &[spkg, sat] : state_saved_at_ms_) {
            (void)spkg;
            if (now_ms < sat + 700ULL) {
              int settle_rem = static_cast<int>(std::clamp<uint64_t>(sat + 660ULL - now_ms, 40ULL, 660ULL));
              wait_ms = (wait_ms < 0) ? settle_rem : std::min(wait_ms, settle_rem);
            }
          }
        }
      }
      if (!wake_active.load() && !stop.load() && !frozen.load()) {
        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_efd = -1, idx_ifd = -1;
        if (efd_snap >= 0) {
          idx_efd = static_cast<int>(nfds);
          pfds[nfds++] = {efd_snap, POLLIN, 0};
        }
        if (psi_snap >= 0) {
          pfds[nfds++] = {psi_snap, POLLPRI, 0};
        }
        if (ifd_snap >= 0) {
          idx_ifd = static_cast<int>(nfds);
          pfds[nfds++] = {ifd_snap, POLLIN, 0};
        }
        if (nfds > 0) {
          int pr = ::poll(pfds, nfds, wait_ms);
          if (pr > 0) {
            if (idx_efd >= 0 && (pfds[idx_efd].revents & POLLIN)) {
              uint64_t drain = 0;
              while (::read(efd_snap, &drain, sizeof(drain)) > 0) {}
            }
            if (idx_ifd >= 0 && (pfds[idx_ifd].revents & POLLIN)) {
              char ibuf[256];
              while (::read(ifd_snap, ibuf, sizeof(ibuf)) > 0) {}
            }
          }
        }
      }
      if (stop.load()) break;
      if (frozen.load()) continue;
      if (wake_active.exchange(false)) {
        idle_ticks = 0;
        no_live_ticks = 0;
      }

      auto now_tp = std::chrono::steady_clock::now();
      int step_sec = static_cast<int>(std::clamp<int64_t>(
          std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_eval_at).count(), 1, 15));
      last_eval_at = now_tp;
      auto uptime_sec =
          std::chrono::duration_cast<std::chrono::seconds>(now_tp - started_at).count();
      int open_w = query_open_windows ? query_open_windows() : 1;
      int live_w = query_live_windows ? query_live_windows() : open_w;
      int idle_sec_cfg = 20;
      {
        std::lock_guard<std::mutex> lk(mu);
        idle_sec_cfg = cfg.idle_reclaim_sec;
      }
      if (open_w == 0 && uptime_sec >= 45) {
        idle_ticks += step_sec;
      } else {
        idle_ticks = 0;
      }
      if (live_w == 0 && uptime_sec >= 25) {
        no_live_ticks += step_sec;
      } else {
        no_live_ticks = 0;
      }
      bool now_idle = (open_w == 0 && idle_ticks >= idle_sec_cfg);
      bool now_no_live_fg = (live_w == 0 && no_live_ticks >= 3);
      if (reclaim_cooldown > 0) reclaim_cooldown = std::max(0, reclaim_cooldown - step_sec);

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
      std::vector<std::string> evicted_pkgs;
      ExecFn exec_copy;
      BgIdleCbFn bg_cb_copy;
      EvictPkgFn evict_cb_copy;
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
        bool do_reclaim = (reclaim_cooldown <= 0);
        apply_step_locked(now_idle, do_reclaim);
        if (has_fz_policy) {
          evicted_pkgs = reconcile_app_freezes_and_evictions_locked(fz_snap);
          evict_cb_copy = on_evict_pkg;
        }
        if (last_budget.android_factor != last_applied_factor) {
          want_factor = last_budget.android_factor;
          last_applied_factor = want_factor;
        }
        // Run `am kill-all` (reaps empty cached CEM processes only; never kills active
        // foreground apps) on idle entry or real budget/swap pressure (never during healthy
        // foreground interaction just because clean APK page cache inflated memory.current!).
        bool high_swap_sweep = (!now_idle && do_reclaim && last_swap_mb >= 512);
        bool trigger_kill = (last_budget.kill_cached &&
                             ((now_idle && !was_idle) ||
                              (do_reclaim && last_budget.reclaim_mb > 0))) ||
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
      if (evict_cb_copy) {
        for (const auto &ep : evicted_pkgs) evict_cb_copy(ep);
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

  std::atomic<int> wake_efd_{-1};
  int psi_fd_ = -1;
  int mem_events_ifd_ = -1;
  std::map<uint32_t, std::string> uid_to_pkg_;
  std::set<uint32_t> system_uids_;
  std::filesystem::file_time_type pkgs_list_mtime_ = std::filesystem::file_time_type::min();
  std::map<std::string, uint64_t> last_active_ms_;
  std::map<std::string, uint64_t> bg_entered_ms_;
  std::set<std::string> state_saved_pkgs_;
  std::map<std::string, uint64_t> state_saved_at_ms_;
  std::map<std::string, int> orphan_ticks_;
  std::map<int, uint64_t> crash_dump_first_seen_ms_;
  std::set<std::string> cold_evicted_pkgs_;
  uint64_t cold_evict_count_ = 0;
  uint64_t oom_kill_event_count_ = 0;
  uint64_t orphan_reap_count_ = 0;
};

}  // namespace saildroid::cmem
