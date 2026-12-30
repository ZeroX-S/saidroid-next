#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include "runtime-proc-view.h"
#include "runtime-system-view.h"
#include "runtime-virtual-files.h"
#include "runtime-sandbox-path.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

/* Tier-2 Filesystem Path Sandbox (Linux 4.9 - 5.12 fallback when Landlock LSM
 * is unavailable, plus defense-in-depth alongside Landlock on Linux >= 5.13).
 *
 * Blocks Android app access to sensitive Sailfish OS user directories
 * (~/.ssh, ~/.gnupg, ~/.local/share/system, ~/.config/jolla, ~/.mozilla)
 * and other Android applications' private data directories.
 * Exempts org.saildroid.manager and supports SAILDROID_DISABLE_PATH_SANDBOX=1. */

static pthread_mutex_t g_sandbox_lock = PTHREAD_MUTEX_INITIALIZER;

#define SD_SANDBOX_ALLOW 1
#define SD_SANDBOX_DENY_EACCES 0
#define SD_SANDBOX_DENY_ENOENT (-1)
#define SD_SANDBOX_MAX_SENSITIVE 24
#define SD_SANDBOX_MAX_SHARED_NO_SPECIAL 32

static inline int sd_sandbox_deny_errno(int verdict) {
    return (verdict == SD_SANDBOX_DENY_ENOENT) ? ENOENT : EACCES;
}

static inline int sd_mode_is_privileged_binary(const struct stat *sb) {
    return S_ISREG(sb->st_mode) &&
           ((sb->st_mode & S_ISUID) != 0 ||
            ((sb->st_mode & S_ISGID) != 0 && (sb->st_mode & 0111) != 0));
}

typedef struct {
    int enabled;
    char package[256];
    size_t package_len;
    char own_data_dir[PATH_MAX];
    size_t own_data_len;
    char shared_dir[PATH_MAX];
    char own_de_dir[PATH_MAX];
    size_t own_de_len;
    char sensitive[SD_SANDBOX_MAX_SENSITIVE][PATH_MAX];
    size_t sensitive_len[SD_SANDBOX_MAX_SENSITIVE];
    size_t sensitive_count;
    char shared_no_special[SD_SANDBOX_MAX_SHARED_NO_SPECIAL][PATH_MAX];
    size_t shared_no_special_len[SD_SANDBOX_MAX_SHARED_NO_SPECIAL];
    size_t shared_no_special_count;
    char apps_roots[3][PATH_MAX];
    size_t apps_root_len[3];
    size_t apps_root_count;
    char xdg_sessions[2][PATH_MAX];
    size_t xdg_sessions_len[2];
    size_t xdg_sessions_count;
    char xdg_roots[2][PATH_MAX];
    size_t xdg_roots_len[2];
    size_t xdg_roots_count;
    char android_roots[2][PATH_MAX];
    size_t android_root_len[2];
    size_t android_root_count;
} SdSandboxState;

static _Atomic(const SdSandboxState *) g_sandbox_state = NULL;
static _Atomic(const SdSandboxState *) g_java_path_view = NULL;
static _Atomic(bool (*)(char **)) g_font_override_fn = NULL;

/* Lock-free 2-way set-associative seqlock parent-directory realpath() cache.
 * 256 sets x 2 ways = 512 slots covers apps with 256+ hash subdirectories
 * (e.g. AssetBundle 00..ff trees) without conflict thrashing, eliminating
 * 10-24 repeated lstat() walks per open/stat/access while keeping full leaf
 * lstat() + symlink realpath() checking and instant invalidation on any
 * directory or symlink mutation (symlink/rmdir/dir-or-symlink unlink/rename). */
#define SD_DIR_CACHE_SETS 256U
#define SD_DIR_CACHE_WAYS 2U
#define SD_DIR_CACHE_PATH_MAX 512U

typedef struct {
    _Atomic uint32_t seq; /* odd while writer updates, even when stable */
    uint32_t gen;
    uint64_t hash;
    uint16_t raw_len;
    uint16_t res_len;
    uint8_t same_as_raw;
    char raw[SD_DIR_CACHE_PATH_MAX];
    char resolved[SD_DIR_CACHE_PATH_MAX];
} SdDirCacheSlot;

static SdDirCacheSlot g_dir_cache[SD_DIR_CACHE_SETS][SD_DIR_CACHE_WAYS];
static _Atomic uint8_t g_dir_cache_victim[SD_DIR_CACHE_SETS];
static _Atomic uint32_t g_dir_cache_gen = 1;

static inline void sd_dir_cache_invalidate(void) {
    __atomic_fetch_add(&g_dir_cache_gen, 1U, __ATOMIC_RELEASE);
}

static inline uint64_t sd_hash_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int sd_dir_cache_lookup(const char *dir, size_t dir_len,
                               char *resolved_out, size_t *res_len_out,
                               int *same_out) {
    if (dir_len == 0 || dir_len >= SD_DIR_CACHE_PATH_MAX) return 0;
    uint32_t gen = __atomic_load_n(&g_dir_cache_gen, __ATOMIC_ACQUIRE);
    uint64_t h = sd_hash_bytes(dir, dir_len);
    size_t set_idx = (size_t)(h & (SD_DIR_CACHE_SETS - 1U));
    for (size_t way = 0; way < SD_DIR_CACHE_WAYS; ++way) {
        SdDirCacheSlot *slot = &g_dir_cache[set_idx][way];
        for (int tries = 0; tries < 2; ++tries) {
            uint32_t s1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
            if (s1 & 1U) continue;
            if (slot->gen != gen || slot->hash != h || slot->raw_len != (uint16_t)dir_len) {
                break;
            }
            uint16_t rlen = slot->res_len;
            if (rlen == 0 || rlen >= SD_DIR_CACHE_PATH_MAX) break;
            if (memcmp(slot->raw, dir, dir_len) != 0) break;
            uint8_t same = slot->same_as_raw;
            if (!same) {
                memcpy(resolved_out, slot->resolved, rlen);
                resolved_out[rlen] = '\0';
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            uint32_t s2 = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
            if (s1 == s2) {
                *res_len_out = rlen;
                *same_out = (int)same;
                return 1;
            }
        }
    }
    return 0;
}

static void sd_dir_cache_store(const char *dir, size_t dir_len,
                               const char *resolved, size_t res_len) {
    if (dir_len == 0 || dir_len >= SD_DIR_CACHE_PATH_MAX ||
        res_len == 0 || res_len >= SD_DIR_CACHE_PATH_MAX) {
        return;
    }
    uint32_t gen = __atomic_load_n(&g_dir_cache_gen, __ATOMIC_ACQUIRE);
    uint64_t h = sd_hash_bytes(dir, dir_len);
    size_t set_idx = (size_t)(h & (SD_DIR_CACHE_SETS - 1U));

    /* Prefer an existing matching way, or an empty/stale way; otherwise alternate ways. */
    size_t pick = SD_DIR_CACHE_WAYS;
    for (size_t way = 0; way < SD_DIR_CACHE_WAYS; ++way) {
        SdDirCacheSlot *cand = &g_dir_cache[set_idx][way];
        uint32_t s = __atomic_load_n(&cand->seq, __ATOMIC_RELAXED);
        if (s & 1U) continue;
        if (cand->gen != gen || cand->raw_len == 0 ||
            (cand->hash == h && cand->raw_len == (uint16_t)dir_len)) {
            pick = way;
            break;
        }
    }
    if (pick >= SD_DIR_CACHE_WAYS) {
        pick = (size_t)(__atomic_fetch_add(&g_dir_cache_victim[set_idx], 1U, __ATOMIC_RELAXED) &
                        (SD_DIR_CACHE_WAYS - 1U));
    }

    SdDirCacheSlot *slot = &g_dir_cache[set_idx][pick];
    uint32_t s = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
    if (s & 1U) return; /* writer active: skip without blocking */
    if (!__atomic_compare_exchange_n(&slot->seq, &s, s + 1U, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    slot->gen = gen;
    slot->hash = h;
    slot->raw_len = (uint16_t)dir_len;
    slot->res_len = (uint16_t)res_len;
    slot->same_as_raw = (dir_len == res_len && memcmp(dir, resolved, dir_len) == 0) ? 1U : 0U;
    memcpy(slot->raw, dir, dir_len);
    slot->raw[dir_len] = '\0';
    if (!slot->same_as_raw) {
        memcpy(slot->resolved, resolved, res_len);
        slot->resolved[res_len] = '\0';
    }
    __atomic_store_n(&slot->seq, s + 2U, __ATOMIC_RELEASE);
}

void sd_path_sandbox_set_font_override(bool (*fn)(char **)) {
    __atomic_store_n(&g_font_override_fn, fn, __ATOMIC_RELEASE);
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

static void add_unique_prefix(char arr[][PATH_MAX], size_t lens[], size_t *count,
                              size_t max_count, const char *val) {
    if (!val || val[0] != '/' || *count >= max_count) return;
    size_t len = strlen(val);
    if (len == 0 || len >= PATH_MAX) return;
    for (size_t i = 0; i < *count; ++i) {
        if (lens[i] == len && memcmp(arr[i], val, len) == 0) return;
    }
    memcpy(arr[*count], val, len + 1);
    lens[*count] = len;
    (*count)++;
}

static SdSandboxState *build_sandbox_state(const char *package_name, const char *app_data_dir) {
    SdSandboxState *st = (SdSandboxState *)calloc(1, sizeof(SdSandboxState));
    if (!st) return NULL;
    if (package_name && package_name[0]) {
        snprintf(st->package, sizeof(st->package), "%s", package_name);
        st->package_len = strlen(st->package);
    }
    if (app_data_dir && app_data_dir[0] == '/') {
        snprintf(st->own_data_dir, sizeof(st->own_data_dir), "%s", app_data_dir);
        strip_trailing_slashes(st->own_data_dir);
        st->own_data_len = strlen(st->own_data_dir);
    }
    const char *android_root_env = getenv("ANDROID_ROOT");
    if (android_root_env && android_root_env[0] == '/') {
        char aroot[PATH_MAX], aroot_real[PATH_MAX];
        snprintf(aroot, sizeof(aroot), "%s", android_root_env);
        strip_trailing_slashes(aroot);
        resolve_real_copy(aroot, aroot_real, sizeof(aroot_real));
        add_unique_prefix(st->android_roots, st->android_root_len, &st->android_root_count, 2, aroot);
        add_unique_prefix(st->android_roots, st->android_root_len, &st->android_root_count, 2, aroot_real);
    }

    const char *disabled = getenv("SAILDROID_DISABLE_PATH_SANDBOX");
    if ((disabled && disabled[0] == '1') || !package_name || !package_name[0] ||
        strcmp(package_name, "org.saildroid.manager") == 0) {
        st->enabled = 0;
        return st;
    }

    st->enabled = 1;
    const char *shared = getenv("EXTERNAL_STORAGE");
    if (shared && shared[0] == '/' && strlen(shared) < sizeof(st->shared_dir))
        strcpy(st->shared_dir, shared);

    char apps_root[PATH_MAX], apps_root_real[PATH_MAX];
    char home[PATH_MAX], home_real[PATH_MAX];
    char xdg[PATH_MAX], xdg_real[PATH_MAX];
    apps_root[0] = apps_root_real[0] = home[0] = home_real[0] = xdg[0] = xdg_real[0] = '\0';

    derive_apps_root(app_data_dir, package_name, apps_root, sizeof(apps_root));
    if (apps_root[0] == '/') {
        int den = snprintf(st->own_de_dir, sizeof(st->own_de_dir), "%s/%s/device-protected",
                           apps_root, package_name);
        if (den > 0 && (size_t)den < sizeof(st->own_de_dir)) {
            st->own_de_len = (size_t)den;
        }
    }
    resolve_real_copy(apps_root, apps_root_real, sizeof(apps_root_real));

    const char *home_env = getenv("HOME");
    if (home_env && home_env[0] == '/') {
        snprintf(home, sizeof(home), "%s", home_env);
        strip_trailing_slashes(home);
        resolve_real_copy(home, home_real, sizeof(home_real));
    }

    const char *xdg_env = getenv("XDG_RUNTIME_DIR");
    if (xdg_env && xdg_env[0] == '/') {
        snprintf(xdg, sizeof(xdg), "%s", xdg_env);
        strip_trailing_slashes(xdg);
        resolve_real_copy(xdg, xdg_real, sizeof(xdg_real));
    }

    static const char *const kSensitiveSubs[] = {
        "/.ssh",
        "/.gnupg",
        "/.local/share/system",
        "/.local/share/commhistory",
        "/.config/jolla",
        "/.mozilla",
    };
    static const char *const kSharedMediaSubs[] = {
        "/Pictures",
        "/Videos",
        "/Downloads",
        "/Music",
        "/Documents",
        "/android_storage",
    };
    const char *homes[3] = {home, home_real, "/home/defaultuser"};
    for (int h = 0; h < 3; ++h) {
        if (!homes[h] || homes[h][0] != '/') continue;
        for (size_t i = 0; i < sizeof(kSensitiveSubs) / sizeof(kSensitiveSubs[0]); ++i) {
            char blocked[PATH_MAX];
            int n = snprintf(blocked, sizeof(blocked), "%s%s", homes[h], kSensitiveSubs[i]);
            if (n > 0 && (size_t)n < sizeof(blocked)) {
                add_unique_prefix(st->sensitive, st->sensitive_len, &st->sensitive_count,
                                  SD_SANDBOX_MAX_SENSITIVE, blocked);
            }
        }
        for (size_t i = 0; i < sizeof(kSharedMediaSubs) / sizeof(kSharedMediaSubs[0]); ++i) {
            char media_dir[PATH_MAX], media_real[PATH_MAX];
            int n = snprintf(media_dir, sizeof(media_dir), "%s%s", homes[h], kSharedMediaSubs[i]);
            if (n > 0 && (size_t)n < sizeof(media_dir)) {
                add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                                  &st->shared_no_special_count,
                                  SD_SANDBOX_MAX_SHARED_NO_SPECIAL, media_dir);
                resolve_real_copy(media_dir, media_real, sizeof(media_real));
                add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                                  &st->shared_no_special_count,
                                  SD_SANDBOX_MAX_SHARED_NO_SPECIAL, media_real);
            }
        }
    }
    static const char *const kSharedRoots[] = {
        "/sdcard",
        "/storage",
        "/home/art/data/shared",
    };
    for (size_t i = 0; i < sizeof(kSharedRoots) / sizeof(kSharedRoots[0]); ++i) {
        char sreal[PATH_MAX];
        add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                          &st->shared_no_special_count,
                          SD_SANDBOX_MAX_SHARED_NO_SPECIAL, kSharedRoots[i]);
        resolve_real_copy(kSharedRoots[i], sreal, sizeof(sreal));
        add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                          &st->shared_no_special_count,
                          SD_SANDBOX_MAX_SHARED_NO_SPECIAL, sreal);
    }
    if (st->shared_dir[0] == '/') {
        char ext_copy[PATH_MAX], ext_real[PATH_MAX];
        snprintf(ext_copy, sizeof(ext_copy), "%s", st->shared_dir);
        strip_trailing_slashes(ext_copy);
        add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                          &st->shared_no_special_count,
                          SD_SANDBOX_MAX_SHARED_NO_SPECIAL, ext_copy);
        resolve_real_copy(ext_copy, ext_real, sizeof(ext_real));
        add_unique_prefix(st->shared_no_special, st->shared_no_special_len,
                          &st->shared_no_special_count,
                          SD_SANDBOX_MAX_SHARED_NO_SPECIAL, ext_real);
    }

    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, apps_root);
    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, apps_root_real);
    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, "/home/art/apps");

    const char *xdgs[2] = {xdg, xdg_real};
    for (int x = 0; x < 2; ++x) {
        if (!xdgs[x] || xdgs[x][0] != '/') continue;
        char sess[PATH_MAX], rt_root[PATH_MAX];
        int n = snprintf(sess, sizeof(sess), "%s/saildroid/sessions", xdgs[x]);
        if (n > 0 && (size_t)n < sizeof(sess)) {
            add_unique_prefix(st->xdg_sessions, st->xdg_sessions_len, &st->xdg_sessions_count, 2, sess);
        }
        n = snprintf(rt_root, sizeof(rt_root), "%s/saildroid", xdgs[x]);
        if (n > 0 && (size_t)n < sizeof(rt_root)) {
            add_unique_prefix(st->xdg_roots, st->xdg_roots_len, &st->xdg_roots_count, 2, rt_root);
        }
    }
    return st;
}

static const SdSandboxState *get_sandbox_state(void) {
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st != NULL, 1)) return st;

    pthread_mutex_lock(&g_sandbox_lock);
    st = __atomic_load_n(&g_sandbox_state, __ATOMIC_RELAXED);
    if (!st) {
        const char *pkg = getenv("SAILDROID_SANDBOX_PACKAGE");
        if (!pkg || !pkg[0]) pkg = getenv("SAILDROID_PACKAGE");
        const char *data_dir = getenv("SAILDROID_SANDBOX_DATA");
        if (!data_dir || !data_dir[0]) data_dir = getenv("SAILDROID_DATA_DIR");
        st = build_sandbox_state(pkg, data_dir);
        if (st) __atomic_store_n(&g_sandbox_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_sandbox_lock);
    return st;
}

void sd_path_sandbox_configure(const char *package_name, const char *app_data_dir) {
    pthread_mutex_lock(&g_sandbox_lock);
    SdSandboxState *st = build_sandbox_state(package_name, app_data_dir);
    if (st) {
        /* Intentionally retain any superseded state to keep lock-free readers UAF-free
         * across rare reconfigurations (at most once or twice per process lifetime). */
        __atomic_store_n(&g_sandbox_state, st, __ATOMIC_RELEASE);
    }
    sd_dir_cache_invalidate();
    pthread_mutex_unlock(&g_sandbox_lock);
}

/* A cold launch configures the native sandbox before VM creation. Wait for
 * SdRuntime to bind the application before routing libcore's path operations.
 * A new configuration (including a zygote child) needs its own opt-in. */
int sd_enable_java_path_view(void) {
    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 0;
    atomic_store_explicit(&g_java_path_view, st, memory_order_release);
    return 1;
}

int sd_java_path_view_active(void) {
    const SdSandboxState *st = atomic_load_explicit(&g_java_path_view, memory_order_acquire);
    return st && st == atomic_load_explicit(&g_sandbox_state, memory_order_acquire);
}

static inline int path_is_prefix_len(const char *path, size_t path_len,
                                     const char *prefix, size_t plen) {
    if (path_len < plen) return 0;
    if (memcmp(path, prefix, plen) != 0) return 0;
    return path_len == plen || path[plen] == '/';
}

/* Check whether an absolute path is already lexically canonical (no //, /./, /../,
 * or trailing slash). Returns its length if clean, or 0 if full normalization is needed. */
static inline size_t fast_canonical_len(const char *input) {
    if (!input || input[0] != '/') return 0;
    size_t i = 0;
    while (input[i] != '\0') {
        if (input[i] == '/') {
            char next = input[i + 1];
            if (next == '/') return 0;
            if (next == '\0') return (i == 0) ? 1 : 0; /* trailing slash except "/" */
            if (next == '.') {
                char n2 = input[i + 2];
                if (n2 == '\0' || n2 == '/') return 0; /* /./ or trailing /. */
                if (n2 == '.' && (input[i + 3] == '\0' || input[i + 3] == '/')) return 0; /* /../ */
            }
        }
        ++i;
    }
    return (i < PATH_MAX) ? i : 0;
}

/* Lexically collapse //, /./, and /../ into a canonical absolute path.
 * Stack-only and async-signal-safe (no malloc, no stdio/snprintf). Fail-closed on overflow. */
static size_t normalize_lexical(const char *input, char *out, size_t cap) {
    if (!input || !input[0] || cap < 2) return 0;
    char combined[PATH_MAX * 2];
    size_t in_len = strlen(input);
    if (input[0] == '/') {
        if (in_len >= sizeof(combined)) return 0;
        memcpy(combined, input, in_len + 1);
    } else {
        char cwd[PATH_MAX];
        long cwd_n = syscall(SYS_getcwd, cwd, sizeof(cwd));
        if (cwd_n <= 1 || (size_t)cwd_n >= sizeof(cwd) || cwd[0] != '/') return 0;
        size_t cwd_len = (size_t)(cwd_n - 1);
        if (cwd_len + 1 + in_len >= sizeof(combined)) return 0;
        memcpy(combined, cwd, cwd_len);
        combined[cwd_len] = '/';
        memcpy(combined + cwd_len + 1, input, in_len + 1);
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
    return pos;
}

static int sd_is_privileged_bootstrap_helper(const SdSandboxState *st,
                                             const char *norm, size_t norm_len) {
    static const char kSuffix[] = "/libexec/saildroid-app";
    const size_t slen = sizeof(kSuffix) - 1;
    if (norm_len <= slen || memcmp(norm + norm_len - slen, kSuffix, slen) != 0) {
        return 0;
    }
    if (path_is_prefix_len(norm, norm_len, "/opt/saildroid", 14) ||
        path_is_prefix_len(norm, norm_len, "/home/art", 9)) {
        return 1;
    }
    for (size_t i = 0; i < st->android_root_count; ++i) {
        if (path_is_prefix_len(norm, norm_len, st->android_roots[i], st->android_root_len[i])) {
            return 1;
        }
    }
    return 0;
}

/* Check lexical path before realpath() so BusyBox probes (/bin/busybox,
 * /usr/bin/busybox, /system/xbin/busybox, etc.) return ENOENT while leaving
 * /bin/sh -> ../usr/bin/busybox fully functional. */
int sd_is_hidden_root_tool_lexical(const char *norm, size_t norm_len) {
    static const char *const kHiddenExact[] = {
        "/sbin/.magisk",
        "/dev/.magisk",
        "/data/adb",
    };
    for (size_t i = 0; i < sizeof(kHiddenExact) / sizeof(kHiddenExact[0]); ++i) {
        size_t plen = strlen(kHiddenExact[i]);
        if (path_is_prefix_len(norm, norm_len, kHiddenExact[i], plen)) {
            return 1;
        }
    }
    const char *slash = (const char *)memrchr(norm, '/', norm_len);
    if (!slash || slash == norm) return 0;
    const char *base = slash + 1;
    size_t blen = norm_len - (size_t)(base - norm);
    static const char *const kHiddenBins[] = {
        "busybox", "su", "daemonsu", "devel-su",
        "magisk", "magiskpolicy", "magiskhide", "ksud", "apd",
    };
    int name_match = 0;
    for (size_t i = 0; i < sizeof(kHiddenBins) / sizeof(kHiddenBins[0]); ++i) {
        size_t kl = strlen(kHiddenBins[i]);
        if (blen == kl && memcmp(base, kHiddenBins[i], kl) == 0) {
            name_match = 1;
            break;
        }
    }
    if (!name_match) return 0;
    if (path_is_prefix_len(norm, norm_len, "/bin", 4) ||
        path_is_prefix_len(norm, norm_len, "/sbin", 5) ||
        path_is_prefix_len(norm, norm_len, "/usr/bin", 8) ||
        path_is_prefix_len(norm, norm_len, "/usr/sbin", 9) ||
        path_is_prefix_len(norm, norm_len, "/system/bin", 11) ||
        path_is_prefix_len(norm, norm_len, "/system/xbin", 12) ||
        path_is_prefix_len(norm, norm_len, "/vendor/bin", 11) ||
        path_is_prefix_len(norm, norm_len, "/su/bin", 7) ||
        path_is_prefix_len(norm, norm_len, "/data/local/bin", 15) ||
        path_is_prefix_len(norm, norm_len, "/data/local/xbin", 16) ||
        path_is_prefix_len(norm, norm_len, "/data/local/tmp", 15)) {
        return 1;
    }
    return 0;
}

/* Hide raw host Linux SCSI/VirtIO/IDE block nodes directly under /dev/
 * (/dev/sd[a-z]*, /dev/vd[a-z]*, /dev/hd[a-z]*) and host port/VM top-level
 * files directly under / (e.g. qemu/halium/sailfish init scripts). Android
 * ueventd places block devices under /dev/block/..., so direct /dev/sdb nodes
 * and host port init files are probed as desktop-Linux / QEMU / VM fingerprints. */
static int sd_host_system_is_halium_newer_cached(void);
static int sd_line_contains_ci(const char *line, size_t line_len, const char *needle);

int sd_is_restricted_dm_sysfs_path(const char *norm, size_t norm_len) {
    static const char *const kPrefixes[] = {
        "/sys/block/dm-",
        "/sys/devices/virtual/block/dm-",
    };
    if (!norm || norm_len < 17 || memcmp(norm, "/sys/", 5) != 0) return 0;
    for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); ++i) {
        size_t plen = strlen(kPrefixes[i]);
        if (norm_len <= plen || memcmp(norm, kPrefixes[i], plen) != 0) continue;
        size_t pos = plen;
        while (pos < norm_len && norm[pos] >= '0' && norm[pos] <= '9') ++pos;
        if (pos == plen) continue;
        if (norm_len >= pos + 3 && memcmp(norm + pos, "/dm", 3) == 0 &&
            (norm_len == pos + 3 || norm[pos + 3] == '/')) {
            return 1;
        }
    }
    return 0;
}

