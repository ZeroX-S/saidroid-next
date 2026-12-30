#pragma once
// Pure C++17 SFOS MCE power-saving, cgroup.freeze, audited wakelock lease, and
// real host battery/thermal telemetry governor for high-API SailDroid containers.
// Zero scripts, zero device/app hardcoding:
// - Subscribes to com.nokia.mce display_status_ind / tklock_mode_ind / psm_state_ind
//   on SFOS system D-Bus (zero polling).
// - Publishes live display, lock, battery, thermal, and power state into the SDHB v2
//   lock-free read-only memfd state page (SdhbHostStatePage).
// - On display OFF: puts SurfaceFlinger into low-power + Android Deep Doze immediately,
//   waits freeze_delay_sec (shortened under SFOS PSM), checks smart exemptions (active
//   host PulseAudio streams, guest audio/nav foreground services, audited wakelock
//   leases, user keep-alive whitelist), and engages kernel cgroup.freeze=1 for ~0% CPU
//   and near-0 mA standby drain.
// - On display ON / app wake: thaws cgroup.freeze=0 synchronously in <5ms and restores
//   CPU/SurfaceFlinger/Doze state instantaneously.

#include "hal-broker.hpp"
#include "../host/host-api-policy.hpp"
#include "../host/third_party/json.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
#include <gio/gio.h>
#endif

namespace saildroid::cpower {

using Json = nlohmann::json;

struct PowerPolicyConfig {
  bool auto_freeze_enabled = true;
  int freeze_delay_sec = 15;
  int zero_app_freeze_delay_sec = 12;
  bool doze_on_screen_off = true;
  bool sf_power_off_on_screen_off = true;
  bool exempt_audio_playback = true;
  bool exempt_active_nav = true;
  int max_wakelock_lease_sec = 180;
  std::vector<std::string> keepalive_whitelist;
};

struct ContainerAutostartConfig {
  bool enabled = true;
  bool prewarm_freeze = true;
};

struct HostPowerThermalTelemetry {
  bool battery_valid = false;
  int battery_pct = -1;
  int battery_status = 1;  // Android BatteryManager: 1=UNK 2=CHG 3=DIS 4=NOT_CHG 5=FULL
  bool ac_online = false;
  bool usb_online = false;
  int battery_temp_decic = 280;
  int battery_voltage_uv = 0;
  int battery_current_ua = 0;
  int soc_temp_decic = 320;
  uint32_t thermal_level = 0;  // 0=none, 1=light, 2=moderate, 3=severe, 4=critical
};

struct PowerEvalInputs {
  uint32_t display_state = SDHB_DISP_ON;
  bool tklock_locked = false;
  bool sfos_psm_enabled = false;
  int screen_off_elapsed_sec = 0;
  bool zero_app_idle = false;
  int zero_app_idle_elapsed_sec = 0;
  bool prewarm_fast_standby = false;
  uint32_t active_audio_streams = 0;
  uint32_t active_nav_sessions = 0;
  uint32_t active_wakelock_leases = 0;
  std::vector<std::string> running_whitelisted_pkgs;
  bool manual_freeze_forced = false;
};

struct PowerDecision {
  uint32_t target_state = SDHB_PWR_AWAKE;
  bool want_cgroup_freeze = false;
  bool want_doze = false;
  bool want_sf_off = false;
  bool want_bg_cpu_clamp = false;
  std::string exemption_reason;
};

inline std::string power_state_name(uint32_t st) {
  switch (st) {
    case SDHB_PWR_AWAKE: return "awake";
    case SDHB_PWR_DOZE: return "doze";
    case SDHB_PWR_DOZE_EXEMPT: return "doze_exempt";
    case SDHB_PWR_FROZEN: return "frozen";
    default: return "awake";
  }
}

inline std::string display_state_name(uint32_t st) {
  switch (st) {
    case SDHB_DISP_OFF: return "off";
    case SDHB_DISP_DIM: return "dim";
    case SDHB_DISP_ON: return "on";
    default: return "on";
  }
}

inline uint32_t parse_mce_display_status(const std::string &s) {
  if (s == "off") return SDHB_DISP_OFF;
  if (s == "dim") return SDHB_DISP_DIM;
  return SDHB_DISP_ON;
}

inline uint32_t compute_thermal_level(int soc_temp_decic, int bat_temp_decic) {
  // Proactive mobile SoC die + battery skin thermal ladder engineered to keep chassis/back-cover
  // temperature < 40C (matching native Android thermal-engine / mi_thermald behavior) rather
  // than waiting until 75-85C SoC die overheating:
  //   - Level 1 (LIGHT):    >= 62.0C SoC die or >= 41.0C battery -> shave top turbo voltage bins
  //   - Level 2 (MODERATE): >= 68.0C SoC die or >= 43.5C battery -> shed prime core + uclamp 55%
  //   - Level 3 (SEVERE):   >= 75.0C SoC die or >= 46.0C battery -> uclamp 45% + 2.2-core cap
  //   - Level 4 (CRITICAL): >= 85.0C SoC die or >= 49.5C battery -> efficiency cores only
  if (soc_temp_decic >= 850 || bat_temp_decic >= 495) return 4;  // CRITICAL
  if (soc_temp_decic >= 750 || bat_temp_decic >= 460) return 3;  // SEVERE
  if (soc_temp_decic >= 680 || bat_temp_decic >= 435) return 2;  // MODERATE
  if (soc_temp_decic >= 620 || bat_temp_decic >= 410) return 1;  // LIGHT
  return 0;
}

// Hysteresis-stabilized thermal level transition: steps up immediately on heat spikes,
// and steps down only once BOTH SoC die (-4.0C..-5.0C) and battery skin (-1.5C) cool cleanly
// below the threshold so CPU/cpuset QoS never oscillates rapidly.
inline uint32_t compute_thermal_level_with_hysteresis(uint32_t prev_level, int soc_temp_decic,
                                                      int bat_temp_decic) {
  uint32_t raw = compute_thermal_level(soc_temp_decic, bat_temp_decic);
  if (raw >= prev_level) return raw;
  static constexpr int kDownSoc[5] = {0, 580, 640, 710, 800};
  static constexpr int kDownBat[5] = {0, 395, 420, 445, 480};
  uint32_t lvl = std::min<uint32_t>(prev_level, 4u);
  while (lvl > raw && soc_temp_decic <= kDownSoc[lvl] && bat_temp_decic <= kDownBat[lvl]) {
    --lvl;
  }
  return lvl;
}

// Pure proportional cpufreq cooling_device target calculator (zero SoC hardcoding):
// Many Sailfish OS hardware adaptations run without Android's userspace thermal daemon and
// leave kernel passive trip points at >= 90C (`cooling_device*/cur_state == 0`). Gently stepping
// `cpufreq-*` cooling states between 58C..76C SoC die shaves top high-voltage turbo OPPs before
// heat accumulates in the chassis, with 3.0C cool-down hysteresis.
inline int compute_cpufreq_cooling_target(int max_state, int soc_temp_decic, int prev_target = 0) {
  if (max_state <= 0) return 0;
  auto pct_state = [max_state](int pct) -> int {
    return std::clamp((max_state * pct + 50) / 100, 1, max_state);
  };
  int raw_band = 0;
  if (soc_temp_decic >= 760) raw_band = 4;
  else if (soc_temp_decic >= 700) raw_band = 3;
  else if (soc_temp_decic >= 640) raw_band = 2;
  else if (soc_temp_decic >= 580) raw_band = 1;

  int prev_band = 0;
  if (prev_target > 0) {
    if (prev_target >= pct_state(65)) prev_band = 4;
    else if (prev_target >= pct_state(50)) prev_band = 3;
    else if (prev_target >= pct_state(35)) prev_band = 2;
    else prev_band = 1;
  }

  int band = raw_band;
  if (raw_band < prev_band) {
    static constexpr int kReleaseSoc[5] = {0, 550, 610, 670, 730};
    band = prev_band;
    while (band > raw_band && soc_temp_decic <= kReleaseSoc[band]) {
      --band;
    }
  }
  switch (band) {
    case 4: return pct_state(65);
    case 3: return pct_state(50);
    case 2: return pct_state(35);
    case 1: return pct_state(20);
    default: return 0;
  }
}

// Host kernel RT util-clamp & dynamic sysfs `cpufreq-*` cooling controller:
// 1. Aligns `/proc/sys/kernel/sched_util_clamp_min_rt_default` to `0` (matching AOSP init.rc)
//    so 60Hz SCHED_FIFO display/audio threads do not force 100% turbo clocks across clusters.
// 2. Dynamically discovers `/sys/class/thermal/cooling_device*` of type `cpufreq-*` and applies
//    gentle proportional frequency ceilings when warm, without overriding higher external states.
class HostSchedCoolingController {
 public:
  struct CoolingDev {
    std::filesystem::path cur_state_path;
    int max_state = 0;
    int applied_state = 0;
  };

