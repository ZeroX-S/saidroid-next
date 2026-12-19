#pragma once
/* Dynamic device RAM + Swap adaptive memory policy shared across SailDroid host
 * entry (ART heap sizing) and host manager (Zygote admission & background reclaim). */

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

struct SdMemInfo {
  int64_t ram_total_mb = 0;
  int64_t ram_avail_mb = 0;
  int64_t swap_total_mb = 0;
  int64_t swap_free_mb = 0;
  bool valid = false;

  int64_t swap_credit_total_mb() const {
    return std::min(swap_total_mb / 2, ram_total_mb / 2);
  }
  int64_t effective_total_mb() const {
    return ram_total_mb + swap_credit_total_mb();
  }
  int64_t swap_credit_free_mb() const {
    return std::min(swap_free_mb / 2, ram_total_mb / 4);
  }
  int64_t effective_avail_mb() const {
    return ram_avail_mb + swap_credit_free_mb();
  }
  bool has_swap() const {
    return swap_total_mb >= 256;
  }
};

static inline SdMemInfo sd_read_meminfo_from(const char *path) {
  SdMemInfo info{};
  std::ifstream in(path ? path : "/proc/meminfo");
  if (!in)
    return info;
  int64_t mem_total_kb = -1;
  int64_t mem_avail_kb = -1;
  int64_t mem_free_kb = 0;
  int64_t buffers_kb = 0;
  int64_t cached_kb = 0;
  int64_t swap_total_kb = 0;
  int64_t swap_free_kb = 0;
  std::string key;
  long long kb = 0;
  std::string rest;
  while (in >> key >> kb) {
    std::getline(in, rest);
    if (kb < 0)
      kb = 0;
    if (key == "MemTotal:")
      mem_total_kb = kb;
    else if (key == "MemAvailable:")
      mem_avail_kb = kb;
    else if (key == "MemFree:")
      mem_free_kb = kb;
    else if (key == "Buffers:")
      buffers_kb = kb;
    else if (key == "Cached:")
      cached_kb = kb;
    else if (key == "SwapTotal:")
      swap_total_kb = kb;
    else if (key == "SwapFree:")
      swap_free_kb = kb;
  }
  if (mem_total_kb <= 0)
    return info;
  if (mem_avail_kb < 0)
    mem_avail_kb = mem_free_kb + buffers_kb + cached_kb;
  info.ram_total_mb = mem_total_kb / 1024;
  info.ram_avail_mb = std::max<int64_t>(0, mem_avail_kb / 1024);
  info.swap_total_mb = std::max<int64_t>(0, swap_total_kb / 1024);
  info.swap_free_mb = std::max<int64_t>(0, swap_free_kb / 1024);
  info.valid = info.ram_total_mb > 0;
  return info;
}

static inline SdMemInfo sd_read_meminfo() {
  return sd_read_meminfo_from("/proc/meminfo");
}

struct SdArtHeapPolicy {
  int initial_mb = 96;
  int min_free_mb = 12;
  int max_free_mb = 64;
  int max_mb = 512;
  int growth_limit_mb = 384;
  double target_utilization = 0.75;
  bool low_ram = false;
  int64_t ram_total_mb = 0;
  int64_t swap_total_mb = 0;
  int64_t effective_total_mb = 0;
  const char *source = "default";
};

static inline int sd_parse_env_int(const char *name, int fallback) {
  const char *raw = getenv(name);
  if (!raw || !*raw)
    return fallback;
  char *end = nullptr;
  long v = strtol(raw, &end, 10);
  if (!end || *end != '\0')
    return fallback;
  return static_cast<int>(v);
}

