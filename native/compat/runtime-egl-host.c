#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

typedef void *EGLDisplay;typedef void *EGLConfig;typedef void *EGLContext;typedef void *EGLSurface;typedef void *EGLSync;typedef void *EGLImage;typedef void *EGLClientBuffer;
typedef unsigned EGLBoolean;typedef unsigned EGLenum;typedef int EGLint;typedef intptr_t EGLAttrib;typedef uint64_t EGLTime;
enum { EGL_BUFFER_AGE_EXT = 0x313d, EGL_TIMESTAMPS_ANDROID = 0x3430 };
typedef unsigned GLenum;typedef unsigned GLuint;typedef int GLint;typedef int GLsizei;typedef unsigned char GLboolean;typedef unsigned char GLubyte;typedef signed char GLbyte;typedef short GLshort;typedef unsigned short GLushort;typedef float GLfloat;typedef float GLclampf;typedef char GLchar;typedef unsigned GLbitfield;typedef intptr_t GLintptr;typedef intptr_t GLsizeiptr;typedef int64_t GLint64;typedef uint64_t GLuint64;typedef int32_t GLfixed;typedef void *GLeglImageOES;typedef struct __GLsync *GLsync;typedef void (*GLDEBUGPROC)(GLenum source,GLenum type,GLuint id,GLenum severity,GLsizei length,const GLchar *message,const void *userParam);typedef GLDEBUGPROC GLDEBUGPROCKHR;
_Static_assert(sizeof(void*)==8&&sizeof(EGLint)==4,"API 28 ARM64 EGL ABI");
static pthread_once_t once=PTHREAD_ONCE_INIT;
static void *egl_library,*gles_library;
static void *(*get_proc)(const char*);
static EGLContext (*cached_egl_get_current_context)(void);
static unsigned gl_no_context_logs;
static _Thread_local EGLint egl_error;
static _Thread_local GLenum gl_error;
static _Thread_local EGLContext g_sd_bound_ctx;
static _Thread_local EGLSurface g_sd_bound_draw;
static _Thread_local int g_sd_ctx_tracked;
static _Thread_local GLuint g_sd_rot_fbo;
static void *sdwindow_symbol(const char *sym);
static int sd_rot_fbo_is_bound(GLenum target);
static GLenum sd_rot_translate_attachment(GLenum att);
static const GLenum *sd_rot_translate_attachments(GLsizei n, const GLenum *in, GLenum *scratch, GLsizei cap);
static const GLenum *sd_rot_translate_draw_buffers(GLsizei n, const GLenum *in, GLenum *scratch, GLsizei cap);
static void rot_sync_current_surface(EGLSurface surface, EGLContext ctx);
static int rot_blit_before_swap(EGLDisplay d, EGLSurface surface);
static void opaque_alpha_fix_before_swap(EGLDisplay d, EGLSurface surface);
static void egl_capture_cover_if_needed(EGLDisplay d, EGLSurface surface, int require_swapped);
static int g_cover_req_active;
static int g_egl_subsurface_count;
/* libhybris helper.cpp keeps an unsynchronized process-wide std::map of
 * EGLSurface -> native window. Android's RenderThread, GLThread and local
 * color producers can create/destroy queues concurrently. Writers must exclude
 * both other writers and swaps/interval calls that read that map. The lock is
 * process-private and never spans Java callbacks or sdwindow geometry locks. */
static pthread_rwlock_t window_mappings=PTHREAD_RWLOCK_INITIALIZER;
static _Thread_local unsigned g_wm_write_depth;
static _Thread_local unsigned g_wm_read_depth;

static inline void wm_rdlock(void) {
    if (g_wm_write_depth > 0 || g_wm_read_depth > 0) {
        g_wm_read_depth++;
        return;
    }
    if (pthread_rwlock_rdlock(&window_mappings) == 0) {
        g_wm_read_depth = 1;
    }
}
static inline void wm_rdunlock(void) {
    if (g_wm_read_depth == 0) return;
    g_wm_read_depth--;
    if (g_wm_read_depth == 0 && g_wm_write_depth == 0) {
        pthread_rwlock_unlock(&window_mappings);
    }
}
static inline void wm_wrlock(void) {
    if (g_wm_write_depth > 0) {
        g_wm_write_depth++;
        return;
    }
    unsigned saved_reads = g_wm_read_depth;
    if (saved_reads > 0) {
        g_wm_read_depth = 0;
        pthread_rwlock_unlock(&window_mappings);
    }
    if (pthread_rwlock_wrlock(&window_mappings) == 0) {
        g_wm_write_depth = 1;
        g_wm_read_depth = saved_reads;
    }
}
static inline void wm_wrunlock(void) {
    if (g_wm_write_depth == 0) return;
    g_wm_write_depth--;
    if (g_wm_write_depth == 0) {
        unsigned saved_reads = g_wm_read_depth;
        g_wm_read_depth = 0;
        pthread_rwlock_unlock(&window_mappings);
        if (saved_reads > 0 && pthread_rwlock_rdlock(&window_mappings) == 0) {
            g_wm_read_depth = saved_reads;
        }
    }
}
EGLSurface sd_egl_host_create_window(EGLDisplay d,EGLConfig c,void *window,const EGLint *attrs);
EGLBoolean sd_egl_host_swap(EGLDisplay d,EGLSurface surface);
EGLBoolean sd_egl_host_destroy_surface(EGLDisplay display,EGLSurface surface);
void sd_egl_notify_resize(void *native_window);

typedef unsigned (*sd_egl_destroy_cb)(void *,void *);
static void *(*hwui_display)(void);
static void *(*hwui_window)(int);
static int (*hwui_identify)(void *);
static void (*hwui_presented)(void);
static void *(*hwui_window_acquire)(int,uint64_t *);
static void (*hwui_presented_gen)(int,uint64_t);
static void (*hwui_release)(int,uint64_t,void *,void *,sd_egl_destroy_cb);
static int (*hwui_swap_timing_enabled)(void);
static void (*hwui_swap_started)(int,uint64_t);
void sd_hwui_register_host(void *(*display)(void),void *(*window)(int),int (*identify)(void *),void (*presented)(void)) {
    hwui_display=display;hwui_window=window;hwui_identify=identify;hwui_presented=presented;
}
int sd_hwui_identify_window(void *window) {
    return (hwui_identify && window) ? hwui_identify(window) : 0;
}
void sd_hwui_register_lifecycle(void *(*window_acquire)(int,uint64_t *),void (*presented_gen)(int,uint64_t),void (*release)(int,uint64_t,void *,void *,sd_egl_destroy_cb)) {
    hwui_window_acquire=window_acquire;hwui_presented_gen=presented_gen;hwui_release=release;
}
void sd_hwui_register_swap_timing(int (*enabled)(void),void (*started)(int,uint64_t)) {
    hwui_swap_started=started;
    hwui_swap_timing_enabled=enabled;
}
static void initialize(void){
    egl_library=dlopen("libEGL.so.1",RTLD_NOW|RTLD_LOCAL);
    gles_library=dlopen("libGLESv2.so.2",RTLD_NOW|RTLD_LOCAL);
    if(egl_library){
        get_proc=dlsym(egl_library,"eglGetProcAddress");
        EGLContext (*get_ctx)(void)=dlsym(egl_library,"eglGetCurrentContext");
        __atomic_store_n(&cached_egl_get_current_context,get_ctx,__ATOMIC_RELEASE);
    }
}
static void *entry(const char *name){pthread_once(&once,initialize);void *result=egl_library?dlsym(egl_library,name):NULL;if(!result&&gles_library)result=dlsym(gles_library,name);return result?result:get_proc?get_proc(name):NULL;}
static void *vendor_egl_entry(const char *name){
    pthread_once(&once,initialize);
    struct { void *(*symbol)(const char *); } *iface =
        egl_library ? dlsym(egl_library, "hybris_egl_interface") : NULL;
    return (iface && iface->symbol) ? iface->symbol(name) : NULL;
}
static int has_hybris_egl(void){
    static int cached = -1;
    int val = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(val < 0, 0)) {
        pthread_once(&once, initialize);
        val = (egl_library && dlsym(egl_library, "hybris_egl_interface") != NULL) ? 1 : 0;
        __atomic_store_n(&cached, val, __ATOMIC_RELEASE);
    }
    return val;
}
/* ------------------------------------------------------------------------
 * Mesa Pbuffer -> DMA-BUF EGLSurface bridge for Android BufferQueue
 * (SurfaceTexture / TextureView) producers when host EGL is Mesa rather
 * than libhybris.
 * --------------------------------------------------------------------- */
struct sd_anw_base {
    int magic;
    int version;
    void *reserved[4];
    void (*incRef)(struct sd_anw_base *base);
    void (*decRef)(struct sd_anw_base *base);
};
struct sd_anw {
    struct sd_anw_base common;
    uint32_t flags;
    int minSwapInterval;
    int maxSwapInterval;
    float xdpi;
    float ydpi;
    intptr_t oem[4];
    int (*setSwapInterval)(struct sd_anw *win, int interval);
    int (*dequeueBuffer_DEPRECATED)(struct sd_anw *win, void **buf);
    int (*lockBuffer_DEPRECATED)(struct sd_anw *win, void *buf);
    int (*queueBuffer_DEPRECATED)(struct sd_anw *win, void *buf);
    int (*query)(const struct sd_anw *win, int what, int *value);
    int (*perform)(struct sd_anw *win, int op, ...);
    int (*cancelBuffer_DEPRECATED)(struct sd_anw *win, void *buf);
    int (*dequeueBuffer)(struct sd_anw *win, void **buf, int *fenceFd);
    int (*queueBuffer)(struct sd_anw *win, void *buf, int fenceFd);
    int (*cancelBuffer)(struct sd_anw *win, void *buf, int fenceFd);
};
_Static_assert(offsetof(struct sd_anw, query) == 144, "API 28 ARM64 ANativeWindow::query offset");
_Static_assert(offsetof(struct sd_anw, perform) == 152, "API 28 ARM64 ANativeWindow::perform offset");
_Static_assert(offsetof(struct sd_anw, dequeueBuffer) == 168, "API 28 ARM64 ANativeWindow::dequeueBuffer offset");
_Static_assert(offsetof(struct sd_anw, queueBuffer) == 176, "API 28 ARM64 ANativeWindow::queueBuffer offset");

enum { SD_MESA_TEX_IMG_SLOTS = 8 };
struct mesa_tex_img_slot {
    void *buf;
    int fd;
    unsigned w, h, stride, fourcc;
    EGLImage image;
};
struct mesa_tex_surface {
    EGLDisplay dpy;
    EGLConfig cfg;
    EGLSurface pbuf;
    struct sd_anw *win;
    int pbuf_w, pbuf_h;
    int api_connected;
    EGLContext blit_ctx;
    GLuint blit_fbo;
    GLuint blit_tex;
    unsigned img_cursor;
    struct mesa_tex_img_slot imgs[SD_MESA_TEX_IMG_SLOTS];
    pthread_mutex_t lock;
    struct mesa_tex_surface *next;
};
static struct mesa_tex_surface *mesa_tex_surfaces;
static pthread_mutex_t mesa_tex_lock = PTHREAD_MUTEX_INITIALIZER;

static struct mesa_tex_surface *find_mesa_tex(EGLSurface surf) {
    if (!surf) return NULL;
    pthread_mutex_lock(&mesa_tex_lock);
    struct mesa_tex_surface *m = mesa_tex_surfaces;
    while (m && (EGLSurface)m != surf) m = m->next;
    pthread_mutex_unlock(&mesa_tex_lock);
    return m;
}
static EGLSurface find_mesa_tex_by_pbuf(EGLSurface pbuf) {
    if (!pbuf) return NULL;
    EGLSurface found = NULL;
    pthread_mutex_lock(&mesa_tex_lock);
    for (struct mesa_tex_surface *m = mesa_tex_surfaces; m; m = m->next) {
        if (m->pbuf == pbuf) { found = (EGLSurface)m; break; }
    }
    pthread_mutex_unlock(&mesa_tex_lock);
    return found;
}
static void mesa_tex_query_win_size(struct sd_anw *win, int *w_out, int *h_out) {
    int w = 0, h = 0;
    if (win && win->query) {
        if (win->query(win, 0 /* NATIVE_WINDOW_WIDTH */, &w) != 0 || w <= 0)
            (void)win->query(win, 6 /* DEFAULT_WIDTH */, &w);
        if (win->query(win, 1 /* NATIVE_WINDOW_HEIGHT */, &h) != 0 || h <= 0)
            (void)win->query(win, 7 /* DEFAULT_HEIGHT */, &h);
    }
    if (w < 1 || w > 16384) w = 1;
    if (h < 1 || h > 16384) h = 1;
    *w_out = w;
    *h_out = h;
}
static void mesa_tex_resize_pbuf_locked(struct mesa_tex_surface *m, int want_w, int want_h, EGLContext rebind_ctx) {
    if (want_w < 1 || want_h < 1 || (want_w == m->pbuf_w && want_h == m->pbuf_h)) return;
    EGLSurface (*create_pb)(EGLDisplay, EGLConfig, const EGLint *) = entry("eglCreatePbufferSurface");
    EGLBoolean (*destroy_s)(EGLDisplay, EGLSurface) = entry("eglDestroySurface");
    EGLBoolean (*make_cur)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = entry("eglMakeCurrent");
    if (!create_pb || !destroy_s) return;
    EGLint pb_attrs[] = { 0x3057, want_w, 0x3056, want_h, 0x3038 };
    EGLSurface new_pb = create_pb(m->dpy, m->cfg, pb_attrs);
    if (!new_pb) return;
    EGLSurface old_pb = m->pbuf;
    if (rebind_ctx && make_cur) {
        (void)make_cur(m->dpy, new_pb, new_pb, rebind_ctx);
    }
    m->pbuf = new_pb;
    m->pbuf_w = want_w;
    m->pbuf_h = want_h;
    if (old_pb) destroy_s(m->dpy, old_pb);
}
static EGLImage mesa_create_dmabuf_image(EGLDisplay d, void *buffer) {
    static int (*cached_get_dmabuf)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) = NULL;
    static _Atomic int dmabuf_resolved = 0;
    if (!__atomic_load_n(&dmabuf_resolved, __ATOMIC_ACQUIRE)) {
        int (*fn)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) =
            dlsym(RTLD_DEFAULT, "sd_texture_buffer_dmabuf");
        if (fn) {
            cached_get_dmabuf = fn;
            __atomic_store_n(&dmabuf_resolved, 1, __ATOMIC_RELEASE);
        }
    }
    int (*get_dmabuf)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) = cached_get_dmabuf;
    EGLImage (*create_khr)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *) =
        entry("eglCreateImageKHR");
    int fd = -1;
    unsigned w = 0, h = 0, stride = 0, fourcc = 0;
    if (!get_dmabuf || !create_khr || !get_dmabuf(buffer, &fd, &w, &h, &stride, &fourcc) ||
        fd < 0 || !w || !h || !stride || !fourcc) {
        return NULL;
    }
    EGLint attrs[] = {
        0x3057 /* EGL_WIDTH */, (EGLint)w,
        0x3056 /* EGL_HEIGHT */, (EGLint)h,
        0x3271 /* EGL_LINUX_DRM_FOURCC_EXT */, (EGLint)fourcc,
        0x3272 /* EGL_DMA_BUF_PLANE0_FD_EXT */, fd,
        0x3273 /* EGL_DMA_BUF_PLANE0_OFFSET_EXT */, 0,
        0x3274 /* EGL_DMA_BUF_PLANE0_PITCH_EXT */, (EGLint)stride,
        0x3038 /* EGL_NONE */
    };
    return create_khr(d, NULL, 0x3270 /* EGL_LINUX_DMA_BUF_EXT */, NULL, attrs);
}
static EGLSurface mesa_tex_create(EGLDisplay dpy, EGLConfig cfg, void *window) {
    struct sd_anw *win = (struct sd_anw *)window;
    if (!win || win->common.magic != 0x5f776e64 /* '_wnd' */) return NULL;
    EGLBoolean (*get_attr)(EGLDisplay, EGLConfig, EGLint, EGLint *) = entry("eglGetConfigAttrib");
    EGLBoolean (*choose_cfg)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) = entry("eglChooseConfig");
    EGLSurface (*create_pb)(EGLDisplay, EGLConfig, const EGLint *) = entry("eglCreatePbufferSurface");
    if (!create_pb) return NULL;

    EGLConfig pb_cfg = cfg;
    EGLint stype = 0;
    if (get_attr && (!get_attr(dpy, cfg, 0x3033 /* EGL_SURFACE_TYPE */, &stype) || !(stype & 1))) {
        if (choose_cfg) {
            const EGLint fb_attrs[] = {
                0x3033, 1 /* EGL_PBUFFER_BIT */,
                0x3040, 4 /* EGL_OPENGL_ES2_BIT */,
                0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
                0x3038
            };
            EGLint ncfg = 0;
            EGLConfig alt = NULL;
            if (choose_cfg(dpy, fb_attrs, &alt, 1, &ncfg) && ncfg >= 1 && alt) {
                pb_cfg = alt;
            }
        }
    }

    int w = 1, h = 1;
    mesa_tex_query_win_size(win, &w, &h);
    EGLint pb_attrs[] = { 0x3057, w, 0x3056, h, 0x3038 };
    EGLSurface pb = create_pb(dpy, pb_cfg, pb_attrs);
    if (!pb) return NULL;

    struct mesa_tex_surface *m = calloc(1, sizeof(*m));
    if (!m) {
        EGLBoolean (*destroy_s)(EGLDisplay, EGLSurface) = entry("eglDestroySurface");
        if (destroy_s) destroy_s(dpy, pb);
        return NULL;
    }
    if (win->common.incRef) win->common.incRef(&win->common);
    int connected = 0;
    if (win->perform) {
        connected = (win->perform(win, 13 /* NATIVE_WINDOW_API_CONNECT */, 1 /* NATIVE_WINDOW_API_EGL */) == 0);
    }
    m->dpy = dpy;
    m->cfg = pb_cfg;
    m->pbuf = pb;
    m->win = win;
    m->pbuf_w = w;
    m->pbuf_h = h;
    m->api_connected = connected;
    pthread_mutex_init(&m->lock, NULL);

    pthread_mutex_lock(&mesa_tex_lock);
    m->next = mesa_tex_surfaces;
    mesa_tex_surfaces = m;
    pthread_mutex_unlock(&mesa_tex_lock);

    fprintf(stderr, "SDTEXTURE=producer_egl_surface|result=%p|window=%p|size=%dx%d|queue=mesa-dmabuf-pbuffer|connected=%d\n",
            (void *)m, window, w, h, connected);
    return (EGLSurface)m;
}
static EGLBoolean mesa_tex_swap(EGLDisplay d, struct mesa_tex_surface *m) {
    if (!m || !m->win || !m->win->dequeueBuffer || !m->win->queueBuffer) return 0;
    pthread_mutex_lock(&m->lock);

    void *buf = NULL;
    int fence = -1;
    int rc = m->win->dequeueBuffer(m->win, &buf, &fence);
    if (fence >= 0) {
        struct pollfd p = { .fd = fence, .events = POLLIN };
        int pr;
        do { pr = poll(&p, 1, 3000); } while (pr < 0 && errno == EINTR);
        close(fence);
    }
    if (rc != 0 || !buf) {
        pthread_mutex_unlock(&m->lock);
        return 0;
    }

    static int (*cached_get_dmabuf)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) = NULL;
    static _Atomic int dmabuf_resolved = 0;
    if (!__atomic_load_n(&dmabuf_resolved, __ATOMIC_ACQUIRE)) {
        int (*fn)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) =
            dlsym(RTLD_DEFAULT, "sd_texture_buffer_dmabuf");
        if (fn) {
            cached_get_dmabuf = fn;
            __atomic_store_n(&dmabuf_resolved, 1, __ATOMIC_RELEASE);
        }
    }
    int (*get_dmabuf)(void *, int *, unsigned *, unsigned *, unsigned *, unsigned *) = cached_get_dmabuf;
    int fd = -1;
    unsigned bw = 0, bh = 0, bstride = 0, bfourcc = 0;
    if (!get_dmabuf || !get_dmabuf(buf, &fd, &bw, &bh, &bstride, &bfourcc) ||
        fd < 0 || !bw || !bh || !bstride || !bfourcc) {
        if (m->win->cancelBuffer) m->win->cancelBuffer(m->win, buf, -1);
        pthread_mutex_unlock(&m->lock);
        return 0;
    }

    EGLImage img = NULL;
    for (int i = 0; i < SD_MESA_TEX_IMG_SLOTS; ++i) {
        if (m->imgs[i].image && m->imgs[i].buf == buf && m->imgs[i].fd == fd &&
            m->imgs[i].w == bw && m->imgs[i].h == bh &&
            m->imgs[i].stride == bstride && m->imgs[i].fourcc == bfourcc) {
            img = m->imgs[i].image;
            break;
        }
    }
    if (!img) {
        img = mesa_create_dmabuf_image(d, buf);
        if (!img) {
            if (m->win->cancelBuffer) m->win->cancelBuffer(m->win, buf, -1);
            pthread_mutex_unlock(&m->lock);
            return 0;
        }
        unsigned slot = m->img_cursor++ % SD_MESA_TEX_IMG_SLOTS;
        if (m->imgs[slot].image) {
            EGLBoolean (*destroy_img)(EGLDisplay, EGLImage) = entry("eglDestroyImageKHR");
            if (destroy_img) destroy_img(m->dpy, m->imgs[slot].image);
        }
        m->imgs[slot].buf = buf;
        m->imgs[slot].fd = fd;
        m->imgs[slot].w = bw;
        m->imgs[slot].h = bh;
        m->imgs[slot].stride = bstride;
        m->imgs[slot].fourcc = bfourcc;
        m->imgs[slot].image = img;
    }

    static void (*p_glGetIntegerv)(GLenum, GLint *);
    static void (*p_glGetBooleanv)(GLenum, GLboolean *);
    static void (*p_glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    static GLboolean (*p_glIsEnabled)(GLenum);
    static void (*p_glEnable)(GLenum);
    static void (*p_glDisable)(GLenum);
    static void (*p_glGenFramebuffers)(GLsizei, GLuint *);
    static void (*p_glGenTextures)(GLsizei, GLuint *);
    static void (*p_glBindTexture)(GLenum, GLuint);
    static void (*p_glBindFramebuffer)(GLenum, GLuint);
    static void (*p_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    static void (*p_glEGLImageTargetTexture2DOES)(GLenum, GLeglImageOES);
    static void (*p_glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    static void (*p_glFinish)(void);
    static EGLContext (*p_get_ctx)(void);
    static _Atomic int gl_resolved = 0;
    if (!__atomic_load_n(&gl_resolved, __ATOMIC_ACQUIRE)) {
        p_glGetIntegerv = entry("glGetIntegerv");
        p_glGetBooleanv = entry("glGetBooleanv");
        p_glColorMask = entry("glColorMask");
        p_glIsEnabled = entry("glIsEnabled");
        p_glEnable = entry("glEnable");
        p_glDisable = entry("glDisable");
        p_glGenFramebuffers = entry("glGenFramebuffers");
        p_glGenTextures = entry("glGenTextures");
        p_glBindTexture = entry("glBindTexture");
        p_glBindFramebuffer = entry("glBindFramebuffer");
        p_glFramebufferTexture2D = entry("glFramebufferTexture2D");
        p_glEGLImageTargetTexture2DOES = entry("glEGLImageTargetTexture2DOES");
        p_glBlitFramebuffer = entry("glBlitFramebuffer");
        p_glFinish = entry("glFinish");
        p_get_ctx = entry("eglGetCurrentContext");
        if (p_glGetIntegerv && p_glGenFramebuffers && p_glGenTextures &&
            p_glBindTexture && p_glBindFramebuffer && p_glFramebufferTexture2D &&
            p_glEGLImageTargetTexture2DOES && p_glBlitFramebuffer && p_glFinish && p_get_ctx) {
            __atomic_store_n(&gl_resolved, 1, __ATOMIC_RELEASE);
        }
    }
    EGLContext cur_ctx = p_get_ctx ? p_get_ctx() : NULL;

    if (!cur_ctx || !p_glGetIntegerv || !p_glGenFramebuffers || !p_glGenTextures ||
        !p_glBindTexture || !p_glBindFramebuffer || !p_glFramebufferTexture2D ||
        !p_glEGLImageTargetTexture2DOES || !p_glBlitFramebuffer || !p_glFinish) {
        if (m->win->cancelBuffer) m->win->cancelBuffer(m->win, buf, -1);
        pthread_mutex_unlock(&m->lock);
        return 0;
    }

    GLint prev_read_fbo = 0, prev_draw_fbo = 0, prev_tex = 0;
    GLboolean prev_scissor = p_glIsEnabled ? p_glIsEnabled(0x0C11) : 0;
    GLboolean prev_discard = p_glIsEnabled ? p_glIsEnabled(0x8C89 /* GL_RASTERIZER_DISCARD */) : 0;
    GLboolean prev_cmask[4] = {1, 1, 1, 1};
    if (p_glGetBooleanv) p_glGetBooleanv(0x0C23 /* GL_COLOR_WRITEMASK */, prev_cmask);
    p_glGetIntegerv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &prev_read_fbo);
    p_glGetIntegerv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &prev_draw_fbo);
    p_glGetIntegerv(0x8069 /* GL_TEXTURE_BINDING_2D */, &prev_tex);

    if (m->blit_ctx != cur_ctx || !m->blit_fbo || !m->blit_tex) {
        m->blit_fbo = 0;
        m->blit_tex = 0;
        p_glGenFramebuffers(1, &m->blit_fbo);
        p_glGenTextures(1, &m->blit_tex);
        m->blit_ctx = cur_ctx;
    }

    if (prev_scissor && p_glDisable) p_glDisable(0x0C11);
    if (prev_discard && p_glDisable) p_glDisable(0x8C89);
    if (p_glColorMask && (!prev_cmask[0] || !prev_cmask[1] || !prev_cmask[2] || !prev_cmask[3])) {
        p_glColorMask(1, 1, 1, 1);
    }
    p_glBindTexture(0x0DE1 /* GL_TEXTURE_2D */, m->blit_tex);
    p_glEGLImageTargetTexture2DOES(0x0DE1, img);
    p_glBindFramebuffer(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, m->blit_fbo);
    p_glFramebufferTexture2D(0x8CA9, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x0DE1, m->blit_tex, 0);
    p_glBindFramebuffer(0x8CA8 /* GL_READ_FRAMEBUFFER */, 0);

    GLenum filter = (m->pbuf_w == (int)bw && m->pbuf_h == (int)bh) ? 0x2600 /* GL_NEAREST */ : 0x2601 /* GL_LINEAR */;
    /* Flip Y so OpenGL bottom-left framebuffer maps to Android top-left GraphicBuffer memory. */
    p_glBlitFramebuffer(0, 0, m->pbuf_w, m->pbuf_h, 0, (GLint)bh, (GLint)bw, 0, 0x4000 /* GL_COLOR_BUFFER_BIT */, filter);

    p_glFramebufferTexture2D(0x8CA9, 0x8CE0, 0x0DE1, 0, 0);
    p_glBindFramebuffer(0x8CA8, (GLuint)prev_read_fbo);
    p_glBindFramebuffer(0x8CA9, (GLuint)prev_draw_fbo);
    p_glBindTexture(0x0DE1, (GLuint)prev_tex);
    if (p_glColorMask && (!prev_cmask[0] || !prev_cmask[1] || !prev_cmask[2] || !prev_cmask[3])) {
        p_glColorMask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    }
    if (prev_discard && p_glEnable) p_glEnable(0x8C89);
    if (prev_scissor && p_glEnable) p_glEnable(0x0C11);
    p_glFinish();

    int qrc = m->win->queueBuffer(m->win, buf, -1);
    if ((int)bw != m->pbuf_w || (int)bh != m->pbuf_h) {
        mesa_tex_resize_pbuf_locked(m, (int)bw, (int)bh, cur_ctx);
    }
    pthread_mutex_unlock(&m->lock);
    return qrc == 0 ? 1 : 0;
}
static void mesa_drain_before_surface_change(void);
static EGLBoolean mesa_tex_destroy(EGLDisplay d, EGLSurface surf) {
    struct mesa_tex_surface *m = NULL;
    pthread_mutex_lock(&mesa_tex_lock);
    struct mesa_tex_surface **at = &mesa_tex_surfaces;
    while (*at) {
        if ((EGLSurface)(*at) == surf) {
            m = *at;
            *at = m->next;
            break;
        }
        at = &(*at)->next;
    }
    pthread_mutex_unlock(&mesa_tex_lock);
    if (!m) return 0;

    pthread_mutex_lock(&m->lock);
    mesa_drain_before_surface_change();
    EGLBoolean (*destroy_img)(EGLDisplay, EGLImage) = entry("eglDestroyImageKHR");
    for (int i = 0; i < SD_MESA_TEX_IMG_SLOTS; ++i) {
        if (m->imgs[i].image && destroy_img) {
            destroy_img(d ? d : m->dpy, m->imgs[i].image);
            m->imgs[i].image = NULL;
        }
    }
    EGLBoolean (*destroy_s)(EGLDisplay, EGLSurface) = entry("eglDestroySurface");
    if (m->pbuf && destroy_s) destroy_s(d ? d : m->dpy, m->pbuf);
    m->pbuf = NULL;
    if (m->win) {
        if (m->api_connected && m->win->perform) {
            (void)m->win->perform(m->win, 14 /* NATIVE_WINDOW_API_DISCONNECT */, 1 /* NATIVE_WINDOW_API_EGL */);
        }
        if (m->win->common.decRef) m->win->common.decRef(&m->win->common);
        m->win = NULL;
    }
    pthread_mutex_unlock(&m->lock);
    pthread_mutex_destroy(&m->lock);
    free(m);
    return 1;
}
/* Mesa Wayland EGL configs only advertise EGL_WINDOW_BIT (no EGL_PBUFFER_BIT),
 * so eglCreatePbufferSurface fails with EGL_BAD_MATCH. Android HWUI's
 * EglManager unconditionally creates a 1x1 pbuffer and calls makeCurrent on it;
 * emulate pbuffer surfaces on Mesa Wayland via EGL_KHR_surfaceless_context. */
