// Synthetic load group and process-local host fixtures. No device or mount privileges.
#include "../../host/app-filesystem-policy.hpp"
#include "../runtime-child-policy.h"
#include "guest-syscalls.hpp"
#include <algorithm>
#include <cassert>
#include <climits>
#include <ctime>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <ucontext.h>

extern "C" {
int sd_prepare_seccomp_inline_trap(SdSeccompAllowRange *, size_t, int *);
int sd_start_seccomp_inline_supervisor(int);
int sd_install_sigsys_inline_trap(const sock_fprog *);
int sd_guest_arena_active();
struct GuestAction {
    int flags;
    void (*action)(int, siginfo_t *, void *);
    uint64_t mask;
    void (*restorer)();
};
int bionic_sigaction(int, const GuestAction *, GuestAction *);
int bionic_sigaction64(int, const GuestAction *, GuestAction *);
int bionic_sigprocmask(int, const uint64_t *, uint64_t *);
int bionic_pthread_sigmask(int, const uint64_t *, uint64_t *);
int sd_spawn_seccomp_inline_supervisor(const char *, const char *, const char *, int *, pid_t *);
int sd_handoff_seccomp_inline_supervisor(int, pid_t, int);
int sd_run_seccomp_supervisor_process(pid_t, int, const char *, const char *);
int sd_prepare_runtime_build_prop();
int sd_build_prop_ready(int);
int sd_maybe_filter_proc_mounts_openat(int, const char *, int, int);
int sd_proc_mounts_line_is_host_private(const char *, size_t);
const char *sd_sanitize_fd_readlink_target(const char *, size_t);
void sd_path_sandbox_configure(const char *, const char *);
int sd_enable_java_path_view();
int sd_java_path_view_active();
void sd_sanitize_utsname(struct utsname *);
size_t sd_resolve_view_path(pid_t, int, const char *, char *, size_t);
int bionic_statfs(const char *, struct statfs *);
int bionic_statfs64(const char *, struct statfs *);
int bionic_statvfs(const char *, struct statvfs *);
int bionic_statvfs64(const char *, struct statvfs *);
int sd_path_sandbox_check(const char *, int);
int bionic_uname(struct utsname *);
int bionic_execve(const char *, char *const[], char *const[]);
int bionic_openat(int, const char *, int, ...);
int bionic_mkdir(const char *, mode_t);
int bionic_mkdirat(int, const char *, mode_t);
int bionic_rename(const char *, const char *);
int bionic_renameat(int, const char *, int, const char *);
int bionic_unlink(const char *);
int bionic_unlinkat(int, const char *, int);
int bionic_rmdir(const char *);
int bionic_symlink(const char *, const char *);
int bionic_symlinkat(const char *, int, const char *);
FILE *bionic_fopen(char *, const char *);
int bionic_fstat(int, struct stat *);
int bionic_stat(const char *, void *);
int bionic_lstat(const char *, void *);
int bionic_fstatat(int, const char *, void *, int);
int bionic_faccessat(int, const char *, int, int);
ssize_t bionic_readlinkat(int, const char *, char *, size_t);
}

static constexpr char prop[] = "/system/build.prop";
static constexpr char cpu[] = "processor\t: 0\n\nprocessor\t: 1";
static constexpr char model[] = "ro.product.model=synthetic-runtime";
static constexpr char system_exe[] = "/android/system/bin/fixture-tool";
static constexpr char alias_lib[] = "/system/lib64/libalias.so";
static constexpr char battery[] = "/sys/class/power_supply/battery/temp";
static bool existing_hardware;
static bool clean_kernel;

// Only redirect the host probes inside this test executable (and its supervisor).
extern "C" int uname(struct utsname *u) noexcept {
    *u = {};
    strcpy(u->sysname, "Linux");
    strcpy(u->release, clean_kernel ? "4.9.124" : getenv("TEST_KERNEL"));
    strcpy(u->version, clean_kernel ? "#4 SMP PREEMPT" :
           (strchr(u->release, '-') ? "#17-postmarketOS SMP PREEMPT test" : "#17 SMP PREEMPT test"));
    strcpy(u->nodename, "fixture-node");
    return 0;
}

extern "C" FILE *fopen(const char *path, const char *mode) {
    static auto real_open = reinterpret_cast<decltype(&fopen)>(dlsym(RTLD_NEXT, "fopen"));
    const char *data = nullptr;
    if (!strcmp(path, "/proc/cpuinfo"))
        data = existing_hardware ? "processor: 0\nHardware  : existing\n" : cpu;
    if (!strcmp(path, "/sys/devices/soc0/machine"))
        data = "  Sample based on Test\tMachine  \nignored\n";
    if (data) return fmemopen(const_cast<char *>(data), strlen(data), "r");
    return real_open(path, mode);
}

extern "C" int access(const char *path, int mode) noexcept {
    if (!strcmp(path, "/usr/libexec/droid-hybris") || !strcmp(path, "/apex")) return 0;
    return syscall(SYS_faccessat, AT_FDCWD, path, mode);
}

// Supply a sysfs destination without mounting anything on the build host.
extern "C" const char *sd_remap_battery_sysfs_path(const char *path, char *buf, size_t size) {
    if (strcmp(path, battery)) return path;
    int n = snprintf(buf, size, "%s/temp", getenv("ANDROID_ROOT"));
    assert(n > 0 && (size_t)n < size);
    return buf;
}

extern "C" int stat(const char *path, struct stat *out) noexcept {
    if (!strcmp(path, system_exe)) path = "host-tool";
    return syscall(SYS_newfstatat, AT_FDCWD, !strcmp(path, "/system") ? "/" : path, out, 0);
}

// The two execs use different names for the same synthetic ELF. Give the
// supervisor a system path for one of them, preserving its actual inode.
extern "C" ssize_t readlink(const char *path, char *out, size_t cap) noexcept {
    ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, path, out, cap);
    constexpr char suffix[] = "/host-tool";
    if (n >= (ssize_t)sizeof(suffix) && !strncmp(path, "/proc/", 6) && strstr(path, "/exe") &&
        !memcmp(out + n - (sizeof(suffix) - 1), suffix, sizeof(suffix) - 1)) {
        n = std::min(cap, sizeof(system_exe) - 1);
        memcpy(out, system_exe, n);
    }
    return n;
}

static std::string contents(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        assert(n >= 0);
        if (!n) return out;
        out.append(buf, n);
    }
}

