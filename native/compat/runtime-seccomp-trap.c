#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <sys/mman.h>
#include <ucontext.h>
#include "runtime-inline-trap.h"
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dirent.h>
#include "runtime-virtual-files.h"
#include "runtime-child-policy.h"
#include "runtime-sandbox-path.h"

extern char **environ;

#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER 0x59616d61
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif

#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
#ifndef SYS_statx
#define SYS_statx 291
#endif
#ifndef SECCOMP_USER_NOTIF_FLAG_CONTINUE
#define SECCOMP_USER_NOTIF_FLAG_CONTINUE (1UL << 0)
#endif
#ifndef SECCOMP_ADDFD_FLAG_SETFD
#define SECCOMP_ADDFD_FLAG_SETFD (1UL << 0)
#endif
#ifndef SECCOMP_ADDFD_FLAG_SEND
#define SECCOMP_ADDFD_FLAG_SEND (1UL << 1)
#endif
#ifndef SECCOMP_IOCTL_NOTIF_ADDFD
struct sd_seccomp_notif_addfd {
    uint64_t id;
    uint32_t flags;
    uint32_t srcfd;
    uint32_t newfd;
    uint32_t newfd_flags;
};
#define SD_SECCOMP_IOCTL_NOTIF_ADDFD _IOW('!', 3, struct sd_seccomp_notif_addfd)
#else
typedef struct seccomp_notif_addfd sd_seccomp_notif_addfd_t;
#define sd_seccomp_notif_addfd seccomp_notif_addfd
#define SD_SECCOMP_IOCTL_NOTIF_ADDFD SECCOMP_IOCTL_NOTIF_ADDFD
#endif

struct sd_seccomp_allow_range {
    uint64_t lo;
    uint64_t hi;
};

/* Shared helpers from runtime-host.c and runtime-sandbox-path.c */
extern void sd_sanitize_utsname(struct utsname *u);
extern void sd_get_maps_filter_config(int *mode_out, char *gpu_prefix_out, size_t cap);
extern int sd_classify_proc_maps_abs(const char *path);
extern int sd_classify_proc_mounts_abs(const char *path);
extern int sd_is_hidden_root_tool_lexical(const char *norm, size_t norm_len);
extern int sd_is_hidden_host_dev_lexical(const char *norm, size_t norm_len);
extern int sd_host_system_is_halium_newer(void);
extern const char *sd_compat_remap_android_path(const char *, char *, size_t);
extern const char *sd_remap_halium_system_lib64(const char *path, char *buf, size_t buf_sz);
extern int sd_is_hidden_halium_system_lib64(const char *path);
extern const char *sd_remap_battery_sysfs_path(const char *path, char *buf, size_t buf_sz);
extern void sd_path_sandbox_configure(const char *package_name, const char *app_data_dir);

/* Pre-cached sanitized host state (populated before seccomp installs). */
static struct utsname g_cached_uts;
static int g_have_cached_uts = 0;
static int g_build_prop_fd = -1;
static int g_vendor_prop_fd = -1;
static int g_maps_filter_mode = 0;
static char g_custom_gpu_prefix[PATH_MAX];
static size_t g_custom_gpu_prefix_len = 0;
static int g_trace_inline = 0;

static _Atomic int g_notif_fd = -1;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;

static void sd_seccomp_child_atfork(void) {
    int fd = atomic_exchange_explicit(&g_notif_fd, -1, memory_order_acq_rel);
    if (fd >= 0) {
        (void)close(fd);
    }
}

static void sd_seccomp_register_atfork(void) {
    (void)pthread_atfork(NULL, NULL, sd_seccomp_child_atfork);
}

static void sd_add_allow_range(struct sd_seccomp_allow_range *ranges,
                               size_t *count, size_t max_ranges,
                               uint64_t lo, uint64_t hi) {
    if (lo == 0 || hi <= lo) return;
    while (lo < hi && *count < max_ranges) {
        uint64_t next_4g = ((lo >> 32) + 1ULL) << 32;
        uint64_t chunk_hi = (next_4g == 0 || hi < next_4g) ? hi : next_4g;
        int dup = 0;
        for (size_t i = 0; i < *count; ++i) {
            if (ranges[i].lo == lo && ranges[i].hi == chunk_hi) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            ranges[*count].lo = lo;
            ranges[*count].hi = chunk_hi;
            (*count)++;
        }
        lo = chunk_hi;
    }
}

struct sd_phdr_collect_ctx {
    struct sd_seccomp_allow_range *ranges;
    size_t *count;
    size_t max_ranges;
    const void *pinned_bases[6];
    size_t pinned_count;
};

static int sd_phdr_collect_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct sd_phdr_collect_ctx *ctx = (struct sd_phdr_collect_ctx *)data;
    /* BPF ranges cannot be revoked after dlclose. Only include dependencies
     * required for the lifetime of the supervisor and the ELF interpreter. */
    const void *base = (const void *)(uintptr_t)info->dlpi_addr;
    size_t i = 0;
    while (i < ctx->pinned_count && ctx->pinned_bases[i] != base) ++i;
    if (i == ctx->pinned_count) return 0;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || (ph->p_flags & PF_X) == 0 || ph->p_memsz == 0) {
            continue;
        }
        uint64_t lo = (uint64_t)info->dlpi_addr + (uint64_t)ph->p_vaddr;
        uint64_t hi = lo + (uint64_t)ph->p_memsz;
        sd_add_allow_range(ctx->ranges, ctx->count, ctx->max_ranges, lo, hi);
    }
    return 0;
}

static int sd_path_ends_with(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t fl = strlen(suffix);
    return sl >= fl && memcmp(s + sl - fl, suffix, fl) == 0;
}

static int sd_path_has_prefix(const char *s, const char *prefix) {
    size_t pl = strlen(prefix);
    return strncmp(s, prefix, pl) == 0;
}

static void sd_sort_and_merge_ranges(struct sd_seccomp_allow_range *ranges, size_t *count) {
    size_t n = *count;
    if (n <= 1) return;
    for (size_t i = 1; i < n; ++i) {
        struct sd_seccomp_allow_range key = ranges[i];
        size_t j = i;
        while (j > 0 && ranges[j - 1].lo > key.lo) {
            ranges[j] = ranges[j - 1];
            j--;
        }
        ranges[j] = key;
    }
    size_t out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (out > 0 &&
            (ranges[out - 1].lo >> 32) == (ranges[i].lo >> 32) &&
            ranges[i].lo <= ranges[out - 1].hi) {
            if (ranges[i].hi > ranges[out - 1].hi) {
                ranges[out - 1].hi = ranges[i].hi;
            }
        } else {
            ranges[out++] = ranges[i];
        }
    }
    *count = out;
}

static int sd_kernel_supports_user_notif_tsync(const char *release) {
    if (!release || !release[0]) return 0;
    int major = 0, minor = 0;
    if (sscanf(release, "%d.%d", &major, &minor) < 2) return 0;
    return (major > 5) || (major == 5 && minor >= 7);
}

static void sd_init_supervisor_cached_state(int *trap_uname_out) {
    struct utsname raw;
    g_have_cached_uts = 0;
    if (uname(&raw) == 0) {
        g_cached_uts = raw;
        sd_sanitize_utsname(&g_cached_uts);
        g_have_cached_uts = memcmp(&raw, &g_cached_uts, sizeof(raw)) != 0;
    }
    sd_get_maps_filter_config(&g_maps_filter_mode, g_custom_gpu_prefix, sizeof(g_custom_gpu_prefix));
    g_custom_gpu_prefix_len = strlen(g_custom_gpu_prefix);
    const char *tr = getenv("SAILDROID_SECCOMP_INLINE_TRACE");
    g_trace_inline = (tr && tr[0] == '1') ? 1 : 0;
    if (trap_uname_out) *trap_uname_out = g_have_cached_uts;
}

