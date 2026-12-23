#ifndef SAILDROID_SHARED_PROPS_H
#define SAILDROID_SHARED_PROPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SD_SHARED_PROPS_MAGIC 0x53445052u /* "SDPR" */
#define SD_SHARED_PROPS_VERSION 1u

#define SD_SHARED_PROPS_FLAG_HW_READY (1u << 0)
#define SD_SHARED_PROPS_FLAG_PRODUCT  (1u << 1)
#define SD_SHARED_PROPS_FLAG_TIMEZONE (1u << 2)

/* Read-only shared snapshot written by saildroid-host --session at
 * $XDG_RUNTIME_DIR/saildroid/host-props.bin (mode 0600) and mmap'd PROT_READ
 * by app processes to avoid repeated libhybris dlopen + filesystem probing.
 *
 * Concurrency protocol: seq-lock on `serial`.
 *   - Odd `serial` indicates an in-progress writer update.
 *   - Even non-zero `serial` indicates a consistent snapshot.
 *   - Readers load `serial` with __ATOMIC_ACQUIRE, copy payload, issue an
 *     __ATOMIC_ACQUIRE fence, then reload `serial` and verify it matches.
 */
struct sd_shared_props_v1 {
    uint32_t magic;
    uint32_t version;
    uint32_t serial;
    uint32_t flags;
    char hw_ready[16];
    char product_source[32];
    char manufacturer[92];
    char brand[92];
    char model[92];
    char name[92];
    char device[92];
    char timezone[92];
};

static inline const char *const *sd_hybris_library_candidates(void) {
    static const char *const kCandidates[] = {
        "/usr/lib64/libandroid-properties.so.1",
        "/usr/lib/libandroid-properties.so.1",
        "/usr/lib/aarch64-linux-gnu/libandroid-properties.so.1",
        "/usr/lib/arm-linux-gnueabihf/libandroid-properties.so.1",
        "/usr/lib/x86_64-linux-gnu/libandroid-properties.so.1",
        "/usr/lib64/libhybris-common.so.1",
        "/usr/lib/libhybris-common.so.1",
        "/usr/lib/aarch64-linux-gnu/libhybris-common.so.1",
        "/usr/lib/arm-linux-gnueabihf/libhybris-common.so.1",
        "/usr/lib/x86_64-linux-gnu/libhybris-common.so.1",
        NULL
    };
    return kCandidates;
}

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_SHARED_PROPS_H */
