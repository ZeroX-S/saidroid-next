#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vector>

// Device-agnostic CPU topology discovery and 4-tier scheduling QoS policy.
// Never hardcodes SoC core layouts, capacities, or device identities.

enum SdSchedTier {
  TIER_FOREGROUND_UI = 0,
  TIER_AUDIO_RT = 1,
  TIER_BACKGROUND = 2,
  TIER_AOT_IDLE = 3,
};

struct SdCpuInfo {
  int cpu = -1;
  double capacity = 0.0;
};

struct SdCpuTopology {
  cpu_set_t all_online{};
  cpu_set_t hotplug_allowed{};
  cpu_set_t aarch32_el0{};
  cpu_set_t little{};
  cpu_set_t mid{};
  cpu_set_t big{};
  cpu_set_t fg_mask{};
  cpu_set_t audio_mask{};
  cpu_set_t bg_mask{};
  cpu_set_t aot_mask{};
  bool uniform = true;
  int online_count = 0;
  std::string capacity_source = "uniform";
  std::vector<SdCpuInfo> cpus;
};

namespace sd_sched_detail {

inline bool read_small_file(const std::string &path, std::string &out) {
  std::ifstream f(path);
  if (!f)
    return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return !out.empty();
}

inline bool read_positive_double(const std::string &path, double &out) {
  std::string text;
  if (!read_small_file(path, text))
    return false;
  char *end = nullptr;
  errno = 0;
  double v = std::strtod(text.c_str(), &end);
  if (errno != 0 || end == text.c_str() || !std::isfinite(v) || v <= 0.0)
    return false;
  out = v;
  return true;
}

inline double microbench_cpu_score(int cpu) {
  cpu_set_t saved{};
  CPU_ZERO(&saved);
  bool had_saved = (sched_getaffinity(0, sizeof(saved), &saved) == 0);

  cpu_set_t single{};
  CPU_ZERO(&single);
  if (cpu >= 0 && cpu < CPU_SETSIZE)
    CPU_SET(cpu, &single);
  (void)sched_setaffinity(0, sizeof(single), &single);

  struct timespec t0 {}, t1 {};
  clock_gettime(CLOCK_MONOTONIC, &t0);
  uint64_t x = 0x9e3779b97f4a7c15ULL ^ static_cast<uint64_t>(cpu + 1);
  uint64_t acc = 0;
  for (uint32_t i = 0; i < 250000u; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    acc += x * 0x2545F4914F6CDD1DULL;
  }
  volatile uint64_t sink = acc;
  (void)sink;
  clock_gettime(CLOCK_MONOTONIC, &t1);

  if (had_saved)
    (void)sched_setaffinity(0, sizeof(saved), &saved);

  double ns = static_cast<double>(t1.tv_sec - t0.tv_sec) * 1e9 +
              static_cast<double>(t1.tv_nsec - t0.tv_nsec);
  if (ns < 1.0)
    ns = 1.0;
  return 250000.0e9 / ns;
}

inline std::string default_cache_path() {
  std::string base;
  const char *xdg = std::getenv("XDG_RUNTIME_DIR");
  struct stat st {};
  if (xdg && xdg[0] == '/' && lstat(xdg, &st) == 0 && S_ISDIR(st.st_mode) &&
      st.st_uid == getuid() && (st.st_mode & 077) == 0) {
    base = xdg;
  } else {
    std::string run_user = "/run/user/" + std::to_string(getuid());
    if (lstat(run_user.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
        st.st_uid == getuid() && (st.st_mode & 077) == 0) {
      base = run_user;
    }
  }
  if (base.empty())
    return {};
  std::string dir = base + "/saildroid";
  if (lstat(dir.c_str(), &st) != 0) {
    if (errno != ENOENT || mkdir(dir.c_str(), 0700) != 0)
      return {};
    if (lstat(dir.c_str(), &st) != 0)
      return {};
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) != 0)
    return {};
  return dir + "/cpu-topology.json";
}

inline void set_ioprio_best_effort(pid_t tid, int ioprio_class, int prio_data) {
#ifdef SYS_ioprio_set
  constexpr int kWhoProcess = 1;
  int value = (ioprio_class << 13) | (prio_data & 0x1fff);
  (void)syscall(SYS_ioprio_set, kWhoProcess, tid, value);
#else
  (void)tid;
  (void)ioprio_class;
  (void)prio_data;
#endif
}

inline void apply_single_tid(pid_t tid, const cpu_set_t &mask,
                             const cpu_set_t &fallback_mask, bool set_affinity,
                             int policy, int fallback_policy, int nice_val,
                             bool set_nice, int ioprio_class, int ioprio_data,
                             bool set_ioprio = true) {
  if (set_affinity && CPU_COUNT(&mask) > 0) {
    if (sched_setaffinity(tid, sizeof(mask), &mask) != 0 && errno == EINVAL &&
        CPU_COUNT(&fallback_mask) > 0) {
      (void)sched_setaffinity(tid, sizeof(fallback_mask), &fallback_mask);
    }
  }

  struct sched_param sp {};
  sp.sched_priority = 0;
  if (sched_setscheduler(tid, policy, &sp) != 0 && fallback_policy != policy) {
    if (sched_setscheduler(tid, fallback_policy, &sp) != 0 &&
        fallback_policy != SCHED_OTHER) {
      (void)sched_setscheduler(tid, SCHED_OTHER, &sp);
    }
  }

  if (set_nice) {
    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_val);
  }
  if (set_ioprio) {
    set_ioprio_best_effort(tid, ioprio_class, ioprio_data);
  }
}