static void check_mount_tables() {
    for (bool info : {false, true}) {
        const char *path = info ? "/proc/self/mountinfo" : "/proc/self/mounts";
        std::string keep = info
                ? "9 1 0:1 / /proc rw shared:2 - proc proc rw\n"
                  "10 1 0:2 /proc/version /procfs ro - ext4 disk ro\n"
                : "proc /proc proc rw 0 0\n/proc/version /procfs ext4 ro 0 0\n";
        std::string table = keep;
        for (auto name : {"sys/kernel/osrelease", "sys/kernel/version", "sys/kernel/hostname",
                          "version", "cpuinfo", "other/leaf"}) {
            std::string dst = std::string("/proc/") + name;
            auto line = info ? "11 9 0:3 /file " + dst + " ro - tmpfs tmpfs ro\n"
                             : "tmpfs " + dst + " tmpfs ro 0 0\n";
            assert(sd_proc_mounts_line_is_host_private(line.data(), line.size()));
            table += line;
        }
        table += info ? "12 9 0:4 / /proc/over rw - overlay overlay rw\n"
                        "13 9 0:5 /alias /proc/bound ro - ext4 disk ro\n"
                      : "overlay /proc/over overlay rw 0 0\ndisk /proc/bound ext4 ro 0 0\n";
        int fd = memfd_create("mount-table", MFD_CLOEXEC);
        assert(fd >= 0 && write(fd, table.data(), table.size()) == (ssize_t)table.size());
        assert(lseek(fd, 0, SEEK_SET) == 0);
        int view = sd_maybe_filter_proc_mounts_openat(AT_FDCWD, path, O_RDONLY, fd);
        assert(view >= 0);
        auto result = contents(view);
        close(view);
        assert(result.size() >= keep.size() && result.substr(result.size() - keep.size()) == keep);
        assert(result.substr(0, result.size() - keep.size()).find(" /proc/") == std::string::npos);
        assert(result.find(info ? " /system ro," : " /system ext4 ro,") != std::string::npos);
        for (auto entry : {std::pair{"/vendor", " /vendor "}, {"/storage/emulated/0", " /storage/emulated "}})
            assert((result.find(entry.second) != std::string::npos) == !access(entry.first, F_OK));
    }
    /* /etc/mtab must also pass through /proc/mounts filtering */
    std::string mtab_raw = "proc /proc proc rw 0 0\n"
                           "/dev/mapper/sailfish-root / ext4 rw 0 0\n"
                           "tmpfs /proc/version tmpfs ro 0 0\n";
    int mfd = memfd_create("mtab-table", MFD_CLOEXEC);
    assert(mfd >= 0 && write(mfd, mtab_raw.data(), mtab_raw.size()) == (ssize_t)mtab_raw.size());
    assert(lseek(mfd, 0, SEEK_SET) == 0);
    int mview = sd_maybe_filter_proc_mounts_openat(AT_FDCWD, "/etc/mtab", O_RDONLY, mfd);
    assert(mview >= 0);
    auto mres = contents(mview);
    close(mview);
    assert(mres.find("sailfish-root") == std::string::npos);
    assert(mres.find("/proc/version") == std::string::npos);
    assert(mres.find("/system ext4 ro,") != std::string::npos);
}

static void check_binder_targets() {
    for (auto name : {"binder", "hwbinder", "vndbinder"}) {
        std::string raw = std::string("/run/fixture/mount/binderfs/") + name + "extra";
        auto clean = sd_sanitize_fd_readlink_target(raw.data(), raw.size() - strlen("extra"));
        assert(clean && std::string(clean) == std::string("/dev/") + name);
        assert(!sd_sanitize_fd_readlink_target(raw.data(), raw.size()));
        raw = std::string("/home/art/runtime/binder/") + name;
        clean = sd_sanitize_fd_readlink_target(raw.data(), raw.size());
        assert(clean && std::string(clean) == std::string("/dev/") + name);
    }
    for (auto hidden : {"/home/art/data/logs/native-app.log",
                        "/opt/saildroid/releases/0.4.4/etc/linker-config",
                        "/home/art/runtime/linker-config"}) {
        auto clean = sd_sanitize_fd_readlink_target(hidden, strlen(hidden));
        assert(clean && std::string(clean) == "/dev/null");
    }
    for (auto path : {"/binderfs/binder-control", "/binderfs/sub/binder", "/dev/hwbinder",
                      "/tmp/notbinderfs/binder", "/binderfs/features/oneway_spam_detection"})
        assert(!sd_sanitize_fd_readlink_target(path, strlen(path)));
}

static void check_binder_fds() {
    assert(!mkdir("binderfs", 0700) || errno == EEXIST);
    for (auto name : {"binder", "hwbinder", "vndbinder"}) {
        auto path = std::string("binderfs/") + name;
        int fd = open(path.c_str(), O_CREAT | O_RDONLY | O_CLOEXEC, 0600);
        assert(fd >= 0);
        auto link = std::string("/proc/self/fd/") + std::to_string(fd);
        for (bool raw : {false, true}) {
            char target[PATH_MAX];
            for (auto size : {size_t(3), sizeof(target)}) {
                auto n = raw ? direct(SYS_readlinkat, AT_FDCWD, (long)link.c_str(), (long)target, size)
                             : bionic_readlinkat(AT_FDCWD, link.c_str(), target, size);
                auto expected = std::string("/dev/") + name;
                assert(n > 0 && std::string(target, n) == expected.substr(0, size));
            }
        }
        close(fd);
    }
}

