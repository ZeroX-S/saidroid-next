#define _GNU_SOURCE
#include "sdwlproxy.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client-protocol.h>

#include "surface-extension-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

/*
 * Lightweight, zero-copy Wayland wire multiplexer hosted inside the main
 * SailDroid application process (client 0).
 *
 * Non-multi-window same-package subprocesses (e.g. QQ :tool/:peak, WeChat
 * :tools, Bilibili :web, Yingyongbao :daemon) connect over a private mode-0600
 * Unix socket. Their rendering globals (wl_shm, android_wlegl,
 * zwp_linux_dmabuf_v1, wl_drm, wp_viewporter, etc.) and SCM_RIGHTS buffer fds
 * are forwarded verbatim to the single upstream Lipstick connection, while
 * their shell roles are intercepted and their subsurfaces are attached flat
 * (depth 1) onto the host process's primary wl_surface. Lipstick therefore
 * sees exactly one standard WindowType.Application window and Switcher card.
 */

#define SDWL_MAGIC_0 'S'
#define SDWL_MAGIC_1 'D'
#define SDWL_MAGIC_2 'W'
#define SDWL_MAGIC_3 'L'
#define SDWL_PROTO_VER 1
#define SDWL_HANDSHAKE_LEN 8
#define SDWL_WEBVIEW_HANDSHAKE_LEN 12
#define SDWL_MAX_WEBVIEWS 16

#define SDWL_SYNTH_QT_EXT_NAME 0x7ffff001u
#define SDWL_MAX_CLIENTS 32
#define SDWL_MAX_TOUCHES 64
#define SDWL_MAX_FDS_PER_MSG 64
#define SDWL_CHILD_TX_LIMIT (8u * 1024u * 1024u)
#define SDWL_SRV_ID_BASE 0xff000000u

/* ---------------- Extra interface wire descriptors ---------------- */

static const struct wl_interface *s_null_types[] = {
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

/* android_wlegl v2 (verified against Sailfish OS libhybris eglplatform_wayland.so) */
static const struct wl_interface sd_android_wlegl_handle_interface;
static const struct wl_interface sd_android_wlegl_server_buffer_handle_interface;

static const struct wl_interface *s_wlegl_create_handle_types[] = {
    &sd_android_wlegl_handle_interface, NULL, NULL
};
static const struct wl_interface *s_wlegl_create_buffer_types[] = {
    &wl_buffer_interface, NULL, NULL, NULL, NULL, NULL, &sd_android_wlegl_handle_interface
};
static const struct wl_interface *s_wlegl_get_srv_types[] = {
    &sd_android_wlegl_server_buffer_handle_interface, NULL, NULL, NULL, NULL
};
static const struct wl_message s_android_wlegl_requests[] = {
    { "create_handle", "nia", s_wlegl_create_handle_types },
    { "create_buffer", "niiiiio", s_wlegl_create_buffer_types },
    { "get_server_buffer_handle", "2niiii", s_wlegl_get_srv_types },
};
static const struct wl_interface sd_android_wlegl_interface = {
    "android_wlegl", 2, 3, s_android_wlegl_requests, 0, NULL
};
static const struct wl_message s_android_wlegl_handle_requests[] = {
    { "add_fd", "h", s_null_types },
    { "destroy", "", s_null_types },
};
static const struct wl_interface sd_android_wlegl_handle_interface = {
    "android_wlegl_handle", 1, 2, s_android_wlegl_handle_requests, 0, NULL
};
static const struct wl_interface *s_wlegl_srv_buf_types[] = {
    &wl_buffer_interface, NULL, NULL
};
static const struct wl_message s_android_wlegl_srv_events[] = {
    { "buffer_fd", "h", s_null_types },
    { "buffer_ints", "a", s_null_types },
    { "buffer", "nii", s_wlegl_srv_buf_types },
};
static const struct wl_interface sd_android_wlegl_server_buffer_handle_interface = {
    "android_wlegl_server_buffer_handle", 1, 0, NULL, 3, s_android_wlegl_srv_events
};

/* zwp_linux_dmabuf_v1 v5 */
static const struct wl_interface sd_zwp_linux_buffer_params_v1_interface;
static const struct wl_interface sd_zwp_linux_dmabuf_feedback_v1_interface;

static const struct wl_interface *s_dmabuf_params_types[] = {
    &sd_zwp_linux_buffer_params_v1_interface
};
static const struct wl_interface *s_dmabuf_fb_types[] = {
    &sd_zwp_linux_dmabuf_feedback_v1_interface, &wl_surface_interface
};
static const struct wl_message s_dmabuf_requests[] = {
    { "destroy", "", s_null_types },
    { "create_params", "n", s_dmabuf_params_types },
    { "get_default_feedback", "4n", s_dmabuf_fb_types },
    { "get_surface_feedback", "4no", s_dmabuf_fb_types },
};
static const struct wl_message s_dmabuf_events[] = {
    { "format", "u", s_null_types },
    { "modifier", "3uuu", s_null_types },
};
static const struct wl_interface sd_zwp_linux_dmabuf_v1_interface = {
    "zwp_linux_dmabuf_v1", 5, 4, s_dmabuf_requests, 2, s_dmabuf_events
};
static const struct wl_interface *s_dmabuf_buf_types[] = {
    &wl_buffer_interface, NULL, NULL, NULL, NULL
};
static const struct wl_message s_dmabuf_params_requests[] = {
    { "destroy", "", s_null_types },
    { "add", "huuuuu", s_null_types },
    { "create", "iiuu", s_null_types },
    { "create_immed", "2niiuu", s_dmabuf_buf_types },
};
static const struct wl_message s_dmabuf_params_events[] = {
    { "created", "n", s_dmabuf_buf_types },
    { "failed", "", s_null_types },
};
static const struct wl_interface sd_zwp_linux_buffer_params_v1_interface = {
    "zwp_linux_buffer_params_v1", 5, 4, s_dmabuf_params_requests, 2, s_dmabuf_params_events
};
static const struct wl_message s_dmabuf_fb_requests[] = {
    { "destroy", "", s_null_types },
};
static const struct wl_message s_dmabuf_fb_events[] = {
    { "done", "", s_null_types },
    { "format_table", "hu", s_null_types },
    { "main_device", "a", s_null_types },
    { "tranche_done", "", s_null_types },
    { "tranche_target_device", "a", s_null_types },
    { "tranche_formats", "a", s_null_types },
    { "tranche_flags", "u", s_null_types },
};
static const struct wl_interface sd_zwp_linux_dmabuf_feedback_v1_interface = {
    "zwp_linux_dmabuf_feedback_v1", 5, 1, s_dmabuf_fb_requests, 7, s_dmabuf_fb_events
};

/* wl_drm v2 */
static const struct wl_interface *s_drm_buf_types[] = {
    &wl_buffer_interface, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};
static const struct wl_message s_wl_drm_requests[] = {
    { "authenticate", "u", s_null_types },
    { "create_buffer", "nuiiuu", s_drm_buf_types },
    { "create_planar_buffer", "2nuiiuuuuuuu", s_drm_buf_types },
    { "create_prime_buffer", "2nhiiuuuuuuu", s_drm_buf_types },
};
static const struct wl_message s_wl_drm_events[] = {
    { "device", "s", s_null_types },
    { "format", "u", s_null_types },
    { "authenticated", "", s_null_types },
    { "capabilities", "u", s_null_types },
};
static const struct wl_interface sd_wl_drm_interface = {
    "wl_drm", 2, 4, s_wl_drm_requests, 4, s_wl_drm_events
};

/* wp_linux_drm_syncobj_manager_v1 v1 */
static const struct wl_interface sd_syncobj_surface_interface;
static const struct wl_interface sd_syncobj_timeline_interface;
static const struct wl_interface *s_syncobj_surf_types[] = {
    &sd_syncobj_surface_interface, &wl_surface_interface
};
static const struct wl_interface *s_syncobj_tl_types[] = {
    &sd_syncobj_timeline_interface, NULL, NULL
};
static const struct wl_message s_syncobj_mgr_requests[] = {
    { "destroy", "", s_null_types },
    { "get_surface", "no", s_syncobj_surf_types },
    { "import_timeline", "nh", s_syncobj_tl_types },
};
static const struct wl_interface sd_syncobj_mgr_interface = {
    "wp_linux_drm_syncobj_manager_v1", 1, 3, s_syncobj_mgr_requests, 0, NULL
};
static const struct wl_message s_destroy_only[] = {
    { "destroy", "", s_null_types },
};
static const struct wl_interface sd_syncobj_timeline_interface = {
    "wp_linux_drm_syncobj_timeline_v1", 1, 1, s_destroy_only, 0, NULL
};
static const struct wl_message s_syncobj_surf_requests[] = {
    { "destroy", "", s_null_types },
    { "set_acquire_point", "ouu", s_syncobj_tl_types },
    { "set_release_point", "ouu", s_syncobj_tl_types },
};
static const struct wl_interface sd_syncobj_surface_interface = {
    "wp_linux_drm_syncobj_surface_v1", 1, 3, s_syncobj_surf_requests, 0, NULL
};

/* zwp_linux_explicit_synchronization_v1 v2 */
static const struct wl_interface sd_expsync_surf_interface;
static const struct wl_interface sd_expsync_rel_interface;
static const struct wl_interface *s_expsync_surf_types[] = {
    &sd_expsync_surf_interface, &wl_surface_interface
};
static const struct wl_interface *s_expsync_rel_types[] = {
    &sd_expsync_rel_interface
};
static const struct wl_message s_expsync_mgr_requests[] = {
    { "destroy", "", s_null_types },
    { "get_synchronization", "no", s_expsync_surf_types },
};
static const struct wl_interface sd_expsync_mgr_interface = {
    "zwp_linux_explicit_synchronization_v1", 2, 2, s_expsync_mgr_requests, 0, NULL
};
static const struct wl_message s_expsync_surf_requests[] = {
    { "destroy", "", s_null_types },
    { "set_acquire_fence", "h", s_null_types },
    { "get_release", "n", s_expsync_rel_types },
};
static const struct wl_interface sd_expsync_surf_interface = {
    "zwp_linux_surface_synchronization_v1", 2, 3, s_expsync_surf_requests, 0, NULL
};
static const struct wl_message s_expsync_rel_events[] = {
    { "fenced_release", "h", s_null_types },
    { "immediate_release", "", s_null_types },
};
static const struct wl_interface sd_expsync_rel_interface = {
    "zwp_linux_buffer_release_v1", 1, 0, NULL, 2, s_expsync_rel_events
};

/* wp_presentation v2 */
static const struct wl_interface sd_pres_fb_interface;
static const struct wl_interface *s_pres_fb_types[] = {
    &wl_surface_interface, &sd_pres_fb_interface
};
static const struct wl_interface *s_pres_out_types[] = {
    &wl_output_interface
};
static const struct wl_message s_pres_requests[] = {
    { "destroy", "", s_null_types },
    { "feedback", "on", s_pres_fb_types },
};
static const struct wl_message s_pres_events[] = {
    { "clock_id", "u", s_null_types },
};
static const struct wl_interface sd_pres_interface = {
    "wp_presentation", 2, 2, s_pres_requests, 1, s_pres_events
};
static const struct wl_message s_pres_fb_events[] = {
    { "sync_output", "o", s_pres_out_types },
    { "presented", "uuuuuuu", s_null_types },
    { "discarded", "", s_null_types },
};
static const struct wl_interface sd_pres_fb_interface = {
    "wp_presentation_feedback", 2, 0, NULL, 3, s_pres_fb_events
};

/* qt_hardware_integration v1 */
static const struct wl_message s_qt_hw_events[] = {
    { "client_backend", "s", s_null_types },
    { "server_backend", "s", s_null_types },
};
static const struct wl_interface sd_qt_hw_interface = {
    "qt_hardware_integration", 1, 0, NULL, 2, s_qt_hw_events
};

struct known_global {
    const struct wl_interface *iface;
    uint32_t max_version;
    uint8_t child_allow;
    uint8_t child_virtual;
};

static const struct known_global s_known_globals[] = {
    { &wl_compositor_interface, 6, 1, 0 },
    { &wl_subcompositor_interface, 1, 1, 0 },
    { &wl_shm_interface, 2, 1, 0 },
    { &wl_output_interface, 4, 1, 0 },
    { &wl_data_device_manager_interface, 3, 0, 0 },
    { &wl_seat_interface, 9, 1, 1 },
    { &wl_shell_interface, 1, 1, 1 },
    { &xdg_wm_base_interface, 7, 1, 1 },
    { &qt_surface_extension_interface, 1, 1, 1 },
    { &wp_viewporter_interface, 1, 1, 0 },
    { &sd_android_wlegl_interface, 2, 1, 0 },
    { &sd_zwp_linux_dmabuf_v1_interface, 5, 1, 0 },
    { &sd_wl_drm_interface, 2, 1, 0 },
    { &sd_syncobj_mgr_interface, 1, 1, 0 },
    { &sd_expsync_mgr_interface, 2, 1, 0 },
    { &sd_pres_interface, 2, 1, 0 },
    { &sd_qt_hw_interface, 1, 1, 0 },
};

static const struct known_global *find_known_global(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(s_known_globals) / sizeof(s_known_globals[0]); i++) {
        if (strcmp(s_known_globals[i].iface->name, name) == 0) {
            return &s_known_globals[i];
        }
    }
    return NULL;
}

static uint32_t known_max_ver(const struct known_global *kg) {
    uint32_t iv = kg->iface->version > 0 ? (uint32_t)kg->iface->version : 1u;
    return kg->max_version < iv ? kg->max_version : iv;
}

static uint32_t message_since_version(const char *sig, const char **out_args) {
    uint32_t v = 0;
    if (sig && *sig >= '0' && *sig <= '9') {
        while (*sig >= '0' && *sig <= '9') {
            v = v * 10u + (uint32_t)(*sig - '0');
            sig++;
        }
    }
    if (out_args) *out_args = sig ? sig : "";
    return v > 0 ? v : 1u;
}

/* Compare Wayland interfaces by name when pointers differ (e.g. when both
 * libwayland-client and libwayland-server are mapped and expose distinct
 * wl_*_interface descriptors). */
static inline int iface_is(const struct wl_interface *a, const struct wl_interface *b) {
    return a == b || (a && b && a->name && b->name && strcmp(a->name, b->name) == 0);
}

static int destructor_opcode(const struct wl_interface *iface, uint32_t version, uint32_t *out_op) {
    if (!iface || !iface->methods) return 0;
    for (int i = 0; i < iface->method_count; i++) {
        const char *nm = iface->methods[i].name;
        if (!nm) continue;
        int is_dtor = 0;
        if (strcmp(nm, "destroy") == 0) {
            is_dtor = 1;
        } else if (strcmp(nm, "release") == 0 &&
            (iface_is(iface, &wl_pointer_interface) || iface_is(iface, &wl_keyboard_interface) ||
             iface_is(iface, &wl_touch_interface) || iface_is(iface, &wl_seat_interface) ||
             iface_is(iface, &wl_output_interface) || iface_is(iface, &wl_data_device_interface) ||
             iface_is(iface, &wl_shm_interface))) {
            is_dtor = 1;
        }
        if (!is_dtor) continue;
        const char *args = "";
        uint32_t since = message_since_version(iface->methods[i].signature, &args);
        if (version > 0 && version < since) continue;
        if (args[0] != '\0') continue;
        if (out_op) *out_op = (uint32_t)i;
        return 1;
    }
    return 0;
}

static int is_destructor_request(const struct wl_interface *iface, uint32_t version, uint16_t op) {
    uint32_t dop = 0;
    return destructor_opcode(iface, version, &dop) && dop == op;
}