inline std::string read_tid_comm(pid_t pid, pid_t tid) {
  std::string path = (pid == 0)
                         ? ("/proc/self/task/" + std::to_string(tid) + "/comm")
                         : ("/proc/" + std::to_string(pid) + "/task/" +
                            std::to_string(tid) + "/comm");
  std::string comm;
  if (!read_small_file(path, comm))
    return {};
  while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r'))
    comm.pop_back();
  return comm;
}

} // namespace sd_sched_detail

inline bool sd_sched_parse_cpu_list(const std::string &text, cpu_set_t *out) {
  if (!out)
    return false;
  CPU_ZERO(out);
  size_t i = 0;
  const size_t n = text.size();
  bool any = false;
  while (i < n) {
    while (i < n && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' ||
                     text[i] == '\r' || text[i] == ','))
      ++i;
    if (i >= n)
      break;
    char *end1 = nullptr;
    long a = std::strtol(text.c_str() + i, &end1, 10);
    if (end1 == text.c_str() + i || a < 0)
      return false;
    long b = a;
    i = static_cast<size_t>(end1 - text.c_str());
    if (i < n && text[i] == '-') {
      ++i;
      char *end2 = nullptr;
      b = std::strtol(text.c_str() + i, &end2, 10);
      if (end2 == text.c_str() + i || b < a)
        return false;
      i = static_cast<size_t>(end2 - text.c_str());
    }
    if (b >= CPU_SETSIZE)
      b = CPU_SETSIZE - 1;
    for (long c = a; c <= b; ++c) {
      if (c >= 0 && c < CPU_SETSIZE) {
        CPU_SET(static_cast<int>(c), out);
        any = true;
      }
    }
  }
  return any;
}

inline std::string sd_sched_format_cpu_list(const cpu_set_t &set) {
  std::string out;
  int c = 0;
  while (c < CPU_SETSIZE) {
    if (!CPU_ISSET(c, &set)) {
      ++c;
      continue;
    }
    int start = c;
    while (c + 1 < CPU_SETSIZE && CPU_ISSET(c + 1, &set))
      ++c;
    if (!out.empty())
      out.push_back(',');
    out += std::to_string(start);
    if (c > start) {
      out.push_back('-');
      out += std::to_string(c);
    }
    ++c;
  }
  return out;
}