int sd_is_hidden_host_dev_lexical(const char *norm, size_t norm_len) {
    if (!norm || norm_len < 2 || norm[0] != '/') return 0;
    if (path_is_prefix_len(norm, norm_len, "/dev/sailfish", sizeof("/dev/sailfish") - 1) ||
        path_is_prefix_len(norm, norm_len, "/dev/mapper", sizeof("/dev/mapper") - 1) ||
        path_is_prefix_len(norm, norm_len, "/run/mount", sizeof("/run/mount") - 1))
        return 1;
    if (norm_len >= 8 && memcmp(norm, "/dev/", 5) == 0) {
        const char *name = norm + 5;
        size_t nlen = norm_len - 5;
        if (memchr(name, '/', nlen) != NULL) return 0;
        if (nlen >= 3 &&
            ((name[0] == 's' && name[1] == 'd') ||
             (name[0] == 'v' && name[1] == 'd') ||
             (name[0] == 'h' && name[1] == 'd')) &&
            name[2] >= 'a' && name[2] <= 'z') {
            for (size_t i = 3; i < nlen; ++i) {
                char c = name[i];
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
                    return 0;
                }
            }
            return 1;
        }
        return 0;
    }
    /* Hide host OS release/identity files, private namespace staging dir, and
     * Halium/hybris container paths from guest lexical probes (runs before
     * realpath() so legitimate /system and /vendor paths backed by /android
     * remain fully accessible). */
    if (path_is_prefix_len(norm, norm_len, "/android", 8) ||
        path_is_prefix_len(norm, norm_len, "/usr/libexec/droid-hybris", 25) ||
        path_is_prefix_len(norm, norm_len, "/.sd-ns", 7)) {
        return 1;
    }
    if ((norm_len == 15 && memcmp(norm, "/etc/os-release", 15) == 0) ||
        (norm_len == 21 && memcmp(norm, "/etc/sailfish-release", 21) == 0) ||
        (norm_len == 15 && memcmp(norm, "/etc/hw-release", 15) == 0) ||
        (norm_len == 16 && memcmp(norm, "/etc/mer-release", 16) == 0) ||
        (norm_len == 13 && memcmp(norm, "/etc/hostname", 13) == 0) ||
        (norm_len == 10 && memcmp(norm, "/etc/issue", 10) == 0) ||
        (norm_len == 15 && memcmp(norm, "/etc/machine-id", 15) == 0)) {
        return 1;
    }
    if (sd_host_system_is_halium_newer_cached()) {
        /* Android 10+ partitions/APEX trees on a Halium 10+ host contradict
         * SailDroid's Android 9 (API 28) runtime and expose world-readable
         * halium/userdebug/test-keys build.prop files under system_ext. */
        if (path_is_prefix_len(norm, norm_len, "/apex", 5) ||
            path_is_prefix_len(norm, norm_len, "/system/apex", 12) ||
            path_is_prefix_len(norm, norm_len, "/linkerconfig", 13) ||
            path_is_prefix_len(norm, norm_len, "/vendor_dlkm", 12) ||
            path_is_prefix_len(norm, norm_len, "/vendor/odm_dlkm", sizeof("/vendor/odm_dlkm") - 1) ||
            path_is_prefix_len(norm, norm_len, "/vendor/vm-system", sizeof("/vendor/vm-system") - 1) ||
            path_is_prefix_len(norm, norm_len, "/system/system_ext", 18) ||
            path_is_prefix_len(norm, norm_len, "/system_ext", 11)) {
            return 1;
        }
    }
    /* Top-level host port/VM files directly under "/" (no nested slash). */
    const char *top = norm + 1;
    size_t tlen = norm_len - 1;
    if (memchr(top, '/', tlen) == NULL && tlen >= 4) {
        static const char *const kTopTokens[] = {
            "qemu", "halium", "sailfish", "postmarket", "waydroid", "anbox", "-debug",
        };
        for (size_t i = 0; i < sizeof(kTopTokens) / sizeof(kTopTokens[0]); ++i) {
            if (sd_line_contains_ci(top, tlen, kTopTokens[i])) {
                return 1;
            }
        }
    }
    return 0;
}

/* Match complete components only. The container itself is never a package. */
static size_t sd_android_data_root_len(const char *norm, size_t len) {
    static const char *const roots[] = {"/data/data", "/data/user/0", "/data/user_de/0"};
    if (len < sizeof("/data/data") - 1 || memcmp(norm, "/data/", 6)) return 0;
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); ++i) {
        size_t n = strlen(roots[i]);
        if (path_is_prefix_len(norm, len, roots[i], n)) return n;
    }
    return 0;
}

static int sd_is_traversable_android_data_root(const char *norm, size_t len) {
    return len && sd_android_data_root_len(norm, len) == len;
}

static int sd_is_data_parent(const char *norm, size_t len) {
    return (len == 5 && !memcmp(norm, "/data", 5)) ||
           (len == 9 && !memcmp(norm, "/data/app", 9)) ||
           (len == 10 && !memcmp(norm, "/data/user", 10)) ||
           (len == 13 && !memcmp(norm, "/data/user_de", 13));
}

static int sd_is_data_ancestor(const char *norm, size_t len) {
    return sd_is_data_parent(norm, len) || sd_is_traversable_android_data_root(norm, len);
}

int sd_sandbox_data_ancestor(const char *norm, size_t len) {
    const SdSandboxState *st = atomic_load_explicit(&g_sandbox_state, memory_order_acquire);
    return st && st->enabled && sd_is_data_ancestor(norm, len);
}

static int sd_is_allowlisted_gms_package(const char *pkg) {
    if (!pkg || !pkg[0]) return 0;
    return strcmp(pkg, "com.google.android.gms") == 0 ||
           strcmp(pkg, "com.google.android.gsf") == 0 ||
           strcmp(pkg, "com.android.vending") == 0;
}

static int sd_is_foreign_android_data_path(const SdSandboxState *st,
                                           const char *norm, size_t norm_len) {
    static const char *const kProtectedDataDirs[] = {
        "/data/system", "/data/system_ce", "/data/system_de",
        "/data/misc", "/data/misc_ce", "/data/misc_de",
        "/data/dalvik-cache", "/data/resource-cache",
        "/data/app-ephemeral", "/data/app-lib", "/data/app-private",
        "/data/ss", "/data/media", "/data/drm", "/data/mediadrm",
    };
    for (size_t i = 0; i < sizeof(kProtectedDataDirs) / sizeof(kProtectedDataDirs[0]); ++i) {
        size_t plen = strlen(kProtectedDataDirs[i]);
        if (path_is_prefix_len(norm, norm_len, kProtectedDataDirs[i], plen)) {
            return 1;
        }
    }
    if (norm_len > 10 && !memcmp(norm, "/data/app/", 10)) {
        const char *sub = norm + 10;
        size_t sub_len = norm_len - 10;
        const char *slash = memchr(sub, '/', sub_len);
        size_t comp_len = slash ? (size_t)(slash - sub) : sub_len;
        if (st->package_len && comp_len > st->package_len + 1 &&
            sub[st->package_len] == '-' && !memcmp(sub, st->package, st->package_len)) {
            return 0;
        }
        static const char *const gms[] = {
            "com.google.android.gms", "com.google.android.gsf", "com.android.vending"
        };
        for (size_t i = 0; i < sizeof(gms) / sizeof(gms[0]); ++i) {
            size_t glen = strlen(gms[i]);
            if (comp_len > glen + 1 && sub[glen] == '-' && !memcmp(sub, gms[i], glen)) {
                return 0;
            }
        }
        return 1;
    }
    size_t root = sd_android_data_root_len(norm, norm_len);
    if (!root) return 0;
    /* Generic checks (including opens) still deny the root itself. */
    return norm_len == root || !path_is_prefix_len(norm + root + 1, norm_len - root - 1,
                                                   st->package, st->package_len);
}

/* Match the guest partition names even on partial layouts without APEX.
 * Library directories and the two API 28 property snapshots stay intact. */
int sd_is_hidden_halium_extra_build_prop(const char *norm, size_t norm_len) {
    const size_t suffix = sizeof("build.prop") - 1;
    if (norm_len <= suffix || memcmp(norm + norm_len - suffix, "build.prop", suffix)) return 0;
    if (!strncmp(norm, "/system/", sizeof("/system/") - 1)) {
        norm += sizeof("/system") - 1;
        norm_len -= sizeof("/system") - 1;
    }
    if (!strcmp(norm, "/system_ext/etc/build.prop") || !strcmp(norm, "/product/etc/build.prop") ||
        !strcmp(norm, "/odm/etc/build.prop") || !strcmp(norm, "/vendor/odm/etc/build.prop"))
        return 1;
    const size_t vendor = sizeof("/vendor/") - 1;
    return norm_len > vendor && !memcmp(norm, "/vendor/", vendor) &&
           sd_is_vendor_prop_variant(norm + vendor, norm_len - vendor);
}

/* Returns 0 if allowed, EACCES if denied, or ENOENT if hidden. */
static int check_blocked_normalized(const SdSandboxState *st, const char *norm,
                                    size_t norm_len, int is_write) {
    if (sd_is_hidden_halium_extra_build_prop(norm, norm_len) ||
        sd_is_privileged_bootstrap_helper(st, norm, norm_len)) {
        return ENOENT;
    }
    /* Match Android SELinux untrusted_app policy: /proc/cmdline is not readable,
     * and guest code must not directly open host Halium /dev/__properties__
     * (SailDroid provides private properties via libc_bio __system_property_*). */
    if (norm_len == 13 && memcmp(norm, "/proc/cmdline", 13) == 0) {
        return EACCES;
    }
    if (norm_len == 31 && memcmp(norm, "/sys/devices/soc0/serial_number", 31) == 0) {
        return EACCES;
    }
    if (sd_is_restricted_dm_sysfs_path(norm, norm_len)) {
        return EACCES;
    }
    if (path_is_prefix_len(norm, norm_len, "/dev/__properties__", 19)) {
        return EACCES;
    }
    if (sd_is_foreign_android_data_path(st, norm, norm_len)) {
        return EACCES;
    }
    for (size_t i = 0; i < st->sensitive_count; ++i) {
        if (path_is_prefix_len(norm, norm_len, st->sensitive[i], st->sensitive_len[i])) {
            return EACCES;
        }
    }

    /* A bind mount and its persisted backing pathname identify the same
     * package. Check the complete first component, including the root itself. */
    for (size_t r = 0; r < st->apps_root_count; ++r) {
        size_t rlen = st->apps_root_len[r];
        if (norm_len > rlen && norm[rlen] == '/' &&
            !memcmp(norm, st->apps_roots[r], rlen)) {
            const char *pkg = norm + rlen + 1;
            if (!path_is_prefix_len(pkg, norm_len - rlen - 1, st->package, st->package_len))
                return EACCES;
        }
    }

    if (is_write) {
        /* Block untrusted writes to /data root, /data/app, shared intent registry (P0-3),
         * device settings, and shared account index (allowlisted GMS/microG only). */
        if (sd_is_data_parent(norm, norm_len)) return EACCES;
        if (path_is_prefix_len(norm, norm_len, "/data/app", 9)) return EACCES;
        if (path_is_prefix_len(norm, norm_len, "/home/art/data/shared-registry", 30)) return EACCES;
        if (path_is_prefix_len(norm, norm_len, "/home/art/data/settings", 23)) return EACCES;
        if (path_is_prefix_len(norm, norm_len, "/home/art/data/accounts", 23) &&
            !sd_is_allowlisted_gms_package(st->package)) {
            return EACCES;
        }
        /* Block untrusted writes to manager-owned session registry (P0-1). */
        for (size_t x = 0; x < st->xdg_sessions_count; ++x) {
            if (path_is_prefix_len(norm, norm_len, st->xdg_sessions[x], st->xdg_sessions_len[x])) {
                return EACCES;
            }
        }
        /* Also block writing session json directly at root of $XDG_RUNTIME_DIR/saildroid */
        for (size_t x = 0; x < st->xdg_roots_count; ++x) {
            size_t rlen = st->xdg_roots_len[x];
            if (norm_len > rlen + 1 && norm[rlen] == '/' &&
                memcmp(norm, st->xdg_roots[x], rlen) == 0) {
                if (strchr(norm + rlen + 1, '/') == NULL) {
                    return EACCES;
                }
            }
        }
    }
    return 0;
}

int sd_sandbox_check_normalized_async(const char *norm, size_t norm_len, int is_write) {
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (!st || !st->enabled) return 0;
    return check_blocked_normalized(st, norm, norm_len, is_write);
}

static inline int sd_blocked_to_verdict(int blocked_errno) {
    return (blocked_errno == ENOENT) ? SD_SANDBOX_DENY_ENOENT : SD_SANDBOX_DENY_EACCES;
}

static int sd_path_sandbox_allowed_ex(const char *path, int is_write,
                                      int *leaf_may_affect_dirs_out) {
    if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 1;
    if (!path || !path[0]) return 1;

    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 1;

    if (strcmp(path, "/dev/ashmem") == 0 || strcmp(path, "/dev/binder") == 0) {
        if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 0;
        return 1;
    }

    char norm_buf[PATH_MAX];
    const char *norm = path;
    size_t norm_len = fast_canonical_len(path);
    if (__builtin_expect(norm_len == 0, 0)) {
        norm_len = normalize_lexical(path, norm_buf, sizeof(norm_buf));
        if (norm_len == 0) {
            /* Fail-closed on un-normalizable or overly long paths. */
            return 0;
        }
        norm = norm_buf;
    }

    if (__builtin_expect(sd_is_hidden_root_tool_lexical(norm, norm_len) ||
                         sd_is_hidden_host_dev_lexical(norm, norm_len), 0)) {
        return SD_SANDBOX_DENY_ENOENT;
    }

    int blocked = check_blocked_normalized(st, norm, norm_len, is_write);
    if (__builtin_expect(blocked != 0, 0)) {
        return sd_blocked_to_verdict(blocked);
    }

    /* Fast path: verify parent directory via seqlock realpath() cache, then
     * check only the leaf with a single lstat(). Only invoke full realpath()
     * when the leaf is a symlink or parent cannot be cached/resolved. */
    const char *slash = (const char *)memrchr(norm, '/', norm_len);
    if (slash && slash > norm) {
        size_t parent_len = (size_t)(slash - norm);
        const char *leaf = slash + 1;
        size_t leaf_len = norm_len - parent_len - 1;
        char res_parent[SD_DIR_CACHE_PATH_MAX];
        size_t res_parent_len = 0;
        int same_as_raw = 0;
        int have_parent = sd_dir_cache_lookup(norm, parent_len, res_parent,
                                              &res_parent_len, &same_as_raw);
        if (!have_parent && parent_len < SD_DIR_CACHE_PATH_MAX) {
            char parent_buf[SD_DIR_CACHE_PATH_MAX];
            memcpy(parent_buf, norm, parent_len);
            parent_buf[parent_len] = '\0';
            char rp_tmp[PATH_MAX];
            if (realpath(parent_buf, rp_tmp) != NULL) {
                size_t rp_len = strlen(rp_tmp);
                if (rp_len < SD_DIR_CACHE_PATH_MAX) {
                    sd_dir_cache_store(parent_buf, parent_len, rp_tmp, rp_len);
                    same_as_raw = (rp_len == parent_len && memcmp(parent_buf, rp_tmp, parent_len) == 0);
                    if (!same_as_raw) {
                        memcpy(res_parent, rp_tmp, rp_len + 1);
                    }
                    res_parent_len = rp_len;
                    have_parent = 1;
                }
            }
        }
        if (have_parent) {
            if (!same_as_raw) {
                char full[PATH_MAX];
                if (res_parent_len + 1 + leaf_len >= sizeof(full)) return 0;
                memcpy(full, res_parent, res_parent_len);
                full[res_parent_len] = '/';
                memcpy(full + res_parent_len + 1, leaf, leaf_len + 1);
                int pblocked = check_blocked_normalized(st, full, res_parent_len + 1 + leaf_len, is_write);
                if (pblocked != 0) {
                    return sd_blocked_to_verdict(pblocked);
                }
            }
            struct stat lsb;
            int lrc = lstat(norm, &lsb);
            if (lrc != 0) {
                if (leaf_may_affect_dirs_out && errno == ENOENT) {
                    *leaf_may_affect_dirs_out = 0;
                }
                return SD_SANDBOX_ALLOW;
            }
            if (!S_ISLNK(lsb.st_mode)) {
                if (leaf_may_affect_dirs_out && S_ISREG(lsb.st_mode)) {
                    *leaf_may_affect_dirs_out = 0;
                }
                if (sd_mode_is_privileged_binary(&lsb)) {
                    return SD_SANDBOX_DENY_ENOENT;
                }
                return SD_SANDBOX_ALLOW;
            }
            /* Leaf is a symlink: resolve its final target and check. */
            char resolved[PATH_MAX];
            if (realpath(norm, resolved) != NULL) {
                int rblocked = check_blocked_normalized(st, resolved, strlen(resolved), is_write);
                if (rblocked != 0) {
                    return sd_blocked_to_verdict(rblocked);
                }
                struct stat rsb;
                if (stat(resolved, &rsb) == 0 && sd_mode_is_privileged_binary(&rsb)) {
                    return SD_SANDBOX_DENY_ENOENT;
                }
            }
            return SD_SANDBOX_ALLOW;
        }
    }

    /* Fallback for "/", very long paths, or deep non-existent parents. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        int rblocked = check_blocked_normalized(st, resolved, strlen(resolved), is_write);
        if (rblocked != 0) {
            return sd_blocked_to_verdict(rblocked);
        }
        struct stat rsb;
        if (stat(resolved, &rsb) == 0 && sd_mode_is_privileged_binary(&rsb)) {
            return SD_SANDBOX_DENY_ENOENT;
        }
    } else if (norm[0] == '/' && slash && slash > norm) {
        char parent[PATH_MAX];
        size_t parent_len = (size_t)(slash - norm);
        if (parent_len < sizeof(parent)) {
            memcpy(parent, norm, parent_len);
            parent[parent_len] = '\0';
            if (realpath(parent, resolved) != NULL) {
                char full[PATH_MAX];
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n <= 0 || (size_t)n >= sizeof(full)) return SD_SANDBOX_DENY_EACCES;
                int pblocked = check_blocked_normalized(st, full, (size_t)n, is_write);
                if (pblocked != 0) {
                    return sd_blocked_to_verdict(pblocked);
                }
            }
        }
    }
    return SD_SANDBOX_ALLOW;
}

static inline int sd_path_sandbox_allowed_impl(const char *path, int is_write) {
    return sd_path_sandbox_allowed_ex(path, is_write, NULL);
}

int sd_path_sandbox_check(const char *path, int is_write) {
    return sd_path_sandbox_allowed_ex(path, is_write ? 1 : 0, NULL);
}

int sd_path_sandbox_allowed(const char *path) {
    return sd_path_sandbox_allowed_ex(path, 0, NULL) > 0 ? 1 : 0;
}

int sd_path_sandbox_allowed_write(const char *path) {
    return sd_path_sandbox_allowed_ex(path, 1, NULL) > 0 ? 1 : 0;
}

/* Strictly async-signal-safe and vfork-safe execve check: uses only stack
 * buffers, an atomic load of the configured state, and POSIX async-signal-safe
 * syscalls (no malloc, no pthread_mutex_lock, no realpath, no snprintf).
 * Returns 0 if allowed, or -EACCES / -ENOENT if denied. */
int sd_path_sandbox_exec_allowed(const char *path) {
    if (!path || !path[0]) return 0;
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (!st || !st->enabled) return 0;

    char norm[PATH_MAX];
    size_t norm_len = normalize_lexical(path, norm, sizeof(norm));
    if (norm_len == 0) return -EACCES;

    if (sd_is_hidden_root_tool_lexical(norm, norm_len)) return -ENOENT;

    int blocked = check_blocked_normalized(st, norm, norm_len, 0);
    if (blocked != 0) return -blocked;

    const char *check_path = norm;
    char realbuf[PATH_MAX];
    struct stat sb;
    int have_stat = 0;

#ifdef O_PATH
    int pfd = (int)syscall(SYS_openat, AT_FDCWD, norm, O_PATH | O_CLOEXEC, 0);
    if (pfd >= 0) {
        char fdlink[64];
        static const char kPrefix[] = "/proc/self/fd/";
        memcpy(fdlink, kPrefix, sizeof(kPrefix) - 1);
        char digits[24];
        size_t dlen = 0;
        unsigned int v = (unsigned int)pfd;
        do {
            digits[dlen++] = (char)('0' + (v % 10U));
            v /= 10U;
        } while (v > 0 && dlen < sizeof(digits));
        size_t pos = sizeof(kPrefix) - 1;
        while (dlen > 0) fdlink[pos++] = digits[--dlen];
        fdlink[pos] = '\0';

        ssize_t rlen = readlink(fdlink, realbuf, sizeof(realbuf) - 1);
        if (fstat(pfd, &sb) == 0) {
            have_stat = 1;
        }
        (void)close(pfd);

        if (rlen > 0 && (size_t)rlen < sizeof(realbuf)) {
            realbuf[rlen] = '\0';
            blocked = check_blocked_normalized(st, realbuf, (size_t)rlen, 0);
            if (blocked != 0) return -blocked;
            check_path = realbuf;
        }
    }
#endif
    if (!have_stat && stat(check_path, &sb) == 0) {
        have_stat = 1;
    }
    if (have_stat && sd_mode_is_privileged_binary(&sb)) {
        return -ENOENT;
    }
#ifdef SYS_getxattr
    if (have_stat && S_ISREG(sb.st_mode)) {
        if (syscall(SYS_getxattr, check_path, "security.capability", NULL, 0) > 0) {
            return -ENOENT;
        }
    }
#endif
    return 0;
}

static int fopen_mode_implies_write(const char *mode) {
    if (!mode) return 0;
    for (const char *p = mode; *p; ++p) {
        if (*p == 'w' || *p == 'a' || *p == '+') return 1;
    }
    return 0;
}

static int sd_openat_check_ex(int dirfd, const char *pathname, int is_write,
                              int *leaf_may_affect_dirs_out) {
    if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 1;
    if (!pathname || !pathname[0]) return 1;
    if (pathname[0] == '/' || dirfd == AT_FDCWD) {
        return sd_path_sandbox_allowed_ex(pathname, is_write, leaf_may_affect_dirs_out);
    }
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) {
        /* Fail-closed when dirfd cannot be resolved under an active sandbox. */
        const SdSandboxState *st = get_sandbox_state();
        return (st && st->enabled) ? 0 : 1;
    }
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int len = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, pathname);
    if (len <= 0 || (size_t)len >= sizeof(combined)) {
        return 0;
    }
    return sd_path_sandbox_allowed_ex(combined, is_write, leaf_may_affect_dirs_out);
}

