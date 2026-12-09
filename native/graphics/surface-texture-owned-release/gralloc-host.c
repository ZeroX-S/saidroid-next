#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

/* C ABI only. Android libc++ objects stay inside the Android helper. */
typedef struct { int version,numFds,numInts; int data[]; } NativeHandle;
typedef const NativeHandle *Handle;
typedef struct { int32_t left,top,right,bottom; } Rect;
typedef struct {
    void *y;
    void *cb;
    void *cr;
    size_t ystride;
    size_t cstride;
    size_t chroma_step;
    uint32_t reserved[8];
} SdAndroidYCbCr;
#define SD_GBM_HANDLE_MAGIC 0x53444742 /* 'SDGB' */
#define SD_DRM_FORMAT_ABGR8888 0x34324241u
typedef struct Buffer {
    Handle handle; unsigned stride; int format,allocated;
    /* Mesa GBM / memfd fallback fields (NULL/0 when backed by libhybris). */
    void *gbm_bo;
    int dmabuf_fd;
    unsigned width,height,stride_bytes,fourcc,bpp;
    void *mapped_ptr;
    size_t mapped_size;
    /* Shadow linear ABGR8888 GBM DMA-BUF for CPU-written YUV420 buffers
     * (YV12 / NV21 / YCbCr_420_888) whose 16-byte chroma stride is rejected
     * by Turnip/Zink VK_EXT_image_drm_format_modifier. */
    void *shadow_bo;
    int shadow_fd;
    unsigned shadow_stride_bytes;
    unsigned shadow_fourcc;
    void *shadow_ptr;
    size_t shadow_size;
    int cpu_write_dirty;
    int is_mesa;
    int refs;
    int unlinked;
    struct Buffer *next;
} Buffer;
static pthread_once_t once=PTHREAD_ONCE_INIT;
static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER;
static Buffer *buffers;
static unsigned live_buffers;
static int (*allocate_buffer)(int,int,int,int,Handle*,unsigned*);
static int (*release_buffer)(Handle,int);
static int (*import_buffer)(Handle,Handle*);
static int (*lock_buffer)(Handle,int,int,int,int,int,void**);
static int (*unlock_buffer)(Handle);

/* Mesa GBM DMA-BUF fallback (active only when libgralloc.so.1 is absent). */
static int mesa_gbm_mode;
static int gbm_drm_fd = -1;
static void *gbm_device;
static void *(*p_gbm_create_device)(int);
static void *(*p_gbm_bo_create)(void*,uint32_t,uint32_t,uint32_t,uint32_t);
static void (*p_gbm_bo_destroy)(void*);
static uint32_t (*p_gbm_bo_get_stride)(void*);
static int (*p_gbm_bo_get_fd)(void*);