inline cpu_set_t sd_sched_read_online_mask(
    const std::string &sys_cpu_root = "/sys/devices/system/cpu") {
  cpu_set_t online{};
  CPU_ZERO(&online);
  std::string text;
  if (sd_sched_detail::read_small_file(sys_cpu_root + "/online", text) &&
      sd_sched_parse_cpu_list(text, &online) && CPU_COUNT(&online) > 0) {
    return online;
  }
  if (sched_getaffinity(0, sizeof(online), &online) == 0 &&
      CPU_COUNT(&online) > 0) {
    return online;
  }
  CPU_ZERO(&online);
  CPU_SET(0, &online);
  return online;
}

inline cpu_set_t sd_sched_read_present_mask(
    const std::string &sys_cpu_root = "/sys/devices/system/cpu") {
  cpu_set_t present{};
  CPU_ZERO(&present);
  std::string text;
  if (sd_sched_detail::read_small_file(sys_cpu_root + "/present", text) &&
      sd_sched_parse_cpu_list(text, &present) && CPU_COUNT(&present) > 0) {
    return present;
  }
  return sd_sched_read_online_mask(sys_cpu_root);
}

namespace sd_sched_detail {

inline bool read_tid_cpus_allowed(pid_t tid, cpu_set_t *out) {
  if (!out)
    return false;
  CPU_ZERO(out);
  std::string path = tid == 0 ? "/proc/self/status"
                              : ("/proc/" + std::to_string(tid) + "/status");
  std::ifstream f(path);
  if (!f)
    return false;
  constexpr const char kPrefix[] = "Cpus_allowed_list:";
  constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
  std::string line;
  while (std::getline(f, line)) {
    if (line.compare(0, kPrefixLen, kPrefix) == 0) {
      return sd_sched_parse_cpu_list(line.substr(kPrefixLen), out) &&
             CPU_COUNT(out) > 0;
    }
  }
  return false;
}

inline bool read_self_cpus_allowed(cpu_set_t *out) {
  return read_tid_cpus_allowed(0, out);
}

inline bool mask_contains(const cpu_set_t &superset, const cpu_set_t &subset) {
  cpu_set_t inter{};
  CPU_ZERO(&inter);
  CPU_AND(&inter, &superset, &subset);
  return CPU_EQUAL(&inter, &subset);
}

} // namespace sd_sched_detail

inline cpu_set_t sd_sched_resolve_effective_mask(const cpu_set_t &target,
                                                 const cpu_set_t &current_online,
                                                 const cpu_set_t &fallback) {
  cpu_set_t effective{};
  CPU_ZERO(&effective);
  CPU_AND(&effective, &target, &current_online);
  if (CPU_COUNT(&effective) > 0)
    return effective;
  if (CPU_COUNT(&current_online) > 0)
    return current_online;
  if (CPU_COUNT(&target) > 0)
    return target;
  return fallback;
}

