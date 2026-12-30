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

  // 7. Topology-driven CPU / thermal QoS planner (launch boost vs steady-state sweet-spot,
  //    valid cgroup v2 0..100 uclamp percentages, prime-core shedding, uniform CPU fallback)
  {
    SdCpuTopology tri{};
    for (int c = 0; c < 8; ++c) CPU_SET(c, &tri.all_online);
    for (int c = 0; c < 4; ++c) CPU_SET(c, &tri.little);
    for (int c = 4; c < 7; ++c) CPU_SET(c, &tri.mid);
    for (int c = 0; c < 7; ++c) CPU_SET(c, &tri.bg_mask);  // mirrors sched-policy.hpp little|mid
    CPU_SET(7, &tri.big);
    tri.uniform = false;

    auto q_boost = compute_cpu_qos_plan(tri, false, 0, true);
    assert(q_boost.tier == "foreground_boost" && q_boost.cpuset == "0-7" &&
           q_boost.uclamp_max_pct == "max");

    // Transient thermal_level=1 die blip must NOT cancel 3s launch_boost; thermal_level>=2 overrides
    auto q_boost_t1 = compute_cpu_qos_plan(tri, false, 1, true);
    assert(q_boost_t1.tier == "foreground_boost" && q_boost_t1.cpuset == "0-7" &&
           q_boost_t1.uclamp_min_pct == "55");
    auto q_boost_t2 = compute_cpu_qos_plan(tri, false, 2, true);
    assert(q_boost_t2.tier == "thermal_moderate" && q_boost_t2.cpuset == "0-6");

    auto q_fg = compute_cpu_qos_plan(tri, false, 0, false);
    assert(q_fg.tier == "foreground" && q_fg.cpuset == "0-6" && q_fg.uclamp_max_pct == "max" &&
           q_fg.cpu_max == "max 100000");

    auto q_t1 = compute_cpu_qos_plan(tri, false, 1, false);
    assert(q_t1.tier == "thermal_light" && q_t1.cpuset == "0-6" && q_t1.uclamp_max_pct == "82" &&
           q_t1.cpu_max == "max 100000");

    auto q_t2 = compute_cpu_qos_plan(tri, false, 2, false);
    assert(q_t2.tier == "thermal_moderate" && q_t2.cpuset == "0-6" && q_t2.uclamp_max_pct == "60" &&
           q_t2.cpu_max == "450000 100000");

    auto q_t3 = compute_cpu_qos_plan(tri, false, 3, false);
    assert(q_t3.tier == "thermal_severe" && q_t3.cpuset == "0-6" && q_t3.uclamp_max_pct == "48" &&
           q_t3.cpu_max == "300000 100000");

    auto q_t4 = compute_cpu_qos_plan(tri, false, 4, false);
    assert(q_t4.tier == "thermal_critical" && q_t4.cpuset == "0-3" && q_t4.uclamp_max_pct == "38");

    auto q_bg = compute_cpu_qos_plan(tri, true, 0, true);
    assert(q_bg.tier == "background" && q_bg.cpuset == "0-3" && q_bg.uclamp_max_pct == "50" &&
           q_bg.cpu_max == "200000 100000");

    // Uniform 4-core CPU fallback (little/mid/big empty)
    SdCpuTopology uni{};
    for (int c = 0; c < 4; ++c) {
      CPU_SET(c, &uni.all_online);
      CPU_SET(c, &uni.bg_mask);
    }
    uni.uniform = true;
    auto q_uni_fg = compute_cpu_qos_plan(uni, false, 0, false);
    assert(q_uni_fg.cpuset == "0-3" && q_uni_fg.uclamp_max_pct == "max");
    auto q_uni = compute_cpu_qos_plan(uni, false, 2, false);
    assert(q_uni.cpuset == "0-3" && q_uni.uclamp_max_pct == "60");

    // Clean APK page cache (cur=4400 MB, working_set=900 MB) must NOT falsely trigger kill_cached
    auto b_clean_cache = compute_container_budget(h12, 4400, false, auto_cfg, 900);
    assert(b_clean_cache.android_factor == "NORMAL" && !b_clean_cache.kill_cached &&
           b_clean_cache.high_mb >= 4900);
  }

  // 8. Per-app sub-cgroup background freezer cmdline extraction & audio/nav safety rules
  {
    assert(sanitize_app_cgroup_name("org.example.video") == "app-org.example.video");
    assert(sanitize_app_cgroup_name("../evil").empty());
    assert(extract_android_base_pkg_from_cmdline(
               std::string("org.example.video:player\0--arg", 30)) == "org.example.video");
    assert(extract_android_base_pkg_from_cmdline("/system/bin/surfaceflinger").empty());
    assert(extract_android_base_pkg_from_cmdline("com.android.systemui").empty());
    assert(extract_android_base_pkg_from_cmdline("org.saildroid.ime").empty());

    BgFreezeSnapshot snap;
    snap.fg_pkg = "org.example.reader";
    snap.fg_age_ms = 5000;
    snap.candidate_bg_pkgs = {"org.example.video", "org.example.music", "org.example.chat"};
    snap.exempt_pkgs = {"org.example.chat"};

    // Parked background app (oom_score_adj=700) freezes cleanly
    assert(should_freeze_background_app("org.example.video", 700, snap));
    // Foreground app & TOP_APP (<100) NEVER freeze
    assert(!should_freeze_background_app("org.example.reader", 700, snap));
    assert(!should_freeze_background_app("org.example.video", 0, snap));
    // Whitelisted app NEVER freezes
    assert(!should_freeze_background_app("org.example.chat", 700, snap));
    // Perceptible background music player (oom_score_adj=200) stays alive ONLY while audio_active
    snap.audio_active = true;
    assert(!should_freeze_background_app("org.example.music", 200, snap));
    assert(should_freeze_background_app("org.example.video", 700, snap));  // silent parked app still freezes!
    snap.audio_active = false;
    assert(should_freeze_background_app("org.example.music", 200, snap));  // paused -> freezes!
    // Post-switch 3s grace window blocks premature freezing when an active fg_pkg exists
    snap.fg_age_ms = 1500;
    assert(!should_freeze_background_app("org.example.video", 700, snap));
    // Tracked Switcher app still executing onPause/onStop (oom_score_adj=250 < 700, !stop_settled)
    // MUST NOT freeze before 12s STOP_TIMEOUT, even if fg_pkg is empty (Home/Switcher minimize),
    // preventing 10s ActivityTaskManager `Activity stop timeout` stalls!
    snap.fg_age_ms = 5000;
    assert(!should_freeze_background_app("org.example.video", 250, snap, false, 4000));
    assert(should_freeze_background_app("org.example.video", 250, snap, true, 700));
    assert(should_freeze_background_app("org.example.video", 250, snap, false, 12500));
    // Untracked orphan background apps freeze immediately when freeze_untracked_orphans=true
    snap.fg_age_ms = 4000;
    assert(!should_freeze_background_app("com.orphan.widget", 250, snap));
    snap.freeze_untracked_orphans = true;
    assert(should_freeze_background_app("com.orphan.widget", 250, snap));
    // When fg_pkg is empty (all apps minimized), freeze_untracked_orphans applies without 3s wait,
    // while newly minimized tracked Switcher apps still wait for stop_settled / 3s grace!
    snap.fg_pkg.clear();
    snap.fg_age_ms = 200;
    assert(should_freeze_background_app("com.orphan.widget", 250, snap));
    assert(!should_freeze_background_app("org.example.video", 700, snap, false, 200));
    assert(should_freeze_background_app("org.example.video", 700, snap, true, 200));
  }

  // 8. 4-Tier LRU Task-Preserving Cold Eviction & packages.list UID Mapping across 18 apps
  {
    auto cat = parse_packages_list_catalog(
        "com.android.systemui 10107 0 /data/user/0/com.android.systemui platform:privapp:targetSdkVersion=33 none 0 33 1 @system\n"
        "com.android.providers.media.module 10121 0 /data/user/0/com.android.providers.media.module media:privapp:targetSdkVersion=33 1065 0 33 1 @system\n"
        "org.vendor.romconfig 10109 0 /data/user/0/org.vendor.romconfig platform:targetSdkVersion=33 none 0 33 1 @system\n"
        "org.saildroid.ime 10128 0 /data/user/0/org.saildroid.ime default:privapp:targetSdkVersion=29 3003 0 4 1 @system\n"
        "com.google.android.gms 10099 0 /data/user/0/com.google.android.gms\n"
        "com.example.shop 10135 0 /data/user/0/com.example.shop default:targetSdkVersion=35 3003 0 100 1 @null\n"
        "com.example.shortvid 10136 0 /data/user/0/com.example.shortvid default:targetSdkVersion=34 3003 0 200 1 com.android.packageinstaller\n");
    assert(cat.user_uid_to_pkg.size() == 2);
    assert(cat.user_uid_to_pkg[10135] == "com.example.shop");
    assert(cat.user_uid_to_pkg[10136] == "com.example.shortvid");
    assert(cat.system_uids.count(10121) == 1 && cat.system_uids.count(10109) == 1);
    assert(extract_android_base_pkg_from_cmdline("android.process.media").empty());
    assert(extract_android_base_pkg_from_cmdline("android.process.acore").empty());

    assert(compute_max_hot_frozen_apps(11200) == 23);
    assert(compute_max_hot_frozen_apps(8000) == 16);
    assert(compute_max_hot_frozen_apps(6000) == 12);
    assert(compute_max_hot_frozen_apps(2000) == 4);

    // Verify foreground_boost sets uclamp_min_pct="55" for instant cold/OOM-recovery CPU ramp
    SdCpuTopology boost_topo = sd_sched_cached_topology();
    auto boost_plan = compute_cpu_qos_plan(boost_topo, false, 0, true);
    assert(boost_plan.tier == "foreground_boost" && boost_plan.uclamp_max_pct == "max" &&
           boost_plan.uclamp_min_pct == "55");
    auto steady_plan = compute_cpu_qos_plan(boost_topo, false, 0, false);
    assert(steady_plan.tier == "foreground" && steady_plan.uclamp_min_pct == "0");

    // Simulate 10 alive Switcher background apps on a 12GB host (max_hot=6, high_mb=6000):
    // oldest 4 apps (app0..app3) MUST be cold-evicted in strict LRU order while 6 MRU apps
    // (app4..app9) stay hot-frozen in RAM!
    std::vector<LruEvictCandidate> cands;
    for (int i = 0; i < 10; ++i) {
      cands.push_back(
          LruEvictCandidate{"org.stress.app" + std::to_string(i),
                            static_cast<uint64_t>(1000 + i * 500), 320});
    }
    auto v1 = plan_lru_cold_evictions(cands, 6, 3600, 6000, 120, 4800, 1024, false);
    assert(v1.size() == 4);
    assert(v1[0] == "org.stress.app0" && v1[1] == "org.stress.app1" &&
           v1[2] == "org.stress.app2" && v1[3] == "org.stress.app3");

    // Under high container memory pressure (cur=5200MB > 78% of 6000MB=4680MB) with 6 hot apps,
    // evicts oldest apps until estimated usage drops below soft watermark while keeping floor>=2!
    std::vector<LruEvictCandidate> hot6(cands.begin() + 4, cands.end());
    auto v2 = plan_lru_cold_evictions(hot6, 6, 5200, 6000, 200, 3200, 1024, false);
    assert(v2.size() == 2);
    assert(v2[0] == "org.stress.app4" && v2[1] == "org.stress.app5");

    // Pre-launch admission check reserves 1 slot ahead of cold heavy app fork (6 -> 5 hot apps)
    auto v3 = plan_lru_cold_evictions(hot6, 6, 3000, 6000, 100, 5000, 1024, true);
    assert(v3.size() == 1 && v3[0] == "org.stress.app4");

    // Asymmetric ARMv9 aarch32_el0 safety: when little cores (0-3) lack AArch32 and mid cores
    // (4-6) expose `aarch32_el0`, background/critical cpuset MUST retain lowest-capacity core 4!
    SdCpuTopology asym_topo{};
    asym_topo.uniform = false;
    asym_topo.online_count = 8;
    for (int c = 0; c < 8; ++c) {
      CPU_SET(c, &asym_topo.all_online);
      double cap = (c < 4) ? 1804800.0 : ((c < 7) ? 2496000.0 : 2918400.0);
      asym_topo.cpus.push_back({c, cap});
      if (c < 4) CPU_SET(c, &asym_topo.little);
      else if (c < 7) {
        CPU_SET(c, &asym_topo.mid);
        CPU_SET(c, &asym_topo.aarch32_el0);
      } else {
        CPU_SET(c, &asym_topo.big);
      }
    }
    auto asym_bg = compute_cpu_qos_plan(asym_topo, true, 0, false);
    assert(asym_bg.cpuset == "0-4" && asym_bg.uclamp_max_pct == "50");
    auto asym_crit = compute_cpu_qos_plan(asym_topo, false, 4, false);
    assert(asym_crit.cpuset == "0-4");
  }

  std::cout << "CONTAINER_MEM_GOVERNOR=PASS|auto=ok|idle_reclaim=ok|pressure=ok|manual=ok|psi=ok|"
               "mstat=ok|cpu_qos=ok|bg_app_freezer=ok|lru_cold_evict=ok|aarch32_asym=ok\n";
  return 0;
}