static int cleanup_pass_for(const struct wl_interface *iface) {
    if (!iface) return -1;
    if (iface_is(iface, &wl_subsurface_interface) || iface_is(iface, &wp_viewport_interface) ||
        iface_is(iface, &sd_syncobj_surface_interface) || iface_is(iface, &sd_expsync_surf_interface) ||
        iface_is(iface, &wl_shell_surface_interface) || iface_is(iface, &xdg_toplevel_interface) ||
        iface_is(iface, &xdg_popup_interface) || iface_is(iface, &xdg_surface_interface) ||
        iface_is(iface, &qt_extended_surface_interface)) return 0;
    if (iface_is(iface, &wl_surface_interface) || iface_is(iface, &sd_zwp_linux_buffer_params_v1_interface) ||
        iface_is(iface, &sd_zwp_linux_dmabuf_feedback_v1_interface) ||
        iface_is(iface, &sd_android_wlegl_handle_interface) || iface_is(iface, &xdg_positioner_interface)) return 1;
    if (iface_is(iface, &wl_buffer_interface) || iface_is(iface, &wl_shm_pool_interface) ||
        iface_is(iface, &wl_region_interface) || iface_is(iface, &sd_syncobj_timeline_interface) ||
        iface_is(iface, &wl_data_offer_interface)) return 2;
    return 3;
}

/* ---------------- Containers ---------------- */

struct u32_vec {
    uint32_t *items;
    size_t len, cap;
};

static int u32_vec_push(struct u32_vec *v, uint32_t val) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 64;
        uint32_t *ni = realloc(v->items, ncap * sizeof(uint32_t));
        if (!ni) return -1;
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = val;
    return 0;
}

static void u32_vec_free(struct u32_vec *v) {
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

struct u32_map_slot {
    uint32_t key;
    void *val;
    uint8_t state; /* 0=empty, 1=used, 2=tombstone */
};

struct u32_map {
    struct u32_map_slot *slots;
    size_t cap, count, occupied;
};

static uint32_t u32_hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static int u32_map_rehash(struct u32_map *m, size_t ncap) {
    struct u32_map_slot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -1;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state != 1) continue;
        size_t idx = u32_hash(m->slots[i].key) & mask;
        while (ns[idx].state == 1) idx = (idx + 1) & mask;
        ns[idx] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = ncap;
    m->occupied = m->count;
    return 0;
}

static void *u32_map_get(const struct u32_map *m, uint32_t key) {
    if (!m->cap) return NULL;
    size_t mask = m->cap - 1;
    size_t idx = u32_hash(key) & mask;
    for (size_t step = 0; step < m->cap; step++) {
        const struct u32_map_slot *s = &m->slots[idx];
        if (s->state == 0) return NULL;
        if (s->state == 1 && s->key == key) return s->val;
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static int u32_map_put(struct u32_map *m, uint32_t key, void *val) {
    if (!m->cap || (m->occupied + 1) * 10 >= m->cap * 6) {
        size_t ncap = m->cap ? m->cap * 2 : 128;
        if (m->cap && m->count * 4 < m->cap) ncap = m->cap;
        if (u32_map_rehash(m, ncap) < 0) return -1;
    }
    size_t mask = m->cap - 1;
    size_t idx = u32_hash(key) & mask;
    size_t first_tomb = (size_t)-1;
    for (;;) {
        struct u32_map_slot *s = &m->slots[idx];
        if (s->state == 0) {
            if (first_tomb != (size_t)-1) {
                s = &m->slots[first_tomb];
            } else {
                m->occupied++;
            }
            s->key = key;
            s->val = val;
            s->state = 1;
            m->count++;
            return 0;
        }
        if (s->state == 1 && s->key == key) {
            s->val = val;
            return 0;
        }
        if (s->state == 2 && first_tomb == (size_t)-1) first_tomb = idx;
        idx = (idx + 1) & mask;
    }
}

static void *u32_map_del(struct u32_map *m, uint32_t key) {
    if (!m->cap) return NULL;
    size_t mask = m->cap - 1;
    size_t idx = u32_hash(key) & mask;
    for (size_t step = 0; step < m->cap; step++) {
        struct u32_map_slot *s = &m->slots[idx];
        if (s->state == 0) return NULL;
        if (s->state == 1 && s->key == key) {
            void *v = s->val;
            s->state = 2;
            s->val = NULL;
            m->count--;
            return v;
        }
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static void u32_map_free(struct u32_map *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap = m->count = m->occupied = 0;
}

/* ---------------- Non-blocking wire RX/TX ---------------- */

struct rx_buf {
    uint8_t *data;
    size_t len, cap;
    int *fds;
    size_t fd_len, fd_cap;
};

struct tx_chunk {
    uint8_t *data;
    size_t len, sent;
    int *fds;
    int nfds, fds_sent;
    struct tx_chunk *next;
};

struct tx_queue {
    struct tx_chunk *head, *tail;
    size_t queued_bytes;
    size_t limit_bytes;
    int overflow;
};

static void rx_free(struct rx_buf *r) {
    for (size_t i = 0; i < r->fd_len; i++) close(r->fds[i]);
    free(r->fds);
    free(r->data);
    memset(r, 0, sizeof(*r));
}

static int rx_pop_fd(struct rx_buf *r, int *out_fd) {
    if (r->fd_len == 0) return -1;
    *out_fd = r->fds[0];
    if (r->fd_len > 1) {
        memmove(r->fds, r->fds + 1, (r->fd_len - 1) * sizeof(int));
    }
    r->fd_len--;
    return 0;
}

static int rx_push_fd(struct rx_buf *r, int fd) {
    if (r->fd_len == r->fd_cap) {
        size_t ncap = r->fd_cap ? r->fd_cap * 2 : 32;
        int *nf = realloc(r->fds, ncap * sizeof(int));
        if (!nf) return -1;
        r->fds = nf;
        r->fd_cap = ncap;
    }
    r->fds[r->fd_len++] = fd;
    return 0;
}

/* Returns: 1 ok (or EAGAIN), 0 EOF, -1 error */
static int rx_read(struct rx_buf *r, int fd) {
    uint8_t tmp[16384];
    union {
        char buf[CMSG_SPACE(sizeof(int) * SDWL_MAX_FDS_PER_MSG)];
        struct cmsghdr align;
    } ctrl;

    for (;;) {
        struct iovec iov = { tmp, sizeof(tmp) };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrl.buf;
        msg.msg_controllen = sizeof(ctrl.buf);

        ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
            return -1;
        }
        int truncated = (msg.msg_flags & MSG_CTRUNC) != 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                size_t bytes = cm->cmsg_len >= CMSG_LEN(0) ? (cm->cmsg_len - CMSG_LEN(0)) : 0;
                size_t count = bytes / sizeof(int);
                const int *in_fds = (const int *)CMSG_DATA(cm);
                for (size_t i = 0; i < count; i++) {
                    if (truncated || rx_push_fd(r, in_fds[i]) < 0) {
                        close(in_fds[i]);
                        truncated = 1;
                    }
                }
            }
        }
        if (truncated) return -1;
        if (n == 0) return 0;
        if (r->len + (size_t)n > r->cap) {
            size_t ncap = r->cap ? r->cap * 2 : 16384;
            while (ncap < r->len + (size_t)n) ncap *= 2;
            uint8_t *nd = realloc(r->data, ncap);
            if (!nd) return -1;
            r->data = nd;
            r->cap = ncap;
        }
        memcpy(r->data + r->len, tmp, (size_t)n);
        r->len += (size_t)n;
        if (r->len > 256 * 1024) return 1; /* yield so we drain messages */
    }
}

static void tx_free(struct tx_queue *q) {
    struct tx_chunk *c = q->head;
    while (c) {
        struct tx_chunk *nx = c->next;
        if (c->fds && !c->fds_sent) {
            for (int i = 0; i < c->nfds; i++) close(c->fds[i]);
        }
        free(c->fds);
        free(c->data);
        free(c);
        c = nx;
    }
    q->head = q->tail = NULL;
    q->queued_bytes = 0;
}

/* Takes ownership of fds[0..nfds-1]. */
static int tx_enqueue(struct tx_queue *q, const void *data, size_t len, const int *fds, int nfds) {
    if (len == 0) {
        for (int i = 0; i < nfds; i++) close(fds[i]);
        return 0;
    }
    if (q->limit_bytes && q->queued_bytes + len > q->limit_bytes) {
        for (int i = 0; i < nfds; i++) close(fds[i]);
        q->overflow = 1;
        return -1;
    }
    struct tx_chunk *c = calloc(1, sizeof(*c));
    if (!c) {
        for (int i = 0; i < nfds; i++) close(fds[i]);
        q->overflow = 1;
        return -1;
    }
    c->data = malloc(len);
    if (!c->data) {
        free(c);
        for (int i = 0; i < nfds; i++) close(fds[i]);
        q->overflow = 1;
        return -1;
    }
    memcpy(c->data, data, len);
    c->len = len;
    if (nfds > 0) {
        c->fds = malloc((size_t)nfds * sizeof(int));
        if (!c->fds) {
            free(c->data);
            free(c);
            for (int i = 0; i < nfds; i++) close(fds[i]);
            q->overflow = 1;
            return -1;
        }
        memcpy(c->fds, fds, (size_t)nfds * sizeof(int));
        c->nfds = nfds;
    }
    if (q->tail) q->tail->next = c;
    else q->head = c;
    q->tail = c;
    q->queued_bytes += len;
    return 0;
}

static int tx_enqueue_u32(struct tx_queue *q, const uint32_t *words, size_t nwords) {
    return tx_enqueue(q, words, nwords * sizeof(uint32_t), NULL, 0);
}

/* Returns 0 ok, -1 error */
static int tx_flush(struct tx_queue *q, int fd) {
    while (q->head) {
        struct tx_chunk *c = q->head;
        struct iovec iov[64];
        size_t niov = 0;
        int has_unsent_fds = (c->nfds > 0 && !c->fds_sent);
        if (has_unsent_fds) {
            iov[0].iov_base = c->data + c->sent;
            iov[0].iov_len = c->len - c->sent;
            niov = 1;
        } else {
            /* Coalesce consecutive non-FD chunks into a single atomic sendmsg
             * so batched compositor bursts (e.g. wl_registry.global + sync.done)
             * arrive together just like direct libwayland-server flushes. */
            for (struct tx_chunk *cur = c; cur && niov < 64; cur = cur->next) {
                if (cur->nfds > 0 && !cur->fds_sent) break;
                iov[niov].iov_base = cur->data + cur->sent;
                iov[niov].iov_len = cur->len - cur->sent;
                niov++;
            }
        }
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = iov;
        msg.msg_iovlen = niov;
        union {
            char buf[CMSG_SPACE(sizeof(int) * SDWL_MAX_FDS_PER_MSG)];
            struct cmsghdr align;
        } ctrl;
        if (has_unsent_fds) {
            size_t fbytes = (size_t)c->nfds * sizeof(int);
            memset(ctrl.buf, 0, CMSG_SPACE(fbytes));
            msg.msg_control = ctrl.buf;
            msg.msg_controllen = CMSG_SPACE(fbytes);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(fbytes);
            memcpy(CMSG_DATA(cm), c->fds, fbytes);
        }
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        if (n == 0) return 0;
        if (has_unsent_fds) {
            for (int i = 0; i < c->nfds; i++) close(c->fds[i]);
            c->fds_sent = 1;
        }
        size_t rem = (size_t)n;
        while (rem > 0 && q->head) {
            struct tx_chunk *h = q->head;
            size_t avail = h->len - h->sent;
            size_t take = rem < avail ? rem : avail;
            h->sent += take;
            q->queued_bytes -= take;
            rem -= take;
            if (h->sent == h->len) {
                q->head = h->next;
                if (!q->head) q->tail = NULL;
                free(h->fds);
                free(h->data);
                free(h);
            }
        }
    }
    return 0;
}

/* ---------------- Proxy state ---------------- */

enum virt_kind {
    VIRT_NONE = 0,
    VIRT_SHELL,
    VIRT_SHELL_SURF,
    VIRT_XDG_BASE,
    VIRT_XDG_SURF,
    VIRT_XDG_TOP,
    VIRT_XDG_POS,
    VIRT_XDG_POPUP,
    VIRT_QT_EXT,
    VIRT_QT_EXT_SURF,
    VIRT_SEAT,
    VIRT_POINTER,
    VIRT_KEYBOARD,
    VIRT_TOUCH,
};

struct proxy_client;
struct embed_sub;

struct proxy_obj {
    struct proxy_client *client;
    uint32_t cid;
    uint32_t up_id;
    uint32_t version;
    const struct wl_interface *iface;
    uint8_t virt;
    uint8_t internal_zombie;
    uint8_t dead_client;
    uint8_t is_child_root;
    uint8_t is_embed_layer;
    uint8_t reg_saw_qt_ext;
    uint8_t reg_sent_synth_qt_ext;
    struct embed_sub *es;
};

struct embed_sub {
    struct proxy_client *owner;
    struct proxy_obj *sub_obj;
    uint32_t up_sub;
    uint32_t up_surf;
    int32_t x, y;
    int32_t applied_x, applied_y;
    uint8_t applied_pos_valid;
    uint64_t seq;
    uint64_t sub_order;
    struct embed_sub *next;
};

struct proxy_client {
    int id; /* 0 = host, >=1 = child */
    int fd;
    int alive;
    int embedded;
    int webview;
    uint32_t webview_id;
    int handshake_done;
    int mapped;
    int32_t orientation_mask;
    uint64_t last_restack_epoch;

    struct rx_buf rx;
    struct tx_queue tx;
    struct u32_map c2o; /* cid -> proxy_obj* */
    struct u32_vec srv_free;
    uint32_t next_srv_cid;

    /* Embedded child root & virtual IDs */
    struct proxy_obj *root_obj;
    uint32_t root_cid;
    uint32_t root_up_id;
    uint32_t shell_surf_cid;
    uint32_t xdg_surf_cid;
    uint32_t xdg_top_cid;
    uint32_t qt_ext_surf_cid;
    uint32_t ptr_cid;
    uint32_t kbd_cid;
    uint32_t touch_cid;
    uint32_t seat_cid;

    /* Software-mode child root subsurface (created lazily if child attaches buffer to root) */
    uint32_t sw_up_sub;
    uint64_t sw_sub_order;
    int32_t sw_applied_x, sw_applied_y;
    uint8_t sw_applied_pos_valid;
    int32_t last_sent_vis;
    uint8_t root_pending_attach;
    uint32_t root_pending_buf_up;
    uint8_t pending_root_frame;
    uint8_t pending_sub_change;
    uint8_t sent_synth_configure;

    /* MODE_WEBVIEW host-positioned subsurface */
    uint32_t wv_surf_cid;
    uint32_t wv_surf_up;
    uint32_t wv_up_sub;
    int32_t wv_applied_x, wv_applied_y;
    uint8_t wv_applied_pos_valid;
    uint8_t wv_need_parent_commit;
};

struct webview_layout {
    int used;
    uint32_t view_id;
    int32_t x, y, w, h;
    int visible;
};

struct touch_route {
    int active;
    int32_t touch_id;
    struct proxy_client *owner;
};

struct sd_wl_proxy {
    int up_fd;
    int listen_fd;
    int wake_fd;
    char listen_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int has_listen_path;

    struct rx_buf up_rx;
    struct tx_queue up_tx;
    struct u32_map up2o; /* up_id -> proxy_obj* */
    struct u32_vec up_free;
    uint32_t next_up_id;
    int up_broken;

    struct proxy_client *clients[SDWL_MAX_CLIENTS];
    int next_client_id;

    /* Host metadata */
    uint32_t host_surf_up_id;
    uint32_t host_surf_cid;
    uint32_t host_subcomp_up_id;
    uint32_t host_comp_up_id;
    uint32_t host_ext_up_id;
    uint32_t host_seat_caps;
    int host_visibility;
    int host_seat_focused;
    int host_closing;
    uint32_t last_focus_serial;
    int32_t host_orientation_mask;
    int32_t applied_orientation_mask;
    int host_w, host_h;
    int legacy_stack;

    /* Embedded stack & subsurfaces */
    struct proxy_client *embed_stack[SDWL_MAX_CLIENTS];
    int embed_stack_len;
    struct embed_sub *embed_subs;
    uint64_t embed_sub_seq;
    uint64_t host_sub_epoch;
    uint64_t next_up_sub_order;
    uint64_t max_host_sub_order;
    int need_restack_embed;
    int embed_above;
    uint32_t synth_serial;

    /* Input routing */
    struct proxy_client *kbd_owner;
    struct proxy_client *ptr_owner;
    struct touch_route touches[SDWL_MAX_TOUCHES];

    /* Callbacks */
    sd_wl_proxy_child_frame_fn on_child_frame;
    sd_wl_proxy_child_active_fn on_child_active;
    int reported_active;
    _Atomic int atomic_active;

    /* Control channel from host thread */
    pthread_mutex_t ctrl_mu;
    pthread_cond_t ctrl_cv;
    uint64_t ctrl_req_seq;
    uint64_t ctrl_ack_seq;
    int cfg_objs_dirty;
    uint32_t cfg_host_surf_cid;
    uint32_t cfg_host_subcomp_cid;
    uint32_t cfg_host_ext_cid;
    int cfg_legacy_stack;
    int cfg_size_dirty;
    int cfg_w, cfg_h;
    int cfg_listen_fd;
    char cfg_listen_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int cfg_above_dirty;
    int cfg_above;
    int cfg_host_closing;
    int cfg_stop;
    int cfg_wv_dirty;
    struct webview_layout cfg_wv_layouts[SDWL_MAX_WEBVIEWS];
    struct webview_layout wv_layouts[SDWL_MAX_WEBVIEWS];

    pthread_t thread;
    int thread_started;
};

/* ---------------- ID & wire helpers ---------------- */

static inline uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void wr_u32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}