inline SdCpuTopology sd_sched_cluster_topology(
    std::vector<SdCpuInfo> cpus, const std::string &capacity_source) {
  SdCpuTopology topo{};
  CPU_ZERO(&topo.all_online);
  CPU_ZERO(&topo.aarch32_el0);
  CPU_ZERO(&topo.little);
  CPU_ZERO(&topo.mid);
  CPU_ZERO(&topo.big);
  CPU_ZERO(&topo.fg_mask);
  CPU_ZERO(&topo.audio_mask);
  CPU_ZERO(&topo.bg_mask);
  CPU_ZERO(&topo.aot_mask);
  topo.capacity_source = capacity_source;

  std::sort(cpus.begin(), cpus.end(),
            [](const SdCpuInfo &a, const SdCpuInfo &b) { return a.cpu < b.cpu; });
  std::vector<SdCpuInfo> unique;
  unique.reserve(cpus.size());
  for (const auto &info : cpus) {
    if (info.cpu < 0 || info.cpu >= CPU_SETSIZE)
      continue;
    if (!unique.empty() && unique.back().cpu == info.cpu)
      continue;
    CPU_SET(info.cpu, &topo.all_online);
    unique.push_back(info);
  }
  topo.cpus = std::move(unique);
  topo.online_count = CPU_COUNT(&topo.all_online);

  if (topo.online_count == 0) {
    CPU_SET(0, &topo.all_online);
    topo.online_count = 1;
    topo.uniform = true;
    topo.little = topo.mid = topo.big = topo.all_online;
    topo.fg_mask = topo.audio_mask = topo.bg_mask = topo.aot_mask =
        topo.all_online;
    return topo;
  }

  double min_cap = topo.cpus[0].capacity;
  double max_cap = topo.cpus[0].capacity;
  for (const auto &info : topo.cpus) {
    if (info.capacity < min_cap)
      min_cap = info.capacity;
    if (info.capacity > max_cap)
      max_cap = info.capacity;
  }

  if (topo.online_count <= 2 || max_cap <= 0.0 ||
      (max_cap - min_cap) < 0.08 * max_cap) {
    topo.uniform = true;
    topo.little = topo.all_online;
    topo.mid = topo.all_online;
    topo.big = topo.all_online;
    topo.fg_mask = topo.all_online;
    topo.audio_mask = topo.all_online;
    topo.bg_mask = topo.all_online;
    if (topo.online_count >= 4) {
      int half = topo.online_count / 2;
      for (int i = 0; i < half; ++i)
        CPU_SET(topo.cpus[static_cast<size_t>(i)].cpu, &topo.aot_mask);
    } else {
      topo.aot_mask = topo.all_online;
    }
    return topo;
  }

  topo.uniform = false;
  const double span = max_cap - min_cap;
  const double little_thresh = min_cap + 0.35 * span;
  const double big_thresh = max_cap * 0.88;

  for (const auto &info : topo.cpus) {
    if (info.capacity < little_thresh) {
      CPU_SET(info.cpu, &topo.little);
    } else if (info.capacity >= big_thresh) {
      CPU_SET(info.cpu, &topo.big);
    } else {
      CPU_SET(info.cpu, &topo.mid);
    }
  }

  if (CPU_COUNT(&topo.little) == 0) {
    for (const auto &info : topo.cpus) {
      if (info.capacity <= min_cap) {
        CPU_SET(info.cpu, &topo.little);
        CPU_CLR(info.cpu, &topo.mid);
      }
    }
  }
  if (CPU_COUNT(&topo.big) == 0) {
    for (const auto &info : topo.cpus) {
      if (info.capacity >= max_cap) {
        CPU_SET(info.cpu, &topo.big);
        CPU_CLR(info.cpu, &topo.mid);
      }
    }
  }

  // Starvation-free foreground / audio mask: mid U big when >= 3 cores, else
  // all_online (negative nice lets EAS schedule on big cores without starving).
  cpu_set_t perf{};
  CPU_ZERO(&perf);
  CPU_OR(&perf, &topo.mid, &topo.big);
  if (CPU_COUNT(&perf) >= 3) {
    topo.fg_mask = perf;
    topo.audio_mask = perf;
  } else {
    topo.fg_mask = topo.all_online;
    topo.audio_mask = topo.all_online;
  }

  cpu_set_t lm{};
  CPU_ZERO(&lm);
  CPU_OR(&lm, &topo.little, &topo.mid);
  if (CPU_COUNT(&lm) > 0 && !CPU_EQUAL(&lm, &topo.all_online)) {
    topo.bg_mask = lm;
  } else {
    topo.bg_mask = topo.little;
  }

  topo.aot_mask = topo.little;
  return topo;
}