/* Even access(W_OK) is a lookup. Keep missing Android packages distinct
 * from protected entries, but never soften an actual mutation denial. */
static int sd_lookup_check_at(int dirfd, const char *pathname, int is_write) {
    int verdict = sd_openat_check_ex(dirfd, pathname, is_write, NULL);
    if (verdict != SD_SANDBOX_DENY_EACCES || !pathname) return verdict;
    char norm[PATH_MAX];
    const char *path = pathname;
    if (!fast_canonical_len(path) &&
        sd_resolve_view_path(getpid(), dirfd, path, norm, sizeof(norm)))
        path = norm;
    if (!strncmp(path, "/data/", 6)) {
        struct stat st;
        if (fstatat(dirfd, pathname, &st, AT_SYMLINK_NOFOLLOW) &&
            (errno == ENOENT || errno == ENOTDIR))
            return SD_SANDBOX_DENY_ENOENT;
    }
    return verdict;
}

int sd_path_sandbox_check_at(int dirfd, const char *pathname, int is_write) {
    return sd_openat_check_ex(dirfd, pathname, is_write ? 1 : 0, NULL);
}

static bool apply_font_override(char **path) {
    bool (*fn)(char **) = __atomic_load_n(&g_font_override_fn, __ATOMIC_ACQUIRE);
    if (fn) return fn(path);
    return false;
}

extern int sd_ashmem_open_fallback(int flags);

static int maybe_ashmem_fallback(const char *target, int flags, int fd) {
    if (fd < 0 && target && strcmp(target, "/dev/ashmem") == 0 &&
        (errno == EACCES || errno == EPERM || errno == ENOENT || errno == ENODEV)) {
        return sd_ashmem_open_fallback(flags);
    }
    return fd;
}

#ifndef SD_HOST_BINDER_PATH
#define SD_HOST_BINDER_PATH "/dev/binder"
#endif

#ifndef SD_PRIVATE_BINDER_PATH
#define SD_PRIVATE_BINDER_PATH "/home/art/runtime/binder/binder"
#endif

#ifndef SD_HOST_SYSTEM_DIR
#define SD_HOST_SYSTEM_DIR "/system"
#endif

#ifndef SD_HOST_SDCARD_DIR
#define SD_HOST_SDCARD_DIR "/sdcard"
#endif

#ifndef SD_HOST_STORAGE_EMULATED_DIR
#define SD_HOST_STORAGE_EMULATED_DIR "/storage/emulated/0"
#endif

/* On non-hybris binderfs hosts, /dev/binder may be
 * absent or a 0-byte regular placeholder file while SailDroid's real kernel
 * binderfs character device lives at /home/art/runtime/binder/binder. Route
 * guest /dev/binder probes/opens to the real private binderfs char device when
 * /dev/binder is not an accessible character device. */
const char *sd_compat_remap_binder_path(const char *path) {
    if (!path || strcmp(path, SD_HOST_BINDER_PATH) != 0) {
        return path;
    }
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st, bst;
        int dev_ok = (stat(SD_HOST_BINDER_PATH, &st) == 0 && S_ISCHR(st.st_mode) &&
                      access(SD_HOST_BINDER_PATH, R_OK | W_OK) == 0);
        int priv_ok = (stat(SD_PRIVATE_BINDER_PATH, &bst) == 0 && S_ISCHR(bst.st_mode) &&
                       access(SD_PRIVATE_BINDER_PATH, R_OK | W_OK) == 0);
        v = (!dev_ok && priv_ok) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v ? SD_PRIVATE_BINDER_PATH : path;
}