static inline size_t pad4(size_t n) {
    return (n + 3u) & ~3u;
}

static uint32_t alloc_up_id(struct sd_wl_proxy *p) {
    if (p->up_free.len > 0) {
        return p->up_free.items[--p->up_free.len];
    }
    if (p->next_up_id >= SDWL_SRV_ID_BASE) return 0;
    return p->next_up_id++;
}

static void free_up_id(struct sd_wl_proxy *p, uint32_t id) {
    if (id >= 2 && id < SDWL_SRV_ID_BASE) {
        (void)u32_vec_push(&p->up_free, id);
    }
}

static uint32_t alloc_srv_cid(struct proxy_client *c) {
    if (c->srv_free.len > 0) {
        return c->srv_free.items[--c->srv_free.len];
    }
    if (c->next_srv_cid == 0) return 0;
    return c->next_srv_cid++;
}

static void free_srv_cid(struct proxy_client *c, uint32_t cid) {
    if (cid >= SDWL_SRV_ID_BASE) {
        (void)u32_vec_push(&c->srv_free, cid);
    }
}

static struct proxy_obj *obj_create(struct sd_wl_proxy *p, struct proxy_client *c,
                                    uint32_t cid, uint32_t up_id,
                                    const struct wl_interface *iface, uint8_t virt) {
    struct proxy_obj *o = calloc(1, sizeof(*o));
    if (!o) return NULL;
    o->client = c;
    o->cid = cid;
    o->up_id = up_id;
    o->version = 1u;
    o->iface = iface;
    o->virt = virt;
    if (c && u32_map_put(&c->c2o, cid, o) < 0) {
        free(o);
        return NULL;
    }
    if (up_id && u32_map_put(&p->up2o, up_id, o) < 0) {
        if (c) u32_map_del(&c->c2o, cid);
        free(o);
        return NULL;
    }
    return o;
}

static struct proxy_obj *obj_create_zombie(struct sd_wl_proxy *p, uint32_t up_id,
                                           const struct wl_interface *iface) {
    struct proxy_obj *z = calloc(1, sizeof(*z));
    if (!z) return NULL;
    z->up_id = up_id;
    z->iface = iface;
    z->internal_zombie = 1;
    if (u32_map_put(&p->up2o, up_id, z) < 0) {
        free(z);
        return NULL;
    }
    return z;
}

static void send_delete_id(struct proxy_client *c, uint32_t cid) {
    if (!c || !c->alive || cid >= SDWL_SRV_ID_BASE) return;
    uint32_t msg[3] = { 1u, (12u << 16) | 1u, cid };
    tx_enqueue_u32(&c->tx, msg, 3);
}

static void send_up_get_subsurface(struct sd_wl_proxy *p, uint32_t sub, uint32_t surf, uint32_t parent) {
    uint32_t msg[5] = { p->host_subcomp_up_id, (20u << 16) | 1u, sub, surf, parent };
    tx_enqueue_u32(&p->up_tx, msg, 5);
}

static void send_up_sub_destroy(struct sd_wl_proxy *p, uint32_t sub) {
    uint32_t msg[2] = { sub, (8u << 16) | 0u };
    tx_enqueue_u32(&p->up_tx, msg, 2);
}

static void send_up_sub_desync(struct sd_wl_proxy *p, uint32_t sub) {
    uint32_t msg[2] = { sub, (8u << 16) | 5u };
    tx_enqueue_u32(&p->up_tx, msg, 2);
}

static void send_up_sub_pos(struct sd_wl_proxy *p, uint32_t sub, int32_t x, int32_t y) {
    uint32_t msg[4] = { sub, (16u << 16) | 1u, (uint32_t)x, (uint32_t)y };
    tx_enqueue_u32(&p->up_tx, msg, 4);
}

static void send_up_sub_place_above(struct sd_wl_proxy *p, uint32_t sub, uint32_t sibling) {
    uint32_t msg[3] = { sub, (12u << 16) | 2u, sibling };
    tx_enqueue_u32(&p->up_tx, msg, 3);
}

static void send_up_surf_commit(struct sd_wl_proxy *p, uint32_t surf) {
    if (!surf) return;
    uint32_t msg[2] = { surf, (8u << 16) | 6u };
    tx_enqueue_u32(&p->up_tx, msg, 2);
}

static void send_up_surf_attach_null(struct sd_wl_proxy *p, uint32_t surf) {
    if (!surf) return;
    uint32_t msg[5] = { surf, (20u << 16) | 1u, 0u, 0u, 0u };
    tx_enqueue_u32(&p->up_tx, msg, 5);
}

static void send_up_empty_input_region(struct sd_wl_proxy *p, uint32_t surf) {
    if (!p->host_comp_up_id || !surf) return;
    uint32_t reg = alloc_up_id(p);
    if (!reg) return;
    if (!obj_create_zombie(p, reg, &wl_region_interface)) {
        free_up_id(p, reg);
        return;
    }
    uint32_t m_create[3] = { p->host_comp_up_id, (12u << 16) | 1u, reg };
    uint32_t m_set[3] = { surf, (12u << 16) | 5u, reg };
    uint32_t m_dest[2] = { reg, (8u << 16) | 0u };
    tx_enqueue_u32(&p->up_tx, m_create, 3);
    tx_enqueue_u32(&p->up_tx, m_set, 3);
    tx_enqueue_u32(&p->up_tx, m_dest, 2);
}

static void send_up_orientation(struct sd_wl_proxy *p, int32_t mask) {
    if (!p->host_ext_up_id || mask <= 0) return;
    if (p->applied_orientation_mask == mask) return;
    p->applied_orientation_mask = mask;
    uint32_t msg[3] = { p->host_ext_up_id, (12u << 16) | 1u, (uint32_t)mask };
    tx_enqueue_u32(&p->up_tx, msg, 3);
}

static void send_client_qt_vis(struct proxy_client *c, int32_t vis) {
    if (!c || !c->alive || !c->qt_ext_surf_cid) return;
    if (c->last_sent_vis == vis) return;
    c->last_sent_vis = vis;
    uint32_t msg[3] = { c->qt_ext_surf_cid, (12u << 16) | 0u, (uint32_t)vis };
    tx_enqueue_u32(&c->tx, msg, 3);
}

static void send_client_kbd_enter(struct proxy_client *c, uint32_t serial) {
    if (!c || !c->alive || !c->kbd_cid || !c->root_cid) return;
    uint32_t msg[5] = { c->kbd_cid, (20u << 16) | 1u, serial, c->root_cid, 0u };
    tx_enqueue_u32(&c->tx, msg, 5);
}

static void send_client_kbd_leave(struct proxy_client *c, uint32_t serial) {
    if (!c || !c->alive || !c->kbd_cid || !c->root_cid) return;
    uint32_t msg[4] = { c->kbd_cid, (16u << 16) | 2u, serial, c->root_cid };
    tx_enqueue_u32(&c->tx, msg, 4);
}

static void send_client_ptr_leave(struct proxy_client *c, uint32_t serial) {
    if (!c || !c->alive || !c->ptr_cid || !c->root_cid) return;
    uint32_t msg[4] = { c->ptr_cid, (16u << 16) | 1u, serial, c->root_cid };
    tx_enqueue_u32(&c->tx, msg, 4);
}

static void send_client_global(struct proxy_client *c, uint32_t reg_cid,
                               uint32_t name, const char *iface, uint32_t ver) {
    size_t slen = strlen(iface) + 1;
    size_t pslen = pad4(slen);
    size_t total = 8 + 4 + 4 + pslen + 4;
    uint8_t buf[256];
    if (total > sizeof(buf)) return;
    memset(buf, 0, total);
    wr_u32(buf + 0, reg_cid);
    wr_u32(buf + 4, ((uint32_t)total << 16) | 0u);
    wr_u32(buf + 8, name);
    wr_u32(buf + 12, (uint32_t)slen);
    memcpy(buf + 16, iface, slen);
    wr_u32(buf + 16 + pslen, ver);
    tx_enqueue(&c->tx, buf, total, NULL, 0);
}

static void send_child_configure(struct sd_wl_proxy *p, struct proxy_client *c) {
    if (!c || !c->alive || c->sent_synth_configure) return;
    int32_t w = p->host_w > 0 ? p->host_w : 1080;
    int32_t h = p->host_h > 0 ? p->host_h : 2160;
    if (c->webview) {
        for (int i = 0; i < SDWL_MAX_WEBVIEWS; i++) {
            if (p->wv_layouts[i].used && p->wv_layouts[i].view_id == c->webview_id &&
                p->wv_layouts[i].w > 0 && p->wv_layouts[i].h > 0) {
                w = p->wv_layouts[i].w;
                h = p->wv_layouts[i].h;
                break;
            }
        }
    }
    if (c->shell_surf_cid) {
        uint32_t msg[5] = { c->shell_surf_cid, (20u << 16) | 1u, 0u, (uint32_t)w, (uint32_t)h };
        tx_enqueue_u32(&c->tx, msg, 5);
        c->sent_synth_configure = 1;
    } else if (c->xdg_surf_cid && c->xdg_top_cid) {
        uint32_t top[7] = {
            c->xdg_top_cid, (28u << 16) | 0u,
            (uint32_t)w, (uint32_t)h,
            8u, 2u /* FULLSCREEN */, 4u /* ACTIVATED */
        };
        uint32_t xs[3] = { c->xdg_surf_cid, (12u << 16) | 0u, ++p->synth_serial };
        tx_enqueue_u32(&c->tx, top, 7);
        tx_enqueue_u32(&c->tx, xs, 3);
        c->sent_synth_configure = 1;
    }
}

/* ---------------- Embedded stack & routing ---------------- */

static struct proxy_client *active_embed(struct sd_wl_proxy *p) {
    if (!p->embed_above || p->embed_stack_len <= 0) return NULL;
    return p->embed_stack[p->embed_stack_len - 1];
}

static struct proxy_client *host_client(struct sd_wl_proxy *p) {
    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
        if (p->clients[i] && p->clients[i]->id == 0) return p->clients[i];
    }
    return NULL;
}

static void sync_focus_and_orientation(struct sd_wl_proxy *p) {
    struct proxy_client *ae = active_embed(p);
    struct proxy_client *hc = host_client(p);
    struct proxy_client *want_kbd = NULL;

    if (p->host_seat_focused) {
        if (ae && ae->kbd_cid && ae->root_cid) want_kbd = ae;
        else if (hc && !p->host_closing && hc->kbd_cid && hc->root_cid) want_kbd = hc;
    }
    int is_active = ae != NULL ? 1 : 0;
    atomic_store_explicit(&p->atomic_active, is_active, memory_order_release);
    if (is_active != p->reported_active) {
        p->reported_active = is_active;
        if (p->on_child_active) p->on_child_active(is_active);
    }
    if (p->kbd_owner != want_kbd) {
        uint32_t serial = ++p->last_focus_serial;
        if (p->kbd_owner) send_client_kbd_leave(p->kbd_owner, serial);
        p->kbd_owner = want_kbd;
        if (p->kbd_owner) send_client_kbd_enter(p->kbd_owner, serial);
    }
    if (p->ptr_owner && p->ptr_owner != (ae ? ae : hc)) {
        send_client_ptr_leave(p->ptr_owner, ++p->last_focus_serial);
        p->ptr_owner = NULL;
    }
    int32_t want_mask = (ae && ae->orientation_mask > 0) ? ae->orientation_mask : p->host_orientation_mask;
    if (want_mask > 0) send_up_orientation(p, want_mask);
}

static int recreate_sub_top(struct sd_wl_proxy *p, uint32_t *up_sub_slot,
                            struct proxy_obj *obj_or_null, uint32_t up_surf,
                            int32_t x, int32_t y) {
    if (!p->host_subcomp_up_id || !p->host_surf_up_id || !*up_sub_slot) return 0;
    uint32_t old_up = *up_sub_slot;
    uint32_t new_up = alloc_up_id(p);
    if (!new_up) return 0;
    if (obj_or_null != NULL || !u32_map_get(&p->up2o, old_up)) {
        if (!obj_create_zombie(p, old_up, &wl_subsurface_interface)) {
            free_up_id(p, new_up);
            return 0;
        }
    }
    if (obj_or_null) {
        obj_or_null->up_id = new_up;
        if (u32_map_put(&p->up2o, new_up, obj_or_null) < 0) {
            obj_or_null->up_id = old_up;
            struct proxy_obj *old_z = u32_map_del(&p->up2o, old_up);
            free(old_z);
            u32_map_put(&p->up2o, old_up, obj_or_null);
            free_up_id(p, new_up);
            return 0;
        }
    } else {
        if (!obj_create_zombie(p, new_up, &wl_subsurface_interface)) {
            free_up_id(p, new_up);
            return 0;
        }
    }
    *up_sub_slot = new_up;
    send_up_sub_destroy(p, old_up);
    send_up_get_subsurface(p, new_up, up_surf, p->host_surf_up_id);
    send_up_sub_desync(p, new_up);
    send_up_sub_pos(p, new_up, x, y);
    send_up_surf_commit(p, up_surf);
    return 1;
}

static int update_sub_pos(struct sd_wl_proxy *p, uint32_t up_sub,
                          int32_t *ax, int32_t *ay, uint8_t *valid,
                          int32_t x, int32_t y) {
    if (*valid && *ax == x && *ay == y) return 0;
    send_up_sub_pos(p, up_sub, x, y);
    *ax = x;
    *ay = y;
    *valid = 1;
    return 1;
}

static int cmp_embed_sub_seq(const void *a, const void *b) {
    const struct embed_sub *sa = *(const struct embed_sub *const *)a;
    const struct embed_sub *sb = *(const struct embed_sub *const *)b;
    if (sa->seq < sb->seq) return -1;
    if (sa->seq > sb->seq) return 1;
    return 0;
}