inline bool sd_sched_write_topology_cache(const SdCpuTopology &topo,
                                          const std::string &path) {
  if (path.empty())
    return false;
  std::ostringstream js;
  js << "{\n"
     << "  \"schema\": \"saildroid-cpu-topology-v1\",\n"
     << "  \"uniform\": " << (topo.uniform ? "true" : "false") << ",\n"
     << "  \"online_count\": " << topo.online_count << ",\n"
     << "  \"capacity_source\": \"" << topo.capacity_source << "\",\n"
     << "  \"all_online\": \"" << sd_sched_format_cpu_list(topo.all_online) << "\",\n"
     << "  \"little\": \"" << sd_sched_format_cpu_list(topo.little) << "\",\n"
     << "  \"mid\": \"" << sd_sched_format_cpu_list(topo.mid) << "\",\n"
     << "  \"big\": \"" << sd_sched_format_cpu_list(topo.big) << "\",\n"
     << "  \"fg_mask\": \"" << sd_sched_format_cpu_list(topo.fg_mask) << "\",\n"
     << "  \"audio_mask\": \"" << sd_sched_format_cpu_list(topo.audio_mask) << "\",\n"
     << "  \"bg_mask\": \"" << sd_sched_format_cpu_list(topo.bg_mask) << "\",\n"
     << "  \"aot_mask\": \"" << sd_sched_format_cpu_list(topo.aot_mask) << "\",\n"
     << "  \"cpus\": [";
  for (size_t i = 0; i < topo.cpus.size(); ++i) {
    if (i)
      js << ", ";
    js << "{\"cpu\": " << topo.cpus[i].cpu
       << ", \"capacity\": " << static_cast<long long>(std::llround(topo.cpus[i].capacity))
       << "}";
  }
  js << "]\n}\n";

  const std::string content = js.str();
  const std::string tmp =
      path + ".tmp-" + std::to_string(static_cast<long>(getpid()));
  int fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                0600);
  if (fd < 0)
    return false;
  size_t off = 0;
  while (off < content.size()) {
    ssize_t n = write(fd, content.data() + off, content.size() - off);
    if (n <= 0) {
      close(fd);
      unlink(tmp.c_str());
      return false;
    }
    off += static_cast<size_t>(n);
  }
  (void)fchmod(fd, 0600);
  close(fd);
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

inline SdCpuTopology sd_sched_detect_topology_from(
    const std::string &sys_cpu_root, const cpu_set_t *inherited_allowed = nullptr,
    const std::string &cache_path = "", bool allow_microbench = true) {
  cpu_set_t present = sd_sched_read_present_mask(sys_cpu_root);
  cpu_set_t online = sd_sched_read_online_mask(sys_cpu_root);
  cpu_set_t discover{};
  CPU_ZERO(&discover);
  if (inherited_allowed != nullptr && CPU_COUNT(inherited_allowed) > 0) {
    CPU_AND(&discover, &present, inherited_allowed);
    if (CPU_COUNT(&discover) == 0)
      discover = *inherited_allowed;
  } else if (sys_cpu_root == "/sys/devices/system/cpu") {
    cpu_set_t allowed{};
    CPU_ZERO(&allowed);
    if (sd_sched_detail::read_self_cpus_allowed(&allowed) &&
        CPU_COUNT(&allowed) > 0) {
      CPU_AND(&discover, &present, &allowed);
      if (CPU_COUNT(&discover) == 0)
        discover = present;
    } else {
      discover = present;
    }
  } else {
    discover = present;
  }

  auto mask_to_ids = [](const cpu_set_t &mask) {
    std::vector<int> ids;
    for (int c = 0; c < CPU_SETSIZE; ++c) {
      if (CPU_ISSET(c, &mask))
        ids.push_back(c);
    }
    return ids;
  };

  std::vector<int> cpu_ids = mask_to_ids(discover);
  if (cpu_ids.empty())
    cpu_ids.push_back(0);

  cpu_set_t discover_online{};
  CPU_ZERO(&discover_online);
  CPU_AND(&discover_online, &discover, &online);
  std::vector<int> online_ids = mask_to_ids(discover_online);

  std::vector<SdCpuInfo> infos;
  infos.reserve(cpu_ids.size());
  std::string source = "uniform";

  // 1. cpu<N>/cpu_capacity across discover
  bool ok = true;
  for (int c : cpu_ids) {
    double cap = 0.0;
    if (!sd_sched_detail::read_positive_double(
            sys_cpu_root + "/cpu" + std::to_string(c) + "/cpu_capacity", cap)) {
      ok = false;
      break;
    }
    infos.push_back({c, cap});
  }
  if (ok) {
    source = "cpu_capacity";
  } else {
    // 2. cpu<N>/cpufreq/cpuinfo_max_freq across discover, retrying discover & online
    auto probe_max_freq = [&](const std::vector<int> &ids) {
      infos.clear();
      for (int c : ids) {
        double freq = 0.0;
        if (!sd_sched_detail::read_positive_double(
                sys_cpu_root + "/cpu" + std::to_string(c) +
                    "/cpufreq/cpuinfo_max_freq",
                freq)) {
          return false;
        }
        infos.push_back({c, freq});
      }
      return !infos.empty();
    };
    ok = probe_max_freq(cpu_ids);
    if (!ok && !online_ids.empty() && online_ids.size() < cpu_ids.size()) {
      ok = probe_max_freq(online_ids);
    }
    if (ok) {
      source = "cpuinfo_max_freq";
    } else if (allow_microbench && online_ids.size() > 1 &&
               online_ids.size() <= 32 &&
               sys_cpu_root == "/sys/devices/system/cpu") {
      // 3. Fallback 250k xorshift64* ALU microbenchmark (online CPUs only)
      infos.clear();
      for (int c : online_ids) {
        infos.push_back({c, sd_sched_detail::microbench_cpu_score(c)});
      }
      source = "microbench";
    } else {
      infos.clear();
      for (int c : cpu_ids)
        infos.push_back({c, 1000.0});
      source = "uniform";
    }
  }

  SdCpuTopology topo = sd_sched_cluster_topology(std::move(infos), source);
  std::string a32_text;
  cpu_set_t a32_raw{};
  CPU_ZERO(&a32_raw);
  if (sd_sched_detail::read_small_file(sys_cpu_root + "/aarch32_el0", a32_text) &&
      sd_sched_parse_cpu_list(a32_text, &a32_raw) && CPU_COUNT(&a32_raw) > 0) {
    CPU_AND(&topo.aarch32_el0, &a32_raw, &topo.all_online);
  }
  topo.hotplug_allowed = discover;
  // /proc exposes only the currently available affinity. When every online
  // CPU was allowed, keep present CPUs eligible as they come online later.
  if (inherited_allowed == nullptr && CPU_EQUAL(&discover_online, &online))
    topo.hotplug_allowed = present;
  if (!cache_path.empty())
    (void)sd_sched_write_topology_cache(topo, cache_path);
  return topo;
}