static void init_mesa_gbm(void) {
    void *lib = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    p_gbm_create_device = dlsym(lib, "gbm_create_device");
    p_gbm_bo_create = dlsym(lib, "gbm_bo_create");
    p_gbm_bo_destroy = dlsym(lib, "gbm_bo_destroy");
    p_gbm_bo_get_stride = dlsym(lib, "gbm_bo_get_stride");
    p_gbm_bo_get_fd = dlsym(lib, "gbm_bo_get_fd");
    if (!p_gbm_create_device || !p_gbm_bo_create || !p_gbm_bo_destroy ||
        !p_gbm_bo_get_stride || !p_gbm_bo_get_fd) return;
    const char *nodes[] = {
        "/dev/dri/renderD128", "/dev/dri/renderD129",
        "/dev/dri/renderD130", "/dev/dri/renderD131", NULL
    };
    for (int i = 0; nodes[i]; ++i) {
        int fd = open(nodes[i], O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        void *dev = p_gbm_create_device(fd);
        if (dev) {
            gbm_drm_fd = fd;
            gbm_device = dev;
            mesa_gbm_mode = 1;
            fprintf(stderr, "SDTEXTURE=gralloc_backend|mode=mesa-gbm|node=%s\n", nodes[i]);
            return;
        }
        close(fd);
    }
}

static void initialize(void) {
    void *library=dlopen("libgralloc.so.1",RTLD_NOW|RTLD_LOCAL);
    void (*initialize_gralloc)(int)=library?dlsym(library,"hybris_gralloc_initialize"):NULL;
    if(initialize_gralloc) {
        allocate_buffer=dlsym(library,"hybris_gralloc_allocate");
        release_buffer=dlsym(library,"hybris_gralloc_release");
        import_buffer=dlsym(library,"hybris_gralloc_import_buffer");
        lock_buffer=dlsym(library,"hybris_gralloc_lock");
        unlock_buffer=dlsym(library,"hybris_gralloc_unlock");
        initialize_gralloc(0);
        return;
    }
    init_mesa_gbm();
}

static void mesa_format_info(int hal_format, unsigned *fourcc_out, unsigned *bpp_out) {
    /* DRM_FORMAT_ABGR8888 = 'AB24' (RGBA in little-endian memory)
     * DRM_FORMAT_ARGB8888 = 'AR24' (BGRA in little-endian memory)
     * DRM_FORMAT_RGB565   = 'RG16' */
    switch (hal_format) {
        case 0:
        case 1:    /* HAL_PIXEL_FORMAT_RGBA_8888 */
        case 2:    /* HAL_PIXEL_FORMAT_RGBX_8888 */
        case 0x22: /* HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED */
        case 0x34324241: /* DRM_FORMAT_ABGR8888 ('AB24') */
            *fourcc_out = 0x34324241u;
            *bpp_out = 4;
            break;
        case 5:    /* HAL_PIXEL_FORMAT_BGRA_8888 */
        case 0x34325241: /* DRM_FORMAT_ARGB8888 ('AR24') */
            *fourcc_out = 0x34325241u;
            *bpp_out = 4;
            break;
        case 4:    /* HAL_PIXEL_FORMAT_RGB_565 */
            *fourcc_out = 0x36314752u;
            *bpp_out = 2;
            break;
        case 3:    /* HAL_PIXEL_FORMAT_RGB_888 */
            *fourcc_out = 0;
            *bpp_out = 3;
            break;
        default:
            *fourcc_out = 0;
            *bpp_out = 0;
            break;
    }
}

static int is_mesa_yuv420_format(int hal_format) {
    return hal_format == 0x32315659 /* HAL_PIXEL_FORMAT_YV12 */ ||
           hal_format == 17         /* HAL_PIXEL_FORMAT_YCrCb_420_SP (NV21) */ ||
           hal_format == 0x23       /* HAL_PIXEL_FORMAT_YCbCr_420_888 */;
}

static size_t mesa_yuv420_layout(unsigned w, unsigned h, int hal_format,
                                 unsigned *y_stride_out, unsigned *c_stride_out,
                                 size_t *y_off_out, size_t *u_off_out, size_t *v_off_out,
                                 unsigned *chroma_step_out) {
    unsigned y_stride = (w + 15u) & ~15u;
    unsigned half_h = (h + 1u) / 2u;
    size_t y_size = (size_t)y_stride * (size_t)h;
    unsigned c_stride = 0;
    unsigned chroma_step = 1;
    size_t u_off = 0, v_off = 0, total = 0;
    if (hal_format == 17) { /* NV21: Y followed by interleaved VU */
        c_stride = y_stride;
        chroma_step = 2;
        v_off = y_size;
        u_off = y_size + 1u;
        total = y_size + (size_t)c_stride * (size_t)half_h;
    } else if (hal_format == 0x32315659) { /* YV12: Y, then V, then U */
        c_stride = ((y_stride / 2u) + 15u) & ~15u;
        chroma_step = 1;
        v_off = y_size;
        u_off = y_size + (size_t)c_stride * (size_t)half_h;
        total = u_off + (size_t)c_stride * (size_t)half_h;
    } else { /* YCbCr_420_888 (I420 planar): Y, then U, then V */
        c_stride = ((y_stride / 2u) + 15u) & ~15u;
        chroma_step = 1;
        u_off = y_size;
        v_off = y_size + (size_t)c_stride * (size_t)half_h;
        total = v_off + (size_t)c_stride * (size_t)half_h;
    }
    if (y_stride_out) *y_stride_out = y_stride;
    if (c_stride_out) *c_stride_out = c_stride;
    if (y_off_out) *y_off_out = 0;
    if (u_off_out) *u_off_out = u_off;
    if (v_off_out) *v_off_out = v_off;
    if (chroma_step_out) *chroma_step_out = chroma_step;
    return total;
}

static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void convert_yuv420_to_abgr8888(const uint8_t *yuv, size_t yuv_size,
                                       unsigned w, unsigned h, int hal_format,
                                       uint8_t *dst_rgba, unsigned dst_stride_bytes) {
    unsigned y_stride = 0, c_stride = 0, chroma_step = 1;
    size_t y_off = 0, u_off = 0, v_off = 0;
    size_t needed = mesa_yuv420_layout(w, h, hal_format, &y_stride, &c_stride,
                                       &y_off, &u_off, &v_off, &chroma_step);
    if (!yuv || !dst_rgba || yuv_size < needed || dst_stride_bytes < w * 4u) return;

    for (unsigned row = 0; row < h; ++row) {
        const uint8_t *y_row = yuv + y_off + (size_t)row * (size_t)y_stride;
        const uint8_t *u_row = yuv + u_off + (size_t)(row >> 1) * (size_t)c_stride;
        const uint8_t *v_row = yuv + v_off + (size_t)(row >> 1) * (size_t)c_stride;
        uint8_t *out = dst_rgba + (size_t)row * (size_t)dst_stride_bytes;
        unsigned x = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint8x8_t v_y_bias = vdup_n_u8(16);
        const int16x8_t v_c_bias = vdupq_n_s16(128);
        const uint8x8_t v_alpha = vdup_n_u8(255);
        for (; x + 8u <= w; x += 8u) {
            uint8x8_t y8 = vld1_u8(y_row + x);
            uint8x8_t u8, v8;
            if (chroma_step == 1u) {
                uint32_t u32 = 0, v32 = 0;
                memcpy(&u32, u_row + (x >> 1), 4);
                memcpy(&v32, v_row + (x >> 1), 4);
                uint8x8_t u4 = vreinterpret_u8_u32(vdup_n_u32(u32));
                uint8x8_t v4 = vreinterpret_u8_u32(vdup_n_u32(v32));
                u8 = vzip1_u8(u4, u4);
                v8 = vzip1_u8(v4, v4);
            } else {
                /* NV21 interleaved [V0, U0, V1, U1, V2, U2, V3, U3] */
                uint8x8_t vu = vld1_u8(v_row + x);
                uint8x8_t v4 = vuzp1_u8(vu, vu);
                uint8x8_t u4 = vuzp2_u8(vu, vu);
                v8 = vzip1_u8(v4, v4);
                u8 = vzip1_u8(u4, u4);
            }
            int16x8_t c16 = vreinterpretq_s16_u16(vmovl_u8(vqsub_u8(y8, v_y_bias)));
            int16x8_t d16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), v_c_bias);
            int16x8_t e16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), v_c_bias);

            int16x4_t c_lo = vget_low_s16(c16), c_hi = vget_high_s16(c16);
            int16x4_t d_lo = vget_low_s16(d16), d_hi = vget_high_s16(d16);
            int16x4_t e_lo = vget_low_s16(e16), e_hi = vget_high_s16(e16);

            int32x4_t y_lo = vmull_n_s16(c_lo, 298);
            int32x4_t y_hi = vmull_n_s16(c_hi, 298);

            int32x4_t r_lo = vmlal_n_s16(y_lo, e_lo, 409);
            int32x4_t r_hi = vmlal_n_s16(y_hi, e_hi, 409);

            int32x4_t g_lo = vmlal_n_s16(vmlal_n_s16(y_lo, d_lo, -100), e_lo, -208);
            int32x4_t g_hi = vmlal_n_s16(vmlal_n_s16(y_hi, d_hi, -100), e_hi, -208);

            int32x4_t b_lo = vmlal_n_s16(y_lo, d_lo, 516);
            int32x4_t b_hi = vmlal_n_s16(y_hi, d_hi, 516);

            uint8x8x4_t rgba;
            rgba.val[0] = vqmovn_u16(vcombine_u16(vqrshrun_n_s32(r_lo, 8), vqrshrun_n_s32(r_hi, 8)));
            rgba.val[1] = vqmovn_u16(vcombine_u16(vqrshrun_n_s32(g_lo, 8), vqrshrun_n_s32(g_hi, 8)));
            rgba.val[2] = vqmovn_u16(vcombine_u16(vqrshrun_n_s32(b_lo, 8), vqrshrun_n_s32(b_hi, 8)));
            rgba.val[3] = v_alpha;
            vst4_u8(out + (size_t)x * 4u, rgba);
        }
