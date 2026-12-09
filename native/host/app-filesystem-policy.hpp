#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

// Android app domains cannot create hard links, including between their own
// files (b/19953790). SailDroid does not own the phone's SELinux policy, so
// enforce that one app-process restriction at the kernel syscall boundary.
inline bool sd_install_app_filesystem_policy() {
#if defined(__aarch64__)
  constexpr unsigned int architecture = AUDIT_ARCH_AARCH64;
#elif defined(__x86_64__)
  constexpr unsigned int architecture = AUDIT_ARCH_X86_64;
#else
#error Unsupported application syscall architecture
#endif
  const sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, architecture, 1, 0),
      // SECCOMP_RET_KILL is supported by the phone's Linux 4.9 kernel.
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
#ifdef SYS_link
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_link, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
#endif
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_linkat, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  sock_fprog program{static_cast<unsigned short>(
                         sizeof(instructions) / sizeof(instructions[0])),
                     const_cast<sock_filter *>(instructions)};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    return false;
  // The native host already has D-Bus threads. Synchronize every existing
  // thread; subsequently created threads and child processes inherit it.
  // A positive return is the unsynchronized TID, not successful installation.
  long result = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                        SECCOMP_FILTER_FLAG_TSYNC, &program);
  if (result > 0)
    errno = EBUSY;
  return result == 0;
}

// ---------------------------------------------------------------------------
// 2-Tier Kernel-Adaptive Filesystem Sandbox (Linux >= 4.9 baseline):
//   - Tier 1 (Linux >= 5.13 with Landlock LSM enabled): kernel-enforced path
//     allowlist via landlock_create_ruleset / landlock_add_rule /
//     landlock_restrict_self, plus seccomp TSYNC hardlink denial.
//   - Tier 2 (Linux 4.9 - 5.12 or Landlock disabled): seccomp TSYNC hardlink
//     denial + Bionic path-policy guard (runtime-sandbox-path.c).
// ---------------------------------------------------------------------------
namespace sd_landlock_uapi {
static constexpr long kSysCreateRuleset = 444;
static constexpr long kSysAddRule = 445;
static constexpr long kSysRestrictSelf = 446;

static constexpr uint32_t kCreateRulesetVersion = 1U << 0;
static constexpr uint32_t kRulePathBeneath = 1;

static constexpr uint64_t kFsExecute = 1ULL << 0;
static constexpr uint64_t kFsWriteFile = 1ULL << 1;
static constexpr uint64_t kFsReadFile = 1ULL << 2;
static constexpr uint64_t kFsReadDir = 1ULL << 3;
static constexpr uint64_t kFsRemoveDir = 1ULL << 4;
static constexpr uint64_t kFsRemoveFile = 1ULL << 5;
static constexpr uint64_t kFsMakeChar = 1ULL << 6;
static constexpr uint64_t kFsMakeDir = 1ULL << 7;
static constexpr uint64_t kFsMakeReg = 1ULL << 8;
static constexpr uint64_t kFsMakeSock = 1ULL << 9;
static constexpr uint64_t kFsMakeFifo = 1ULL << 10;
static constexpr uint64_t kFsMakeBlock = 1ULL << 11;
static constexpr uint64_t kFsMakeSym = 1ULL << 12;
static constexpr uint64_t kFsRefer = 1ULL << 13;    // ABI >= 2
static constexpr uint64_t kFsTruncate = 1ULL << 14; // ABI >= 3

static constexpr uint64_t kAbiV1All =
    kFsExecute | kFsWriteFile | kFsReadFile | kFsReadDir | kFsRemoveDir |
    kFsRemoveFile | kFsMakeChar | kFsMakeDir | kFsMakeReg | kFsMakeSock |
    kFsMakeFifo | kFsMakeBlock | kFsMakeSym;

static constexpr uint64_t kFileRightsMask =
    kFsExecute | kFsWriteFile | kFsReadFile | kFsTruncate;

struct RulesetAttr {
  uint64_t handled_access_fs;
};

struct PathBeneathAttr {
  uint64_t allowed_access;
  int32_t parent_fd;
} __attribute__((packed));

inline void add_path_rule(int ruleset_fd, const char *path,
                          uint64_t dir_access, uint64_t file_access,
                          uint64_t handled_fs) {
  if (!path || path[0] != '/')
    return;
  int fd = open(path, O_PATH | O_CLOEXEC);
  if (fd < 0)
    return;
  struct stat st{};
  if (fstat(fd, &st) == 0) {
    uint64_t access = S_ISDIR(st.st_mode)
                          ? (dir_access & handled_fs)
                          : (file_access & kFileRightsMask & handled_fs);
    if (access != 0) {
      PathBeneathAttr attr{access, fd};
      (void)syscall(kSysAddRule, ruleset_fd, kRulePathBeneath, &attr, 0);
    }
  }
  close(fd);
}

inline std::string parent_dir_of(const std::string &path) {
  size_t end = path.size();
  while (end > 1 && path[end - 1] == '/')
    --end;
  size_t slash = path.rfind('/', end - 1);
  if (slash == std::string::npos || slash == 0)
    return "/";
  return path.substr(0, slash);
}
} // namespace sd_landlock_uapi

