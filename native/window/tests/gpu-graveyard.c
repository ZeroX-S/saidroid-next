#include "../sdgpu-graveyard.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mock_env {
    int64_t now_ns;
    int successor_unpresented;
    int layer_retired;
    int invisible;
    int detach_calls;
    int frame_requests;
    int sync_requests;
    int reaped_count;
    int last_fence_frames;
    int64_t last_wait_ms;
    const char *last_reason;
    char events[64][64];
    int event_count;
};

static void record(struct mock_env *e, const char *ev) {
    assert(e->event_count < 64);
    snprintf(e->events[e->event_count++], sizeof(e->events[0]), "%s", ev);
}

static int64_t mock_clock(void *ctx) { return ((struct mock_env *)ctx)->now_ns; }
static int mock_unpresented(void *ctx, struct sd_gpu_gen *g) {
    (void)g;
    return ((struct mock_env *)ctx)->successor_unpresented;
}
static int mock_retired(void *ctx, struct sd_gpu_gen *g) {
    (void)g;
    return ((struct mock_env *)ctx)->layer_retired;
}
static int mock_invisible(void *ctx) { return ((struct mock_env *)ctx)->invisible; }

static void mock_detach(void *ctx, struct sd_gpu_gen *g) {
    struct mock_env *e = ctx;
    e->detach_calls++;
    char buf[64];
    snprintf(buf, sizeof(buf), "detach:%d:%llu", g->id, (unsigned long long)g->gen);
    record(e, buf);
}
static void mock_req_frame(void *ctx) { ((struct mock_env *)ctx)->frame_requests++; }
static void mock_req_sync(void *ctx) { ((struct mock_env *)ctx)->sync_requests++; }

static void mock_destroy_egl(void *ctx, struct sd_gpu_gen *g) {
    struct mock_env *e = ctx;
    assert(e->detach_calls >= 1);
    char buf[64];
    snprintf(buf, sizeof(buf), "egl:%d:%llu", g->id, (unsigned long long)g->gen);
    record(e, buf);
}
static void mock_destroy_win(void *ctx, struct sd_gpu_gen *g) {
    struct mock_env *e = ctx;
    char buf[64];
    snprintf(buf, sizeof(buf), "win:%d:%llu", g->id, (unsigned long long)g->gen);
    record(e, buf);
}
static void mock_destroy_sub(void *ctx, struct sd_gpu_gen *g) {
    struct mock_env *e = ctx;
    char buf[64];
    snprintf(buf, sizeof(buf), "sub:%d:%llu", g->id, (unsigned long long)g->gen);
    record(e, buf);
}
static void mock_destroy_surf(void *ctx, struct sd_gpu_gen *g) {
    struct mock_env *e = ctx;
    char buf[64];
    snprintf(buf, sizeof(buf), "surf:%d:%llu", g->id, (unsigned long long)g->gen);
    record(e, buf);
}
static void mock_on_reaped(void *ctx, struct sd_gpu_gen *g, int fence_frames, int64_t wait_ms, const char *reason) {
    struct mock_env *e = ctx;
    e->reaped_count++;
    e->last_fence_frames = fence_frames;
    e->last_wait_ms = wait_ms;
    e->last_reason = reason;
    free(g);
}

static struct sd_gpu_graveyard_ops make_ops(void) {
    struct sd_gpu_graveyard_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.clock_ns = mock_clock;
    ops.has_unpresented_successor = mock_unpresented;
    ops.is_layer_retired = mock_retired;
    ops.is_window_invisible = mock_invisible;
    ops.detach_surface = mock_detach;
    ops.request_parent_frame = mock_req_frame;
    ops.request_display_sync = mock_req_sync;
    ops.destroy_egl_surface = mock_destroy_egl;
    ops.destroy_egl_window = mock_destroy_win;
    ops.destroy_subsurface = mock_destroy_sub;
    ops.destroy_surface = mock_destroy_surf;
    ops.on_reaped = mock_on_reaped;
    return ops;
}

static struct sd_gpu_gen *make_gen(int id, uint64_t gen, int is_parent) {
    struct sd_gpu_gen *g = calloc(1, sizeof(*g));
    assert(g != NULL);
    g->id = id;
    g->gen = gen;
    g->is_parent = is_parent;
    g->surface = (void *)(uintptr_t)(0x1000 + gen);
    g->subsurface = is_parent ? NULL : (void *)(uintptr_t)(0x2000 + gen);
    g->egl_window = (void *)(uintptr_t)(0x3000 + gen);
    g->egl_display = (void *)(uintptr_t)0x4000;
    g->egl_surface = (void *)(uintptr_t)(0x5000 + gen);
    return g;
}

