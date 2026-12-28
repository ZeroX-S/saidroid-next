/*
 * gralloc-dmaheap.c — Freestanding ARM64 Android Gralloc 0.3 HAL backed by
 * standard Linux /dev/dma_heap/system DMA-BUF allocations.
 *
 * Designed for SailDroid high-API AOSP container slots (API 33 / API 35):
 * - Zero libc/glibc/Bionic symbol dependencies (direct Linux aarch64 syscalls)
 *   so the exact same ~12 KB shared object loads cleanly under Android Bionic.
 * - Allocates real Linux DMA-BUF fds via DMA_HEAP_IOCTL_ALLOC so open-source
 *   Mesa Turnip KGSL (Adreno) and other Vulkan/ANGLE drivers import GPU buffers
 *   zero-copy while CPU/Wayland consumers read cache-coherently via
 *   DMA_BUF_IOCTL_SYNC.
 * - Exposes 'gmsm' linear modifier metadata for Mesa u_gralloc_fallback and
 *   implements lock_ycbcr / lockAsync / unlockAsync / getTransportSize /
 *   validateBufferSize for Android IAllocator 2.0 & IMapper 2.0/2.1.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* ---------------- Direct ARM64 Linux syscalls (zero libc) ---------------- */

#define SYS_ioctl 29L
#define SYS_ftruncate 46L
#define SYS_openat 56L
#define SYS_close 57L
#define SYS_ppoll 73L
#define SYS_munmap 215L
#define SYS_mmap 222L
#define SYS_memfd_create 279L

#define AT_FDCWD (-100)
#define O_RDWR 2
#define O_CLOEXEC 02000000
#define MFD_CLOEXEC 0x0001U

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_ANONYMOUS 0x20

#define POLLIN 0x0001

#define EINVAL 22
#define ENOMEM 12
#define EBADF 9
#define ENOENT 2
#define ENOSYS 38

/* Linux <linux/dma-heap.h> & <linux/dma-buf.h> */
#define DMA_HEAP_IOCTL_ALLOC 0xc0184800UL
struct sd_dma_heap_alloc_data {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};

#define DMA_BUF_IOCTL_SYNC 0x40086200UL
#define DMA_BUF_SYNC_READ (1ULL << 0)
#define DMA_BUF_SYNC_WRITE (2ULL << 0)
#define DMA_BUF_SYNC_RW (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START (0ULL << 2)
#define DMA_BUF_SYNC_END (1ULL << 2)
struct sd_dma_buf_sync {
    uint64_t flags;
};

struct sd_pollfd {
    int fd;
    short events;
    short revents;
};

struct sd_timespec {
    long tv_sec;
    long tv_nsec;
};

#ifdef SD_GRALLOC_TEST_HOST
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
static inline long sc1(long n, long a0) {
    if (n == SYS_close) return close((int)a0);
    return -ENOSYS;
}
static inline long sc2(long n, long a0, long a1) {
    if (n == SYS_munmap) return munmap((void *)a0, (size_t)a1);
    if (n == SYS_ftruncate) return ftruncate((int)a0, (off_t)a1);
    if (n == SYS_memfd_create) return syscall(__NR_memfd_create, (const char *)a0, (unsigned)a1);
    return -ENOSYS;
}
static inline long sc3(long n, long a0, long a1, long a2) {
    (void)n; (void)a0; (void)a1; (void)a2;
    return 0; /* ioctl(DMA_BUF_IOCTL_SYNC) no-op in host memfd test */
}
static inline long sc4(long n, long a0, long a1, long a2, long a3) {
    (void)n; (void)a0; (void)a1; (void)a2; (void)a3;
    return -ENOENT; /* force memfd fallback in host unit test */
}
static inline long sc5(long n, long a0, long a1, long a2, long a3, long a4) {
    (void)n; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4;
    return 0;
}
static inline long sc6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    if (n == SYS_mmap) return (long)mmap((void *)a0, (size_t)a1, (int)a2, (int)a3, (int)a4, (off_t)a5);
    return -ENOSYS;
}
#else
static inline long sc1(long n, long a0) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sc2(long n, long a0, long a1) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}
static inline long sc3(long n, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static inline long sc4(long n, long a0, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static inline long sc5(long n, long a0, long a1, long a2, long a3, long a4) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}
static inline long sc6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
#endif

static void sd_zero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) b[i] = 0;
}

static int sd_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a;
        ++b;
    }
    return *a == *b;
}