static inline SdArtHeapPolicy sd_compute_art_heap_policy(
    const SdMemInfo &mem, const SdArtHeapPolicy &baseline,
    bool allow_dynamic = true) {
  SdArtHeapPolicy out = baseline;
  out.ram_total_mb = mem.ram_total_mb;
  out.swap_total_mb = mem.swap_total_mb;
  out.effective_total_mb = mem.effective_total_mb();

  const char *mode_env = getenv("SAILDROID_HEAP_POLICY");
  bool static_requested = (mode_env && !strcmp(mode_env, "static"));

  if (allow_dynamic && !static_requested && mem.valid) {
    int64_t eff = mem.effective_total_mb();
    if (eff < 2500) {
      out.initial_mb = 32;
      out.min_free_mb = 4;
      out.max_free_mb = 16;
      out.max_mb = 256;
      out.target_utilization = 0.80;
    } else if (eff < 3400) {
      out.initial_mb = 48;
      out.min_free_mb = 6;
      out.max_free_mb = 24;
      out.max_mb = 384;
      out.target_utilization = 0.78;
    } else if (eff < 5200) {
      out.initial_mb = 64;
      out.min_free_mb = 8;
      out.max_free_mb = 32;
      out.max_mb = 512;
      out.target_utilization = 0.75;
    } else {
      // ART 9 (API 28) requires contiguous low_4gb mappings for its main and
      // secondary heap spaces; capping max_mb at 512MB matches standard Android
      // largeHeap limits and avoids low_4gb exhaustion on 8GB/12GB devices.
      out.initial_mb = 96;
      out.min_free_mb = 12;
      out.max_free_mb = 48;
      out.max_mb = 512;
      out.target_utilization = 0.75;
    }
    if (!mem.has_swap()) {
      // Without swap/zram cushion, keep ART free-heap margins tighter so unused
      // Java heap returns to Linux promptly instead of triggering OOM kills.
      out.max_free_mb = std::max(out.min_free_mb, (out.max_free_mb * 3) / 4);
      out.target_utilization = std::min(0.85, out.target_utilization + 0.03);
    }
    out.low_ram = (eff <= 2200);
    out.source = "dynamic-meminfo";
  }

  int env_max = sd_parse_env_int("SAILDROID_HEAP_MAX_MB", 0);
  if (env_max >= 128 && env_max <= 2048) {
    out.max_mb = env_max;
    out.source = "env-override";
  }
  int env_init = sd_parse_env_int("SAILDROID_HEAP_INITIAL_MB", 0);
  if (env_init >= 8 && env_init <= 256) {
    out.initial_mb = env_init;
  }

  out.max_mb = std::clamp(out.max_mb, 128, 2048);
  out.initial_mb = std::clamp(out.initial_mb, 2, std::min(256, out.max_mb));
  out.min_free_mb = std::clamp(out.min_free_mb, 1, 64);
  out.max_free_mb = std::clamp(out.max_free_mb, out.min_free_mb, 128);
  out.target_utilization = std::clamp(out.target_utilization, 0.10, 0.95);
  out.growth_limit_mb = (out.max_mb <= 512)
                            ? out.max_mb
                            : std::max(512, (out.max_mb * 3) / 4);
  return out;
}

struct SdHostMemoryThresholds {
  int64_t ram_total_mb = 0;
  int64_t ram_avail_mb = 0;
  int64_t swap_total_mb = 0;
  int64_t swap_free_mb = 0;
  int64_t effective_avail_mb = 0;
  int64_t trim_floor_mb = 750;
  int64_t tombstone_floor_mb = 420;
  int64_t critical_ram_floor_mb = 220;
  int64_t zygote_min_mem_mb = 380;
  int64_t zygote_reclaim_mb = 350;
};

static inline SdHostMemoryThresholds
sd_compute_host_memory_thresholds(const SdMemInfo &mem) {
  SdHostMemoryThresholds t{};
  if (!mem.valid) {
    t.ram_total_mb = 4096;
    t.ram_avail_mb = 4096;
    t.effective_avail_mb = 4096;
    return t;
  }
  t.ram_total_mb = mem.ram_total_mb;
  t.ram_avail_mb = mem.ram_avail_mb;
  t.swap_total_mb = mem.swap_total_mb;
  t.swap_free_mb = mem.swap_free_mb;
  t.effective_avail_mb = mem.effective_avail_mb();

  int64_t base_trim = std::clamp<int64_t>((mem.ram_total_mb * 12) / 100, 384, 1536);
  int64_t base_tomb = std::clamp<int64_t>((mem.ram_total_mb * 6) / 100, 220, 768);
  int64_t base_zmin = std::clamp<int64_t>((mem.ram_total_mb * 6) / 100, 220, 512);
  int64_t base_zrec = std::clamp<int64_t>((mem.ram_total_mb * 5) / 100, 180, 420);

  if (!mem.has_swap()) {
    // Zero swap: trim and hibernate background apps slightly earlier to keep
    // physical RAM headroom clear of the kernel OOM killer.
    base_trim = (base_trim * 115) / 100;
    base_tomb = (base_tomb * 115) / 100;
  } else if (mem.swap_free_mb >= 512) {
    // Active swap/zram headroom: keep frozen background apps resident longer.
    base_trim = std::max<int64_t>(320, (base_trim * 85) / 100);
    base_tomb = std::max<int64_t>(180, (base_tomb * 85) / 100);
  }

  t.trim_floor_mb = base_trim;
  t.tombstone_floor_mb = std::min(base_tomb, t.trim_floor_mb - 64);
  t.critical_ram_floor_mb = std::clamp<int64_t>(t.tombstone_floor_mb / 2, 160, 280);
  t.zygote_min_mem_mb = base_zmin;
  t.zygote_reclaim_mb = std::min(base_zrec, t.zygote_min_mem_mb);
  return t;
}