#endif
        for (; x < w; ++x) {
            int c = (int)y_row[x] - 16;
            if (c < 0) c = 0;
            size_t cx = (size_t)(x >> 1) * (size_t)chroma_step;
            int d = (int)u_row[cx] - 128;
            int e = (int)v_row[cx] - 128;
            int y298 = 298 * c;
            uint8_t *px = out + (size_t)x * 4u;
            px[0] = clamp_u8((y298 + 409 * e + 128) >> 8);
            px[1] = clamp_u8((y298 - 100 * d - 208 * e + 128) >> 8);
            px[2] = clamp_u8((y298 + 516 * d + 128) >> 8);
            px[3] = 255;
        }
    }
}

static size_t mesa_memfd_size(unsigned w, unsigned h, int hal_format,
                              unsigned *stride_pixels_out, unsigned *stride_bytes_out,
                              unsigned *bpp_out) {
    if (hal_format == 3) { /* RGB_888 */
        unsigned sb = (w * 3u + 63u) & ~63u;
        *stride_pixels_out = w;
        *stride_bytes_out = sb;
        *bpp_out = 3;
        return (size_t)sb * (size_t)h;
    }
    if (hal_format == 0x21) { /* HAL_PIXEL_FORMAT_BLOB */
        *stride_pixels_out = w;
        *stride_bytes_out = w;
        *bpp_out = 1;
        return (size_t)w * (size_t)h;
    }
    if (is_mesa_yuv420_format(hal_format)) {
        unsigned y_stride = 0;
        size_t total = mesa_yuv420_layout(w, h, hal_format, &y_stride, NULL, NULL, NULL, NULL, NULL);
        *stride_pixels_out = y_stride;
        *stride_bytes_out = y_stride;
        *bpp_out = 1;
        return total;
    }
    /* Generic 4-bpp fallback */
    unsigned sp = (w + 15u) & ~15u;
    unsigned sb = sp * 4u;
    *stride_pixels_out = sp;
    *stride_bytes_out = sb;
    *bpp_out = 4;
    return (size_t)sb * (size_t)h;
}

static void destroy_buffer_resources(Buffer *entry) {
    if (!entry) return;
    if (entry->is_mesa) {
        if (entry->mapped_ptr && entry->mapped_size) {
            munmap(entry->mapped_ptr, entry->mapped_size);
        }
        if (entry->shadow_ptr && entry->shadow_size) {
            munmap(entry->shadow_ptr, entry->shadow_size);
        }
        if (entry->dmabuf_fd >= 0) close(entry->dmabuf_fd);
        if (entry->shadow_fd >= 0) close(entry->shadow_fd);
        if (entry->gbm_bo && p_gbm_bo_destroy) p_gbm_bo_destroy(entry->gbm_bo);
        if (entry->shadow_bo && p_gbm_bo_destroy) p_gbm_bo_destroy(entry->shadow_bo);
        free((void*)entry->handle);
    }
    free(entry);
}

static int remember(Handle handle,unsigned stride,int format,int allocated) {
    Buffer *entry=calloc(1,sizeof(*entry));if(!entry)return -ENOMEM;
    entry->handle=handle;entry->stride=stride;entry->format=format;entry->allocated=allocated;
    entry->dmabuf_fd=-1;entry->shadow_fd=-1;entry->refs=1;
    pthread_mutex_lock(&mutex);entry->next=buffers;buffers=entry;live_buffers++;pthread_mutex_unlock(&mutex);return 0;
}

