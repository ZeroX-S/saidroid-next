// Automated unit test for multi-API kernel-tier eligibility, slot discovery,
// global/per-app API policy resolution, and pure SFOS identity synthesis.
#include "../host-api-policy.hpp"
#include "../host-sfos-identity.hpp"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
namespace sfos = saildroid::sfos;
namespace policy = saildroid::policy;

static void write_file(const fs::path &p, const std::string &s) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p);
  out << s;
}

int main() {
  fs::path tmp = fs::temp_directory_path() / ("sd-policy-test-" + std::to_string(::getpid()));
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  fs::path runtimes = tmp / "runtimes";
  fs::path current = tmp / "current";
  fs::path pol_path = tmp / "settings/api-policy.json";

  // Mock installed built-in api28 + installed api33 slot package.
  write_file(current / "runtime.json", R"({"api": 28, "release_id": "0.5.0-test"})");
  write_file(runtimes / "api33/slot.json",
             R"({"schema":"saildroid-runtime-slot-v1","slot_id":"api33","api":33,"engine":"aosp-container","version":"13.0-r1"})");

  // Case 1: Legacy Linux 4.9 device (no binderfs, no cgroup v2, 3.5 GB RAM) -> locked to API 28.
  {
    sfos::KernelCaps kc;
    kc.release = "4.9.124-legacy";
    kc.major = 4;
    kc.minor = 9;
    kc.patch = 124;
    kc.mem_total_mb = 3584;
    kc.has_binderfs = false;
    kc.has_cgroup_v2 = false;
    kc.has_pid_ns = kc.has_mnt_ns = kc.has_ipc_ns = kc.has_uts_ns = kc.has_net_ns = true;

    auto slots = policy::discover_slots(kc, runtimes, current);
    assert(slots.size() == 2);
    assert(slots[0].spec.api == 28 && slots[0].kernel_eligible && slots[0].installed);
    assert(slots[1].spec.api == 33 && !slots[1].kernel_eligible && !slots[1].block_reason.empty());
    assert(policy::recommended_api(slots, true) == 28);

    policy::ApiPolicy pol;
    pol.global_mode = "manual";
    pol.manual_api = 33;  // must fail closed to 28 on 4.9 kernel
    assert(policy::resolve_global_api(pol, slots) == 28);
  }

  // Case 2: Mid-tier Linux 4.19 device (has binderfs, 6 GB RAM) -> API 28 & 33 unlocked.
  {
    sfos::KernelCaps kc;
    kc.release = "4.19.188-mid";
    kc.major = 4;
    kc.minor = 19;
    kc.patch = 188;
    kc.mem_total_mb = 6144;
    kc.has_binderfs = true;
    kc.has_cgroup_v2 = false;
    kc.has_pid_ns = kc.has_mnt_ns = kc.has_ipc_ns = kc.has_uts_ns = kc.has_net_ns = true;

    auto slots = policy::discover_slots(kc, runtimes, current);
    assert(slots.size() == 2);
    assert(slots[0].kernel_eligible);
    assert(slots[1].kernel_eligible);
    assert(policy::recommended_api(slots, true) == 33);
  }

  // Case 3: Modern Linux 7.2.8 device -> API 28 & 33 unlocked, default API 33, legacy manual_api=35 migrates to 33.
  {
    sfos::KernelCaps kc;
    kc.release = "7.2.8-modern";
    kc.major = 7;
    kc.minor = 2;
    kc.patch = 8;
    kc.mem_total_mb = 11264;
    kc.has_binderfs = true;
    kc.has_cgroup_v2 = true;
    kc.has_pid_ns = kc.has_mnt_ns = kc.has_ipc_ns = kc.has_uts_ns = kc.has_net_ns = true;

    auto slots = policy::discover_slots(kc, runtimes, current);
    assert(slots[0].kernel_eligible && slots[0].installed);
    assert(slots[1].kernel_eligible && slots[1].installed);
    assert(policy::recommended_api(slots, true) == 33);

    // Legacy persisted manual_api outside {28, 33} must safely migrate back to 33.
    write_file(pol_path, R"({"global_mode":"manual","manual_api":99,"per_app":{"org.example.legacy":28}})");
    auto reloaded = policy::load_api_policy(pol_path);
    assert(reloaded.per_app.empty());
    assert(reloaded.manual_api == 33);
    assert(policy::resolve_global_api(reloaded, slots) == 33);
    assert(policy::resolve_app_api("org.example.normal", reloaded, slots) == 33);
    assert(policy::resolve_app_api("org.example.legacy", reloaded, slots) == 33);

    // Switch global manual mode to API 28 -> all apps uniformly route to API 28.
    reloaded.global_mode = "manual";
    reloaded.manual_api = 28;
    assert(policy::resolve_global_api(reloaded, slots) == 28);
    assert(policy::resolve_app_api("org.example.normal", reloaded, slots) == 28);

    auto snap = policy::build_policy_snapshot_json(kc, reloaded, slots);
    assert(snap["single_slot_only"] == true);
    assert(snap["effective_global_api"] == 28);
    assert(snap["active_api"] == 28);
    assert(snap["recommended_api"] == 33);
    assert(snap["per_app"].empty());
    assert(snap["slots"].size() == 2);
  }

  // Case 4: Pure SFOS identity & API build metadata coherence (zero Halium /android reads).
  {
    auto m28 = sfos::api_build_meta(28);
    auto m33 = sfos::api_build_meta(33);
    assert(std::string(m28.release) == "9" && m28.api == 28);
    assert(std::string(m33.release) == "13" && m33.api == 33);
    auto d1 = sfos::compute_deterministic_vbmeta_digest("Android/dev/dev:13/TQ3A/1:user/release-keys");
    auto d2 = sfos::compute_deterministic_vbmeta_digest("Android/dev/dev:13/TQ3A/1:user/release-keys");
    assert(d1.size() == 64 && d1 == d2);
  }

  // Case 5: Online GitHub-installed /home/art/runtimes/api33 discovery & precedence over /opt.
  {
    fs::path home_rt = tmp / "home_runtimes";
    fs::path empty_opt = tmp / "empty_opt_runtimes";
    fs::create_directories(empty_opt);
    write_file(home_rt / "api33/slot.json",
               R"({"schema":"saildroid-runtime-slot-v1","slot_id":"api33","api":33,"engine":"aosp-container","version":"13.3-5-github"})");
    write_file(home_rt / "api33/system.img", "fake-system-img");
    ::setenv("SAILDROID_HOME_RUNTIMES_DIR", home_rt.c_str(), 1);

    sfos::KernelCaps kc;
    kc.major = 6;
    kc.minor = 1;
    kc.mem_total_mb = 8192;
    kc.has_binderfs = true;
    kc.has_pid_ns = kc.has_mnt_ns = kc.has_ipc_ns = kc.has_uts_ns = kc.has_net_ns = true;

    // Works when /opt/saildroid/runtimes has NO api33 (1-RPM fresh install + GitHub download!)
    auto s_fresh = policy::discover_slots(kc, empty_opt, current, home_rt);
    assert(s_fresh[1].installed && s_fresh[1].version == "13.3-5-github");
    assert(s_fresh[1].root_path == (home_rt / "api33").string());

    // Takes precedence over older /opt/saildroid/runtimes/api33 when updated via GitHub
    auto s_upd = policy::discover_slots(kc, runtimes, current, home_rt);
    assert(s_upd[1].installed && s_upd[1].version == "13.3-5-github");
    ::unsetenv("SAILDROID_HOME_RUNTIMES_DIR");
  }

  fs::remove_all(tmp);
  std::cout << "API_POLICY_MATRIX=PASS|legacy49=28|mid419=33|modern72=28_33|single_slot_only=ok\n";
  return 0;
}
