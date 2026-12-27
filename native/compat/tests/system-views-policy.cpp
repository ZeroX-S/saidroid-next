#include "../../host/app-filesystem-policy.hpp"
#include "guest-syscalls.hpp"
#include <cassert>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/wait.h>

extern "C" {
int sd_prepare_seccomp_inline_trap(SdSeccompAllowRange *, size_t, int *);
int sd_start_seccomp_inline_supervisor(int);
void sd_path_sandbox_configure(const char *, const char *);

int bionic_openat(int, const char *, int, ...);
int sd_install_sigsys_inline_trap(const sock_fprog *);
void *sd_guest_arena_map(size_t, int, int, int, off_t);
int sd_path_sandbox_check(const char *, int);
int bionic_open(const char *, int, ...);
DIR *bionic_opendir(const char *);
int bionic_scandir(const char *, dirent ***, int (*)(const dirent *),
                   int (*)(const dirent **, const dirent **));
int bionic_stat(const char *, void *);
int bionic_stat64(const char *, void *);
int bionic_lstat(const char *, void *);
int bionic_lstat64(const char *, void *);
int bionic_fstatat64(int, const char *, void *, int);
int bionic_access(const char *, int);
ssize_t bionic_readlink(const char *, char *, size_t);
int bionic_mkdir(const char *, mode_t);
int bionic_mkdirat(int, const char *, mode_t);
int bionic_rmdir(const char *);

static void check_directory(const char *path, bool link = false) {
    struct stat ref{}, st{};
    assert(!stat(path, &ref) && S_ISDIR(ref.st_mode));
    for (auto query : {bionic_stat, bionic_stat64}) {
        if (query(path, &st)) {
            fprintf(stderr, "stat(%s) failed with errno=%d\n", path, errno);
            abort();
        }
        assert(st.st_mode == ref.st_mode && st.st_ino == ref.st_ino);
    }
    for (auto query : {bionic_lstat, bionic_lstat64})
        assert(!query(path, &st) && (link ? S_ISLNK(st.st_mode) : S_ISDIR(st.st_mode)));
    for (int flags : {0, AT_SYMLINK_NOFOLLOW}) {
        assert(!fstatat(AT_FDCWD, path, &ref, flags));
        assert(!bionic_fstatat64(AT_FDCWD, path, &st, flags) && st.st_ino == ref.st_ino);
        for (bool raw : {false, true}) {
            assert(!call(raw, SYS_newfstatat, AT_FDCWD, (long)path, (long)&st, flags));
            assert(st.st_dev == ref.st_dev && st.st_ino == ref.st_ino && st.st_mode == ref.st_mode);
            struct statx sx{};
            assert(!call(raw, SYS_statx, AT_FDCWD, (long)path, flags, STATX_BASIC_STATS, (long)&sx));
            assert(sx.stx_mode == ref.st_mode && sx.stx_ino == ref.st_ino);
        }
    }
    for (int mode : {F_OK, X_OK}) {
        assert(!bionic_access(path, mode));
        for (bool raw : {false, true}) {
            assert(!call(raw, SYS_faccessat, AT_FDCWD, (long)path, mode));
            assert(!call(raw, SYS_faccessat2, AT_FDCWD, (long)path, mode, AT_EACCESS));
        }
    }
}

static void check_ancestor(const char *path, bool link = false) {
    check_directory(path, link);
    assert(sd_path_sandbox_check(path, 1) == 0);
    assert(bionic_mkdir(path, 0755) == -1 && errno == EEXIST);
    assert(bionic_mkdirat(AT_FDCWD, path, 0755) == -1 && errno == EEXIST);
    assert(direct(SYS_mkdirat, AT_FDCWD, (long)path, 0755) == -1 && errno == EEXIST);
    assert(bionic_open(path, O_RDONLY) == -1 && errno == EACCES);
    assert(!bionic_opendir(path) && errno == EACCES);
    dirent **entries = nullptr;
    assert(bionic_scandir(path, &entries, nullptr, nullptr) == -1 && errno == EACCES);
    for (int mode : {R_OK, W_OK, R_OK | X_OK, R_OK | W_OK})
        assert(bionic_access(path, mode) == -1 && errno == EACCES);
    char buf[64];
    auto check_link = [link, &buf](ssize_t n) {
        if (link) assert(n == 12 && std::string(buf, n) == "/data/user/0");
        else assert(n == -1 && errno == EINVAL);
    };
    check_link(bionic_readlink(path, buf, sizeof(buf)));
    for (bool raw : {false, true}) {
        check_link(call(raw, SYS_readlinkat, AT_FDCWD, (long)path, (long)buf, sizeof(buf)));
        for (int mode : {R_OK, W_OK, R_OK | X_OK, W_OK | X_OK}) {
            assert(call(raw, SYS_faccessat, AT_FDCWD, (long)path, mode) == -1 && errno == EACCES);
            assert(call(raw, SYS_faccessat2, AT_FDCWD, (long)path, mode, AT_EACCESS) == -1 && errno == EACCES);
        }
        for (int flags : {O_RDONLY, O_DIRECTORY, O_PATH, O_WRONLY})
            assert(call(raw, SYS_openat, AT_FDCWD, (long)path, flags) == -1 && errno == EACCES);
    }
}

static void check_foreign(const char *path, int expected) {
    struct stat st{};
    struct statx sx{};
    char buf[64];
    assert(bionic_stat(path, &st) == -1 && errno == expected);
    assert(bionic_lstat(path, &st) == -1 && errno == expected);
    assert(bionic_access(path, F_OK) == -1 && errno == expected);
    assert(bionic_mkdir(path, 0755) == -1 && errno == EACCES);
    for (bool raw : {false, true}) {
        for (int flags : {0, AT_SYMLINK_NOFOLLOW})
            assert(call(raw, SYS_newfstatat, AT_FDCWD, (long)path, (long)&st, flags) == -1 && errno == expected);
        assert(call(raw, SYS_statx, AT_FDCWD, (long)path, 0, STATX_BASIC_STATS, (long)&sx) == -1 && errno == expected);
        assert(call(raw, SYS_readlinkat, AT_FDCWD, (long)path, (long)buf, sizeof(buf)) == -1 && errno == expected);
        for (int mode : {F_OK, X_OK, R_OK, W_OK}) {
            assert(call(raw, SYS_faccessat, AT_FDCWD, (long)path, mode) == -1 && errno == expected);
            assert(call(raw, SYS_faccessat2, AT_FDCWD, (long)path, mode) == -1 && errno == expected);
        }
        assert(call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY) == -1 && errno == expected);
    }
}