inline const SdCpuTopology &sd_sched_cached_topology() {
  static SdCpuTopology cached = sd_sched_detect_topology_from(
      "/sys/devices/system/cpu", nullptr, sd_sched_detail::default_cache_path(),
      true);
  return cached;
}

inline SdCpuTopology sd_sched_detect_topology() {
  return sd_sched_detect_topology_from("/sys/devices/system/cpu", nullptr,
                                       sd_sched_detail::default_cache_path(),
                                       true);
}

inline cpu_set_t sd_sched_effective_tier_mask(
    SdSchedTier tier, cpu_set_t target, cpu_set_t current_online,
    const SdCpuTopology &topo) {
  if ((tier == TIER_FOREGROUND_UI || tier == TIER_AUDIO_RT) &&
      CPU_COUNT(&topo.hotplug_allowed) > 0) {
    CPU_AND(&current_online, &current_online, &topo.hotplug_allowed);
    cpu_set_t classified{}, newly_online{};
    CPU_AND(&classified, &current_online, &topo.all_online);
    CPU_XOR(&newly_online, &current_online, &classified);
    CPU_OR(&target, &target, &newly_online);
  }
  return sd_sched_resolve_effective_mask(target, current_online, topo.all_online);
}

// Decide whether calling sched_setaffinity() should be skipped to avoid
// permanently clamping p->cpus_allowed on hotplugging kernels (e.g. Qualcomm
// Linux 4.9 intersects any sched_setaffinity mask with cpu_active_mask, so
// calling sched_setaffinity(0-7) while cpu3-7 are offline traps the process on
// only the currently online little cores forever).
inline bool sd_sched_should_skip_affinity(SdSchedTier tier,
                                          const cpu_set_t &target,
                                          const cpu_set_t &current_online,
                                          const cpu_set_t &tid_allowed,
                                          const SdCpuTopology &topo) {
  if (CPU_COUNT(&tid_allowed) == 0)
    return false;
  const cpu_set_t &full =
      CPU_COUNT(&topo.hotplug_allowed) > 0 ? topo.hotplug_allowed : topo.all_online;
  if (tier == TIER_FOREGROUND_UI || tier == TIER_AUDIO_RT) {
    // When foreground/audio wants all available CPUs (e.g. 6+2 big.LITTLE or
    // uniform SMP) and this thread already permits all present CPUs, keep its
    // kernel cpus_allowed untouched so hotplugged big cores remain usable.
    if (sd_sched_detail::mask_contains(target, topo.all_online) &&
        sd_sched_detail::mask_contains(tid_allowed, full)) {
      return true;
    }
    return false;
  }
  if (tier == TIER_BACKGROUND) {
    // If every currently online CPU is already inside bg_mask (no excluded big
    // core is online right now) while offline CPUs exist, skip clamping
    // cpus_allowed so returning to foreground does not stay stuck on 2 cores.
    if (!CPU_EQUAL(&current_online, &full) &&
        sd_sched_detail::mask_contains(target, current_online) &&
        sd_sched_detail::mask_contains(tid_allowed, current_online)) {
      return true;
    }
  }
  return false;
}