  void start(const std::filesystem::path &tz_root = "/sys/class/thermal",
             const std::filesystem::path &rt_uclamp_path =
                 "/proc/sys/kernel/sched_util_clamp_min_rt_default") {
    rt_uclamp_path_ = rt_uclamp_path;
    saved_rt_uclamp_ = -1;
    int cur_rt = read_int_file(rt_uclamp_path_, -1);
    if (cur_rt > 0) {
      if (write_int_file(rt_uclamp_path_, 0)) {
        saved_rt_uclamp_ = cur_rt;
        std::cerr << "SAILDROID_POWER=rt_uclamp_min|prev=" << cur_rt << "|set=0\n";
      }
    }

    devs_.clear();
    std::error_code ec;
    if (!std::filesystem::is_directory(tz_root, ec)) return;
    for (const auto &ent : std::filesystem::directory_iterator(tz_root, ec)) {
      std::string fn = ent.path().filename().string();
      if (fn.rfind("cooling_device", 0) != 0) continue;
      std::string t = read_line_file(ent.path() / "type");
      if (t.rfind("cpufreq-", 0) != 0) continue;
      int mx = read_int_file(ent.path() / "max_state", 0);
      if (mx <= 0) continue;
      devs_.push_back(CoolingDev{ent.path() / "cur_state", mx, 0});
    }
  }

  void update_for_soc_temp(int soc_temp_decic) {
    for (auto &d : devs_) {
      int target = compute_cpufreq_cooling_target(d.max_state, soc_temp_decic, d.applied_state);
      if (target == d.applied_state) continue;
      int live = read_int_file(d.cur_state_path, -1);
      if (live < 0) continue;
      // Never lower a higher cooling state actively imposed by kernel or another thermal daemon.
      if (live > d.applied_state && live > target) continue;
      if (write_int_file(d.cur_state_path, target)) {
        d.applied_state = target;
      }
    }
  }

  void release_cooling() {
    for (auto &d : devs_) {
      if (d.applied_state > 0) {
        int live = read_int_file(d.cur_state_path, -1);
        if (live == d.applied_state) {
          (void)write_int_file(d.cur_state_path, 0);
        }
        d.applied_state = 0;
      }
    }
  }

  void shutdown() {
    release_cooling();
    devs_.clear();
    if (saved_rt_uclamp_ > 0 && !rt_uclamp_path_.empty()) {
      (void)write_int_file(rt_uclamp_path_, saved_rt_uclamp_);
      saved_rt_uclamp_ = -1;
    }
  }

 private:
  static std::string read_line_file(const std::filesystem::path &p) {
    std::ifstream in(p);
    std::string s;
    if (!in || !std::getline(in, s)) return {};
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
  }

  static int read_int_file(const std::filesystem::path &p, int def) {
    std::string s = read_line_file(p);
    if (s.empty()) return def;
    try {
      return std::stoi(s);
    } catch (...) {
      return def;
    }
  }

  static bool write_int_file(const std::filesystem::path &p, int v) {
    std::ofstream out(p, std::ios::trunc);
    if (!out) return false;
    out << v;
    out.flush();
    return static_cast<bool>(out);
  }

  std::filesystem::path rt_uclamp_path_;
  int saved_rt_uclamp_ = -1;
  std::vector<CoolingDev> devs_;
};

inline PowerPolicyConfig load_power_config(const std::filesystem::path &path) {
  PowerPolicyConfig cfg;
  std::ifstream in(path);
  if (!in) return cfg;
  try {
    Json j = Json::parse(in);
    cfg.auto_freeze_enabled = j.value("auto_freeze_enabled", true);
    cfg.freeze_delay_sec = std::clamp(j.value("freeze_delay_sec", 15), 3, 300);
    cfg.zero_app_freeze_delay_sec = std::clamp(j.value("zero_app_freeze_delay_sec", 12), 5, 120);
    cfg.doze_on_screen_off = j.value("doze_on_screen_off", true);
    cfg.sf_power_off_on_screen_off = j.value("sf_power_off_on_screen_off", true);
    cfg.exempt_audio_playback = j.value("exempt_audio_playback", true);
    cfg.exempt_active_nav = j.value("exempt_active_nav", true);
    cfg.max_wakelock_lease_sec = std::clamp(j.value("max_wakelock_lease_sec", 180), 10, 600);
    if (j.contains("keepalive_whitelist") && j["keepalive_whitelist"].is_array()) {
      std::set<std::string> dedup;
      for (const auto &v : j["keepalive_whitelist"]) {
        if (!v.is_string()) continue;
        std::string pkg = v.get<std::string>();
        if (saildroid::policy::valid_package_name(pkg) && dedup.insert(pkg).second) {
          cfg.keepalive_whitelist.push_back(pkg);
        }
      }
    }
  } catch (...) {
  }
  return cfg;
}

inline bool save_power_config(const PowerPolicyConfig &cfg, const std::filesystem::path &path) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  Json j = {
      {"schema", "saildroid-container-power-v1"},
      {"auto_freeze_enabled", cfg.auto_freeze_enabled},
      {"freeze_delay_sec", cfg.freeze_delay_sec},
      {"zero_app_freeze_delay_sec", cfg.zero_app_freeze_delay_sec},
      {"doze_on_screen_off", cfg.doze_on_screen_off},
      {"sf_power_off_on_screen_off", cfg.sf_power_off_on_screen_off},
      {"exempt_audio_playback", cfg.exempt_audio_playback},
      {"exempt_active_nav", cfg.exempt_active_nav},
      {"max_wakelock_lease_sec", cfg.max_wakelock_lease_sec},
      {"keepalive_whitelist", cfg.keepalive_whitelist},
  };
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return false;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  return ::rename(tmp.c_str(), path.c_str()) == 0;
}

inline ContainerAutostartConfig load_autostart_config(
    const std::filesystem::path &path = "/home/art/data/settings/container-autostart.json") {
  ContainerAutostartConfig cfg;
  std::ifstream in(path);
  if (!in) return cfg;
  try {
    Json j = Json::parse(in);
    cfg.enabled = j.value("enabled", true);
    cfg.prewarm_freeze = j.value("prewarm_freeze", true);
  } catch (...) {
  }
  return cfg;
}

inline bool save_autostart_config(
    const ContainerAutostartConfig &cfg,
    const std::filesystem::path &path = "/home/art/data/settings/container-autostart.json") {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  Json j = {
      {"schema", "saildroid-container-autostart-v1"},
      {"enabled", cfg.enabled},
      {"prewarm_freeze", cfg.prewarm_freeze},
  };
  std::ofstream out(tmp, std::ios::trunc);
  if (!out) return false;
  out << j.dump(2) << "\n";
  out.close();
  ::chmod(tmp.c_str(), 0644);
  return ::rename(tmp.c_str(), path.c_str()) == 0;
}

// Pure deterministic state transition evaluator (unit-tested without D-Bus/root).
inline PowerDecision evaluate_power_transition(const PowerPolicyConfig &cfg,
                                               const PowerEvalInputs &in) {
  PowerDecision d;
  if (in.manual_freeze_forced) {
    d.target_state = SDHB_PWR_FROZEN;
    d.want_cgroup_freeze = true;
    d.want_doze = cfg.doze_on_screen_off;
    d.want_sf_off = cfg.sf_power_off_on_screen_off;
    d.want_bg_cpu_clamp = true;
    return d;
  }

  // Display ON (or DIM while unlocked): stay awake when apps are open/active, OR enter
  // Zero-App Deep Standby (`SDHB_PWR_FROZEN`, 0.0% CPU, <2ms thaw on launch) once all
  // Android apps/cards are closed for >= zero_app_freeze_delay_sec with no exemptions.
  bool screen_dark = (in.display_state == SDHB_DISP_OFF) ||
                     (in.display_state == SDHB_DISP_DIM && in.tklock_locked);
  if (!screen_dark) {
    if (in.zero_app_idle && cfg.auto_freeze_enabled) {
      bool has_exempt =
          (cfg.exempt_audio_playback && in.active_audio_streams > 0) ||
          (cfg.exempt_active_nav && in.active_nav_sessions > 0) ||
          !in.running_whitelisted_pkgs.empty() || in.active_wakelock_leases > 0;
      if (!has_exempt) {
        d.want_bg_cpu_clamp = true;
        int eff_idle_delay =
            in.sfos_psm_enabled ? std::min(cfg.zero_app_freeze_delay_sec, 5)
                                : cfg.zero_app_freeze_delay_sec;
        if (in.prewarm_fast_standby) eff_idle_delay = std::min(eff_idle_delay, 3);
        if (in.zero_app_idle_elapsed_sec >= eff_idle_delay) {
          d.target_state = SDHB_PWR_FROZEN;
          d.want_cgroup_freeze = true;
          d.exemption_reason = "zero_app_standby";
          return d;
        }
      }
    }
    d.target_state = SDHB_PWR_AWAKE;
    d.want_cgroup_freeze = false;
    d.want_doze = false;
    d.want_sf_off = false;
    d.want_bg_cpu_clamp = in.zero_app_idle;
    return d;
  }

  // Screen is OFF (or locked+dimmed): immediately engage Doze + SF off + CPU clamp.
  d.want_doze = cfg.doze_on_screen_off;
  d.want_sf_off = cfg.sf_power_off_on_screen_off;
  d.want_bg_cpu_clamp = true;

  // Evaluate smart exemptions that must keep running cleanly with screen off.
  if (cfg.exempt_audio_playback && in.active_audio_streams > 0) {
    d.target_state = SDHB_PWR_DOZE_EXEMPT;
    d.exemption_reason = "audio_playback";
    return d;
  }
  if (cfg.exempt_active_nav && in.active_nav_sessions > 0) {
    d.target_state = SDHB_PWR_DOZE_EXEMPT;
    d.exemption_reason = "active_nav";
    return d;
  }
  if (!in.running_whitelisted_pkgs.empty()) {
    d.target_state = SDHB_PWR_DOZE_EXEMPT;
    d.exemption_reason = "whitelist:" + in.running_whitelisted_pkgs.front();
    return d;
  }
  if (in.active_wakelock_leases > 0) {
    d.target_state = SDHB_PWR_DOZE_EXEMPT;
    d.exemption_reason = "wakelock_lease";
    return d;
  }

  int eff_delay = cfg.freeze_delay_sec;
  if (in.sfos_psm_enabled) eff_delay = std::min(eff_delay, 5);
  int eff_zero_delay =
      in.sfos_psm_enabled ? std::min(cfg.zero_app_freeze_delay_sec, 5)
                          : cfg.zero_app_freeze_delay_sec;
  if (in.prewarm_fast_standby) eff_zero_delay = std::min(eff_zero_delay, 3);
  bool zero_idle_ready = in.zero_app_idle && (in.zero_app_idle_elapsed_sec >= eff_zero_delay);

  // If the container was ALREADY frozen in `zero_app_standby` before display turned off, stay
  // frozen continuously without thawing to `SDHB_PWR_DOZE` for `eff_delay` seconds!
  if (cfg.auto_freeze_enabled && (in.screen_off_elapsed_sec >= eff_delay || zero_idle_ready)) {
    d.target_state = SDHB_PWR_FROZEN;
    d.want_cgroup_freeze = true;
    if (in.screen_off_elapsed_sec < eff_delay && zero_idle_ready) {
      d.exemption_reason = "zero_app_standby";
    }
  } else {
    d.target_state = SDHB_PWR_DOZE;
    d.want_cgroup_freeze = false;
  }
  return d;
}

