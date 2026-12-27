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
#include "../ime/maliit-endpoint.h"
#include "../compat/runtime-inline-trap.h"

#ifndef SECCOMP_RET_USER_NOTIF
#define SECCOMP_RET_USER_NOTIF 0x7fc00000U
#endif
#ifndef SECCOMP_FILTER_FLAG_NEW_LISTENER
#define SECCOMP_FILTER_FLAG_NEW_LISTENER (1UL << 3)
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC_ESRCH
#define SECCOMP_FILTER_FLAG_TSYNC_ESRCH (1UL << 4)
#endif

struct SdSeccompAllowRange {
  uint64_t lo;
  uint64_t hi;
};

struct SdSeccompInlineTrapConfig {
  const SdSeccompAllowRange *allow_ranges = nullptr;
  size_t allow_range_count = 0;
  bool trap_uname = false;
  bool use_sigsys = false;
  int (*install_sigsys)(const sock_fprog *) = nullptr;
  bool *sigsys_active = nullptr;
};

// Android app domains cannot create hard links, including between their own
// files (b/19953790). SailDroid does not own the phone's SELinux policy, so
// enforce that one app-process restriction at the kernel syscall boundary.
// When inline_cfg + out_notif_fd are provided on Linux >= 5.7 kernels supporting
// SECCOMP_FILTER_FLAG_NEW_LISTENER|TSYNC, also attach a zero-overhead IP-filtered
// SECCOMP_RET_USER_NOTIF filter so inline svc #0 syscalls from untrusted guest
// libraries cannot bypass Bionic sanitization while glibc/libsdcompat/hybris
// stay on the SECCOMP_RET_ALLOW fast path.
inline bool
sd_install_app_filesystem_policy(const SdSeccompInlineTrapConfig *inline_cfg = nullptr,
                                 int *out_notif_fd = nullptr) {
#if defined(__aarch64__)
  constexpr unsigned int architecture = AUDIT_ARCH_AARCH64;
#elif defined(__x86_64__)
  constexpr unsigned int architecture = AUDIT_ARCH_X86_64;
#else
#error Unsupported application syscall architecture
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error Little-endian seccomp_data layout required
#endif
  if (out_notif_fd)
    *out_notif_fd = -1;
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0))
    return false;

  if (inline_cfg && (inline_cfg->use_sigsys ||
      (inline_cfg->allow_ranges && inline_cfg->allow_range_count && out_notif_fd))) {
    std::vector<uint32_t> trapped_nrs;
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_openat));
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_faccessat));
#ifdef SYS_faccessat2
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_faccessat2));
#endif
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_newfstatat));
#ifdef SYS_fstat
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_fstat));
#endif
#ifdef SYS_statx
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_statx));
#endif
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_readlinkat));
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_statfs));
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_bind));
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_mknodat));
#ifdef SYS_mknod
    trapped_nrs.push_back(static_cast<uint32_t>(SYS_mknod));
#endif
    if (inline_cfg->trap_uname)
      trapped_nrs.push_back(static_cast<uint32_t>(SYS_uname));

    std::vector<sock_filter> insns;
    insns.reserve(32 + inline_cfg->allow_range_count * 6);
    insns.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)));
    insns.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, architecture, 1, 0));
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL));
    insns.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)));
