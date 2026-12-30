#ifndef SD_RUNTIME_CHILD_POLICY_H
#define SD_RUNTIME_CHILD_POLICY_H

#include <string.h>
#include <sys/stat.h>

/* Keep guest commands independent of the launcher's login session. */
static const char *const sd_shell_startup_env[] = {
    "ENV", "BASH_ENV", "SSH_CONNECTION", "SSH_CLIENT", "SSH_TTY",
    "PROMPT_COMMAND", "CDPATH", "ENVIRONMENT", "SHELLOPTS", "BASHOPTS", NULL
};

static inline int sd_shell_startup_entry(const char *entry) {
    for (size_t i = 0; sd_shell_startup_env[i]; ++i) {
        size_t n = strlen(sd_shell_startup_env[i]);
        if (!strncmp(entry, sd_shell_startup_env[i], n) && entry[n] == '=') return 1;
    }
    return 0;
}

static inline int sd_is_system_plugin_scanner(const char *exe, const struct stat *st) {
    return st->st_uid == 0 && S_ISREG(st->st_mode) && !(st->st_mode & 022) &&
           (!strcmp(exe, "/usr/libexec/gstreamer-1.0/gst-plugin-scanner") ||
            !strcmp(exe, "/usr/lib64/gstreamer-1.0/gst-plugin-scanner") ||
            !strcmp(exe, "/usr/lib/gstreamer-1.0/gst-plugin-scanner"));
}

/* The launcher sees the public path. /proc/<tid>/exe can instead resolve
 * through a linked system tree or an APEX applet. Never match by basename. */
static inline int sd_is_android_host_binary(const char *exe) {
    if (!exe) return 0;
    if (!strncmp(exe, "/android/", 9)) exe += 8;
    return !strncmp(exe, "/system/bin/", 12) || !strncmp(exe, "/vendor/bin/", 12) ||
           (!strncmp(exe, "/apex/", 6) && strstr(exe + 6, "/bin/"));
}

static inline int sd_child_uses_host_libraries(int same_proc, int newer,
                                               const char *exe, const char *path) {
    (void)newer;
    if (same_proc || !path || !sd_is_android_host_binary(exe)) return 0;
    if (!strncmp(path, "/android/", 9)) path += 8;
    return !strncmp(path, "/system/lib64/", 14) || !strncmp(path, "/vendor/lib64/", 14) ||
           !strncmp(path, "/system_ext/lib64/", 18) || !strncmp(path, "/system/system_ext/lib64/", 25) ||
           !strncmp(path, "/apex/", 6) || !strncmp(path, "/linkerconfig/", 14);
}
#endif