struct mesa_fake_pbuffer {
    EGLDisplay dpy;
    EGLConfig cfg;
    EGLint w;
    EGLint h;
    struct mesa_fake_pbuffer *next;
};
static struct mesa_fake_pbuffer *mesa_fake_pbuffers;
static pthread_mutex_t mesa_fake_pbuffer_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local EGLSurface g_sd_bound_read;

static struct mesa_fake_pbuffer *find_mesa_fake_pbuffer(EGLSurface surf) {
    if (!surf) return NULL;
    pthread_mutex_lock(&mesa_fake_pbuffer_lock);
    struct mesa_fake_pbuffer *fp = mesa_fake_pbuffers;
    while (fp && (EGLSurface)fp != surf) fp = fp->next;
    pthread_mutex_unlock(&mesa_fake_pbuffer_lock);
    return fp;
}
static int take_mesa_fake_pbuffer(EGLSurface surf) {
    if (!surf) return 0;
    struct mesa_fake_pbuffer *fp = NULL;
    pthread_mutex_lock(&mesa_fake_pbuffer_lock);
    struct mesa_fake_pbuffer **at = &mesa_fake_pbuffers;
    while (*at) {
        if ((EGLSurface)(*at) == surf) {
            fp = *at;
            *at = fp->next;
            break;
        }
        at = &(*at)->next;
    }
    pthread_mutex_unlock(&mesa_fake_pbuffer_lock);
    if (!fp) return 0;
    free(fp);
    return 1;
}
struct texture_surface_node { EGLSurface surface; struct texture_surface_node *next; };
static struct texture_surface_node *texture_surfaces;
static pthread_mutex_t texture_surfaces_lock = PTHREAD_MUTEX_INITIALIZER;
static void remember_texture_surface(EGLSurface surface) {
    if (!surface) return;
    pthread_mutex_lock(&texture_surfaces_lock);
    for (struct texture_surface_node *n = texture_surfaces; n; n = n->next) {
        if (n->surface == surface) { pthread_mutex_unlock(&texture_surfaces_lock); return; }
    }
    struct texture_surface_node *n = malloc(sizeof(*n));
    if (n) { n->surface = surface; n->next = texture_surfaces; texture_surfaces = n; }
    pthread_mutex_unlock(&texture_surfaces_lock);
}
static int is_texture_surface(EGLSurface surface) {
    if (!surface) return 0;
    int found = 0;
    pthread_mutex_lock(&texture_surfaces_lock);
    for (struct texture_surface_node *n = texture_surfaces; n; n = n->next) {
        if (n->surface == surface) { found = 1; break; }
    }
    pthread_mutex_unlock(&texture_surfaces_lock);
    return found;
}
static int take_texture_surface(EGLSurface surface) {
    if (!surface) return 0;
    int found = 0;
    pthread_mutex_lock(&texture_surfaces_lock);
    struct texture_surface_node **at = &texture_surfaces;
    while (*at) {
        if ((*at)->surface == surface) {
            struct texture_surface_node *old = *at;
            *at = old->next;
            free(old);
            found = 1;
            break;
        }
        at = &(*at)->next;
    }
    pthread_mutex_unlock(&texture_surfaces_lock);
    return found;
}
/* AOSP libGLESv2 routes GLES calls made without a current EGL context to
 * gHooksNoContext stubs. Under libhybris, libGLESv2.so.2 forwards directly to
 * vendor drivers (e.g. Adreno libGLESv2_adreno.so) whose TLS dispatch table is
 * NULL on threads without a bound context, causing SIGSEGV. Maintain a TLS
 * shadow updated by eglMakeCurrent/eglReleaseThread for single-instruction
 * (<1 ns) checks on RenderThread/GLThread, falling back to host
 * eglGetCurrentContext() when context state was not established via bionic_egl*. */
static inline int gl_has_current_context(void){
    if(__builtin_expect(g_sd_bound_ctx!=NULL,1))return 1;
    if(__builtin_expect(g_sd_ctx_tracked!=0,0))return 0;
    EGLContext (*get_ctx)(void)=__atomic_load_n(&cached_egl_get_current_context,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!get_ctx,0)){
        pthread_once(&once,initialize);
        get_ctx=__atomic_load_n(&cached_egl_get_current_context,__ATOMIC_ACQUIRE);
        if(!get_ctx)return 0;
    }
    return get_ctx()!=NULL;
}
static void gl_log_no_context(const char *name){
    unsigned count=__atomic_fetch_add(&gl_no_context_logs,1,__ATOMIC_RELAXED);
    if(count<8){
        fprintf(stderr,"SDGLES=no_current_context|func=%s|suppressed=true|count=%u\n",name,count+1);
    }
}
static EGLBoolean unsupported(EGLint error){egl_error=error;return 0;}
#define CACHED_ENTRY(type, var, sym) \
    static void *var##_cached; \
    void *var##_raw = __atomic_load_n(&var##_cached, __ATOMIC_ACQUIRE); \
    if (__builtin_expect(!var##_raw, 0)) { \
        var##_raw = entry(sym); \
        if (var##_raw) __atomic_store_n(&var##_cached, var##_raw, __ATOMIC_RELEASE); \
    } \
    __typeof__((type)0) var = (type)var##_raw
/* For optional EGL 1.5 / extension entry points that may legitimately be NULL
 * on the host driver, cache the negative probe too so fallback calls avoid
 * repeated dlsym/eglGetProcAddress lookups. */
#define CACHED_ENTRY_OPT(type, var, sym) \
    static void *var##_cached; \
    static int var##_probed; \
    void *var##_raw = __atomic_load_n(&var##_cached, __ATOMIC_ACQUIRE); \
    if (__builtin_expect(!var##_raw && !__atomic_load_n(&var##_probed, __ATOMIC_ACQUIRE), 0)) { \
        var##_raw = entry(sym); \
        if (var##_raw) __atomic_store_n(&var##_cached, var##_raw, __ATOMIC_RELEASE); \
        __atomic_store_n(&var##_probed, 1, __ATOMIC_RELEASE); \
    } \
    __typeof__((type)0) var = (type)var##_raw
/* For lazily-loaded process symbols (e.g. sd_texture_*), cache only non-NULL
 * resolutions so late dlopen(RTLD_GLOBAL) still takes effect. */
#define CACHED_DLSYM(type, var, sym) \
    static void *var##_cached; \
    void *var##_raw = __atomic_load_n(&var##_cached, __ATOMIC_ACQUIRE); \
    if (__builtin_expect(!var##_raw, 0)) { \
        var##_raw = dlsym(RTLD_DEFAULT, sym); \
        if (var##_raw) __atomic_store_n(&var##_cached, var##_raw, __ATOMIC_RELEASE); \
    } \
    __typeof__((type)0) var = (type)var##_raw
EGLint bionic_eglGetError(void){
    static int (*native_error_cached)(void);
    static int native_error_checked;
    int (*native_error)(void) = __atomic_load_n(&native_error_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!native_error && !__atomic_load_n(&native_error_checked, __ATOMIC_ACQUIRE), 0)) {
        native_error = dlsym(RTLD_DEFAULT, "sd_texture_egl_take_error");
        if (native_error) __atomic_store_n(&native_error_cached, native_error, __ATOMIC_RELEASE);
        __atomic_store_n(&native_error_checked, 1, __ATOMIC_RELEASE);
    }
    if(native_error){int error=native_error();if(error)return error;}
    if(egl_error){EGLint result=egl_error;egl_error=0;return result;}
    CACHED_ENTRY(EGLint(*)(void), fn, "eglGetError");
    return fn?fn():0x3001;
}
GLenum bionic_glGetError(void){
    if(gl_error){GLenum result=gl_error;gl_error=0;return result;}
    if(__builtin_expect(!gl_has_current_context(),0)){
        gl_log_no_context("glGetError");
        return 0;
    }
    typedef GLenum (*fn_t)(void);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)entry("glGetError");
        if(!fn)return 0x0502;
        __atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    return fn();
}

/* Host EGL and Android's raster Surface store have different native-window and
 * AHardwareBuffer representations. Expose the actual offscreen API, and exclude
 * native-buffer extensions instead of advertising an unusable producer. */
struct extension_string {char *text;struct extension_string *next;};
static pthread_mutex_t strings_lock=PTHREAD_MUTEX_INITIALIZER;
static struct extension_string *strings;
const char *bionic_eglQueryString(EGLDisplay display,EGLint name){
    CACHED_ENTRY(const char *(*)(EGLDisplay,EGLint),fn,"eglQueryString");if(!fn){unsupported(0x3001);return NULL;}
    const char *original=fn(display,name);
    if(!original)return NULL;
    if(name==0x3053&&!has_hybris_egl()&&!strncmp(original,"Mesa",4))return "Android";
    if(name!=0x3055)return original;
    CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");
    int has_native_buf = 0, has_client_buf = 0;
    size_t extra = (!has_hybris_egl() && native_image) ? 96 : 0;
    char *filtered=malloc(strlen(original)+extra+1);if(!filtered){unsupported(0x3003);return NULL;}
    size_t used=0;const char *at=original;
    while(*at){while(*at==' ')at++;const char *end=strchr(at,' ');size_t size=end?(size_t)(end-at):strlen(at);
        int is_nb=(size==strlen("EGL_ANDROID_image_native_buffer")&&!memcmp(at,"EGL_ANDROID_image_native_buffer",size));
        int is_cb=(size==strlen("EGL_ANDROID_get_native_client_buffer")&&!memcmp(at,"EGL_ANDROID_get_native_client_buffer",size));
        int is_frame_timestamps=(size==strlen("EGL_ANDROID_get_frame_timestamps")&&
                                !memcmp(at,"EGL_ANDROID_get_frame_timestamps",size));
        int hidden=is_frame_timestamps||((is_nb||is_cb)&&!native_image);
        if(size&&!hidden){if(is_nb)has_native_buf=1;if(is_cb)has_client_buf=1;if(used)filtered[used++]=' ';memcpy(filtered+used,at,size);used+=size;}at+=size;
    }
    if(!has_hybris_egl()&&native_image){
        if(!has_native_buf){if(used)filtered[used++]=' ';memcpy(filtered+used,"EGL_ANDROID_image_native_buffer",31);used+=31;}
        if(!has_client_buf){if(used)filtered[used++]=' ';memcpy(filtered+used,"EGL_ANDROID_get_native_client_buffer",36);used+=36;}
    }
    filtered[used]=0;
    if(!strcmp(filtered,original)){free(filtered);return original;}
    pthread_mutex_lock(&strings_lock);for(struct extension_string *s=strings;s;s=s->next)if(!strcmp(s->text,filtered)){free(filtered);pthread_mutex_unlock(&strings_lock);return s->text;}
    struct extension_string *saved=malloc(sizeof(*saved));if(!saved){free(filtered);pthread_mutex_unlock(&strings_lock);unsupported(0x3003);return NULL;}
    saved->text=filtered;saved->next=strings;strings=saved;pthread_mutex_unlock(&strings_lock);return filtered;
}
const char *bionic_eglQueryStringImplementationANDROID(EGLDisplay display,EGLint name){return bionic_eglQueryString(display,name);}

/* Vendor timestamp queries can wait indefinitely for SurfaceFlinger. Even
 * callers that ignore the extension list must see timestamps disabled. */
static EGLBoolean timestamp_supported(EGLDisplay display, EGLSurface surface) {
    if (!display) return unsupported(0x3008 /* EGL_BAD_DISPLAY */);
    if (!surface) return unsupported(0x300d /* EGL_BAD_SURFACE */);
    return 0;
}

EGLBoolean bionic_eglGetCompositorTimingSupportedANDROID(
        EGLDisplay display, EGLSurface surface, EGLint name) {
    (void)name;
    return timestamp_supported(display, surface);
}

EGLBoolean bionic_eglGetFrameTimestampSupportedANDROID(
        EGLDisplay display, EGLSurface surface, EGLint timestamp) {
    (void)timestamp;
    return timestamp_supported(display, surface);
}

EGLBoolean bionic_eglGetNextFrameIdANDROID(
        EGLDisplay display, EGLSurface surface, uint64_t *frame_id) {
    (void)display;
    (void)surface;
    if (frame_id) *frame_id = 0;
    return unsupported(0x300d /* EGL_BAD_SURFACE */);
}

static EGLBoolean unavailable_timestamps(EGLint count, int64_t *values) {
    if (values) {
        for (EGLint i = 0; i < count; ++i) values[i] = -1; /* EGL_TIMESTAMP_INVALID_ANDROID */
    }
    return unsupported(0x300d /* EGL_BAD_SURFACE */);
}

EGLBoolean bionic_eglGetCompositorTimingANDROID(
        EGLDisplay display, EGLSurface surface, EGLint count, const EGLint *names, int64_t *values) {
    (void)display;
    (void)surface;
    (void)names;
    return unavailable_timestamps(count, values);
}

EGLBoolean bionic_eglGetFrameTimestampsANDROID(
        EGLDisplay display, EGLSurface surface, uint64_t frame_id, EGLint count,
        const EGLint *timestamps, int64_t *values) {
    (void)display;
    (void)surface;
    (void)frame_id;
    (void)timestamps;
    return unavailable_timestamps(count, values);
}

EGLBoolean bionic_eglGetConfigAttrib(EGLDisplay d,EGLConfig c,EGLint attr,EGLint *value){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLConfig,EGLint,EGLint*),fn,"eglGetConfigAttrib");return fn?fn(d,c,attr,value):unsupported(0x3001);}
EGLBoolean bionic_eglGetConfigs(EGLDisplay d,EGLConfig *configs,EGLint size,EGLint *count){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLConfig*,EGLint,EGLint*),fn,"eglGetConfigs");return fn?fn(d,configs,size,count):unsupported(0x3001);}
EGLBoolean bionic_eglChooseConfig(EGLDisplay d,const EGLint *attrs,EGLConfig *configs,EGLint size,EGLint *count){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,const EGLint*,EGLConfig*,EGLint,EGLint*),fn,"eglChooseConfig");
    if(!fn)return unsupported(0x3001);
    EGLBoolean res=fn(d,attrs,configs,size,count);
    if(res&&count&&*count==0&&!has_hybris_egl()&&attrs){
        EGLint patched[129];
        int i=0,modified=0;
        while(i<126&&attrs[i]!=0x3038 /* EGL_NONE */){
            EGLint k=attrs[i],v=attrs[i+1];
            if(k==0x3033 /* EGL_SURFACE_TYPE */&&(v&1 /* EGL_PBUFFER_BIT */)){
                v&=~1;
                if(!v)v=4 /* EGL_WINDOW_BIT */;
                modified=1;
            }
            patched[i]=k;patched[i+1]=v;i+=2;
        }
        if(modified&&attrs[i]==0x3038){
            patched[i]=0x3038;
            res=fn(d,patched,configs,size,count);
        }
    }
    return res;
}
EGLSurface bionic_eglCreatePbufferSurface(EGLDisplay d,EGLConfig c,const EGLint *attrs){
    CACHED_ENTRY(EGLSurface(*)(EGLDisplay,EGLConfig,const EGLint*),fn,"eglCreatePbufferSurface");
    if(!fn){unsupported(0x3001);return NULL;}
    EGLSurface pb=fn(d,c,attrs);
    if(pb||has_hybris_egl())return pb;
    /* Clear host EGL_BAD_MATCH before falling back to surfaceless emulation. */
    CACHED_ENTRY(EGLint(*)(void),get_err,"eglGetError");
    if(get_err)(void)get_err();
    EGLint w=1,h=1;
    if(attrs){
        for(int i=0;i<126&&attrs[i]!=0x3038;i+=2){
            if(attrs[i]==0x3057 /* EGL_WIDTH */&&attrs[i+1]>0)w=attrs[i+1];
            else if(attrs[i]==0x3056 /* EGL_HEIGHT */&&attrs[i+1]>0)h=attrs[i+1];
        }
    }
    struct mesa_fake_pbuffer *fp=calloc(1,sizeof(*fp));
    if(!fp){unsupported(0x3003);return NULL;}
    fp->dpy=d;fp->cfg=c;fp->w=w;fp->h=h;
    pthread_mutex_lock(&mesa_fake_pbuffer_lock);
    fp->next=mesa_fake_pbuffers;
    mesa_fake_pbuffers=fp;
    pthread_mutex_unlock(&mesa_fake_pbuffer_lock);
    fprintf(stderr,"SDEGL=mesa_surfaceless_pbuffer|surface=%p|size=%dx%d\n",(void*)fp,w,h);
    return (EGLSurface)fp;
}
struct display_state {EGLDisplay display;int refs;EGLint major;EGLint minor;struct display_state *next;};
static pthread_mutex_t displays_lock=PTHREAD_MUTEX_INITIALIZER;
static struct display_state *displays;
static EGLDisplay hwui_egl_display;
static int has_active_hwui_surfaces(void);
/* Android's libEGL reference-counts eglInitialize/eglTerminate per display so
 * an SDK/player probing EGL_DEFAULT_DISPLAY and calling eglTerminate() never
 * tears down HWUI RenderThread's live EGLDisplay (which Mesa's un-refcounted
 * eglTerminate() otherwise destroys, causing RenderThread EGL_NOT_INITIALIZED
 * SIGABRT on the next frame). */
