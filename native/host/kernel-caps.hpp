#pragma once

#include "third_party/json.hpp"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

// Runtime kernel capability probe for Sailfish OS (Linux >= 4.9 -> 6.x+).
// Probes real kernel behavior via read-only syscalls (ENOSYS / EOPNOTSUPP)
// instead of parsing uname versions, so backported vendor/GKI kernels behave
// accurately without hardcoded version gates.

#ifndef __NR_pidfd_open
#if defined(__aarch64__) || defined(__x86_64__) || defined(__arm__) ||         \
    defined(__riscv)
#define __NR_pidfd_open 434
#endif
#endif

#ifndef __NR_close_range
#if defined(__aarch64__) || defined(__x86_64__) || defined(__arm__) ||         \
    defined(__riscv)
#define __NR_close_range 436
#endif
#endif

#ifndef __NR_landlock_create_ruleset
#if defined(__aarch64__) || defined(__x86_64__) || defined(__arm__) ||         \
    defined(__riscv)
#define __NR_landlock_create_ruleset 444
#endif
#endif

#ifndef LANDLOCK_CREATE_RULESET_VERSION
#define LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#endif

struct SdKernelCaps {
  std::string kernel_release;
  long page_size = 4096;
  bool has_pidfd_open = false;
  bool has_close_range = false;
  int landlock_abi = 0; // 0 = unavailable, >= 1 = kernel Landlock ABI version
  bool has_cgroup_v2_freeze = false;
  std::string cgroup_v2_freeze_path;
  bool has_unpriv_userns = false;
  bool has_binderfs = false;

  bool ns_sandbox_eligible() const {
    return has_unpriv_userns && has_binderfs;
  }

  std::string freeze_backend() const {
    return has_cgroup_v2_freeze ? "cgroup-v2" : "sigstop";
  }

  std::string sandbox_tier() const {
    return landlock_abi >= 1 ? "tier1-landlock-seccomp" : "tier2-seccomp-path";
  }

  nlohmann::json to_json() const {
    return nlohmann::json{
        {"schema", "saildroid-kernel-caps-v1"},
        {"kernel_release", kernel_release},
        {"page_size", page_size},
        {"page_kb", page_size / 1024},
        {"pidfd_open", has_pidfd_open},
        {"close_range", has_close_range},
        {"landlock_abi", landlock_abi},
        {"cgroup_v2_freeze", has_cgroup_v2_freeze},
        {"unpriv_userns", has_unpriv_userns},
        {"binderfs", has_binderfs},
        {"ns_sandbox_eligible", ns_sandbox_eligible()},
        {"freeze_backend", freeze_backend()},
        {"sandbox_tier", sandbox_tier()},
    };
  }

  std::string summary() const {
    std::ostringstream oss;
    oss << "SDKERNEL=caps|release=" << kernel_release
        << "|page_kb=" << (page_size / 1024)
        << "|pidfd=" << (has_pidfd_open ? "yes" : "fallback")
        << "|close_range=" << (has_close_range ? "yes" : "fallback")
        << "|landlock_abi=" << landlock_abi
        << "|freeze=" << freeze_backend()
        << "|sandbox=" << sandbox_tier()
        << "|userns=" << (has_unpriv_userns ? "yes" : "no")
        << "|binderfs=" << (has_binderfs ? "yes" : "no");
    return oss.str();
  }
};

