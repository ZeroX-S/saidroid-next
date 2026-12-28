// Unit test for pure C++17 container-mem.hpp dynamic memory governor.
#include "../container-mem.hpp"
#include <cassert>
#include <filesystem>
#include <iostream>

int main() {
  using namespace saildroid::cmem;

  // 1. 12GB host + 2GB zram: active vs idle vs host pressure
  SdMemInfo h12{11264, 5200, 2048, 1600, true};
  MemoryPolicyConfig auto_cfg;
  auto b_act = compute_container_budget(h12, 2200, false, auto_cfg);
  assert(b_act.android_factor == "NORMAL");
  assert(b_act.high_mb >= 4000 && b_act.max_mb > b_act.high_mb);
  assert(b_act.reclaim_mb == 0 && !b_act.kill_cached);

  // High container RSS in healthy foreground proactively sweeps empty CEM zombies
  // without ratcheting memory.high or forcing kernel reclaim stalls.
  auto b_heavy = compute_container_budget(h12, 4200, false, auto_cfg);
  assert(b_heavy.android_factor == "NORMAL");
  assert(b_heavy.high_mb >= 4700 && b_heavy.reclaim_mb == 0 && b_heavy.kill_cached);

  auto b_idle = compute_container_budget(h12, 3200, true, auto_cfg);
  assert(b_idle.high_mb < b_act.high_mb);
  assert(b_idle.android_factor == "MODERATE");
  assert(b_idle.kill_cached && b_idle.reclaim_mb >= 128);

  // Under host RAM pressure (only 300 MB host RAM free, 200 MB swap free)
  SdMemInfo h_tight{11264, 300, 2048, 200, true};
  auto b_crit = compute_container_budget(h_tight, 4200, false, auto_cfg);
  assert(b_crit.android_factor == "CRITICAL");
  assert(b_crit.kill_cached && b_crit.reclaim_mb >= 128);

  // 1b. High-watermark kernel regression (MemFree > MemAvailable) & anti-ratchet guarantee:
  // A 12 GB phone with 3.5 GB MemFree + 3.2 GB Cached must NEVER ratchet memory.high down
  // onto container_cur_mb even when /proc/meminfo MemAvailable subtracts multi-GB watermarks.
  {
    auto wm_file = std::filesystem::temp_directory_path() / "sd-test-watermark-meminfo.txt";
    std::ofstream out(wm_file);
    out << "MemTotal:       11241028 kB\n"
        << "MemFree:         3575884 kB\n"
        << "MemAvailable:    1289932 kB\n"
        << "Buffers:          117372 kB\n"
        << "Cached:          3279748 kB\n"
        << "SwapTotal:       2097148 kB\n"
        << "SwapFree:          68000 kB\n";
    out.close();
    SdMemInfo h_wm = sd_read_meminfo_from(wm_file.c_str());
    std::filesystem::remove(wm_file);
    assert(h_wm.valid && h_wm.ram_avail_mb >= 4000);
    auto b_wm = compute_container_budget(h_wm, 1276, false, auto_cfg);
    assert(b_wm.android_factor == "NORMAL");
    assert(b_wm.high_mb >= 4000 && b_wm.reclaim_mb == 0);
  }
  {
    // Even if host_avail is just above trim_floor, healthy foreground never ratchets memory.high
    // down onto container_cur_mb (avoiding synchronous kernel throttle death spiral).
    SdMemInfo h_edge{10977, 1350, 2048, 600, true};
    auto b_edge = compute_container_budget(h_edge, 1200, false, auto_cfg);
    assert(b_edge.android_factor == "NORMAL");
    assert(b_edge.high_mb >= 3800 && b_edge.reclaim_mb == 0);
  }

  // 2. Manual limit override (2048 MB) dynamically tightens high/max & triggers reclaim
  MemoryPolicyConfig man_cfg;
  man_cfg.mode = "manual";
  man_cfg.limit_mb = 2048;
  auto b_man = compute_container_budget(h12, 2800, false, man_cfg);
  assert(b_man.max_mb == 2048);
  assert(b_man.high_mb < 2048 && b_man.reclaim_mb >= 128);
  assert(b_man.android_factor == "CRITICAL");

  // 3. Low-RAM 4GB device dynamic Dalvik props scaling
  SdMemInfo h4{4096, 1500, 1024, 900, true};
  auto dp4 = compute_container_dalvik_props(h4);
  auto dp12 = compute_container_dalvik_props(h12);
  assert(dp4.growth_limit_mb < dp12.growth_limit_mb);
  assert(dp4.heap_size_mb < dp12.heap_size_mb);

  // 4. Config persistence round-trip
  auto tmp = std::filesystem::temp_directory_path() / "sd-test-cmem.json";
  assert(save_memory_config(man_cfg, tmp));
  auto loaded = load_memory_config(tmp);
  assert(loaded.mode == "manual" && loaded.limit_mb == 2048);
  std::filesystem::remove(tmp);

  // 5. PSI memory.pressure & cpu.stat parsing
  const std::string sample_psi =
      "some avg10=1.25 avg60=0.50 avg300=0.10 total=9999\n"
      "full avg10=0.40 avg60=0.15 avg300=0.05 total=4444\n";
  auto psi = parse_memory_pressure(sample_psi);
  assert(psi.some_avg10 > 1.24 && psi.some_avg10 < 1.26);
  assert(psi.full_avg10 > 0.39 && psi.full_avg10 < 0.41);

  const std::string sample_cpu = "usage_usec 20268601\nuser_usec 14693369\n";
  assert(parse_cpu_stat_usage_usec(sample_cpu) == 20268601);

  // 6. cgroup v2 memory.stat breakdown (anon + kernel = working_set vs reclaimable file cache)
  const std::string sample_mstat =
      "anon 1329594368\n"
      "file 4270850048\n"
      "kernel 133169152\n"
      "shmem 25165824\n";
  auto ms = parse_memory_stat(sample_mstat);
  assert(ms.anon_mb == 1268 && ms.file_mb == 4073 && ms.kernel_mb == 127 && ms.shmem_mb == 24);
  assert(ms.working_set_mb() == 1395);

  std::cout << "CONTAINER_MEM_GOVERNOR=PASS|auto=ok|idle_reclaim=ok|pressure=ok|manual=ok|psi=ok|mstat=ok\n";
  return 0;
}
