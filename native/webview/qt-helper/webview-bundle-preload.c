#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Redirect hardcoded WPE WebKit helper executable paths under
 * /opt/wpe-sfos/libexec/wpe-webkit-2.0/ and /usr/libexec/wpe-webkit-2.0/ to
 * SailDroid's bundled private release directory (SD_WEBVIEW_EXEC_DIR) so the
 * SailDroid package is 100% self-contained with zero external WPE RPMs. */

static bool rewrite_wpe_exec_path(const char *path, char *out, size_t out_cap) {
    if (!path || path[0] != '/')
        return false;
    const char *exec_dir = getenv("SD_WEBVIEW_EXEC_DIR");
    if (!exec_dir || exec_dir[0] != '/')
        return false;

    static const char kOptPrefix[] = "/opt/wpe-sfos/libexec/wpe-webkit-2.0/";
    static const char kUsrPrefix[] = "/usr/libexec/wpe-webkit-2.0/";
    const char *suffix = NULL;
    if (!strncmp(path, kOptPrefix, sizeof(kOptPrefix) - 1)) {
        suffix = path + (sizeof(kOptPrefix) - 1);
    } else if (!strncmp(path, kUsrPrefix, sizeof(kUsrPrefix) - 1)) {
        suffix = path + (sizeof(kUsrPrefix) - 1);
    } else {
        return false;
    }
    if (!suffix[0] || strchr(suffix, '/') != NULL)
        return false;

    int n = snprintf(out, out_cap, "%s/%s", exec_dir, suffix);
    if (n <= 0 || (size_t)n >= out_cap)
        return false;
    return access(out, X_OK) == 0;
}

static bool is_wpe_exec_dir_path(const char *path) {
    if (!path || path[0] != '/')
        return false;
    const char *exec_dir = getenv("SD_WEBVIEW_EXEC_DIR");
    if (!exec_dir || exec_dir[0] != '/')
        return false;
    size_t len = strlen(exec_dir);
    return strncmp(path, exec_dir, len) == 0 && path[len] == '/';
}

typedef void *(*g_subprocess_launcher_spawnv_fn)(void *, const char *const *, void **);
typedef void (*g_subprocess_launcher_unsetenv_fn)(void *, const char *);

void *g_subprocess_launcher_spawnv(void *launcher, const char *const *argv, void **error) {
    static g_subprocess_launcher_spawnv_fn real_fn = NULL;
    static g_subprocess_launcher_unsetenv_fn unsetenv_fn = NULL;
    if (!real_fn) {
        real_fn = (g_subprocess_launcher_spawnv_fn)dlsym(RTLD_NEXT, "g_subprocess_launcher_spawnv");
        unsetenv_fn = (g_subprocess_launcher_unsetenv_fn)dlsym(RTLD_NEXT, "g_subprocess_launcher_unsetenv");
        if (!real_fn) {
            void *gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
            if (!gio)
                gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_NODELETE);
            if (gio) {
                /* Keep libgio resident so real_fn never dangles (P1-5). */
                real_fn = (g_subprocess_launcher_spawnv_fn)dlsym(gio, "g_subprocess_launcher_spawnv");
                if (!unsetenv_fn)
                    unsetenv_fn = (g_subprocess_launcher_unsetenv_fn)dlsym(gio, "g_subprocess_launcher_unsetenv");
            }
        }
    }
    if (!real_fn)
        return NULL;

    char rewritten[PATH_MAX];
    bool wpe_rewritten = argv && argv[0] && rewrite_wpe_exec_path(argv[0], rewritten, sizeof(rewritten));
    bool wpe_child = wpe_rewritten || (argv && argv[0] && is_wpe_exec_dir_path(argv[0]));
    /* WPEWebProcess talks to libWPEBackend-fdo's nested zwp_linux_dmabuf_v1
     * server (never Lipstick). Inheriting MESA_VK_WSI_DEBUG=sw forces Mesa Zink
     * to fall back to wl_shm buffers, which libqtwpe cannot export (NULL shm
     * callback -> SIGSEGV). Unset it for WPE child processes while keeping it
     * intact in sdwebviewd itself. */
    if (wpe_child && launcher && unsetenv_fn) {
        unsetenv_fn(launcher, "MESA_VK_WSI_DEBUG");
    }
    if (wpe_rewritten) {
        size_t argc = 0;
        while (argv[argc] != NULL)
            argc++;
        const char **copy = (const char **)calloc(argc + 1, sizeof(char *));
        if (copy) {
            copy[0] = rewritten;
            for (size_t i = 1; i < argc; i++)
                copy[i] = argv[i];
            copy[argc] = NULL;
            void *res = real_fn(launcher, (const char *const *)copy, error);
            free(copy);
            return res;
        }
    }
    return real_fn(launcher, argv, error);
}

