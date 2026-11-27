#ifndef SDGPU_GRAVEYARD_H
#define SDGPU_GRAVEYARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SD_GPU_R0_TIMEOUT_NS        (1000LL * 1000000LL)
#define SD_GPU_R2_INVISIBLE_NS      (500LL * 1000000LL)
#define SD_GPU_R2_HARD_CAP_NS       (2000LL * 1000000LL)
#define SD_GPU_TEARDOWN_INVISIBLE_NS (300LL * 1000000LL)
#define SD_GPU_R2_FENCE_FRAMES      3

typedef unsigned (*sd_egl_destroy_fn)(void *display, void *surface);

enum sd_gpu_gen_state {
    SD_GPU_GEN_LIVE = 0,
    SD_GPU_GEN_R0_KEEP,
    SD_GPU_GEN_R1_DETACH,
    SD_GPU_GEN_R2_FENCE,
    SD_GPU_GEN_REAPED
};

struct sd_gpu_gen {
    int id;
    uint64_t gen;
    void *surface;        /* struct wl_surface * */
    void *subsurface;     /* struct wl_subsurface * */
    void *egl_window;     /* struct wl_egl_window * */
    void *egl_display;    /* EGLDisplay */
    void *egl_surface;    /* EGLSurface */
    sd_egl_destroy_fn destroy_egl;
    uint64_t frames_presented;
    int bound_egl;
    int is_parent;
    unsigned stack_order;
    int z;
    int x, y, width, height, visible, pending;
    /* Graveyard state machine fields */
    enum sd_gpu_gen_state state;
    int fence_frames;
    int sync_done;
    int64_t release_ns;
    int64_t state_enter_ns;
    int64_t sync_done_ns;
    int64_t deadline_ns;
    const char *reap_reason;
    struct sd_gpu_gen *layer_next;
    struct sd_gpu_gen *grave_next;
};

struct sd_gpu_graveyard_ops {
    int64_t (*clock_ns)(void *ctx);
    int (*has_unpresented_successor)(void *ctx, struct sd_gpu_gen *g);
    int (*is_layer_retired)(void *ctx, struct sd_gpu_gen *g);
    int (*is_window_invisible)(void *ctx);
    void (*detach_surface)(void *ctx, struct sd_gpu_gen *g);
    void (*request_parent_frame)(void *ctx);
    void (*request_display_sync)(void *ctx);
    void (*destroy_egl_surface)(void *ctx, struct sd_gpu_gen *g);
    void (*destroy_egl_window)(void *ctx, struct sd_gpu_gen *g);
    void (*destroy_subsurface)(void *ctx, struct sd_gpu_gen *g);
    void (*destroy_surface)(void *ctx, struct sd_gpu_gen *g);
    void (*on_reaped)(void *ctx, struct sd_gpu_gen *g, int fence_frames, int64_t wait_ms, const char *reason);
};

struct sd_gpu_graveyard {
    struct sd_gpu_gen *head;
    struct sd_gpu_graveyard_ops ops;
    void *ctx;
    int frame_callback_armed;
    int sync_callback_armed;
    uint64_t reaped_count;
};

void sd_gpu_graveyard_init(struct sd_gpu_graveyard *gy, const struct sd_gpu_graveyard_ops *ops, void *ctx);
void sd_gpu_graveyard_enqueue(struct sd_gpu_graveyard *gy, struct sd_gpu_gen *g);
void sd_gpu_graveyard_on_parent_frame(struct sd_gpu_graveyard *gy);
void sd_gpu_graveyard_on_sync_done(struct sd_gpu_graveyard *gy);
int sd_gpu_graveyard_has_pending(const struct sd_gpu_graveyard *gy);
int sd_gpu_graveyard_step(struct sd_gpu_graveyard *gy, int teardown_mode);
void sd_gpu_graveyard_force_reap_all(struct sd_gpu_graveyard *gy, const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* SDGPU_GRAVEYARD_H */