EGLBoolean bionic_eglInitialize(EGLDisplay d,EGLint *major,EGLint *minor){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLint*,EGLint*),fn,"eglInitialize");
    if(!fn)return unsupported(0x3001);
    pthread_mutex_lock(&displays_lock);
    for(struct display_state *s=displays;s;s=s->next){
        if(s->display==d&&s->refs>0){
            s->refs++;
            EGLint maj=s->major,min=s->minor;
            pthread_mutex_unlock(&displays_lock);
            if(major)*major=maj;
            if(minor)*minor=min;
            return 1;
        }
    }
    pthread_mutex_unlock(&displays_lock);
    EGLint maj=0,min=0;
    wm_wrlock();
    EGLBoolean result=fn(d,&maj,&min);
    wm_wrunlock();
    if(result){
        pthread_mutex_lock(&displays_lock);
        struct display_state *found=displays;
        while(found&&found->display!=d)found=found->next;
        if(!found){
            found=calloc(1,sizeof(*found));
            if(found){found->display=d;found->next=displays;displays=found;}
        }
        if(found){
            found->refs++;
            found->major=maj;
            found->minor=min;
        }
        pthread_mutex_unlock(&displays_lock);
        if(major)*major=maj;
        if(minor)*minor=min;
    }
    return result;
}
EGLBoolean bionic_eglTerminate(EGLDisplay d){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay),fn,"eglTerminate");
    if(!fn)return unsupported(0x3001);
    pthread_mutex_lock(&displays_lock);
    struct display_state *found=displays;
    while(found&&found->display!=d)found=found->next;
    if(found&&found->refs>1){
        found->refs--;
        pthread_mutex_unlock(&displays_lock);
        return 1;
    }
    pthread_mutex_unlock(&displays_lock);
    EGLDisplay shared_hwui=__atomic_load_n(&hwui_egl_display,__ATOMIC_ACQUIRE);
    if(has_active_hwui_surfaces()||(shared_hwui&&d==shared_hwui)){
        static int guarded_logged=0;
        if(__atomic_exchange_n(&guarded_logged,1,__ATOMIC_ACQ_REL)==0){
            fprintf(stderr,"SDEGL=terminate_guarded|reason=hwui_display|dpy=%p\n",d);
        }
        return 1;
    }
    wm_wrlock();
    EGLBoolean result=fn(d);
    wm_wrunlock();
    if(result){
        pthread_mutex_lock(&displays_lock);
        for(struct display_state *s=displays;s;s=s->next){
            if(s->display==d){s->refs=0;break;}
        }
        pthread_mutex_unlock(&displays_lock);
        g_sd_bound_ctx=NULL;
        g_sd_bound_draw=NULL;
        g_sd_bound_read=NULL;
        g_sd_ctx_tracked=0;
        g_sd_rot_fbo=0;
    }
    return result;
}
/* Mesa Zink submits Wayland presents asynchronously on its zfq0 flush queue.
 * Draining GL before unbinding/destroying a Wayland EGLSurface ensures zfq0
 * never races against wl_surface/wl_egl_window teardown in the graveyard. */
static inline void mesa_drain_before_surface_change(void){
    if(has_hybris_egl()||!gl_has_current_context())return;
    CACHED_ENTRY(void(*)(void),p_glFinish,"glFinish");
    if(p_glFinish)p_glFinish();
}
EGLBoolean bionic_eglMakeCurrent(EGLDisplay d,EGLSurface draw,EGLSurface read,EGLContext ctx){
    if(__builtin_expect(__atomic_load_n(&g_cover_req_active,__ATOMIC_RELAXED)!=0,0)&&
       g_sd_bound_ctx!=NULL&&g_sd_bound_draw!=NULL&&(g_sd_bound_draw!=draw||g_sd_bound_ctx!=ctx)){
        egl_capture_cover_if_needed(d,g_sd_bound_draw,1);
    }
    if(!has_hybris_egl()&&g_sd_bound_ctx!=NULL&&g_sd_bound_draw!=NULL&&g_sd_bound_draw!=draw){
        mesa_drain_before_surface_change();
    }
    struct mesa_fake_pbuffer *fpd = find_mesa_fake_pbuffer(draw);
    struct mesa_fake_pbuffer *fpr = (read == draw) ? fpd : find_mesa_fake_pbuffer(read);
    if (fpd || fpr) {
        EGLSurface real_draw = fpd ? NULL : draw;
        EGLSurface real_read = fpr ? NULL : read;
        CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,EGLSurface,EGLContext),fn,"eglMakeCurrent");
        if(!fn)return unsupported(0x3001);
        wm_rdlock();
        EGLBoolean result=fn(d,real_draw,real_read,ctx);
        wm_rdunlock();
        if(result){
            g_sd_bound_ctx=ctx;
            g_sd_bound_draw=ctx?draw:NULL;
            g_sd_bound_read=ctx?read:NULL;
            g_sd_ctx_tracked=1;
            g_sd_rot_fbo=0;
        }
        return result;
    }
    struct mesa_tex_surface *md = find_mesa_tex(draw);
    struct mesa_tex_surface *mr = (read == draw) ? md : find_mesa_tex(read);
    if (md || mr) {
        EGLSurface real_draw = draw, real_read = read;
        if (md) {
            pthread_mutex_lock(&md->lock);
            if (ctx) {
                int w = 0, h = 0;
                mesa_tex_query_win_size(md->win, &w, &h);
                mesa_tex_resize_pbuf_locked(md, w, h, NULL);
            }
            real_draw = md->pbuf;
            pthread_mutex_unlock(&md->lock);
        }
        if (mr == md && md) {
            real_read = real_draw;
        } else if (mr) {
            pthread_mutex_lock(&mr->lock);
            if (ctx) {
                int w = 0, h = 0;
                mesa_tex_query_win_size(mr->win, &w, &h);
                mesa_tex_resize_pbuf_locked(mr, w, h, NULL);
            }
            real_read = mr->pbuf;
            pthread_mutex_unlock(&mr->lock);
        }
        CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,EGLSurface,EGLContext),fn,"eglMakeCurrent");
        if(!fn)return unsupported(0x3001);
        EGLBoolean result=fn(d,real_draw,real_read,ctx);
        if(result){g_sd_bound_ctx=ctx;g_sd_bound_draw=ctx?draw:NULL;g_sd_ctx_tracked=1;g_sd_rot_fbo=0;}
        return result;
    }
    if(is_texture_surface(draw)||is_texture_surface(read)){
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface,EGLSurface,EGLContext)=vendor_egl_entry("eglMakeCurrent");
        if(vfn){
            EGLBoolean result=vfn(d,draw,read,ctx);
            if(result){g_sd_bound_ctx=ctx;g_sd_bound_draw=ctx?draw:NULL;g_sd_ctx_tracked=1;g_sd_rot_fbo=0;}
            return result;
        }
    }
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,EGLSurface,EGLContext),fn,"eglMakeCurrent");
    if(!fn)return unsupported(0x3001);
    wm_rdlock();
    EGLBoolean result=fn(d,draw,read,ctx);
    wm_rdunlock();
    if(result){
        g_sd_bound_ctx=ctx;
        g_sd_bound_draw=ctx?draw:NULL;
        g_sd_bound_read=ctx?read:NULL;
        g_sd_ctx_tracked=1;
        if(ctx&&draw)rot_sync_current_surface(draw,ctx);
        else g_sd_rot_fbo=0;
    }
    return result;
}
EGLSurface bionic_eglGetCurrentSurface(EGLint readdraw){
    CACHED_ENTRY(EGLSurface(*)(EGLint),fn,"eglGetCurrentSurface");
    if(!fn){unsupported(0x3001);return NULL;}
    EGLSurface cur=fn(readdraw);
    if(!cur&&!has_hybris_egl()&&g_sd_bound_ctx){
        if(readdraw==0x3059 /* EGL_DRAW */&&find_mesa_fake_pbuffer(g_sd_bound_draw))return g_sd_bound_draw;
        if(readdraw==0x305a /* EGL_READ */&&find_mesa_fake_pbuffer(g_sd_bound_read))return g_sd_bound_read;
    }
    if(!cur||has_hybris_egl())return cur;
    EGLSurface wrapped=find_mesa_tex_by_pbuf(cur);
    return wrapped?wrapped:cur;
}
EGLBoolean bionic_eglDestroyContext(EGLDisplay d,EGLContext ctx){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLContext),fn,"eglDestroyContext");
    if(!fn)return unsupported(0x3001);
    if(!has_hybris_egl()&&g_sd_bound_ctx==ctx){
        mesa_drain_before_surface_change();
    }
    wm_wrlock();
    EGLBoolean result=fn(d,ctx);
    wm_wrunlock();
    /* Per EGL spec, destroying a currently-bound context defers deletion until
     * eglMakeCurrent(NO_CONTEXT); keep g_sd_bound_ctx intact so follow-up GL
     * cleanup calls (glDeleteTextures, etc.) are not dropped (P1-11). */
    return result;
}
EGLBoolean bionic_eglReleaseThread(void){
    CACHED_ENTRY(EGLBoolean(*)(void),fn,"eglReleaseThread");
    if(!fn)return unsupported(0x3001);
    if(!has_hybris_egl()&&g_sd_bound_ctx!=NULL){
        mesa_drain_before_surface_change();
    }
    EGLBoolean result=fn();
    if(result){g_sd_bound_ctx=NULL;g_sd_bound_draw=NULL;g_sd_bound_read=NULL;g_sd_ctx_tracked=1;g_sd_rot_fbo=0;}
    return result;
}
/* Android's EGLImpl asks for display initialization references. Expose the
 * actual per-display reference count maintained by bionic_eglInitialize/Terminate. */
int bionic__ZN7android18egl_get_init_countEPv(void *d){int result=0;pthread_mutex_lock(&displays_lock);for(struct display_state *s=displays;s;s=s->next)if(s->display==d){result=s->refs;break;}pthread_mutex_unlock(&displays_lock);return result;}
/* This Android-only hint selects Android's disk shader cache. Host drivers
 * manage their own caches; never pass Android cache files into libhybris. */
void bionic__ZN7android22egl_set_cache_filenameEPKc(const char *filename){(void)filename;fprintf(stderr,"SAILDROID_EGL_CACHE=host-managed|android-cache-file=unused\n");}
/* AOSP Surface's timestamp paths ask ComposerService for SurfaceFlinger. The
 * runtime has no such service, so keep both libgui entry points local and
 * non-blocking even when a guest bypasses the EGL wrappers above. */
void sd_gui_surface_query_supported_timestamps(const void *self)
    __asm__("bionic__ZNK7android7Surface30querySupportedTimestampsLockedEv");
void sd_gui_surface_query_supported_timestamps(const void *self) {
    (void)self;
}
int sd_gui_surface_enable_frame_timestamps(void *self, int enable)
    __asm__("bionic__ZN7android7Surface21enableFrameTimestampsEb");
int sd_gui_surface_enable_frame_timestamps(void *self, int enable) {
    (void)self;
    return enable ? -38 /* -ENOSYS / android::INVALID_OPERATION */ : 0;
}
EGLDisplay bionic_eglGetDisplay(void *native) {
    CACHED_ENTRY(EGLDisplay(*)(void*),fn,"eglGetDisplay");
    if(!fn){unsupported(0x3001);return NULL;}
    int is_hwui_default=0;
    if(!native){
        if(hwui_display){native=hwui_display();if(native)is_hwui_default=1;}
        /* Service processes may use offscreen EGL before their first Activity
         * installs the HWUI callbacks. installHeadless() temporarily flips
         * SAILDROID_HWUI to "0" while recording headless_had_hwui=1 in
         * libsdwindow.so, so check sd_window_gpu_available() as well: libhybris
         * binds its single vendor EGLDisplay mapping to the FIRST wl_display it
         * receives, and a mismatch on later promotion aborts in libwayland. */
        if(!native){
            static void *cached_early_native = NULL;
            void *cached = __atomic_load_n(&cached_early_native, __ATOMIC_ACQUIRE);
            if(cached){
                native = cached;
                is_hwui_default = 1;
            }else{
                const char *hwui_env=getenv("SAILDROID_HWUI");
                int hwui_active=(hwui_env&&!strcmp(hwui_env,"1"));
                const char *root=getenv("ANDROID_ROOT");char path[PATH_MAX];
                void *library=NULL;
                if(!hwui_active&&root&&snprintf(path,sizeof(path),"%s/lib/libsdwindow.so",root)<(int)sizeof(path)){
                    library=dlopen(path,RTLD_NOW|RTLD_LOCAL|RTLD_NOLOAD);
                    int (*avail)(void)=library?dlsym(library,"sd_window_gpu_available"):NULL;
                    if(avail&&avail())hwui_active=1;
                    else if(library){dlclose(library);library=NULL;}
                }
                if(hwui_active){
                    if(!library){
                        if(!root||snprintf(path,sizeof(path),"%s/lib/libsdwindow.so",root)>=(int)sizeof(path)){unsupported(0x3001);return NULL;}
                        library=dlopen(path,RTLD_NOW|RTLD_LOCAL);
                    }
                    void *(*reserve)(void)=library?dlsym(library,"sd_window_gpu_display"):NULL;
                    if(!reserve||!(native=reserve())){unsupported(0x3001);return NULL;}
                    __atomic_store_n(&cached_early_native, native, __ATOMIC_RELEASE);
                    is_hwui_default=1;
                    static _Atomic int early_logged = 0;
                    if(__atomic_exchange_n(&early_logged, 1, __ATOMIC_ACQ_REL) == 0){
                        fprintf(stderr,"SDHWUI=early_egl_display|native=%p|toplevel=false\n",native);
                    }
                }
            }
        }
    }
    wm_wrlock();EGLDisplay result=fn(native);wm_wrunlock();
    if(result&&is_hwui_default){
        __atomic_store_n(&hwui_egl_display,result,__ATOMIC_RELEASE);
    }
    return result;
}
/* Successful submissions to each actual HWUI/Wayland queue. These are
 * submission counters, not display presentation timestamps. */
struct queue_frames {int id;uint64_t frames;struct queue_frames *next;};
struct surface_queue {
    EGLSurface surface;
    void *native_window;
    int id;
    uint64_t gen;
    uint64_t swaps_since_reset;
    int interval_zeroed;
    int egl_alpha_size;
    int force_opaque;
    int rot_mode;
    int rot_lw, rot_lh;
    EGLContext rot_ctx;
    GLuint rot_fbo;
    GLuint rot_tex;
    GLuint rot_rbo;
    GLuint rot_prog;
    GLuint rot_vbo;
    GLuint rot_vao;
    GLint rot_tex_loc;
    GLint rot_force_alpha_loc;
    int rot_blit_logged;
    int is_app_window;
    int has_nonblack_snap;
    int64_t last_cover_snap_ns;
    EGLContext cap_ctx;
    GLuint cap_fbo;
    GLuint cap_rbo;
    int cap_w, cap_h;
    struct surface_queue *next;
};
static pthread_mutex_t frames_lock=PTHREAD_MUTEX_INITIALIZER;
static struct queue_frames *queue_frames;
static struct surface_queue *surface_queues;
static int unzeroed_surface_count;
static int has_active_hwui_surfaces(void){pthread_mutex_lock(&frames_lock);int active=(surface_queues!=NULL);pthread_mutex_unlock(&frames_lock);return active;}
static struct queue_frames *queue_frame(int id){for(struct queue_frames *q=queue_frames;q;q=q->next)if(q->id==id)return q;struct queue_frames *q=calloc(1,sizeof(*q));if(q){q->id=id;q->next=queue_frames;queue_frames=q;}return q;}
static int rot_query_opaque(int id);
static int rot_query_is_app_window(int id);
static int remember_queue(EGLSurface surface, void *native_window, int id, uint64_t gen, int alpha_size) {
    int opaque = (alpha_size == 0) || rot_query_opaque(id);
    int app_win = rot_query_is_app_window(id);
    pthread_mutex_lock(&frames_lock);
    struct surface_queue *queue = calloc(1, sizeof(*queue));
    if (queue) {
        queue->surface = surface;
        queue->native_window = native_window;
        queue->id = id;
        queue->gen = gen;
        queue->egl_alpha_size = alpha_size;
        queue->force_opaque = opaque;
        queue->is_app_window = app_win;
        queue->rot_tex_loc = -1;
        queue->rot_force_alpha_loc = -1;
        queue->next = surface_queues;
        surface_queues = queue;
        __atomic_fetch_add(&unzeroed_surface_count, 1, __ATOMIC_RELEASE);
        if (!app_win) __atomic_fetch_add(&g_egl_subsurface_count, 1, __ATOMIC_RELEASE);
        queue_frame(id);
    }
    pthread_mutex_unlock(&frames_lock);
    return queue != NULL;
}
/* ------------------------------------------------------------------------
 * Zero-CPU-copy GPU FBO rotation for landscape Android windows on portrait
 * Wayland panels (Sailfish OS Lipstick Qt 5.6.3 does not rotate GL textures
 * via wl_surface_set_buffer_transform). Zero overhead in portrait (rot==0).
 * --------------------------------------------------------------------- */
