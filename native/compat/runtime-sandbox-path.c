#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Tier-2 Filesystem Path Sandbox (Linux 4.9 - 5.12 fallback when Landlock LSM
 * is unavailable, plus defense-in-depth alongside Landlock on Linux >= 5.13).
 *
 * Blocks Android app access to sensitive Sailfish OS user directories
 * (~/.ssh, ~/.gnupg, ~/.local/share/system, ~/.config/jolla, ~/.mozilla)
 * and other Android applications' private data directories.
 * Exempts org.saildroid.manager and supports SAILDROID_DISABLE_PATH_SANDBOX=1. */

static pthread_mutex_t g_sandbox_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_sandbox_initialized = 0;
static int g_sandbox_enabled = 0;
static char g_package[256];
static char g_apps_root[PATH_MAX];
static char g_apps_root_real[PATH_MAX];
static char g_home[PATH_MAX];
static char g_home_real[PATH_MAX];
static char g_xdg_runtime[PATH_MAX];
static char g_xdg_runtime_real[PATH_MAX];
static bool (*g_font_override_fn)(char **) = NULL;

void sd_path_sandbox_set_font_override(bool (*fn)(char **)) {
    pthread_mutex_lock(&g_sandbox_lock);
    g_font_override_fn = fn;
    pthread_mutex_unlock(&g_sandbox_lock);
}

static void strip_trailing_slashes(char *buf) {
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') {
        buf[--n] = '\0';
    }
}

static void resolve_real_copy(const char *src, char *dst, size_t cap) {
    dst[0] = '\0';
    if (!src || src[0] != '/') return;
    char tmp[PATH_MAX];
    if (realpath(src, tmp) != NULL) {
        snprintf(dst, cap, "%s", tmp);
        strip_trailing_slashes(dst);
    }
}

static void derive_apps_root(const char *data_dir, const char *pkg, char *out, size_t cap) {
    out[0] = '\0';
    if (!data_dir || data_dir[0] != '/' || !pkg || !pkg[0]) {
        snprintf(out, cap, "/home/art/apps");
        return;
    }
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", data_dir);
    strip_trailing_slashes(copy);
    /* Expected layout: <apps_root>/<pkg>/data */
    char *last = strrchr(copy, '/');
    if (last && last != copy) {
        *last = '\0';
        char *pkg_slash = strrchr(copy, '/');
        if (pkg_slash && strcmp(pkg_slash + 1, pkg) == 0 && pkg_slash != copy) {
            *pkg_slash = '\0';
            snprintf(out, cap, "%s", copy);
            return;
        }
    }
    snprintf(out, cap, "/home/art/apps");
}

static void load_from_env_locked(void) {
    if (g_sandbox_initialized) return;
    g_sandbox_initialized = 1;
    g_sandbox_enabled = 0;
    g_package[0] = '\0';
    g_apps_root[0] = '\0';
    g_home[0] = '\0';

    const char *disabled = getenv("SAILDROID_DISABLE_PATH_SANDBOX");
    if (disabled && disabled[0] == '1') return;

    const char *pkg = getenv("SAILDROID_SANDBOX_PACKAGE");
    if (!pkg || !pkg[0]) pkg = getenv("SAILDROID_PACKAGE");
    if (!pkg || !pkg[0] || strcmp(pkg, "org.saildroid.manager") == 0) return;

    const char *data_dir = getenv("SAILDROID_SANDBOX_DATA");
    if (!data_dir || !data_dir[0]) data_dir = getenv("SAILDROID_DATA_DIR");
    const char *home = getenv("HOME");

    snprintf(g_package, sizeof(g_package), "%s", pkg);
    derive_apps_root(data_dir, pkg, g_apps_root, sizeof(g_apps_root));
    resolve_real_copy(g_apps_root, g_apps_root_real, sizeof(g_apps_root_real));
    if (home && home[0] == '/') {
        snprintf(g_home, sizeof(g_home), "%s", home);
        strip_trailing_slashes(g_home);
        resolve_real_copy(g_home, g_home_real, sizeof(g_home_real));
    } else {
        g_home_real[0] = '\0';
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] == '/') {
        snprintf(g_xdg_runtime, sizeof(g_xdg_runtime), "%s", xdg);
        strip_trailing_slashes(g_xdg_runtime);
        resolve_real_copy(g_xdg_runtime, g_xdg_runtime_real, sizeof(g_xdg_runtime_real));
    } else {
        g_xdg_runtime[0] = '\0';
        g_xdg_runtime_real[0] = '\0';
    }
    g_sandbox_enabled = 1;
}