struct SdSandboxPolicyConfig {
  const char *package_name = nullptr;
  const char *app_data_dir = nullptr;
  const char *runtime_root = nullptr;
  bool exempt = false;
  std::vector<std::string> extra_ro_paths{};
  std::vector<std::string> extra_rw_paths{};
};

enum class SdSandboxTier {
  None = 0,
  Tier1Landlock = 1,
  Tier2SeccompPath = 2,
};

inline SdSandboxTier
sd_install_adaptive_filesystem_sandbox(const SdSandboxPolicyConfig &cfg) {
  if (!sd_install_app_filesystem_policy())
    return SdSandboxTier::None;

  if (cfg.exempt ||
      (cfg.package_name && strcmp(cfg.package_name, "org.saildroid.manager") == 0)) {
    setenv("SAILDROID_SANDBOX_TIER", "exempt", 1);
    return SdSandboxTier::Tier2SeccompPath;
  }

  if (cfg.package_name && cfg.package_name[0] != '\0')
    setenv("SAILDROID_SANDBOX_PACKAGE", cfg.package_name, 1);
  if (cfg.app_data_dir && cfg.app_data_dir[0] != '\0')
    setenv("SAILDROID_SANDBOX_DATA", cfg.app_data_dir, 1);

  const char *disable_ll = getenv("SAILDROID_DISABLE_LANDLOCK");
  if (disable_ll && disable_ll[0] == '1') {
    setenv("SAILDROID_SANDBOX_TIER", "tier2-seccomp-path", 1);
    return SdSandboxTier::Tier2SeccompPath;
  }

  using namespace sd_landlock_uapi;
  long abi = syscall(kSysCreateRuleset, nullptr, static_cast<size_t>(0),
                     kCreateRulesetVersion);
  if (abi < 1) {
    setenv("SAILDROID_SANDBOX_TIER", "tier2-seccomp-path", 1);
    return SdSandboxTier::Tier2SeccompPath;
  }

  uint64_t handled_fs = kAbiV1All;
  if (abi >= 2)
    handled_fs |= kFsRefer;
  if (abi >= 3)
    handled_fs |= kFsTruncate;

  RulesetAttr attr{handled_fs};
  int ruleset_fd = static_cast<int>(
      syscall(kSysCreateRuleset, &attr, sizeof(attr), 0));
  if (ruleset_fd < 0) {
    setenv("SAILDROID_SANDBOX_TIER", "tier2-seccomp-path", 1);
    return SdSandboxTier::Tier2SeccompPath;
  }

  const uint64_t ro_dir = kFsExecute | kFsReadFile | kFsReadDir;
  const uint64_t ro_file = kFsExecute | kFsReadFile;
  const uint64_t rw_dir = handled_fs;
  const uint64_t rw_file = kFsExecute | kFsReadFile | kFsWriteFile | kFsTruncate;

  const char *ro_paths[] = {
      "/usr",        "/lib",        "/lib64",    "/bin",
      "/sbin",       "/etc",        "/system",   "/vendor",
      "/odm",        "/apex",       "/proc",     "/sys",
      "/system_ext", "/product",    "/marble-gpu", "/marble-direct-qt",
      "/mnt/marble-hal",
      "/opt/saildroid", "/home/art/current", "/home/art/lib",
      "/home/art/framework",
      "/var/lib/saildroid-app-permissions",
      "/home/art/data/shared-registry",
  };
  for (const char *p : ro_paths)
    add_path_rule(ruleset_fd, p, ro_dir, ro_file, handled_fs);

  if (cfg.runtime_root && cfg.runtime_root[0] == '/')
    add_path_rule(ruleset_fd, cfg.runtime_root, ro_dir, ro_file, handled_fs);

  // Own package root (APK, OAT, native libs, record.json) read+exec,
  // own data dir full read+write (sibling /home/art/apps/<other> stays denied).
  if (cfg.app_data_dir && cfg.app_data_dir[0] == '/') {
    std::string pkg_root = parent_dir_of(cfg.app_data_dir);
    if (pkg_root != "/" && pkg_root != "/home" && pkg_root != "/home/art" &&
        pkg_root != "/home/art/apps") {
      add_path_rule(ruleset_fd, pkg_root.c_str(), ro_dir, ro_file, handled_fs);
    }
    add_path_rule(ruleset_fd, cfg.app_data_dir, rw_dir, rw_file, handled_fs);
  }

  const char *rw_paths[] = {
      "/home/art/data/shared",
      "/home/art/runtime",
      "/dev",
      "/tmp",
      "/var/tmp",
      "/run/display",
      "/run/dbus",
      "/var/run/dbus",
      "/run/marble-droidmedia",
  };
  for (const char *p : rw_paths)
    add_path_rule(ruleset_fd, p, rw_dir, rw_file, handled_fs);

  // Own JIT profile directory only (sibling packages' profiles stay denied).
  if (cfg.package_name && cfg.package_name[0] != '\0') {
    std::string prof_dir = std::string("/home/art/data/cur_profile/") + cfg.package_name;
    add_path_rule(ruleset_fd, prof_dir.c_str(), rw_dir, rw_file, handled_fs);
  }

  if (const char *xdg = getenv("XDG_RUNTIME_DIR"); xdg && xdg[0] == '/') {
    // Session registry stays strictly read-only so untrusted apps cannot forge
    // org.saildroid.manager session files (P0-1).
    std::string sessions_dir = std::string(xdg) + "/saildroid/sessions";
    add_path_rule(ruleset_fd, sessions_dir.c_str(), ro_dir, ro_file, handled_fs);
    std::string host_props_file = std::string(xdg) + "/saildroid/host-props.bin";
    add_path_rule(ruleset_fd, host_props_file.c_str(), ro_dir, ro_file, handled_fs);

    if (cfg.package_name && cfg.package_name[0] != '\0') {
      std::string app_rt_dir = std::string(xdg) + "/saildroid/apps/" + cfg.package_name;
      add_path_rule(ruleset_fd, app_rt_dir.c_str(), rw_dir, rw_file, handled_fs);
    }

    const char *runtime_subs[] = {
        "/saildroid/notif-icons",
        "/saildroid/share-staging",
        "/saildroid/intents",
        "/pulse",
        "/maliit-server",
        "/bus",
        "/dbus-session",
        "/wayland-0",
    };
    for (const char *sub : runtime_subs) {
      std::string full = std::string(xdg) + sub;
      add_path_rule(ruleset_fd, full.c_str(), rw_dir, rw_file, handled_fs);
    }
  }
  if (const char *dbus_addr = getenv("DBUS_SESSION_BUS_ADDRESS")) {
    const char *path_key = strstr(dbus_addr, "unix:path=");
    if (path_key) {
      std::string sock(path_key + 10);
      size_t comma = sock.find(',');
      if (comma != std::string::npos)
        sock.resize(comma);
      if (!sock.empty() && sock[0] == '/')
        add_path_rule(ruleset_fd, sock.c_str(), rw_dir, rw_file, handled_fs);
    }
  }
  if (const char *home = getenv("HOME"); home && home[0] == '/') {
    const char *media_subs[] = {
        "/Pictures", "/Videos", "/Downloads",
        "/Music",    "/Documents", "/android_storage",
    };
    for (const char *sub : media_subs) {
      std::string full = std::string(home) + sub;
      add_path_rule(ruleset_fd, full.c_str(), rw_dir, rw_file, handled_fs);
    }
  }

  for (const std::string &p : cfg.extra_ro_paths)
    add_path_rule(ruleset_fd, p.c_str(), ro_dir, ro_file, handled_fs);
  for (const std::string &p : cfg.extra_rw_paths)
    add_path_rule(ruleset_fd, p.c_str(), rw_dir, rw_file, handled_fs);

  long restricted = syscall(kSysRestrictSelf, ruleset_fd, 0);
  close(ruleset_fd);
  if (restricted == 0) {
    setenv("SAILDROID_SANDBOX_TIER", "tier1-landlock", 1);
    return SdSandboxTier::Tier1Landlock;
  }

  setenv("SAILDROID_SANDBOX_TIER", "tier2-seccomp-path", 1);
  return SdSandboxTier::Tier2SeccompPath;
}