static std::string snapshot(bool raw, const char *path, int flags, struct stat *st = nullptr,
                            int dirfd = AT_FDCWD, const char *leaf = nullptr) {
    auto p = leaf ? leaf : path;
    int fd = raw ? direct(SYS_openat, dirfd, (long)p, flags) : bionic_openat(dirfd, p, flags);
    if (fd < 0) perror(path);
    assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
    assert(bool(fcntl(fd, F_GETFD) & FD_CLOEXEC) == bool(flags & O_CLOEXEC));
    assert(write(fd, "x", 1) == -1 && errno == EBADF);
    char link[64], buf[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    auto target = [&](size_t cap) {
        return raw ? direct(SYS_readlinkat, AT_FDCWD, (long)link, (long)buf, cap)
                   : bionic_readlinkat(AT_FDCWD, link, buf, cap);
    };
    assert(target(0) == -1 && errno == EINVAL);
    assert(target(3) == 3 && !memcmp(buf, path, 3));
    auto n = target(sizeof(buf));
    assert(n > 0 && std::string(buf, n) == path);
    auto out = contents(fd);
    struct stat sb{};
    assert(bionic_fstat(fd, &sb) == 0 && sb.st_size == (off_t)out.size());
    if (st) *st = sb;
    close(fd);
    return out;
}

// Without a mount namespace, all mutations must reach the same backing
// inode as open/stat. Neither rename operand may escape the current package.
static void check_data_fallback() {
    std::string pkg = std::string(getenv("ANDROID_ROOT")) + "/fixture";
    auto data = pkg + "/data", de = pkg + "/device-protected";
    assert(!mkdir(pkg.c_str(), 0700) && !mkdir(data.c_str(), 0700) && !mkdir(de.c_str(), 0700));
    sd_path_sandbox_configure("fixture", data.c_str());
    const char *files = "/data/user/0/fixture/files";
    const char *dir = "/data/data/fixture/files/temp";
    const char *moved = "/data/user/0/fixture/files/moved";
    const char *other = "/data/user/0/fixture.other/files";
    assert(!bionic_mkdir(files, 0700) && !bionic_mkdirat(AT_FDCWD, dir, 0700));
    assert(!access((data + "/files/temp").c_str(), F_OK));
    assert(bionic_rename(dir, other) == -1 && errno == EACCES);
    assert(bionic_renameat(AT_FDCWD, other, AT_FDCWD, dir) == -1 && errno == EACCES);
    assert(!bionic_rename(dir, moved));
    assert(!bionic_renameat(AT_FDCWD, moved, AT_FDCWD, dir));
    const char *alias = "/data/data/fixture/files/link";
    assert(!bionic_symlink("temp", alias));
    struct stat st{};
    assert(!bionic_stat(alias, &st) && S_ISDIR(st.st_mode));
    assert(!bionic_unlink(alias));
    assert(!bionic_symlinkat(dir, AT_FDCWD, alias));
    char buf[128];
    auto n = bionic_readlinkat(AT_FDCWD, alias, buf, sizeof(buf));
    assert(n > 0 && std::string(buf, n) == dir);
    assert(!bionic_unlinkat(AT_FDCWD, alias, 0));
    assert(!bionic_unlinkat(AT_FDCWD, dir, AT_REMOVEDIR) && !bionic_rmdir(files));
    const char *protected_dir = "/data/user_de/0/fixture/files";
    assert(!bionic_mkdirat(AT_FDCWD, protected_dir, 0700));
    assert(!access((de + "/files").c_str(), F_OK) && access((data + "/files").c_str(), F_OK));
    assert(!bionic_rmdir(protected_dir));
    assert(!rmdir(de.c_str()) && !rmdir(data.c_str()) && !rmdir(pkg.c_str()));
    puts("ANDROID_DATA_FALLBACK=PASS|aliases=3|rename=ok|unlink=ok|symlink=ok");
}

static void check_storage() {
    assert(!sd_path_sandbox_check("/data/data", 0));
    assert(!sd_path_sandbox_check("/data/user/0", 0));
    assert(!sd_path_sandbox_check("/data", 1));
    for (auto root : {"/data", "/data/data", "/data/user", "/data/user/0", "/data/app",
                      "/data/media", "/data/media/0", "/data/data/fixture", "/data/user/0/fixture",
                      "/sdcard", "/storage/emulated",
                      "/storage/emulated/0", "/", "/system", "/proc"}) {
        const char *actual = root;
        if (!strncmp(root, "/data", 5)) actual = getenv("ANDROID_ROOT");
        if (!strncmp(root, "/sdcard", 7) || !strncmp(root, "/storage/", 9))
            actual = getenv("EXTERNAL_STORAGE");
        struct statfs ref{};
        int rc = statfs(actual, &ref);
        int error = errno;
        for (auto suffix : {"", "/"}) {
            auto path = std::string(root) + suffix;
            auto check = [&](int result, const auto &fs) {
                assert(result == rc);
                if (rc) assert(errno == error);
                else assert(static_cast<long>(fs.f_bsize) == ref.f_bsize && fs.f_blocks == ref.f_blocks);
            };
            struct statfs fs{};
            struct statvfs vfs{};
            for (auto fn : {bionic_statfs, bionic_statfs64}) check(fn(path.c_str(), &fs), fs);
            for (auto fn : {bionic_statvfs, bionic_statvfs64}) check(fn(path.c_str(), &vfs), vfs);
            for (bool raw : {false, true}) {
                fs = {};
                check(call(raw, SYS_statfs, (long)path.c_str(), (long)&fs, 0), fs);
            }
        }
    }
    struct statfs fs{};
    struct statfs data{};
    assert(!bionic_statfs(getenv("ANDROID_ROOT"), &data) && !bionic_statfs("/data", &fs));
    assert(data.f_blocks == fs.f_blocks && data.f_bsize == fs.f_bsize);
    for (auto path : {"/proc/cmdline", "/data/data/other", "/data/user/0/other", "/data/system"}) {
        assert(bionic_statfs(path, &fs) < 0 && errno == EACCES);
        assert(direct(SYS_statfs, (long)path, (long)&fs) < 0 && (errno == EACCES || errno == ENOENT));
    }
    assert(direct(SYS_statfs, (long)"/data", 0) < 0 && errno == EFAULT);
    assert(bionic_statfs("/data/user/00", &fs) == -1);
    assert(!sd_path_sandbox_check("/data/data", 0));
}

static void check_status(bool raw, bool normalized) {
    auto pid = std::to_string(getpid());
    auto tid = std::to_string(syscall(SYS_gettid));
    for (auto path : {std::string("/proc/self/status"), "/proc/" + pid + "/status",
                      "/proc/" + pid + "/task/" + tid + "/status", "/proc/self/task/" + tid + "/status"}) {
        int ref = open(path.c_str(), O_RDONLY);
        int fd = call(raw, SYS_openat, AT_FDCWD, (long)path.c_str(), O_RDONLY);
        assert(ref >= 0 && fd >= 0);
        auto actual = contents(fd), original = contents(ref);
        close(fd);
        close(ref);
        for (auto key : {"Tgid:", "Pid:", "TracerPid:", "NoNewPrivs:", "Seccomp:"}) {
            auto start = original.find(std::string("\n") + key);
            assert(start != std::string::npos);
            auto field = original.substr(start, original.find('\n', start + 1) - start + 1);
            assert(actual.find(field) != std::string::npos);
        }
        auto field = "\nSeccomp_filters:";
        assert((actual.find(field) != std::string::npos) ==
               (!normalized && original.find(field) != std::string::npos));
    }
}

static void check_prop_metadata(bool raw, const char *path) {
    auto check = [](const struct stat &st) {
        assert(st.st_uid == 0 && st.st_gid == 0 && st.st_mode == (S_IFREG | 0644));
    };
    struct stat st{};
    assert(!bionic_stat(path, &st)); check(st);
    assert(!bionic_lstat(path, &st)); check(st);
    assert(!call(raw, SYS_newfstatat, AT_FDCWD, (long)path, (long)&st, 0)); check(st);
    int fd = call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY);
    assert(fd >= 0 && !bionic_fstat(fd, &st)); check(st);
    assert(!call(raw, SYS_fstat, fd, (long)&st, 0)); check(st);
    assert(!call(raw, SYS_newfstatat, fd, (long)"", (long)&st, AT_EMPTY_PATH)); check(st);
    struct statx sx{};
    assert(!call(raw, SYS_statx, fd, (long)"", AT_EMPTY_PATH, STATX_BASIC_STATS, (long)&sx));
    assert(!sx.stx_uid && !sx.stx_gid && sx.stx_mode == (S_IFREG | 0644));
    close(fd);
}