int sd_prepare_seccomp_inline_trap(struct sd_seccomp_allow_range *ranges,
                                   size_t max_ranges,
                                   int *trap_uname_out) {
    if (trap_uname_out) *trap_uname_out = 0;
    if (!ranges || max_ranges == 0) return 0;

    int trap_uname = 0;
    sd_init_supervisor_cached_state(&trap_uname);

    /* A host without a GPU remap can still need a proc or property view. */
    g_build_prop_fd = sd_prepare_runtime_build_prop();
    g_vendor_prop_fd = sd_prepare_prop_snapshot(SD_PROP_VENDOR);
    /* Even a plain kernel needs the executable link and map views. */
    if (trap_uname_out) *trap_uname_out = trap_uname;
    const char *force = getenv("SAILDROID_FORCE_SIGSYS_INLINE_TRAP");
    struct utsname raw_uts;
    if ((force && !strcmp(force, "1")) || uname(&raw_uts) ||
        !sd_kernel_supports_user_notif_tsync(raw_uts.release))
        return SD_INLINE_USE_SIGSYS;

    struct sd_phdr_collect_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    size_t count = 0;
    ctx.ranges = ranges;
    ctx.count = &count;
    ctx.max_ranges = max_ranges;

    void *syms[5];
    syms[0] = dlsym(RTLD_DEFAULT, "syscall");
    syms[1] = dlsym(RTLD_DEFAULT, "openat");
    syms[2] = dlsym(RTLD_DEFAULT, "ioctl");
    syms[3] = dlsym(RTLD_DEFAULT, "dlopen");
    syms[4] = (void *)&sd_prepare_seccomp_inline_trap;
    for (size_t i = 0; i < 5; ++i) {
        if (!syms[i]) continue;
        Dl_info di;
        if (dladdr(syms[i], &di) && di.dli_fbase) {
            int exists = 0;
            for (size_t j = 0; j < ctx.pinned_count; ++j) {
                if (ctx.pinned_bases[j] == di.dli_fbase) {
                    exists = 1;
                    break;
                }
            }
            if (!exists && ctx.pinned_count < 6) {
                ctx.pinned_bases[ctx.pinned_count++] = di.dli_fbase;
            }
        }
    }

    uintptr_t interpreter = getauxval(AT_BASE);
    if (interpreter && ctx.pinned_count < sizeof(ctx.pinned_bases) / sizeof(ctx.pinned_bases[0]))
        ctx.pinned_bases[ctx.pinned_count++] = (const void *)interpreter;
    dl_iterate_phdr(sd_phdr_collect_cb, &ctx);
    sd_sort_and_merge_ranges(ranges, &count);

    /* Hard safety invariant: syscall() and ioctl() MUST fall inside allow_ranges
     * so the supervisor thread can NEVER trigger its own seccomp user_notif. */
    uintptr_t sysc_addr = (uintptr_t)syms[0];
    uintptr_t ioctl_addr = (uintptr_t)syms[2];
    int have_sysc = 0, have_ioctl = 0;
    for (size_t i = 0; i < count; ++i) {
        if (sysc_addr >= ranges[i].lo && sysc_addr < ranges[i].hi) have_sysc = 1;
        if (ioctl_addr >= ranges[i].lo && ioctl_addr < ranges[i].hi) have_ioctl = 1;
    }
    if (!have_sysc || !have_ioctl) {
        return 0;
    }
    return (int)count;
}

/* ---------------------------------------------------------------------------
 * Supervisor thread (SECCOMP_RET_USER_NOTIF + SECCOMP_IOCTL_NOTIF_ADDFD)
 * Runs inside the app process using glibc/libsdcompat (all in BPF allow_ranges),
 * so it sleeps at 0% CPU until guest inline svc #0 or a child subprocess fires.
 * --------------------------------------------------------------------------- */

static int sd_mapping_path_is_host(const char *p) {
    if (!p || p[0] != '/') return 0;
    if (sd_path_has_prefix(p, "/usr/libexec/droid-hybris/") ||
        sd_path_has_prefix(p, "/android/") ||
        sd_path_has_prefix(p, "/apex/") ||
        sd_path_has_prefix(p, "/usr/lib64/") ||
        sd_path_has_prefix(p, "/usr/lib/") ||
        sd_path_has_prefix(p, "/lib64/") ||
        sd_path_has_prefix(p, "/lib/") ||
        sd_path_has_prefix(p, "/system/lib64/") ||
        sd_path_has_prefix(p, "/vendor/") ||
        sd_path_has_prefix(p, "/odm/") ||
        sd_path_has_prefix(p, "/opt/saildroid/")) {
        return 1;
    }
    if (g_custom_gpu_prefix_len > 0 &&
        strncmp(p, g_custom_gpu_prefix, g_custom_gpu_prefix_len) == 0) {
        return 1;
    }
    return 0;
}

/* The same address can belong to a different DSO on the very next trap.
 * Only the permanently pinned BPF allow ranges skip a fresh lookup. */
static int sd_mapping_allows(pid_t target_pid, uint64_t addr, size_t len, char operation) {
    if (!len || addr > UINT64_MAX - len) return 0;
    uint64_t limit = addr + len;
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", (int)target_pid);
    FILE *fp = fopen(maps_path, "r");
    if (!fp) return 0;
    char line[PATH_MAX + 128];
    int result = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *end;
        uint64_t lo = strtoull(line, &end, 16);
        if (*end != '-') continue;
        if (addr < lo) break;
        uint64_t hi = strtoull(end + 1, &end, 16);
        if (addr >= hi) continue;
        if (operation == 'x') {
            char perms[5];
            int offset = 0;
            if (sscanf(end, " %4s %*x %*s %*u %n", perms, &offset) == 1 && offset > 0 &&
                perms[1] == '-' && perms[2] == 'x')
                result = sd_mapping_path_is_host(end + offset);
            break;
        }
        /* /proc/pid/mem can otherwise read PROT_NONE or write read-only
         * memory. Match the caller access checks of process_vm_{readv,writev}. */
        if (*end != ' ' || !end[1] || (operation == 'r' ? end[1] != 'r' : end[2] != 'w')) break;
        if (hi >= limit) {
            result = 1;
            break;
        }
        addr = hi;
    }
    fclose(fp);
    return result;
}

static int sd_tid_is_same_process(pid_t target_pid, pid_t tid) {
    char p[64];
    char *task = stpcpy(sd_append_id(stpcpy(p, "/proc/"), target_pid), "/task/");
    sd_append_id(task, tid);
    return access(p, F_OK) == 0;
}

static ssize_t sd_vm_read(pid_t tid, uintptr_t remote_addr, void *local_buf, size_t len) {
    struct iovec loc = { local_buf, len };
    struct iovec rem = { (void *)remote_addr, len };
    ssize_t n = process_vm_readv(tid, &loc, 1, &rem, 1, 0);
    if (n >= 0) return n;
    if (errno == ENOSYS || errno == EPERM) {
        if (!sd_mapping_allows(tid, remote_addr, len, 'r')) {
            errno = EFAULT;
            return -1;
        }
        char mpath[64];
        snprintf(mpath, sizeof(mpath), "/proc/%d/mem", (int)tid);
        int mfd = open(mpath, O_RDONLY | O_CLOEXEC);
        if (mfd >= 0) {
            n = pread(mfd, local_buf, len, (off_t)remote_addr);
            close(mfd);
            return n;
        }
    }
    return -1;
}

static ssize_t sd_vm_write(pid_t tid, uintptr_t remote_addr, const void *local_buf, size_t len) {
    struct iovec loc = { (void *)local_buf, len };
    struct iovec rem = { (void *)remote_addr, len };
    ssize_t n = process_vm_writev(tid, &loc, 1, &rem, 1, 0);
    if (n >= 0) return n;
    if (errno == ENOSYS || errno == EPERM) {
        if (!sd_mapping_allows(tid, remote_addr, len, 'w')) {
            errno = EFAULT;
            return -1;
        }
        char mpath[64];
        snprintf(mpath, sizeof(mpath), "/proc/%d/mem", (int)tid);
        int mfd = open(mpath, O_RDWR | O_CLOEXEC);
        if (mfd >= 0) {
            n = pwrite(mfd, local_buf, len, (off_t)remote_addr);
            close(mfd);
            return n;
        }
    }
    return -1;
}

static int sd_read_remote_string(pid_t tid, uintptr_t remote_addr, char *out, size_t cap) {
    if (!remote_addr || !out || !cap) return EFAULT;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return EIO;
    size_t total = 0;
    while (total < cap) {
        if (remote_addr > UINTPTR_MAX - total) return EFAULT;
        uintptr_t cur = remote_addr + total;
        size_t page_rem = (size_t)page - cur % (size_t)page;
        size_t want = cap - total;
        if (want > page_rem) want = page_rem;
        ssize_t n = sd_vm_read(tid, cur, out + total, want);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return EFAULT;
        if (memchr(out + total, 0, (size_t)n)) return 0;
        total += (size_t)n;
    }
    return ENAMETOOLONG;
}

static int sd_path_eq_or_under(const char *path, size_t plen,
                               const char *prefix, size_t prlen) {
    if (plen < prlen) return 0;
    if (memcmp(path, prefix, prlen) != 0) return 0;
    return plen == prlen || path[prlen] == '/';
}

static int sd_is_foreign_proc_pid_path(const char *norm, size_t norm_len,
                                       pid_t target_pid, pid_t caller_tid) {
    if (norm_len < 7 || memcmp(norm, "/proc/", 6) != 0) return 0;
    const char *p = norm + 6;
    if (*p < '0' || *p > '9') return 0;
    long val = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10L + (long)(*p - '0');
        if (val > 4194304L) return 0;
        p++;
    }
    if (*p != '\0' && *p != '/') return 0;
    pid_t probe_pid = (pid_t)val;
    if (probe_pid <= 0 || probe_pid == target_pid || probe_pid == caller_tid) return 0;
    if (sd_tid_is_same_process(target_pid, probe_pid)) return 0;
    return 1;
}