static int mesa_allocate(unsigned w,unsigned h,int format,Handle *handle_out,unsigned *stride_out) {
    unsigned fourcc = 0, bpp = 0;
    mesa_format_info(format, &fourcc, &bpp);
    void *bo = NULL;
    int fd = -1;
    unsigned stride_bytes = 0, stride_pixels = 0;
    size_t alloc_size = 0;
    void *shadow_bo = NULL;
    int shadow_fd = -1;
    unsigned shadow_stride = 0, shadow_fourcc = 0;
    size_t shadow_size = 0;

    if (fourcc != 0 && gbm_device) {
        /* GBM_BO_USE_RENDERING (1<<2) | GBM_BO_USE_LINEAR (1<<4) */
        bo = p_gbm_bo_create(gbm_device, w, h, fourcc, (1u << 2) | (1u << 4));
        if (bo) {
            stride_bytes = p_gbm_bo_get_stride(bo);
            fd = p_gbm_bo_get_fd(bo);
            if (fd < 0 || stride_bytes < w * bpp) {
                if (fd >= 0) close(fd);
                p_gbm_bo_destroy(bo);
                bo = NULL;
                fd = -1;
            } else {
                stride_pixels = stride_bytes / bpp;
                alloc_size = (size_t)stride_bytes * (size_t)h;
            }
        }
    }
    if (!bo) {
        fourcc = 0;
        alloc_size = mesa_memfd_size(w, h, format, &stride_pixels, &stride_bytes, &bpp);
        if (!alloc_size) return -EINVAL;
        fd = memfd_create("sd-gbuf", MFD_CLOEXEC);
        if (fd < 0) return -errno;
        if (ftruncate(fd, (off_t)alloc_size) < 0) {
            int err = -errno;
            close(fd);
            return err;
        }
        /* For CPU-written YUV420 formats (YV12/NV21/YCbCr_420_888), pair the
         * Android-layout CPU memfd with a shadow linear ABGR8888 GBM DMA-BUF
         * converted via NEON on unlock so SurfaceTexture/EGLImage works cleanly. */
        if (is_mesa_yuv420_format(format) && gbm_device) {
            shadow_bo = p_gbm_bo_create(gbm_device, w, h, SD_DRM_FORMAT_ABGR8888, (1u << 2) | (1u << 4));
            if (shadow_bo) {
                shadow_stride = p_gbm_bo_get_stride(shadow_bo);
                shadow_fd = p_gbm_bo_get_fd(shadow_bo);
                if (shadow_fd < 0 || shadow_stride < w * 4u) {
                    if (shadow_fd >= 0) close(shadow_fd);
                    p_gbm_bo_destroy(shadow_bo);
                    shadow_bo = NULL;
                    shadow_fd = -1;
                    shadow_stride = 0;
                } else {
                    shadow_fourcc = SD_DRM_FORMAT_ABGR8888;
                    shadow_size = (size_t)shadow_stride * (size_t)h;
                }
            }
        }
    }

    int num_fds = (shadow_fd >= 0) ? 2 : 1;
    int num_ints = (shadow_fd >= 0) ? 7 : 6;
    NativeHandle *nh = calloc(1, sizeof(NativeHandle) + (size_t)(num_fds + num_ints) * sizeof(int));
    if (!nh) {
        close(fd);
        if (shadow_fd >= 0) close(shadow_fd);
        if (bo) p_gbm_bo_destroy(bo);
        if (shadow_bo) p_gbm_bo_destroy(shadow_bo);
        return -ENOMEM;
    }
    nh->version = (int)sizeof(NativeHandle);
    nh->numFds = num_fds;
    nh->numInts = num_ints;
    nh->data[0] = fd;
    if (shadow_fd >= 0) nh->data[1] = shadow_fd;
    nh->data[num_fds + 0] = SD_GBM_HANDLE_MAGIC;
    nh->data[num_fds + 1] = (int)w;
    nh->data[num_fds + 2] = (int)h;
    nh->data[num_fds + 3] = (int)stride_bytes;
    nh->data[num_fds + 4] = (int)fourcc;
    nh->data[num_fds + 5] = format;
    if (shadow_fd >= 0) nh->data[num_fds + 6] = (int)shadow_stride;

    Buffer *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        close(fd);
        if (shadow_fd >= 0) close(shadow_fd);
        if (bo) p_gbm_bo_destroy(bo);
        if (shadow_bo) p_gbm_bo_destroy(shadow_bo);
        free(nh);
        return -ENOMEM;
    }
    entry->handle = nh;
    entry->stride = stride_pixels;
    entry->format = format;
    entry->allocated = 1;
    entry->gbm_bo = bo;
    entry->dmabuf_fd = fd;
    entry->width = w;
    entry->height = h;
    entry->stride_bytes = stride_bytes;
    entry->fourcc = fourcc;
    entry->bpp = bpp;
    entry->mapped_size = alloc_size;
    entry->shadow_bo = shadow_bo;
    entry->shadow_fd = shadow_fd;
    entry->shadow_stride_bytes = shadow_stride;
    entry->shadow_fourcc = shadow_fourcc;
    entry->shadow_size = shadow_size;
    entry->is_mesa = 1;
    entry->refs = 1;

    pthread_mutex_lock(&mutex);
    entry->next = buffers;
    buffers = entry;
    live_buffers++;
    pthread_mutex_unlock(&mutex);

    *handle_out = nh;
    *stride_out = stride_pixels;
    fprintf(stderr,"SDTEXTURE=gralloc_allocate|size=%ux%u|format=%d|status=0|backend=%s\n",
            w,h,format,bo?"mesa-gbm":(shadow_fd>=0?"mesa-yuv-shadow":"mesa-memfd"));
    return 0;
}