static bool is_our_preload_token(const char *tok, size_t len) {
    static const char kName[] = "libsdwebview-preload.so";
    static const char kAltName[] = "webview-bundle-preload.so";
    if (len >= sizeof(kName) - 1 &&
        memcmp(tok + len - (sizeof(kName) - 1), kName, sizeof(kName) - 1) == 0) {
        return true;
    }
    if (len >= sizeof(kAltName) - 1 &&
        memcmp(tok + len - (sizeof(kAltName) - 1), kAltName, sizeof(kAltName) - 1) == 0) {
        return true;
    }
    return false;
}

/* Strip our preload shim from LD_PRELOAD when executing non-WPE child processes
 * so unrelated child binaries do not inherit WPE-specific wrappers (P1-5). */
static char *strip_preload_value(const char *val) {
    if (!val || !val[0])
        return NULL;
    char *out = (char *)malloc(strlen(val) + 1);
    if (!out)
        return NULL;
    size_t used = 0;
    const char *p = val;
    while (*p) {
        while (*p == ':' || *p == ' ')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != ':' && *p != ' ')
            p++;
        size_t len = (size_t)(p - start);
        if (len > 0 && !is_our_preload_token(start, len)) {
            if (used > 0)
                out[used++] = ':';
            memcpy(out + used, start, len);
            used += len;
        }
    }
    out[used] = '\0';
    return out;
}

static char **build_clean_envp(char *const envp[], bool strip_preload, bool strip_vk_wsi_debug, char **owned_entry) {
    *owned_entry = NULL;
    if (!envp)
        return NULL;
    size_t count = 0;
    int preload_idx = -1;
    bool has_vk_wsi_debug = false;
    while (envp[count] != NULL) {
        if (strip_preload && strncmp(envp[count], "LD_PRELOAD=", 11) == 0)
            preload_idx = (int)count;
        if (strip_vk_wsi_debug && strncmp(envp[count], "MESA_VK_WSI_DEBUG=", 18) == 0)
            has_vk_wsi_debug = true;
        count++;
    }
    char *stripped = NULL;
    bool preload_changed = false;
    if (preload_idx >= 0) {
        stripped = strip_preload_value(envp[preload_idx] + 11);
        if (stripped && strcmp(stripped, envp[preload_idx] + 11) != 0) {
            preload_changed = true;
        } else {
            free(stripped);
            stripped = NULL;
        }
    }
    if (!preload_changed && !has_vk_wsi_debug) {
        free(stripped);
        return NULL;
    }
    char **copy = (char **)calloc(count + 1, sizeof(char *));
    if (!copy) {
        free(stripped);
        return NULL;
    }
    size_t out_idx = 0;
    for (size_t i = 0; i < count; i++) {
        if (strip_vk_wsi_debug && strncmp(envp[i], "MESA_VK_WSI_DEBUG=", 18) == 0) {
            continue;
        }
        if (preload_changed && (int)i == preload_idx) {
            if (stripped[0] != '\0') {
                size_t len = 11 + strlen(stripped) + 1;
                char *entry = (char *)malloc(len);
                if (entry) {
                    snprintf(entry, len, "LD_PRELOAD=%s", stripped);
                    *owned_entry = entry;
                    copy[out_idx++] = entry;
                }
            }
        } else {
            copy[out_idx++] = envp[i];
        }
    }
    copy[out_idx] = NULL;
    free(stripped);
    return copy;
}