enum SdTaskNiceRole {
  SD_TASK_ROLE_DEFAULT = 0,
  SD_TASK_ROLE_UI_RENDER = 1,
  SD_TASK_ROLE_SW_DECODER = 2,
  SD_TASK_ROLE_BG_WORKER = 3,
};

inline SdTaskNiceRole sd_sched_classify_task_comm(const std::string &comm,
                                                  bool is_main_tid) {
  if (is_main_tid)
    return SD_TASK_ROLE_UI_RENDER;
  if (comm == "RenderThread" || comm == "UnityMain" || comm == "GLThread" ||
      comm.rfind("UnityGfxDevice", 0) == 0 || comm.rfind("GLThread ", 0) == 0 ||
      comm == "hwuiTask0" || comm == "hwuiTask1") {
    return SD_TASK_ROLE_UI_RENDER;
  }
  if (comm.rfind("av:", 0) == 0 || comm == "src:src" || comm == "appsrc:src" ||
      comm.rfind("videoconvert", 0) == 0 || comm.rfind("avdec_", 0) == 0) {
    return SD_TASK_ROLE_SW_DECODER;
  }
  if (comm == "HeapTaskDaemon" || comm == "Jit thread pool" ||
      comm == "ReferenceQueueD" || comm == "FinalizerDaemon" ||
      comm == "FinalizerWatchd" || comm == "Profile Saver" ||
      comm.rfind("CRC_Worker", 0) == 0 || comm.rfind("AsyncTask", 0) == 0) {
    return SD_TASK_ROLE_BG_WORKER;
  }
  return SD_TASK_ROLE_DEFAULT;
}

// Compute the per-thread nice target when promoting a process to
// TIER_FOREGROUND_UI across all tasks. Prevents clobbering higher-priority
// audio/RT threads (nice < -4) and prevents blasting nice -4 onto software
// video decoders or background workers so they never preempt UI/render threads.
inline bool sd_sched_foreground_task_nice(SdTaskNiceRole role, int cur_policy,
                                          int cur_nice, int *out_nice) {
  if (cur_policy == SCHED_OTHER && cur_nice < -4) {
    return false;
  }
  const bool was_throttled =
      (cur_policy == SCHED_BATCH || cur_policy == SCHED_IDLE);
  switch (role) {
  case SD_TASK_ROLE_UI_RENDER:
    if (out_nice)
      *out_nice = -4;
    return true;
  case SD_TASK_ROLE_SW_DECODER:
    if (out_nice)
      *out_nice = 2;
    return true;
  case SD_TASK_ROLE_BG_WORKER:
  case SD_TASK_ROLE_DEFAULT:
  default:
    if (was_throttled) {
      if (out_nice)
        *out_nice = 0;
      return true;
    }
    return false;
  }
}