static void check_shell() {
    auto child = fork();
    assert(child >= 0);
    if (!child) {
        char sh[] = "sh", flag[] = "-c";
        char script[] = "test x$CHECK = xok && test -z \"$ENV$BASH_ENV$SSH_CONNECTION$SSH_CLIENT$SSH_TTY$CDPATH\"";
        char *argv[] = {sh, flag, script, nullptr};
        char check[] = "CHECK=ok", env[] = "ENV=/missing", bash[] = "BASH_ENV=/missing",
             ssh[] = "SSH_CONNECTION=session", client[] = "SSH_CLIENT=remote",
             tty[] = "SSH_TTY=pty", cd[] = "CDPATH=/host";
        char *envp[] = {check, env, bash, ssh, client, tty, cd, nullptr};
        bionic_execve("/system/bin/sh", argv, envp);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void check_views(bool raw) {
    check_status(raw, true);
    check_prop_metadata(raw, prop);
    check_prop_metadata(raw, "/vendor/build.prop");
    auto vendor = snapshot(raw, "/vendor/build.prop", O_RDONLY);
    assert(snapshot(raw, "/vendor/build.prop", O_RDONLY, nullptr, AT_FDCWD,
                    "/system/vendor/build.prop") == vendor);
    assert(vendor.find("ro.vendor.build.version.sdk=28\n") != std::string::npos);
    assert(vendor.find("ro.vendor.build.version.release=9\n") != std::string::npos);
    assert(vendor.find("ro.vendor.build.tags=release-keys\n") != std::string::npos);
    struct utsname u{};
    assert((raw ? direct(SYS_uname, (long)&u) : bionic_uname(&u)) == 0);
    struct utsname via_syscall{};
    assert(call(raw, SYS_uname, (long)&via_syscall, 0, 0) == 0);
    assert(!memcmp(&via_syscall, &u, sizeof(u)));
    assert(!strcmp(u.release, "4.14.180") && !strcmp(u.nodename, "localhost"));
    assert(!strcmp(u.version, "#1 SMP PREEMPT Thu Aug 1 00:00:00 UTC 2019"));
    int dirfd = open("/proc/sys/kernel", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dirfd >= 0);
    for (const auto &item : {std::pair{"osrelease", u.release}, {"version", u.version},
                              {"hostname", u.nodename}}) {
        std::string path = std::string("/proc/sys/kernel/") + item.first;
        assert(snapshot(raw, path.c_str(), O_RDONLY) == std::string(item.second) + "\n");
        assert(snapshot(raw, path.c_str(), O_CLOEXEC, nullptr, dirfd, item.first) ==
               std::string(item.second) + "\n");
    }
    close(dirfd);
    assert(snapshot(raw, "/proc/version", O_CLOEXEC) ==
           std::string("Linux version ") + u.release + " (android-build@abfarm-0001) (Android (4691093 based on r316199) clang version 6.0.2) " + u.version + "\n");
    assert(snapshot(raw, "/proc/cpuinfo", 0) == std::string(cpu) + "\nHardware\t: Test Machine\n");

    struct stat opened{}, st{};
    auto text = snapshot(raw, prop, O_CLOEXEC, &opened);
    assert(text.find("ro.build.user=android-build\n") != std::string::npos);
    assert(text.find("ro.build.host=abfarm-0001\n") != std::string::npos);
    assert(text.find(model) != std::string::npos && text.find("template") == std::string::npos);
    assert(snapshot(!raw, prop, 0, &st) == text && st.st_ino == opened.st_ino);
    auto matches = [&] {
        return st.st_size == opened.st_size && st.st_ino == opened.st_ino &&
               st.st_dev == opened.st_dev && st.st_mode == opened.st_mode;
    };
    assert(bionic_stat(prop, &st) == 0 && matches());
    assert(bionic_lstat(prop, &st) == 0 && matches());
    assert(bionic_fstatat(AT_FDCWD, prop, &st, AT_SYMLINK_NOFOLLOW) == 0 && matches());
    auto query = [&](long nr, long c, long d = 0, long e = 0) {
        return call(raw, nr, AT_FDCWD, (long)prop, c, d, e);
    };
    assert(query(SYS_newfstatat, (long)&st, AT_SYMLINK_NOFOLLOW) == 0 && matches());
    assert(query(SYS_newfstatat, (long)&st, -1) == -1 && errno == EINVAL);
    assert(query(SYS_newfstatat, 0) == -1 && errno == EFAULT);
    struct statx sx{};
    assert(query(SYS_statx, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, (long)&sx) == 0);
    assert(sx.stx_size == text.size() && sx.stx_ino == opened.st_ino);
    assert(query(SYS_statx, -1, STATX_SIZE, (long)&sx) == -1 && errno == EINVAL);
    assert(query(SYS_faccessat, R_OK) == 0);
    assert(query(SYS_faccessat2, R_OK, AT_SYMLINK_NOFOLLOW | AT_EACCESS) == 0);
    assert(query(SYS_faccessat2, F_OK, -1) == -1 && errno == EINVAL);
    assert(query(SYS_faccessat2, 8) == -1 && errno == EINVAL);
    assert(query(SYS_faccessat2, W_OK) == -1 && errno == EACCES);
    assert(bionic_faccessat(AT_FDCWD, prop, X_OK, 0) == -1 && errno == EACCES);
    assert(query(SYS_openat, O_DIRECTORY) == -1 && errno == ENOTDIR);
    assert(query(SYS_openat, O_RDWR) == -1 && errno == EACCES);
    int fd = query(SYS_openat, O_NONBLOCK);
    assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) && contents(fd) == text);
    assert(call(raw, SYS_newfstatat, fd, (long)"", (long)&st, AT_EMPTY_PATH) == 0 && matches());
    close(fd);
    for (int flags : {O_NONBLOCK, O_NONBLOCK | O_CLOEXEC}) {
        fd = call(raw, SYS_openat, AT_FDCWD, (long)battery, flags);
        assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
        assert(bool(fcntl(fd, F_GETFD) & FD_CLOEXEC) == bool(flags & O_CLOEXEC));
        assert(contents(fd) == "240\n");
        close(fd);
    }

    const char *alias = alias_lib;
    assert(call(raw, SYS_newfstatat, AT_FDCWD, (long)alias, (long)&st, AT_SYMLINK_NOFOLLOW) == 0);
    assert(S_ISLNK(st.st_mode));
    assert(call(raw, SYS_statx, AT_FDCWD, (long)alias, AT_SYMLINK_NOFOLLOW,
                STATX_TYPE, (long)&sx) == 0 && S_ISLNK(sx.stx_mode));
    assert(call(raw, SYS_openat, AT_FDCWD, (long)alias, O_NOFOLLOW) == -1 && errno == ELOOP);
    fd = call(raw, SYS_openat, AT_FDCWD, (long)alias, O_NONBLOCK | O_CLOEXEC);
    assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) && contents(fd) == "payload");
    close(fd);
}