#ifdef SYS_link
    insns.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_link, 0, 1));
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES));
#endif
    insns.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_linkat, 0, 1));
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES));

    const size_t nr_count = trapped_nrs.size();
    for (size_t k = 0; k < nr_count; ++k) {
      uint8_t jt = static_cast<uint8_t>(nr_count - k);
      insns.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, trapped_nrs[k], jt, 0));
    }
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));

    const uint32_t ip_lo_off = static_cast<uint32_t>(offsetof(seccomp_data, instruction_pointer));
    const uint32_t ip_hi_off = ip_lo_off + 4U;
    const size_t common = insns.size();
    if (!inline_cfg->use_sigsys) {
      for (size_t i = 0; i < inline_cfg->allow_range_count; ++i) {
        const auto &r = inline_cfg->allow_ranges[i];
        if (r.hi <= r.lo)
          continue;
        if ((r.lo >> 32) != ((r.hi - 1) >> 32))
          continue;
        uint32_t hi32 = static_cast<uint32_t>(r.lo >> 32);
        uint32_t lo_start = static_cast<uint32_t>(r.lo & 0xffffffffULL);
        uint32_t lo_end = static_cast<uint32_t>((r.hi - 1) & 0xffffffffULL);
        insns.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip_hi_off));
        insns.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, hi32, 0, 4));
        insns.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip_lo_off));
        insns.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, lo_start, 0, 2));
        insns.push_back(BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, lo_end, 1, 0));
        insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
      }
      insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF));

      sock_fprog prog{static_cast<unsigned short>(insns.size()), insns.data()};
      long nfd = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER,
                         SECCOMP_FILTER_FLAG_NEW_LISTENER | SECCOMP_FILTER_FLAG_TSYNC |
                             SECCOMP_FILTER_FLAG_TSYNC_ESRCH,
                         &prog);
      if (nfd >= 0) {
        *out_notif_fd = static_cast<int>(nfd);
        return true;
      }
      if (errno != EINVAL && errno != ENOSYS) return false;
    }

    // execve inherits filters but resets handlers. Only instructions in the
    // guest loader's arena may deliver a synchronous trap.
    if (!inline_cfg->install_sigsys) return false;
    insns.resize(common);
    insns.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ip_hi_off));
    insns.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, SD_GUEST_EXEC_LO >> 32, 0, 2));
    insns.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, SD_GUEST_EXEC_HI >> 32, 1, 0));
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | SD_SECCOMP_TRAP_DATA));
    insns.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    sock_fprog prog{static_cast<unsigned short>(insns.size()), insns.data()};
    if (inline_cfg->install_sigsys(&prog) != 0) return false;
    if (inline_cfg->sigsys_active) *inline_cfg->sigsys_active = true;
    return true;
  }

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

inline bool sd_same_app_data(const char *backing, const char *view) {
  struct stat src{}, dst{};
  return !lstat(backing, &src) && S_ISDIR(src.st_mode) &&
         !lstat(view, &dst) && S_ISDIR(dst.st_mode) &&
         src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
}

struct SdSandboxPolicyConfig {
  const char *package_name = nullptr;
  const char *app_data_dir = nullptr;
  const char *runtime_root = nullptr;
  bool exempt = false;
  std::vector<std::string> extra_ro_paths{};
  std::vector<std::string> extra_rw_paths{};
  SdSeccompInlineTrapConfig inline_trap{};
  const char *inline_supervisor_exe = nullptr;
  int (*spawn_inline_supervisor)(const char *, const char *, const char *, int *, pid_t *) = nullptr;
  int (*handoff_inline_supervisor)(int, pid_t, int) = nullptr;
  int (*start_inline_supervisor)(int) = nullptr;
  bool *inline_supervisor_active = nullptr;
  bool *inline_supervisor_out_of_proc = nullptr;
};

enum class SdSandboxTier {
  None = 0,
  Tier1Landlock = 1,
  Tier2SeccompPath = 2,
};