static int restack_embedded_subs_nocommit(struct sd_wl_proxy *p) {
    if (!p->host_surf_up_id || !p->embed_above || p->embed_stack_len <= 0) return 0;
    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
    uint32_t prev_surf = p->host_surf_up_id;
    uint64_t min_order = p->max_host_sub_order;
    int changed = 0;

    for (int i = 0; i < p->embed_stack_len; i++) {
        struct proxy_client *c = p->embed_stack[i];
        if (!c || !c->alive) continue;
        if (c->sw_up_sub && c->root_up_id) {
            int32_t sx = c->mapped ? 0 : off_x;
            int32_t sy = c->mapped ? 0 : off_y;
            if (p->legacy_stack) {
                if (c->sw_sub_order <= min_order) {
                    if (recreate_sub_top(p, &c->sw_up_sub, NULL, c->root_up_id, sx, sy)) {
                        c->sw_sub_order = ++p->next_up_sub_order;
                        c->sw_applied_x = sx;
                        c->sw_applied_y = sy;
                        c->sw_applied_pos_valid = 1;
                        changed = 1;
                    }
                }
                if (c->sw_sub_order > min_order) min_order = c->sw_sub_order;
            } else {
                send_up_sub_place_above(p, c->sw_up_sub, prev_surf);
                prev_surf = c->root_up_id;
                changed = 1;
            }
        }
        size_t cnt = 0;
        for (struct embed_sub *es = p->embed_subs; es; es = es->next) {
            if (es->owner == c) cnt++;
        }
        if (cnt > 0) {
            struct embed_sub **arr = malloc(cnt * sizeof(*arr));
            if (arr) {
                size_t k = 0;
                for (struct embed_sub *es = p->embed_subs; es; es = es->next) {
                    if (es->owner == c) arr[k++] = es;
                }
                qsort(arr, cnt, sizeof(*arr), cmp_embed_sub_seq);
                for (size_t j = 0; j < cnt; j++) {
                    struct embed_sub *es = arr[j];
                    int32_t sx = c->mapped ? es->x : off_x;
                    int32_t sy = c->mapped ? es->y : off_y;
                    if (p->legacy_stack) {
                        if (es->sub_order <= min_order) {
                            if (recreate_sub_top(p, &es->up_sub, es->sub_obj, es->up_surf, sx, sy)) {
                                es->sub_order = ++p->next_up_sub_order;
                                es->applied_x = sx;
                                es->applied_y = sy;
                                es->applied_pos_valid = 1;
                                changed = 1;
                            }
                        }
                        if (es->sub_order > min_order) min_order = es->sub_order;
                    } else {
                        send_up_sub_place_above(p, es->up_sub, prev_surf);
                        prev_surf = es->up_surf;
                        changed = 1;
                    }
                }
                free(arr);
            }
        }
        c->last_restack_epoch = p->host_sub_epoch;
    }
    p->need_restack_embed = 0;
    return changed;
}

static int apply_embed_positions_nocommit(struct sd_wl_proxy *p) {
    if (!p->host_surf_up_id) return 0;
    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
    int changed = 0;
    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
        struct proxy_client *c = p->clients[i];
        if (!c || !c->embedded || !c->sw_up_sub) continue;
        int show = p->embed_above && c->mapped;
        changed |= update_sub_pos(p, c->sw_up_sub, &c->sw_applied_x, &c->sw_applied_y,
                                  &c->sw_applied_pos_valid, show ? 0 : off_x, show ? 0 : off_y);
    }
    for (struct embed_sub *es = p->embed_subs; es; es = es->next) {
        int show = p->embed_above && es->owner && es->owner->mapped;
        changed |= update_sub_pos(p, es->up_sub, &es->applied_x, &es->applied_y,
                                  &es->applied_pos_valid, show ? es->x : off_x, show ? es->y : off_y);
    }
    return changed;
}

static void embed_activate_inner(struct sd_wl_proxy *p, struct proxy_client *c, int commit_host) {
    if (!c || !c->embedded) return;
    int was_top = (c->mapped && p->embed_stack_len > 0 && p->embed_stack[p->embed_stack_len - 1] == c);
    c->mapped = 1;
    int existing = -1;
    for (int i = 0; i < p->embed_stack_len; i++) {
        if (p->embed_stack[i] == c) { existing = i; break; }
    }
    if (existing >= 0) {
        for (int i = existing; i + 1 < p->embed_stack_len; i++) {
            p->embed_stack[i] = p->embed_stack[i + 1];
        }
        p->embed_stack[p->embed_stack_len - 1] = c;
    } else if (p->embed_stack_len < SDWL_MAX_CLIENTS) {
        p->embed_stack[p->embed_stack_len++] = c;
    }
    int changed = 0;
    if (p->embed_above && (p->need_restack_embed || c->last_restack_epoch != p->host_sub_epoch || (!was_top && p->embed_stack_len > 1))) {
        changed |= restack_embedded_subs_nocommit(p);
    }
    changed |= apply_embed_positions_nocommit(p);
    if (commit_host && changed) send_up_surf_commit(p, p->host_surf_up_id);
    send_client_qt_vis(c, p->host_visibility >= 0 ? p->host_visibility : 5);
    sync_focus_and_orientation(p);
    if (!was_top && p->embed_above && p->on_child_frame) p->on_child_frame();
}

static void embed_activate(struct sd_wl_proxy *p, struct proxy_client *c) {
    embed_activate_inner(p, c, 1);
}

static void embed_deactivate(struct sd_wl_proxy *p, struct proxy_client *c) {
    if (!c || !c->embedded) return;
    int was_in = 0;
    c->mapped = 0;
    for (int i = 0; i < p->embed_stack_len; i++) {
        if (p->embed_stack[i] == c) {
            for (int j = i; j + 1 < p->embed_stack_len; j++) {
                p->embed_stack[j] = p->embed_stack[j + 1];
            }
            p->embed_stack_len--;
            was_in = 1;
            break;
        }
    }
    for (int i = 0; i < SDWL_MAX_TOUCHES; i++) {
        if (p->touches[i].active && p->touches[i].owner == c) {
            p->touches[i].active = 0;
        }
    }
    if (was_in) {
        int changed = apply_embed_positions_nocommit(p);
        sync_focus_and_orientation(p);
        if (changed) send_up_surf_commit(p, p->host_surf_up_id);
    }
}

static void remove_embed_sub(struct sd_wl_proxy *p, struct embed_sub *target) {
    struct embed_sub **pp = &p->embed_subs;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            free(target);
            return;
        }
        pp = &(*pp)->next;
    }
}

/* ---------------- Client teardown ---------------- */

static void disconnect_client(struct sd_wl_proxy *p, struct proxy_client *c) {
    if (!c || !c->alive) return;
    c->alive = 0;
    if (c->embedded) {
        embed_deactivate(p, c);
        if (c->sw_up_sub) {
            send_up_sub_destroy(p, c->sw_up_sub);
            c->sw_up_sub = 0;
        }
        if (c->wv_up_sub) {
            send_up_sub_destroy(p, c->wv_up_sub);
            c->wv_up_sub = 0;
            c->wv_surf_up = 0;
            c->wv_surf_cid = 0;
            if (p->host_surf_up_id) send_up_surf_commit(p, p->host_surf_up_id);
        }
        /* Drop embed_sub records for this client */
        struct embed_sub **pp = &p->embed_subs;
        while (*pp) {
            if ((*pp)->owner == c) {
                struct embed_sub *dead = *pp;
                *pp = dead->next;
                if (dead->sub_obj) dead->sub_obj->es = NULL;
                free(dead);
            } else {
                pp = &(*pp)->next;
            }
        }
    }
    if (p->kbd_owner == c) p->kbd_owner = NULL;
    if (p->ptr_owner == c) p->ptr_owner = NULL;
    for (int i = 0; i < SDWL_MAX_TOUCHES; i++) {
        if (p->touches[i].active && p->touches[i].owner == c) p->touches[i].active = 0;
    }

    /* Collect and destroy all upstream objects owned by a child client in safe order. */
    if (c->id != 0 && !p->up_broken) {
        for (int pass = 0; pass < 4; pass++) {
            for (size_t i = 0; i < c->c2o.cap; i++) {
                if (c->c2o.slots[i].state != 1) continue;
                struct proxy_obj *o = c->c2o.slots[i].val;
                if (!o || o->up_id == 0 || o->dead_client) continue;
                if (cleanup_pass_for(o->iface) != pass) continue;
                uint32_t dop = 0;
                if (destructor_opcode(o->iface, o->version, &dop)) {
                    uint32_t msg[2] = { o->up_id, (8u << 16) | dop };
                    tx_enqueue_u32(&p->up_tx, msg, 2);
                    o->dead_client = 1;
                }
            }
        }
        send_up_surf_commit(p, p->host_surf_up_id);
    }

    /* Detach remaining objects from client; keep upstream ones as zombies until delete_id
     * (or until the compositor reuses a server-allocated 0xff000000+ id). */
    for (size_t i = 0; i < c->c2o.cap; i++) {
        if (c->c2o.slots[i].state != 1) continue;
        struct proxy_obj *o = c->c2o.slots[i].val;
        if (!o) continue;
        if (o->up_id == 0) {
            free(o);
        } else {
            o->client = NULL;
            o->internal_zombie = 1;
        }
    }
    u32_map_free(&c->c2o);
    u32_vec_free(&c->srv_free);
    rx_free(&c->rx);
    tx_free(&c->tx);
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }

    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
        if (p->clients[i] == c) p->clients[i] = NULL;
    }
    if (c->embedded) {
        sync_focus_and_orientation(p);
        fprintf(stderr, "SDWLPROXY=child_disconnected|id=%d\n", c->id);
    }
    free(c);
}

/* ---------------- Generic message rewriting ---------------- */

static int remap_message(struct sd_wl_proxy *p,
                         struct proxy_client *c,
                         const struct wl_message *meta,
                         uint32_t parent_ver,
                         int to_upstream,
                         uint8_t *buf, size_t len,
                         struct rx_buf *in_rx,
                         int *out_fds, int *out_nfds) {
    *out_nfds = 0;
    size_t off = 8;
    int tidx = 0;
    const char *sig = meta->signature ? meta->signature : "";
    while (*sig) {
        char ch = *sig++;
        if ((ch >= '0' && ch <= '9') || ch == '?') continue;
        switch (ch) {
        case 'i':
        case 'u':
        case 'f':
            if (off + 4 > len) return -1;
            off += 4;
            tidx++;
            break;
        case 's':
        case 'a': {
            if (off + 4 > len) return -1;
            uint32_t slen = rd_u32(buf + off);
            off += 4;
            size_t padded = pad4(slen);
            if (padded < slen || off + padded > len) return -1;
            off += padded;
            tidx++;
            break;
        }
        case 'o': {
            if (off + 4 > len) return -1;
            uint32_t id = rd_u32(buf + off);
            if (id != 0) {
                if (to_upstream) {
                    struct proxy_obj *o = (id == 1) ? NULL : u32_map_get(&c->c2o, id);
                    if (id == 1) {
                        wr_u32(buf + off, 1u);
                    } else if (!o || o->up_id == 0) {
                        return -1;
                    } else {
                        wr_u32(buf + off, o->up_id);
                    }
                } else {
                    if (id == 1) {
                        wr_u32(buf + off, 1u);
                    } else {
                        struct proxy_obj *o = u32_map_get(&p->up2o, id);
                        if (!o || o->client != c || o->internal_zombie) {
                            /* Nullable cross-client reference (e.g. keyboard/pointer focus) */
                            wr_u32(buf + off, 0u);
                        } else {
                            wr_u32(buf + off, o->cid);
                        }
                    }
                }
            }
            off += 4;
            tidx++;
            break;
        }
        case 'n': {
            if (off + 4 > len) return -1;
            const struct wl_interface *niface = (meta->types && meta->types[tidx]) ? meta->types[tidx] : NULL;
            if (!niface) return -1; /* untyped new_id must be handled specially */
            uint32_t id = rd_u32(buf + off);
            if (id == 0) return -1;
            if (to_upstream) {
                uint32_t uid = alloc_up_id(p);
                if (!uid) return -1;
                struct proxy_obj *no = obj_create(p, c, id, uid, niface, VIRT_NONE);
                if (!no) {
                    free_up_id(p, uid);
                    return -1;
                }
                no->version = parent_ver > 0 ? parent_ver : 1u;
                wr_u32(buf + off, uid);
            } else {
                struct proxy_obj *stale = u32_map_del(&p->up2o, id);
                if (stale) {
                    if (!stale->internal_zombie && stale->client && stale->client->alive) {
                        u32_map_del(&stale->client->c2o, stale->cid);
                        if (stale->cid >= SDWL_SRV_ID_BASE) free_srv_cid(stale->client, stale->cid);
                    }
                    free(stale);
                }
                if (!c || !c->alive) {
                    /* Zombie owner received server-allocated object; destroy it immediately. */
                    uint32_t dop = 0;
                    if (destructor_opcode(niface, parent_ver, &dop)) {
                        uint32_t dm[2] = { id, (8u << 16) | dop };
                        tx_enqueue_u32(&p->up_tx, dm, 2);
                    }
                    return -2; /* drop cleanly */
                }
                uint32_t cid = alloc_srv_cid(c);
                if (!cid) return -1;
                struct proxy_obj *no = obj_create(p, c, cid, id, niface, VIRT_NONE);
                if (!no) {
                    free_srv_cid(c, cid);
                    return -1;
                }
                no->version = parent_ver > 0 ? parent_ver : 1u;
                wr_u32(buf + off, cid);
            }
            off += 4;
            tidx++;
            break;
        }
        case 'h': {
            int fd = -1;
            if (rx_pop_fd(in_rx, &fd) < 0) return -1;
            if (*out_nfds >= SDWL_MAX_FDS_PER_MSG) {
                close(fd);
                return -1;
            }
            out_fds[(*out_nfds)++] = fd;
            tidx++;
            break;
        }
        default:
            return -1;
        }
    }
    return 0;
}

static void close_fds(const int *fds, int n) {
    for (int i = 0; i < n; i++) close(fds[i]);
}

/* ---------------- Virtual child object handling ---------------- */

static void bind_child_root(struct proxy_client *c, struct proxy_obj *surf) {
    if (c->webview) return; /* MODE_WEBVIEW mounts directly via ensure_webview_subsurface */
    if (!c->root_obj && surf && iface_is(surf->iface, &wl_surface_interface)) {
        surf->is_child_root = 1;
        c->root_obj = surf;
        c->root_cid = surf->cid;
        c->root_up_id = surf->up_id;
    }
}