// Start from a clean files directory for each implementation. Compare both
// Android aliases against the actual bind source before removing the fixture.
static void check_data_walk(bool raw) {
    struct stat st{};
    auto make = [raw](const char *path) {
        return raw ? direct(SYS_mkdirat, AT_FDCWD, (long)path, 0755) : bionic_mkdir(path, 0755);
    };
    for (auto path : {"/data", "/data/user", "/data/user/0", "/data/user/0/fixture.own"})
        check_directory(path);
    assert(make("/data/user/0/fixture.own") == -1 && errno == EEXIST);
    for (auto path : {"/data/user/0/fixture.own/files", "/data/user/0/fixture.own/files/nested",
                      "/data/user/0/fixture.own/files/nested/mmkv", "/data/data/fixture.own/files/nested2"}) {
        assert(call(raw, SYS_newfstatat, AT_FDCWD, (long)path, (long)&st) == -1 && errno == ENOENT);
        assert(!make(path));
        check_directory(path);
        assert(make(path) == -1 && errno == EEXIST);
    }
    for (auto suffix : {"/files/nested/mmkv", "/files/nested2", "/files/nested", "/files"}) {
        auto backing = std::string("/home/art/apps/fixture.own/data") + suffix;
        auto alias = std::string("/data/data/fixture.own") + suffix;
        assert(sd_same_app_data(backing.c_str(), alias.c_str()));
        assert(!bionic_rmdir(alias.c_str()));
    }
}