static int rot_query_geometry(int id, int *lw, int *lh, int *pw, int *ph, int *rot) {
    static int (*qfn_cached)(int, int *, int *, int *, int *, int *);
    int (*qfn)(int, int *, int *, int *, int *, int *) = __atomic_load_n(&qfn_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!qfn, 0)) {
        qfn = sdwindow_symbol("sd_window_gpu_logical_geometry");
        if (qfn) __atomic_store_n(&qfn_cached, qfn, __ATOMIC_RELEASE);
    }
    return qfn ? qfn(id, lw, lh, pw, ph, rot) : -1;
}
static int rot_query_opaque(int id) {
    static int (*ofn_cached)(int);
    int (*ofn)(int) = __atomic_load_n(&ofn_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!ofn, 0)) {
        ofn = sdwindow_symbol("sd_window_gpu_is_opaque");
        if (ofn) __atomic_store_n(&ofn_cached, ofn, __ATOMIC_RELEASE);
    }
    return ofn ? ofn(id) : 0;
}
static int rot_query_is_app_window(int id) {
    static int (*afn_cached)(int);
    int (*afn)(int) = __atomic_load_n(&afn_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!afn, 0)) {
        afn = sdwindow_symbol("sd_window_gpu_is_app_window");
        if (afn) __atomic_store_n(&afn_cached, afn, __ATOMIC_RELEASE);
    }
    return afn ? afn(id) : 0;
}
static int sd_rot_fbo_is_bound(GLenum target) {
    if (!g_sd_rot_fbo) return 0;
    CACHED_ENTRY(void (*)(GLenum, GLint *), p_glGetIntegerv, "glGetIntegerv");
    if (!p_glGetIntegerv) return 0;
    GLint cur = 0;
    GLenum pname = (target == 0x8CA8 /* GL_READ_FRAMEBUFFER */) ? 0x8CAA : 0x8CA6;
    p_glGetIntegerv(pname, &cur);
    return (GLuint)cur == g_sd_rot_fbo;
}
static GLenum sd_rot_translate_attachment(GLenum a) {
    if (a == 0x0405 /* GL_BACK */ || a == 0x1800 /* GL_COLOR */) return 0x8CE0 /* GL_COLOR_ATTACHMENT0 */;
    if (a == 0x1801 /* GL_DEPTH */) return 0x8D00 /* GL_DEPTH_ATTACHMENT */;
    if (a == 0x1802 /* GL_STENCIL */) return 0x8D20 /* GL_STENCIL_ATTACHMENT */;
    return a;
}
static const GLenum *sd_rot_translate_attachments(GLsizei n, const GLenum *in, GLenum *scratch, GLsizei cap) {
    if (n <= 0 || !in || n > cap) return in;
    int changed = 0;
    for (GLsizei i = 0; i < n; i++) {
        GLenum a = in[i];
        GLenum t = sd_rot_translate_attachment(a);
        scratch[i] = t;
        if (t != a) changed = 1;
    }
    return changed ? scratch : in;
}
static const GLenum *sd_rot_translate_draw_buffers(GLsizei n, const GLenum *in, GLenum *scratch, GLsizei cap) {
    if (n <= 0 || !in || n > cap) return in;
    int changed = 0;
    for (GLsizei i = 0; i < n; i++) {
        if (in[i] == 0x0405 /* GL_BACK */) {
            scratch[i] = 0x8CE0 /* GL_COLOR_ATTACHMENT0 */;
            changed = 1;
        } else {
            scratch[i] = in[i];
        }
    }
    return changed ? scratch : in;
}
static void rot_delete_gl_resources(GLuint fbo, GLuint tex, GLuint rbo, GLuint prog, GLuint vbo, GLuint vao) {
    if (fbo) { CACHED_ENTRY(void (*)(GLsizei, const GLuint *), fn, "glDeleteFramebuffers"); if (fn) fn(1, &fbo); }
    if (tex) { CACHED_ENTRY(void (*)(GLsizei, const GLuint *), fn, "glDeleteTextures"); if (fn) fn(1, &tex); }
    if (rbo) { CACHED_ENTRY(void (*)(GLsizei, const GLuint *), fn, "glDeleteRenderbuffers"); if (fn) fn(1, &rbo); }
    if (prog) { CACHED_ENTRY(void (*)(GLuint), fn, "glDeleteProgram"); if (fn) fn(prog); }
    if (vbo) { CACHED_ENTRY(void (*)(GLsizei, const GLuint *), fn, "glDeleteBuffers"); if (fn) fn(1, &vbo); }
    if (vao) { CACHED_ENTRY_OPT(void (*)(GLsizei, const GLuint *), fn, "glDeleteVertexArrays"); if (fn) fn(1, &vao); }
}
static GLuint rot_compile_program(GLint *tex_loc_out, GLint *force_alpha_loc_out) {
    CACHED_ENTRY(GLuint (*)(GLenum), p_create_sh, "glCreateShader");
    CACHED_ENTRY(void (*)(GLuint, GLsizei, const GLchar *const*, const GLint *), p_sh_src, "glShaderSource");
    CACHED_ENTRY(void (*)(GLuint), p_compile, "glCompileShader");
    CACHED_ENTRY(void (*)(GLuint, GLenum, GLint *), p_sh_iv, "glGetShaderiv");
    CACHED_ENTRY(void (*)(GLuint), p_del_sh, "glDeleteShader");
    CACHED_ENTRY(GLuint (*)(void), p_create_prog, "glCreateProgram");
    CACHED_ENTRY(void (*)(GLuint, GLuint), p_attach, "glAttachShader");
    CACHED_ENTRY(void (*)(GLuint, GLuint, const GLchar *), p_bind_attr, "glBindAttribLocation");
    CACHED_ENTRY(void (*)(GLuint), p_link, "glLinkProgram");
    CACHED_ENTRY(void (*)(GLuint, GLenum, GLint *), p_prog_iv, "glGetProgramiv");
    CACHED_ENTRY(void (*)(GLuint), p_del_prog, "glDeleteProgram");
    CACHED_ENTRY(GLint (*)(GLuint, const GLchar *), p_uni_loc, "glGetUniformLocation");
    if (!p_create_sh || !p_sh_src || !p_compile || !p_sh_iv || !p_del_sh ||
        !p_create_prog || !p_attach || !p_bind_attr || !p_link || !p_prog_iv || !p_del_prog || !p_uni_loc) {
        return 0;
    }
    static const char *vs_src =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUv;\n"
        "varying vec2 vUv;\n"
        "void main(){ vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    static const char *fs_src =
        "precision mediump float;\n"
        "varying vec2 vUv;\n"
        "uniform sampler2D uTex;\n"
        "uniform float uForceAlpha;\n"
        "void main(){ vec4 c = texture2D(uTex, vUv); gl_FragColor = vec4(c.rgb, max(c.a, uForceAlpha)); }\n";
    GLuint vs = p_create_sh(0x8B31 /* GL_VERTEX_SHADER */);
    GLuint fs = p_create_sh(0x8B30 /* GL_FRAGMENT_SHADER */);
    if (!vs || !fs) { if (vs) p_del_sh(vs); if (fs) p_del_sh(fs); return 0; }
    p_sh_src(vs, 1, &vs_src, NULL);
    p_compile(vs);
    p_sh_src(fs, 1, &fs_src, NULL);
    p_compile(fs);
    GLint ok_v = 0, ok_f = 0;
    p_sh_iv(vs, 0x8B81 /* GL_COMPILE_STATUS */, &ok_v);
    p_sh_iv(fs, 0x8B81 /* GL_COMPILE_STATUS */, &ok_f);
    if (!ok_v || !ok_f) { p_del_sh(vs); p_del_sh(fs); return 0; }
    GLuint prog = p_create_prog();
    if (!prog) { p_del_sh(vs); p_del_sh(fs); return 0; }
    p_attach(prog, vs);
    p_attach(prog, fs);
    p_bind_attr(prog, 0, "aPos");
    p_bind_attr(prog, 1, "aUv");
    p_link(prog);
    p_del_sh(vs);
    p_del_sh(fs);
    GLint ok_p = 0;
    p_prog_iv(prog, 0x8B82 /* GL_LINK_STATUS */, &ok_p);
    if (!ok_p) { p_del_prog(prog); return 0; }
    *tex_loc_out = p_uni_loc(prog, "uTex");
    *force_alpha_loc_out = p_uni_loc(prog, "uForceAlpha");
    return prog;
}
static void rot_unbind_stale_on_non_window(void) {
    GLuint old_rot = g_sd_rot_fbo;
    g_sd_rot_fbo = 0;
    if (!old_rot) return;
    CACHED_ENTRY(void (*)(GLenum, GLint *), p_get_iv, "glGetIntegerv");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
    CACHED_ENTRY_OPT(void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum), p_blit, "glBlitFramebuffer");
    if (!p_get_iv || !p_bind_fbo) return;
    GLint cur_draw = 0, cur_read = 0;
    p_get_iv(0x8CA6, &cur_draw);
    if (p_blit) p_get_iv(0x8CAA, &cur_read); else cur_read = cur_draw;
    if ((GLuint)cur_draw == old_rot && (GLuint)cur_read == old_rot) {
        p_bind_fbo(0x8D40, 0);
    } else {
        if ((GLuint)cur_draw == old_rot) p_bind_fbo(p_blit ? 0x8CA9 : 0x8D40, 0);
        if (p_blit && (GLuint)cur_read == old_rot) p_bind_fbo(0x8CA8, 0);
    }
}
static void rot_sync_current_surface(EGLSurface surface, EGLContext ctx) {
    if (!surface || !ctx) { g_sd_rot_fbo = 0; return; }
    int id = 0, old_mode = 0, old_lw = 0, old_lh = 0;
    EGLContext old_ctx = NULL;
    GLuint fbo = 0, tex = 0, rbo = 0, prog = 0, vbo = 0, vao = 0;
    GLint tex_loc = -1, force_alpha_loc = -1;
    int found = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            id = s->id;
            old_mode = s->rot_mode;
            old_lw = s->rot_lw;
            old_lh = s->rot_lh;
            old_ctx = s->rot_ctx;
            fbo = s->rot_fbo;
            tex = s->rot_tex;
            rbo = s->rot_rbo;
            prog = s->rot_prog;
            vbo = s->rot_vbo;
            vao = s->rot_vao;
            tex_loc = s->rot_tex_loc;
            force_alpha_loc = s->rot_force_alpha_loc;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if (!found) { rot_unbind_stale_on_non_window(); return; }

    int lw = 0, lh = 0, pw = 0, ph = 0, rot = 0;
    if (rot_query_geometry(id, &lw, &lh, &pw, &ph, &rot) != 0) rot = 0;

    if (rot != 1 && rot != 3) {
        g_sd_rot_fbo = 0;
        if (old_mode == 0 && fbo == 0) return;
        CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
        CACHED_ENTRY(void (*)(GLint, GLint, GLsizei, GLsizei), p_vp, "glViewport");
        if (p_bind_fbo) p_bind_fbo(0x8D40 /* GL_FRAMEBUFFER */, 0);
        if (old_ctx == ctx) rot_delete_gl_resources(fbo, tex, rbo, prog, vbo, vao);
        if (p_vp && pw > 0 && ph > 0) p_vp(0, 0, pw, ph);
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) {
                s->rot_mode = 0; s->rot_lw = 0; s->rot_lh = 0; s->rot_ctx = NULL;
                s->rot_fbo = 0; s->rot_tex = 0; s->rot_rbo = 0; s->rot_prog = 0; s->rot_vbo = 0; s->rot_vao = 0;
                s->rot_tex_loc = -1; s->rot_force_alpha_loc = -1; s->rot_blit_logged = 0;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
        return;
    }

    if (lw < 1) lw = 1;
    if (lh < 1) lh = 1;
    CACHED_ENTRY(void (*)(GLenum, GLint *), p_get_iv, "glGetIntegerv");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
    CACHED_ENTRY_OPT(void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum), p_blit, "glBlitFramebuffer");
    if (!p_get_iv || !p_bind_fbo) { g_sd_rot_fbo = 0; return; }
    int has_es3_fbo = (p_blit != NULL);

    if (old_ctx == ctx && fbo != 0 && old_lw == lw && old_lh == lh) {
        g_sd_rot_fbo = fbo;
        if (old_mode != rot) {
            pthread_mutex_lock(&frames_lock);
            for (struct surface_queue *s = surface_queues; s; s = s->next) {
                if (s->surface == surface) { s->rot_mode = rot; break; }
            }
            pthread_mutex_unlock(&frames_lock);
        }
        GLint cur_draw = 0, cur_read = 0;
        p_get_iv(0x8CA6, &cur_draw);
        if (has_es3_fbo) p_get_iv(0x8CAA, &cur_read); else cur_read = cur_draw;
        if (cur_draw == 0 && cur_read == 0) {
            p_bind_fbo(0x8D40, fbo);
        } else {
            if (cur_draw == 0) p_bind_fbo(has_es3_fbo ? 0x8CA9 : 0x8D40, fbo);
            if (has_es3_fbo && cur_read == 0) p_bind_fbo(0x8CA8, fbo);
        }
        return;
    }

    CACHED_ENTRY(void (*)(GLsizei, GLuint *), p_gen_fbo, "glGenFramebuffers");
    CACHED_ENTRY(void (*)(GLsizei, GLuint *), p_gen_tex, "glGenTextures");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_tex, "glBindTexture");
    CACHED_ENTRY(void (*)(GLenum, GLenum, GLint), p_tex_pi, "glTexParameteri");
    CACHED_ENTRY(void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), p_tex_img, "glTexImage2D");
    CACHED_ENTRY(void (*)(GLsizei, GLuint *), p_gen_rbo, "glGenRenderbuffers");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_rbo, "glBindRenderbuffer");
    CACHED_ENTRY(void (*)(GLenum, GLenum, GLsizei, GLsizei), p_rbo_store, "glRenderbufferStorage");
    CACHED_ENTRY(void (*)(GLenum, GLenum, GLenum, GLuint, GLint), p_fbo_tex, "glFramebufferTexture2D");
    CACHED_ENTRY(void (*)(GLenum, GLenum, GLenum, GLuint), p_fbo_rbo, "glFramebufferRenderbuffer");
    CACHED_ENTRY(GLenum (*)(GLenum), p_chk_fbo, "glCheckFramebufferStatus");
    CACHED_ENTRY(void (*)(GLsizei, GLuint *), p_gen_buf, "glGenBuffers");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_buf, "glBindBuffer");
    CACHED_ENTRY(void (*)(GLenum, GLsizeiptr, const void *, GLenum), p_buf_data, "glBufferData");
    CACHED_ENTRY(void (*)(GLuint), p_en_attr, "glEnableVertexAttribArray");
    CACHED_ENTRY(void (*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), p_attr_ptr, "glVertexAttribPointer");
    CACHED_ENTRY(void (*)(GLint, GLint, GLsizei, GLsizei), p_vp, "glViewport");
    CACHED_ENTRY(void (*)(GLint, GLint, GLsizei, GLsizei), p_sc, "glScissor");
    CACHED_ENTRY_OPT(void (*)(GLsizei, GLuint *), p_gen_vao, "glGenVertexArrays");
    CACHED_ENTRY_OPT(void (*)(GLuint), p_bind_vao, "glBindVertexArray");
    if (!p_gen_fbo || !p_gen_tex || !p_bind_tex || !p_tex_pi || !p_tex_img ||
        !p_gen_rbo || !p_bind_rbo || !p_rbo_store || !p_fbo_tex || !p_fbo_rbo ||
        !p_chk_fbo || !p_gen_buf || !p_bind_buf || !p_buf_data || !p_en_attr || !p_attr_ptr) {
        g_sd_rot_fbo = 0;
        return;
    }

    GLint prev_draw = 0, prev_read = 0, prev_tex = 0, prev_rbo = 0, prev_vbo = 0, prev_vao = 0, prev_pbo = 0;
    p_get_iv(0x8CA6, &prev_draw);
    if (has_es3_fbo) p_get_iv(0x8CAA, &prev_read); else prev_read = prev_draw;
    p_get_iv(0x8069 /* GL_TEXTURE_BINDING_2D */, &prev_tex);
    p_get_iv(0x8CA7 /* GL_RENDERBUFFER_BINDING */, &prev_rbo);
    p_get_iv(0x8894 /* GL_ARRAY_BUFFER_BINDING */, &prev_vbo);
    if (has_es3_fbo) {
        p_get_iv(0x88EF /* GL_PIXEL_UNPACK_BUFFER_BINDING */, &prev_pbo);
        if (prev_pbo) p_bind_buf(0x88EC /* GL_PIXEL_UNPACK_BUFFER */, 0);
    }
    if (p_bind_vao) p_get_iv(0x85B5 /* GL_VERTEX_ARRAY_BINDING */, &prev_vao);

    GLuint old_fbo_for_restore = (old_ctx == ctx) ? fbo : 0;
    if (old_ctx != ctx) {
        fbo = tex = rbo = prog = vbo = vao = 0;
        tex_loc = -1;
        force_alpha_loc = -1;
    }
    if (!tex) p_gen_tex(1, &tex);
    p_bind_tex(0x0DE1 /* GL_TEXTURE_2D */, tex);
    p_tex_pi(0x0DE1, 0x2801 /* MIN_FILTER */, 0x2600 /* GL_NEAREST */);
    p_tex_pi(0x0DE1, 0x2800 /* MAG_FILTER */, 0x2600 /* GL_NEAREST */);
    p_tex_pi(0x0DE1, 0x2802 /* WRAP_S */, 0x812F /* CLAMP_TO_EDGE */);
    p_tex_pi(0x0DE1, 0x2803 /* WRAP_T */, 0x812F /* CLAMP_TO_EDGE */);
    p_tex_img(0x0DE1, 0, 0x1908 /* GL_RGBA */, lw, lh, 0, 0x1908, 0x1401 /* GL_UNSIGNED_BYTE */, NULL);
    if (has_es3_fbo && prev_pbo) p_bind_buf(0x88EC /* GL_PIXEL_UNPACK_BUFFER */, (GLuint)prev_pbo);

    if (!rbo) p_gen_rbo(1, &rbo);
    p_bind_rbo(0x8D41 /* GL_RENDERBUFFER */, rbo);
    p_rbo_store(0x8D41, 0x88F0 /* GL_DEPTH24_STENCIL8 */, lw, lh);

    if (!fbo) p_gen_fbo(1, &fbo);
    p_bind_fbo(0x8D40 /* GL_FRAMEBUFFER */, fbo);
    p_fbo_tex(0x8D40, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x0DE1, tex, 0);
    p_fbo_rbo(0x8D40, 0x8D00 /* GL_DEPTH_ATTACHMENT */, 0x8D41, rbo);
    p_fbo_rbo(0x8D40, 0x8D20 /* GL_STENCIL_ATTACHMENT */, 0x8D41, rbo);
    if (p_chk_fbo(0x8D40) != 0x8CD5 /* GL_FRAMEBUFFER_COMPLETE */) {
        p_fbo_rbo(0x8D40, 0x8D20, 0x8D41, 0);
        p_rbo_store(0x8D41, 0x81A5 /* GL_DEPTH_COMPONENT16 */, lw, lh);
        p_fbo_rbo(0x8D40, 0x8D00, 0x8D41, rbo);
        if (p_chk_fbo(0x8D40) != 0x8CD5) {
            p_fbo_rbo(0x8D40, 0x8D00, 0x8D41, 0);
        }
    }
    GLenum status = p_chk_fbo(0x8D40);
    if (status == 0x8CD5 && !prog) {
        prog = rot_compile_program(&tex_loc, &force_alpha_loc);
    }
    if (status == 0x8CD5 && prog && !vbo) {
        /* Vertices 0..3: ROTATION_90 (earpiece LEFT); vertices 4..7: ROTATION_270 (earpiece RIGHT). */
        static const GLfloat quad_verts[32] = {
            -1.0f, -1.0f,  1.0f, 0.0f,
             1.0f, -1.0f,  1.0f, 1.0f,
            -1.0f,  1.0f,  0.0f, 0.0f,
             1.0f,  1.0f,  0.0f, 1.0f,
            -1.0f, -1.0f,  0.0f, 1.0f,
             1.0f, -1.0f,  0.0f, 0.0f,
            -1.0f,  1.0f,  1.0f, 1.0f,
             1.0f,  1.0f,  1.0f, 0.0f,
        };
        p_gen_buf(1, &vbo);
        if (p_gen_vao && p_bind_vao) {
            p_gen_vao(1, &vao);
            p_bind_vao(vao);
        }
        p_bind_buf(0x8892 /* GL_ARRAY_BUFFER */, vbo);
        p_buf_data(0x8892, sizeof(quad_verts), quad_verts, 0x88E4 /* GL_STATIC_DRAW */);
        if (vao) {
            p_en_attr(0);
            p_attr_ptr(0, 2, 0x1406 /* GL_FLOAT */, 0, 16, (const void *)0);
            p_en_attr(1);
            p_attr_ptr(1, 2, 0x1406 /* GL_FLOAT */, 0, 16, (const void *)8);
        }
    }

    p_bind_tex(0x0DE1, (GLuint)prev_tex);
    p_bind_rbo(0x8D41, (GLuint)prev_rbo);
    p_bind_buf(0x8892, (GLuint)prev_vbo);
    if (p_bind_vao) p_bind_vao((GLuint)prev_vao);

    if (status != 0x8CD5 || !prog || !vbo) {
        p_bind_fbo(0x8D40, (GLuint)prev_draw);
        rot_delete_gl_resources(fbo, tex, rbo, prog, vbo, vao);
        g_sd_rot_fbo = 0;
        fprintf(stderr, "SDHWUI=rot_fbo_failed|id=%d|status=0x%x|prog=%u\n", id, status, prog);
        return;
    }

    GLuint next_draw = (prev_draw == 0 || (GLuint)prev_draw == old_fbo_for_restore) ? fbo : (GLuint)prev_draw;
    GLuint next_read = (prev_read == 0 || (GLuint)prev_read == old_fbo_for_restore) ? fbo : (GLuint)prev_read;
    if (next_draw == next_read || !has_es3_fbo) {
        p_bind_fbo(0x8D40, next_draw);
    } else {
        p_bind_fbo(0x8CA9, next_draw);
        p_bind_fbo(0x8CA8, next_read);
    }
    if (prev_draw == 0 || (GLuint)prev_draw == old_fbo_for_restore) {
        if (p_vp) p_vp(0, 0, lw, lh);
        if (p_sc) p_sc(0, 0, lw, lh);
    }

    g_sd_rot_fbo = fbo;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            s->rot_mode = rot;
            s->rot_lw = lw;
            s->rot_lh = lh;
            s->rot_ctx = ctx;
            s->rot_fbo = fbo;
            s->rot_tex = tex;
            s->rot_rbo = rbo;
            s->rot_prog = prog;
            s->rot_vbo = vbo;
            s->rot_vao = vao;
            s->rot_tex_loc = tex_loc;
            s->rot_force_alpha_loc = force_alpha_loc;
            s->rot_blit_logged = 0;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    fprintf(stderr, "SDHWUI=rot_fbo_ready|id=%d|rot=%d|logical=%dx%d|physical=%dx%d|fbo=%u\n",
            id, rot, lw, lh, pw, ph, fbo);
}
static void opaque_alpha_fix_before_swap(EGLDisplay d, EGLSurface surface) {
    (void)d;
    if (has_hybris_egl() || !g_sd_bound_ctx || surface != g_sd_bound_draw) return;
    int id = 0, alpha_bits = 0, force_opaque = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            id = s->id;
            alpha_bits = s->egl_alpha_size;
            force_opaque = s->force_opaque;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if (!id || alpha_bits <= 0) return;
    if (!force_opaque) {
        force_opaque = rot_query_opaque(id);
        if (!force_opaque) return;
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) { s->force_opaque = 1; break; }
        }
        pthread_mutex_unlock(&frames_lock);
    }
    CACHED_ENTRY(void (*)(GLenum, GLint *), p_get_iv, "glGetIntegerv");
    CACHED_ENTRY(void (*)(GLenum, GLboolean *), p_get_bv, "glGetBooleanv");
    CACHED_ENTRY(void (*)(GLenum, GLfloat *), p_get_fv, "glGetFloatv");
    CACHED_ENTRY(GLboolean (*)(GLenum), p_is_en, "glIsEnabled");
    CACHED_ENTRY(void (*)(GLenum), p_en, "glEnable");
    CACHED_ENTRY(void (*)(GLenum), p_dis, "glDisable");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
    CACHED_ENTRY(void (*)(GLboolean, GLboolean, GLboolean, GLboolean), p_cmask, "glColorMask");
    CACHED_ENTRY(void (*)(GLfloat, GLfloat, GLfloat, GLfloat), p_ccolor, "glClearColor");
    CACHED_ENTRY(void (*)(GLbitfield), p_clear, "glClear");
    CACHED_ENTRY_OPT(void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum), p_blit, "glBlitFramebuffer");
    if (!p_get_iv || !p_get_bv || !p_get_fv || !p_is_en || !p_en || !p_dis ||
        !p_bind_fbo || !p_cmask || !p_ccolor || !p_clear) return;
    int has_es3 = (p_blit != NULL);
    GLint prev_draw = 0;
    GLboolean prev_cmask[4] = {1, 1, 1, 1};
    GLfloat prev_ccolor[4] = {0.f, 0.f, 0.f, 0.f};
    p_get_iv(0x8CA6, &prev_draw);
    p_get_bv(0x0C23, prev_cmask);
    p_get_fv(0x0C22 /* GL_COLOR_CLEAR_VALUE */, prev_ccolor);
    GLboolean prev_scissor = p_is_en(0x0C11);
    GLboolean prev_discard = has_es3 ? p_is_en(0x8C89) : 0;
    if (prev_draw != 0) p_bind_fbo(has_es3 ? 0x8CA9 : 0x8D40, 0);
    if (prev_scissor) p_dis(0x0C11);
    if (prev_discard) p_dis(0x8C89);
    p_cmask(0, 0, 0, 1);
    p_ccolor(0.f, 0.f, 0.f, 1.f);
    p_clear(0x4000 /* GL_COLOR_BUFFER_BIT */);
    p_ccolor(prev_ccolor[0], prev_ccolor[1], prev_ccolor[2], prev_ccolor[3]);
    p_cmask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    if (prev_scissor) p_en(0x0C11);
    if (prev_discard) p_en(0x8C89);
    if (prev_draw != 0) p_bind_fbo(has_es3 ? 0x8CA9 : 0x8D40, (GLuint)prev_draw);
}
static int rot_blit_before_swap(EGLDisplay d, EGLSurface surface) {
    int rot_mode = 0, id = 0, lw_saved = 0, lh_saved = 0, force_opaque = 0, alpha_bits = 0, blit_logged = 0;
    EGLContext rot_ctx = NULL;
    GLuint fbo = 0, tex = 0, prog = 0, vbo = 0, vao = 0;
    GLint tex_loc = -1, force_alpha_loc = -1;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            id = s->id;
            rot_mode = s->rot_mode;
            lw_saved = s->rot_lw;
            lh_saved = s->rot_lh;
            force_opaque = s->force_opaque;
            alpha_bits = s->egl_alpha_size;
            blit_logged = s->rot_blit_logged;
            rot_ctx = s->rot_ctx;
            fbo = s->rot_fbo;
            tex = s->rot_tex;
            prog = s->rot_prog;
            vbo = s->rot_vbo;
            vao = s->rot_vao;
            tex_loc = s->rot_tex_loc;
            force_alpha_loc = s->rot_force_alpha_loc;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if ((rot_mode != 1 && rot_mode != 3) || !fbo || !tex || !prog || !vbo ||
        rot_ctx == NULL || rot_ctx != g_sd_bound_ctx) {
        return 0;
    }
    if (!force_opaque && rot_query_opaque(id)) {
        force_opaque = 1;
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) { s->force_opaque = 1; break; }
        }
        pthread_mutex_unlock(&frames_lock);
    }

    int real_w = 0, real_h = 0;
    CACHED_ENTRY(EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *), p_qsurf, "eglQuerySurface");
    if (p_qsurf) {
        wm_rdlock();
        (void)p_qsurf(d, surface, 0x3057, &real_w);
        (void)p_qsurf(d, surface, 0x3056, &real_h);
        wm_rdunlock();
    }
    if (real_w < 1 || real_h < 1) {
        int lw = 0, lh = 0, rot = 0;
        (void)rot_query_geometry(id, &lw, &lh, &real_w, &real_h, &rot);
    }
    if (real_w < 1 || real_h < 1) return 0;

    CACHED_ENTRY(void (*)(GLenum, GLint *), p_get_iv, "glGetIntegerv");
    CACHED_ENTRY(void (*)(GLenum, GLboolean *), p_get_bv, "glGetBooleanv");
    CACHED_ENTRY(GLboolean (*)(GLenum), p_is_en, "glIsEnabled");
    CACHED_ENTRY(void (*)(GLenum), p_en, "glEnable");
    CACHED_ENTRY(void (*)(GLenum), p_dis, "glDisable");
    CACHED_ENTRY(void (*)(GLboolean, GLboolean, GLboolean, GLboolean), p_cmask, "glColorMask");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
    CACHED_ENTRY(void (*)(GLint, GLint, GLsizei, GLsizei), p_vp, "glViewport");
    CACHED_ENTRY(void (*)(GLuint), p_use_prog, "glUseProgram");
    CACHED_ENTRY(void (*)(GLenum), p_act_tex, "glActiveTexture");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_tex, "glBindTexture");
    CACHED_ENTRY(void (*)(GLint, GLint), p_uni1i, "glUniform1i");
    CACHED_ENTRY(void (*)(GLint, GLfloat), p_uni1f, "glUniform1f");
    CACHED_ENTRY(void (*)(GLenum, GLint, GLsizei), p_draw, "glDrawArrays");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_buf, "glBindBuffer");
    CACHED_ENTRY(void (*)(GLuint), p_en_attr, "glEnableVertexAttribArray");
    CACHED_ENTRY(void (*)(GLuint), p_dis_attr, "glDisableVertexAttribArray");
    CACHED_ENTRY(void (*)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), p_attr_ptr, "glVertexAttribPointer");
    CACHED_ENTRY(void (*)(GLuint, GLenum, GLint *), p_get_attr_iv, "glGetVertexAttribiv");
    CACHED_ENTRY_OPT(void (*)(GLuint, GLuint), p_bind_sampler, "glBindSampler");
    CACHED_ENTRY_OPT(void (*)(GLuint), p_bind_vao, "glBindVertexArray");
    CACHED_ENTRY_OPT(void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum), p_blit, "glBlitFramebuffer");
    CACHED_ENTRY_OPT(void (*)(GLuint, GLbitfield), p_sample_maski, "glSampleMaski");
    CACHED_ENTRY_OPT(void (*)(GLenum, GLsizei, const GLenum *), p_invalidate_fbo, "glInvalidateFramebuffer");
    if (!p_get_iv || !p_get_bv || !p_is_en || !p_en || !p_dis || !p_cmask ||
        !p_bind_fbo || !p_vp || !p_use_prog || !p_act_tex || !p_bind_tex || !p_uni1i || !p_draw) {
        return 0;
    }
    int has_es3 = (p_blit != NULL);
    int has_es31 = (p_sample_maski != NULL);

    GLint prev_draw = 0, prev_read = 0, prev_prog = 0, prev_act = 0x84C0;
    GLint prev_tex0 = 0, prev_sampler0 = 0, prev_vbo = 0, prev_vao = 0;
    GLint prev_vp[4] = {0, 0, 0, 0};
    GLboolean prev_cmask[4] = {1, 1, 1, 1};
    p_get_iv(0x8CA6, &prev_draw);
    if (has_es3) p_get_iv(0x8CAA, &prev_read); else prev_read = prev_draw;
    p_get_iv(0x8B8D /* GL_CURRENT_PROGRAM */, &prev_prog);
    p_get_iv(0x84E0 /* GL_ACTIVE_TEXTURE */, &prev_act);
    p_get_iv(0x0BA2 /* GL_VIEWPORT */, prev_vp);
    p_get_bv(0x0C23 /* GL_COLOR_WRITEMASK */, prev_cmask);
    GLboolean prev_scissor = p_is_en(0x0C11);
    GLboolean prev_blend = p_is_en(0x0BE2);
    GLboolean prev_depth = p_is_en(0x0B71);
    GLboolean prev_stencil = p_is_en(0x0B90);
    GLboolean prev_cull = p_is_en(0x0B44);
    GLboolean prev_a2c = p_is_en(0x809E /* GL_SAMPLE_ALPHA_TO_COVERAGE */);
    GLboolean prev_scov = p_is_en(0x80A0 /* GL_SAMPLE_COVERAGE */);
    GLboolean prev_smask = has_es31 ? p_is_en(0x8E51 /* GL_SAMPLE_MASK */) : 0;
    GLboolean prev_discard = has_es3 ? p_is_en(0x8C89 /* GL_RASTERIZER_DISCARD */) : 0;

    p_act_tex(0x84C0 /* GL_TEXTURE0 */);
    p_get_iv(0x8069 /* GL_TEXTURE_BINDING_2D */, &prev_tex0);
    if (has_es3 && p_bind_sampler) p_get_iv(0x8919 /* GL_SAMPLER_BINDING */, &prev_sampler0);
    if (vao && p_bind_vao) {
        p_get_iv(0x85B5 /* GL_VERTEX_ARRAY_BINDING */, &prev_vao);
    } else {
        p_get_iv(0x8894 /* GL_ARRAY_BUFFER_BINDING */, &prev_vbo);
    }
    GLint prev_a0 = 0, prev_a1 = 0;
    if ((!vao || !p_bind_vao) && p_get_attr_iv) {
        p_get_attr_iv(0, 0x8622 /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */, &prev_a0);
        p_get_attr_iv(1, 0x8622, &prev_a1);
    }

    /* Discard scratch depth/stencil on the offscreen rotation FBO before
     * leaving it, and discard the default framebuffer before the opaque
     * fullscreen rotated quad, eliminating ~18.6 MB/frame of wasted GMEM tile
     * resolve/unresolve bandwidth on Adreno/Mali tiled GPUs. */
    if (has_es3 && p_invalidate_fbo && prev_draw == (GLint)fbo) {
        static const GLenum rot_ds_atts[2] = {0x8D00 /* GL_DEPTH_ATTACHMENT */, 0x8D20 /* GL_STENCIL_ATTACHMENT */};
        p_invalidate_fbo(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, 2, rot_ds_atts);
    }
    p_bind_fbo(0x8D40 /* GL_FRAMEBUFFER */, 0);
    if (has_es3 && p_invalidate_fbo) {
        static const GLenum def_atts[3] = {0x1800 /* GL_COLOR */, 0x1801 /* GL_DEPTH */, 0x1802 /* GL_STENCIL */};
        p_invalidate_fbo(0x8D40 /* GL_FRAMEBUFFER */, 3, def_atts);
    }
    p_vp(0, 0, real_w, real_h);
    if (prev_scissor) p_dis(0x0C11);
    if (prev_blend) p_dis(0x0BE2);
    if (prev_depth) p_dis(0x0B71);
    if (prev_stencil) p_dis(0x0B90);
    if (prev_cull) p_dis(0x0B44);
    if (prev_a2c) p_dis(0x809E);
    if (prev_scov) p_dis(0x80A0);
    if (prev_smask) p_dis(0x8E51);
    if (prev_discard) p_dis(0x8C89);
    p_cmask(1, 1, 1, 1);

    p_use_prog(prog);
    p_bind_tex(0x0DE1, tex);
    if (has_es3 && p_bind_sampler && prev_sampler0) p_bind_sampler(0, 0);
    if (tex_loc >= 0) p_uni1i(tex_loc, 0);
    if (force_alpha_loc >= 0 && p_uni1f) p_uni1f(force_alpha_loc, force_opaque ? 1.0f : 0.0f);
    if (vao && p_bind_vao) {
        p_bind_vao(vao);
    } else if (p_bind_buf && p_en_attr && p_attr_ptr) {
        p_bind_buf(0x8892, vbo);
        p_en_attr(0);
        p_attr_ptr(0, 2, 0x1406, 0, 16, (const void *)0);
        p_en_attr(1);
        p_attr_ptr(1, 2, 0x1406, 0, 16, (const void *)8);
    }
    p_draw(0x0005 /* GL_TRIANGLE_STRIP */, (rot_mode == 1) ? 0 : 4, 4);

    if (vao && p_bind_vao) {
        p_bind_vao((GLuint)prev_vao);
    } else {
        if (!prev_a0 && p_dis_attr) p_dis_attr(0);
        if (!prev_a1 && p_dis_attr) p_dis_attr(1);
        if (p_bind_buf) p_bind_buf(0x8892, (GLuint)prev_vbo);
    }
    if (has_es3 && p_bind_sampler && prev_sampler0) p_bind_sampler(0, (GLuint)prev_sampler0);
    p_bind_tex(0x0DE1, (GLuint)prev_tex0);
    if (prev_act != 0x84C0) p_act_tex((GLenum)prev_act);
    p_use_prog((GLuint)prev_prog);
    p_cmask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
    if (prev_scissor) p_en(0x0C11);
    if (prev_blend) p_en(0x0BE2);
    if (prev_depth) p_en(0x0B71);
    if (prev_stencil) p_en(0x0B90);
    if (prev_cull) p_en(0x0B44);
    if (prev_a2c) p_en(0x809E);
    if (prev_scov) p_en(0x80A0);
    if (prev_smask) p_en(0x8E51);
    if (prev_discard) p_en(0x8C89);
    p_vp(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    if (prev_draw == prev_read || !has_es3) {
        p_bind_fbo(0x8D40, (GLuint)prev_draw);
    } else {
        p_bind_fbo(0x8CA9, (GLuint)prev_draw);
        p_bind_fbo(0x8CA8, (GLuint)prev_read);
    }
    if (!blit_logged) {
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) { s->rot_blit_logged = 1; break; }
        }
        pthread_mutex_unlock(&frames_lock);
        fprintf(stderr, "SDHWUI=rot_blit|id=%d|rot=%d|logical=%dx%d|physical=%dx%d|opaque=%d|alpha_bits=%d\n",
                id, rot_mode, lw_saved, lh_saved, real_w, real_h, force_opaque, alpha_bits);
    }
    return 1;
}
/* ------------------------------------------------------------------------
 * On-demand single-frame Cover capture for EGL SurfaceViews (games & GL
 * video players). Zero overhead in foreground (one predicted-not-taken
 * atomic check on swap); captures a downscaled ARGB_8888 thumbnail once on
 * background transition and frees the buffer upon returning to foreground.
 * --------------------------------------------------------------------- */