// Audited wakelock lease manager: maps guest PARTIAL_WAKE_LOCK acquisitions into
// strict time-bounded leases so rogue Android apps cannot block SFOS suspend.
class WakelockAuditRegistry {
 public:
  struct Lease {
    std::string key;
    std::string package;
    std::string tag;
    uint64_t expires_mono_ms = 0;
    int granted_sec = 0;
  };

  struct AcquireResult {
    bool granted = false;
    int effective_sec = 0;
    std::string reason;
  };

  AcquireResult acquire(const std::string &pkg, const std::string &tag, int req_sec,
                        const PowerPolicyConfig &cfg, bool screen_dark, uint64_t now_ms) {
    prune_expired(now_ms);
    if (pkg.empty() || tag.empty()) return {false, 0, "empty_identity"};
    bool whitelisted = std::find(cfg.keepalive_whitelist.begin(), cfg.keepalive_whitelist.end(),
                                 pkg) != cfg.keepalive_whitelist.end();
    bool is_system = (pkg == "android" || pkg == "system" || pkg == "org.saildroid.ime");
    int cap_sec = cfg.max_wakelock_lease_sec;
    if (screen_dark && !whitelisted && !is_system) {
      // Unwhitelisted background apps during screen-off are capped to a short 15s grace
      // window (or denied if requesting >15s repeatedly) to guarantee deep sleep.
      if (req_sec <= 0) return {false, 0, "denied_unwhitelisted_screen_off"};
      cap_sec = std::min(cap_sec, 15);
    }
    int eff = std::clamp(req_sec > 0 ? req_sec : 30, 1, cap_sec);
    std::string k = pkg + "|" + tag;
    leases_[k] = Lease{k, pkg, tag, now_ms + static_cast<uint64_t>(eff) * 1000ULL, eff};
    return {true, eff, whitelisted ? "whitelisted" : (is_system ? "system" : "bounded_grace")};
  }

  bool release(const std::string &pkg, const std::string &tag) {
    return leases_.erase(pkg + "|" + tag) > 0;
  }

  uint32_t prune_expired(uint64_t now_ms) {
    for (auto it = leases_.begin(); it != leases_.end();) {
      if (now_ms >= it->second.expires_mono_ms) {
        it = leases_.erase(it);
      } else {
        ++it;
      }
    }
    return static_cast<uint32_t>(leases_.size());
  }

  uint32_t active_count(uint64_t now_ms) { return prune_expired(now_ms); }

  std::vector<Lease> snapshot(uint64_t now_ms) {
    prune_expired(now_ms);
    std::vector<Lease> out;
    out.reserve(leases_.size());
    for (const auto &[_, v] : leases_) out.push_back(v);
    return out;
  }

 private:
  std::map<std::string, Lease> leases_;
};