static int sd_host_has_system_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st;
        v = (stat(SD_HOST_SYSTEM_DIR, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_host_has_sdcard_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st;
        v = (stat(SD_HOST_SDCARD_DIR, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_host_has_storage_emulated_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st;
        v = (stat(SD_HOST_STORAGE_EMULATED_DIR, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_path_has_dotdot(const char *p) {
    if (!p) return 0;
    const char *s = p;
    while (*s) {
        if (s[0] == '.' && s[1] == '.' && (s[2] == '/' || s[2] == '\0')) {
            if (s == p || s[-1] == '/') return 1;
        }
        ++s;
    }
    return 0;
}

/* Resolve dirfd in the caller's process. A symlink followed by ".." must
 * be walked by the filesystem before the remaining components are matched.
 * The final component stays lexical for *at(AT_SYMLINK_NOFOLLOW). */
size_t sd_resolve_view_path(pid_t tid, int dirfd, const char *path, char *out, size_t cap) {
    if (!path || !*path || !out || cap < 2) return 0;
    char absolute[PATH_MAX * 2];
    if (*path != '/') {
        char link[64], base[PATH_MAX];
        if (dirfd == AT_FDCWD)
            snprintf(link, sizeof(link), "/proc/%d/cwd", (int)tid);
        else if (dirfd >= 0)
            snprintf(link, sizeof(link), "/proc/%d/fd/%d", (int)tid, dirfd);
        else return 0;
        struct stat st;
        if (dirfd != AT_FDCWD && (stat(link, &st) != 0 || !S_ISDIR(st.st_mode))) return 0;
        ssize_t n = readlink(link, base, sizeof(base));
        if (n <= 0 || (size_t)n >= sizeof(base) || base[0] != '/') return 0;
        base[n] = '\0';
        int len = snprintf(absolute, sizeof(absolute), "%s/%s", base, path);
        if (len < 0 || (size_t)len >= sizeof(absolute)) return 0;
        path = absolute;
    }
    char resolved[PATH_MAX * 2];
    if (sd_path_has_dotdot(path)) {
        const char *last = NULL;
        for (const char *p = path; (p = strstr(p, "/..")); ++p)
            if (!p[3] || p[3] == '/') last = p + 3;
        if (!last) return 0;
        char prefix[PATH_MAX], parent[PATH_MAX];
        size_t len = (size_t)(last - path);
        if (len >= sizeof(prefix)) return 0;
        memcpy(prefix, path, len);
        prefix[len] = '\0';
        if (!realpath(prefix, parent)) return 0;
        int n = snprintf(resolved, sizeof(resolved), "%s%s", parent, last);
        if (n < 0 || (size_t)n >= sizeof(resolved)) return 0;
        path = resolved;
    }
    return normalize_lexical(path, out, cap);
}

static int sd_join_parts(char *out, size_t cap, const char *a, const char *b, const char *c) {
    size_t na = strlen(a), nb = strlen(b), nc = strlen(c);
    if (na + nb + nc >= cap) return 0;
    memcpy(out, a, na);
    memcpy(out + na, b, nb);
    memcpy(out + na + nb, c, nc + 1);
    return 1;
}

/* No realpath or stdio from SIGSYS. Resolve directory descriptors and ".."
 * prefixes through the kernel, so symlink/.. retains VFS semantics. */
size_t sd_local_view_path(int dirfd, const char *path, char *out) {
    if (!*path) return 0;
    const char *last = NULL;
    for (const char *p = path; *p; ) {
        while (*p == '/') ++p;
        if (p[0] == '.' && p[1] == '.' && (!p[2] || p[2] == '/')) last = p + 2;
        while (*p && *p != '/') ++p;
    }
    if (!last && *path == '/') return normalize_lexical(path, out, PATH_MAX);
    char base[PATH_MAX], absolute[PATH_MAX];
    int fd = dirfd;
    if (last) {
        size_t n = (size_t)(last - path);
        if (n >= sizeof(absolute)) return 0;
        memcpy(absolute, path, n);
        absolute[n] = '\0';
        fd = syscall(SYS_openat, dirfd, absolute, O_PATH | O_DIRECTORY | O_CLOEXEC, 0);
        if (fd < 0) return 0;
        path = last;
    }
    char link[64] = "/proc/self/cwd";
    struct stat st;
    if (fd != AT_FDCWD) {
        if (fd < 0 || fstat(fd, &st) || !S_ISDIR(st.st_mode)) {
            if (last) close(fd);
            return 0;
        }
        sd_proc_fd_path(link, fd);
    }
    ssize_t n = syscall(SYS_readlinkat, AT_FDCWD, link, base, sizeof(base));
    if (last) close(fd);
    if (n <= 0 || (size_t)n >= sizeof(base) || base[0] != '/') return 0;
    base[n] = '\0';
    if (!sd_join_parts(absolute, sizeof(absolute), base, "/", path)) return 0;
    return normalize_lexical(absolute, out, PATH_MAX);
}

int sd_guest_exe_link(const char *path, pid_t owner, pid_t tid) {
    if (strncmp(path, "/proc/", 6)) return 0;
    const char *p = path + 6;
    if (!strcmp(p, "self/exe") || !strcmp(p, "thread-self/exe")) return 1;
    if (!strncmp(p, "self/task/", 10)) {
        p += 10;
        const char *end = p;
        while (*end >= '0' && *end <= '9') ++end;
        if (end == p || end - p > 10 || strcmp(end, "/exe")) return 0;
        char task[64];
        char *tail = stpcpy(sd_append_id(stpcpy(task, "/proc/"), owner), "/task/");
        memcpy(tail, p, end - p);
        tail[end - p] = '\0';
        return !access(task, F_OK);
    }
    if (*p < '1' || *p > '9') return 0;
    unsigned id = 0;
    do {
        id = id * 10 + (*p++ - '0');
        if (id > 4194304) return 0;
    } while (*p >= '0' && *p <= '9');
    return !strcmp(p, "/exe") && (id == (unsigned)owner || id == (unsigned)tid);
}

static const char *const sd_binder_devices[] = {
    "/dev/binder", "/dev/hwbinder", "/dev/vndbinder",
};

int sd_is_android_binder_dev_path(const char *path) {
    if (!path) return 0;
    for (size_t i = 0; i < sizeof(sd_binder_devices) / sizeof(sd_binder_devices[0]); ++i)
        if (!strcmp(path, sd_binder_devices[i])) return 1;
    return 0;
}

static int sd_dm_node_path(const char *path) {
    const char prefix[] = "/dev/block/dm-";
    if (strncmp(path, prefix, sizeof(prefix) - 1)) return 0;
    const char *p = path + sizeof(prefix) - 1;
    if (!*p) return 0;
    while (*p >= '0' && *p <= '9') ++p;
    return !*p;
}

static const char *sd_view_path_at(int dirfd, const char *path, char buf[PATH_MAX]) {
    if (!path || !*path || (*path == '/' && fast_canonical_len(path))) return path;
    size_t len = sd_resolve_view_path(getpid(), dirfd, path, buf, PATH_MAX);
    if (!len) return path;
    /* Keep the original dirfd and symlink semantics outside virtual trees. */
    if (sd_is_hidden_halium_extra_build_prop(buf, len) ||
        !strncmp(buf, "/proc/", 6) || sd_prop_index(buf) >= 0 ||
        sd_is_android_binder_dev_path(buf) || sd_dm_node_path(buf) || !strcmp(buf, "/dev/ashmem") ||
        !strncmp(buf, "/system/framework/", 18) || !strncmp(buf, "/system/bin/", 12) ||
        !strncmp(buf, "/system/lib64/", 14) || !strncmp(buf, "/sys/class/power_supply/", 24))
        return buf;
    return path;
}

/* Classify the caller's path, but keep it intact for the VFS (notably
 * lstat on a symlink with a trailing slash). Never resolve a relative *at
 * argument against the process cwd when the caller supplied a dirfd. */
static int sd_data_ancestor_at(int dirfd, const char *path) {
    if (!path || !*path) return 0;
    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 0;
    size_t len = fast_canonical_len(path);
    if (len) return sd_is_data_ancestor(path, len);
    char norm[PATH_MAX];
    len = sd_resolve_view_path(getpid(), dirfd, path, norm, sizeof(norm));
    return len && sd_is_data_ancestor(norm, len);
}

static const char *sd_remap_system_framework_jar(const char *root, const char *rest,
                                                 char *buf, size_t buf_sz) {
    if (strncmp(rest, "/framework/", 11) != 0) return NULL;
    if (sd_join_parts(buf, buf_sz, root, "/system", rest) && !access(buf, F_OK)) return buf;
    const char *sub = rest + 11;
    if (!strncmp(sub, "arm64/", 6) || !strncmp(sub, "arm/", 4)) {
        const char *slash = strchr(sub, '/');
        char mapped[96], prefix[32];
        size_t isa_len = (size_t)(slash - sub);
        if (slash && isa_len < sizeof(prefix) - 14 &&
            sd_translate_boot_filename(slash + 1, strlen(slash + 1), 0, mapped, sizeof(mapped))) {
            snprintf(prefix, sizeof(prefix), "/system/framework/%.*s/", (int)isa_len, sub);
            if (sd_join_parts(buf, buf_sz, root, prefix, mapped) && !access(buf, F_OK))
                return buf;
        }
        return NULL;
    }
    for (size_t i = 0; i < sizeof(sd_framework_jars) / sizeof(sd_framework_jars[0]); ++i) {
        if (strcmp(sub, sd_framework_jars[i].name)) continue;
        if (sd_join_parts(buf, buf_sz, root, "/java/dex/art/", sd_framework_jars[i].art_jar) &&
            !access(buf, F_OK)) return buf;
    }
    return NULL;
}

/* On non-Halium or minimal-Halium Linux hosts, top-level Android directories
 * (/system, /sdcard, /storage/emulated/0, /data/data/<pkg>) either do not exist
 * or carry only minimal Halium stubs (lacking framework.jar, fonts, etc.).
 * Transparently map standard Android paths into $ANDROID_ROOT, $SAILDROID_DATA_DIR,
 * and $EXTERNAL_STORAGE while preserving existing host /system files. */
/* Also used from SIGSYS. Use stack buffers and kernel directory records,
 * without readdir locks or a cached answer that survives driver hotplug. */
const char *sd_remap_battery_sysfs_path(const char *path, char *buf, size_t buf_sz) {
    static const char root[] = "/sys/class/power_supply/";
    static const char literal[] = "/sys/class/power_supply/battery";
    size_t prefix = sizeof(literal) - 1;
    if (!path || !buf || !path_is_prefix_len(path, strlen(path), literal, prefix)) return path;
    int saved = errno;
    const char *result = path;
    int dir = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) { errno = saved; return path; }
    char name[NAME_MAX + 1] = {0};
    union { struct dirent64 align; char data[1024]; } entries;
    for (;;) {
        long n = syscall(SYS_getdents64, dir, entries.data, sizeof(entries.data));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto done;
        if (!n) break;
        for (long i = 0; i < n; ) {
            const struct dirent64 *ent = (const struct dirent64 *)(entries.data + i);
            if (!ent->d_reclen || ent->d_reclen > n - i) goto done;
            i += ent->d_reclen;
            if (ent->d_name[0] == '.') continue;
            char leaf[NAME_MAX + sizeof("/type")];
            if (!sd_join_parts(leaf, sizeof(leaf), ent->d_name, "/type", "")) goto done;
            int fd = openat(dir, leaf, O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            char type[32];
            ssize_t size;
            do { size = read(fd, type, sizeof(type)); } while (size < 0 && errno == EINTR);
            close(fd);
            while (size > 0 && (type[size-1] == '\n' || type[size-1] == '\r')) --size;
            if (size != 7 || memcmp(type, "Battery", 7)) continue;
            /* A literal battery already resolves directly. With two other
             * candidates there is no unique alias, regardless of order. */
            if (!strcmp(ent->d_name, "battery") || *name) goto done;
            strcpy(name, ent->d_name);
        }
    }
    if (*name && sd_join_parts(buf, buf_sz, root, name, path + prefix)) result = buf;
done:
    close(dir);
    errno = saved;
    return result;
}

int sd_host_system_is_halium_newer(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        int has_apex = (access("/apex", F_OK) == 0 ||
                        access("/android/apex", F_OK) == 0 ||
                        access("/system/apex", F_OK) == 0 ||
                        access("/system/system_ext", F_OK) == 0);
        v = (has_apex && sd_host_has_system_dir()) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_host_system_is_halium_newer_cached(void) {
    return sd_host_system_is_halium_newer();
}

/* On Halium 10+ hosts (where /system/lib64/libc.so -> /apex/... and host
 * /system/lib64 DSOs carry Android 10-14 API notes), redirect guest accesses
 * of /system/lib64/<name> to SailDroid's matching API 28 payload under
 * $ANDROID_ROOT/android-libs/<name>. Returns buf on remap, or path unchanged. */
static char inline_root[PATH_MAX];
static _Atomic int inline_prepared;

static int sd_is_public_guest_lib_in_root_lib(const char *name) {
    if (!name) return 0;
    size_t n = strlen(name);
    if (n <= 6 || memcmp(name, "lib", 3) != 0 || memcmp(name + n - 3, ".so", 3) != 0)
        return 0;
    if (strncmp(name, "libsd", 5) == 0 || strcmp(name, "libskiko.so") == 0)
        return 0;
    if (n > 7 && memcmp(name + n - 7, "_bio.so", 7) == 0)
        return 0;
    return 1;
}

/* Redirect guest accesses of /system/lib64/<name> to SailDroid's matching
 * API 28 payload under $ANDROID_ROOT/{android-libs,lib}/<name> on ALL hosts
 * (including Android 9 / Halium 9 devices such as Pixel 3a XL where /apex is
 * absent), keeping on-disk ELF headers and symbol offsets 100% identical to
 * the DSOs mapped by bionic_translation and virtualized in /proc/self/maps. */
const char *sd_remap_halium_system_lib64(const char *path, char *buf, size_t buf_sz) {
    if (!path || !buf || buf_sz < 64) return path;
    if (strncmp(path, "/system/lib64/", 14) != 0) return path;
    const char *name = path + 14;
    if (!name[0] || strchr(name, '/') != NULL || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return path;
    }
    const char *root = atomic_load(&inline_prepared) ? inline_root : getenv("ANDROID_ROOT");
    if (!root || root[0] != '/') return path;
    if (sd_join_parts(buf, buf_sz, root, "/android-libs/", name) && !access(buf, F_OK)) {
        return buf;
    }
    if (sd_is_public_guest_lib_in_root_lib(name) &&
        sd_join_parts(buf, buf_sz, root, "/lib/", name) && !access(buf, F_OK)) {
        return buf;
    }
    return path;
}

/* Hide Halium 10+ /system/lib64/<name> entries that have no matching SailDroid
 * API 28 library when they are APEX symlinks or newer-API system_server DSOs. */
int sd_is_hidden_halium_system_lib64(const char *path) {
    if (!path || strncmp(path, "/system/lib64/", 14) != 0) return 0;
    const char *name = path + 14;
    if (!name[0] || strchr(name, '/') != NULL) return 0;
    if (!sd_host_system_is_halium_newer()) return 0;
    char tmp[PATH_MAX];
    if (sd_remap_halium_system_lib64(path, tmp, sizeof(tmp)) != path) {
        return 0;
    }
    if (strcmp(name, "libandroid_servers.so") == 0) {
        return 1;
    }
    char linkbuf[PATH_MAX];
    ssize_t ln = readlink(path, linkbuf, sizeof(linkbuf) - 1);
    if (ln > 0) {
        linkbuf[ln] = '\0';
        if (strncmp(linkbuf, "/apex/", 6) == 0 || strncmp(linkbuf, "/android/", 9) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Environment discovery is complete before filter installation. */
const char *sd_inline_remap(const char *path, char *out, int write, int framework) {
    const char *binder = sd_compat_remap_binder_path(path);
    if (binder != path) return binder;
    const SdSandboxState *st = atomic_load(&g_sandbox_state);
    if (st && st->enabled && st->own_data_len) {
        const char *sub = !strncmp(path, "/data/user/0/", 13) ? path + 13 :
                          !strncmp(path, "/data/data/", 11) ? path + 11 : NULL;
        if (sub && path_is_prefix_len(sub, strlen(sub), st->package, st->package_len) &&
            sd_join_parts(out, PATH_MAX, st->own_data_dir, "", sub + st->package_len))
            return out;
    }
    if (write) return path;
    const char *battery = sd_remap_battery_sysfs_path(path, out, PATH_MAX);
    if (battery != path) return battery;
    if (inline_root[0]) {
        if ((!strcmp(path, "/system/bin/app_process64") || !strcmp(path, "/system/bin/app_process")) &&
            access(path, F_OK) &&
            sd_join_parts(out, PATH_MAX, inline_root, "/bin/dalvikvm", "") && !access(out, F_OK))
            return out;
        if (framework && !strncmp(path, "/system/framework/", 18) &&
            sd_remap_system_framework_jar(inline_root, path + 7, out, PATH_MAX)) return out;
        int prop = sd_prop_index(path);
        if (prop >= 0 && sd_join_parts(out, PATH_MAX, inline_root, "",
                prop == SD_PROP_SYSTEM ? "/build.prop" : "/vendor/build.prop") &&
            !access(out, R_OK)) return out;
    }
    return sd_remap_halium_system_lib64(path, out, PATH_MAX);
}

const char *sd_compat_remap_android_path(const char *path, char *buf, size_t buf_sz) {
    if (!path || path[0] != '/') {
        return path;
    }
    const char *remapped = sd_compat_remap_binder_path(path);
    if (remapped != path) {
        return remapped;
    }
    if (!buf || buf_sz < 64 || sd_path_has_dotdot(path)) {
        return path;
    }
    remapped = sd_remap_battery_sysfs_path(path, buf, buf_sz);
    if (remapped != path) {
        return remapped;
    }

    if (strncmp(path, "/data/", 6) == 0) {
        const SdSandboxState *st = get_sandbox_state();
        if (st && st->package_len > 0 && st->own_data_len > 0) {
            const char *sub = NULL;
            const char *target_base = st->own_data_dir;
            if (strncmp(path, "/data/data/", 11) == 0) {
                sub = path + 11;
            } else if (strncmp(path, "/data/user/0/", 13) == 0) {
                sub = path + 13;
            } else if (strncmp(path, "/data/user_de/0/", 16) == 0 && st->own_de_len > 0) {
                sub = path + 16;
                target_base = st->own_de_dir;
            }
            if (sub && strncmp(sub, st->package, st->package_len) == 0 &&
                (sub[st->package_len] == '\0' || sub[st->package_len] == '/')) {
                const char *tail = sub + st->package_len;
                int n = snprintf(buf, buf_sz, "%s%s", target_base, tail);
                if (n > 0 && (size_t)n < buf_sz) {
                    return buf;
                }
            }
        }
    }

    if (strcmp(path, "/usr/bin/getprop") == 0) {
        const char *pkg = getenv("SAILDROID_PACKAGE");
        const char *root = getenv("ANDROID_ROOT");
        if (pkg && pkg[0] && root && root[0] == '/') {
            int n = snprintf(buf, buf_sz, "%s/bin/getprop", root);
            if (n > 0 && (size_t)n < buf_sz && access(buf, X_OK) == 0) {
                return buf;
            }
        }
    }

    if (!strcmp(path, "/vendor/build.prop")) {
        const char *root = getenv("ANDROID_ROOT");
        if (root && *root == '/') {
            int n = snprintf(buf, buf_sz, "%s/vendor/build.prop", root);
            if (n > 0 && (size_t)n < buf_sz && access(buf, R_OK) == 0) return buf;
        }
    }

    if (strncmp(path, "/system", 7) == 0 && (path[7] == '\0' || path[7] == '/')) {
        const char *root = getenv("ANDROID_ROOT");
        const char *rest = path + 7;
        if (strcmp(rest, "/build.prop") == 0 && root && root[0] == '/') {
            int n = snprintf(buf, buf_sz, "%s/build.prop", root);
            if (n > 0 && (size_t)n < buf_sz &&
                (!sd_host_has_system_dir() || access(buf, R_OK) == 0)) {
                return buf;
            }
        }
        /* Keep the private commands and POSIX shell consistent with bootstrap
         * even if the host already has Android commands with the same names. */
        if (!strncmp(rest, "/bin/", 5) && sd_is_private_command(rest + 5) &&
            root && root[0] == '/') {
            int n = snprintf(buf, buf_sz, "%s%s", root, rest);
            if (n > 0 && (size_t)n < buf_sz && access(buf, X_OK) == 0) return buf;
        }
        if (!strcmp(rest, "/bin/sh")) {
            if (access("/bin/sh", X_OK) == 0) return "/bin/sh";
            if (access("/usr/bin/sh", X_OK) == 0) return "/usr/bin/sh";
        }
        if (strncmp(rest, "/lib64/", 7) == 0) {
            const char *lib_map = sd_remap_halium_system_lib64(path, buf, buf_sz);
            if (lib_map != path) return lib_map;
        }
        if (root && root[0] == '/' && strncmp(rest, "/framework/", 11) == 0) {
            const char *jar_map = sd_remap_system_framework_jar(root, rest, buf, buf_sz);
            if (jar_map) return jar_map;
        }
        if (sd_host_has_system_dir()) {
            /* If the host /system actually has the requested file (e.g. HADK full
             * system or Halium vendor libs), use it directly; if missing on minimal
             * Halium /system (e.g. /system/framework/framework.jar), fall back to
             * SailDroid's $ANDROID_ROOT payload. */
            if (rest[0] == '\0' || (rest[0] == '/' && rest[1] == '\0') ||
                access(path, F_OK) == 0) {
                return path;
            }
            if (root && root[0] == '/') {
                const char *jar_map = sd_remap_system_framework_jar(root, rest, buf, buf_sz);
                if (jar_map) return jar_map;
                if ((strncmp(rest, "/etc/", 5) == 0) ||
                    (strncmp(rest, "/fonts/", 7) == 0) ||
                    (strncmp(rest, "/usr/", 5) == 0)) {
                    int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
                    if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                        return buf;
                    }
                }
                if (strncmp(rest, "/bin/", 5) == 0) {
                    if ((!strcmp(rest, "/bin/app_process64") || !strcmp(rest, "/bin/app_process")) &&
                        snprintf(buf, buf_sz, "%s/bin/dalvikvm", root) < (int)buf_sz &&
                        access(buf, F_OK) == 0) {
                        return buf;
                    }
                    int n = snprintf(buf, buf_sz, "%s/bin%s", root, rest + 4);
                    if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                        return buf;
                    }
                }
            }
            return path;
        }
        if (!root || root[0] != '/') {
            return path;
        }
        if (rest[0] == '\0' || (rest[0] == '/' && rest[1] == '\0')) {
            int n = snprintf(buf, buf_sz, "%s/system", root);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strcmp(rest, "/build.prop") == 0) {
            int n = snprintf(buf, buf_sz, "%s/build.prop", root);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        const char *jar_map = sd_remap_system_framework_jar(root, rest, buf, buf_sz);
        if (jar_map) return jar_map;
        if (strncmp(rest, "/etc", 4) == 0 && (rest[4] == '\0' || rest[4] == '/')) {
            int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if ((strncmp(rest, "/fonts", 6) == 0 && (rest[6] == '\0' || rest[6] == '/')) ||
            (strncmp(rest, "/framework", 10) == 0 && (rest[10] == '\0' || rest[10] == '/')) ||
            (strncmp(rest, "/usr", 4) == 0 && (rest[4] == '\0' || rest[4] == '/'))) {
            int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strncmp(rest, "/bin", 4) == 0 && (rest[4] == '\0' || rest[4] == '/')) {
            const char *sub = rest + 4;
            if (sub[0] == '\0' || (sub[0] == '/' && sub[1] == '\0')) {
                int n = snprintf(buf, buf_sz, "%s/bin", root);
                return (n > 0 && (size_t)n < buf_sz) ? buf : path;
            }
            if ((!strcmp(sub, "/app_process64") || !strcmp(sub, "/app_process")) &&
                snprintf(buf, buf_sz, "%s/bin/dalvikvm", root) < (int)buf_sz &&
                access(buf, F_OK) == 0) {
                return buf;
            }
            int n = snprintf(buf, buf_sz, "%s/bin%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "/usr/bin%s", sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "/bin%s", sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            if (!strcmp(sub, "/ip") || !strcmp(sub, "/ifconfig") || !strcmp(sub, "/netstat")) {
                n = snprintf(buf, buf_sz, "/sbin%s", sub);
                if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                    return buf;
                }
                n = snprintf(buf, buf_sz, "/usr/sbin%s", sub);
                if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                    return buf;
                }
            }
            n = snprintf(buf, buf_sz, "%s/bin%s", root, sub);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strncmp(rest, "/lib64", 6) == 0 && (rest[6] == '\0' || rest[6] == '/')) {
            const char *sub = rest + 6;
            if (sub[0] == '\0' || (sub[0] == '/' && sub[1] == '\0')) {
                int n = snprintf(buf, buf_sz, "%s/android-libs", root);
                return (n > 0 && (size_t)n < buf_sz) ? buf : path;
            }
            int n = snprintf(buf, buf_sz, "%s/android-libs%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "%s/lib%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "%s/android-libs%s", root, sub);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
        if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
            return buf;
        }
        n = snprintf(buf, buf_sz, "%s%s", root, rest);
        if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
            return buf;
        }
        return path;
    }

    if (strncmp(path, "/sdcard", 7) == 0 && (path[7] == '\0' || path[7] == '/')) {
        if (sd_host_has_sdcard_dir()) {
            return path;
        }
        const char *ext = getenv("EXTERNAL_STORAGE");
        if (!ext || ext[0] != '/') {
            return path;
        }
        int n = snprintf(buf, buf_sz, "%s%s", ext, path + 7);
        return (n > 0 && (size_t)n < buf_sz) ? buf : path;
    }

    if (strncmp(path, "/storage/emulated/0", 19) == 0 &&
        (path[19] == '\0' || path[19] == '/')) {
        if (sd_host_has_storage_emulated_dir()) {
            return path;
        }
        const char *ext = getenv("EXTERNAL_STORAGE");
        if (!ext || ext[0] != '/') {
            return path;
        }
        int n = snprintf(buf, buf_sz, "%s%s", ext, path + 19);
        return (n > 0 && (size_t)n < buf_sz) ? buf : path;
    }

    if (strncmp(path, "/storage/self/primary", 21) == 0 &&
        (path[21] == '\0' || path[21] == '/')) {
        struct stat st;
        if (stat("/storage/self/primary", &st) == 0 && S_ISDIR(st.st_mode)) {
            return path;
        }
        const char *ext = getenv("EXTERNAL_STORAGE");
        if (!ext || ext[0] != '/') {
            return path;
        }
        int n = snprintf(buf, buf_sz, "%s%s", ext, path + 21);
        return (n > 0 && (size_t)n < buf_sz) ? buf : path;
    }

    return path;
}

/* Render live guest /system/build.prop text coherent with SailDroid's active
 * SystemProperties (shared by Bionic open/stat and seccomp inline supervisor). */
int sd_render_runtime_build_prop(int (*prop_get)(const char *, char *),
                                 char **out_buf, size_t *out_len) {
    if (!out_buf || !out_len) return -1;
    *out_buf = NULL;
    *out_len = 0;
    const char *root = getenv("ANDROID_ROOT");
    if (!root || root[0] != '/') {
        return -1;
    }
    char base_path[PATH_MAX];
    int bn = snprintf(base_path, sizeof(base_path), "%s/build.prop", root);
    if (bn <= 0 || (size_t)bn >= sizeof(base_path)) {
        return -1;
    }
    FILE *fp = fopen(base_path, "r");
    if (!fp) {
        return -1;
    }

    static const char *const kExtraKeys[] = {
        "ro.build.user",
        "ro.build.host",
        "ro.product.board",
        "ro.board.platform",
        "ro.build.product",
        "ro.build.flavor",
        "ro.build.date.utc",
        "ro.build.display.id",
        "ro.build.description",
        "ro.build.characteristics",
        "ro.boot.hardware",
        "ro.hardware",
        "ro.sf.lcd_density",
        "ro.product.locale",
        "ro.product.vendor.manufacturer",
        "ro.product.vendor.brand",
        "ro.product.vendor.model",
        "ro.product.vendor.name",
        "ro.product.vendor.device",
        "ro.vendor.build.fingerprint",
        "ro.adb.secure",
        "ro.secure",
        "ro.boot.verifiedbootstate",
        "ro.boot.flash.locked",
        "ro.boot.vbmeta.device_state",
        "ro.boot.vbmeta.hash_alg",
        "ro.boot.vbmeta.digest",
        "ro.boot.veritymode",
        "ro.crypto.state",
        "ro.allow.mock.location",
        "dalvik.vm.isa.arm64.variant",
        "dalvik.vm.isa.arm64.features",
        "dalvik.vm.isa.arm.variant",
        "dalvik.vm.isa.arm.features",
        "ro.config.ringtone",
        "ro.config.notification_sound",
        "ro.config.alarm_alert",
        "debug.atrace.tags.enableflags",
    };
    const size_t extra_count = sizeof(kExtraKeys) / sizeof(kExtraKeys[0]);
    unsigned char extra_seen[64] = {0};

    size_t cap = 4096;
    size_t used = 0;
    char *out = (char *)malloc(cap);
    if (!out) {
        fclose(fp);
        return -1;
    }

    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        char rendered[512];
        const char *emit = line;
        size_t emit_len = strlen(line);
        if (eq && line[0] != '#' && line[0] != '\n' && line[0] != '\r') {
            size_t klen = (size_t)(eq - line);
            if (klen > 0 && klen < 128) {
                char key[128];
                memcpy(key, line, klen);
                key[klen] = '\0';
                for (size_t i = 0; i < extra_count; ++i) {
                    if (strcmp(key, kExtraKeys[i]) == 0) {
                        extra_seen[i] = 1;
                    }
                }
                if (prop_get) {
                    char live[128] = {0};
                    if (prop_get(key, live) > 0) {
                        int rn = snprintf(rendered, sizeof(rendered), "%s=%s\n", key, live);
                        if (rn > 0 && (size_t)rn < sizeof(rendered)) {
                            emit = rendered;
                            emit_len = (size_t)rn;
                        }
                    }
                }
            }
        }
        if (used + emit_len + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < used + emit_len + 1) ncap *= 2;
            char *next = (char *)realloc(out, ncap);
            if (!next) {
                free(out);
                fclose(fp);
                return -1;
            }
            out = next;
            cap = ncap;
        }
        memcpy(out + used, emit, emit_len);
        used += emit_len;
    }
    if (ferror(fp)) {
        free(out);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    if (prop_get) {
        for (size_t i = 0; i < extra_count; ++i) {
            if (extra_seen[i]) continue;
            char live[128] = {0};
            if (prop_get(kExtraKeys[i], live) > 0) {
                char rendered[256];
                int rn = snprintf(rendered, sizeof(rendered), "%s=%s\n", kExtraKeys[i], live);
                if (rn > 0 && (size_t)rn < sizeof(rendered)) {
                    if (used + (size_t)rn + 2 > cap) {
                        size_t ncap = cap * 2;
                        while (ncap < used + (size_t)rn + 2) ncap *= 2;
                        char *next = (char *)realloc(out, ncap);
                        if (!next) {
                            free(out);
                            return -1;
                        }
                        out = next;
                        cap = ncap;
                    }
                    if (used && out[used - 1] != '\n') out[used++] = '\n';
                    memcpy(out + used, rendered, (size_t)rn);
                    used += (size_t)rn;
                }
            }
        }
    }
    out[used] = '\0';
    *out_buf = out;
    *out_len = used;
    return 0;
}

/* A memfd is born O_RDWR. Reopen the sealed file, never dup its writable
 * description. O_NOFOLLOW applies to the guest file, not this internal link. */
int sd_reopen_snapshot(int fd, int flags) {
    if (!(flags & O_PATH) && ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC))) {
        errno = EACCES;
        return -1;
    }
    if (!(flags & O_PATH) && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        errno = EEXIST;
        return -1;
    }
    char link[64];
    sd_proc_fd_path(link, fd);
    return open(link, O_RDONLY | (flags & (O_CLOEXEC | O_PATH | O_DIRECTORY |
                                           O_NONBLOCK | O_APPEND | O_NOCTTY | O_SYNC)));
}

static int sd_write_all(int fd, const char *data, size_t len) {
    for (size_t pos = 0; pos < len; ) {
        ssize_t n = write(fd, data + pos, len - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) errno = EIO;
            return -1;
        }
        pos += (size_t)n;
    }
    return 0;
}

static int sd_write_snapshot(int fd, const char *data, size_t len) {
    if (sd_write_all(fd, data, len) < 0 || fchmod(fd, 0444) != 0) return -1;
    return fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
}

static int sd_snapshot(const char *path, const char *data, size_t len, int flags) {
    int fd = (int)syscall(SYS_memfd_create, path, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    int result = sd_write_snapshot(fd, data, len) < 0 ? -1 : sd_reopen_snapshot(fd, flags);
    int saved = errno;
    close(fd);
    errno = saved;
    return result;
}

/* Cold start installs the supervisor before JNI imports the property table.
 * Pass an O_RDONLY reference at handoff. F_SEAL_SEAL is the publication
 * barrier, so neither path can open an empty or partially written file. */
static pthread_mutex_t g_prop_lock = PTHREAD_MUTEX_INITIALIZER;
struct sd_prop_file {
    int fd;
    struct stat identity;
};
static struct sd_prop_file g_props[SD_PROP_COUNT] = {{.fd = -1}, {.fd = -1}};

static int sd_matches_prop(const struct sd_prop_file *file, const struct stat *st) {
    return file->fd >= 0 && st->st_dev == file->identity.st_dev &&
           st->st_ino == file->identity.st_ino;
}

void sd_fixup_prop_stat(struct stat *st) {
    if (!S_ISREG(st->st_mode) || st->st_nlink) return;
    pthread_mutex_lock(&g_prop_lock);
    for (int i = 0; i < SD_PROP_COUNT; ++i)
        if (sd_matches_prop(&g_props[i], st)) sd_prop_metadata(st);
    pthread_mutex_unlock(&g_prop_lock);
}

static int sd_render_vendor_prop(int (*get)(const char *, char *), char **text, size_t *len) {
    static const char *const fields[] = {
        "manufacturer", "brand", "model", "name", "device"
    };
    static const char *const build[] = {
        "fingerprint", "date.utc", "id", "type", "tags", "user", "host",
        "version.release", "version.sdk", "version.incremental"
    };
    FILE *out = open_memstream(text, len);
    if (!out) return -1;
    char key[96], value[128];
    for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        snprintf(key, sizeof(key), "ro.product.vendor.%s", fields[i]);
        if (get(key, value) <= 0) {
            snprintf(key, sizeof(key), "ro.product.%s", fields[i]);
            if (get(key, value) <= 0) continue;
        }
        fprintf(out, "ro.product.vendor.%s=%s\n", fields[i], value);
    }
    for (size_t i = 0; i < sizeof(build) / sizeof(*build); ++i) {
        snprintf(key, sizeof(key), "ro.build.%s", build[i]);
        if (get(key, value) > 0) fprintf(out, "ro.vendor.build.%s=%s\n", build[i], value);
    }
    if (get("ro.build.version.sdk", value) > 0)
        fprintf(out, "ro.product.first_api_level=%s\n", value);
    if (get("ro.board.platform", value) > 0) fprintf(out, "ro.board.platform=%s\n", value);
    if (get("ro.hardware", value) > 0) fprintf(out, "ro.hardware=%s\n", value);
    int failed = ferror(out);
    if (fclose(out) || failed || !*len) {
        free(*text);
        return -1;
    }
    return 0;
}

static int sd_same_prop_inode(const struct sd_prop_file *file, int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 && sd_matches_prop(file, &st);
}

int sd_build_prop_ready(int fd) {
    if (fd < 0) return 0;
    const int required = F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    int seals = fcntl(fd, F_GET_SEALS);
    return seals >= 0 && (seals & required) == required;
}

static int sd_prepare_prop_locked(int index) {
    struct sd_prop_file *file = &g_props[index];
    const char *root = getenv("ANDROID_ROOT");
    if (!root || *root != '/') return -1;
    if (file->fd < 0) {
        int fd = (int)syscall(SYS_memfd_create, sd_prop_paths[index], MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd < 0) return -1;
        if (fchmod(fd, 0600) == 0 && fstat(fd, &file->identity) == 0)
            file->fd = sd_reopen_snapshot(fd, O_RDONLY | O_CLOEXEC);
        close(fd);
    }
    if (file->fd < 0 || !sd_same_prop_inode(file, file->fd)) return -1;
    if (sd_build_prop_ready(file->fd)) return file->fd;
    int (*get)(const char *, char *) = dlsym(RTLD_DEFAULT, "bionic___system_property_get");
    if (!get) return file->fd;
    char *text = NULL;
    size_t len = 0;
    int (*render)(int (*)(const char *, char *), char **, size_t *) =
        index == SD_PROP_VENDOR ? sd_render_vendor_prop : sd_render_runtime_build_prop;
    if (render(get, &text, &len) == 0) {
        char link[64];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", file->fd);
        int fd = open(link, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            /* A caller may have closed and reused the borrowed fd. Verify
             * the reopened writer itself before modifying any file. */
            if (sd_same_prop_inode(file, fd) && fcntl(fd, F_GET_SEALS) == 0 &&
                ftruncate(fd, 0) == 0 && sd_write_snapshot(fd, text, len) < 0)
                (void)fchmod(fd, 0600);
            close(fd);
        }
        free(text);
    }
    return file->fd;
}

int sd_prepare_prop_snapshot(int index) {
    if (index < 0 || index >= SD_PROP_COUNT) return -1;
    pthread_mutex_lock(&g_prop_lock);
    int fd = sd_prepare_prop_locked(index);
    pthread_mutex_unlock(&g_prop_lock);
    return fd;
}

int sd_prepare_runtime_build_prop(void) {
    /* JNI publishes both borrowed descriptors after importing the live table. */
    sd_prepare_prop_snapshot(SD_PROP_VENDOR);
    return sd_prepare_prop_snapshot(SD_PROP_SYSTEM);
}

static int sd_prop_fd_for_path(const char *path) {
    int index = sd_prop_index(path);
    if (index < 0) return -1;
    int fd = sd_prepare_prop_snapshot(index);
    return sd_build_prop_ready(fd) ? fd : -1;
}

int sd_maybe_open_runtime_build_prop(const char *path, int flags) {
    int fd = sd_prop_fd_for_path(path);
    return fd < 0 ? SD_NOT_VIRTUAL : sd_reopen_snapshot(fd, flags);
}

static int sd_virtual_access(int mode, int flags, int denied) {
    if ((mode & ~(R_OK | W_OK | X_OK)) ||
        (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))) {
        errno = EINVAL;
        return -1;
    }
    if (mode & denied) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

int sd_build_prop_access(int mode, int flags) {
    return sd_virtual_access(mode, flags, W_OK | X_OK);
}

/* Hide host-private GPU/driver mappings from guest reads of /proc/<self|pid>/maps
 * and /proc/<self|pid>/smaps:
 *  - On libhybris hosts: /usr/libexec/droid-hybris/... maps
 *    host private Bionic libdl.so/libc.so whose PLTGOT traps with SIGTRAP if an
 *    Android anti-cheat/APM library invokes their exports directly.
 *  - On Mesa/Zink/Turnip hosts: host GPU stack lives
 *    under the configured driver path (libgallium, libvulkan_freedreno, libgbm, mesa caches),
 *    which are host graphics internals never meant for guest Android DSO scans. */
static char g_custom_gpu_prefix[PATH_MAX];
static size_t g_custom_gpu_prefix_len = 0;
static pthread_once_t g_maps_filter_once = PTHREAD_ONCE_INIT;
static int g_maps_filter_mode = 0;

static void sd_init_maps_filter_mode(void) {
    int mode = 0;
    if (access("/usr/libexec/droid-hybris", F_OK) == 0 ||
        access("/android/system", F_OK) == 0 ||
        access("/android/vendor", F_OK) == 0 ||
        access("/usr/lib64/libhybris-common.so.1", F_OK) == 0 ||
        access("/usr/lib/libhybris-common.so.1", F_OK) == 0) {
        mode |= 1;
    }
    if ((mode & 1) &&
        (access("/android/system", F_OK) == 0 ||
         access("/system/lib64/libdroidmedia.so", F_OK) == 0 ||
         access("/system/lib64/libc.so", F_OK) == 0 ||
         access("/system/lib/libc.so", F_OK) == 0 ||
         access("/vendor/lib64", F_OK) == 0 ||
         access("/vendor/lib", F_OK) == 0 ||
         access("/apex", F_OK) == 0)) {
        mode |= 4;
    }
    const char *dri_path = getenv("LIBGL_DRIVERS_PATH");
    const char *mesa_ovr = getenv("MESA_LOADER_DRIVER_OVERRIDE");
    const char *vk_icd = getenv("VK_ICD_FILENAMES");
    const char *host_egl_dir = getenv("SAILDROID_HOST_EGL_DIR");
    if ((host_egl_dir && host_egl_dir[0] == '/') ||
        (dri_path && dri_path[0]) ||
        (mesa_ovr && mesa_ovr[0]) ||
        (vk_icd && vk_icd[0])) {
        mode |= 2;
    }
    const char *prefix_src = (dri_path && dri_path[0] == '/') ? dri_path
                           : (host_egl_dir && host_egl_dir[0] == '/') ? host_egl_dir : NULL;
    if (prefix_src) {
        /* e.g. "/custom-gpu/lib/dri" -> "/custom-gpu/" */
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s", prefix_src);
        char *colon = strchr(tmp, ':');
        if (colon) *colon = '\0';
        size_t n = strlen(tmp);
        while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
        if (n > 4 && strcmp(tmp + n - 4, "/dri") == 0) {
            tmp[n - 4] = '\0';
            n -= 4;
        }
        if (n > 4 && strcmp(tmp + n - 4, "/lib") == 0) {
            tmp[n - 4] = '\0';
            n -= 4;
        } else if (n > 6 && strcmp(tmp + n - 6, "/lib64") == 0) {
            tmp[n - 6] = '\0';
            n -= 6;
        }
        if (n > 1 &&
            strcmp(tmp, "/usr") != 0 &&
            strncmp(tmp, "/usr/lib", 8) != 0 &&
            strncmp(tmp, "/lib", 4) != 0 &&
            strncmp(tmp, "/opt/saildroid", 14) != 0 &&
            strncmp(tmp, "/home/art", 9) != 0 &&
            n + 2 < sizeof(g_custom_gpu_prefix)) {
            memcpy(g_custom_gpu_prefix, tmp, n);
            g_custom_gpu_prefix[n] = '/';
            g_custom_gpu_prefix[n + 1] = '\0';
            g_custom_gpu_prefix_len = n + 1;
        }
    }
    g_maps_filter_mode = mode | 8; /* Runtime mappings exist independently of host GPU facilities. */
}

static int sd_host_maps_filter_mode(void) {
    pthread_once(&g_maps_filter_once, sd_init_maps_filter_mode);
    return g_maps_filter_mode;
}

void sd_get_maps_filter_config(int *mode_out, char *gpu_prefix_out, size_t cap) {
    pthread_once(&g_maps_filter_once, sd_init_maps_filter_mode);
    if (mode_out) *mode_out = g_maps_filter_mode;
    if (gpu_prefix_out && cap > 0) {
        if (g_custom_gpu_prefix_len > 0 && g_custom_gpu_prefix_len < cap) {
            memcpy(gpu_prefix_out, g_custom_gpu_prefix, g_custom_gpu_prefix_len + 1);
        } else {
            gpu_prefix_out[0] = '\0';
        }
    }
}

static int sd_line_has_path_prefix(const char *line, size_t line_len,
                                   const char *prefix, size_t prefix_len) {
    const char *p = line;
    size_t rem = line_len;
    while (rem >= prefix_len) {
        const char *hit = (const char *)memmem(p, rem, prefix, prefix_len);
        if (!hit) return 0;
        if (hit > line && (hit[-1] == ' ' || hit[-1] == '\t')) return 1;
        size_t step = (size_t)(hit - p) + 1;
        p += step;
        rem -= step;
    }
    return 0;
}

int sd_proc_maps_line_is_host_private(const char *line, size_t line_len, int mode) {
    static const char *const helpers[] = {
        "/vendor-ro/", "/libsdcompat.so", "/libsdtexture-host.so",
        "/libsdbridge.so", "/libsdcamera-host.so", "/libsdhostapi.so", "/libsdkeystore.so",
        "/libsdmediaplayer-host.so", "/libsdmediaresources.so", "/libsdvoip.so", "/libsdwindow.so",
        "/libsdhwui-native.so", "/libsdtexture-android.so", "/libicudata.so.74", "/libicuuc.so.74",
        "/libsdstrictmath-fdlibm.so", "/libsdcharacter-icu63.so",
        "/libpthread_bio.so", "/libc_bio.so", "/libdl_bio.so",
        "/libstdc++_bio.so", "/libm_bio.so", "/saildroid-host", "/libskiko",
        "/linker-config/", "/lib/linker/",
    };
    for (size_t i = 0; i < sizeof(helpers) / sizeof(*helpers); ++i)
        if (memmem(line, line_len, helpers[i], strlen(helpers[i]))) return 1;
    if (sd_line_has_path_prefix(line, line_len, "/opt/saildroid/", 15) &&
        memmem(line, line_len, "/libexec/", 9)) return 1;
    if (mode & 1) {
        if (memmem(line, line_len, "/usr/libexec/droid-hybris/", 26) != NULL) {
            return 1;
        }
        /* Hide Halium rootfs /android/{system,vendor,odm} and /apex/ hybris
         * mappings so guest Android anti-tamper / PLT-GOT scanners neither detect
         * Halium container mount paths nor hook host hybris Bionic DSOs. */
        if (sd_line_has_path_prefix(line, line_len, "/android/", 9) ||
            sd_line_has_path_prefix(line, line_len, "/apex/", 6)) {
            return 1;
        }
        /* Hide host glibc shared libraries (/usr/lib64, /usr/lib, /lib64, /lib)
         * from guest Android /proc/maps scans so guest PLT/GOT hookers cannot
         * concurrently mprotect(..., PROT_READ) a host library's PT_GNU_RELRO page
         * while glibc ld-linux is still relocating PLTGOT under _dl_load_lock. */
        if (sd_line_has_path_prefix(line, line_len, "/usr/lib64/", 11) ||
            sd_line_has_path_prefix(line, line_len, "/usr/lib/", 9) ||
            sd_line_has_path_prefix(line, line_len, "/lib64/", 7) ||
            sd_line_has_path_prefix(line, line_len, "/lib/", 5) ||
            sd_line_has_path_prefix(line, line_len, "/dev/__properties__/", 20) ||
            sd_line_has_path_prefix(line, line_len, "/run/", 5)) {
            return 1;
        }
    }
    if (mode != 0) {
        /* Hide host desktop/Sailfish config/runtime mappings and hybris/droidmedia
         * compat libraries (which may live directly under /system/lib64 on
         * non-legacy Halium 12+ hosts rather than /usr/libexec/droid-hybris). */
        if (sd_line_has_path_prefix(line, line_len, "/etc/dconf/", 11) ||
            sd_line_has_path_prefix(line, line_len, "/home/defaultuser/", 18) ||
            sd_line_has_path_prefix(line, line_len, "/home/art/runtime/", 18) ||
            memmem(line, line_len, "/memfd:saildroid", 16) != NULL ||
            memmem(line, line_len, "/memfd:pulseaudio", 17) != NULL ||
            memmem(line, line_len, "libdroidmedia", 13) != NULL ||
            memmem(line, line_len, "libui_compat_layer", 18) != NULL ||
            memmem(line, line_len, "libshmemcompat", 14) != NULL ||
            memmem(line, line_len, "libhybris", 9) != NULL) {
            return 1;
        }
    }
    if (mode & 4) {
        /* On Halium 10+ container-system hosts where host libhybris loads
         * Android HAL/droidmedia DSOs directly from /system/lib64 and /vendor/lib64
         * (rather than /usr/libexec/droid-hybris/), hide those host hybris
         * mappings so guest /proc/maps scans never see duplicate system DSOs or
         * mismatched newer-Android HAL libs alongside SailDroid's API 28 libs. */
        if (sd_line_has_path_prefix(line, line_len, "/system/lib64/", 14) ||
            sd_line_has_path_prefix(line, line_len, "/system/lib/", 12) ||
            sd_line_has_path_prefix(line, line_len, "/vendor/lib64/", 14) ||
            sd_line_has_path_prefix(line, line_len, "/vendor/lib/", 12) ||
            sd_line_has_path_prefix(line, line_len, "/odm/lib64/", 11) ||
            sd_line_has_path_prefix(line, line_len, "/odm/lib/", 9)) {
            return 1;
        }
    }
    if (mode & 2) {
        if (g_custom_gpu_prefix_len > 0 &&
            memmem(line, line_len, g_custom_gpu_prefix, g_custom_gpu_prefix_len) != NULL) {
            return 1;
        }
        if (memmem(line, line_len, "libgallium-", 11) != NULL) return 1;
        if (memmem(line, line_len, "libvulkan_freedreno", 19) != NULL ||
            memmem(line, line_len, "libvulkan_panfrost", 18) != NULL ||
            memmem(line, line_len, "libvulkan_lvp", 13) != NULL ||
            memmem(line, line_len, "libvulkan_broadcom", 18) != NULL) return 1;
        if (memmem(line, line_len, "libgbm.so", 9) != NULL) return 1;
        if (memmem(line, line_len, "mesa_shader_cache", 17) != NULL) return 1;
        if (memmem(line, line_len, "/memfd:mesa-shared", 18) != NULL) return 1;
    }
    return 0;
}

static int sd_is_all_digits(const char *s, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

int sd_classify_proc_maps_abs(const char *path) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return 0;
    size_t len = strlen(path);
    int kind = 0;
    size_t suffix_len = 0;
    if (len > 11 && strcmp(path + len - 5, "/maps") == 0) {
        kind = 1;
        suffix_len = 5;
    } else if (len > 12 && strcmp(path + len - 6, "/smaps") == 0) {
        kind = 2;
        suffix_len = 6;
    } else {
        return 0;
    }
    const char *mid = path + 6;
    size_t mid_len = len - 6 - suffix_len;
    if (mid_len == 0) return 0;
    if ((mid_len == 4 && memcmp(mid, "self", 4) == 0) ||
        (mid_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
        sd_is_all_digits(mid, mid_len)) {
        return kind;
    }
    const char *task = strstr(mid, "/task/");
    if (task && task + 6 < mid + mid_len) {
        size_t head_len = (size_t)(task - mid);
        const char *tid = task + 6;
        size_t tid_len = (size_t)((mid + mid_len) - tid);
        int head_ok = (head_len == 4 && memcmp(mid, "self", 4) == 0) ||
                      (head_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
                      sd_is_all_digits(mid, head_len);
        if (head_ok && sd_is_all_digits(tid, tid_len)) {
            return kind;
        }
    }
    return 0;
}

static int sd_classify_proc_maps_openat(int dirfd, const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '/') {
        return sd_classify_proc_maps_abs(path);
    }
    if (dirfd == AT_FDCWD) return 0;
    if (strcmp(path, "maps") != 0 && strcmp(path, "smaps") != 0) return 0;
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) return 0;
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int clen = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, path);
    if (clen <= 0 || (size_t)clen >= sizeof(combined)) return 0;
    return sd_classify_proc_maps_abs(combined);
}

int sd_is_smaps_header_line(const char *line, size_t len) {
    /* Mapping header: "<hex>-<hex> <perms> ..."; key-value lines start with uppercase + ':' */
    size_t i = 0;
    while (i < len && ((line[i] >= '0' && line[i] <= '9') ||
                       (line[i] >= 'a' && line[i] <= 'f'))) {
        ++i;
    }
    return (i > 0 && i < len && line[i] == '-');
}

/* The linker can fall back to host functions for which there is no safe
 * ABI wrapper. Keep real executable extents and permissions queryable while
 * omitting the private pathname. Do not publish private data/RELRO mappings. */
static size_t sd_executable_header_length(const char *line, size_t len) {
    const char *end = line + len;
    const char *p = memchr(line, ' ', len);
    if (!p || end - p < 6 || p[3] != 'x') return 0;
    for (int field = 0; field < 4; ++field) { /* perms, offset, dev, inode */
        while (p < end && *p == ' ') ++p;
        if (p == end || *p == '\n') return 0;
        while (p < end && *p != ' ' && *p != '\n') ++p;
    }
    return p < end ? (size_t)(p - line) : 0;
}

/* Return a replacement prefix, leaving the five kernel columns and
 * everything after the translated directory (including " (deleted)") intact. */
static const char *sd_map_prefix(const char *path, size_t len, size_t *skip) {
    const SdSandboxState *st = atomic_load(&g_sandbox_state);
    size_t root = 0;
    if (st) {
        for (size_t i = 0; i < st->android_root_count; ++i) {
            size_t n = st->android_root_len[i];
            if (n < len && path[n] == '/' && !memcmp(path, st->android_roots[i], n)) {
                root = n;
                break;
            }
        }
    }
    const size_t releases = sizeof("/opt/saildroid/releases/") - 1;
    if (!root && len > releases && !memcmp(path, "/opt/saildroid/releases/", releases)) {
        const char *end = memchr(path + releases, '/', len - releases);
        if (end) root = (size_t)(end - path);
    }
    if (!root) return NULL;
    static const struct { const char *from, *to; } dirs[] = {
        {"/android-libs/", "/system/lib64/"}, {"/lib/", "/system/lib64/"},
        {"/java/dex/art/", "/system/framework/"},
        {"/java/dex/", "/system/framework/"},
        {"/system/", "/system/"}, {"/usr/", "/system/usr/"},
    };
    for (size_t i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        size_t n = strlen(dirs[i].from);
        if (len > root + n && !memcmp(path + root, dirs[i].from, n)) {
            *skip = root + n;
            return dirs[i].to;
        }
    }
    return NULL;
}

struct sd_map_output {
    int fd;
    size_t used;
    char bytes[8192];
};

static int sd_map_append(struct sd_map_output *out, const char *s, size_t n) {
    if (out->used + n > sizeof(out->bytes)) {
        if (sd_write_all(out->fd, out->bytes, out->used)) return -1;
        out->used = 0;
    }
    if (n > sizeof(out->bytes)) return sd_write_all(out->fd, s, n);
    memcpy(out->bytes + out->used, s, n);
    out->used += n;
    return 0;
}

static int sd_emit_map_line(struct sd_map_output *out, const char *line, size_t len,
                            int kind, int *skip_block) {
    if (kind == 2 && !sd_is_smaps_header_line(line, len))
        return *skip_block ? 0 : sd_map_append(out, line, len);
    *skip_block = 0;
    const char *path = memchr(line, '/', len);
    if (!path) return sd_map_append(out, line, len);
    if (sd_proc_maps_line_is_host_private(line, len, g_maps_filter_mode)) {
        size_t header = sd_executable_header_length(line, len);
        *skip_block = !header;
        if (!header) return 0;
        if (sd_map_append(out, line, header)) return -1;
        return sd_map_append(out, "\n", 1);
    }
    size_t columns = path - line, plen = len - columns, skip;
    const char *prefix = sd_map_prefix(path, plen, &skip);
    if (prefix) {
        const char *rest = path + skip;
        size_t rlen = plen - skip;
        size_t name_len = 0;
        while (name_len < rlen && rest[name_len] != '\n' && rest[name_len] != ' ')
            ++name_len;
        if (!strcmp(prefix, "/system/framework/")) {
            const char *canon = sd_translate_art_jar_name(rest, name_len);
            if (canon) {
                if (sd_map_append(out, line, columns) ||
                    sd_map_append(out, prefix, strlen(prefix)) ||
                    sd_map_append(out, canon, strlen(canon)))
                    return -1;
                return sd_map_append(out, rest + name_len, rlen - name_len);
            }
        } else if (!strcmp(prefix, "/system/") &&
                   ((name_len > 16 && !memcmp(rest, "framework/arm64/", 16)) ||
                    (name_len > 14 && !memcmp(rest, "framework/arm/", 14)))) {
            size_t sub_off = !memcmp(rest, "framework/arm64/", 16) ? 16 : 14;
            char mapped[96];
            const char *canon = sd_translate_boot_filename(rest + sub_off, name_len - sub_off,
                                                           1, mapped, sizeof(mapped));
            if (canon) {
                if (sd_map_append(out, line, columns) ||
                    sd_map_append(out, prefix, strlen(prefix)) ||
                    sd_map_append(out, rest, sub_off) ||
                    sd_map_append(out, canon, strlen(canon)))
                    return -1;
                return sd_map_append(out, rest + name_len, rlen - name_len);
            }
        }
        if (sd_map_append(out, line, columns) || sd_map_append(out, prefix, strlen(prefix))) return -1;
        return sd_map_append(out, rest, rlen);
    }
    const size_t apps = sizeof("/home/art/apps/") - 1;
    if (plen > apps && !memcmp(path, "/home/art/apps/", apps)) {
        const char *pkg = path + apps;
        const char *end = memchr(pkg, '/', plen - apps);
        if (end && end > pkg) {
            size_t pkg_len = (size_t)(end - pkg);
            size_t rem = (size_t)((line + len) - end);
            if (rem >= 6 && !memcmp(end, "/data/", 6)) {
                if (sd_map_append(out, line, columns) || sd_map_append(out, "/data/user/0/", 13) ||
                    sd_map_append(out, pkg, pkg_len)) return -1;
                return sd_map_append(out, end + 5, rem - 5);
            }
            if (rem >= 9 && !memcmp(end, "/base.apk", 9) &&
                (rem == 9 || end[9] == '\n' || end[9] == ' ')) {
                if (sd_map_append(out, line, columns) || sd_map_append(out, "/data/app/", 10) ||
                    sd_map_append(out, pkg, pkg_len) || sd_map_append(out, "-1/base.apk", 11)) return -1;
                return sd_map_append(out, end + 9, rem - 9);
            }
            if (rem > 10 && !memcmp(end, "/versions/", 10)) {
                const char *ver = end + 10;
                const char *vslash = memchr(ver, '/', (size_t)((line + len) - ver));
                if (vslash && vslash > ver) {
                    size_t vrem = (size_t)((line + len) - vslash);
                    if (vrem > 5 && !memcmp(vslash, "/lib/", 5)) {
                        const char *mid = (vrem > 11 && !memcmp(vslash, "/lib/arm64/", 11))
                                              ? "-1/lib/" : "-1/lib/arm64/";
                        if (sd_map_append(out, line, columns) || sd_map_append(out, "/data/app/", 10) ||
                            sd_map_append(out, pkg, pkg_len) || sd_map_append(out, mid, strlen(mid))) return -1;
                        return sd_map_append(out, vslash + 5, vrem - 5);
                    }
                    if (vrem > 5 && !memcmp(vslash, "/oat/", 5)) {
                        if (sd_map_append(out, line, columns) || sd_map_append(out, "/data/app/", 10) ||
                            sd_map_append(out, pkg, pkg_len) || sd_map_append(out, "-1/oat/", 7)) return -1;
                        return sd_map_append(out, vslash + 5, vrem - 5);
                    }
                    /* Direct versioned base.apk or split_*.apk */
                    size_t name_end = 1;
                    while (name_end < vrem && vslash[name_end] != '\n' && vslash[name_end] != ' ')
                        ++name_end;
                    if (name_end > 5 && !memchr(vslash + 1, '/', name_end - 1) &&
                        !memcmp(vslash + name_end - 4, ".apk", 4)) {
                        if (sd_map_append(out, line, columns) || sd_map_append(out, "/data/app/", 10) ||
                            sd_map_append(out, pkg, pkg_len) || sd_map_append(out, "-1", 2)) return -1;
                        return sd_map_append(out, vslash, vrem);
                    }
                }
            }
        }
    }
    return sd_map_append(out, line, len);
}

/* Stream complete records into a sealed, independently seekable descriptor.
 * Memory use is independent of the number of VMAs. No stdio or allocator. */
static int sd_filter_maps_fd(int kind, int flags, int orig_fd) {
    const char *name = kind == 1 ? "/proc/self/maps" : "/proc/self/smaps";
    struct sd_map_output out = {.fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING)};
    int result = -1, skip = 0;
    char input[8192];
    size_t used = 0;
    if (out.fd < 0) goto end;
    for (;;) {
        if (used == sizeof(input)) { errno = EOVERFLOW; goto end; }
        ssize_t n = read(orig_fd, input + used, sizeof(input) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto end;
        used += (size_t)n;
        size_t pos = 0;
        while (pos < used) {
            const char *nl = memchr(input + pos, '\n', used - pos);
            if (!nl && n) break;
            size_t len = nl ? (size_t)(nl - input + 1) - pos : used - pos;
            if (sd_emit_map_line(&out, input + pos, len, kind, &skip)) goto end;
            pos += len;
        }
        if (!n) break;
        used -= pos;
        if (used) memmove(input, input + pos, used);
    }
    if (!sd_write_snapshot(out.fd, out.bytes, out.used)) result = sd_reopen_snapshot(out.fd, flags);
end: {
        int saved = errno;
        close(orig_fd);
        if (out.fd >= 0) close(out.fd);
        errno = saved;
        return result;
    }
}

int sd_maybe_filter_proc_maps_openat(int dirfd, const char *path, int flags, int orig_fd) {
    if (orig_fd < 0 || (flags & O_PATH) || sd_flags_imply_write(flags)) return orig_fd;
    int kind = sd_classify_proc_maps_openat(dirfd, path);
    if (!kind) return orig_fd;
    sd_host_maps_filter_mode();
    get_sandbox_state();
    return sd_filter_maps_fd(kind, flags, orig_fd);
}

static int sd_line_contains_ci(const char *line, size_t line_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || line_len < nlen) return 0;
    for (size_t i = 0; i + nlen <= line_len; ++i) {
        size_t j = 0;
        while (j < nlen) {
            unsigned char a = (unsigned char)line[i + j];
            unsigned char b = (unsigned char)needle[j];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) break;
            ++j;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

int sd_maybe_open_sanitized_proc_version(const char *path, int flags) {
    if (!path || (strcmp(path, "/proc/version") && strncmp(path, "/proc/sys/kernel/", 17)))
        return SD_NOT_VIRTUAL;
    struct utsname u;
    if (uname(&u) != 0 || !sd_clean_kernel_identity(&u)) return SD_NOT_VIRTUAL;
    char text[sizeof(u)];
    int n = sd_render_kernel_file(&u, path, text, sizeof(text));
    return n ? sd_snapshot(path, text, (size_t)n, flags) : SD_NOT_VIRTUAL;
}

/* Classify /proc/<self|thread-self|pid>[/task/<tid>] files. */
static int sd_proc_task_file(const char *path, const char *suffix) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return 0;
    size_t len = strlen(path);
    size_t suffix_len = strlen(suffix);
    if (len <= 6 + suffix_len || strcmp(path + len - suffix_len, suffix) != 0) return 0;
    const char *mid = path + 6;
    size_t mid_len = len - 6 - suffix_len;
    if (mid_len == 0) return 0;
    if ((mid_len == 4 && memcmp(mid, "self", 4) == 0) ||
        (mid_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
        sd_is_all_digits(mid, mid_len)) {
        return 1;
    }
    const char *task = strstr(mid, "/task/");
    if (task && task + 6 < mid + mid_len) {
        size_t head_len = (size_t)(task - mid);
        const char *tid = task + 6;
        size_t tid_len = (size_t)((mid + mid_len) - tid);
        int head_ok = (head_len == 4 && memcmp(mid, "self", 4) == 0) ||
                      (head_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
                      sd_is_all_digits(mid, head_len);
        if (head_ok && sd_is_all_digits(tid, tid_len)) return 1;
    }
    return 0;
}

int sd_classify_proc_cgroup_abs(const char *path) {
    return sd_proc_task_file(path, "/cgroup");
}

/* Use the real TGID, including for numeric
 * thread aliases. A supervisor must compare with its client, never itself. */
/* A single bounded syscall mapping for variable-length proc records that
 * need a second pass. No allocator state can be held by the interrupted code. */
static char *sd_read_proc_fd(int fd, size_t cap, size_t *len) {
    char *text = (char *)syscall(SYS_mmap, NULL, cap, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (text == MAP_FAILED) return NULL;
    *len = 0;
    while (*len < cap) {
        ssize_t n = read(fd, text + *len, cap - *len);
        if (n < 0 && errno == EINTR) continue;
        if (!n) {
            text[*len] = 0;
            return text;
        }
        if (n < 0) break;
        *len += (size_t)n;
    }
    if (*len == cap) errno = EOVERFLOW;
    syscall(SYS_munmap, text, cap);
    return NULL;
}

/* procfs prints 64-bit masks as exactly sixteen hex digits. Edit in place
 * without stdio or the locale machinery in a SIGSYS handler. */
static int sd_clamp_capability(char *line, size_t len) {
    if (len < 23 || memcmp(line, "Cap", 3) ||
        (memcmp(line + 3, "Inh:", 4) && memcmp(line + 3, "Prm:", 4) &&
         memcmp(line + 3, "Eff:", 4) && memcmp(line + 3, "Bnd:", 4) &&
         memcmp(line + 3, "Amb:", 4))) return 0;
    size_t i = 7;
    while (i < len && (line[i] == '\t' || line[i] == ' ')) ++i;
    if (len - i != 16) return 0;
    char *hex = line + i;
    uint64_t value = 0;
    for (int j = 0; j < 16; ++j) {
        unsigned c = hex[j], lower = c | 32;
        if (c >= '0' && c <= '9') value = value * 16 + c - '0';
        else if (lower >= 'a' && lower <= 'f') value = value * 16 + lower - 'a' + 10;
        else return 0;
    }
    if (!(value >> 38)) return 0;
    value &= 0x0000003fffffffffULL;
    for (int j = 15; j >= 0; --j, value >>= 4) hex[j] = "0123456789abcdef"[value & 15];
    return 1;
}

static int sd_filter_task_status(const char *path, int flags, pid_t owner) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const size_t cap = 256U * 1024U;
    size_t len;
    char *text = sd_read_proc_fd(fd, cap, &len);
    close(fd);
    if (!text) return -1;
    int result = SD_NOT_VIRTUAL;
    const char *tgid = strstr(text, "\nTgid:");
    if (tgid) {
        tgid += 6;
        while (*tgid == ' ' || *tgid == '\t') ++tgid;
        char pid[16];
        size_t n = sd_append_id(pid, owner) - pid;
        if (!strncmp(tgid, pid, n) && tgid[n] == '\n') {
            size_t out = 0;
            int changed = 0;
            for (size_t pos = 0; pos < len;) {
                char *line = text + pos;
                char *nl = memchr(line, '\n', len - pos);
                size_t width = nl ? (size_t)(nl - line) : len - pos;
                size_t size = width + (nl != NULL);
                if (strncmp(line, "Seccomp_filters:", sizeof("Seccomp_filters:") - 1)) {
                    changed |= sd_clamp_capability(line, width);
                    if (out != pos) memmove(text + out, line, size);
                    out += size;
                }
                pos += size;
            }
            if (changed || out != len) result = sd_snapshot("/proc/self/status", text, out, flags);
        }
    }
    syscall(SYS_munmap, text, cap);
    return result;
}

int sd_open_task_status(const char *path, int flags, pid_t owner) {
    struct utsname u;
    if (!sd_proc_task_file(path, "/status") || sd_flags_imply_write(flags) ||
        (flags & (O_PATH | O_DIRECTORY)) || uname(&u) || !sd_uses_api28_kernel(&u))
        return SD_NOT_VIRTUAL;
    return sd_filter_task_status(path, flags, owner);
}

int sd_proc_cgroup_is_host_private(const char *buf, size_t len) {
    if (!buf || len == 0) return 0;
    static const char *const kTokens[] = {
        "user.slice", "system.slice", "machine.slice", "init.scope",
        "session-", "docker", "lxc", "kubepods", "sailfish", "firejail",
    };
    for (size_t i = 0; i < sizeof(kTokens) / sizeof(kTokens[0]); ++i) {
        if (sd_line_contains_ci(buf, len, kTokens[i])) return 1;
    }
    return 0;
}

int sd_proc_misc_line_is_host_private(const char *line, size_t line_len) {
    return sd_misc_device_kind(line, line_len) == SD_MISC_PRIVATE;
}

static int sd_maybe_open_sanitized_proc_cgroup(const char *check_path, int flags, int api28) {
    int rfd = open(check_path, O_RDONLY | O_CLOEXEC);
    if (rfd < 0) return SD_NOT_VIRTUAL;
    char raw[4096];
    ssize_t rn = read(rfd, raw, sizeof(raw) - 1);
    close(rfd);
    if (rn <= 0 || (!api28 && !sd_proc_cgroup_is_host_private(raw, (size_t)rn))) return SD_NOT_VIRTUAL;
    static const char kCleanCgroup[] =
        "7:schedtune:/\n6:memory:/\n5:devices:/\n4:freezer:/\n"
        "3:blkio:/\n2:cpu,cpuacct:/\n1:cpuset:/\n";
    return sd_snapshot("/proc/self/cgroup", kCleanCgroup, sizeof(kCleanCgroup) - 1, flags);
}

static int sd_open_proc_table(const char *path, int flags) {
    char out[SD_PROC_MISC_CAP];
    size_t len;
    int changed = !strcmp(path, "/proc/misc") ? sd_read_filtered_misc(out, &len)
                                              : sd_read_filtered_filesystems(out, &len);
    return changed ? sd_snapshot(path, out, len, flags) : SD_NOT_VIRTUAL;
}

static int sd_maybe_open_sanitized_proc_environ(int flags) {
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (!st || !st->enabled) return SD_NOT_VIRTUAL;
    static const char kCleanEnviron[] =
        "PATH=/sbin:/system/sbin:/system/bin:/system/xbin:/odm/bin:/vendor/bin\0"
        "ANDROID_BOOTLOGO=1\0"
        "ANDROID_ROOT=/system\0"
        "ANDROID_ASSETS=/system/app\0"
        "ANDROID_DATA=/data\0"
        "ANDROID_STORAGE=/storage\0"
        "EXTERNAL_STORAGE=/sdcard\0"
        "ASEC_MOUNTPOINT=/mnt/asec\0"
        "BOOTCLASSPATH=/system/framework/core-oj.jar:/system/framework/core-libart.jar:"
        "/system/framework/conscrypt.jar:/system/framework/okhttp.jar:"
        "/system/framework/bouncycastle.jar:/system/framework/apache-xml.jar:"
        "/system/framework/ext.jar:/system/framework/framework.jar:"
        "/system/framework/telephony-common.jar:/system/framework/voip-common.jar:"
        "/system/framework/ims-common.jar:/system/framework/android.test.base.jar\0"
        "ANDROID_SOCKET_zygote=9\0";
    return sd_snapshot("/proc/self/environ", kCleanEnviron, sizeof(kCleanEnviron) - 1, flags);
}

int sd_maybe_open_proc_view(const char *path, int flags) {
    if (!path || strncmp(path, "/proc/", 6) || sd_flags_imply_write(flags))
        return SD_NOT_VIRTUAL;
    if (!strcmp(path, "/proc/cpuinfo")) {
        size_t len = 0;
        char *text = sd_augmented_cpuinfo(&len);
        if (!text) return SD_NOT_VIRTUAL;
        int fd = sd_snapshot(path, text, len, flags);
        free(text);
        return fd;
    }
    if (sd_proc_task_file(path, "/environ"))
        return sd_maybe_open_sanitized_proc_environ(flags);
    if (sd_proc_task_file(path, "/status"))
        return sd_open_task_status(path, flags, getpid());
    if (sd_classify_proc_cgroup_abs(path))
        return sd_maybe_open_sanitized_proc_cgroup(path, flags, sd_api28_kernel_view());
    if (!strcmp(path, "/proc/misc") || !strcmp(path, "/proc/filesystems"))
        return sd_open_proc_table(path, flags);
    return sd_maybe_open_sanitized_proc_version(path, flags);
}

const char *sd_sanitize_fd_readlink_target(const char *target, size_t len) {
    if (!target || len == 0) return NULL;
    /* Decode only known virtual paths, before truncating to caller size. */
    static const char *const paths[] = {
        "/system/build.prop", "/vendor/build.prop", "/proc/self/maps", "/proc/self/smaps",
        "/proc/self/mounts", "/proc/self/mountinfo", "/proc/self/cgroup", "/proc/self/status",
        "/proc/self/environ", "/proc/misc", "/proc/cpuinfo", "/proc/filesystems",
    };
    const size_t prefix = sizeof("/memfd:") - 1, suffix = sizeof(" (deleted)") - 1;
    if (len > prefix + suffix && !memcmp(target, "/memfd:", prefix) &&
        !memcmp(target + len - suffix, " (deleted)", suffix)) {
        size_t n = len - prefix - suffix;
        for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i)
            if (strlen(paths[i]) == n && !memcmp(target + prefix, paths[i], n)) return paths[i];
        for (size_t i = 0; i < sizeof(sd_kernel_files) / sizeof(sd_kernel_files[0]); ++i)
            if (strlen(sd_kernel_files[i]) == n && !memcmp(target + prefix, sd_kernel_files[i], n))
                return sd_kernel_files[i];
    }
    /* readlink targets are length-delimited. Match the immediate parent
     * and the complete device name, excluding binder-control and features. */
    static const char binderfs[] = "/binderfs";
    static const char private_path[] = SD_PRIVATE_BINDER_PATH;
    const char *leaf = memrchr(target, '/', len);
    size_t parent = leaf ? (size_t)(leaf - target) : 0;
    const char *private_leaf = strrchr(private_path, '/');
    bool private_dir = parent && private_leaf && parent == (size_t)(private_leaf - private_path) &&
                       !memcmp(target, private_path, parent);
    if (private_dir || (parent >= sizeof(binderfs) - 1 &&
        !memcmp(target + parent - (sizeof(binderfs) - 1), binderfs, sizeof(binderfs) - 1))) {
        for (size_t i = 0; i < sizeof(sd_binder_devices) / sizeof(sd_binder_devices[0]); ++i) {
            const char *name = sd_binder_devices[i] + sizeof("/dev") - 1;
            if (len - parent == strlen(name) && !memcmp(leaf, name, len - parent))
                return sd_binder_devices[i];
        }
    }
    if (len == sizeof(private_path) - 1 && !memcmp(target, private_path, len))
        return SD_HOST_BINDER_PATH;
    if (len >= 16 && memcmp(target, "/memfd:saildroid", 16) == 0) {
        return "/memfd:surface";
    }
    static const char logs_prefix[] = "/home/art/data/logs/";
    if (len > sizeof(logs_prefix) - 1 && !memcmp(target, logs_prefix, sizeof(logs_prefix) - 1))
        return "/dev/null";
    static const char lc_suffix[] = "/linker-config";
    if (len > sizeof(lc_suffix) - 1 &&
        !memcmp(target + len - (sizeof(lc_suffix) - 1), lc_suffix, sizeof(lc_suffix) - 1) &&
        ((len > 15 && !memcmp(target, "/opt/saildroid/", 15)) ||
         (len > 10 && !memcmp(target, "/home/art/", 10)))) {
        return "/dev/null";
    }
    return NULL;
}

/* Returns 1 for /proc/.../mounts (or /etc/mtab), 2 for /proc/.../mountinfo, 0 otherwise. */
int sd_classify_proc_mounts_abs(const char *path) {
    if (!path) return 0;
    if (strcmp(path, "/etc/mtab") == 0) return 1;
    if (strncmp(path, "/proc/", 6) != 0) return 0;
    if (strcmp(path, "/proc/mounts") == 0) return 1;
    size_t len = strlen(path);
    size_t suffix_len = 0;
    int kind = 0;
    if (len > 13 && strcmp(path + len - 7, "/mounts") == 0) {
        suffix_len = 7;
        kind = 1;
    } else if (len > 16 && strcmp(path + len - 10, "/mountinfo") == 0) {
        suffix_len = 10;
        kind = 2;
    } else {
        return 0;
    }
    const char *mid = path + 6;
    size_t mid_len = len - 6 - suffix_len;
    if ((mid_len == 4 && memcmp(mid, "self", 4) == 0) ||
        (mid_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
        sd_is_all_digits(mid, mid_len)) {
        return kind;
    }
    return 0;
}

static int sd_classify_proc_mounts_openat(int dirfd, const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '/') return sd_classify_proc_mounts_abs(path);
    if (dirfd == AT_FDCWD) return 0;
    if (strcmp(path, "mounts") != 0 && strcmp(path, "mountinfo") != 0 &&
        strcmp(path, "mtab") != 0) return 0;
    char fdlink[64], dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) return 0;
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int clen = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, path);
    if (clen <= 0 || (size_t)clen >= sizeof(combined)) return 0;
    return sd_classify_proc_mounts_abs(combined);
}

static int sd_mount_target_matches(const char *line, size_t line_len,
                                   const char *target, int is_mountinfo, bool prefix) {
    if (!line || !target) return 0;
    size_t tlen = strlen(target);
    int want_field = is_mountinfo ? 4 : 1; /* 0-indexed: mounts[1]=dst, mountinfo[4]=dst */
    size_t i = 0;
    int field = 0;
    while (i < line_len) {
        while (i < line_len && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= line_len || line[i] == '\n' || line[i] == '\r') break;
        size_t start = i;
        while (i < line_len && line[i] != ' ' && line[i] != '\t' &&
               line[i] != '\n' && line[i] != '\r') {
            ++i;
        }
        if (field == want_field) {
            return (prefix ? i - start >= tlen : i - start == tlen) &&
                   !memcmp(line + start, target, tlen);
        }
        ++field;
    }
    return 0;
}

int sd_mounts_line_has_target(const char *line, size_t line_len,
                              const char *target, int is_mountinfo) {
    return sd_mount_target_matches(line, line_len, target, is_mountinfo, false);
}

static int sd_private_mount(const char *line, size_t line_len, int is_mountinfo, bool filter_host) {
    /* Bind mounts need not advertise "bind". Match the destination only.
     * The trailing slash preserves the procfs root and similarly named trees. */
    if (sd_mount_target_matches(line, line_len, "/proc/", is_mountinfo, true)) return 1;
    if (sd_mount_target_matches(line, line_len, "/data/user/0/", is_mountinfo, true) ||
        (sd_mount_target_matches(line, line_len, "/data", is_mountinfo, false) &&
         memmem(line, line_len, "tmpfs", 5))) return 1;
    if (!filter_host) return 0;
    static const char *const kHideTokens[] = {
        "halium", "sailfish", "postmarket", "droid-hybris",
        "/opt/saildroid", "/android", "/run/", " /run ", "/var/lib/",
        "/home/art/runtime", "/.stowaways", "/.sd-ns", "/mntroot",
        "lowerdir=", "-hal/", "-hal-", "/dev/mapper/",
        "/dev/__properties__",
        "/dev/socket", "binfmt_misc", "/dev/hugepages", "/dev/mqueue",
        " /tmp ", "/dev/shm", "devtmpfs", "qemu", "firejail", "systemd-",
        "/sys/fs/cgroup", "/sys/kernel/debug", "/sys/kernel/security",
        "/sys/kernel/config", " /config ", "/sys/fs/bpf", "/sys/fs/pstore",
        " /afs ", " /srv ", " /media ", " /boot ",
        "/apex", "/system_ext", "/linkerconfig", "/vendor_dlkm",
    };
    for (size_t i = 0; i < sizeof(kHideTokens) / sizeof(kHideTokens[0]); ++i) {
        if (sd_line_contains_ci(line, line_len, kHideTokens[i])) return 1;
    }
    /* Hide private mount-namespace pivot_root tmpfs root entry ("/ / ... - tmpfs "
     * in mountinfo or "tmpfs / tmpfs " in /proc/mounts) so guest apps never see
     * a container-style tmpfs rootfs. */
    if (memmem(line, line_len, " / / ", 5) != NULL &&
        memmem(line, line_len, " - tmpfs ", 9) != NULL) {
        return 1;
    }
    if (line_len >= 14 && memcmp(line, "tmpfs / tmpfs ", 14) == 0) {
        return 1;
    }
    if (g_custom_gpu_prefix_len > 0 &&
        memmem(line, line_len, g_custom_gpu_prefix, g_custom_gpu_prefix_len) != NULL) {
        return 1;
    }
    return 0;
}

int sd_proc_mounts_line_is_host_private(const char *line, size_t line_len) {
    /* Standalone callers supply either format. The file reader knows which. */
    return sd_private_mount(line, line_len, memmem(line, line_len, " - ", 3) != NULL, true);
}

/* The input buffer holds the unmodified surviving lines. Index it before
 * assigning any synthetic IDs, since mountinfo need not be parent-first.
 * This also runs inside SIGSYS, so avoid stdio and allocator state. */
struct sd_mount_row {
    unsigned id, parent, major_id, minor_id;
    const char *parent_start, *parent_end, *target;
    size_t target_len;
    unsigned bucket, next;
};

static int sd_mount_number(const char **cursor, const char *end, unsigned *value, char delim) {
    const char *p = *cursor;
    unsigned n = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > (UINT_MAX - digit) / 10) return 0;
        n = 10 * n + digit;
    }
    if (p == *cursor || p == end || *p != delim) return 0;
    *value = n;
    *cursor = p + 1;
    return 1;
}