enum { SD_COVER_MAX_LAYERS = 16, SD_COVER_MAX_DIM = 540, SD_COVER_CACHE_MAX_DIM = 360 };
struct egl_cover_snap {
    int id;
    int width, height;
    uint32_t *pixels;
    uint64_t gen;
    uint64_t queue_gen;
    uint64_t swaps_at_capture;
    int non_black;
    int valid;
};
static pthread_mutex_t cover_snap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cover_snap_cond;
static pthread_once_t cover_snap_once = PTHREAD_ONCE_INIT;
static uint64_t g_cover_gen = 0;
static int g_cover_target_ids[SD_COVER_MAX_LAYERS];
static int g_cover_target_done[SD_COVER_MAX_LAYERS];
static int g_cover_target_count;
static struct egl_cover_snap g_cover_snaps[SD_COVER_MAX_LAYERS];

static int64_t cover_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
static int64_t cover_cache_interval_ns(void) {
    static int64_t cached = -1;
    int64_t v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        const char *env = getenv("SAILDROID_EGL_COVER_CACHE_MS");
        long ms = 750;
        if (env && *env) {
            char *end = NULL;
            long parsed = strtol(env, &end, 10);
            if (end != env && *end == '\0') {
                if (parsed <= 0) ms = 0;
                else if (parsed < 100) ms = 100;
                else if (parsed > 10000) ms = 10000;
                else ms = parsed;
            }
        }
        v = (int64_t)ms * 1000000LL;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static void cover_snap_init_cond(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&cover_snap_cond, &attr);
    pthread_condattr_destroy(&attr);
}
static int cover_has_live_queue(int id, uint64_t *swaps_out, uint64_t *queue_gen_out) {
    int found = 0;
    uint64_t swaps = 0, qgen = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->id == id) {
            found = 1;
            swaps = s->swaps_since_reset;
            qgen = s->gen;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if (swaps_out) *swaps_out = swaps;
    if (queue_gen_out) *queue_gen_out = qgen;
    return found;
}
static struct egl_cover_snap *cover_find_or_alloc_snap_locked(int id) {
    struct egl_cover_snap *empty = NULL;
    struct egl_cover_snap *oldest = NULL;
    for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
        if (g_cover_snaps[i].id == id) return &g_cover_snaps[i];
        if (!empty && g_cover_snaps[i].id == 0) empty = &g_cover_snaps[i];
        if (!oldest || g_cover_snaps[i].gen < oldest->gen) oldest = &g_cover_snaps[i];
    }
    struct egl_cover_snap *slot = empty ? empty : oldest;
    free(slot->pixels);
    memset(slot, 0, sizeof(*slot));
    slot->id = id;
    return slot;
}
static void cover_recompute_active_locked(void) {
    int pending = 0;
    for (int i = 0; i < g_cover_target_count; i++) {
        if (!g_cover_target_done[i]) { pending = 1; break; }
    }
    __atomic_store_n(&g_cover_req_active, pending, __ATOMIC_RELEASE);
}
void sd_egl_arm_cover_capture(uint64_t gen, const int *ids, int count) {
    pthread_once(&cover_snap_once, cover_snap_init_cond);
    if (!ids || count <= 0) return;
    pthread_mutex_lock(&cover_snap_lock);
    if (gen < g_cover_gen) {
        pthread_mutex_unlock(&cover_snap_lock);
        return;
    }
    if (gen > g_cover_gen) {
        g_cover_gen = gen;
        g_cover_target_count = 0;
    }
    for (int i = 0; i < count && g_cover_target_count < SD_COVER_MAX_LAYERS; i++) {
        int id = ids[i];
        if (id <= 0) continue;
        int exists = 0;
        for (int j = 0; j < g_cover_target_count; j++) {
            if (g_cover_target_ids[j] == id) { exists = 1; break; }
        }
        if (exists) continue;
        int already_done = 0;
        for (int j = 0; j < SD_COVER_MAX_LAYERS; j++) {
            if (g_cover_snaps[j].id == id && g_cover_snaps[j].valid && g_cover_snaps[j].gen == g_cover_gen) {
                already_done = 1;
                break;
            }
        }
        g_cover_target_ids[g_cover_target_count] = id;
        g_cover_target_done[g_cover_target_count] = already_done;
        g_cover_target_count++;
    }
    cover_recompute_active_locked();
    pthread_mutex_unlock(&cover_snap_lock);
}
void sd_egl_cancel_cover_capture(uint64_t new_gen) {
    pthread_once(&cover_snap_once, cover_snap_init_cond);
    int live_ids[64];
    uint64_t live_gens[64];
    int n_live = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s && n_live < 64; s = s->next) {
        live_ids[n_live] = s->id;
        live_gens[n_live] = s->gen;
        n_live++;
    }
    pthread_mutex_unlock(&frames_lock);
    pthread_mutex_lock(&cover_snap_lock);
    if (new_gen > g_cover_gen) g_cover_gen = new_gen;
    g_cover_target_count = 0;
    __atomic_store_n(&g_cover_req_active, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
        if (!g_cover_snaps[i].valid) continue;
        int still_live = 0;
        for (int j = 0; j < n_live; j++) {
            if (live_ids[j] == g_cover_snaps[i].id && live_gens[j] == g_cover_snaps[i].queue_gen) {
                still_live = 1;
                break;
            }
        }
        if (still_live) {
            /* Retain periodic thumbnail across resume for paused surfaces. */
            g_cover_snaps[i].gen = 0;
        } else {
            free(g_cover_snaps[i].pixels);
            memset(&g_cover_snaps[i], 0, sizeof(g_cover_snaps[i]));
        }
    }
    pthread_cond_broadcast(&cover_snap_cond);
    pthread_mutex_unlock(&cover_snap_lock);
}
void sd_egl_purge_cover_cache(uint64_t new_gen) {
    pthread_once(&cover_snap_once, cover_snap_init_cond);
    pthread_mutex_lock(&cover_snap_lock);
    if (new_gen > g_cover_gen) g_cover_gen = new_gen;
    g_cover_target_count = 0;
    __atomic_store_n(&g_cover_req_active, 0, __ATOMIC_RELEASE);
    for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
        free(g_cover_snaps[i].pixels);
        memset(&g_cover_snaps[i], 0, sizeof(g_cover_snaps[i]));
    }
    pthread_cond_broadcast(&cover_snap_cond);
    pthread_mutex_unlock(&cover_snap_lock);
}
void sd_egl_finish_cover_capture(uint64_t gen) {
    pthread_once(&cover_snap_once, cover_snap_init_cond);
    pthread_mutex_lock(&cover_snap_lock);
    if (g_cover_gen == gen) {
        g_cover_target_count = 0;
        __atomic_store_n(&g_cover_req_active, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&cover_snap_cond);
    }
    pthread_mutex_unlock(&cover_snap_lock);
}
int sd_egl_wait_cover_capture(uint64_t gen, int id, int timeout_ms,
                              int *out_w, int *out_h, uint32_t **out_pixels) {
    pthread_once(&cover_snap_once, cover_snap_init_cond);
    if (id <= 0 || !out_w || !out_h || !out_pixels) return -1;
    *out_w = 0; *out_h = 0; *out_pixels = NULL;
    uint64_t live_swaps = 0, live_queue_gen = 0;
    int live = cover_has_live_queue(id, &live_swaps, &live_queue_gen);

    pthread_mutex_lock(&cover_snap_lock);
    if (gen < g_cover_gen) {
        pthread_mutex_unlock(&cover_snap_lock);
        return -1;
    }
    if (gen > g_cover_gen) {
        g_cover_gen = gen;
        g_cover_target_count = 0;
    }
    int already = 0;
    int has_cached = 0;
    for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
        if (g_cover_snaps[i].id == id && g_cover_snaps[i].valid && g_cover_snaps[i].pixels) {
            if (g_cover_snaps[i].gen == gen) {
                already = 1;
                break;
            }
            if (live && g_cover_snaps[i].queue_gen == live_queue_gen) {
                has_cached = 1;
            }
        }
    }
    if (!already && live) {
        int in_list = 0;
        for (int i = 0; i < g_cover_target_count; i++) {
            if (g_cover_target_ids[i] == id) { in_list = 1; break; }
        }
        if (!in_list && g_cover_target_count < SD_COVER_MAX_LAYERS) {
            g_cover_target_ids[g_cover_target_count] = id;
            g_cover_target_done[g_cover_target_count] = 0;
            g_cover_target_count++;
        }
        cover_recompute_active_locked();
        int wait_ms = (has_cached && timeout_ms > 55) ? 55 : timeout_ms;
        if (wait_ms > 0) {
            struct timespec deadline;
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += wait_ms / 1000;
            deadline.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec++;
                deadline.tv_nsec -= 1000000000L;
            }
            while (g_cover_gen == gen) {
                int done = 0;
                for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
                    if (g_cover_snaps[i].id == id && g_cover_snaps[i].valid && g_cover_snaps[i].gen == gen) {
                        done = 1;
                        break;
                    }
                }
                if (done) break;
                int rc = pthread_cond_timedwait(&cover_snap_cond, &cover_snap_lock, &deadline);
                if (rc == ETIMEDOUT) break;
            }
        }
    }

    int result = -1;
    int used_cached = 0;
    uint64_t cached_swaps = 0;
    int cached_w = 0, cached_h = 0, cached_non_black = 0;
    struct egl_cover_snap *match = NULL;
    for (int i = 0; i < SD_COVER_MAX_LAYERS; i++) {
        if (g_cover_snaps[i].id == id && g_cover_snaps[i].valid && g_cover_snaps[i].pixels) {
            if (g_cover_snaps[i].gen == gen) {
                match = &g_cover_snaps[i];
                used_cached = 0;
                break;
            }
            if (live && g_cover_snaps[i].queue_gen == live_queue_gen) {
                match = &g_cover_snaps[i];
                used_cached = 1;
            }
        }
    }
    if (match && match->width > 0 && match->height > 0) {
        size_t bytes = (size_t)match->width * (size_t)match->height * 4u;
        uint32_t *copy = malloc(bytes);
        if (copy) {
            memcpy(copy, match->pixels, bytes);
            *out_w = match->width;
            *out_h = match->height;
            *out_pixels = copy;
            cached_w = match->width;
            cached_h = match->height;
            cached_swaps = match->swaps_at_capture;
            cached_non_black = match->non_black;
            result = 0;
        }
    }
    pthread_mutex_unlock(&cover_snap_lock);
    if (result == 0 && used_cached) {
        fprintf(stderr, "SDCOVER=egl_surfaceview_cached|id=%d|size=%dx%d|swaps=%llu->%llu|non_black=%d\n",
                id, cached_w, cached_h, (unsigned long long)cached_swaps,
                (unsigned long long)live_swaps, cached_non_black);
    }
    return result;
}
static int cover_rgba_to_argb_flip(uint32_t *dst, int dw, int dh,
                                   const uint8_t *src, int sw, int sh,
                                   int force_opaque) {
    int non_zero_rgb = 0, any_alpha = 0;
    if (sw == dw && sh == dh) {
        for (int dy = 0; dy < dh; dy++) {
            const uint8_t *srow = src + (size_t)(sh - 1 - dy) * (size_t)sw * 4u;
            uint32_t *drow = dst + (size_t)dy * (size_t)dw;
            for (int dx = 0; dx < dw; dx++) {
                uint32_t r = srow[dx * 4 + 0];
                uint32_t g = srow[dx * 4 + 1];
                uint32_t b = srow[dx * 4 + 2];
                uint32_t a = force_opaque ? 0xffu : (uint32_t)srow[dx * 4 + 3];
                if (a) any_alpha = 1;
                if (r | g | b) non_zero_rgb = 1;
                drow[dx] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    } else {
        for (int dy = 0; dy < dh; dy++) {
            int sy_top = (int)((int64_t)dy * sh / dh);
            int sy = sh - 1 - sy_top;
            if (sy < 0) sy = 0;
            if (sy >= sh) sy = sh - 1;
            const uint8_t *srow = src + (size_t)sy * (size_t)sw * 4u;
            uint32_t *drow = dst + (size_t)dy * (size_t)dw;
            for (int dx = 0; dx < dw; dx++) {
                int sx = (int)((int64_t)dx * sw / dw);
                if (sx < 0) sx = 0;
                if (sx >= sw) sx = sw - 1;
                uint32_t r = srow[sx * 4 + 0];
                uint32_t g = srow[sx * 4 + 1];
                uint32_t b = srow[sx * 4 + 2];
                uint32_t a = force_opaque ? 0xffu : (uint32_t)srow[sx * 4 + 3];
                if (a) any_alpha = 1;
                if (r | g | b) non_zero_rgb = 1;
                drow[dx] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }
    if (!force_opaque && non_zero_rgb && !any_alpha) {
        size_t total = (size_t)dw * (size_t)dh;
        for (size_t i = 0; i < total; i++) dst[i] |= 0xff000000u;
    }
    return non_zero_rgb;
}
static void egl_capture_cover_if_needed(EGLDisplay d, EGLSurface surface, int require_swapped) {
    if (!surface || !g_sd_bound_ctx || surface != g_sd_bound_draw) return;
    int req_active = __atomic_load_n(&g_cover_req_active, __ATOMIC_ACQUIRE);
    int64_t interval_ns = require_swapped ? 0 : cover_cache_interval_ns();
    if (!req_active && interval_ns <= 0) return;

    int id = 0, force_opaque = 0, rot_lw = 0, rot_lh = 0;
    int is_app_window = 0, has_nonblack = 0, saved_cap_w = 0, saved_cap_h = 0;
    uint64_t swaps = 0, queue_gen = 0;
    int64_t last_snap_ns = 0;
    EGLContext rot_ctx = NULL, saved_cap_ctx = NULL;
    GLuint rot_fbo = 0, saved_cap_fbo = 0, saved_cap_rbo = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            id = s->id;
            queue_gen = s->gen;
            force_opaque = s->force_opaque;
            is_app_window = s->is_app_window;
            has_nonblack = s->has_nonblack_snap;
            last_snap_ns = s->last_cover_snap_ns;
            rot_ctx = s->rot_ctx;
            rot_fbo = s->rot_fbo;
            rot_lw = s->rot_lw;
            rot_lh = s->rot_lh;
            saved_cap_ctx = s->cap_ctx;
            saved_cap_fbo = s->cap_fbo;
            saved_cap_rbo = s->cap_rbo;
            saved_cap_w = s->cap_w;
            saved_cap_h = s->cap_h;
            swaps = s->swaps_since_reset;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if (id <= 0 || (require_swapped && swaps == 0)) return;

    uint64_t want_gen = 0;
    int needed = 0;
    if (req_active) {
        pthread_once(&cover_snap_once, cover_snap_init_cond);
        pthread_mutex_lock(&cover_snap_lock);
        for (int i = 0; i < g_cover_target_count; i++) {
            if (g_cover_target_ids[i] == id && !g_cover_target_done[i]) {
                needed = 1;
                want_gen = g_cover_gen;
                break;
            }
        }
        pthread_mutex_unlock(&cover_snap_lock);
    }

    int periodic = 0;
    if (!needed) {
        if (require_swapped || is_app_window || interval_ns <= 0) return;
        int64_t now_ns = cover_monotonic_ns();
        int64_t period = has_nonblack ? interval_ns : 150000000LL;
        if (swaps > 0 && last_snap_ns > 0 && (now_ns - last_snap_ns) < period) return;
        if (rot_query_is_app_window(id)) {
            pthread_mutex_lock(&frames_lock);
            for (struct surface_queue *s = surface_queues; s; s = s->next) {
                if (s->surface == surface && !s->is_app_window) {
                    s->is_app_window = 1;
                    __atomic_fetch_sub(&g_egl_subsurface_count, 1, __ATOMIC_RELEASE);
                    break;
                }
            }
            pthread_mutex_unlock(&frames_lock);
            return;
        }
        pthread_once(&cover_snap_once, cover_snap_init_cond);
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) {
                s->last_cover_snap_ns = now_ns;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
        periodic = 1;
    }

    if (!force_opaque && rot_query_opaque(id)) force_opaque = 1;

    int use_rot = (rot_fbo != 0 && rot_ctx == g_sd_bound_ctx && rot_lw > 0 && rot_lh > 0);
    int src_w = use_rot ? rot_lw : 0;
    int src_h = use_rot ? rot_lh : 0;
    if (!use_rot) {
        CACHED_ENTRY(EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *), p_qsurf, "eglQuerySurface");
        if (p_qsurf) {
            wm_rdlock();
            (void)p_qsurf(d, surface, 0x3057 /* EGL_WIDTH */, &src_w);
            (void)p_qsurf(d, surface, 0x3056 /* EGL_HEIGHT */, &src_h);
            wm_rdunlock();
        }
        if (src_w < 1 || src_h < 1) {
            int lw = 0, lh = 0, pw = 0, ph = 0, rot = 0;
            if (rot_query_geometry(id, &lw, &lh, &pw, &ph, &rot) == 0) {
                src_w = pw; src_h = ph;
            }
        }
    }
    int min_dim = periodic ? 16 : 1;
    if (src_w < min_dim || src_h < min_dim || src_w > 8192 || src_h > 8192) return;

    int max_dim = periodic ? SD_COVER_CACHE_MAX_DIM : SD_COVER_MAX_DIM;
    int dst_w = src_w, dst_h = src_h;
    if (src_w >= src_h && src_w > max_dim) {
        dst_w = max_dim;
        dst_h = (int)(((int64_t)src_h * dst_w + src_w / 2) / src_w);
    } else if (src_h > src_w && src_h > max_dim) {
        dst_h = max_dim;
        dst_w = (int)(((int64_t)src_w * dst_h + src_h / 2) / src_h);
    }
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;

    CACHED_ENTRY(void (*)(GLenum, GLint *), p_get_iv, "glGetIntegerv");
    CACHED_ENTRY(GLboolean (*)(GLenum), p_is_en, "glIsEnabled");
    CACHED_ENTRY(void (*)(GLenum), p_en, "glEnable");
    CACHED_ENTRY(void (*)(GLenum), p_dis, "glDisable");
    CACHED_ENTRY(void (*)(GLenum, GLuint), p_bind_fbo, "glBindFramebuffer");
    CACHED_ENTRY(void (*)(GLenum, GLint), p_pixel_store, "glPixelStorei");
    CACHED_ENTRY(void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), p_read_px, "glReadPixels");
    CACHED_ENTRY(EGLBoolean (*)(EGLDisplay, EGLContext, EGLint, EGLint *), p_qctx, "eglQueryContext");
    CACHED_ENTRY_OPT(void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum), p_blit, "glBlitFramebuffer");
    CACHED_ENTRY_OPT(void (*)(GLenum, GLuint), p_bind_buf, "glBindBuffer");
    CACHED_ENTRY_OPT(void (*)(GLenum), p_read_buf, "glReadBuffer");
    CACHED_ENTRY_OPT(void (*)(GLsizei, GLuint *), p_gen_fbo, "glGenFramebuffers");
    CACHED_ENTRY_OPT(void (*)(GLsizei, const GLuint *), p_del_fbo, "glDeleteFramebuffers");
    CACHED_ENTRY_OPT(void (*)(GLsizei, GLuint *), p_gen_rbo, "glGenRenderbuffers");
    CACHED_ENTRY_OPT(void (*)(GLsizei, const GLuint *), p_del_rbo, "glDeleteRenderbuffers");
    CACHED_ENTRY_OPT(void (*)(GLenum, GLuint), p_bind_rbo, "glBindRenderbuffer");
    CACHED_ENTRY_OPT(void (*)(GLenum, GLenum, GLsizei, GLsizei), p_rbo_store, "glRenderbufferStorage");
    CACHED_ENTRY_OPT(void (*)(GLenum, GLenum, GLenum, GLuint), p_fbo_rbo, "glFramebufferRenderbuffer");
    CACHED_ENTRY_OPT(GLenum (*)(GLenum), p_chk_fbo, "glCheckFramebufferStatus");
    if (!p_get_iv || !p_bind_fbo || !p_pixel_store || !p_read_px) return;

    EGLint ctx_ver = 2;
    if (p_qctx) (void)p_qctx(d, g_sd_bound_ctx, 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, &ctx_ver);
    int has_es3 = (ctx_ver >= 3 && p_blit != NULL);

    GLint prev_draw = 0, prev_read = 0, prev_pack_align = 4;
    GLint prev_pbo = 0, prev_row_len = 0, prev_skip_rows = 0, prev_skip_px = 0;
    GLint prev_read_buf = 0, prev_rbo = 0;
    GLboolean prev_scissor = p_is_en ? p_is_en(0x0C11) : 0;

    p_get_iv(0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */, &prev_draw);
    if (has_es3) p_get_iv(0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */, &prev_read);
    else prev_read = prev_draw;
    p_get_iv(0x0D05 /* GL_PACK_ALIGNMENT */, &prev_pack_align);
    if (has_es3) {
        p_get_iv(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */, &prev_pbo);
        p_get_iv(0x0D02 /* GL_PACK_ROW_LENGTH */, &prev_row_len);
        p_get_iv(0x0D03 /* GL_PACK_SKIP_ROWS */, &prev_skip_rows);
        p_get_iv(0x0D04 /* GL_PACK_SKIP_PIXELS */, &prev_skip_px);
    }

    GLuint src_fbo = use_rot ? rot_fbo : 0u;
    if (has_es3) p_bind_fbo(0x8CA8 /* GL_READ_FRAMEBUFFER */, src_fbo);
    else p_bind_fbo(0x8D40 /* GL_FRAMEBUFFER */, src_fbo);

    if (has_es3 && p_read_buf) {
        p_get_iv(0x0C02 /* GL_READ_BUFFER */, &prev_read_buf);
        GLenum want_rb = src_fbo ? 0x8CE0 /* GL_COLOR_ATTACHMENT0 */ : 0x0405 /* GL_BACK */;
        if ((GLenum)prev_read_buf != want_rb) p_read_buf(want_rb);
    }

    GLint samples = 0;
    if (!use_rot) p_get_iv(0x80A9 /* GL_SAMPLES */, &samples);

    int used_blit = 0;
    int read_w = src_w, read_h = src_h;
    uint8_t *raw = NULL;
    GLuint cap_fbo = 0, cap_rbo = 0;
    int cap_cached = 0;

    if (has_es3 && samples <= 1 && (src_w > dst_w || src_h > dst_h) &&
        p_gen_fbo && p_del_fbo && p_gen_rbo && p_del_rbo && p_bind_rbo &&
        p_rbo_store && p_fbo_rbo && p_chk_fbo) {
        if (saved_cap_fbo && saved_cap_ctx == g_sd_bound_ctx &&
            saved_cap_w == dst_w && saved_cap_h == dst_h) {
            cap_fbo = saved_cap_fbo;
            cap_rbo = saved_cap_rbo;
            cap_cached = 1;
            p_bind_fbo(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, cap_fbo);
            if (prev_scissor && p_dis) p_dis(0x0C11);
            p_blit(0, 0, src_w, src_h, 0, 0, dst_w, dst_h, 0x4000 /* GL_COLOR_BUFFER_BIT */, 0x2601 /* GL_LINEAR */);
            if (prev_scissor && p_en) p_en(0x0C11);
            p_bind_fbo(0x8CA8 /* GL_READ_FRAMEBUFFER */, cap_fbo);
            if (p_read_buf) p_read_buf(0x8CE0);
            read_w = dst_w;
            read_h = dst_h;
            used_blit = 1;
        } else {
            p_get_iv(0x8CA7 /* GL_RENDERBUFFER_BINDING */, &prev_rbo);
            p_gen_rbo(1, &cap_rbo);
            p_bind_rbo(0x8D41 /* GL_RENDERBUFFER */, cap_rbo);
            p_rbo_store(0x8D41, 0x8058 /* GL_RGBA8 */, dst_w, dst_h);
            p_gen_fbo(1, &cap_fbo);
            p_bind_fbo(0x8CA9 /* GL_DRAW_FRAMEBUFFER */, cap_fbo);
            p_fbo_rbo(0x8CA9, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x8D41, cap_rbo);
            if (p_chk_fbo(0x8CA9) == 0x8CD5 /* GL_FRAMEBUFFER_COMPLETE */) {
                if (prev_scissor && p_dis) p_dis(0x0C11);
                p_blit(0, 0, src_w, src_h, 0, 0, dst_w, dst_h, 0x4000 /* GL_COLOR_BUFFER_BIT */, 0x2601 /* GL_LINEAR */);
                if (prev_scissor && p_en) p_en(0x0C11);
                p_bind_fbo(0x8CA8 /* GL_READ_FRAMEBUFFER */, cap_fbo);
                if (p_read_buf) p_read_buf(0x8CE0);
                read_w = dst_w;
                read_h = dst_h;
                used_blit = 1;
            }
            p_bind_rbo(0x8D41, (GLuint)prev_rbo);
        }
    }

    raw = malloc((size_t)read_w * (size_t)read_h * 4u);
    uint32_t *argb = raw ? malloc((size_t)dst_w * (size_t)dst_h * 4u) : NULL;
    if (raw && argb) {
        if (prev_pack_align != 4) p_pixel_store(0x0D05, 4);
        if (has_es3) {
            if (prev_pbo && p_bind_buf) p_bind_buf(0x88EB /* GL_PIXEL_PACK_BUFFER */, 0);
            if (prev_row_len) p_pixel_store(0x0D02, 0);
            if (prev_skip_rows) p_pixel_store(0x0D03, 0);
            if (prev_skip_px) p_pixel_store(0x0D04, 0);
        }
        p_read_px(0, 0, read_w, read_h, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, raw);
        if (has_es3) {
            if (prev_skip_px) p_pixel_store(0x0D04, prev_skip_px);
            if (prev_skip_rows) p_pixel_store(0x0D03, prev_skip_rows);
            if (prev_row_len) p_pixel_store(0x0D02, prev_row_len);
            if (prev_pbo && p_bind_buf) p_bind_buf(0x88EB, (GLuint)prev_pbo);
        }
        if (prev_pack_align != 4) p_pixel_store(0x0D05, prev_pack_align);
    }

    if (has_es3 && p_read_buf && !used_blit && prev_read_buf != 0) {
        GLenum want_rb = src_fbo ? 0x8CE0 : 0x0405;
        if ((GLenum)prev_read_buf != want_rb) p_read_buf((GLenum)prev_read_buf);
    }
    if (has_es3 && p_read_buf && used_blit && prev_read_buf != 0) {
        p_bind_fbo(0x8CA8, src_fbo);
        GLenum want_rb = src_fbo ? 0x8CE0 : 0x0405;
        if ((GLenum)prev_read_buf != want_rb) p_read_buf((GLenum)prev_read_buf);
    }
    if (prev_draw == prev_read || !has_es3) {
        p_bind_fbo(0x8D40, (GLuint)prev_draw);
    } else {
        p_bind_fbo(0x8CA9, (GLuint)prev_draw);
        p_bind_fbo(0x8CA8, (GLuint)prev_read);
    }
    if (!cap_cached && cap_fbo) {
        int stored = 0;
        if (used_blit && !is_app_window) {
            GLuint old_fbo = 0, old_rbo = 0;
            EGLContext old_ctx = NULL;
            pthread_mutex_lock(&frames_lock);
            for (struct surface_queue *s = surface_queues; s; s = s->next) {
                if (s->surface == surface) {
                    old_ctx = s->cap_ctx; old_fbo = s->cap_fbo; old_rbo = s->cap_rbo;
                    s->cap_ctx = g_sd_bound_ctx; s->cap_fbo = cap_fbo; s->cap_rbo = cap_rbo;
                    s->cap_w = dst_w; s->cap_h = dst_h;
                    stored = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&frames_lock);
            if (stored && old_ctx == g_sd_bound_ctx) {
                if (old_fbo && p_del_fbo) p_del_fbo(1, &old_fbo);
                if (old_rbo && p_del_rbo) p_del_rbo(1, &old_rbo);
            }
        }
        if (!stored) {
            if (cap_fbo && p_del_fbo) p_del_fbo(1, &cap_fbo);
            if (cap_rbo && p_del_rbo) p_del_rbo(1, &cap_rbo);
        }
    } else if (!cap_cached && cap_rbo && p_del_rbo) {
        p_del_rbo(1, &cap_rbo);
    }

    if (!raw || !argb) {
        free(raw);
        free(argb);
        return;
    }

    int non_black = cover_rgba_to_argb_flip(argb, dst_w, dst_h, raw, read_w, read_h, force_opaque);
    free(raw);

    int saved_non_black = non_black;
    pthread_mutex_lock(&cover_snap_lock);
    if (periodic) {
        struct egl_cover_snap *slot = cover_find_or_alloc_snap_locked(id);
        if (!(slot->valid && g_cover_gen > 0 && slot->gen == g_cover_gen)) {
            free(slot->pixels);
            slot->pixels = argb;
            slot->width = dst_w;
            slot->height = dst_h;
            slot->gen = 0;
            slot->queue_gen = queue_gen;
            slot->swaps_at_capture = swaps;
            slot->non_black = non_black;
            slot->valid = 1;
            argb = NULL;
        }
    } else if (g_cover_gen == want_gen) {
        struct egl_cover_snap *slot = cover_find_or_alloc_snap_locked(id);
        if (require_swapped && !non_black && slot->valid && slot->pixels &&
            slot->queue_gen == queue_gen && slot->non_black) {
            /* Keep prior valid pre-swap frame instead of undefined post-swap black backbuffer. */
            slot->gen = want_gen;
            saved_non_black = 1;
        } else {
            free(slot->pixels);
            slot->pixels = argb;
            slot->width = dst_w;
            slot->height = dst_h;
            slot->gen = want_gen;
            slot->queue_gen = queue_gen;
            slot->swaps_at_capture = swaps;
            slot->non_black = non_black;
            slot->valid = 1;
            argb = NULL;
        }
        for (int i = 0; i < g_cover_target_count; i++) {
            if (g_cover_target_ids[i] == id) g_cover_target_done[i] = 1;
        }
        cover_recompute_active_locked();
        pthread_cond_broadcast(&cover_snap_cond);
    }
    pthread_mutex_unlock(&cover_snap_lock);
    free(argb);
    if (!is_app_window) {
        int64_t now_ns = cover_monotonic_ns();
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *s = surface_queues; s; s = s->next) {
            if (s->surface == surface) {
                s->has_nonblack_snap = saved_non_black;
                if (!periodic) s->last_cover_snap_ns = now_ns;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
    }
    if (!periodic) {
        fprintf(stderr, "SDCOVER=egl_surfaceview|id=%d|src=%dx%d|dst=%dx%d|rot_fbo=%d|blit=%d|opaque=%d\n",
                id, src_w, src_h, dst_w, dst_h, use_rot, used_blit, force_opaque);
    }
}
void sd_egl_notify_resize(void *native_window) {
    if (!native_window) return;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->native_window == native_window) {
            s->swaps_since_reset = 0;
            s->has_nonblack_snap = 0;
            s->last_cover_snap_ns = 0;
        }
    }
    pthread_mutex_unlock(&frames_lock);
}
/* Offscreen (-4w, -4h) subsurfaces never receive compositor frame callbacks.
 * Android's Choreographer already paces UI/RenderThread frames; zero the
 * libhybris Wayland swap interval once the surface is bound on RenderThread so
 * eglSwapBuffers can never block indefinitely on an occluded subsurface. */
static void ensure_nonblocking_swap_interval(EGLDisplay d, EGLSurface surface) {
    if (__builtin_expect(__atomic_load_n(&unzeroed_surface_count, __ATOMIC_ACQUIRE) == 0, 1)) return;
    int need_zero = 0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->surface == surface) {
            if (!s->interval_zeroed) {
                s->interval_zeroed = 1;
                __atomic_fetch_sub(&unzeroed_surface_count, 1, __ATOMIC_RELEASE);
                need_zero = 1;
            }
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    if (need_zero) {
        CACHED_ENTRY(EGLBoolean (*)(EGLDisplay, EGLint), set_interval, "eglSwapInterval");
        if (set_interval) {
            wm_rdlock();
            (void)set_interval(d, 0);
            wm_rdunlock();
        }
    }
}
int64_t sd_hwui_submitted_frames(void *window){int id=hwui_identify?hwui_identify(window):0;if(!id)return -1;pthread_mutex_lock(&frames_lock);struct queue_frames *q=queue_frame(id);int64_t count=q?(int64_t)q->frames:-1;pthread_mutex_unlock(&frames_lock);return count;}
static int submitted(EGLSurface surface,int *id_out,uint64_t *gen_out){
    int found=0;
    pthread_mutex_lock(&frames_lock);
    for(struct surface_queue *s=surface_queues;s;s=s->next){
        if(s->surface==surface){
            struct queue_frames *q=queue_frame(s->id);
            if(q)q->frames++;
            s->swaps_since_reset++;
            if(id_out)*id_out=s->id;
            if(gen_out)*gen_out=s->gen;
            found=1;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    return found;
}
EGLBoolean bionic_eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint *value) {
    if (attribute == EGL_TIMESTAMPS_ANDROID) {
        if (!value) return unsupported(0x300c /* EGL_BAD_PARAMETER */);
        *value = 0;
        return unsupported(0x3004 /* EGL_BAD_ATTRIBUTE */);
    }
    struct mesa_fake_pbuffer *fp = find_mesa_fake_pbuffer(surface);
    if (fp) {
        if (!value) return unsupported(0x300c);
        if (attribute == 0x3057 /* EGL_WIDTH */) { *value = fp->w; return 1; }
        if (attribute == 0x3056 /* EGL_HEIGHT */) { *value = fp->h; return 1; }
        if (attribute == EGL_BUFFER_AGE_EXT) { *value = 0; return 1; }
        if (attribute == 0x3086 /* EGL_RENDER_BUFFER */) { *value = 0x3084 /* EGL_BACK_BUFFER */; return 1; }
        if (attribute == 0x3093 /* EGL_SWAP_BEHAVIOR */) { *value = 0x3095 /* EGL_BUFFER_DESTROYED */; return 1; }
        if (attribute == 0x3028 /* EGL_CONFIG_ID */ && fp->cfg) {
            CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLConfig, EGLint, EGLint *), get_cfg, "eglGetConfigAttrib");
            if (get_cfg && get_cfg(display, fp->cfg, 0x3028, value)) return 1;
        }
        *value = 0;
        return 1;
    }
    struct mesa_tex_surface *m = find_mesa_tex(surface);
    if (m) {
        if (!value) return unsupported(0x300c);
        if (attribute == 0x3057 /* EGL_WIDTH */ || attribute == 0x3056 /* EGL_HEIGHT */) {
            int w = 0, h = 0;
            mesa_tex_query_win_size(m->win, &w, &h);
            *value = (attribute == 0x3057) ? w : h;
            return 1;
        }
        if (attribute == EGL_BUFFER_AGE_EXT) {
            *value = 0;
            return 1;
        }
        CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLSurface, EGLint, EGLint *), query_pb, "eglQuerySurface");
        return query_pb ? query_pb(display, m->pbuf, attribute, value) : unsupported(0x3001);
    }
    if (is_texture_surface(surface)) {
        EGLBoolean(*vfn)(EGLDisplay, EGLSurface, EGLint, EGLint *) = vendor_egl_entry("eglQuerySurface");
        if (vfn) return vfn(display, surface, attribute, value);
    }
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLSurface, EGLint, EGLint *), query, "eglQuerySurface");
    if (!query) return unsupported(0x3001);
    int qid = 0, q_rot_mode = 0, q_rot_lw = 0, q_rot_lh = 0;
    if (attribute == 0x3057 || attribute == 0x3056 || attribute == EGL_BUFFER_AGE_EXT) {
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *queue = surface_queues; queue; queue = queue->next) {
            if (queue->surface == surface) {
                qid = queue->id;
                q_rot_mode = queue->rot_mode;
                q_rot_lw = queue->rot_lw;
                q_rot_lh = queue->rot_lh;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
    }
    if (qid > 0 && value) {
        int lw = 0, lh = 0, pw = 0, ph = 0, rot = 0;
        if (rot_query_geometry(qid, &lw, &lh, &pw, &ph, &rot) == 0) {
            int want_rot = (rot == 1 || rot == 3);
            if (g_sd_bound_ctx != NULL && surface == g_sd_bound_draw) {
                int need_sync = want_rot
                    ? (g_sd_rot_fbo == 0 || q_rot_mode != rot || q_rot_lw != lw || q_rot_lh != lh)
                    : (g_sd_rot_fbo != 0 || q_rot_mode != 0);
                if (need_sync) {
                    rot_sync_current_surface(surface, g_sd_bound_ctx);
                }
            }
            if (want_rot) {
                if (attribute == 0x3057) { *value = lw; return 1; }
                if (attribute == 0x3056) { *value = lh; return 1; }
                if (attribute == EGL_BUFFER_AGE_EXT) { *value = 0; return 1; }
            }
        }
    }
    wm_rdlock();
    EGLBoolean result = query(display, surface, attribute, value);
    wm_rdunlock();
    if (result && value && attribute == EGL_BUFFER_AGE_EXT && has_hybris_egl()) {
        /* libhybris WaylandNativeWindow::dequeueBuffer() scans m_bufList from
         * the front (picking the first slot with busy == 0 && young != 1)
         * rather than strictly rotating slots FIFO, and upstream reports a
         * fixed age of 2. Under swap interval 0, superseded commits or
         * out-of-order releases can let two slots ping-pong while the third
         * ages past 3 frames (or remains uninitialized). Per EGL_EXT_buffer_age,
         * reporting an age smaller than the true buffer age causes HWUI partial
         * damage + eglSetDamageRegionKHR to preserve stale/black tiles outside
         * the dirty rect (1-frame UI flicker). Default to 0 (safe full-frame
         * redraw) on libhybris unless explicitly opted in via
         * SAILDROID_ENABLE_HYBRIS_BUFFER_AGE=1. */
        static int allow_age = -1;
        int enable_age = __atomic_load_n(&allow_age, __ATOMIC_RELAXED);
        if (__builtin_expect(enable_age < 0, 0)) {
            const char *en = getenv("SAILDROID_ENABLE_HYBRIS_BUFFER_AGE");
            const char *dis = getenv("SAILDROID_DISABLE_BUFFER_AGE");
            enable_age = (en && en[0] == '1' && !(dis && dis[0] == '1')) ? 1 : 0;
            __atomic_store_n(&allow_age, enable_age, __ATOMIC_RELAXED);
        }
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *queue = surface_queues; queue; queue = queue->next) {
            if (queue->surface == surface) {
                *value = (enable_age && queue->swaps_since_reset >= 3) ? 3 : 0;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
    }
    return result;
}
EGLBoolean bionic_eglSurfaceAttrib(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint value) {
    if (attribute == EGL_TIMESTAMPS_ANDROID) {
        if (value == 0) return 1;
        return unsupported(0x3004 /* EGL_BAD_ATTRIBUTE */);
    }
    if (find_mesa_fake_pbuffer(surface)) return 1;
    struct mesa_tex_surface *m = find_mesa_tex(surface);
    if (m) {
        if (attribute == 0x3093 /* EGL_SWAP_BEHAVIOR */) {
            /* Pbuffer -> DMA-BUF blit always produces complete frames; HWUI's
             * EGL_BUFFER_DESTROYED hint is inherently satisfied. */
            return 1;
        }
        CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLSurface, EGLint, EGLint), fn_pb, "eglSurfaceAttrib");
        return fn_pb ? fn_pb(display, m->pbuf, attribute, value) : unsupported(0x3001);
    }
    if (is_texture_surface(surface)) {
        EGLBoolean(*vfn)(EGLDisplay, EGLSurface, EGLint, EGLint) = vendor_egl_entry("eglSurfaceAttrib");
        if (vfn) return vfn(display, surface, attribute, value);
    }
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLSurface, EGLint, EGLint), fn, "eglSurfaceAttrib");
    if (!fn) return unsupported(0x3001);
    wm_rdlock();
    EGLBoolean result = fn(display, surface, attribute, value);
    wm_rdunlock();
    return result;
}
EGLBoolean sd_egl_host_destroy_surface(EGLDisplay display,EGLSurface surface){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface),fn,"eglDestroySurface");
    if(!fn)return unsupported(0x3001);
    wm_wrlock();
    EGLBoolean result=fn(display,surface);
    wm_wrunlock();
    return result;
}
EGLBoolean bionic_eglDestroySurface(EGLDisplay display,EGLSurface surface){
    if(take_mesa_fake_pbuffer(surface)){
        if(g_sd_bound_draw==surface)g_sd_bound_draw=NULL;
        if(g_sd_bound_read==surface)g_sd_bound_read=NULL;
        return 1;
    }
    if(find_mesa_tex(surface)){
        return mesa_tex_destroy(display,surface);
    }
    if(take_texture_surface(surface)){
        /* BufferQueue/SurfaceTexture EGLSurfaces bypass libhybris's Wayland
         * surface map. Destroying them directly via vendor EGL without holding
         * window_mappings prevents AB-BA deadlocks with BufferQueueCore::mMutex. */
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface)=vendor_egl_entry("eglDestroySurface");
        if(vfn)return vfn(display,surface);
    }
    if(__builtin_expect(__atomic_load_n(&g_cover_req_active,__ATOMIC_RELAXED)!=0,0)&&
       g_sd_bound_ctx!=NULL&&surface==g_sd_bound_draw){
        egl_capture_cover_if_needed(display,surface,1);
    }
    int found=0,id=0;
    uint64_t gen=0;
    EGLContext rot_ctx=NULL,cap_ctx=NULL;
    GLuint rot_fbo=0,rot_tex=0,rot_rbo=0,rot_prog=0,rot_vbo=0,rot_vao=0,cap_fbo=0,cap_rbo=0;
    pthread_mutex_lock(&frames_lock);
    struct surface_queue **at=&surface_queues;
    while(*at){
        if((*at)->surface==surface){
            struct surface_queue *old=*at;
            *at=old->next;
            if(!old->interval_zeroed)__atomic_fetch_sub(&unzeroed_surface_count,1,__ATOMIC_RELEASE);
            if(!old->is_app_window)__atomic_fetch_sub(&g_egl_subsurface_count,1,__ATOMIC_RELEASE);
            id=old->id;
            gen=old->gen;
            rot_ctx=old->rot_ctx;
            rot_fbo=old->rot_fbo;
            rot_tex=old->rot_tex;
            rot_rbo=old->rot_rbo;
            rot_prog=old->rot_prog;
            rot_vbo=old->rot_vbo;
            rot_vao=old->rot_vao;
            cap_ctx=old->cap_ctx;
            cap_fbo=old->cap_fbo;
            cap_rbo=old->cap_rbo;
            found=1;
            free(old);
            break;
        }
        at=&(*at)->next;
    }
    pthread_mutex_unlock(&frames_lock);
    if(rot_fbo&&g_sd_rot_fbo==rot_fbo)g_sd_rot_fbo=0;
    if(rot_ctx&&rot_ctx==g_sd_bound_ctx){
        rot_delete_gl_resources(rot_fbo,rot_tex,rot_rbo,rot_prog,rot_vbo,rot_vao);
    }
    if(cap_ctx&&cap_ctx==g_sd_bound_ctx&&(cap_fbo||cap_rbo)){
        rot_delete_gl_resources(cap_fbo,0,cap_rbo,0,0,0);
    }
    if(!has_hybris_egl()){
        mesa_drain_before_surface_change();
        if(g_sd_bound_draw==surface)g_sd_bound_draw=NULL;
    }
    if(found&&hwui_release){
        hwui_release(id,gen,display,surface,sd_egl_host_destroy_surface);
        return 1;
    }
    return sd_egl_host_destroy_surface(display,surface);
}
EGLSurface bionic_eglCreateWindowSurface(EGLDisplay d,EGLConfig c,void *window,const EGLint *attrs){
    int id=hwui_identify?hwui_identify(window):0;
    uint64_t gen=0;
    void *native=NULL;
    if(id){
        if(hwui_window_acquire)native=hwui_window_acquire(id,&gen);
        else if(hwui_window)native=hwui_window(id);
    }
    if(!native){
        if(!has_hybris_egl()){
            EGLSurface ms = mesa_tex_create(d, c, window);
            if(ms) return ms;
            unsupported(0x300b); return NULL;
        }
        CACHED_DLSYM(void*(*)(void*,void*,void*,const int*),texture_create,"sd_texture_egl_create_window");
        if(texture_create){
            EGLSurface ts=texture_create(d,c,window,attrs);
            if(ts)remember_texture_surface(ts);
            return ts;
        }
        unsupported(0x300b);return NULL;
    }
    EGLint alpha_size = 8;
    CACHED_ENTRY(EGLBoolean (*)(EGLDisplay, EGLConfig, EGLint, EGLint *), get_cfg_attr, "eglGetConfigAttrib");
    if (get_cfg_attr && c) {
        EGLint queried = 0;
        if (get_cfg_attr(d, c, 0x3021 /* EGL_ALPHA_SIZE */, &queried)) alpha_size = queried;
    }
    EGLSurface result=sd_egl_host_create_window(d,c,native,attrs);
    if (result && !remember_queue(result, native, id, gen, alpha_size)) {
        sd_egl_host_destroy_surface(d, result);
        unsupported(0x3003);
        result = NULL;
    }
    fprintf(stderr,"SDHWUI=egl_window_surface|id=%d|gen=%llu|result=%p|queue=%s|alpha_bits=%d|cpu_readback=0\n",
            id,(unsigned long long)gen,result,has_hybris_egl()?"libhybris":"mesa-wayland",alpha_size);
    return result;
}
/* Raw native-window entry for the owned parent backdrop too. Keeping every
 * window mapping operation on this gate also covers its initial/last buffer. */
