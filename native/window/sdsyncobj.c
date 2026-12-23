#define _GNU_SOURCE
#include "sdsyncobj.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifdef SD_HAVE_DRM_SYNCOBJ
#include "linux-drm-syncobj-v1-client-protocol.h"
#if defined(__linux__)
#include <drm/drm.h>
#endif
#endif

void sd_syncobj_init(struct sd_syncobj_ctx *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->drm_fd = -1;
}

int sd_syncobj_bind_global(struct sd_syncobj_ctx *ctx,
                           struct wl_registry *registry,
                           uint32_t name,
                           const char *iface,
                           uint32_t version) {
    if (!ctx || !registry || !iface) return 0;
    if (strcmp(iface, "wp_linux_drm_syncobj_manager_v1") != 0) return 0;
    ctx->compositor_ok = 1;
#ifdef SD_HAVE_DRM_SYNCOBJ
    if (!ctx->manager) {
        uint32_t bind_ver = version < 1 ? 1 : 1;
        ctx->manager = (struct wp_linux_drm_syncobj_manager_v1 *)wl_registry_bind(
            registry, name, &wp_linux_drm_syncobj_manager_v1_interface, bind_ver);
    }
#else
    (void)name;
    (void)version;
#endif
    return 1;
}

#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_GET_CAP) && defined(DRM_CAP_SYNCOBJ_TIMELINE) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)
static int probe_drm_render_node(struct sd_syncobj_ctx *ctx) {
    const char *env_node = getenv("SAILDROID_DRM_RENDER_NODE");
    char path[64];
    for (int idx = -1; idx < 8; idx++) {
        if (idx < 0) {
            if (!env_node || !env_node[0]) continue;
            snprintf(path, sizeof(path), "%s", env_node);
        } else {
            snprintf(path, sizeof(path), "/dev/dri/renderD%d", 128 + idx);
        }
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;

        struct drm_get_cap cap;
        memset(&cap, 0, sizeof(cap));
        cap.capability = DRM_CAP_SYNCOBJ_TIMELINE;
        if (ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value != 0) {
            /* Smoke-test create+destroy to verify kernel actually permits syncobj ioctls. */
            struct drm_syncobj_create cr;
            memset(&cr, 0, sizeof(cr));
            if (ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &cr) == 0 && cr.handle != 0) {
                struct drm_syncobj_destroy ds;
                memset(&ds, 0, sizeof(ds));
                ds.handle = cr.handle;
                (void)ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
                ctx->drm_fd = fd;
                ctx->kernel_timeline_ok = 1;
                snprintf(ctx->render_node, sizeof(ctx->render_node), "%s", path);
                return 1;
            }
        }
        close(fd);
    }
    return 0;
}
#endif

void sd_syncobj_finalize_probe(struct sd_syncobj_ctx *ctx) {
    if (!ctx || ctx->probed) return;
    ctx->probed = 1;
    const char *env = getenv("SAILDROID_EXPLICIT_SYNC");
    int disabled = (env && strcmp(env, "0") == 0);
#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_GET_CAP) && defined(DRM_CAP_SYNCOBJ_TIMELINE) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)
    if (!disabled && ctx->manager != NULL) {
        probe_drm_render_node(ctx);
        ctx->active = (ctx->manager != NULL && ctx->kernel_timeline_ok && ctx->drm_fd >= 0) ? 1 : 0;
    }
#else
    (void)disabled;
#endif
    fprintf(stderr, "SDSYNCOBJ=probe|compositor=%d|kernel_timeline=%d|active=%d|node=%s\n",
            ctx->compositor_ok, ctx->kernel_timeline_ok, ctx->active,
            ctx->render_node[0] ? ctx->render_node : "none");
}

int sd_syncobj_is_active(const struct sd_syncobj_ctx *ctx) {
    return (ctx && ctx->active) ? 1 : 0;
}

