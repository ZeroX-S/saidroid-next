#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>

typedef void *EGLDisplay;typedef void *EGLConfig;typedef void *EGLContext;typedef void *EGLSurface;typedef void *EGLSync;typedef void *EGLImage;typedef void *EGLClientBuffer;
typedef unsigned EGLBoolean;typedef unsigned EGLenum;typedef int EGLint;typedef intptr_t EGLAttrib;typedef uint64_t EGLTime;
enum { EGL_BUFFER_AGE_EXT = 0x313d };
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
static _Thread_local int g_sd_ctx_tracked;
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
    const char *original=fn(display,name);if(!original||name!=0x3055)return original;
    char *filtered=malloc(strlen(original)+1);if(!filtered){unsupported(0x3003);return NULL;}
    size_t used=0;const char *at=original;
    while(*at){while(*at==' ')at++;const char *end=strchr(at,' ');size_t size=end?(size_t)(end-at):strlen(at);
        int hidden=(size==strlen("EGL_ANDROID_image_native_buffer")&&!memcmp(at,"EGL_ANDROID_image_native_buffer",size))||(size==strlen("EGL_ANDROID_get_native_client_buffer")&&!memcmp(at,"EGL_ANDROID_get_native_client_buffer",size));
        if(hidden){CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");if(native_image)hidden=0;}
        if(size&&!hidden){if(used)filtered[used++]=' ';memcpy(filtered+used,at,size);used+=size;}at+=size;
    }filtered[used]=0;
    if(!strcmp(filtered,original)){free(filtered);return original;}
    pthread_mutex_lock(&strings_lock);for(struct extension_string *s=strings;s;s=s->next)if(!strcmp(s->text,filtered)){free(filtered);pthread_mutex_unlock(&strings_lock);return s->text;}
    struct extension_string *saved=malloc(sizeof(*saved));if(!saved){free(filtered);pthread_mutex_unlock(&strings_lock);unsupported(0x3003);return NULL;}
    saved->text=filtered;saved->next=strings;strings=saved;pthread_mutex_unlock(&strings_lock);return filtered;
}
const char *bionic_eglQueryStringImplementationANDROID(EGLDisplay display,EGLint name){return bionic_eglQueryString(display,name);}
EGLBoolean bionic_eglGetConfigAttrib(EGLDisplay d,EGLConfig c,EGLint attr,EGLint *value){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLConfig,EGLint,EGLint*),fn,"eglGetConfigAttrib");return fn?fn(d,c,attr,value):unsupported(0x3001);}
EGLBoolean bionic_eglGetConfigs(EGLDisplay d,EGLConfig *configs,EGLint size,EGLint *count){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLConfig*,EGLint,EGLint*),fn,"eglGetConfigs");return fn?fn(d,configs,size,count):unsupported(0x3001);}
EGLBoolean bionic_eglChooseConfig(EGLDisplay d,const EGLint *attrs,EGLConfig *configs,EGLint size,EGLint *count){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,const EGLint*,EGLConfig*,EGLint,EGLint*),fn,"eglChooseConfig");return fn?fn(d,attrs,configs,size,count):unsupported(0x3001);}
struct display_state {EGLDisplay display;int initialized;struct display_state *next;};
static pthread_mutex_t displays_lock=PTHREAD_MUTEX_INITIALIZER;
static struct display_state *displays;
static void initialized(EGLDisplay display,int state){pthread_mutex_lock(&displays_lock);struct display_state *found=displays;while(found&&found->display!=display)found=found->next;if(!found){found=calloc(1,sizeof(*found));if(found){found->display=display;found->next=displays;displays=found;}}if(found)found->initialized=state;pthread_mutex_unlock(&displays_lock);}
EGLBoolean bionic_eglInitialize(EGLDisplay d,EGLint *major,EGLint *minor){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLint*,EGLint*),fn,"eglInitialize");if(!fn)return unsupported(0x3001);wm_wrlock();EGLBoolean result=fn(d,major,minor);wm_wrunlock();if(result)initialized(d,1);return result;}
EGLBoolean bionic_eglTerminate(EGLDisplay d){CACHED_ENTRY(EGLBoolean(*)(EGLDisplay),fn,"eglTerminate");if(!fn)return unsupported(0x3001);wm_wrlock();EGLBoolean result=fn(d);wm_wrunlock();if(result){initialized(d,0);g_sd_bound_ctx=NULL;g_sd_ctx_tracked=0;}return result;}
EGLBoolean bionic_eglMakeCurrent(EGLDisplay d,EGLSurface draw,EGLSurface read,EGLContext ctx){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,EGLSurface,EGLContext),fn,"eglMakeCurrent");
    if(!fn)return unsupported(0x3001);
    wm_rdlock();
    EGLBoolean result=fn(d,draw,read,ctx);
    wm_rdunlock();
    if(result){g_sd_bound_ctx=ctx;g_sd_ctx_tracked=1;}
    return result;
}
EGLBoolean bionic_eglDestroyContext(EGLDisplay d,EGLContext ctx){
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLContext),fn,"eglDestroyContext");
    if(!fn)return unsupported(0x3001);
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
    EGLBoolean result=fn();
    if(result){g_sd_bound_ctx=NULL;g_sd_ctx_tracked=1;}
    return result;
}
/* Android's EGLImpl asks for display initialization references. The host API
 * initializes a display idempotently; expose its actual initialized state. */
