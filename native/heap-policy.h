#ifndef SAILDROID_HEAP_POLICY_H
#define SAILDROID_HEAP_POLICY_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Shared by the VM launcher, bridge and standalone property reader. All sizes
 * are MiB. ART 9 must fit contiguous spaces below 4 GiB even on large hosts. */
typedef struct {
    int initial_mb, min_free_mb, max_free_mb, max_mb, growth_limit_mb;
    double target_utilization;
    int low_ram;
    const char *source;
} SdHeapSettings;

static inline SdHeapSettings sd_default_heap(void) {
    const SdHeapSettings settings = {96, 12, 64, 512, 512, 0.75, 0, "default"};
    return settings;
}

static inline int64_t sd_swap_credit_mb(int64_t ram, int64_t swap) {
    return (swap < ram ? swap : ram) / 2;
}

static inline int sd_heap_env(const char *key, int min, int max, int fallback) {
    const char *s = getenv(key);
    if (!s || !*s) return fallback;
    char *end;
    long value = strtol(s, &end, 10);
    return !*end && value >= min && value <= max ? (int)value : fallback;
}

static inline int sd_heap_clamp(int n, int min, int max) {
    return n < min ? min : n > max ? max : n;
}

static inline int sd_heap_growth_mb(int max_mb) {
    if (max_mb <= 512) return max_mb;
    int growth = max_mb * 3 / 4;
    return growth > 512 ? growth : 512;
}

static inline SdHeapSettings sd_heap_policy(SdHeapSettings base, int64_t ram,
                                             int64_t swap, int dynamic) {
    const char *mode = getenv("SAILDROID_HEAP_POLICY");
    if (dynamic && ram > 0 && (!mode || strcmp(mode, "static"))) {
        static const SdHeapSettings tiers[] = {
            {32, 4, 16, 256, 0, 0.80, 0, "dynamic-meminfo"},
            {48, 6, 24, 384, 0, 0.78, 0, "dynamic-meminfo"},
            {64, 8, 32, 512, 0, 0.75, 0, "dynamic-meminfo"},
            {96, 12, 48, 512, 0, 0.75, 0, "dynamic-meminfo"},
        };
        int64_t eff = ram + sd_swap_credit_mb(ram, swap);
        base = tiers[eff < 2500 ? 0 : eff < 3400 ? 1 : eff < 5200 ? 2 : 3];
        base.low_ram = eff <= 2200;
        if (swap < 256) {
            base.max_free_mb = base.max_free_mb * 3 / 4;
            base.target_utilization += 0.03;
        }
    }
    int max_mb = sd_heap_env("SAILDROID_HEAP_MAX_MB", 128, 2048, 0);
    if (max_mb) {
        base.max_mb = max_mb;
        base.source = "env-override";
    }
    base.initial_mb = sd_heap_env("SAILDROID_HEAP_INITIAL_MB", 8, 256, base.initial_mb);
    base.max_mb = sd_heap_clamp(base.max_mb, 128, 2048);
    base.initial_mb = sd_heap_clamp(base.initial_mb, 2, base.max_mb < 256 ? base.max_mb : 256);
    base.min_free_mb = sd_heap_clamp(base.min_free_mb, 1, 64);
    base.max_free_mb = sd_heap_clamp(base.max_free_mb, base.min_free_mb, 128);
    if (base.target_utilization < 0.10) base.target_utilization = 0.10;
    if (base.target_utilization > 0.95) base.target_utilization = 0.95;
    base.growth_limit_mb = sd_heap_growth_mb(base.max_mb);
    return base;
}
#endif
