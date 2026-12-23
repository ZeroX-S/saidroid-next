// Runs only in the disposable root created by check-platform-contracts.py.
#include "../../host/app-filesystem-policy.hpp"
#include "guest-syscalls.hpp"
#include <cassert>
#include <dirent.h>
#include <set>
#include <map>
#include <sstream>
#include <sys/mman.h>
#include <sys/sysmacros.h>

extern "C" {
int sd_prepare_seccomp_inline_trap(SdSeccompAllowRange *, size_t, int *);
int sd_start_seccomp_inline_supervisor(int);
int sd_install_sigsys_inline_trap(const sock_fprog *);
void *sd_guest_arena_map(size_t, int, int, int, off_t);
void sd_path_sandbox_configure(const char *, const char *);
DIR *bionic_opendir(const char *);
DIR *bionic_fdopendir(int);
int bionic_closedir(DIR *);
dirent *bionic_readdir(DIR *);
dirent *bionic_readdir64(DIR *);
int bionic_readdir_r(DIR *, dirent *, dirent **);
int bionic_readdir64_r(DIR *, dirent *, dirent **);
int bionic_scandir(const char *, dirent ***, int (*)(const dirent *), int (*)(const dirent **, const dirent **));
__typeof__(bionic_scandir) bionic_scandir64;
int bionic_stat(const char *, void *);
int bionic_lstat(const char *, void *);
int bionic_access(const char *, int);
ssize_t bionic_readlink(const char *, char *, size_t);
}

using Names = std::set<std::string>;
static Names selected;

static int select_name(const dirent *ent) {
    selected.insert(ent->d_name);
    return ent->d_name[0] != '.';
}

static void listing(const char *path, const Names &hidden) {
    Names expected;
    DIR *host = opendir(path);
    assert(host);
    while (auto ent = readdir(host)) expected.insert(ent->d_name);
    closedir(host);
    for (const auto &name : hidden) assert(expected.erase(name) == 1);
    for (auto next : {bionic_readdir, bionic_readdir64}) {
        DIR *dir = bionic_opendir(path);
        assert(dir);
        Names actual;
        while (auto ent = next(dir)) actual.insert(ent->d_name);
        assert(actual == expected);
        assert(!bionic_closedir(dir));
    }
    for (auto next : {bionic_readdir_r, bionic_readdir64_r}) {
        DIR *dir = bionic_fdopendir(open(path, O_RDONLY | O_DIRECTORY));
        assert(dir);
        Names actual;
        dirent entry{}, *ent;
        while (true) {
            assert(!next(dir, &entry, &ent));
            if (!ent) break;
            assert(ent == &entry);
            actual.insert(ent->d_name);
        }
        assert(actual == expected);
        assert(!bionic_closedir(dir));
    }
    Names visible;
    for (auto &s : expected) if (s[0] != '.') visible.insert(s);
    for (auto scan : {bionic_scandir, bionic_scandir64}) {
        dirent **out = nullptr;
        selected.clear();
        int n = scan(path, &out, select_name, alphasort);
        assert(selected == expected && n == int(visible.size()));
        Names actual;
        for (int i = 0; i < n; ++i) {
            actual.insert(out[i]->d_name);
            free(out[i]);
        }
        free(out);
        assert(actual == visible);
    }
}

static void directory_views() {
    listing("/", {"android", "apex", "linkerconfig", "vendor_dlkm", "system_ext",
                  "init-halium.rc", "qemu.rc", "tools-debug"});
    listing("/dev", {"sda1", ".magisk", "sailfish"});
    listing("/system", {"apex", "system_ext"});
    listing("/system-alias", {"apex", "system_ext"});
    listing("/vendor", {"odm_dlkm", "vm-system", "sku_build.prop"});
    listing("/app-files", {});
}

