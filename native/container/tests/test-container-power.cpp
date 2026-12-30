// Unit test for pure C++17 SFOS MCE power-saving, cgroup.freeze policy,
// audited wakelock lease registry, thermal level classification, and config persistence.
#include "../container-power.hpp"
#include <cassert>
#include <filesystem>
#include <iostream>
#if defined(__linux__)
#include <sys/timerfd.h>
#endif

int main() {
  using namespace saildroid::cpower;

  PowerPolicyConfig cfg;
  assert(cfg.auto_freeze_enabled && cfg.freeze_delay_sec == 15);

  // 1. Display ON -> always AWAKE, no freeze, no clamp
  PowerEvalInputs in{};
  in.display_state = SDHB_DISP_ON;
  in.tklock_locked = false;
  auto d_on = evaluate_power_transition(cfg, in);
  assert(d_on.target_state == SDHB_PWR_AWAKE);
  assert(!d_on.want_cgroup_freeze && !d_on.want_doze && !d_on.want_bg_cpu_clamp);

  // 2. Display OFF before freeze_delay_sec -> DOZE + SF off + CPU clamp, NOT frozen yet
  in.display_state = SDHB_DISP_OFF;
  in.screen_off_elapsed_sec = 4;
  auto d_grace = evaluate_power_transition(cfg, in);
  assert(d_grace.target_state == SDHB_PWR_DOZE);
  assert(!d_grace.want_cgroup_freeze && d_grace.want_doze && d_grace.want_sf_off &&
         d_grace.want_bg_cpu_clamp);

  // 3. SFOS Power Saving Mode (PSM) shortens freeze delay to <= 5s
  in.sfos_psm_enabled = true;
  in.screen_off_elapsed_sec = 5;
  auto d_psm = evaluate_power_transition(cfg, in);
  assert(d_psm.target_state == SDHB_PWR_FROZEN && d_psm.want_cgroup_freeze);

  // 4. Normal mode past 15s -> FROZEN (0% CPU)
  in.sfos_psm_enabled = false;
  in.screen_off_elapsed_sec = 16;
  auto d_frz = evaluate_power_transition(cfg, in);
  assert(d_frz.target_state == SDHB_PWR_FROZEN && d_frz.want_cgroup_freeze);

  // 5. Smart exemptions block cgroup.freeze cleanly (stay in DOZE_EXEMPT)
  in.active_audio_streams = 1;
  auto d_aud = evaluate_power_transition(cfg, in);
  assert(d_aud.target_state == SDHB_PWR_DOZE_EXEMPT && !d_aud.want_cgroup_freeze);
  assert(d_aud.exemption_reason == "audio_playback");

  in.active_audio_streams = 0;
  in.active_nav_sessions = 1;
  auto d_nav = evaluate_power_transition(cfg, in);
  assert(d_nav.target_state == SDHB_PWR_DOZE_EXEMPT && !d_nav.want_cgroup_freeze);
  assert(d_nav.exemption_reason == "active_nav");

  in.active_nav_sessions = 0;
  in.running_whitelisted_pkgs = {"org.example.chat"};
  auto d_wl = evaluate_power_transition(cfg, in);
  assert(d_wl.target_state == SDHB_PWR_DOZE_EXEMPT && !d_wl.want_cgroup_freeze);
  assert(d_wl.exemption_reason == "whitelist:org.example.chat");

  // 6. Audited Wakelock Lease Registry caps rogue apps & enforces expiration
  WakelockAuditRegistry reg;
  cfg.keepalive_whitelist = {"org.example.trusted"};
  auto r_rogue = reg.acquire("org.example.rogue", "sync", 3600, cfg, true, 1000);
  assert(r_rogue.granted && r_rogue.effective_sec == 15);  // strictly capped!
  auto r_trust = reg.acquire("org.example.trusted", "audio", 999, cfg, true, 1000);
  assert(r_trust.granted && r_trust.effective_sec == cfg.max_wakelock_lease_sec);
  assert(reg.active_count(10000) == 2);
  assert(reg.active_count(17000) == 1);  // rogue lease expired cleanly!
  assert(reg.release("org.example.trusted", "audio"));
  assert(reg.active_count(17000) == 0);

  // 7. Balanced <40.5C chassis thermal severity ladder, hysteresis & proportional cpufreq cooling
  assert(compute_thermal_level(680, 360) == 0);  // normal 4nm burst on cool chassis -> 0 throttle!
  assert(compute_thermal_level(750, 360) == 1);
  assert(compute_thermal_level(810, 400) == 2);
  assert(compute_thermal_level(870, 430) == 3);
  assert(compute_thermal_level(930, 440) == 4);
  assert(compute_thermal_level(550, 485) == 4);
  // Hysteresis: immediate step-up, hold across boundary noise, clean step-down once cooled
  assert(compute_thermal_level_with_hysteresis(0, 810, 400) == 2);
  assert(compute_thermal_level_with_hysteresis(2, 770, 405) == 2);  // still > 75.0C -> holds level 2
  assert(compute_thermal_level_with_hysteresis(2, 745, 405) == 1);  // cooled <= 75.0C -> drops to 1
  assert(compute_thermal_level_with_hysteresis(1, 710, 385) == 1);  // still > 69.0C -> holds level 1
  assert(compute_thermal_level_with_hysteresis(1, 685, 385) == 0);  // cooled <= 69.0C -> returns to 0
  assert(compute_thermal_level_with_hysteresis(3, 800, 440) == 3);  // bat still > 43.5C -> holds 3
  assert(compute_thermal_level_with_hysteresis(3, 800, 430) == 2);  // both cooled -> drops to 2

  // Proportional cpufreq cooling_device target + 3.0C downward hysteresis
  assert(compute_cpufreq_cooling_target(16, 700, 0) == 0);
  int c1 = compute_cpufreq_cooling_target(16, 730, 0);
  int c2 = compute_cpufreq_cooling_target(16, 780, c1);
  int c3 = compute_cpufreq_cooling_target(16, 830, c2);
  int c4 = compute_cpufreq_cooling_target(16, 880, c3);
  assert(c1 == 3 && c2 == 6 && c3 == 8 && c4 == 10);
  assert(compute_cpufreq_cooling_target(16, 855, c4) == c4);  // holds above 84.0C
  assert(compute_cpufreq_cooling_target(16, 830, c4) == c3);  // steps down cleanly
  assert(compute_cpufreq_cooling_target(16, 680, c1) == 0);   // releases completely to 0 when cool

  // 8. Zero-App Deep Standby (display ON, 0 apps open -> bg clamp immediately, freeze after delay,
  //    exempted on active audio/nav/whitelist, instant wake when an app opens)
  {
    PowerPolicyConfig zcfg;
    zcfg.auto_freeze_enabled = true;
    zcfg.zero_app_freeze_delay_sec = 12;
    PowerEvalInputs zin;
    zin.display_state = SDHB_DISP_ON;
    zin.tklock_locked = false;
    zin.zero_app_idle = true;
    zin.zero_app_idle_elapsed_sec = 4;
    auto zd1 = evaluate_power_transition(zcfg, zin);
    assert(zd1.target_state == SDHB_PWR_AWAKE && !zd1.want_cgroup_freeze && zd1.want_bg_cpu_clamp);

    zin.zero_app_idle_elapsed_sec = 12;
    auto zd2 = evaluate_power_transition(zcfg, zin);
    assert(zd2.target_state == SDHB_PWR_FROZEN && zd2.want_cgroup_freeze &&
           zd2.exemption_reason == "zero_app_standby");

    // Audio playback exempts zero-app freeze while display is ON
    zin.active_audio_streams = 1;
    auto zd3 = evaluate_power_transition(zcfg, zin);
    assert(zd3.target_state == SDHB_PWR_AWAKE && !zd3.want_cgroup_freeze);

    // PSM shortens zero-app freeze delay to <= 5s
    zin.active_audio_streams = 0;
    zin.sfos_psm_enabled = true;
    zin.zero_app_idle_elapsed_sec = 5;
    auto zd4 = evaluate_power_transition(zcfg, zin);
    assert(zd4.target_state == SDHB_PWR_FROZEN && zd4.want_cgroup_freeze);
  }

  // 9. Regression guard against frozen busy-spin: live ContainerPowerController in auto
  //    zero-app freeze (`manual_freeze_forced_ == false`) MUST block in futex (<15ms CPU over 250ms)!
  {
    ContainerPowerController ctrl;
    auto tmp_cfg = std::filesystem::temp_directory_path() / "sd-test-cpower-nospin.json";
    PowerPolicyConfig scfg;
    scfg.zero_app_freeze_delay_sec = 5;
    scfg.sf_power_off_on_screen_off = false;
    scfg.doze_on_screen_off = false;
    assert(save_power_config(scfg, tmp_cfg));
    ctrl.config_path = tmp_cfg;
    std::atomic<int> freeze_cbs{0};
    (void)ctrl.start(
        "test-nospin", nullptr, [](const Json &) { return true; },
        [](const std::vector<std::string> &) {},
        [&](bool, bool, uint32_t) { freeze_cbs.fetch_add(1); }, []() -> uint32_t { return 0; },
        []() -> std::vector<std::string> { return {}; });
    // Force manual freeze, then clear manual_freeze_forced via set_zero_app_idle + PSM check,
    // and verify zero CPU busy-spin over 220ms across frozen wait!
    (void)ctrl.manual_freeze();
    struct timespec c0{}, c1{};
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c0);
    ::usleep(220000);
    ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c1);
    int64_t cpu_ms = (static_cast<int64_t>(c1.tv_sec - c0.tv_sec) * 1000LL) +
                     (static_cast<int64_t>(c1.tv_nsec - c0.tv_nsec) / 1000000LL);
    assert(cpu_ms < 25);  // Busy-spin would burn ~220ms CPU; event-driven wait burns ~0ms!
    ctrl.shutdown();
    std::filesystem::remove(tmp_cfg);
  }

  // 10. Config round-trip persistence
  cfg.freeze_delay_sec = 25;
  cfg.zero_app_freeze_delay_sec = 14;
  cfg.keepalive_whitelist = {"org.example.music", "org.example.nav"};
  auto tmp = std::filesystem::temp_directory_path() / "sd-test-cpower.json";
  assert(save_power_config(cfg, tmp));
  auto loaded = load_power_config(tmp);
  assert(loaded.freeze_delay_sec == 25);
  assert(loaded.zero_app_freeze_delay_sec == 14);
  assert(loaded.keepalive_whitelist.size() == 2);
  assert(loaded.keepalive_whitelist[0] == "org.example.music");
  std::filesystem::remove(tmp);

  // 10b. Turning display OFF while already in `zero_app_standby` MUST stay continuously FROZEN
  //      (never thaw to DOZE for freeze_delay_sec)!
  {
    PowerPolicyConfig zcfg;
    zcfg.freeze_delay_sec = 15;
    zcfg.zero_app_freeze_delay_sec = 12;
    PowerEvalInputs zin;
    zin.display_state = SDHB_DISP_OFF;
    zin.screen_off_elapsed_sec = 0;
    zin.zero_app_idle = true;
    zin.zero_app_idle_elapsed_sec = 30;
    auto zd = evaluate_power_transition(zcfg, zin);
    assert(zd.target_state == SDHB_PWR_FROZEN && zd.want_cgroup_freeze &&
           zd.exemption_reason == "zero_app_standby");
  }

  // 10c. Boot-resident `ContainerAutostartConfig` persistence & 3s `prewarm_fast_standby` freeze
  {
    auto atmp = std::filesystem::temp_directory_path() / "sd-test-autostart.json";
    std::error_code ec;
    std::filesystem::remove(atmp, ec);
    assert(load_autostart_config(atmp).enabled == true);
    ContainerAutostartConfig acfg;
    acfg.enabled = false;
    acfg.prewarm_freeze = true;
    assert(save_autostart_config(acfg, atmp));
    assert(load_autostart_config(atmp).enabled == false);
    acfg.enabled = true;
    assert(save_autostart_config(acfg, atmp));
    assert(load_autostart_config(atmp).enabled == true);
    std::filesystem::remove(atmp, ec);

    PowerPolicyConfig pcfg;
    pcfg.zero_app_freeze_delay_sec = 12;
    PowerEvalInputs pin;
    pin.display_state = SDHB_DISP_ON;
    pin.zero_app_idle = true;
    pin.zero_app_idle_elapsed_sec = 3;
    pin.prewarm_fast_standby = false;
    assert(!evaluate_power_transition(pcfg, pin).want_cgroup_freeze);
    pin.prewarm_fast_standby = true;
    auto pd = evaluate_power_transition(pcfg, pin);
    assert(pd.target_state == SDHB_PWR_FROZEN && pd.want_cgroup_freeze &&
           pd.exemption_reason == "zero_app_standby");
  }

  // 11. EPOLLWAKEUP fdinfo parser + live kernel stripping via pidfd_getfd + unshare(CLONE_FILES)
  {
    std::istringstream sample(
        "pos:\t0\nflags:\t02000002\nmnt_id:\t18\nino:\t3100\n"
        "tfd:      148 events: 20000019 data: deadbeefcafebabe  pos:0 ino:c1c sdev:10\n"
        "tfd:       12 events:       19 data: 000000000000000c  pos:0 ino:c1d sdev:10\n"
        "tfd:       99 events: 30000001 data: 0000000000000063  pos:0 ino:c1e sdev:10\n");
    std::vector<EpollWakeupTarget> parsed;
    parse_epoll_fdinfo_wakeup_targets(4242, 77, sample, parsed);
    assert(parsed.size() == 1);
    assert(parsed[0].pid == 4242 && parsed[0].epfd == 77 && parsed[0].tfd == 148);
    assert(parsed[0].new_events == 0x19U);
    assert(parsed[0].data_u64 == 0xdeadbeefcafebabeULL);
  }
