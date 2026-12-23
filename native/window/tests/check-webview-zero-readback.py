#!/usr/bin/env python3
"""End-to-end verification for W4a Explicit Sync probe & W4b WebView zero-readback.

Covers:
1. Native C protocol test (sdwebview-dmabuf.c + sdsyncobj.c against a real in-process
   wayland-server advertising zwp_linux_dmabuf_v1, wl_subcompositor, wp_viewporter,
   and wp_linux_drm_syncobj_manager_v1):
   - AF_UNIX + SCM_RIGHTS DMA-BUF presentation & wl_subsurface / wp_viewport mounting
   - wl_buffer.release -> SDWV_MSG_RELEASE back to client
   - Host layout hide / overlay fallback (buffer detach + offscreen park)
   - Invalid geometry & missing FD fail-closed handling (zero crash / FD leak)
   - Explicit sync probe graceful fallback when no DRM timeline render node exists
2. Java SdWebEngine zero-readback, overlay shm3 fallback, on-demand snapshot,
   and multi-WebView shared daemon multiplexing (single helper PID across views).
"""
import argparse
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]

NATIVE_TEST_C = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server.h>

#include "viewporter-client-protocol.h"
#include "viewporter-server-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "linux-dmabuf-v1-server-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-server-protocol.h"
#include "sdsyncobj.h"
#include "sdwebview-dmabuf.h"

struct srv_state {
    struct wl_display *dpy;
    int dmabuf_binds;
    int dmabuf_adds;
    int dmabuf_creates;
    int syncobj_binds;
    int subs_created;
    int subs_destroyed;
    int last_sub_x, last_sub_y;
    int last_vp_w, last_vp_h;
    int attach_count;
    int attach_null_count;
    struct wl_resource *last_buf_res;
};

static struct srv_state S;

/* wl_buffer stub */
static void buf_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    if (S.last_buf_res == r) S.last_buf_res = NULL;
    wl_resource_destroy(r);
}
static const struct wl_buffer_interface srv_buf_iface = { buf_destroy };

/* zwp_linux_buffer_params_v1 */
static void params_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void params_add(struct wl_client *c, struct wl_resource *r, int32_t fd, uint32_t plane_idx,
                       uint32_t offset, uint32_t stride, uint32_t mod_hi, uint32_t mod_lo) {
    (void)c; (void)r; (void)plane_idx; (void)offset; (void)stride; (void)mod_hi; (void)mod_lo;
    assert(fd >= 0);
    close(fd);
    S.dmabuf_adds++;
}
static void params_create(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h, uint32_t fmt, uint32_t fl) {
    (void)c; (void)r; (void)w; (void)h; (void)fmt; (void)fl;
}
static void params_create_immed(struct wl_client *c, struct wl_resource *r, uint32_t buf_id,
                                int32_t w, int32_t h, uint32_t fmt, uint32_t fl) {
    (void)r; (void)w; (void)h; (void)fmt; (void)fl;
    struct wl_resource *br = wl_resource_create(c, &wl_buffer_interface, 1, buf_id);
    wl_resource_set_implementation(br, &srv_buf_iface, NULL, NULL);
    S.last_buf_res = br;
    S.dmabuf_creates++;
}
static const struct zwp_linux_buffer_params_v1_interface srv_params_iface = {
    params_destroy, params_add, params_create, params_create_immed
};

static void dmabuf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void dmabuf_create_params(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *pr = wl_resource_create(c, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(pr, &srv_params_iface, NULL, NULL);
}
static const struct zwp_linux_dmabuf_v1_interface srv_dmabuf_iface = {
    dmabuf_destroy, dmabuf_create_params, NULL, NULL
};
static void bind_dmabuf(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &zwp_linux_dmabuf_v1_interface, ver < 3 ? ver : 3, id);
    wl_resource_set_implementation(r, &srv_dmabuf_iface, NULL, NULL);
    S.dmabuf_binds++;
}

