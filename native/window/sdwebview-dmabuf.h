#ifndef SAILDROID_WEBVIEW_DMABUF_H
#define SAILDROID_WEBVIEW_DMABUF_H

#include <poll.h>
#include <stdint.h>
#include <wayland-client.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wp_viewporter;
struct sd_syncobj_ctx;

#define SDWV_MAGIC             0x56574453u /* "SDWV" */
#define SDWV_PROTO_VER         1u
#define SDWV_MAX_PLANES        4u
#define SDWV_MAX_VIEWS         16u
#define SDWV_MAX_CLIENTS       8u

#define SDWV_FLAG_Y_INVERT     (1u << 0)
#define SDWV_FLAG_HAS_ACQ_FENCE (1u << 1)

#define SDWV_CAP_DMABUF        (1u << 0)
#define SDWV_CAP_SYNCOBJ       (1u << 1)
#define SDWV_CAP_Y_INVERT      (1u << 2)
#define SDWV_CAP_VIEWPORTER    (1u << 3)

enum sdwv_msg_type {
    SDWV_MSG_CAPS           = 1,
    SDWV_MSG_PRESENT_DMABUF = 2,
    SDWV_MSG_HIDE           = 3,
    SDWV_MSG_RELEASE        = 4,
    SDWV_MSG_DESTROY_VIEW   = 5,
};

/* Fixed-size wire packet passed over AF_UNIX SOCK_STREAM + SCM_RIGHTS. */
struct sdwv_msg {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t view_id;
    uint32_t flags;
    uint64_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;
    uint32_t n_planes;
    uint32_t strides[SDWV_MAX_PLANES];
    uint32_t offsets[SDWV_MAX_PLANES];
    uint64_t modifiers[SDWV_MAX_PLANES];
};

struct sd_wv_dmabuf_ctx;

struct sd_wv_dmabuf_ctx *sd_wv_dmabuf_create(void);
void sd_wv_dmabuf_destroy(struct sd_wv_dmabuf_ctx *ctx);

/* Bind zwp_linux_dmabuf_v1 global when advertised by compositor. Returns 1 if matched. */
int sd_wv_dmabuf_bind_global(struct sd_wv_dmabuf_ctx *ctx,
                             struct wl_registry *registry,
                             uint32_t name,
                             const char *iface,
                             uint32_t version);

/* Attach host Wayland objects and start listening on sock_path (0600, same-UID).
 * Returns 0 on success, -1 on error (non-fatal: WebView falls back to subsurface/shm3). */
int sd_wv_dmabuf_start(struct sd_wv_dmabuf_ctx *ctx,
                       const char *sock_path,
                       struct wl_compositor *compositor,
                       struct wl_subcompositor *subcompositor,
                       struct wl_surface *parent_surface,
                       struct wp_viewporter *viewporter,
                       struct sd_syncobj_ctx *syncobj_ctx,
                       int host_w,
                       int host_h);

int sd_wv_dmabuf_is_capable(const struct sd_wv_dmabuf_ctx *ctx);
uint32_t sd_wv_dmabuf_caps(const struct sd_wv_dmabuf_ctx *ctx);
const char *sd_wv_dmabuf_socket_path(const struct sd_wv_dmabuf_ctx *ctx);

/* Host-driven layout & visibility control (called on Wayland thread or locked). */
void sd_wv_dmabuf_set_layout(struct sd_wv_dmabuf_ctx *ctx,
                             uint32_t view_id,
                             int32_t x,
                             int32_t y,
                             int32_t w,
                             int32_t h,
                             int visible,
                             int host_w,
                             int host_h);
void sd_wv_dmabuf_remove_view(struct sd_wv_dmabuf_ctx *ctx, uint32_t view_id);
void sd_wv_dmabuf_set_host_hidden(struct sd_wv_dmabuf_ctx *ctx, int hidden, int host_w, int host_h);

/* Poll integration for single-threaded Wayland event loop. */
int sd_wv_dmabuf_collect_pollfds(struct sd_wv_dmabuf_ctx *ctx, struct pollfd *out, int cap);
void sd_wv_dmabuf_dispatch_pollfds(struct sd_wv_dmabuf_ctx *ctx, const struct pollfd *pfds, int count);

/* Client-side helper to send a message with optional FDs over an AF_UNIX socket. */
int sdwv_send_msg(int fd, const struct sdwv_msg *msg, const int *fds, int nfds);

/* Client-side helper to receive a message + optional FDs.
 * Returns 1 on full message, 0 on EAGAIN, -1 on EOF/error. */
int sdwv_recv_msg(int fd, struct sdwv_msg *msg, int *out_fds, int max_fds, int *out_nfds);

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_WEBVIEW_DMABUF_H */
