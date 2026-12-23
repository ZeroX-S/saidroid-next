/* Exercise the actual bootstrap decision and file writer with simulated
 * namespace operations. No mount privileges or host UTS changes are needed. */
#define main bootstrap_main
#include "../../host/host-bootstrap.c"
#undef main
#include <assert.h>

static const char *release;
static unsigned binds, namespaces, hostname_set, remounts;
static unsigned tables;

int __wrap_uname(struct utsname *u) {
    memset(u, 0, sizeof(*u));
    strcpy(u->sysname, "Linux");
    strcpy(u->release, release);
    strcpy(u->version, "#12 SMP PREEMPT Tue Jan 1");
    strcpy(u->nodename, "original");
    return 0;
}

int __wrap_unshare(int flags) {
    namespaces |= flags;
    return 0;
}

int __wrap_sethostname(const char *name, size_t len) {
    assert((namespaces & CLONE_NEWUTS) && len == 9 && !memcmp(name, "localhost", len));
    ++hostname_set;
    return 0;
}

int __wrap_setdomainname(const char *name, size_t len) {
    assert((namespaces & CLONE_NEWUTS) && name && len);
    return 0;
}

int __wrap_umount2(const char *path, int flags) {
    assert(strstr(path, "/mntroot") && flags == MNT_DETACH);
    return 0;
}

int __real_lstat(const char *, struct stat *);
int __wrap_lstat(const char *path, struct stat *st) {
    int rc = __real_lstat(path, st);
    if (!rc && S_ISDIR(st->st_mode)) st->st_uid = 0;
    return rc;
}

int __wrap_mount(const char *src, const char *dst, const char *type,
                 unsigned long flags, const void *data) {
    (void)type;
    (void)data;
    assert(namespaces & CLONE_NEWNS);
    if (!(flags & MS_BIND)) return 0;
    if (flags & MS_REMOUNT) {
        assert(flags & MS_RDONLY);
        ++remounts;
        return 0;
    }
    if (!strcmp(dst, "/proc/misc") || !strcmp(dst, "/proc/filesystems")) {
        char expected[SD_PROC_MISC_CAP], actual[SD_PROC_MISC_CAP];
        size_t len;
        assert(!strcmp(dst, "/proc/misc") ? sd_read_filtered_misc(expected, &len)
                                         : sd_read_filtered_filesystems(expected, &len));
        FILE *fp = fopen(src, "r");
        assert(fp && fread(actual, 1, sizeof(actual), fp) == len && !memcmp(actual, expected, len));
        fclose(fp);
        ++tables;
        return 0;
    }
    const char *expected[] = {"Linux version 4.14.180 #12 SMP PREEMPT Tue Jan 1\n",
                              "4.14.180\n", "#12 SMP PREEMPT Tue Jan 1\n", "localhost\n"};
    if (strtoul(release, NULL, 10) >= 5) {
        expected[0] = "Linux version 4.14.180 " SD_API28_KERNEL_TOOLCHAIN " " SD_API28_KERNEL_VERSION "\n";
        expected[2] = SD_API28_KERNEL_VERSION "\n";
    }
    assert(binds < 4 && !strcmp(dst, sd_kernel_files[binds]));
    FILE *f = fopen(src, "r");
    char actual[256];
    assert(f && fgets(actual, sizeof(actual), f) && fgetc(f) == EOF);
    assert(!strcmp(actual, expected[binds]));
    fclose(f);
    ++binds;
    return 0;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    release = argv[2];
    setup_android_namespace(argv[1], 0, NULL);
    if (!strcmp(release, "4.9.124")) {
        assert(!namespaces && !binds && !hostname_set);
    } else {
        char table[SD_PROC_MISC_CAP];
        size_t len;
        unsigned expected = sd_read_filtered_misc(table, &len);
        expected += sd_read_filtered_filesystems(table, &len);
        assert(tables == expected && binds == 4 && remounts == 4 + tables && hostname_set == 1);
    }
    printf("BOOTSTRAP_VIEWS=PASS|release=%s|binds=%u\n", release, binds);
}