static void check_framework(bool raw) {
    for (auto name : {"framework.jar", "ext.jar", "core-oj.jar", "core-libart.jar",
                      "bouncycastle.jar", "okhttp.jar", "apache-xml.jar", "core-junit.jar",
                      "framework-res.apk"}) {
        auto path = std::string("/system/framework/") + name;
        auto query = [&](long nr, long c, long d = 0, long e = 0) {
            return call(raw, nr, AT_FDCWD, (long)path.c_str(), c, d, e);
        };
        struct stat st{}, opened{};
        struct statx sx{};
        assert(!query(SYS_newfstatat, (long)&st) && S_ISREG(st.st_mode));
        assert(!query(SYS_statx, 0, STATX_BASIC_STATS, (long)&sx) && sx.stx_ino == st.st_ino);
        assert(!query(SYS_faccessat, F_OK) && !query(SYS_faccessat2, R_OK, AT_EACCESS));
        int fd = query(SYS_openat, O_RDONLY | O_CLOEXEC);
        assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) && contents(fd) == name);
        assert(!fstat(fd, &opened) && opened.st_dev == st.st_dev && opened.st_ino == st.st_ino);
        close(fd);
        if (raw) {
            assert(query(SYS_openat, O_RDWR) == -1 && errno == ENOENT);
            assert(query(SYS_faccessat2, W_OK) == -1 && errno == ENOENT);
        }
    }
    for (auto path : {"/system/framework/missing.jar", "/system/framework-extra/framework.jar"})
        assert(call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY) == -1 && errno == ENOENT);
}