namespace sd_kernel_detail {

inline bool env_flag_enabled(const char *name) {
  const char *v = std::getenv(name);
  return v && std::strcmp(v, "1") == 0;
}

inline long detect_page_size() {
  const char *ov = std::getenv("SAILDROID_OVERRIDE_PAGE_SIZE");
  if (ov && *ov) {
    char *end = nullptr;
    long parsed = std::strtol(ov, &end, 10);
    if (end && *end == '\0' && parsed >= 4096 && parsed <= 65536 &&
        (parsed & (parsed - 1)) == 0) {
      return parsed;
    }
  }
  long ps = sysconf(_SC_PAGESIZE);
  return (ps >= 4096 && (ps & (ps - 1)) == 0) ? ps : 4096;
}

inline bool probe_pidfd_open() {
  if (env_flag_enabled("SAILDROID_DISABLE_PIDFD"))
    return false;
#ifdef __NR_pidfd_open
  long fd = syscall(__NR_pidfd_open, getpid(), 0U);
  if (fd >= 0) {
    close(static_cast<int>(fd));
    return true;
  }
#endif
  return false;
}

inline bool probe_close_range() {
  if (env_flag_enabled("SAILDROID_DISABLE_CLOSE_RANGE"))
    return false;
#ifdef __NR_close_range
  // Passing first > last tests syscall presence without closing any fd:
  // Linux returns EINVAL when close_range is implemented, ENOSYS otherwise.
  long rc = syscall(__NR_close_range, 2U, 1U, 0U);
  if (rc == 0)
    return true;
  return errno != ENOSYS;
#else
  return false;
#endif
}

inline int probe_landlock_abi() {
  if (env_flag_enabled("SAILDROID_DISABLE_LANDLOCK"))
    return 0;
#ifdef __NR_landlock_create_ruleset
  long abi = syscall(__NR_landlock_create_ruleset, nullptr, static_cast<size_t>(0),
                     LANDLOCK_CREATE_RULESET_VERSION);
  if (abi >= 1 && abi <= 64)
    return static_cast<int>(abi);
#endif
  return 0;
}

inline bool probe_cgroup_v2_freeze(std::string &out_path) {
  out_path.clear();
  if (env_flag_enabled("SAILDROID_DISABLE_CGROUP_FREEZE"))
    return false;
  std::ifstream cg("/proc/self/cgroup");
  if (!cg)
    return false;
  std::string line;
  while (std::getline(cg, line)) {
    if (line.rfind("0::", 0) == 0) {
      std::string rel = line.substr(3);
      if (rel.empty() || rel[0] != '/')
        rel = "/" + rel;
      std::string candidate = "/sys/fs/cgroup" + rel + "/cgroup.freeze";
      if (access(candidate.c_str(), W_OK) == 0) {
        out_path = std::move(candidate);
        return true;
      }
      break;
    }
  }
  return false;
}

inline bool probe_unpriv_userns() {
  if (env_flag_enabled("SAILDROID_DISABLE_USERNS"))
    return false;
  // Debian/Ubuntu/SFOS kernels expose unprivileged_userns_clone when gated.
  {
    std::ifstream clone_sys("/proc/sys/kernel/unprivileged_userns_clone");
    int val = 1;
    if (clone_sys && (clone_sys >> val) && val == 0)
      return false;
  }
  {
    std::ifstream max_ns("/proc/sys/user/max_user_namespaces");
    long val = 0;
    if (max_ns && (max_ns >> val))
      return val > 0;
  }
  return false;
}

inline bool probe_binderfs() {
  if (env_flag_enabled("SAILDROID_DISABLE_BINDERFS"))
    return false;
  std::ifstream fs("/proc/filesystems");
  if (!fs)
    return false;
  std::string line;
  while (std::getline(fs, line)) {
    if (line.find("\tbinder") != std::string::npos ||
        line.find(" binder") != std::string::npos) {
      return true;
    }
  }
  return false;
}

} // namespace sd_kernel_detail

inline SdKernelCaps sd_probe_kernel_caps() {
  SdKernelCaps caps;
  struct utsname u{};
  if (uname(&u) == 0)
    caps.kernel_release = u.release;
  else
    caps.kernel_release = "unknown";
  caps.page_size = sd_kernel_detail::detect_page_size();
  caps.has_pidfd_open = sd_kernel_detail::probe_pidfd_open();
  caps.has_close_range = sd_kernel_detail::probe_close_range();
  caps.landlock_abi = sd_kernel_detail::probe_landlock_abi();
  caps.has_cgroup_v2_freeze =
      sd_kernel_detail::probe_cgroup_v2_freeze(caps.cgroup_v2_freeze_path);
  caps.has_unpriv_userns = sd_kernel_detail::probe_unpriv_userns();
  caps.has_binderfs = sd_kernel_detail::probe_binderfs();
  return caps;
}

inline const SdKernelCaps &sd_kernel_caps() {
  static const SdKernelCaps cached = sd_probe_kernel_caps();
  return cached;
}

inline size_t sd_align_page_up(size_t value, long page_size) {
  size_t ps = (page_size >= 4096 && (page_size & (page_size - 1)) == 0)
                  ? static_cast<size_t>(page_size)
                  : 4096u;
  return (value + ps - 1u) & ~(ps - 1u);
}

// Closes all open file descriptors >= min_fd. Uses SYS_close_range on Linux >= 5.9
// and transparently falls back to /proc/self/fd enumeration on Linux 4.9 - 5.8.
inline int sd_close_fds_from(int min_fd, bool allow_close_range = true) {
  if (min_fd < 0)
    min_fd = 0;
#ifdef __NR_close_range
  if (allow_close_range && sd_kernel_caps().has_close_range) {
    if (syscall(__NR_close_range, static_cast<unsigned>(min_fd), ~0U, 0U) == 0)
      return 0;
    if (errno != ENOSYS)
      return -1;
  }
#else
  (void)allow_close_range;
#endif
  DIR *dir = opendir("/proc/self/fd");
  if (!dir)
    return -1;
  int dir_fd = dirfd(dir);
  struct dirent *ent = nullptr;
  while ((ent = readdir(dir)) != nullptr) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
      continue;
    char *end = nullptr;
    long fd = std::strtol(ent->d_name, &end, 10);
    if (!end || *end != '\0')
      continue;
    if (fd >= min_fd && fd != dir_fd)
      close(static_cast<int>(fd));
  }
  closedir(dir);
  return 0;
}