// Pure sysfs host power_supply + thermal_zone reader (zero hardcoded driver names).
inline HostPowerThermalTelemetry read_host_power_thermal_telemetry(
    const std::filesystem::path &ps_root = "/sys/class/power_supply",
    const std::filesystem::path &tz_root = "/sys/class/thermal") {
  HostPowerThermalTelemetry t;
  auto read_line = [](const std::filesystem::path &p) -> std::string {
    std::ifstream in(p);
    std::string s;
    if (!in || !std::getline(in, s)) return {};
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
  };
  auto read_int = [&](const std::filesystem::path &p, int def) -> int {
    std::string s = read_line(p);
    if (s.empty()) return def;
    try {
      return std::stoi(s);
    } catch (...) {
      return def;
    }
  };

  std::error_code ec;
  if (std::filesystem::is_directory(ps_root, ec)) {
    for (const auto &ent : std::filesystem::directory_iterator(ps_root, ec)) {
      std::string type = read_line(ent.path() / "type");
      if (type == "Battery") {
        int cap = read_int(ent.path() / "capacity", -1);
        if (cap >= 0 && cap <= 100) {
          t.battery_valid = true;
          t.battery_pct = cap;
        }
        std::string st = read_line(ent.path() / "status");
        if (st == "Charging") t.battery_status = 2;
        else if (st == "Discharging") t.battery_status = 3;
        else if (st == "Not charging") t.battery_status = 4;
        else if (st == "Full") t.battery_status = 5;
        else t.battery_status = 1;

        int raw_temp = read_int(ent.path() / "temp", 280);
        if (raw_temp > 1000) raw_temp /= 100;  // normalize millidegree C -> tenths C
        t.battery_temp_decic = std::clamp(raw_temp, -200, 900);
        t.battery_voltage_uv = read_int(ent.path() / "voltage_now", 0);
        t.battery_current_ua = read_int(ent.path() / "current_now", 0);
      } else if (type == "Mains" || type == "Wireless") {
        if (read_int(ent.path() / "online", 0) == 1) t.ac_online = true;
      } else if (type == "USB" || type == "USB_PD" || type == "USB_DCP" || type == "USB_CDP") {
        if (read_int(ent.path() / "online", 0) == 1) t.usb_online = true;
        else if (read_line(ent.path() / "status") == "Charging") t.usb_online = true;
      }
    }
  }

  int max_soc_decic = -1;
  if (std::filesystem::is_directory(tz_root, ec)) {
    for (const auto &ent : std::filesystem::directory_iterator(tz_root, ec)) {
      std::string name = ent.path().filename().string();
      if (name.rfind("thermal_zone", 0) != 0) continue;
      std::string ztype = read_line(ent.path() / "type");
      std::string low = ztype;
      std::transform(low.begin(), low.end(), low.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      bool is_soc = (low.find("cpu") != std::string::npos || low.find("soc") != std::string::npos ||
                     low.find("skin") != std::string::npos || low.find("tsens") != std::string::npos);
      if (!is_soc) continue;
      int raw = read_int(ent.path() / "temp", -1);
      if (raw <= 0 || raw > 150000) continue;
      int decic = (raw > 1000) ? (raw / 100) : raw;
      if (decic > max_soc_decic) max_soc_decic = decic;
    }
  }
  if (max_soc_decic > 0) t.soc_temp_decic = max_soc_decic;
  t.thermal_level = compute_thermal_level(t.soc_temp_decic, t.battery_temp_decic);
  return t;
}

struct EpollWakeupTarget {
  int pid = -1;
  int epfd = -1;
  int tfd = -1;
  uint32_t new_events = 0;
  uint64_t data_u64 = 0;
};

// Pure deterministic parser for Linux `/proc/<pid>/fdinfo/<epfd>` `tfd:` entries carrying
// `EPOLLWAKEUP` (0x20000000) without `EPOLLEXCLUSIVE` (0x10000000).
inline void parse_epoll_fdinfo_wakeup_targets(int pid, int epfd, std::istream &in,
                                              std::vector<EpollWakeupTarget> &out) {
  constexpr uint32_t kEpollWakeupBit = 0x20000000U;
  constexpr uint32_t kEpollExclusiveBit = 0x10000000U;
  std::string line;
  while (std::getline(in, line)) {
    if (line.compare(0, 4, "tfd:") != 0) continue;
    int tfd = -1;
    uint32_t ev_mask = 0;
    uint64_t data_val = 0;
    std::istringstream iss(line);
    std::string tok_tfd, tok_ev, tok_data;
    if (!(iss >> tok_tfd >> std::dec >> tfd >> tok_ev >> std::hex >> ev_mask >> tok_data >>
          std::hex >> data_val)) {
      continue;
    }
    if (tok_tfd != "tfd:" || tok_ev != "events:" || tok_data != "data:" || tfd < 0) continue;
    if ((ev_mask & kEpollWakeupBit) == 0 || (ev_mask & kEpollExclusiveBit) != 0) continue;
    out.push_back(EpollWakeupTarget{pid, epfd, tfd, ev_mask & ~kEpollWakeupBit, data_val});
  }
}

// Strip kernel EPOLLWAKEUP (0x20000000) from epoll descriptors inside a container cgroup tree
// so frozen guest processes (`system_server` AlarmManager timerfds, EventHub inotify/input FDs,
// `statsd`, etc.) never leave an active `[timerfd]` / `eventpoll` kernel `wakeup_source` blocking
// host Linux `s2idle` / `deep` suspend while `cgroup.freeze=1`.
// Runs modifications inside a dedicated `std::thread` with `unshare(CLONE_FILES)` so temporary
// `dup3(..., target_tfd)` operations are 100% isolated from `saildroid-containerd`'s FD table.
inline int disarm_cgroup_epoll_wakeups(const std::filesystem::path &cgroup_dir) {
#if defined(__linux__)
#ifndef SYS_pidfd_open
#if defined(__aarch64__)
#define SYS_pidfd_open 434
#elif defined(__x86_64__)
#define SYS_pidfd_open 434
#endif
#endif
#ifndef SYS_pidfd_getfd
#if defined(__aarch64__)
#define SYS_pidfd_getfd 438
#elif defined(__x86_64__)
#define SYS_pidfd_getfd 438
#endif
#endif
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_getfd)
  std::set<int> pids;
  auto collect_procs = [&](const std::filesystem::path &procs_file) {
    std::ifstream in(procs_file);
    int pid = 0;
    while (in >> pid) {
      if (pid > 1) pids.insert(pid);
    }
  };
  std::error_code ec;
  if (!std::filesystem::is_directory(cgroup_dir, ec)) return 0;
  collect_procs(cgroup_dir / "cgroup.procs");
  for (const auto &sub : std::filesystem::directory_iterator(cgroup_dir, ec)) {
    if (sub.is_directory(ec)) collect_procs(sub.path() / "cgroup.procs");
  }
  if (pids.empty()) return 0;

  std::vector<EpollWakeupTarget> targets;
  for (int pid : pids) {
    std::filesystem::path fdinfo_dir =
        std::filesystem::path("/proc") / std::to_string(pid) / "fdinfo";
    if (!std::filesystem::is_directory(fdinfo_dir, ec)) continue;
    for (const auto &fde : std::filesystem::directory_iterator(fdinfo_dir, ec)) {
      int epfd = -1;
      try {
        epfd = std::stoi(fde.path().filename().string());
      } catch (...) {
        continue;
      }
      if (epfd < 0) continue;
      std::ifstream fin(fde.path());
      if (!fin) continue;
      parse_epoll_fdinfo_wakeup_targets(pid, epfd, fin, targets);
    }
  }
  if (targets.empty()) return 0;

  int disarmed = 0;
  std::thread worker([&targets, &disarmed]() {
    if (::unshare(CLONE_FILES) != 0) return;
    int cur_pid = -1;
    int cur_pidfd = -1;
    auto close_pidfd = [&]() {
      if (cur_pidfd >= 0) {
        ::close(cur_pidfd);
        cur_pidfd = -1;
      }
      cur_pid = -1;
    };
    for (const auto &t : targets) {
      if (t.pid != cur_pid) {
        close_pidfd();
        cur_pidfd = static_cast<int>(::syscall(SYS_pidfd_open, t.pid, 0));
        if (cur_pidfd < 0) continue;
        cur_pid = t.pid;
      }
      int dup_ep = static_cast<int>(::syscall(SYS_pidfd_getfd, cur_pidfd, t.epfd, 0));
      if (dup_ep < 0) continue;
      int dup_tf = static_cast<int>(::syscall(SYS_pidfd_getfd, cur_pidfd, t.tfd, 0));
      if (dup_tf < 0) {
        ::close(dup_ep);
        continue;
      }
      // If `dup_ep` happened to land on numeric slot `t.tfd`, move `dup_ep` above 512 first.
      if (dup_ep == t.tfd) {
        int moved_ep = ::fcntl(dup_ep, F_DUPFD_CLOEXEC, 512);
        if (moved_ep >= 0) {
          ::close(dup_ep);
          dup_ep = moved_ep;
        }
      }
      int saved_slot = -1;
      bool placed = false;
      if (dup_tf == t.tfd) {
        placed = true;
      } else {
        saved_slot = ::fcntl(t.tfd, F_DUPFD_CLOEXEC, 512);
        if (::dup3(dup_tf, t.tfd, O_CLOEXEC) == t.tfd) {
          placed = true;
        }
      }
      if (placed) {
        struct epoll_event ev{};
        ev.events = t.new_events;
        ev.data.u64 = t.data_u64;
        if (::epoll_ctl(dup_ep, EPOLL_CTL_MOD, t.tfd, &ev) == 0) {
          ++disarmed;
        }
        if (dup_tf != t.tfd) {
          ::close(t.tfd);
          if (saved_slot >= 0) {
            (void)::dup3(saved_slot, t.tfd, O_CLOEXEC);
          }
        }
      }
      if (saved_slot >= 0) ::close(saved_slot);
      ::close(dup_tf);
      ::close(dup_ep);
    }
    close_pidfd();
  });
  worker.join();
  return disarmed;
#else
  (void)cgroup_dir;
  return 0;
#endif
#else
  (void)cgroup_dir;
  return 0;
#endif
}

// Host-side controller owned by ActiveSlot inside saildroid-containerd.
class ContainerPowerController {
 public:
  using GuestEventFn = std::function<bool(const Json &)>;
  using GuestExecFn = std::function<void(const std::vector<std::string> &)>;
  using FreezeCbFn = std::function<void(bool frozen, bool bg_clamp, uint32_t thermal_level)>;
  using QueryAudioFn = std::function<uint32_t()>;
  using QueryPkgsFn = std::function<std::vector<std::string>()>;

  std::filesystem::path config_path = "/home/art/data/settings/container-power.json";