static void check_child_exec() {
    for (auto exe : {"./host-tool", "./contracts"}) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            execl(exe, exe, "--child", nullptr);
            _exit(127);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

static void check_child_policy() {
    const char *lib = "/system/lib64/libalias.so";
    for (auto exe : {"/system/bin/sample", "/vendor/bin/tool", "/android/system/bin/tool",
                     "/android/vendor/bin/tool", "/apex/runtime/bin/tool"}) {
        assert(sd_child_uses_host_libraries(false, true, exe, lib));
        assert(sd_child_uses_host_libraries(false, true, exe, "/apex/runtime/lib64/libc.so"));
        assert(sd_child_uses_host_libraries(false, true, exe, "/android/system/lib64/libsample.so"));
        assert(sd_child_uses_host_libraries(false, true, exe, "/linkerconfig/ld.config.txt"));
        assert(sd_child_uses_host_libraries(false, true, exe, "/system_ext/lib64/libsample.so"));
        assert(!sd_child_uses_host_libraries(false, true, exe, "/system/lib64-other/libsample.so"));
        assert(!sd_child_uses_host_libraries(true, true, exe, lib));
        assert(!sd_child_uses_host_libraries(false, false, exe, lib));
        assert(!sd_child_uses_host_libraries(false, true, exe, prop));
    }
    assert(!sd_child_uses_host_libraries(false, true, "/tmp/system/bin/sample", lib));
    struct stat st{};
    st.st_mode = S_IFREG | 0755;
    for (auto dir : {"/usr/libexec", "/usr/lib64", "/usr/lib"}) {
        auto exe = std::string(dir) + "/gstreamer-1.0/gst-plugin-scanner";
        assert(sd_is_system_plugin_scanner(exe.c_str(), &st));
        assert(!sd_is_system_plugin_scanner(("/tmp" + exe).c_str(), &st));
        st.st_uid = 1;
        assert(!sd_is_system_plugin_scanner(exe.c_str(), &st));
        st.st_uid = 0;
        st.st_mode |= S_IWGRP;
        assert(!sd_is_system_plugin_scanner(exe.c_str(), &st));
        st.st_mode &= ~S_IWGRP;
    }
}

static bool executable(const std::string &maps, void *addr) {
    for (size_t offset = 0; offset < maps.size(); ) {
        unsigned long lo, hi;
        char access[5];
        if (sscanf(maps.c_str() + offset, "%lx-%lx %4s", &lo, &hi, access) == 3 &&
            lo <= (uintptr_t)addr && (uintptr_t)addr < hi) return access[2] == 'x';
        auto next = maps.find('\n', offset);
        if (next == std::string::npos) break;
        offset = next + 1;
    }
    return false;
}

static void check_linker(int count, char **names, const char *fixture) {
    void *linker = dlopen("libdl_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    assert(linker);
    auto load = (void *(*)(const char *, int))dlsym(linker, "bionic_dlopen");
    auto sym = (void *(*)(void *, const char *))dlsym(linker, "bionic_dlsym");
    assert(load && sym);
    auto libc = load("libc.so", RTLD_NOW);
    auto guest = load(fixture, RTLD_NOW);
    assert(libc && guest && !dlopen(fixture, RTLD_NOW | RTLD_NOLOAD));
    auto resolve = (void *(*)(unsigned))sym(guest, "guest_symbol");
    auto map = (void *(*)(size_t))sym(guest, "guest_map");
    auto protect = (decltype(&mprotect))sym(nullptr, "mprotect");
    auto release = (decltype(&munmap))sym(nullptr, "munmap");
    assert(resolve && map && protect && release);
    size_t page = sysconf(_SC_PAGESIZE);
    void *rx = map(page);
    assert(rx != MAP_FAILED && !protect(rx, page, PROT_READ | PROT_EXEC));
    char path[] = "/proc/self/maps";
    FILE *fp = bionic_fopen(path, "re");
    assert(fp);
    auto maps = contents(fileno(fp));
    fclose(fp);
    assert(executable(maps, rx) && maps.find("/libc.so.6") == std::string::npos);
    // A genuine unwrapped host fallback must retain its executable range.
    auto fallback = sym(libc, "strlen");
    assert(fallback && executable(maps, fallback));
    auto smaps = snapshot(true, "/proc/self/smaps", O_RDONLY);
    assert(executable(smaps, fallback) && smaps.find("/libc.so.6") == std::string::npos);
    for (int i = 0; i < count; ++i) {
        auto addr = resolve(i);
        Dl_info info{};
        if (!addr || !dladdr(addr, &info) || !executable(maps, addr)) {
            fprintf(stderr, "%s at %p in %s, dlsym=%p, wrapper=%p\n%s\n", names[i], addr,
                    info.dli_fname ? info.dli_fname : "unknown", sym(nullptr,names[i]),
                    dlsym(RTLD_DEFAULT, (std::string("bionic_") + names[i]).c_str()), maps.c_str());
            abort();
        }
        assert(sym(nullptr, names[i]) == addr && sym(libc, names[i]) == addr);
        std::string owner = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
        assert(owner == "libc_bio.so.0" || owner == "libdl_bio.so.0" ||
               owner == "libpthread_bio.so.0" || owner == "libsdcompat.so");
        printf("ABI %s %s\n", names[i], owner.c_str());
    }
    for (bool raw : {false, true}) {
        auto visible = snapshot(raw, path, O_CLOEXEC);
        assert(executable(visible, rx) && executable(visible, resolve(0)) && executable(visible, resolve(1)));
        int fd = call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY);
        assert(fd >= 0 && executable(contents(fd), resolve(0)));
        close(fd);
    }
    assert(!release(rx, page));
    int fd = memfd_create("fixture", MFD_CLOEXEC);
    assert(fd >= 0 && ftruncate(fd, 2 * page) == 0 && pwrite(fd, "v", 1, page) == 1);
    for (auto name : {"mmap", "mmap64"}) {
        auto fn = (decltype(&mmap))sym(libc, name);
        Dl_info info{};
        assert(dladdr((void *)fn, &info) && strstr(info.dli_fname, "libc_bio.so.0"));
        auto ptr = fn(nullptr, page, PROT_READ, MAP_PRIVATE, fd, page);
        assert(ptr != MAP_FAILED && *(char *)ptr == 'v' && !release(ptr, page));
        assert(fn(nullptr, page, PROT_READ, MAP_PRIVATE, fd, 1) == MAP_FAILED && errno == EINVAL);
    }
    close(fd);
    auto remap = (decltype(&mremap))sym(libc, "mremap");
    void *p = map(page);
    assert(p != MAP_FAILED);
    p = remap(p, page, page * 2, MREMAP_MAYMOVE);
    void *destination = map(page);
    assert(p != MAP_FAILED && destination != MAP_FAILED);
    assert(remap(p, page * 2, page, MREMAP_MAYMOVE | MREMAP_FIXED, destination) == destination);
    assert(release(destination, page) == 0);
    struct timespec ts{};
    struct timeval tv{};
    assert(!((decltype(&clock_gettime))sym(libc, "clock_gettime"))(CLOCK_MONOTONIC, &ts));
    assert(!((decltype(&gettimeofday))sym(libc, "gettimeofday"))(&tv, nullptr));
    int pipes[2];
    assert(!pipe(pipes));
    char ch = 0;
    assert(((decltype(&write))sym(libc, "write"))(pipes[1], "y", 1) == 1);
    assert(((decltype(&read))sym(libc, "read"))(pipes[0], &ch, 1) == 1 && ch == 'y');
    close(pipes[0]);
    close(pipes[1]);
    auto ctl = (decltype(&prctl))sym(libc, "prctl");
    char thread[16];
    assert(ctl(PR_GET_NAME, thread) == 0 && ctl(PR_GET_DUMPABLE) == prctl(PR_GET_DUMPABLE));
}

static volatile sig_atomic_t chained;
static void secondary(int sig, siginfo_t *info, void *context) {
    if (sig == SIGSYS && info->si_errno == 42 && info->si_syscall == SYS_getppid)
        chained = 1;
    auto uc = static_cast<ucontext_t *>(context);
#ifdef __aarch64__
    uc->uc_mcontext.regs[0] = 73;
#else
    uc->uc_mcontext.gregs[REG_RAX] = 73;
#endif
}

// Simulate a kernel that reports a recent release but rejects listener flags.
static void reject_listener(unsigned error) {
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_seccomp, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[1])),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, SECCOMP_FILTER_FLAG_NEW_LISTENER, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | error),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog policy{6, filter};
    assert(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    assert(!syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &policy));
}

static void check_chain() {
    GuestAction sa{SA_SIGINFO, secondary, 0, nullptr}, old{};
    assert(!bionic_sigaction(SIGSYS, &sa, nullptr));
    assert(!bionic_sigaction64(SIGSYS, nullptr, &old) && old.action == secondary);
    uint64_t mask = 1ULL << (SIGSYS - 1), current;
    for (auto fn : {bionic_sigprocmask, bionic_pthread_sigmask}) {
        assert(!fn(SIG_BLOCK, &mask, nullptr) && !fn(SIG_SETMASK, &mask, nullptr));
        assert(!fn(SIG_BLOCK, nullptr, &current) && !(current & mask));
    }
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | 42),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    sock_fprog policy{4, filter};
    assert(!syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &policy));
    assert(direct(SYS_getppid) == 73 && chained);
    assert(direct(SYS_openat, AT_FDCWD, (long)"/proc/cmdline", O_RDONLY) == -1 && errno == EACCES);
    puts("SIGSYS_CHAIN=PASS|mask=unblocked|secondary=42");
}