static int sd_parse_mount_row(struct sd_mount_row *row, const char *p, const char *end) {
    if (!sd_mount_number(&p, end, &row->id, ' ') || !row->id) return 0;
    row->parent_start = p;
    if (!sd_mount_number(&p, end, &row->parent, ' ')) return 0;
    row->parent_end = p - 1;
    if (!sd_mount_number(&p, end, &row->major_id, ':') ||
        !sd_mount_number(&p, end, &row->minor_id, ' ')) return 0;
    p = memchr(p, ' ', end - p); /* skip root, including any procfs escapes */
    if (!p || ++p == end || *p != '/') return 0;
    row->target = p;
    p = memchr(p, ' ', end - p);
    if (!p) return 0;
    row->target_len = p - row->target;
    return 1;
}

static int sd_mount_id_used(const struct sd_mount_row *rows, unsigned count, unsigned id) {
    for (unsigned k = rows[id % count].bucket; k; k = rows[k-1].next)
        if (rows[k-1].id == id) return 1;
    return 0;
}

static unsigned sd_visible_parent(const struct sd_mount_row *rows, unsigned count,
                                  const struct sd_mount_row *child, unsigned root) {
    size_t best = 1;
    unsigned parent = root;
    for (unsigned i = 0; i < count; ++i) {
        size_t n = rows[i].target_len;
        if (n > best && n < child->target_len && child->target[n] == '/' &&
            !memcmp(rows[i].target, child->target, n)) {
            best = n;
            parent = rows[i].id;
        }
    }
    return parent;
}