static int handle_virtual_request(struct sd_wl_proxy *p, struct proxy_client *c,
                                  struct proxy_obj *obj, uint16_t op,
                                  const uint8_t *msg, size_t len) {
    switch (obj->virt) {
    case VIRT_SHELL:
        if (op == 0 && len >= 16) { /* get_shell_surface(no) */
            uint32_t ncid = rd_u32(msg + 8);
            uint32_t scid = rd_u32(msg + 12);
            struct proxy_obj *surf = u32_map_get(&c->c2o, scid);
            if (!surf || !obj_create(p, c, ncid, 0, &wl_shell_surface_interface, VIRT_SHELL_SURF)) return -1;
            bind_child_root(c, surf);
            c->shell_surf_cid = ncid;
            c->sent_synth_configure = 0;
        }
        return 0;
    case VIRT_SHELL_SURF:
        if (op == 3 || op == 5) { /* set_toplevel / set_fullscreen */
            send_child_configure(p, c);
        }
        return 0;
    case VIRT_XDG_BASE:
        if (op == 0) { /* destroy */
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        } else if (op == 1 && len >= 12) { /* create_positioner */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &xdg_positioner_interface, VIRT_XDG_POS)) return -1;
        } else if (op == 2 && len >= 16) { /* get_xdg_surface(no) */
            uint32_t ncid = rd_u32(msg + 8);
            uint32_t scid = rd_u32(msg + 12);
            struct proxy_obj *surf = u32_map_get(&c->c2o, scid);
            if (!surf || !obj_create(p, c, ncid, 0, &xdg_surface_interface, VIRT_XDG_SURF)) return -1;
            bind_child_root(c, surf);
            c->xdg_surf_cid = ncid;
            c->sent_synth_configure = 0;
        }
        return 0;
    case VIRT_XDG_SURF:
        if (op == 0) {
            if (c->xdg_surf_cid == obj->cid) c->xdg_surf_cid = 0;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        } else if (op == 1 && len >= 12) { /* get_toplevel */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &xdg_toplevel_interface, VIRT_XDG_TOP)) return -1;
            c->xdg_top_cid = ncid;
            send_child_configure(p, c);
        } else if (op == 2 && len >= 12) { /* get_popup */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &xdg_popup_interface, VIRT_XDG_POPUP)) return -1;
        }
        return 0;
    case VIRT_XDG_TOP:
        if (op == 0) {
            if (c->xdg_top_cid == obj->cid) c->xdg_top_cid = 0;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    case VIRT_XDG_POS:
    case VIRT_XDG_POPUP:
        if (op == 0) {
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    case VIRT_QT_EXT:
        if (op == 0 && len >= 16) { /* get_extended_surface(no) */
            uint32_t ncid = rd_u32(msg + 8);
            uint32_t scid = rd_u32(msg + 12);
            struct proxy_obj *surf = u32_map_get(&c->c2o, scid);
            if (!surf || !obj_create(p, c, ncid, 0, &qt_extended_surface_interface, VIRT_QT_EXT_SURF)) return -1;
            bind_child_root(c, surf);
            c->qt_ext_surf_cid = ncid;
            c->last_sent_vis = -1;
            int32_t init_vis = p->host_visibility >= 0 ? p->host_visibility : 5;
            send_client_qt_vis(c, init_vis);
        }
        return 0;
    case VIRT_QT_EXT_SURF:
        if (op == 1 && len >= 12) { /* set_content_orientation_mask(i) */
            int32_t mask = (int32_t)rd_u32(msg + 8);
            c->orientation_mask = mask > 0 ? mask : 1;
            if (active_embed(p) == c) send_up_orientation(p, c->orientation_mask);
        } else if (op == 3) { /* raise */
            embed_activate(p, c);
        } else if (op == 4) { /* lower */
            embed_deactivate(p, c);
        }
        return 0;
    case VIRT_SEAT:
        if (op == 0 && len >= 12) { /* get_pointer */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &wl_pointer_interface, VIRT_POINTER)) return -1;
            c->ptr_cid = ncid;
        } else if (op == 1 && len >= 12) { /* get_keyboard */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &wl_keyboard_interface, VIRT_KEYBOARD)) return -1;
            c->kbd_cid = ncid;
            sync_focus_and_orientation(p);
        } else if (op == 2 && len >= 12) { /* get_touch */
            uint32_t ncid = rd_u32(msg + 8);
            if (!obj_create(p, c, ncid, 0, &wl_touch_interface, VIRT_TOUCH)) return -1;
            c->touch_cid = ncid;
        } else if (op == 3) { /* release */
            if (c->seat_cid == obj->cid) c->seat_cid = 0;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    case VIRT_POINTER:
        if (op == 1) {
            if (c->ptr_cid == obj->cid) c->ptr_cid = 0;
            if (p->ptr_owner == c) p->ptr_owner = NULL;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    case VIRT_KEYBOARD:
        if (op == 0) {
            if (c->kbd_cid == obj->cid) c->kbd_cid = 0;
            if (p->kbd_owner == c) p->kbd_owner = NULL;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    case VIRT_TOUCH:
        if (op == 0) {
            if (c->touch_cid == obj->cid) c->touch_cid = 0;
            u32_map_del(&c->c2o, obj->cid);
            send_delete_id(c, obj->cid);
            free(obj);
        }
        return 0;
    default:
        return 0;
    }
}

static const struct webview_layout *find_webview_layout(const struct sd_wl_proxy *p, uint32_t view_id) {
    for (int i = 0; i < SDWL_MAX_WEBVIEWS; i++) {
        if (p->wv_layouts[i].used && p->wv_layouts[i].view_id == view_id) {
            return &p->wv_layouts[i];
        }
    }
    return NULL;
}

static int apply_webview_positions_nocommit(struct sd_wl_proxy *p) {
    int changed = 0;
    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
        struct proxy_client *c = p->clients[i];
        if (!c || !c->alive || !c->webview || !c->wv_up_sub) continue;
        const struct webview_layout *wl = find_webview_layout(p, c->webview_id);
        int show = (wl && wl->visible && wl->w > 0 && wl->h > 0 && !p->host_closing);
        int32_t tx = show ? wl->x : off_x;
        int32_t ty = show ? wl->y : off_y;
        if (!c->wv_applied_pos_valid || c->wv_applied_x != tx || c->wv_applied_y != ty) {
            send_up_sub_pos(p, c->wv_up_sub, tx, ty);
            c->wv_applied_x = tx;
            c->wv_applied_y = ty;
            c->wv_applied_pos_valid = 1;
            changed = 1;
        }
    }
    return changed;
}

static void ensure_webview_subsurface(struct sd_wl_proxy *p, struct proxy_client *c,
                                      uint32_t surf_cid, uint32_t surf_up) {
    if (c->wv_up_sub || !surf_up || !p->host_subcomp_up_id || !p->host_surf_up_id) return;
    uint32_t sub = alloc_up_id(p);
    if (!sub) return;
    if (!obj_create_zombie(p, sub, &wl_subsurface_interface)) {
        free_up_id(p, sub);
        return;
    }
    c->wv_surf_cid = surf_cid;
    c->wv_surf_up = surf_up;
    c->wv_up_sub = sub;
    send_up_empty_input_region(p, surf_up);
    send_up_get_subsurface(p, sub, surf_up, p->host_surf_up_id);
    send_up_sub_desync(p, sub);
    const struct webview_layout *wl = find_webview_layout(p, c->webview_id);
    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
    int show = (wl && wl->visible && wl->w > 0 && wl->h > 0 && !p->host_closing);
    int32_t sx = show ? wl->x : off_x;
    int32_t sy = show ? wl->y : off_y;
    send_up_sub_pos(p, sub, sx, sy);
    c->wv_applied_x = sx;
    c->wv_applied_y = sy;
    c->wv_applied_pos_valid = 1;
    c->wv_need_parent_commit = 1;
    fprintf(stderr, "SDWLPROXY=webview_subsurface|client=%d|view_id=%u|up_sub=%u|pos=%d,%d|visible=%d\n",
            c->id, c->webview_id, sub, sx, sy, show);
}

static void ensure_child_sw_subsurface(struct sd_wl_proxy *p, struct proxy_client *c) {
    if (c->sw_up_sub || !c->root_up_id || !p->host_subcomp_up_id || !p->host_surf_up_id) return;
    uint32_t sub = alloc_up_id(p);
    if (!sub) return;
    if (!obj_create_zombie(p, sub, &wl_subsurface_interface)) {
        free_up_id(p, sub);
        return;
    }
    c->sw_up_sub = sub;
    c->sw_sub_order = ++p->next_up_sub_order;
    if (p->embed_stack_len > 1 && p->embed_stack[p->embed_stack_len - 1] != c) {
        p->need_restack_embed = 1;
    }
    send_up_empty_input_region(p, c->root_up_id);
    send_up_get_subsurface(p, sub, c->root_up_id, p->host_surf_up_id);
    send_up_sub_desync(p, sub);
    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
    int32_t sx = p->embed_above ? 0 : off_x;
    int32_t sy = p->embed_above ? 0 : off_y;
    send_up_sub_pos(p, sub, sx, sy);
    c->sw_applied_x = sx;
    c->sw_applied_y = sy;
    c->sw_applied_pos_valid = 1;
}

static void flush_synth_qt_ext_for_child(struct proxy_client *c) {
    for (size_t i = 0; i < c->c2o.cap; i++) {
        if (c->c2o.slots[i].state != 1) continue;
        struct proxy_obj *o = c->c2o.slots[i].val;
        if (o && iface_is(o->iface, &wl_registry_interface) && !o->reg_saw_qt_ext && !o->reg_sent_synth_qt_ext) {
            o->reg_sent_synth_qt_ext = 1;
            send_client_global(c, o->cid, SDWL_SYNTH_QT_EXT_NAME, "qt_surface_extension", 1);
        }
    }
}

/* ---------------- Client -> Upstream dispatch ---------------- */

