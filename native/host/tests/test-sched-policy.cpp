#include "../foreground-decoder-affinity.hpp"
#include "../sched-policy.hpp"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>

namespace fs = std::filesystem;

static void write_file(const fs::path &p, const std::string &content) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p);
  assert(f.good());
  f << content;
}

static cpu_set_t mask_of(std::initializer_list<int> cpus) {
  cpu_set_t set{};
  CPU_ZERO(&set);
  for (int c : cpus)
    CPU_SET(c, &set);
  return set;
}

static void expect_mask(const cpu_set_t &actual,
                        std::initializer_list<int> expected,
                        const char *label) {
  cpu_set_t exp = mask_of(expected);
  if (!CPU_EQUAL(&actual, &exp)) {
    std::cerr << "FAIL [" << label << "]: got "
              << sd_sched_format_cpu_list(actual) << " expected "
              << sd_sched_format_cpu_list(exp) << '\n';
    std::exit(1);
  }
}

int main() {
  // 1. 1-core SMP
  {
    auto t = sd_sched_cluster_topology({{0, 1024}}, "cpu_capacity");
    assert(t.uniform && t.online_count == 1);
    expect_mask(t.all_online, {0}, "1core-all");
    expect_mask(t.fg_mask, {0}, "1core-fg");
    expect_mask(t.audio_mask, {0}, "1core-audio");
    expect_mask(t.bg_mask, {0}, "1core-bg");
    expect_mask(t.aot_mask, {0}, "1core-aot");
  }

  // 2. 4-core uniform SMP
  {
    auto t = sd_sched_cluster_topology(
        {{0, 1000}, {1, 1000}, {2, 1000}, {3, 1000}}, "cpu_capacity");
    assert(t.uniform && t.online_count == 4);
    expect_mask(t.fg_mask, {0, 1, 2, 3}, "4smp-fg");
    expect_mask(t.audio_mask, {0, 1, 2, 3}, "4smp-audio");
    expect_mask(t.bg_mask, {0, 1, 2, 3}, "4smp-bg");
    expect_mask(t.aot_mask, {0, 1}, "4smp-aot");
  }

  // 2b. Near-uniform (<8% spread) treated as SMP
  {
    auto t = sd_sched_cluster_topology(
        {{0, 1000}, {1, 1020}, {2, 1040}, {3, 1070}}, "microbench");
    assert(t.uniform);
    expect_mask(t.fg_mask, {0, 1, 2, 3}, "near-smp-fg");
    expect_mask(t.aot_mask, {0, 1}, "near-smp-aot");
  }

  // 3. 4+4 big.LITTLE
  {
    auto t = sd_sched_cluster_topology(
        {{0, 400}, {1, 400}, {2, 400}, {3, 400},
         {4, 1024}, {5, 1024}, {6, 1024}, {7, 1024}},
        "cpu_capacity");
    assert(!t.uniform && t.online_count == 8);
    expect_mask(t.little, {0, 1, 2, 3}, "4+4-little");
    expect_mask(t.mid, {}, "4+4-mid");
    expect_mask(t.big, {4, 5, 6, 7}, "4+4-big");
    expect_mask(t.fg_mask, {4, 5, 6, 7}, "4+4-fg");
    expect_mask(t.audio_mask, {4, 5, 6, 7}, "4+4-audio");
    expect_mask(t.bg_mask, {0, 1, 2, 3}, "4+4-bg");
    expect_mask(t.aot_mask, {0, 1, 2, 3}, "4+4-aot");
  }

  // 4. 6+2 big.LITTLE (starvation-free fg/audio fallback to all_online)
  {
    auto t = sd_sched_cluster_topology(
        {{0, 500}, {1, 500}, {2, 500}, {3, 500}, {4, 500}, {5, 500},
         {6, 1000}, {7, 1000}},
        "cpu_capacity");
    assert(!t.uniform && t.online_count == 8);
    expect_mask(t.little, {0, 1, 2, 3, 4, 5}, "6+2-little");
    expect_mask(t.mid, {}, "6+2-mid");
    expect_mask(t.big, {6, 7}, "6+2-big");
    expect_mask(t.fg_mask, {0, 1, 2, 3, 4, 5, 6, 7}, "6+2-fg-starvation-free");
    expect_mask(t.audio_mask, {0, 1, 2, 3, 4, 5, 6, 7}, "6+2-audio-starvation-free");
    expect_mask(t.bg_mask, {0, 1, 2, 3, 4, 5}, "6+2-bg");
    expect_mask(t.aot_mask, {0, 1, 2, 3, 4, 5}, "6+2-aot");
  }

  // 5. 4+3+1 tri-cluster
  {
    auto t = sd_sched_cluster_topology(
        {{0, 350}, {1, 350}, {2, 350}, {3, 350},
         {4, 750}, {5, 750}, {6, 750},
         {7, 1024}},
        "cpu_capacity");
    assert(!t.uniform && t.online_count == 8);
    expect_mask(t.little, {0, 1, 2, 3}, "4+3+1-little");
    expect_mask(t.mid, {4, 5, 6}, "4+3+1-mid");
    expect_mask(t.big, {7}, "4+3+1-big");
    expect_mask(t.fg_mask, {4, 5, 6, 7}, "4+3+1-fg");
    expect_mask(t.audio_mask, {4, 5, 6, 7}, "4+3+1-audio");
    expect_mask(t.bg_mask, {0, 1, 2, 3, 4, 5, 6}, "4+3+1-bg");
    expect_mask(t.aot_mask, {0, 1, 2, 3}, "4+3+1-aot");
  }

  // 6. Fake sysfs cascade (cpu_capacity -> cpuinfo_max_freq), cpuset clamping, JSON cache 0600
  {
    char tmpl[] = "/tmp/sd-sched-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    fs::path root(dir);
    fs::path sys_cap = root / "sys_cap";
    write_file(sys_cap / "online", "0-7\n");
    for (int i = 0; i < 4; ++i)
      write_file(sys_cap / ("cpu" + std::to_string(i)) / "cpu_capacity", "420\n");
    for (int i = 4; i < 8; ++i)
      write_file(sys_cap / ("cpu" + std::to_string(i)) / "cpu_capacity", "1024\n");

    cpu_set_t allowed = mask_of({0, 1, 4, 5});
    fs::path cache_file = root / "cpu-topology.json";
    auto t = sd_sched_detect_topology_from(sys_cap.string(), &allowed,
                                           cache_file.string(), false);
    assert(t.capacity_source == "cpu_capacity");
    assert(!t.uniform && t.online_count == 4);
    expect_mask(t.all_online, {0, 1, 4, 5}, "cpuset-all");
    expect_mask(t.little, {0, 1}, "cpuset-little");
    expect_mask(t.big, {4, 5}, "cpuset-big");
    expect_mask(t.fg_mask, {0, 1, 4, 5}, "cpuset-fg");
    expect_mask(t.bg_mask, {0, 1}, "cpuset-bg");
    expect_mask(t.aot_mask, {0, 1}, "cpuset-aot");

    struct stat st {};
    assert(lstat(cache_file.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    // Fallback to cpuinfo_max_freq when cpu_capacity absent
    fs::path sys_freq = root / "sys_freq";
    write_file(sys_freq / "online", "0-5\n");
    for (int i = 0; i < 2; ++i)
      write_file(sys_freq / ("cpu" + std::to_string(i)) / "cpufreq/cpuinfo_max_freq",
                 "1600000\n");
    for (int i = 2; i < 6; ++i)
      write_file(sys_freq / ("cpu" + std::to_string(i)) / "cpufreq/cpuinfo_max_freq",
                 "2400000\n");
    cpu_set_t all6 = mask_of({0, 1, 2, 3, 4, 5});
    auto tf = sd_sched_detect_topology_from(sys_freq.string(), &all6, "", false);
    assert(tf.capacity_source == "cpuinfo_max_freq");
    assert(!tf.uniform);
    expect_mask(tf.little, {0, 1}, "freq-little");
    expect_mask(tf.big, {2, 3, 4, 5}, "freq-big");
    expect_mask(tf.fg_mask, {2, 3, 4, 5}, "freq-fg");
    expect_mask(tf.aot_mask, {0, 1}, "freq-aot");

    // Offline big/little cores at boot: present=0-7, online=0-2
    fs::path sys_offline = root / "sys_offline";
    write_file(sys_offline / "present", "0-7\n");
    write_file(sys_offline / "online", "0-2\n");
    for (int i = 0; i < 6; ++i)
      write_file(sys_offline / ("cpu" + std::to_string(i)) / "cpu_capacity",
                 "517\n");
    for (int i = 6; i < 8; ++i)
      write_file(sys_offline / ("cpu" + std::to_string(i)) / "cpu_capacity",
                 "1024\n");
    auto toff = sd_sched_detect_topology_from(sys_offline.string(), nullptr, "",
                                              false);
    assert(toff.capacity_source == "cpu_capacity");
    assert(!toff.uniform && toff.online_count == 8);
    expect_mask(toff.little, {0, 1, 2, 3, 4, 5}, "offline-present-little");
    expect_mask(toff.big, {6, 7}, "offline-present-big");
    expect_mask(toff.fg_mask, {0, 1, 2, 3, 4, 5, 6, 7}, "offline-present-fg");
    expect_mask(toff.bg_mask, {0, 1, 2, 3, 4, 5}, "offline-present-bg");
    expect_mask(toff.aot_mask, {0, 1, 2, 3, 4, 5}, "offline-present-aot");

    cpu_set_t online_boot = sd_sched_read_online_mask(sys_offline.string());
    expect_mask(sd_sched_resolve_effective_mask(toff.bg_mask, online_boot,
                                                toff.all_online),
                {0, 1, 2}, "offline-boot-bg-resolved");
    cpu_set_t online_full = mask_of({0, 1, 2, 3, 4, 5, 6, 7});
    expect_mask(sd_sched_resolve_effective_mask(toff.bg_mask, online_full,
                                                toff.all_online),
                {0, 1, 2, 3, 4, 5}, "online-full-bg-resolved");
    expect_mask(sd_sched_resolve_effective_mask(toff.fg_mask, online_full,
                                                toff.all_online),
                {0, 1, 2, 3, 4, 5, 6, 7}, "online-full-fg-resolved");

    // Some vendors expose cpufreq data only for online cores. Simulate
    // discovery before CPU 6 provides its frequency, then bring it online.
    for (int i = 0; i < 8; ++i)
      fs::remove(sys_offline / ("cpu" + std::to_string(i)) / "cpu_capacity");
    for (int i = 0; i < 3; ++i)
      write_file(sys_offline / ("cpu" + std::to_string(i)) / "cpufreq/cpuinfo_max_freq",
                 "1708800\n");
    auto initial = sd_sched_detect_topology_from(sys_offline.string(), nullptr, "", false);
    assert(initial.capacity_source == "cpuinfo_max_freq" && initial.online_count == 3);
    cpu_set_t online_later = mask_of({0, 1, 2, 6});
    expect_mask(sd_sched_effective_tier_mask(TIER_FOREGROUND_UI, initial.fg_mask,
                                            online_later, initial),
                {0, 1, 2, 6}, "foreground-enables-newly-online-cpu");
    expect_mask(sd_sched_effective_tier_mask(TIER_AUDIO_RT, initial.audio_mask,
                                            online_later, initial),
                {0, 1, 2, 6}, "audio-enables-newly-online-cpu");
    expect_mask(sd_sched_effective_tier_mask(TIER_BACKGROUND, initial.bg_mask,
                                            online_later, initial),
                {0, 1, 2}, "background-keeps-low-priority-mask");
    cpu_set_t restricted = mask_of({0, 1, 2});
    auto explicit_topology = sd_sched_detect_topology_from(sys_offline.string(), &restricted, "", false);
    expect_mask(sd_sched_effective_tier_mask(TIER_FOREGROUND_UI, explicit_topology.fg_mask,
                                            online_later, explicit_topology),
                {0, 1, 2}, "foreground-honors-explicit-affinity");

    // Hotplug skip-affinity guard: preserve kernel 0-7 mask on 6+2 devices when
    // offline cores exist, while still applying affinity on 4+4 or shrunk tasks.
    auto topo62 = sd_sched_cluster_topology(
        {{0, 500}, {1, 500}, {2, 500}, {3, 500}, {4, 500}, {5, 500},
         {6, 1000}, {7, 1000}}, "cpu_capacity");
    topo62.hotplug_allowed = mask_of({0, 1, 2, 3, 4, 5, 6, 7});
    cpu_set_t full8 = mask_of({0, 1, 2, 3, 4, 5, 6, 7});
    cpu_set_t online02 = mask_of({0, 2});
    cpu_set_t shrunk05 = mask_of({0, 1, 2, 3, 4, 5});
    assert(sd_sched_should_skip_affinity(TIER_FOREGROUND_UI, topo62.fg_mask,
                                         online02, full8, topo62));
    assert(!sd_sched_should_skip_affinity(TIER_FOREGROUND_UI, topo62.fg_mask,
                                          full8, shrunk05, topo62));
    assert(sd_sched_should_skip_affinity(TIER_BACKGROUND, topo62.bg_mask,
                                         online02, full8, topo62));
    assert(!sd_sched_should_skip_affinity(TIER_BACKGROUND, topo62.bg_mask,
                                          full8, full8, topo62));
    auto topo44 = sd_sched_cluster_topology(
        {{0, 400}, {1, 400}, {2, 400}, {3, 400},
         {4, 1024}, {5, 1024}, {6, 1024}, {7, 1024}}, "cpu_capacity");
    topo44.hotplug_allowed = full8;
    assert(!sd_sched_should_skip_affinity(TIER_FOREGROUND_UI, topo44.fg_mask,
                                          full8, full8, topo44));

    fs::remove_all(root);
  }

  // 7. Hotplug offline fallback
  {
    cpu_set_t target = mask_of({6, 7});
    cpu_set_t online_now = mask_of({0, 1, 2, 3, 4, 5});
    cpu_set_t fallback = mask_of({0, 1, 2, 3, 4, 5, 6, 7});
    auto resolved = sd_sched_resolve_effective_mask(target, online_now, fallback);
    expect_mask(resolved, {0, 1, 2, 3, 4, 5}, "hotplug-empty-fallback");

    cpu_set_t partial_target = mask_of({4, 5, 6, 7});
    auto partial = sd_sched_resolve_effective_mask(partial_target, online_now, fallback);
    expect_mask(partial, {4, 5}, "hotplug-partial-intersect");
  }

  // 8. Real host smoke test (all 4 tiers non-fatal, restore affinity afterward)
  {
    cpu_set_t saved{};
    CPU_ZERO(&saved);
    bool have_saved = (sched_getaffinity(0, sizeof(saved), &saved) == 0);
    auto real_topo = sd_sched_detect_topology();
    assert(real_topo.online_count >= 1);
    assert(sd_sched_apply_tier(0, TIER_FOREGROUND_UI, false) == 0);
    assert(sd_sched_apply_tier(0, TIER_AUDIO_RT, false) == 0);
    assert(sd_sched_apply_tier(0, TIER_BACKGROUND, false) == 0);
    assert(sd_sched_apply_tier(0, TIER_AOT_IDLE, false) == 0);
    if (have_saved)
      (void)sched_setaffinity(0, sizeof(saved), &saved);
    (void)setpriority(PRIO_PROCESS, 0, 0);
  }

  // A known software decoder may use the performance CPUs that are online now.
  {
    const auto topology = sd_sched_cluster_topology(
        {{0, 1700}, {1, 1700}, {2, 1700}, {3, 1700}, {6, 1996}, {7, 1996}}, "fixture");
    expect_mask(sd_decode_performance_mask(topology, mask_of({0, 1, 6})),
                {6}, "decoder-prefers-online-performance-core");
    expect_mask(sd_decode_performance_mask(topology, mask_of({0, 1, 7})),
                {7}, "decoder-follows-performance-core-hotplug");
    expect_mask(sd_decode_performance_mask(topology, mask_of({0, 1})),
                {}, "decoder-keeps-normal-tier-without-performance-core");
    auto sample = sd_decode_thread_sample(77,
        "77 (videodec_video_) R 1 2 3 4 5 6 7 8 9 10 30 40 0 0 0 0 0 0 456", true);
    assert(sample && sample->tid == 77 && sample->cpu_ticks == 70 && sample->start_ticks == 456);
    assert(!sd_decode_thread_sample(77,
        "77 (videorender_vid) R 1 2 3 4 5 6 7 8 9 10 30 40 0 0 0 0 0 0 456", true));
    assert(!sd_decode_thread_sample(77, "77 (videodec_video_) R", true));
  }

  // 9. Per-task foreground nice classification: promote UI/render, keep SW video
  // decoders below UI, preserve urgent audio (-8/-16), and avoid blasting nice -4
  // onto already-running background workers.
  {
    int nice_out = 99;
    assert(sd_sched_classify_task_comm("main", true) == SD_TASK_ROLE_UI_RENDER);
    assert(sd_sched_classify_task_comm("UnityMain", false) == SD_TASK_ROLE_UI_RENDER);
    assert(sd_sched_classify_task_comm("UnityGfxDeviceW", false) == SD_TASK_ROLE_UI_RENDER);
    assert(sd_sched_classify_task_comm("RenderThread", false) == SD_TASK_ROLE_UI_RENDER);
    assert(sd_sched_classify_task_comm("av:h264:df0", false) == SD_TASK_ROLE_SW_DECODER);
    assert(sd_sched_classify_task_comm("src:src", false) == SD_TASK_ROLE_SW_DECODER);
    assert(sd_sched_classify_task_comm("CRC_Worker_0", false) == SD_TASK_ROLE_BG_WORKER);
    assert(sd_sched_classify_task_comm("HeapTaskDaemon", false) == SD_TASK_ROLE_BG_WORKER);

    // UI/render promoted to -4
    assert(sd_sched_foreground_task_nice(SD_TASK_ROLE_UI_RENDER, SCHED_OTHER, 0, &nice_out));
    assert(nice_out == -4);
    // Audio RT (-8 / -16) never demoted
    assert(!sd_sched_foreground_task_nice(SD_TASK_ROLE_DEFAULT, SCHED_OTHER, -8, &nice_out));
    assert(!sd_sched_foreground_task_nice(SD_TASK_ROLE_UI_RENDER, SCHED_OTHER, -16, &nice_out));
    // SW H.264 decoder forced to +2 even if it inherited -4
    assert(sd_sched_foreground_task_nice(SD_TASK_ROLE_SW_DECODER, SCHED_OTHER, -4, &nice_out));
    assert(nice_out == 2);
    // Regular/BG workers untouched when already SCHED_OTHER, restored to 0 from SCHED_BATCH
    assert(!sd_sched_foreground_task_nice(SD_TASK_ROLE_BG_WORKER, SCHED_OTHER, 10, &nice_out));
    assert(!sd_sched_foreground_task_nice(SD_TASK_ROLE_DEFAULT, SCHED_OTHER, 0, &nice_out));
    assert(sd_sched_foreground_task_nice(SD_TASK_ROLE_BG_WORKER, SCHED_BATCH, 10, &nice_out));
    assert(nice_out == 0);
    assert(sd_sched_foreground_task_nice(SD_TASK_ROLE_DEFAULT, SCHED_BATCH, 10, &nice_out));
    assert(nice_out == 0);
  }
  std::cout << "SCHED_POLICY=PASS|cases=1core,4smp,near-smp,4+4,6+2,4+3+1,cpuset-clamp,freq-fallback,cache-0600,hotplug-fallback,live-tiers,decoder-affinity,fg-task-nice\n";
  return 0;
}
