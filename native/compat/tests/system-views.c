/* Exercise bootstrap inside a disposable user/mount namespace. Only the
 * synthetic tree is modified. Its /proc/misc is a private fixture mount. */
#define main bootstrap_main
#include "../../host/host-bootstrap.c"
#undef main
#include <assert.h>
#include <spawn.h>
#include <sys/wait.h>

extern int bionic_openat(int, const char *, int, ...);
extern int bionic_execve(const char *, char *const[], char *const[]);
extern __typeof__(posix_spawn) bionic_posix_spawn;
extern __typeof__(posix_spawnp) bionic_posix_spawnp;
extern void install_guest_policy(void);
extern void check_guest_properties(void);
extern void check_data_policy(int all);
extern void check_modern_views(int forced);

static void enter_fixture(const char *root) {
    assert(!unshare(CLONE_NEWNS));
    assert(!mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL));
    assert(!mount(root, root, NULL, MS_BIND, NULL));
    assert(!chdir(root));
    assert(!mount("/proc", "proc", NULL, MS_BIND | MS_REC, NULL));
    assert(!mount("misc", "proc/misc", NULL, MS_BIND, NULL));
    if (!access("filesystems", F_OK))
        assert(!mount("filesystems", "proc/filesystems", NULL, MS_BIND, NULL));
    assert(!mount("/lib", "lib", NULL, MS_BIND, NULL));
    if (access("/lib64", F_OK) == 0) assert(!mount("/lib64", "lib64", NULL, MS_BIND, NULL));
    assert(!syscall(SYS_pivot_root, ".", "."));
    assert(!umount2(".", MNT_DETACH) && !chdir("/"));
    assert(!setenv("ANDROID_ROOT", "/runtime", 1));
}

static void expect_file(const char *path, const char *expected, int use_bionic) {
    int fd = use_bionic ? bionic_openat(AT_FDCWD, path, O_RDONLY) : open(path, O_RDONLY);
    if (fd < 0) perror(path);
    assert(fd >= 0);
    char buf[256] = {0};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n != (ssize_t)strlen(expected) || memcmp(buf, expected, n)) {
        fprintf(stderr, "%s expected [%s] got [%.*s]\n", path, expected, (int)n, buf);
        abort();
    }
}