static int mesa_import(Handle raw,unsigned w,unsigned h,int format,unsigned stride,Handle *out) {
    if (!raw || (raw->numFds != 1 && raw->numFds != 2) || raw->numInts < 6)
        return -EINVAL;
    int nfds = raw->numFds;
    int nints = raw->numInts;
    if (raw->data[nfds] != SD_GBM_HANDLE_MAGIC) return -EINVAL;
    int dup_fd = fcntl(raw->data[0], F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return -errno;
    int dup_shadow = -1;
    if (nfds == 2 && nints >= 7) {
        dup_shadow = fcntl(raw->data[1], F_DUPFD_CLOEXEC, 0);
        if (dup_shadow < 0) {
            int err = -errno;
            close(dup_fd);
            return err;
        }
    }
    NativeHandle *nh = calloc(1, sizeof(NativeHandle) + (size_t)(nfds + nints) * sizeof(int));
    if (!nh) {
        close(dup_fd);
        if (dup_shadow >= 0) close(dup_shadow);
        return -ENOMEM;
    }
    nh->version = (int)sizeof(NativeHandle);
    nh->numFds = nfds;
    nh->numInts = nints;
    nh->data[0] = dup_fd;
    if (nfds == 2) nh->data[1] = dup_shadow;
    memcpy(&nh->data[nfds], &raw->data[nfds], (size_t)nints * sizeof(int));

    unsigned rw = (unsigned)nh->data[nfds + 1];
    unsigned rh = (unsigned)nh->data[nfds + 2];
    unsigned sb = (unsigned)nh->data[nfds + 3];
    unsigned fourcc = (unsigned)nh->data[nfds + 4];
    int fmt = nh->data[nfds + 5] ? nh->data[nfds + 5] : format;
    unsigned shadow_sb = (dup_shadow >= 0 && nints >= 7) ? (unsigned)nh->data[nfds + 6] : 0;
    unsigned unused_fourcc = 0, bpp = 4;
    mesa_format_info(fmt, &unused_fourcc, &bpp);
    if (!bpp) bpp = 1;
    if (!rw) rw = w;
    if (!rh) rh = h;
    if (!sb) sb = stride * bpp;

    Buffer *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        close(dup_fd);
        if (dup_shadow >= 0) close(dup_shadow);
        free(nh);
        return -ENOMEM;
    }
    entry->handle = nh;
    entry->stride = stride ? stride : (bpp ? sb / bpp : rw);
    entry->format = fmt;
    entry->allocated = 0;
    entry->gbm_bo = NULL;
    entry->dmabuf_fd = dup_fd;
    entry->width = rw;
    entry->height = rh;
    entry->stride_bytes = sb;
    entry->fourcc = fourcc;
    entry->bpp = bpp;
    entry->mapped_size = (size_t)sb * (size_t)rh;
    if (fourcc == 0) {
        unsigned sp_tmp = 0, sb_tmp = 0, bpp_tmp = 0;
        size_t msz = mesa_memfd_size(rw, rh, fmt, &sp_tmp, &sb_tmp, &bpp_tmp);
        if (msz > entry->mapped_size) entry->mapped_size = msz;
    }
    entry->shadow_bo = NULL;
    entry->shadow_fd = dup_shadow;
    entry->shadow_stride_bytes = shadow_sb;
    entry->shadow_fourcc = (dup_shadow >= 0 && shadow_sb >= rw * 4u) ? SD_DRM_FORMAT_ABGR8888 : 0;
    entry->shadow_size = (dup_shadow >= 0 && shadow_sb) ? (size_t)shadow_sb * (size_t)rh : 0;
    entry->is_mesa = 1;
    entry->refs = 1;

    pthread_mutex_lock(&mutex);
    entry->next = buffers;
    buffers = entry;
    live_buffers++;
    pthread_mutex_unlock(&mutex);

    *out = nh;
    return 0;
}