static void devices(bool raw) {
    struct stat st{};
    struct statx sx{};
    char link[64];
    int dev = open("/dev", O_DIRECTORY | O_PATH);
    assert(dev >= 0);
    for (auto name : {"binder", "hwbinder", "vndbinder", "ashmem", "block/dm-0", "block/dm-1", "block/dm-123"}) {
        std::string path = std::string("/dev/") + name;
        bool block = !strncmp(name, "block/", 6), ashmem = !strcmp(name, "ashmem");
        mode_t type = block ? S_IFBLK : S_IFCHR;
        dev_t rdev = block ? (!strcmp(name, "block/dm-1") ? makedev(254, 9) :
                              makedev(252, atoi(name + strlen("block/dm-")))) : ashmem ? makedev(10, 59) : makedev(1, !strcmp(name, "binder") ? 5 : 3);
        if (!raw) {
            for (auto query : {bionic_stat, bionic_lstat}) {
                assert(!query(path.c_str(), &st));
                assert((st.st_mode & S_IFMT) == type && st.st_rdev == rdev);
            }
            assert(bionic_readlink(path.c_str(), link, sizeof(link)) == -1 && errno == EINVAL);
        }
        for (int flags : {0, AT_SYMLINK_NOFOLLOW}) {
            memset(&st, 0xff, sizeof(st));
            memset(&sx, 0xff, sizeof(sx));
            assert(!call(raw, SYS_newfstatat, dev, (long)name, (long)&st, flags));
            assert((st.st_mode & S_IFMT) == type && st.st_rdev == rdev);
            assert(!call(raw, SYS_statx, AT_FDCWD, (long)path.c_str(), flags, STATX_BASIC_STATS, (long)&sx));
            assert(sx.stx_mode == st.st_mode && (sx.stx_mask & STATX_TYPE));
            assert(makedev(sx.stx_rdev_major, sx.stx_rdev_minor) == rdev);
            if (ashmem) {
                assert(st.st_mode == (S_IFCHR | 0666) && !st.st_uid && !st.st_gid && !st.st_size);
                assert(!sx.stx_uid && !sx.stx_gid && !sx.stx_size);
                assert(st.st_nlink == 1 && sx.stx_nlink == 1 && st.st_blksize == 4096 && sx.stx_blksize == 4096);
            }
        }
        assert(call(raw, SYS_readlinkat, dev, (long)name, (long)link, sizeof(link)) == -1 && errno == EINVAL);
        if (!block && !ashmem) continue;
        for (int mode : {F_OK, R_OK, W_OK, R_OK | W_OK, X_OK}) {
            auto check = [=](long rc) {
                if (!strcmp(name, "block/dm-1")) {
                    int expected = access(path.c_str(), mode);
                    assert(rc == expected);
                } else if (block && (mode & (W_OK | X_OK))) assert(rc == -1 && errno == ENOENT);
                else if (mode & X_OK) assert(rc == -1 && errno == EACCES);
                else assert(rc == 0);
            };
            if (!raw) check(bionic_access(path.c_str(), mode));
            check(call(raw, SYS_faccessat, dev, (long)name, mode));
            check(call(raw, SYS_faccessat2, dev, (long)name, mode, AT_EACCESS | AT_SYMLINK_NOFOLLOW));
        }
        assert(call(raw, SYS_faccessat2, dev, (long)name, F_OK, -1) == -1 && errno == EINVAL);
        assert(call(raw, SYS_faccessat, dev, (long)name, 8) == -1 && errno == EINVAL);
        assert(call(raw, SYS_newfstatat, dev, (long)name, (long)&st, -1) == -1 && errno == EINVAL);
        assert(call(raw, SYS_statx, dev, (long)name, 0, STATX__RESERVED, (long)&sx) == -1 && errno == EINVAL);
    }
    for (auto bad : {"block/dm-1x", "block/dm-", "block/dm-3", "block/dm-4"})
        assert(call(raw, SYS_newfstatat, dev, (long)bad, (long)&st) == -1 && errno == ENOENT);
    assert(!call(raw, SYS_newfstatat, dev, (long)"block/dm-2", (long)&st) && S_ISREG(st.st_mode));
    assert(call(raw, SYS_openat, dev, (long)"block/dm-0", O_RDONLY) == -1 && errno == ENOENT);
    for (auto path : {"/dev/sailfish", "/vendor/vm-system", "/vendor/odm_dlkm"})
        assert(call(raw, SYS_newfstatat, AT_FDCWD, (long)path, (long)&st) == -1 && errno == ENOENT);
    close(dev);
    assert(!lstat("/dev/hwbinder", &st) && S_ISLNK(st.st_mode));
    assert(!stat("/dev/hwbinder", &st) && st.st_rdev == makedev(1, 3));
    assert(lstat("/dev/ashmem", &st) && errno == ENOENT);
}

