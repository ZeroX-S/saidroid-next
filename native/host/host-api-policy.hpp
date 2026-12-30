#pragma once
// Multi-API runtime slot discovery, kernel-tier eligibility evaluation, and
// persistent single-active-slot API policy (/home/art/data/settings/api-policy.json).

#include "host-sfos-identity.hpp"
#include "third_party/json.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace saildroid::policy {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr const char *kPolicySchema = "saildroid-api-policy-v1";
constexpr const char *kSlotSchema = "saildroid-runtime-slot-v1";

struct TierSpec {
  int api;
  const char *slot_id;
  const char *android_name;
  const char *engine;  // "process" | "aosp-container"
  int min_kernel_major;
  int min_kernel_minor;
  bool requires_binderfs;
  bool requires_cgroup_v2;
  bool requires_namespaces;
  long min_ram_mb;
};

inline const std::vector<TierSpec> &supported_tiers() {
  static const std::vector<TierSpec> kTiers = {
      {28, "api28", "Android 9 (轻量进程引擎)", "process", 4, 4, false, false, false, 2048},
      {33, "api33", "Android 13 (原生容器槽位)", "aosp-container", 4, 19, true, false, true, 3500},
  };
  return kTiers;
}

inline bool is_supported_api(int api) {
  return api == 28 || api == 33;
}

inline std::string slot_id_for_api(int api) {
  if (api == 33) return "api33";
  return "api28";
}

inline int api_for_slot_id(const std::string &slot_id) {
  if (slot_id == "api33") return 33;
  if (slot_id == "api28") return 28;
  return 0;
}

struct TierEligibility {
  TierSpec spec;
  bool kernel_eligible = false;
  std::string block_reason;
  bool installed = false;
  std::string root_path;
  std::string storage_tier;  // "home" | "opt" | "builtin"
  std::string version;
  bool running = false;
};

inline bool kernel_at_least(const sfos::KernelCaps &kc, int maj, int min) {
  return (kc.major > maj) || (kc.major == maj && kc.minor >= min);
}

inline std::string check_tier_kernel_reason(const TierSpec &t, const sfos::KernelCaps &kc) {
  if (!kernel_at_least(kc, t.min_kernel_major, t.min_kernel_minor)) {
    return "宿主机内核 " + std::to_string(kc.major) + "." + std::to_string(kc.minor) +
           " 低于要求 (" + std::to_string(t.min_kernel_major) + "." +
           std::to_string(t.min_kernel_minor) + "+)";
  }
  if (t.requires_binderfs && !kc.has_binderfs) {
    return "宿主机内核未开启 binderfs (CONFIG_ANDROID_BINDERFS)";
  }
  if (t.requires_cgroup_v2 && !kc.has_cgroup_v2) {
    return "宿主机未启用统一 Cgroup v2";
  }
  if (t.requires_namespaces && !(kc.has_pid_ns && kc.has_mnt_ns && kc.has_ipc_ns &&
                                 kc.has_uts_ns && kc.has_net_ns)) {
    return "宿主机缺少完整 Linux Namespaces";
  }
  if (kc.mem_total_mb > 0 && kc.mem_total_mb < t.min_ram_mb) {
    return "设备物理内存 (" + std::to_string(kc.mem_total_mb) + " MB) 低于建议门槛 (" +
           std::to_string(t.min_ram_mb) + " MB)";
  }
  return "";
}

inline fs::path default_runtimes_dir() {
  if (const char *env = std::getenv("SAILDROID_RUNTIMES_DIR"); env && env[0] == '/') {
    return fs::path(env);
  }
  return fs::path("/opt/saildroid/runtimes");
}

inline fs::path default_home_runtimes_dir() {
  if (const char *env = std::getenv("SAILDROID_HOME_RUNTIMES_DIR"); env && env[0] == '/') {
    return fs::path(env);
  }
  return fs::path("/home/art/runtimes");
}

inline fs::path resolve_slot_root_dir(const std::string &slot_id,
                                      const fs::path &runtimes_dir = default_runtimes_dir(),
                                      const fs::path &home_runtimes_dir = default_home_runtimes_dir()) {
  std::error_code ec;
  fs::path home_cand = home_runtimes_dir / slot_id;
  if (fs::is_regular_file(home_cand / "slot.json", ec) &&
      (fs::is_regular_file(home_cand / "system.img", ec) ||
       fs::is_directory(home_cand / "rootfs", ec))) {
    return home_cand;
  }
  return runtimes_dir / slot_id;
}