static void test_successor_keep_and_strict_destroy_order(void) {
    struct mock_env env = {0};
    struct sd_gpu_graveyard gy;
    struct sd_gpu_graveyard_ops ops = make_ops();
    sd_gpu_graveyard_init(&gy, &ops, &env);

    env.now_ns = 100LL * 1000000LL;
    env.successor_unpresented = 1;
    struct sd_gpu_gen *g1 = make_gen(2, 1, 0);
    sd_gpu_graveyard_enqueue(&gy, g1);

    /* R0: successor has not presented yet -> keep old content, do not detach. */
    int wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == 1000);
    assert(env.detach_calls == 0 && env.reaped_count == 0);
    env.now_ns += 500LL * 1000000LL;
    wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == 500);
    assert(env.detach_calls == 0 && env.reaped_count == 0);

    /* Successor presents -> R1 detach immediately, enters R2 fence. */
    env.successor_unpresented = 0;
    wait = sd_gpu_graveyard_step(&gy, 0);
    assert(env.detach_calls == 1 && env.reaped_count == 0);
    assert(env.frame_requests == 1);
    assert(wait == 2000);

    /* Frame 1 and Frame 2: must NOT reap yet. */
    env.now_ns += 16LL * 1000000LL;
    sd_gpu_graveyard_on_parent_frame(&gy);
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.reaped_count == 0 && env.frame_requests == 2);

    env.now_ns += 16LL * 1000000LL;
    sd_gpu_graveyard_on_parent_frame(&gy);
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.reaped_count == 0 && env.frame_requests == 3);

    /* Frame 3: reap in exact R3 order: egl -> win -> sub -> surf. */
    env.now_ns += 16LL * 1000000LL;
    sd_gpu_graveyard_on_parent_frame(&gy);
    wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == -1);
    assert(env.reaped_count == 1);
    assert(env.last_fence_frames == 3);
    assert(strcmp(env.last_reason, "frame-fence") == 0);
    assert(env.event_count == 5);
    assert(strcmp(env.events[0], "detach:2:1") == 0);
    assert(strcmp(env.events[1], "egl:2:1") == 0);
    assert(strcmp(env.events[2], "win:2:1") == 0);
    assert(strcmp(env.events[3], "sub:2:1") == 0);
    assert(strcmp(env.events[4], "surf:2:1") == 0);
}

static void test_r0_timeout_and_r2_hard_cap(void) {
    struct mock_env env = {0};
    struct sd_gpu_graveyard gy;
    struct sd_gpu_graveyard_ops ops = make_ops();
    sd_gpu_graveyard_init(&gy, &ops, &env);

    env.successor_unpresented = 1;
    sd_gpu_graveyard_enqueue(&gy, make_gen(3, 7, 0));

    env.now_ns = 999LL * 1000000LL;
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.detach_calls == 0);

    env.now_ns = 1000LL * 1000000LL;
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.detach_calls == 1 && env.reaped_count == 0);

    /* No frame callbacks arrive -> hard cap at +2000ms. */
    env.now_ns = 2999LL * 1000000LL;
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.reaped_count == 0);

    env.now_ns = 3000LL * 1000000LL;
    int wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == -1 && env.reaped_count == 1);
    assert(strcmp(env.last_reason, "hard-cap") == 0);
}

static void test_invisible_sync_plus_500ms(void) {
    struct mock_env env = {0};
    struct sd_gpu_graveyard gy;
    struct sd_gpu_graveyard_ops ops = make_ops();
    sd_gpu_graveyard_init(&gy, &ops, &env);

    env.invisible = 1;
    sd_gpu_graveyard_enqueue(&gy, make_gen(4, 2, 0));
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.detach_calls == 1 && env.sync_requests == 1 && env.reaped_count == 0);

    env.now_ns = 10LL * 1000000LL;
    sd_gpu_graveyard_on_sync_done(&gy);
    int wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == 500 && env.reaped_count == 0);

    env.now_ns = 509LL * 1000000LL;
    sd_gpu_graveyard_step(&gy, 0);
    assert(env.reaped_count == 0);

    env.now_ns = 510LL * 1000000LL;
    wait = sd_gpu_graveyard_step(&gy, 0);
    assert(wait == -1 && env.reaped_count == 1);
    assert(strcmp(env.last_reason, "invisible-sync") == 0);
}

static void test_teardown_drains_visible_and_invisible(void) {
    struct mock_env env = {0};
    struct sd_gpu_graveyard gy;
    struct sd_gpu_graveyard_ops ops = make_ops();
    sd_gpu_graveyard_init(&gy, &ops, &env);

    /* Parent + child generations; even if successor_unpresented=1, teardown detaches immediately. */
    env.successor_unpresented = 1;
    sd_gpu_graveyard_enqueue(&gy, make_gen(0, 1, 1));
    sd_gpu_graveyard_enqueue(&gy, make_gen(1, 2, 0));

    sd_gpu_graveyard_step(&gy, 1);
    assert(env.detach_calls == 2 && env.reaped_count == 0);
    for (int i = 0; i < 3; i++) {
        env.now_ns += 16LL * 1000000LL;
        sd_gpu_graveyard_on_parent_frame(&gy);
        sd_gpu_graveyard_step(&gy, 1);
    }
    assert(env.reaped_count == 2);
    assert(!sd_gpu_graveyard_has_pending(&gy));
    /* Parent surface must never invoke destroy_surface in R3. */
    for (int i = 0; i < env.event_count; i++) {
        assert(strcmp(env.events[i], "surf:0:1") != 0);
    }

    /* Invisible teardown completes at 300ms. */
    memset(&env, 0, sizeof(env));
    sd_gpu_graveyard_init(&gy, &ops, &env);
    env.invisible = 1;
    sd_gpu_graveyard_enqueue(&gy, make_gen(5, 9, 0));
    int wait = sd_gpu_graveyard_step(&gy, 1);
    assert(wait == 300 && env.detach_calls == 1 && env.reaped_count == 0);
    env.now_ns = 299LL * 1000000LL;
    sd_gpu_graveyard_step(&gy, 1);
    assert(env.reaped_count == 0);
    env.now_ns = 300LL * 1000000LL;
    wait = sd_gpu_graveyard_step(&gy, 1);
    assert(wait == -1 && env.reaped_count == 1);
    assert(strcmp(env.last_reason, "teardown-invisible") == 0);
}

int main(void) {
    test_successor_keep_and_strict_destroy_order();
    test_r0_timeout_and_r2_hard_cap();
    test_invisible_sync_plus_500ms();
    test_teardown_drains_visible_and_invisible();
    puts("GPU_GRAVEYARD_UNIT=PASS|cases=4|strict_r3_order=true|frame_fence=3|invisible_fallback=true|teardown=true");
    return 0;
}