void sd_path_sandbox_configure(const char *package_name, const char *app_data_dir) {
    pthread_mutex_lock(&g_sandbox_lock);
    g_sandbox_initialized = 1;
    g_sandbox_enabled = 0;
    g_package[0] = '\0';
    g_apps_root[0] = '\0';
    g_apps_root_real[0] = '\0';
    g_home[0] = '\0';
    g_home_real[0] = '\0';
    g_xdg_runtime[0] = '\0';
    g_xdg_runtime_real[0] = '\0';

    const char *disabled = getenv("SAILDROID_DISABLE_PATH_SANDBOX");
    if ((!disabled || disabled[0] != '1') && package_name && package_name[0] &&
        strcmp(package_name, "org.saildroid.manager") != 0) {
        snprintf(g_package, sizeof(g_package), "%s", package_name);
        derive_apps_root(app_data_dir, package_name, g_apps_root, sizeof(g_apps_root));
        resolve_real_copy(g_apps_root, g_apps_root_real, sizeof(g_apps_root_real));
        const char *home = getenv("HOME");
        if (home && home[0] == '/') {
            snprintf(g_home, sizeof(g_home), "%s", home);
            strip_trailing_slashes(g_home);
            resolve_real_copy(g_home, g_home_real, sizeof(g_home_real));
        }
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        if (xdg && xdg[0] == '/') {
            snprintf(g_xdg_runtime, sizeof(g_xdg_runtime), "%s", xdg);
            strip_trailing_slashes(g_xdg_runtime);
            resolve_real_copy(g_xdg_runtime, g_xdg_runtime_real, sizeof(g_xdg_runtime_real));
        }
        g_sandbox_enabled = 1;
    }
    pthread_mutex_unlock(&g_sandbox_lock);
}

static int path_is_prefix(const char *path, const char *prefix) {
    if (!path || !prefix || !prefix[0]) return 0;
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) return 0;
    return path[plen] == '\0' || path[plen] == '/';
}

/* Lexically collapse //, /./, and /../ into a canonical absolute path. Fail-closed on overflow. */
static int normalize_lexical(const char *input, char *out, size_t cap) {
    if (!input || !input[0] || cap < 2) return 0;
    char combined[PATH_MAX * 2];
    int written;
    if (input[0] == '/') {
        written = snprintf(combined, sizeof(combined), "%s", input);
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        written = snprintf(combined, sizeof(combined), "%s/%s", cwd, input);
    }
    if (written <= 0 || (size_t)written >= sizeof(combined)) return 0;

    const char *parts[256];
    size_t lens[256];
    size_t depth = 0;
    const char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (depth > 0) depth--;
            continue;
        }
        if (depth >= 256) return 0;
        parts[depth] = start;
        lens[depth] = len;
        depth++;
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 1;
    }
    size_t pos = 0;
    for (size_t i = 0; i < depth; ++i) {
        if (pos + 1 + lens[i] + 1 >= cap) return 0;
        out[pos++] = '/';
        memcpy(out + pos, parts[i], lens[i]);
        pos += lens[i];
    }
    out[pos] = '\0';
    return 1;
}