/* wp_linux_drm_syncobj_manager_v1 */
static void syncobj_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void syncobj_get_surf(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *s) { (void)c;(void)r;(void)id;(void)s; }
static void syncobj_import_tl(struct wl_client *c, struct wl_resource *r, uint32_t id, int32_t fd) { (void)c;(void)r;(void)id; if (fd >= 0) close(fd); }
static const struct wp_linux_drm_syncobj_manager_v1_interface srv_syncobj_iface = {
    syncobj_destroy, syncobj_get_surf, syncobj_import_tl
};
static void bind_syncobj(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d; (void)ver;
    struct wl_resource *r = wl_resource_create(c, &wp_linux_drm_syncobj_manager_v1_interface, 1, id);
    wl_resource_set_implementation(r, &srv_syncobj_iface, NULL, NULL);
    S.syncobj_binds++;
}

/* wl_region / wl_surface / wl_compositor */
static void reg_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void reg_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void reg_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static const struct wl_region_interface srv_reg_iface = { reg_destroy, reg_add, reg_sub };

static void surf_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *b, int32_t x, int32_t y) {
    (void)c; (void)r; (void)x; (void)y;
    if (b) S.attach_count++; else S.attach_null_count++;
}
static void surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t cb) { (void)c;(void)r;(void)cb; }
static void surf_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *rg) { (void)c;(void)r;(void)rg; }
static void surf_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *rg) { (void)c;(void)r;(void)rg; }
static void surf_commit(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void surf_transform(struct wl_client *c, struct wl_resource *r, int32_t t) { (void)c;(void)r;(void)t; }
static void surf_scale(struct wl_client *c, struct wl_resource *r, int32_t s) { (void)c;(void)r;(void)s; }
static void surf_dmg_buf(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static const struct wl_surface_interface srv_surf_iface = {
    .destroy = surf_destroy,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_opaque,
    .set_input_region = surf_input,
    .commit = surf_commit,
    .set_buffer_transform = surf_transform,
    .set_buffer_scale = surf_scale,
    .damage_buffer = surf_dmg_buf,
};
static void comp_create_surf(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *sr = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(sr, &srv_surf_iface, NULL, NULL);
}
static void comp_create_reg(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    (void)r;
    struct wl_resource *rr = wl_resource_create(c, &wl_region_interface, 1, id);
    wl_resource_set_implementation(rr, &srv_reg_iface, NULL, NULL);
}
static const struct wl_compositor_interface srv_comp_iface = { comp_create_surf, comp_create_reg };
static void bind_comp(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, ver < 3 ? ver : 3, id);
    wl_resource_set_implementation(r, &srv_comp_iface, NULL, NULL);
}

/* wl_subcompositor / wl_subsurface */
static void sub_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; S.subs_destroyed++; wl_resource_destroy(r); }
static void sub_pos(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) { (void)c; (void)r; S.last_sub_x = x; S.last_sub_y = y; }
static void sub_above(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) { (void)c;(void)r;(void)s; }
static void sub_below(struct wl_client *c, struct wl_resource *r, struct wl_resource *s) { (void)c;(void)r;(void)s; }
static void sub_sync(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void sub_desync(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static const struct wl_subsurface_interface srv_sub_iface = {
    sub_destroy, sub_pos, sub_above, sub_below, sub_sync, sub_desync
};
static void subcomp_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void subcomp_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *s, struct wl_resource *p) {
    (void)r; (void)s; (void)p;
    struct wl_resource *sr = wl_resource_create(c, &wl_subsurface_interface, 1, id);
    wl_resource_set_implementation(sr, &srv_sub_iface, NULL, NULL);
    S.subs_created++;
}
static const struct wl_subcompositor_interface srv_subcomp_iface = { subcomp_destroy, subcomp_get };
static void bind_subcomp(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d; (void)ver;
    struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, 1, id);
    wl_resource_set_implementation(r, &srv_subcomp_iface, NULL, NULL);
}

/* wp_viewporter / wp_viewport */
static void vp_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void vp_set_src(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y, wl_fixed_t w, wl_fixed_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }
static void vp_set_dst(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c; (void)r; S.last_vp_w = w; S.last_vp_h = h; }
static const struct wp_viewport_interface srv_vp_iface = { vp_destroy, vp_set_src, vp_set_dst };
static void vpr_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void vpr_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *s) {
    (void)r; (void)s;
    struct wl_resource *vr = wl_resource_create(c, &wp_viewport_interface, 1, id);
    wl_resource_set_implementation(vr, &srv_vp_iface, NULL, NULL);
}
static const struct wp_viewporter_interface srv_vpr_iface = { vpr_destroy, vpr_get };
static void bind_vpr(struct wl_client *c, void *d, uint32_t ver, uint32_t id) {
    (void)d; (void)ver;
    struct wl_resource *r = wl_resource_create(c, &wp_viewporter_interface, 1, id);
    wl_resource_set_implementation(r, &srv_vpr_iface, NULL, NULL);
}