static void *sd_mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    long r = sc6(SYS_mmap, (long)addr, (long)len, prot, flags, fd, off);
    if (r < 0 && r >= -4095) return (void *)-1L;
    return (void *)r;
}

static void sd_wait_and_close_fence(int fence_fd) {
    if (fence_fd < 0) return;
    struct sd_pollfd pfd = {fence_fd, POLLIN, 0};
    struct sd_timespec ts = {3, 0};
    (void)sc5(SYS_ppoll, (long)&pfd, 1, (long)&ts, 0, 0);
    (void)sc1(SYS_close, fence_fd);
}

/* ---------------- AOSP Gralloc 0.3 / Hardware ABI structs ---------------- */

#define MAKE_TAG(A, B, C, D) (((uint32_t)(A) << 24) | ((uint32_t)(B) << 16) | ((uint32_t)(C) << 8) | (uint32_t)(D))
#define HARDWARE_MODULE_TAG MAKE_TAG('H', 'W', 'M', 'T')
#define HARDWARE_DEVICE_TAG MAKE_TAG('H', 'W', 'D', 'T')
#define GRALLOC_MODULE_API_VERSION_0_3 0x0003U
#define HARDWARE_HAL_API_VERSION 0x0100U

#define GRALLOC_HARDWARE_MODULE_ID "gralloc"
#define GRALLOC_HARDWARE_GPU0 "gpu0"

#define GRALLOC_USAGE_SW_READ_OFTEN 0x00000003U
#define GRALLOC_USAGE_SW_READ_MASK 0x0000000F
#define GRALLOC_USAGE_SW_WRITE_OFTEN 0x00000030U
#define GRALLOC_USAGE_SW_WRITE_MASK 0x000000F0
#define GRALLOC_USAGE_HW_COMPOSER 0x00000800U
#define GRALLOC_USAGE_HW_FB 0x00001000U
#define SD_USAGE_COMPRESSED_MASK 0x48000000U

#define HAL_PIXEL_FORMAT_RGBA_8888 1
#define HAL_PIXEL_FORMAT_RGBX_8888 2
#define HAL_PIXEL_FORMAT_RGB_888 3
#define HAL_PIXEL_FORMAT_RGB_565 4
#define HAL_PIXEL_FORMAT_BGRA_8888 5
#define HAL_PIXEL_FORMAT_YCrCb_420_SP 0x11
#define HAL_PIXEL_FORMAT_RGBA_FP16 0x16
#define HAL_PIXEL_FORMAT_BLOB 0x21
#define HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED 0x22
#define HAL_PIXEL_FORMAT_YCbCr_420_888 0x23
#define HAL_PIXEL_FORMAT_RGBA_1010102 0x2b
#define HAL_PIXEL_FORMAT_YV12 0x32315659

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[];
} native_handle_t;

typedef const native_handle_t *buffer_handle_t;

struct android_ycbcr {
    void *y;
    void *cb;
    void *cr;
    size_t ystride;
    size_t cstride;
    size_t chroma_step;
    uint32_t reserved[8];
};

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id, struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
} hw_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
} hw_device_t;

typedef struct gralloc_module_t {
    struct hw_module_t common;
    int (*registerBuffer)(struct gralloc_module_t const *module, buffer_handle_t handle);
    int (*unregisterBuffer)(struct gralloc_module_t const *module, buffer_handle_t handle);
    int (*lock)(struct gralloc_module_t const *module, buffer_handle_t handle, int usage,
                int l, int t, int w, int h, void **vaddr);
    int (*unlock)(struct gralloc_module_t const *module, buffer_handle_t handle);
    int (*perform)(struct gralloc_module_t const *module, int operation, ...);
    int (*lock_ycbcr)(struct gralloc_module_t const *module, buffer_handle_t handle, int usage,
                      int l, int t, int w, int h, struct android_ycbcr *ycbcr);
    int (*lockAsync)(struct gralloc_module_t const *module, buffer_handle_t handle, int usage,
                     int l, int t, int w, int h, void **vaddr, int fenceFd);
    int (*unlockAsync)(struct gralloc_module_t const *module, buffer_handle_t handle, int *fenceFd);
    int (*lockAsync_ycbcr)(struct gralloc_module_t const *module, buffer_handle_t handle, int usage,
                           int l, int t, int w, int h, struct android_ycbcr *ycbcr, int fenceFd);
    int32_t (*getTransportSize)(struct gralloc_module_t const *module, buffer_handle_t handle,
                                uint32_t *outNumFds, uint32_t *outNumInts);
    int32_t (*validateBufferSize)(struct gralloc_module_t const *device, buffer_handle_t handle,
                                  uint32_t w, uint32_t h, int32_t format, int usage,
                                  uint32_t stride);
    void *reserved_proc[1];
} gralloc_module_t;

