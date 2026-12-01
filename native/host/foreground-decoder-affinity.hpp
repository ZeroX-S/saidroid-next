#pragma once

#include "sched-policy.hpp"
#include <optional>

struct SdDecodeThreadSample {
  pid_t tid;
  uint64_t start_ticks;
  uint64_t cpu_ticks;
};

inline std::optional<SdDecodeThreadSample> sd_decode_thread_sample(
    pid_t tid, const std::string &stat, bool require_decoder) {
  const auto open = stat.find('('), close = stat.rfind(") ");
  if (open == std::string::npos || close == std::string::npos || close <= open)
    return std::nullopt;
  // RedPlayer's software decoder name is truncated to TASK_COMM_LEN in procfs.
  if (require_decoder && stat.compare(open + 1, close - open - 1, "videodec_video_") != 0)
    return std::nullopt;
  std::istringstream fields(stat.substr(close + 2));
  std::string field;
  for (int i = 0; i < 11; ++i)
    if (!(fields >> field)) return std::nullopt;
  uint64_t user, system, start;
  if (!(fields >> user >> system)) return std::nullopt;
  for (int i = 0; i < 6; ++i)
    if (!(fields >> field)) return std::nullopt;
  if (!(fields >> start)) return std::nullopt;
  return SdDecodeThreadSample{tid, start, user + system};
}

inline cpu_set_t sd_decode_performance_mask(const SdCpuTopology &topology,
                                            const cpu_set_t &online) {
  cpu_set_t result{};
  if (!topology.uniform) CPU_AND(&result, &topology.big, &online);
  return result;
}

class SdForegroundDecoderAffinity {
  std::vector<SdDecodeThreadSample> previous;
  std::optional<SdDecodeThreadSample> promoted;
  std::optional<SdDecodeThreadSample> process;
  uint64_t sampled_us = 0;
  unsigned idle_samples = 0;
  cpu_set_t promoted_mask{};

  static std::optional<SdDecodeThreadSample> read(const std::string &path,
                                                   pid_t tid, bool require_decoder) {
    std::ifstream input(path);
    std::string stat;
    if (!std::getline(input, stat)) return std::nullopt;
    return sd_decode_thread_sample(tid, stat, require_decoder);
  }

  static std::string task_path(pid_t pid) {
    return "/proc/" + std::to_string(pid) + "/task";
  }

  static std::optional<SdDecodeThreadSample> read_decoder(pid_t pid, pid_t tid) {
    return read(task_path(pid) + "/" + std::to_string(tid) + "/stat", tid, true);
  }

  static uint64_t used_ticks(const SdDecodeThreadSample &now,
                             const SdDecodeThreadSample &before) {
    if (now.start_ticks != before.start_ticks || now.cpu_ticks < before.cpu_ticks) return 0;
    return now.cpu_ticks - before.cpu_ticks;
  }

  void release(pid_t pid, const SdCpuTopology &topology, const cpu_set_t &online,
               SdSchedTier tier) {
    if (!promoted) return;
    const auto thread = read_decoder(pid, promoted->tid);
    cpu_set_t expected{}, current{};
    CPU_AND(&expected, &promoted_mask, &online);
    if (thread && thread->start_ticks == promoted->start_ticks &&
        sched_getaffinity(thread->tid, sizeof(current), &current) == 0 &&
        CPU_EQUAL(&current, &expected)) {
      const auto &base = tier == TIER_BACKGROUND ? topology.bg_mask : topology.fg_mask;
      auto normal = sd_sched_effective_tier_mask(tier, base, online, topology);
      (void)sched_setaffinity(thread->tid, sizeof(normal), &normal);
    }
    fprintf(stderr,"SDHOST_MANAGER=decoder_affinity|pid=%d|tid=%d|mode=normal\n",
            pid, promoted->tid);
    promoted.reset();
    idle_samples = 0;
  }

public:
  bool tracking() const { return sampled_us != 0; }

  void clear(pid_t pid, const SdCpuTopology &topology, const cpu_set_t &online,
             SdSchedTier tier) {
    release(pid, topology, online, tier);
    process.reset();
    previous.clear();
    sampled_us = 0;
  }

  void refresh(pid_t pid, uint64_t now_us, const SdCpuTopology &topology,
               const cpu_set_t &online) {
    static const auto hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0 || topology.uniform) return;
    const auto perf = sd_decode_performance_mask(topology, online);
    const auto aggregate = read("/proc/" + std::to_string(pid) + "/stat", pid, false);
    const uint64_t elapsed = now_us - sampled_us;
    const double elapsed_ticks = static_cast<double>(elapsed) * hz / 1000000.0;
    const bool busy = aggregate && process && elapsed_ticks > 0 &&
                      used_ticks(*aggregate, *process) >= elapsed_ticks * .60;
    process = aggregate;
    sampled_us = now_us;

    std::vector<SdDecodeThreadSample> current;
    if (busy || promoted) {
      const std::string path = task_path(pid);
      if (DIR *tasks = opendir(path.c_str())) {
        while (const auto *entry = readdir(tasks)) {
          char *end = nullptr;
          long tid = std::strtol(entry->d_name, &end, 10);
          if (tid <= 0 || *end) continue;
          if (auto thread = read(path + "/" + entry->d_name + "/stat", static_cast<pid_t>(tid), true))
            current.push_back(*thread);
        }
        closedir(tasks);
      }
    }

    const SdDecodeThreadSample *candidate = nullptr;
    uint64_t candidate_ticks = 0, promoted_ticks = 0;
    for (const auto &thread : current) {
      auto before = std::find_if(previous.begin(), previous.end(),
                                [&](const auto &sample) { return sample.tid == thread.tid; });
      if (before == previous.end()) continue;
      const uint64_t consumed = used_ticks(thread, *before);
      if (promoted && thread.tid == promoted->tid && thread.start_ticks == promoted->start_ticks)
        promoted_ticks = consumed;
      if (consumed > candidate_ticks && consumed >= elapsed_ticks * .65) {
        candidate = &thread;
        candidate_ticks = consumed;
      }
    }

    if (promoted) {
      if (promoted_ticks >= elapsed_ticks * .20) idle_samples = 0;
      else ++idle_samples;
      if (idle_samples >= 2 || CPU_COUNT(&perf) == 0)
        release(pid, topology, online, TIER_FOREGROUND_UI);
    }

    // Keep at most one CPU-bound video decoder on the performance cluster.
    // User-facing scheduling, audio priority, and other app threads keep their tiers.
    if (CPU_COUNT(&perf) > 0 && (promoted || candidate)) {
      const auto desired = promoted ? *promoted : *candidate;
      const auto identity = read_decoder(pid, desired.tid);
      cpu_set_t current_mask{};
      if (identity && identity->start_ticks == desired.start_ticks &&
          sched_getaffinity(desired.tid, sizeof(current_mask), &current_mask) == 0) {
        if (CPU_EQUAL(&perf, &current_mask)) {
          if (promoted) promoted_mask = perf;
        } else if (sched_setaffinity(desired.tid, sizeof(perf), &perf) == 0) {
          if (!promoted || !CPU_EQUAL(&promoted_mask, &perf))
            fprintf(stderr,"SDHOST_MANAGER=decoder_affinity|pid=%d|tid=%d|mode=performance|mask=%s\n",
                    pid, desired.tid, sd_sched_format_cpu_list(perf).c_str());
          promoted = desired;
          promoted_mask = perf;
        }
      }
    }
    previous = std::move(current);
  }
};