// Foreground running trim level (Android ComponentCallbacks2 constants):
//   0  -> sufficient headroom, no foreground trim needed
//   10 -> TRIM_MEMORY_RUNNING_LOW
//   15 -> TRIM_MEMORY_RUNNING_CRITICAL
static inline int sd_foreground_trim_level(const SdHostMemoryThresholds &t) {
  if (t.ram_avail_mb < t.critical_ram_floor_mb ||
      t.effective_avail_mb < t.tombstone_floor_mb) {
    return 15;
  }
  if (t.effective_avail_mb < t.trim_floor_mb) {
    return 10;
  }
  return 0;
}

struct SdFgTrimState {
  int64_t last_trim_us = 0;
  int64_t last_avail_mb = 0;
  int last_level = 0;
  int streak = 0;
};

struct SdFgTrimConfig {
  int64_t low_cooldown_us = 60LL * 1000 * 1000;
  int64_t critical_cooldown_us = 30LL * 1000 * 1000;
  int64_t escalate_cooldown_us = 5LL * 1000 * 1000;
  int64_t low_max_cooldown_us = 300LL * 1000 * 1000;
  int64_t critical_max_cooldown_us = 120LL * 1000 * 1000;
  int64_t hysteresis_mb = 64;
  int64_t low_drop_reset_mb = 48;
  int64_t critical_drop_reset_mb = 24;
};

static inline bool sd_should_dispatch_fg_trim(SdFgTrimState &st,
                                              const SdHostMemoryThresholds &t,
                                              int level, int64_t now_us,
                                              const SdFgTrimConfig &cfg,
                                              bool *out_reset_streak) {
  if (out_reset_streak)
    *out_reset_streak = false;
  if (level <= 0) {
    if (st.last_level > 0 &&
        t.effective_avail_mb >= t.trim_floor_mb + cfg.hysteresis_mb &&
        t.ram_avail_mb >= t.critical_ram_floor_mb + (cfg.hysteresis_mb / 2)) {
      st.last_level = 0;
      st.streak = 0;
    }
    return false;
  }
  if (level == 10 && st.last_level >= 15 &&
      t.effective_avail_mb >= t.tombstone_floor_mb + cfg.hysteresis_mb &&
      t.ram_avail_mb >= t.critical_ram_floor_mb + (cfg.hysteresis_mb / 2)) {
    st.last_level = 10;
    st.streak = 0;
  }
  if (st.last_trim_us <= 0) {
    if (out_reset_streak)
      *out_reset_streak = true;
    return true;
  }
  int64_t elapsed_us = (now_us > st.last_trim_us) ? (now_us - st.last_trim_us) : 0;
  if (level > st.last_level) {
    int64_t gap = cfg.escalate_cooldown_us;
    if (level >= 15 && t.ram_avail_mb < t.critical_ram_floor_mb) {
      gap = std::min<int64_t>(gap, 2LL * 1000 * 1000);
    }
    if (elapsed_us < gap)
      return false;
    if (out_reset_streak)
      *out_reset_streak = true;
    return true;
  }
  int64_t drop_thresh =
      (level >= 15) ? cfg.critical_drop_reset_mb : cfg.low_drop_reset_mb;
  bool worsened =
      (st.last_avail_mb > 0 && (st.last_avail_mb - t.ram_avail_mb) >= drop_thresh);
  int64_t base = (level >= 15) ? cfg.critical_cooldown_us : cfg.low_cooldown_us;
  int64_t cap = std::max(
      base, (level >= 15) ? cfg.critical_max_cooldown_us : cfg.low_max_cooldown_us);
  int shift = worsened ? 0 : std::clamp(st.streak - 1, 0, 4);
  int64_t cooldown = (base > (cap >> shift)) ? cap : (base << shift);
  if (elapsed_us < cooldown)
    return false;
  if (worsened && out_reset_streak)
    *out_reset_streak = true;
  return true;
}

static inline void sd_record_fg_trim(SdFgTrimState &st, int level,
                                     int64_t avail_mb, int64_t now_us,
                                     bool reset_streak) {
  st.last_trim_us = now_us;
  st.last_avail_mb = avail_mb;
  if (reset_streak || level > st.last_level)
    st.streak = 1;
  else
    st.streak = std::min(st.streak + 1, 16);
  if (level > st.last_level)
    st.last_level = level;
}