static void check_data_paths(int parent, bool all, bool forced) {
    check_data_walk(false);
    check_data_walk(true);
    check_directory("/data/local");
    check_foreign("/data/system_ce", EACCES);
    for (auto path : {"/data/data", "/data/user/0", "/data/user_de/0"})
        assert(sd_path_sandbox_check(path, 0) == 0);
    for (auto path : {"/data", "/data/user", "/data/user/0", "/data//user/./0///", "/data/data/"})
        check_ancestor(path);
    check_ancestor("/data/data", true);
    for (auto path : {"/data/user_de", "/data/user_de/0"}) {
        if (all) check_ancestor(path);
        else {
            struct stat st{};
            assert(bionic_stat(path, &st) == -1 && errno == ENOENT);
            assert(bionic_mkdir(path, 0755) == -1 && errno == EACCES);
            assert(bionic_mkdirat(AT_FDCWD, path, 0755) == -1 && errno == EACCES);
            assert(stat(path, &st) == -1 && errno == ENOENT);
        }
    }
    assert(bionic_mkdirat(parent, "0", 0755) == -1 && errno == EEXIST);
    for (bool raw : {false, true}) {
        struct stat st{};
        assert(!call(raw, SYS_newfstatat, parent, (long)"0/", (long)&st) && S_ISDIR(st.st_mode));
        assert(!call(raw, SYS_faccessat, parent, (long)"0", X_OK));
        assert(call(raw, SYS_faccessat2, parent, (long)"0", R_OK) == -1 && errno == EACCES);
        assert(call(raw, SYS_openat, parent, (long)"0", O_RDONLY) == -1 && errno == EACCES);
        assert(call(raw, SYS_faccessat, parent, (long)"00", R_OK) == -1 && errno == ENOENT);
        assert(call(raw, SYS_faccessat, parent, (long)"0/fixture.missing", F_OK) == -1 && errno == ENOENT);
    }
    close(parent);
    for (auto path : {"/data/user/0/fixture.peer", "/data/data/fixture.peer", "/data/user_de/0/fixture.peer",
                      "/data/system", "/data/misc", "/data/dalvik-cache"})
        check_foreign(path, all ? EACCES : ENOENT);
    for (auto path : {"/data/user/0/fixture.own.extra", "/data/data/fixture.missing", "/data/user_de/0/fixture.missing"})
        check_foreign(path, ENOENT);
    printf("ANDROID_DATA_WALK=PASS|inline=%s|peer=%s|bionic=ok|mkdir=ok|metadata=ok|boundary=ok\n",
           forced ? "sigsys" : "user-notif", all ? "present" : "absent");
}