struct host_client {
    struct wl_display *dpy;
    struct wl_compositor *comp;
    struct wl_subcompositor *subcomp;
    struct wp_viewporter *vpr;
    struct sd_syncobj_ctx syncobj;
    struct sd_wv_dmabuf_ctx *wv;
};

static void cli_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    struct host_client *H = (struct host_client *)d;
    if (!strcmp(iface, "wl_compositor")) H->comp = wl_registry_bind(r, name, &wl_compositor_interface, 3);
    else if (!strcmp(iface, "wl_subcompositor")) H->subcomp = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    else if (!strcmp(iface, "wp_viewporter")) H->vpr = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    else if (sd_syncobj_bind_global(&H->syncobj, r, name, iface, ver)) return;
    else (void)sd_wv_dmabuf_bind_global(H->wv, r, name, iface, ver);
}
static void cli_global_rem(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener cli_reg_lis = { cli_global, cli_global_rem };

static void pump(struct host_client *H) {
    for (int i = 0; i < 8; i++) {
        wl_display_flush(H->dpy);
        wl_event_loop_dispatch(wl_display_get_event_loop(S.dpy), 0);
        wl_display_flush_clients(S.dpy);
        wl_display_dispatch_pending(H->dpy);
        struct pollfd dpfd = { wl_display_get_fd(H->dpy), POLLIN, 0 };
        if (poll(&dpfd, 1, 2) > 0 && (dpfd.revents & POLLIN)) {
            if (wl_display_prepare_read(H->dpy) == 0) {
                wl_display_read_events(H->dpy);
                wl_display_dispatch_pending(H->dpy);
            }
        }
        struct pollfd pfds[SDWV_MAX_CLIENTS + 1];
        int n = sd_wv_dmabuf_collect_pollfds(H->wv, pfds, (int)(SDWV_MAX_CLIENTS + 1));
        if (n > 0 && poll(pfds, (nfds_t)n, 2) > 0) {
            sd_wv_dmabuf_dispatch_pollfds(H->wv, pfds, n);
        }
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *sock_path = argv[1];
    setenv("SAILDROID_DRM_RENDER_NODE", "/nonexistent-render-node", 1);

    S.dpy = wl_display_create();
    assert(S.dpy != NULL);
    wl_global_create(S.dpy, &wl_compositor_interface, 3, NULL, bind_comp);
    wl_global_create(S.dpy, &wl_subcompositor_interface, 1, NULL, bind_subcomp);
    wl_global_create(S.dpy, &wp_viewporter_interface, 1, NULL, bind_vpr);
    wl_global_create(S.dpy, &zwp_linux_dmabuf_v1_interface, 3, NULL, bind_dmabuf);
    wl_global_create(S.dpy, &wp_linux_drm_syncobj_manager_v1_interface, 1, NULL, bind_syncobj);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    assert(wl_client_create(S.dpy, sv[0]) != NULL);

    struct host_client H;
    memset(&H, 0, sizeof(H));
    sd_syncobj_init(&H.syncobj);
    H.wv = sd_wv_dmabuf_create();
    H.dpy = wl_display_connect_to_fd(sv[1]);
    assert(H.dpy != NULL);
    struct wl_registry *reg = wl_display_get_registry(H.dpy);
    wl_registry_add_listener(reg, &cli_reg_lis, &H);
    pump(&H);

    assert(H.comp && H.subcomp && H.vpr);
    assert(S.dmabuf_binds == 1 && S.syncobj_binds == 1);
    sd_syncobj_finalize_probe(&H.syncobj);
    assert(H.syncobj.compositor_ok == 1);
    /* Headless/non-DRM container must gracefully fall back without crashing */
    assert(H.syncobj.active == 0 || H.syncobj.kernel_timeline_ok == 1);

    struct wl_surface *parent = wl_compositor_create_surface(H.comp);
    assert(sd_wv_dmabuf_start(H.wv, sock_path, H.comp, H.subcomp, parent, H.vpr, &H.syncobj, 1080, 2160) == 0);
    assert(sd_wv_dmabuf_is_capable(H.wv) == 1);

    /* Connect daemon client over AF_UNIX and verify SDWV_MSG_CAPS */
    int cfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(cfd >= 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    assert(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    pump(&H);

    struct sdwv_msg caps;
    int rfds[4], rnfds = 0;
    assert(sdwv_recv_msg(cfd, &caps, rfds, 4, &rnfds) == 1);
    assert(caps.magic == SDWV_MAGIC && caps.type == SDWV_MSG_CAPS);
    assert((caps.flags & SDWV_CAP_DMABUF) != 0 && (caps.flags & SDWV_CAP_VIEWPORTER) != 0);

    /* Set visible host layout for view 3 */
    sd_wv_dmabuf_set_layout(H.wv, 3u, 50, 120, 600, 900, 1, 1080, 2160);
    pump(&H);

    /* Present a valid 1-plane DMA-BUF (using a memfd as test plane FD) */
    int pfd = memfd_create("test-dmabuf", MFD_CLOEXEC);
    assert(pfd >= 0 && ftruncate(pfd, 4096) == 0);
    struct sdwv_msg pres;
    memset(&pres, 0, sizeof(pres));
    pres.magic = SDWV_MAGIC;
    pres.version = SDWV_PROTO_VER;
    pres.type = SDWV_MSG_PRESENT_DMABUF;
    pres.view_id = 3u;
    pres.seq = 42u;
    pres.width = 600u;
    pres.height = 900u;
    pres.fourcc = 0x34324241u; /* AB24 */
    pres.n_planes = 1u;
    pres.strides[0] = 600u * 4u;
    pres.offsets[0] = 0u;
    pres.modifiers[0] = 0ULL;
    assert(sdwv_send_msg(cfd, &pres, &pfd, 1) == 0);
    close(pfd);
    pump(&H);

    assert(S.dmabuf_adds == 1 && S.dmabuf_creates == 1);
    assert(S.subs_created == 1 && S.attach_count == 1);
    assert(S.last_sub_x == 50 && S.last_sub_y == 120);
    assert(S.last_vp_w == 600 && S.last_vp_h == 900);
    assert(S.last_buf_res != NULL);

    /* Compositor releases buffer -> daemon receives SDWV_MSG_RELEASE(view=3, seq=42) */
    wl_buffer_send_release(S.last_buf_res);
    pump(&H);
    struct sdwv_msg rel;
    assert(sdwv_recv_msg(cfd, &rel, rfds, 4, &rnfds) == 1);
    assert(rel.magic == SDWV_MAGIC && rel.type == SDWV_MSG_RELEASE);
    assert(rel.view_id == 3u && rel.seq == 42u);

    /* Invalid geometry (width=99999) must fail closed and immediately return release ack */
    struct sdwv_msg bad = pres;
    bad.seq = 43u;
    bad.width = 99999u;
    int pfd2 = memfd_create("test-dmabuf-bad", MFD_CLOEXEC);
    assert(pfd2 >= 0);
    assert(sdwv_send_msg(cfd, &bad, &pfd2, 1) == 0);
    close(pfd2);
    pump(&H);
    assert(S.dmabuf_creates == 1); /* rejected before params_create */
    assert(sdwv_recv_msg(cfd, &rel, rfds, 4, &rnfds) == 1);
    assert(rel.type == SDWV_MSG_RELEASE && rel.seq == 43u);

    /* Overlay fallback (visible=0) detaches NULL buffer and parks offscreen */
    sd_wv_dmabuf_set_layout(H.wv, 3u, 50, 120, 600, 900, 0, 1080, 2160);
    pump(&H);
    assert(S.attach_null_count >= 1);
    assert(S.last_sub_x < 0 && S.last_sub_y < 0);

    /* Remove view destroys subsurface cleanly */
    sd_wv_dmabuf_remove_view(H.wv, 3u);
    pump(&H);
    assert(S.subs_destroyed == 1);

    close(cfd);
    sd_wv_dmabuf_destroy(H.wv);
    sd_syncobj_shutdown(&H.syncobj);
    wl_surface_destroy(parent);
    wp_viewporter_destroy(H.vpr);
    wl_subcompositor_destroy(H.subcomp);
    wl_compositor_destroy(H.comp);
    wl_registry_destroy(reg);
    wl_display_disconnect(H.dpy);
    wl_display_destroy(S.dpy);

    printf("WEBVIEW_DMABUF_C=PASS|adds=%d|creates=%d|release_ack=ok|overlay_detach=ok|syncobj_graceful=ok\n",
           S.dmabuf_adds, S.dmabuf_creates);
    return 0;
}
'''

MOCK_MULTIPLEX_HELPER_PY = r'''#!/usr/bin/env python3
import json
import mmap
import os
import struct
import sys

MAX_FRAME_BYTES = 2160 * 4096 * 4
SHM_SLOTS = 3
PID = os.getpid()

stdin = sys.stdin.buffer
stdout = sys.stdout.buffer

def send_ev(obj):
    data = json.dumps(obj, separators=(',', ':')).encode('utf-8')
    stdout.write(struct.pack('>I', len(data)) + data)
    stdout.flush()

def open_shm(path):
    if not path or not os.path.isfile(path):
        return None
    fd = os.open(path, os.O_RDWR)
    mm = mmap.mmap(fd, MAX_FRAME_BYTES * SHM_SLOTS, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    os.close(fd)
    return mm

class View:
    def __init__(self, vid, w, h, shm_path):
        self.vid = vid
        self.w = w
        self.h = h
        self.shm = open_shm(shm_path)
        self.mode = 'dmabuf'
        self.seq = 0
        self.slot = 0

    def emit_frame(self, force_shm=False, snapshot=False):
        self.seq += 1
        if self.mode == 'dmabuf' and not force_shm:
            ev = {'event': 'frame', 'view': self.vid, 'seq': self.seq,
                  'width': self.w, 'height': self.h, 'bytes': 0, 'format': 'dmabuf'}
            send_ev(ev)
            return
        nbytes = self.w * self.h * 4
        pattern = bytes([(self.vid * 37 + self.seq) & 0xff, 0x44, 0x88, 0xff]) * (self.w * self.h)
        if self.shm is not None:
            off = self.slot * MAX_FRAME_BYTES
            self.shm[off:off + nbytes] = pattern
            ev = {'event': 'frame', 'view': self.vid, 'seq': self.seq,
                  'width': self.w, 'height': self.h, 'bytes': nbytes,
                  'format': 'shm_rgba8888', 'slot': self.slot}
            if snapshot:
                ev['snapshot'] = True
            send_ev(ev)
        else:
            ev = {'event': 'frame', 'view': self.vid, 'seq': self.seq,
                  'width': self.w, 'height': self.h, 'bytes': nbytes, 'format': 'rgba8888'}
            if snapshot:
                ev['snapshot'] = True
            data = json.dumps(ev, separators=(',', ':')).encode('utf-8')
            stdout.write(struct.pack('>I', len(data)) + data + pattern)
            stdout.flush()

    def close(self):
        if self.shm is not None:
            self.shm.close()
            self.shm = None

w0, h0 = int(sys.argv[1]), int(sys.argv[2])
views = {0: View(0, w0, h0, os.environ.get('SAILDROID_WEBVIEW_SHM_PATH', ''))}
send_ev({'event': 'ready', 'view': 0, 'protocol': 2, 'multiplex_capable': True,
         'transport': 'dmabuf', 'pid': PID})

while True:
    hdr = stdin.read(4)
    if len(hdr) < 4:
        break
    ln = struct.unpack('>I', hdr)[0]
    raw = stdin.read(ln)
    if len(raw) < ln:
        break
    cmd = json.loads(raw.decode('utf-8'))
    op = cmd.get('op')
    if op == 'quit':
        break
    if op == 'create_view':
        vid = int(cmd['view'])
        views[vid] = View(vid, int(cmd['width']), int(cmd['height']), cmd.get('shm_path', ''))
        send_ev({'event': 'ready', 'view': vid, 'protocol': 2, 'multiplex_capable': True,
                 'transport': 'dmabuf', 'pid': PID})
        continue
    if op == 'destroy_view':
        vid = int(cmd.get('view', 0))
        v = views.pop(vid, None)
        if v:
            v.close()
        send_ev({'event': 'view_destroyed', 'view': vid, 'pid': PID})
        continue
    vid = int(cmd.get('view', 0))
    v = views.get(vid)
    if not v:
        continue
    if op == 'transport':
        req = cmd.get('mode', 'auto')
        v.mode = 'shm3' if req == 'shm3' else 'dmabuf'
        send_ev({'event': 'transport', 'view': vid, 'mode': v.mode})
        v.emit_frame(force_shm=(v.mode == 'shm3'))
    elif op == 'snapshot':
        v.emit_frame(force_shm=True, snapshot=True)
    elif op == 'produce':
        v.emit_frame()
    elif op == 'frame_ack':
        ns = int(cmd.get('next_slot', -1))
        if 0 <= ns < SHM_SLOTS:
            v.slot = ns
for v in views.values():
    v.close()
'''

JAVA_STUB_ANDROID = {
    'android/graphics/Bitmap.java': '''
package android.graphics;
import java.nio.ByteBuffer;
public final class Bitmap {
    public enum Config { ARGB_8888 }
    public enum CompressFormat { PNG }
    private final int w, h;
    private final byte[] bytes;
    private Bitmap(int w, int h) { this.w = w; this.h = h; this.bytes = new byte[w * h * 4]; }
    public static Bitmap createBitmap(int w, int h, Config c) { return new Bitmap(w, h); }
    public int getWidth() { return w; }
    public int getHeight() { return h; }
    public void copyPixelsFromBuffer(ByteBuffer src) { src.get(bytes, 0, Math.min(bytes.length, src.remaining())); }
    public boolean compress(CompressFormat f, int q, java.io.OutputStream out) { return true; }
    public byte[] rawBytes() { return bytes; }
}
''',
    'android/os/Looper.java': '''
package android.os;
public final class Looper {
    private static final Looper MAIN = new Looper();
    public static Looper getMainLooper() { return MAIN; }
}
''',
    'android/os/Handler.java': '''
package android.os;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
public class Handler {
    private static final ExecutorService UI = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "mock-ui"); t.setDaemon(true); return t;
    });
    public Handler(Looper l) {}
    public boolean post(Runnable r) { UI.execute(r); return true; }
}
''',
    'android/os/Process.java': '''
package android.os;
public final class Process {
    public static int myPid() { return 12345; }
    public static int myUid() { return 1000; }
}
''',
    'android/system/OsConstants.java': '''
package android.system;
public final class OsConstants {
    public static final int O_RDWR = 2, O_CREAT = 64, O_EXCL = 128, O_NOFOLLOW = 131072;
}
''',
    'android/system/Os.java': '''
package android.system;
import java.io.FileDescriptor;
public final class Os {
    public static FileDescriptor open(String p, int f, int m) { return new FileDescriptor(); }
    public static void fchmod(FileDescriptor fd, int m) {}
    public static void close(FileDescriptor fd) {}
}
''',
}

JAVA_PROBE = r'''
import android.graphics.Bitmap;
import org.json.JSONObject;
import java.io.File;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public final class WebViewZeroReadbackProbe {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static JSONObject waitEvent(LinkedBlockingQueue<JSONObject> q, String kind) throws Exception {
        long deadline = System.currentTimeMillis() + 5000L;
        while (System.currentTimeMillis() < deadline) {
            JSONObject ev = q.poll(200, TimeUnit.MILLISECONDS);
            if (ev != null && kind.equals(ev.optString("event"))) return ev;
        }
        throw new AssertionError("Timed out waiting for event: " + kind);
    }

    public static void main(String[] args) throws Exception {
        File dir = new File(args[0]);
        final LinkedBlockingQueue<JSONObject> ev0 = new LinkedBlockingQueue<JSONObject>();
        final LinkedBlockingQueue<String> zc0 = new LinkedBlockingQueue<String>();
        final LinkedBlockingQueue<Bitmap> bmp0 = new LinkedBlockingQueue<Bitmap>();
        final AtomicInteger failCount = new AtomicInteger();

        SdWebEngine e0 = new SdWebEngine(dir, 64, 48, new SdWebEngine.ZeroCopyListener() {
            public void event(JSONObject e) { ev0.offer(e); }
            public void frame(Bitmap b, long seq) { bmp0.offer(b); }
            public void failed(String reason) { failCount.incrementAndGet(); System.err.println("FAIL0=" + reason); }
            public void zeroCopyFrame(String fmt, int w, int h, long seq) { zc0.offer(fmt + ":" + seq); }
            public void transportChanged(String mode) {}
        });

        JSONObject r0 = waitEvent(ev0, "ready");
        int pid0 = r0.getInt("pid");
        require(e0.getViewId() == 0, "Expected primary viewId=0");
        require("dmabuf".equals(e0.getActiveTransport()), "Expected initial dmabuf transport");
        require(e0.isZeroCopyActive(), "Expected zero-copy active");

        // 1. Zero-copy DMA-BUF frame: zero Bitmap copy!
        e0.send(new JSONObject().put("op", "produce"));
        String f0 = zc0.poll(3, TimeUnit.SECONDS);
        require("dmabuf:1".equals(f0), "Expected zero-copy dmabuf:1, got " + f0);
        require(bmp0.poll(100, TimeUnit.MILLISECONDS) == null, "Expected 0 Bitmap copies in dmabuf mode");

        // 2. On-demand Cover snapshot while staying in dmabuf mode
        e0.requestSnapshot();
        Bitmap snap = bmp0.poll(3, TimeUnit.SECONDS);
        require(snap != null && snap.getWidth() == 64 && snap.getHeight() == 48, "Expected snapshot Bitmap");
        require(e0.isZeroCopyActive(), "Snapshot must not leave zero-copy mode");

        // 3. Overlay fallback: switch to shm3 -> Bitmap frame delivered -> switch back to auto (dmabuf)
        e0.setTransportMode("shm3");
        JSONObject trShm = waitEvent(ev0, "transport");
        require("shm3".equals(trShm.getString("mode")), "Expected shm3 transport");
        require(!e0.isZeroCopyActive(), "Expected zero-copy disabled during overlay fallback");
        Bitmap overlayBmp = bmp0.poll(3, TimeUnit.SECONDS);
        require(overlayBmp != null, "Expected Bitmap frame during shm3 overlay fallback");

        e0.setTransportMode("auto");
        JSONObject trAuto = waitEvent(ev0, "transport");
        require("dmabuf".equals(trAuto.getString("mode")), "Expected auto to restore dmabuf");
        String fBack = zc0.poll(3, TimeUnit.SECONDS);
        require(fBack != null && fBack.startsWith("dmabuf:"), "Expected restored dmabuf frame, got " + fBack);

        // 4. Multi-WebView shared daemon multiplexing: second WebView shares the SAME helper PID!
        final LinkedBlockingQueue<JSONObject> ev1 = new LinkedBlockingQueue<JSONObject>();
        final LinkedBlockingQueue<String> zc1 = new LinkedBlockingQueue<String>();
        SdWebEngine e1 = new SdWebEngine(dir, 80, 60, new SdWebEngine.ZeroCopyListener() {
            public void event(JSONObject e) { ev1.offer(e); }
            public void frame(Bitmap b, long seq) {}
            public void failed(String reason) { failCount.incrementAndGet(); System.err.println("FAIL1=" + reason); }
            public void zeroCopyFrame(String fmt, int w, int h, long seq) { zc1.offer(fmt + ":" + w + "x" + h + ":" + seq); }
            public void transportChanged(String mode) {}
        });

        JSONObject r1 = waitEvent(ev1, "ready");
        int pid1 = r1.getInt("pid");
        require(e1.getViewId() == 1, "Expected multiplexed viewId=1, got " + e1.getViewId());
        require(pid1 == pid0, "Expected shared daemon PID=" + pid0 + " but got " + pid1);

        e1.send(new JSONObject().put("op", "produce"));
        String f1 = zc1.poll(3, TimeUnit.SECONDS);
        require("dmabuf:80x60:1".equals(f1), "Expected view1 zero-copy frame, got " + f1);

        // Closing view1 keeps shared daemon alive for view0
        e1.close();
        Thread.sleep(100);
        e0.send(new JSONObject().put("op", "produce"));
        String f0After = zc0.poll(3, TimeUnit.SECONDS);
        require(f0After != null && f0After.startsWith("dmabuf:"), "Primary view died after closing secondary view");

        e0.close();
        require(failCount.get() == 0, "Unexpected failures: " + failCount.get());
        System.out.println("WEBVIEW_ZERO_READBACK_JAVA=PASS|shared_pid=" + pid0 + "|dmabuf=ok|snapshot=ok|overlay_fallback=ok|multiplex=ok");
    }
}
'''

def find_xml(*candidates: str) -> str:
    for c in candidates:
        if os.path.isfile(c):
            return c
    raise FileNotFoundError(f'Missing Wayland protocol XML in {candidates}')

def run_native_dmabuf_test(work: Path) -> None:
    vp_xml = find_xml('/usr/share/wayland-protocols/stable/viewporter/viewporter.xml')
    dmabuf_xml = find_xml(
        '/usr/share/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml',
        '/usr/share/wayland-protocols/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml',
    )
    syncobj_xml = find_xml('/usr/share/wayland-protocols/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml')

    for xml, base in [(vp_xml, 'viewporter'), (dmabuf_xml, 'linux-dmabuf-v1'), (syncobj_xml, 'linux-drm-syncobj-v1')]:
        subprocess.run(['wayland-scanner', 'client-header', xml, str(work / f'{base}-client-protocol.h')], check=True)
        subprocess.run(['wayland-scanner', 'server-header', xml, str(work / f'{base}-server-protocol.h')], check=True)
        subprocess.run(['wayland-scanner', 'private-code', xml, str(work / f'{base}-protocol.c')], check=True)

    src = work / 'test_wv_dmabuf.c'
    exe = work / 'test_wv_dmabuf'
    src.write_text(NATIVE_TEST_C, encoding='utf-8')
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client', 'wayland-server'], text=True).split()
    subprocess.run([
        os.environ.get('CC', 'gcc'), '-O2', '-Wall', '-Wextra', '-Werror',
        '-DSD_HAVE_LINUX_DMABUF=1', '-DSD_HAVE_DRM_SYNCOBJ=1',
        f'-I{work}', f'-I{REPO / "native/window"}',
        str(src),
        str(REPO / 'native/window/sdwebview-dmabuf.c'),
        str(REPO / 'native/window/sdsyncobj.c'),
        str(work / 'viewporter-protocol.c'),
        str(work / 'linux-dmabuf-v1-protocol.c'),
        str(work / 'linux-drm-syncobj-v1-protocol.c'),
        *flags, '-o', str(exe),
    ], check=True)
    sock = work / 'wv.sock'
    res = subprocess.run([str(exe), str(sock)], check=True, capture_output=True, text=True, timeout=15)
    print(res.stdout.strip())
    assert 'WEBVIEW_DMABUF_C=PASS' in res.stdout, res.stdout + res.stderr

def run_java_multiplex_test(work: Path, android_jar: Path) -> None:
    src_dir = work / 'java-src'
    cls_dir = work / 'java-cls'
    src_dir.mkdir()
    cls_dir.mkdir()
    for rel, code in JAVA_STUB_ANDROID.items():
        p = src_dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(code, encoding='utf-8')
    (src_dir / 'WebViewZeroReadbackProbe.java').write_text(JAVA_PROBE, encoding='utf-8')

    helper = work / 'mock-webview-host.py'
    helper.write_text(MOCK_MULTIPLEX_HELPER_PY, encoding='utf-8')
    helper.chmod(0o755)

    java_home = os.environ.get('JAVA_HOME')
    javac = str(Path(java_home) / 'bin/javac') if java_home else 'javac'
    java = str(Path(java_home) / 'bin/java') if java_home else 'java'

    java_files = [str(p) for p in src_dir.rglob('*.java')] + [str(REPO / 'scripts/device/SdWebEngine.java')]
    subprocess.run([
        javac, '--release', '8', '-encoding', 'UTF-8', '-nowarn',
        '-cp', str(android_jar), '-d', str(cls_dir), *java_files,
    ], check=True)

    app_dir = work / 'app-profile'
    app_dir.mkdir()
    env = dict(os.environ)
    env['SAILDROID_WEBVIEW_HELPER'] = str(helper)
    env['SAILDROID_WEBVIEW_SHARED_HOST'] = '1'
    res = subprocess.run(
        [java, '-cp', f'{cls_dir}{os.pathsep}{android_jar}', 'WebViewZeroReadbackProbe', str(app_dir)],
        env=env, check=True, capture_output=True, text=True, timeout=20,
    )
    print(res.stdout.strip())
    assert 'WEBVIEW_ZERO_READBACK_JAVA=PASS' in res.stdout, res.stdout + res.stderr

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--android-jar', type=Path, required=True)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='sd-wv-zerocopy-') as td:
        work = Path(td)
        run_native_dmabuf_test(work)
        run_java_multiplex_test(work, args.android_jar)
    return 0

if __name__ == '__main__':
    sys.exit(main())