static int process_client_messages(struct sd_wl_proxy *p, struct proxy_client *c) {
    if (c->id != 0 && !c->handshake_done) {
        if (c->rx.len < SDWL_HANDSHAKE_LEN) return 0;
        if (c->rx.data[0] != SDWL_MAGIC_0 || c->rx.data[1] != SDWL_MAGIC_1 ||
            c->rx.data[2] != SDWL_MAGIC_2 || c->rx.data[3] != SDWL_MAGIC_3 ||
            c->rx.data[4] != SDWL_PROTO_VER) {
            return -1;
        }
        uint8_t mode = c->rx.data[5];
        if (mode == SD_WL_PROXY_MODE_EMBEDDED) {
            c->embedded = 1;
            c->webview = 0;
            c->handshake_done = 1;
            c->orientation_mask = 0;
            c->rx.len -= SDWL_HANDSHAKE_LEN;
            if (c->rx.len > 0) memmove(c->rx.data, c->rx.data + SDWL_HANDSHAKE_LEN, c->rx.len);
            fprintf(stderr, "SDWLPROXY=child_connected|id=%d|mode=embedded\n", c->id);
        } else if (mode == SD_WL_PROXY_MODE_WEBVIEW) {
            if (c->rx.len < SDWL_WEBVIEW_HANDSHAKE_LEN) return 0;
            c->embedded = 1;
            c->webview = 1;
            c->webview_id = rd_u32(c->rx.data + 8);
            c->handshake_done = 1;
            c->orientation_mask = 0;
            c->rx.len -= SDWL_WEBVIEW_HANDSHAKE_LEN;
            if (c->rx.len > 0) memmove(c->rx.data, c->rx.data + SDWL_WEBVIEW_HANDSHAKE_LEN, c->rx.len);
            fprintf(stderr, "SDWLPROXY=child_connected|id=%d|mode=webview|view_id=%u\n", c->id, c->webview_id);
        } else {
            return -1;
        }
    }

    size_t consumed = 0;
    while (c->rx.len - consumed >= 8) {
        const uint8_t *hdr = c->rx.data + consumed;
        uint32_t obj_id = rd_u32(hdr);
        uint32_t word1 = rd_u32(hdr + 4);
        uint16_t op = (uint16_t)(word1 & 0xffffu);
        uint16_t mlen = (uint16_t)(word1 >> 16);
        if (mlen < 8 || (mlen & 3u) != 0) return -1;
        if (c->rx.len - consumed < mlen) break;

        uint8_t local_buf[4096];
        uint8_t *out = mlen <= sizeof(local_buf) ? local_buf : malloc(mlen);
        if (!out) return -1;
        memcpy(out, hdr, mlen);
        int out_fds[SDWL_MAX_FDS_PER_MSG];
        int out_nfds = 0;
        int forward = 1;
        int rc = 0;

        if (obj_id == 1) { /* wl_display */
            if (op == 0 && mlen == 12) { /* sync(n) */
                uint32_t ncid = rd_u32(out + 8);
                uint32_t uid = alloc_up_id(p);
                if (!uid || !obj_create(p, c, ncid, uid, &wl_callback_interface, VIRT_NONE)) {
                    if (uid) free_up_id(p, uid);
                    rc = -1;
                } else {
                    if (c->embedded) {
                        /* Tag callback to also emit synthetic qt_surface_extension if upstream lacks it. */
                        struct proxy_obj *cb = u32_map_get(&c->c2o, ncid);
                        if (cb) cb->reg_saw_qt_ext = 0;
                    }
                    wr_u32(out + 8, uid);
                }
            } else if (op == 1 && mlen == 12) { /* get_registry(n) */
                uint32_t ncid = rd_u32(out + 8);
                uint32_t uid = alloc_up_id(p);
                if (!uid || !obj_create(p, c, ncid, uid, &wl_registry_interface, VIRT_NONE)) {
                    if (uid) free_up_id(p, uid);
                    rc = -1;
                } else {
                    wr_u32(out + 8, uid);
                }
            } else {
                rc = -1;
            }
        } else {
            struct proxy_obj *obj = u32_map_get(&c->c2o, obj_id);
            if (!obj || !obj->iface) {
                rc = -1;
            } else if (obj->virt != VIRT_NONE) {
                forward = 0;
                rc = handle_virtual_request(p, c, obj, op, out, mlen);
            } else if (iface_is(obj->iface, &wl_registry_interface) && op == 0) {
                /* bind(u name, s interface, u version, n id) */
                if (mlen < 20) {
                    rc = -1;
                } else {
                    uint32_t slen = rd_u32(out + 12);
                    size_t pslen = pad4(slen);
                    if (slen == 0 || 16 + pslen + 8 != mlen || out[16 + slen - 1] != '\0') {
                        rc = -1;
                    } else {
                        const char *iname = (const char *)(out + 16);
                        uint32_t ver = rd_u32(out + 16 + pslen);
                        uint32_t ncid = rd_u32(out + 16 + pslen + 4);
                        const struct known_global *kg = find_known_global(iname);
                        if (!kg || (c->embedded && !kg->child_allow)) {
                            fprintf(stderr, "SDWLPROXY=reject_bind|client=%d|iface=%s|ver=%u\n", c->id, iname, ver);
                            rc = -1;
                        } else if (c->embedded && kg->child_virtual) {
                            forward = 0;
                            uint8_t vk = VIRT_NONE;
                            if (iface_is(kg->iface, &wl_shell_interface)) vk = VIRT_SHELL;
                            else if (iface_is(kg->iface, &xdg_wm_base_interface)) vk = VIRT_XDG_BASE;
                            else if (iface_is(kg->iface, &qt_surface_extension_interface)) vk = VIRT_QT_EXT;
                            else if (iface_is(kg->iface, &wl_seat_interface)) vk = VIRT_SEAT;
                            if (!obj_create(p, c, ncid, 0, kg->iface, vk)) {
                                rc = -1;
                            } else if (vk == VIRT_SEAT) {
                                c->seat_cid = ncid;
                                uint32_t caps = c->webview ? 0u : (p->host_seat_caps ? p->host_seat_caps : 7u);
                                uint32_t cm[3] = { ncid, (12u << 16) | 0u, caps };
                                tx_enqueue_u32(&c->tx, cm, 3);
                            }
                        } else {
                            uint32_t uid = alloc_up_id(p);
                            uint32_t mver = known_max_ver(kg);
                            uint32_t bver = ver > mver ? mver : (ver > 0 ? ver : 1u);
                            if (ver != bver) wr_u32(out + 16 + pslen, bver);
                            struct proxy_obj *bound = uid ? obj_create(p, c, ncid, uid, kg->iface, VIRT_NONE) : NULL;
                            if (!bound) {
                                if (uid) free_up_id(p, uid);
                                rc = -1;
                            } else {
                                bound->version = bver;
                                wr_u32(out + 0, obj->up_id);
                                wr_u32(out + 16 + pslen + 4, uid);
                                if (c->id == 0) {
                                    if (iface_is(kg->iface, &wl_compositor_interface) && !p->host_comp_up_id) p->host_comp_up_id = uid;
                                    if (iface_is(kg->iface, &wl_subcompositor_interface) && !p->host_subcomp_up_id) p->host_subcomp_up_id = uid;
                                }
                            }
                        }
                    }
                }
            } else if (op >= (uint16_t)obj->iface->method_count ||
                       (c->embedded && obj->version > 0 &&
                        message_since_version(obj->iface->methods[op].signature, NULL) > obj->version)) {
                rc = -1;
            } else if (c->embedded && iface_is(obj->iface, &wl_subcompositor_interface) && op == 1 && mlen == 20) {
                /* get_subsurface(new_id id, object surface, object parent) */
                uint32_t ncid = rd_u32(out + 8);
                uint32_t lcid = rd_u32(out + 12);
                uint32_t pcid = rd_u32(out + 16);
                struct proxy_obj *lsurf = u32_map_get(&c->c2o, lcid);
                struct proxy_obj *psurf = u32_map_get(&c->c2o, pcid);
                if (!lsurf || !psurf || !lsurf->up_id || !psurf->up_id) {
                    rc = -1;
                } else {
                    uint32_t uid = alloc_up_id(p);
                    struct proxy_obj *sobj = uid ? obj_create(p, c, ncid, uid, &wl_subsurface_interface, VIRT_NONE) : NULL;
                    if (!sobj) {
                        if (uid) free_up_id(p, uid);
                        rc = -1;
                    } else {
                        int reparented = (psurf == c->root_obj && p->host_surf_up_id != 0);
                        uint32_t target_parent = reparented ? p->host_surf_up_id : psurf->up_id;
                        wr_u32(out + 0, obj->up_id);
                        wr_u32(out + 8, uid);
                        wr_u32(out + 12, lsurf->up_id);
                        wr_u32(out + 16, target_parent);
                        if (reparented) {
                            struct embed_sub *es = calloc(1, sizeof(*es));
                            if (es) {
                                es->owner = c;
                                es->sub_obj = sobj;
                                es->up_sub = uid;
                                es->up_surf = lsurf->up_id;
                                es->seq = ++p->embed_sub_seq;
                                es->next = p->embed_subs;
                                p->embed_subs = es;
                                sobj->es = es;
                                lsurf->is_embed_layer = 1;
                                c->pending_sub_change = 1;
                            }
                            if (tx_enqueue(&p->up_tx, out, mlen, NULL, 0) < 0) rc = -1;
                            forward = 0;
                            if (rc == 0) {
                                uint64_t order = ++p->next_up_sub_order;
                                if (es) es->sub_order = order;
                                if (p->embed_stack_len > 1 && p->embed_stack[p->embed_stack_len - 1] != c) {
                                    p->need_restack_embed = 1;
                                }
                                if (!(p->embed_above && c->mapped)) {
                                    int off_x = -4 * (p->host_w > 0 ? p->host_w : 1080);
                                    int off_y = -4 * (p->host_h > 0 ? p->host_h : 2160);
                                    send_up_sub_pos(p, uid, off_x, off_y);
                                    if (es) { es->applied_x = off_x; es->applied_y = off_y; es->applied_pos_valid = 1; }
                                } else if (es) {
                                    es->applied_x = 0;
                                    es->applied_y = 0;
                                    es->applied_pos_valid = 1;
                                }
                            }
                        }
                    }
                }
            } else if (c->embedded && iface_is(obj->iface, &wl_subsurface_interface) && obj->es && op == 1 && mlen == 16) {
                /* set_position(ii) */
                int32_t x = (int32_t)rd_u32(out + 8);
                int32_t y = (int32_t)rd_u32(out + 12);
                obj->es->x = x;
                obj->es->y = y;
                c->pending_sub_change = 1;
                if (!(p->embed_above && c->mapped)) {
                    x = -4 * (p->host_w > 0 ? p->host_w : 1080);
                    y = -4 * (p->host_h > 0 ? p->host_h : 2160);
                }
                obj->es->applied_x = x;
                obj->es->applied_y = y;
                obj->es->applied_pos_valid = 1;
                wr_u32(out + 0, obj->up_id);
                wr_u32(out + 8, (uint32_t)x);
                wr_u32(out + 12, (uint32_t)y);
            } else if (c->embedded && iface_is(obj->iface, &wl_subsurface_interface) && obj->es && (op == 2 || op == 3)) {
                /* place_above / place_below: if sibling is child_root, map to host_surf_up_id */
                uint32_t sib_cid = rd_u32(out + 8);
                struct proxy_obj *sib = u32_map_get(&c->c2o, sib_cid);
                wr_u32(out + 0, obj->up_id);
                if (sib == c->root_obj && p->host_surf_up_id) {
                    wr_u32(out + 8, p->host_surf_up_id);
                } else if (sib && sib->up_id) {
                    wr_u32(out + 8, sib->up_id);
                } else {
                    forward = 0;
                }
            } else if (c->embedded && obj->is_child_root && iface_is(obj->iface, &wl_surface_interface)) {
                if (op == 1 && mlen == 20) { /* attach(?oii) */
                    uint32_t bcid = rd_u32(out + 8);
                    struct proxy_obj *bobj = bcid ? u32_map_get(&c->c2o, bcid) : NULL;
                    c->root_pending_attach = 1;
                    c->root_pending_buf_up = (bobj && bobj->up_id) ? bobj->up_id : 0;
                    if (c->root_pending_buf_up != 0) {
                        ensure_child_sw_subsurface(p, c);
                        wr_u32(out + 0, obj->up_id);
                        wr_u32(out + 8, c->root_pending_buf_up);
                    } else {
                        forward = 0;
                    }
                } else if (op == 3 && mlen == 12) { /* frame(n) -> host_surf_up_id */
                    uint32_t ncid = rd_u32(out + 8);
                    uint32_t uid = alloc_up_id(p);
                    if (!uid || !obj_create(p, c, ncid, uid, &wl_callback_interface, VIRT_NONE)) {
                        if (uid) free_up_id(p, uid);
                        rc = -1;
                    } else {
                        wr_u32(out + 0, p->host_surf_up_id ? p->host_surf_up_id : obj->up_id);
                        wr_u32(out + 8, uid);
                        c->pending_root_frame = 1;
                    }
                } else if (op == 6 && mlen == 8) { /* commit() */
                    forward = 0;
                    if (c->root_pending_attach) {
                        c->root_pending_attach = 0;
                        if (c->root_pending_buf_up == 0) {
                            if (c->sw_up_sub) {
                                send_up_surf_attach_null(p, obj->up_id);
                                send_up_surf_commit(p, obj->up_id);
                            }
                            embed_deactivate(p, c);
                        } else {
                            send_up_surf_commit(p, obj->up_id);
                            if (!c->mapped) embed_activate_inner(p, c, 0);
                            else if (p->embed_above && p->on_child_frame) p->on_child_frame();
                            send_up_surf_commit(p, p->host_surf_up_id);
                        }
                    } else if (c->pending_root_frame || c->pending_sub_change) {
                        c->pending_root_frame = 0;
                        c->pending_sub_change = 0;
                        send_up_surf_commit(p, p->host_surf_up_id);
                    }
                    if (!c->sent_synth_configure && (c->shell_surf_cid || (c->xdg_surf_cid && c->xdg_top_cid))) {
                        send_child_configure(p, c);
                    }
                } else if (op == 0) { /* destroy */
                    obj->dead_client = 1;
                    c->root_obj = NULL;
                    c->root_cid = 0;
                    c->root_up_id = 0;
                    wr_u32(out + 0, obj->up_id);
                } else if (op == 2 || op == 9) { /* damage / damage_buffer: only forward in software mode */
                    if (c->sw_up_sub || c->root_pending_buf_up) {
                        wr_u32(out + 0, obj->up_id);
                    } else {
                        forward = 0;
                    }
                } else {
                    const struct wl_message *meta = &obj->iface->methods[op];
                    rc = remap_message(p, c, meta, obj->version, 1, out, mlen, &c->rx, out_fds, &out_nfds);
                    wr_u32(out + 0, obj->up_id);
                }
            } else {
                const struct wl_message *meta = &obj->iface->methods[op];
                uint32_t new_cid_hint = (mlen >= 12) ? rd_u32(out + 8) : 0;
                uint32_t arg1_cid_hint = (mlen >= 16) ? rd_u32(out + 12) : 0;
                rc = remap_message(p, c, meta, obj->version, 1, out, mlen, &c->rx, out_fds, &out_nfds);
                if (rc == 0) {
                    wr_u32(out + 0, obj->up_id);
                    if (c->id == 0) {
                        if (iface_is(obj->iface, &wl_seat_interface)) {
                            if (op == 0) c->ptr_cid = new_cid_hint;
                            else if (op == 1) c->kbd_cid = new_cid_hint;
                            else if (op == 2) c->touch_cid = new_cid_hint;
                        } else if (iface_is(obj->iface, &wl_shell_interface) && op == 0) {
                            struct proxy_obj *so = u32_map_get(&c->c2o, arg1_cid_hint);
                            if (so && !p->host_surf_up_id) {
                                p->host_surf_up_id = so->up_id;
                                p->host_surf_cid = so->cid;
                                c->root_cid = so->cid;
                                c->root_up_id = so->up_id;
                            }
                        } else if (iface_is(obj->iface, &xdg_wm_base_interface) && op == 2) {
                            struct proxy_obj *so = u32_map_get(&c->c2o, arg1_cid_hint);
                            if (so && !p->host_surf_up_id) {
                                p->host_surf_up_id = so->up_id;
                                p->host_surf_cid = so->cid;
                                c->root_cid = so->cid;
                                c->root_up_id = so->up_id;
                            }
                        } else if (iface_is(obj->iface, &qt_surface_extension_interface) && op == 0) {
                            struct proxy_obj *eo = u32_map_get(&c->c2o, new_cid_hint);
                            if (eo && !p->host_ext_up_id) {
                                p->host_ext_up_id = eo->up_id;
                                c->qt_ext_surf_cid = eo->cid;
                            }
                        } else if (iface_is(obj->iface, &qt_extended_surface_interface) && op == 1 && mlen >= 12) {
                            int32_t mask = (int32_t)rd_u32(out + 8);
                            p->host_orientation_mask = mask > 0 ? mask : 1;
                            if (active_embed(p) != NULL) {
                                forward = 0; /* active embedded child owns orientation */
                            } else {
                                p->applied_orientation_mask = p->host_orientation_mask;
                            }
                        } else if (iface_is(obj->iface, &wl_subcompositor_interface) && op == 1) {
                            if (!(mlen >= 20 && p->host_surf_up_id && rd_u32(out + 16) != p->host_surf_up_id)) {
                                p->host_sub_epoch++;
                                p->max_host_sub_order = ++p->next_up_sub_order;
                                if (p->embed_stack_len > 0) p->need_restack_embed = 1;
                            }
                        } else if (iface_is(obj->iface, &wl_surface_interface) && op == 6 &&
                                   obj->up_id == p->host_surf_up_id) {
                            if (p->need_restack_embed && p->embed_above && p->embed_stack_len > 0) {
                                restack_embedded_subs_nocommit(p);
                            }
                            if (tx_enqueue(&p->up_tx, out, mlen, out_fds, out_nfds) < 0) rc = -1;
                            out_nfds = 0;
                            forward = 0;
                        }
                    } else if (c->webview) {
                        if (iface_is(obj->iface, &wl_surface_interface)) {
                            if (op == 1 && mlen >= 12) { /* attach(?oii) */
                                uint32_t buf_up = rd_u32(out + 8);
                                if (buf_up != 0 && !c->wv_up_sub) {
                                    ensure_webview_subsurface(p, c, obj->cid, obj->up_id);
                                }
                            } else if (op == 6 && obj->up_id == c->wv_surf_up) { /* commit */
                                if (tx_enqueue(&p->up_tx, out, mlen, out_fds, out_nfds) < 0) rc = -1;
                                out_nfds = 0;
                                forward = 0;
                                if (rc == 0 && c->wv_need_parent_commit && p->host_surf_up_id) {
                                    c->wv_need_parent_commit = 0;
                                    send_up_surf_commit(p, p->host_surf_up_id);
                                }
                            } else if (op == 0 && obj->up_id == c->wv_surf_up && c->wv_up_sub) { /* destroy */
                                send_up_sub_destroy(p, c->wv_up_sub);
                                c->wv_up_sub = 0;
                                c->wv_surf_up = 0;
                                c->wv_surf_cid = 0;
                                if (p->host_surf_up_id) send_up_surf_commit(p, p->host_surf_up_id);
                            }
                        }
                    } else if (c->embedded) {
                        if (iface_is(obj->iface, &wl_subsurface_interface) && op == 0 && obj->es) {
                            remove_embed_sub(p, obj->es);
                            obj->es = NULL;
                            c->pending_sub_change = 1;
                        } else if (obj->is_embed_layer && iface_is(obj->iface, &wl_surface_interface) && op == 6) {
                            if (tx_enqueue(&p->up_tx, out, mlen, out_fds, out_nfds) < 0) rc = -1;
                            out_nfds = 0;
                            forward = 0;
                            if (rc == 0 && c->mapped && p->embed_above && p->on_child_frame) {
                                p->on_child_frame();
                            }
                        }
                    }
                    if (rc == 0 && is_destructor_request(obj->iface, obj->version, op)) {
                        if (c->id == 0) {
                            if (iface_is(obj->iface, &wl_pointer_interface) && c->ptr_cid == obj->cid) c->ptr_cid = 0;
                            if (iface_is(obj->iface, &wl_keyboard_interface) && c->kbd_cid == obj->cid) c->kbd_cid = 0;
                            if (iface_is(obj->iface, &wl_touch_interface) && c->touch_cid == obj->cid) c->touch_cid = 0;
                        }
                        if (obj->cid >= SDWL_SRV_ID_BASE) {
                            u32_map_del(&c->c2o, obj->cid);
                            free_srv_cid(c, obj->cid);
                            obj->client = NULL;
                            obj->internal_zombie = 1;
                            obj->dead_client = 1;
                        } else {
                            obj->dead_client = 1;
                        }
                    }
                }
            }
        }

        if (rc < 0) {
            close_fds(out_fds, out_nfds);
            if (out != local_buf) free(out);
            return -1;
        }
        if (forward) {
            if (tx_enqueue(&p->up_tx, out, mlen, out_fds, out_nfds) < 0) {
                if (out != local_buf) free(out);
                return -1;
            }
        } else {
            close_fds(out_fds, out_nfds);
        }
        if (out != local_buf) free(out);
        consumed += mlen;
    }

    if (consumed > 0) {
        c->rx.len -= consumed;
        if (c->rx.len > 0) memmove(c->rx.data, c->rx.data + consumed, c->rx.len);
    }
    return 0;
}

/* ---------------- Upstream -> Client dispatch ---------------- */

static struct touch_route *find_touch_route(struct sd_wl_proxy *p, int32_t tid, int create) {
    struct touch_route *empty = NULL;
    for (int i = 0; i < SDWL_MAX_TOUCHES; i++) {
        if (p->touches[i].active && p->touches[i].touch_id == tid) return &p->touches[i];
        if (!p->touches[i].active && !empty) empty = &p->touches[i];
    }
    if (create && empty) {
        empty->active = 1;
        empty->touch_id = tid;
        empty->owner = NULL;
        return empty;
    }
    return NULL;
}

