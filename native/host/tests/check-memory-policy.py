#!/usr/bin/env python3
"""Verify dynamic RAM + Swap adaptive ART heap & host-manager memory policy."""
from pathlib import Path
import subprocess
import tempfile

HARNESS = r'''
#include "host-memory-policy.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>
#include <map>
#include <cstdlib>
#include <fstream>
#include <string>

static SdMemInfo make_mem(int64_t ram_mb, int64_t avail_mb, int64_t swap_mb, int64_t swap_free_mb) {
  SdMemInfo m{};
  m.ram_total_mb = ram_mb;
  m.ram_avail_mb = avail_mb;
  m.swap_total_mb = swap_mb;
  m.swap_free_mb = swap_free_mb;
  m.valid = true;
  return m;
}

extern "C" int sd_import_host_memory_properties(void *);
static std::map<std::string, std::string> values;
extern "C" int bionic___system_property_set(const char *k, const char *v) {
  values[k] = v;
  return 0;
}

int main() {
  unsetenv("SAILDROID_HEAP_POLICY");
  unsetenv("SAILDROID_HEAP_MAX_MB");
  unsetenv("SAILDROID_HEAP_INITIAL_MB");

  SdArtHeapPolicy base{};

  for (const char *key : {"SAILDROID_EFFECTIVE_HEAP_MAX_MB", "SAILDROID_EFFECTIVE_HEAP_GROWTH_MB",
                          "SAILDROID_EFFECTIVE_HEAP_START_MB", "SAILDROID_EFFECTIVE_LOW_RAM"})
    unsetenv(key);
  setenv("SAILDROID_QUIET_PROPERTY_LOG", "1", 1);
  void *backend = dlopen(nullptr, RTLD_NOW);
  for (int ram : {2048, 2200, 2201, 2499, 2500, 3399, 3400, 4096, 5199, 5200,
                  6144, 8192, 12288, 16384}) {
    for (int swap : {0, 2048, 8192}) {
      std::ofstream("meminfo") << "MemTotal: " << ram * 1024 << " kB\nSwapTotal: "
                               << swap * 1024 << " kB\n";
      auto heap = sd_compute_art_heap_policy(sd_read_meminfo_from("meminfo"), base);
      assert(heap.max_mb <= 512);
      values.clear();
      assert(sd_import_host_memory_properties(backend) == 1);
      assert(values.at("dalvik.vm.heapsize") == std::to_string(heap.max_mb) + "m");
      assert(values.at("dalvik.vm.heapgrowthlimit") == std::to_string(heap.growth_limit_mb) + "m");
      assert(values.at("dalvik.vm.heapstartsize") == std::to_string(heap.initial_mb) + "m");
      assert(values.at("ro.config.low_ram") == (heap.low_ram ? "true" : "false"));
    }
  }
  dlclose(backend);

  // 1. Low-RAM 2 GB device, no swap -> 256 MB max, low_ram=true, tighter target.
  auto p2 = sd_compute_art_heap_policy(make_mem(1950, 600, 0, 0), base);
  assert(p2.max_mb == 256);
  assert(p2.low_ram == true);
  assert(std::fabs(p2.target_utilization - 0.83) < 0.001);
  assert(p2.max_free_mb == 12);

  // 2. 2 GB RAM + 2 GB zram swap -> effective 2950 MB -> 384 MB max, low_ram=false.
  auto p2z = sd_compute_art_heap_policy(make_mem(1950, 600, 2048, 1500), base);
  assert(p2z.max_mb == 384);
  assert(p2z.low_ram == false);
  assert(std::fabs(p2z.target_utilization - 0.78) < 0.001);

  // 3. 4 GB RAM, no swap -> 512 MB max, tighter free margin (including 3598 MB usable).
  auto p4 = sd_compute_art_heap_policy(make_mem(3900, 1200, 0, 0), base);
  assert(p4.max_mb == 512);
  assert(p4.growth_limit_mb == 512);
  assert(p4.max_free_mb == 24);
  auto p4u = sd_compute_art_heap_policy(make_mem(3598, 1200, 0, 0), base);
  assert(p4u.min_free_mb == 8);
  assert(p4u.max_free_mb == 24);
  assert(std::fabs(p4u.target_utilization - 0.78) < 0.001);

  // 4. 4 GB RAM + 4 GB zram swap -> effective 5850 MB -> capped at 512 MB for ART low_4gb mmap.
  auto p4z = sd_compute_art_heap_policy(make_mem(3900, 1200, 4096, 3000), base);
  assert(p4z.max_mb == 512);
  assert(p4z.growth_limit_mb == 512);
  assert(p4z.initial_mb == 96);
  assert(p4z.max_free_mb == 48);

  // 5. 8 GB RAM + 4 GB zram -> effective 10000 MB -> capped at 512 MB for low_4gb safety.
  auto p8z = sd_compute_art_heap_policy(make_mem(7800, 3000, 4096, 3500), base);
  assert(p8z.max_mb == 512);
  assert(p8z.growth_limit_mb == 512);

  // 6. 12 GB RAM, no swap -> capped at 512 MB, tighter target 0.78.
  auto p12 = sd_compute_art_heap_policy(make_mem(11165, 2000, 0, 0), base);
  assert(p12.max_mb == 512);
  assert(p12.growth_limit_mb == 512);
  assert(p12.initial_mb == 96);
  assert(p12.max_free_mb == 36);
  assert(std::fabs(p12.target_utilization - 0.78) < 0.001);

  // 7. 16 GB RAM -> capped at 512 MB (prevents low_4gb mmap failure on 12GB/16GB devices).
  auto p16 = sd_compute_art_heap_policy(make_mem(15800, 6000, 4096, 4096), base);
  assert(p16.max_mb == 512);
  assert(p16.growth_limit_mb == 512);

  // 8. Env override & static opt-out.
  setenv("SAILDROID_HEAP_MAX_MB", "896", 1);
  auto p_ov = sd_compute_art_heap_policy(make_mem(11165, 2000, 0, 0), base);
  assert(p_ov.max_mb == 896);
  assert(std::string(p_ov.source) == "env-override");
  unsetenv("SAILDROID_HEAP_MAX_MB");

  setenv("SAILDROID_HEAP_POLICY", "static", 1);
  auto p_st = sd_compute_art_heap_policy(make_mem(11165, 2000, 0, 0), base);
  assert(p_st.max_mb == base.max_mb);
  unsetenv("SAILDROID_HEAP_POLICY");

  // 9. Host-manager thresholds adapt to RAM and swap cushion.
  auto t_noswap = sd_compute_host_memory_thresholds(make_mem(11165, 1800, 0, 0));
  auto t_swap = sd_compute_host_memory_thresholds(make_mem(11165, 1800, 4096, 3000));
  assert(t_noswap.trim_floor_mb > t_swap.trim_floor_mb);
  assert(t_noswap.tombstone_floor_mb > t_swap.tombstone_floor_mb);
  assert(t_swap.effective_avail_mb > t_noswap.effective_avail_mb);

  auto t_small = sd_compute_host_memory_thresholds(make_mem(2048, 400, 1024, 700));
  assert(t_small.zygote_min_mem_mb < t_noswap.zygote_min_mem_mb);
  assert(t_small.trim_floor_mb < t_noswap.trim_floor_mb);

  // 9b. Foreground running trim level escalation (0 -> 10 RUNNING_LOW -> 15 RUNNING_CRITICAL).
  auto t_ok = sd_compute_host_memory_thresholds(make_mem(3598, 900, 0, 0));
  assert(sd_foreground_trim_level(t_ok) == 0);
  auto t_low = sd_compute_host_memory_thresholds(make_mem(3598, 350, 0, 0));
  assert(sd_foreground_trim_level(t_low) == 10);
  auto t_crit = sd_compute_host_memory_thresholds(make_mem(3598, 120, 0, 0));
  assert(sd_foreground_trim_level(t_crit) == 15);
  auto t_swap_crit_ram = sd_compute_host_memory_thresholds(make_mem(3598, 120, 2048, 1500));
  assert(sd_foreground_trim_level(t_swap_crit_ram) == 15);

  // 9c. Foreground trim hysteresis, escalation gap, backoff, and deterioration reset.
  {
    SdFgTrimState st{};
    SdFgTrimConfig cfg{};
    const int64_t S = 1000LL * 1000;
    bool reset = false;
    // Initial low pressure (350 MB < 495 MB trim_floor on 3598 MB no-swap) dispatches immediately.
    assert(sd_should_dispatch_fg_trim(st, t_low, 10, 100 * S, cfg, &reset));
    assert(reset);
    sd_record_fg_trim(st, 10, t_low.ram_avail_mb, 100 * S, reset);
    assert(st.last_level == 10 && st.streak == 1);

    // Fluctuating just above trim_floor (+20 MB < 64 MB hysteresis) must NOT reset last_level.
    auto t_hyst = sd_compute_host_memory_thresholds(make_mem(3598, t_low.trim_floor_mb + 20, 0, 0));
    assert(!sd_should_dispatch_fg_trim(st, t_hyst, 0, 103 * S, cfg, &reset));
    assert(st.last_level == 10);
    // Dropping back to 10 right after must still obey 60s cooldown.
    assert(!sd_should_dispatch_fg_trim(st, t_low, 10, 115 * S, cfg, &reset));
    assert(!sd_should_dispatch_fg_trim(st, t_low, 10, 159 * S, cfg, &reset));
    assert(sd_should_dispatch_fg_trim(st, t_low, 10, 160 * S, cfg, &reset));
    assert(!reset);
    sd_record_fg_trim(st, 10, t_low.ram_avail_mb, 160 * S, reset);
    assert(st.streak == 2);

    // Steady level 10 backs off to 120s.
    assert(!sd_should_dispatch_fg_trim(st, t_low, 10, 220 * S, cfg, &reset));
    assert(!sd_should_dispatch_fg_trim(st, t_low, 10, 279 * S, cfg, &reset));
    // Dropping by >= 48 MB (350 -> 295) resets backoff back to base 60s.
    auto t_low_worse = sd_compute_host_memory_thresholds(make_mem(3598, 295, 0, 0));
    assert(sd_should_dispatch_fg_trim(st, t_low_worse, 10, 220 * S, cfg, &reset));
    assert(reset);
    sd_record_fg_trim(st, 10, t_low_worse.ram_avail_mb, 220 * S, reset);
    assert(st.streak == 1);

    // Escalation 10 -> 15 enforces 5s gap (unless physical RAM < critical_ram_floor_mb -> 2s).
    auto t_crit_soft = sd_compute_host_memory_thresholds(make_mem(3598, 240, 0, 0));
    assert(sd_foreground_trim_level(t_crit_soft) == 15);
    assert(!sd_should_dispatch_fg_trim(st, t_crit_soft, 15, 224 * S, cfg, &reset));
    assert(sd_should_dispatch_fg_trim(st, t_crit_soft, 15, 225 * S, cfg, &reset));
    assert(reset);
    sd_record_fg_trim(st, 15, t_crit_soft.ram_avail_mb, 225 * S, reset);
    assert(st.last_level == 15 && st.streak == 1);

    // Bouncing 15 -> 10 (inside tombstone_floor + 64) -> 15 does NOT bypass 30s critical cooldown.
    auto t_crit_hyst = sd_compute_host_memory_thresholds(make_mem(3598, t_low.tombstone_floor_mb + 20, 0, 0));
    assert(!sd_should_dispatch_fg_trim(st, t_crit_hyst, 10, 230 * S, cfg, &reset));
    assert(st.last_level == 15);
    assert(!sd_should_dispatch_fg_trim(st, t_crit_soft, 15, 235 * S, cfg, &reset));
    assert(sd_should_dispatch_fg_trim(st, t_crit_soft, 15, 255 * S, cfg, &reset));
    sd_record_fg_trim(st, 15, t_crit_soft.ram_avail_mb, 255 * S, false);
    assert(st.streak == 2);
    // Steady level 15 backs off to 60s.
    assert(!sd_should_dispatch_fg_trim(st, t_crit_soft, 15, 314 * S, cfg, &reset));

    // Full recovery past trim_floor + 64 resets last_level and streak.
    auto t_recovered = sd_compute_host_memory_thresholds(make_mem(3598, t_low.trim_floor_mb + 80, 0, 0));
    assert(!sd_should_dispatch_fg_trim(st, t_recovered, 0, 320 * S, cfg, &reset));
    assert(st.last_level == 0 && st.streak == 0);

    // Physical RAM emergency (< critical_ram_floor_mb) escalates after 2s.
    assert(sd_should_dispatch_fg_trim(st, t_low, 10, 400 * S, cfg, &reset));
    sd_record_fg_trim(st, 10, t_low.ram_avail_mb, 400 * S, reset);
    assert(!sd_should_dispatch_fg_trim(st, t_crit, 15, 401 * S, cfg, &reset));
    assert(sd_should_dispatch_fg_trim(st, t_crit, 15, 402 * S, cfg, &reset));
  }

  // 10. Real /proc/meminfo parser test.
  {
    std::string fake = "/tmp/sd-fake-meminfo.txt";
    std::ofstream out(fake);
    out << "MemTotal:       11433260 kB\n"
        << "MemFree:          512000 kB\n"
        << "MemAvailable:    2048000 kB\n"
        << "SwapTotal:       4194304 kB\n"
        << "SwapFree:        3145728 kB\n";
    out.close();
    auto parsed = sd_read_meminfo_from(fake.c_str());
    assert(parsed.valid);
    assert(parsed.ram_total_mb == 11165);
    assert(parsed.ram_avail_mb == 2000);
    assert(parsed.swap_total_mb == 4096);
    assert(parsed.swap_free_mb == 3072);
    remove(fake.c_str());
  }

  printf("MEMORY_POLICY=PASS|2g=%d|2g_swap=%d|4g=%d|4g_swap=%d|12g_noswap=%d|16g=%d\n",
         p2.max_mb, p2z.max_mb, p4.max_mb, p4z.max_mb, p12.max_mb, p16.max_mb);
  return 0;
}
'''


def main() -> None:
    repo = Path(__file__).resolve().parents[3]
    with tempfile.TemporaryDirectory(prefix='sd-mem-policy-') as tmp:
        tmp_path = Path(tmp)
        src = tmp_path / 'harness.cpp'
        src.write_text(HARNESS, encoding='utf-8')
        exe = tmp_path / 'mem_policy'
        obj = tmp_path / 'properties.o'
        subprocess.run(['gcc', '-O2', '-DSD_HOST_MEMINFO_FILE="meminfo"', '-c',
                        repo / 'native/compat/runtime-hardware-properties.c', '-o', obj], check=True)
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
            '-I', str(repo / 'native/host'),
            str(src), obj, '-rdynamic', '-ldl', '-o', str(exe),
        ], check=True)
        out = subprocess.check_output([str(exe)], text=True, cwd=tmp_path).strip()
        assert 'MEMORY_POLICY=PASS|' in out, out
        print(out)


if __name__ == '__main__':
    main()
