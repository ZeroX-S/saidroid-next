#!/usr/bin/env python3
"""End-to-end headless Wayland wire test for sdwlproxy embedded subprocess multiplexing."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]

TEST_C = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include "sdwlproxy.h"
#include "surface-extension-client-protocol.h"
#include "surface-extension-server-protocol.h"

/* ---------------- Minimal mock Lipstick Wayland server ---------------- */

struct srv_surface {
    struct wl_resource *res;
    struct wl_resource *parent_surf;
    int is_sub;
    int32_t x, y;
    int destroyed;
    int create_order;
    int sub_create_order;
    int commits;
};

struct srv_state {
    struct wl_display *dpy;
    int running;
    int shell_surface_count;
    int surface_count;
    int sub_count;
    int sub_destroyed;
    int surf_destroyed;
    int32_t last_orientation;
    int shm_buf_seen;
    int output_releases;
    struct wl_resource *host_surf;
    struct wl_resource *host_ext;
    struct wl_resource *seat_touch;
    struct wl_resource *seat_kbd;
    struct srv_surface *surfs[64];
    int nsurfs;
    int next_order;
    int next_sub_order;
    struct srv_surface *last_child_sub;
};

static struct srv_state S;

static void surf_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c; wl_resource_destroy(r);
}
static void surf_res_destroy(struct wl_resource *r) {
    struct srv_surface *ss = wl_resource_get_user_data(r);
    if (ss) { ss->destroyed = 1; S.surf_destroyed++; }
}
static void surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *b, int32_t x, int32_t y) {
    (void)c; (void)r; (void)x; (void)y;
    if (b) S.shm_buf_seen++;
}
static void surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t cb) {
    (void)r;
    struct wl_resource *cr = wl_resource_create(c, &wl_callback_interface, 1, cb);
    wl_callback_send_done(cr, 123);
    wl_resource_destroy(cr);
}
static void surf_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) { (void)c; (void)r; (void)reg; }
static void surf_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) { (void)c; (void)r; (void)reg; }
static void surf_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct srv_surface *ss = wl_resource_get_user_data(r);
    if (ss) ss->commits++;
}
static const struct wl_surface_interface srv_surf_impl = {
    .destroy = surf_destroy, .attach = surf_attach, .damage = surf_damage,
    .frame = surf_frame, .set_opaque_region = surf_opaque, .set_input_region = surf_input,
    .commit = surf_commit,
};
static void reg_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void reg_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void reg_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static const struct wl_region_interface srv_reg_impl = { reg_destroy, reg_add, reg_sub };

static void comp_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *sr = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    struct srv_surface *ss = calloc(1, sizeof(*ss));
    ss->res = sr;
    ss->create_order = ++S.next_order;
    wl_resource_set_implementation(sr, &srv_surf_impl, ss, surf_res_destroy);
    if (S.nsurfs < 64) S.surfs[S.nsurfs++] = ss;
    S.surface_count++;
}
static void comp_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    struct wl_resource *rr = wl_resource_create(c, &wl_region_interface, 1, id);
    wl_resource_set_implementation(rr, &srv_reg_impl, NULL, NULL);
}
static const struct wl_compositor_interface srv_comp_impl = { comp_create_surface, comp_create_region };
static void bind_comp(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, v < 3 ? v : 3, id);
    wl_resource_set_implementation(r, &srv_comp_impl, NULL, NULL);
}

static void sub_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void sub_res_destroy(struct wl_resource *r) {
    struct srv_surface *ss = wl_resource_get_user_data(r);
    if (ss) ss->is_sub = 0;
    S.sub_destroyed++;
}
static void sub_pos(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
    (void)c;
    struct srv_surface *ss = wl_resource_get_user_data(r);
    if (ss) { ss->x = x; ss->y = y; }
}
static void sub_above(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) { (void)c;(void)r;(void)s; }
static void sub_below(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) { (void)c;(void)r;(void)s; }
static void sub_sync(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void sub_desync(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static const struct wl_subsurface_interface srv_sub_impl = {
    sub_destroy, sub_pos, sub_above, sub_below, sub_sync, sub_desync
};
static void subcomp_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void subcomp_get(struct wl_client *c, struct wl_resource *r, uint32_t id,
                        struct wl_resource *surf, struct wl_resource *parent) {
    (void)r;
    struct srv_surface *ss = wl_resource_get_user_data(surf);
    ss->is_sub = 1;
    ss->parent_surf = parent;
    ss->sub_create_order = ++S.next_sub_order;
    struct wl_resource *sr = wl_resource_create(c, &wl_subsurface_interface, 1, id);
    wl_resource_set_implementation(sr, &srv_sub_impl, ss, sub_res_destroy);
    S.sub_count++;
    if (ss->create_order >= 3) S.last_child_sub = ss;
}
static const struct wl_subcompositor_interface srv_subcomp_impl = { subcomp_destroy, subcomp_get };
static void bind_subcomp(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;(void)v;
    struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
    wl_resource_set_implementation(r, &srv_subcomp_impl, NULL, NULL);
}

static void ss_pong(struct wl_client *c, struct wl_resource *r, uint32_t s) { (void)c;(void)r;(void)s; }
static void ss_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s) { (void)c;(void)r;(void)st;(void)s; }
static void ss_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s, uint32_t e) { (void)c;(void)r;(void)st;(void)s;(void)e; }
static void ss_toplevel(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_shell_surface_send_configure(r, 0, 360, 640);
}
static void ss_transient(struct wl_client *c, struct wl_resource *r, struct wl_resource *p, int32_t x, int32_t y, uint32_t f) { (void)c;(void)r;(void)p;(void)x;(void)y;(void)f; }
static void ss_fullscreen(struct wl_client *c, struct wl_resource *r, uint32_t m, uint32_t fr, struct wl_resource *o) { (void)c;(void)r;(void)m;(void)fr;(void)o; }
static void ss_popup(struct wl_client *c, struct wl_resource *r, struct wl_resource *st, uint32_t s, struct wl_resource *p, int32_t x, int32_t y, uint32_t f) { (void)c;(void)r;(void)st;(void)s;(void)p;(void)x;(void)y;(void)f; }
static void ss_maximized(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)c;(void)r;(void)o; }
static void ss_title(struct wl_client *c, struct wl_resource *r, const char *t) { (void)c;(void)r;(void)t; }
static void ss_class(struct wl_client *c, struct wl_resource *r, const char *cl) { (void)c;(void)r;(void)cl; }
static const struct wl_shell_surface_interface srv_ss_impl = {
    ss_pong, ss_move, ss_resize, ss_toplevel, ss_transient, ss_fullscreen, ss_popup, ss_maximized, ss_title, ss_class
};
static void shell_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf) {
    (void)r;
    S.shell_surface_count++;
    if (!S.host_surf) S.host_surf = surf;
    struct wl_resource *sr = wl_resource_create(c, &wl_shell_surface_interface, 1, id);
    wl_resource_set_implementation(sr, &srv_ss_impl, surf, NULL);
}
static const struct wl_shell_interface srv_shell_impl = { shell_get };
static void bind_shell(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;(void)v;
    struct wl_resource *r = wl_resource_create(c, &wl_shell_interface, 1, id);
    wl_resource_set_implementation(r, &srv_shell_impl, NULL, NULL);
}

static void ext_prop(struct wl_client *c, struct wl_resource *r, const char *n, struct wl_array *v) { (void)c;(void)r;(void)n;(void)v; }
static void ext_orient(struct wl_client *c, struct wl_resource *r, int32_t m) { (void)c;(void)r; S.last_orientation = m; }
static void ext_flags(struct wl_client *c, struct wl_resource *r, int32_t f) { (void)c;(void)r;(void)f; }
static void ext_raise(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void ext_lower(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static const struct qt_extended_surface_interface srv_ext_impl = { ext_prop, ext_orient, ext_flags, ext_raise, ext_lower };
static void qtext_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf) {
    (void)r;(void)surf;
    struct wl_resource *er = wl_resource_create(c, &qt_extended_surface_interface, 1, id);
    wl_resource_set_implementation(er, &srv_ext_impl, NULL, NULL);
    S.host_ext = er;
    qt_extended_surface_send_onscreen_visibility(er, 5);
}
static const struct qt_surface_extension_interface srv_qtext_impl = { qtext_get };
static void bind_qtext(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;(void)v;
    struct wl_resource *r = wl_resource_create(c, &qt_surface_extension_interface, 1, id);
    wl_resource_set_implementation(r, &srv_qtext_impl, NULL, NULL);
}

static void touch_rel(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_touch_interface srv_touch_impl = { touch_rel };
static void kbd_rel(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_keyboard_interface srv_kbd_impl = { kbd_rel };
static void seat_ptr(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)r; wl_resource_create(c, &wl_pointer_interface, 3, id); }
static void seat_kbd(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    S.seat_kbd = wl_resource_create(c, &wl_keyboard_interface, 3, id);
    wl_resource_set_implementation(S.seat_kbd, &srv_kbd_impl, NULL, NULL);
}
static void seat_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    S.seat_touch = wl_resource_create(c, &wl_touch_interface, 3, id);
    wl_resource_set_implementation(S.seat_touch, &srv_touch_impl, NULL, NULL);
}
static void seat_rel(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_seat_interface srv_seat_impl = { seat_ptr, seat_kbd, seat_touch, seat_rel };
static void bind_seat(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, v < 3 ? v : 3, id);
    wl_resource_set_implementation(r, &srv_seat_impl, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD);
}

static void out_rel(struct wl_client *c, struct wl_resource *r) { (void)c; S.output_releases++; wl_resource_destroy(r); }
static const struct wl_output_interface srv_out_impl = { out_rel };
static void bind_output_v2(struct wl_client *c, void *d, uint32_t v, uint32_t id) {
    (void)d;
    /* Lipstick on Sailfish OS 5.3 advertises wl_output v2 (no release opcode 0). */
    struct wl_resource *r = wl_resource_create(c, &wl_output_interface, v < 2 ? v : 2, id);
    wl_resource_set_implementation(r, &srv_out_impl, NULL, NULL);
}

static void pump_server(void) {
    wl_display_flush_clients(S.dpy);
    wl_event_loop_dispatch(wl_display_get_event_loop(S.dpy), 20);
    wl_display_flush_clients(S.dpy);
}

/* ---------------- Client helpers ---------------- */

struct cli_state {
    struct wl_display *dpy;
    struct wl_compositor *comp;
    struct wl_subcompositor *subcomp;
    struct wl_shm *shm;
    struct wl_output *output;
    struct wl_shell *shell;
    struct qt_surface_extension *qtext;
    struct wl_seat *seat;
    struct wl_touch *touch;
    struct wl_keyboard *kbd;
    struct wl_surface *root;
    struct wl_shell_surface *ss;
    struct qt_extended_surface *ext;
    int cfg_w, cfg_h;
    int vis;
    int vis_count;
    int focused;
    int touch_downs, touch_motions, touch_ups;
    int32_t last_tx, last_ty;
    int frame_done;
    uint32_t seat_caps_seen;
    int seat_caps_events;
};

static void c_td(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, struct wl_surface *su, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)t;(void)s;(void)tm;(void)su;(void)id;
    struct cli_state *C = d;
    C->touch_downs++; C->last_tx = wl_fixed_to_int(x); C->last_ty = wl_fixed_to_int(y);
}
static void c_tu(void *d, struct wl_touch *t, uint32_t s, uint32_t tm, int32_t id) { (void)t;(void)s;(void)tm;(void)id; ((struct cli_state*)d)->touch_ups++; }
static void c_tm(void *d, struct wl_touch *t, uint32_t tm, int32_t id, wl_fixed_t x, wl_fixed_t y) { (void)t;(void)tm;(void)id;(void)x;(void)y; ((struct cli_state*)d)->touch_motions++; }
static void c_tf(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void c_tc(void *d, struct wl_touch *t) { (void)d;(void)t; }
static const struct wl_touch_listener c_tl = { c_td, c_tu, c_tm, c_tf, c_tc };

static void c_km(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t sz) { (void)d;(void)k;(void)f;(void)sz; close(fd); }
static void c_ke(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su, struct wl_array *keys) { (void)k;(void)s;(void)su;(void)keys; ((struct cli_state*)d)->focused = 1; }
static void c_kl(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *su) { (void)k;(void)s;(void)su; ((struct cli_state*)d)->focused = 0; }
static void c_kk(void *d, struct wl_keyboard *k, uint32_t s, uint32_t tm, uint32_t c, uint32_t st) { (void)d;(void)k;(void)s;(void)tm;(void)c;(void)st; }
static void c_kmod(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a, uint32_t b, uint32_t c, uint32_t g) { (void)d;(void)k;(void)s;(void)a;(void)b;(void)c;(void)g; }
static const struct wl_keyboard_listener c_klis = { c_km, c_ke, c_kl, c_kk, c_kmod };

static void c_caps(void *d, struct wl_seat *s, uint32_t caps) {
    struct cli_state *C = d;
    C->seat_caps_seen = caps;
    C->seat_caps_events++;
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !C->touch) { C->touch = wl_seat_get_touch(s); wl_touch_add_listener(C->touch, &c_tl, C); }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !C->kbd) { C->kbd = wl_seat_get_keyboard(s); wl_keyboard_add_listener(C->kbd, &c_klis, C); }
}
static void c_sname(void *d, struct wl_seat *s, const char *n) { (void)d;(void)s;(void)n; }
static const struct wl_seat_listener c_sl = { c_caps, c_sname };

static void c_ss_ping(void *d, struct wl_shell_surface *s, uint32_t ser) { (void)d; wl_shell_surface_pong(s, ser); }
static void c_ss_cfg(void *d, struct wl_shell_surface *s, uint32_t e, int32_t w, int32_t h) { (void)s;(void)e; struct cli_state *C = d; C->cfg_w = w; C->cfg_h = h; }
static void c_ss_pd(void *d, struct wl_shell_surface *s) { (void)d;(void)s; }
static const struct wl_shell_surface_listener c_ssl = { c_ss_ping, c_ss_cfg, c_ss_pd };

static void c_vis(void *d, struct qt_extended_surface *e, int32_t v) { (void)e; struct cli_state *C = d; C->vis = v; C->vis_count++; }
static void c_prop(void *d, struct qt_extended_surface *e, const char *n, struct wl_array *v) { (void)d;(void)e;(void)n;(void)v; }
static void c_cls(void *d, struct qt_extended_surface *e) { (void)d;(void)e; }
static const struct qt_extended_surface_listener c_el = { c_vis, c_prop, c_cls };

static void c_cb_done(void *d, struct wl_callback *cb, uint32_t t) { (void)t; wl_callback_destroy(cb); ((struct cli_state*)d)->frame_done++; }
static const struct wl_callback_listener c_cbl = { c_cb_done };

static void c_global(void *d, struct wl_registry *r, uint32_t n, const char *iface, uint32_t v) {
    struct cli_state *C = d;
    if (!strcmp(iface, "wl_compositor")) C->comp = wl_registry_bind(r, n, &wl_compositor_interface, v < 3 ? v : 3);
    else if (!strcmp(iface, "wl_subcompositor")) C->subcomp = wl_registry_bind(r, n, &wl_subcompositor_interface, 1);
    else if (!strcmp(iface, "wl_shm")) C->shm = wl_registry_bind(r, n, &wl_shm_interface, 1);
    else if (!strcmp(iface, "wl_output")) C->output = wl_registry_bind(r, n, &wl_output_interface, v < 2 ? v : 2);
    else if (!strcmp(iface, "wl_shell")) C->shell = wl_registry_bind(r, n, &wl_shell_interface, 1);
    else if (!strcmp(iface, "qt_surface_extension")) C->qtext = wl_registry_bind(r, n, &qt_surface_extension_interface, 1);
    else if (!strcmp(iface, "wl_seat")) { C->seat = wl_registry_bind(r, n, &wl_seat_interface, v < 3 ? v : 3); wl_seat_add_listener(C->seat, &c_sl, C); }
}
static void c_grem(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener c_rl = { c_global, c_grem };

static volatile int g_active_cb = -1;
static volatile int g_frame_cb = 0;
static void on_active(int a) { g_active_cb = a; }
static void on_frame(void) { g_frame_cb++; }

static int host_surf_commits(void) {
    for (int i = 0; i < S.nsurfs; i++) {
        if (S.surfs[i] && S.surfs[i]->res == S.host_surf) return S.surfs[i]->commits;
    }
    return 0;
}

static void pump_all(struct cli_state *h, struct cli_state *c) {
    for (int i = 0; i < 12; i++) {
        if (h && h->dpy) { wl_display_flush(h->dpy); wl_display_dispatch_pending(h->dpy); }
        if (c && c->dpy) { wl_display_flush(c->dpy); wl_display_dispatch_pending(c->dpy); }
        pump_server();
        usleep(3000);
        if (h && h->dpy) {
            if (wl_display_prepare_read(h->dpy) == 0) {
                struct pollfd p = { wl_display_get_fd(h->dpy), 1 /* POLLIN */, 0 };
                if (poll(&p, 1, 0) > 0) wl_display_read_events(h->dpy);
                else wl_display_cancel_read(h->dpy);
            }
            wl_display_dispatch_pending(h->dpy);
        }
        if (c && c->dpy) {
            if (wl_display_prepare_read(c->dpy) == 0) {
                struct pollfd p = { wl_display_get_fd(c->dpy), 1 /* POLLIN */, 0 };
                if (poll(&p, 1, 0) > 0) wl_display_read_events(c->dpy);
                else wl_display_cancel_read(c->dpy);
            }
            wl_display_dispatch_pending(c->dpy);
        }
    }
}

static struct wl_buffer *make_shm_buf(struct wl_shm *shm, int w, int h) {
    int fd = memfd_create("test-shm", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)(w * h * 4)) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, w * h * 4);
    close(fd);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *dir = argv[1];
    setenv("XDG_RUNTIME_DIR", dir, 1);
    setenv("WAYLAND_DISPLAY", "wl-mock", 1);

    S.dpy = wl_display_create();
    assert(S.dpy);
    assert(wl_display_init_shm(S.dpy) == 0);
    wl_global_create(S.dpy, &wl_compositor_interface, 3, NULL, bind_comp);
    wl_global_create(S.dpy, &wl_subcompositor_interface, 1, NULL, bind_subcomp);
    wl_global_create(S.dpy, &wl_shell_interface, 1, NULL, bind_shell);
    wl_global_create(S.dpy, &qt_surface_extension_interface, 1, NULL, bind_qtext);
    wl_global_create(S.dpy, &wl_seat_interface, 3, NULL, bind_seat);
    wl_global_create(S.dpy, &wl_output_interface, 2, NULL, bind_output_v2);
    assert(wl_display_add_socket(S.dpy, "wl-mock") == 0);

    int host_fd = -1, up_fd = -1;
    struct sd_wl_proxy *proxy = sd_wl_proxy_create(&host_fd, &up_fd, on_frame, on_active);
    assert(proxy && host_fd >= 0 && up_fd >= 0);

    struct cli_state H = {0}, C = {0};
    H.dpy = wl_display_connect_to_fd(host_fd);
    assert(H.dpy);
    struct wl_registry *hreg = wl_display_get_registry(H.dpy);
    wl_registry_add_listener(hreg, &c_rl, &H);
    pump_all(&H, NULL);
    assert(H.comp && H.subcomp && H.shm && H.shell && H.qtext && H.seat && H.touch && H.kbd);

    H.root = wl_compositor_create_surface(H.comp);
    H.ext = qt_surface_extension_get_extended_surface(H.qtext, H.root);
    qt_extended_surface_add_listener(H.ext, &c_el, &H);
    H.ss = wl_shell_get_shell_surface(H.shell, H.root);
    wl_shell_surface_add_listener(H.ss, &c_ssl, &H);
    wl_shell_surface_set_toplevel(H.ss);
    qt_extended_surface_set_content_orientation_mask(H.ext, 1);
    wl_surface_commit(H.root);
    pump_all(&H, NULL);
    assert(H.cfg_w == 360 && H.cfg_h == 640);
    assert(H.vis == 5);
    assert(S.shell_surface_count == 1);
    assert(S.last_orientation == 1);

    /* Grant seat keyboard focus to host */
    struct wl_array empty_keys;
    wl_array_init(&empty_keys);
    wl_keyboard_send_enter(S.seat_kbd, 10, S.host_surf, &empty_keys);
    pump_all(&H, NULL);
    assert(H.focused == 1);

    sd_wl_proxy_set_host_objects(proxy,
        wl_proxy_get_id((struct wl_proxy*)H.root),
        wl_proxy_get_id((struct wl_proxy*)H.subcomp),
        wl_proxy_get_id((struct wl_proxy*)H.ext),
        1 /* legacy_subsurface_stack */);
    sd_wl_proxy_set_host_size(proxy, 360, 640);
    /* Existing host subsurface created before child (bumps host_sub_epoch > 0) */
    struct wl_surface *early_hlayer = wl_compositor_create_surface(H.comp);
    struct wl_subsurface *early_hsub = wl_subcompositor_get_subsurface(H.subcomp, early_hlayer, H.root);
    wl_surface_commit(H.root);
    pump_all(&H, NULL);
    char psock[108];
    snprintf(psock, sizeof(psock), "%s/wl-embed.sock", dir);
    assert(sd_wl_proxy_listen(proxy, psock) == 0);

    /* Connect embedded child */
    int cfd = sd_wl_proxy_connect_child(psock, SD_WL_PROXY_MODE_EMBEDDED);
    assert(cfd >= 0);
    C.dpy = wl_display_connect_to_fd(cfd);
    assert(C.dpy);
    struct wl_registry *creg = wl_display_get_registry(C.dpy);
    wl_registry_add_listener(creg, &c_rl, &C);
    pump_all(&H, &C);
    assert(C.comp && C.subcomp && C.shm && C.output && C.shell && C.qtext && C.seat && C.touch && C.kbd);

    C.root = wl_compositor_create_surface(C.comp);
    C.ext = qt_surface_extension_get_extended_surface(C.qtext, C.root);
    qt_extended_surface_add_listener(C.ext, &c_el, &C);
    C.ss = wl_shell_get_shell_surface(C.shell, C.root);
    wl_shell_surface_add_listener(C.ss, &c_ssl, &C);
    wl_shell_surface_set_toplevel(C.ss);
    wl_surface_commit(C.root);
    pump_all(&H, &C);

    /* Still exactly ONE toplevel window in Lipstick! */
    assert(S.shell_surface_count == 1);
    assert(C.cfg_w == 360 && C.cfg_h == 640);
    assert(C.vis == 5);
    assert(H.focused == 1 && C.focused == 0);

    /* Child creates a subsurface with a real wl_shm buffer (tests SCM_RIGHTS) */
    struct wl_surface *clayer = wl_compositor_create_surface(C.comp);
    struct wl_subsurface *csub = wl_subcompositor_get_subsurface(C.subcomp, clayer, C.root);
    wl_subsurface_set_desync(csub);
    wl_subsurface_set_position(csub, 12, 34);
    struct wl_buffer *cbuf = make_shm_buf(C.shm, 16, 16);
    wl_surface_attach(clayer, cbuf, 0, 0);
    wl_surface_damage(clayer, 0, 0, 16, 16);
    wl_surface_commit(clayer);
    struct wl_callback *fcb = wl_surface_frame(C.root);
    wl_callback_add_listener(fcb, &c_cbl, &C);
    wl_surface_commit(C.root);
    pump_all(&H, &C);

    assert(S.shm_buf_seen >= 1);
    assert(C.frame_done >= 1);
    assert(S.last_child_sub != NULL);
    /* Must be flat depth-1 on host_surf, NOT on C.root! */
    assert(S.last_child_sub->parent_surf == S.host_surf);
    /* Parked offscreen until raise()! */
    assert(S.last_child_sub->x < 0 && S.last_child_sub->y < 0);

    /* Touch while child is unmapped still goes to host */
    wl_touch_send_down(S.seat_touch, 11, 100, S.host_surf, 0, wl_fixed_from_int(50), wl_fixed_from_int(60));
    wl_touch_send_up(S.seat_touch, 12, 101, 0);
    pump_all(&H, &C);
    assert(H.touch_downs == 1 && C.touch_downs == 0);

    /* Child raises -> snaps to (12, 34), focus moves to child, active callback fires.
     * Child subsurface was created after early_hsub, so 0 destroy/recreate, 1 host commit, 0 dup vis. */
    int dest_before_raise = S.sub_destroyed;
    int hcommits_before_raise = host_surf_commits();
    int cvis_before_raise = C.vis_count;
    qt_extended_surface_raise(C.ext);
    qt_extended_surface_set_content_orientation_mask(C.ext, 2);
    pump_all(&H, &C);
    assert(S.last_child_sub->x == 12 && S.last_child_sub->y == 34);
    assert(S.sub_destroyed == dest_before_raise);
    assert(host_surf_commits() == hcommits_before_raise + 1);
    assert(C.vis_count == cvis_before_raise);
    assert(g_active_cb == 1);
    assert(sd_wl_proxy_has_active_child(proxy) == 1);
    assert(H.focused == 0 && C.focused == 1);
    assert(S.last_orientation == 2);

    /* Duplicate raise() on already-top child emits 0 commits, 0 destroys, 0 dup vis */
    int hcommits_before_dup = host_surf_commits();
    int cvis_before_dup = C.vis_count;
    qt_extended_surface_raise(C.ext);
    pump_all(&H, &C);
    assert(S.sub_destroyed == dest_before_raise);
    assert(host_surf_commits() == hcommits_before_dup);
    assert(C.vis_count == cvis_before_dup);

    /* Touch now routes to child */
    wl_touch_send_down(S.seat_touch, 13, 102, S.host_surf, 1, wl_fixed_from_int(77), wl_fixed_from_int(88));
    wl_touch_send_motion(S.seat_touch, 103, 1, wl_fixed_from_int(78), wl_fixed_from_int(89));
    wl_touch_send_up(S.seat_touch, 14, 104, 1);
    pump_all(&H, &C);
    assert(H.touch_downs == 1 && C.touch_downs == 1 && C.touch_motions == 1 && C.touch_ups == 1);
    assert(C.last_tx == 77 && C.last_ty == 88);

    /* Visibility 3 (Switcher) reaches both host and active child */
    qt_extended_surface_send_onscreen_visibility(S.host_ext, 3);
    pump_all(&H, &C);
    assert(H.vis == 3 && C.vis == 3);
    qt_extended_surface_send_onscreen_visibility(S.host_ext, 5);
    pump_all(&H, &C);
    assert(H.vis == 5 && C.vis == 5);

    /* Toggling embed_above 1 -> 0 -> 1 without new host subsurface: 0 destroys, 1 commit each */
    int dest_before_toggle = S.sub_destroyed;
    int hc_toggle = host_surf_commits();
    sd_wl_proxy_set_embed_above(proxy, 0);
    pump_all(&H, &C);
    assert(S.last_child_sub->x < 0 && S.last_child_sub->y < 0);
    assert(S.sub_destroyed == dest_before_toggle);
    assert(host_surf_commits() == hc_toggle + 1);
    sd_wl_proxy_set_embed_above(proxy, 1);
    pump_all(&H, &C);
    assert(S.last_child_sub->x == 12 && S.last_child_sub->y == 34);
    assert(S.sub_destroyed == dest_before_toggle);
    assert(host_surf_commits() == hc_toggle + 2);

    /* Legacy subsurface restack: host adds a subsurface -> child subsurface recreated above it in 1 commit */
    int sub_order_before = S.last_child_sub->sub_create_order;
    int hc_restack = host_surf_commits();
    struct wl_surface *hlayer = wl_compositor_create_surface(H.comp);
    struct wl_subsurface *hsub = wl_subcompositor_get_subsurface(H.subcomp, hlayer, H.root);
    wl_surface_commit(H.root);
    pump_all(&H, &C);
    assert(S.last_child_sub->sub_create_order > sub_order_before);
    assert(S.last_child_sub->sub_create_order == S.next_sub_order);
    assert(host_surf_commits() == hc_restack + 1);
    wl_subsurface_destroy(hsub);
    wl_surface_destroy(hlayer);
    wl_subsurface_destroy(early_hsub);
    wl_surface_destroy(early_hlayer);

    /* Simulate abrupt child crash (disconnect without destroying objects) */
    int dest_sub_before = S.sub_destroyed;
    int dest_surf_before = S.surf_destroyed;
    wl_display_disconnect(C.dpy);
    C.dpy = NULL;
    pump_all(&H, NULL);
    assert(S.sub_destroyed > dest_sub_before);
    assert(S.surf_destroyed > dest_surf_before);
    assert(g_active_cb == 0);
    assert(sd_wl_proxy_has_active_child(proxy) == 0);
    assert(S.last_orientation == 1);
    assert(H.focused == 1);

    /* wl_output v2 has no release request (since=3); host must stay alive with zero errors! */
    assert(S.output_releases == 0);
    assert(wl_display_get_error(H.dpy) == 0);

    /* Touch returns cleanly to host and host sync roundtrip succeeds */
    struct wl_callback *hsync = wl_display_sync(H.dpy);
    wl_callback_add_listener(hsync, &c_cbl, &H);
    wl_touch_send_down(S.seat_touch, 15, 110, S.host_surf, 2, wl_fixed_from_int(10), wl_fixed_from_int(20));
    wl_touch_send_up(S.seat_touch, 16, 111, 2);
    pump_all(&H, NULL);
    assert(wl_display_get_error(H.dpy) == 0);
    assert(H.frame_done >= 1);
    assert(H.touch_downs == 2);
    assert(S.shell_surface_count == 1);

    /* W4b Path B: MODE_WEBVIEW child connects, gets seat caps=0, creates subsurface
     * under host without shell role, tracks host-driven layout/hide, never steals focus. */
    sd_wl_proxy_set_webview_layout(proxy, 7u, 100, 220, 480, 640, 1);
    pump_all(&H, NULL);
    int wfd = sd_wl_proxy_connect_webview(psock, 7u);
    assert(wfd >= 0);
    struct cli_state W = {0};
    W.dpy = wl_display_connect_to_fd(wfd);
    assert(W.dpy != NULL);
    struct wl_registry *wr = wl_display_get_registry(W.dpy);
    wl_registry_add_listener(wr, &c_rl, &W);
    pump_all(&H, &W);
    assert(W.comp != NULL && W.shm != NULL && W.seat != NULL);
    assert(W.seat_caps_events >= 1 && W.seat_caps_seen == 0u);

    struct wl_surface *wsurf = wl_compositor_create_surface(W.comp);
    int wmem = memfd_create("sdwl-wv", MFD_CLOEXEC);
    assert(wmem >= 0 && ftruncate(wmem, 16 * 16 * 4) == 0);
    struct wl_shm_pool *wpool = wl_shm_create_pool(W.shm, wmem, 16 * 16 * 4);
    struct wl_buffer *wbuf = wl_shm_pool_create_buffer(wpool, 0, 16, 16, 64, WL_SHM_FORMAT_ARGB8888);
    close(wmem);
    wl_surface_attach(wsurf, wbuf, 0, 0);
    wl_surface_commit(wsurf);
    pump_all(&H, &W);
    assert(S.last_child_sub != NULL);
    assert(S.last_child_sub->x == 100 && S.last_child_sub->y == 220);
    assert(S.shell_surface_count == 1);
    assert(sd_wl_proxy_has_active_child(proxy) == 0);
    assert(H.focused == 1);

    /* Host hides WebView (overlay fallback) -> subsurface parks offscreen */
    sd_wl_proxy_set_webview_layout(proxy, 7u, 100, 220, 480, 640, 0);
    pump_all(&H, &W);
    assert(S.last_child_sub->x < 0 && S.last_child_sub->y < 0);

    /* Host restores WebView at moved coordinates */
    sd_wl_proxy_set_webview_layout(proxy, 7u, 40, 80, 480, 640, 1);
    pump_all(&H, &W);
    assert(S.last_child_sub->x == 40 && S.last_child_sub->y == 80);

    /* WebView disconnects -> subsurface reaped cleanly */
    int wv_dest_sub_before = S.sub_destroyed;
    wl_display_disconnect(W.dpy);
    W.dpy = NULL;
    pump_all(&H, NULL);
    assert(S.sub_destroyed > wv_dest_sub_before);
    assert(H.focused == 1 && wl_display_get_error(H.dpy) == 0);
    sd_wl_proxy_remove_webview(proxy, 7u);

    wl_array_release(&empty_keys);
    wl_display_flush(H.dpy);
    wl_display_disconnect(H.dpy);
    sd_wl_proxy_destroy(proxy);
    wl_display_destroy(S.dpy);
    printf("WL_PROXY_TEST=PASS|shell_surfaces=%d|shm_bufs=%d|frame_cb=%d|reaped_subs=%d|reaped_surfs=%d|webview_mode=ok\n",
           S.shell_surface_count, S.shm_buf_seen, g_frame_cb, S.sub_destroyed, S.surf_destroyed);
    return 0;
}
'''


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='sd-wlproxy-test-') as td:
        work = Path(td)
        xdg_xml = '/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml'
        vp_xml = '/usr/share/wayland-protocols/stable/viewporter/viewporter.xml'
        surf_xml = str(REPO / 'native/window/surface-extension.xml')
        for xml, base in [(xdg_xml, 'xdg-shell'), (vp_xml, 'viewporter'), (surf_xml, 'surface-extension')]:
            subprocess.run(['wayland-scanner', 'client-header', xml, str(work / f'{base}-client-protocol.h')], check=True)
            subprocess.run(['wayland-scanner', 'private-code', xml, str(work / f'{base}-protocol.c')], check=True)
        subprocess.run(['wayland-scanner', 'server-header', surf_xml, str(work / 'surface-extension-server-protocol.h')], check=True)

        src = work / 'test_wl_proxy.c'
        src.write_text(TEST_C, encoding='utf-8')
        bin_path = work / 'test_wl_proxy'
        flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client', 'wayland-server'], text=True).split()
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter',
            '-I', str(work), '-I', str(REPO / 'native/window'),
            str(src),
            str(REPO / 'native/window/sdwlproxy.c'),
            str(work / 'xdg-shell-protocol.c'),
            str(work / 'viewporter-protocol.c'),
            str(work / 'surface-extension-protocol.c'),
            *flags, '-pthread', '-o', str(bin_path),
        ], check=True)
        res = subprocess.run([str(bin_path), str(work)], capture_output=True, text=True, timeout=20)
        if res.returncode != 0:
            sys.stderr.write(res.stdout)
            sys.stderr.write(res.stderr)
            raise SystemExit(f'test_wl_proxy failed with rc={res.returncode}')
        print(res.stdout.strip())
        assert 'WL_PROXY_TEST=PASS|' in res.stdout
        assert 'SDWLPROXY=upstream_error' not in res.stderr, res.stderr

        # Regression check: duplicate wl_interface structs at distinct addresses
        # (e.g. when libwayland-server and libwayland-client are both mapped) must
        # still match by interface name across bind_child_root/cleanup/destructor.
        dup_src = work / 'test_dup_iface.c'
        dup_src.write_text(r'''
#include "sdwlproxy.c"
#include <assert.h>

int main(void) {
    struct wl_interface dup_surface = wl_surface_interface;
    struct wl_interface dup_pointer = wl_pointer_interface;
    assert(&dup_surface != &wl_surface_interface);
    assert(iface_is(&dup_surface, &wl_surface_interface) == 1);
    assert(iface_is(&dup_surface, &wl_pointer_interface) == 0);
    assert(iface_is(NULL, &wl_surface_interface) == 0);
    assert(cleanup_pass_for(&dup_surface) == 1);
    uint32_t op = 99;
    assert(destructor_opcode(&dup_pointer, 3, &op) == 1 && op == WL_POINTER_RELEASE);
    struct proxy_client c = {0};
    struct proxy_obj surf = {0};
    surf.cid = 5;
    surf.up_id = 21;
    surf.iface = &dup_surface;
    bind_child_root(&c, &surf);
    assert(c.root_obj == &surf && c.root_cid == 5 && c.root_up_id == 21 && surf.is_child_root == 1);
    printf("WL_PROXY_DUP_IFACE=PASS\n");
    return 0;
}
''', encoding='utf-8')
        dup_bin = work / 'test_dup_iface'
        subprocess.run([
            'gcc', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unused-function',
            '-I', str(work), '-I', str(REPO / 'native/window'),
            str(dup_src),
            str(work / 'xdg-shell-protocol.c'),
            str(work / 'viewporter-protocol.c'),
            str(work / 'surface-extension-protocol.c'),
            *flags, '-pthread', '-o', str(dup_bin),
        ], check=True)
        dup_res = subprocess.run([str(dup_bin)], capture_output=True, text=True, timeout=10)
        assert dup_res.returncode == 0, dup_res.stderr
        assert 'WL_PROXY_DUP_IFACE=PASS' in dup_res.stdout
        print(dup_res.stdout.strip())


if __name__ == '__main__':
    main()