  bool start(const std::string &slot_id, saildroid::hal::SdhbStateMemfd *state_memfd,
             GuestEventFn push_event_fn, GuestExecFn guest_exec_fn, FreezeCbFn freeze_cb_fn,
             QueryAudioFn query_audio_fn, QueryPkgsFn query_pkgs_fn) {
    shutdown();
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = false;
      slot_id_ = slot_id;
      cgroup_dir_ = std::filesystem::path("/sys/fs/cgroup") / ("saildroid-slot-" + slot_id);
      std::error_code ec;
      freeze_supported_ = std::filesystem::is_regular_file(cgroup_dir_ / "cgroup.freeze", ec);
      state_memfd_ = state_memfd;
      push_event_ = std::move(push_event_fn);
      guest_exec_ = std::move(guest_exec_fn);
      freeze_cb_ = std::move(freeze_cb_fn);
      query_audio_ = std::move(query_audio_fn);
      query_pkgs_ = std::move(query_pkgs_fn);
      cfg_ = load_power_config(config_path);
      display_state_ = SDHB_DISP_ON;
      tklock_locked_ = false;
      sfos_psm_ = false;
      cur_power_state_ = SDHB_PWR_AWAKE;
      is_frozen_ = false;
      doze_applied_ = false;
      sf_off_applied_ = false;
      bg_clamp_applied_ = false;
      manual_freeze_forced_ = false;
      zero_app_idle_ = false;
      zero_app_idle_since_ms_ = 0;
      prewarm_fast_standby_ = false;
      wake_requested_ = false;
      mce_keepalive_held_ = false;
      guest_audio_streams_ = 0;
      guest_nav_sessions_ = 0;
      host_audio_streams_ = 0;
      freeze_count_ = 0;
      frozen_total_ms_ = 0;
      last_exemption_.clear();
      host_cooling_.start();
      last_telemetry_ = read_host_power_thermal_telemetry();
      host_cooling_.update_for_soc_temp(last_telemetry_.soc_temp_decic);
      // Sentinel forces the first governor tick to push initial thermal level into mem QoS
      // even when the device boots already warm.
      applied_thermal_level_ = UINT32_MAX;
      publish_state_locked();
    }

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    mce_thread_ = std::thread([this]() { run_mce_watcher(); });
#endif
    gov_thread_ = std::thread([this]() { run_governor(); });
    return freeze_supported_;
  }

  // Immediate synchronous wake (<5ms kernel cgroup.freeze=0) when user taps an app
  // icon, Switcher card, or screen turns ON.
  void notify_wake(const std::string &reason = "wake") {
    std::unique_lock<std::mutex> lk(mu_);
    manual_freeze_forced_ = false;
    wake_requested_ = true;
    if (reason == "launch" || reason == "card_activate") {
      zero_app_idle_ = false;
      zero_app_idle_since_ms_ = 0;
      prewarm_fast_standby_ = false;
    } else if (zero_app_idle_) {
      // Transient status/cleanup poke while 0 apps remain open: restart short idle grace timer
      zero_app_idle_since_ms_ = mono_ms();
    }
    bool was_frozen = is_frozen_;
    if (was_frozen) {
      set_cgroup_freeze_locked(false);
    }
    if (cur_power_state_ != SDHB_PWR_AWAKE) {
      cur_power_state_ = SDHB_PWR_AWAKE;
      last_exemption_.clear();
      // Always wake guest PowerManager (`KEYCODE_WAKEUP` + `dismiss-keyguard`) on ANY thaw from
      // `cgroup.freeze=1` (including `zero_app_standby`) because `CLOCK_MONOTONIC` advances
      // while frozen and can otherwise trip Android's internal user-activity sleep timer!
      bool need_unforce = was_frozen || doze_applied_ || sf_off_applied_;
      doze_applied_ = false;
      sf_off_applied_ = false;
      bg_clamp_applied_ = false;
      publish_state_locked();
      auto fcb = freeze_cb_;
      auto pe = push_event_;
      auto ge = guest_exec_;
      uint32_t tlv = last_telemetry_.thermal_level;
      applied_thermal_level_ = tlv;
      lk.unlock();
      if (fcb) fcb(false, false, tlv);
      if (need_unforce) dispatch_guest_wake(pe, ge);
      cv_.notify_all();
      std::cerr << "SAILDROID_POWER=wake|slot=" << slot_id_ << "|reason=" << reason
                << "|was_frozen=" << (was_frozen ? 1 : 0) << "\n";
      return;
    }
    lk.unlock();
    cv_.notify_all();
  }

  void set_prewarm_fast_standby(bool fast) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      prewarm_fast_standby_ = fast;
      wake_requested_ = true;
    }
    cv_.notify_all();
  }

  bool is_prewarm_fast_standby() {
    std::lock_guard<std::mutex> lk(mu_);
    return prewarm_fast_standby_;
  }

  // Update whether 0 Android user apps/cards are currently open or launching.
  void set_zero_app_idle(bool idle) {
    bool wake_fast = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (idle == zero_app_idle_) return;
      zero_app_idle_ = idle;
      zero_app_idle_since_ms_ = idle ? mono_ms() : 0;
      wake_requested_ = true;
      if (!idle && is_frozen_ && !is_screen_dark_locked() && !manual_freeze_forced_) {
        wake_fast = true;
      }
    }
    if (wake_fast) {
      notify_wake("app_active");
    } else {
      cv_.notify_all();
    }
  }

  bool is_screen_dark() {
    std::lock_guard<std::mutex> lk(mu_);
    return is_screen_dark_locked();
  }

  bool is_cgroup_frozen() {
    std::lock_guard<std::mutex> lk(mu_);
    return is_frozen_;
  }

  int disarm_guest_epoll_wakeups() {
    std::filesystem::path cg;
    std::string sid;
    {
      std::lock_guard<std::mutex> lk(mu_);
      cg = cgroup_dir_;
      sid = slot_id_;
    }
    int n = disarm_cgroup_epoll_wakeups(cg);
    if (n > 0) {
      std::cerr << "SAILDROID_POWER=disarmed_epoll_wakeups|slot=" << sid << "|count=" << n << "\n";
    }
    return n;
  }

  // Called by SDHB v2 broker when guest reports active audio/nav/service state.
  void report_guest_keepalive(uint32_t audio_streams, uint32_t nav_sessions,
                              const std::vector<std::string> &active_pkgs) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      guest_audio_streams_ = audio_streams;
      guest_nav_sessions_ = nav_sessions;
      guest_reported_pkgs_ = active_pkgs;
      wake_requested_ = true;
      publish_state_locked();
    }
    cv_.notify_all();
  }

  // Called by SDHB v2 broker for audited PARTIAL_WAKE_LOCK leases.
  WakelockAuditRegistry::AcquireResult acquire_wakelock(const std::string &pkg,
                                                        const std::string &tag, int req_sec) {
    WakelockAuditRegistry::AcquireResult res;
    bool need_mce_start = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      bool dark = is_screen_dark_locked();
      res = wakelocks_.acquire(pkg, tag, req_sec, cfg_, dark, mono_ms());
      uint32_t cnt = wakelocks_.active_count(mono_ms());
      if (res.granted && cnt > 0 && !mce_keepalive_held_) {
        mce_keepalive_held_ = true;
        need_mce_start = true;
      }
      if (res.granted) wake_requested_ = true;
      publish_state_locked();
    }
    if (need_mce_start) call_mce_keepalive(true);
    cv_.notify_all();
    return res;
  }

  bool release_wakelock(const std::string &pkg, const std::string &tag) {
    bool removed = false;
    bool need_mce_stop = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      removed = wakelocks_.release(pkg, tag);
      if (wakelocks_.active_count(mono_ms()) == 0 && mce_keepalive_held_) {
        mce_keepalive_held_ = false;
        need_mce_stop = true;
      }
      if (removed) wake_requested_ = true;
      publish_state_locked();
    }
    if (need_mce_stop) call_mce_keepalive(false);
    cv_.notify_all();
    return removed;
  }

  Json manual_freeze() {
    std::filesystem::path cg_events;
    {
      std::unique_lock<std::mutex> lk(mu_);
      if (!freeze_supported_) {
        return Json{{"ok", false}, {"detail", "Kernel cgroup.freeze not available for slot"}};
      }
      manual_freeze_forced_ = true;
      wake_requested_ = true;
      cg_events = cgroup_dir_ / "cgroup.events";
      cv_.notify_all();
      cv_.wait_for(lk, std::chrono::milliseconds(1500),
                   [this]() { return stop_ || is_frozen_; });
    }
    wait_cgroup_events_token(cg_events, "frozen 1", 800);
    return status_json();
  }

  Json manual_thaw() {
    notify_wake("manual_thaw");
    return status_json();
  }

  Json update_policy(const Json &req) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (req.contains("auto_freeze_enabled") && req["auto_freeze_enabled"].is_boolean()) {
        cfg_.auto_freeze_enabled = req["auto_freeze_enabled"].get<bool>();
      }
      if (req.contains("freeze_delay_sec") && req["freeze_delay_sec"].is_number_integer()) {
        cfg_.freeze_delay_sec = std::clamp(req["freeze_delay_sec"].get<int>(), 3, 300);
      }
      if (req.contains("doze_on_screen_off") && req["doze_on_screen_off"].is_boolean()) {
        cfg_.doze_on_screen_off = req["doze_on_screen_off"].get<bool>();
      }
      if (req.contains("sf_power_off_on_screen_off") &&
          req["sf_power_off_on_screen_off"].is_boolean()) {
        cfg_.sf_power_off_on_screen_off = req["sf_power_off_on_screen_off"].get<bool>();
      }
      if (req.contains("exempt_audio_playback") && req["exempt_audio_playback"].is_boolean()) {
        cfg_.exempt_audio_playback = req["exempt_audio_playback"].get<bool>();
      }
      if (req.contains("exempt_active_nav") && req["exempt_active_nav"].is_boolean()) {
        cfg_.exempt_active_nav = req["exempt_active_nav"].get<bool>();
      }
      if (req.contains("max_wakelock_lease_sec") &&
          req["max_wakelock_lease_sec"].is_number_integer()) {
        cfg_.max_wakelock_lease_sec =
            std::clamp(req["max_wakelock_lease_sec"].get<int>(), 10, 600);
      }
      if (req.contains("whitelist_package") && req["whitelist_package"].is_string() &&
          req.contains("keepalive") && req["keepalive"].is_boolean()) {
        std::string pkg = req["whitelist_package"].get<std::string>();
        if (!saildroid::policy::valid_package_name(pkg)) {
          return Json{{"ok", false}, {"detail", "Invalid package name for keepalive whitelist"}};
        }
        bool keep = req["keepalive"].get<bool>();
        auto &wl = cfg_.keepalive_whitelist;
        wl.erase(std::remove(wl.begin(), wl.end(), pkg), wl.end());
        if (keep) wl.push_back(pkg);
      }
      (void)save_power_config(cfg_, config_path);
      wake_requested_ = true;
    }
    cv_.notify_all();
    return status_json();
  }

  Json status_json() {
    std::lock_guard<std::mutex> lk(mu_);
    int live_freeze_val = read_cgroup_freeze_locked();
    uint64_t total_ms = frozen_total_ms_;
    if (is_frozen_ && frozen_since_ms_ > 0) {
      uint64_t now = mono_ms();
      if (now > frozen_since_ms_) total_ms += (now - frozen_since_ms_);
    }
    uint32_t active_wl = wakelocks_.active_count(mono_ms());
    return Json{
        {"ok", true},
        {"slot_id", slot_id_},
        {"freeze_supported", freeze_supported_},
        {"power_state", power_state_name(cur_power_state_)},
        {"display_state", display_state_name(display_state_)},
        {"tklock_locked", tklock_locked_},
        {"sfos_psm_enabled", sfos_psm_},
        {"cgroup_frozen", live_freeze_val == 1},
        {"exemption_reason", last_exemption_},
        {"active_audio_streams", std::max(host_audio_streams_, guest_audio_streams_)},
        {"active_nav_sessions", guest_nav_sessions_},
        {"active_wakelock_leases", active_wl},
        {"mce_keepalive_held", mce_keepalive_held_},
        {"freeze_count", freeze_count_},
        {"frozen_total_sec", static_cast<int64_t>(total_ms / 1000ULL)},
        {"battery_pct", last_telemetry_.battery_pct},
        {"battery_status", last_telemetry_.battery_status},
        {"battery_temp_c", last_telemetry_.battery_temp_decic / 10.0},
        {"soc_temp_c", last_telemetry_.soc_temp_decic / 10.0},
        {"thermal_level", last_telemetry_.thermal_level},
        {"zero_app_idle", zero_app_idle_},
        {"policy",
         {
             {"auto_freeze_enabled", cfg_.auto_freeze_enabled},
             {"freeze_delay_sec", cfg_.freeze_delay_sec},
             {"zero_app_freeze_delay_sec", cfg_.zero_app_freeze_delay_sec},
             {"doze_on_screen_off", cfg_.doze_on_screen_off},
             {"sf_power_off_on_screen_off", cfg_.sf_power_off_on_screen_off},
             {"exempt_audio_playback", cfg_.exempt_audio_playback},
             {"exempt_active_nav", cfg_.exempt_active_nav},
             {"max_wakelock_lease_sec", cfg_.max_wakelock_lease_sec},
             {"keepalive_whitelist", cfg_.keepalive_whitelist},
         }},
    };
  }

  std::vector<std::string> exempt_background_packages() {
    std::lock_guard<std::mutex> lk(mu_);
    std::set<std::string> uniq(cfg_.keepalive_whitelist.begin(), cfg_.keepalive_whitelist.end());
    for (const auto &p : guest_reported_pkgs_) {
      if (!p.empty()) uniq.insert(p);
    }
    return std::vector<std::string>(uniq.begin(), uniq.end());
  }

  void shutdown() {
    bool release_mce = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
      wake_requested_ = true;
      if (is_frozen_) {
        set_cgroup_freeze_locked(false);
      }
      host_cooling_.shutdown();
      if (mce_keepalive_held_) {
        mce_keepalive_held_ = false;
        release_mce = true;
      }
    }
    if (release_mce) call_mce_keepalive(false);
    cv_.notify_all();
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    {
      std::lock_guard<std::mutex> lk(mce_mu_);
      if (mce_loop_) g_main_loop_quit(mce_loop_);
    }
    if (mce_thread_.joinable()) mce_thread_.join();