/* Identify SailDroid's own root-owned host helper binaries (e.g. sdcamera-helper,
 * sdwebview-host, saildroid-network-snapshot, bin/getprop) spawned as children of
 * an application process. They execute host-side HAL/Wayland/property code and
 * must not have host /system/lib64/ or /etc/hw-release redirected to guest API-28
 * shims under !same_proc seccomp traps. */
static int sd_child_is_trusted_host_helper(pid_t tid, char exebuf[PATH_MAX]) {
    char exelink[64];
    snprintf(exelink, sizeof(exelink), "/proc/%d/exe", (int)tid);
    ssize_t n = readlink(exelink, exebuf, PATH_MAX);
    if (n <= 0 || n >= PATH_MAX) {
        exebuf[0] = '\0';
        return 0;
    }
    exebuf[n] = '\0';
    struct stat st, running;
    if (stat(exelink, &running) != 0 || stat(exebuf, &st) != 0 ||
        !S_ISREG(st.st_mode) || st.st_dev != running.st_dev || st.st_ino != running.st_ino ||
        (st.st_mode & 022) != 0) {
        exebuf[0] = '\0';
        return 0;
    }
    if (sd_is_system_plugin_scanner(exebuf, &st)) return 1;

    static const char *const kAllowedSuffixes[] = {
        "/bin/getprop",
        "/libexec/sdcamera-helper",
        "/libexec/sdwebview-host",
        "/libexec/saildroid-network-snapshot",
    };
    const char *matched_suffix = NULL;
    for (size_t i = 0; i < sizeof(kAllowedSuffixes) / sizeof(kAllowedSuffixes[0]); ++i) {
        if (sd_path_ends_with(exebuf, kAllowedSuffixes[i])) {
            matched_suffix = kAllowedSuffixes[i];
            break;
        }
    }
    if (!matched_suffix) return 0;

    size_t prefix_len = strlen(exebuf) - strlen(matched_suffix);
    int root_ok = 0;
    const char *root = getenv("ANDROID_ROOT");
    if (root && root[0] == '/') {
        size_t rlen = strlen(root);
        while (rlen > 1 && root[rlen - 1] == '/') rlen--;
        if (prefix_len == rlen && memcmp(exebuf, root, rlen) == 0) {
            root_ok = 1;
        } else {
            char rcanon[PATH_MAX];
            if (realpath(root, rcanon) != NULL) {
                size_t clen = strlen(rcanon);
                while (clen > 1 && rcanon[clen - 1] == '/') clen--;
                if (prefix_len == clen && memcmp(exebuf, rcanon, clen) == 0) {
                    root_ok = 1;
                }
            }
        }
    } else if (sd_path_has_prefix(exebuf, "/opt/saildroid/")) {
        root_ok = 1;
    }
    return root_ok && (st.st_uid == 0 || st.st_uid == geteuid());
}

static int sd_guest_inline_path_deny_errno(const char *norm, size_t norm_len,
                                           const struct seccomp_data *call, int is_write,
                                           pid_t target_pid, pid_t caller_tid) {
    if (sd_sandbox_data_ancestor(norm, norm_len)) {
        switch (call->nr) {
        case SYS_newfstatat:
        case SYS_statx:
        case SYS_readlinkat:
            return 0;
        case SYS_faccessat:
        case SYS_faccessat2:
            return (call->args[2] & (R_OK | W_OK)) ? EACCES : 0;
        default:
            return EACCES;
        }
    }
    if (norm_len == 13 && memcmp(norm, "/proc/cmdline", 13) == 0) {
        return EACCES;
    }
    if (norm_len == 31 && memcmp(norm, "/sys/devices/soc0/serial_number", 31) == 0) {
        return EACCES;
    }
    if (sd_is_restricted_dm_sysfs_path(norm, norm_len)) {
        return EACCES;
    }
    if (sd_path_eq_or_under(norm, norm_len, "/dev/__properties__", 19)) {
        return EACCES;
    }
    /* Match Android SELinux untrusted_app policy: block guest inspection of
     * foreign host /proc/<pid>/... entries (e.g. lxc-attach, nsenter, firejail,
     * lipstick, sd-seccomp-sup) while preserving full access to the app's own PID and TIDs. */
    if (sd_is_foreign_proc_pid_path(norm, norm_len, target_pid, caller_tid)) {
        return EACCES;
    }
    if (sd_is_hidden_root_tool_lexical(norm, norm_len) ||
        sd_is_hidden_host_dev_lexical(norm, norm_len) ||
        sd_is_hidden_halium_system_lib64(norm)) {
        return ENOENT;
    }
    int sb = sd_sandbox_check_normalized_async(norm, norm_len, is_write);
    if (sb != 0) {
        /* Android 9 /data/data is 0711: stat/access on an uninstalled package
         * returns ENOENT, whereas EACCES acts as an existence oracle telling
         * anti-cheat SDKs that every probed cheat/Xposed package is installed.
         * Never fabricate EACCES for non-existent /data/... paths. */
        if (sb == EACCES && !is_write && sd_path_eq_or_under(norm, norm_len, "/data", 5)) {
            struct stat st;
            if (lstat(norm, &st) != 0 && (errno == ENOENT || errno == ENOTDIR)) {
                return ENOENT;
            }
        }
        return sb;
    }
    return 0;
}

