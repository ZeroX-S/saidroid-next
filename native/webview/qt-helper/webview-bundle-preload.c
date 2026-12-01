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

typedef void *(*g_subprocess_launcher_spawnv_fn)(void *, const char *const *, void **);

void *g_subprocess_launcher_spawnv(void *launcher, const char *const *argv, void **error) {
    static g_subprocess_launcher_spawnv_fn real_fn = NULL;
    if (!real_fn) {
        real_fn = (g_subprocess_launcher_spawnv_fn)dlsym(RTLD_NEXT, "g_subprocess_launcher_spawnv");
        if (!real_fn) {
            void *gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
            if (!gio)
                gio = dlopen("libgio-2.0.so.0", RTLD_LAZY);
            if (gio) {
                real_fn = (g_subprocess_launcher_spawnv_fn)dlsym(gio, "g_subprocess_launcher_spawnv");
                dlclose(gio);
            }
        }
    }
    if (!real_fn)
        return NULL;

    char rewritten[PATH_MAX];
    if (argv && argv[0] && rewrite_wpe_exec_path(argv[0], rewritten, sizeof(rewritten))) {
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

int execv(const char *path, char *const argv[]) {
    static int (*real_execv)(const char *, char *const *) = NULL;
    if (!real_execv)
        real_execv = dlsym(RTLD_NEXT, "execv");
    char rewritten[PATH_MAX];
    if (rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten))) {
        return real_execv(rewritten, argv);
    }
    return real_execv(path, argv);
}

int execve(const char *path, char *const argv[], char *const envp[]) {
    static int (*real_execve)(const char *, char *const *, char *const *) = NULL;
    if (!real_execve)
        real_execve = dlsym(RTLD_NEXT, "execve");
    char rewritten[PATH_MAX];
    if (rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten))) {
        return real_execve(rewritten, argv, envp);
    }
    return real_execve(path, argv, envp);
}

int execvp(const char *file, char *const argv[]) {
    static int (*real_execvp)(const char *, char *const *) = NULL;
    if (!real_execvp)
        real_execvp = dlsym(RTLD_NEXT, "execvp");
    char rewritten[PATH_MAX];
    if (rewrite_wpe_exec_path(file, rewritten, sizeof(rewritten))) {
        return real_execvp(rewritten, argv);
    }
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
    if (rewrite_wpe_exec_path(path, rewritten, sizeof(rewritten))) {
        return real_spawn(pid, rewritten, file_actions, attrp, argv, envp);
    }
    return real_spawn(pid, path, file_actions, attrp, argv, envp);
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
    if (rewrite_wpe_exec_path(file, rewritten, sizeof(rewritten))) {
        return real_spawnp(pid, rewritten, file_actions, attrp, argv, envp);
    }
    return real_spawnp(pid, file, file_actions, attrp, argv, envp);
}