static dev_t sd_mount_dm_device(unsigned index) {
    char path[48];
    struct stat st;
    sd_append_id(stpcpy(path, "/dev/block/dm-"), index);
    if (!stat(path, &st) && S_ISBLK(st.st_mode)) return st.st_rdev;
    sd_append_id(stpcpy(path, "/dev/dm-"), index);
    if (!stat(path, &st) && S_ISBLK(st.st_mode)) return st.st_rdev;
    return makedev(253, index);
}

static int sd_write_mount_table(int fd, const char *text, size_t len, unsigned real,
                                int info, bool filter_host) {
    const struct { const char *target; int dm; const char *tail, *mounts; } records[] = {
        {"/", 0, " ro,relatime - ext4 /dev/block/dm-0 ro,seclabel\n",
         "/dev/block/dm-0 / ext4 ro,seclabel,relatime 0 0\n"},
        {"/data", 1, " rw,nosuid,nodev,noatime - ext4 /dev/block/dm-1 rw,seclabel\n",
         "/dev/block/dm-1 /data ext4 rw,seclabel,nosuid,nodev,noatime 0 0\n"},
        {"/dev", -1, " rw,nosuid,relatime - tmpfs tmpfs rw,seclabel,mode=755\n",
         "tmpfs /dev tmpfs rw,seclabel,nosuid,relatime,mode=755 0 0\n"},
        {"/system", 0, " ro,relatime - ext4 /dev/block/dm-0 ro,seclabel\n",
         "/dev/block/dm-0 /system ext4 ro,seclabel,relatime 0 0\n"},
        {"/vendor", 2, " ro,relatime - ext4 /dev/block/dm-2 ro,seclabel\n",
         "/dev/block/dm-2 /vendor ext4 ro,seclabel,relatime 0 0\n"},
        {"/storage/emulated", -1, " rw,nosuid,nodev,noexec - sdcardfs /data/media rw\n",
         "/data/media /storage/emulated sdcardfs rw,nosuid,nodev,noexec 0 0\n"},
    };
    enum { synthetic = sizeof(records) / sizeof(records[0]) };
    bool present[synthetic] = {0};
    unsigned capacity = real + synthetic, count = real, root = 0, next = 1, anon = 18;
    size_t bytes = capacity * sizeof(struct sd_mount_row);
    struct sd_mount_row *rows = info ? (void *)syscall(SYS_mmap, NULL, bytes, PROT_READ | PROT_WRITE,
                                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : NULL;
    if (rows == MAP_FAILED) return -1;
    int rc = -1;
    const char *p = text, *end = text + len;
    for (unsigned i = 0; i < real; ++i) {
        const char *nl = memchr(p, '\n', end - p);
        const char *stop = nl ? nl + 1 : end;
        for (unsigned j = 0; j < synthetic; ++j)
            if (!present[j]) present[j] = sd_mounts_line_has_target(p, stop - p, records[j].target, info);
        if (info) {
            struct sd_mount_row *row = &rows[i];
            if (!sd_parse_mount_row(row, p, stop)) { errno = EINVAL; goto done; }
            if (row->target_len == 1) root = row->id;
            unsigned *head = &rows[row->id % capacity].bucket;
            row->next = *head;
            *head = i + 1;
            if (!row->major_id && row->minor_id >= anon) anon = row->minor_id + 1;
        }
        p = stop;
    }
    if (filter_host) {
        for (unsigned j = 0; j < synthetic; ++j) {
            const char *target = records[j].target;
            if (present[j] || (!strcmp(target, "/vendor") && access(target, F_OK)) ||
                (!strcmp(target, "/storage/emulated") && access(SD_HOST_STORAGE_EMULATED_DIR, F_OK))) continue;
            if (!info) {
                if (sd_write_all(fd, records[j].mounts, strlen(records[j].mounts))) goto done;
                continue;
            }
            while (sd_mount_id_used(rows, capacity, next)) ++next;
            struct sd_mount_row *row = &rows[count++];
            row->target = target;
            row->target_len = strlen(target);
            row->id = next++;
            if (!root) root = row->id;
            dev_t dev = records[j].dm < 0 ? makedev(0, anon++) : sd_mount_dm_device(records[j].dm);
            char header[64]; /* four 32-bit decimal fields and separators */
            char *q = sd_append_id(header, row->id);
            *q++ = ' ';
            q = sd_append_id(q, sd_visible_parent(rows, count, row, root));
            *q++ = ' ';
            q = sd_append_id(q, major(dev));
            *q++ = ':';
            q = sd_append_id(q, minor(dev));
            q = stpcpy(q, " / ");
            if (sd_write_all(fd, header, q - header) || sd_write_all(fd, target, row->target_len) ||
                sd_write_all(fd, records[j].tail, strlen(records[j].tail))) goto done;
        }
    }
    p = text;
    for (unsigned i = 0; info && root && i < real; ++i) {
        const struct sd_mount_row *row = &rows[i];
        /* Test membership in the original survivors. A removed ID may
         * have just been recycled for an unrelated synthetic mount. */
        if (sd_mount_id_used(rows, capacity, row->parent)) continue;
        unsigned parent = sd_visible_parent(rows, count, row, root);
        if (parent == row->parent) continue;
        char number[11];
        size_t size = sd_append_id(number, parent) - number;
        if (sd_write_all(fd, p, row->parent_start - p) || sd_write_all(fd, number, size)) goto done;
        p = row->parent_end;
    }
    rc = sd_write_snapshot(fd, p, end - p);
done:
    if (rows) syscall(SYS_munmap, rows, bytes);
    return rc;
}

static int sd_filter_mounts_fd(int mounts_kind, int flags, int orig_fd) {
    int is_mountinfo = (mounts_kind == 2);
    bool filter_host = g_maps_filter_mode != 0;
    const size_t cap = 2U * 1024U * 1024U;
    size_t len;
    char *raw = sd_read_proc_fd(orig_fd, cap, &len);
    if (!raw) { close(orig_fd); return -1; }
    char *out = raw;
    size_t out_len = 0, dropped = 0, pos = 0;
    unsigned real = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(raw + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (raw + pos) + 1) : (len - pos);
        const char *line = raw + pos;
        if (sd_private_mount(line, line_len, is_mountinfo, filter_host)) {
            dropped++;
        } else {
            ++real;
            memmove(out + out_len, line, line_len);
            out_len += line_len;
        }
        pos += line_len;
    }
    if (dropped == 0) {
        syscall(SYS_munmap, raw, cap);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    const char *name = is_mountinfo ? "/proc/self/mountinfo" : "/proc/self/mounts";
    int fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int result = -1;
    if (fd >= 0 && !sd_write_mount_table(fd, out, out_len, real, is_mountinfo, filter_host))
        result = sd_reopen_snapshot(fd, flags);
    int saved = errno;
    if (fd >= 0) close(fd);
    close(orig_fd);
    syscall(SYS_munmap, raw, cap);
    errno = saved;
    return result;
}

int sd_maybe_filter_proc_mounts_openat(int dirfd, const char *path, int flags, int orig_fd) {
    if (orig_fd < 0 || (flags & O_PATH) || sd_flags_imply_write(flags)) return orig_fd;
    int kind = sd_classify_proc_mounts_openat(dirfd, path);
    if (!kind) return orig_fd;
    sd_host_maps_filter_mode();
    return sd_filter_mounts_fd(kind, flags, orig_fd);
}

static int inline_api28;
static struct { const char *name; int fd; } cached_proc[] = {
    {"/proc/version", -1}, {"/proc/sys/kernel/osrelease", -1},
    {"/proc/sys/kernel/version", -1}, {"/proc/sys/kernel/hostname", -1},
    {"/proc/misc", -1}, {"/proc/cpuinfo", -1}, {"/proc/filesystems", -1},
};

void sd_prepare_local_proc_view(void) {
    if (atomic_load(&inline_prepared)) return;
    const char *root = getenv("ANDROID_ROOT");
    if (root && *root == '/' && strlen(root) < sizeof(inline_root)) strcpy(inline_root, root);
    sd_host_maps_filter_mode();
    sd_host_system_is_halium_newer();
    inline_api28 = sd_api28_kernel_view();
    for (size_t i = 0; i < sizeof(cached_proc)/sizeof(*cached_proc); ++i)
        cached_proc[i].fd = sd_maybe_open_proc_view(cached_proc[i].name, O_RDONLY | O_CLOEXEC);
    atomic_store(&inline_prepared, 1);
}

int sd_open_local_proc_view(const char *path, int flags) {
    if ((flags & (O_PATH | O_DIRECTORY)) || sd_flags_imply_write(flags)) return SD_NOT_VIRTUAL;
    for (size_t i = 0; i < sizeof(cached_proc)/sizeof(*cached_proc); ++i)
        if (!strcmp(path, cached_proc[i].name))
            return sd_build_prop_ready(cached_proc[i].fd)
                ? sd_reopen_snapshot(cached_proc[i].fd, flags) : SD_NOT_VIRTUAL;
    if (sd_proc_task_file(path, "/environ"))
        return sd_maybe_open_sanitized_proc_environ(flags);
    if (inline_api28 && sd_proc_task_file(path, "/status"))
        return sd_filter_task_status(path, flags, getpid());
    if (sd_classify_proc_cgroup_abs(path))
        return sd_maybe_open_sanitized_proc_cgroup(path, flags, inline_api28);
    int maps = sd_classify_proc_maps_abs(path);
    int mounts = sd_classify_proc_mounts_abs(path);
    if (!maps && !mounts) return SD_NOT_VIRTUAL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    return maps ? sd_filter_maps_fd(maps, flags, fd) : sd_filter_mounts_fd(mounts, flags, fd);
}

static int sd_openat(int dirfd, const char *pathname, int flags, mode_t mode) {
    char view[PATH_MAX], remap[PATH_MAX];
    char *target = (char *)pathname;
    bool free_path = (dirfd == AT_FDCWD || (pathname && *pathname == '/')) &&
                     apply_font_override(&target);
    if (!free_path) {
        target = (char *)sd_view_path_at(dirfd, target, view);
        if (sd_is_hidden_halium_system_lib64(target)) {
            errno = ENOENT;
            return -1;
        }
        int fd = sd_maybe_open_runtime_build_prop(target, flags);
        if (fd != SD_NOT_VIRTUAL) return fd;
        target = (char *)sd_compat_remap_android_path(target, remap, sizeof(remap));
    }
    int verdict;
    if (sd_data_ancestor_at(dirfd, target)) verdict = SD_SANDBOX_DENY_EACCES;
    else if (sd_flags_imply_write(flags)) verdict = sd_openat_check_ex(dirfd, target, 1, NULL);
    else verdict = sd_lookup_check_at(dirfd, target, 0);
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    if (!free_path && target && !strncmp(target, "/proc/", 6)) {
        int view_fd = sd_maybe_open_proc_view(target, flags);
        if (view_fd != SD_NOT_VIRTUAL) return view_fd;
    }
    int fd = openat(dirfd, target, flags, mode);
    if (dirfd == AT_FDCWD || (target && *target == '/'))
        fd = maybe_ashmem_fallback(target, flags, fd);
    fd = sd_maybe_filter_proc_maps_openat(dirfd, target, flags, fd);
    fd = sd_maybe_filter_proc_mounts_openat(dirfd, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic_open(char *pathname, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return sd_openat(AT_FDCWD, pathname, flags, mode);
}

extern __typeof__(bionic_open) bionic_open64 __attribute__((alias("bionic_open")));

int bionic___open_2(char *pathname, int flags) {
    return sd_openat(AT_FDCWD, pathname, flags, 0);
}

int bionic_openat(int dirfd, const char *pathname, int flags, ...) {
    mode_t mode = 0;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return sd_openat(dirfd, pathname, flags, mode);
}

extern __typeof__(bionic_openat) bionic_openat64 __attribute__((alias("bionic_openat")));

int bionic___openat_2(int dirfd, const char *pathname, int flags) {
    return sd_openat(dirfd, pathname, flags, 0);
}

FILE *bionic_fopen(char *pathname, const char *mode) {
    if (mode && mode[0] == 'r' && !fopen_mode_implies_write(mode)) {
        int fd = sd_openat(AT_FDCWD, pathname, O_RDONLY | (strchr(mode, 'e') ? O_CLOEXEC : 0), 0);
        if (fd < 0) return NULL;
        FILE *stream = fdopen(fd, mode);
        if (!stream) {
            int saved = errno;
            close(fd);
            errno = saved;
        }
        return stream;
    }
    char *target = pathname;
    char remap[PATH_MAX];
    bool free_path = apply_font_override(&target);
    if (!free_path) {
        if (sd_prop_fd_for_path(target) >= 0) {
            errno = EACCES;
            return NULL;
        }
        target = (char *)sd_compat_remap_android_path(target, remap, sizeof(remap));
    }
    int verdict = sd_path_sandbox_allowed_impl(target, fopen_mode_implies_write(mode));
    FILE *stream = NULL;
    if (verdict > 0) stream = fopen(target, mode);
    else errno = sd_sandbox_deny_errno(verdict);
    if (free_path) free(target);
    return stream;
}

FILE *bionic_fopen64(char *pathname, const char *mode) {
    return bionic_fopen(pathname, mode);
}

FILE *bionic_freopen(const char *pathname, const char *mode, FILE *stream) {
    if (pathname) {
        char *target = (char *)pathname;
        char remap_buf[PATH_MAX];
        bool free_path = apply_font_override(&target);
        if (!free_path) target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
        int verdict = sd_path_sandbox_allowed_impl(target, fopen_mode_implies_write(mode));
        if (verdict <= 0) {
            if (free_path) free(target);
            errno = sd_sandbox_deny_errno(verdict);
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

/* Android LP64 and glibc LP64 share the linux_dirent64 layout, including
 * the translator's bionic_dirent. Return the stream's own storage. */
_Static_assert(offsetof(struct dirent, d_name) == 19 && sizeof(((struct dirent *)0)->d_name) == 256,
               "unexpected LP64 dirent ABI");

static const char *const sd_listing_roots[] = {"/", "/dev", "/system", "/vendor"};
static struct stat sd_listing_ids[sizeof(sd_listing_roots)/sizeof(*sd_listing_roots)];
static pthread_once_t sd_listing_once = PTHREAD_ONCE_INIT;

static void sd_init_listing_ids(void) {
    for (size_t i = 0; i < sizeof(sd_listing_roots)/sizeof(*sd_listing_roots); ++i)
        if (stat(sd_listing_roots[i], &sd_listing_ids[i])) sd_listing_ids[i].st_mode = 0;
}

/* Resolve aliases once per directory, never by the name of an app folder. */
static unsigned sd_listing_id(int fd, const char *path) {
    struct stat st;
    if (path ? stat(path, &st) : fstat(fd, &st)) return 0;
    pthread_once(&sd_listing_once, sd_init_listing_ids);
    for (size_t i = 0; i < sizeof(sd_listing_roots)/sizeof(*sd_listing_roots); ++i)
        if (S_ISDIR(sd_listing_ids[i].st_mode) && st.st_dev == sd_listing_ids[i].st_dev &&
            st.st_ino == sd_listing_ids[i].st_ino) return (unsigned)i + 1;
    return 0;
}

unsigned sd_java_listing_id(const char *path) {
    return sd_java_path_view_active() && path ? sd_listing_id(-1, path) : 0;
}

int sd_listing_hidden(unsigned id, const char *name) {
    if (!id || id > sizeof(sd_listing_roots)/sizeof(*sd_listing_roots)) return 0;
    char path[sizeof("/vendor/") + NAME_MAX];
    if (!sd_join_parts(path, sizeof(path), sd_listing_roots[id - 1], id == 1 ? "" : "/", name))
        return 0;
    size_t n = strlen(path);
    return sd_is_hidden_host_dev_lexical(path, n) || sd_is_hidden_root_tool_lexical(path, n) ||
           sd_is_hidden_halium_extra_build_prop(path, n);
}

/* Zero is an untracked stream (including one opened by glibc). One is the
 * app fast path. Guest open/close own the slot for the lifetime of dirfd. */
static _Atomic unsigned char sd_listing_fds[4096];

static DIR *sd_track_listing(DIR *dir) {
    if (dir) {
        int saved = errno;
        int raw_fd = dirfd(dir);
        if (raw_fd >= 0 && (size_t)raw_fd < sizeof(sd_listing_fds)/sizeof(*sd_listing_fds))
            atomic_store(&sd_listing_fds[raw_fd], sd_listing_id(raw_fd, NULL) + 1);
        errno = saved;
    }
    return dir;
}

static unsigned sd_stream_listing(DIR *dir) {
    if (!dir) return 0;
    int raw_fd = dirfd(dir);
    if (raw_fd < 0) return 0;
    size_t fd = (size_t)raw_fd;
    unsigned slot = fd < sizeof(sd_listing_fds)/sizeof(*sd_listing_fds)
                    ? atomic_load(&sd_listing_fds[fd]) : 0;
    if (slot) return slot - 1;
    int saved = errno;
    unsigned id = sd_listing_id(raw_fd, NULL);
    errno = saved;
    return id;
}

DIR *bionic_fdopendir(int fd) {
    return sd_track_listing(fdopendir(fd));
}

int bionic_closedir(DIR *dir) {
    if (!dir) {
        errno = EINVAL;
        return -1;
    }
    int raw_fd = dirfd(dir);
    if (raw_fd >= 0 && (size_t)raw_fd < sizeof(sd_listing_fds)/sizeof(*sd_listing_fds))
        atomic_store(&sd_listing_fds[raw_fd], 0);
    return closedir(dir);
}

struct dirent *bionic_readdir(DIR *dir) {
    if (!dir) {
        errno = EINVAL;
        return NULL;
    }
    unsigned id = sd_stream_listing(dir);
    if (!id) return readdir(dir);
    struct dirent *ent;
    while ((ent = readdir(dir)) && sd_listing_hidden(id, ent->d_name)) {}
    return ent;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
int bionic_readdir_r(DIR *dir, struct dirent *entry, struct dirent **result) {
    if (!dir) {
        if (result) *result = NULL;
        return EINVAL;
    }
    unsigned id = sd_stream_listing(dir);
    int rc;
    do {
        rc = readdir_r(dir, entry, result);
    } while (!rc && *result && id && sd_listing_hidden(id, entry->d_name));
    return rc;
}
#pragma GCC diagnostic pop

extern __typeof__(bionic_readdir) bionic_readdir64 __attribute__((alias("bionic_readdir")));
extern __typeof__(bionic_readdir_r) bionic_readdir64_r __attribute__((alias("bionic_readdir_r")));

DIR *bionic_opendir(const char *name) {
    if (!name) {
        errno = EFAULT;
        return NULL;
    }
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(name, remap_buf, sizeof(remap_buf));
    int verdict = sd_data_ancestor_at(AT_FDCWD, target) ? SD_SANDBOX_DENY_EACCES
        : sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return NULL;
    }
    return sd_track_listing(opendir(target));
}

/* scandir has no context parameter. Save/restore the caller's context for
 * nested scans and filter before invoking either guest callback. */
struct sd_scan_context {
    unsigned id;
    int (*select)(const struct dirent *);
};
static _Thread_local struct sd_scan_context sd_scan;

static int sd_scan_select(const struct dirent *ent) {
    return !sd_listing_hidden(sd_scan.id, ent->d_name) && (!sd_scan.select || sd_scan.select(ent));
}

int bionic_scandir(const char *dir, struct dirent ***namelist,
                   int (*selector)(const struct dirent *),
                   int (*cmp)(const struct dirent **, const struct dirent **)) {
    if (!dir) {
        errno = EFAULT;
        return -1;
    }
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(dir, remap_buf, sizeof(remap_buf));
    int verdict = sd_data_ancestor_at(AT_FDCWD, target) ? SD_SANDBOX_DENY_EACCES
        : sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int fd = open(target, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct sd_scan_context previous = sd_scan;
    sd_scan = (struct sd_scan_context){sd_listing_id(fd, NULL), selector};
    int rc = scandirat(fd, ".", namelist, sd_scan.id ? sd_scan_select : selector, cmp);
    int saved = errno;
    sd_scan = previous;
    close(fd);
    errno = saved;
    return rc;
}

int bionic_scandir64(const char *dir, struct dirent ***namelist,
                     int (*selector)(const struct dirent *),
                     int (*cmp)(const struct dirent **, const struct dirent **)) {
    return bionic_scandir(dir, namelist, selector, cmp);
}

/* Only translate entries inside an app directory. Removing or moving the
 * mount point itself must never operate on the backing directory instead. */
static const char *sd_data_mutation_target(const char *path, char buf[PATH_MAX]) {
    if (!path || strncmp(path, "/data/", 6)) return path;
    size_t len = strlen(path);
    size_t root = sd_android_data_root_len(path, len);
    if (!root || len <= root + 1) return path;
    const char *tail = strchr(path + root + 1, '/');
    if (!tail || !tail[strspn(tail, "/")]) return path;
    return sd_compat_remap_android_path(path, buf, PATH_MAX);
}

int bionic_unlinkat(int dirfd, const char *pathname, int flags) {
    char remap[PATH_MAX];
    const char *target = sd_data_mutation_target(pathname, remap);
    int may_affect = 1;
    int verdict = sd_openat_check_ex(dirfd, target, 1, &may_affect);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = unlinkat(dirfd, target, flags);
    if (rc == 0 && (may_affect || (flags & AT_REMOVEDIR))) sd_dir_cache_invalidate();
    return rc;
}

int bionic_unlink(const char *pathname) {
    return bionic_unlinkat(AT_FDCWD, pathname, 0);
}

int bionic_rmdir(const char *pathname) {
    return bionic_unlinkat(AT_FDCWD, pathname, AT_REMOVEDIR);
}

int bionic_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    char from[PATH_MAX], to[PATH_MAX];
    oldpath = sd_data_mutation_target(oldpath, from);
    newpath = sd_data_mutation_target(newpath, to);
    int old_may_affect = 1, new_may_affect = 1;
    int v1 = sd_openat_check_ex(olddirfd, oldpath, 1, &old_may_affect);
    if (v1 <= 0) {
        errno = sd_sandbox_deny_errno(v1);
        return -1;
    }
    int v2 = sd_openat_check_ex(newdirfd, newpath, 1, &new_may_affect);
    if (v2 <= 0) {
        errno = sd_sandbox_deny_errno(v2);
        return -1;
    }
    int rc = renameat(olddirfd, oldpath, newdirfd, newpath);
    if (rc == 0 && (old_may_affect || new_may_affect)) sd_dir_cache_invalidate();
    return rc;
}

int bionic_rename(const char *oldpath, const char *newpath) {
    return bionic_renameat(AT_FDCWD, oldpath, AT_FDCWD, newpath);
}

int bionic_symlinkat(const char *target, int newdirfd, const char *linkpath) {
    /* The link contents belong to the guest. Only remap its location. */
    char remap[PATH_MAX];
    linkpath = sd_data_mutation_target(linkpath, remap);
    int verdict = sd_openat_check_ex(newdirfd, linkpath, 1, NULL);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = symlinkat(target, newdirfd, linkpath);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_symlink(const char *target, const char *linkpath) {
    return bionic_symlinkat(target, AT_FDCWD, linkpath);
}

int bionic_mkdirat(int dirfd, const char *pathname, mode_t mode) {
    if (sd_data_ancestor_at(dirfd, pathname)) {
        /* Like mkdir -p, observe an existing entry (including /data/data)
         * before checking write permissions. Never create a missing root. */
        struct stat st;
        errno = fstatat(dirfd, pathname, &st, AT_SYMLINK_NOFOLLOW) == 0 ? EEXIST : EACCES;
        return -1;
    }
    char remap[PATH_MAX];
    const char *target = pathname;
    if (pathname && !strncmp(pathname, "/data/", 6))
        target = sd_compat_remap_android_path(pathname, remap, sizeof(remap));
    int verdict = sd_openat_check_ex(dirfd, target, 1, NULL);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = mkdirat(dirfd, target, mode);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_mkdir(const char *pathname, mode_t mode) {
    return bionic_mkdirat(AT_FDCWD, pathname, mode);
}

int sd_sandbox_shared_no_special_async(const char *norm, size_t norm_len) {
    if (!norm || !norm_len) return 0;
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (!st || !st->enabled) return 0;
    for (size_t i = 0; i < st->shared_no_special_count; ++i) {
        if (path_is_prefix_len(norm, norm_len,
                               st->shared_no_special[i], st->shared_no_special_len[i])) {
            return EACCES;
        }
    }
    return 0;
}

static int sd_check_special_create_at(int dirfd, const char *target) {
    if (!target || !target[0]) return 0;
    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 0;
    if (sd_data_ancestor_at(dirfd, target)) return EACCES;
    int verdict = sd_openat_check_ex(dirfd, target, 1, NULL);
    if (verdict <= 0) return sd_sandbox_deny_errno(verdict);
    char norm[PATH_MAX];
    size_t norm_len = sd_resolve_view_path(getpid(), dirfd, target, norm, sizeof(norm));
    if (!norm_len) return EACCES;
    int err = sd_sandbox_shared_no_special_async(norm, norm_len);
    if (err != 0) return err;
    const char *slash = (const char *)memrchr(norm, '/', norm_len);
    if (slash && slash > norm) {
        char parent[PATH_MAX], resolved[PATH_MAX], full[PATH_MAX];
        size_t parent_len = (size_t)(slash - norm);
        if (parent_len < sizeof(parent)) {
            memcpy(parent, norm, parent_len);
            parent[parent_len] = '\0';
            if (realpath(parent, resolved) != NULL) {
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n <= 0 || (size_t)n >= sizeof(full)) return EACCES;
                err = sd_sandbox_shared_no_special_async(full, (size_t)n);
                if (err != 0) return err;
            }
        }
    }
    return 0;
}

int bionic_mknodat(int dirfd, const char *pathname, mode_t mode, dev_t dev) {
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }
    char remap[PATH_MAX];
    const char *target = pathname;
    if (pathname[0] == '/')
        target = sd_compat_remap_android_path(pathname, remap, sizeof(remap));
    int err = sd_check_special_create_at(dirfd, target);
    if (err != 0) {
        errno = err;
        return -1;
    }
    return mknodat(dirfd, target, mode, dev);
}

int bionic_mknod(const char *pathname, mode_t mode, dev_t dev) {
    return bionic_mknodat(AT_FDCWD, pathname, mode, dev);
}

int bionic_mkfifoat(int dirfd, const char *pathname, mode_t mode) {
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }
    char remap[PATH_MAX];
    const char *target = pathname;
    if (pathname[0] == '/')
        target = sd_compat_remap_android_path(pathname, remap, sizeof(remap));
    int err = sd_check_special_create_at(dirfd, target);
    if (err != 0) {
        errno = err;
        return -1;
    }
    return mkfifoat(dirfd, target, mode);
}

int bionic_mkfifo(const char *pathname, mode_t mode) {
    return bionic_mkfifoat(AT_FDCWD, pathname, mode);
}

static int sd_extract_fs_unix_sun_path(const struct sockaddr *addr, socklen_t addrlen,
                                       char *out, size_t out_cap) {
    const size_t sun_off = offsetof(struct sockaddr_un, sun_path);
    if (!addr || (size_t)addrlen <= sun_off || addr->sa_family != AF_UNIX) return 0;
    const char *raw_sun = ((const struct sockaddr_un *)addr)->sun_path;
    if (raw_sun[0] == '\0') return 0; /* abstract AF_UNIX socket */
    size_t max_sun = (size_t)addrlen - sun_off;
    const size_t sun_cap = sizeof(((struct sockaddr_un *)0)->sun_path);
    if (max_sun > sun_cap) max_sun = sun_cap;
    const void *nul = memchr(raw_sun, '\0', max_sun);
    size_t slen = nul ? (size_t)((const char *)nul - raw_sun) : max_sun;
    if (slen == 0 || slen >= out_cap) return -1;
    memcpy(out, raw_sun, slen);
    out[slen] = '\0';
    return 1;
}

static int sd_unix_sockop_with_target(int sockfd, const char *target,
                                      int (*op)(int, const struct sockaddr *, socklen_t)) {
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    size_t tlen = strlen(target);
    if (tlen < sizeof(un.sun_path)) {
        memcpy(un.sun_path, target, tlen + 1);
        return op(sockfd, (const struct sockaddr *)&un,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) + tlen + 1));
    }
    const char *slash = strrchr(target, '/');
    if (!slash || slash == target || !slash[1]) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char parent[PATH_MAX];
    size_t plen = (size_t)(slash - target);
    if (plen >= sizeof(parent)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(parent, target, plen);
    parent[plen] = '\0';
    int pfd = open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) return -1;
    int n = snprintf(un.sun_path, sizeof(un.sun_path), "/proc/self/fd/%d/%s", pfd, slash + 1);
    if (n <= 0 || (size_t)n >= sizeof(un.sun_path)) {
        close(pfd);
        errno = ENAMETOOLONG;
        return -1;
    }
    int rc = op(sockfd, (const struct sockaddr *)&un,
                (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)n + 1));
    int saved = errno;
    close(pfd);
    errno = saved;
    return rc;
}

int bionic_bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    char sun_copy[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
    int kind = sd_extract_fs_unix_sun_path(addr, addrlen, sun_copy, sizeof(sun_copy));
    if (kind == 0) return bind(sockfd, addr, addrlen);
    if (kind < 0) {
        errno = EINVAL;
        return -1;
    }
    char remap[PATH_MAX];
    const char *target = sd_compat_remap_android_path(sun_copy, remap, sizeof(remap));
    int err = sd_check_special_create_at(AT_FDCWD, target);
    if (err != 0) {
        errno = err;
        return -1;
    }
    if (target != sun_copy) return sd_unix_sockop_with_target(sockfd, target, bind);
    return bind(sockfd, addr, addrlen);
}

int bionic_connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    char sun_copy[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
    int kind = sd_extract_fs_unix_sun_path(addr, addrlen, sun_copy, sizeof(sun_copy));
    if (kind == 0) return connect(sockfd, addr, addrlen);
    if (kind < 0) {
        errno = EINVAL;
        return -1;
    }
    char remap[PATH_MAX];
    const char *target = sd_compat_remap_android_path(sun_copy, remap, sizeof(remap));
    if (sd_data_ancestor_at(AT_FDCWD, target)) {
        errno = EACCES;
        return -1;
    }
    int verdict = sd_lookup_check_at(AT_FDCWD, target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    if (target != sun_copy) return sd_unix_sockop_with_target(sockfd, target, connect);
    return connect(sockfd, addr, addrlen);
}

static int sd_stat_prop(int fd, struct stat *st, int flags) {
    int rc = fstatat(fd, "", st, flags | AT_EMPTY_PATH);
    if (!rc) sd_prop_metadata(st);
    return rc;
}

/* Only metadata, readlink and access use this path. F_OK is also the
 * permission mask for queries which need no read/write access. */
static const char *sd_checked_query_target(int dirfd, const char *path, int mode, char *remap) {
    if (!path) {
        errno = EFAULT;
        return NULL;
    }
    if (sd_is_hidden_halium_system_lib64(path)) {
        errno = ENOENT;
        return NULL;
    }
    if (sd_data_ancestor_at(dirfd, path)) {
        if (!(mode & (R_OK | W_OK))) return path;
        errno = EACCES;
        return NULL;
    }
    const char *target = ((mode & W_OK) && !strncmp(path, "/system/framework/", 18) &&
                          access(path, F_OK) == 0)
                             ? path
                             : sd_compat_remap_android_path(path, remap, PATH_MAX);
    int verdict = sd_lookup_check_at(dirfd, target, (mode & W_OK) != 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return NULL;
    }
    return target;
}

static int sd_root_is_pivot_tmpfs(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v >= 0) return v;
    struct statfs probe;
    int is_tiny_tmpfs = 0;
    if (statfs("/", &probe) == 0 && (unsigned long)probe.f_type == 0x01021994UL &&
        probe.f_bsize > 0 &&
        (uint64_t)probe.f_blocks * (uint64_t)probe.f_bsize <= (16ULL << 20)) {
        is_tiny_tmpfs = 1;
    }
    atomic_store_explicit(&cached, is_tiny_tmpfs, memory_order_relaxed);
    return is_tiny_tmpfs;
}

/* Only the filesystem statistics of the virtual roots are shared. Never
 * translate a descendant into an accessible path by trimming its suffix. */
const char *sd_storage_root(const char *path) {
    if (!path || *path != '/') return NULL;
    const SdSandboxState *st = atomic_load_explicit(&g_sandbox_state, memory_order_acquire);
    if (!st || !st->enabled) return NULL;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') --len;
    const char *own = st->own_data_len ? st->own_data_dir : NULL;
    if (len == 1 && sd_root_is_pivot_tmpfs()) {
        return st->android_root_count ? st->android_roots[0] : own;
    }
    static const char *const data[] = {
        "/data", "/data/data", "/data/user", "/data/user/0", "/data/app",
        "/data/media", "/data/media/0",
    };
    static const char *const shared[] = {
        "/sdcard", "/storage", "/storage/emulated", "/storage/emulated/0",
        "/storage/self", "/storage/self/primary",
    };
    for (size_t i = 0; i < sizeof(data) / sizeof(*data); ++i)
        if (len == strlen(data[i]) && !memcmp(path, data[i], len)) return own;
    static const char *const private_roots[] = {"/data/data/", "/data/user/0/"};
    for (size_t i = 0; i < sizeof(private_roots) / sizeof(*private_roots); ++i) {
        size_t prefix = strlen(private_roots[i]);
        if (len == prefix + st->package_len && !memcmp(path, private_roots[i], prefix) &&
            !memcmp(path + prefix, st->package, st->package_len)) return own;
    }
    for (size_t i = 0; i < sizeof(shared) / sizeof(*shared); ++i)
        if (len == strlen(shared[i]) && !memcmp(path, shared[i], len))
            return st->shared_dir[0] ? st->shared_dir : own;
    return NULL;
}

static const char *sd_checked_storage_path(const char *path, char buf[PATH_MAX]) {
    if (!path) { errno = EFAULT; return NULL; }
    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return path;
    const char *target = sd_storage_root(path);
    if (!target) {
        target = path;
        if (!strncmp(path, "/data/", 6) || !strncmp(path, "/sdcard/", 8) ||
            !strncmp(path, "/storage/emulated/", 18))
            target = sd_compat_remap_android_path(path, buf, PATH_MAX);
    }
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return NULL;
    }
    return target;
}

int bionic_statfs(const char *path, struct statfs *out) {
    char buf[PATH_MAX];
    const char *target = sd_checked_storage_path(path, buf);
    return target ? statfs(target, out) : -1;
}

int bionic_statvfs(const char *path, struct statvfs *out) {
    char buf[PATH_MAX];
    const char *target = sd_checked_storage_path(path, buf);
    return target ? statvfs(target, out) : -1;
}

/* The AArch64 ABI uses the same counters for the large-file variants. */
_Static_assert(sizeof(struct statfs) == sizeof(struct statfs64), "statfs ABI");
_Static_assert(sizeof(struct statvfs) == sizeof(struct statvfs64), "statvfs ABI");
extern __typeof__(bionic_statfs) bionic_statfs64 __attribute__((alias("bionic_statfs")));
extern __typeof__(bionic_statvfs) bionic_statvfs64 __attribute__((alias("bionic_statvfs")));

static int sd_ashmem_metadata(enum sd_device_op op, int flags, unsigned mask, void *out) {
    if (op == SD_DEV_ACCESS) return sd_virtual_access(mask, flags, X_OK);
    if (op == SD_DEV_READLINK) { errno = EINVAL; return -1; }
    if (op == SD_DEV_STATX) {
        if ((mask & STATX__RESERVED) || (flags & AT_STATX_SYNC_TYPE) == AT_STATX_SYNC_TYPE) {
            errno = EINVAL;
            return -1;
        }
        flags &= ~AT_STATX_SYNC_TYPE;
    }
    if (!sd_valid_stat_flags(flags)) { errno = EINVAL; return -1; }
    if (!out) { errno = EFAULT; return -1; }
    if (op == SD_DEV_STATX) {
        struct statx *st = out;
        memset(st, 0, sizeof(*st));
        st->stx_mask = STATX_BASIC_STATS;
        st->stx_mode = S_IFCHR | 0666;
        st->stx_rdev_major = 10;
        st->stx_rdev_minor = 59;
        st->stx_nlink = 1;
        st->stx_blksize = 4096;
    } else {
        struct stat *st = out;
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0666;
        st->st_rdev = makedev(10, 59);
        st->st_nlink = 1;
        st->st_blksize = 4096;
    }
    return 0;
}

/* The seccomp backends pass local storage and copy the result to the caller.
 * Use only bounded operations here: SIGSYS can interrupt the host allocator. */
int sd_device_query(const char *path, enum sd_device_op op, int flags, unsigned mode_or_mask, void *out) {
    if (!path || strncmp(path, "/dev/", 5)) return SD_NOT_VIRTUAL;
    struct stat st;
    char alias[sizeof("/dev/") + NAME_MAX];
    if (!strcmp(path, "/dev/ashmem")) {
        if (!lstat(path, &st) || errno != ENOENT ||
            !(atomic_load(&inline_prepared) ? inline_api28 : sd_api28_kernel_view()))
            return SD_NOT_VIRTUAL;
        return sd_ashmem_metadata(op, flags, mode_or_mask, out);
    }
    if (sd_dm_node_path(path)) {
        if ((op == SD_DEV_ACCESS && (mode_or_mask & (W_OK | X_OK))) ||
            !lstat(path, &st) || errno != ENOENT ||
            !sd_join_parts(alias, sizeof(alias), "/dev/", path + sizeof("/dev/block/") - 1, "") ||
            lstat(alias, &st) || !S_ISBLK(st.st_mode)) return SD_NOT_VIRTUAL;
        if (op == SD_DEV_ACCESS) return sd_virtual_access(mode_or_mask, flags, W_OK | X_OK);
        path = alias;
    } else if (sd_is_android_binder_dev_path(path)) {
        if (op == SD_DEV_ACCESS) return SD_NOT_VIRTUAL;
        if (op != SD_DEV_READLINK) {
            if (!lstat(path, &st) && S_ISCHR(st.st_mode)) return SD_NOT_VIRTUAL;
            if (sd_join_parts(alias, sizeof(alias), "/home/art/runtime/binder", path + 4, "") &&
                !stat(alias, &st) && S_ISCHR(st.st_mode) && !access(alias, R_OK | W_OK))
                path = alias;
            else if (stat(path, &st) || !S_ISCHR(st.st_mode)) return SD_NOT_VIRTUAL;
            flags &= ~AT_SYMLINK_NOFOLLOW;
        }
    } else return SD_NOT_VIRTUAL;
    if (op == SD_DEV_READLINK) { errno = EINVAL; return -1; }
    if (op == SD_DEV_STATX)
        return (int)syscall(SYS_statx, AT_FDCWD, path, flags, mode_or_mask, out);
    if (!sd_valid_stat_flags(flags)) { errno = EINVAL; return -1; }
    if (!out) { errno = EFAULT; return -1; }
    memcpy(out, &st, sizeof(st));
    return 0;
}

int bionic_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(dirfd, pathname, view);
    if (sd_prop_fd_for_path(path) >= 0) return sd_build_prop_access(mode, flags);
    const char *target = sd_checked_query_target(dirfd, path, mode, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_ACCESS, flags, mode, NULL);
    if (device != SD_NOT_VIRTUAL) return device;
    return faccessat(dirfd, target, mode, flags);
}