typedef struct alloc_device_t {
    struct hw_device_t common;
    int (*alloc)(struct alloc_device_t *dev, int w, int h, int format, int usage,
                 buffer_handle_t *handle, int *stride);
    int (*free)(struct alloc_device_t *dev, buffer_handle_t handle);
    void (*dump)(struct alloc_device_t *dev, char *buff, int buff_len);
    void *reserved_proc[7];
} alloc_device_t;

/* ---------------- Private DMA-BUF handle layout ---------------- */

/* 112-byte 2-FD / 23-int linear DMA-BUF handle layout compatible with BOTH:
 *   1. Mesa Turnip KGSL u_gralloc_fallback:
 *        data[0]         = main dma-buf fd
 *        data[numFds]    = 'gmsm' magic (data[2] at byte offset 20)
 *        data[numFds+1]  = linear flags (bit 0x08000000 cleared => DRM_FORMAT_MOD_LINEAR)
 *   2. Host SFOS libhybris / IMapper 4.0 android_wlegl zero-copy Wayland EGL import:
 *        numFds = 2 [fd, fd_metadata], numInts = 23, magic = 'gmsm', linear non-UBWC flags,
 *        32 KB zero-initialized metadata dma-buf fd, monotonic 64-bit buffer id.
 */
#define SD_GMSM_MAGIC MAKE_TAG('g', 'm', 's', 'm')
#define SD_LINEAR_HANDLE_FLAGS 0x04100288
#define SD_METADATA_BYTES 32768U
#define SD_NUM_FDS 2
#define SD_NUM_INTS 23

/* Normalize handle usage bits for pure linear pitch-aligned DMA-BUF allocations:
 * strip framebuffer/composer/compressed layout hints and assert CPU read/write
 * capability so host libhybris / vendor IMapper & EGL importers always sample
 * plane 0 from byte offset 0 instead of assuming a leading compression
 * meta-plane header (e.g. on FramebufferSurface allocations with usage 0x1b00). */
static uint32_t sanitize_linear_handle_usage(int usage) {
    uint32_t u = (uint32_t)usage;
    u &= ~(GRALLOC_USAGE_HW_FB | GRALLOC_USAGE_HW_COMPOSER | SD_USAGE_COMPRESSED_MASK);
    u |= (GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN);
    return u;
}

typedef struct sd_handle {
    native_handle_t base;        /* off  0..11: version=12, numFds=2, numInts=23 */
    int fd;                      /* off 12 (data[ 0]): main DMA-BUF fd */
    int fd_metadata;             /* off 16 (data[ 1]): 32 KB zeroed metadata DMA-BUF fd */
    int magic;                   /* off 20 (data[ 2]): SD_GMSM_MAGIC ('gmsm') */
    int flags;                   /* off 24 (data[ 3]): linear flags (bit 0x08000000 == 0) */
    int width;                   /* off 28 (data[ 4]): aligned width in pixels (stride) */
    int height;                  /* off 32 (data[ 5]): height in pixels */
    int unaligned_width;         /* off 36 (data[ 6]): requested width */
    int unaligned_height;        /* off 40 (data[ 7]): requested height */
    int format;                  /* off 44 (data[ 8]): HAL_PIXEL_FORMAT_* */
    int buffer_type;             /* off 48 (data[ 9]): 0 = UI/RGB, 1 = VIDEO/YUV */
    uint32_t layer_count;        /* off 52 (data[10]): 1 */
    uint32_t id_lo;              /* off 56 (data[11]): unique buffer id low 32 */
    uint32_t id_hi;              /* off 60 (data[12]): unique buffer id high 32 */
    uint32_t usage_lo;           /* off 64 (data[13]): usage low 32 */
    uint32_t usage_hi;           /* off 68 (data[14]): usage high 32 */
    uint32_t size;               /* off 72 (data[15]): page-aligned byte size */
    uint32_t offset;             /* off 76 (data[16]): 0 */
    uint32_t base_lo;            /* off 80 (data[17]): 0 */
    uint32_t base_hi;            /* off 84 (data[18]): 0 */
    uint32_t fb_mdata_pad;       /* off 88 (data[19]): 0 */
    uint32_t base_meta_lo;       /* off 92 (data[20]): 0 */
    uint32_t base_meta_hi;       /* off 96 (data[21]): 0 */
    uint32_t gpuaddr_lo;         /* off 100 (data[22]): 0 */
    uint32_t gpuaddr_hi;         /* off 104 (data[23]): 0 */
    uint32_t reserved_size;      /* off 108 (data[24]): 0 */
} sd_handle_t;

