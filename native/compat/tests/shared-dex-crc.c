/* sd_shared_dex_crc32 must equal zlib's CRC-32 (the ZIP entry checksum) on the
 * AArch64 instruction path and on the portable table path. */
#include "../runtime-shared-dex.c"
#include <zlib.h>
int main(void) {
    static uint8_t buffer[1 << 20];
    for (size_t i = 0; i < sizeof(buffer); i++)
        buffer[i] = (uint8_t)((i * 2654435761u) >> 13);
    const size_t lengths[] = {0, 1, 7, 8, 9, 63, 4096, 65537, sizeof(buffer) - 3};
    int failures = 0;
    for (int pass = 0; pass < 2; pass++) {
        pthread_once(&crc_once, crc_initialize);
#if defined(__aarch64__)
        printf("SHARED_DEX_CRC=path|pass=%d|hardware=%d\n", pass, crc_hardware);
        if (pass == 1)
            crc_hardware = 0;
#endif
        for (size_t l = 0; l < sizeof(lengths) / sizeof(lengths[0]); l++)
            for (size_t offset = 0; offset < 3; offset++) {
                size_t n = lengths[l];
                uint32_t mine = sd_shared_dex_crc32(buffer + offset, n);
                uint32_t want = (uint32_t)crc32(0L, buffer + offset, (uInt)n);
                if (mine != want) {
                    printf("SHARED_DEX_CRC=mismatch|pass=%d|bytes=%zu|offset=%zu|got=%08x|want=%08x\n",
                           pass, n, offset, mine, want);
                    failures++;
                }
            }
    }
    printf("SHARED_DEX_CRC=%s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
