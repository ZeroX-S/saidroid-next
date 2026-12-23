#ifndef SD_RUNTIME_VIRTUAL_FILES_H
#define SD_RUNTIME_VIRTUAL_FILES_H

#include <sys/types.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* Decimal components for procfs paths, including inside SIGSYS. */
static inline char *sd_append_id(char *p, unsigned id) {
    char tmp[10];
    unsigned n = 0;
    do { tmp[n++] = '0' + id % 10; } while ((id /= 10));
    while (n) *p++ = tmp[--n];
    *p = '\0';
    return p;
}

static inline void sd_proc_fd_path(char *buf, int fd) {
    sd_append_id(stpcpy(buf, "/proc/self/fd/"), fd);
}

#define SD_APP_PROCESS "/system/bin/app_process64"
int sd_guest_exe_link(const char *path, pid_t owner, pid_t tid);
size_t sd_local_view_path(int dirfd, const char *path, char *out);
const char *sd_inline_remap(const char *path, char *out, int write, int framework);
int sd_open_local_proc_view(const char *path, int flags);
void sd_prepare_local_proc_view(void);
enum { SD_PROP_SYSTEM, SD_PROP_VENDOR, SD_PROP_COUNT };
static const char *const sd_prop_paths[] = {"/system/build.prop", "/vendor/build.prop"};

static inline int sd_prop_index(const char *path) {
    if (path && !strcmp(path, "/system/vendor/build.prop")) return SD_PROP_VENDOR;
    if (path) for (int i = 0; i < SD_PROP_COUNT; ++i)
        if (!strcmp(path, sd_prop_paths[i])) return i;
    return -1;
}

__attribute__((visibility("hidden")))
int sd_is_hidden_halium_extra_build_prop(const char *norm, size_t norm_len);

static inline void sd_prop_metadata(struct stat *st) {
    st->st_uid = st->st_gid = 0;
    st->st_mode = S_IFREG | 0644;
}

static inline void sd_prop_metadata_x(struct statx *st) {
    st->stx_uid = st->stx_gid = 0;
    st->stx_mode = S_IFREG | 0644;
}

void sd_ashmem_fixup_stat(int fd, struct stat *st);

/* Use the same identity test for libc, USER_NOTIF and SIGSYS. */
static inline void sd_ashmem_fixup_statx(const struct stat *st, struct statx *sx) {
    sx->stx_mode = st->st_mode;
    sx->stx_nlink = st->st_nlink;
    sx->stx_size = st->st_size;
    sx->stx_rdev_major = major(st->st_rdev);
    sx->stx_rdev_minor = minor(st->st_rdev);
    sx->stx_mask |= STATX_TYPE | STATX_MODE | STATX_NLINK | STATX_SIZE;
}

void sd_fixup_prop_stat(struct stat *st);
int sd_prepare_prop_snapshot(int index);

static inline int sd_flags_imply_write(int flags) {
    return !(flags & O_PATH) && ((flags & O_ACCMODE) != O_RDONLY ||
           (flags & (O_CREAT | O_TRUNC)) || (flags & O_TMPFILE) == O_TMPFILE);
}

static inline int sd_valid_stat_flags(int flags) {
    return !(flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT));
}

/* Borrowed process-lifetime snapshot. The supervisor receives the same
 * inode via SCM_RIGHTS. Each open gets an independent file description. */
int sd_prepare_runtime_build_prop(void);
int sd_build_prop_ready(int fd);
int sd_reopen_snapshot(int fd, int flags);
int sd_build_prop_access(int mode, int flags);
int sd_maybe_open_runtime_build_prop(const char *path, int flags);

#define SD_NOT_VIRTUAL (-2)
/* Only metadata operations. Never expose a substitute device to open(2). */
enum sd_device_op { SD_DEV_STAT, SD_DEV_STATX, SD_DEV_ACCESS, SD_DEV_READLINK };
__attribute__((visibility("hidden")))
int sd_device_query(const char *path, enum sd_device_op op, int flags, unsigned mode_or_mask, void *out);
int sd_open_task_status(const char *path, int flags, pid_t owner);
int sd_maybe_open_proc_view(const char *path, int flags);
int sd_maybe_filter_proc_maps_openat(int dirfd, const char *path, int flags, int fd);
int sd_maybe_filter_proc_mounts_openat(int dirfd, const char *path, int flags, int fd);
const char *sd_sanitize_fd_readlink_target(const char *target, size_t len);
/* Only for capacity queries. Do not use for directory traversal or file I/O. */
__attribute__((visibility("hidden"))) const char *sd_storage_root(const char *path);
size_t sd_resolve_view_path(pid_t tid, int dirfd, const char *path, char *out, size_t cap);

#endif