typedef char sd_handle_size_check[(sizeof(sd_handle_t) == 112) ? 1 : -1];

static volatile uint64_t g_next_buf_id = 0x53440000ULL;

static int validate_handle(buffer_handle_t h) {
    if (!h) return 0;
    if (h->version != (int)sizeof(native_handle_t)) return 0;
    if (h->numFds != SD_NUM_FDS || h->numInts != SD_NUM_INTS) return 0;
    const sd_handle_t *sh = (const sd_handle_t *)h;
    if ((uint32_t)sh->magic != SD_GMSM_MAGIC) return 0;
    if (sh->fd < 0 || sh->fd_metadata < 0 || sh->size == 0) return 0;
    return 1;
}

static size_t align_up(size_t v, size_t a) {
    return (v + a - 1U) & ~(a - 1U);
}

/* ---------------- Process-local mapping table (thread-safe spinlock) ---------------- */

#define MAX_MAPS 2048

struct map_entry {
    buffer_handle_t handle;
    int fd;
    size_t size;
    void *vaddr;
};

static volatile int g_map_lock = 0;
static struct map_entry g_maps[MAX_MAPS];

static inline void spin_lock(volatile int *lk) {
    while (__atomic_exchange_n(lk, 1, __ATOMIC_ACQUIRE) != 0) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
}
static inline void spin_unlock(volatile int *lk) {
    __atomic_store_n(lk, 0, __ATOMIC_RELEASE);
}

static void *ensure_mapped(const sd_handle_t *sh) {
    buffer_handle_t key = (buffer_handle_t)sh;
    spin_lock(&g_map_lock);
    for (int i = 0; i < MAX_MAPS; ++i) {
        if (g_maps[i].handle == key && g_maps[i].vaddr != NULL) {
            void *ret = g_maps[i].vaddr;
            spin_unlock(&g_map_lock);
            return ret;
        }
    }
    spin_unlock(&g_map_lock);

    void *va = sd_mmap(NULL, (size_t)sh->size, PROT_READ | PROT_WRITE, MAP_SHARED, sh->fd, 0);
    if (va == (void *)-1L) return NULL;

    spin_lock(&g_map_lock);
    int free_idx = -1;
    for (int i = 0; i < MAX_MAPS; ++i) {
        if (g_maps[i].handle == key && g_maps[i].vaddr != NULL) {
            void *existing = g_maps[i].vaddr;
            spin_unlock(&g_map_lock);
            (void)sc2(SYS_munmap, (long)va, (long)sh->size);
            return existing;
        }
        if (free_idx < 0 && g_maps[i].handle == NULL) free_idx = i;
    }
    if (free_idx >= 0) {
        g_maps[free_idx].handle = key;
        g_maps[free_idx].fd = sh->fd;
        g_maps[free_idx].size = (size_t)sh->size;
        g_maps[free_idx].vaddr = va;
        spin_unlock(&g_map_lock);
        return va;
    }
    spin_unlock(&g_map_lock);
    (void)sc2(SYS_munmap, (long)va, (long)sh->size);
    return NULL;
}

static int is_handle_mapped(buffer_handle_t key) {
    spin_lock(&g_map_lock);
    for (int i = 0; i < MAX_MAPS; ++i) {
        if (g_maps[i].handle == key && g_maps[i].vaddr != NULL) {
            spin_unlock(&g_map_lock);
            return 1;
        }
    }
    spin_unlock(&g_map_lock);
    return 0;
}

static void unmap_handle(buffer_handle_t key) {
    void *va = NULL;
    size_t sz = 0;
    spin_lock(&g_map_lock);
    for (int i = 0; i < MAX_MAPS; ++i) {
        if (g_maps[i].handle == key) {
            va = g_maps[i].vaddr;
            sz = g_maps[i].size;
            g_maps[i].handle = NULL;
            g_maps[i].fd = -1;
            g_maps[i].size = 0;
            g_maps[i].vaddr = NULL;
            break;
        }
    }
    spin_unlock(&g_map_lock);
    if (va && sz > 0) {
        (void)sc2(SYS_munmap, (long)va, (long)sz);
    }
}