int bionic_access(const char *pathname, int mode) {
    return bionic_faccessat(AT_FDCWD, pathname, mode, 0);
}

#ifdef SYS_faccessat2
int bionic_faccessat2(int dirfd, const char *pathname, int mode, int flags) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(dirfd, pathname, view);
    if (sd_prop_fd_for_path(path) >= 0) return sd_build_prop_access(mode, flags);
    const char *target = sd_checked_query_target(dirfd, path, mode, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_ACCESS, flags, mode, NULL);
    if (device != SD_NOT_VIRTUAL) return device;
    return (int)syscall(SYS_faccessat2, dirfd, target, mode, flags);
}
#endif

#ifdef SYS_statx
int bionic_statx(int dirfd, const char *pathname, int flags, unsigned mask, void *buf) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(dirfd, pathname, view);
    int fd = sd_prop_fd_for_path(path);
    if (fd >= 0) {
        int rc = (int)syscall(SYS_statx, fd, "", flags | AT_EMPTY_PATH, mask, buf);
        if (!rc) sd_prop_metadata_x(buf);
        return rc;
    }
    const char *target = sd_checked_query_target(dirfd, path, F_OK, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_STATX, flags, mask, buf);
    if (device != SD_NOT_VIRTUAL) return device;
    int rc = (int)syscall(SYS_statx, dirfd, target, flags, mask, buf);
    if (!rc && (flags & AT_EMPTY_PATH) && !target[0]) {
        struct stat st;
        if (!fstat(dirfd, &st)) {
            if (S_ISREG(st.st_mode) && !st.st_nlink) {
                sd_ashmem_fixup_stat(dirfd, &st);
                if (S_ISCHR(st.st_mode)) {
                    sd_ashmem_fixup_statx(&st, buf);
                    return 0;
                }
            }
            pthread_mutex_lock(&g_prop_lock);
            for (int i = 0; i < SD_PROP_COUNT; ++i)
                if (sd_matches_prop(&g_props[i], &st)) sd_prop_metadata_x(buf);
            pthread_mutex_unlock(&g_prop_lock);
        }
    }
    return rc;
}
#endif

