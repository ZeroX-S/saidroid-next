#ifndef SD_RUNTIME_SYSTEM_VIEW_H
#define SD_RUNTIME_SYSTEM_VIEW_H

#include <string.h>

/* The mount bootstrap and the no-namespace path view must choose the same
 * backing file. Entries in system/framework take precedence over this list.
 * Within java/dex/art, prefer the device JAR when both variants are shipped. */
static const struct {
    const char *name;
    const char *art_jar;
} sd_framework_jars[] = {
    {"framework.jar", "framework28-classes.jar"},
    {"ext.jar", "framework28-classes2.jar"},
    {"core-oj.jar", "core-oj.jar"},
    {"core-oj.jar", "core-oj-hostdex.jar"},
    {"core-libart.jar", "core-libart.jar"},
    {"core-libart.jar", "core-libart-hostdex.jar"},
    {"bouncycastle.jar", "bouncycastle-hostdex.jar"},
    {"okhttp.jar", "okhttp-hostdex.jar"},
    {"apache-xml.jar", "apache-xml-hostdex.jar"},
    {"core-junit.jar", "core-junit-hostdex.jar"},
};

static const char *const sd_private_commands[] = {"getprop", "pm", "touch"};

/* Only top-level vendor variants. Keep build.prop itself and nested config
 * files independent of the partition's device-specific property overlays. */
static inline int sd_is_vendor_prop_variant(const char *name, size_t len) {
    const size_t suffix = sizeof("build.prop") - 1;
    if (len <= suffix) return 0;
    char sep = name[len - suffix - 1];
    return (sep == '_' || sep == '.') && !memcmp(name + len - suffix, "build.prop", suffix) &&
           !memchr(name, '/', len);
}

static inline int sd_is_private_command(const char *name) {
    for (size_t i = 0; i < sizeof(sd_private_commands) / sizeof(sd_private_commands[0]); ++i)
        if (!strcmp(name, sd_private_commands[i])) return 1;
    return 0;
}

#endif
