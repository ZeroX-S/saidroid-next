#ifndef SAILDROID_FRAME_GRANT_H
#define SAILDROID_FRAME_GRANT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Strict host-clock frame grant state machine (W4a):
 *
 *   IDLE -----(requestFrame, visible fg)-----> ARMED
 *    ^                                           |
 *    |                                     (wl_callback /
 *    |                                    controlled watchdog)
 *    |                                           v
 *    +-----(grant dispatched, no new req)---- GRANTED
 *
 *   any state --(bg / screen-off / cover)---> QUIESCED --(resume)--> IDLE
 *
 * Guarantees:
 * - True 0 Hz Wayland frame requests and infinite poll(-1) sleep when IDLE.
 * - Zero periodic synthetic timers when QUIESCED (background/screen-off/Cover);
 *   at most one bounded drain tick on initial background transition (never when
 *   screen is off or static Cover is attached).
 * - Controlled foreground watchdog only while ARMED in active foreground.
 */
typedef enum sd_frame_grant_state {
    SD_FG_IDLE = 0,
    SD_FG_ARMED = 1,
    SD_FG_GRANTED = 2,
    SD_FG_QUIESCED = 3,
} sd_frame_grant_state_t;

enum {
    SD_FG_QUIESCE_BACKGROUND = 1u << 0,
    SD_FG_QUIESCE_SCREEN_OFF = 1u << 1,
    SD_FG_QUIESCE_COVER      = 1u << 2,
};

struct sd_frame_grant {
    sd_frame_grant_state_t state;
    uint32_t quiesce_mask;
    int pending_request;
    int cb_armed;
    int quiesce_drain_budget;
    int64_t armed_ns;
    int64_t startup_next_ns;

    /* Monotonic telemetry counters */
    uint64_t requests;
    uint64_t host_arms;
    uint64_t host_grants;
    uint64_t startup_grants;
    uint64_t watchdog_fires;
    uint64_t quiesce_entries;
    uint64_t quiesce_exits;
    uint64_t quiesce_drains;
};

struct sd_frame_grant_decision {
    int arm_cb;          /* Caller must call wl_surface_frame() */
    int cancel_cb;       /* Caller must wl_callback_destroy() */
    int grant_synthetic; /* Caller must dispatch one synthetic onFrame() */
    int is_watchdog;     /* grant_synthetic came from foreground watchdog */
    const char *source;  /* Diagnostic label ("startup", "wayland-timeout", "quiesce-drain") */
};

void sd_fg_init(struct sd_frame_grant *fg);
const char *sd_fg_state_name(sd_frame_grant_state_t state);
int64_t sd_fg_watchdog_ns(int32_t refresh_mhz);

/* Record a Java/native Choreographer frame request.
 * Returns 1 if this is a newly queued request (caller should wake host loop). */
int sd_fg_request(struct sd_frame_grant *fg);

/* Update quiesce reasons (bitmask of SD_FG_QUIESCE_*).
 * Returns 1 if host loop should be woken (e.g. quiesce entered while armed,
 * or resumed from quiesce with a pending request). */
int sd_fg_set_quiesce(struct sd_frame_grant *fg, uint32_t quiesce_mask);

/* Compute the publish-time frame action under host lock. */
void sd_fg_decide(struct sd_frame_grant *fg,
                  int64_t now_ns,
                  int unmapped_hw_startup,
                  int32_t refresh_mhz,
                  struct sd_frame_grant_decision *out);

/* Notify state machine that Lipstick delivered the armed wl_callback.
 * Returns 1 if the grant should be dispatched to Java, 0 if suppressed (quiesced). */
int sd_fg_on_host_callback(struct sd_frame_grant *fg);

/* Notify state machine that an onFrame() grant finished dispatching.
 * Transitions GRANTED -> IDLE so idle windows stay at 0 Hz unless re-requested. */
void sd_fg_on_grant_dispatched(struct sd_frame_grant *fg);

/* Clear any armed callback state during teardown/reset. */
void sd_fg_reset_callback(struct sd_frame_grant *fg);

/* Compute next poll() timeout in ms, or -1 for infinite zero-wakeup sleep. */
int sd_fg_next_timeout_ms(const struct sd_frame_grant *fg,
                          int64_t now_ns,
                          int unmapped_hw_startup,
                          int32_t refresh_mhz);

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_FRAME_GRANT_H */