static void sync_dmabuf(int fd, uint64_t dir_flags) {
    struct sd_dma_buf_sync s = {dir_flags};
    (void)sc3(SYS_ioctl, fd, (long)DMA_BUF_IOCTL_SYNC, (long)&s);
}

/* ---------------- Allocation via /dev/dma_heap/system ---------------- */

static volatile int g_heap_fd = -1;

static int get_dma_heap_fd(void) {
    int fd = __atomic_load_n(&g_heap_fd, __ATOMIC_ACQUIRE);
    if (fd >= 0) return fd;
    int opened = (int)sc4(SYS_openat, AT_FDCWD, (long)"/dev/dma_heap/system", O_RDWR | O_CLOEXEC, 0);
    if (opened < 0) return -1;
    int expected = -1;
    if (!__atomic_compare_exchange_n(&g_heap_fd, &expected, opened, 0, __ATOMIC_RELEASE,
                                     __ATOMIC_ACQUIRE)) {
        (void)sc1(SYS_close, opened);
        return expected;
    }
    return opened;
}

static int alloc_backing_fd(size_t size) {
    int hfd = get_dma_heap_fd();
    if (hfd >= 0) {
        struct sd_dma_heap_alloc_data req;
        sd_zero(&req, sizeof(req));
        req.len = (uint64_t)size;
        req.fd_flags = O_RDWR | O_CLOEXEC;
        req.heap_flags = 0;
        if (sc3(SYS_ioctl, hfd, (long)DMA_HEAP_IOCTL_ALLOC, (long)&req) == 0 && (int)req.fd >= 0) {
            return (int)req.fd;
        }
    }
    /* Safe fallback to memfd if dma_heap is absent on an old kernel */
    int mfd = (int)sc2(SYS_memfd_create, (long)"sd-gralloc", MFD_CLOEXEC);
    if (mfd < 0) return -1;
    if (sc2(SYS_ftruncate, mfd, (long)size) != 0) {
        (void)sc1(SYS_close, mfd);
        return -1;
    }
    return mfd;
}

static int compute_layout(int w, int h, int format, int *out_stride, int *out_ystride,
                          int *out_cstride, size_t *out_size) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return -EINVAL;
    size_t stride = 0, ystride = 0, cstride = 0, total = 0;

    switch (format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_BGRA_8888:
        case HAL_PIXEL_FORMAT_RGBA_1010102:
        case HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED:
            stride = align_up((size_t)w, 64U);
            ystride = stride * 4U;
            total = ystride * align_up((size_t)h, 16U);
            break;
        case HAL_PIXEL_FORMAT_RGB_888:
            stride = align_up((size_t)w, 64U);
            ystride = stride * 3U;
            total = ystride * align_up((size_t)h, 16U);
            break;
        case HAL_PIXEL_FORMAT_RGB_565:
            stride = align_up((size_t)w, 64U);
            ystride = stride * 2U;
            total = ystride * align_up((size_t)h, 16U);
            break;
        case HAL_PIXEL_FORMAT_RGBA_FP16:
            stride = align_up((size_t)w, 64U);
            ystride = stride * 8U;
            total = ystride * align_up((size_t)h, 16U);
            break;
        case HAL_PIXEL_FORMAT_BLOB:
            stride = (size_t)w;
            ystride = (size_t)w;
            total = (size_t)w * (size_t)h;
            break;
        case HAL_PIXEL_FORMAT_YCbCr_420_888:
        case HAL_PIXEL_FORMAT_YCrCb_420_SP: {
            stride = align_up((size_t)w, 64U);
            ystride = stride;
            cstride = stride;
            size_t ah = align_up((size_t)h, 16U);
            total = ystride * ah + cstride * (ah / 2U);
            break;
        }
        case HAL_PIXEL_FORMAT_YV12: {
            /* Align Y stride to 128 bytes so chroma stride (stride / 2) is always
             * 64-byte aligned for linear GPU importers (e.g. Adreno/Turnip pitchalign=64),
             * while strictly preserving Android's official YV12 contract
             * c_stride = ALIGN(stride / 2, 16) for CPU software video decoders. */
            stride = align_up((size_t)w, 128U);
            ystride = stride;
            cstride = align_up(ystride / 2U, 16U);
            size_t ah = align_up((size_t)h, 16U);
            total = ystride * ah + 2U * cstride * (ah / 2U);
            break;
        }
        default:
            /* Generic 4-bpp fallback for vendor/extended formats */
            stride = align_up((size_t)w, 64U);
            ystride = stride * 4U;
            total = ystride * align_up((size_t)h, 16U);
            break;
    }

    total = align_up(total > 0 ? total : 4096U, 4096U);
    if (total > (512UL * 1024UL * 1024UL)) return -ENOMEM;

    *out_stride = (int)stride;
    *out_ystride = (int)ystride;
    *out_cstride = (int)cstride;
    *out_size = total;
    return 0;
}

