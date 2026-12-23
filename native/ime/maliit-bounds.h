#ifndef SAILDROID_MALIIT_BOUNDS_H
#define SAILDROID_MALIIT_BOUNDS_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Hard bounds for cross-process Maliit IME D-Bus payloads (ime-maliit-v1). */
#define SD_IME_MAX_TEXT_BYTES        16384u
#define SD_IME_MAX_SURROUNDING_BYTES 16384u
#define SD_IME_MAX_LANG_BYTES        64u

/* Return the longest UTF-8 prefix length <= max_bytes that does not split a
 * multi-byte UTF-8 sequence. Safe for arbitrary byte strings. */
static inline size_t sd_ime_utf8_bound_len(const char *s, size_t max_bytes) {
    if (!s || max_bytes == 0) return 0;
    size_t len = strnlen(s, max_bytes + 1);
    if (len <= max_bytes) return len;
    len = max_bytes;
    /* Step back over UTF-8 continuation bytes (10xxxxxx). */
    while (len > 0 && ((unsigned char)s[len] & 0xC0u) == 0x80u) {
        len--;
    }
    if (len == 0) return 0;
    /* Verify the leading byte at s[len] wasn't truncated; s[0..len-1] ends at a
     * valid codepoint boundary whenever s[len] is a valid leading byte or ASCII. */
    return len;
}

static inline int sd_ime_should_accept_incoming(int focus_active, int pending_resets) {
    return (focus_active != 0 && pending_resets <= 0) ? 1 : 0;
}

static inline int sd_ime_should_expose_selection(int focus_active,
                                                 int pending_resets,
                                                 int hidden,
                                                 const char *surrounding,
                                                 int cursor,
                                                 int anchor) {
    if (!focus_active || pending_resets > 0 || hidden) return 0;
    if (!surrounding || cursor == anchor) return 0;
    return 1;
}

#endif /* SAILDROID_MALIIT_BOUNDS_H */
