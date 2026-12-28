// Unit test for pure C++17 SFOS MCE power-saving, cgroup.freeze policy,
// audited wakelock lease registry, thermal level classification, and config persistence.
#include "../container-power.hpp"
#include <cassert>
#include <filesystem>
#include <iostream>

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

  // 7. Thermal severity ladder (realistic ARM64 SoC die + battery skin thresholds)
  assert(compute_thermal_level(590, 360) == 0);
  assert(compute_thermal_level(680, 360) == 1);
  assert(compute_thermal_level(760, 400) == 2);
  assert(compute_thermal_level(850, 430) == 3);
  assert(compute_thermal_level(910, 440) == 4);
  assert(compute_thermal_level(450, 485) == 4);

  // 8. Config round-trip persistence
  cfg.freeze_delay_sec = 25;
  cfg.keepalive_whitelist = {"org.example.music", "org.example.nav"};
  auto tmp = std::filesystem::temp_directory_path() / "sd-test-cpower.json";
  assert(save_power_config(cfg, tmp));
  auto loaded = load_power_config(tmp);
  assert(loaded.freeze_delay_sec == 25);
  assert(loaded.keepalive_whitelist.size() == 2);
  assert(loaded.keepalive_whitelist[0] == "org.example.music");
  std::filesystem::remove(tmp);

  std::cout << "CONTAINER_POWER_GOVERNOR=PASS|mce_eval=ok|psm=ok|exemptions=ok|wakelock_audit=ok|thermal=ok\n";
  return 0;
}