static int check_blocked_normalized(const char *norm, const char *home, const char *home_real,
                                    const char *apps_root, const char *apps_root_real,
                                    const char *xdg, const char *xdg_real,
                                    const char *pkg, int is_write) {
    static const char *const kSensitiveSubs[] = {
        "/.ssh",
        "/.gnupg",
        "/.local/share/system",
        "/.config/jolla",
        "/.mozilla",
    };

    const char *homes[3] = {home, home_real, "/home/defaultuser"};
    for (int h = 0; h < 3; ++h) {
        if (!homes[h] || homes[h][0] != '/') continue;
        for (size_t i = 0; i < sizeof(kSensitiveSubs) / sizeof(kSensitiveSubs[0]); ++i) {
            char blocked[PATH_MAX];
            int n = snprintf(blocked, sizeof(blocked), "%s%s", homes[h], kSensitiveSubs[i]);
            if (n > 0 && (size_t)n < sizeof(blocked) && path_is_prefix(norm, blocked)) return 1;
        }
    }

    /* Block foreign Android app private data directories:
     * <apps_root>/<other_pkg>/data or <apps_root>/<other_pkg>/device-protected. */
    const char *roots[3] = {apps_root, apps_root_real, "/home/art/apps"};
    for (int r = 0; r < 3; ++r) {
        const char *root = roots[r];
        if (!root || root[0] != '/') continue;
        size_t rlen = strlen(root);
        if (strncmp(norm, root, rlen) == 0 && norm[rlen] == '/') {
            const char *rest = norm + rlen + 1;
            const char *slash = strchr(rest, '/');
            if (slash) {
                size_t other_len = (size_t)(slash - rest);
                if (other_len > 0 &&
                    (other_len != strlen(pkg) || strncmp(rest, pkg, other_len) != 0)) {
                    const char *sub = slash + 1;
                    if (path_is_prefix(sub, "data") ||
                        path_is_prefix(sub, "device-protected")) {
                        return 1;
                    }
                }
            }
        }
    }

    if (is_write) {
        /* Block untrusted writes to shared intent registry (P0-3). */
        if (path_is_prefix(norm, "/home/art/data/shared-registry")) return 1;
        /* Block untrusted writes to manager-owned session registry (P0-1). */
        const char *xdgs[2] = {xdg, xdg_real};
        for (int x = 0; x < 2; ++x) {
            if (!xdgs[x] || xdgs[x][0] != '/') continue;
            char sess[PATH_MAX];
            int n = snprintf(sess, sizeof(sess), "%s/saildroid/sessions", xdgs[x]);
            if (n > 0 && (size_t)n < sizeof(sess) && path_is_prefix(norm, sess)) return 1;
            /* Also block writing session json directly at root of $XDG_RUNTIME_DIR/saildroid */
            char rt_root[PATH_MAX];
            n = snprintf(rt_root, sizeof(rt_root), "%s/saildroid", xdgs[x]);
            if (n > 0 && (size_t)n < sizeof(rt_root) &&
                strncmp(norm, rt_root, (size_t)n) == 0 && norm[n] == '/') {
                const char *rest = norm + n + 1;
                if (strchr(rest, '/') == NULL) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int sd_path_sandbox_allowed_impl(const char *path, int is_write) {
    if (!path || !path[0]) return 1;

    char pkg[256], apps_root[PATH_MAX], apps_root_real[PATH_MAX];
    char home[PATH_MAX], home_real[PATH_MAX], xdg[PATH_MAX], xdg_real[PATH_MAX];
    int enabled = 0;
    pthread_mutex_lock(&g_sandbox_lock);
    load_from_env_locked();
    enabled = g_sandbox_enabled;
    if (enabled) {
        memcpy(pkg, g_package, sizeof(pkg));
        memcpy(apps_root, g_apps_root, sizeof(apps_root));
        memcpy(apps_root_real, g_apps_root_real, sizeof(apps_root_real));
        memcpy(home, g_home, sizeof(home));
        memcpy(home_real, g_home_real, sizeof(home_real));
        memcpy(xdg, g_xdg_runtime, sizeof(xdg));
        memcpy(xdg_real, g_xdg_runtime_real, sizeof(xdg_real));
    }
    pthread_mutex_unlock(&g_sandbox_lock);
    if (!enabled) return 1;

    char norm[PATH_MAX];
    norm[0] = '\0';
    if (!normalize_lexical(path, norm, sizeof(norm))) {
        /* Fail-closed on un-normalizable or overly long paths. */
        return 0;
    }
    if (check_blocked_normalized(norm, home, home_real, apps_root, apps_root_real, xdg, xdg_real, pkg, is_write)) {
        return 0;
    }

    /* Resolve symlinks on target (or parent for O_CREAT) to defeat symlink escapes. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        if (check_blocked_normalized(resolved, home, home_real, apps_root, apps_root_real, xdg, xdg_real, pkg, is_write)) {
            return 0;
        }
    } else if (norm[0] == '/') {
        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", norm);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            if (realpath(parent, resolved) != NULL) {
                char full[PATH_MAX];
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n <= 0 || (size_t)n >= sizeof(full)) return 0;
                if (check_blocked_normalized(full, home, home_real, apps_root, apps_root_real, xdg, xdg_real, pkg, is_write)) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

int sd_path_sandbox_allowed(const char *path) {
    return sd_path_sandbox_allowed_impl(path, 0);
}

int sd_path_sandbox_allowed_write(const char *path) {
    return sd_path_sandbox_allowed_impl(path, 1);
}

static int flags_imply_write(int flags) {
    int acc = flags & O_ACCMODE;
    if (acc == O_WRONLY || acc == O_RDWR) return 1;
    if (flags & (O_CREAT | O_TRUNC | O_APPEND)) return 1;
    return 0;
}

static int fopen_mode_implies_write(const char *mode) {
    if (!mode) return 0;
    for (const char *p = mode; *p; ++p) {
        if (*p == 'w' || *p == 'a' || *p == '+') return 1;
    }
    return 0;
}

static int sd_openat_check_mode(int dirfd, const char *pathname, int is_write) {
    if (!pathname || !pathname[0]) return 1;
    if (pathname[0] == '/' || dirfd == AT_FDCWD) {
        return sd_path_sandbox_allowed_impl(pathname, is_write);
    }
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) {
        /* Fail-closed when dirfd cannot be resolved under an active sandbox. */
        int enabled = 0;
        pthread_mutex_lock(&g_sandbox_lock);
        load_from_env_locked();
        enabled = g_sandbox_enabled;
        pthread_mutex_unlock(&g_sandbox_lock);
        return enabled ? 0 : 1;
    }
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int len = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, pathname);
    if (len <= 0 || (size_t)len >= sizeof(combined)) {
        return 0;
    }
    return sd_path_sandbox_allowed_impl(combined, is_write);
}

static bool apply_font_override(char **path) {
    bool (*fn)(char **) = NULL;
    pthread_mutex_lock(&g_sandbox_lock);
    fn = g_font_override_fn;
    pthread_mutex_unlock(&g_sandbox_lock);
    if (fn) return fn(path);
    return false;
}

int bionic_open(char *pathname, int flags, ...) {
    char *target = pathname;
    bool free_path = apply_font_override(&target);
    if (!sd_path_sandbox_allowed_impl(target, flags_imply_write(flags))) {
        if (free_path) free(target);
        errno = EACCES;
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = open(target, flags, mode);
    } else {
        fd = open(target, flags);
    }
    if (free_path) free(target);
    return fd;
}

int bionic_open64(char *pathname, int flags, ...) {
    char *target = pathname;
    bool free_path = apply_font_override(&target);
    if (!sd_path_sandbox_allowed_impl(target, flags_imply_write(flags))) {
        if (free_path) free(target);
        errno = EACCES;
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = open(target, flags, mode);
    } else {
        fd = open(target, flags);
    }
    if (free_path) free(target);
    return fd;
}

int bionic___open_2(char *pathname, int flags) {
    return bionic_open(pathname, flags);
}

int bionic_openat(int dirfd, const char *pathname, int flags, ...) {
    char *target = (char *)pathname;
    bool free_path = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/')) && apply_font_override(&target);
    if (!sd_openat_check_mode(dirfd, target, flags_imply_write(flags))) {
        if (free_path) free(target);
        errno = EACCES;
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = openat(dirfd, target, flags, mode);
    } else {
        fd = openat(dirfd, target, flags);
    }
    if (free_path) free(target);
    return fd;
}

int bionic_openat64(int dirfd, const char *pathname, int flags, ...) {
    char *target = (char *)pathname;
    bool free_path = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/')) && apply_font_override(&target);
    if (!sd_openat_check_mode(dirfd, target, flags_imply_write(flags))) {
        if (free_path) free(target);
        errno = EACCES;
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = openat(dirfd, target, flags, mode);
    } else {
        fd = openat(dirfd, target, flags);
    }
    if (free_path) free(target);
    return fd;
}

int bionic___openat_2(int dirfd, const char *pathname, int flags) {
    return bionic_openat(dirfd, pathname, flags);
}

FILE *bionic_fopen(char *pathname, const char *mode) {
    char *target = pathname;
    bool free_path = apply_font_override(&target);
    if (!sd_path_sandbox_allowed_impl(target, fopen_mode_implies_write(mode))) {
        if (free_path) free(target);
        errno = EACCES;
        return NULL;
    }
    FILE *f = fopen(target, mode);
    if (free_path) free(target);
    return f;
}

FILE *bionic_fopen64(char *pathname, const char *mode) {
    return bionic_fopen(pathname, mode);
}

FILE *bionic_freopen(const char *pathname, const char *mode, FILE *stream) {
    if (pathname) {
        char *target = (char *)pathname;
        bool free_path = apply_font_override(&target);
        if (!sd_path_sandbox_allowed_impl(target, fopen_mode_implies_write(mode))) {
            if (free_path) free(target);
            errno = EACCES;
            return NULL;
        }
        FILE *f = freopen(target, mode, stream);
        if (free_path) free(target);
        return f;
    }
    return freopen(pathname, mode, stream);
}

FILE *bionic_freopen64(const char *pathname, const char *mode, FILE *stream) {
    return bionic_freopen(pathname, mode, stream);
}

DIR *bionic_opendir(const char *name) {
    if (!sd_path_sandbox_allowed(name)) {
        errno = EACCES;
        return NULL;
    }
    return opendir(name);
}

int bionic_scandir(const char *dir, struct dirent ***namelist,
                   int (*selector)(const struct dirent *),
                   int (*cmp)(const struct dirent **, const struct dirent **)) {
    if (!sd_path_sandbox_allowed(dir)) {
        errno = EACCES;
        return -1;
    }
    return scandir(dir, namelist, selector, cmp);
}

int bionic_scandir64(const char *dir, struct dirent ***namelist,
                     int (*selector)(const struct dirent *),
                     int (*cmp)(const struct dirent **, const struct dirent **)) {
    return bionic_scandir(dir, namelist, selector, cmp);
}

int bionic_unlink(const char *pathname) {
    if (!sd_path_sandbox_allowed_write(pathname)) {
        errno = EACCES;
        return -1;
    }
    return unlink(pathname);
}

int bionic_unlinkat(int dirfd, const char *pathname, int flags) {
    if (!sd_openat_check_mode(dirfd, pathname, 1)) {
        errno = EACCES;
        return -1;
    }
    return unlinkat(dirfd, pathname, flags);
}

int bionic_rename(const char *oldpath, const char *newpath) {
    if (!sd_path_sandbox_allowed_write(oldpath) || !sd_path_sandbox_allowed_write(newpath)) {
        errno = EACCES;
        return -1;
    }
    return rename(oldpath, newpath);
}

int bionic_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    if (!sd_openat_check_mode(olddirfd, oldpath, 1) || !sd_openat_check_mode(newdirfd, newpath, 1)) {
        errno = EACCES;
        return -1;
    }
    return renameat(olddirfd, oldpath, newdirfd, newpath);
}

int bionic_symlink(const char *target, const char *linkpath) {
    if (!sd_path_sandbox_allowed_write(linkpath)) {
        errno = EACCES;
        return -1;
    }
    return symlink(target, linkpath);
}

int bionic_symlinkat(const char *target, int newdirfd, const char *linkpath) {
    if (!sd_openat_check_mode(newdirfd, linkpath, 1)) {
        errno = EACCES;
        return -1;
    }
    return symlinkat(target, newdirfd, linkpath);
}

int bionic_mkdir(const char *pathname, mode_t mode) {
    if (!sd_path_sandbox_allowed_write(pathname)) {
        errno = EACCES;
        return -1;
    }
    return mkdir(pathname, mode);
}

int bionic_mkdirat(int dirfd, const char *pathname, mode_t mode) {
    if (!sd_openat_check_mode(dirfd, pathname, 1)) {
        errno = EACCES;
        return -1;
    }
    return mkdirat(dirfd, pathname, mode);
}

int bionic_rmdir(const char *pathname) {
    if (!sd_path_sandbox_allowed_write(pathname)) {
        errno = EACCES;
        return -1;
    }
    return rmdir(pathname);
}

int bionic_access(const char *pathname, int mode) {
    int is_write = (mode & W_OK) != 0;
    if (!sd_path_sandbox_allowed_impl(pathname, is_write)) {
        errno = EACCES;
        return -1;
    }
    return access(pathname, mode);
}

int bionic_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    int is_write = (mode & W_OK) != 0;
    if (!sd_openat_check_mode(dirfd, pathname, is_write)) {
        errno = EACCES;
        return -1;
    }
    return faccessat(dirfd, pathname, mode, flags);
}