static void check_exe() {
    auto pid = std::to_string(getpid()), tid = std::to_string(syscall(SYS_gettid));
    const std::string expected = "/system/bin/app_process64";
    for (auto path : {std::string("/proc/self/exe"), std::string("/proc/thread-self/exe"),
                      "/proc/" + pid + "/exe", "/proc/" + tid + "/exe", "/proc/self/task/" + tid + "/exe"}) {
        for (auto cap : {4, 256}) {
            char buf[256];
            for (bool raw : {false, true}) {
                memset(buf, '!', sizeof(buf));
                long n = raw ? direct(SYS_readlinkat, AT_FDCWD, (long)path.c_str(), (long)buf, cap)
                             : bionic_readlinkat(AT_FDCWD, path.c_str(), buf, cap);
                if (n <= 0 || std::string(buf, n) != expected.substr(0, cap) || buf[n] != '!') {
                    fprintf(stderr, "exe link %s raw=%d cap=%d rc=%ld err=%d target=%.*s pc=%p\n",
                            path.c_str(), raw, cap, n, errno, n>0 ? (int)n : 0, buf, (void *)guest_call);
                    abort();
                }
            }
        }
    }
    char host[PATH_MAX];
    auto n = readlink("/proc/self/exe", host, sizeof(host));
    assert(n > 0 && std::string(host, n) != expected);
}

static void check_guest_proc() {
    check_exe();
    std::thread thread(check_exe);
    thread.join();
    for (auto file : {"android-libs/libfixture.so", "lib/libart.so", "java/dex/sample.jar",
                      "lib/libsdcompat.so", "lib/libskiko.so", "lib/linker/loader", "libexec/saildroid-host",
                      "system/fonts/test.ttf", "system/framework/boot.art", "system/usr/hyphen.dat",
                      "usr/icu/test.dat", "usr/share/zoneinfo/UTC", "lib/libsdbridge.so",
                      "lib/libsdwindow.so", "lib/libsdkeystore.so", "lib/libicudata.so.74"}) {
        int fd = open(file, O_RDONLY);
        assert(fd >= 0 && mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED);
        close(fd);
    }
    for (bool raw : {false, true}) {
        for (auto path : {"/proc/self/maps", "/proc/self/smaps"}) {
            auto maps = snapshot(raw, path, O_RDONLY);
            for (auto hidden : {"libsdcompat.so", "libskiko", "_bio.so", "/lib/linker/", "/saildroid-host",
                                "/android-libs/", "/java/dex/", "libsdbridge.so", "libsdwindow.so",
                                "libsdkeystore.so", "libicudata.so.74"})
                assert(maps.find(hidden) == std::string::npos);
            for (auto visible : {"/system/lib64/libfixture.so", "/system/lib64/libart.so",
                                 "/system/framework/sample.jar", " /system/fonts/test.ttf",
                                 " /system/framework/boot.art", " /system/usr/hyphen.dat",
                                 " /system/usr/icu/test.dat", " /system/usr/share/zoneinfo/UTC"})
                assert(maps.find(visible) != std::string::npos);
            assert(executable(maps, (void *)guest_call));
        }
        for (auto path : {"/proc/self/mounts", "/proc/self/mountinfo", "/proc/self/cgroup", "/proc/misc"}) {
            int fd = call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY);
            assert(fd >= 0);
            auto text = contents(fd);
            close(fd);
            assert(!text.empty() && text.find("/opt/saildroid") == std::string::npos &&
                   text.find("user.slice") == std::string::npos && text.find("lowerdir=") == std::string::npos);
        }
        for (auto path : {"/vendor/extra_build.prop", "/product/etc/build.prop", "/dev/vda", "/system/bin/su"})
            assert(call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY) < 0 && errno == ENOENT);
        assert(call(raw, SYS_openat, AT_FDCWD, (long)"/proc/cmdline", O_RDONLY) < 0 && errno == EACCES);
    }
    auto foreign = "/proc/" + std::to_string(getppid()) + "/status";
    assert(direct(SYS_openat, AT_FDCWD, (long)foreign.c_str(), O_RDONLY) < 0 && errno == EACCES);
}