static int release(Handle handle) {
    pthread_mutex_lock(&mutex);Buffer **at=&buffers,*entry=NULL;
    while(*at){if((*at)->handle==handle){entry=*at;*at=entry->next;break;}at=&(*at)->next;}
    unsigned remaining=entry?--live_buffers:live_buffers;
    int destroy_now = 0;
    int is_mesa = 0;
    int was_allocated = 0;
    if (entry) {
        entry->unlinked = 1;
        is_mesa = entry->is_mesa;
        was_allocated = entry->allocated;
        if (--entry->refs <= 0) destroy_now = 1;
    }
    pthread_mutex_unlock(&mutex);if(!entry)return -EINVAL;
    int result = 0;
    if (!is_mesa) {
        result = release_buffer(handle, was_allocated);
    }
    fprintf(stderr,"SDTEXTURE=gralloc_release|status=%d|remaining=%u\n",result,remaining);
    if (destroy_now) destroy_buffer_resources(entry);
    return result;
}
int sd_texture_allocate(unsigned w,unsigned h,int format,unsigned layers,uint64_t usage,Handle *handle,unsigned *stride) {
    pthread_once(&once,initialize);
    if(!handle||!stride)return -ENODEV;
    if(mesa_gbm_mode) {
        if(layers!=1||!w||!h||w>16384||h>16384)return -EINVAL;
        return mesa_allocate(w,h,format,handle,stride);
    }
    if(!allocate_buffer)return -ENODEV;
    if(layers!=1||!w||!h||w>16384||h>16384||(usage>>32))return -EINVAL;
    int result=allocate_buffer(w,h,format,(int)usage,handle,stride);
    if(!result){result=remember(*handle,*stride,format,1);if(result)release_buffer(*handle,1);}
    fprintf(stderr,"SDTEXTURE=gralloc_allocate|size=%ux%u|format=%d|status=%d\n",w,h,format,result);
    return result;
}
int sd_texture_free(Handle handle){return release(handle);}
int sd_texture_owns_handle(Handle handle){pthread_mutex_lock(&mutex);Buffer*entry=buffers;while(entry&&entry->handle!=handle)entry=entry->next;int found=entry!=NULL;pthread_mutex_unlock(&mutex);return found;}
int sd_texture_dmabuf_info(Handle handle,int *fd_out,unsigned *w_out,unsigned *h_out,unsigned *stride_bytes_out,unsigned *fourcc_out) {
    if (!handle) return 0;
    int found = 0;
    pthread_mutex_lock(&mutex);
    Buffer *entry = buffers;
    while (entry && entry->handle != handle) entry = entry->next;
    if (entry && entry->is_mesa) {
        if (entry->shadow_fd >= 0 && entry->shadow_fourcc != 0) {
            if (fd_out) *fd_out = entry->shadow_fd;
            if (w_out) *w_out = entry->width;
            if (h_out) *h_out = entry->height;
            if (stride_bytes_out) *stride_bytes_out = entry->shadow_stride_bytes;
            if (fourcc_out) *fourcc_out = entry->shadow_fourcc;
            found = 1;
        } else if (entry->dmabuf_fd >= 0 && entry->fourcc != 0) {
            if (fd_out) *fd_out = entry->dmabuf_fd;
            if (w_out) *w_out = entry->width;
            if (h_out) *h_out = entry->height;
            if (stride_bytes_out) *stride_bytes_out = entry->stride_bytes;
            if (fourcc_out) *fourcc_out = entry->fourcc;
            found = 1;
        }
    }
    pthread_mutex_unlock(&mutex);
    return found;
}
int sd_texture_import(Handle raw,unsigned w,unsigned h,unsigned layers,int format,uint64_t usage,unsigned stride,Handle *out) {
    (void)usage;pthread_once(&once,initialize);
    if(!raw||!out||layers!=1)return -EINVAL;
    if(mesa_gbm_mode) return mesa_import(raw,w,h,format,stride,out);
    (void)w;(void)h;
    if(!import_buffer)return -EINVAL;
    int result=import_buffer(raw,out);if(!result){result=remember(*out,stride,format,0);if(result)release_buffer(*out,0);}return result;
}
static int wait_fence(int fd){if(fd<0)return 0;struct pollfd p={.fd=fd,.events=POLLIN};int result;do{result=poll(&p,1,3000);}while(result<0&&errno==EINTR);close(fd);return result>0?0:result==0?-ETIMEDOUT:-errno;}
int sd_texture_lock(Handle handle,uint64_t usage,const Rect *rect,void **out,int fence,int *pixel,int *stride) {
    int result=wait_fence(fence);if(result)return result;
    pthread_mutex_lock(&mutex);Buffer *entry=buffers;while(entry&&entry->handle!=handle)entry=entry->next;
    if(!entry||!rect||!out){pthread_mutex_unlock(&mutex);return -EINVAL;}
    if(entry->is_mesa) {
        if (!entry->mapped_ptr) {
            if (entry->dmabuf_fd < 0 || !entry->mapped_size) {
                pthread_mutex_unlock(&mutex);
                return -EINVAL;
            }
            void *p = mmap(NULL, entry->mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED, entry->dmabuf_fd, 0);
            if (p == MAP_FAILED) {
                int err = -errno;
                pthread_mutex_unlock(&mutex);
                return err;
            }
            entry->mapped_ptr = p;
        }
        if (entry->shadow_fd >= 0 && ((usage & 0xF0u) != 0 || usage == 0)) {
            entry->cpu_write_dirty = 1;
        }
        int fd = entry->dmabuf_fd;
        unsigned fourcc = entry->fourcc;
        void *ptr = entry->mapped_ptr;
        unsigned bpp = entry->bpp;
        unsigned sb = entry->stride_bytes;
        pthread_mutex_unlock(&mutex);
        if (fourcc != 0 && fd >= 0) {
            struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
            (void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
        }
        *out = ptr;
        if (pixel) *pixel = bpp ? (int)bpp : -1;
        if (stride) *stride = sb ? (int)sb : -1;
        return 0;
    }
    int format=entry->format;unsigned row=entry->stride;pthread_mutex_unlock(&mutex);
    if(usage>>32)return -EINVAL;
    result=lock_buffer(handle,(int)usage,rect->left,rect->top,rect->right-rect->left,rect->bottom-rect->top,out);
    if(!result){int bpp=(format==1||format==2||format==5)?4:format==4?2:0;if(pixel)*pixel=bpp?bpp:-1;if(stride)*stride=bpp?(int)row*bpp:-1;}return result;
}
int sd_texture_unlock(Handle handle,int *fence){
    pthread_once(&once,initialize);
    if(mesa_gbm_mode) {
        int fd = -1; unsigned fourcc = 0; int found = 0;
        int do_yuv_convert = 0;
        int shadow_fd = -1;
        void *src_ptr = NULL; size_t src_size = 0;
        void *dst_ptr = NULL; unsigned dst_stride = 0;
        unsigned w = 0, h = 0; int fmt = 0;
        Buffer *retained = NULL;
        pthread_mutex_lock(&mutex);
        Buffer *entry = buffers;
        while (entry && entry->handle != handle) entry = entry->next;
        if (entry && entry->is_mesa) {
            found = 1; fd = entry->dmabuf_fd; fourcc = entry->fourcc;
            if (entry->shadow_fd >= 0 && entry->cpu_write_dirty && entry->mapped_ptr) {
                if (!entry->shadow_ptr && entry->shadow_size) {
                    void *sp = mmap(NULL, entry->shadow_size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, entry->shadow_fd, 0);
                    if (sp != MAP_FAILED) entry->shadow_ptr = sp;
                }
                if (entry->shadow_ptr) {
                    entry->cpu_write_dirty = 0;
                    entry->refs++;
                    retained = entry;
                    do_yuv_convert = 1;
                    shadow_fd = entry->shadow_fd;
                    src_ptr = entry->mapped_ptr;
                    src_size = entry->mapped_size;
                    dst_ptr = entry->shadow_ptr;
                    dst_stride = entry->shadow_stride_bytes;
                    w = entry->width;
                    h = entry->height;
                    fmt = entry->format;
                }
            }
        }
        pthread_mutex_unlock(&mutex);
        if (!found) return -EINVAL;
        if (do_yuv_convert) {
            struct dma_buf_sync s_start = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
            struct dma_buf_sync s_end   = { .flags = DMA_BUF_SYNC_END   | DMA_BUF_SYNC_WRITE };
            (void)ioctl(shadow_fd, DMA_BUF_IOCTL_SYNC, &s_start);
            convert_yuv420_to_abgr8888((const uint8_t *)src_ptr, src_size, w, h, fmt,
                                       (uint8_t *)dst_ptr, dst_stride);
            (void)ioctl(shadow_fd, DMA_BUF_IOCTL_SYNC, &s_end);
            int destroy_now = 0;
            pthread_mutex_lock(&mutex);
            if (--retained->refs <= 0 && retained->unlinked) destroy_now = 1;
            pthread_mutex_unlock(&mutex);
            if (destroy_now) destroy_buffer_resources(retained);
        }
        if (fourcc != 0 && fd >= 0) {
            struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW };
            (void)ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
        }
        if (fence) *fence = -1;
        return 0;
    }
    if(!unlock_buffer)return -ENODEV;
    int result=unlock_buffer(handle);if(fence)*fence=-1;return result;
}
int sd_tex_supported(void*self,unsigned w,unsigned h,int format,unsigned layers,uint64_t usage,unsigned char*out)
    __asm__("bionic__ZN7android19GraphicBufferMapper11isSupportedEjjijmPb");