int bionic__ZN7android18egl_get_init_countEPv(void *d){int result=0;pthread_mutex_lock(&displays_lock);for(struct display_state *s=displays;s;s=s->next)if(s->display==d){result=s->initialized;break;}pthread_mutex_unlock(&displays_lock);return result;}
/* This Android-only hint selects Android's disk shader cache. Host drivers
 * manage their own caches; never pass Android cache files into libhybris. */
void bionic__ZN7android22egl_set_cache_filenameEPKc(const char *filename){(void)filename;fprintf(stderr,"SAILDROID_EGL_CACHE=host-managed|android-cache-file=unused\n");}
EGLDisplay bionic_eglGetDisplay(void *native) {
    CACHED_ENTRY(EGLDisplay(*)(void*),fn,"eglGetDisplay");
    if(!fn){unsupported(0x3001);return NULL;}
    if(!native){
        if(hwui_display)native=hwui_display();
        /* Service processes may use offscreen EGL before their first Activity
         * installs the HWUI callbacks. libhybris maps the vendor's one EGL
         * display on its FIRST call, so reserve our Wayland connection here. */
        if(!native&&getenv("SAILDROID_HWUI")&&!strcmp(getenv("SAILDROID_HWUI"),"1")){
            const char *root=getenv("ANDROID_ROOT");char path[PATH_MAX];
            if(!root||snprintf(path,sizeof(path),"%s/lib/libsdwindow.so",root)>=(int)sizeof(path)){unsupported(0x3001);return NULL;}
            void *library=dlopen(path,RTLD_NOW|RTLD_LOCAL);
            void *(*reserve)(void)=library?dlsym(library,"sd_window_gpu_display"):NULL;
            if(!reserve||!(native=reserve())){unsupported(0x3001);return NULL;}
            fprintf(stderr,"SDHWUI=early_egl_display|native=%p|toplevel=false\n",native);
        }
    }
    wm_wrlock();EGLDisplay result=fn(native);wm_wrunlock();return result;
}
/* Successful submissions to each actual HWUI/Wayland queue. These are
 * submission counters, not display presentation timestamps. */