int bionic_stat(const char *pathname, void *buf) {
    if (!sd_path_sandbox_allowed(pathname)) {
        errno = EACCES;
        return -1;
    }
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)dlsym(RTLD_NEXT, "bionic_stat");
    return next ? next(pathname, buf) : stat(pathname, (struct stat *)buf);
}

int bionic_stat64(const char *pathname, void *buf) {
    return bionic_stat(pathname, buf);
}

int bionic_lstat(const char *pathname, void *buf) {
    if (!sd_path_sandbox_allowed(pathname)) {
        errno = EACCES;
        return -1;
    }
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)dlsym(RTLD_NEXT, "bionic_lstat");
    return next ? next(pathname, buf) : lstat(pathname, (struct stat *)buf);
}

int bionic_lstat64(const char *pathname, void *buf) {
    return bionic_lstat(pathname, buf);
}

int bionic_fstatat(int dirfd, const char *pathname, void *buf, int flags) {
    if (!sd_openat_check_mode(dirfd, pathname, 0)) {
        errno = EACCES;
        return -1;
    }
    typedef int (*next_fn)(int, const char *, void *, int);
    next_fn next = (next_fn)dlsym(RTLD_NEXT, "bionic_fstatat");
    return next ? next(dirfd, pathname, buf, flags) : fstatat(dirfd, pathname, (struct stat *)buf, flags);
}

bool sd_bionic_path_override(char **path) {
    if (!path || !*path) return false;
    bool replaced = apply_font_override(path);
    if (!sd_path_sandbox_allowed(*path)) {
        /* Redirect blocked path in bionic_open/bionic_fopen to a guaranteed
         * non-traversable path so open() always fails safely. */
        char *denied = strdup("/dev/null/saildroid-sandbox-denied");
        if (denied) {
            if (replaced) free(*path);
            *path = denied;
            return true;
        }
    }
    return replaced;
}

__attribute__((constructor)) static void sd_register_bionic_path_sandbox(void) {
    typedef void (*set_override_fn)(bool (*)(char **));
    set_override_fn setter =
        (set_override_fn)dlsym(RTLD_DEFAULT, "libc_bio_set_apply_path_overrides_func");
    if (setter) {
        setter(sd_bionic_path_override);
    }
}