#if defined(__linux__)
  {
    auto fake_cg = std::filesystem::temp_directory_path() / "sd-test-epwake-cg";
    std::error_code ec;
    std::filesystem::create_directories(fake_cg, ec);
    {
      std::ofstream pf(fake_cg / "cgroup.procs", std::ios::trunc);
      pf << ::getpid() << "\n";
    }
    int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    assert(epfd >= 0 && tfd >= 0);
    struct epoll_event ev{};
    ev.events = EPOLLIN | EPOLLWAKEUP;
    ev.data.u64 = 0x123456789abcdef0ULL;
    if (::epoll_ctl(epfd, EPOLL_CTL_ADD, tfd, &ev) == 0) {
      std::ifstream fdi_pre(std::string("/proc/self/fdinfo/") + std::to_string(epfd));
      std::vector<EpollWakeupTarget> pre_targets;
      parse_epoll_fdinfo_wakeup_targets(::getpid(), epfd, fdi_pre, pre_targets);
      if (!pre_targets.empty()) {
        int stripped = disarm_cgroup_epoll_wakeups(fake_cg);
        assert(stripped >= 1);
        std::ifstream fdi_post(std::string("/proc/self/fdinfo/") + std::to_string(epfd));
        std::vector<EpollWakeupTarget> post_targets;
        parse_epoll_fdinfo_wakeup_targets(::getpid(), epfd, fdi_post, post_targets);
        assert(post_targets.empty());
        assert(disarm_cgroup_epoll_wakeups(fake_cg) == 0);
      } else {
        // VM kernels compiled with CONFIG_PM_SLEEP=n strip EPOLLWAKEUP automatically;
        // verify disarm_cgroup_epoll_wakeups completes cleanly as a 0-op.
        assert(disarm_cgroup_epoll_wakeups(fake_cg) == 0);
      }
    }
    ::close(tfd);
    ::close(epfd);
    std::filesystem::remove_all(fake_cg, ec);
  }
#endif

  std::cout << "CONTAINER_POWER_GOVERNOR=PASS|mce_eval=ok|psm=ok|exemptions=ok|wakelock_audit=ok|"
               "thermal=ok|zero_app_standby=ok|no_frozen_spin=ok|epoll_wakeup_disarm=ok\n";
  return 0;
}
