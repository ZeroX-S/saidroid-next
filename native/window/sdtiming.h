#ifndef SAILDROID_SDTIMING_H
#define SAILDROID_SDTIMING_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Seven end-to-end frame pipeline stages recorded on CLOCK_MONOTONIC. */
typedef enum sd_timing_stage {
    SD_TIMING_T0_INPUT_RECV  = 0, /* Wayland touch/key event arrives in sdwindow.c */
    SD_TIMING_T1_VSYNC_GRANT = 1, /* Host wl_surface_frame callback grants VSync */
    SD_TIMING_T2_UI_DISPATCH = 2, /* UI thread Choreographer.dispatchVsync begins */
    SD_TIMING_T3_DRAW_END    = 3, /* UI thread Choreographer traversal completes */
    SD_TIMING_T4_SWAP_BEGIN  = 4, /* eglSwapBuffers enters */
    SD_TIMING_T5_SWAP_END    = 5, /* eglSwapBuffers returns / GPU frame presented */
    SD_TIMING_T6_WL_COMMIT   = 6, /* wl_surface_commit finishes */
    SD_TIMING_STAGE_COUNT    = 7
} sd_timing_stage_t;

enum {
    SD_TIMING_FLAG_SYNTHETIC = 1u << 0,
    SD_TIMING_FLAG_GPU       = 1u << 1,
    SD_TIMING_FLAG_SOFTWARE  = 1u << 2
};

typedef struct sd_timing_stats {
    uint64_t recorded;
    uint64_t written;
    uint64_t dropped;
    int enabled;
    int ring_allocated;
} sd_timing_stats_t;

/* Fast inline-friendly check: single relaxed atomic load when initialized. */
int sd_timing_is_enabled(void);

/* Configure runtime identity and optional explicit JSONL output path. */
void sd_timing_configure(const char *package_name, const char *output_path);

/* Enable (1) or disable (0) lock-free sampling. Disabling flushes pending slots. */
int sd_timing_set_enabled(int enabled);

/* Request an immediate synchronous flush of buffered events to disk. */
int sd_timing_dump(void);

/* Shutdown flusher thread cleanly (flushes pending samples, frees ring). */
void sd_timing_shutdown(void);

/* Monotonic frame id helpers linking T1..T6 across threads. */
uint64_t sd_timing_next_frame_id(void);
uint64_t sd_timing_current_frame_id(void);

/* Record a timing event. Wait/lock-free, zero heap allocation, never blocks.
 * If timestamp_ns <= 0, reads CLOCK_MONOTONIC internally.
 * Returns 1 if enqueued, 0 if disabled or dropped due to full ring. */
int sd_timing_record(sd_timing_stage_t stage, int64_t timestamp_ns,
                     uint64_t frame_id, uint32_t flags,
                     int64_t aux0, int64_t aux1);

/* Snapshot counters and resolved output path (for tests/CLI diagnostics). */
void sd_timing_get_stats(sd_timing_stats_t *out);
const char *sd_timing_output_path(void);
const char *sd_timing_stage_name(sd_timing_stage_t stage);

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_SDTIMING_H */