static void load_guest_calls(const char *file, bool arena) {
    void *linker = dlopen("libdl_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    assert(linker);
    auto load = (decltype(&dlopen))dlsym(linker, "bionic_dlopen");
    auto sym = (decltype(&dlsym))dlsym(linker, "bionic_dlsym");
    void *guest = load(file, RTLD_NOW);
    assert(guest);
    guest_call = (GuestCall)sym(guest, "guest_raw");
    auto inside = [](uintptr_t addr){return addr >= SD_GUEST_EXEC_LO && addr < SD_GUEST_EXEC_HI;};
    assert(guest_call && inside((uintptr_t)guest_call) == arena);
    if (!arena) return;
    for (auto name : {"mmap", "mmap64"}) {
        auto map = (decltype(&mmap))sym(nullptr, name);
        void *mem = map(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        assert(mem != MAP_FAILED && inside((uintptr_t)mem));
        munmap(mem, 4096);
    }
    assert(direct(SYS_linkat, AT_FDCWD, (long)"unused", AT_FDCWD, (long)"unused2") < 0 && errno == EACCES);
    auto raw = guest_call;
    guest_call = nullptr;
    int fd = direct(SYS_openat, AT_FDCWD, (long)"/proc/cmdline", O_RDONLY);
    assert(fd >= 0);
    close(fd);
    guest_call = raw;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--child")) {
        assert(direct(SYS_openat, AT_FDCWD, (long)"/system/framework/framework.jar", O_RDONLY) == -1 &&
               errno == ENOENT);
        int fd = direct(SYS_openat, AT_FDCWD, (long)alias_lib, O_RDONLY);
        if (!strcmp(argv[0], "./host-tool") || getenv("EXPECT_HOST_EXEC")) {
            assert(fd == -1 && errno == ENOENT);
        } else {
            assert(fd >= 0 && contents(fd) == "payload");
            close(fd);
        }
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "--seccomp-supervisor"))
        return sd_run_seccomp_supervisor_process(atoi(argv[2]), atoi(argv[3]), argv[4], argv[5]);
    assert(argc > 4);
    setbuf(stdout, nullptr);
    check_shell();
    check_child_policy();
    check_mount_tables();
    check_binder_targets();
    check_data_fallback();
    assert(!sd_java_path_view_active());
    sd_path_sandbox_configure("fixture", getenv("ANDROID_ROOT"));
    assert(!sd_java_path_view_active());
    assert(sd_enable_java_path_view() && sd_java_path_view_active());
    sd_path_sandbox_configure(nullptr, nullptr);
    assert(!sd_java_path_view_active() && !sd_enable_java_path_view());
    struct utsname clean{};
    strcpy(clean.release, "4.9.124");
    strcpy(clean.version, "#4 SMP PREEMPT");
    strcpy(clean.nodename, "original");
    auto original = clean;
    sd_sanitize_utsname(&clean);
    assert(!memcmp(&clean, &original, sizeof(clean)));
    for (const char *release : {"4.14.180-port-hadk", "5.0.0", "6.9.5-port-hadk", "7.2.8", "10.0.1"}) {
        auto u = original;
        strcpy(u.release, release);
        sd_sanitize_utsname(&u);
        assert(!strcmp(u.release, "4.14.180") && !strcmp(u.nodename, "localhost"));
        assert(!strcmp(u.version, strtoul(release, nullptr, 10) >= 5 ?
                       "#1 SMP PREEMPT Thu Aug 1 00:00:00 UTC 2019" : original.version));
        for (size_t i = strlen(u.release); i < sizeof(u.release); ++i) assert(!u.release[i]);
    }
    strcpy(clean.version, "#24-Ubuntu SMP");
    sd_sanitize_utsname(&clean);
    assert(!strcmp(clean.release, "4.9.124") && !strcmp(clean.version, "#24 SMP"));
    char path[PATH_MAX];
    assert(sd_resolve_view_path(getpid(), AT_FDCWD, "alias/../file", path, sizeof(path)));
    assert(std::string(path) == std::string(getenv("ANDROID_ROOT")) + "/nested/file");
    existing_hardware = true;
    int untouched = bionic_openat(AT_FDCWD, "/proc/cpuinfo", O_RDONLY);
    assert(untouched >= 0 && fcntl(untouched, F_GET_SEALS) == -1);
    close(untouched);
    existing_hardware = false;
    clean_kernel = true;
    check_status(false, false);
    for (auto path : {"/proc/version", "/proc/sys/kernel/version", "/proc/sys/kernel/osrelease",
                      "/proc/sys/kernel/hostname"}) {
        int fd = bionic_openat(AT_FDCWD, path, O_RDONLY);
        assert(fd >= 0 && fcntl(fd, F_GET_SEALS) == -1);
        close(fd);
    }
    clean_kernel = false;

    sd_path_sandbox_configure("fixture", getenv("ANDROID_ROOT"));
    bool process = !strcmp(argv[1], "process");
    SdSeccompAllowRange ranges[24];
    int trap = 0;
    int n = sd_prepare_seccomp_inline_trap(ranges, 24, &trap);
    bool arena = !strcmp(argv[1], "forced") || !strcmp(argv[1], "legacy");
    bool old = !strcmp(getenv("TEST_KERNEL"), "4.9.0");
    assert((arena ? n == SD_INLINE_USE_SIGSYS : n > 0) && !!trap != old);
    int sock = -1, listener = -1;
    pid_t child = -1;
    if (process) assert(!sd_spawn_seccomp_inline_supervisor(argv[0], "fixture", getenv("ANDROID_ROOT"), &sock, &child));
    bool active = false;
    SdSeccompInlineTrapConfig cfg{ranges, n > 0 ? (size_t)n : 0, !!trap, arena, sd_install_sigsys_inline_trap, &active};
    if (!strcmp(argv[1], "EINVAL") || !strcmp(argv[1], "ENOSYS")) {
        reject_listener(!strcmp(argv[1], "EINVAL") ? EINVAL : ENOSYS);
        arena = true;
    }
    assert(sd_install_app_filesystem_policy(&cfg, &listener));
    assert(active == arena && !!sd_guest_arena_active() == arena && (listener < 0) == arena);
    if (arena) assert(!setenv("EXPECT_HOST_EXEC", "1", 1));
    else if (process) assert(!sd_handoff_seccomp_inline_supervisor(sock, child, listener));
    else assert(!sd_start_seccomp_inline_supervisor(listener));

    // Cold launch loads the property provider after supervisor handoff.
    void *libc = dlopen("libc_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    assert(libc);
    auto set = (int (*)(const char *, const char *))dlsym(libc, "bionic___system_property_set");
    assert(set && !set("ro.product.model", "synthetic-runtime"));
    assert(sd_build_prop_ready(sd_prepare_runtime_build_prop()));
    load_guest_calls(argv[2], arena);
    check_guest_proc();
    check_storage();
    check_binder_fds();
    check_framework(false);
    check_framework(true);
    if (old) {
        struct utsname host{}, actual{};
        assert(!syscall(SYS_uname, &host) && !direct(SYS_uname, (long)&actual));
        assert(!memcmp(&host, &actual, sizeof(host)));
        check_prop_metadata(true, prop);
        check_child_exec();
        check_chain();
        puts("LEGACY_KERNEL=PASS|uname=passthrough|exec=ok");
        return 0;
    }
    check_views(false);
    check_views(true);
    check_child_exec();
    // Independent offsets even with another thread opening the same snapshot.
    std::thread reader([] { check_views(true); });
    check_views(false);
    reader.join();
    char over[PATH_MAX];
    memset(over, 'x', sizeof(over));
    assert(direct(SYS_openat, AT_FDCWD, (long)over, O_RDONLY) == -1 && errno == ENAMETOOLONG);
    size_t page = sysconf(_SC_PAGESIZE);
    auto pages = (char *)mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(pages != MAP_FAILED && !mprotect(pages + page, page, PROT_NONE));
    auto tail = pages + page - strlen(prop);
    memcpy(tail, prop, strlen(prop));
    auto bad = direct(SYS_openat, AT_FDCWD, (long)tail, O_RDONLY);
    if (bad != -1 || errno != EFAULT) fprintf(stderr, "unterminated path result %ld, errno %d\n", bad, errno);
    assert(bad == -1 && errno == EFAULT);
    assert(!munmap(pages, 2 * page));
    check_linker(argc - 3, argv + 3, argv[2]);
    if (arena) check_chain();
    printf("GUEST_PROC=PASS|inline_trap=%s|exec=ok|exe=ok|maps=ok\n",
           arena ? "sigsys-trap" : process ? "user-notif-proc" : "user-notif");
    printf("VIRTUAL_FILES=PASS|supervisor=%s|symbols=%d\n", argv[1], argc - 3);
}
