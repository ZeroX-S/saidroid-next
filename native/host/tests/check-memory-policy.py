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

int main() {
  unsetenv("SAILDROID_HEAP_POLICY");
  unsetenv("SAILDROID_HEAP_MAX_MB");
  unsetenv("SAILDROID_HEAP_INITIAL_MB");

  SdArtHeapPolicy base{};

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

  // 3. 4 GB RAM, no swap -> 512 MB max, tighter free margin.
  auto p4 = sd_compute_art_heap_policy(make_mem(3900, 1200, 0, 0), base);
  assert(p4.max_mb == 512);
  assert(p4.growth_limit_mb == 512);
  assert(p4.max_free_mb == 24);

  // 4. 4 GB RAM + 4 GB zram swap -> effective 5850 MB -> 640 MB max.
  auto p4z = sd_compute_art_heap_policy(make_mem(3900, 1200, 4096, 3000), base);
  assert(p4z.max_mb == 640);
  assert(p4z.max_free_mb == 48);

  // 5. 8 GB RAM + 4 GB zram -> effective 10000 MB -> 1024 MB max.
  auto p8z = sd_compute_art_heap_policy(make_mem(7800, 3000, 4096, 3500), base);
  assert(p8z.max_mb == 1024);

  // 6. Redmi Note 12 Turbo (12 GB RAM, 0 swap: 11165 MB RAM) -> 1024 MB max, tighter target 0.78.
  auto p12 = sd_compute_art_heap_policy(make_mem(11165, 2000, 0, 0), base);
  assert(p12.max_mb == 1024);
  assert(p12.growth_limit_mb == 768);
  assert(p12.initial_mb == 128);
  assert(p12.max_free_mb == 48);
  assert(std::fabs(p12.target_utilization - 0.78) < 0.001);

  // 7. 16 GB RAM -> 1536 MB max.
  auto p16 = sd_compute_art_heap_policy(make_mem(15800, 6000, 4096, 4096), base);
  assert(p16.max_mb == 1536);
  assert(p16.growth_limit_mb == 1152);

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
        subprocess.run([
            'g++', '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
            '-I', str(repo / 'native/host'),
            str(src), '-o', str(exe),
        ], check=True)
        out = subprocess.check_output([str(exe)], text=True).strip()
        assert 'MEMORY_POLICY=PASS|' in out, out
        print(out)


if __name__ == '__main__':
    main()