static int process_upstream_messages(struct sd_wl_proxy *p) {
    size_t consumed = 0;
    while (p->up_rx.len - consumed >= 8) {
        const uint8_t *hdr = p->up_rx.data + consumed;
        uint32_t obj_id = rd_u32(hdr);
        uint32_t word1 = rd_u32(hdr + 4);
        uint16_t op = (uint16_t)(word1 & 0xffffu);
        uint16_t mlen = (uint16_t)(word1 >> 16);
        if (mlen < 8 || (mlen & 3u) != 0) return -1;
        if (p->up_rx.len - consumed < mlen) break;

        uint8_t local_buf[4096];
        uint8_t *out = mlen <= sizeof(local_buf) ? local_buf : malloc(mlen);
        if (!out) return -1;
        memcpy(out, hdr, mlen);
        int out_fds[SDWL_MAX_FDS_PER_MSG];
        int out_nfds = 0;

        if (obj_id == 1) { /* wl_display */
            if (op == 1 && mlen == 12) { /* delete_id(u) */
                uint32_t uid = rd_u32(out + 8);
                struct proxy_obj *o = u32_map_del(&p->up2o, uid);
                free_up_id(p, uid);
                if (o) {
                    if (!o->internal_zombie && o->client && o->client->alive) {
                        u32_map_del(&o->client->c2o, o->cid);
                        send_delete_id(o->client, o->cid);
                    }
                    free(o);
                }
            } else if (op == 0 && mlen >= 20) { /* error(ous) */
                uint32_t err_obj = rd_u32(out + 8);
                uint32_t code = rd_u32(out + 12);
                uint32_t slen = rd_u32(out + 16);
                const char *emsg = (20 + slen <= mlen && slen > 0 && out[20 + slen - 1] == '\0')
                                       ? (const char *)(out + 20) : "?";
                struct proxy_obj *eo = u32_map_get(&p->up2o, err_obj);
                fprintf(stderr, "SDWLPROXY=upstream_error|up_obj=%u|client=%d|iface=%s|code=%u|msg=%s\n",
                        err_obj, (eo && eo->client) ? eo->client->id : -1,
                        (eo && eo->iface) ? eo->iface->name : "?", code, emsg);
                struct proxy_client *hc = host_client(p);
                if (hc && hc->alive) {
                    wr_u32(out + 8, (eo && eo->client == hc) ? eo->cid : 1u);
                    tx_enqueue(&hc->tx, out, mlen, NULL, 0);
                }
                if (out != local_buf) free(out);
                return -1;
            }
        } else {
            struct proxy_obj *obj = u32_map_get(&p->up2o, obj_id);
            if (!obj || !obj->iface || op >= (uint16_t)obj->iface->event_count) {
                fprintf(stderr, "SDWLPROXY=unknown_upstream_event|up_obj=%u|op=%u\n", obj_id, op);
                if (out != local_buf) free(out);
                return -1;
            }
            const struct wl_message *meta = &obj->iface->events[op];
            struct proxy_client *c = obj->internal_zombie ? NULL : obj->client;

            if (!c || !c->alive) {
                /* Drain any fds and destroy any newly created server-side object. */
                int rc = remap_message(p, NULL, meta, obj->version, 0, out, mlen, &p->up_rx, out_fds, &out_nfds);
                close_fds(out_fds, out_nfds);
                (void)rc;
            } else if (iface_is(obj->iface, &wl_registry_interface) && op == 0) {
                /* global(u name, s interface, u version) */
                if (mlen >= 20) {
                    uint32_t gname = rd_u32(out + 8);
                    uint32_t slen = rd_u32(out + 12);
                    size_t pslen = pad4(slen);
                    if (slen > 0 && 16 + pslen + 4 == mlen && out[16 + slen - 1] == '\0') {
                        const char *iname = (const char *)(out + 16);
                        uint32_t gver = rd_u32(out + 16 + pslen);
                        if (strcmp(iname, "qt_surface_extension") == 0) obj->reg_saw_qt_ext = 1;
                        const struct known_global *kg = find_known_global(iname);
                        if (kg && (!c->embedded || kg->child_allow)) {
                            uint32_t mver = known_max_ver(kg);
                            if (gver > mver) gver = mver;
                            send_client_global(c, obj->cid, gname, iname, gver);
                        }
                    }
                }
            } else if (iface_is(obj->iface, &wl_callback_interface) && op == 0) {
                if (c->embedded) flush_synth_qt_ext_for_child(c);
                wr_u32(out + 0, obj->cid);
                tx_enqueue(&c->tx, out, mlen, NULL, 0);
            } else if (c->id == 0 && iface_is(obj->iface, &wl_seat_interface) && op == 0 && mlen >= 12) {
                p->host_seat_caps = rd_u32(out + 8);
                wr_u32(out + 0, obj->cid);
                tx_enqueue(&c->tx, out, mlen, NULL, 0);
                for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
                    struct proxy_client *ch = p->clients[i];
                    if (ch && ch->alive && ch->embedded && ch->seat_cid) {
                        uint32_t cm[3] = { ch->seat_cid, (12u << 16) | 0u, p->host_seat_caps };
                        tx_enqueue_u32(&ch->tx, cm, 3);
                    }
                }
            } else if (c->id == 0 && iface_is(obj->iface, &qt_extended_surface_interface) && op == 0 && mlen >= 12) {
                int32_t vis = (int32_t)rd_u32(out + 8);
                p->host_visibility = vis;
                wr_u32(out + 0, obj->cid);
                tx_enqueue(&c->tx, out, mlen, NULL, 0);
                struct proxy_client *ae = active_embed(p);
                if (ae) send_client_qt_vis(ae, vis);
            } else if (c->id == 0 && iface_is(obj->iface, &wl_touch_interface)) {
                struct proxy_client *ae = active_embed(p);
                if (op == 0 && mlen >= 32) { /* down(serial, time, surface, id, x, y) */
                    uint32_t up_s = rd_u32(out + 16);
                    int32_t tid = (int32_t)rd_u32(out + 20);
                    struct proxy_obj *up_so = up_s ? u32_map_get(&p->up2o, up_s) : NULL;
                    struct proxy_client *dst = (ae && ae->touch_cid && ae->root_cid &&
                                                (up_s == p->host_surf_up_id || up_s == 0 ||
                                                 (up_so && (up_so->client == ae || up_so->client == c || up_so->client == NULL))))
                                                   ? ae : c;
                    struct touch_route *tr = find_touch_route(p, tid, 1);
                    if (tr) tr->owner = dst;
                    uint32_t host_target_cid = (up_so && up_so->client == c && !up_so->internal_zombie)
                                                   ? up_so->cid : (p->host_surf_cid ? p->host_surf_cid : c->root_cid);
                    wr_u32(out + 0, dst == c ? obj->cid : dst->touch_cid);
                    wr_u32(out + 16, dst == c ? host_target_cid : dst->root_cid);
                    tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                } else if ((op == 1 && mlen >= 20) || (op == 2 && mlen >= 24)) { /* up / motion */
                    int32_t tid = (int32_t)rd_u32(out + (op == 1 ? 16 : 12));
                    struct touch_route *tr = find_touch_route(p, tid, 0);
                    struct proxy_client *dst = (tr && tr->owner && tr->owner->alive) ? tr->owner : c;
                    if (op == 1 && tr) tr->active = 0;
                    uint32_t tcid = dst == c ? obj->cid : dst->touch_cid;
                    if (tcid) {
                        wr_u32(out + 0, tcid);
                        tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                    }
                } else if (op == 3 || op == 4) { /* frame / cancel */
                    wr_u32(out + 0, obj->cid);
                    tx_enqueue(&c->tx, out, mlen, NULL, 0);
                    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
                        struct proxy_client *ch = p->clients[i];
                        if (!ch || !ch->alive || !ch->embedded || !ch->touch_cid) continue;
                        if (op == 4 || ch == ae) {
                            wr_u32(out + 0, ch->touch_cid);
                            tx_enqueue(&ch->tx, out, mlen, NULL, 0);
                        }
                    }
                    if (op == 4) {
                        for (int i = 0; i < SDWL_MAX_TOUCHES; i++) p->touches[i].active = 0;
                    }
                }
            } else if (c->id == 0 && iface_is(obj->iface, &wl_pointer_interface)) {
                struct proxy_client *ae = active_embed(p);
                if (op == 0 && mlen >= 24) { /* enter(serial, surface, x, y) */
                    struct proxy_client *dst = (ae && ae->ptr_cid && ae->root_cid) ? ae : c;
                    p->ptr_owner = dst;
                    wr_u32(out + 0, dst == c ? obj->cid : dst->ptr_cid);
                    wr_u32(out + 12, dst == c ? (p->host_surf_cid ? p->host_surf_cid : c->root_cid) : dst->root_cid);
                    tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                } else if (op == 1 && mlen >= 16) { /* leave(serial, surface) */
                    struct proxy_client *dst = (p->ptr_owner && p->ptr_owner->alive) ? p->ptr_owner : c;
                    p->ptr_owner = NULL;
                    uint32_t pcid = dst == c ? obj->cid : dst->ptr_cid;
                    if (pcid) {
                        wr_u32(out + 0, pcid);
                        wr_u32(out + 12, dst == c ? (p->host_surf_cid ? p->host_surf_cid : c->root_cid) : dst->root_cid);
                        tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                    }
                } else {
                    struct proxy_client *dst = (p->ptr_owner && p->ptr_owner->alive) ? p->ptr_owner : c;
                    uint32_t pcid = dst == c ? obj->cid : dst->ptr_cid;
                    if (pcid) {
                        wr_u32(out + 0, pcid);
                        tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                    }
                }
            } else if (c->id == 0 && iface_is(obj->iface, &wl_keyboard_interface)) {
                if (op == 0) { /* keymap(u, h, u) -> host only */
                    int rc = remap_message(p, c, meta, obj->version, 0, out, mlen, &p->up_rx, out_fds, &out_nfds);
                    if (rc == 0) {
                        wr_u32(out + 0, obj->cid);
                        tx_enqueue(&c->tx, out, mlen, out_fds, out_nfds);
                    } else {
                        close_fds(out_fds, out_nfds);
                    }
                } else if (op == 1 && mlen >= 20) { /* enter(serial, surface, keys) */
                    uint32_t target_up = rd_u32(out + 12);
                    if (!p->host_surf_up_id || target_up == p->host_surf_up_id) {
                        p->last_focus_serial = rd_u32(out + 8);
                        p->host_seat_focused = 1;
                        struct proxy_client *ae = active_embed(p);
                        struct proxy_client *dst = (ae && ae->kbd_cid && ae->root_cid)
                                ? ae : (!p->host_closing ? c : NULL);
                        if (p->kbd_owner && p->kbd_owner != dst) {
                            send_client_kbd_leave(p->kbd_owner, p->last_focus_serial);
                        }
                        p->kbd_owner = dst;
                        if (dst) {
                            wr_u32(out + 0, dst == c ? obj->cid : dst->kbd_cid);
                            wr_u32(out + 12, dst == c ? (p->host_surf_cid ? p->host_surf_cid : c->root_cid) : dst->root_cid);
                            tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                        }
                    }
                } else if (op == 2 && mlen >= 16) { /* leave(serial, surface) */
                    uint32_t target_up = rd_u32(out + 12);
                    if (!p->host_surf_up_id || target_up == p->host_surf_up_id) {
                        p->last_focus_serial = rd_u32(out + 8);
                        p->host_seat_focused = 0;
                        if (p->kbd_owner && p->kbd_owner->alive) {
                            struct proxy_client *dst = p->kbd_owner;
                            p->kbd_owner = NULL;
                            uint32_t kcid = dst == c ? obj->cid : dst->kbd_cid;
                            if (kcid) {
                                wr_u32(out + 0, kcid);
                                wr_u32(out + 12, dst == c ? (p->host_surf_cid ? p->host_surf_cid : c->root_cid) : dst->root_cid);
                                tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                            }
                        }
                    }
                } else { /* key / modifiers / repeat_info */
                    struct proxy_client *dst = (p->kbd_owner && p->kbd_owner->alive) ? p->kbd_owner : c;
                    uint32_t kcid = dst == c ? obj->cid : dst->kbd_cid;
                    if (kcid) {
                        wr_u32(out + 0, kcid);
                        tx_enqueue(&dst->tx, out, mlen, NULL, 0);
                    }
                }
            } else {
                int rc = remap_message(p, c, meta, obj->version, 0, out, mlen, &p->up_rx, out_fds, &out_nfds);
                if (rc == 0) {
                    wr_u32(out + 0, obj->cid);
                    tx_enqueue(&c->tx, out, mlen, out_fds, out_nfds);
                } else {
                    close_fds(out_fds, out_nfds);
                    if (rc == -1) {
                        fprintf(stderr, "SDWLPROXY=remap_upstream_failed|iface=%s|op=%u\n", obj->iface->name, op);
                        if (out != local_buf) free(out);
                        return -1;
                    }
                }
            }
        }

        if (out != local_buf) free(out);
        consumed += mlen;
    }

    if (consumed > 0) {
        p->up_rx.len -= consumed;
        if (p->up_rx.len > 0) memmove(p->up_rx.data, p->up_rx.data + consumed, p->up_rx.len);
    }
    return 0;
}

/* ---------------- Control & event loop ---------------- */

static void apply_control(struct sd_wl_proxy *p) {
    struct proxy_client *hc = host_client(p);
    if (hc && hc->alive) {
        (void)rx_read(&hc->rx, hc->fd);
        (void)process_client_messages(p, hc);
    }

    pthread_mutex_lock(&p->ctrl_mu);
    if (p->cfg_objs_dirty) {
        p->cfg_objs_dirty = 0;
        p->legacy_stack = p->cfg_legacy_stack;
        if (hc && hc->alive) {
            if (p->cfg_host_surf_cid) {
                struct proxy_obj *so = u32_map_get(&hc->c2o, p->cfg_host_surf_cid);
                if (so && so->up_id) {
                    p->host_surf_cid = so->cid;
                    p->host_surf_up_id = so->up_id;
                    hc->root_cid = so->cid;
                    hc->root_up_id = so->up_id;
                }
            }
            if (p->cfg_host_subcomp_cid) {
                struct proxy_obj *sc = u32_map_get(&hc->c2o, p->cfg_host_subcomp_cid);
                if (sc && sc->up_id) p->host_subcomp_up_id = sc->up_id;
            }
            if (p->cfg_host_ext_cid) {
                struct proxy_obj *eo = u32_map_get(&hc->c2o, p->cfg_host_ext_cid);
                if (eo && eo->up_id) {
                    p->host_ext_up_id = eo->up_id;
                    hc->qt_ext_surf_cid = eo->cid;
                }
            }
        }
    }
    if (p->cfg_size_dirty) {
        p->cfg_size_dirty = 0;
        if (p->cfg_w > 0) p->host_w = p->cfg_w;
        if (p->cfg_h > 0) p->host_h = p->cfg_h;
    }
    if (p->cfg_listen_fd >= 0) {
        if (p->listen_fd >= 0) close(p->listen_fd);
        if (p->has_listen_path && strcmp(p->listen_path, p->cfg_listen_path) != 0) {
            unlink(p->listen_path);
        }
        p->listen_fd = p->cfg_listen_fd;
        p->cfg_listen_fd = -1;
        memcpy(p->listen_path, p->cfg_listen_path, sizeof(p->listen_path));
        p->cfg_listen_path[0] = '\0';
        p->has_listen_path = p->listen_path[0] != '\0';
    }
    int above_changed = 0;
    int new_above = p->embed_above;
    if (p->cfg_above_dirty) {
        p->cfg_above_dirty = 0;
        if (p->embed_above != p->cfg_above) {
            new_above = p->cfg_above;
            above_changed = 1;
        }
    }
    int closing_changed = 0;
    if (p->cfg_host_closing && !p->host_closing) {
        p->host_closing = 1;
        closing_changed = 1;
    }
    int wv_changed = 0;
    if (p->cfg_wv_dirty) {
        p->cfg_wv_dirty = 0;
        memcpy(p->wv_layouts, p->cfg_wv_layouts, sizeof(p->wv_layouts));
        wv_changed = 1;
    }
    p->ctrl_ack_seq = p->ctrl_req_seq;
    pthread_cond_broadcast(&p->ctrl_cv);
    pthread_mutex_unlock(&p->ctrl_mu);

    int host_commit_needed = 0;
    if (above_changed) {
        p->embed_above = new_above;
        int changed = 0;
        if (p->embed_above && p->embed_stack_len > 0) {
            changed |= restack_embedded_subs_nocommit(p);
        }
        changed |= apply_embed_positions_nocommit(p);
        host_commit_needed |= changed;
        sync_focus_and_orientation(p);
    } else if (closing_changed) {
        sync_focus_and_orientation(p);
    }
    if (wv_changed || closing_changed) {
        host_commit_needed |= apply_webview_positions_nocommit(p);
    }
    if (host_commit_needed && p->host_surf_up_id) {
        send_up_surf_commit(p, p->host_surf_up_id);
    }
}

static void accept_children(struct sd_wl_proxy *p) {
    if (p->listen_fd < 0) return;
    for (;;) {
        int cfd = accept4(p->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            return;
        }
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 || cred.uid != getuid()) {
            close(cfd);
            continue;
        }
        int slot = -1;
        for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
            if (!p->clients[i]) { slot = i; break; }
        }
        if (slot < 0) {
            close(cfd);
            continue;
        }
        struct proxy_client *c = calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            continue;
        }
        c->id = p->next_client_id++;
        c->fd = cfd;
        c->alive = 1;
        c->next_srv_cid = SDWL_SRV_ID_BASE;
        c->last_sent_vis = -1;
        c->tx.limit_bytes = SDWL_CHILD_TX_LIMIT;
        p->clients[slot] = c;
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void mark_up_broken(struct sd_wl_proxy *p) {
    pthread_mutex_lock(&p->ctrl_mu);
    p->up_broken = 1;
    pthread_cond_broadcast(&p->ctrl_cv);
    pthread_mutex_unlock(&p->ctrl_mu);
}