static int sd_notif_valid(int nfd, uint64_t id) {
    int rc;
    do {
        rc = ioctl(nfd, SECCOMP_IOCTL_NOTIF_ID_VALID, &id);
    } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

static int sd_notif_send(int nfd, struct seccomp_notif_resp *resp) {
    int rc;
    do {
        rc = ioctl(nfd, SECCOMP_IOCTL_NOTIF_SEND, resp);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0 || errno == ENOENT) return 0; /* cancelled by the caller */
    int err = errno;
    fprintf(stderr, "SDSECCOMP_INLINE=send_failed|errno=%d\n", err);
    /* If CONTINUE was rejected, complete the pending call with an error. */
    if (resp->flags && err == EINVAL) {
        resp->flags = 0;
        resp->val = 0;
        resp->error = -EIO;
        return sd_notif_send(nfd, resp);
    }
    return -1;
}

/* One completion per notification. Even on older kernels, never send
 * CONTINUE after the descriptor has already been installed. */
static int sd_complete_open(int nfd, struct seccomp_notif_resp *resp, int fd, int flags) {
    struct sd_seccomp_notif_addfd afd = {
        .id = resp->id, .srcfd = (uint32_t)fd, .flags = SECCOMP_ADDFD_FLAG_SEND,
        .newfd_flags = (uint32_t)flags & O_CLOEXEC,
    };
    int rc;
    do {
        rc = ioctl(nfd, SD_SECCOMP_IOCTL_NOTIF_ADDFD, &afd);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0 && errno == EINVAL) {
        afd.flags = 0;
        do {
            rc = ioctl(nfd, SD_SECCOMP_IOCTL_NOTIF_ADDFD, &afd);
        } while (rc < 0 && errno == EINTR);
    }
    int err = errno;
    close(fd);
    if (rc >= 0 && afd.flags) return 0;
    if (rc < 0 && err == ENOENT) return 0;
    if (rc < 0) resp->error = -err;
    else resp->val = rc;
    return sd_notif_send(nfd, resp);
}

/* Never dereference a syscall argument inside SIGSYS. In particular a
 * pathname may end exactly at the boundary of an inaccessible page. */
static ssize_t sd_self_copy(long nr, uintptr_t address, void *buf, size_t len) {
    struct iovec local = {buf, len}, remote = {(void *)address, len};
    long res = syscall(nr, getpid(), &local, 1UL, &remote, 1UL, 0UL);
    if (res >= 0 || (errno != ENOSYS && errno != EPERM)) return res;

    /* CONFIG_CROSS_MEMORY_ATTACH is optional. Use kernel copy_from_user /
     * copy_to_user even then, without /proc/self/mem's forced page access.
     * Each transfer is bounded by PATH_MAX (one PIPE_BUF). */
    int pipefd[2];
    if (syscall(SYS_pipe2, pipefd, O_CLOEXEC | O_NONBLOCK)) return -1;
    int input = nr == SYS_process_vm_readv;
    res = syscall(SYS_write, pipefd[1], input ? (void *)address : buf, len);
    if (res > 0)
        res = syscall(SYS_read, pipefd[0], input ? buf : (void *)address, res);
    int saved = errno;
    close(pipefd[0]);
    close(pipefd[1]);
    errno = saved;
    return res;
}

static int sd_copy_response(int nfd, const struct seccomp_notif *req,
                            uintptr_t dest, const void *data, size_t size) {
    if (nfd < 0)
        return sd_self_copy(SYS_process_vm_writev, dest, (void *)data, size) == (ssize_t)size ? 0 : -EFAULT;
    if (!dest || !sd_notif_valid(nfd, req->id)) return -EFAULT;
    return sd_vm_write((pid_t)req->pid, dest, data, size) == (ssize_t)size ? 0 : -EFAULT;
}

/* Both backends use the same device view and their normal checked copy-out.
 * Return false for ordinary VFS paths, including all opens. */
static int sd_device_response(int nfd, const struct seccomp_notif *req, const char *path, int *err) {
    const __u64 *a = req->data.args;
    union { struct stat st; struct statx sx; } result;
    size_t size = 0;
    uintptr_t dest = 0;
    int rc;
    if (strncmp(path, "/dev/", 5)) return 0;
    switch (req->data.nr) {
    case SYS_newfstatat:
        rc = sd_device_query(path, SD_DEV_STAT, (int)a[3], 0, &result.st);
        dest = a[2];
        size = sizeof(result.st);
        break;
    case SYS_statx:
        rc = sd_device_query(path, SD_DEV_STATX, (int)a[2], (unsigned)a[3], &result.sx);
        dest = a[4];
        size = sizeof(result.sx);
        break;
    case SYS_faccessat:
    case SYS_faccessat2:
        rc = sd_device_query(path, SD_DEV_ACCESS, req->data.nr == SYS_faccessat2 ? (int)a[3] : 0,
                             (unsigned)a[2], NULL);
        break;
    case SYS_readlinkat:
        rc = sd_device_query(path, SD_DEV_READLINK, 0, 0, NULL);
        break;
    default:
        return 0;
    }
    if (rc == SD_NOT_VIRTUAL) return 0;
    *err = rc ? -errno : size ? sd_copy_response(nfd, req, dest, &result, size) : 0;
    return 1;
}

static int sd_remote_link(int nfd, const struct seccomp_notif *req,
                          struct seccomp_notif_resp *resp, const char *text, size_t len) {
    int cap = (int)req->data.args[3];
    if (cap <= 0) return -EINVAL;
    if (len > (size_t)cap) len = (size_t)cap;
    int err = sd_copy_response(nfd, req, req->data.args[2], text, len);
    if (!err) resp->val = (int64_t)len;
    return err;
}

/* The kernel validates flags, masks and symlink semantics on the remapped
 * path. For build.prop the actual backing inode is queried via AT_EMPTY_PATH. */
static int sd_emulate_path(int nfd, const struct seccomp_notif *req,
                           struct seccomp_notif_resp *resp, const char *path, int prop_fd) {
    int nr = req->data.nr;
    const __u64 *args = req->data.args;
    int dirfd = prop_fd >= 0 ? prop_fd : AT_FDCWD;
    int extra = prop_fd >= 0 ? AT_EMPTY_PATH : 0;
    if (prop_fd >= 0) path = "";
    if (nr == SYS_faccessat || nr == SYS_faccessat2) {
        int flags = nr == SYS_faccessat2 ? (int)args[3] : 0;
        int rc = prop_fd >= 0 ? sd_build_prop_access((int)args[2], flags)
                 : nfd < 0 ? (int)syscall(nr, dirfd, path, (int)args[2], flags)
                           : faccessat(dirfd, path, (int)args[2], flags);
        return rc == 0 ? 0 : -errno;
    }
    if (nr == SYS_newfstatat) {
        if (prop_fd >= 0 && !sd_valid_stat_flags((int)args[3])) return -EINVAL;
        struct stat st;
        if (syscall(nr, dirfd, path, &st, (int)args[3] | extra) != 0) return -errno;
        if (prop_fd >= 0) sd_prop_metadata(&st);
        return sd_copy_response(nfd, req, args[2], &st, sizeof(st));
    }
    if (nr == SYS_statx) {
        struct statx st = {0};
        if (syscall(nr, dirfd, path, (int)args[2] | extra, (unsigned)args[3], &st) != 0)
            return -errno;
        if (prop_fd >= 0) sd_prop_metadata_x(&st);
        return sd_copy_response(nfd, req, args[4], &st, sizeof(st));
    }
    if (nr == SYS_readlinkat) {
        if (prop_fd >= 0) return -EINVAL;
        char link[PATH_MAX];
        ssize_t n = readlink(path, link, sizeof(link));
        if (n < 0) return -errno;
        return sd_remote_link(nfd, req, resp, link, (size_t)n);
    }
    return -ENOSYS;
}

static const char *sd_proc_for_tid(pid_t tid, const char *path, char *buf, size_t cap) {
    const char *suffix;
    if (sd_path_has_prefix(path, "/proc/self/")) suffix = path + 11;
    else if (sd_path_has_prefix(path, "/proc/thread-self/")) suffix = path + 18;
    else if (!strcmp(path, "/proc/mounts")) suffix = "mounts";
    else return path;
    int n = snprintf(buf, cap, "/proc/%d/%s", (int)tid, suffix);
    return n > 0 && (size_t)n < cap ? buf : NULL;
}

static int sd_open_proc_for_tid(pid_t owner, pid_t tid, const char *path, int flags) {
    char buf[PATH_MAX];
    /* /proc/self/status describes the group leader even on worker threads. */
    int status = strlen(path) >= 7 && !strcmp(path + strlen(path) - 7, "/status");
    pid_t subject = status && sd_path_has_prefix(path, "/proc/self/") ? owner : tid;
    const char *actual = sd_proc_for_tid(subject, path, buf, sizeof(buf));
    if (!actual) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (status) return sd_open_task_status(actual, flags, owner);
    int fd = sd_maybe_open_proc_view(actual, flags);
    if (fd != SD_NOT_VIRTUAL || (flags & (O_PATH | O_DIRECTORY)))
        return fd;

    int maps = g_maps_filter_mode && sd_classify_proc_maps_abs(actual);
    if (!maps && !sd_classify_proc_mounts_abs(actual)) return SD_NOT_VIRTUAL;
    int original = open(actual, O_RDONLY | O_CLOEXEC);
    if (original < 0) return SD_NOT_VIRTUAL;
    fd = maps ? sd_maybe_filter_proc_maps_openat(AT_FDCWD, actual, flags, original)
              : sd_maybe_filter_proc_mounts_openat(AT_FDCWD, actual, flags, original);
    if (fd != original) return fd;
    close(original);
    return SD_NOT_VIRTUAL;
}

/* Resolve only the two sealed property inodes handed off by the client.
 * A supervisor process does not share the client's descriptor table. */
static int sd_remote_prop_fd(pid_t tid, int fd) {
    char link[64];
    struct stat actual, expected;
    if (fd < 0) return -1;
    snprintf(link, sizeof(link), "/proc/%d/fd/%d", tid, fd);
    if (stat(link, &actual) || !S_ISREG(actual.st_mode) || actual.st_nlink) return -1;
    int props[] = {g_build_prop_fd, g_vendor_prop_fd};
    for (size_t i = 0; i < SD_PROP_COUNT; ++i)
        if (sd_build_prop_ready(props[i]) && !fstat(props[i], &expected) &&
            actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino)
            return props[i];
    return -1;
}

/* The supervisor has a different fd table. Pin an anonymous file via
 * O_PATH before checking its identity or reading its metadata. Never treat
 * the numeric fd from the notification as one owned by the supervisor. */
static int sd_ashmem_response(int nfd, const struct seccomp_notif *req, int *err) {
    const __u64 *a = req->data.args;
    int nr = req->data.nr, fd = (int)a[0];
    if (fd < 0) return 0;
    if (nfd >= 0) {
        char path[64], target[64];
        snprintf(path, sizeof(path), "/proc/%d/fd/%d", req->pid, fd);
        ssize_t n = readlink(path, target, sizeof(target));
        if (n < 16 || memcmp(target, "/memfd:sd_ashmem", 16)) return 0;
        fd = open(path, O_PATH | O_CLOEXEC);
        if (fd < 0) return 0;
    }
    struct stat st = {0};
    int handled = 0;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_nlink) {
        sd_ashmem_fixup_stat(fd, &st);
        if (S_ISCHR(st.st_mode)) {
            handled = 1;
            if (nr == SYS_statx) {
                struct statx sx = {0};
                if (syscall(nr, fd, "", a[2], a[3], &sx)) *err = -errno;
                else {
                    sd_ashmem_fixup_statx(&st, &sx);
                    *err = sd_copy_response(nfd, req, a[4], &sx, sizeof(sx));
                }
            } else if (nr == SYS_newfstatat && !sd_valid_stat_flags((int)a[3])) {
                *err = -EINVAL;
            } else {
                *err = sd_copy_response(nfd, req, a[nr == SYS_fstat ? 1 : 2], &st, sizeof(st));
            }
        }
    }
    if (nfd >= 0) close(fd);
    return handled;
}

/* Return a local fd to inject, or -1 with a complete reply in resp. */
static int sd_check_remote_special_path(pid_t target_pid, pid_t tid,
                                        const struct seccomp_data *call,
                                        const char *norm, size_t len) {
    int err = sd_guest_inline_path_deny_errno(norm, len, call, 1, target_pid, tid);
    if (err) return err;
    err = sd_sandbox_shared_no_special_async(norm, len);
    if (err) return err;
    const char *slash = (const char *)memrchr(norm, '/', len);
    if (slash && slash > norm) {
        char parent[PATH_MAX], resolved[PATH_MAX], full[PATH_MAX];
        size_t plen = (size_t)(slash - norm);
        if (plen < sizeof(parent)) {
            memcpy(parent, norm, plen);
            parent[plen] = '\0';
            if (realpath(parent, resolved) != NULL) {
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n <= 0 || (size_t)n >= sizeof(full)) return EACCES;
                err = sd_guest_inline_path_deny_errno(full, (size_t)n, call, 1, target_pid, tid);
                if (err) return err;
                err = sd_sandbox_shared_no_special_async(full, (size_t)n);
                if (err) return err;
            }
        }
    }
    return 0;
}

