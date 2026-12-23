#define _GNU_SOURCE
#include "sdwebview-dmabuf.h"
#include "sdsyncobj.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "viewporter-client-protocol.h"
#ifdef SD_HAVE_LINUX_DMABUF
#include "linux-dmabuf-v1-client-protocol.h"
#endif

#define SDWV_MAX_W 2160u
#define SDWV_MAX_H 4096u
#define SDWV_MAX_FDS (SDWV_MAX_PLANES + 1u)

struct sdwv_client {
    int fd;
    int alive;
};

struct sdwv_inflight_buf {
    struct sd_wv_dmabuf_ctx *ctx;
    struct wl_buffer *wl_buf;
    int client_fd;
    uint32_t view_id;
    uint64_t seq;
};

struct sdwv_view {
    int used;
    uint32_t view_id;
    int32_t x, y, w, h;
    int visible;
    int has_buffer;
    struct wl_surface *surface;
    struct wl_subsurface *subsurface;
    struct wp_viewport *viewport;
    struct sd_syncobj_surface *syncobj;
};

struct sd_wv_dmabuf_ctx {
    int listen_fd;
    char sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    int has_sock_path;

#ifdef SD_HAVE_LINUX_DMABUF
    struct zwp_linux_dmabuf_v1 *dmabuf;
    uint32_t dmabuf_version;
#endif
    int dmabuf_bound;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_surface *parent_surface;
    struct wp_viewporter *viewporter;
    struct sd_syncobj_ctx *syncobj_ctx;
    int host_w, host_h;
    int host_hidden;

    struct sdwv_client clients[SDWV_MAX_CLIENTS];
    struct sdwv_view views[SDWV_MAX_VIEWS];
};

static void close_fd_array(int *fds, int n) {
    for (int i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
}

int sdwv_send_msg(int fd, const struct sdwv_msg *msg, const int *fds, int nfds) {
    if (fd < 0 || !msg || nfds < 0 || nfds > (int)SDWV_MAX_FDS) {
        errno = EINVAL;
        return -1;
    }
    struct iovec iov = { .iov_base = (void *)msg, .iov_len = sizeof(*msg) };
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;

    union {
        char buf[CMSG_SPACE(sizeof(int) * SDWV_MAX_FDS)];
        struct cmsghdr align;
    } cmsg_u;
    if (nfds > 0 && fds) {
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        mh.msg_control = cmsg_u.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&mh);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * (size_t)nfds);
    }

    size_t sent = 0;
    while (sent < sizeof(*msg)) {
        iov.iov_base = (char *)msg + sent;
        iov.iov_len = sizeof(*msg) - sent;
        if (sent > 0) {
            mh.msg_control = NULL;
            mh.msg_controllen = 0;
        }
        ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

int sdwv_recv_msg(int fd, struct sdwv_msg *msg, int *out_fds, int max_fds, int *out_nfds) {
    if (out_nfds) *out_nfds = 0;
    if (fd < 0 || !msg) return -1;

    int local_fds[SDWV_MAX_FDS];
    int got_fds = 0;
    for (int i = 0; i < (int)SDWV_MAX_FDS; i++) local_fds[i] = -1;

    size_t got = 0;
    while (got < sizeof(*msg)) {
        struct iovec iov = { .iov_base = (char *)msg + got, .iov_len = sizeof(*msg) - got };
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;

        union {
            char buf[CMSG_SPACE(sizeof(int) * SDWV_MAX_FDS)];
            struct cmsghdr align;
        } cmsg_u;
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        mh.msg_control = cmsg_u.buf;
        mh.msg_controllen = sizeof(cmsg_u.buf);

        ssize_t n = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC | (got == 0 ? MSG_DONTWAIT : 0));
        if (n < 0) {
            if (errno == EINTR) continue;
            if ((errno == EAGAIN || errno == EWOULDBLOCK) && got == 0) {
                close_fd_array(local_fds, got_fds);
                return 0;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Wait briefly for remainder of an already-started fixed packet. */
                struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
                if (poll(&pfd, 1, 200) > 0) continue;
            }
            close_fd_array(local_fds, got_fds);
            return -1;
        }
        if (n == 0) {
            close_fd_array(local_fds, got_fds);
            return -1;
        }
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&mh); cmsg; cmsg = CMSG_NXTHDR(&mh, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                int count = (int)((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                int *arr = (int *)CMSG_DATA(cmsg);
                for (int i = 0; i < count; i++) {
                    if (got_fds < (int)SDWV_MAX_FDS) {
                        local_fds[got_fds++] = arr[i];
                    } else if (arr[i] >= 0) {
                        close(arr[i]);
                    }
                }
            }
        }
        got += (size_t)n;
    }

    if (out_fds && max_fds > 0) {
        int copy = got_fds < max_fds ? got_fds : max_fds;
        for (int i = 0; i < copy; i++) out_fds[i] = local_fds[i];
        for (int i = copy; i < got_fds; i++) {
            if (local_fds[i] >= 0) close(local_fds[i]);
        }
        if (out_nfds) *out_nfds = copy;
    } else {
        close_fd_array(local_fds, got_fds);
    }
    return 1;
}

