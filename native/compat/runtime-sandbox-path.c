#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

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

typedef struct {
    int enabled;
    char package[256];
    size_t package_len;
    char sensitive[15][PATH_MAX];
    size_t sensitive_len[15];
    size_t sensitive_count;
    char apps_roots[3][PATH_MAX];
    size_t apps_root_len[3];
    size_t apps_root_count;
    char xdg_sessions[2][PATH_MAX];
    size_t xdg_sessions_len[2];
    size_t xdg_sessions_count;
    char xdg_roots[2][PATH_MAX];
    size_t xdg_roots_len[2];
    size_t xdg_roots_count;
} SdSandboxState;

static _Atomic(const SdSandboxState *) g_sandbox_state = NULL;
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
    const char *disabled = getenv("SAILDROID_DISABLE_PATH_SANDBOX");
    if ((disabled && disabled[0] == '1') || !package_name || !package_name[0] ||
        strcmp(package_name, "org.saildroid.manager") == 0) {
        st->enabled = 0;
        return st;
    }

    st->enabled = 1;
    snprintf(st->package, sizeof(st->package), "%s", package_name);
    st->package_len = strlen(st->package);

    char apps_root[PATH_MAX], apps_root_real[PATH_MAX];
    char home[PATH_MAX], home_real[PATH_MAX];
    char xdg[PATH_MAX], xdg_real[PATH_MAX];
    apps_root[0] = apps_root_real[0] = home[0] = home_real[0] = xdg[0] = xdg_real[0] = '\0';

    derive_apps_root(app_data_dir, package_name, apps_root, sizeof(apps_root));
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
        "/.config/jolla",
        "/.mozilla",
    };
    const char *homes[3] = {home, home_real, "/home/defaultuser"};
    for (int h = 0; h < 3; ++h) {
        if (!homes[h] || homes[h][0] != '/') continue;
        for (size_t i = 0; i < sizeof(kSensitiveSubs) / sizeof(kSensitiveSubs[0]); ++i) {
            char blocked[PATH_MAX];
            int n = snprintf(blocked, sizeof(blocked), "%s%s", homes[h], kSensitiveSubs[i]);
            if (n > 0 && (size_t)n < sizeof(blocked)) {
                add_unique_prefix(st->sensitive, st->sensitive_len, &st->sensitive_count, 15, blocked);
            }
        }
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

/* Lexically collapse //, /./, and /../ into a canonical absolute path. Fail-closed on overflow. */
static size_t normalize_lexical(const char *input, char *out, size_t cap) {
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
    return pos;
}

static int check_blocked_normalized(const SdSandboxState *st, const char *norm,
                                    size_t norm_len, int is_write) {
    for (size_t i = 0; i < st->sensitive_count; ++i) {
        if (path_is_prefix_len(norm, norm_len, st->sensitive[i], st->sensitive_len[i])) {
            return 1;
        }
    }

    /* Block foreign Android app private data directories:
     * <apps_root>/<other_pkg>/data or <apps_root>/<other_pkg>/device-protected. */
    for (size_t r = 0; r < st->apps_root_count; ++r) {
        size_t rlen = st->apps_root_len[r];
        if (norm_len > rlen + 1 && norm[rlen] == '/' &&
            memcmp(norm, st->apps_roots[r], rlen) == 0) {
            const char *rest = norm + rlen + 1;
            const char *slash = strchr(rest, '/');
            if (slash) {
                size_t other_len = (size_t)(slash - rest);
                if (other_len > 0 &&
                    (other_len != st->package_len || memcmp(rest, st->package, other_len) != 0)) {
                    const char *sub = slash + 1;
                    size_t sub_len = norm_len - (size_t)(sub - norm);
                    if (path_is_prefix_len(sub, sub_len, "data", 4) ||
                        path_is_prefix_len(sub, sub_len, "device-protected", 16)) {
                        return 1;
                    }
                }
            }
        }
    }

    if (is_write) {
        /* Block untrusted writes to shared intent registry (P0-3). */
        if (path_is_prefix_len(norm, norm_len, "/home/art/data/shared-registry", 30)) return 1;
        /* Block untrusted writes to manager-owned session registry (P0-1). */
        for (size_t x = 0; x < st->xdg_sessions_count; ++x) {
            if (path_is_prefix_len(norm, norm_len, st->xdg_sessions[x], st->xdg_sessions_len[x])) {
                return 1;
            }
        }
        /* Also block writing session json directly at root of $XDG_RUNTIME_DIR/saildroid */
        for (size_t x = 0; x < st->xdg_roots_count; ++x) {
            size_t rlen = st->xdg_roots_len[x];
            if (norm_len > rlen + 1 && norm[rlen] == '/' &&
                memcmp(norm, st->xdg_roots[x], rlen) == 0) {
                if (strchr(norm + rlen + 1, '/') == NULL) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int sd_path_sandbox_allowed_ex(const char *path, int is_write,
                                      int *leaf_may_affect_dirs_out) {
    if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 1;
    if (!path || !path[0]) return 1;

    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 1;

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

    if (__builtin_expect(check_blocked_normalized(st, norm, norm_len, is_write), 0)) {
        return 0;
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
                if (check_blocked_normalized(st, full, res_parent_len + 1 + leaf_len, is_write)) {
                    return 0;
                }
            }
            struct stat lsb;
            int lrc = lstat(norm, &lsb);
            if (lrc != 0) {
                if (leaf_may_affect_dirs_out && errno == ENOENT) {
                    *leaf_may_affect_dirs_out = 0;
                }
                return 1;
            }
            if (!S_ISLNK(lsb.st_mode)) {
                if (leaf_may_affect_dirs_out && S_ISREG(lsb.st_mode)) {
                    *leaf_may_affect_dirs_out = 0;
                }
                return 1;
            }
            /* Leaf is a symlink: resolve its final target and check. */
            char resolved[PATH_MAX];
            if (realpath(norm, resolved) != NULL) {
                if (check_blocked_normalized(st, resolved, strlen(resolved), is_write)) {
                    return 0;
                }
            }
            return 1;
        }
    }

    /* Fallback for "/", very long paths, or deep non-existent parents. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        if (check_blocked_normalized(st, resolved, strlen(resolved), is_write)) {
            return 0;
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
                if (n <= 0 || (size_t)n >= sizeof(full)) return 0;
                if (check_blocked_normalized(st, full, (size_t)n, is_write)) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

static inline int sd_path_sandbox_allowed_impl(const char *path, int is_write) {
    return sd_path_sandbox_allowed_ex(path, is_write, NULL);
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

static inline int sd_openat_check_mode(int dirfd, const char *pathname, int is_write) {
    return sd_openat_check_ex(dirfd, pathname, is_write, NULL);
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

/* Hide host libhybris private Android libraries (/usr/libexec/droid-hybris/...)
 * from guest reads of /proc/<self|pid>/maps and /proc/<self|pid>/smaps.
 *
 * On libhybris Sailfish OS devices (e.g. Pixel 3a XL), libhybris/linker/o.so
 * maps /usr/libexec/droid-hybris/system/lib64/{libdl.so,ld-android.so,libc.so,...}
 * to back host EGL/GLES/gralloc. Every exported function in that libdl.so
 * (including dl_iterate_phdr@@LIBC, dlopen, dlsym, dladdr) jumps through its
 * PLTGOT to ld-android.so+0x7a4 (`brk #0x1` -> SIGTRAP), and that libc.so is
 * libhybris's private Bionic world incompatible with bionic_translation/glibc.
 * Android anti-cheat/APM libraries (e.g. libtersafe.so in com.tencent.jkchess)
 * scan /proc/self/maps for libdl.so/libc.so and invoke their ELF exports
 * directly, crashing immediately with SIGTRAP on libhybris (whereas non-hybris
 * Mesa Zink hosts never map /usr/libexec/droid-hybris/). */
static int sd_host_has_droid_hybris(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        v = (access("/usr/libexec/droid-hybris", F_OK) == 0) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_is_all_digits(const char *s, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

static int sd_classify_proc_maps_abs(const char *path) {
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
    if (task && task < mid + mid_len) {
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

static int sd_is_smaps_header_line(const char *line, size_t len) {
    /* Mapping header: "<hex>-<hex> <perms> ..."; key-value lines start with uppercase + ':' */
    size_t i = 0;
    while (i < len && ((line[i] >= '0' && line[i] <= '9') ||
                       (line[i] >= 'a' && line[i] <= 'f'))) {
        ++i;
    }
    return (i > 0 && i < len && line[i] == '-');
}

int sd_maybe_filter_proc_maps_openat(int dirfd, const char *path, int flags, int orig_fd) {
    if (orig_fd < 0 || flags_imply_write(flags)) return orig_fd;
    if (!sd_host_has_droid_hybris()) return orig_fd;
    int kind = sd_classify_proc_maps_openat(dirfd, path);
    if (kind == 0) return orig_fd;

    const char *needle = "/usr/libexec/droid-hybris/";
    const size_t needle_len = 26;
    const size_t max_bytes = 16U * 1024U * 1024U;
    size_t cap = 256U * 1024U;
    size_t len = 0;
    char *raw = (char *)malloc(cap);
    if (!raw) return orig_fd;

    for (;;) {
        if (len == cap) {
            if (cap >= max_bytes) {
                free(raw);
                (void)lseek(orig_fd, 0, SEEK_SET);
                return orig_fd;
            }
            size_t next_cap = cap * 2U;
            if (next_cap > max_bytes) next_cap = max_bytes;
            char *grown = (char *)realloc(raw, next_cap);
            if (!grown) {
                free(raw);
                (void)lseek(orig_fd, 0, SEEK_SET);
                return orig_fd;
            }
            raw = grown;
            cap = next_cap;
        }
        ssize_t n = read(orig_fd, raw + len, cap - len);
        if (n > 0) {
            len += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(raw);
            (void)lseek(orig_fd, 0, SEEK_SET);
            return orig_fd;
        }
    }

    if (len == 0 || memmem(raw, len, needle, needle_len) == NULL) {
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    char *out = (char *)malloc(len);
    if (!out) {
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    size_t out_len = 0;
    size_t dropped_lines = 0;
    int skip_smaps_block = 0;
    size_t pos = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(raw + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (raw + pos) + 1) : (len - pos);
        const char *line = raw + pos;
        int has_hybris = (memmem(line, line_len, needle, needle_len) != NULL);
        int drop = 0;
        if (kind == 1) {
            drop = has_hybris;
        } else {
            if (sd_is_smaps_header_line(line, line_len)) {
                skip_smaps_block = has_hybris;
            }
            drop = skip_smaps_block;
        }
        if (drop) {
            dropped_lines++;
        } else {
            memcpy(out + out_len, line, line_len);
            out_len += line_len;
        }
        pos += line_len;
    }

    int mfd = (int)syscall(SYS_memfd_create, "sd_maps",
                           (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    if (mfd < 0) {
        free(out);
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    size_t written = 0;
    while (written < out_len) {
        ssize_t w = write(mfd, out + written, out_len - written);
        if (w > 0) {
            written += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            close(mfd);
            free(out);
            free(raw);
            (void)lseek(orig_fd, 0, SEEK_SET);
            return orig_fd;
        }
    }

    if (lseek(mfd, 0, SEEK_SET) != 0) {
        close(mfd);
        free(out);
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    static _Atomic int logged = 0;
    if (__atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
        fprintf(stderr, "SDCOMPAT=proc_maps_filtered|hidden=%s|dropped_lines=%zu\n",
                needle, dropped_lines);
    }

    close(orig_fd);
    free(out);
    free(raw);
    return mfd;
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
    fd = maybe_ashmem_fallback(target, flags, fd);
    fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, flags, fd);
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
    fd = maybe_ashmem_fallback(target, flags, fd);
    fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, flags, fd);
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
    if (dirfd == AT_FDCWD || (target && target[0] == '/')) {
        fd = maybe_ashmem_fallback(target, flags, fd);
    }
    fd = sd_maybe_filter_proc_maps_openat(dirfd, target, flags, fd);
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
    if (dirfd == AT_FDCWD || (target && target[0] == '/')) {
        fd = maybe_ashmem_fallback(target, flags, fd);
    }
    fd = sd_maybe_filter_proc_maps_openat(dirfd, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic___openat_2(int dirfd, const char *pathname, int flags) {
    return bionic_openat(dirfd, pathname, flags);
}

FILE *bionic_fopen(char *pathname, const char *mode) {
    char *target = pathname;
    bool free_path = apply_font_override(&target);
    int is_write = fopen_mode_implies_write(mode);
    if (!sd_path_sandbox_allowed_impl(target, is_write)) {
        if (free_path) free(target);
        errno = EACCES;
        return NULL;
    }
    FILE *f = NULL;
    if (!is_write && sd_host_has_droid_hybris() &&
        sd_classify_proc_maps_abs(target) != 0) {
        int oflags = O_RDONLY | ((mode && strchr(mode, 'e')) ? O_CLOEXEC : 0);
        int fd = open(target, oflags);
        if (fd >= 0) {
            fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, oflags, fd);
            f = fdopen(fd, mode ? mode : "r");
            if (!f) {
                int saved = errno;
                close(fd);
                errno = saved;
            }
        }
    } else {
        f = fopen(target, mode);
    }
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
    int may_affect = 1;
    if (!sd_path_sandbox_allowed_ex(pathname, 1, &may_affect)) {
        errno = EACCES;
        return -1;
    }
    int rc = unlink(pathname);
    if (rc == 0 && may_affect) sd_dir_cache_invalidate();
    return rc;
}

int bionic_unlinkat(int dirfd, const char *pathname, int flags) {
    int may_affect = 1;
    if (!sd_openat_check_ex(dirfd, pathname, 1, &may_affect)) {
        errno = EACCES;
        return -1;
    }
    int rc = unlinkat(dirfd, pathname, flags);
    if (rc == 0 && (may_affect || (flags & AT_REMOVEDIR))) sd_dir_cache_invalidate();
    return rc;
}

int bionic_rename(const char *oldpath, const char *newpath) {
    int old_may_affect = 1, new_may_affect = 1;
    if (!sd_path_sandbox_allowed_ex(oldpath, 1, &old_may_affect) ||
        !sd_path_sandbox_allowed_ex(newpath, 1, &new_may_affect)) {
        errno = EACCES;
        return -1;
    }
    int rc = rename(oldpath, newpath);
    if (rc == 0 && (old_may_affect || new_may_affect)) sd_dir_cache_invalidate();
    return rc;
}

int bionic_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    int old_may_affect = 1, new_may_affect = 1;
    if (!sd_openat_check_ex(olddirfd, oldpath, 1, &old_may_affect) ||
        !sd_openat_check_ex(newdirfd, newpath, 1, &new_may_affect)) {
        errno = EACCES;
        return -1;
    }
    int rc = renameat(olddirfd, oldpath, newdirfd, newpath);
    if (rc == 0 && (old_may_affect || new_may_affect)) sd_dir_cache_invalidate();
    return rc;
}

int bionic_symlink(const char *target, const char *linkpath) {
    if (!sd_path_sandbox_allowed_write(linkpath)) {
        errno = EACCES;
        return -1;
    }
    int rc = symlink(target, linkpath);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_symlinkat(const char *target, int newdirfd, const char *linkpath) {
    if (!sd_openat_check_mode(newdirfd, linkpath, 1)) {
        errno = EACCES;
        return -1;
    }
    int rc = symlinkat(target, newdirfd, linkpath);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_mkdir(const char *pathname, mode_t mode) {
    if (!sd_path_sandbox_allowed_write(pathname)) {
        errno = EACCES;
        return -1;
    }
    int rc = mkdir(pathname, mode);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_mkdirat(int dirfd, const char *pathname, mode_t mode) {
    if (!sd_openat_check_mode(dirfd, pathname, 1)) {
        errno = EACCES;
        return -1;
    }
    int rc = mkdirat(dirfd, pathname, mode);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_rmdir(const char *pathname) {
    if (!sd_path_sandbox_allowed_write(pathname)) {
        errno = EACCES;
        return -1;
    }
    int rc = rmdir(pathname);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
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
    if (!sd_path_sandbox_allowed(pathname)) {
        errno = EACCES;
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_stat");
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
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_lstat");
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
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(int, const char *, void *, int);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_fstatat");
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