static void strip_ld_preload_in_current_env(void) {
    const char *cur = getenv("LD_PRELOAD");
    if (!cur || !cur[0])
        return;
    char *stripped = strip_preload_value(cur);
    if (!stripped)
        return;
    if (stripped[0] == '\0') {
        unsetenv("LD_PRELOAD");
    } else if (strcmp(stripped, cur) != 0) {
        setenv("LD_PRELOAD", stripped, 1);
    }
    free(stripped);
}

int execv(const char *path, char *const argv[]) {
    static int (*real_execv)(const char *, char *const *) = NULL;
    if (!real_execv)
        real_execv = dlsym(RTLD_NEXT, "execv");
    char rewritten[PATH_MAX];
    if (rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten))) {
        unsetenv("MESA_VK_WSI_DEBUG");
        return real_execv(rewritten, argv);
    }
    if (is_wpe_exec_dir_path(path)) {
        unsetenv("MESA_VK_WSI_DEBUG");
    }
    strip_ld_preload_in_current_env();
    return real_execv(path, argv);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    static int (*real_execve)(const char *, char *const *, char *const *) = NULL;
    if (!real_execve)
        real_execve = dlsym(RTLD_NEXT, "execve");
    char rewritten[PATH_MAX];
    bool wpe_rewritten = rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten));
    bool wpe_child = wpe_rewritten || is_wpe_exec_dir_path(path);
    char *owned_entry = NULL;
    char **clean_env = build_clean_envp(envp, !wpe_rewritten, wpe_child, &owned_entry);
    int rc = real_execve(wpe_rewritten ? rewritten : path, argv, clean_env ? clean_env : envp);
    free(clean_env);
    free(owned_entry);
    return rc;
}

int execvp(const char *file, char *const argv[]) {
    static int (*real_execvp)(const char *, char *const *) = NULL;
    if (!real_execvp)
        real_execvp = dlsym(RTLD_NEXT, "execvp");
    char rewritten[PATH_MAX];
    if (rewrite_wpe_exec_path(file, rewritten, sizeof(rewritten))) {
        unsetenv("MESA_VK_WSI_DEBUG");
        return real_execvp(rewritten, argv);
    }
    if (is_wpe_exec_dir_path(file)) {
        unsetenv("MESA_VK_WSI_DEBUG");
    }
    strip_ld_preload_in_current_env();
    return real_execvp(file, argv);
}

int posix_spawn(pid_t *pid, const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[], char *const envp[]) {
    static int (*real_spawn)(pid_t *, const char *,
                             const posix_spawn_file_actions_t *,
                             const posix_spawnattr_t *,
                             char *const *, char *const *) = NULL;
    if (!real_spawn)
        real_spawn = dlsym(RTLD_NEXT, "posix_spawn");
    char rewritten[PATH_MAX];
    bool wpe_rewritten = rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten));
    bool wpe_child = wpe_rewritten || is_wpe_exec_dir_path(path);
    char *owned_entry = NULL;
    char **clean_env = build_clean_envp(envp, !wpe_rewritten, wpe_child, &owned_entry);
    int rc = real_spawn(pid, wpe_rewritten ? rewritten : path, file_actions, attrp, argv, clean_env ? clean_env : envp);
    free(clean_env);
    free(owned_entry);
    return rc;
}

int posix_spawnp(pid_t *pid, const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[], char *const envp[]) {
    static int (*real_spawnp)(pid_t *, const char *,
                              const posix_spawn_file_actions_t *,
                              const posix_spawnattr_t *,
                              char *const *, char *const *) = NULL;
    if (!real_spawnp)
        real_spawnp = dlsym(RTLD_NEXT, "posix_spawnp");
    char rewritten[PATH_MAX];
    bool wpe_rewritten = rewrite_wpe_exec_path(file, rewritten, sizeof(rewritten));
    bool wpe_child = wpe_rewritten || is_wpe_exec_dir_path(file);
    char *owned_entry = NULL;
    char **clean_env = build_clean_envp(envp, !wpe_rewritten, wpe_child, &owned_entry);
    int rc = real_spawnp(pid, wpe_rewritten ? rewritten : file, file_actions, attrp, argv, clean_env ? clean_env : envp);
    free(clean_env);
    free(owned_entry);
    return rc;
}