static void expect_host_loader(void) {
    char *argv[] = {"fixture-tool", NULL};
    char *env[] = {"ANDROID_ROOT=/runtime", "LD_PRELOAD=/runtime/android-libs/libsample.so",
                   "LD_LIBRARY_PATH=/runtime/android-libs/:/runtime/lib:/alias",
                   "BIONIC_LD_LIBRARY_PATH=/runtime/android-libs", "CHECK=kept", NULL};
    const char *path = "/system/bin/fixture-tool";
    assert(!setenv("PATH", "/system/bin", 1));
    install_guest_policy();
    for (int i = 0; i < 3; ++i) {
        pid_t pid;
        if (i == 0) {
            pid = fork();
            assert(pid >= 0);
            if (!pid) {
                bionic_execve(path, argv, env);
                _exit(127);
            }
        } else if (i == 1) {
            assert(!bionic_posix_spawn(&pid, path, NULL, NULL, argv, env));
        } else {
            assert(!bionic_posix_spawnp(&pid, argv[0], NULL, NULL, argv, env));
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        if (status != 0) fprintf(stderr, "launch %d status=%d\n", i, status);
        assert(WIFEXITED(status) && !WEXITSTATUS(status));
    }
}

static void check_storage_child(void) {
    static const char *const paths[] = {
        "/sdcard", "/sdcard/", "/storage", "/storage/",
        "/storage/self/primary", "/storage/emulated/0",
    };
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct stat st;
        for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i)
            if (stat(paths[i], &st) != 0 || !S_ISDIR(st.st_mode))
                _exit(90 + (int)i);
        const char *first = "/storage/emulated/0/.storage-contract";
        const char *alias_file = "/sdcard/.storage-contract";
        const char *renamed = "/sdcard/.storage-contract-renamed";
        const char *final = "/home/art/data/shared/.storage-contract-final";
        int fd = open(first, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0 || write(fd, "ok", 2) != 2 || close(fd) != 0) {
            fprintf(stderr, "storage write/rename failed errno=%d fd=%d\n", errno, fd);
            _exit(100);
        }
        fd = open(alias_file, O_RDONLY | O_CLOEXEC);
        char bytes[3] = {0};
        if (fd < 0 || read(fd, bytes, 2) != 2 || close(fd) != 0 || memcmp(bytes, "ok", 2) != 0 ||
            rename(first, renamed) != 0) {
            fprintf(stderr, "storage alias read/rename failed errno=%d fd=%d bytes=%s\n", errno, fd, bytes);
            _exit(100);
        }
        fd = open("/home/art/data/shared/.storage-contract-renamed", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read(fd, bytes, 2) != 2 || close(fd) != 0 || memcmp(bytes, "ok", 2) != 0 ||
            rename("/home/art/data/shared/.storage-contract-renamed", final) != 0) {
            fprintf(stderr, "storage reopen/cleanup failed errno=%d fd=%d bytes=%s\n", errno, fd, bytes);
            _exit(101);
        }
        fd = open("/storage/emulated/0/.storage-contract-final", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read(fd, bytes, 2) != 2 || close(fd) != 0 || memcmp(bytes, "ok", 2) != 0 ||
            unlink("/sdcard/.storage-contract-final") != 0)
            _exit(101);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void expect_same_inode(const char *path, const struct stat *expected) {
    struct stat actual;
    assert(!stat(path, &actual));
    assert(actual.st_dev == expected->st_dev && actual.st_ino == expected->st_ino);
}

int main(int argc, char **argv) {
    assert(argc == 4);
    enter_fixture(argv[1]);
    if (!strcmp(argv[3], "modern")) {
        int forced = atoi(argv[2]);
        FILE *fp = fopen("/status", "w");
        assert(fp);
        fprintf(fp, "Name:\tfixture\nTgid:\t%d\nCapInh:\t0000004000000001\nCapPrm:\tffffffffffffffff\n"
                    "CapEff:\t0000010000000000\nCapBnd:\t000001ffffffffff\nCapAmb:\t00000080000000AB\n"
                    "Seccomp:\t2\n%sTail:\tok\n", getpid(), forced ? "" : "Seccomp_filters:\t3\n");
        assert(!fclose(fp));
        for (const char **name = (const char *[]){"status", "mounts", "mountinfo", "cgroup", NULL};
             *name; ++name) {
            char path[64];
            snprintf(path, sizeof(path), "/proc/self/%s", *name);
            assert(!mount(*name, path, NULL, MS_BIND, NULL));
        }
        check_modern_views(forced);
        return 0;
    }
    if (!strcmp(argv[3], "data")) {
        struct stat before, key, vendor, de;
        assert(!stat("/home/art/apps/fixture.own/data", &before));
        assert(!stat("/home/art/apps/fixture.own/data/key", &key));
        assert(!stat("/data/vendor", &vendor) && !stat("/data/vendor_de", &de));
        char *args[] = {"bootstrap", argv[2], "fixture.own"};
        const char *scope = app_data_scope(3, args);
        setup_android_namespace("/runtime", 0, scope);
        if (!strcmp(argv[2], "--manager")) {
            assert(!scope && !access("/data/host-private", F_OK));
            assert(access("/data/user", F_OK) == -1 && errno == ENOENT);
        } else {
            assert(scope && access("/data/host-private", F_OK) == -1 && errno == ENOENT);
            expect_same_inode("/data/vendor", &vendor);
            expect_same_inode("/data/vendor_de", &de);
            expect_same_inode("/data/user/0/fixture.own", &before);
            expect_same_inode("/data/data/fixture.own/key", &key);
            char target[64] = {0};
            assert(readlink("/data/data", target, sizeof(target)) == 12 && !strcmp(target, "/data/user/0"));
            const char *dirs[] = {"/data", "/data/user", "/data/user/0", NULL};
            for (int i = 0; dirs[i]; ++i) {
                struct stat st;
                assert(!stat(dirs[i], &st) && S_ISDIR(st.st_mode));
                assert(!(st.st_uid | st.st_gid) && (st.st_mode & 0777) == 0711);
            }
            assert(access("/data/user/0/fixture.link", F_OK) && access("/data/user/0/fixture.empty", F_OK));
            assert(access("/data/user/0/.invalid", F_OK));
            check_data_policy(strcmp(argv[2], "--package") != 0);
        }
        printf("APP_DATA=PASS|role=%s|inode=preserved\n", argv[2]);
        return 0;
    }
    if (!strcmp(argv[3], "storage")) {
        struct stat system_before, vendor_before, binder_before, shared, sdcard_before, guest, node;
        assert(!lstat("/system", &system_before) && !lstat("/vendor", &vendor_before));
        int direct_system = S_ISDIR(system_before.st_mode);
        int direct_vendor = S_ISDIR(vendor_before.st_mode);
        assert(needs_non_halium_android_ns());
        assert(!stat("/home/art/data/shared", &shared) && S_ISDIR(shared.st_mode));
        assert(!stat("/opt/saildroid/device-props/vendor-build.prop", &guest));
        assert(!stat("/dev/binder", &binder_before) && S_ISCHR(binder_before.st_mode));
        const char *variants[] = {"/vendor/sku_build.prop", "/vendor/sku.build.prop", NULL};
        for (int i = 0; variants[i]; ++i) expect_file(variants[i], "host", 0);
        if (direct_system) {
            assert(lstat("/sdcard", &sdcard_before) == 0);
            assert(stat("/sdcard", &sdcard_before) != 0);
        }
        setup_android_namespace("/runtime", 1, NULL);
        if (direct_system)
            expect_same_inode("/system", &system_before);
        if (direct_vendor)
            expect_same_inode("/vendor", &vendor_before);
        else
            expect_file("/android/vendor/build.prop", "host", 0);
        expect_same_inode("/dev/binder", &binder_before);
        expect_same_inode("/dev/hwbinder", &binder_before);
        expect_same_inode("/storage/emulated/0", &shared);
        expect_same_inode("/storage/self/primary", &shared);
        expect_same_inode("/sdcard", &shared);
        assert(storage_layout_ready());
        char canonical[PATH_MAX];
        assert(realpath("/sdcard", canonical) && !strcmp(canonical, "/storage/emulated/0"));
        expect_file("/system/build.prop", direct_system ? "guest" : "guest-system", 0);
        expect_file("/vendor/build.prop", "guest-vendor", 0);
        expect_file("/system/vendor/build.prop", "guest-vendor", 0);
        assert(!lstat("/vendor", &node) && S_ISDIR(node.st_mode));
        assert(!lstat("/vendor/alias", &node) && S_ISLNK(node.st_mode));
        expect_file("/vendor/alias", "retained", 0);
        assert(!stat("/vendor/build.prop", &node) && (node.st_mode & 0777) == 0644);
        expect_same_inode("/vendor/build.prop", &guest);
        expect_same_inode("/system/vendor/build.prop", &guest);
        struct statvfs props;
        assert(!statvfs("/system/build.prop", &props) && (props.f_flag & ST_RDONLY));
        assert(!statvfs("/vendor/build.prop", &props) && (props.f_flag & ST_RDONLY));
        expect_file("/vendor/lib64/fixture", "driver", 0);
        expect_file("/vendor/egl/fixture", "driver", 0);
        for (int i = 0; variants[i]; ++i) {
            if (direct_vendor) expect_file(variants[i], "host", 0);
            else assert(lstat(variants[i], &node) == -1 && errno == ENOENT);
        }
        expect_file("/vendor/dir_build.prop/sku_build.prop", "retained", 0);
        expect_file("/system/lib64/fixture", "driver", 0);
        expect_file("/system/system_ext/lib64/fixture", "driver", 0);
        expect_file("/system/apex/runtime/lib64/fixture", "driver", 0);
        expect_file("/apex/runtime/lib64/fixture", "driver", 0);
        expect_file("/system/system_ext/etc/build.prop", "host", 0);
        expect_file("/system/product/etc/build.prop", "host", 0);
        expect_file("/odm/etc/build.prop", "host", 0);
        printf("GUEST_PROPS=PASS|layout=%s|vendor=0644|alias=verified\n", argv[2]);
        check_storage_child();
        puts("STORAGE_LAYOUT=PASS");
        check_guest_properties();
        printf("EXTRA_PROPS=PASS|layout=%s|bionic=ok|inline=ok|child=ok\n", argv[2]);
        return 0;
    }
    int complete = !strcmp(argv[2], "complete");
    int linked = strcmp(argv[2], "absent") != 0;
    int invalid = !strcmp(argv[2], "minimal");
    assert(needs_non_halium_android_ns());
    expect_file("/proc/misc", argv[3], 1);
    const char *fs_table = sd_api28_kernel_view() ? "\text4\nnodev\tproc\nnodev\tsdcardfs\n"
                                                   : "nodev\toverlay\n\text4\nnodev\tproc\n";
    expect_file("/proc/filesystems", fs_table, 1);
    expect_file("/system/framework/framework.jar", complete ? "host" : "framework.jar", 1);
    if (!invalid) {
        expect_file("/system/bin/pm", "private", 1);
        expect_file("/system/bin/touch", "private", 1);
    }
    setup_android_namespace("/runtime", 1, NULL);
    expect_file("/proc/misc", argv[3], 0);
    expect_file("/proc/filesystems", fs_table, 0);
    struct stat st;
    struct statvfs fs;
    assert(!lstat("/system/app", &st) && S_ISDIR(st.st_mode));
    if (complete) {
        expect_file("/system/app/kept", "host", 0);
        expect_file("/system/framework/framework.jar", "host", 0);
    } else {
        assert(st.st_uid == 0 && st.st_gid == 0 && (st.st_mode & 0777) == 0755);
        assert(!statvfs("/system/app", &fs) && (fs.f_flag & ST_RDONLY));
        const char *names[] = {"framework.jar", "ext.jar", "core-oj.jar", "core-libart.jar",
                               "bouncycastle.jar", "okhttp.jar", "apache-xml.jar", "core-junit.jar",
                               "framework-res.apk", NULL};
        for (int i = 0; names[i]; ++i) {
            char path[128];
            snprintf(path, sizeof(path), "/system/framework/%s", names[i]);
            expect_file(path, names[i], 0);
            assert(!statvfs(path, &fs) && (fs.f_flag & ST_RDONLY));
        }
    }
    if (linked && !invalid) {
        expect_file("/system/framework/extra.jar", "host", 0);
        expect_file("/system/framework/sub/kept", "host", 0);
        expect_host_loader();
    }
    expect_file("/system/bin/sh", "shell", 0);
    expect_file("/system/bin/getprop", "private", 0);
    if (invalid) {
        assert(lstat("/system/bin/pm", &st) < 0 && errno == ENOENT);
        assert(lstat("/system/bin/touch", &st) < 0 && errno == ENOENT);
    } else {
        expect_file("/system/bin/pm", "private", 0);
        expect_file("/system/bin/touch", "private", 0);
    }
    printf("SYSTEM_VIEWS=PASS|layout=%s\n", argv[2]);
}