struct queue_frames {int id;uint64_t frames;struct queue_frames *next;};
struct surface_queue {EGLSurface surface;void *native_window;int id;uint64_t gen;uint64_t swaps_since_reset;int interval_zeroed;struct surface_queue *next;};
static pthread_mutex_t frames_lock=PTHREAD_MUTEX_INITIALIZER;
static struct queue_frames *queue_frames;
static struct surface_queue *surface_queues;
static int unzeroed_surface_count;
static struct queue_frames *queue_frame(int id){for(struct queue_frames *q=queue_frames;q;q=q->next)if(q->id==id)return q;struct queue_frames *q=calloc(1,sizeof(*q));if(q){q->id=id;q->next=queue_frames;queue_frames=q;}return q;}
static int remember_queue(EGLSurface surface, void *native_window, int id, uint64_t gen) {
    pthread_mutex_lock(&frames_lock);
    struct surface_queue *queue = malloc(sizeof(*queue));
    if (queue) {
        queue->surface = surface;
        queue->native_window = native_window;
        queue->id = id;
        queue->gen = gen;
        queue->swaps_since_reset = 0;
        queue->interval_zeroed = 0;
        queue->next = surface_queues;
        surface_queues = queue;
        __atomic_fetch_add(&unzeroed_surface_count, 1, __ATOMIC_RELEASE);
        queue_frame(id);
    }
    pthread_mutex_unlock(&frames_lock);
    return queue != NULL;
}
void sd_egl_notify_resize(void *native_window) {
    if (!native_window) return;
    pthread_mutex_lock(&frames_lock);
    for (struct surface_queue *s = surface_queues; s; s = s->next) {
        if (s->native_window == native_window) {
            s->swaps_since_reset = 0;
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
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay, EGLSurface, EGLint, EGLint *), query, "eglQuerySurface");
    if (!query) return unsupported(0x3001);
    wm_rdlock();
    EGLBoolean result = query(display, surface, attribute, value);
    wm_rdunlock();
    if (result && value && attribute == EGL_BUFFER_AGE_EXT) {
        /* libhybris WaylandNativeWindow rotates 3 buffers while upstream reports
         * a fixed age of 2. Report age 0 for the first 3 swaps after surface
         * creation or resize to populate all 3 rotating slots cleanly, then
         * report exact age 3 so HWUI renders partial dirty-rect damage. */
        static int disable_age = -1;
        int force_zero = __atomic_load_n(&disable_age, __ATOMIC_RELAXED);
        if (__builtin_expect(force_zero < 0, 0)) {
            const char *env = getenv("SAILDROID_DISABLE_BUFFER_AGE");
            force_zero = (env && env[0] == '1') ? 1 : 0;
            __atomic_store_n(&disable_age, force_zero, __ATOMIC_RELAXED);
        }
        pthread_mutex_lock(&frames_lock);
        for (struct surface_queue *queue = surface_queues; queue; queue = queue->next) {
            if (queue->surface == surface) {
                *value = (!force_zero && queue->swaps_since_reset >= 3) ? 3 : 0;
                break;
            }
        }
        pthread_mutex_unlock(&frames_lock);
    }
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
    int found=0,id=0;
    uint64_t gen=0;
    pthread_mutex_lock(&frames_lock);
    struct surface_queue **at=&surface_queues;
    while(*at){
        if((*at)->surface==surface){
            struct surface_queue *old=*at;
            *at=old->next;
            if(!old->interval_zeroed)__atomic_fetch_sub(&unzeroed_surface_count,1,__ATOMIC_RELEASE);
            id=old->id;
            gen=old->gen;
            found=1;
            free(old);
            break;
        }
        at=&(*at)->next;
    }
    pthread_mutex_unlock(&frames_lock);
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
        CACHED_DLSYM(void*(*)(void*,void*,void*,const int*),texture_create,"sd_texture_egl_create_window");
        if(texture_create)return texture_create(d,c,window,attrs);
        unsupported(0x300b);return NULL;
    }
    EGLSurface result=sd_egl_host_create_window(d,c,native,attrs);
    if (result && !remember_queue(result, native, id, gen)) {
        sd_egl_host_destroy_surface(d, result);
        unsupported(0x3003);
        result = NULL;
    }
    fprintf(stderr,"SDHWUI=egl_window_surface|id=%d|gen=%llu|result=%p|queue=libhybris|cpu_readback=0\n",
            id,(unsigned long long)gen,result);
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
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLint), fn, "eglSwapInterval");
    if(!fn)return unsupported(0x3001);
    if(interval>0){
        CACHED_ENTRY(EGLSurface(*)(EGLint), get_surface, "eglGetCurrentSurface");
        if(get_surface){
            EGLSurface current=get_surface(0x3059); /* EGL_DRAW */
            if(current){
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
        }
    }
    wm_rdlock();EGLBoolean result=fn(d,interval);wm_rdunlock();return result;
}
EGLSurface bionic_eglCreatePlatformWindowSurface(EGLDisplay d,EGLConfig c,void *window,const EGLAttrib *attrs){(void)d;(void)c;(void)window;(void)attrs;unsupported(0x300b);return NULL;}
EGLClientBuffer bionic_eglGetNativeClientBufferANDROID(const void *buffer){CACHED_DLSYM(void*(*)(void*),convert,"sd_texture_native_client_buffer");void*result=convert?convert((void*)buffer):NULL;if(!result)unsupported(0x300c);return result;}

