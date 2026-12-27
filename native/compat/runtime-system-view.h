#ifndef SD_RUNTIME_SYSTEM_VIEW_H
#define SD_RUNTIME_SYSTEM_VIEW_H

#include <stdio.h>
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
    {"telephony-common.jar", "framework28-classes3.jar"},
    {"voip-common.jar", "framework28-classes4.jar"},
    {"ims-common.jar", "framework28-classes5.jar"},
    {"core-oj.jar", "core-oj.jar"},
    {"core-oj.jar", "core-oj-hostdex.jar"},
    {"core-libart.jar", "core-libart.jar"},
    {"core-libart.jar", "core-libart-hostdex.jar"},
    {"conscrypt.jar", "wolfssljni-hostdex.jar"},
    {"bouncycastle.jar", "bouncycastle-hostdex.jar"},
    {"okhttp.jar", "okhttp-hostdex.jar"},
    {"apache-xml.jar", "apache-xml-hostdex.jar"},
    {"org.apache.http.legacy.boot.jar", "apachehttp-hostdex.jar"},
    {"core-junit.jar", "core-junit-hostdex.jar"},
    {"android.test.base.jar", "junit-runner-hostdex.jar"},
};

static const struct {
    const char *internal_stem;
    const char *aosp_stem;
} sd_boot_image_stems[] = {
    {"boot-framework28-classes", "boot-framework"},
    {"boot-framework28-classes2", "boot-ext"},
    {"boot-framework28-classes3", "boot-telephony-common"},
    {"boot-framework28-classes4", "boot-voip-common"},
    {"boot-framework28-classes5", "boot-ims-common"},
    {"boot-apache-xml-hostdex", "boot-apache-xml"},
    {"boot-apachehttp-hostdex", "boot-org.apache.http.legacy.boot"},
    {"boot-bouncycastle-hostdex", "boot-bouncycastle"},
    {"boot-core-junit-hostdex", "boot-core-junit"},
    {"boot-junit-runner-hostdex", "boot-android.test.base"},
    {"boot-okhttp-hostdex", "boot-okhttp"},
    {"boot-wolfssljni-hostdex", "boot-conscrypt"},
};

static inline const char *sd_translate_art_jar_name(const char *name, size_t len) {
    if (!name || len == 0) return NULL;
    for (size_t i = 0; i < sizeof(sd_framework_jars) / sizeof(sd_framework_jars[0]); ++i) {
        const char *src = sd_framework_jars[i].art_jar;
        if (strlen(src) == len && !memcmp(name, src, len))
            return sd_framework_jars[i].name;
    }
    return NULL;
}

static inline const char *sd_translate_boot_filename(const char *name, size_t len,
                                                     int to_aosp, char *out, size_t cap) {
    if (!name || !out || cap == 0) return NULL;
    static const char *const kExts[] = {".art", ".oat", ".vdex"};
    const char *ext = NULL;
    size_t stem_len = 0;
    for (size_t e = 0; e < sizeof(kExts) / sizeof(kExts[0]); ++e) {
        size_t elen = strlen(kExts[e]);
        if (len > elen && !memcmp(name + len - elen, kExts[e], elen)) {
            ext = kExts[e];
            stem_len = len - elen;
            break;
        }
    }
    if (!ext) return NULL;
    for (size_t i = 0; i < sizeof(sd_boot_image_stems) / sizeof(sd_boot_image_stems[0]); ++i) {
        const char *from = to_aosp ? sd_boot_image_stems[i].internal_stem
                                   : sd_boot_image_stems[i].aosp_stem;
        const char *to = to_aosp ? sd_boot_image_stems[i].aosp_stem
                                 : sd_boot_image_stems[i].internal_stem;
        if (strlen(from) == stem_len && !memcmp(name, from, stem_len)) {
            int n = snprintf(out, cap, "%s%s", to, ext);
            return (n > 0 && (size_t)n < cap) ? out : NULL;
        }
    }
    return NULL;
}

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