static void *sd_resolve_next_cached(_Atomic(void *) *slot, const char *sym) {
    void *p = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(p != NULL, 1)) {
        return (p == (void *)(uintptr_t)1) ? NULL : p;
    }
    void *found = dlsym(RTLD_NEXT, sym);
    __atomic_store_n(slot, found ? found : (void *)(uintptr_t)1, __ATOMIC_RELEASE);
    return found;
}

int bionic_stat(const char *pathname, void *buf) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(AT_FDCWD, pathname, view);
    int fd = sd_prop_fd_for_path(path);
    if (fd >= 0) return sd_stat_prop(fd, buf, 0);
    const char *target = sd_checked_query_target(AT_FDCWD, path, F_OK, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_STAT, 0, 0, buf);
    if (device != SD_NOT_VIRTUAL) return device;
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_stat");
    return next ? next(target, buf) : stat(target, (struct stat *)buf);
}

int bionic_stat64(const char *pathname, void *buf) {
    return bionic_stat(pathname, buf);
}

int bionic_lstat(const char *pathname, void *buf) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(AT_FDCWD, pathname, view);
    int fd = sd_prop_fd_for_path(path);
    if (fd >= 0) return sd_stat_prop(fd, buf, AT_SYMLINK_NOFOLLOW);
    const char *target = sd_checked_query_target(AT_FDCWD, path, F_OK, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_STAT, AT_SYMLINK_NOFOLLOW, 0, buf);
    if (device != SD_NOT_VIRTUAL) return device;
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_lstat");
    return next ? next(target, buf) : lstat(target, (struct stat *)buf);
}

int bionic_lstat64(const char *pathname, void *buf) {
    return bionic_lstat(pathname, buf);
}

int bionic_fstatat(int dirfd, const char *pathname, void *buf, int flags) {
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(dirfd, pathname, view);
    int fd = sd_prop_fd_for_path(path);
    if (fd >= 0) {
        if (!sd_valid_stat_flags(flags)) {
            errno = EINVAL;
            return -1;
        }
        return sd_stat_prop(fd, buf, flags);
    }
    const char *target = sd_checked_query_target(dirfd, path, F_OK, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_STAT, flags, 0, buf);
    if (device != SD_NOT_VIRTUAL) return device;
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(int, const char *, void *, int);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_fstatat");
    int rc = next ? next(dirfd, target, buf, flags) : fstatat(dirfd, target, (struct stat *)buf, flags);
    if (rc == 0 && (flags & AT_EMPTY_PATH) && (!pathname || !pathname[0])) {
        sd_ashmem_fixup_stat(dirfd, (struct stat *)buf);
        sd_fixup_prop_stat(buf);
    }
    return rc;
}

int bionic_fstatat64(int dirfd, const char *pathname, void *buf, int flags) {
    return bionic_fstatat(dirfd, pathname, buf, flags);
}

ssize_t bionic_readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    if ((int)bufsiz <= 0) {
        errno = EINVAL;
        return -1;
    }
    char view[PATH_MAX], remap[PATH_MAX];
    const char *path = sd_view_path_at(dirfd, pathname, view);
    if (sd_prop_fd_for_path(path) >= 0) {
        errno = EINVAL;
        return -1;
    }
    const char *target = sd_checked_query_target(dirfd, path, F_OK, remap);
    if (!target) return -1;
    int device = sd_device_query(path, SD_DEV_READLINK, 0, 0, NULL);
    if (device != SD_NOT_VIRTUAL) return device;
    if (!buf) {
        errno = EFAULT;
        return -1;
    }
    if (!strcmp(path, "/etc/mtab")) {
        size_t n = sizeof("/proc/mounts") - 1;
        if (n > bufsiz) n = bufsiz;
        memcpy(buf, "/proc/mounts", n);
        return (ssize_t)n;
    }
    if (!strncmp(path, "/proc/", 6) && sd_guest_exe_link(path, getpid(), syscall(SYS_gettid))) {
        size_t n = sizeof(SD_APP_PROCESS) - 1;
        if (n > bufsiz) n = bufsiz;
        memcpy(buf, SD_APP_PROCESS, n);
        return (ssize_t)n;
    }
    /* A short user buffer must receive the prefix of the guest target. */
    if (!strncmp(target, "/proc/", 6) && strstr(target, "/fd/")) {
        char raw[PATH_MAX];
        ssize_t n = readlinkat(dirfd, target, raw, sizeof(raw));
        if (n <= 0) return n;
        const char *clean = sd_sanitize_fd_readlink_target(raw, (size_t)n);
        size_t len = clean ? strlen(clean) : (size_t)n;
        if (len > bufsiz) len = bufsiz;
        memcpy(buf, clean ? clean : raw, len);
        return (ssize_t)len;
    }
    return readlinkat(dirfd, target, buf, bufsiz);
}

ssize_t bionic_readlink(const char *pathname, char *buf, size_t bufsiz) {
    return bionic_readlinkat(AT_FDCWD, pathname, buf, bufsiz);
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