#define EGL_FORWARD(result,name,decl,args,failure) result bionic_##name decl {CACHED_ENTRY_OPT(result(*)decl, fn, #name);if(!fn){unsupported(0x3009);return failure;}return fn args;}
EGL_FORWARD(EGLSync,eglCreateSyncKHR,(EGLDisplay d,EGLenum type,const EGLint *attrs),(d,type,attrs),NULL)
EGL_FORWARD(EGLBoolean,eglDestroySyncKHR,(EGLDisplay d,EGLSync sync),(d,sync),0)
EGL_FORWARD(EGLint,eglClientWaitSyncKHR,(EGLDisplay d,EGLSync sync,EGLint flags,EGLTime timeout),(d,sync,flags,timeout),0)
EGL_FORWARD(EGLBoolean,eglWaitSyncKHR,(EGLDisplay d,EGLSync sync,EGLint flags),(d,sync,flags),0)
EGL_FORWARD(EGLBoolean,eglDestroyImageKHR,(EGLDisplay d,EGLImage image),(d,image),0)
EGL_FORWARD(EGLint,eglDupNativeFenceFDANDROID,(EGLDisplay d,EGLSync sync),(d,sync),-1)
EGLBoolean bionic_eglSetDamageRegionKHR(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count){
    CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSurface,const EGLint*,EGLint),fn,"eglSetDamageRegionKHR");
    if(!fn){unsupported(0x3009);return 0;}
    wm_rdlock();
    EGLBoolean result=fn(d,surface,rects,count);
    wm_rdunlock();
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
    trace_swap_begin(surface);
    return hwui_swapped(surface,sd_egl_host_swap(d,surface));
}
EGLBoolean bionic_eglSwapBuffersWithDamageKHR(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count) {
    /* libhybris wraps EXT to run Wayland prepareSwap/finishSwap, but its KHR
     * lookup returns the vendor function. Calling that bypasses wl_surface
     * attach/commit and exhausts all three GPU buffers. Route the equivalent
     * KHR contract through its platform-aware EXT wrapper. */
    CACHED_ENTRY(EGLBoolean(*)(EGLDisplay,EGLSurface,const EGLint*,EGLint), fn, "eglSwapBuffersWithDamageEXT");
    if(!fn)return bionic_eglSwapBuffers(d,surface);
    trace_swap_begin(surface);
    ensure_nonblocking_swap_interval(d,surface);
    wm_rdlock();EGLBoolean result=fn(d,surface,rects,count);wm_rdunlock();
    return hwui_swapped(surface,result);
}
EGLBoolean bionic_eglSwapBuffersWithDamageEXT(EGLDisplay d,EGLSurface surface,const EGLint *rects,EGLint count){return bionic_eglSwapBuffersWithDamageKHR(d,surface,rects,count);}
EGLBoolean bionic_eglPresentationTimeANDROID(EGLDisplay d,EGLSurface surface,int64_t time){
    CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSurface,int64_t),fn,"eglPresentationTimeANDROID");
    if(!fn){unsupported(0x3009);return 0;}
    wm_rdlock();
    EGLBoolean result=fn(d,surface,time);
    wm_rdunlock();
    return result;
}
EGLImage bionic_eglCreateImageKHR(EGLDisplay d,EGLContext context,EGLenum target,EGLClientBuffer buffer,const EGLint *attrs){if(target==0x3140){CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");if(!native_image||!native_image(buffer)){unsupported(0x300c);return NULL;}}CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLint*),fn,"eglCreateImageKHR");if(!fn){unsupported(0x3009);return NULL;}return fn(d,context,target,buffer,attrs);}
static int narrow(const EGLAttrib *attrs,EGLint *out){if(!attrs){out[0]=0x3038;return 1;}for(size_t i=0;i<510;i+=2){if(attrs[i]==0x3038){out[i]=0x3038;return 1;}if(attrs[i]<INT_MIN||attrs[i]>INT_MAX||attrs[i+1]<INT_MIN||attrs[i+1]>INT_MAX){unsupported(0x3004);return 0;}out[i]=(EGLint)attrs[i];out[i+1]=(EGLint)attrs[i+1];}unsupported(0x3004);return 0;}
EGLSync bionic_eglCreateSync(EGLDisplay d,EGLenum type,const EGLAttrib *attrs){CACHED_ENTRY_OPT(EGLSync(*)(EGLDisplay,EGLenum,const EGLAttrib*),fn,"eglCreateSync");if(fn)return fn(d,type,attrs);EGLint copy[512];return narrow(attrs,copy)?bionic_eglCreateSyncKHR(d,type,copy):NULL;}
EGLBoolean bionic_eglDestroySync(EGLDisplay d,EGLSync sync){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync),fn,"eglDestroySync");return fn?fn(d,sync):bionic_eglDestroySyncKHR(d,sync);}
EGLint bionic_eglClientWaitSync(EGLDisplay d,EGLSync sync,EGLint flags,EGLTime timeout){CACHED_ENTRY_OPT(EGLint(*)(EGLDisplay,EGLSync,EGLint,EGLTime),fn,"eglClientWaitSync");return fn?fn(d,sync,flags,timeout):bionic_eglClientWaitSyncKHR(d,sync,flags,timeout);}
EGLBoolean bionic_eglWaitSync(EGLDisplay d,EGLSync sync,EGLint flags){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint),fn,"eglWaitSync");return fn?fn(d,sync,flags):bionic_eglWaitSyncKHR(d,sync,flags);}
EGLImage bionic_eglCreateImage(EGLDisplay d,EGLContext context,EGLenum target,EGLClientBuffer buffer,const EGLAttrib *attrs){if(target==0x3140){CACHED_DLSYM(int(*)(void*),native_image,"sd_texture_native_image");if(!native_image||!native_image(buffer)){unsupported(0x300c);return NULL;}}CACHED_ENTRY_OPT(EGLImage(*)(EGLDisplay,EGLContext,EGLenum,EGLClientBuffer,const EGLAttrib*),fn,"eglCreateImage");if(fn)return fn(d,context,target,buffer,attrs);EGLint copy[512];return narrow(attrs,copy)?bionic_eglCreateImageKHR(d,context,target,buffer,copy):NULL;}
EGLBoolean bionic_eglDestroyImage(EGLDisplay d,EGLImage image){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLImage),fn,"eglDestroyImage");return fn?fn(d,image):bionic_eglDestroyImageKHR(d,image);}
EGLBoolean bionic_eglGetSyncAttrib(EGLDisplay d,EGLSync sync,EGLint attr,EGLAttrib *value){CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint,EGLAttrib*),fn,"eglGetSyncAttrib");if(fn)return fn(d,sync,attr,value);CACHED_ENTRY_OPT(EGLBoolean(*)(EGLDisplay,EGLSync,EGLint,EGLint*),khr,"eglGetSyncAttribKHR");if(!khr)return unsupported(0x3009);EGLint small;EGLBoolean result=khr(d,sync,attr,&small);if(result&&value)*value=small;return result;}

#include "runtime-gles-guard.inc"

void *bionic_eglGetProcAddress(const char *name){if(!name){unsupported(0x300c);return NULL;}
#define OVERRIDE(symbol) if(!strcmp(name,#symbol))return (void*)bionic_##symbol;
OVERRIDE(eglChooseConfig)
OVERRIDE(eglClientWaitSync)
OVERRIDE(eglClientWaitSyncKHR)
OVERRIDE(eglCreateImage)
OVERRIDE(eglCreateImageKHR)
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
OVERRIDE(eglGetConfigAttrib)
OVERRIDE(eglGetConfigs)
OVERRIDE(eglGetDisplay)
OVERRIDE(eglGetError)
OVERRIDE(eglGetNativeClientBufferANDROID)
OVERRIDE(eglGetSyncAttrib)
OVERRIDE(eglInitialize)
OVERRIDE(eglMakeCurrent)
OVERRIDE(eglPresentationTimeANDROID)
OVERRIDE(eglQueryString)
OVERRIDE(eglQueryStringImplementationANDROID)
OVERRIDE(eglQuerySurface)
OVERRIDE(eglReleaseThread)
OVERRIDE(eglSetDamageRegionKHR)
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