EGLSurface sd_egl_host_create_window(EGLDisplay d,EGLConfig c,void *window,const EGLint *attrs){
    CACHED_ENTRY(EGLSurface(*)(EGLDisplay,EGLConfig,void*,const EGLint*),fn,"eglCreateWindowSurface");
    if(!fn){unsupported(0x3001);return NULL;}
    wm_wrlock();EGLSurface result=fn(d,c,window,attrs);wm_wrunlock();return result;
}
EGLBoolean sd_egl_host_swap(EGLDisplay d,EGLSurface surface){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface), fn, "eglSwapBuffers");
    if(!fn)return unsupported(0x3001);
    ensure_nonblocking_swap_interval(d,surface);
    wm_rdlock();EGLBoolean result=fn(d,surface);wm_rdunlock();return result;
}
EGLBoolean bionic_eglSwapInterval(EGLDisplay d,EGLint interval){
    CACHED_ENTRY(EGLSurface(*)(EGLint), get_surface, "eglGetCurrentSurface");
    EGLSurface current = get_surface ? get_surface(0x3059) : NULL; /* EGL_DRAW */
    if(current && !has_hybris_egl() && find_mesa_tex_by_pbuf(current))return 1;
    if(current && is_texture_surface(current)){
        EGLBoolean(*vfn)(EGLDisplay,EGLint)=vendor_egl_entry("eglSwapInterval");
        if(vfn)return vfn(d,interval);
    }
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLint), fn, "eglSwapInterval");
    if(!fn)return unsupported(0x3001);
    if(interval>0 && current){
        int tracked=0;
        pthread_mutex_lock(&frames_lock);
        for(struct surface_queue *s=surface_queues;s;s=s->next){
            if(s->surface==current){
                tracked=1;
                if(!s->interval_zeroed){
                    s->interval_zeroed=1;
                    __atomic_fetch_sub(&unzeroed_surface_count,1,__ATOMIC_RELEASE);
                }
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
        if(tracked)interval=0;
    }
    wm_rdlock();EGLBoolean result=fn(d,interval);wm_rdunlock();return result;
}
EGLSurface bionic_eglCreatePlatformWindowSurface(EGLDisplay d,EGLConfig c,void *window,const EGLAttrib *attrs){(void)d;(void)c;(void)window;(void)attrs;unsupported(0x300b);return NULL;}
EGLClientBuffer bionic_eglGetNativeClientBufferANDROID(const void *buffer){
    CACHED_DLSYM(void*(*)(void*),convert,"sd_texture_native_client_buffer");
    void*result=convert?convert((void*)buffer):NULL;
    if(!result){
        static _Atomic int logged_ncb;
        if(__atomic_fetch_add(&logged_ncb,1,__ATOMIC_RELAXED)<16){
            fprintf(stderr,"SDEGL=native_client_buffer_failed|has_convert=%d\n",convert!=NULL);
        }
        unsupported(0x300c);
    }
    return result;
}

#define EGL_FORWARD(result,name,decl,args,failure) result bionic_##name decl {CACHED_ENTRY_OPT(result(*)decl, fn, #name);if(!fn){unsupported(0x3009);return failure;}return fn args;}
EGL_FORWARD(EGLSync,eglCreateSyncKHR,(EGLDisplay d,EGLenum type,const EGLint *attrs),(d,type,attrs),NULL)
EGL_FORWARD(EGLBoolean,eglDestroySyncKHR,(EGLDisplay d,EGLSync sync),(d,sync),0)
EGL_FORWARD(EGLint,eglClientWaitSyncKHR,(EGLDisplay d,EGLSync sync,EGLint flags,EGLTime timeout),(d,sync,flags,timeout),0)
EGL_FORWARD(EGLBoolean,eglWaitSyncKHR,(EGLDisplay d,EGLSync sync,EGLint flags),(d,sync,flags),0)
EGL_FORWARD(EGLBoolean,eglDestroyImageKHR,(EGLDisplay d,EGLImage image),(d,image),0)
EGL_FORWARD(EGLint,eglDupNativeFenceFDANDROID,(EGLDisplay d,EGLSync sync),(d,sync),-1)
EGLBoolean bionic_eglSetDamageRegionKHR(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count){
    if(find_mesa_fake_pbuffer(surface))return 1;
    if(find_mesa_tex(surface))return 1;
    if(g_sd_rot_fbo!=0&&surface==g_sd_bound_draw)return 1;
    if(is_texture_surface(surface)){
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface,const EGLint*,EGLint)=vendor_egl_entry("eglSetDamageRegionKHR");
        if(vfn)return vfn(d,surface,rects,count);
    }
    int qid=0;
    pthread_mutex_lock(&frames_lock);
    for(struct surface_queue *q=surface_queues;q;q=q->next){
        if(q->surface==surface){qid=q->id;break;}
    }
    pthread_mutex_unlock(&frames_lock);
    if(qid>0){
        int lw=0,lh=0,pw=0,ph=0,rot=0;
        if(rot_query_geometry(qid,&lw,&lh,&pw,&ph,&rot)==0&&(rot==1||rot==3)){
            if(g_sd_bound_ctx!=NULL&&surface==g_sd_bound_draw){
                rot_sync_current_surface(surface,g_sd_bound_ctx);
            }
            return 1;
        }
    }
    CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSurface,const EGLint*,EGLint),fn,"eglSetDamageRegionKHR");
    if(!fn){unsupported(0x3009);return 0;}
    wm_rdlock();
    EGLBoolean result=fn(d,surface,rects,count);
    wm_rdunlock();
    if(!result&&qid>0){
        CACHED_ENTRY(EGLint(*)(void),get_err,"eglGetError");
        EGLint err=get_err?get_err():0;
        if(err==0x3002 /* EGL_BAD_ACCESS */){
            static int bad_access_logs=0;
            if(__atomic_fetch_add(&bad_access_logs,1,__ATOMIC_RELAXED)<8){
                fprintf(stderr,"SDHWUI=damage_region_fallback|id=%d|err=EGL_BAD_ACCESS\n",qid);
            }
            return 1;
        }
        if(err)egl_error=err;
    }
    return result;
}
static void trace_swap_begin(EGLSurface surface) {
    if (!hwui_swap_timing_enabled || !hwui_swap_timing_enabled()) return;

    int id=0;
    uint64_t generation=0;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *queue=surface_queues;queue;queue=queue->next) {
        if (queue->surface==surface) {
            id=queue->id;
            generation=queue->gen;
            break;
        }
    }
    pthread_mutex_unlock(&frames_lock);
    hwui_swap_started(id,generation);
}

