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

/* Lexically collapse //, /./, and /../ into a canonical absolute path. */
static int normalize_lexical(const char *input, char *out, size_t cap) {
    if (!input || !input[0] || cap < 2) return 0;
    char combined[PATH_MAX * 2];
    if (input[0] == '/') {
        snprintf(combined, sizeof(combined), "%s", input);
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        snprintf(combined, sizeof(combined), "%s/%s", cwd, input);
    }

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
        if (depth < 256) {
            parts[depth] = start;
            lens[depth] = len;
            depth++;
        }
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
                                    const char *pkg) {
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
            snprintf(blocked, sizeof(blocked), "%s%s", homes[h], kSensitiveSubs[i]);
            if (path_is_prefix(norm, blocked)) return 1;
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
    return 0;
}

int sd_path_sandbox_allowed(const char *path) {
    if (!path || !path[0]) return 1;

    char pkg[256], apps_root[PATH_MAX], apps_root_real[PATH_MAX], home[PATH_MAX], home_real[PATH_MAX];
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
    }
    pthread_mutex_unlock(&g_sandbox_lock);
    if (!enabled) return 1;

    char norm[PATH_MAX];
    if (normalize_lexical(path, norm, sizeof(norm))) {
        if (check_blocked_normalized(norm, home, home_real, apps_root, apps_root_real, pkg)) return 0;
    }

    /* Resolve symlinks on target (or parent for O_CREAT) to defeat symlink escapes. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        if (check_blocked_normalized(resolved, home, home_real, apps_root, apps_root_real, pkg)) return 0;
    } else if (norm[0] == '/') {
        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s", norm);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            if (realpath(parent, resolved) != NULL) {
                char full[PATH_MAX];
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n > 0 && (size_t)n < sizeof(full)) {
                    if (check_blocked_normalized(full, home, home_real, apps_root, apps_root_real, pkg)) return 0;
                }
            }
        }
    }
    return 1;
}

static int sd_openat_check(int dirfd, const char *pathname) {
    if (!pathname || !pathname[0]) return 1;
    if (pathname[0] == '/' || dirfd == AT_FDCWD) {
        return sd_path_sandbox_allowed(pathname);
    }
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n > 0) {
        dirbuf[n] = '\0';
        char combined[PATH_MAX];
        int len = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, pathname);
        if (len > 0 && (size_t)len < sizeof(combined)) {
            return sd_path_sandbox_allowed(combined);
        }
    }
    return 1;
}

int bionic_openat(int dirfd, const char *pathname, int flags, ...) {
    if (!sd_openat_check(dirfd, pathname)) {
        errno = EACCES;
        return -1;
    }
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return openat(dirfd, pathname, flags, mode);
    }
    return openat(dirfd, pathname, flags);
}

int bionic_openat64(int dirfd, const char *pathname, int flags, ...) {
    if (!sd_openat_check(dirfd, pathname)) {
        errno = EACCES;
        return -1;
    }
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return openat(dirfd, pathname, flags, mode);
    }
    return openat(dirfd, pathname, flags);
}

int bionic___openat_2(int dirfd, const char *pathname, int flags) {
    if (!sd_openat_check(dirfd, pathname)) {
        errno = EACCES;
        return -1;
    }
    return openat(dirfd, pathname, flags);
}

DIR *bionic_opendir(const char *name) {
    if (!sd_path_sandbox_allowed(name)) {
        errno = EACCES;
        return NULL;
    }
    return opendir(name);
}

static bool sd_bionic_path_override(char **path) {
    if (!path || !*path) return false;
    if (!sd_path_sandbox_allowed(*path)) {
        /* Redirect blocked path in bionic_open/bionic_fopen to a guaranteed
         * non-traversable path so open() always fails safely. */
        char *denied = strdup("/dev/null/saildroid-sandbox-denied");
        if (denied) {
            *path = denied;
            return true;
        }
    }
    return false;
}

__attribute__((constructor)) static void sd_register_bionic_path_sandbox(void) {
    typedef void (*set_override_fn)(bool (*)(char **));
    set_override_fn setter =
        (set_override_fn)dlsym(RTLD_DEFAULT, "libc_bio_set_apply_path_overrides_func");
    if (setter) {
        setter(sd_bionic_path_override);
    }
}