#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_SYNCOBJ_CREATE) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)
static int create_exported_timeline(struct sd_syncobj_ctx *ctx,
                                    uint32_t *out_handle,
                                    struct wp_linux_drm_syncobj_timeline_v1 **out_tl) {
    struct drm_syncobj_create cr;
    memset(&cr, 0, sizeof(cr));
    if (ioctl(ctx->drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &cr) != 0 || cr.handle == 0) {
        return -1;
    }
    struct drm_syncobj_handle h2fd;
    memset(&h2fd, 0, sizeof(h2fd));
    h2fd.handle = cr.handle;
    h2fd.fd = -1;
    if (ioctl(ctx->drm_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h2fd) != 0 || h2fd.fd < 0) {
        struct drm_syncobj_destroy ds = { .handle = cr.handle, .pad = 0 };
        (void)ioctl(ctx->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
        return -1;
    }
    struct wp_linux_drm_syncobj_timeline_v1 *tl =
        wp_linux_drm_syncobj_manager_v1_import_timeline(ctx->manager, h2fd.fd);
    close(h2fd.fd);
    if (!tl) {
        struct drm_syncobj_destroy ds = { .handle = cr.handle, .pad = 0 };
        (void)ioctl(ctx->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
        return -1;
    }
    *out_handle = cr.handle;
    *out_tl = tl;
    return 0;
}
#endif

struct sd_syncobj_surface *sd_syncobj_surface_create(struct sd_syncobj_ctx *ctx,
                                                     struct wl_surface *surface) {
#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_SYNCOBJ_CREATE) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)
    if (!ctx || !ctx->active || !ctx->manager || ctx->drm_fd < 0 || !surface) return NULL;
    struct sd_syncobj_surface *s = (struct sd_syncobj_surface *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->drm_fd = ctx->drm_fd;
    if (create_exported_timeline(ctx, &s->acq_handle, &s->acq_tl) != 0 ||
        create_exported_timeline(ctx, &s->rel_handle, &s->rel_tl) != 0) {
        sd_syncobj_surface_destroy(s);
        return NULL;
    }
    s->wl_sync = wp_linux_drm_syncobj_manager_v1_get_surface(ctx->manager, surface);
    if (!s->wl_sync) {
        sd_syncobj_surface_destroy(s);
        return NULL;
    }
    return s;
#else
    (void)ctx;
    (void)surface;
    return NULL;
#endif
}

uint64_t sd_syncobj_surface_prepare_commit(struct sd_syncobj_surface *surf,
                                           int acquire_sync_file_fd) {
#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)
    if (!surf || !surf->wl_sync || !surf->acq_tl || !surf->rel_tl || surf->drm_fd < 0) {
        return 0;
    }
    uint64_t point = ++surf->next_point;
    int imported = 0;

#ifdef DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE
    if (acquire_sync_file_fd >= 0) {
        struct drm_syncobj_create tmp_cr;
        memset(&tmp_cr, 0, sizeof(tmp_cr));
        if (ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_CREATE, &tmp_cr) == 0 && tmp_cr.handle != 0) {
            struct drm_syncobj_handle imp;
            memset(&imp, 0, sizeof(imp));
            imp.handle = tmp_cr.handle;
            imp.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
            imp.fd = acquire_sync_file_fd;
            if (ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp) == 0) {
                struct drm_syncobj_transfer xfer;
                memset(&xfer, 0, sizeof(xfer));
                xfer.src_handle = tmp_cr.handle;
                xfer.dst_handle = surf->acq_handle;
                xfer.src_point = 0;
                xfer.dst_point = point;
                if (ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &xfer) == 0) {
                    imported = 1;
                }
            }
            struct drm_syncobj_destroy ds = { .handle = tmp_cr.handle, .pad = 0 };
            (void)ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
        }
    }
#else
    (void)acquire_sync_file_fd;
#endif

    if (!imported) {
        uint32_t handle = surf->acq_handle;
        uint64_t pt = point;
        struct drm_syncobj_timeline_array sig;
        memset(&sig, 0, sizeof(sig));
        sig.handles = (uintptr_t)&handle;
        sig.points = (uintptr_t)&pt;
        sig.count_handles = 1;
        if (ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &sig) != 0) {
            return 0;
        }
    }

    uint32_t hi = (uint32_t)(point >> 32);
    uint32_t lo = (uint32_t)(point & 0xffffffffu);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(surf->wl_sync, surf->acq_tl, hi, lo);
    wp_linux_drm_syncobj_surface_v1_set_release_point(surf->wl_sync, surf->rel_tl, hi, lo);
    return point;
#else
    (void)surf;
    (void)acquire_sync_file_fd;
    return 0;
#endif
}

int sd_syncobj_surface_release_signaled(struct sd_syncobj_surface *surf,
                                        uint64_t point) {
#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT)
    if (!surf || surf->drm_fd < 0 || surf->rel_handle == 0 || point == 0) return -1;
    uint32_t handle = surf->rel_handle;
    uint64_t pt = point;
    struct drm_syncobj_timeline_wait w;
    memset(&w, 0, sizeof(w));
    w.handles = (uintptr_t)&handle;
    w.points = (uintptr_t)&pt;
    w.timeout_nsec = 0;
    w.count_handles = 1;
    w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    int rc = ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
    if (rc == 0) return 1;
    if (errno == ETIME || errno == ENOENT) return 0;
    return -1;
#else
    (void)surf;
    (void)point;
    return -1;
#endif
}

void sd_syncobj_surface_destroy(struct sd_syncobj_surface *surf) {
    if (!surf) return;
#if defined(SD_HAVE_DRM_SYNCOBJ) && defined(DRM_IOCTL_SYNCOBJ_DESTROY)
    if (surf->wl_sync) {
        wp_linux_drm_syncobj_surface_v1_destroy(surf->wl_sync);
        surf->wl_sync = NULL;
    }
    if (surf->acq_tl) {
        wp_linux_drm_syncobj_timeline_v1_destroy(surf->acq_tl);
        surf->acq_tl = NULL;
    }
    if (surf->rel_tl) {
        wp_linux_drm_syncobj_timeline_v1_destroy(surf->rel_tl);
        surf->rel_tl = NULL;
    }
    if (surf->drm_fd >= 0) {
        if (surf->acq_handle) {
            struct drm_syncobj_destroy ds = { .handle = surf->acq_handle, .pad = 0 };
            (void)ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
        }
        if (surf->rel_handle) {
            struct drm_syncobj_destroy ds = { .handle = surf->rel_handle, .pad = 0 };
            (void)ioctl(surf->drm_fd, DRM_IOCTL_SYNCOBJ_DESTROY, &ds);
        }
    }
#endif
    free(surf);
}

void sd_syncobj_shutdown(struct sd_syncobj_ctx *ctx) {
    if (!ctx) return;
#ifdef SD_HAVE_DRM_SYNCOBJ
    if (ctx->manager) {
        wp_linux_drm_syncobj_manager_v1_destroy(ctx->manager);
        ctx->manager = NULL;
    }
#endif
    if (ctx->drm_fd >= 0) {
        close(ctx->drm_fd);
        ctx->drm_fd = -1;
    }
    ctx->active = 0;
    ctx->kernel_timeline_ok = 0;
    ctx->compositor_ok = 0;
    ctx->probed = 0;
    ctx->render_node[0] = '\0';
}