static void *proxy_main(void *arg) {
    struct sd_wl_proxy *p = arg;
    int64_t stop_deadline = 0;

    for (;;) {
        pthread_mutex_lock(&p->ctrl_mu);
        int stopping = p->cfg_stop;
        int ctrl_pending = p->ctrl_req_seq != p->ctrl_ack_seq;
        pthread_mutex_unlock(&p->ctrl_mu);

        if (ctrl_pending) apply_control(p);
        if (stopping && stop_deadline == 0) stop_deadline = now_ms() + 150;

        /* Flush queued output */
        if (!p->up_broken) {
            if (p->up_tx.overflow || (p->up_tx.head && tx_flush(&p->up_tx, p->up_fd) < 0)) {
                mark_up_broken(p);
            }
        }
        for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
            struct proxy_client *c = p->clients[i];
            if (!c || !c->alive) continue;
            if (c->tx.overflow || (c->tx.head && tx_flush(&c->tx, c->fd) < 0)) {
                disconnect_client(p, c);
            }
        }

        if (p->up_broken) break;
        if (stopping) {
            struct proxy_client *hc = host_client(p);
            if ((!hc || !hc->alive) && !p->up_tx.head) break;
            if (now_ms() >= stop_deadline) break;
        }

        struct pollfd pfds[3 + SDWL_MAX_CLIENTS];
        int pmap[3 + SDWL_MAX_CLIENTS]; /* -1=wake, -2=up, -3=listen, >=0=client slot */
        nfds_t nfds = 0;

        pfds[nfds] = (struct pollfd){ p->wake_fd, POLLIN, 0 };
        pmap[nfds++] = -1;

        pfds[nfds] = (struct pollfd){ p->up_fd, POLLIN | (p->up_tx.head ? POLLOUT : 0), 0 };
        pmap[nfds++] = -2;

        if (p->listen_fd >= 0 && !stopping) {
            pfds[nfds] = (struct pollfd){ p->listen_fd, POLLIN, 0 };
            pmap[nfds++] = -3;
        }

        for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
            struct proxy_client *c = p->clients[i];
            if (!c || !c->alive) continue;
            pfds[nfds] = (struct pollfd){ c->fd, POLLIN | (c->tx.head ? POLLOUT : 0), 0 };
            pmap[nfds++] = i;
        }

        int timeout = stopping ? 20 : -1;
        int rc = poll(pfds, nfds, timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (nfds_t i = 0; i < nfds; i++) {
            short ev = pfds[i].revents;
            if (!ev) continue;
            int tag = pmap[i];
            if (tag == -1) {
                uint64_t v;
                while (read(p->wake_fd, &v, sizeof(v)) > 0) {}
            } else if (tag == -3) {
                accept_children(p);
            } else if (tag == -2) {
                if (ev & (POLLIN | POLLHUP)) {
                    int r = rx_read(&p->up_rx, p->up_fd);
                    if (r < 0 || process_upstream_messages(p) < 0 || r == 0) {
                        mark_up_broken(p);
                    }
                }
                if (ev & POLLERR) mark_up_broken(p);
            } else {
                struct proxy_client *c = p->clients[tag];
                if (!c || !c->alive) continue;
                if (ev & (POLLIN | POLLHUP)) {
                    int r = rx_read(&c->rx, c->fd);
                    if (r < 0 || process_client_messages(p, c) < 0 || r == 0) {
                        disconnect_client(p, c);
                        continue;
                    }
                }
                if (ev & POLLERR) {
                    disconnect_client(p, c);
                }
            }
        }
    }

    /* Final drain attempt for host's shutdown requests */
    if (!p->up_broken && p->up_tx.head) {
        (void)tx_flush(&p->up_tx, p->up_fd);
    }

    for (int i = 0; i < SDWL_MAX_CLIENTS; i++) {
        if (p->clients[i]) disconnect_client(p, p->clients[i]);
    }
    mark_up_broken(p);
    return NULL;
}

/* ---------------- Public API ---------------- */

static int connect_unix_path(const char *path, int nonblock) {
    if (!path || !path[0]) { errno = EINVAL; return -1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (nonblock) {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return fd;
}

static int connect_upstream_wayland(void) {
    const char *ws = getenv("WAYLAND_SOCKET");
    if (ws && ws[0]) {
        char *end = NULL;
        long fd = strtol(ws, &end, 10);
        if (end && *end == '\0' && fd >= 0) {
            unsetenv("WAYLAND_SOCKET");
            int fl = fcntl((int)fd, F_GETFD);
            if (fl >= 0) fcntl((int)fd, F_SETFD, fl | FD_CLOEXEC);
            int sfl = fcntl((int)fd, F_GETFL);
            if (sfl >= 0) fcntl((int)fd, F_SETFL, sfl | O_NONBLOCK);
            return (int)fd;
        }
    }
    const char *name = getenv("WAYLAND_DISPLAY");
    if (!name || !name[0]) name = "wayland-0";
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (name[0] == '/') {
        if (strlen(name) >= sizeof(path)) { errno = ENAMETOOLONG; return -1; }
        strcpy(path, name);
    } else {
        const char *dir = getenv("XDG_RUNTIME_DIR");
        if (!dir || !dir[0]) { errno = ENOENT; return -1; }
        int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (n < 0 || (size_t)n >= sizeof(path)) { errno = ENAMETOOLONG; return -1; }
    }
    return connect_unix_path(path, 1);
}

static void proxy_wake_and_wait(struct sd_wl_proxy *p) {
    uint64_t seq = ++p->ctrl_req_seq;
    uint64_t one = 1;
    if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += 2;
    while (p->ctrl_ack_seq < seq && !p->up_broken) {
        if (pthread_cond_timedwait(&p->ctrl_cv, &p->ctrl_mu, &dl) == ETIMEDOUT) break;
    }
}

struct sd_wl_proxy *sd_wl_proxy_create(int *out_host_fd,
                                       int *out_upstream_fd,
                                       sd_wl_proxy_child_frame_fn on_child_frame,
                                       sd_wl_proxy_child_active_fn on_child_active) {
    if (!out_host_fd) return NULL;
    int up_fd = connect_upstream_wayland();
    if (up_fd < 0) return NULL;
    int sp[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0) {
        close(up_fd);
        return NULL;
    }
    int fl = fcntl(sp[1], F_GETFL);
    if (fl >= 0) fcntl(sp[1], F_SETFL, fl | O_NONBLOCK);

    int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wfd < 0) {
        close(sp[0]);
        close(sp[1]);
        close(up_fd);
        return NULL;
    }

    struct sd_wl_proxy *p = calloc(1, sizeof(*p));
    struct proxy_client *hc = calloc(1, sizeof(*hc));
    if (!p || !hc) {
        free(p);
        free(hc);
        close(wfd);
        close(sp[0]);
        close(sp[1]);
        close(up_fd);
        return NULL;
    }
    p->up_fd = up_fd;
    p->listen_fd = -1;
    p->cfg_listen_fd = -1;
    p->wake_fd = wfd;
    p->next_up_id = 2;
    p->next_client_id = 1;
    p->host_visibility = -1;
    p->host_orientation_mask = 1;
    p->embed_above = 1;
    p->on_child_frame = on_child_frame;
    p->on_child_active = on_child_active;
    pthread_mutex_init(&p->ctrl_mu, NULL);
    pthread_condattr_t cv_attr;
    if (pthread_condattr_init(&cv_attr) == 0) {
        pthread_condattr_setclock(&cv_attr, CLOCK_MONOTONIC);
        pthread_cond_init(&p->ctrl_cv, &cv_attr);
        pthread_condattr_destroy(&cv_attr);
    } else {
        pthread_cond_init(&p->ctrl_cv, NULL);
    }

    hc->id = 0;
    hc->fd = sp[1];
    hc->alive = 1;
    hc->handshake_done = 1;
    hc->next_srv_cid = SDWL_SRV_ID_BASE;
    hc->last_sent_vis = -1;
    p->clients[0] = hc;

    if (pthread_create(&p->thread, NULL, proxy_main, p) != 0) {
        disconnect_client(p, hc);
        pthread_cond_destroy(&p->ctrl_cv);
        pthread_mutex_destroy(&p->ctrl_mu);
        close(wfd);
        close(sp[0]);
        close(up_fd);
        free(p);
        return NULL;
    }
    p->thread_started = 1;
    *out_host_fd = sp[0];
    if (out_upstream_fd) *out_upstream_fd = up_fd;
    return p;
}

void sd_wl_proxy_set_host_objects(struct sd_wl_proxy *p,
                                  uint32_t host_surface_cid,
                                  uint32_t host_subcompositor_cid,
                                  uint32_t host_ext_surface_cid,
                                  int legacy_subsurface_stack) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    p->cfg_host_surf_cid = host_surface_cid;
    p->cfg_host_subcomp_cid = host_subcompositor_cid;
    p->cfg_host_ext_cid = host_ext_surface_cid;
    p->cfg_legacy_stack = legacy_subsurface_stack ? 1 : 0;
    p->cfg_objs_dirty = 1;
    proxy_wake_and_wait(p);
    pthread_mutex_unlock(&p->ctrl_mu);
}

void sd_wl_proxy_set_host_size(struct sd_wl_proxy *p, int width, int height) {
    if (!p || width <= 0 || height <= 0) return;
    pthread_mutex_lock(&p->ctrl_mu);
    p->cfg_w = width;
    p->cfg_h = height;
    p->cfg_size_dirty = 1;
    proxy_wake_and_wait(p);
    pthread_mutex_unlock(&p->ctrl_mu);
}

int sd_wl_proxy_listen(struct sd_wl_proxy *p, const char *sock_path) {
    if (!p || !sock_path || !sock_path[0]) { errno = EINVAL; return -1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    struct stat st;
    if (lstat(sock_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != getuid()) { errno = EPERM; return -1; }
        if (unlink(sock_path) < 0) return -1;
    }
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) return -1;
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, sock_path);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        chmod(sock_path, 0600) < 0 ||
        listen(lfd, 8) < 0) {
        int saved = errno;
        close(lfd);
        unlink(sock_path);
        errno = saved;
        return -1;
    }
    pthread_mutex_lock(&p->ctrl_mu);
    if (p->cfg_listen_fd >= 0) {
        close(p->cfg_listen_fd);
        p->cfg_listen_fd = -1;
        if (p->cfg_listen_path[0] != '\0' && strcmp(p->cfg_listen_path, sock_path) != 0) {
            unlink(p->cfg_listen_path);
        }
        p->cfg_listen_path[0] = '\0';
    }
    p->cfg_listen_fd = lfd;
    strcpy(p->cfg_listen_path, sock_path);
    proxy_wake_and_wait(p);
    int failed_adopt = (p->cfg_listen_fd >= 0);
    int broken = p->up_broken;
    if (failed_adopt) {
        close(p->cfg_listen_fd);
        p->cfg_listen_fd = -1;
        if (p->cfg_listen_path[0] != '\0') {
            unlink(p->cfg_listen_path);
            p->cfg_listen_path[0] = '\0';
        }
    }
    pthread_mutex_unlock(&p->ctrl_mu);
    if (failed_adopt) {
        errno = broken ? EPIPE : ETIMEDOUT;
        return -1;
    }
    fprintf(stderr, "SDWLPROXY=listening|path=%s\n", sock_path);
    return 0;
}

void sd_wl_proxy_set_host_closing(struct sd_wl_proxy *p) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    if (!p->cfg_host_closing) {
        p->cfg_host_closing = 1;
        ++p->ctrl_req_seq;
        uint64_t one = 1;
        if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
    }
    pthread_mutex_unlock(&p->ctrl_mu);
}

void sd_wl_proxy_set_embed_above(struct sd_wl_proxy *p, int above) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    p->cfg_above = above ? 1 : 0;
    p->cfg_above_dirty = 1;
    ++p->ctrl_req_seq;
    uint64_t one = 1;
    if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
    pthread_mutex_unlock(&p->ctrl_mu);
}

int sd_wl_proxy_has_active_child(struct sd_wl_proxy *p) {
    if (!p) return 0;
    return atomic_load_explicit(&p->atomic_active, memory_order_acquire);
}

void sd_wl_proxy_destroy(struct sd_wl_proxy *p) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    p->cfg_stop = 1;
    uint64_t one = 1;
    if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
    pthread_mutex_unlock(&p->ctrl_mu);
    if (p->thread_started) {
        pthread_join(p->thread, NULL);
    }
    if (p->cfg_listen_fd >= 0) close(p->cfg_listen_fd);
    if (p->listen_fd >= 0) close(p->listen_fd);
    if (p->has_listen_path) unlink(p->listen_path);
    if (p->cfg_listen_path[0] != '\0' &&
        (!p->has_listen_path || strcmp(p->cfg_listen_path, p->listen_path) != 0)) {
        unlink(p->cfg_listen_path);
    }
    if (p->wake_fd >= 0) close(p->wake_fd);
    if (p->up_fd >= 0) close(p->up_fd);

    for (size_t i = 0; i < p->up2o.cap; i++) {
        if (p->up2o.slots[i].state == 1) free(p->up2o.slots[i].val);
    }
    u32_map_free(&p->up2o);
    u32_vec_free(&p->up_free);
    rx_free(&p->up_rx);
    tx_free(&p->up_tx);
    while (p->embed_subs) {
        struct embed_sub *nx = p->embed_subs->next;
        free(p->embed_subs);
        p->embed_subs = nx;
    }
    pthread_cond_destroy(&p->ctrl_cv);
    pthread_mutex_destroy(&p->ctrl_mu);
    free(p);
}

void sd_wl_proxy_set_webview_layout(struct sd_wl_proxy *p,
                                    uint32_t view_id,
                                    int32_t x,
                                    int32_t y,
                                    int32_t width,
                                    int32_t height,
                                    int visible) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    int slot = -1;
    for (int i = 0; i < SDWL_MAX_WEBVIEWS; i++) {
        if (p->cfg_wv_layouts[i].used && p->cfg_wv_layouts[i].view_id == view_id) {
            slot = i;
            break;
        }
        if (!p->cfg_wv_layouts[i].used && slot < 0) slot = i;
    }
    if (slot >= 0) {
        p->cfg_wv_layouts[slot].used = 1;
        p->cfg_wv_layouts[slot].view_id = view_id;
        p->cfg_wv_layouts[slot].x = x;
        p->cfg_wv_layouts[slot].y = y;
        p->cfg_wv_layouts[slot].w = width;
        p->cfg_wv_layouts[slot].h = height;
        p->cfg_wv_layouts[slot].visible = visible ? 1 : 0;
        p->cfg_wv_dirty = 1;
        ++p->ctrl_req_seq;
        uint64_t one = 1;
        if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
    }
    pthread_mutex_unlock(&p->ctrl_mu);
}

void sd_wl_proxy_remove_webview(struct sd_wl_proxy *p, uint32_t view_id) {
    if (!p) return;
    pthread_mutex_lock(&p->ctrl_mu);
    for (int i = 0; i < SDWL_MAX_WEBVIEWS; i++) {
        if (p->cfg_wv_layouts[i].used && p->cfg_wv_layouts[i].view_id == view_id) {
            p->cfg_wv_layouts[i].used = 0;
            p->cfg_wv_layouts[i].visible = 0;
            p->cfg_wv_dirty = 1;
            ++p->ctrl_req_seq;
            uint64_t one = 1;
            if (write(p->wake_fd, &one, sizeof(one)) < 0) {}
            break;
        }
    }
    pthread_mutex_unlock(&p->ctrl_mu);
}

int sd_wl_proxy_connect_child(const char *sock_path, uint8_t mode) {
    int fd = connect_unix_path(sock_path, 0);
    if (fd < 0) return -1;
    uint8_t hs[SDWL_HANDSHAKE_LEN] = {
        SDWL_MAGIC_0, SDWL_MAGIC_1, SDWL_MAGIC_2, SDWL_MAGIC_3,
        SDWL_PROTO_VER, mode, 0, 0
    };
    size_t sent = 0;
    while (sent < sizeof(hs)) {
        ssize_t n = send(fd, hs + sent, sizeof(hs) - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            errno = EPIPE;
            return -1;
        }
        sent += (size_t)n;
    }
    return fd;
}

int sd_wl_proxy_connect_webview(const char *sock_path, uint32_t view_id) {
    int fd = connect_unix_path(sock_path, 0);
    if (fd < 0) return -1;
    uint8_t hs[SDWL_WEBVIEW_HANDSHAKE_LEN];
    hs[0] = SDWL_MAGIC_0;
    hs[1] = SDWL_MAGIC_1;
    hs[2] = SDWL_MAGIC_2;
    hs[3] = SDWL_MAGIC_3;
    hs[4] = SDWL_PROTO_VER;
    hs[5] = SD_WL_PROXY_MODE_WEBVIEW;
    hs[6] = 0;
    hs[7] = 0;
    wr_u32(hs + 8, view_id);
    size_t sent = 0;
    while (sent < sizeof(hs)) {
        ssize_t n = send(fd, hs + sent, sizeof(hs) - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            errno = EPIPE;
            return -1;
        }
        sent += (size_t)n;
    }
    return fd;
}