inline SdSandboxTier
sd_install_adaptive_filesystem_sandbox(const SdSandboxPolicyConfig &cfg) {
  bool is_exempt =
      cfg.exempt ||
      (cfg.package_name && strcmp(cfg.package_name, "org.saildroid.manager") == 0);
  int notif_fd = -1;
  bool has_any_supervisor =
      (cfg.start_inline_supervisor != nullptr) ||
      (cfg.inline_supervisor_exe != nullptr &&
       cfg.spawn_inline_supervisor != nullptr &&
       cfg.handoff_inline_supervisor != nullptr);
  const SdSeccompInlineTrapConfig *inline_ptr =
      (!is_exempt && (cfg.inline_trap.use_sigsys ||
                      (has_any_supervisor && cfg.inline_trap.allow_range_count > 0)))
          ? &cfg.inline_trap
          : nullptr;

  int sup_sock = -1;
  pid_t sup_pid = -1;
  if (inline_ptr && !inline_ptr->use_sigsys && cfg.inline_supervisor_exe &&
      cfg.spawn_inline_supervisor && cfg.handoff_inline_supervisor) {
    (void)cfg.spawn_inline_supervisor(cfg.inline_supervisor_exe,
                                      cfg.package_name,
                                      cfg.app_data_dir,
                                      &sup_sock, &sup_pid);
  }

  if (!sd_install_app_filesystem_policy(inline_ptr, inline_ptr ? &notif_fd : nullptr)) {
    if (sup_pid > 0 && cfg.handoff_inline_supervisor)
      (void)cfg.handoff_inline_supervisor(sup_sock, sup_pid, -1);
    return SdSandboxTier::None;
  }

  if (sup_pid > 0 && cfg.handoff_inline_supervisor) {
    if (cfg.handoff_inline_supervisor(sup_sock, sup_pid, notif_fd) == 0) {
      notif_fd = -1; /* closed by handoff after supervisor ACK */
      if (cfg.inline_supervisor_active)
        *cfg.inline_supervisor_active = true;
      if (cfg.inline_supervisor_out_of_proc)
        *cfg.inline_supervisor_out_of_proc = true;
    }
  }

  if (notif_fd >= 0) {
    if (cfg.start_inline_supervisor && cfg.start_inline_supervisor(notif_fd) == 0) {
      if (cfg.inline_supervisor_active)
        *cfg.inline_supervisor_active = true;
    } else {
      // An installed USER_NOTIF filter without its listener returns ENOSYS.
      close(notif_fd);
      return SdSandboxTier::None;
    }
  }

  if (is_exempt) {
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
  // Match Android FUSE/sdcardfs semantics on shared external storage: regular
  // files and directories are read-write, while AF_UNIX socket nodes, FIFOs,
  // and device special nodes are forbidden (EACCES).
  const uint64_t shared_rw_dir =
      rw_dir & ~(kFsMakeSock | kFsMakeFifo | kFsMakeChar | kFsMakeBlock);
  const uint64_t rw_file = kFsExecute | kFsReadFile | kFsWriteFile | kFsTruncate;

  const char *ro_paths[] = {
      "/usr",        "/lib",        "/lib64",    "/bin",
      "/sbin",       "/etc",        "/system",   "/vendor",
      "/odm",        "/apex",       "/proc",     "/sys",
      "/system_ext", "/product",    "/android",
      "/opt/saildroid", "/home/art/current", "/home/art/lib",
      "/home/art/framework",
      "/var/lib/saildroid-app-permissions",
      "/storage",       "/sdcard",
      "/home/art/data/shared-registry",
      "/home/art/data/settings",
      "/home/art/data/accounts",
  };
  for (const char *p : ro_paths)
    add_path_rule(ruleset_fd, p, ro_dir, ro_file, handled_fs);
  // A host Android linker needs its generated namespace config. Grant only
  // the file read, keeping guest /linkerconfig probes under the path policy.
  add_path_rule(ruleset_fd, "/linkerconfig/ld.config.txt", 0, kFsReadFile, handled_fs);

  // Allowlisted GMS/microG packages may update the shared public account index
  // (/home/art/data/accounts); private passwords/tokens stay in each package's
  // own private data dir.
  if (cfg.package_name &&
      (strcmp(cfg.package_name, "com.google.android.gms") == 0 ||
       strcmp(cfg.package_name, "com.google.android.gsf") == 0 ||
       strcmp(cfg.package_name, "com.android.vending") == 0)) {
    add_path_rule(ruleset_fd, "/home/art/data/accounts", rw_dir, rw_file, handled_fs);
  }

  // Grant read-only access to installed GMS/microG package code & resources
  // (record.json, versions, base.apk, oat, lib) for createPackageContext(GMS,
  // CONTEXT_INCLUDE_CODE) while keeping their private /data & /device-protected
  // directories completely isolated from other apps.
  static const char *const kSharedCodePkgs[] = {
      "com.google.android.gms",
      "com.google.android.gsf",
      "com.android.vending",
  };
  static const char *const kSharedCodeSubs[] = {
      "record.json", "base.apk", "versions", "oat", "lib", "icon.png",
  };
  for (const char *spkg : kSharedCodePkgs) {
    if (cfg.package_name && strcmp(cfg.package_name, spkg) == 0)
      continue; // own pkg_root is added in full below
    std::string base = std::string("/home/art/apps/") + spkg;
    for (const char *sub : kSharedCodeSubs) {
      std::string item = base + "/" + sub;
      add_path_rule(ruleset_fd, item.c_str(), ro_dir, ro_file, handled_fs);
    }
    std::string app_alias = std::string("/data/app/") + spkg + "-1";
    add_path_rule(ruleset_fd, app_alias.c_str(), ro_dir, ro_file, handled_fs);
  }

  if (cfg.runtime_root && cfg.runtime_root[0] == '/')
    add_path_rule(ruleset_fd, cfg.runtime_root, ro_dir, ro_file, handled_fs);

  // Own package root (APK, OAT, native libs, record.json) read+exec,
  // own data dir full read+write (sibling /home/art/apps/<other> stays denied).
  if (cfg.app_data_dir && cfg.app_data_dir[0] == '/') {
    std::string pkg_root = parent_dir_of(cfg.app_data_dir);
    if (cfg.package_name && *cfg.package_name && !strchr(cfg.package_name, '/')) {
      std::string pkg(cfg.package_name);
      std::string canonical = "/home/art/apps/" + pkg;
      std::string backing = canonical + "/data";
      std::string user = "/data/user/0/" + pkg;
      std::string legacy = "/data/data/" + pkg;
      if (cfg.app_data_dir == user || cfg.app_data_dir == legacy)
        pkg_root = canonical; // Never grant the entire /data/user/0 tree.
      if (pkg_root == canonical) {
        add_path_rule(ruleset_fd, backing.c_str(), rw_dir, rw_file, handled_fs);
        for (const auto &alias : {user, legacy})
          if (sd_same_app_data(backing.c_str(), alias.c_str()))
            add_path_rule(ruleset_fd, alias.c_str(), rw_dir, rw_file, handled_fs);
        std::string code_alias = "/data/app/" + pkg + "-1";
        add_path_rule(ruleset_fd, code_alias.c_str(), ro_dir, ro_file, handled_fs);
      }
    }
    if (pkg_root != "/" && pkg_root != "/home" && pkg_root != "/home/art" &&
        pkg_root != "/home/art/apps") {
      add_path_rule(ruleset_fd, pkg_root.c_str(), ro_dir, ro_file, handled_fs);
    }
    add_path_rule(ruleset_fd, cfg.app_data_dir, rw_dir, rw_file, handled_fs);
  }

  const char *shared_storage_rw_paths[] = {
      "/home/art/data/shared",
      "/storage",
      "/sdcard",
  };
  for (const char *p : shared_storage_rw_paths)
    add_path_rule(ruleset_fd, p, shared_rw_dir, rw_file, handled_fs);

  const char *rw_paths[] = {
      "/home/art/runtime",
      "/dev",
      "/tmp",
      "/var/tmp",
      "/run/display",
      "/run/dbus",
      "/var/run/dbus",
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
        "/saildroid/clip",
        "/saildroid/notif-icons",
        "/saildroid/share-staging",
        "/saildroid/intents",
        "/pulse",
        sd_maliit_projected() ? SD_MALIIT_CAR_DIR : SD_MALIIT_PHONE_DIR,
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
      add_path_rule(ruleset_fd, full.c_str(), shared_rw_dir, rw_file, handled_fs);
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

// Experimental opt-in check for high-kernel (Linux >= 5.15) unprivileged user
// namespace + binderfs isolation. Never alters Linux 4.9-5.14 behavior and
// always falls back cleanly to Tier 1/2 sandbox + private Binder Broker.
inline bool sd_high_kernel_ns_sandbox_ready(bool has_unpriv_userns,
                                            bool has_binderfs) {
  const char *opt = std::getenv("SAILDROID_OPT_IN_NS_SANDBOX");
  bool opted_in = (opt && std::strcmp(opt, "1") == 0);
  if (!opted_in)
    return false;
  bool eligible = has_unpriv_userns && has_binderfs;
  fprintf(stderr,
          "SDSANDBOX=ns_opt_in|eligible=%d|userns=%d|binderfs=%d|mode=%s\n",
          eligible ? 1 : 0, has_unpriv_userns ? 1 : 0, has_binderfs ? 1 : 0,
          eligible ? "ns-bind-mount-ready" : "fallback-tier12");
  return eligible;
}
