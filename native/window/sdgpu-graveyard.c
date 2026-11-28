#include "sdgpu-graveyard.h"
#include <stdlib.h>
#include <string.h>

static int fold_timeout_ms(int current_ms, int64_t remaining_ns) {
    int ms = remaining_ns <= 0 ? 0 : (int)((remaining_ns + 999999LL) / 1000000LL);
    if (current_ms < 0 || ms < current_ms) return ms;
    return current_ms;
}

void sd_gpu_graveyard_init(struct sd_gpu_graveyard *gy, const struct sd_gpu_graveyard_ops *ops, void *ctx) {
    memset(gy, 0, sizeof(*gy));
    if (ops) gy->ops = *ops;
    gy->ctx = ctx;
}

void sd_gpu_graveyard_enqueue(struct sd_gpu_graveyard *gy, struct sd_gpu_gen *g) {
    if (!gy || !g) return;
    for (struct sd_gpu_gen *it = gy->head; it; it = it->grave_next) {
        if (it == g) return;
    }
    int64_t now = gy->ops.clock_ns ? gy->ops.clock_ns(gy->ctx) : 0;
    g->state = SD_GPU_GEN_R0_KEEP;
    g->fence_frames = 0;
    g->sync_done = 0;
    g->sync_done_ns = 0;
    g->release_ns = now;
    g->state_enter_ns = now;
    g->deadline_ns = now + SD_GPU_R0_TIMEOUT_NS;
    g->reap_reason = NULL;
    g->grave_next = gy->head;
    gy->head = g;
}

void sd_gpu_graveyard_on_parent_frame(struct sd_gpu_graveyard *gy) {
    if (!gy) return;
    gy->frame_callback_armed = 0;
    for (struct sd_gpu_gen *g = gy->head; g; g = g->grave_next) {
        if (g->state == SD_GPU_GEN_R2_FENCE) {
            g->fence_frames++;
        }
    }
}

void sd_gpu_graveyard_on_sync_done(struct sd_gpu_graveyard *gy) {
    if (!gy) return;
    gy->sync_callback_armed = 0;
    int64_t now = gy->ops.clock_ns ? gy->ops.clock_ns(gy->ctx) : 0;
    for (struct sd_gpu_gen *g = gy->head; g; g = g->grave_next) {
        if (g->state == SD_GPU_GEN_R2_FENCE && !g->sync_done) {
            g->sync_done = 1;
            g->sync_done_ns = now;
        }
    }
}

int sd_gpu_graveyard_has_pending(const struct sd_gpu_graveyard *gy) {
    return gy && gy->head != NULL;
}

static void reap_generation(struct sd_gpu_graveyard *gy, struct sd_gpu_gen *g, int64_t now, const char *reason) {
    /* Strict R3 destruction order:
     * 1. real eglDestroySurface (destroys libhybris wl_buffers)
     * 2. wl_egl_window_destroy
     * 3. wl_subsurface_destroy
     * 4. wl_surface_destroy (never destroy the persistent parent surface here)
     */
    if (g->egl_surface && gy->ops.destroy_egl_surface) {
        gy->ops.destroy_egl_surface(gy->ctx, g);
    }
    g->egl_surface = NULL;

    if (g->egl_window && gy->ops.destroy_egl_window) {
        gy->ops.destroy_egl_window(gy->ctx, g);
    }
    g->egl_window = NULL;

    if (g->subsurface && gy->ops.destroy_subsurface) {
        gy->ops.destroy_subsurface(gy->ctx, g);
    }
    g->subsurface = NULL;

    if (g->surface && !g->is_parent && gy->ops.destroy_surface) {
        gy->ops.destroy_surface(gy->ctx, g);
    }
    if (!g->is_parent) {
        g->surface = NULL;
    }

    g->state = SD_GPU_GEN_REAPED;
    g->reap_reason = reason;
    gy->reaped_count++;

    int64_t wait_ms = now >= g->release_ns ? (now - g->release_ns) / 1000000LL : 0;
    if (gy->ops.on_reaped) {
        gy->ops.on_reaped(gy->ctx, g, g->fence_frames, wait_ms, reason);
    }
}