static EGLBoolean hwui_swapped(EGLSurface surface,EGLBoolean result) {
    if(result){
        int id=0;uint64_t gen=0;
        int tracked=submitted(surface,&id,&gen);
        if(tracked&&hwui_presented_gen)hwui_presented_gen(id,gen);
        else if(hwui_presented)hwui_presented();
    }
    static unsigned count;
    if(hwui_window && (count<3 || !result)) {
        const unsigned char *(*renderer)(GLenum)=gl_has_current_context()?entry("glGetString"):NULL;
        fprintf(stderr,"SDHWUI=gpu_swap|count=%u|success=%u|renderer=%s|cpu_readback=0\n",
            ++count,result,renderer?(const char*)renderer(0x1f01):"unavailable");
    }
    return result;
}
EGLBoolean bionic_eglSwapBuffers(EGLDisplay d,EGLSurface surface) {
    if(find_mesa_fake_pbuffer(surface))return 1;
    struct mesa_tex_surface *m = find_mesa_tex(surface);
    if(m)return mesa_tex_swap(d,m);
    if(is_texture_surface(surface)){
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface)=vendor_egl_entry("eglSwapBuffers");
        if(vfn)return vfn(d,surface);
    }
    trace_swap_begin(surface);
    if(__builtin_expect(__atomic_load_n(&g_cover_req_active,__ATOMIC_RELAXED)!=0||
                        __atomic_load_n(&g_egl_subsurface_count,__ATOMIC_RELAXED)>0,0)){
        egl_capture_cover_if_needed(d,surface,0);
    }
    if (!rot_blit_before_swap(d,surface)) {
        opaque_alpha_fix_before_swap(d,surface);
    }
    EGLBoolean res=hwui_swapped(surface,sd_egl_host_swap(d,surface));
    if(res&&g_sd_bound_ctx&&surface==g_sd_bound_draw)rot_sync_current_surface(surface,g_sd_bound_ctx);
    return res;
}
EGLBoolean bionic_eglSwapBuffersWithDamageKHR(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count) {
    if(find_mesa_fake_pbuffer(surface))return 1;
    struct mesa_tex_surface *m = find_mesa_tex(surface);
    if(m)return mesa_tex_swap(d,m);
    if(is_texture_surface(surface)){
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface,const EGLint*,EGLint)=vendor_egl_entry("eglSwapBuffersWithDamageKHR");
        if(vfn)return vfn(d,surface,rects,count);
        EGLBoolean(*vs)(EGLDisplay,EGLSurface)=vendor_egl_entry("eglSwapBuffers");
        if(vs)return vs(d,surface);
    }
    if(__builtin_expect(__atomic_load_n(&g_cover_req_active,__ATOMIC_RELAXED)!=0||
                        __atomic_load_n(&g_egl_subsurface_count,__ATOMIC_RELAXED)>0,0)){
        egl_capture_cover_if_needed(d,surface,0);
    }
    int rotated=rot_blit_before_swap(d,surface);
    if(rotated){
        trace_swap_begin(surface);
        EGLBoolean res=hwui_swapped(surface,sd_egl_host_swap(d,surface));
        if(res&&g_sd_bound_ctx&&surface==g_sd_bound_draw)rot_sync_current_surface(surface,g_sd_bound_ctx);
        return res;
    }
    opaque_alpha_fix_before_swap(d,surface);
    /* libhybris wraps EXT to run Wayland prepareSwap/finishSwap, but its KHR
     * lookup returns the vendor function. Calling that bypasses wl_surface
     * attach/commit and exhausts all three GPU buffers. Route the equivalent
     * KHR contract through its platform-aware EXT wrapper. */
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,const EGLint*,EGLint), fn, "eglSwapBuffersWithDamageEXT");
    if(!fn)return bionic_eglSwapBuffers(d,surface);
    trace_swap_begin(surface);
    ensure_nonblocking_swap_interval(d,surface);
    wm_rdlock();EGLBoolean result=fn(d,surface,rects,count);wm_rdunlock();
    EGLBoolean res=hwui_swapped(surface,result);
    if(res&&g_sd_bound_ctx&&surface==g_sd_bound_draw)rot_sync_current_surface(surface,g_sd_bound_ctx);
    return res;
}
EGLBoolean bionic_eglSwapBuffersWithDamageEXT(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count){return bionic_eglSwapBuffersWithDamageKHR(d,surface,rects,count);}
EGLBoolean bionic_eglPresentationTimeANDROID(EGLDisplay d,EGLSurface surface,int64_t time){
    if(find_mesa_tex(surface))return 1;
    if(is_texture_surface(surface)){
        EGLBoolean(*vfn)(EGLDisplay,EGLSurface,int64_t)=vendor_egl_entry("eglPresentationTimeANDROID");
        if(vfn)return vfn(d,surface,time);
    }
    CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSurface,int64_t),fn,"eglPresentationTimeANDROID");
    if(!fn){unsupported(0x3009);return 0;}
    wm_rdlock();
    EGLBoolean result=fn(d,surface,time);
    wm_rdunlock();
    return result;
}
static void log_egl_create_image_fail(const char *reason, EGLenum target, int capture_err) {
    static _Atomic int logged_img_fail;
    if (__atomic_fetch_add(&logged_img_fail, 1, __ATOMIC_RELAXED) < 16) {
        EGLint err = capture_err ? 0 : 0x300c;
        if (capture_err) {
            CACHED_ENTRY_OPT(EGLint(*)(void), get_err, "eglGetError");
            if (get_err) {
                err = get_err();
                if (err != 0x3000) unsupported(err);
            }
        }
        fprintf(stderr, "SDEGL=create_image_failed|target=0x%x|reason=%s|err=0x%x\n",
                (unsigned)target, reason, (unsigned)err);
    }
}
EGLImage bionic_eglCreateImageKHR(EGLDisplay d,EGLContext context,EGLenum target,EGLClientBuffer buffer,const EGLint *attrs){
    if(target==0x3140){
        CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");
        if(!native_image||!native_image(buffer)){log_egl_create_image_fail(native_image?"unowned-buffer":"no-native-image",target,0);unsupported(0x300c);return NULL;}
        if(!has_hybris_egl()){
            EGLImage img = mesa_create_dmabuf_image(d, buffer);
            if(!img){log_egl_create_image_fail("mesa-dmabuf",target,0);unsupported(0x300c);}
            return img;
        }
    }
    CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLint*),fn,"eglCreateImageKHR");
    if(!fn){unsupported(0x3009);return NULL;}
    EGLImage img=fn(d,context,target,buffer,attrs);
    if(!img&&target==0x3140)log_egl_create_image_fail("vendor-null",target,1);
    return img;
}
/* Host-internal zero-copy EGLImage creation for trusted native buffers (such as
 * droidmedia hardware decoder DroidMediaBuffer ANativeWindowBuffers) on
 * libhybris hosts where the buffer is not owned by sd_texture's allocator. */
EGLImage sd_egl_host_create_native_image(EGLDisplay d,void *native_buffer){
    if(!has_hybris_egl()||!native_buffer)return NULL;
    CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLint*),fn,"eglCreateImageKHR");
    return fn?fn(d,NULL,0x3140 /* EGL_NATIVE_BUFFER_ANDROID */,native_buffer,NULL):NULL;
}
EGLImage sd_egl_host_create_native_image_preserved(EGLDisplay d,void *native_buffer){
    if(!has_hybris_egl()||!native_buffer)return NULL;
    CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLint*),fn,"eglCreateImageKHR");
    if(!fn)return NULL;
    static const EGLint attrs[]={0x30D2 /* EGL_IMAGE_PRESERVED_KHR */,1,0x3038 /* EGL_NONE */};
    return fn(d,NULL,0x3140 /* EGL_NATIVE_BUFFER_ANDROID */,native_buffer,attrs);
}
EGLBoolean sd_egl_host_destroy_image(EGLDisplay d,EGLImage image){
    if(!image)return 1;
    CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLImage),fn,"eglDestroyImageKHR");
    return fn?fn(d,image):0;
}
static int narrow(const EGLAttrib *attrs,EGLint *out){if(!attrs){out[0]=0x3038;return 1;}for(size_t i=0;i<510;i+=2){if(attrs[i]==0x3038){out[i]=0x3038;return 1;}if(attrs[i]<INT_MIN||attrs[i]>INT_MAX||attrs[i+1]<INT_MIN||attrs[i+1]>INT_MAX){unsupported(0x3004);return 0;}out[i]=(EGLint)attrs[i];out[i+1]=(EGLint)attrs[i+1];}unsupported(0x3004);return 0;}
EGLSync bionic_eglCreateSync(EGLDisplay d,EGLenum type,const EGLAttrib *attrs){CACHED_ENTRY_OPT(EGLSync(*)(EGLDisplay,EGLenum,const EGLAttrib*),fn,"eglCreateSync");if(fn)return fn(d,type,attrs);EGLint copy[512];return narrow(attrs,copy)?bionic_eglCreateSyncKHR(d,type,copy):NULL;}
EGLBoolean bionic_eglDestroySync(EGLDisplay d,EGLSync sync){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync),fn,"eglDestroySync");return fn?fn(d,sync):bionic_eglDestroySyncKHR(d,sync);}
EGLint bionic_eglClientWaitSync(EGLDisplay d,EGLSync sync,EGLint flags,EGLTime timeout){CACHED_ENTRY_OPT(EGLint(*)(EGLDisplay,EGLSync,EGLint,EGLTime),fn,"eglClientWaitSync");return fn?fn(d,sync,flags,timeout):bionic_eglClientWaitSyncKHR(d,sync,flags,timeout);}
EGLBoolean bionic_eglWaitSync(EGLDisplay d,EGLSync sync,EGLint flags){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint),fn,"eglWaitSync");return fn?fn(d,sync,flags):bionic_eglWaitSyncKHR(d,sync,flags);}
EGLImage bionic_eglCreateImage(EGLDisplay d,EGLContext context,EGLenum target,EGLClientBuffer buffer,const EGLAttrib *attrs){
    if(target==0x3140){
        CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");
        if(!native_image||!native_image(buffer)){log_egl_create_image_fail(native_image?"unowned-buffer":"no-native-image",target,0);unsupported(0x300c);return NULL;}
        if(!has_hybris_egl()){
            EGLImage img = mesa_create_dmabuf_image(d, buffer);
            if(!img){log_egl_create_image_fail("mesa-dmabuf",target,0);unsupported(0x300c);}
            return img;
        }
    }
    CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLAttrib*),fn,"eglCreateImage");
    if(fn){
        EGLImage img=fn(d,context,target,buffer,attrs);
        if(!img&&target==0x3140)log_egl_create_image_fail("vendor-null",target,1);
        return img;
    }
    EGLint copy[512];return narrow(attrs,copy)?bionic_eglCreateImageKHR(d,context,target,buffer,copy):NULL;
}
EGLBoolean bionic_eglDestroyImage(EGLDisplay d,EGLImage image){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLImage),fn,"eglDestroyImage");return fn?fn(d,image):bionic_eglDestroyImageKHR(d,image);}
EGLBoolean bionic_eglGetSyncAttrib(EGLDisplay d,EGLSync sync,EGLint attr,EGLAttrib *value){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint,EGLAttrib*),fn,"eglGetSyncAttrib");if(fn)return fn(d,sync,attr,value);CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint,EGLint*),khr,"eglGetSyncAttribKHR");if(!khr)return unsupported(0x3009);EGLint small;EGLBoolean result=khr(d,sync,attr,&small);if(result&&value)*value=small;return result;}

/* Normalize Mesa/Zink/Turnip OpenGL ES identification strings on non-hybris
 * hosts to reflect the underlying hardware GPU (e.g. Qualcomm Adreno) rather
 * than exposing "Mesa" / "zink Vulkan ... (MESA_TURNIP)", which Android apps
 * and anti-fraud/risk SDKs treat as a virtualized/cloud-phone GL stack.
 * Libhybris hosts bypass this completely (has_hybris_egl() == 1). */
static pthread_mutex_t g_mesa_gl_norm_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_mesa_gl_norm_state = 0; /* 0=init, 1=passthrough, 2=normalized */
static char g_mesa_norm_vendor[128];
static char g_mesa_norm_renderer[128];
static char g_mesa_norm_version[128];
static char g_mesa_norm_glsl[128];

static void sd_copy_clean_gpu_token(const char *src, char *dst, size_t cap) {
    size_t out = 0;
    int depth = 0;
    for (const char *p = src; *p && out + 1 < cap; ++p) {
        if (*p == '(') {
            if (!strncmp(p + 1, "MESA", 4) || !strncmp(p + 1, "Mesa", 4) ||
                !strncmp(p + 1, "Turnip", 6) || !strncmp(p + 1, "turnip", 6) ||
                !strncmp(p + 1, "zink", 4) || !strncmp(p + 1, "Zink", 4) ||
                !strncmp(p + 1, "LLVM", 4) || !strncmp(p + 1, "VK", 2)) {
                break;
            }
            depth++;
            dst[out++] = *p;
        } else if (*p == ')') {
            if (depth == 0) break;
            depth--;
            dst[out++] = *p;
        } else {
            dst[out++] = *p;
        }
    }
    while (out > 0 && (dst[out - 1] == ' ' || dst[out - 1] == '\t' || dst[out - 1] == ',')) {
        out--;
    }
    dst[out] = '\0';
}

static void sd_strip_mesa_suffix(const char *src, char *dst, size_t cap) {
    if (!src) { dst[0] = '\0'; return; }
    const char *cut = strstr(src, " Mesa");
    if (!cut) cut = strstr(src, " (Mesa");
    if (!cut) cut = strstr(src, " zink");
    size_t n = cut ? (size_t)(cut - src) : strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) n--;
    dst[n] = '\0';
}

static int sd_gl_string_looks_mesa(GLenum name, const char *s) {
    if (!s || !s[0]) return 0;
    if (name == 0x1F00) {
        return !strncmp(s, "Mesa", 4) || !strncmp(s, "freedreno", 9) ||
               !strncmp(s, "Panfrost", 8) || !strncmp(s, "VMware", 6);
    }
    if (name == 0x1F01) {
        return strstr(s, "zink") != NULL || strstr(s, "Turnip") != NULL ||
               strstr(s, "MESA") != NULL || strstr(s, "Mesa") != NULL ||
               strstr(s, "llvmpipe") != NULL;
    }
    return strstr(s, "Mesa") != NULL || strstr(s, "zink") != NULL;
}