int sd_tex_supported(void*self,unsigned w,unsigned h,int format,unsigned layers,uint64_t usage,unsigned char*out) {
    (void)self;if(!out)return -EINVAL;
    Handle handle=NULL;unsigned stride=0;
    int result=sd_texture_allocate(w,h,format,layers,usage,&handle,&stride);
    *out=result==0;
    if(!result)return sd_texture_free(handle);
    return result==-ENODEV?result:0;
}
static int sd_texture_lock_ycbcr_impl(Handle handle, unsigned usage, const Rect *rect,
                                      void *out_raw, int fence) {
    int result = wait_fence(fence);
    if (result) return result;
    pthread_once(&once, initialize);
    if (!mesa_gbm_mode) return -ENOTSUP;
    if (!handle || !rect || !out_raw) return -EINVAL;
    pthread_mutex_lock(&mutex);
    Buffer *entry = buffers;
    while (entry && entry->handle != handle) entry = entry->next;
    if (!entry || !entry->is_mesa || !is_mesa_yuv420_format(entry->format)) {
        pthread_mutex_unlock(&mutex);
        return -EINVAL;
    }
    if (!entry->mapped_ptr) {
        if (entry->dmabuf_fd < 0 || !entry->mapped_size) {
            pthread_mutex_unlock(&mutex);
            return -EINVAL;
        }
        void *p = mmap(NULL, entry->mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                       entry->dmabuf_fd, 0);
        if (p == MAP_FAILED) {
            int err = -errno;
            pthread_mutex_unlock(&mutex);
            return err;
        }
        entry->mapped_ptr = p;
    }
    if (entry->shadow_fd >= 0 && ((usage & 0xF0u) != 0 || usage == 0)) {
        entry->cpu_write_dirty = 1;
    }
    uint8_t *base = (uint8_t *)entry->mapped_ptr;
    unsigned w = entry->width, h = entry->height;
    int fmt = entry->format;
    pthread_mutex_unlock(&mutex);

    unsigned y_stride = 0, c_stride = 0, chroma_step = 1;
    size_t y_off = 0, u_off = 0, v_off = 0;
    (void)mesa_yuv420_layout(w, h, fmt, &y_stride, &c_stride, &y_off, &u_off, &v_off, &chroma_step);
    SdAndroidYCbCr *ycbcr = (SdAndroidYCbCr *)out_raw;
    memset(ycbcr, 0, sizeof(*ycbcr));
    ycbcr->y = base + y_off;
    ycbcr->cb = base + u_off;
    ycbcr->cr = base + v_off;
    ycbcr->ystride = y_stride;
    ycbcr->cstride = c_stride;
    ycbcr->chroma_step = chroma_step;
    return 0;
}
int sd_tex_ycbcr(void*self,Handle handle,unsigned usage,const Rect*rect,void*out)
    __asm__("bionic__ZN7android19GraphicBufferMapper9lockYCbCrEPK13native_handlejRKNS_4RectEP13android_ycbcr");
int sd_tex_ycbcr(void*self,Handle handle,unsigned usage,const Rect*rect,void*out){(void)self;return sd_texture_lock_ycbcr_impl(handle,usage,rect,out,-1);}
int sd_tex_ycbcr_async(void*self,Handle handle,unsigned usage,const Rect*rect,void*out,int fence)
    __asm__("bionic__ZN7android19GraphicBufferMapper14lockAsyncYCbCrEPK13native_handlejRKNS_4RectEP13android_ycbcri");
int sd_tex_ycbcr_async(void*self,Handle handle,unsigned usage,const Rect*rect,void*out,int fence){(void)self;return sd_texture_lock_ycbcr_impl(handle,usage,rect,out,fence);}

/* Singleton storage holds no HAL object; all calls below route to owned buffers.
 * The Android helper defines the exact C++ constructor/allocator ABI wrappers. */
void sd_texture_transport(Handle handle,unsigned *fds,unsigned *ints){if(fds)*fds=handle?handle->numFds:0;if(ints)*ints=handle?handle->numInts:0;}

/* Imported C++ method wrappers use AArch64's C-compatible pointer/integer ABI.
 * No glibc std::string is created. A nontrivial Android requestorName parameter
 * is forwarded intact to the matching Android-ABI helper for destruction. */