inline fs::path default_policy_path() {
  if (const char *env = std::getenv("SAILDROID_SETTINGS_DIR"); env && env[0] == '/') {
    return fs::path(env) / "api-policy.json";
  }
  return fs::path("/home/art/data/settings/api-policy.json");
}

inline fs::path default_active_runtime_link() {
  if (const char *env = std::getenv("SAILDROID_RUNTIME_ROOT"); env && env[0] == '/') {
    return fs::path(env);
  }
  return fs::path("/home/art/current");
}

inline bool is_container_slot_running(const std::string &slot_id) {
  auto check_pid_file = [](const std::string &pid_file) -> bool {
    std::ifstream in(pid_file);
    pid_t pid = 0;
    if (!(in >> pid) || pid <= 1) return false;
    return (::kill(pid, 0) == 0 || errno == EPERM);
  };
  if (check_pid_file("/run/saildroid/container-" + slot_id + ".pid")) return true;
  std::string pid_file;
  if (const char *xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] == '/') {
    pid_file = std::string(xdg) + "/saildroid/container-" + slot_id + ".pid";
  } else {
    pid_file = "/run/user/" + std::to_string(::getuid()) + "/saildroid/container-" + slot_id + ".pid";
  }
  return check_pid_file(pid_file);
}

inline std::vector<TierEligibility> discover_slots(
    const sfos::KernelCaps &kc,
    const fs::path &runtimes_dir = default_runtimes_dir(),
    const fs::path &current_link = default_active_runtime_link(),
    const fs::path &home_runtimes_dir = default_home_runtimes_dir()) {
  std::vector<TierEligibility> out;
  const bool check_home =
      !home_runtimes_dir.empty() &&
      (runtimes_dir == default_runtimes_dir() || std::getenv("SAILDROID_HOME_RUNTIMES_DIR") != nullptr);
  for (const auto &spec : supported_tiers()) {
    TierEligibility e;
    e.spec = spec;
    e.block_reason = check_tier_kernel_reason(spec, kc);
    e.kernel_eligible = e.block_reason.empty();

    std::vector<std::pair<fs::path, const char *>> candidates;
    if (spec.api != 28 && check_home) {
      candidates.emplace_back(home_runtimes_dir / spec.slot_id, "home");
    }
    candidates.emplace_back(runtimes_dir / spec.slot_id, "opt");

    std::error_code ec;
    for (const auto &[slot_dir, tier_label] : candidates) {
      fs::path slot_json = slot_dir / "slot.json";
      if (!fs::is_regular_file(slot_json, ec)) continue;
      // For /home online-installed slots, require system.img or rootfs to exist so incomplete dirs never shadow /opt
      if (std::strcmp(tier_label, "home") == 0 &&
          !fs::is_regular_file(slot_dir / "system.img", ec) &&
          !fs::is_directory(slot_dir / "rootfs", ec)) {
        continue;
      }
      try {
        std::ifstream in(slot_json);
        Json meta = Json::parse(in);
        if (meta.value("api", 0) == spec.api) {
          e.installed = true;
          std::string rp = meta.value("root_path", "");
          if (!rp.empty() && (fs::is_regular_file(fs::path(rp) / "system.img", ec) ||
                              fs::is_directory(fs::path(rp) / "rootfs", ec) || spec.api == 28)) {
            e.root_path = rp;
          } else {
            e.root_path = slot_dir.string();
          }
          e.storage_tier = (e.root_path.rfind("/home/", 0) == 0) ? "home" : tier_label;
          e.version = meta.value("version", meta.value("release_id", std::string(spec.slot_id)));
          break;
        }
      } catch (...) {
      }
    }

    // Built-in API 28 slot fallback: the active SailDroid release itself ships
    // the lightweight API 28 process runtime.
    if (!e.installed && spec.api == 28) {
      fs::path rt_json = current_link / "runtime.json";
      if (fs::is_regular_file(rt_json, ec)) {
        try {
          std::ifstream in(rt_json);
          Json rt = Json::parse(in);
          if (rt.value("api", 0) == 28) {
            e.installed = true;
            e.root_path = fs::canonical(current_link, ec).string();
            if (e.root_path.empty()) e.root_path = current_link.string();
            e.storage_tier = "builtin";
            e.version = rt.value("release_id", rt.value("version", "0.4.4"));
          }
        } catch (...) {
        }
      }
    }

    if (spec.api != 28 && e.installed) {
      e.running = is_container_slot_running(spec.slot_id);
    }
    out.push_back(std::move(e));
  }
  return out;
}