static const GLubyte *sd_normalize_mesa_gl_string(GLenum name, const GLubyte *raw,
                                                  const GLubyte *(*raw_fn)(GLenum)) {
    if (!raw || has_hybris_egl()) return raw;
    if (name != 0x1F00 && name != 0x1F01 && name != 0x1F02 && name != 0x8B8C) {
        return raw;
    }
    int st = __atomic_load_n(&g_mesa_gl_norm_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st == 0, 0)) {
        if (!sd_gl_string_looks_mesa(name, (const char *)raw)) {
            return raw;
        }
        pthread_mutex_lock(&g_mesa_gl_norm_lock);
        st = __atomic_load_n(&g_mesa_gl_norm_state, __ATOMIC_RELAXED);
        if (st == 0) {
            const char *rv = (name == 0x1F00) ? (const char *)raw : (const char *)raw_fn(0x1F00);
            const char *rr = (name == 0x1F01) ? (const char *)raw : (const char *)raw_fn(0x1F01);
            const char *rver = (name == 0x1F02) ? (const char *)raw : (const char *)raw_fn(0x1F02);
            const char *rglsl = (name == 0x8B8C) ? (const char *)raw : (const char *)raw_fn(0x8B8C);
            int is_qualcomm = 0;
            const char *tok = NULL;
            if (rr && (tok = strstr(rr, "Adreno")) != NULL) {
                snprintf(g_mesa_norm_vendor, sizeof(g_mesa_norm_vendor), "Qualcomm");
                sd_copy_clean_gpu_token(tok, g_mesa_norm_renderer, sizeof(g_mesa_norm_renderer));
                is_qualcomm = 1;
            } else if (rr && (tok = strstr(rr, "FD")) != NULL &&
                       tok[2] >= '0' && tok[2] <= '9' &&
                       tok[3] >= '0' && tok[3] <= '9' &&
                       tok[4] >= '0' && tok[4] <= '9') {
                snprintf(g_mesa_norm_vendor, sizeof(g_mesa_norm_vendor), "Qualcomm");
                snprintf(g_mesa_norm_renderer, sizeof(g_mesa_norm_renderer),
                         "Adreno (TM) %.3s", tok + 2);
                is_qualcomm = 1;
            } else if (rr && (tok = strstr(rr, "Mali")) != NULL) {
                snprintf(g_mesa_norm_vendor, sizeof(g_mesa_norm_vendor), "ARM");
                sd_copy_clean_gpu_token(tok, g_mesa_norm_renderer, sizeof(g_mesa_norm_renderer));
            } else if (rr && (tok = strstr(rr, "PowerVR")) != NULL) {
                snprintf(g_mesa_norm_vendor, sizeof(g_mesa_norm_vendor), "Imagination Technologies");
                sd_copy_clean_gpu_token(tok, g_mesa_norm_renderer, sizeof(g_mesa_norm_renderer));
            } else if (rr && (tok = strstr(rr, "Xclipse")) != NULL) {
                snprintf(g_mesa_norm_vendor, sizeof(g_mesa_norm_vendor), "Samsung Electronics Co., Ltd.");
                sd_copy_clean_gpu_token(tok, g_mesa_norm_renderer, sizeof(g_mesa_norm_renderer));
            }
            if (rver) {
                char base_ver[96];
                sd_strip_mesa_suffix(rver, base_ver, sizeof(base_ver));
                if (base_ver[0]) {
                    if (is_qualcomm && !strstr(base_ver, "V@")) {
                        snprintf(g_mesa_norm_version, sizeof(g_mesa_norm_version),
                                 "%s V@0615.0", base_ver);
                    } else {
                        snprintf(g_mesa_norm_version, sizeof(g_mesa_norm_version),
                                 "%s", base_ver);
                    }
                }
            }
            if (rglsl) {
                sd_strip_mesa_suffix(rglsl, g_mesa_norm_glsl, sizeof(g_mesa_norm_glsl));
            }
            st = (g_mesa_norm_vendor[0] || g_mesa_norm_renderer[0] ||
                  g_mesa_norm_version[0] || g_mesa_norm_glsl[0]) ? 2 : 1;
            if (st == 2) {
                fprintf(stderr, "SDGLES=normalized|vendor=%s|renderer=%s|version=%s\n",
                        g_mesa_norm_vendor[0] ? g_mesa_norm_vendor : (rv ? rv : ""),
                        g_mesa_norm_renderer[0] ? g_mesa_norm_renderer : (rr ? rr : ""),
                        g_mesa_norm_version[0] ? g_mesa_norm_version : (rver ? rver : ""));
            }
            __atomic_store_n(&g_mesa_gl_norm_state, st, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_mesa_gl_norm_lock);
    }
    if (st != 2) return raw;
    if (name == 0x1F00 && g_mesa_norm_vendor[0]) return (const GLubyte *)g_mesa_norm_vendor;
    if (name == 0x1F01 && g_mesa_norm_renderer[0]) return (const GLubyte *)g_mesa_norm_renderer;
    if (name == 0x1F02 && g_mesa_norm_version[0]) return (const GLubyte *)g_mesa_norm_version;
    if (name == 0x8B8C && g_mesa_norm_glsl[0]) return (const GLubyte *)g_mesa_norm_glsl;
    return raw;
}

/* SurfaceTexture currently exposes RGBA. Advertising raw YUV sampling
 * here would invite a second conversion, irrespective of the EGL backend. */
enum { SD_GL_EXTENSIONS = 0x1F03, SD_GL_NUM_EXTENSIONS = 0x821D };
static const char sd_yuv_target[] = "GL_EXT_YUV_target";

static int sd_allow_yuv_target(void) {
    const char *allow = getenv("SAILDROID_ALLOW_GL_EXT_YUV_TARGET");
    return allow && !strcmp(allow, "1");
}

#include "runtime-gles-yuv.h"

typedef void (*sd_shader_source_fn)(GLuint, GLsizei, const GLchar *const *, const GLint *);
static void sd_shader_source(sd_shader_source_fn fn, GLuint shader, GLsizei count,
                             const GLchar *const *strings, const GLint *length) {
    size_t size = 0;
    int candidate = 0;
    if (count > 0 && strings && !sd_allow_yuv_target())
        candidate = sd_glsl_candidate(count, strings, length, &size);
    if (!candidate) {
        fn(shader, count, strings, length);
        return;
    }
    char *src = candidate > 0 && size <= INT_MAX ? malloc(size) : NULL;
    if (!src) { gl_error = 0x0505; return; } /* GL_OUT_OF_MEMORY */
    char *at = src;
    for (GLsizei i = 0; i < count; ++i) {
        size_t n = sd_glsl_length(strings[i], length, i);
        memcpy(at, strings[i], n);
        at += n;
    }
    struct sd_glsl_edit edit = {0};
    sd_glsl_filter(src, size, &edit);
    if (edit.changed < 0) {
        gl_error = 0x0505;
    } else if (edit.reject || edit.changed) {
        static unsigned logs;
        if (__atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED) < 16)
            fprintf(stderr, "SDGLES=yuv_target_shader_filtered|action=%s\n",
                    edit.reject ? "require_error" : "directive_stripped");
        if (edit.reject) {
            const char *parts[] = { edit.version, "\n", sd_yuv_error, "\n" };
            GLint lens[] = { edit.version_len, 1, sizeof(sd_yuv_error) - 1, 1 };
            int start = edit.version ? 0 : 2;
            fn(shader, 4 - start, parts + start, lens + start);
        } else {
            const char *filtered = edit.conditional ? edit.conditional : src;
            fn(shader, 1, &filtered, &edit.length);
        }
    } else {
        fn(shader, count, strings, length);
    }
    free(edit.conditional);
    free(src);
}

enum {
    SD_GL_LINK_STATUS = 0x8B82, SD_GL_ATTACHED_SHADERS = 0x8B85,
    SD_GL_ACTIVE_UNIFORMS = 0x8B86, SD_GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT = 0x8BE7
};

/* Linking an empty GLES program fails without a GL error. Temporarily hold
 * attached shaders on a second program so even delete-pending attachments
 * survive the failed link and can be used for a subsequent source relink. */
static void sd_reject_binary(GLuint program, GLint attached) {
    CACHED_ENTRY(void (*)(GLuint), link_program, "glLinkProgram");
    if (!link_program) return;
    if (!attached) {
        link_program(program);
        return;
    }
    CACHED_ENTRY(GLuint (*)(void), create_program, "glCreateProgram");
    CACHED_ENTRY(void (*)(GLuint), delete_program, "glDeleteProgram");
    CACHED_ENTRY(void (*)(GLuint, GLsizei, GLsizei *, GLuint *), get_attached, "glGetAttachedShaders");
    CACHED_ENTRY(void (*)(GLuint, GLuint), attach, "glAttachShader");
    CACHED_ENTRY(void (*)(GLuint, GLuint), detach, "glDetachShader");
    if (!create_program || !delete_program || !get_attached || !attach || !detach) return;
    /* GLES permits at most one shader per stage. */
    GLuint shaders[6];
    GLsizei count = 0;
    get_attached(program, sizeof(shaders) / sizeof(shaders[0]), &count, shaders);
    GLuint holder = create_program();
    if (!holder) return;
    for (GLsizei i = 0; i < count; ++i) {
        attach(holder, shaders[i]);
        detach(program, shaders[i]);
    }
    link_program(program);
    for (GLsizei i = 0; i < count; ++i) attach(program, shaders[i]);
    delete_program(holder);
}

static void sd_filter_program_binary(GLuint program) {
    if (sd_allow_yuv_target()) return;
    CACHED_ENTRY(void (*)(GLuint, GLenum, GLint *), get_program, "glGetProgramiv");
    CACHED_ENTRY(void (*)(GLuint, GLuint, GLsizei, GLsizei *, GLint *, GLenum *, GLchar *),
                 get_uniform, "glGetActiveUniform");
    if (!get_program || !get_uniform) return;
    GLint linked = 0, count = 0;
    get_program(program, SD_GL_LINK_STATUS, &linked);
    if (linked != 1) return;
    get_program(program, SD_GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; ++i) {
        GLchar name[1];
        GLenum type = 0;
        GLint size;
        get_uniform(program, i, sizeof(name), NULL, &size, &type, name);
        if (type != SD_GL_SAMPLER_EXTERNAL_2D_Y2Y_EXT) continue;
        GLint attached = 0;
        get_program(program, SD_GL_ATTACHED_SHADERS, &attached);
        sd_reject_binary(program, attached);
        static unsigned logs;
        if (__atomic_fetch_add(&logs, 1, __ATOMIC_RELAXED) < 16) {
            get_program(program, SD_GL_LINK_STATUS, &linked);
            fprintf(stderr, "%s|program=%u|uniform_type=0x%x\n",
                    linked ? "SDGLES=yuv_target_binary_reset_failed" : "SDGLES=yuv_target_binary_rejected",
                    program, type);
        }
        return;
    }
}

/* Driver strings live for the context lifetime. Intern each distinct list
 * that needs editing so concurrent contexts never invalidate each other's
 * pointers. No fixed cap or per-call allocation. */
struct sd_extension_list {
    struct sd_extension_list *next;
    char *filtered;
    char original[];
};
static struct sd_extension_list *sd_extension_lists;
static pthread_mutex_t sd_extensions_lock = PTHREAD_MUTEX_INITIALIZER;

__attribute__((destructor)) static void sd_release_extensions(void) {
    while (sd_extension_lists) {
        struct sd_extension_list *item = sd_extension_lists;
        sd_extension_lists = item->next;
        free(item);
    }
}

static const GLubyte *sd_filter_extensions(const GLubyte *raw) {
    const char *s = (const char *)raw;
    if (!s || sd_allow_yuv_target() || !strstr(s, sd_yuv_target)) return raw;
    pthread_mutex_lock(&sd_extensions_lock);
    struct sd_extension_list *item = sd_extension_lists;
    while (item && strcmp(item->original, s)) item = item->next;
    if (!item) {
        size_t size = strlen(s) + 1;
        if (size <= (SIZE_MAX - sizeof(*item)) / 2)
            item = malloc(sizeof(*item) + size * 2);
        if (!item) {
            pthread_mutex_unlock(&sd_extensions_lock);
            gl_error = 0x0505; /* GL_OUT_OF_MEMORY */
            return NULL;
        }
        memcpy(item->original, s, size);
        char *dst = item->filtered = item->original + size;
        const char *p = s;
        while (*p) {
            p += strspn(p, " \t\n\r");
            size_t len = strcspn(p, " \t\n\r");
            if (!len) break;
            if (len != sizeof(sd_yuv_target) - 1 || memcmp(p, sd_yuv_target, len)) {
                if (dst != item->filtered) *dst++ = ' ';
                memcpy(dst, p, len);
                dst += len;
            }
            p += len;
        }
        *dst = '\0';
        item->next = sd_extension_lists;
        sd_extension_lists = item;
    }
    pthread_mutex_unlock(&sd_extensions_lock);
    return (const GLubyte *)item->filtered;
}

/* GLES does not promise that the flattened and indexed orders agree. Use
 * the actual indexed order, never tokenize glGetString to infer indices. */
typedef const GLubyte *(*sd_string_i_fn)(GLenum, GLuint);
static int sd_hidden_extension(const GLubyte *s) {
    return s && !strcmp((const char *)s, sd_yuv_target);
}

static void sd_filter_extension_count(GLint *count) {
    if (sd_allow_yuv_target()) return;
    CACHED_ENTRY(sd_string_i_fn, get_i, "glGetStringi");
    if (!get_i) return;
    GLint n = *count;
    for (GLint i = 0; i < n; ++i)
        if (sd_hidden_extension(get_i(SD_GL_EXTENSIONS, i))) --*count;
}

static const GLubyte *sd_get_string_i(GLenum name, GLuint index, sd_string_i_fn get_i) {
    if (name != SD_GL_EXTENSIONS || sd_allow_yuv_target()) return get_i(name, index);
    /* Bound the scan by the driver's count. Do not ask it for an invalid
     * index and then queue a second GL_INVALID_VALUE in the wrapper. */
    typedef void (*get_int_fn)(GLenum, GLint *);
    CACHED_ENTRY(get_int_fn, get_int, "glGetIntegerv");
    if (!get_int) return get_i(name, index);
    GLint count = 0;
    get_int(SD_GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; ++i) {
        const GLubyte *s = get_i(name, (GLuint)i);
        if (!s) return NULL;
        if (!sd_hidden_extension(s) && index-- == 0) return s;
    }
    gl_error = 0x0501; /* GL_INVALID_VALUE */
    return NULL;
}

#include "runtime-gles-guard.inc"

void *bionic_eglGetProcAddress(const char *name){if(!name){unsupported(0x300c);return NULL;}
#define OVERRIDE(symbol) if(!strcmp(name,#symbol))return (void*)bionic_##symbol;
OVERRIDE(eglChooseConfig)
OVERRIDE(eglClientWaitSync)
OVERRIDE(eglClientWaitSyncKHR)
OVERRIDE(eglCreateImage)
OVERRIDE(eglCreateImageKHR)
OVERRIDE(eglCreatePbufferSurface)
OVERRIDE(eglCreatePlatformWindowSurface)
OVERRIDE(eglCreateSync)
OVERRIDE(eglCreateSyncKHR)
OVERRIDE(eglCreateWindowSurface)
OVERRIDE(eglDestroyContext)
OVERRIDE(eglDestroySurface)
OVERRIDE(eglDestroyImage)
OVERRIDE(eglDestroyImageKHR)
OVERRIDE(eglDestroySync)
OVERRIDE(eglDestroySyncKHR)
OVERRIDE(eglDupNativeFenceFDANDROID)
OVERRIDE(eglGetCompositorTimingANDROID)
OVERRIDE(eglGetCompositorTimingSupportedANDROID)
OVERRIDE(eglGetConfigAttrib)
OVERRIDE(eglGetConfigs)
OVERRIDE(eglGetCurrentSurface)
OVERRIDE(eglGetDisplay)
OVERRIDE(eglGetError)
OVERRIDE(eglGetFrameTimestampSupportedANDROID)
OVERRIDE(eglGetFrameTimestampsANDROID)
OVERRIDE(eglGetNativeClientBufferANDROID)
OVERRIDE(eglGetNextFrameIdANDROID)
OVERRIDE(eglGetSyncAttrib)
OVERRIDE(eglInitialize)
OVERRIDE(eglMakeCurrent)
OVERRIDE(eglPresentationTimeANDROID)
OVERRIDE(eglQueryString)
OVERRIDE(eglQueryStringImplementationANDROID)
OVERRIDE(eglQuerySurface)
OVERRIDE(eglReleaseThread)
OVERRIDE(eglSetDamageRegionKHR)
OVERRIDE(eglSurfaceAttrib)
OVERRIDE(eglSwapBuffers)
OVERRIDE(eglSwapInterval)
OVERRIDE(eglSwapBuffersWithDamageKHR)
OVERRIDE(eglSwapBuffersWithDamageEXT)
OVERRIDE(eglTerminate)
OVERRIDE(eglWaitSync)
OVERRIDE(eglWaitSyncKHR)
#undef OVERRIDE
    void *gl_override=sd_lookup_gles_override(name);
    if(gl_override)return entry(name)?gl_override:NULL;
    return entry(name);
}

/* ------------------------------------------------------------------------
 * ANativeWindow CPU rendering bridge for SurfaceView (HostProducer) windows.
 *
 * HostProducer backs SurfaceView with a Wayland subsurface owned by sdwindow.c.
 * Its Android IGraphicBufferProducer only accepts NATIVE_WINDOW_API_EGL, so
 * CPU video renderers (TTPlayer, AemonPlayer, MediaCodec, MediaPlayer) fail
 * ANativeWindow_lock with INVALID_OPERATION. Intercept ANativeWindow_* for
 * HostProducer windows (id > 0) and forward to sd_window_cpu_* double-buffered
 * wl_shm subsurfaces, while forwarding real BufferQueue windows (id == 0)
 * straight to their ANativeWindow vtable query/perform (offsets 144/152 on
 * Android 9 ARM64).
 * --------------------------------------------------------------------- */
struct sd_anative_window_buffer {
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t format;
    void *bits;
    uint32_t reserved[6];
};
struct sd_arect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};
typedef int (*sd_nw_query_fn)(const void *win, int what, int *value);
typedef int (*sd_nw_perform_fn)(void *win, int op, ...);
static inline sd_nw_query_fn sd_nw_query(const void *win) {
    return *(const sd_nw_query_fn *)((const char *)win + 144);
}
static inline sd_nw_perform_fn sd_nw_perform(void *win) {
    return *(const sd_nw_perform_fn *)((const char *)win + 152);
}
static void *sdwindow_symbol(const char *sym) {
    void *fn = dlsym(RTLD_DEFAULT, sym);
    if (fn) return fn;
    static void *sdwin_lib;
    void *lib = __atomic_load_n(&sdwin_lib, __ATOMIC_ACQUIRE);
    if (!lib) {
        const char *root = getenv("ANDROID_ROOT");
        char path[PATH_MAX];
        if (root && snprintf(path, sizeof(path), "%s/lib/libsdwindow.so", root) < (int)sizeof(path)) {
            lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (lib) __atomic_store_n(&sdwin_lib, lib, __ATOMIC_RELEASE);
        }
    }
    return lib ? dlsym(lib, sym) : NULL;
}
#define SDWIN_SYM(type, var, name) \
    static void *var##_cached; \
    void *var##_raw = __atomic_load_n(&var##_cached, __ATOMIC_ACQUIRE); \
    if (__builtin_expect(!var##_raw, 0)) { \
        var##_raw = sdwindow_symbol(name); \
        if (var##_raw) __atomic_store_n(&var##_cached, var##_raw, __ATOMIC_RELEASE); \
    } \
    __typeof__((type)0) var = (type)var##_raw

int32_t bionic_ANativeWindow_getWidth(void *window) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int*, int*, int*), qfn, "sd_window_cpu_query");
        int w = 0;
        if (qfn && qfn(id, &w, NULL, NULL) == 0 && w > 0) return w;
    }
    sd_nw_query_fn q = sd_nw_query(window);
    int val = 0;
    int rc = q ? q(window, 0 /* NATIVE_WINDOW_WIDTH */, &val) : -22;
    return rc < 0 ? rc : val;
}
int32_t bionic_ANativeWindow_getHeight(void *window) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int*, int*, int*), qfn, "sd_window_cpu_query");
        int h = 0;
        if (qfn && qfn(id, NULL, &h, NULL) == 0 && h > 0) return h;
    }
    sd_nw_query_fn q = sd_nw_query(window);
    int val = 0;
    int rc = q ? q(window, 1 /* NATIVE_WINDOW_HEIGHT */, &val) : -22;
    return rc < 0 ? rc : val;
}
int32_t bionic_ANativeWindow_getFormat(void *window) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int*, int*, int*), qfn, "sd_window_cpu_query");
        int fmt = 0;
        if (qfn && qfn(id, NULL, NULL, &fmt) == 0 && fmt > 0) return fmt;
    }
    sd_nw_query_fn q = sd_nw_query(window);
    int val = 0;
    int rc = q ? q(window, 2 /* NATIVE_WINDOW_FORMAT */, &val) : -22;
    return rc < 0 ? rc : val;
}
int32_t bionic_ANativeWindow_setBuffersGeometry(void *window, int32_t width, int32_t height, int32_t format) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int, int, int), gfn, "sd_window_cpu_geometry");
        if (gfn) return gfn(id, width, height, format);
    }
    sd_nw_perform_fn p = sd_nw_perform(window);
    if (!p) return -22;
    int rc = p(window, 9 /* SET_BUFFERS_FORMAT */, format);
    if (rc != 0) return rc;
    rc = p(window, 15 /* SET_BUFFERS_USER_DIMENSIONS */, width, height);
    if (rc != 0) return rc;
    return p(window, 10 /* SET_SCALING_MODE */, (width != 0 && height != 0) ? 1 : 0);
}
int32_t bionic_ANativeWindow_setBuffersDimensions(void *window, int32_t width, int32_t height) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int, int, int), gfn, "sd_window_cpu_geometry");
        if (gfn) return gfn(id, width, height, 0);
    }
    sd_nw_perform_fn p = sd_nw_perform(window);
    return p ? p(window, 8 /* SET_BUFFERS_DIMENSIONS */, width, height) : -22;
}
int32_t bionic_ANativeWindow_setBuffersFormat(void *window, int32_t format) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int, int, int), gfn, "sd_window_cpu_geometry");
        if (gfn) return gfn(id, 0, 0, format);
    }
    sd_nw_perform_fn p = sd_nw_perform(window);
    return p ? p(window, 9 /* SET_BUFFERS_FORMAT */, format) : -22;
}
int32_t bionic_ANativeWindow_lock(void *window, struct sd_anative_window_buffer *outBuffer, struct sd_arect *inOutDirtyBounds) {
    if (!window || !outBuffer) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int, int*, int*, int*, int*, void**), lfn, "sd_window_cpu_lock");
        if (!lfn) return -38;
        int w = 0, h = 0, stride = 0, fmt = 0;
        void *bits = NULL;
        int rc = lfn(id, &w, &h, &stride, &fmt, &bits);
        if (rc != 0) {
            static _Atomic int logged_host_lock;
            if (__atomic_fetch_add(&logged_host_lock, 1, __ATOMIC_RELAXED) < 16) {
                fprintf(stderr, "SDANW=lock_failed|id=%d|rc=%d\n", id, rc);
            }
            return rc;
        }
        memset(outBuffer, 0, sizeof(*outBuffer));
        outBuffer->width = w;
        outBuffer->height = h;
        outBuffer->stride = stride;
        outBuffer->format = fmt;
        outBuffer->bits = bits;
        if (inOutDirtyBounds) {
            inOutDirtyBounds->left = 0;
            inOutDirtyBounds->top = 0;
            inOutDirtyBounds->right = w;
            inOutDirtyBounds->bottom = h;
        }
        return 0;
    }
    sd_nw_perform_fn p = sd_nw_perform(window);
    int32_t rc = p ? p(window, 11 /* LOCK */, outBuffer, inOutDirtyBounds) : -22;
    if (rc != 0) {
        static _Atomic int logged_bq_lock;
        if (__atomic_fetch_add(&logged_bq_lock, 1, __ATOMIC_RELAXED) < 16) {
            fprintf(stderr, "SDANW=lock_failed|id=0|rc=%d\n", (int)rc);
        }
    }
    return rc;
}
int32_t bionic_ANativeWindow_unlockAndPost(void *window) {
    if (!window) return -22;
    int id = sd_hwui_identify_window(window);
    if (id > 0) {
        SDWIN_SYM(int(*)(int), pfn, "sd_window_cpu_post");
        return pfn ? pfn(id) : -38;
    }
    sd_nw_perform_fn p = sd_nw_perform(window);
    return p ? p(window, 12 /* UNLOCK_AND_POST */) : -22;
}