static void ashmem_fds(bool raw) {
    // Open through Bionic, then issue both wrapped and inline syscalls
    // against the same descriptor (including in the separate supervisor).
    const long path = (long)"/dev/ashmem";
    assert(call(false, SYS_openat, AT_FDCWD, path, O_DIRECTORY) == -1 && errno == ENOTDIR);
    for (int flags : {O_RDONLY, O_RDONLY | O_CLOEXEC, O_RDWR | O_CLOEXEC}) {
        int fd = call(false, SYS_openat, AT_FDCWD, path, flags);
        assert(fd >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == (flags & O_ACCMODE));
        assert(!!(fcntl(fd, F_GETFD) & FD_CLOEXEC) == !!(flags & O_CLOEXEC));
        if (flags & O_RDWR) assert(!ftruncate(fd, 8192));
        struct stat a{}, b{}, c{};
        assert(!call(raw, SYS_newfstatat, AT_FDCWD, path, (long)&a));
        assert(!call(raw, SYS_fstat, fd, (long)&b, 0));
        assert(!call(raw, SYS_newfstatat, fd, (long)"", (long)&c, AT_EMPTY_PATH));
        for (auto st : {a, b, c}) {
            assert(st.st_mode == (S_IFCHR | 0666) && st.st_rdev == makedev(10, 59));
            assert(st.st_size == 0 && st.st_nlink == 1);
        }
        struct statx sx{};
        assert(!call(raw, SYS_statx, fd, (long)"", AT_EMPTY_PATH, STATX_BASIC_STATS, (long)&sx));
        assert(sx.stx_mode == a.st_mode && makedev(sx.stx_rdev_major, sx.stx_rdev_minor) == a.st_rdev);
        assert(!sx.stx_size && sx.stx_nlink == 1);
        assert(call(raw, SYS_statx, fd, (long)"", AT_EMPTY_PATH, STATX__RESERVED, (long)&sx) < 0 && errno == EINVAL);
        close(fd);
    }
    int file = memfd_create("sd_ashmem_unrelated", MFD_ALLOW_SEALING);
    struct stat st{};
    assert(file >= 0 && !call(raw, SYS_fstat, file, (long)&st, 0) && S_ISREG(st.st_mode));
    close(file);
}

static void battery_views(bool raw) {
    const char *root = "/sys/class/power_supply";
    std::string first = std::string(root) + "/supply-a/type", second = std::string(root) + "/supply-b/type";
    auto lookup = [raw](bool found) {
        int fd = call(raw, SYS_openat, AT_FDCWD, (long)"/sys/class/power_supply/battery/type", O_RDONLY);
        if (!found) { assert(fd == -1 && errno == ENOENT); return; }
        char buf[16];
        assert(fd >= 0 && read(fd, buf, sizeof(buf)) == 8 && !memcmp(buf, "Battery\n", 8));
        close(fd);
    };
    auto publish = [](const std::string &path, const char *type) {
        std::string dir = path.substr(0, path.rfind('/'));
        assert(!mkdir(dir.c_str(), 0755) || errno == EEXIST);
        int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        assert(fd >= 0 && write(fd, type, strlen(type)) == (ssize_t)strlen(type));
        close(fd);
    };
    lookup(false);
    publish(second, "BatteryBackup\n");
    lookup(false);
    publish(first, "Battery\n");
    lookup(true);
    publish(second, "Battery\n");
    lookup(false);
    assert(!unlink(first.c_str()));
    lookup(true);
    assert(!unlink(second.c_str()));
}

static void mount_tree(const std::string &text) {
    std::istringstream lines(text);
    std::map<std::string, unsigned> ids, parents;
    std::set<unsigned> used;
    Names anon;
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        unsigned id, parent;
        std::string dev, root, target;
        assert(fields >> id >> parent >> dev >> root >> target);
        assert(used.insert(id).second);
        ids[target] = id;
        parents[target] = parent;
        if (dev.rfind("0:", 0) == 0) assert(anon.insert(dev).second);
        if (target == "/" || target == "/system") assert(dev == "252:0");
        if (target == "/data") assert(dev == "254:9");
        if (target == "/vendor") assert(dev == "252:2");
        if (target == "/proc") assert(line.find(" 0:18 / /proc rw shared:12 - proc proc rw") != std::string::npos);
    }
    assert(ids.size() == 11 && anon.size() == 7);
    for (const auto &row : parents) assert(used.count(row.second));
    assert(parents.at("/dev/pts") == ids.at("/dev"));
    for (const char *path : {"/proc", "/sys", "/data", "/", "/system", "/vendor"})
        assert(parents.at(path) == ids.at("/"));
    assert(parents.at("/sys/child") == ids.at("/sys"));
    assert(parents.at("/sys/child/nested") == ids.at("/sys/child"));
}

