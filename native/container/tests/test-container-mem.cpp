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
  assert(b_act.reclaim_mb == 0);

  auto b_idle = compute_container_budget(h12, 3200, true, auto_cfg);
  assert(b_idle.high_mb < b_act.high_mb);
  assert(b_idle.android_factor == "MODERATE");
  assert(b_idle.kill_cached && b_idle.reclaim_mb >= 128);

  // Under host RAM pressure (only 300 MB host RAM free, 200 MB swap free)
  SdMemInfo h_tight{11264, 300, 2048, 200, true};
  auto b_crit = compute_container_budget(h_tight, 4200, false, auto_cfg);
  assert(b_crit.android_factor == "CRITICAL");
  assert(b_crit.kill_cached && b_crit.reclaim_mb >= 128);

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

  std::cout << "CONTAINER_MEM_GOVERNOR=PASS|auto=ok|idle_reclaim=ok|pressure=ok|manual=ok|psi=ok\n";
  return 0;
}