int sd_gpu_graveyard_step(struct sd_gpu_graveyard *gy, int teardown_mode) {
    if (!gy || !gy->head) return -1;
    int64_t now = gy->ops.clock_ns ? gy->ops.clock_ns(gy->ctx) : 0;
    int invisible = gy->ops.is_window_invisible ? gy->ops.is_window_invisible(gy->ctx) : 0;
    int need_frame = 0;
    int need_sync = 0;
    int next_timeout_ms = -1;

    struct sd_gpu_gen *ready_head = NULL;
    struct sd_gpu_gen **pp = &gy->head;
    while (*pp) {
        struct sd_gpu_gen *g = *pp;

        if (g->state == SD_GPU_GEN_R0_KEEP) {
            int retired = gy->ops.is_layer_retired ? gy->ops.is_layer_retired(gy->ctx, g) : 0;
            int wait_successor = (!teardown_mode && !retired && !g->is_parent &&
                                  gy->ops.has_unpresented_successor)
                                     ? gy->ops.has_unpresented_successor(gy->ctx, g)
                                     : 0;
            if (teardown_mode || retired || !wait_successor || now >= g->deadline_ns) {
                g->state = SD_GPU_GEN_R1_DETACH;
                g->state_enter_ns = now;
            } else {
                next_timeout_ms = fold_timeout_ms(next_timeout_ms, g->deadline_ns - now);
            }
        }

        if (g->state == SD_GPU_GEN_R1_DETACH) {
            if (gy->ops.detach_surface) {
                gy->ops.detach_surface(gy->ctx, g);
            }
            g->state = SD_GPU_GEN_R2_FENCE;
            g->fence_frames = 0;
            g->sync_done = 0;
            g->sync_done_ns = 0;
            g->state_enter_ns = now;
            g->deadline_ns = now + ((teardown_mode && invisible) ? SD_GPU_TEARDOWN_INVISIBLE_NS : SD_GPU_R2_HARD_CAP_NS);
        }

        if (g->state == SD_GPU_GEN_R2_FENCE) {
            const char *reason = NULL;
            if (g->fence_frames >= SD_GPU_R2_FENCE_FRAMES) {
                reason = "frame-fence";
            } else if (invisible) {
                if (teardown_mode) {
                    int64_t td_deadline = g->state_enter_ns + SD_GPU_TEARDOWN_INVISIBLE_NS;
                    if (now >= td_deadline) {
                        reason = "teardown-invisible";
                    } else {
                        need_sync = 1;
                        next_timeout_ms = fold_timeout_ms(next_timeout_ms, td_deadline - now);
                    }
                } else if (g->sync_done) {
                    int64_t inv_deadline = g->sync_done_ns + SD_GPU_R2_INVISIBLE_NS;
                    if (now >= inv_deadline) {
                        reason = "invisible-sync";
                    } else {
                        next_timeout_ms = fold_timeout_ms(next_timeout_ms, inv_deadline - now);
                    }
                } else {
                    need_sync = 1;
                    next_timeout_ms = fold_timeout_ms(next_timeout_ms, g->deadline_ns - now);
                }
            }

            if (!reason && now >= g->deadline_ns) {
                reason = teardown_mode ? "teardown-timeout" : "hard-cap";
            }

            if (reason) {
                g->reap_reason = reason;
                *pp = g->grave_next;
                g->grave_next = ready_head;
                ready_head = g;
                continue;
            }

            if (!invisible) {
                need_frame = 1;
                next_timeout_ms = fold_timeout_ms(next_timeout_ms, g->deadline_ns - now);
            }
        }

        pp = &g->grave_next;
    }

    if (need_frame && !gy->frame_callback_armed && gy->ops.request_parent_frame) {
        gy->frame_callback_armed = 1;
        gy->ops.request_parent_frame(gy->ctx);
    }
    if (need_sync && !gy->sync_callback_armed && gy->ops.request_display_sync) {
        gy->sync_callback_armed = 1;
        gy->ops.request_display_sync(gy->ctx);
    }

    while (ready_head) {
        struct sd_gpu_gen *g = ready_head;
        ready_head = g->grave_next;
        g->grave_next = NULL;
        reap_generation(gy, g, now, g->reap_reason ? g->reap_reason : "reaped");
    }

    if (!gy->head) {
        gy->frame_callback_armed = 0;
        gy->sync_callback_armed = 0;
        return -1;
    }

    return next_timeout_ms;
}

void sd_gpu_graveyard_force_reap_all(struct sd_gpu_graveyard *gy, const char *reason) {
    if (!gy) return;
    int64_t now = gy->ops.clock_ns ? gy->ops.clock_ns(gy->ctx) : 0;
    struct sd_gpu_gen *list = gy->head;
    gy->head = NULL;
    gy->frame_callback_armed = 0;
    gy->sync_callback_armed = 0;
    while (list) {
        struct sd_gpu_gen *g = list;
        list = g->grave_next;
        g->grave_next = NULL;
        reap_generation(gy, g, now, reason ? reason : "forced-teardown");
    }
}