void check_data_policy(int all) {
    SdSandboxPolicyConfig cfg;
    cfg.package_name = "fixture.own";
    cfg.runtime_root = "/runtime";
    cfg.app_data_dir = "/data/user/0/fixture.own";
    assert(sd_same_app_data("/home/art/apps/fixture.own/data", cfg.app_data_dir));
    assert(!sd_same_app_data("/home/art/apps/fixture.peer/data", cfg.app_data_dir));
    assert(!sd_same_app_data("/home/art/apps/fixture.peer/data", "/data/user/0/fixture.new"));
    assert(!access("/data/user/0/fixture.peer", F_OK) == !!all);
    // Bootstrap creates both credential and AOSP /data skeleton trees.
    // Exercise both an absent and a populated device-protected/system tree on
    // the same private tmpfs.
    for (auto name : {"/data/local", "/data/local/tmp", "/data/user_de", "/data/user_de/0",
                      "/data/system", "/data/system/locksettings.db", "/data/misc", "/data/dalvik-cache"})
        assert(!access(name, F_OK));
    if (all) {
        assert(!mkdir("/data/user_de/0/fixture.peer", 0711));
    } else {
        for (auto f : {"/data/system/locksettings.db", "/data/system/users/userlist.xml",
                       "/data/system/device_policies.xml"})
            assert(!unlink(f));
        for (auto d : {"/data/user_de/0", "/data/user_de",
                       "/data/dalvik-cache/arm", "/data/dalvik-cache/arm64", "/data/dalvik-cache",
                       "/data/misc/user/0", "/data/misc/user", "/data/misc",
                       "/data/system/users/0", "/data/system/users", "/data/system/procstats",
                       "/data/system/ifw", "/data/system/netstats", "/data/system/job",
                       "/data/system/sync", "/data/system/install_sessions", "/data/system"})
            assert(!rmdir(d));
    }
    int parent = open("/data/user", O_DIRECTORY | O_PATH);
    assert(parent >= 0);
    sd_path_sandbox_configure(cfg.package_name, cfg.app_data_dir);
    SdSeccompAllowRange ranges[24];
    int trap = 0;
    int n = sd_prepare_seccomp_inline_trap(ranges, 24, &trap);
    const char *force = getenv("SAILDROID_FORCE_SIGSYS_INLINE_TRAP");
    bool forced = force && !strcmp(force, "1");
    assert(forced ? n == SD_INLINE_USE_SIGSYS : n > 0);
    bool sigsys = false, listener = false;
    cfg.inline_trap = {ranges, n > 0 ? size_t(n) : 0, !!trap, forced, sd_install_sigsys_inline_trap, &sigsys};
    cfg.start_inline_supervisor = sd_start_seccomp_inline_supervisor;
    cfg.inline_supervisor_active = &listener;
    auto tier = sd_install_adaptive_filesystem_sandbox(cfg);
    assert(tier != SdSandboxTier::None && sigsys == forced && listener != forced);
    if (forced) {
        // Only a syscall instruction in the guest arena hits the SIGSYS filter.
        int fd = open("/runtime/guest-raw.bin", O_RDONLY);
        assert(fd >= 0);
        void *code = sd_guest_arena_map(sysconf(_SC_PAGESIZE), PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        assert(code != MAP_FAILED);
        guest_call = reinterpret_cast<GuestCall>(code);
        close(fd);
    }
    check_data_paths(parent, all, forced);
    for (auto path : {"/home/art/apps/fixture.own/data/key", "/data/user/0/fixture.own/key",
                      "/data/data/fixture.own/key"}) {
        int fd = bionic_openat(AT_FDCWD, path, O_RDWR);
        assert(fd >= 0);
        close(fd);
        fd = open(path, O_RDWR);
        assert(fd >= 0);
        close(fd);
    }
    for (auto path : {"/data/user/0/fixture.peer", "/data/data/fixture.peer",
                      "/home/art/apps/fixture.peer/data"}) {
        int expected = all || !strncmp(path, "/home/", 6) ? EACCES : ENOENT;
        assert(bionic_openat(AT_FDCWD, path, O_RDONLY) < 0 && errno == expected);
        if (tier == SdSandboxTier::Tier1Landlock)
            assert(open(path, O_RDONLY) < 0 && errno == expected);
        auto file = std::string(path) + "/write";
        assert(bionic_openat(AT_FDCWD, file.c_str(), O_WRONLY | O_CREAT, 0600) < 0 && errno == EACCES);
    }
    assert(bionic_openat(AT_FDCWD, "/data/data/fixture.missing", O_RDONLY) < 0 && errno == ENOENT);
    printf("APP_DATA_POLICY=PASS|tier=%s\n", getenv("SAILDROID_SANDBOX_TIER"));
}

void install_guest_policy() {
    SdSandboxPolicyConfig cfg;
    cfg.package_name = "fixture";
    cfg.runtime_root = "/runtime";
    sd_path_sandbox_configure(cfg.package_name, nullptr);
    SdSeccompAllowRange ranges[24];
    int trap = 0;
    int n = sd_prepare_seccomp_inline_trap(ranges, 24, &trap);
    assert(n > 0);
    bool active = false;
    cfg.inline_trap = {ranges, (size_t)n, !!trap};
    cfg.start_inline_supervisor = sd_start_seccomp_inline_supervisor;
    cfg.inline_supervisor_active = &active;
    assert(sd_install_adaptive_filesystem_sandbox(cfg) != SdSandboxTier::None && active);
    printf("CHILD_POLICY=PASS|supervisor=thread|sandbox=%s\n", getenv("SAILDROID_SANDBOX_TIER"));
}

static void check_property_view(bool raw) {
    auto hidden = [raw](int dir, const char *path) {
        auto missing = [=](long nr, long c, long d = 0, long e = 0) {
            long rc = call(raw, nr, dir, (long)path, c, d, e);
            if (rc != -1 || errno != ENOENT) {
                fprintf(stderr, "expected ENOENT: raw=%d nr=%ld path=%s rc=%ld errno=%d\n",
                        raw, nr, path, rc, errno);
                abort();
            }
        };
        struct stat st{};
        struct statx sx{};
        char link[64];
        missing(SYS_openat, O_RDONLY);
        missing(SYS_faccessat, R_OK);
        missing(SYS_faccessat2, R_OK, AT_EACCESS);
        missing(SYS_newfstatat, (long)&st, AT_SYMLINK_NOFOLLOW);
        missing(SYS_statx, 0, STATX_BASIC_STATS, (long)&sx);
        missing(SYS_readlinkat, (long)link, sizeof(link));
    };
    for (auto path : {"/system/system_ext/etc/build.prop", "/system_ext/etc/build.prop",
                      "/system/product/etc/build.prop", "/product/etc/build.prop",
                      "/odm/etc/build.prop", "/vendor/odm/etc/build.prop",
                      "/system/vendor/odm/etc/build.prop", "/vendor/sku_build.prop",
                      "/vendor/sku.build.prop", "/system/vendor/sku_build.prop",
                      "/system/vendor/sku.build.prop", "/system//product/./etc/build.prop"})
        hidden(AT_FDCWD, path);
    int vendor = open("/vendor", O_PATH | O_DIRECTORY);
    assert(vendor >= 0);
    hidden(vendor, "./sku_build.prop");
    hidden(vendor, "odm/etc/build.prop");
    close(vendor);
    for (auto path : {"/system/build.prop", "/vendor/build.prop", "/system/vendor/build.prop",
                      "/vendor/sku_build.prop.bak", "/vendor/sku-build.prop",
                      "/vendor/dir_build.prop/sku_build.prop"}) {
        int fd = call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY);
        char byte;
        assert(fd >= 0 && read(fd, &byte, 1) == 1);
        close(fd);
    }
}

void check_guest_properties() {
    sd_path_sandbox_configure("fixture", nullptr);
    check_property_view(false);
    install_guest_policy();
    check_property_view(true);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        check_property_view(true);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}
}
