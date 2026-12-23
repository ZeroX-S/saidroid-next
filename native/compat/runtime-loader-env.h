#pragma once

#include <stdlib.h>
#include <string.h>

static inline int sd_seg_ends_with(const char *seg, size_t len, const char *suffix) {
    size_t xlen = strlen(suffix);
    return len >= xlen && memcmp(seg + len - xlen, suffix, xlen) == 0;
}

static inline int sd_should_strip_ld_segment(const char *seg, size_t len,
                                      const char *android_root, size_t root_len) {
    while (len > 1 && seg[len - 1] == '/') --len;
    if (len == 0) return 0;
    if (len == 13 && memcmp(seg, "/home/art/lib", 13) == 0) return 1;
    if (len == 21 && memcmp(seg, "/home/art/current/lib", 21) == 0) return 1;
    if (len == 30 && memcmp(seg, "/home/art/current/android-libs", 30) == 0) return 1;
    if (root_len > 1 && len > root_len &&
        memcmp(seg, android_root, root_len) == 0 && seg[root_len] == '/') {
        const char *sub = seg + root_len;
        size_t sub_len = len - root_len;
        if ((sub_len == 4 && memcmp(sub, "/lib", 4) == 0) ||
            (sub_len == 13 && memcmp(sub, "/android-libs", 13) == 0)) {
            return 1;
        }
    }
    if (len > 15 && memcmp(seg, "/opt/saildroid/", 15) == 0) {
        if ((sd_seg_ends_with(seg, len, "/lib") ||
             sd_seg_ends_with(seg, len, "/android-libs")) &&
            !sd_seg_ends_with(seg, len, "/rs/lib") &&
            !sd_seg_ends_with(seg, len, "/compiler/lib")) {
            return 1;
        }
    }
    return 0;
}

/* Keep unrelated host search directories, including when an older launcher
 * supplied both the stable alias and the resolved component path. No empty
 * entry: the loader would interpret it as the process working directory. */
static inline void sd_clear_loader_environment(const char *root) {
    unsetenv("LD_PRELOAD");
    const char *path = getenv("LD_LIBRARY_PATH");
    if (!path) return;
    size_t n = strlen(root);
    while (n > 1 && root[n-1] == '/') --n;
    char *kept = (char *)malloc(strlen(path) + 1);
    size_t used = 0;
    for (const char *p = path; kept && *p; ) {
        size_t len = strcspn(p, ":;");
        if (len && !sd_should_strip_ld_segment(p, len, root, n)) {
            if (used) kept[used++] = ':';
            memcpy(kept + used, p, len);
            used += len;
        }
        p += len;
        if (*p) ++p;
    }
    if (used) kept[used] = 0;
    if (!used || setenv("LD_LIBRARY_PATH", kept, 1)) unsetenv("LD_LIBRARY_PATH");
    free(kept);
}