static void proc_views(bool raw) {
    auto read_view = [raw](const char *path) {
        int fd = call(raw, SYS_openat, AT_FDCWD, (long)path, O_RDONLY);
        assert(fd >= 0);
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf));
        assert(n > 0 && n < ssize_t(sizeof(buf)));
        std::string text(buf, n);
        std::string link = "/proc/self/fd/" + std::to_string(fd);
        n = call(raw, SYS_readlinkat, AT_FDCWD, (long)link.c_str(), (long)buf, sizeof(buf));
        assert(n > 0 && std::string(buf, n) == path);
        close(fd);
        return text;
    };
    assert(read_view("/proc/misc") == " 11 fixture\n 59 ashmem\n");
    assert(read_view("/proc/filesystems") == "nodev\tproc\n\text4\nnodev\tnfs_extra\nnodev\tsdcardfs\n");
    auto groups = read_view("/proc/self/cgroup");
    assert(groups == "7:schedtune:/\n6:memory:/\n5:devices:/\n4:freezer:/\n"
                     "3:blkio:/\n2:cpu,cpuacct:/\n1:cpuset:/\n");
    Names seen;
    std::istringstream rows(groups);
    std::string row, controller;
    while (std::getline(rows, row)) {
        assert(row[0] >= '1' && row[0] <= '7' && row[1] == ':' && row.substr(row.size()-2) == ":/");
        std::istringstream names(row.substr(2, row.size()-4));
        while (std::getline(names, controller, ',')) assert(!controller.empty() && seen.insert(controller).second);
    }
    assert(seen.size() == 8);
    auto status = read_view("/proc/self/status");
    assert(status.find("Seccomp_filters:") == std::string::npos);
    assert(status.find("CapInh:\t0000000000000001\nCapPrm:\t0000003fffffffff\nCapEff:\t0000000000000000\n"
                       "CapBnd:\t0000003fffffffff\nCapAmb:\t00000000000000ab\nSeccomp:\t2\nTail:\tok\n") != std::string::npos);
    for (bool info : {false, true}) {
        auto table = read_view(info ? "/proc/self/mountinfo" : "/proc/self/mounts");
        if (info) mount_tree(table);
        assert(table.find("/proc/") == std::string::npos && table.find("overlay") == std::string::npos);
        assert(table.find(info ? " /system ro,relatime - ext4 /dev/block/dm-0 " : "/dev/block/dm-0 /system ext4 ro,") != std::string::npos);
        assert(table.find(info ? " /vendor ro,relatime - ext4 /dev/block/dm-2 " : "/dev/block/dm-2 /vendor ext4 ro,") != std::string::npos);
        assert(table.find(info ? " /storage/emulated rw,nosuid,nodev,noexec - sdcardfs " : " /storage/emulated sdcardfs rw,") != std::string::npos);
    }
}

extern "C" void check_modern_views(int forced) {
    sd_path_sandbox_configure("fixture", "/app-files");
    directory_views();
    SdSeccompAllowRange ranges[24];
    int trap = 0, listener = -1;
    int n = sd_prepare_seccomp_inline_trap(ranges, 24, &trap);
    assert(forced ? n == SD_INLINE_USE_SIGSYS : n > 0);
    bool active = false;
    SdSeccompInlineTrapConfig cfg{ranges, n > 0 ? size_t(n) : 0, !!trap, !!forced, sd_install_sigsys_inline_trap, &active};
    assert(sd_install_app_filesystem_policy(&cfg, &listener) && active == !!forced);
    if (forced) {
        int fd = open("/runtime/guest-raw.bin", O_RDONLY);
        assert(fd >= 0);
        void *code = sd_guest_arena_map(sysconf(_SC_PAGESIZE), PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        assert(code != MAP_FAILED);
        guest_call = reinterpret_cast<GuestCall>(code);
        close(fd);
    } else assert(!sd_start_seccomp_inline_supervisor(listener));
    for (bool raw : {false, true}) {
        devices(raw);
        ashmem_fds(raw);
        battery_views(raw);
        proc_views(raw);
    }
    printf("MODERN_VIEWS=PASS|backend=%s|bionic=ok|devices=ok|proc=ok|directories=ok|ashmem=ok|battery=ok|mounts=ok|cgroup=ok\n",
           forced ? "sigsys" : "user-notif");
}