struct sd_wv_dmabuf_ctx *sd_wv_dmabuf_create(void) {
    struct sd_wv_dmabuf_ctx *ctx = (struct sd_wv_dmabuf_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->listen_fd = -1;
    for (int i = 0; i < (int)SDWV_MAX_CLIENTS; i++) ctx->clients[i].fd = -1;
    return ctx;
}

static void destroy_view_wl(struct sdwv_view *v) {
    if (!v) return;
    if (v->syncobj) {
        sd_syncobj_surface_destroy(v->syncobj);
        v->syncobj = NULL;
    }
    if (v->viewport) {
        wp_viewport_destroy(v->viewport);
        v->viewport = NULL;
    }
    if (v->subsurface) {
        wl_subsurface_destroy(v->subsurface);
        v->subsurface = NULL;
    }
    if (v->surface) {
        wl_surface_destroy(v->surface);
        v->surface = NULL;
    }
    v->has_buffer = 0;
}

void sd_wv_dmabuf_destroy(struct sd_wv_dmabuf_ctx *ctx) {
    if (!ctx) return;
    for (int i = 0; i < (int)SDWV_MAX_CLIENTS; i++) {
        if (ctx->clients[i].fd >= 0) {
            close(ctx->clients[i].fd);
            ctx->clients[i].fd = -1;
            ctx->clients[i].alive = 0;
        }
    }
    for (int i = 0; i < (int)SDWV_MAX_VIEWS; i++) {
        if (ctx->views[i].used) {
            destroy_view_wl(&ctx->views[i]);
            ctx->views[i].used = 0;
        }
    }
#ifdef SD_HAVE_LINUX_DMABUF
    if (ctx->dmabuf) {
        zwp_linux_dmabuf_v1_destroy(ctx->dmabuf);
        ctx->dmabuf = NULL;
    }
#endif
    if (ctx->listen_fd >= 0) {
        close(ctx->listen_fd);
        ctx->listen_fd = -1;
    }
    if (ctx->has_sock_path) {
        unlink(ctx->sock_path);
        ctx->has_sock_path = 0;
    }
    free(ctx);
}

int sd_wv_dmabuf_bind_global(struct sd_wv_dmabuf_ctx *ctx,
                             struct wl_registry *registry,
                             uint32_t name,
                             const char *iface,
                             uint32_t version) {
    if (!ctx || !registry || !iface) return 0;
    if (strcmp(iface, "zwp_linux_dmabuf_v1") != 0) return 0;
#ifdef SD_HAVE_LINUX_DMABUF
    if (!ctx->dmabuf && version >= 2) {
        /* v2+ provides create_immed(); v3+ provides modifiers. Cap at v3 for wide Mesa compat. */
        uint32_t bind_ver = version < 3 ? version : 3;
        ctx->dmabuf = (struct zwp_linux_dmabuf_v1 *)wl_registry_bind(
            registry, name, &zwp_linux_dmabuf_v1_interface, bind_ver);
        if (ctx->dmabuf) {
            ctx->dmabuf_version = bind_ver;
            ctx->dmabuf_bound = 1;
        }
    }
#else
    (void)name;
    (void)version;
#endif
    return 1;
}

uint32_t sd_wv_dmabuf_caps(const struct sd_wv_dmabuf_ctx *ctx) {
    if (!ctx) return 0;
    uint32_t caps = 0;
    if (ctx->dmabuf_bound && ctx->subcompositor && ctx->compositor && ctx->parent_surface) {
        caps |= SDWV_CAP_DMABUF | SDWV_CAP_Y_INVERT;
    }
    if (ctx->syncobj_ctx && sd_syncobj_is_active(ctx->syncobj_ctx)) {
        caps |= SDWV_CAP_SYNCOBJ;
    }
    if (ctx->viewporter) {
        caps |= SDWV_CAP_VIEWPORTER;
    }
    return caps;
}

int sd_wv_dmabuf_is_capable(const struct sd_wv_dmabuf_ctx *ctx) {
    return (sd_wv_dmabuf_caps(ctx) & SDWV_CAP_DMABUF) != 0 && ctx->listen_fd >= 0;
}

const char *sd_wv_dmabuf_socket_path(const struct sd_wv_dmabuf_ctx *ctx) {
    return (ctx && ctx->has_sock_path && ctx->listen_fd >= 0) ? ctx->sock_path : "";
}

int sd_wv_dmabuf_start(struct sd_wv_dmabuf_ctx *ctx,
                       const char *sock_path,
                       struct wl_compositor *compositor,
                       struct wl_subcompositor *subcompositor,
                       struct wl_surface *parent_surface,
                       struct wp_viewporter *viewporter,
                       struct sd_syncobj_ctx *syncobj_ctx,
                       int host_w,
                       int host_h) {
    if (!ctx || !sock_path || !sock_path[0]) return -1;
    ctx->compositor = compositor;
    ctx->subcompositor = subcompositor;
    ctx->parent_surface = parent_surface;
    ctx->viewporter = viewporter;
    ctx->syncobj_ctx = syncobj_ctx;
    ctx->host_w = host_w > 0 ? host_w : 1080;
    ctx->host_h = host_h > 0 ? host_h : 2160;

    if (strlen(sock_path) >= sizeof(ctx->sock_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    struct stat st;
    if (lstat(sock_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != getuid()) {
            errno = EPERM;
            return -1;
        }
        unlink(sock_path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        chmod(sock_path, 0600) < 0 ||
        listen(fd, 8) < 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    ctx->listen_fd = fd;
    snprintf(ctx->sock_path, sizeof(ctx->sock_path), "%s", sock_path);
    ctx->has_sock_path = 1;
    fprintf(stderr, "SDWV_DMABUF=ready|socket=%s|dmabuf=%d|syncobj=%d|viewporter=%d\n",
            ctx->sock_path, ctx->dmabuf_bound,
            (ctx->syncobj_ctx && sd_syncobj_is_active(ctx->syncobj_ctx)) ? 1 : 0,
            ctx->viewporter ? 1 : 0);
    return 0;
}

static struct sdwv_view *find_or_alloc_view(struct sd_wv_dmabuf_ctx *ctx, uint32_t view_id, int create) {
    struct sdwv_view *empty = NULL;
    for (int i = 0; i < (int)SDWV_MAX_VIEWS; i++) {
        if (ctx->views[i].used && ctx->views[i].view_id == view_id) {
            return &ctx->views[i];
        }
        if (!ctx->views[i].used && !empty) {
            empty = &ctx->views[i];
        }
    }
    if (!create || !empty) return NULL;
    memset(empty, 0, sizeof(*empty));
    empty->used = 1;
    empty->view_id = view_id;
    return empty;
}

static void apply_view_geometry(struct sd_wv_dmabuf_ctx *ctx, struct sdwv_view *v) {
    if (!ctx || !v || !v->subsurface) return;
    int show = v->visible && !ctx->host_hidden && v->w > 0 && v->h > 0 && v->has_buffer;
    int32_t px = show ? v->x : -4 * (ctx->host_w > 0 ? ctx->host_w : 1080);
    int32_t py = show ? v->y : -4 * (ctx->host_h > 0 ? ctx->host_h : 2160);
    wl_subsurface_set_position(v->subsurface, px, py);
    if (v->viewport && v->w > 0 && v->h > 0) {
        wp_viewport_set_destination(v->viewport, v->w, v->h);
    }
    if (ctx->parent_surface) {
        wl_surface_commit(ctx->parent_surface);
    }
}

static int ensure_view_surface(struct sd_wv_dmabuf_ctx *ctx, struct sdwv_view *v) {
    if (v->surface && v->subsurface) return 0;
    if (!ctx->compositor || !ctx->subcompositor || !ctx->parent_surface) return -1;
    v->surface = wl_compositor_create_surface(ctx->compositor);
    if (!v->surface) return -1;
    struct wl_region *empty = wl_compositor_create_region(ctx->compositor);
    if (empty) {
        wl_surface_set_input_region(v->surface, empty);
        wl_region_destroy(empty);
    }
    v->subsurface = wl_subcompositor_get_subsurface(ctx->subcompositor, v->surface, ctx->parent_surface);
    if (!v->subsurface) {
        wl_surface_destroy(v->surface);
        v->surface = NULL;
        return -1;
    }
    wl_subsurface_set_desync(v->subsurface);
    if (ctx->viewporter) {
        v->viewport = wp_viewporter_get_viewport(ctx->viewporter, v->surface);
    }
    if (ctx->syncobj_ctx && sd_syncobj_is_active(ctx->syncobj_ctx)) {
        v->syncobj = sd_syncobj_surface_create(ctx->syncobj_ctx, v->surface);
    }
    apply_view_geometry(ctx, v);
    return 0;
}

void sd_wv_dmabuf_set_layout(struct sd_wv_dmabuf_ctx *ctx,
                             uint32_t view_id,
                             int32_t x,
                             int32_t y,
                             int32_t w,
                             int32_t h,
                             int visible,
                             int host_w,
                             int host_h) {
    if (!ctx) return;
    if (host_w > 0) ctx->host_w = host_w;
    if (host_h > 0) ctx->host_h = host_h;
    struct sdwv_view *v = find_or_alloc_view(ctx, view_id, 1);
    if (!v) return;
    v->x = x;
    v->y = y;
    v->w = w;
    v->h = h;
    v->visible = visible ? 1 : 0;
    if (v->subsurface) {
        if (!v->visible && v->surface && v->has_buffer) {
            /* Detach buffer when hidden/overlaid so compositor never composites stale WebView pixels. */
            wl_surface_attach(v->surface, NULL, 0, 0);
            wl_surface_commit(v->surface);
            v->has_buffer = 0;
        }
        apply_view_geometry(ctx, v);
    }
}

void sd_wv_dmabuf_remove_view(struct sd_wv_dmabuf_ctx *ctx, uint32_t view_id) {
    if (!ctx) return;
    struct sdwv_view *v = find_or_alloc_view(ctx, view_id, 0);
    if (!v) return;
    destroy_view_wl(v);
    v->used = 0;
    if (ctx->parent_surface) wl_surface_commit(ctx->parent_surface);
}

void sd_wv_dmabuf_set_host_hidden(struct sd_wv_dmabuf_ctx *ctx, int hidden, int host_w, int host_h) {
    if (!ctx) return;
    if (host_w > 0) ctx->host_w = host_w;
    if (host_h > 0) ctx->host_h = host_h;
    int hval = hidden ? 1 : 0;
    if (ctx->host_hidden == hval) return;
    ctx->host_hidden = hval;
    int any = 0;
    for (int i = 0; i < (int)SDWV_MAX_VIEWS; i++) {
        if (ctx->views[i].used && ctx->views[i].subsurface) {
            apply_view_geometry(ctx, &ctx->views[i]);
            any = 1;
        }
    }
    if (any && ctx->parent_surface) wl_surface_commit(ctx->parent_surface);
}

static void send_release_ack(struct sd_wv_dmabuf_ctx *ctx, int client_fd, uint32_t view_id, uint64_t seq) {
    if (!ctx || client_fd < 0) return;
    /* Verify client fd is still an active slot before writing. */
    int found = 0;
    for (int i = 0; i < (int)SDWV_MAX_CLIENTS; i++) {
        if (ctx->clients[i].alive && ctx->clients[i].fd == client_fd) {
            found = 1;
            break;
        }
    }
    if (!found) return;
    struct sdwv_msg ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic = SDWV_MAGIC;
    ack.version = SDWV_PROTO_VER;
    ack.type = SDWV_MSG_RELEASE;
    ack.view_id = view_id;
    ack.seq = seq;
    (void)sdwv_send_msg(client_fd, &ack, NULL, 0);
}

#ifdef SD_HAVE_LINUX_DMABUF
static void dmabuf_wl_buffer_release(void *data, struct wl_buffer *buf) {
    struct sdwv_inflight_buf *inf = (struct sdwv_inflight_buf *)data;
    if (buf) wl_buffer_destroy(buf);
    if (inf) {
        send_release_ack(inf->ctx, inf->client_fd, inf->view_id, inf->seq);
        free(inf);
    }
}

static const struct wl_buffer_listener dmabuf_wl_buffer_listener = {
    .release = dmabuf_wl_buffer_release,
};
#endif

static void handle_present_dmabuf(struct sd_wv_dmabuf_ctx *ctx,
                                  int client_fd,
                                  const struct sdwv_msg *msg,
                                  int *fds,
                                  int nfds) {
    int has_acq_fence = (msg->flags & SDWV_FLAG_HAS_ACQ_FENCE) != 0;
    uint32_t expected_fds = msg->n_planes + (has_acq_fence ? 1u : 0u);
    if (msg->width < 1 || msg->height < 1 || msg->width > SDWV_MAX_W || msg->height > SDWV_MAX_H ||
        msg->n_planes < 1 || msg->n_planes > SDWV_MAX_PLANES ||
        (uint32_t)nfds != expected_fds || msg->strides[0] == 0) {
        close_fd_array(fds, nfds);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }

#ifdef SD_HAVE_LINUX_DMABUF
    if (!ctx->dmabuf || !ctx->compositor || !ctx->subcompositor || !ctx->parent_surface) {
        close_fd_array(fds, nfds);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }
    struct sdwv_view *v = find_or_alloc_view(ctx, msg->view_id, 1);
    if (!v || ensure_view_surface(ctx, v) != 0) {
        close_fd_array(fds, nfds);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }
    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(ctx->dmabuf);
    if (!params) {
        close_fd_array(fds, nfds);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }
    for (uint32_t i = 0; i < msg->n_planes; i++) {
        uint32_t mod_hi = (uint32_t)(msg->modifiers[i] >> 32);
        uint32_t mod_lo = (uint32_t)(msg->modifiers[i] & 0xffffffffu);
        zwp_linux_buffer_params_v1_add(params, fds[i], i, msg->offsets[i], msg->strides[i], mod_hi, mod_lo);
    }
    uint32_t wl_flags = (msg->flags & SDWV_FLAG_Y_INVERT) ? ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT : 0u;
    struct wl_buffer *buf = zwp_linux_buffer_params_v1_create_immed(
        params, (int32_t)msg->width, (int32_t)msg->height, msg->fourcc, wl_flags);
    zwp_linux_buffer_params_v1_destroy(params);

    int acq_fd = has_acq_fence ? fds[msg->n_planes] : -1;
    for (uint32_t i = 0; i < msg->n_planes; i++) {
        if (fds[i] >= 0) { close(fds[i]); fds[i] = -1; }
    }

    if (!buf) {
        if (acq_fd >= 0) close(acq_fd);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }

    struct sdwv_inflight_buf *inf = (struct sdwv_inflight_buf *)calloc(1, sizeof(*inf));
    if (!inf) {
        if (acq_fd >= 0) close(acq_fd);
        wl_buffer_destroy(buf);
        send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
        return;
    }
    inf->ctx = ctx;
    inf->wl_buf = buf;
    inf->client_fd = client_fd;
    inf->view_id = msg->view_id;
    inf->seq = msg->seq;
    wl_buffer_add_listener(buf, &dmabuf_wl_buffer_listener, inf);

    if (v->syncobj) {
        (void)sd_syncobj_surface_prepare_commit(v->syncobj, acq_fd);
    }
    if (acq_fd >= 0) close(acq_fd);

    wl_surface_attach(v->surface, buf, 0, 0);
    wl_surface_damage(v->surface, 0, 0, (int32_t)msg->width, (int32_t)msg->height);
    if (v->w <= 0 || v->h <= 0) {
        v->w = (int32_t)msg->width;
        v->h = (int32_t)msg->height;
    }
    v->has_buffer = 1;
    apply_view_geometry(ctx, v);
    wl_surface_commit(v->surface);
#else
    close_fd_array(fds, nfds);
    send_release_ack(ctx, client_fd, msg->view_id, msg->seq);
#endif
}

static void accept_clients(struct sd_wv_dmabuf_ctx *ctx) {
    if (!ctx || ctx->listen_fd < 0) return;
    for (;;) {
        int cfd = accept4(ctx->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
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
        for (int i = 0; i < (int)SDWV_MAX_CLIENTS; i++) {
            if (!ctx->clients[i].alive) { slot = i; break; }
        }
        if (slot < 0) {
            close(cfd);
            continue;
        }
        ctx->clients[slot].fd = cfd;
        ctx->clients[slot].alive = 1;

        struct sdwv_msg caps;
        memset(&caps, 0, sizeof(caps));
        caps.magic = SDWV_MAGIC;
        caps.version = SDWV_PROTO_VER;
        caps.type = SDWV_MSG_CAPS;
        caps.flags = sd_wv_dmabuf_caps(ctx);
        (void)sdwv_send_msg(cfd, &caps, NULL, 0);
    }
}

static void pump_client(struct sd_wv_dmabuf_ctx *ctx, int slot) {
    struct sdwv_client *c = &ctx->clients[slot];
    if (!c->alive || c->fd < 0) return;
    for (int iter = 0; iter < 16; iter++) {
        struct sdwv_msg msg;
        int fds[SDWV_MAX_FDS];
        int nfds = 0;
        int rc = sdwv_recv_msg(c->fd, &msg, fds, (int)SDWV_MAX_FDS, &nfds);
        if (rc == 0) return;
        if (rc < 0) {
            close(c->fd);
            c->fd = -1;
            c->alive = 0;
            return;
        }
        if (msg.magic != SDWV_MAGIC || msg.version != SDWV_PROTO_VER) {
            close_fd_array(fds, nfds);
            close(c->fd);
            c->fd = -1;
            c->alive = 0;
            return;
        }
        if (msg.type == SDWV_MSG_PRESENT_DMABUF) {
            handle_present_dmabuf(ctx, c->fd, &msg, fds, nfds);
        } else if (msg.type == SDWV_MSG_HIDE) {
            close_fd_array(fds, nfds);
            struct sdwv_view *v = find_or_alloc_view(ctx, msg.view_id, 0);
            if (v && v->surface) {
                wl_surface_attach(v->surface, NULL, 0, 0);
                wl_surface_commit(v->surface);
                v->has_buffer = 0;
                apply_view_geometry(ctx, v);
            }
        } else if (msg.type == SDWV_MSG_DESTROY_VIEW) {
            close_fd_array(fds, nfds);
            sd_wv_dmabuf_remove_view(ctx, msg.view_id);
        } else {
            close_fd_array(fds, nfds);
        }
    }
}

int sd_wv_dmabuf_collect_pollfds(struct sd_wv_dmabuf_ctx *ctx, struct pollfd *out, int cap) {
    if (!ctx || !out || cap <= 0) return 0;
    int n = 0;
    if (ctx->listen_fd >= 0 && n < cap) {
        out[n].fd = ctx->listen_fd;
        out[n].events = POLLIN;
        out[n].revents = 0;
        n++;
    }
    for (int i = 0; i < (int)SDWV_MAX_CLIENTS && n < cap; i++) {
        if (ctx->clients[i].alive && ctx->clients[i].fd >= 0) {
            out[n].fd = ctx->clients[i].fd;
            out[n].events = POLLIN;
            out[n].revents = 0;
            n++;
        }
    }
    return n;
}

void sd_wv_dmabuf_dispatch_pollfds(struct sd_wv_dmabuf_ctx *ctx, const struct pollfd *pfds, int count) {
    if (!ctx || !pfds || count <= 0) return;
    for (int k = 0; k < count; k++) {
        if (pfds[k].revents == 0) continue;
        if (pfds[k].fd == ctx->listen_fd) {
            accept_clients(ctx);
            continue;
        }
        for (int i = 0; i < (int)SDWV_MAX_CLIENTS; i++) {
            if (ctx->clients[i].alive && ctx->clients[i].fd == pfds[k].fd) {
                if (pfds[k].revents & (POLLIN | POLLHUP | POLLERR)) {
                    pump_client(ctx, i);
                }
                break;
            }
        }
    }
}
