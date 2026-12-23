#include "sdframegrant.h"

#include <string.h>

static const int64_t SD_FG_MIN_WATCHDOG_NS = 48000000LL;   /* 48 ms floor */
static const int64_t SD_FG_MAX_WATCHDOG_NS = 120000000LL;  /* 120 ms ceiling */
static const int64_t SD_FG_STARTUP_PACE_NS = 16666667LL;   /* ~60 Hz pre-map startup */

void sd_fg_init(struct sd_frame_grant *fg) {
    if (!fg) return;
    memset(fg, 0, sizeof(*fg));
    fg->state = SD_FG_IDLE;
}

const char *sd_fg_state_name(sd_frame_grant_state_t state) {
    switch (state) {
        case SD_FG_IDLE:     return "IDLE";
        case SD_FG_ARMED:    return "ARMED";
        case SD_FG_GRANTED:  return "GRANTED";
        case SD_FG_QUIESCED: return "QUIESCED";
        default:             return "UNKNOWN";
    }
}

int64_t sd_fg_watchdog_ns(int32_t refresh_mhz) {
    if (refresh_mhz <= 0) return SD_FG_MIN_WATCHDOG_NS;
    /* 3 refresh periods (in ns): 3 * 1e12 / refresh_mhz */
    int64_t three_periods = (3000000000000LL + (int64_t)refresh_mhz - 1) / (int64_t)refresh_mhz;
    if (three_periods < SD_FG_MIN_WATCHDOG_NS) return SD_FG_MIN_WATCHDOG_NS;
    if (three_periods > SD_FG_MAX_WATCHDOG_NS) return SD_FG_MAX_WATCHDOG_NS;
    return three_periods;
}

int sd_fg_request(struct sd_frame_grant *fg) {
    if (!fg) return 0;
    fg->requests++;
    int newly_queued = !fg->pending_request;
    fg->pending_request = 1;
    /* Do not wake the host loop repeatedly while hard-quiesced (screen off or
     * static cover), unless a bounded drain or callback cancel is still pending. */
    if (fg->state == SD_FG_QUIESCED && !fg->cb_armed && fg->quiesce_drain_budget <= 0) {
        return 0;
    }
    return newly_queued;
}

int sd_fg_set_quiesce(struct sd_frame_grant *fg, uint32_t quiesce_mask) {
    if (!fg) return 0;
    uint32_t prev_mask = fg->quiesce_mask;
    fg->quiesce_mask = quiesce_mask;

    if (quiesce_mask != 0) {
        int hard_quiesce = (quiesce_mask & (SD_FG_QUIESCE_SCREEN_OFF | SD_FG_QUIESCE_COVER)) != 0;
        if (fg->state != SD_FG_QUIESCED) {
            fg->state = SD_FG_QUIESCED;
            fg->quiesce_entries++;
            /* Allow at most 1 bounded drain tick on soft background entry if
             * a frame was already in-flight or requested, so onPause/Cover
             * layout completes without hanging. Hard quiesce (screen off or
             * static cover) immediately drops to 0 Hz. */
            fg->quiesce_drain_budget = (!hard_quiesce && (fg->cb_armed || fg->pending_request)) ? 1 : 0;
            return (fg->cb_armed || fg->quiesce_drain_budget > 0) ? 1 : 0;
        }
        if (hard_quiesce && fg->quiesce_drain_budget > 0) {
            fg->quiesce_drain_budget = 0;
        }
        return (fg->cb_armed && prev_mask != quiesce_mask) ? 1 : 0;
    }

    if (fg->state == SD_FG_QUIESCED) {
        fg->state = fg->cb_armed ? SD_FG_ARMED : SD_FG_IDLE;
        fg->quiesce_drain_budget = 0;
        fg->quiesce_exits++;
        return fg->pending_request ? 1 : 0;
    }
    return 0;
}