/* ---------------- Gralloc module & alloc device methods ---------------- */

static int gr_register(gralloc_module_t const *mod, buffer_handle_t handle) {
    (void)mod;
    return validate_handle(handle) ? 0 : -EINVAL;
}

static int gr_unregister(gralloc_module_t const *mod, buffer_handle_t handle) {
    (void)mod;
    if (!validate_handle(handle)) return -EINVAL;
    unmap_handle(handle);
    return 0;
}

static int gr_lock(gralloc_module_t const *mod, buffer_handle_t handle, int usage,
                   int l, int t, int w, int h, void **vaddr) {
    (void)mod;
    (void)l;
    (void)t;
    (void)w;
    (void)h;
    if (!validate_handle(handle)) return -EINVAL;
    const sd_handle_t *sh = (const sd_handle_t *)handle;
    if (vaddr) {
        void *va = ensure_mapped(sh);
        if (!va) return -ENOMEM;
        uint64_t sf = DMA_BUF_SYNC_START;
        if (usage & GRALLOC_USAGE_SW_WRITE_MASK) sf |= DMA_BUF_SYNC_RW;
        else sf |= DMA_BUF_SYNC_READ;
        sync_dmabuf(sh->fd, sf);
        *vaddr = va;
    }
    return 0;
}

static int gr_unlock(gralloc_module_t const *mod, buffer_handle_t handle) {
    (void)mod;
    if (!validate_handle(handle)) return -EINVAL;
    const sd_handle_t *sh = (const sd_handle_t *)handle;
    if (is_handle_mapped(handle)) {
        sync_dmabuf(sh->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);
    }
    return 0;
}

static int gr_perform(gralloc_module_t const *mod, int operation, ...) {
    (void)mod;
    (void)operation;
    return -EINVAL;
}

