#ifndef SAILDROID_WL_PROXY_H
#define SAILDROID_WL_PROXY_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct sd_wl_proxy;

typedef void (*sd_wl_proxy_child_frame_fn)(void);
typedef void (*sd_wl_proxy_child_active_fn)(int active);

/* Handshake modes for sd_wl_proxy_connect_child(). */
enum {
    SD_WL_PROXY_MODE_EMBEDDED = 1,
    SD_WL_PROXY_MODE_WEBVIEW  = 2,
};

/* Connect to the upstream Wayland compositor, create an internal socketpair
 * for the host process (client 0), and start the multiplexing thread.
 *
 * On success:
 *   - returns a non-NULL proxy handle
 *   - *out_host_fd is the host-side socket for wl_display_connect_to_fd()
 *   - *out_upstream_fd (if non-NULL) is the real upstream Wayland fd owned by
 *     the proxy (may be inspected/duped for WatchWaylandFd; do not close).
 * Returns NULL on failure. */
struct sd_wl_proxy *sd_wl_proxy_create(int *out_host_fd,
                                       int *out_upstream_fd,
                                       sd_wl_proxy_child_frame_fn on_child_frame,
                                       sd_wl_proxy_child_active_fn on_child_active);

/* Identify the host's primary wl_surface, wl_subcompositor, and optional
 * qt_extended_surface using client 0's wl_proxy_get_id() values. */
void sd_wl_proxy_set_host_objects(struct sd_wl_proxy *proxy,
                                  uint32_t host_surface_cid,
                                  uint32_t host_subcompositor_cid,
                                  uint32_t host_ext_surface_cid,
                                  int legacy_subsurface_stack);

/* Inform the proxy of the host window's physical size (for child configures). */
void sd_wl_proxy_set_host_size(struct sd_wl_proxy *proxy, int width, int height);

/* Start listening for same-UID embedded child processes at sock_path.
 * Returns 0 on success, -1 on error (with errno set). */
int sd_wl_proxy_listen(struct sd_wl_proxy *proxy, const char *sock_path);

/* Control whether embedded children may render/receive input above the host's
 * own subsurfaces (1 = normal embedded overlay, 0 = hide embedded children
 * offscreen while a host-process Activity is pushed above them). */
void sd_wl_proxy_set_embed_above(struct sd_wl_proxy *proxy, int above);

/* Mark the host window as closing so keyboard focus is not bounced back to the
 * host client when an embedded child deactivates or disconnects. */
void sd_wl_proxy_set_host_closing(struct sd_wl_proxy *proxy);

/* Non-blocking check whether an embedded child is currently mapped and active. */
int sd_wl_proxy_has_active_child(struct sd_wl_proxy *proxy);

/* Drain pending host shutdown traffic, disconnect children, stop the proxy
 * thread, unlink the listening socket, and free resources. Call right after
 * wl_display_disconnect() on the host display. */
void sd_wl_proxy_destroy(struct sd_wl_proxy *proxy);

/* Host-controlled geometry/visibility for a MODE_WEBVIEW child subsurface. */
void sd_wl_proxy_set_webview_layout(struct sd_wl_proxy *proxy,
                                    uint32_t view_id,
                                    int32_t x,
                                    int32_t y,
                                    int32_t width,
                                    int32_t height,
                                    int visible);

/* Remove stored WebView layout and park any matching WebView child offscreen. */
void sd_wl_proxy_remove_webview(struct sd_wl_proxy *proxy, uint32_t view_id);

/* Child-side helper: connect to sock_path, perform the private handshake, and
 * return the connected fd for wl_display_connect_to_fd(), or -1 on error. */
int sd_wl_proxy_connect_child(const char *sock_path, uint8_t mode);

/* Child-side helper for MODE_WEBVIEW: sends the 12-byte handshake with view_id. */
int sd_wl_proxy_connect_webview(const char *sock_path, uint32_t view_id);

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_WL_PROXY_H */