static int (*android_allocate)(void*,unsigned,unsigned,int,unsigned,uint64_t,Handle*,unsigned*,uint64_t,void*);
void sd_texture_set_allocator(void *fn){android_allocate=fn;}
void sd_tex_mapper_ctor0(void *self) __asm__("bionic__ZN7android19GraphicBufferMapperC1Ev");
void sd_tex_mapper_ctor0(void *self){memset(self,0,16);}
void sd_tex_mapper_ctor1(void *self) __asm__("bionic__ZN7android19GraphicBufferMapperC2Ev");
void sd_tex_mapper_ctor1(void *self){memset(self,0,16);}
void sd_tex_allocator_ctor0(void *self) __asm__("bionic__ZN7android22GraphicBufferAllocatorC1Ev");
void sd_tex_allocator_ctor0(void *self){memset(self,0,16);}
void sd_tex_allocator_ctor1(void *self) __asm__("bionic__ZN7android22GraphicBufferAllocatorC2Ev");
void sd_tex_allocator_ctor1(void *self){memset(self,0,16);}
void sd_tex_allocator_dtor0(void *self) __asm__("bionic__ZN7android22GraphicBufferAllocatorD1Ev");
void sd_tex_allocator_dtor0(void *self){(void)self;}
void sd_tex_allocator_dtor1(void *self) __asm__("bionic__ZN7android22GraphicBufferAllocatorD2Ev");
void sd_tex_allocator_dtor1(void *self){(void)self;}
int sd_tex_allocate0(void*self,unsigned w,unsigned h,int f,unsigned layers,uint64_t usage,Handle*out,unsigned*stride,uint64_t id,void*name) __asm__("bionic__ZN7android22GraphicBufferAllocator8allocateEjjijmPPK13native_handlePjmNSt3__112basic_stringIcNS6_11char_traitsIcEENS6_9allocatorIcEEEE");
int sd_tex_allocate0(void*self,unsigned w,unsigned h,int f,unsigned layers,uint64_t usage,Handle*out,unsigned*stride,uint64_t id,void*name){return android_allocate?android_allocate(self,w,h,f,layers,usage,out,stride,id,name):-ENODEV;}
int sd_tex_free0(void*self,Handle h) __asm__("bionic__ZN7android22GraphicBufferAllocator4freeEPK13native_handle");
int sd_tex_free0(void*self,Handle h){(void)self;return sd_texture_free(h);}
int sd_tex_free1(void*self,Handle h) __asm__("bionic__ZN7android19GraphicBufferMapper10freeBufferEPK13native_handle");
int sd_tex_free1(void*self,Handle h){(void)self;return sd_texture_free(h);}
int sd_tex_import0(void*self,Handle raw,unsigned w,unsigned h,unsigned layers,int f,uint64_t usage,unsigned stride,Handle*out) __asm__("bionic__ZN7android19GraphicBufferMapper12importBufferEPK13native_handlejjjimjPS3_");
int sd_tex_import0(void*self,Handle raw,unsigned w,unsigned h,unsigned layers,int f,uint64_t usage,unsigned stride,Handle*out){(void)self;return sd_texture_import(raw,w,h,layers,f,usage,stride,out);}
void sd_tex_transport0(void*self,Handle h,unsigned*fds,unsigned*ints) __asm__("bionic__ZN7android19GraphicBufferMapper16getTransportSizeEPK13native_handlePjS4_");
void sd_tex_transport0(void*self,Handle h,unsigned*fds,unsigned*ints){(void)self;sd_texture_transport(h,fds,ints);}
int sd_tex_lock0(void*self,Handle h,unsigned usage,const Rect*r,void**out,int*pixel,int*stride) __asm__("bionic__ZN7android19GraphicBufferMapper4lockEPK13native_handlejRKNS_4RectEPPvPiS9_");
int sd_tex_lock0(void*self,Handle h,unsigned usage,const Rect*r,void**out,int*pixel,int*stride){(void)self;return sd_texture_lock(h,usage,r,out,-1,pixel,stride);}
int sd_tex_lock_async0(void*self,Handle h,unsigned usage,const Rect*r,void**out,int fence,int*pixel,int*stride) __asm__("bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlejRKNS_4RectEPPviPiS9_");
int sd_tex_lock_async0(void*self,Handle h,unsigned usage,const Rect*r,void**out,int fence,int*pixel,int*stride){(void)self;return sd_texture_lock(h,usage,r,out,fence,pixel,stride);}
int sd_tex_lock640(void*self,Handle h,uint64_t producer,uint64_t consumer,const Rect*r,void**out,int fence,int*pixel,int*stride) __asm__("bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlemmRKNS_4RectEPPviPiS9_");
int sd_tex_lock640(void*self,Handle h,uint64_t producer,uint64_t consumer,const Rect*r,void**out,int fence,int*pixel,int*stride){(void)self;return sd_texture_lock(h,producer|consumer,r,out,fence,pixel,stride);}
/* The retained API28 libui omits the optional pixel/stride output parameters. */
int sd_tex_lock_api28(void*self,Handle h,unsigned usage,const Rect*r,void**out)
    __asm__("bionic__ZN7android19GraphicBufferMapper4lockEPK13native_handlejRKNS_4RectEPPv");
int sd_tex_lock_api28(void*self,Handle h,unsigned usage,const Rect*r,void**out) {
    (void)self;return sd_texture_lock(h,usage,r,out,-1,NULL,NULL);
}
int sd_tex_lock_async_api28(void*self,Handle h,unsigned usage,const Rect*r,void**out,int fence)
    __asm__("bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlejRKNS_4RectEPPvi");
int sd_tex_lock_async_api28(void*self,Handle h,unsigned usage,const Rect*r,void**out,int fence) {
    (void)self;return sd_texture_lock(h,usage,r,out,fence,NULL,NULL);
}
int sd_tex_lock64_api28(void*self,Handle h,uint64_t producer,uint64_t consumer,const Rect*r,void**out,int fence)
    __asm__("bionic__ZN7android19GraphicBufferMapper9lockAsyncEPK13native_handlemmRKNS_4RectEPPvi");
int sd_tex_lock64_api28(void*self,Handle h,uint64_t producer,uint64_t consumer,const Rect*r,void**out,int fence) {
    (void)self;return sd_texture_lock(h,producer|consumer,r,out,fence,NULL,NULL);
}
int sd_tex_unlock0(void*self,Handle h) __asm__("bionic__ZN7android19GraphicBufferMapper6unlockEPK13native_handle");
int sd_tex_unlock0(void*self,Handle h){(void)self;return sd_texture_unlock(h,NULL);}
int sd_tex_unlock_async0(void*self,Handle h,int*fence) __asm__("bionic__ZN7android19GraphicBufferMapper11unlockAsyncEPK13native_handlePi");
int sd_tex_unlock_async0(void*self,Handle h,int*fence){(void)self;return sd_texture_unlock(h,fence);}