void sd_fg_decide(struct sd_frame_grant *fg,
                  int64_t now_ns,
                  int unmapped_hw_startup,
                  int32_t refresh_mhz,
                  struct sd_frame_grant_decision *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!fg) return;

    if (fg->state == SD_FG_QUIESCED) {
        int cancelled = 0;
        if (fg->cb_armed) {
            out->cancel_cb = 1;
            fg->cb_armed = 0;
            fg->armed_ns = 0;
            cancelled = 1;
        }
        int hard_quiesce = (fg->quiesce_mask & (SD_FG_QUIESCE_SCREEN_OFF | SD_FG_QUIESCE_COVER)) != 0;
        if (!hard_quiesce && fg->quiesce_drain_budget > 0 && (cancelled || fg->pending_request)) {
            fg->quiesce_drain_budget--;
            fg->pending_request = 0;
            fg->quiesce_drains++;
            out->grant_synthetic = 1;
            out->source = "quiesce-drain";
        }
        return;
    }

    if (unmapped_hw_startup) {
        if (fg->pending_request && now_ns >= fg->startup_next_ns) {
            fg->pending_request = 0;
            fg->state = SD_FG_GRANTED;
            fg->startup_grants++;
            fg->startup_next_ns = now_ns + SD_FG_STARTUP_PACE_NS;
            out->grant_synthetic = 1;
            out->source = "startup";
        }
        return;
    }

    int64_t wd_ns = sd_fg_watchdog_ns(refresh_mhz);
    if (fg->cb_armed && fg->armed_ns > 0 && (now_ns - fg->armed_ns) >= wd_ns) {
        out->cancel_cb = 1;
        out->grant_synthetic = 1;
        out->is_watchdog = 1;
        out->source = "wayland-timeout";
        fg->cb_armed = 0;
        fg->armed_ns = 0;
        fg->pending_request = 0;
        fg->state = SD_FG_GRANTED;
        fg->watchdog_fires++;
        return;
    }

    if (fg->pending_request && !fg->cb_armed) {
        out->arm_cb = 1;
        fg->cb_armed = 1;
        fg->armed_ns = now_ns;
        fg->pending_request = 0;
        fg->state = SD_FG_ARMED;
        fg->host_arms++;
        return;
    }

    if (!fg->cb_armed && !fg->pending_request && fg->state != SD_FG_IDLE) {
        fg->state = SD_FG_IDLE;
    }
}

int sd_fg_on_host_callback(struct sd_frame_grant *fg) {
    if (!fg) return 0;
    fg->cb_armed = 0;
    fg->armed_ns = 0;
    fg->host_grants++;
    if (fg->state == SD_FG_QUIESCED) {
        return 0;
    }
    fg->state = SD_FG_GRANTED;
    return 1;
}

void sd_fg_on_grant_dispatched(struct sd_frame_grant *fg) {
    if (!fg) return;
    if (fg->state == SD_FG_GRANTED) {
        fg->state = SD_FG_IDLE;
    }
}

void sd_fg_reset_callback(struct sd_frame_grant *fg) {
    if (!fg) return;
    fg->cb_armed = 0;
    fg->armed_ns = 0;
    if (fg->state == SD_FG_ARMED) {
        fg->state = SD_FG_IDLE;
    }
}

int sd_fg_next_timeout_ms(const struct sd_frame_grant *fg,
                          int64_t now_ns,
                          int unmapped_hw_startup,
                          int32_t refresh_mhz) {
    if (!fg) return -1;
    if (fg->state == SD_FG_QUIESCED) {
        return -1;
    }
    int wait_ms = -1;
    if (unmapped_hw_startup && fg->pending_request) {
        int64_t left = fg->startup_next_ns - now_ns;
        int ms = left > 0 ? (int)((left + 999999LL) / 1000000LL) : 0;
        wait_ms = ms;
    }
    if (fg->cb_armed && fg->armed_ns > 0) {
        int64_t wd_ns = sd_fg_watchdog_ns(refresh_mhz);
        int64_t left = (fg->armed_ns + wd_ns) - now_ns;
        int ms = left > 0 ? (int)((left + 999999LL) / 1000000LL) : 0;
        if (wait_ms < 0 || ms < wait_ms) wait_ms = ms;
    }
    return wait_ms;
}