static int sd_handle_notification(int nfd, pid_t target_pid, const struct seccomp_notif *req,
                                  struct seccomp_notif_resp *resp) {
    int nr = req->data.nr;
    pid_t tid = (pid_t)req->pid;
    const __u64 *args = req->data.args;
    if (nr == SYS_uname) {
        if (g_have_cached_uts)
            resp->error = sd_copy_response(nfd, req, args[0], &g_cached_uts, sizeof(g_cached_uts));
        else
            resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
    int same_proc = sd_tid_is_same_process(target_pid, tid);
    char exe[PATH_MAX] = {0};
    if (same_proc ? sd_mapping_allows(target_pid, req->data.instruction_pointer, 1, 'x')
                  : sd_child_is_trusted_host_helper(tid, exe)) {
        resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
#ifdef SYS_fstat
    if (nr == SYS_fstat) {
        if (same_proc && sd_ashmem_response(nfd, req, &resp->error)) return -1;
        int prop = sd_remote_prop_fd(tid, (int)args[0]);
        struct stat st = {0};
        if (prop < 0 || fstat(prop, &st)) {
            resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        } else {
            sd_prop_metadata(&st);
            resp->error = sd_copy_response(nfd, req, args[1], &st, sizeof(st));
        }
        return -1;
    }
#endif
    if (nr == SYS_bind) {
        const size_t sun_off = offsetof(struct sockaddr_un, sun_path);
        size_t addrlen = (size_t)(uint32_t)args[2];
        if (!args[1] || addrlen <= sun_off) {
            resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
            return -1;
        }
        size_t copy_len = addrlen < sizeof(struct sockaddr_un) ? addrlen : sizeof(struct sockaddr_un);
        struct sockaddr_un un;
        memset(&un, 0, sizeof(un));
        if (sd_vm_read(tid, (uintptr_t)args[1], &un, copy_len) != (ssize_t)copy_len) {
            resp->error = -EFAULT;
            return -1;
        }
        if (un.sun_family != AF_UNIX || un.sun_path[0] == '\0') {
            resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
            return -1;
        }
        char raw_sun[sizeof(un.sun_path) + 1], norm_sun[PATH_MAX];
        size_t max_sun = copy_len - sun_off;
        const void *nul = memchr(un.sun_path, '\0', max_sun);
        size_t slen = nul ? (size_t)((const char *)nul - un.sun_path) : max_sun;
        memcpy(raw_sun, un.sun_path, slen);
        raw_sun[slen] = '\0';
        size_t nlen = sd_resolve_view_path(tid, AT_FDCWD, raw_sun, norm_sun, sizeof(norm_sun));
        if (!nlen) {
            resp->error = -EACCES;
            return -1;
        }
        int berr = sd_check_remote_special_path(target_pid, tid, &req->data, norm_sun, nlen);
        if (berr) resp->error = -berr;
        else resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
    if (nr == SYS_mknodat
#ifdef SYS_mknod
        || nr == SYS_mknod
#endif
    ) {
        int mdirfd = AT_FDCWD;
        uintptr_t mpath_ptr = args[1];
#ifdef SYS_mknod
        if (nr == SYS_mknod) mpath_ptr = args[0];
        else mdirfd = (int)args[0];
#else
        mdirfd = (int)args[0];
#endif
        char mraw[PATH_MAX], mnorm[PATH_MAX];
        int merr = sd_read_remote_string(tid, mpath_ptr, mraw, sizeof(mraw));
        if (merr) {
            resp->error = -merr;
            return -1;
        }
        size_t mlen = sd_resolve_view_path(tid, mdirfd, mraw, mnorm, sizeof(mnorm));
        if (!mlen) {
            resp->error = -EACCES;
            return -1;
        }
        merr = sd_check_remote_special_path(target_pid, tid, &req->data, mnorm, mlen);
        if (merr) resp->error = -merr;
        else resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
    if (nr == SYS_readlinkat && (int)args[3] <= 0) {
        resp->error = -EINVAL;
        return -1;
    }
    char raw[PATH_MAX], norm[PATH_MAX];
    /* statfs(path, out) has no dirfd. Only answer for configured roots.
     * All other queries retain the caller's namespace and credentials. */
    int storage = nr == SYS_statfs;
    int err = sd_read_remote_string(tid, args[storage ? 0 : 1], raw, sizeof(raw));
    if (err) {
        resp->error = -err;
        return -1;
    }
    if (storage) {
        const char *root = sd_storage_root(raw);
        if (root) {
            struct statfs st = {0};
            err = sd_guest_inline_path_deny_errno(root, strlen(root), &req->data, 0, target_pid, tid);
            if (err) resp->error = -err;
            else if (statfs(root, &st) < 0) resp->error = -errno;
            else resp->error = sd_copy_response(nfd, req, args[1], &st, sizeof(st));
            return -1;
        }
    }
    size_t len = sd_resolve_view_path(tid, storage ? AT_FDCWD : (int)args[0], raw, norm, sizeof(norm));
    if (!len) {
        if (!raw[0] && ((nr == SYS_newfstatat && (args[3] & AT_EMPTY_PATH)) ||
                        (nr == SYS_statx && (args[2] & AT_EMPTY_PATH)))) {
            if (same_proc && sd_ashmem_response(nfd, req, &resp->error)) return -1;
            int prop = sd_remote_prop_fd(tid, (int)args[0]);
            if (prop >= 0) {
                resp->error = sd_emulate_path(nfd, req, resp, "", prop);
                return -1;
            }
        }
        resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
    int flags = nr == SYS_openat ? (int)args[2] : 0;
    int is_write = sd_flags_imply_write(flags);
    if (g_trace_inline)
        fprintf(stderr, "SDSECCOMP_INLINE=trace|nr=%d|same=%d|path=%s\n", nr, same_proc, norm);

    /* Trusted mappings and host helpers have already continued above. Apply
     * the same property view to inline calls in the guest and its children. */
    if (sd_is_hidden_halium_extra_build_prop(norm, len)) {
        err = ENOENT;
    } else if (same_proc || sd_path_eq_or_under(norm, len, "/data", 5)) {
        err = sd_guest_inline_path_deny_errno(norm, len, &req->data, is_write, target_pid, tid);
    } else {
        if (!is_write && sd_child_uses_host_libraries(same_proc, sd_host_system_is_halium_newer(), exe, norm)) {
            resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
            return -1;
        }
        if (!strcmp(norm, "/proc/cmdline") || !strcmp(norm, "/sys/devices/soc0/serial_number") ||
            sd_is_restricted_dm_sysfs_path(norm, len) ||
            sd_path_eq_or_under(norm, len, "/dev/__properties__", 19) ||
            sd_is_foreign_proc_pid_path(norm, len, target_pid, tid))
            err = EACCES;
        else if (sd_is_hidden_root_tool_lexical(norm, len) ||
                 sd_is_hidden_halium_system_lib64(norm) || sd_is_hidden_host_dev_lexical(norm, len))
            err = ENOENT;
    }
    if (err) {
        resp->error = -err;
        return -1;
    }

    if (storage) {
        resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
        return -1;
    }
    if (nr == SYS_readlinkat) {
        if (same_proc && sd_guest_exe_link(norm, target_pid, tid)) {
            resp->error = sd_remote_link(nfd, req, resp, SD_APP_PROCESS, sizeof(SD_APP_PROCESS) - 1);
            return -1;
        }
        if (!strcmp(norm, "/etc/mtab")) {
            resp->error = sd_remote_link(nfd, req, resp, "/proc/mounts", sizeof("/proc/mounts") - 1);
            return -1;
        }
        if (sd_path_has_prefix(norm, "/proc/") && strstr(norm, "/fd/")) {
            char actual[PATH_MAX], link[PATH_MAX];
            const char *path = sd_proc_for_tid(tid, norm, actual, sizeof(actual));
            ssize_t n = path ? readlink(path, link, sizeof(link)) : -1;
            const char *clean = n > 0 ? sd_sanitize_fd_readlink_target(link, (size_t)n) : NULL;
            if (clean) {
                resp->error = sd_remote_link(nfd, req, resp, clean, strlen(clean));
                return -1;
            }
        }
    }

    if (sd_device_response(nfd, req, norm, &resp->error)) return -1;
    int prop_index = sd_prop_index(norm);
    int prop = prop_index == SD_PROP_SYSTEM ? g_build_prop_fd :
               prop_index == SD_PROP_VENDOR ? g_vendor_prop_fd : -1;
    if (!sd_build_prop_ready(prop)) prop = -1;
    char remap[PATH_MAX];
    const char *target = same_proc ? sd_compat_remap_binder_path(norm) : norm;
    if (target == norm) {
        if (prop_index >= 0 && prop < 0 && !is_write)
            target = sd_compat_remap_android_path(norm, remap, sizeof(remap));
        else if (!is_write && same_proc)
            target = sd_remap_battery_sysfs_path(norm, remap, sizeof(remap));
    }
    /* A guest issuing inline *at syscalls can run without a private mount
     * namespace. Leave existing files and child processes in their own VFS. */
    if (!is_write && same_proc && target == norm &&
        !((nr == SYS_faccessat || nr == SYS_faccessat2) && (args[2] & W_OK)) &&
        (sd_path_has_prefix(norm, "/system/framework/") ||
         ((!strcmp(norm, "/system/bin/app_process64") ||
           !strcmp(norm, "/system/bin/app_process")) &&
          access(norm, F_OK) != 0)))
        target = sd_compat_remap_android_path(norm, remap, sizeof(remap));
    if (!is_write && target == norm)
        target = sd_remap_halium_system_lib64(norm, remap, sizeof(remap));
    int fd = SD_NOT_VIRTUAL;
    if (prop >= 0 || target != norm) {
        if (nr != SYS_openat) {
            resp->error = sd_emulate_path(nfd, req, resp, target, prop);
            return -1;
        }
        /* Local descriptors must not survive a concurrent supervisor exec.
         * ADDFD sets the target FD_CLOEXEC independently. */
        fd = prop >= 0 ? sd_reopen_snapshot(prop, flags | O_CLOEXEC)
                       : open(target, flags | O_CLOEXEC, 0);
    } else if (nr == SYS_openat && !is_write &&
               (sd_path_has_prefix(norm, "/proc/") || !strcmp(norm, "/etc/mtab"))) {
        const char *proc_path = !strcmp(norm, "/etc/mtab") ? "/proc/mounts" : norm;
        fd = sd_open_proc_for_tid(same_proc ? target_pid : tid, tid, proc_path, flags | O_CLOEXEC);
    }
    if (fd >= 0) return fd;
    if (fd == SD_NOT_VIRTUAL) resp->flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
    else resp->error = -errno;
    return -1;
}

/* The fallback is deliberately local to guest executable mappings. After
 * execve there is no signal dispatcher, but there are no arena mappings either. */
#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif
extern int sd_set_sigsys_dispatcher(void (*)(int, siginfo_t *, void *));
extern void sd_chain_sigsys(int, siginfo_t *, void *);

static _Atomic uintptr_t arena_next;
static size_t arena_page;

int sd_guest_arena_active(void) {
    return atomic_load_explicit(&arena_next, memory_order_acquire) != 0;
}

/* One allocator for translator reservations and Bionic executable mappings.
 * mmap is always a hint. A collision can never replace a live mapping. */
void *sd_guest_arena_map(size_t length, int prot, int flags, int fd, off_t off) {
    const size_t capacity = SD_GUEST_EXEC_HI - SD_GUEST_EXEC_LO;
    if (!sd_guest_arena_active() || !length || (flags & MAP_FIXED)) {
        errno = EINVAL;
        return MAP_FAILED;
    }
#ifdef MAP_FIXED_NOREPLACE
    if (flags & MAP_FIXED_NOREPLACE) { errno = EINVAL; return MAP_FAILED; }
#endif
    if (length > capacity) { errno = ENOMEM; return MAP_FAILED; }
    size_t span = (length + arena_page - 1) & ~(arena_page - 1);
    for (size_t tried = 0; tried < capacity; ) {
        uintptr_t hint = atomic_load(&arena_next);
        if (hint > SD_GUEST_EXEC_HI - span) {
            atomic_compare_exchange_weak(&arena_next, &hint, SD_GUEST_EXEC_LO);
            continue;
        }
        if (!atomic_compare_exchange_weak(&arena_next, &hint, hint + span)) continue;
        void *p = mmap((void *)hint, length, prot, flags, fd, off);
        if (p == MAP_FAILED) return p;
        uintptr_t start = (uintptr_t)p;
        if (start >= SD_GUEST_EXEC_LO && start <= SD_GUEST_EXEC_HI - span) return p;
        munmap(p, length);
        tried += span;
    }
    errno = ENOMEM;
    return MAP_FAILED;
}

static int sd_self_string(uintptr_t ptr, char *out) {
    size_t pos = 0;
    while (pos < PATH_MAX) {
        size_t n = arena_page - ((ptr + pos) & (arena_page - 1));
        if (n > PATH_MAX - pos) n = PATH_MAX - pos;
        ssize_t got = sd_self_copy(SYS_process_vm_readv, ptr + pos, out + pos, n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return EFAULT;
        if (memchr(out + pos, 0, (size_t)got)) return 0;
        pos += (size_t)got;
    }
    return ENAMETOOLONG;
}

static int sd_local_prop_fd(int fd) {
    struct stat st, prop;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink) return -1;
    int snapshots[] = {g_build_prop_fd, g_vendor_prop_fd};
    for (size_t i = 0; i < SD_PROP_COUNT; ++i) {
        int candidate = snapshots[i];
        if (sd_build_prop_ready(candidate) && !fstat(candidate, &prop) &&
            prop.st_dev == st.st_dev && prop.st_ino == st.st_ino) return candidate;
    }
    return -1;
}

static long sd_local_link(const struct seccomp_notif *req, const char *link, size_t len) {
    struct seccomp_notif_resp resp = {0};
    int err = sd_remote_link(-1, req, &resp, link, len);
    return err ? err : resp.val;
}

static long sd_repeat_syscall(int nr, const __u64 *a) {
    long rc = syscall(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
    return rc < 0 ? -errno : rc;
}

/* Only async-signal-safe helpers below. No remote supervisor, stdio,
 * environment lookup, allocation via libc, or lazy initialization. */
static int sd_check_local_special_path(const struct seccomp_data *call,
                                       const char *norm, size_t len,
                                       pid_t owner, pid_t tid) {
    int err = sd_guest_inline_path_deny_errno(norm, len, call, 1, owner, tid);
    if (err) return err;
    err = sd_sandbox_shared_no_special_async(norm, len);
    if (err) return err;
    const char *slash = (const char *)memrchr(norm, '/', len);
    if (slash && slash > norm) {
        char parent[PATH_MAX], base[PATH_MAX], full[PATH_MAX];
        size_t plen = (size_t)(slash - norm);
        size_t llen = len - plen - 1;
        if (plen < sizeof(parent)) {
            memcpy(parent, norm, plen);
            parent[plen] = '\0';
            int pfd = (int)syscall(SYS_openat, AT_FDCWD, parent, O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
            if (pfd >= 0) {
                char link[64];
                sd_proc_fd_path(link, pfd);
                ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, link, base, sizeof(base));
                close(pfd);
                if (n > 0 && (size_t)n < sizeof(base) && base[0] == '/') {
                    if ((size_t)n + 1 + llen >= sizeof(full)) return EACCES;
                    memcpy(full, base, (size_t)n);
                    full[n] = '/';
                    memcpy(full + n + 1, slash + 1, llen + 1);
                    size_t flen = (size_t)n + 1 + llen;
                    err = sd_guest_inline_path_deny_errno(full, flen, call, 1, owner, tid);
                    if (err) return err;
                    err = sd_sandbox_shared_no_special_async(full, flen);
                    if (err) return err;
                }
            }
        }
    }
    return 0;
}

static long sd_local_syscall(struct seccomp_notif *req) {
    const int nr = req->data.nr;
    __u64 *a = req->data.args;
    if (nr == SYS_uname)
        return sd_copy_response(-1, req, a[0], &g_cached_uts, sizeof(g_cached_uts));
    if (nr == SYS_fstat) {
        struct stat st = {0};
        if (syscall(nr, a[0], &st)) return -errno;
        if (S_ISREG(st.st_mode) && !st.st_nlink) {
            sd_ashmem_fixup_stat((int)a[0], &st);
            if (S_ISREG(st.st_mode) && sd_local_prop_fd((int)a[0]) >= 0)
                sd_prop_metadata(&st);
        }
        return sd_copy_response(-1, req, a[1], &st, sizeof(st));
    }
    if (nr == SYS_bind) {
        const size_t sun_off = offsetof(struct sockaddr_un, sun_path);
        size_t addrlen = (size_t)(uint32_t)a[2];
        if (!a[1] || addrlen <= sun_off) return sd_repeat_syscall(nr, a);
        size_t copy_len = addrlen < sizeof(struct sockaddr_un) ? addrlen : sizeof(struct sockaddr_un);
        struct sockaddr_un un = {0};
        if (sd_self_copy(SYS_process_vm_readv, (uintptr_t)a[1], &un, copy_len) != (ssize_t)copy_len)
            return -EFAULT;
        if (un.sun_family != AF_UNIX || un.sun_path[0] == '\0')
            return sd_repeat_syscall(nr, a);
        char raw_sun[sizeof(un.sun_path) + 1], norm_sun[PATH_MAX];
        size_t max_sun = copy_len - sun_off;
        const void *nul = memchr(un.sun_path, '\0', max_sun);
        size_t slen = nul ? (size_t)((const char *)nul - un.sun_path) : max_sun;
        memcpy(raw_sun, un.sun_path, slen);
        raw_sun[slen] = '\0';
        size_t nlen = sd_local_view_path(AT_FDCWD, raw_sun, norm_sun);
        if (!nlen) return -EACCES;
        pid_t owner = getpid(), tid = (pid_t)syscall(SYS_gettid);
        int berr = sd_check_local_special_path(&req->data, norm_sun, nlen, owner, tid);
        if (berr) return -berr;
        return sd_repeat_syscall(nr, a);
    }
    if (nr == SYS_mknodat
#ifdef SYS_mknod
        || nr == SYS_mknod
#endif
    ) {
        int mdirfd = AT_FDCWD;
        uintptr_t mpath_ptr = a[1];
#ifdef SYS_mknod
        if (nr == SYS_mknod) mpath_ptr = a[0];
        else mdirfd = (int)a[0];
#else
        mdirfd = (int)a[0];
#endif
        char mraw[PATH_MAX], mnorm[PATH_MAX];
        int merr = sd_self_string(mpath_ptr, mraw);
        if (merr) return -merr;
        size_t mlen = sd_local_view_path(mdirfd, mraw, mnorm);
        if (!mlen) return -EACCES;
        pid_t owner = getpid(), tid = (pid_t)syscall(SYS_gettid);
        merr = sd_check_local_special_path(&req->data, mnorm, mlen, owner, tid);
        if (merr) return -merr;
        return sd_repeat_syscall(nr, a);
    }
    if (nr == SYS_readlinkat && (int)a[3] <= 0) return -EINVAL;
    int storage = nr == SYS_statfs;
    char raw[PATH_MAX], norm[PATH_MAX];
    int err = sd_self_string(a[storage ? 0 : 1], raw);
    if (err) return -err;
    pid_t owner = getpid(), tid = (pid_t)syscall(SYS_gettid);
    if (storage) {
        const char *root = sd_storage_root(raw);
        if (root) {
            err = sd_guest_inline_path_deny_errno(root, strlen(root), &req->data, 0, owner, tid);
            if (err) return -err;
            a[0] = (uintptr_t)root;
            return sd_repeat_syscall(nr, a);
        }
    }
    size_t len = sd_local_view_path(storage ? AT_FDCWD : (int)a[0], raw, norm);
    int prop = -1;
    if (!len) {
        if (!*raw && ((nr == SYS_newfstatat && (a[3] & AT_EMPTY_PATH)) ||
                      (nr == SYS_statx && (a[2] & AT_EMPTY_PATH)))) {
            if (sd_ashmem_response(-1, req, &err)) return err;
            prop = sd_local_prop_fd((int)a[0]);
        }
        if (prop < 0) return sd_repeat_syscall(nr, a);
        norm[0] = 0;
    }
    int flags = nr == SYS_openat ? (int)a[2] : 0;
    int write = sd_flags_imply_write(flags);
    if (sd_is_hidden_halium_extra_build_prop(norm, len)) return -ENOENT;
    err = sd_guest_inline_path_deny_errno(norm, len, &req->data, write, owner, tid);
    if (err) return -err;
    if (storage) return sd_repeat_syscall(nr, a);
    if (sd_device_response(-1, req, norm, &err)) return err;
    if (nr == SYS_readlinkat) {
        if (sd_guest_exe_link(norm, owner, tid))
            return sd_local_link(req, SD_APP_PROCESS, sizeof(SD_APP_PROCESS) - 1);
        if (!strcmp(norm, "/etc/mtab"))
            return sd_local_link(req, "/proc/mounts", sizeof("/proc/mounts") - 1);
        if (!strncmp(norm, "/proc/", 6) && strstr(norm, "/fd/")) {
            ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, norm, raw, sizeof(raw));
            if (n < 0) return -errno;
            const char *clean = sd_sanitize_fd_readlink_target(raw, (size_t)n);
            return clean ? sd_local_link(req, clean, strlen(clean)) : sd_local_link(req, raw, (size_t)n);
        }
    }
    int index = sd_prop_index(norm);
    if (index >= 0) prop = index == SD_PROP_SYSTEM ? g_build_prop_fd : g_vendor_prop_fd;
    if (!sd_build_prop_ready(prop)) prop = -1;
    int framework = !((nr == SYS_faccessat || nr == SYS_faccessat2) && (a[2] & W_OK));
    const char *target = prop >= 0 ? norm : sd_inline_remap(norm, raw, write, framework);
    if (prop >= 0 || target != norm) {
        if (nr == SYS_openat) {
            if (prop < 0) {
                a[1] = (uintptr_t)target;
                return sd_repeat_syscall(nr, a);
            }
            int fd = sd_reopen_snapshot(prop, flags);
            return fd < 0 ? -errno : fd;
        }
        struct seccomp_notif_resp resp = {0};
        int rc = sd_emulate_path(-1, req, &resp, target, prop);
        return rc ? rc : resp.val;
    }
    if (nr == SYS_openat && !write && (!strncmp(norm, "/proc/", 6) || !strcmp(norm, "/etc/mtab"))) {
        const char *proc_path = !strcmp(norm, "/etc/mtab") ? "/proc/mounts" : norm;
        int fd = sd_open_local_proc_view(proc_path, flags);
        if (fd != SD_NOT_VIRTUAL) return fd < 0 ? -errno : fd;
    }
    return sd_repeat_syscall(nr, a);
}

static void sd_sigsys_dispatch(int sig, siginfo_t *info, void *ctx) {
    int saved = errno;
    if (!info || info->si_code != SYS_SECCOMP || info->si_errno != SD_SECCOMP_TRAP_DATA) {
        sd_chain_sigsys(sig, info, ctx);
    } else {
        ucontext_t *uc = ctx;
        struct seccomp_notif req = {0};
#if defined(__aarch64__)
        req.data.nr = (int)uc->uc_mcontext.regs[8];
        for (unsigned i = 0; i < 6; ++i) req.data.args[i] = uc->uc_mcontext.regs[i];
        uc->uc_mcontext.regs[0] = sd_local_syscall(&req);
#elif defined(__x86_64__)
        static const int args[] = {REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9};
        req.data.nr = (int)uc->uc_mcontext.gregs[REG_RAX];
        for (unsigned i = 0; i < 6; ++i) req.data.args[i] = uc->uc_mcontext.gregs[args[i]];
        uc->uc_mcontext.gregs[REG_RAX] = sd_local_syscall(&req);
#else
#error Unsupported SIGSYS ABI
#endif
    }
    errno = saved;
}

int sd_install_sigsys_inline_trap(const struct sock_fprog *program) {
    arena_page = getauxval(AT_PAGESZ);
    if (!arena_page || sd_guest_arena_active()) { errno = EINVAL; return -1; }
    void *probe = mmap((void *)SD_GUEST_EXEC_LO, arena_page, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (probe == MAP_FAILED) return -1;
    munmap(probe, arena_page);
    if ((uintptr_t)probe != SD_GUEST_EXEC_LO) { errno = ENOMEM; return -1; }
    sd_prepare_local_proc_view();
    sigset_t set, previous;
    sigemptyset(&set);
    sigaddset(&set, SIGSYS);
    if (sigprocmask(SIG_UNBLOCK, &set, &previous)) return -1;
    if (sd_set_sigsys_dispatcher(sd_sigsys_dispatch)) {
        sigprocmask(SIG_SETMASK, &previous, NULL);
        return -1;
    }
    long rc = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, program);
    if (rc) {
        int saved = rc > 0 ? EBUSY : errno;
        sd_set_sigsys_dispatcher(NULL);
        sigprocmask(SIG_SETMASK, &previous, NULL);
        errno = saved;
        return -1;
    }
    atomic_store_explicit(&arena_next, SD_GUEST_EXEC_LO, memory_order_release);
    return 0;
}

static void sd_seccomp_supervisor_loop_impl(pid_t target_pid, int fixed_nfd, int in_process) {
    for (;;) {
        int nfd = in_process ? atomic_load_explicit(&g_notif_fd, memory_order_acquire) : fixed_nfd;
        if (nfd < 0) break;
        struct seccomp_notif req = {0};
        if (ioctl(nfd, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
            if (errno == EINTR || errno == ENOENT) continue;
            fprintf(stderr, "SDSECCOMP_INLINE=recv_failed|errno=%d\n", errno);
            break;
        }
        if (!sd_notif_valid(nfd, req.id)) {
            if (errno == ENOENT) continue;
            fprintf(stderr, "SDSECCOMP_INLINE=validate_failed|errno=%d\n", errno);
            break;
        }
        struct seccomp_notif_resp resp = { .id = req.id };
        int fd = sd_handle_notification(nfd, target_pid, &req, &resp);
        int rc = fd >= 0 ? sd_complete_open(nfd, &resp, fd, (int)req.data.args[2])
                         : sd_notif_send(nfd, &resp);
        if (rc < 0) break;
    }
}

static void *sd_seccomp_supervisor_thread_entry(void *arg) {
    (void)arg;
    sd_seccomp_supervisor_loop_impl(getpid(), -1, 1);
    int fd = atomic_exchange_explicit(&g_notif_fd, -1, memory_order_acq_rel);
    if (fd >= 0) close(fd);
    return NULL;
}

int sd_start_seccomp_inline_supervisor(int notif_fd) {
    if (notif_fd < 0) return -1;
    (void)fcntl(notif_fd, F_SETFD, FD_CLOEXEC);
    pthread_once(&g_atfork_once, sd_seccomp_register_atfork);
    atomic_store_explicit(&g_notif_fd, notif_fd, memory_order_release);

    pthread_attr_t attr;
    pthread_t thr;
    int rc = -1;
    if (pthread_attr_init(&attr) == 0) {
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_setstacksize(&attr, 256U * 1024U);
        rc = pthread_create(&thr, &attr, sd_seccomp_supervisor_thread_entry, NULL);
        pthread_attr_destroy(&attr);
    } else {
        rc = pthread_create(&thr, NULL, sd_seccomp_supervisor_thread_entry, NULL);
        if (rc == 0) pthread_detach(thr);
    }
    if (rc != 0) {
        atomic_store_explicit(&g_notif_fd, -1, memory_order_release);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Out-of-process SECCOMP_RET_USER_NOTIF supervisor:
 * Spawned BEFORE seccomp filter installation via posix_spawn (async-signal
 * safe even with D-Bus threads active) so crash/ANR dumpers that ptrace-stop
 * every thread in /proc/<app_pid>/task/... (e.g. libnpth_dumper.so, Crashpad,
 * Breakpad, Bugly) can NEVER freeze the supervisor and cause AB-BA deadlock.
 * --------------------------------------------------------------------------- */

int sd_spawn_seccomp_inline_supervisor(const char *host_exe,
                                       const char *package_name,
                                       const char *app_data_dir,
                                       int *sock_out,
                                       pid_t *pid_out) {
    if (sock_out) *sock_out = -1;
    if (pid_out) *pid_out = -1;
    if (!host_exe || !host_exe[0] || !sock_out || !pid_out) return -1;
    if (access(host_exe, X_OK) != 0) return -1;

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        return -1;
    }
    if (fcntl(sv[1], F_SETFD, 0) != 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }

    size_t env_count = 0;
    if (environ) {
        while (environ[env_count]) env_count++;
    }
    char **clean_env = (char **)malloc((env_count + 1) * sizeof(char *));
    if (!clean_env) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    size_t out_env = 0;
    for (size_t i = 0; i < env_count; ++i) {
        if (strncmp(environ[i], "LD_PRELOAD=", 11) == 0) continue;
        clean_env[out_env++] = environ[i];
    }
    clean_env[out_env] = NULL;

    char pid_str[32], fd_str[32];
    snprintf(pid_str, sizeof(pid_str), "%d", (int)getpid());
    snprintf(fd_str, sizeof(fd_str), "%d", sv[1]);
    char *argv[7];
    argv[0] = (char *)host_exe;
    argv[1] = (char *)"--seccomp-supervisor";
    argv[2] = pid_str;
    argv[3] = fd_str;
    argv[4] = (char *)(package_name ? package_name : "");
    argv[5] = (char *)(app_data_dir ? app_data_dir : "");
    argv[6] = NULL;

    pid_t sup_pid = -1;
    int rc = posix_spawn(&sup_pid, host_exe, NULL, NULL, argv, clean_env);
    free(clean_env);
    close(sv[1]);
    if (rc != 0 || sup_pid <= 0) {
        close(sv[0]);
        return -1;
    }
    /* Grant the child supervisor explicit process_vm_readv/writev access on
     * YAMA ptrace_scope=1 kernels (harmlessly ignored when YAMA is absent). */
    (void)prctl(PR_SET_PTRACER, (unsigned long)sup_pid, 0, 0, 0);
    *sock_out = sv[0];
    *pid_out = sup_pid;
    return 0;
}

int sd_handoff_seccomp_inline_supervisor(int sock_fd, pid_t sup_pid, int notif_fd) {
    if (sock_fd < 0 || sup_pid <= 0) {
        if (sock_fd >= 0) close(sock_fd);
        return -1;
    }
    if (notif_fd < 0) {
        close(sock_fd);
        int st = 0;
        while (waitpid(sup_pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }

    char tag = 'N';
    struct iovec iov = { &tag, 1 };
    union {
        char buf[CMSG_SPACE(3 * sizeof(int))];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    /* The parent has the live Bionic properties. The exec'ed supervisor
     * must use exactly the same immutable snapshot, even without LD_PRELOAD. */
    int fds[] = { notif_fd, g_build_prop_fd, g_vendor_prop_fd };
    size_t fd_count = g_build_prop_fd < 0 ? 1 : (g_vendor_prop_fd >= 0 ? 3 : 2);
    size_t bytes = fd_count * sizeof(int);
    msg.msg_controllen = CMSG_SPACE(bytes);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(bytes);
    memcpy(CMSG_DATA(cmsg), fds, bytes);

    ssize_t sn = -1;
    do {
        sn = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
    } while (sn < 0 && errno == EINTR);

    int ok = 0;
    if (sn == 1) {
        struct timeval tv = { 5, 0 };
        (void)setsockopt(sock_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char ack = 0;
        ssize_t rn = -1;
        do {
            rn = recv(sock_fd, &ack, 1, 0);
        } while (rn < 0 && errno == EINTR);
        if (rn == 1 && ack == 'K') {
            ok = 1;
        }
    }
    close(sock_fd);
    if (ok) {
        /* Parent drops its copy of notif_fd so the kernel tears down the
         * listener immediately when the app process tree exits. */
        close(notif_fd);
        return 0;
    }
    (void)kill(sup_pid, SIGKILL);
    int st = 0;
    while (waitpid(sup_pid, &st, 0) < 0 && errno == EINTR) {}
    return -1;
}

static void sd_close_extra_fds_except(int keep_fd) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return;
    int dfd = dirfd(d);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char *end = NULL;
        long fd = strtol(ent->d_name, &end, 10);
        if (!end || *end != '\0' || fd <= 2 || fd == dfd || fd == keep_fd ||
            fd == g_build_prop_fd || fd == g_vendor_prop_fd) continue;
        close((int)fd);
    }
    closedir(d);
}

int sd_run_seccomp_supervisor_process(pid_t target_pid,
                                      int sock_fd,
                                      const char *package_name,
                                      const char *app_data_dir) {
    (void)prctl(PR_SET_NAME, "sd-seccomp-sup", 0, 0, 0);
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    if (target_pid <= 0 || sock_fd < 0 || getppid() != target_pid) {
        if (sock_fd >= 0) close(sock_fd);
        return 0;
    }
    signal(SIGPIPE, SIG_IGN);
    sd_path_sandbox_configure(package_name, app_data_dir);
    sd_init_supervisor_cached_state(NULL);

    char tag = 0;
    struct iovec iov = { &tag, 1 };
    union {
        char buf[CMSG_SPACE(3 * sizeof(int))];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = u.buf;
    msg.msg_controllen = sizeof(u.buf);

    ssize_t rn = -1;
    do {
        rn = recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
    } while (rn < 0 && errno == EINTR);

    int notif_fd = -1;
    if (rn == 1 && tag == 'N' && !(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC))) {
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                (cmsg->cmsg_len == CMSG_LEN(sizeof(int)) ||
                 cmsg->cmsg_len == CMSG_LEN(2 * sizeof(int)) ||
                 cmsg->cmsg_len == CMSG_LEN(3 * sizeof(int)))) {
                int fds[3] = {-1, -1, -1};
                size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                memcpy(fds, CMSG_DATA(cmsg), count * sizeof(int));
                notif_fd = fds[0];
                if (count > 1) g_build_prop_fd = fds[1];
                if (count > 2) g_vendor_prop_fd = fds[2];
                break;
            }
        }
    }
    if (notif_fd < 0) {
        close(sock_fd);
        return 0;
    }
    (void)fcntl(notif_fd, F_SETFD, FD_CLOEXEC);
    char ack = 'K';
    ssize_t wn;
    do {
        wn = send(sock_fd, &ack, 1, MSG_NOSIGNAL);
    } while (wn < 0 && errno == EINTR);
    close(sock_fd);
    if (wn == 1) {
        sd_close_extra_fds_except(notif_fd);
        sd_seccomp_supervisor_loop_impl(target_pid, notif_fd, 0);
    }
    if (g_build_prop_fd >= 0) close(g_build_prop_fd);
    if (g_vendor_prop_fd >= 0) close(g_vendor_prop_fd);
    close(notif_fd);
    return 0;
}