inline int sd_sched_apply_tier_with_topology(
    pid_t pid, SdSchedTier tier, bool include_tasks, const SdCpuTopology &topo,
    const std::string &sys_cpu_root = "/sys/devices/system/cpu") {
  cpu_set_t target{};
  int policy = SCHED_OTHER;
  int fallback_policy = SCHED_OTHER;
  int nice_val = 0;
  int ioprio_class = 0; // IOPRIO_CLASS_NONE
  int ioprio_data = 0;

  switch (tier) {
  case TIER_FOREGROUND_UI:
    target = topo.fg_mask;
    policy = SCHED_OTHER;
    fallback_policy = SCHED_OTHER;
    nice_val = -4;
    ioprio_class = 0;
    ioprio_data = 0;
    break;
  case TIER_AUDIO_RT:
    target = topo.audio_mask;
    policy = SCHED_OTHER;
    fallback_policy = SCHED_OTHER;
    nice_val = -8;
    ioprio_class = 0;
    ioprio_data = 0;
    break;
  case TIER_BACKGROUND:
    target = topo.bg_mask;
    policy = SCHED_BATCH;
    fallback_policy = SCHED_OTHER;
    nice_val = 10;
    ioprio_class = 2; // IOPRIO_CLASS_BE
    ioprio_data = 6;
    break;
  case TIER_AOT_IDLE:
    target = topo.aot_mask;
    policy = SCHED_IDLE;
    fallback_policy = SCHED_BATCH;
    nice_val = 19;
    ioprio_class = 3; // IOPRIO_CLASS_IDLE
    ioprio_data = 0;
    break;
  }

  cpu_set_t current_online = sd_sched_read_online_mask(sys_cpu_root);
  cpu_set_t effective =
      sd_sched_effective_tier_mask(tier, target, current_online, topo);
  cpu_set_t preferred = effective;
  if ((tier == TIER_FOREGROUND_UI || tier == TIER_AUDIO_RT) &&
      CPU_COUNT(&topo.hotplug_allowed) > 0 &&
      sd_sched_detail::mask_contains(target, topo.all_online)) {
    preferred = topo.hotplug_allowed;
  }

  std::vector<pid_t> tids;
  if (include_tasks) {
    std::string task_dir = pid == 0
                               ? "/proc/self/task"
                               : ("/proc/" + std::to_string(pid) + "/task");
    DIR *dir = opendir(task_dir.c_str());
    if (dir) {
      while (dirent *ent = readdir(dir)) {
        char *end = nullptr;
        long t = std::strtol(ent->d_name, &end, 10);
        if (t > 0 && end && *end == '\0')
          tids.push_back(static_cast<pid_t>(t));
      }
      closedir(dir);
    }
  }
  if (tids.empty())
    tids.push_back(pid);

  const pid_t leader_tid = (pid == 0) ? getpid() : pid;
  for (pid_t tid : tids) {
    cpu_set_t tid_allowed{};
    bool have_allowed = sd_sched_detail::read_tid_cpus_allowed(tid, &tid_allowed);
    bool skip_affinity =
        have_allowed &&
        sd_sched_should_skip_affinity(tier, target, current_online, tid_allowed, topo);
    int task_nice = nice_val;
    bool set_nice = true;
    bool set_ioprio = true;
    if (tier == TIER_FOREGROUND_UI && include_tasks) {
      int cur_pol = sched_getscheduler(tid);
      if (cur_pol < 0)
        cur_pol = SCHED_OTHER;
      errno = 0;
      int cur_nice = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
      if (errno != 0)
        cur_nice = 0;
      std::string comm = sd_sched_detail::read_tid_comm(pid, tid);
      SdTaskNiceRole role = sd_sched_classify_task_comm(comm, tid == leader_tid);
      set_nice = sd_sched_foreground_task_nice(role, cur_pol, cur_nice, &task_nice);
      if (!set_nice && cur_pol == SCHED_OTHER) {
        set_ioprio = false;
      }
    }
    sd_sched_detail::apply_single_tid(tid, preferred, effective, !skip_affinity,
                                      policy, fallback_policy, task_nice,
                                      set_nice, ioprio_class, ioprio_data,
                                      set_ioprio);
  }
  return 0;
}

inline int sd_sched_apply_tier(pid_t pid, SdSchedTier tier, bool include_tasks) {
  return sd_sched_apply_tier_with_topology(pid, tier, include_tasks,
                                           sd_sched_cached_topology());
}