static int gr_lock_ycbcr(gralloc_module_t const *mod, buffer_handle_t handle, int usage,
                         int l, int t, int w, int h, struct android_ycbcr *ycbcr) {
    (void)mod;
    (void)l;
    (void)t;
    (void)w;
    (void)h;
    if (!validate_handle(handle) || !ycbcr) return -EINVAL;
    const sd_handle_t *sh = (const sd_handle_t *)handle;
    if (sh->format != HAL_PIXEL_FORMAT_YCbCr_420_888 &&
        sh->format != HAL_PIXEL_FORMAT_YCrCb_420_SP &&
        sh->format != HAL_PIXEL_FORMAT_YV12) {
        return -EINVAL;
    }

    sd_zero(ycbcr, sizeof(*ycbcr));
    int s_px = 0, ys_i = 0, cs_i = 0;
    size_t req_sz = 0;
    if (compute_layout(sh->unaligned_width, sh->unaligned_height, sh->format,
                       &s_px, &ys_i, &cs_i, &req_sz) != 0) {
        return -EINVAL;
    }
    size_t ys = (size_t)ys_i;
    size_t cs = (size_t)cs_i;
    /* HAL_PIXEL_FORMAT_YV12 & YCrCb_420_SP (NV21) specify y_size = y_stride * height
     * (exact height, not 16-aligned) so callers using gr_lock() (e.g. MediaCodec
     * SoftwareRenderer on 1920x1080) match lock_ycbcr() byte-for-byte. */
    size_t y_rows = (sh->format == HAL_PIXEL_FORMAT_YV12 ||
                     sh->format == HAL_PIXEL_FORMAT_YCrCb_420_SP)
                        ? (size_t)sh->unaligned_height
                        : align_up((size_t)sh->unaligned_height, 16U);
    size_t cb_off = 0, cr_off = 0, cstep = 2U;

    if (sh->format == HAL_PIXEL_FORMAT_YCbCr_420_888) {
        /* NV12 semi-planar */
        cb_off = ys * y_rows;
        cr_off = cb_off + 1U;
        cstep = 2U;
    } else if (sh->format == HAL_PIXEL_FORMAT_YCrCb_420_SP) {
        /* NV21 semi-planar */
        cr_off = ys * y_rows;
        cb_off = cr_off + 1U;
        cstep = 2U;
    } else {
        /* YV12 planar (Y -> V/Cr -> U/Cb) */
        cr_off = ys * y_rows;
        cb_off = cr_off + cs * ((y_rows + 1U) / 2U);
        cstep = 1U;
    }

    ycbcr->ystride = ys;
    ycbcr->cstride = cs;
    ycbcr->chroma_step = cstep;

    if ((usage & (GRALLOC_USAGE_SW_READ_MASK | GRALLOC_USAGE_SW_WRITE_MASK)) != 0) {
        void *va = ensure_mapped(sh);
        if (!va) return -ENOMEM;
        uint64_t sf = DMA_BUF_SYNC_START |
                      ((usage & GRALLOC_USAGE_SW_WRITE_MASK) ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ);
        sync_dmabuf(sh->fd, sf);
        uint8_t *base = (uint8_t *)va;
        ycbcr->y = base;
        ycbcr->cb = base + cb_off;
        ycbcr->cr = base + cr_off;
    } else {
        /* Offset-query mode (usage == 0, e.g. Mesa u_gralloc_fallback):
         * return relative byte offsets from start of the DMA-BUF without mmap. */
        ycbcr->y = (void *)(uintptr_t)0;
        ycbcr->cb = (void *)(uintptr_t)cb_off;
        ycbcr->cr = (void *)(uintptr_t)cr_off;
    }
    return 0;
}

static int gr_lock_async(gralloc_module_t const *mod, buffer_handle_t handle, int usage,
                         int l, int t, int w, int h, void **vaddr, int fence_fd) {
    sd_wait_and_close_fence(fence_fd);
    return gr_lock(mod, handle, usage, l, t, w, h, vaddr);
}

static int gr_unlock_async(gralloc_module_t const *mod, buffer_handle_t handle, int *fence_fd) {
    int rc = gr_unlock(mod, handle);
    if (fence_fd) *fence_fd = -1;
    return rc;
}

static int gr_lock_async_ycbcr(gralloc_module_t const *mod, buffer_handle_t handle, int usage,
                               int l, int t, int w, int h, struct android_ycbcr *ycbcr,
                               int fence_fd) {
    sd_wait_and_close_fence(fence_fd);
    return gr_lock_ycbcr(mod, handle, usage, l, t, w, h, ycbcr);
}

static int32_t gr_get_transport_size(gralloc_module_t const *mod, buffer_handle_t handle,
                                     uint32_t *out_num_fds, uint32_t *out_num_ints) {
    (void)mod;
    if (!validate_handle(handle)) return -EINVAL;
    if (out_num_fds) *out_num_fds = SD_NUM_FDS;
    if (out_num_ints) *out_num_ints = SD_NUM_INTS;
    return 0;
}

static int32_t gr_validate_buffer_size(gralloc_module_t const *mod, buffer_handle_t handle,
                                       uint32_t w, uint32_t h, int32_t format, int usage,
                                       uint32_t stride) {
    (void)mod;
    (void)usage;
    (void)stride;
    if (!validate_handle(handle)) return -EINVAL;
    const sd_handle_t *sh = (const sd_handle_t *)handle;
    int s = 0, ys = 0, cs = 0;
    size_t req = 0;
    if (compute_layout((int)w, (int)h, format, &s, &ys, &cs, &req) != 0) return -EINVAL;
    return ((size_t)sh->size >= req) ? 0 : -EINVAL;
}