#endif
    if (gov_thread_.joinable()) gov_thread_.join();
  }

  ~ContainerPowerController() { shutdown(); }

 private:
  static uint64_t mono_ms() { return saildroid::hal::sdhb_mono_ns() / 1000000ULL; }

  bool is_screen_dark_locked() const {
    return (display_state_ == SDHB_DISP_OFF) ||
           (display_state_ == SDHB_DISP_DIM && tklock_locked_);
  }

  int read_cgroup_freeze_locked() const {
    if (!freeze_supported_) return 0;
    std::ifstream in(cgroup_dir_ / "cgroup.freeze");
    int v = 0;
    if (in >> v) return v;
    return 0;
  }

  static void wait_cgroup_events_token(const std::filesystem::path &events_file,
                                       const char *token, int timeout_ms) {
    auto has_token = [&]() -> bool {
      std::ifstream in(events_file);
      if (!in) return true;
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str().find(token) != std::string::npos;
    };
    if (has_token()) return;
    int ifd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return;
    (void)::inotify_add_watch(ifd, events_file.c_str(), IN_MODIFY);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!has_token()) {
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) break;
      int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
      struct pollfd pfd = {ifd, POLLIN, 0};
      if (::poll(&pfd, 1, std::max(1, rem)) <= 0) break;
      char drain[256];
      while (::read(ifd, drain, sizeof(drain)) > 0) {}
    }
    ::close(ifd);
  }

  void set_cgroup_freeze_locked(bool freeze) {
    if (!freeze_supported_) return;
    std::ofstream out(cgroup_dir_ / "cgroup.freeze", std::ios::trunc);
    if (!out) return;
    out << (freeze ? "1" : "0");
    out.flush();
    if (!out) return;
    uint64_t now = mono_ms();
    if (freeze && !is_frozen_) {
      is_frozen_ = true;
      frozen_since_ms_ = now;
      ++freeze_count_;
      cv_.notify_all();
      int stripped = disarm_cgroup_epoll_wakeups(cgroup_dir_);
      if (stripped > 0) {
        std::cerr << "SAILDROID_POWER=disarmed_epoll_wakeups|slot=" << slot_id_
                  << "|count=" << stripped << "\n";
      }
    } else if (!freeze && is_frozen_) {
      is_frozen_ = false;
      if (frozen_since_ms_ > 0 && now > frozen_since_ms_) {
        frozen_total_ms_ += (now - frozen_since_ms_);
      }
      frozen_since_ms_ = 0;
      cv_.notify_all();
    }
  }

  void publish_state_locked() {
    if (!state_memfd_ || !state_memfd_->valid()) return;
    uint64_t total_ms = frozen_total_ms_;
    if (is_frozen_ && frozen_since_ms_ > 0) {
      uint64_t now = mono_ms();
      if (now > frozen_since_ms_) total_ms += (now - frozen_since_ms_);
    }
    uint32_t wl_cnt = wakelocks_.active_count(mono_ms());
    state_memfd_->update([&](SdhbHostStatePayload &p) {
      p.display_state = display_state_;
      p.tklock_locked = tklock_locked_ ? 1u : 0u;
      p.sfos_psm_enabled = sfos_psm_ ? 1u : 0u;
      p.container_power_state = cur_power_state_;
      if (last_telemetry_.battery_valid) {
        p.battery_pct = last_telemetry_.battery_pct;
        p.battery_status = last_telemetry_.battery_status;
      }
      p.ac_online = last_telemetry_.ac_online ? 1u : 0u;
      p.usb_online = last_telemetry_.usb_online ? 1u : 0u;
      p.battery_temp_decic = last_telemetry_.battery_temp_decic;
      p.battery_voltage_uv = last_telemetry_.battery_voltage_uv;
      p.battery_current_ua = last_telemetry_.battery_current_ua;
      p.soc_temp_decic = last_telemetry_.soc_temp_decic;
      p.thermal_level = last_telemetry_.thermal_level;
      p.active_audio_streams = std::max(host_audio_streams_, guest_audio_streams_);
      p.active_nav_sessions = guest_nav_sessions_;
      p.active_wakelock_leases = wl_cnt;
      p.freeze_count = freeze_count_;
      p.frozen_total_ms = total_ms;
    });
  }

  static void dispatch_guest_sleep(const GuestEventFn &pe, const GuestExecFn &ge, bool doze,
                                   bool sf_off) {
    Json ev = {{"event", "screen_off"}, {"doze", doze}, {"sf_power_off", sf_off}};
    if (pe && pe(ev)) return;
    // Fallback when saildroid-guestd is not yet connected
    if (ge && doze) {
      ge({"/system/bin/dumpsys", "deviceidle", "force-idle"});
    }
  }

  static void dispatch_guest_wake(const GuestEventFn &pe, const GuestExecFn &ge) {
    Json ev = {{"event", "screen_on"}, {"doze", false}, {"sf_power_off", false}};
    if (pe && pe(ev)) return;
    if (ge) {
      ge({"/system/bin/dumpsys", "deviceidle", "unforce"});
    }
  }

  static void dispatch_guest_battery(const GuestEventFn &pe, const GuestExecFn &ge,
                                     const HostPowerThermalTelemetry &t) {
    if (!t.battery_valid) return;
    Json ev = {{"event", "battery_sync"},
               {"level", t.battery_pct},
               {"status", t.battery_status},
               {"temp", t.battery_temp_decic},
               {"ac", t.ac_online},
               {"usb", t.usb_online}};
    if (pe && pe(ev)) return;
    if (ge) {
      ge({"/system/bin/sh", "-c",
          "/system/bin/cmd battery set level " + std::to_string(t.battery_pct) +
              " && /system/bin/cmd battery set status " + std::to_string(t.battery_status) +
              " && /system/bin/cmd battery set temp " + std::to_string(t.battery_temp_decic) +
              " && /system/bin/cmd battery set ac " + (t.ac_online ? "1" : "0") +
              " && /system/bin/cmd battery set usb " + (t.usb_online ? "1" : "0")});
    }
  }

  void call_mce_keepalive(bool start_ka) {
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
    GError *err = nullptr;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (!sys) {
      if (err) g_error_free(err);
      return;
    }
    const char *method = start_ka ? "req_cpu_keepalive_start" : "req_cpu_keepalive_stop";
    GVariant *r = g_dbus_connection_call_sync(sys, "com.nokia.mce", "/com/nokia/mce/request",
                                              "com.nokia.mce.request", method, nullptr, nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
    if (r) g_variant_unref(r);
    if (err) g_error_free(err);
    g_object_unref(sys);
#else
    (void)start_ka;
#endif
  }

#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
  static void on_mce_display_signal(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                    const gchar *, GVariant *params, gpointer udata) {
    auto *self = static_cast<ContainerPowerController *>(udata);
    if (!self || !params) return;
    const gchar *st = "";
    g_variant_get(params, "(&s)", &st);
    self->on_mce_display_changed(parse_mce_display_status(st ? st : "on"));
  }

  static void on_mce_tklock_signal(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                   const gchar *, GVariant *params, gpointer udata) {
    auto *self = static_cast<ContainerPowerController *>(udata);
    if (!self || !params) return;
    const gchar *tk = "";
    g_variant_get(params, "(&s)", &tk);
    self->on_mce_tklock_changed(tk && std::strcmp(tk, "unlocked") != 0);
  }

  static void on_mce_psm_signal(GDBusConnection *, const gchar *, const gchar *, const gchar *,
                                const gchar *, GVariant *params, gpointer udata) {
    auto *self = static_cast<ContainerPowerController *>(udata);
    if (!self || !params) return;
    gboolean psm = FALSE;
    g_variant_get(params, "(b)", &psm);
    self->on_mce_psm_changed(psm == TRUE);
  }

  void run_mce_watcher() {
    GMainContext *ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    GError *err = nullptr;
    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (!sys) {
      if (err) g_error_free(err);
      g_main_context_pop_thread_default(ctx);
      g_main_context_unref(ctx);
      return;
    }

    // Query initial MCE state once on startup
    if (GVariant *r = g_dbus_connection_call_sync(
            sys, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
            "get_display_status", nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 1000,
            nullptr, &err)) {
      const gchar *st = "";
      g_variant_get(r, "(&s)", &st);
      on_mce_display_changed(parse_mce_display_status(st ? st : "on"));
      g_variant_unref(r);
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }
    if (GVariant *r = g_dbus_connection_call_sync(
            sys, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
            "get_tklock_mode", nullptr, G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 1000,
            nullptr, &err)) {
      const gchar *tk = "";
      g_variant_get(r, "(&s)", &tk);
      on_mce_tklock_changed(tk && std::strcmp(tk, "unlocked") != 0);
      g_variant_unref(r);
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }
    if (GVariant *r = g_dbus_connection_call_sync(
            sys, "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request",
            "get_psm_state", nullptr, G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr,
            &err)) {
      gboolean psm = FALSE;
      g_variant_get(r, "(b)", &psm);
      on_mce_psm_changed(psm == TRUE);
      g_variant_unref(r);
    } else if (err) {
      g_error_free(err);
      err = nullptr;
    }

    guint s1 = g_dbus_connection_signal_subscribe(
        sys, "com.nokia.mce", "com.nokia.mce.signal", "display_status_ind",
        "/com/nokia/mce/signal", nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_mce_display_signal, this,
        nullptr);
    guint s2 = g_dbus_connection_signal_subscribe(
        sys, "com.nokia.mce", "com.nokia.mce.signal", "tklock_mode_ind", "/com/nokia/mce/signal",
        nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_mce_tklock_signal, this, nullptr);
    guint s3 = g_dbus_connection_signal_subscribe(
        sys, "com.nokia.mce", "com.nokia.mce.signal", "psm_state_ind", "/com/nokia/mce/signal",
        nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_mce_psm_signal, this, nullptr);

    GMainLoop *lp = g_main_loop_new(ctx, FALSE);
    {
      std::lock_guard<std::mutex> lk(mce_mu_);
      mce_loop_ = lp;
      if (stop_) g_main_loop_quit(lp);
    }
    std::cerr << "SAILDROID_POWER=mce_subscribed|slot=" << slot_id_ << "\n";
    g_main_loop_run(lp);
    {
      std::lock_guard<std::mutex> lk(mce_mu_);
      mce_loop_ = nullptr;
    }
    if (s1) g_dbus_connection_signal_unsubscribe(sys, s1);
    if (s2) g_dbus_connection_signal_unsubscribe(sys, s2);
    if (s3) g_dbus_connection_signal_unsubscribe(sys, s3);
    g_main_loop_unref(lp);
    g_object_unref(sys);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
  }
#endif

  void on_mce_display_changed(uint32_t new_disp) {
    bool wake_fast = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (new_disp == display_state_) return;
      uint32_t prev = display_state_;
      display_state_ = new_disp;
      wake_requested_ = true;
      if (new_disp == SDHB_DISP_OFF || (new_disp == SDHB_DISP_DIM && tklock_locked_)) {
        if (screen_off_since_ms_ == 0) screen_off_since_ms_ = mono_ms();
      } else {
        screen_off_since_ms_ = 0;
        // If frozen solely due to screen-off (not zero_app_idle or manual_freeze), thaw immediately!
        if (prev == SDHB_DISP_OFF || (is_frozen_ && !zero_app_idle_ && !manual_freeze_forced_)) {
          if (!zero_app_idle_) wake_fast = true;
        }
      }
      publish_state_locked();
    }
    if (wake_fast) {
      notify_wake("display_on");
    } else {
      cv_.notify_all();
    }
  }

  void on_mce_tklock_changed(bool locked) {
    bool wake_fast = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (locked == tklock_locked_) return;
      tklock_locked_ = locked;
      wake_requested_ = true;
      if (!locked && display_state_ != SDHB_DISP_OFF) {
        screen_off_since_ms_ = 0;
        if (is_frozen_ && !zero_app_idle_ && !manual_freeze_forced_) wake_fast = true;
      } else if (locked && display_state_ != SDHB_DISP_ON && screen_off_since_ms_ == 0) {
        screen_off_since_ms_ = mono_ms();
      }
      publish_state_locked();
    }
    if (wake_fast) {
      notify_wake("user_unlock");
    } else {
      cv_.notify_all();
    }
  }

  void on_mce_psm_changed(bool psm) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      sfos_psm_ = psm;
      wake_requested_ = true;
      publish_state_locked();
    }
    cv_.notify_all();
  }

  void run_governor() {
    HostPowerThermalTelemetry last_sent_bat;
    uint64_t last_bat_sync_ms = 0;
    uint64_t last_therm_check_ms = 0;
    uint64_t last_ka_renew_ms = 0;

    while (true) {
      std::unique_lock<std::mutex> lk(mu_);
      if (stop_) break;

      // Determine optimal wait duration:
      // - When FROZEN: sleep indefinitely until MCE signal or wake event (TRUE 0 WAKEUPS!)
      // - When screen OFF waiting for freeze_delay: wake precisely when delay expires (or every 5s in DOZE_EXEMPT)
      // - When AWAKE: refresh host sysfs thermal telemetry every 4s (<0.05ms read, zero guest IPC)
      //   so active thermal throttling engages immediately before the chassis heats up.
      int wait_ms = 4000;
      bool dark = is_screen_dark_locked();
      if (is_frozen_) {
        wait_ms = -1;  // pure event-driven wait, TRUE 0 WAKEUPS while frozen!
      } else if (dark && !manual_freeze_forced_) {
        int eff_delay = sfos_psm_ ? std::min(cfg_.freeze_delay_sec, 5) : cfg_.freeze_delay_sec;
        int elapsed = screen_off_since_ms_ > 0
                          ? static_cast<int>((mono_ms() - screen_off_since_ms_) / 1000ULL)
                          : 0;
        if (elapsed < eff_delay) {
          wait_ms = std::max(500, (eff_delay - elapsed) * 1000);
        } else {
          wait_ms = 10000;  // re-check exemptions every 10s while in DOZE_EXEMPT
        }
      } else if (zero_app_idle_ && !manual_freeze_forced_) {
        int eff_delay = sfos_psm_ ? std::min(cfg_.zero_app_freeze_delay_sec, 5)
                                  : cfg_.zero_app_freeze_delay_sec;
        if (prewarm_fast_standby_) eff_delay = std::min(eff_delay, 3);
        int elapsed = zero_app_idle_since_ms_ > 0
                          ? static_cast<int>((mono_ms() - zero_app_idle_since_ms_) / 1000ULL)
                          : 0;
        if (elapsed < eff_delay) {
          wait_ms = std::max(500, (eff_delay - elapsed) * 1000);
        } else {
          wait_ms = 10000;
        }
      }

      if (wait_ms < 0) {
        cv_.wait(lk, [this]() { return stop_ || !is_frozen_ || wake_requested_; });
        wake_requested_ = false;
      } else {
        if (!wake_requested_) {
          cv_.wait_for(lk, std::chrono::milliseconds(wait_ms),
                       [this]() { return stop_ || wake_requested_; });
        }
        wake_requested_ = false;
      }
      if (stop_) break;

      uint64_t now = mono_ms();
      dark = is_screen_dark_locked();

      // Prune expired wakelock leases & renew/release MCE CPU keepalive
      uint32_t wl_cnt = wakelocks_.active_count(now);
      bool want_mce_stop = false;
      bool want_mce_renew = false;
      if (wl_cnt == 0 && mce_keepalive_held_) {
        mce_keepalive_held_ = false;
        want_mce_stop = true;
      } else if (wl_cnt > 0 && now - last_ka_renew_ms >= 45000ULL) {
        last_ka_renew_ms = now;
        mce_keepalive_held_ = true;
        want_mce_renew = true;
      }

      // Refresh host thermal telemetry every 4s when NOT frozen (hysteresis-stabilized);
      // debounce guest battery IPC to every 18s or meaningful battery state delta.
      bool bat_changed = false;
      HostPowerThermalTelemetry cur_tel = last_telemetry_;
      if (!is_frozen_ && (last_therm_check_ms == 0 || now - last_therm_check_ms >= 3800ULL)) {
        last_therm_check_ms = now;
        cur_tel = read_host_power_thermal_telemetry();
        cur_tel.thermal_level = compute_thermal_level_with_hysteresis(
            last_telemetry_.thermal_level, cur_tel.soc_temp_decic, cur_tel.battery_temp_decic);
        last_telemetry_ = cur_tel;
        host_cooling_.update_for_soc_temp(cur_tel.soc_temp_decic);
        if (cur_tel.battery_valid &&
            (last_bat_sync_ms == 0 || now - last_bat_sync_ms >= 18000ULL ||
             cur_tel.ac_online != last_sent_bat.ac_online ||
             cur_tel.usb_online != last_sent_bat.usb_online ||
             cur_tel.battery_status != last_sent_bat.battery_status) &&
            (!last_sent_bat.battery_valid || cur_tel.battery_pct != last_sent_bat.battery_pct ||
             cur_tel.battery_status != last_sent_bat.battery_status ||
             cur_tel.ac_online != last_sent_bat.ac_online ||
             cur_tel.usb_online != last_sent_bat.usb_online ||
             std::abs(cur_tel.battery_temp_decic - last_sent_bat.battery_temp_decic) >= 15)) {
          bat_changed = true;
          last_bat_sync_ms = now;
          last_sent_bat = cur_tel;
        }
      }

      // Check exemptions ONLY when screen is dark & not already frozen
      auto q_audio = query_audio_;
      auto q_pkgs = query_pkgs_;
      auto pe = push_event_;
      auto ge = guest_exec_;
      auto fcb = freeze_cb_;
      auto wl_cfg = cfg_.keepalive_whitelist;
      bool check_exemptions = ((dark || zero_app_idle_) && !is_frozen_ && !manual_freeze_forced_);
      lk.unlock();

      if (want_mce_stop) call_mce_keepalive(false);
      else if (want_mce_renew) call_mce_keepalive(true);
      if (bat_changed) dispatch_guest_battery(pe, ge, cur_tel);

      uint32_t pa_streams = 0;
      std::vector<std::string> running_wl;
      if (check_exemptions) {
        if (q_audio) pa_streams = q_audio();
        if (!wl_cfg.empty() && q_pkgs) {
          auto running = q_pkgs();
          std::set<std::string> rset(running.begin(), running.end());
          for (const auto &wp : wl_cfg) {
            if (rset.count(wp) > 0) running_wl.push_back(wp);
          }
        }
      }

      lk.lock();
      if (stop_) break;
      if (check_exemptions) host_audio_streams_ = pa_streams;

      PowerEvalInputs in;
      in.display_state = display_state_;
      in.tklock_locked = tklock_locked_;
      in.sfos_psm_enabled = sfos_psm_;
      in.screen_off_elapsed_sec =
          (screen_off_since_ms_ > 0 && mono_ms() >= screen_off_since_ms_)
              ? static_cast<int>((mono_ms() - screen_off_since_ms_) / 1000ULL)
              : 0;
      in.zero_app_idle = zero_app_idle_;
      in.zero_app_idle_elapsed_sec =
          (zero_app_idle_ && zero_app_idle_since_ms_ > 0 && mono_ms() >= zero_app_idle_since_ms_)
              ? static_cast<int>((mono_ms() - zero_app_idle_since_ms_) / 1000ULL)
              : 0;
      in.prewarm_fast_standby = prewarm_fast_standby_;
      in.active_audio_streams = std::max(host_audio_streams_, guest_audio_streams_);
      in.active_nav_sessions = guest_nav_sessions_;
      in.active_wakelock_leases = wakelocks_.active_count(mono_ms());
      in.running_whitelisted_pkgs = std::move(running_wl);
      in.manual_freeze_forced = manual_freeze_forced_;

      PowerDecision dec = evaluate_power_transition(cfg_, in);

      bool need_sleep_dispatch = false;
      bool need_wake_dispatch = false;
      bool need_freeze_cb = false;

      if (dec.want_doze && !doze_applied_) {
        doze_applied_ = true;
        sf_off_applied_ = dec.want_sf_off;
        need_sleep_dispatch = true;
      } else if (!dec.want_doze && (doze_applied_ || sf_off_applied_)) {
        doze_applied_ = false;
        sf_off_applied_ = false;
        need_wake_dispatch = true;
      }

      if (dec.want_bg_cpu_clamp != bg_clamp_applied_) {
        bg_clamp_applied_ = dec.want_bg_cpu_clamp;
        need_freeze_cb = true;
      }
      if (last_telemetry_.thermal_level != applied_thermal_level_) {
        applied_thermal_level_ = last_telemetry_.thermal_level;
        need_freeze_cb = true;
        std::cerr << "SAILDROID_POWER=thermal|slot=" << slot_id_
                  << "|level=" << applied_thermal_level_
                  << "|soc_c=" << (last_telemetry_.soc_temp_decic / 10.0)
                  << "|bat_c=" << (last_telemetry_.battery_temp_decic / 10.0) << "\n";
      }

      uint32_t prev_state = cur_power_state_;
      cur_power_state_ = dec.target_state;
      last_exemption_ = dec.exemption_reason;

      // Dispatch guest sleep/doze BEFORE engaging kernel cgroup.freeze=1 so Android
      // enters Doze & blanks SurfaceFlinger cleanly prior to being frozen!
      if (need_sleep_dispatch) {
        lk.unlock();
        dispatch_guest_sleep(pe, ge, dec.want_doze, dec.want_sf_off);
        lk.lock();
        if (stop_) break;
        // Re-verify screen is still dark after re-locking mu_ so a concurrent
        // notify_wake() or display-on event during sleep IPC can never be frozen!
        bool still_dark = manual_freeze_forced_ || (display_state_ == SDHB_DISP_OFF) ||
                          (display_state_ == SDHB_DISP_DIM && tklock_locked_);
        if (!still_dark) {
          doze_applied_ = false;
          sf_off_applied_ = false;
          cur_power_state_ = SDHB_PWR_AWAKE;
          publish_state_locked();
          lk.unlock();
          dispatch_guest_wake(pe, ge);
          continue;
        }
      }

      if (dec.want_cgroup_freeze && !is_frozen_) {
        host_cooling_.release_cooling();
        set_cgroup_freeze_locked(true);
        need_freeze_cb = true;
      } else if (!dec.want_cgroup_freeze && is_frozen_) {
        set_cgroup_freeze_locked(false);
        host_cooling_.update_for_soc_temp(last_telemetry_.soc_temp_decic);
        need_freeze_cb = true;
      }

      publish_state_locked();
      bool now_frozen = is_frozen_;
      bool now_clamp = bg_clamp_applied_;
      uint32_t now_therm = last_telemetry_.thermal_level;
      if (prev_state != cur_power_state_) {
        std::cerr << "SAILDROID_POWER=state|slot=" << slot_id_
                  << "|from=" << power_state_name(prev_state)
                  << "|to=" << power_state_name(cur_power_state_)
                  << "|frozen=" << (now_frozen ? 1 : 0)
                  << "|exempt=" << (last_exemption_.empty() ? "none" : last_exemption_) << "\n";
      }
      lk.unlock();

      if (need_freeze_cb && fcb) fcb(now_frozen, now_clamp, now_therm);
      if (need_wake_dispatch) dispatch_guest_wake(pe, ge);
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::string slot_id_;
  std::filesystem::path cgroup_dir_;
  bool freeze_supported_ = false;
  saildroid::hal::SdhbStateMemfd *state_memfd_ = nullptr;
  GuestEventFn push_event_;
  GuestExecFn guest_exec_;
  FreezeCbFn freeze_cb_;
  QueryAudioFn query_audio_;
  QueryPkgsFn query_pkgs_;
  PowerPolicyConfig cfg_;
  WakelockAuditRegistry wakelocks_;
  HostPowerThermalTelemetry last_telemetry_;
  HostSchedCoolingController host_cooling_;

  uint32_t display_state_ = SDHB_DISP_ON;
  bool tklock_locked_ = false;
  bool sfos_psm_ = false;
  uint32_t cur_power_state_ = SDHB_PWR_AWAKE;
  uint64_t screen_off_since_ms_ = 0;
  bool zero_app_idle_ = false;
  uint64_t zero_app_idle_since_ms_ = 0;
  bool prewarm_fast_standby_ = false;
  bool wake_requested_ = false;
  bool is_frozen_ = false;
  bool doze_applied_ = false;
  bool sf_off_applied_ = false;
  bool bg_clamp_applied_ = false;
  uint32_t applied_thermal_level_ = 0;
  bool manual_freeze_forced_ = false;
  bool mce_keepalive_held_ = false;
  uint32_t host_audio_streams_ = 0;
  uint32_t guest_audio_streams_ = 0;
  uint32_t guest_nav_sessions_ = 0;
  std::vector<std::string> guest_reported_pkgs_;
  std::string last_exemption_;
  uint64_t freeze_count_ = 0;
  uint64_t frozen_since_ms_ = 0;
  uint64_t frozen_total_ms_ = 0;

  std::thread gov_thread_;
#ifdef SAILDROID_ENABLE_MALIIT_GDBUS
  std::mutex mce_mu_;
  GMainLoop *mce_loop_ = nullptr;
  std::thread mce_thread_;
#endif
};

}  // namespace saildroid::cpower
