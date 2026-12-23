#ifndef SAILDROID_SYNCOBJ_H
#define SAILDROID_SYNCOBJ_H

#include <stdint.h>
#include <wayland-client.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wp_linux_drm_syncobj_manager_v1;
struct wp_linux_drm_syncobj_surface_v1;
struct wp_linux_drm_syncobj_timeline_v1;

struct sd_syncobj_ctx {
    struct wp_linux_drm_syncobj_manager_v1 *manager;
    int drm_fd;
    int compositor_ok;
    int kernel_timeline_ok;
    int active;
    int probed;
    char render_node[64];
};

struct sd_syncobj_surface {
    struct wp_linux_drm_syncobj_surface_v1 *wl_sync;
    struct wp_linux_drm_syncobj_timeline_v1 *acq_tl;
    struct wp_linux_drm_syncobj_timeline_v1 *rel_tl;
    uint32_t acq_handle;
    uint32_t rel_handle;
    uint64_t next_point;
    int drm_fd;
};

void sd_syncobj_init(struct sd_syncobj_ctx *ctx);

/* Bind wp_linux_drm_syncobj_manager_v1 if advertised by registry.
 * Returns 1 if iface matched, 0 otherwise. */
int sd_syncobj_bind_global(struct sd_syncobj_ctx *ctx,
                           struct wl_registry *registry,
                           uint32_t name,
                           const char *iface,
                           uint32_t version);

/* Probe kernel DRM timeline syncobj capability if compositor advertised
 * explicit sync. Safe no-op on Linux 4.9 / libhybris without render nodes. */
void sd_syncobj_finalize_probe(struct sd_syncobj_ctx *ctx);

int sd_syncobj_is_active(const struct sd_syncobj_ctx *ctx);

/* Attach explicit sync timelines to a wl_surface. Only call for surfaces whose
 * every buffer commit will pass through sd_syncobj_surface_prepare_commit(). */
struct sd_syncobj_surface *sd_syncobj_surface_create(struct sd_syncobj_ctx *ctx,
                                                     struct wl_surface *surface);

/* Set acquire and release timeline points before wl_surface_commit().
 * If acquire_sync_file_fd >= 0, imports that sync_file fence as the acquire
 * point; otherwise signals the acquire point immediately.
 * Returns the allocated timeline point (> 0) or 0 on error. */
uint64_t sd_syncobj_surface_prepare_commit(struct sd_syncobj_surface *surf,
                                           int acquire_sync_file_fd);

/* Non-blocking query whether release point has signaled (1=signaled, 0=busy, -1=err). */
int sd_syncobj_surface_release_signaled(struct sd_syncobj_surface *surf,
                                        uint64_t point);

void sd_syncobj_surface_destroy(struct sd_syncobj_surface *surf);
void sd_syncobj_shutdown(struct sd_syncobj_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_SYNCOBJ_H */