struct ApiPolicy {
  std::string global_mode = "auto";  // "auto" | "manual"
  int manual_api = 33;
  std::map<std::string, int> per_app;
};

inline bool valid_package_name(const std::string &pkg) {
  static const std::regex kPkg(R"([A-Za-z][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+)");
  return std::regex_match(pkg, kPkg);
}

inline ApiPolicy load_api_policy(const fs::path &path = default_policy_path()) {
  ApiPolicy p;
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) return p;
  try {
    std::ifstream in(path);
    Json j = Json::parse(in);
    std::string mode = j.value("global_mode", "auto");
    if (mode == "auto" || mode == "manual") p.global_mode = mode;
    int m = j.value("manual_api", 33);
    if (is_supported_api(m)) p.manual_api = m;
    // Single-active-slot enforcement: ignore legacy per-app API overrides so two
    // Android engines (e.g. API 28 + API 33) never run concurrently and bloat RAM.
    p.per_app.clear();
  } catch (...) {
  }
  return p;
}

inline bool save_api_policy(const ApiPolicy &p, const fs::path &path = default_policy_path()) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  Json j = {
      {"schema", kPolicySchema},
      {"single_slot_only", true},
      {"global_mode", p.global_mode},
      {"manual_api", p.manual_api},
      {"per_app", Json::object()},
  };
  std::string body = j.dump(2) + "\n";
  std::string tmpl = (path.parent_path() / ".api-policy-XXXXXX").string();
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkostemp(buf.data(), O_CLOEXEC);
  if (fd < 0) return false;
  std::string tmp(buf.data());
  bool ok = (::fchmod(fd, 0644) == 0);
  size_t off = 0;
  while (ok && off < body.size()) {
    ssize_t n = ::write(fd, body.data() + off, body.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) ok = false;
    else off += static_cast<size_t>(n);
  }
  if (ok) ok = (::fsync(fd) == 0);
  ::close(fd);
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

inline int recommended_api(const std::vector<TierEligibility> &slots, bool require_installed) {
  auto usable = [&](int api) {
    for (const auto &s : slots) {
      if (s.spec.api == api) return s.kernel_eligible && (!require_installed || s.installed);
    }
    return false;
  };
  // Prefer API 33 (Android 13) as the modern default golden tier on capable
  // kernels, falling back to API 28 on legacy kernels or when api33 is absent.
  if (usable(33)) return 33;
  return 28;
}

inline int resolve_global_api(const ApiPolicy &pol, const std::vector<TierEligibility> &slots) {
  auto ready = [&](int api) {
    for (const auto &s : slots) {
      if (s.spec.api == api) return s.kernel_eligible && s.installed;
    }
    return false;
  };
  if (pol.global_mode == "manual" && ready(pol.manual_api)) return pol.manual_api;
  return recommended_api(slots, true);
}

inline int resolve_app_api(const std::string & /*pkg*/, const ApiPolicy &pol,
                           const std::vector<TierEligibility> &slots) {
  // Strict single-active-slot routing: all user apps follow the single active global API tier.
  return resolve_global_api(pol, slots);
}

inline Json build_policy_snapshot_json(const sfos::KernelCaps &kc,
                                       const ApiPolicy &pol,
                                       const std::vector<TierEligibility> &slots) {
  Json arr = Json::array();
  for (const auto &s : slots) {
    arr.push_back({
        {"api", s.spec.api},
        {"slot_id", s.spec.slot_id},
        {"android_name", s.spec.android_name},
        {"engine", s.spec.engine},
        {"kernel_eligible", s.kernel_eligible},
        {"block_reason", s.block_reason},
        {"installed", s.installed},
        {"root_path", s.root_path},
        {"storage_tier", s.storage_tier},
        {"version", s.version},
        {"running", s.running},
        {"min_kernel", std::to_string(s.spec.min_kernel_major) + "." +
                           std::to_string(s.spec.min_kernel_minor)},
        {"min_ram_mb", s.spec.min_ram_mb},
    });
  }
  int rec_hw = recommended_api(slots, false);
  int eff_global = resolve_global_api(pol, slots);
  return Json{
      {"schema", kPolicySchema},
      {"single_slot_only", true},
      {"kernel", sfos::kernel_caps_to_json(kc)},
      {"recommended_api", rec_hw},
      {"global_mode", pol.global_mode},
      {"manual_api", pol.manual_api},
      {"effective_global_api", eff_global},
      {"active_api", eff_global},
      {"per_app", Json::object()},
      {"slots", arr},
  };
}

}  // namespace saildroid::policy