static int gr_alloc(alloc_device_t *dev, int w, int h, int format, int usage,
                    buffer_handle_t *out_handle, int *out_stride) {
    (void)dev;
    if (!out_handle || !out_stride) return -EINVAL;

    int stride = 0, ystride = 0, cstride = 0;
    size_t size = 0;
    int rc = compute_layout(w, h, format, &stride, &ystride, &cstride, &size);
    if (rc != 0) return rc;

    int fd = alloc_backing_fd(size);
    if (fd < 0) return -ENOMEM;
    int fd_meta = alloc_backing_fd(SD_METADATA_BYTES);
    if (fd_meta < 0) {
        (void)sc1(SYS_close, fd);
        return -ENOMEM;
    }

    sd_handle_t *sh = (sd_handle_t *)sd_mmap(NULL, 4096U, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sh == (sd_handle_t *)-1L) {
        (void)sc1(SYS_close, fd_meta);
        (void)sc1(SYS_close, fd);
        return -ENOMEM;
    }
    uint64_t bid = __atomic_add_fetch(&g_next_buf_id, 1ULL, __ATOMIC_RELAXED);
    int is_yuv = (format == HAL_PIXEL_FORMAT_YCbCr_420_888 ||
                  format == HAL_PIXEL_FORMAT_YCrCb_420_SP ||
                  format == HAL_PIXEL_FORMAT_YV12)
                     ? 1
                     : 0;
    sd_zero(sh, sizeof(*sh));
    sh->base.version = (int)sizeof(native_handle_t);
    sh->base.numFds = SD_NUM_FDS;
    sh->base.numInts = SD_NUM_INTS;
    sh->fd = fd;
    sh->fd_metadata = fd_meta;
    sh->magic = (int)SD_GMSM_MAGIC;
    sh->flags = SD_LINEAR_HANDLE_FLAGS; /* Linear DMA-BUF (bit 0x08000000 == 0, non-UBWC) */
    sh->width = stride;
    sh->height = h;
    sh->unaligned_width = w;
    sh->unaligned_height = h;
    sh->format = format;
    sh->buffer_type = is_yuv;
    sh->layer_count = 1U;
    sh->id_lo = (uint32_t)(bid & 0xffffffffULL);
    sh->id_hi = (uint32_t)(bid >> 32);
    sh->usage_lo = sanitize_linear_handle_usage(usage);
    sh->usage_hi = 0U;
    sh->size = (uint32_t)size;

    *out_handle = (buffer_handle_t)sh;
    *out_stride = stride;
    return 0;
}

static int gr_free(alloc_device_t *dev, buffer_handle_t handle) {
    (void)dev;
    if (!validate_handle(handle)) return -EINVAL;
    sd_handle_t *sh = (sd_handle_t *)handle;
    unmap_handle(handle);
    if (sh->fd_metadata >= 0) (void)sc1(SYS_close, sh->fd_metadata);
    if (sh->fd >= 0) (void)sc1(SYS_close, sh->fd);
    (void)sc2(SYS_munmap, (long)sh, 4096L);
    return 0;
}

static int gr_device_close(hw_device_t *dev) {
    if (!dev) return 0;
    (void)sc2(SYS_munmap, (long)dev, 4096L);
    return 0;
}

static int gr_module_open(const hw_module_t *module, const char *id, hw_device_t **device) {
    if (!device || !sd_streq(id, GRALLOC_HARDWARE_GPU0)) return -EINVAL;
    alloc_device_t *dev = (alloc_device_t *)sd_mmap(NULL, 4096U, PROT_READ | PROT_WRITE,
                                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (dev == (alloc_device_t *)-1L) return -ENOMEM;
    sd_zero(dev, sizeof(*dev));
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = 0;
    dev->common.module = (hw_module_t *)module;
    dev->common.close = gr_device_close;
    dev->alloc = gr_alloc;
    dev->free = gr_free;
    *device = &dev->common;
    return 0;
}

static hw_module_methods_t g_gralloc_methods = {
    .open = gr_module_open,
};

__attribute__((visibility("default")))
gralloc_module_t HMI = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = GRALLOC_MODULE_API_VERSION_0_3,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = GRALLOC_HARDWARE_MODULE_ID,
        .name = "SailDroid DMA-BUF Heap Gralloc HAL",
        .author = "SailDroid",
        .methods = &g_gralloc_methods,
        .dso = NULL,
        .reserved = {0},
    },
    .registerBuffer = gr_register,
    .unregisterBuffer = gr_unregister,
    .lock = gr_lock,
    .unlock = gr_unlock,
    .perform = gr_perform,
    .lock_ycbcr = gr_lock_ycbcr,
    .lockAsync = gr_lock_async,
    .unlockAsync = gr_unlock_async,
    .lockAsync_ycbcr = gr_lock_async_ycbcr,
    .getTransportSize = gr_get_transport_size,
    .validateBufferSize = gr_validate_buffer_size,
    .reserved_proc = {0},
};
