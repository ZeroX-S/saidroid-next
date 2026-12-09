#define _GNU_SOURCE
#include <jni.h>
#include <dlfcn.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "surface-extension-client-protocol.h"
#include <pthread.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>
#include <stdatomic.h>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "native-display-events.h"
#include "sdclipboard.h"
#include "sdgpu-graveyard.h"
void sd_control_install(JNIEnv *env);
int sd_activation_start(const char *path,int (*request)(void),int (*close_request)(void),int (*open_request)(const char *),int (*dump_request)(void));
void sd_activation_set_trim(int (*trim_request)(int));
void sd_activation_set_event(int (*event_request)(const char *));
void sd_activation_set_gpu_timing(void (*timing_request)(int));
void sd_activation_stop(void);
static JavaVM *vm;
static _Atomic int callbacks_ready;
static _Atomic int early_window;
static int early_gpu,cached_focus=-1,cached_visibility=-1;
static int callbacks_available(void);
static void emit_focus(int value);
static void wake_host(void);
static void (*native_host_event)(const char*,int);
static void (*native_host_ready)(void);
void sd_window_bind_host_hooks(void (*event)(const char*,int),void (*ready_hook)(void)){native_host_event=event;native_host_ready=ready_hook;}
static void host_window_event(const char *event,int value){if(native_host_event)native_host_event(event,value);}
static jclass host_class,frame_class,surface_class,diagnostics_class;
static jmethodID dump_method,trim_method,host_event_method;
static jmethodID frame_done,input_event,focus_event,visibility_event,closed_event,open_event;
static jmethodID display_init_method,display_dispose_method,display_schedule_method;
static jmethodID surface_lock_method,surface_unlock_method,surface_release_method;
static jmethodID surface_valid_method,surface_behind_method,surface_width_method,surface_height_method,surface_allocate_method;
static pthread_t thread;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready_condition=PTHREAD_COND_INITIALIZER;
static int wake_fd=-1,ready,want_frame,dirty,want_raise,want_lower;
static _Atomic int running;
static int source_w,source_h,width,height,configured;
static _Atomic int display_rotation; /* 0=portrait, 1=ROTATION_90 (landscape), 3=ROTATION_270 (reverse landscape) */
static int applied_display_rotation;
static int orientation_dirty;
static int latest_w,latest_h;
static uint32_t *latest;
static char title[256],app_id[256],failure[256];
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_output *primary_output;
static int output_refresh_mhz;
static struct wl_seat *seat;
static struct wl_keyboard *keyboard;
static int keyboard_focus_known;
static int last_xdg_active=-1;
static struct wl_surface *surface;
static void *gpu_background_window;
int sd_hwui_background_create(void *native_display,void *native_window);
void sd_hwui_background_destroy(void);
void sd_hwui_background_take_surface(void **out_display,void **out_surface,unsigned (**out_destroy)(void*,void*));
int sd_hwui_background_present(void);
int sd_hwui_background_startup(const char*,int,int);
static int gpu_first_frame_pending,gpu_parent_mapped,gpu_startup_mapped;
static _Atomic int gpu_steady_fastpath;
static int ensure_parent_backdrop_locked(void);
static void commit_parent_backdrop_locked(void);
static atomic_uint_fast64_t gpu_present_count, gpu_clock_count, gpu_swap_start_count;
static atomic_int gpu_timing = -1;
static int cover_restore_requested,cover_resume_frame;
static int64_t monotonic_ns(void);

void sd_window_set_gpu_timing(int enabled) {
    atomic_store_explicit(&gpu_timing, enabled, memory_order_relaxed);
}

int sd_window_gpu_timing_enabled(void) {
    int current = atomic_load_explicit(&gpu_timing, memory_order_relaxed);
    if (current < 0) {
        const char *value = getenv("SAILDROID_GPU_TIMING");
        int from_env = value && strcmp(value, "1") == 0;
        if (atomic_compare_exchange_strong_explicit(&gpu_timing, &current, from_env,
                memory_order_relaxed, memory_order_relaxed)) current = from_env;
    }
    return current;
}

enum { FRAME_TRACE_LIMIT = 30000 };

static void gpu_clock_event(const char *kind, int64_t timestamp) {
    if (!sd_window_gpu_timing_enabled()) return;
    uint64_t sequence = atomic_fetch_add_explicit(&gpu_clock_count, 1, memory_order_relaxed) + 1;
    if (sequence <= FRAME_TRACE_LIMIT) {
        fprintf(stderr, "SDGPU=clock|sequence=%llu|time_ns=%lld|kind=%s\n",
                (unsigned long long)sequence, (long long)timestamp, kind);
    }
}

static int64_t bootstrap_next_ns;
static unsigned bootstrap_frames;
static int software_first_frame;
static void *(*cached_wl_egl_window_create(void))(struct wl_surface*,int,int) {
    typedef void *(*fn_t)(struct wl_surface*,int,int);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        void *library=dlopen("libwayland-egl.so.1",RTLD_NOW|RTLD_GLOBAL);
        fn=library?(fn_t)dlsym(library,"wl_egl_window_create"):NULL;
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    return fn;
}
static void (*cached_wl_egl_window_resize(void))(void*,int,int,int,int) {
    typedef void (*fn_t)(void*,int,int,int,int);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"wl_egl_window_resize");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    return fn;
}
static void (*cached_sd_egl_notify_resize(void))(void*) {
    typedef void (*fn_t)(void*);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"sd_egl_notify_resize");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    return fn;
}
static void egl_cover_arm(uint64_t gen, const int *ids, int count) {
    typedef void (*fn_t)(uint64_t, const int *, int);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"sd_egl_arm_cover_capture");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    if(fn && ids && count > 0) fn(gen, ids, count);
}
static void egl_cover_cancel(uint64_t new_gen) {
    typedef void (*fn_t)(uint64_t);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"sd_egl_cancel_cover_capture");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    if(fn) fn(new_gen);
}
static void egl_cover_finish(uint64_t gen) {
    typedef void (*fn_t)(uint64_t);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"sd_egl_finish_cover_capture");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    if(fn) fn(gen);
}
static int egl_cover_wait(uint64_t gen, int id, int timeout_ms, int *w, int *h, uint32_t **px) {
    typedef int (*fn_t)(uint64_t, int, int, int *, int *, uint32_t **);
    static fn_t cached;
    fn_t fn=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!fn,0)){
        fn=(fn_t)dlsym(RTLD_DEFAULT,"sd_egl_wait_cover_capture");
        if(fn)__atomic_store_n(&cached,fn,__ATOMIC_RELEASE);
    }
    return fn ? fn(gen, id, timeout_ms, w, h, px) : -1;
}
static int create_gpu_background(void) {
    void *(*create)(struct wl_surface*,int,int)=cached_wl_egl_window_create();
    if(!create)return -1;
    gpu_background_window=create(surface,source_w,source_h);
    return gpu_background_window?sd_hwui_background_create(display,gpu_background_window):-1;
}
static _Atomic int selected_hardware=-1;
static _Atomic int headless_had_hwui=0;
static int hardware_mode(void){int value=atomic_load(&selected_hardware);if(value>=0)return value;const char *mode=getenv("SAILDROID_HWUI");return mode&&!strcmp(mode,"1");}
struct gpu_layer {
    int id,x,y,width,height,visible,pending,z,retired,opaque,is_app_window;
    int phys_x,phys_y,phys_w,phys_h;
    int color_layer,color_pending;uint32_t color;unsigned color_frames;struct color_buffer *color_buffer;
    int cpu_layer,cpu_geom_w,cpu_geom_h,cpu_format,cpu_locked;
    int cpu_locked_w,cpu_locked_h,cpu_locked_fmt;
    uint8_t *cpu_staging,*cpu_ready;
    size_t cpu_staging_cap,cpu_ready_cap;
    int cpu_ready_w,cpu_ready_h,cpu_ready_fmt,cpu_frame_pending;
    unsigned cpu_frames;
    struct color_buffer *cpu_shm[2];
    unsigned stack_order,retire_epoch;int retire_stage;
    struct wl_surface *surface;
    struct wl_subsurface *subsurface;
    struct sd_gpu_gen *current;
    struct sd_gpu_gen *gens;
    struct gpu_layer *next;
};
static struct gpu_layer *gpu_layers;
static unsigned gpu_stack_order;
static uint64_t gpu_next_gen;
static int legacy_subsurface_stack;
static struct wl_subcompositor *subcompositor;
static struct sd_gpu_graveyard gpu_graveyard;
static int gpu_graveyard_ready;
static int gpu_busy_reported;
static int cover_ready_reported;
static int graveyard_timeout_ms=-1;
static struct wl_callback *graveyard_frame_cb;
static struct wl_callback *graveyard_sync_cb;
static int teardown_requested,teardown_done,wayland_io_broken;

static int sync_gpu_busy_locked(int *out_val){
    int busy=gpu_graveyard_ready&&sd_gpu_graveyard_has_pending(&gpu_graveyard);
    if(busy!=gpu_busy_reported){
        gpu_busy_reported=busy;
        *out_val=busy;
        return 1;
    }
    return 0;
}

int sd_window_display_fd(void){
    pthread_mutex_lock(&lock);
    int fd=display?wl_display_get_fd(display):-1;
    pthread_mutex_unlock(&lock);
    return fd;
}

static void logical_rect_to_phys(int rot,int lx,int ly,int lw,int lh,
                                 int *px,int *py,int *pw,int *ph) {
    if(lw<1)lw=1;
    if(lh<1)lh=1;
    int ref_w=source_w>0?source_w:(width>0?width:1080);
    int ref_h=source_h>0?source_h:(height>0?height:2400);
    if(rot==1){
        *px=ref_w-(ly+lh);
        *py=lx;
        *pw=lh;
        *ph=lw;
    }else if(rot==3){
        *px=ly;
        *py=ref_h-(lx+lw);
        *pw=lh;
        *ph=lw;
    }else{
        *px=lx;
        *py=ly;
        *pw=lw;
        *ph=lh;
    }
}
int sd_window_display_rotation(void){
    return atomic_load_explicit(&display_rotation,memory_order_acquire);
}
static struct gpu_layer *find_gpu_layer(int id) {
    for(struct gpu_layer *p=gpu_layers;p;p=p->next)if(p->id==id)return p;
    return NULL;
}
int sd_window_gpu_logical_geometry(int id,int *logical_w,int *logical_h,
                                   int *phys_w,int *phys_h,int *rot_out) {
    pthread_mutex_lock(&lock);
    int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
    int land=(rot==1||rot==3);
    int def_w=land?(source_h>0?source_h:height):(source_w>0?source_w:width);
    int def_h=land?(source_w>0?source_w:width):(source_h>0?source_h:height);
    struct gpu_layer *p=find_gpu_layer(id);
    int lw=(p&&p->width>0)?p->width:def_w;
    int lh=(p&&p->height>0)?p->height:def_h;
    int px=0,py=0,pw=0,ph=0;
    logical_rect_to_phys(rot,p?p->x:0,p?p->y:0,lw,lh,&px,&py,&pw,&ph);
    pthread_mutex_unlock(&lock);
    if(logical_w)*logical_w=lw;
    if(logical_h)*logical_h=lh;
    if(phys_w)*phys_w=pw;
    if(phys_h)*phys_h=ph;
    if(rot_out)*rot_out=rot;
    return p!=NULL?0:-1;
}
static struct gpu_layer *gpu_layer(int id) {
    struct gpu_layer *p=find_gpu_layer(id);
    if(p)return p;
    p=calloc(1,sizeof(*p));if(!p)return NULL;
    int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
    int land=(rot==1||rot==3);
    p->id=id;
    p->width=land?source_h:source_w;
    p->height=land?source_w:source_h;
    p->visible=1;p->next=gpu_layers;gpu_layers=p;return p;
}
static void graveyard_frame_done(void *data,struct wl_callback *cb,uint32_t time) {
    (void)data;(void)time;
    wl_callback_destroy(cb);
    pthread_mutex_lock(&lock);
    if(graveyard_frame_cb==cb)graveyard_frame_cb=NULL;
    sd_gpu_graveyard_on_parent_frame(&gpu_graveyard);
    pthread_mutex_unlock(&lock);
    wake_host();
}
static const struct wl_callback_listener graveyard_frame_listener={graveyard_frame_done};
static void graveyard_sync_done(void *data,struct wl_callback *cb,uint32_t serial) {
    (void)data;(void)serial;
    wl_callback_destroy(cb);
    pthread_mutex_lock(&lock);
    if(graveyard_sync_cb==cb)graveyard_sync_cb=NULL;
    sd_gpu_graveyard_on_sync_done(&gpu_graveyard);
    pthread_mutex_unlock(&lock);
    wake_host();
}
static const struct wl_callback_listener graveyard_sync_listener={graveyard_sync_done};

static int64_t gy_clock_ns(void *ctx){(void)ctx;return monotonic_ns();}
static int gy_has_unpresented_successor(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    struct gpu_layer *p=find_gpu_layer(g->id);
    return p&&p->current&&p->current!=g&&p->current->frames_presented==0;
}
static int gy_is_layer_retired(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    struct gpu_layer *p=find_gpu_layer(g->id);
    return !p||p->retired;
}
static int gy_is_window_invisible(void *ctx){
    (void)ctx;
    return (cached_visibility==0||cached_visibility==3)&&cached_focus!=1;
}
static void gy_detach_surface(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    if(g->surface){
        wl_surface_attach((struct wl_surface*)g->surface,NULL,0,0);
        wl_surface_commit((struct wl_surface*)g->surface);
    }
    if(surface)wl_surface_commit(surface);
}
static void gy_request_parent_frame(void *ctx){
    (void)ctx;
    if(!surface||graveyard_frame_cb)return;
    graveyard_frame_cb=wl_surface_frame(surface);
    wl_callback_add_listener(graveyard_frame_cb,&graveyard_frame_listener,NULL);
    wl_surface_commit(surface);
}
static void gy_request_display_sync(void *ctx){
    (void)ctx;
    if(!display||graveyard_sync_cb)return;
    graveyard_sync_cb=wl_display_sync(display);
    wl_callback_add_listener(graveyard_sync_cb,&graveyard_sync_listener,NULL);
}
static void gy_destroy_egl_surface(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    sd_egl_destroy_fn fn=g->destroy_egl;
    void *dpy=g->egl_display;
    void *esurf=g->egl_surface;
    if(fn&&dpy&&esurf){
        pthread_mutex_unlock(&lock);
        fn(dpy,esurf);
        pthread_mutex_lock(&lock);
    }
}
static void gy_destroy_egl_window(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    if(!g->egl_window)return;
    static void (*destroy_win)(void *);
    if(!destroy_win){
        void *lib=dlopen("libwayland-egl.so.1",RTLD_NOW|RTLD_GLOBAL);
        if(lib)destroy_win=dlsym(lib,"wl_egl_window_destroy");
    }
    if(destroy_win)destroy_win(g->egl_window);
}
static void gy_destroy_subsurface(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    if(g->subsurface)wl_subsurface_destroy((struct wl_subsurface*)g->subsurface);
}
static void gy_destroy_surface(void *ctx,struct sd_gpu_gen *g){
    (void)ctx;
    if(g->surface&&!g->is_parent)wl_surface_destroy((struct wl_surface*)g->surface);
}
static void gy_on_reaped(void *ctx,struct sd_gpu_gen *g,int fence_frames,int64_t wait_ms,const char *reason){
    (void)ctx;
    if(!g->is_parent){
        struct gpu_layer *p=find_gpu_layer(g->id);
        if(p){
            if(p->current==g)p->current=NULL;
            struct sd_gpu_gen **pp=&p->gens;
            while(*pp){
                if(*pp==g){*pp=g->layer_next;break;}
                pp=&(*pp)->layer_next;
            }
        }
    }
    fprintf(stderr,"SDHWUI=surface_reaped|id=%d|gen=%llu|fence_frames=%d|wait_ms=%lld|reason=%s\n",
            g->id,(unsigned long long)g->gen,fence_frames,(long long)wait_ms,reason?reason:"ok");
    free(g);
}
static void ensure_gpu_graveyard_locked(void){
    if(gpu_graveyard_ready)return;
    struct sd_gpu_graveyard_ops ops={
        .clock_ns=gy_clock_ns,
        .has_unpresented_successor=gy_has_unpresented_successor,
        .is_layer_retired=gy_is_layer_retired,
        .is_window_invisible=gy_is_window_invisible,
        .detach_surface=gy_detach_surface,
        .request_parent_frame=gy_request_parent_frame,
        .request_display_sync=gy_request_display_sync,
        .destroy_egl_surface=gy_destroy_egl_surface,
        .destroy_egl_window=gy_destroy_egl_window,
        .destroy_subsurface=gy_destroy_subsurface,
        .destroy_surface=gy_destroy_surface,
        .on_reaped=gy_on_reaped,
    };
    sd_gpu_graveyard_init(&gpu_graveyard,&ops,NULL);
    gpu_graveyard_ready=1;
}
static void refresh_gpu_steady_fastpath_locked(void){
    if(!gpu_parent_mapped||cover_restore_requested||
       (gpu_graveyard_ready&&sd_gpu_graveyard_has_pending(&gpu_graveyard))){
        atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
        return;
    }
    for(struct gpu_layer *p=gpu_layers;p;p=p->next){
        for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
            if(g->state==SD_GPU_GEN_LIVE&&g->frames_presented<2){
                atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
                return;
            }
        }
    }
    atomic_store_explicit(&gpu_steady_fastpath,1,memory_order_release);
}
static void gpu_enqueue_parent_locked(void){
    void *dpy=NULL,*esurf=NULL;
    sd_egl_destroy_fn destroy_fn=NULL;
    sd_hwui_background_take_surface(&dpy,&esurf,&destroy_fn);
    void *win=gpu_background_window;
    gpu_background_window=NULL;
    if(!esurf&&!win)return;
    ensure_gpu_graveyard_locked();
    struct sd_gpu_gen *g=calloc(1,sizeof(*g));
    if(!g){
        if(destroy_fn&&dpy&&esurf){pthread_mutex_unlock(&lock);destroy_fn(dpy,esurf);pthread_mutex_lock(&lock);}
        return;
    }
    g->id=0;
    g->gen=++gpu_next_gen;
    g->is_parent=1;
    g->surface=surface;
    g->egl_window=win;
    g->egl_display=dpy;
    g->egl_surface=esurf;
    g->destroy_egl=destroy_fn;
    atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
    sd_gpu_graveyard_enqueue(&gpu_graveyard,g);
}
void sd_window_gpu_release_parent(void *egl_display,void *egl_surface,sd_egl_destroy_fn destroy_fn){
    int gpu_busy_emit=0,gpu_busy_val=0;
    pthread_mutex_lock(&lock);
    void *win=gpu_background_window;
    gpu_background_window=NULL;
    ensure_gpu_graveyard_locked();
    struct sd_gpu_gen *g=calloc(1,sizeof(*g));
    if(g){
        g->id=0;g->gen=++gpu_next_gen;g->is_parent=1;
        g->surface=surface;g->egl_window=win;
        g->egl_display=egl_display;g->egl_surface=egl_surface;g->destroy_egl=destroy_fn;
        atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
        sd_gpu_graveyard_enqueue(&gpu_graveyard,g);
    }
    gpu_busy_emit=sync_gpu_busy_locked(&gpu_busy_val);
    pthread_mutex_unlock(&lock);
    if(gpu_busy_emit)host_window_event("gpu-busy",gpu_busy_val);
    wake_host();
}

/* A service can initialize EGL before it receives its first Activity. Reserve
 * one process-owned Wayland connection at that point, without creating or
 * mapping a toplevel, and reuse it when the first window is started. */
void *sd_window_gpu_display(void){
 if(!hardware_mode())return NULL;
 pthread_mutex_lock(&lock);
 if(!display){display=wl_display_connect(NULL);if(display)fprintf(stderr,"SDHWUI=headless_display_reserved|toplevel=false\n");}
 void *result=display;pthread_mutex_unlock(&lock);return result;
}
void *sd_window_gpu_wl_surface(int id){
 if(!hardware_mode())return NULL;
 pthread_mutex_lock(&lock);
 void *result=NULL;
 if(id>0){
     for(struct gpu_layer *p=gpu_layers;p;p=p->next){
         if(p->id==id){
             for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
                 if(g->state==SD_GPU_GEN_LIVE&&g->surface){result=g->surface;break;}
             }
             break;
         }
     }
 }
 if(!result)result=surface;
 pthread_mutex_unlock(&lock);
 return result;
}
void sd_window_gpu_swap_started(int id, uint64_t gen) {
    uint64_t sequence = atomic_fetch_add_explicit(&gpu_swap_start_count, 1, memory_order_relaxed) + 1;
    if (sequence <= FRAME_TRACE_LIMIT) {
        fprintf(stderr,"SDGPU=swap_start|sequence=%llu|time_ns=%lld|queue=%d|generation=%llu|tid=%ld\n",
                (unsigned long long)sequence,(long long)monotonic_ns(),id,
                (unsigned long long)gen,syscall(SYS_gettid));
    }
}

/* Keep a hidden layer's last GPU buffer. Detaching NULL loses its content,
 * and a resumed unchanged HWUI tree need not submit another frame. Moving the
 * subsurface outside the parent preserves that buffer for a correct reveal. */
void sd_window_gpu_presented_gen(int id,uint64_t gen) {
    int wake=0;
    if (sd_window_gpu_timing_enabled()) {
        uint64_t sequence = atomic_fetch_add_explicit(&gpu_present_count, 1, memory_order_relaxed) + 1;
        if (sequence <= FRAME_TRACE_LIMIT) {
            fprintf(stderr,"SDGPU=swap_done|sequence=%llu|time_ns=%lld|queue=%d|generation=%llu|tid=%ld\n",
                    (unsigned long long)sequence,(long long)monotonic_ns(),id,
                    (unsigned long long)gen,syscall(SYS_gettid));
        }
    }
    if (__builtin_expect(atomic_load_explicit(&gpu_steady_fastpath, memory_order_acquire) != 0, 1)) {
        return;
    }
    pthread_mutex_lock(&lock);
    if(id>0){
        struct gpu_layer *p=find_gpu_layer(id);
        if(p){
            for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
                if(gen==0||g->gen==gen){
                    g->frames_presented++;
                    if(cover_restore_requested&&!cover_resume_frame&&p->visible&&!p->retired&&
                       p->current==g&&g->state==SD_GPU_GEN_LIVE){
                        cover_resume_frame=1;
                        wake=1;
                    }
                    if(g->frames_presented==1&&sd_gpu_graveyard_has_pending(&gpu_graveyard))wake=1;
                    if(gen!=0)break;
                }
            }
        }
    }
    if(!gpu_parent_mapped&&!gpu_first_frame_pending){
        gpu_first_frame_pending=1;
        wake=1;
    }
    if(!wake){
        refresh_gpu_steady_fastpath_locked();
    }
    pthread_mutex_unlock(&lock);
    if(wake)wake_host();
}
void sd_window_gpu_presented(void) {
    sd_window_gpu_presented_gen(0,0);
}
void sd_window_gpu_release(int id,uint64_t gen,void *egl_display,void *egl_surface,sd_egl_destroy_fn destroy_fn){
    int gpu_busy_emit=0,gpu_busy_val=0;
    pthread_mutex_lock(&lock);
    ensure_gpu_graveyard_locked();
    struct gpu_layer *p=find_gpu_layer(id);
    struct sd_gpu_gen *target=NULL;
    if(p){
        for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
            if(g->gen==gen){target=g;break;}
        }
        if(!target&&gen==0&&p->current)target=p->current;
        if(target&&p->current==target)p->current=NULL;
    }
    if(!target){
        target=calloc(1,sizeof(*target));
        if(target){target->id=id;target->gen=gen?gen:++gpu_next_gen;}
    }
    if(target){
        target->egl_display=egl_display;
        target->egl_surface=egl_surface;
        target->destroy_egl=destroy_fn;
        atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
        sd_gpu_graveyard_enqueue(&gpu_graveyard,target);
    }
    gpu_busy_emit=sync_gpu_busy_locked(&gpu_busy_val);
    pthread_mutex_unlock(&lock);
    if(gpu_busy_emit)host_window_event("gpu-busy",gpu_busy_val);
    wake_host();
}
void sd_window_gpu_z(int id,int z){
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=gpu_layer(id);
 int changed=p&&p->z!=z;
 if(changed){p->z=z;p->pending=1;}
 pthread_mutex_unlock(&lock);
 if(changed)wake_host();
}
void sd_window_gpu_set_opaque(int id,int opaque){
 if(id<=0)return;
 int norm=opaque?1:0;
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=gpu_layer(id);
 int changed=p&&p->opaque!=norm;
 if(changed){p->opaque=norm;p->pending=1;}
 pthread_mutex_unlock(&lock);
 if(changed)wake_host();
}
int sd_window_gpu_is_opaque(int id){
 if(id<=0)return 0;
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=find_gpu_layer(id);
 int res=p?p->opaque:0;
 pthread_mutex_unlock(&lock);
 return res;
}
/* A removed SurfaceControl can retain live producer references. Unmap its
 * compositor role now, keeping its wl_surface / EGL queue valid for those
 * references. A late swap cannot remap a surface with no role. */
void sd_window_gpu_retire(int id){
 pthread_mutex_lock(&lock);struct gpu_layer *p=gpu_layer(id);
 if(p&&!p->retired){p->retired=1;p->visible=0;p->color_pending=0;p->cpu_frame_pending=0;p->pending=1;}
 pthread_mutex_unlock(&lock);wake_host();
}
/* Solid SurfaceControl layers have no GLES producer. Use a real wl_shm
 * buffer for their pixels; camera/HWUI layers keep their existing EGL queues.
 * Every allocation stays mapped until the compositor releases it. */
struct color_buffer {struct wl_buffer *buffer;uint32_t *pixels;size_t size;int width,height,busy,current,wake_on_release;};
static void color_buffer_free(struct color_buffer *b){if(!b)return;wl_buffer_destroy(b->buffer);munmap(b->pixels,b->size);free(b);}
static void color_buffer_release(void *data,struct wl_buffer *buffer){(void)buffer;struct color_buffer *b=data;int wake=b->wake_on_release;b->busy=0;if(!b->current)color_buffer_free(b);else if(wake)wake_host();}
static const struct wl_buffer_listener color_buffer_listener={color_buffer_release};
static void color_buffer_drop(struct gpu_layer *p){struct color_buffer *b=p->color_buffer;p->color_buffer=NULL;if(b){b->current=0;if(!b->busy)color_buffer_free(b);}}
static void cpu_shm_drop(struct gpu_layer *p){
 for(unsigned i=0;i<2;i++){
  struct color_buffer *b=p->cpu_shm[i];p->cpu_shm[i]=NULL;
  if(b){b->current=0;b->wake_on_release=0;if(!b->busy)color_buffer_free(b);}
 }
}
enum {
 SD_HAL_PIXEL_FORMAT_YV12 = 0x32315659,
 SD_HAL_PIXEL_FORMAT_YCrCb_420_SP = 0x11, /* NV21 */
 SD_HAL_PIXEL_FORMAT_YCbCr_420_SP = 0x15, /* NV12 */
 SD_DRM_FORMAT_ARGB8888 = 0x34325241,     /* 'AR24' */
 SD_DRM_FORMAT_ABGR8888 = 0x34324241,     /* 'AB24' */
 SD_DRM_FORMAT_XRGB8888 = 0x34325258,     /* 'XR24' */
 SD_DRM_FORMAT_XBGR8888 = 0x34324258,     /* 'XB24' */
};
static inline int normalize_cpu_format(int fmt) {
 switch (fmt) {
  case SD_DRM_FORMAT_ARGB8888:
  case SD_DRM_FORMAT_XRGB8888:
   return 5; /* HAL_PIXEL_FORMAT_BGRA_8888 */
  case SD_DRM_FORMAT_ABGR8888:
   return 1; /* HAL_PIXEL_FORMAT_RGBA_8888 */
  case SD_DRM_FORMAT_XBGR8888:
   return 2; /* HAL_PIXEL_FORMAT_RGBX_8888 */
  default:
   return fmt;
 }
}
static inline uint32_t yuv_to_argb8888(int y, int u, int v) {
 int c = y - 16;
 int d = u - 128;
 int e = v - 128;
 int r = (298 * c + 409 * e + 128) >> 8;
 int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
 int b = (298 * c + 516 * d + 128) >> 8;
 if (r < 0) r = 0; else if (r > 255) r = 255;
 if (g < 0) g = 0; else if (g > 255) g = 255;
 if (b < 0) b = 0; else if (b > 255) b = 255;
 return 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
static inline void swizzle_row_argb(uint32_t *dst, const uint32_t *src, size_t count);
static inline uint32_t swizzle_argb(uint32_t pixel);
static void cpu_copy_frame(uint32_t *dst,int dw,int dh,const uint8_t *src,int sw,int sh,int fmt){
 if(fmt==SD_HAL_PIXEL_FORMAT_YV12){
  int y_stride=(sw+15)&~15;
  int c_stride=((y_stride/2)+15)&~15;
  int ch=(sh+1)/2;
  const uint8_t *y_plane=src;
  const uint8_t *v_plane=y_plane+(size_t)y_stride*(size_t)sh;
  const uint8_t *u_plane=v_plane+(size_t)c_stride*(size_t)ch;
  for(int y=0;y<dh;y++){
   int sy=(int)((int64_t)y*sh/dh);
   int cy=sy>>1;
   const uint8_t *yrow=y_plane+(size_t)sy*y_stride;
   const uint8_t *vrow=v_plane+(size_t)cy*c_stride;
   const uint8_t *urow=u_plane+(size_t)cy*c_stride;
   uint32_t *drow=dst+(size_t)y*dw;
   for(int x=0;x<dw;x++){
    int sx=(int)((int64_t)x*sw/dw);
    int cx=sx>>1;
    drow[x]=yuv_to_argb8888(yrow[sx],urow[cx],vrow[cx]);
   }
  }
  return;
 }
 if(fmt==SD_HAL_PIXEL_FORMAT_YCrCb_420_SP||fmt==SD_HAL_PIXEL_FORMAT_YCbCr_420_SP){
  int y_stride=(sw+15)&~15;
  const uint8_t *y_plane=src;
  const uint8_t *uv_plane=y_plane+(size_t)y_stride*(size_t)sh;
  int nv21=(fmt==SD_HAL_PIXEL_FORMAT_YCrCb_420_SP);
  for(int y=0;y<dh;y++){
   int sy=(int)((int64_t)y*sh/dh);
   int cy=sy>>1;
   const uint8_t *yrow=y_plane+(size_t)sy*y_stride;
   const uint8_t *uvrow=uv_plane+(size_t)cy*y_stride;
   uint32_t *drow=dst+(size_t)y*dw;
   for(int x=0;x<dw;x++){
    int sx=(int)((int64_t)x*sw/dw);
    int cx=(sx>>1)<<1;
    int u=nv21?uvrow[cx+1]:uvrow[cx];
    int v=nv21?uvrow[cx]:uvrow[cx+1];
    drow[x]=yuv_to_argb8888(yrow[sx],u,v);
   }
  }
  return;
 }
 if(sw==dw&&sh==dh){
  size_t total=(size_t)dw*dh;
  if(fmt==1){
   swizzle_row_argb(dst,(const uint32_t *)src,total);
   return;
  }
  if(fmt==2){
   const uint32_t *s=(const uint32_t *)src;
   for(size_t i=0;i<total;i++)dst[i]=swizzle_argb(s[i])|0xff000000u;
   return;
  }
  if(fmt==5){
   memcpy(dst,src,total*4);
   return;
  }
  if(fmt==4){
   const uint16_t *s=(const uint16_t *)src;
   for(size_t i=0;i<total;i++){
    uint32_t v=s[i];
    uint32_t r=((v>>11)&31u)*255u/31u;
    uint32_t g=((v>>5)&63u)*255u/63u;
    uint32_t b=(v&31u)*255u/31u;
    dst[i]=0xff000000u|(r<<16)|(g<<8)|b;
   }
   return;
  }
 }
 for(int y=0;y<dh;y++){
  int sy=(int)((int64_t)y*sh/dh);
  uint32_t *drow=dst+(size_t)y*dw;
  if(fmt==4){
   const uint16_t *srow=(const uint16_t *)src+(size_t)sy*sw;
   for(int x=0;x<dw;x++){
    uint32_t v=srow[(int)((int64_t)x*sw/dw)];
    uint32_t r=((v>>11)&31u)*255u/31u;
    uint32_t g=((v>>5)&63u)*255u/63u;
    uint32_t b=(v&31u)*255u/31u;
    drow[x]=0xff000000u|(r<<16)|(g<<8)|b;
   }
  }else if(fmt==5){
   const uint32_t *srow=(const uint32_t *)src+(size_t)sy*sw;
   for(int x=0;x<dw;x++)drow[x]=srow[(int)((int64_t)x*sw/dw)];
  }else if(fmt==2){
   const uint32_t *srow=(const uint32_t *)src+(size_t)sy*sw;
   for(int x=0;x<dw;x++)drow[x]=swizzle_argb(srow[(int)((int64_t)x*sw/dw)])|0xff000000u;
  }else{
   const uint32_t *srow=(const uint32_t *)src+(size_t)sy*sw;
   for(int x=0;x<dw;x++)drow[x]=swizzle_argb(srow[(int)((int64_t)x*sw/dw)]);
  }
 }
}
static void cpu_copy_frame_rot(uint32_t *dst,int pw,int ph,const uint8_t *src,int sw,int sh,int fmt,int rot){
 if(rot!=1&&rot!=3){
  cpu_copy_frame(dst,pw,ph,src,sw,sh,fmt);
  return;
 }
 if(fmt==SD_HAL_PIXEL_FORMAT_YV12){
  int y_stride=(sw+15)&~15;
  int c_stride=((y_stride/2)+15)&~15;
  int ch=(sh+1)/2;
  const uint8_t *y_plane=src;
  const uint8_t *v_plane=y_plane+(size_t)y_stride*(size_t)sh;
  const uint8_t *u_plane=v_plane+(size_t)c_stride*(size_t)ch;
  for(int dy=0;dy<ph;dy++){
   int sx=(rot==1)?(int)((int64_t)dy*sw/ph):(int)((int64_t)(ph-1-dy)*sw/ph);
   int cx=sx>>1;
   uint32_t *drow=dst+(size_t)dy*pw;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    int cy=sy>>1;
    drow[dx]=yuv_to_argb8888(y_plane[(size_t)sy*y_stride+sx],u_plane[(size_t)cy*c_stride+cx],v_plane[(size_t)cy*c_stride+cx]);
   }
  }
  return;
 }
 if(fmt==SD_HAL_PIXEL_FORMAT_YCrCb_420_SP||fmt==SD_HAL_PIXEL_FORMAT_YCbCr_420_SP){
  int y_stride=(sw+15)&~15;
  const uint8_t *y_plane=src;
  const uint8_t *uv_plane=y_plane+(size_t)y_stride*(size_t)sh;
  int nv21=(fmt==SD_HAL_PIXEL_FORMAT_YCrCb_420_SP);
  for(int dy=0;dy<ph;dy++){
   int sx=(rot==1)?(int)((int64_t)dy*sw/ph):(int)((int64_t)(ph-1-dy)*sw/ph);
   int cx=(sx>>1)<<1;
   uint32_t *drow=dst+(size_t)dy*pw;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    int cy=sy>>1;
    const uint8_t *uvrow=uv_plane+(size_t)cy*y_stride;
    int u=nv21?uvrow[cx+1]:uvrow[cx];
    int v=nv21?uvrow[cx]:uvrow[cx+1];
    drow[dx]=yuv_to_argb8888(y_plane[(size_t)sy*y_stride+sx],u,v);
   }
  }
  return;
 }
 for(int dy=0;dy<ph;dy++){
  int sx=(rot==1)?(int)((int64_t)dy*sw/ph):(int)((int64_t)(ph-1-dy)*sw/ph);
  uint32_t *drow=dst+(size_t)dy*pw;
  if(fmt==4){
   const uint16_t *s16=(const uint16_t *)src;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    uint32_t v=s16[(size_t)sy*sw+sx];
    uint32_t r=((v>>11)&31u)*255u/31u;
    uint32_t g=((v>>5)&63u)*255u/63u;
    uint32_t b=(v&31u)*255u/31u;
    drow[dx]=0xff000000u|(r<<16)|(g<<8)|b;
   }
  }else if(fmt==5){
   const uint32_t *s32=(const uint32_t *)src;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    drow[dx]=s32[(size_t)sy*sw+sx];
   }
  }else if(fmt==2){
   const uint32_t *s32=(const uint32_t *)src;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    drow[dx]=swizzle_argb(s32[(size_t)sy*sw+sx])|0xff000000u;
   }
  }else{
   const uint32_t *s32=(const uint32_t *)src;
   for(int dx=0;dx<pw;dx++){
    int sy=(rot==1)?(int)((int64_t)(pw-1-dx)*sh/pw):(int)((int64_t)dx*sh/pw);
    drow[dx]=swizzle_argb(s32[(size_t)sy*sw+sx]);
   }
  }
 }
}
static int cpu_alloc_slot(struct color_buffer **slot_ptr,int w,int h){
 struct color_buffer *old=*slot_ptr;
 if(old&&old->width==w&&old->height==h)return 0;
 if(old){*slot_ptr=NULL;old->current=0;old->wake_on_release=0;if(!old->busy)color_buffer_free(old);}
 struct color_buffer *b=calloc(1,sizeof(*b));if(!b)return -1;
 b->width=w;b->height=h;b->size=(size_t)w*h*4;b->current=1;b->wake_on_release=1;
 int fd=memfd_create("saildroid-cpu-layer",MFD_CLOEXEC);if(fd<0){free(b);return -1;}
 if(ftruncate(fd,b->size)<0){close(fd);free(b);return -1;}
 b->pixels=mmap(NULL,b->size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);if(b->pixels==MAP_FAILED){close(fd);free(b);return -1;}
 struct wl_shm_pool *pool=wl_shm_create_pool(shm,fd,b->size);close(fd);
 if(!pool){munmap(b->pixels,b->size);free(b);return -1;}
 b->buffer=wl_shm_pool_create_buffer(pool,0,w,h,w*4,WL_SHM_FORMAT_ARGB8888);wl_shm_pool_destroy(pool);
 if(!b->buffer){munmap(b->pixels,b->size);free(b);return -1;}
 wl_buffer_add_listener(b->buffer,&color_buffer_listener,b);
 *slot_ptr=b;
 return 0;
}
int sd_window_cpu_geometry(int id,int w,int h,int fmt){
 if(id<=0||w<0||h<0||w>8192||h>8192)return -22;
 fmt=normalize_cpu_format(fmt);
 if(fmt!=0&&fmt!=1&&fmt!=2&&fmt!=4&&fmt!=5&&
    fmt!=SD_HAL_PIXEL_FORMAT_YV12&&
    fmt!=SD_HAL_PIXEL_FORMAT_YCrCb_420_SP&&
    fmt!=SD_HAL_PIXEL_FORMAT_YCbCr_420_SP){
  static int logged_bad_fmt;
  if(logged_bad_fmt<8){logged_bad_fmt++;fprintf(stderr,"SDSURFACEVIEW=cpu_unsupported_format|id=%d|fmt=%d\n",id,fmt);}
  return -22;
 }
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=gpu_layer(id);
 if(!p||p->retired||p->color_layer){pthread_mutex_unlock(&lock);return -22;}
 if(w>0&&h>0){p->cpu_geom_w=w;p->cpu_geom_h=h;}
 else if(w==0&&h==0){p->cpu_geom_w=0;p->cpu_geom_h=0;}
 if(fmt>0)p->cpu_format=fmt;
 p->cpu_layer=1;
 pthread_mutex_unlock(&lock);
 return 0;
}
int sd_window_cpu_query(int id,int *w,int *h,int *fmt){
 if(id<=0)return -22;
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=find_gpu_layer(id);
 if(!p){pthread_mutex_unlock(&lock);return -22;}
 if(w)*w=p->cpu_geom_w>0?p->cpu_geom_w:(p->width>0?p->width:source_w);
 if(h)*h=p->cpu_geom_h>0?p->cpu_geom_h:(p->height>0?p->height:source_h);
 if(fmt)*fmt=p->cpu_format>0?p->cpu_format:1;
 pthread_mutex_unlock(&lock);
 return 0;
}
int sd_window_cpu_lock(int id,int *out_w,int *out_h,int *out_stride,int *out_fmt,void **out_bits){
 if(id<=0||!out_w||!out_h||!out_stride||!out_fmt||!out_bits)return -22;
 pthread_mutex_lock(&lock);
 if(teardown_requested||teardown_done){pthread_mutex_unlock(&lock);return -19;}
 struct gpu_layer *p=gpu_layer(id);
 if(!p||p->retired||p->color_layer||p->cpu_locked){pthread_mutex_unlock(&lock);return -22;}
 if(p->current&&p->current->state==SD_GPU_GEN_LIVE){pthread_mutex_unlock(&lock);return -16;}
 int w=p->cpu_geom_w>0?p->cpu_geom_w:(p->width>0?p->width:source_w);
 int h=p->cpu_geom_h>0?p->cpu_geom_h:(p->height>0?p->height:source_h);
 int fmt=p->cpu_format>0?p->cpu_format:1;
 if(w<1||h<1||w>8192||h>8192){pthread_mutex_unlock(&lock);return -22;}
 int stride=w;
 size_t need=0;
 if(fmt==SD_HAL_PIXEL_FORMAT_YV12){
  stride=(w+15)&~15;
  int c_stride=((stride/2)+15)&~15;
  int ch=(h+1)/2;
  need=(size_t)stride*(size_t)h+2u*(size_t)c_stride*(size_t)ch;
 }else if(fmt==SD_HAL_PIXEL_FORMAT_YCrCb_420_SP||fmt==SD_HAL_PIXEL_FORMAT_YCbCr_420_SP){
  stride=(w+15)&~15;
  int ch=(h+1)/2;
  need=(size_t)stride*(size_t)(h+ch);
 }else{
  size_t bpp=(fmt==4)?2u:4u;
  need=(size_t)w*(size_t)h*bpp;
 }
 if(p->cpu_staging_cap<need){
  uint8_t *buf=realloc(p->cpu_staging,need);
  if(!buf){pthread_mutex_unlock(&lock);return -12;}
  p->cpu_staging=buf;p->cpu_staging_cap=need;
 }
 p->cpu_layer=1;
 p->cpu_locked=1;
 p->cpu_locked_w=w;p->cpu_locked_h=h;p->cpu_locked_fmt=fmt;
 *out_w=w;*out_h=h;*out_stride=stride;*out_fmt=fmt;*out_bits=p->cpu_staging;
 pthread_mutex_unlock(&lock);
 return 0;
}
int sd_window_cpu_post(int id){
 if(id<=0)return -22;
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=find_gpu_layer(id);
 if(!p||!p->cpu_locked||!p->cpu_staging){pthread_mutex_unlock(&lock);return -22;}
 uint8_t *tmp=p->cpu_ready;size_t tmp_cap=p->cpu_ready_cap;
 p->cpu_ready=p->cpu_staging;p->cpu_ready_cap=p->cpu_staging_cap;
 p->cpu_staging=tmp;p->cpu_staging_cap=tmp_cap;
 p->cpu_ready_w=p->cpu_locked_w;p->cpu_ready_h=p->cpu_locked_h;p->cpu_ready_fmt=p->cpu_locked_fmt;
 p->cpu_locked=0;
 p->cpu_frame_pending=1;
 p->pending=1;
 pthread_mutex_unlock(&lock);
 wake_host();
 return 0;
}
int sd_window_color(int id,float red,float green,float blue){
 if(id<=0)return -1;
 pthread_mutex_lock(&lock);struct gpu_layer *p=gpu_layer(id);
 if(!p||p->retired||p->gens){pthread_mutex_unlock(&lock);return -1;}
 p->color_layer=1;p->color=0xff000000u|((uint32_t)(red*255.f+.5f)<<16)|((uint32_t)(green*255.f+.5f)<<8)|(uint32_t)(blue*255.f+.5f);p->color_pending=1;p->pending=1;
 pthread_mutex_unlock(&lock);wake_host();return 0;
}
static void set_empty_input_region(struct wl_surface *s){
 if(!compositor||!s)return;
 struct wl_region *reg=wl_compositor_create_region(compositor);
 if(!reg)return;
 wl_surface_set_input_region(s,reg);
 wl_region_destroy(reg);
}
static void apply_opaque_region_locked(struct wl_surface *s,int opaque,int w,int h){
 if(!compositor||!s)return;
 if(opaque&&w>0&&h>0){
  struct wl_region *reg=wl_compositor_create_region(compositor);
  if(!reg)return;
  wl_region_add(reg,0,0,w,h);
  wl_surface_set_opaque_region(s,reg);
  wl_region_destroy(reg);
 }else{
  wl_surface_set_opaque_region(s,NULL);
 }
}
static int color_present(struct gpu_layer *p){
 if(p->width<1||p->height<1||p->width>8192||p->height>8192)return -1;
 int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
 int px=0,py=0,pw=0,ph=0;
 logical_rect_to_phys(rot,p->x,p->y,p->width,p->height,&px,&py,&pw,&ph);
 p->phys_x=px;p->phys_y=py;p->phys_w=pw;p->phys_h=ph;
 struct color_buffer *b=calloc(1,sizeof(*b));if(!b)return -1;
 b->width=pw;b->height=ph;b->size=(size_t)b->width*b->height*4;
 int fd=memfd_create("saildroid-solid-layer",MFD_CLOEXEC);if(fd<0){free(b);return -1;}
 if(ftruncate(fd,b->size)<0){close(fd);free(b);return -1;}
 b->pixels=mmap(NULL,b->size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);if(b->pixels==MAP_FAILED){close(fd);free(b);return -1;}
 struct wl_shm_pool *pool=wl_shm_create_pool(shm,fd,b->size);close(fd);
 b->buffer=wl_shm_pool_create_buffer(pool,0,b->width,b->height,b->width*4,WL_SHM_FORMAT_ARGB8888);wl_shm_pool_destroy(pool);
 wl_buffer_add_listener(b->buffer,&color_buffer_listener,b);for(size_t i=0;i<b->size/4;i++)b->pixels[i]=p->color;
 if(!p->surface){p->surface=wl_compositor_create_surface(compositor);set_empty_input_region(p->surface);p->subsurface=wl_subcompositor_get_subsurface(subcompositor,p->surface,surface);p->stack_order=++gpu_stack_order;wl_subsurface_set_desync(p->subsurface);int show_color=p->visible&&gpu_parent_mapped;wl_subsurface_set_position(p->subsurface,show_color?px:-4*source_w,show_color?py:-4*source_h);}
 color_buffer_drop(p);p->color_buffer=b;b->current=1;b->busy=1;
 wl_surface_attach(p->surface,b->buffer,0,0);wl_surface_damage(p->surface,0,0,b->width,b->height);wl_surface_commit(p->surface);p->color_pending=0;p->color_frames++;
 fprintf(stderr,"SDSURFACEVIEW=color_shm|id=%d|frame=%u|size=%dx%d|egl_queue=false\n",p->id,p->color_frames,b->width,b->height);return 0;
}
static int cpu_present(struct gpu_layer *p){
 if(p->width<1||p->height<1||p->width>8192||p->height>8192||!p->cpu_ready||p->cpu_ready_w<1||p->cpu_ready_h<1)return -1;
 int slot=-1;
 for(int i=0;i<2;i++){if(!p->cpu_shm[i]||!p->cpu_shm[i]->busy){slot=i;break;}}
 if(slot<0)return 1; /* compositor still holds both slots; release callback will wake */
 int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
 int px=0,py=0,pw=0,ph=0;
 logical_rect_to_phys(rot,p->x,p->y,p->width,p->height,&px,&py,&pw,&ph);
 p->phys_x=px;p->phys_y=py;p->phys_w=pw;p->phys_h=ph;
 if(cpu_alloc_slot(&p->cpu_shm[slot],pw,ph)!=0)return -1;
 struct color_buffer *b=p->cpu_shm[slot];
 cpu_copy_frame_rot(b->pixels,b->width,b->height,p->cpu_ready,p->cpu_ready_w,p->cpu_ready_h,p->cpu_ready_fmt,rot);
 int created=0;
 if(!p->surface){
  p->surface=wl_compositor_create_surface(compositor);
  if(!p->surface)return -1;
  set_empty_input_region(p->surface);
  p->subsurface=wl_subcompositor_get_subsurface(subcompositor,p->surface,surface);
  if(!p->subsurface){wl_surface_destroy(p->surface);p->surface=NULL;return -1;}
  p->stack_order=++gpu_stack_order;
  wl_subsurface_set_desync(p->subsurface);
  wl_subsurface_set_position(p->subsurface,p->visible?px:-4*source_w,p->visible?py:-4*source_h);
  created=1;
 }
 b->busy=1;
 wl_surface_attach(p->surface,b->buffer,0,0);
 wl_surface_damage(p->surface,0,0,b->width,b->height);
 wl_surface_commit(p->surface);
 p->cpu_frame_pending=0;
 p->cpu_frames++;
 if(p->cpu_frames==1||created){
  fprintf(stderr,"SDSURFACEVIEW=cpu_shm|id=%d|frame=%u|src=%dx%d|dst=%dx%d|fmt=%d|z=%d|pos=%d,%d|vis=%d|rot=%d\n",
          p->id,p->cpu_frames,p->cpu_ready_w,p->cpu_ready_h,b->width,b->height,p->cpu_ready_fmt,p->z,px,py,p->visible,rot);
 }
 return 0;
}
struct stack_item {
    int z,id,x,y,visible;
    uint64_t gen;
    unsigned *stack_order_ptr;
    struct wl_surface *surface;
    struct wl_subsurface **subsurface_ptr;
};
static int stack_item_less(const struct stack_item *a,const struct stack_item *b){
    if(a->z!=b->z)return a->z<b->z;
    if(a->id!=b->id)return a->id<b->id;
    return a->gen<b->gen;
}
/* Keep retired child roles outside the parent until fenced graveyard reap.
 * A frame callback alone is a pacing event; the graveyard detaches NULL and
 * waits 3 parent frames before calling real eglDestroySurface. */
static void gpu_apply_layout(void) {
    if(!hardware_mode()&&!sd_gpu_graveyard_has_pending(&gpu_graveyard))return;
    ensure_gpu_graveyard_locked();
    int changed=0;
    if(hardware_mode()){
        for(struct gpu_layer *p=gpu_layers;p;p=p->next){
            if(p->color_layer&&!p->retired&&p->color_pending){
                if(p->width<=0||p->height<=0){p->color_pending=0;continue;}
                if(color_present(p)!=0){fprintf(stderr,"SDSURFACEVIEW=color_shm_failed|id=%d|size=%dx%d\n",p->id,p->width,p->height);p->color_pending=0;continue;}
                p->pending=1;
            }
            if(p->cpu_layer&&!p->retired&&p->cpu_frame_pending){
                if(p->width<=0||p->height<=0)continue;
                int rc=cpu_present(p);
                if(rc==0)p->pending=1;
                else if(rc<0)p->cpu_frame_pending=0;
            }
        }
        void (*resize)(void*,int,int,int,int)=NULL;
        void (*notify_egl_resize)(void*)=NULL;
        int notify_egl_checked=0;
        int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
        for(struct gpu_layer *p=gpu_layers;p;p=p->next){
            int px=0,py=0,pw=0,ph=0;
            logical_rect_to_phys(rot,p->x,p->y,p->width,p->height,&px,&py,&pw,&ph);
            p->phys_x=px;p->phys_y=py;p->phys_w=pw;p->phys_h=ph;
            if(p->pending&&(p->color_layer||p->cpu_layer)&&p->surface){
                if(p->retired){
                    wl_surface_attach(p->surface,NULL,0,0);
                    wl_surface_commit(p->surface);
                    if(p->subsurface){
                        wl_subsurface_destroy(p->subsurface);
                        p->subsurface=NULL;
                    }
                    color_buffer_drop(p);
                    cpu_shm_drop(p);
                    if(!p->cpu_locked){
                        free(p->cpu_staging);p->cpu_staging=NULL;p->cpu_staging_cap=0;
                        free(p->cpu_ready);p->cpu_ready=NULL;p->cpu_ready_cap=0;
                    }
                    if(p->retire_stage==0){
                        p->retire_stage=3;
                        fprintf(stderr,"SDHWUI=layer_retired|id=%d|producer_queue=shm|compositor_role=detached\n",p->id);
                    }
                    p->pending=0;changed=1;continue;
                }
                int show_layer=p->visible&&(!p->color_layer||gpu_parent_mapped);
                if(p->subsurface)wl_subsurface_set_position(p->subsurface,show_layer?px:-4*source_w,show_layer?py:-4*source_h);
                changed=1;p->pending=0;
                continue;
            }
            int layer_pending=p->pending;
            for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
                if(g->state>=SD_GPU_GEN_R1_DETACH)continue;
                if(!layer_pending&&!g->pending)continue;
                int size_changed=(g->width!=pw||g->height!=ph);
                g->x=px;g->y=py;g->width=pw;g->height=ph;g->z=p->z;
                g->visible=p->retired?0:p->visible;
                if(p->retired){
                    if(g->subsurface)wl_subsurface_set_position((struct wl_subsurface*)g->subsurface,-4*source_w,-4*source_h);
                    if(p->retire_stage==0){
                        p->retire_stage=3;
                        fprintf(stderr,"SDHWUI=layer_retired|id=%d|producer_queue=retained|compositor_role=offscreen-until-reap\n",p->id);
                    }
                }else{
                    if(g->subsurface)wl_subsurface_set_position((struct wl_subsurface*)g->subsurface,g->visible?g->x:-4*source_w,g->visible?g->y:-4*source_h);
                    if(g->surface)apply_opaque_region_locked((struct wl_surface*)g->surface,p->opaque,g->width,g->height);
                    if(size_changed&&g->egl_window&&g->state==SD_GPU_GEN_LIVE){
                        if(!resize)resize=cached_wl_egl_window_resize();
                        if(resize)resize(g->egl_window,g->width,g->height,0,0);
                        if(!notify_egl_checked){notify_egl_resize=cached_sd_egl_notify_resize();notify_egl_checked=1;}
                        if(notify_egl_resize)notify_egl_resize(g->egl_window);
                    }
                }
                g->pending=0;
                changed=1;
            }
            if(layer_pending)p->pending=0;
        }
        if(gpu_first_frame_pending&&!gpu_parent_mapped){
            gpu_first_frame_pending=0;
            const char *backdrop=NULL;
            if(ensure_parent_backdrop_locked()==0){
                commit_parent_backdrop_locked();
                backdrop="shm";
            }else if(sd_hwui_background_present()==0){
                backdrop="egl";
            }else fprintf(stderr,"SDHOST=startup_backdrop_failed\n");
            if(backdrop){
                if(gpu_startup_mapped)fprintf(stderr,"SDHOST=startup_backdrop_replaced|wayland=%s\n",backdrop);
                gpu_parent_mapped=1;
                for(struct gpu_layer *p=gpu_layers;p;p=p->next){
                    if(p->color_layer&&!p->retired&&p->visible&&p->subsurface){
                        wl_subsurface_set_position(p->subsurface,p->phys_x,p->phys_y);
                        changed=1;
                    }
                }
                host_window_event("first-frame",1);
                fprintf(stderr,"SDHWUI=first_app_frame_presented|parent_mapped=true\n");
            }
        }
        if(changed){
            size_t count=0;
            for(struct gpu_layer *p=gpu_layers;p;p=p->next){
                if(p->retired)continue;
                if((p->color_layer||p->cpu_layer)&&p->subsurface)count++;
                for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
                    if(g->subsurface&&g->state<=SD_GPU_GEN_R0_KEEP)count++;
                }
            }
            struct stack_item *items=calloc(count?count:1,sizeof(*items));
            if(!items){fprintf(stderr,"SDHWUI=layer_stack_failed|reason=allocation\n");}
            else{
                size_t used=0;
                for(struct gpu_layer *p=gpu_layers;p;p=p->next){
                    if(p->retired)continue;
                    if((p->color_layer||p->cpu_layer)&&p->subsurface){
                        items[used++]=(struct stack_item){p->z,p->id,p->phys_x,p->phys_y,p->visible,0,&p->stack_order,p->surface,&p->subsurface};
                    }
                    for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
                        if(g->subsurface&&g->state<=SD_GPU_GEN_R0_KEEP){
                            items[used++]=(struct stack_item){p->z,p->id,g->x,g->y,p->visible,g->gen,&g->stack_order,(struct wl_surface*)g->surface,(struct wl_subsurface**)&g->subsurface};
                        }
                    }
                }
                for(size_t i=1;i<used;i++){
                    struct stack_item key=items[i];size_t j=i;
                    while(j>0&&stack_item_less(&key,&items[j-1])){items[j]=items[j-1];j--;}
                    items[j]=key;
                }
                int reorder=0;
                for(size_t i=1;i<used;i++){
                    if(*items[i-1].stack_order_ptr>*items[i].stack_order_ptr){reorder=1;break;}
                }
                if(legacy_subsurface_stack&&reorder){
                    size_t keep=used?1:0;
                    while(keep<used&&*items[keep-1].stack_order_ptr<*items[keep].stack_order_ptr)keep++;
                    for(size_t i=keep;i<used;i++){wl_subsurface_destroy(*items[i].subsurface_ptr);*items[i].subsurface_ptr=NULL;}
                    for(size_t i=keep;i<used;i++){
                        *items[i].subsurface_ptr=wl_subcompositor_get_subsurface(subcompositor,items[i].surface,surface);
                        *items[i].stack_order_ptr=++gpu_stack_order;
                        wl_subsurface_set_desync(*items[i].subsurface_ptr);
                        wl_subsurface_set_position(*items[i].subsurface_ptr,items[i].visible?items[i].x:-4*source_w,items[i].visible?items[i].y:-4*source_h);
                        wl_surface_commit(items[i].surface);
                        fprintf(stderr,"SDHWUI=layer_restack|id=%d|gen=%llu|z=%d|mode=qt-role-order|retained_prefix=%zu\n",items[i].id,(unsigned long long)items[i].gen,items[i].z,keep);
                    }
                }else if(!legacy_subsurface_stack){
                    for(size_t i=0;i<used;i++)wl_subsurface_place_above(*items[i].subsurface_ptr,i?items[i-1].surface:surface);
                }
                free(items);
            }
        }
        if(changed&&surface)wl_surface_commit(surface);
    }
    graveyard_timeout_ms=sd_gpu_graveyard_step(&gpu_graveyard,0);
    if(!sd_gpu_graveyard_has_pending(&gpu_graveyard)){
        if(graveyard_frame_cb){wl_callback_destroy(graveyard_frame_cb);graveyard_frame_cb=NULL;}
        if(graveyard_sync_cb){wl_callback_destroy(graveyard_sync_cb);graveyard_sync_cb=NULL;}
    }
}
static void gpu_safe_teardown(void){
    pthread_mutex_lock(&lock);
    atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
    ensure_gpu_graveyard_locked();
    gpu_enqueue_parent_locked();
    for(struct gpu_layer *p=gpu_layers;p;p=p->next){
        if((p->color_layer||p->cpu_layer)&&p->surface){
            wl_surface_attach(p->surface,NULL,0,0);
            wl_surface_commit(p->surface);
            color_buffer_drop(p);
            cpu_shm_drop(p);
        }
        free(p->cpu_staging);p->cpu_staging=NULL;p->cpu_staging_cap=0;
        free(p->cpu_ready);p->cpu_ready=NULL;p->cpu_ready_cap=0;
        for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
            if(g->state==SD_GPU_GEN_LIVE){
                sd_gpu_graveyard_enqueue(&gpu_graveyard,g);
            }
        }
        p->current=NULL;
    }
    if(surface)wl_surface_commit(surface);
    int64_t deadline=monotonic_ns()+450LL*1000000LL;
    while(sd_gpu_graveyard_has_pending(&gpu_graveyard)&&display&&!wayland_io_broken){
        int wait_ms=sd_gpu_graveyard_step(&gpu_graveyard,1);
        if(!sd_gpu_graveyard_has_pending(&gpu_graveyard))break;
        int64_t left_ns=deadline-monotonic_ns();
        if(left_ns<=0)break;
        int left_ms=(int)((left_ns+999999LL)/1000000LL);
        if(wait_ms<0||wait_ms>left_ms)wait_ms=left_ms;
        pthread_mutex_unlock(&lock);
        while(wl_display_prepare_read(display)!=0){
            if(wl_display_dispatch_pending(display)<0){wayland_io_broken=1;break;}
        }
        if(!wayland_io_broken){
            wl_display_flush(display);
            struct pollfd pfd={wl_display_get_fd(display),POLLIN,0};
            int n=poll(&pfd,1,wait_ms);
            if(n>0&&(pfd.revents&POLLIN)){
                if(wl_display_read_events(display)<0)wayland_io_broken=1;
                else if(wl_display_dispatch_pending(display)<0)wayland_io_broken=1;
            }else{
                wl_display_cancel_read(display);
                if(n<0&&errno!=EINTR)wayland_io_broken=1;
            }
        }
        pthread_mutex_lock(&lock);
    }
    sd_gpu_graveyard_force_reap_all(&gpu_graveyard,"teardown-force");
    if(graveyard_frame_cb){wl_callback_destroy(graveyard_frame_cb);graveyard_frame_cb=NULL;}
    if(graveyard_sync_cb){wl_callback_destroy(graveyard_sync_cb);graveyard_sync_cb=NULL;}
    int gpu_busy_val=0;
    int gpu_busy_emit=sync_gpu_busy_locked(&gpu_busy_val);
    pthread_mutex_unlock(&lock);
    if(gpu_busy_emit)host_window_event("gpu-busy",gpu_busy_val);
}
void sd_window_gpu_layout(int id,int x,int y,int w,int h,int visible) {
    pthread_mutex_lock(&lock);
    struct gpu_layer *p=gpu_layer(id);
    if(p&&p->retired)visible=0;
    int changed=p&&(p->x!=x||p->y!=y||p->width!=w||p->height!=h||p->visible!=visible);
    if(changed){
        if(p->color_layer&&(p->width!=w||p->height!=h))p->color_pending=1;
        if(p->cpu_layer&&(p->width!=w||p->height!=h)&&p->cpu_ready)p->cpu_frame_pending=1;
        p->x=x;p->y=y;p->width=w;p->height=h;p->visible=visible;p->pending=1;
    }
    pthread_mutex_unlock(&lock);
    if(changed)wake_host();
}
void *sd_window_gpu_window_acquire(int id,uint64_t *gen_out){
    if(gen_out)*gen_out=0;
    if(!hardware_mode()||id<1)return NULL;
    pthread_mutex_lock(&lock);
    if(teardown_requested||teardown_done||!surface||!display){pthread_mutex_unlock(&lock);return NULL;}
    ensure_gpu_graveyard_locked();
    struct gpu_layer *p=gpu_layer(id);
    if(!p||p->color_layer){pthread_mutex_unlock(&lock);return NULL;}
    if(p->cpu_layer){
        if(p->surface||p->cpu_locked){pthread_mutex_unlock(&lock);return NULL;}
        p->cpu_layer=0;p->cpu_frame_pending=0;
    }
    if(p->current&&!p->current->bound_egl&&p->current->state==SD_GPU_GEN_LIVE&&p->current->egl_window){
        p->current->bound_egl=1;
        if(gen_out)*gen_out=p->current->gen;
        void *res=p->current->egl_window;
        pthread_mutex_unlock(&lock);
        return res;
    }
    struct sd_gpu_gen *g=calloc(1,sizeof(*g));
    if(!g){pthread_mutex_unlock(&lock);return NULL;}
    g->id=id;
    g->gen=++gpu_next_gen;
    g->bound_egl=1;
    g->state=SD_GPU_GEN_LIVE;
    int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
    int px=0,py=0,pw=0,ph=0;
    logical_rect_to_phys(rot,p->x,p->y,p->width,p->height,&px,&py,&pw,&ph);
    p->phys_x=px;p->phys_y=py;p->phys_w=pw;p->phys_h=ph;
    g->x=px;g->y=py;g->width=pw;g->height=ph;g->z=p->z;
    g->visible=p->retired?0:p->visible;
    void *(*create)(struct wl_surface*,int,int)=cached_wl_egl_window_create();
    if(subcompositor){
        g->surface=wl_compositor_create_surface(compositor);
        set_empty_input_region((struct wl_surface*)g->surface);
        if(g->surface&&p->opaque)apply_opaque_region_locked((struct wl_surface*)g->surface,1,g->width,g->height);
        if(g->surface&&!p->retired){
            g->subsurface=wl_subcompositor_get_subsurface(subcompositor,(struct wl_surface*)g->surface,surface);
            g->stack_order=++gpu_stack_order;
            g->pending=1;
            wl_subsurface_set_desync((struct wl_subsurface*)g->subsurface);
            wl_subsurface_set_position((struct wl_subsurface*)g->subsurface,g->visible?g->x:-4*source_w,g->visible?g->y:-4*source_h);
        }
        wl_surface_commit(surface);
        wl_display_flush(display);
    }
    if(create&&g->surface)g->egl_window=create((struct wl_surface*)g->surface,g->width,g->height);
    g->layer_next=p->gens;
    p->gens=g;
    p->current=g;
    p->pending=1;
    atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
    if(gen_out)*gen_out=g->gen;
    void *result=g->egl_window;
    fprintf(stderr,"SDHWUI=wayland_egl_window|id=%d|gen=%llu|logical=%dx%d|physical=%dx%d|rot=%d|window=%p\n",
            id,(unsigned long long)g->gen,p->width,p->height,g->width,g->height,rot,result);
    pthread_mutex_unlock(&lock);
    wake_host();
    return result;
}
void *sd_window_gpu_window(int id){
    uint64_t unused=0;
    return sd_window_gpu_window_acquire(id,&unused);
}
static struct xdg_wm_base *shell;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *toplevel;
static struct wl_shell *native_shell;
static struct wl_shell_surface *native_shell_surface;
static struct qt_surface_extension *surface_extension;
static struct qt_extended_surface *extended_surface;
static struct wl_callback *frame_callback;
/* Diagnostic switches for the "the app is starved of frame callbacks" question.
   Default (unset) keeps the historical behaviour: one commit is issued whenever the
   app asks for a vsync, with no buffer attached.  attach = additionally re-attach the
   buffer that is currently on screen and damage one pixel, because a commit that
   changes nothing gives the compositor no reason to composite (and the frame
   callback is only sent when it does).  empty = re-issue the bare commit. */
static int force_commit_mode,force_commit_parsed; /* 0 off, 1 attach+damage, 2 empty commit */
static struct buffer *last_attached;
static void force_commit_init(void){
    if(force_commit_parsed)return;
    force_commit_parsed=1;
    const char*v=getenv("SAILDROID_FORCE_FRAME_COMMIT");force_commit_mode=1; /* mark parsed */
    if(!v||!*v){force_commit_mode=0;return;}
    if(!strcmp(v,"attach")||!strcmp(v,"1")){force_commit_mode=1;return;}
    if(!strcmp(v,"empty")){force_commit_mode=2;return;}
    force_commit_mode=0;
}
struct buffer{
    struct wl_buffer *object;
    uint32_t *pixels;
    size_t size;
    int busy;
    int ready;
    int reserved;
    int src_w, src_h;
    int buf_w, buf_h;
    int64_t perf_sample;
    jobject direct_view;
};
static struct buffer cover_buffers[2];
static uint32_t *cover_pixels;
static int cover_width,cover_height,cover_pending;
static struct wl_buffer *parent_backdrop;
static int parent_backdrop_width,parent_backdrop_height;
static int cover_attached,cover_lifecycle_complete;
static uint64_t cover_cancel_sequence;

/* Lightweight native Wayland edge-swipe Back gesture indicator subsurface.
 * Drawn in premultiplied ARGB8888 wl_shm with zero Android View mutation and
 * zero libm dependency (Newton-Raphson sqrtf keeps DT_NEEDED minimal). */
#define BACK_IND_W 84
#define BACK_IND_H 168
#define BACK_IND_BUF 168
static struct wl_surface *back_ind_surface;
static struct wl_subsurface *back_ind_sub;
static struct wl_buffer *back_ind_buf;
static uint32_t *back_ind_pixels;
static uint32_t back_ind_tmp[BACK_IND_W * BACK_IND_H];
static size_t back_ind_size;
static uint64_t back_ind_stack_order;
static int back_ind_side, back_ind_y, back_ind_armed, back_ind_dirty, back_ind_visible;
static float back_ind_progress;

static inline float sd_fabsf(float v) { return v < 0.0f ? -v : v; }
static inline float sd_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float g = x > 1.0f ? x * 0.5f : 1.0f;
    for (int i = 0; i < 6; i++) g = 0.5f * (g + x / g);
    return g;
}

static void back_ind_destroy_locked(void) {
    if (back_ind_sub) { wl_subsurface_destroy(back_ind_sub); back_ind_sub = NULL; }
    if (back_ind_surface) { wl_surface_destroy(back_ind_surface); back_ind_surface = NULL; }
    if (back_ind_buf) { wl_buffer_destroy(back_ind_buf); back_ind_buf = NULL; }
    if (back_ind_pixels) { munmap(back_ind_pixels, back_ind_size); back_ind_pixels = NULL; back_ind_size = 0; }
    back_ind_visible = 0;
    back_ind_dirty = 0;
    back_ind_side = 0;
}

static inline uint32_t premul_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t pr = ((uint32_t)r * a + 127u) / 255u;
    uint32_t pg = ((uint32_t)g * a + 127u) / 255u;
    uint32_t pb = ((uint32_t)b * a + 127u) / 255u;
    return ((uint32_t)a << 24) | (pr << 16) | (pg << 8) | pb;
}

static void back_ind_render(uint32_t *px, int side, float progress, int armed) {
    memset(px, 0, (size_t)BACK_IND_W * BACK_IND_H * 4);
    if (progress < 0.05f) progress = 0.05f;
    if (progress > 1.0f) progress = 1.0f;
    float protrude = 26.0f + progress * 48.0f;
    float half_h = 56.0f;
    float cy = BACK_IND_H * 0.5f;
    float radius = 32.0f;
    uint8_t bg_r = armed ? 20 : 28;
    uint8_t bg_g = armed ? 124 : 34;
    uint8_t bg_b = armed ? 224 : 44;
    float max_a = armed ? 232.0f : (130.0f + progress * 68.0f);

    float chev_x = (side == 1) ? (protrude * 0.48f) : (BACK_IND_W - protrude * 0.48f);
    float chev_dir = (side == 1) ? 1.0f : -1.0f;
    float chev_arm = 11.5f + progress * 3.5f;

    for (int y = 0; y < BACK_IND_H; y++) {
        float dy = sd_fabsf((y + 0.5f) - cy);
        if (dy > half_h + 2.0f) continue;
        uint32_t *row = px + (size_t)y * BACK_IND_W;
        for (int x = 0; x < BACK_IND_W; x++) {
            float edge_d = (side == 1) ? (x + 0.5f) : (BACK_IND_W - (x + 0.5f));
            if (edge_d > protrude + 2.0f) continue;
            float qx = edge_d - (protrude - radius);
            float qy = dy - (half_h - radius);
            float dist;
            if (qx > 0.0f && qy > 0.0f) {
                dist = sd_sqrtf(qx * qx + qy * qy) - radius;
            } else {
                float mx = edge_d - protrude;
                float my = dy - half_h;
                dist = (mx > my) ? mx : my;
            }
            if (dist >= 1.5f) continue;
            float cov = (dist <= -1.0f) ? 1.0f : (1.0f - (dist + 1.0f) / 2.5f);
            if (cov < 0.0f) cov = 0.0f;
            if (cov > 1.0f) cov = 1.0f;

            float tx = chev_x - chev_dir * (chev_arm * 0.40f);
            float ex = chev_x + chev_dir * (chev_arm * 0.45f);
            float sx = (x + 0.5f) - tx;
            float sy = sd_fabsf((y + 0.5f) - cy);
            float vx = ex - tx;
            float vy = chev_arm;
            float vlen2 = vx * vx + vy * vy;
            float t = (sx * vx + sy * vy) / (vlen2 > 1e-4f ? vlen2 : 1.0f);
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float px_c = sx - t * vx;
            float py_c = sy - t * vy;
            float cdist = sd_sqrtf(px_c * px_c + py_c * py_c);
            float stroke = 2.6f;
            float arrow_cov = 0.0f;
            if (cdist < stroke + 1.2f && progress >= 0.15f) {
                arrow_cov = (cdist <= stroke - 0.5f) ? 1.0f : (stroke + 1.2f - cdist) / 1.7f;
                if (arrow_cov < 0.0f) arrow_cov = 0.0f;
                if (arrow_cov > 1.0f) arrow_cov = 1.0f;
                arrow_cov *= (armed ? 1.0f : (0.55f + 0.45f * progress));
            }
            uint8_t a = (uint8_t)(max_a * cov);
            uint8_t r = (uint8_t)(bg_r + (255 - bg_r) * arrow_cov);
            uint8_t g = (uint8_t)(bg_g + (255 - bg_g) * arrow_cov);
            uint8_t b = (uint8_t)(bg_b + (255 - bg_b) * arrow_cov);
            if (arrow_cov > 0.05f && a < (uint8_t)(245.0f * arrow_cov)) {
                a = (uint8_t)(245.0f * arrow_cov);
            }
            row[x] = premul_argb(a, r, g, b);
        }
    }
}

static void back_ind_apply_locked(void) {
    if (!back_ind_dirty) return;
    back_ind_dirty = 0;
    if (!compositor || !subcompositor || !shm || !surface || width < BACK_IND_BUF || height < BACK_IND_BUF)
        return;
    if (back_ind_side == 0 || cover_attached) {
        if (back_ind_visible && back_ind_surface && back_ind_sub) {
            wl_surface_attach(back_ind_surface, NULL, 0, 0);
            wl_subsurface_set_position(back_ind_sub, -4 * width, -4 * height);
            wl_surface_commit(back_ind_surface);
            wl_surface_commit(surface);
            back_ind_visible = 0;
        }
        return;
    }
    if (!back_ind_buf) {
        size_t sz = (size_t)BACK_IND_BUF * BACK_IND_BUF * 4;
        int fd = memfd_create("saildroid-back-ind", MFD_CLOEXEC);
        if (fd < 0) return;
        if (ftruncate(fd, (off_t)sz) < 0) { close(fd); return; }
        uint32_t *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) { close(fd); return; }
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int)sz);
        close(fd);
        if (!pool) { munmap(mem, sz); return; }
        back_ind_buf = wl_shm_pool_create_buffer(pool, 0, BACK_IND_BUF, BACK_IND_BUF, BACK_IND_BUF * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        if (!back_ind_buf) { munmap(mem, sz); return; }
        back_ind_pixels = mem;
        back_ind_size = sz;
    }
    if (!back_ind_surface) {
        back_ind_surface = wl_compositor_create_surface(compositor);
        if (!back_ind_surface) return;
        set_empty_input_region(back_ind_surface);
    }
    if (back_ind_sub && legacy_subsurface_stack && back_ind_stack_order < gpu_stack_order) {
        wl_subsurface_destroy(back_ind_sub);
        back_ind_sub = NULL;
    }
    if (!back_ind_sub) {
        back_ind_sub = wl_subcompositor_get_subsurface(subcompositor, back_ind_surface, surface);
        if (!back_ind_sub) return;
        wl_subsurface_set_desync(back_ind_sub);
        back_ind_stack_order = ++gpu_stack_order;
    }
    if (!legacy_subsurface_stack) {
        struct wl_surface *top_surf = surface;
        uint64_t best_order = 0;
        for (struct gpu_layer *p = gpu_layers; p; p = p->next) {
            if (p->retired) continue;
            if ((p->color_layer || p->cpu_layer) && p->surface && p->stack_order > best_order) {
                best_order = p->stack_order;
                top_surf = p->surface;
            }
            for (struct sd_gpu_gen *g = p->gens; g; g = g->layer_next) {
                if (g->surface && g->state <= SD_GPU_GEN_R0_KEEP && g->stack_order > best_order) {
                    best_order = g->stack_order;
                    top_surf = (struct wl_surface *)g->surface;
                }
            }
        }
        wl_subsurface_place_above(back_ind_sub, top_surf);
    }
    back_ind_render(back_ind_tmp, back_ind_side, back_ind_progress, back_ind_armed);
    memset(back_ind_pixels, 0, back_ind_size);
    int rot = atomic_load_explicit(&display_rotation, memory_order_acquire);
    int px = 0, py = 0;
    if (rot == 1) {
        int dy_off = (back_ind_side == 1) ? 0 : (BACK_IND_BUF - BACK_IND_W);
        for (int ly = 0; ly < BACK_IND_H; ly++) {
            int dx = (BACK_IND_BUF - 1) - ly;
            for (int lx = 0; lx < BACK_IND_W; lx++) {
                int dy = dy_off + lx;
                back_ind_pixels[(size_t)dy * BACK_IND_BUF + dx] = back_ind_tmp[(size_t)ly * BACK_IND_W + lx];
            }
        }
        px = (width - back_ind_y) - BACK_IND_BUF / 2;
        if (px < 0) px = 0;
        if (px > width - BACK_IND_BUF) px = width - BACK_IND_BUF;
        py = (back_ind_side == 1) ? 0 : (height - BACK_IND_BUF);
    } else if (rot == 3) {
        int dy_base = (back_ind_side == 1) ? (BACK_IND_BUF - 1) : (BACK_IND_W - 1);
        for (int ly = 0; ly < BACK_IND_H; ly++) {
            int dx = ly;
            for (int lx = 0; lx < BACK_IND_W; lx++) {
                int dy = dy_base - lx;
                back_ind_pixels[(size_t)dy * BACK_IND_BUF + dx] = back_ind_tmp[(size_t)ly * BACK_IND_W + lx];
            }
        }
        px = back_ind_y - BACK_IND_BUF / 2;
        if (px < 0) px = 0;
        if (px > width - BACK_IND_BUF) px = width - BACK_IND_BUF;
        py = (back_ind_side == 1) ? (height - BACK_IND_BUF) : 0;
    } else {
        int dx_off = (back_ind_side == 1) ? 0 : (BACK_IND_BUF - BACK_IND_W);
        for (int ly = 0; ly < BACK_IND_H; ly++) {
            memcpy(back_ind_pixels + (size_t)ly * BACK_IND_BUF + dx_off,
                   back_ind_tmp + (size_t)ly * BACK_IND_W, BACK_IND_W * 4);
        }
        px = (back_ind_side == 1) ? 0 : (width - BACK_IND_BUF);
        py = back_ind_y - BACK_IND_BUF / 2;
        if (py < 0) py = 0;
        if (py > height - BACK_IND_BUF) py = height - BACK_IND_BUF;
    }
    wl_subsurface_set_position(back_ind_sub, px, py);
    wl_surface_attach(back_ind_surface, back_ind_buf, 0, 0);
    wl_surface_damage(back_ind_surface, 0, 0, BACK_IND_BUF, BACK_IND_BUF);
    wl_surface_commit(back_ind_surface);
    wl_surface_commit(surface);
    back_ind_visible = 1;
}

/* Direct-to-shm mode (SAILDROID_DIRECT_SHM=1): the UI thread copies the Java pixel
   array straight into the spare wl_shm buffer instead of into a staging array that
   the window thread then copies again. Same output, one full-screen copy less. The
   staging array stays for the default path, so the change is opt-in and A/B-able. */
static int direct_shm;
/* Direct copy: Java copies Bitmap pixels straight into the spare shm buffer
   (SAILDROID_DIRECT_COPY). Bitmap ARGB_8888 memory is RGBA byte order, i.e.
   the wl_shm format WL_SHM_FORMAT_ABGR8888; if Lipstick does not advertise it
   the path stays off and Java falls back to the int[] staging path. */
static int direct_copy;
static int shm_has_abgr8888;
/* Opaque layers may also use XBGR8888: same RGBA byte order, alpha ignored. */
static int shm_has_xbgr8888;
static int direct_target = -1;
/* sizeof-check: copies that come from an int[] carry 0xAARRGGBB words. When the
   buffers are ABGR8888 (direct-copy mode) the memory order is R,G,B,A, so a word
   written by the staging path has to swap red and blue; the direct path already
   writes RGBA bytes and must not be swizzled. */
static int abgr_buffers(void);
static inline uint32_t swizzle_argb(uint32_t pixel){
    return (pixel&0xff00ff00u)|((pixel&0x00ff0000u)>>16)|((pixel&0x000000ffu)<<16);
}
static inline uint32_t swizzle_if_needed(uint32_t pixel){
    return abgr_buffers()?swizzle_argb(pixel):pixel;
}
static inline void swizzle_row_argb(uint32_t *dst, const uint32_t *src, size_t count) {
    size_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    for (; i + 16 <= count; i += 16) {
        uint8x16x4_t px = vld4q_u8((const uint8_t *)(src + i));
        uint8x16_t tmp = px.val[0];
        px.val[0] = px.val[2];
        px.val[2] = tmp;
        vst4q_u8((uint8_t *)(dst + i), px);
    }
#endif
    for (; i < count; i++) dst[i] = swizzle_argb(src[i]);
}
static void copy_scaled(uint32_t*dst,const uint32_t*src,int sw,int sh,int dw,int dh){
    const int swizzle=abgr_buffers();
    int rot=atomic_load_explicit(&display_rotation,memory_order_relaxed);
    if((rot==1||rot==3)&&sw>sh&&dw<dh){
        for(int dy=0;dy<dh;dy++){
            int sx=(rot==1)?(int)((int64_t)dy*sw/dh):(int)((int64_t)(dh-1-dy)*sw/dh);
            uint32_t *drow=dst+(size_t)dy*dw;
            for(int dx=0;dx<dw;dx++){
                int sy=(rot==1)?(int)((int64_t)(dw-1-dx)*sh/dw):(int)((int64_t)dx*sh/dw);
                uint32_t p=src[(size_t)sy*sw+sx];
                drow[dx]=swizzle?swizzle_argb(p):p;
            }
        }
        return;
    }
    if(sw==dw&&sh==dh){
        if(!swizzle){memcpy(dst,src,(size_t)dw*dh*4);return;}
        swizzle_row_argb(dst,src,(size_t)dw*dh);
        return;
    }
    if(dw==sw*2&&dh==sh*2){
        for(int sy=0;sy<sh;sy++){
            const uint32_t *srow=src+(size_t)sy*sw;
            uint32_t *drow0=dst+(size_t)(sy*2)*dw;
            uint32_t *drow1=drow0+dw;
            int x=0;
            if(!swizzle){
#if defined(__aarch64__) && defined(__ARM_NEON)
                for(;x+4<=sw;x+=4){
                    uint32x4_t v=vld1q_u32(srow+x);
                    uint32x4_t lo=vzip1q_u32(v,v);
                    uint32x4_t hi=vzip2q_u32(v,v);
                    vst1q_u32(drow0+x*2,lo);
                    vst1q_u32(drow0+x*2+4,hi);
                }
#endif
                for(;x<sw;x++){uint32_t v=srow[x];drow0[x*2]=v;drow0[x*2+1]=v;}
            }else{
#if defined(__aarch64__) && defined(__ARM_NEON)
                for(;x+16<=sw;x+=16){
                    uint8x16x4_t px=vld4q_u8((const uint8_t *)(srow+x));
                    uint8x16_t tmp=px.val[0];px.val[0]=px.val[2];px.val[2]=tmp;
                    uint32_t swz[16];
                    vst4q_u8((uint8_t *)swz,px);
                    for(int k=0;k<16;k+=4){
                        uint32x4_t v=vld1q_u32(swz+k);
                        vst1q_u32(drow0+(x+k)*2,vzip1q_u32(v,v));
                        vst1q_u32(drow0+(x+k)*2+4,vzip2q_u32(v,v));
                    }
                }
#endif
                for(;x<sw;x++){uint32_t v=swizzle_argb(srow[x]);drow0[x*2]=v;drow0[x*2+1]=v;}
            }
            memcpy(drow1,drow0,(size_t)dw*4);
        }
        return;
    }
    for(int y=0;y<dh;y++){int sy=(int)((int64_t)y*sh/dh);
        const uint32_t *srow=src+(size_t)sy*sw;
        uint32_t *drow=dst+(size_t)y*dw;
        if(!swizzle){
            for(int x=0;x<dw;x++)drow[x]=srow[(int)((int64_t)x*sw/dw)];
        }else{
            for(int x=0;x<dw;x++)drow[x]=swizzle_argb(srow[(int)((int64_t)x*sw/dw)]);
        }
    }
}
static void cover_buffer_dimensions(int *out_w, int *out_h) {
    int cw = width > 0 ? width : source_w;
    int ch = height > 0 ? height : source_h;
    /* Sailfish SwitcherItem.qml crops tall windows to its ~5:8 Cover card via
     * yScale = min(1, (windowSize.w/windowSize.h)/(card.w/card.h)). Present
     * background Cover buffers at 5:8 aspect with full-height aspect-fit so
     * Lipstick renders 100% of the app without vertical cropping. */
    if (cw > 0 && ch > 0 && (int64_t)ch * 5 > (int64_t)cw * 8) {
        ch = (cw * 8) / 5;
    }
    *out_w = cw;
    *out_h = ch;
}
static void copy_cover_fit(uint32_t *dst, const uint32_t *src, int sw, int sh, int dw, int dh) {
    const int swizzle = abgr_buffers();
    const uint32_t bg = swizzle_if_needed(0xff101820u);
    size_t total = (size_t)dw * (size_t)dh;
    for (size_t i = 0; i < total; i++) dst[i] = bg;
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    int rot = atomic_load_explicit(&display_rotation, memory_order_relaxed);
    uint32_t *rot_tmp = NULL;
    if ((rot == 1 || rot == 3) && sw > sh) {
        rot_tmp = malloc((size_t)sw * (size_t)sh * 4);
        if (rot_tmp) {
            int rw = sh, rh = sw;
            for (int dy = 0; dy < rh; dy++) {
                int sx = (rot == 1) ? dy : (sw - 1 - dy);
                uint32_t *drow = rot_tmp + (size_t)dy * rw;
                for (int dx = 0; dx < rw; dx++) {
                    int sy = (rot == 1) ? (sh - 1 - dx) : dx;
                    drow[dx] = src[(size_t)sy * sw + sx];
                }
            }
            src = rot_tmp;
            sw = rw;
            sh = rh;
        }
    }
    int fit_w, fit_h;
    if ((int64_t)sw * dh <= (int64_t)dw * sh) {
        fit_h = dh;
        fit_w = (int)(((int64_t)sw * dh + sh / 2) / sh);
    } else {
        fit_w = dw;
        fit_h = (int)(((int64_t)sh * dw + sw / 2) / sw);
    }
    if (fit_w < 1) fit_w = 1;
    if (fit_w > dw) fit_w = dw;
    if (fit_h < 1) fit_h = 1;
    if (fit_h > dh) fit_h = dh;
    int off_x = (dw - fit_w) / 2;
    int off_y = (dh - fit_h) / 2;
    int max_sx = (sw - 1) << 8;
    int max_sy = (sh - 1) << 8;
    for (int dy = 0; dy < fit_h; dy++) {
        int fy = (int)(((((int64_t)dy * 2 + 1) * sh) << 7) / fit_h) - 128;
        if (fy < 0) fy = 0;
        if (fy > max_sy) fy = max_sy;
        int y0 = fy >> 8;
        int y1 = y0 + 1 < sh ? y0 + 1 : y0;
        int wy = fy & 255;
        int iwy = 256 - wy;
        const uint32_t *srow0 = src + (size_t)y0 * sw;
        const uint32_t *srow1 = src + (size_t)y1 * sw;
        uint32_t *drow = dst + (size_t)(off_y + dy) * dw + off_x;
        for (int dx = 0; dx < fit_w; dx++) {
            int fx = (int)(((((int64_t)dx * 2 + 1) * sw) << 7) / fit_w) - 128;
            if (fx < 0) fx = 0;
            if (fx > max_sx) fx = max_sx;
            int x0 = fx >> 8;
            int x1 = x0 + 1 < sw ? x0 + 1 : x0;
            int wx = fx & 255;
            int iwx = 256 - wx;
            uint32_t p00 = srow0[x0], p10 = srow0[x1];
            uint32_t p01 = srow1[x0], p11 = srow1[x1];
            uint32_t w00 = (uint32_t)(iwx * iwy);
            uint32_t w10 = (uint32_t)(wx * iwy);
            uint32_t w01 = (uint32_t)(iwx * wy);
            uint32_t w11 = (uint32_t)(wx * wy);
            uint32_t r = ((((p00 >> 16) & 0xffu) * w00 + ((p10 >> 16) & 0xffu) * w10 +
                           ((p01 >> 16) & 0xffu) * w01 + ((p11 >> 16) & 0xffu) * w11 + 32768u) >> 16);
            uint32_t g = ((((p00 >> 8) & 0xffu) * w00 + ((p10 >> 8) & 0xffu) * w10 +
                           ((p01 >> 8) & 0xffu) * w01 + ((p11 >> 8) & 0xffu) * w11 + 32768u) >> 16);
            uint32_t b = (((p00 & 0xffu) * w00 + (p10 & 0xffu) * w10 +
                           (p01 & 0xffu) * w01 + (p11 & 0xffu) * w11 + 32768u) >> 16);
            drow[dx] = swizzle
                ? (0xff000000u | (b << 16) | (g << 8) | r)
                : (0xff000000u | (r << 16) | (g << 8) | b);
        }
    }
    free(rot_tmp);
}
#define MAX_BUFFERS 3
static struct buffer buffers[MAX_BUFFERS];
static int buffer_count=2; /* SAILDROID_TRIPLE_BUFFER gives the UI one more frame in flight */
static float pointer_x,pointer_y;
static JNIEnv *thread_env;
static int64_t monotonic_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return(int64_t)t.tv_sec*1000000000+t.tv_nsec;}
/* ------------------------------------------------------------------------
 * Optional per-frame performance sampling.
 *
 * Enabled only by the environment (SAILDROID_PERF=1) so the normal product
 * path is unchanged. Records are appended in memory and written out once when
 * the window thread stops; nothing is logged per frame.
 * --------------------------------------------------------------------- */
#define PERF_MAX_SAMPLES 20000
struct perf_sample{
    int64_t vsync_ns,lock_ns,lock_ret_ns,unlock_ns,present_ns,present_done_ns;
    int64_t mutex_wait_ns,memcpy_ns,commit_ns,release_ns,input_ns,draw_ns,ui_total_ns,vsync_gap_ns;
    int32_t draws,commits_in_vsync,dropped;
};
static int perf_on;
static struct perf_sample *perf_samples;
static size_t perf_count,perf_lost;
static int64_t perf_draw_start,perf_draw_ns,perf_unlock_ns,perf_lock_ret_ns,perf_present_ns,perf_present_done_ns,perf_memcpy_ns;
static int64_t perf_mutex_wait_ns;
static int perf_commits_since_vsync;
static int64_t perf_dropped_pending,perf_presents;
static jfieldID perf_compose_field,perf_erase_field,perf_draw_field,perf_pixels_field,perf_present_java_field,perf_locks_field,perf_unlocks_field,perf_transactions_field;
static jfieldID perf_direct_copies_field,perf_direct_misses_field,perf_direct_drops_field,perf_recoveries_field;
static jfieldID perf_creq_field,perf_cfall_field,perf_fast_field,perf_layers_field,perf_layer_alpha_field,perf_layer_full_field,perf_layer_ident_field;
static int perf_fields_ok=1;
static void sd_perf_fields_guard(JNIEnv*e){
  struct{const char*n;jfieldID v;} fs[]={
    {"composes",perf_compose_field},{"composeEraseNs",perf_erase_field},
    {"composeDrawNs",perf_draw_field},{"composePixelsNs",perf_pixels_field},
    {"composePresentNs",perf_present_java_field},{"locks",perf_locks_field},
    {"unlocks",perf_unlocks_field},{"draws",perf_transactions_field},
    {"composeRequests",perf_creq_field},{"composeFallbacks",perf_cfall_field},
    {"fastPathFrames",perf_fast_field},{"lastLayerCount",perf_layers_field},
    {"lastLayerAlphaMilli",perf_layer_alpha_field},{"lastLayerFull",perf_layer_full_field},
    {"lastLayerIdentity",perf_layer_ident_field}};
  unsigned i;
  for(i=0;i<sizeof(fs)/sizeof(fs[0]);i++){
    if(fs[i].v)continue;
    if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e);
    fprintf(stderr,"SDNATIVE=perf_field_missing|%s|J\n",fs[i].n);fflush(stderr);
    perf_fields_ok=0;
  }
  if(!perf_fields_ok)perf_on=0;
}
static int64_t perf_last_vsync_ns,perf_last_input_ns;
static int64_t perf_prev_frame_ns,perf_frame_gap_ns=-1;
static int perf_draws;
static int64_t perf_start_ns,perf_ready_ns,perf_alloc_ns;
static int64_t perf_dropped;
static int64_t perf_touch_events;
static int64_t perf_display_init_calls,perf_display_schedule_calls,perf_request_frame_calls,perf_frame_callbacks,perf_frame_commits,perf_empty_commits;
static int64_t perf_init_ns;
static FILE*perf_stream;
static void perf_open_stream(void){
    const char*path=getenv("SAILDROID_PERF_FILE");
    if(perf_stream||!path)return;
    perf_stream=fopen(path,"w");
}
static void perf_write_frame(size_t i,const struct perf_sample*s){
    if(!perf_stream)return;
    fprintf(perf_stream,"SDPERF=frame|i=%zu|vsync=%lld|lock=%lld|lr=%lld|unlock=%lld|present=%lld|pdone=%lld|mw=%lld|memcpy=%lld|commit=%lld|release=%lld|draw=%lld|ui=%lld|gap=%lld|draws=%d|cinv=%d|drop=%d|input=%lld\n",
            i,(long long)s->vsync_ns,(long long)s->lock_ns,(long long)s->lock_ret_ns,(long long)s->unlock_ns,
            (long long)s->present_ns,(long long)s->present_done_ns,(long long)s->mutex_wait_ns,
            (long long)s->memcpy_ns,(long long)s->commit_ns,(long long)s->release_ns,
            (long long)s->draw_ns,(long long)s->ui_total_ns,(long long)s->vsync_gap_ns,
            s->draws,s->commits_in_vsync,s->dropped,(long long)s->input_ns);
    fflush(perf_stream);
}
static void perf_mark_input(void){if(!perf_on)return;perf_last_input_ns=monotonic_ns();perf_touch_events++;}
static void perf_record_commit(struct buffer*b){
    if(!perf_on)return;
    if(perf_count>=PERF_MAX_SAMPLES){perf_lost++;return;}
    struct perf_sample*s=&perf_samples[perf_count];
    memset(s,0,sizeof(*s));
    s->vsync_ns=perf_last_vsync_ns;s->lock_ns=perf_draw_start;s->lock_ret_ns=perf_lock_ret_ns;
    s->unlock_ns=perf_unlock_ns;s->present_ns=perf_present_ns;s->present_done_ns=perf_present_done_ns;
    s->mutex_wait_ns=perf_mutex_wait_ns;s->memcpy_ns=perf_memcpy_ns;s->commit_ns=monotonic_ns();
    s->input_ns=perf_last_input_ns;s->draw_ns=perf_draw_ns;s->draws=perf_draws;
    if(perf_present_done_ns&&perf_draw_start)s->ui_total_ns=perf_present_done_ns-perf_draw_start;
    s->vsync_gap_ns=perf_frame_gap_ns;
    s->commits_in_vsync=++perf_commits_since_vsync;
    s->dropped=(int32_t)perf_dropped_pending;perf_dropped_pending=0;
    b->perf_sample=(int64_t)perf_count;
    perf_write_frame(perf_count,s);
    perf_count++;
    perf_draw_ns=0;perf_draws=0;perf_draw_start=0;perf_last_input_ns=0;
}
static void perf_dump(void){
    if(!perf_on)return;
    perf_init_ns=perf_ready_ns-perf_start_ns;
    const char*path=getenv("SAILDROID_PERF_FILE");
    perf_open_stream();
    FILE*f=perf_stream?perf_stream:(path?fopen(path,"w"):NULL);
    if(f){
        long long composes=-1;
    if(thread_env&&perf_compose_field)composes=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_compose_field);
    long long erase=-1,blit=-1,pixels=-1,jpresent=-1,creq=-1,cfall=-1,fast=-1,layers_cnt=-1,layer_alpha=-1,layer_full=-1,layer_ident=-1,java_locks=-1,java_unlocks=-1,java_draws=-1,java_direct=-1,java_dmiss=-1,java_ddrop=-1,java_drec=-1;
    if(thread_env){
        if(perf_erase_field)erase=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_erase_field);
        if(perf_draw_field)blit=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_draw_field);
        if(perf_pixels_field)pixels=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_pixels_field);
        if(perf_present_java_field)jpresent=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_present_java_field);
        if(perf_creq_field)creq=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_creq_field);
        if(perf_cfall_field)cfall=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_cfall_field);
        if(perf_fast_field)fast=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_fast_field);
        if(perf_layers_field)layers_cnt=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_layers_field);
        if(perf_layer_alpha_field)layer_alpha=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_layer_alpha_field);
        if(perf_layer_full_field)layer_full=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_layer_full_field);
        if(perf_layer_ident_field)layer_ident=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_layer_ident_field);
        if(perf_locks_field)java_locks=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_locks_field);
        if(perf_direct_copies_field)java_direct=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_direct_copies_field);
        if(perf_direct_misses_field)java_dmiss=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_direct_misses_field);
        if(perf_direct_drops_field)java_ddrop=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_direct_drops_field);
        if(perf_recoveries_field)java_drec=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_recoveries_field);
        if(perf_unlocks_field)java_unlocks=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_unlocks_field);
        if(perf_transactions_field)java_draws=(long long)(*thread_env)->GetStaticLongField(thread_env,surface_class,perf_transactions_field);
    }
    fprintf(f,"SDPERF=meta|api=5|samples=%zu|lost=%zu|dropped=%lld|touch=%lld|init_ns=%lld|alloc_ns=%lld|presents=%lld|composes=%lld|erase_ns=%lld|blit_ns=%lld|getpixels_ns=%lld|jpresent_ns=%lld|creq=%lld|cfall=%lld|fast=%lld|layers=%lld|layer_alpha=%lld|layer_full=%lld|layer_identity=%lld|locks=%lld|unlocks=%lld|jdraws=%lld|dinit=%lld|dsched=%lld|rf=%lld|fcb=%lld|fcommit=%lld|ecommit=%lld|force=%lld|direct=%d|dcopy=%lld|dmiss=%lld|ddrop=%lld|drecover=%lld\n",
                perf_count,perf_lost,(long long)perf_dropped,(long long)perf_touch_events,
                (long long)perf_init_ns,(long long)perf_alloc_ns,(long long)perf_presents,composes,
                erase,blit,pixels,jpresent,creq,cfall,fast,layers_cnt,layer_alpha,layer_full,layer_ident,
                java_locks,java_unlocks,java_draws,
                (long long)perf_display_init_calls,(long long)perf_display_schedule_calls,
                (long long)perf_request_frame_calls,(long long)perf_frame_callbacks,
                (long long)perf_frame_commits,(long long)perf_empty_commits,(long long)force_commit_mode,direct_shm,
                java_direct,java_dmiss,java_ddrop,java_drec);
        fclose(f);
        if(f==perf_stream)perf_stream=NULL;
    }
    fprintf(stderr,"SDPERF=summary|samples=%zu|lost=%zu|dropped=%lld|touch=%lld|file=%s\n",
            perf_count,perf_lost,(long long)perf_dropped,(long long)perf_touch_events,path?path:"(none)");
    fflush(stderr);
}
static void wake_host(void){uint64_t one=1;if(wake_fd>=0){ssize_t result;do{result=write(wake_fd,&one,sizeof(one));}while(result<0&&errno==EINTR);}}
void sd_window_wake(void){wake_host();}
static int callbacks_available(void){
 if(!atomic_load_explicit(&callbacks_ready,memory_order_acquire))return 0;
 if(!thread_env&&(*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&thread_env,NULL)!=JNI_OK)return 0;
 return 1;
}
static void drop_pending_cover_locked(void){
    free(cover_pixels);cover_pixels=NULL;cover_pending=0;
    for(unsigned i=0;i<2;i++)cover_buffers[i].ready=0;
}
static void arm_surfaceview_cover_capture(void){
    if(!hardware_mode())return;
    int ids[16];
    int count=0;
    uint64_t gen=0;
    pthread_mutex_lock(&lock);
    gen=cover_cancel_sequence+1;
    for(struct gpu_layer *p=gpu_layers;p&&count<16;p=p->next){
        if(!p->is_app_window&&!p->retired&&p->visible&&
           !p->color_layer&&!p->cpu_layer&&p->current!=NULL&&
           p->width>0&&p->height>0){
            ids[count++]=p->id;
        }
    }
    pthread_mutex_unlock(&lock);
    if(count>0)egl_cover_arm(gen,ids,count);
}
static void cancel_cover(void){
    pthread_mutex_lock(&lock);
    ++cover_cancel_sequence;
    uint64_t new_gen=cover_cancel_sequence+1;
    cover_lifecycle_complete=0;
    drop_pending_cover_locked();
    if(cover_attached&&!cover_restore_requested){
        cover_restore_requested=1;
        cover_resume_frame=0;
        want_frame=1;
        atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
    }
    int clear_ready=cover_ready_reported;
    cover_ready_reported=0;
    pthread_mutex_unlock(&lock);
    egl_cover_cancel(new_gen);
    if(clear_ready)host_window_event("cover-ready",0);
    wake_host();
}
static void check_callback(void){if((*thread_env)->ExceptionCheck(thread_env)){(*thread_env)->ExceptionDescribe(thread_env);(*thread_env)->ExceptionClear(thread_env);}}
static void emit_focus(int value){if(value)cancel_cover();else{arm_surfaceview_cover_capture();pthread_mutex_lock(&lock);if(back_ind_side!=0){back_ind_side=0;back_ind_dirty=1;}pthread_mutex_unlock(&lock);wake_host();}sd_clipboard_note_window_focus(value);if(cached_focus!=value)host_window_event("focus",value);cached_focus=value;if(callbacks_available()){(*thread_env)->CallStaticVoidMethod(thread_env,host_class,focus_event,(jboolean)value);check_callback();}}
static void emit_input(int action,int id,float x,float y){
    if(!callbacks_available())return;
    perf_mark_input();
    int64_t now=monotonic_ns();
    if((action==0||action==1)&&sd_window_gpu_timing_enabled()){
        fprintf(stderr,"SDINPUT_PHASE=motion|action=%s|id=%d|time_ns=%lld\n",
                action==0?"down":"up",id,(long long)now);
    }
    float sx=width>0?x*(float)source_w/(float)width:x;
    float sy=height>0?y*(float)source_h/(float)height:y;
    float lx=sx,ly=sy;
    int rot=atomic_load_explicit(&display_rotation,memory_order_relaxed);
    if(action==0||action==2){
        if(rot==1){
            lx=sy;
            ly=(float)source_w-sx;
        }else if(rot==3){
            lx=(float)source_h-sy;
            ly=sx;
        }
    }
    (*thread_env)->CallStaticVoidMethod(thread_env,host_class,input_event,action,id,
            lx,ly,(jlong)now);
    check_callback();
}
static int request_activation(void){uint64_t new_gen=0;pthread_mutex_lock(&lock);int available=running&&extended_surface;if(available){++cover_cancel_sequence;new_gen=cover_cancel_sequence+1;drop_pending_cover_locked();want_raise=1;want_lower=0;}pthread_mutex_unlock(&lock);if(available){egl_cover_cancel(new_gen);host_window_event("task-background",0);wake_host();}return available;}
static int request_dump(void){
    if(!atomic_load(&callbacks_ready))return 0;
    JNIEnv *env=NULL;if((*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&env,NULL)!=JNI_OK)return 0;
    (*env)->CallStaticVoidMethod(env,diagnostics_class,dump_method);int success=!(*env)->ExceptionCheck(env);
    if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
    (*vm)->DetachCurrentThread(vm);return success;
}
static int request_trim(int level){
    if(!atomic_load(&callbacks_ready)||!trim_method)return 0;
    JNIEnv *env=NULL;if((*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&env,NULL)!=JNI_OK)return 0;
    (*env)->CallStaticVoidMethod(env,diagnostics_class,trim_method,(jint)level);int success=!(*env)->ExceptionCheck(env);
    if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
    (*vm)->DetachCurrentThread(vm);return success;
}
static int request_host_event(const char *payload){
    if(!atomic_load(&callbacks_ready)||!host_event_method||!payload)return 0;
    JNIEnv *env=NULL;if((*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&env,NULL)!=JNI_OK)return 0;
    jstring value=(*env)->NewStringUTF(env,payload);
    int success=0;
    if(value){
        (*env)->CallStaticVoidMethod(env,diagnostics_class,host_event_method,value);
        success=!(*env)->ExceptionCheck(env);
        if(!success){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
        (*env)->DeleteLocalRef(env,value);
    }
    (*vm)->DetachCurrentThread(vm);return success;
}
static int request_open(const char *uri){
    if(!atomic_load(&callbacks_ready)||!running||strcmp(title,"org.saildroid.manager"))return 0;
    JNIEnv *env=NULL;
    if((*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&env,NULL)!=JNI_OK)return 0;
    jstring value=(*env)->NewStringUTF(env,uri);
    int success=value&&(*env)->CallStaticBooleanMethod(env,host_class,open_event,value);
    if((*env)->ExceptionCheck(env)){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);success=0;}
    if(value)(*env)->DeleteLocalRef(env,value);
    (*vm)->DetachCurrentThread(vm);return success;
}
static _Atomic int close_requested;
static int request_close(void){
    int active=running;
    if(!active)return 0;
    fprintf(stderr,"SDWINDOW=close_requested\n");
    if(!atomic_load(&callbacks_ready)){fprintf(stderr,"SDHOST=closed_before_art_ready\n");fflush(stderr);_exit(0);}
    if(hardware_mode()){
        if(!atomic_exchange(&close_requested,1)){
            JNIEnv *env=NULL;int attached=(*vm)->GetEnv(vm,(void**)&env,JNI_VERSION_1_6)!=JNI_OK;
            if(attached&&(*vm)->AttachCurrentThreadAsDaemon(vm,(void**)&env,NULL)!=JNI_OK)return 0;
            (*env)->CallStaticVoidMethod(env,host_class,closed_event);
            if((*env)->ExceptionCheck(env)){(*env)->ExceptionDescribe(env);(*env)->ExceptionClear(env);}
            if(attached)(*vm)->DetachCurrentThread(vm);
        }
    }else{running=0;wake_host();}
    return active;
}
static void visibility_changed(void *data,struct qt_extended_surface *ext,int32_t visible){(void)data;(void)ext;fprintf(stderr,"SDWINDOW=visibility|value=%d\n",visible);if(visible==0||visible==3){emit_focus(0);}else if(cached_visibility!=visible){cancel_cover();}if(cached_visibility!=visible)host_window_event("visibility",visible);cached_visibility=visible;if(visible!=0&&visible!=3)wake_host();if(callbacks_available()){(*thread_env)->CallStaticVoidMethod(thread_env,host_class,visibility_event,(jint)visible);check_callback();}}
static void generic_property(void *data,struct qt_extended_surface *ext,const char *name,struct wl_array *value){(void)data;(void)ext;(void)name;(void)value;}
static void extended_close(void *data,struct qt_extended_surface *ext){(void)data;(void)ext;request_close();}
static const struct qt_extended_surface_listener extended_listener={visibility_changed,generic_property,extended_close};
static void ping(void*d,struct xdg_wm_base*s,uint32_t serial){(void)d;xdg_wm_base_pong(s,serial);}
static const struct xdg_wm_base_listener shell_listener={.ping=ping};
static void configure_surface(void*d,struct xdg_surface*s,uint32_t serial){(void)d;xdg_surface_ack_configure(s,serial);configured=1;}
static const struct xdg_surface_listener surface_listener={.configure=configure_surface};
static void configure_dimensions(int32_t w, int32_t h) {
    if (!width) {
        width = w > 0 ? w : (source_w > 0 ? source_w : 1080);
        height = h > 0 ? h : (source_h > 0 ? source_h : 2160);
    }
}
static void configure_top(void *data, struct xdg_toplevel *top, int32_t w,
                          int32_t h, struct wl_array *states) {
    (void)data;
    (void)top;
    configure_dimensions(w, h);
    uint32_t *state;
    int active = 0, fullscreen = 0;
    wl_array_for_each(state, states) {
        if (*state == XDG_TOPLEVEL_STATE_ACTIVATED) active = 1;
        if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen = 1;
    }
    fprintf(stderr,"SDWINDOW=configure|size=%dx%d|fullscreen=%s|active=%s\n",w,h,
            fullscreen?"true":"false",active?"true":"false");
    if (!keyboard_focus_known && active != last_xdg_active) emit_focus(active);
    last_xdg_active = active;
}

static int prepare_display(void) {
    if (!source_w) source_w = width;
    if (!source_h) source_h = height;
    if (source_w <= 0 || source_h <= 0 ||
        (size_t)source_w > SIZE_MAX / sizeof(uint32_t) / (size_t)source_h) {
        snprintf(failure, sizeof(failure), "Invalid display dimensions");
        return -1;
    }
    latest = calloc((size_t)source_w * source_h, sizeof(uint32_t));
    if (!latest) {
        snprintf(failure, sizeof(failure), "Display allocation failed");
        return -1;
    }
    char pixels[32];
    snprintf(pixels, sizeof(pixels), "%d", source_w);
    if (setenv("SAILDROID_DISPLAY_WIDTH", pixels, 1) != 0) return -1;
    snprintf(pixels, sizeof(pixels), "%d", source_h);
    if (setenv("SAILDROID_DISPLAY_HEIGHT", pixels, 1) != 0) return -1;
    if (output_refresh_mhz >= 30000 && output_refresh_mhz <= 240000) {
        snprintf(pixels, sizeof(pixels), "%.2f", (double)output_refresh_mhz / 1000.0);
        (void)setenv("SAILDROID_DISPLAY_REFRESH_HZ", pixels, 1);
    }
    return 0;
}
static void close_top(void*d,struct xdg_toplevel*t){(void)d;(void)t;request_close();}
static const struct xdg_toplevel_listener top_listener={.configure=configure_top,.close=close_top};
static void native_shell_ping(void *data, struct wl_shell_surface *role, uint32_t serial) {
    (void)data;
    wl_shell_surface_pong(role, serial);
}
static void native_shell_configure(void *data, struct wl_shell_surface *role,
                                   uint32_t edges, int32_t w, int32_t h) {
    (void)data;
    (void)role;
    (void)edges;
    configure_dimensions(w, h);
    configured = 1;
    fprintf(stderr, "SDWINDOW=configure|shell=wl_shell|size=%dx%d|fullscreen=requested\n", w, h);
}
static void native_shell_popup_done(void *data, struct wl_shell_surface *role) {
    (void)data;
    (void)role;
}
static const struct wl_shell_surface_listener native_shell_listener = {
    .ping = native_shell_ping,
    .configure = native_shell_configure,
    .popup_done = native_shell_popup_done
};
static void create_window_role(void) {
    if (surface_extension && native_shell) {
        native_shell_surface = wl_shell_get_shell_surface(native_shell, surface);
        wl_shell_surface_add_listener(native_shell_surface, &native_shell_listener, NULL);
        wl_shell_surface_set_title(native_shell_surface, title);
        wl_shell_surface_set_class(native_shell_surface, app_id);
        wl_shell_surface_set_toplevel(native_shell_surface);
        wl_shell_surface_set_fullscreen(native_shell_surface,
                WL_SHELL_SURFACE_FULLSCREEN_METHOD_DEFAULT, 0, NULL);
        fprintf(stderr, "SDWINDOW=role|shell=wl_shell|wrapper=native\n");
    } else {
        xdg_surface = xdg_wm_base_get_xdg_surface(shell, surface);
        xdg_surface_add_listener(xdg_surface, &surface_listener, NULL);
        toplevel = xdg_surface_get_toplevel(xdg_surface);
        xdg_toplevel_add_listener(toplevel, &top_listener, NULL);
        xdg_toplevel_set_title(toplevel, title);
        xdg_toplevel_set_app_id(toplevel, app_id);
        xdg_toplevel_set_fullscreen(toplevel, NULL);
        fprintf(stderr, "SDWINDOW=role|shell=xdg_shell|fullscreen_requested=true\n");
    }
}
struct touch_origin {int id;float x,y;int active;};
static struct touch_origin touch_origins[32];
static void gpu_surface_origin(struct wl_surface *target,float *x,float *y) {
    *x=*y=0;if(!hardware_mode()||!target||target==surface)return;
    pthread_mutex_lock(&lock);
    for(struct gpu_layer *p=gpu_layers;p;p=p->next){
        if(p->surface==target){*x=(float)p->phys_x;*y=(float)p->phys_y;break;}
        int found=0;
        for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next){
            if((struct wl_surface*)g->surface==target){*x=(float)g->x;*y=(float)g->y;found=1;break;}
        }
        if(found)break;
    }
    pthread_mutex_unlock(&lock);
}
static struct touch_origin *touch_origin(int id,int create) {
    struct touch_origin *empty=NULL;
    for(unsigned i=0;i<32;i++){if(touch_origins[i].active&&touch_origins[i].id==id)return &touch_origins[i];if(!touch_origins[i].active)empty=&touch_origins[i];}
    if(create&&empty){empty->id=id;empty->active=1;empty->x=empty->y=0;return empty;}return NULL;
}
static void touch_down(void*d,struct wl_touch*t,uint32_t s,uint32_t tm,struct wl_surface*su,int32_t id,wl_fixed_t x,wl_fixed_t y){
 (void)d;(void)t;(void)tm;
 fprintf(stderr,"SDINPUT=touch_down|match=%d|id=%d|x=%d|y=%d|su=%p|surface=%p\n",su==surface,id,wl_fixed_to_int(x),wl_fixed_to_int(y),(void*)su,(void*)surface);
 if(su!=surface&&!hardware_mode())return;
 sd_clipboard_note_serial(s,1);
 struct touch_origin *origin=touch_origin(id,1);float ox=0,oy=0;gpu_surface_origin(su,&ox,&oy);
 if(origin){origin->x=ox;origin->y=oy;}
 emit_focus(1);
 emit_input(0,id,wl_fixed_to_double(x)+ox,wl_fixed_to_double(y)+oy);
}
static void touch_up(void*d,struct wl_touch*t,uint32_t s,uint32_t tm,int32_t id){
 (void)d;(void)t;(void)tm;sd_clipboard_note_serial(s,0);emit_input(1,id,0,0);struct touch_origin *origin=touch_origin(id,0);if(origin)origin->active=0;
}
static void touch_motion(void*d,struct wl_touch*t,uint32_t tm,int32_t id,wl_fixed_t x,wl_fixed_t y){
 (void)d;(void)t;(void)tm;struct touch_origin *origin=touch_origin(id,0);
 emit_input(2,id,wl_fixed_to_double(x)+(origin?origin->x:0),wl_fixed_to_double(y)+(origin?origin->y:0));
}
static void touch_frame(void*d,struct wl_touch*t){(void)d;(void)t;}
static void touch_cancel(void*d,struct wl_touch*t){(void)d;(void)t;for(unsigned i=0;i<32;i++)touch_origins[i].active=0;emit_input(3,0,0,0);}
static const struct wl_touch_listener touch_listener={touch_down,touch_up,touch_motion,touch_frame,touch_cancel};
static float pointer_origin_x,pointer_origin_y;
static int pointer_button_down;
static void pointer_enter(void*d,struct wl_pointer*p,uint32_t serial,struct wl_surface*s,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;if(s==surface||hardware_mode())sd_clipboard_note_serial(serial,0);gpu_surface_origin(s,&pointer_origin_x,&pointer_origin_y);pointer_x=wl_fixed_to_double(x)+pointer_origin_x;pointer_y=wl_fixed_to_double(y)+pointer_origin_y;}
static void pointer_leave(void*d,struct wl_pointer*p,uint32_t serial,struct wl_surface*s){(void)d;(void)p;(void)serial;(void)s;if(pointer_button_down){pointer_button_down=0;emit_input(3,-100,0,0);}}
static void pointer_motion(void*d,struct wl_pointer*p,uint32_t tm,wl_fixed_t x,wl_fixed_t y){(void)d;(void)p;(void)tm;pointer_x=wl_fixed_to_double(x)+pointer_origin_x;pointer_y=wl_fixed_to_double(y)+pointer_origin_y;if(pointer_button_down)emit_input(2,-100,pointer_x,pointer_y);}
static void pointer_button(void*d,struct wl_pointer*p,uint32_t serial,uint32_t tm,uint32_t button,uint32_t state){(void)d;(void)p;(void)tm;sd_clipboard_note_serial(serial,state!=0);fprintf(stderr,"SDINPUT=pointer_button|button=%u|state=%u|x=%d|y=%d\n",button,state,wl_fixed_to_int(pointer_x),wl_fixed_to_int(pointer_y));fflush(stderr);if(button==272){pointer_button_down=state!=0;if(state){emit_focus(1);}emit_input(state?0:1,-100,pointer_x,pointer_y);}}
static void pointer_axis(void*d,struct wl_pointer*p,uint32_t tm,uint32_t a,wl_fixed_t v){(void)d;(void)p;(void)tm;(void)a;(void)v;}
static const struct wl_pointer_listener pointer_listener={pointer_enter,pointer_leave,pointer_motion,pointer_button,pointer_axis};
static void keyboard_keymap(void *data,struct wl_keyboard *key,uint32_t format,int fd,uint32_t size){(void)data;(void)key;(void)format;(void)size;close(fd);}
static void keyboard_enter(void *data,struct wl_keyboard *key,uint32_t serial,struct wl_surface *target,struct wl_array *keys){
    (void)data;(void)key;(void)keys;if(target!=surface)return;keyboard_focus_known=1;
    sd_clipboard_note_focus(serial,1);
    emit_focus(1);fprintf(stderr,"SDWINDOW=seat_focus|active=true\n");
}
static void keyboard_leave(void *data,struct wl_keyboard *key,uint32_t serial,struct wl_surface *target){
    (void)data;(void)key;if(target!=surface)return;keyboard_focus_known=1;
    sd_clipboard_note_focus(serial,0);
    emit_focus(0);fprintf(stderr,"SDWINDOW=seat_focus|active=false\n");
}
static void keyboard_key(void *data,struct wl_keyboard *key,uint32_t serial,uint32_t time,uint32_t code,uint32_t state){(void)data;(void)key;(void)time;(void)code;(void)state;sd_clipboard_note_serial(serial,0);}
static void keyboard_modifiers(void *data,struct wl_keyboard *key,uint32_t serial,uint32_t depressed,uint32_t latched,uint32_t locked,uint32_t group){(void)data;(void)key;(void)serial;(void)depressed;(void)latched;(void)locked;(void)group;}
static const struct wl_keyboard_listener keyboard_listener={.keymap=keyboard_keymap,.enter=keyboard_enter,.leave=keyboard_leave,.key=keyboard_key,.modifiers=keyboard_modifiers};
static struct wl_touch *seat_touch = NULL;
static struct wl_pointer *seat_pointer = NULL;
static void seat_caps(void*d,struct wl_seat*s,uint32_t caps){
    (void)d;
    fprintf(stderr,"SDINPUT=seat_caps|caps=%u|touch=%d|pointer=%d\n",caps,(caps&WL_SEAT_CAPABILITY_TOUCH)?1:0,(caps&WL_SEAT_CAPABILITY_POINTER)?1:0);
    fflush(stderr);
    if((caps&WL_SEAT_CAPABILITY_TOUCH)&&!seat_touch){
        seat_touch=wl_seat_get_touch(s);
        if(seat_touch)wl_touch_add_listener(seat_touch,&touch_listener,NULL);
    }else if(!(caps&WL_SEAT_CAPABILITY_TOUCH)&&seat_touch){
        wl_touch_destroy(seat_touch);seat_touch=NULL;
    }
    if((caps&WL_SEAT_CAPABILITY_POINTER)&&!seat_pointer){
        seat_pointer=wl_seat_get_pointer(s);
        if(seat_pointer)wl_pointer_add_listener(seat_pointer,&pointer_listener,NULL);
    }else if(!(caps&WL_SEAT_CAPABILITY_POINTER)&&seat_pointer){
        wl_pointer_destroy(seat_pointer);seat_pointer=NULL;
    }
    if((caps&WL_SEAT_CAPABILITY_KEYBOARD)&&!keyboard){
        keyboard=wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(keyboard,&keyboard_listener,NULL);
    }else if(!(caps&WL_SEAT_CAPABILITY_KEYBOARD)&&keyboard){
        wl_keyboard_destroy(keyboard);keyboard=NULL;keyboard_focus_known=0;
    }
    sd_clipboard_ensure_device(display,s,(caps&WL_SEAT_CAPABILITY_KEYBOARD)!=0);
}
static void seat_name(void*d,struct wl_seat*s,const char*n){(void)d;(void)s;(void)n;}
static const struct wl_seat_listener seat_listener={seat_caps,seat_name};
static void shm_format(void*d,struct wl_shm*s,uint32_t format){(void)d;(void)s;if(format==WL_SHM_FORMAT_ABGR8888)shm_has_abgr8888=1;else if(format==WL_SHM_FORMAT_XBGR8888)shm_has_xbgr8888=1;}
static const struct wl_shm_listener shm_listener={shm_format};
static int abgr_buffers(void){return direct_copy&&(shm_has_abgr8888||shm_has_xbgr8888);}
static uint32_t buffer_format(void){
    if(!abgr_buffers())return WL_SHM_FORMAT_ARGB8888;
    return shm_has_abgr8888?WL_SHM_FORMAT_ABGR8888:WL_SHM_FORMAT_XBGR8888;
}
static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}
static void output_mode(void *d, struct wl_output *o, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
    (void)d; (void)o; (void)w; (void)h;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh > 0) {
        output_refresh_mhz = refresh;
    }
}
static void output_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void output_scale(void *d, struct wl_output *o, int32_t factor) { (void)d; (void)o; (void)factor; }
static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale
};
static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    (void)d;
    if (!strcmp(iface, "wl_subcompositor")) {
        subcompositor = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
        return;
    }
    if (!strcmp(iface, "wl_compositor")) {
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, version < 3 ? version : 3);
    } else if (!strcmp(iface, "wl_output") && !primary_output) {
        primary_output = wl_registry_bind(r, name, &wl_output_interface, version < 2 ? version : 2);
        wl_output_add_listener(primary_output, &output_listener, NULL);
    } else if (!strcmp(iface, "wl_shm")) {
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
        wl_shm_add_listener(shm, &shm_listener, NULL);
    } else if (!strcmp(iface, "wl_shell")) {
        native_shell = wl_registry_bind(r, name, &wl_shell_interface, 1);
    } else if (!strcmp(iface, "xdg_wm_base")) {
        shell = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(shell, &shell_listener, NULL);
    } else if (!strcmp(iface, "qt_surface_extension")) {
        surface_extension = wl_registry_bind(r, name, &qt_surface_extension_interface, 1);
        legacy_subsurface_stack = getenv("SAILDROID_SUBSURFACE_NATIVE_STACK") == NULL;
    } else if (!strcmp(iface, "wl_seat")) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, version < 3 ? version : 3);
        wl_seat_add_listener(seat, &seat_listener, NULL);
        sd_clipboard_ensure_device(display, seat, keyboard != NULL);
    } else if (!strcmp(iface, "wl_data_device_manager")) {
        sd_clipboard_bind_global(r, name, iface, version);
        sd_clipboard_ensure_device(display, seat, keyboard != NULL);
    }
}
static void global_remove(void*d,struct wl_registry*r,uint32_t name){(void)d;(void)r;(void)name;}
static const struct wl_registry_listener registry_listener={global,global_remove};
static void buffer_released(void *data, struct wl_buffer *b) {
    (void)b;
    struct buffer *slot = (struct buffer *)data;
    if (perf_on && slot->perf_sample >= 0 && (size_t)slot->perf_sample < perf_count) {
        perf_samples[slot->perf_sample].release_ns = monotonic_ns();
    }
    slot->busy = 0;
    if (cover_pending && (slot == &cover_buffers[0] || slot == &cover_buffers[1])) {
        wake_host();
    }
}
static const struct wl_buffer_listener buffer_listener={buffer_released};
static int allocate_sized_buffer(struct buffer *b, int bw, int bh) {
    if (bw < 1 || bh < 1) return -1;
    int fd = memfd_create("saildroid-window", MFD_CLOEXEC);
    if (fd < 0) return -1;
    b->size = (size_t)bw * bh * 4;
    if (ftruncate(fd, b->size) < 0) {
        close(fd);
        return -1;
    }
    b->pixels = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b->pixels == MAP_FAILED) {
        close(fd);
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, b->size);
    b->object = wl_shm_pool_create_buffer(pool, 0, bw, bh, bw * 4, buffer_format());
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_buffer_add_listener(b->object, &buffer_listener, b);
    for (size_t i = 0; i < b->size / 4; i++) {
        b->pixels[i] = swizzle_if_needed(0xff101820);
    }
    b->buf_w = bw;
    b->buf_h = bh;
    b->perf_sample = -1;
    b->direct_view = NULL;
    return 0;
}
static int allocate_buffer(struct buffer *b) {
    return allocate_sized_buffer(b, width, height);
}
static int ensure_parent_backdrop_locked(void){
    if(parent_backdrop&&parent_backdrop_width==width&&parent_backdrop_height==height)return 0;
    if(width<1||height<1||(int64_t)width*height>INT32_MAX/4)return -1;
    int fd=memfd_create("saildroid-parent-backdrop",MFD_CLOEXEC);
    if(fd<0)return -1;
    int size=width*height*4;
    if(ftruncate(fd,size)<0){close(fd);return -1;}
    struct wl_shm_pool *pool=wl_shm_create_pool(shm,fd,size);
    close(fd);
    if(!pool)return -1;
    /* A zero-filled XRGB buffer is opaque black and needs no producer copy. */
    struct wl_buffer *backdrop=wl_shm_pool_create_buffer(pool,0,width,height,width*4,WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if(!backdrop)return -1;
    if(parent_backdrop)wl_buffer_destroy(parent_backdrop);
    parent_backdrop=backdrop;
    parent_backdrop_width=width;
    parent_backdrop_height=height;
    return 0;
}
static void commit_parent_backdrop_locked(void){
    wl_surface_attach(surface,parent_backdrop,0,0);
    wl_surface_damage(surface,0,0,parent_backdrop_width,parent_backdrop_height);
    wl_surface_commit(surface);
}
static void restore_cover_backdrop_locked(void){
    if(!cover_restore_requested||(hardware_mode()&&!cover_resume_frame))return;
    /* Focus can arrive while the resumed GPU child still has no usable
     * buffer. Keep the last app frame on the parent until a visible child
     * submits its replacement. The software handoff owns its own parent. */
    commit_parent_backdrop_locked();
    cover_attached=0;
    cover_restore_requested=0;
    fprintf(stderr,"SDCOVER=foreground-backdrop-restored|wayland=shm|cpu_copy=0|visible_frame=%d\n",
            cover_resume_frame);
    cover_resume_frame=0;
}
static int64_t frame_callback_armed_ns;
static void frame_complete(void *d, struct wl_callback *callback, uint32_t time) {
    (void)d;
    (void)time;
    wl_callback_destroy(callback);
    pthread_mutex_lock(&lock);
    if (frame_callback == callback) {
        frame_callback = NULL;
        frame_callback_armed_ns = 0;
    }
    pthread_mutex_unlock(&lock);
    int64_t now = monotonic_ns();
    gpu_clock_event("wayland", now);
    if (perf_on) {
        perf_frame_callbacks++;
        perf_last_vsync_ns = now;
        perf_commits_since_vsync = 0;
        perf_frame_gap_ns = perf_prev_frame_ns ? now - perf_prev_frame_ns : -1;
        perf_prev_frame_ns = now;
    }
    sd_native_display_frame(now);
    if (callbacks_available()) {
        (*thread_env)->CallStaticVoidMethod(thread_env, host_class, frame_done, (jlong)now);
        check_callback();
    }
}
static const struct wl_callback_listener frame_listener={frame_complete};
static void apply_orientation_locked(void){
 int rot=atomic_load_explicit(&display_rotation,memory_order_acquire);
 if(!orientation_dirty&&rot==applied_display_rotation)return;
 orientation_dirty=0;
 int changed=(rot!=applied_display_rotation);
 applied_display_rotation=rot;
 int32_t mask=(rot==1)?2:(rot==3)?8:1;
 /* Keep parent wl_surface buffer_transform at NORMAL: startup_gpu, parent_backdrop,
  * cover_buffers, and pre-rotated child subsurfaces are all laid out in physical
  * portrait coordinates. Notify Lipstick of app orientation via qt_extended_surface. */
 if(extended_surface){
  qt_extended_surface_set_content_orientation_mask(extended_surface,mask);
 }
 if(changed){
  for(struct gpu_layer *p=gpu_layers;p;p=p->next){
   p->pending=1;
   if(p->color_layer)p->color_pending=1;
   if(p->cpu_layer&&p->cpu_ready)p->cpu_frame_pending=1;
   for(struct sd_gpu_gen *g=p->gens;g;g=g->layer_next)g->pending=1;
  }
  if(back_ind_side!=0){back_ind_side=0;back_ind_dirty=1;}
  fprintf(stderr,"SDWINDOW=orientation|rot=%d|wl_transform=0|qt_mask=%d\n",rot,mask);
 }
}
static void publish(void){
 if(callbacks_available()&&early_window==1){
  early_window=2;
  if(cached_focus>=0)emit_focus(cached_focus);
  if(cached_visibility>=0){(*thread_env)->CallStaticVoidMethod(thread_env,host_class,visibility_event,(jint)cached_visibility);check_callback();}
 }
 sd_clipboard_pump(callbacks_available()?thread_env:NULL);
 int emit_cover_ready=0,emit_gpu_busy=0,gpu_busy_val=0;
 pthread_mutex_lock(&lock);
 if(early_gpu&&!hardware_mode()){
  gpu_enqueue_parent_locked();early_gpu=0;
  for(int i=0;i<buffer_count;i++)if(allocate_buffer(&buffers[i])){pthread_mutex_unlock(&lock);_exit(125);}
  pthread_cond_broadcast(&ready_condition);
  fprintf(stderr,"SDHOST=backend_handoff|target=software|same_surface=true\n");
 }
 apply_orientation_locked();
 restore_cover_backdrop_locked();
 gpu_apply_layout();
 back_ind_apply_locked();
 emit_gpu_busy=sync_gpu_busy_locked(&gpu_busy_val);
 /* Lipstick's WindowPixmapItem samples only the top-level wl_surface, never
  * child wl_subsurfaces. Commit one app-render-tree snapshot to double-buffered
  * wl_shm on background transitions, with zero per-frame foreground readback. */
 if(cover_pending&&cached_focus==1&&cached_visibility>0&&cached_visibility!=3)drop_pending_cover_locked();
 if(cover_pending&&ensure_parent_backdrop_locked()!=0){
  fprintf(stderr,"SDCOVER=failed|reason=backdrop-allocation\n");
  drop_pending_cover_locked();
 }
 if(cover_pending){
  struct buffer *direct_cover=NULL;
  for(unsigned i=0;i<2;i++)if(cover_buffers[i].ready&&!cover_buffers[i].busy&&!cover_buffers[i].reserved){direct_cover=&cover_buffers[i];break;}
  if(direct_cover){
   int cw=direct_cover->src_w,ch=direct_cover->src_h;
   int bw=direct_cover->buf_w>0?direct_cover->buf_w:width;
   int bh=direct_cover->buf_h>0?direct_cover->buf_h:height;
   direct_cover->ready=0;direct_cover->busy=1;
   wl_surface_attach(surface,direct_cover->object,0,0);wl_surface_damage(surface,0,0,bw,bh);wl_surface_commit(surface);
   cover_attached=1;
   cover_restore_requested=0;
   cover_resume_frame=0;
   fprintf(stderr,"SDCOVER=committed|source=hwui-rendernode|width=%d|height=%d|buf=%dx%d|wayland=shm|buffer_slot=%ld|per_frame_readback=0\n",cw,ch,bw,bh,(long)(direct_cover-cover_buffers));
   drop_pending_cover_locked();
  }else if(cover_pixels){
   struct buffer *target=NULL;
   for(unsigned i=0;i<2;i++)if(!cover_buffers[i].busy&&!cover_buffers[i].reserved){target=&cover_buffers[i];break;}
   if(target){
    int bw=0,bh=0;
    cover_buffer_dimensions(&bw,&bh);
    if(!target->object&&allocate_sized_buffer(target,bw,bh)!=0){fprintf(stderr,"SDCOVER=failed|reason=shm-allocation\n");drop_pending_cover_locked();}
    else{
     bw=target->buf_w>0?target->buf_w:bw;
     bh=target->buf_h>0?target->buf_h:bh;
     copy_cover_fit(target->pixels,cover_pixels,cover_width,cover_height,bw,bh);
     target->busy=1;wl_surface_attach(surface,target->object,0,0);wl_surface_damage(surface,0,0,bw,bh);wl_surface_commit(surface);
     cover_attached=1;
     cover_restore_requested=0;
     cover_resume_frame=0;
     fprintf(stderr,"SDCOVER=committed|source=hwui-rendernode|width=%d|height=%d|buf=%dx%d|wayland=shm|buffer_slot=%ld|per_frame_readback=0\n",cover_width,cover_height,bw,bh,(long)(target-cover_buffers));
     drop_pending_cover_locked();
    }
   }
  }
 }
 /* A visible Cover and Android's background lifecycle are separate.
  * The manager can freeze this family once both have completed. */
 if(cover_attached&&cover_lifecycle_complete&&!cover_ready_reported){
  cover_ready_reported=1;
  emit_cover_ready=1;
 }
 if(want_lower&&extended_surface){qt_extended_surface_lower(extended_surface);want_lower=0;}
 if(want_raise&&extended_surface&&(!hardware_mode()||gpu_startup_mapped||gpu_parent_mapped)){qt_extended_surface_raise(extended_surface);want_raise=0;}
 int frame=want_frame,has_frame=0,bootstrap=0;struct buffer*b=NULL;
 const char *synthetic_frame_source="startup";
 int is_bg=(cached_visibility==0||cached_visibility==3)&&cached_focus!=1&&(gpu_parent_mapped||software_first_frame);
 int64_t now_vsync=monotonic_ns();
 if(is_bg){
  synthetic_frame_source="background";
  frame=0;
  if(frame_callback){
   wl_callback_destroy(frame_callback);
   frame_callback=NULL;
   frame_callback_armed_ns=0;
   want_frame=0;
   bootstrap=1;
   bootstrap_next_ns=now_vsync+33333333LL;
  }else if(want_frame){
   if(bootstrap_next_ns<=0||bootstrap_next_ns>now_vsync+33333333LL)bootstrap_next_ns=now_vsync+16666667LL;
   if(now_vsync>=bootstrap_next_ns){want_frame=0;bootstrap=1;bootstrap_next_ns=now_vsync+33333333LL;}
  }
 }else if(frame_callback&&frame_callback_armed_ns>0&&now_vsync-frame_callback_armed_ns>=48000000LL){
  synthetic_frame_source="wayland-timeout";
  wl_callback_destroy(frame_callback);
  frame_callback=NULL;
  frame_callback_armed_ns=0;
  want_frame=0;
  frame=0;
  bootstrap=1;
  bootstrap_next_ns=now_vsync+16666667LL;
 }
 if(hardware_mode()&&!gpu_parent_mapped&&frame){
  frame=0;
  if(now_vsync>=bootstrap_next_ns){want_frame=0;bootstrap=1;bootstrap_next_ns=now_vsync+16666667LL;}
 }
 int ready_buffer=-1;
 for(int i=0;i<buffer_count;i++)if(buffers[i].ready&&!buffers[i].busy){ready_buffer=i;break;}
 if(ready_buffer>=0){b=&buffers[ready_buffer];has_frame=1;}
 else if(direct_shm){
  has_frame=0;
 }else{
  int changed=dirty;
  for(int i=0;i<buffer_count;i++)if(!buffers[i].busy){b=&buffers[i];break;}
  if(changed&&b){
   int64_t copy_started=perf_on?monotonic_ns():0;
   int lw=latest_w>0?latest_w:source_w,lh=latest_h>0?latest_h:source_h;
   copy_scaled(b->pixels,latest,lw,lh,width,height);
   if(perf_on)perf_memcpy_ns=monotonic_ns()-copy_started;
   dirty=0;has_frame=1;
  }
  if(changed&&!b){perf_dropped++;perf_dropped_pending++;}
 }
 if(frame&&!frame_callback){
    frame_callback=wl_surface_frame(surface);
    frame_callback_armed_ns=now_vsync;
    wl_callback_add_listener(frame_callback,&frame_listener,NULL);
    want_frame=0;
    gpu_clock_event("arm",now_vsync);
 }
 force_commit_init();
 if(has_frame&&b){if(early_window&&!software_first_frame){software_first_frame=1;host_window_event("first-frame",1);}b->busy=1;b->ready=0;wl_surface_attach(surface,b->object,0,0);wl_surface_damage(surface,0,0,width,height);last_attached=b;}
 int commit_needed=has_frame||frame;
 if(commit_needed){
  if(!has_frame&&force_commit_mode==1&&last_attached){wl_surface_attach(surface,last_attached->object,0,0);wl_surface_damage(surface,0,0,1,1);}
  wl_surface_commit(surface);}
 if(perf_on){if(has_frame)perf_frame_commits++;else if(commit_needed)perf_empty_commits++;}
 if(perf_on&&has_frame&&b)perf_record_commit(b);
 pthread_mutex_unlock(&lock);
 if(emit_gpu_busy)host_window_event("gpu-busy",gpu_busy_val);
 if(emit_cover_ready)host_window_event("cover-ready",1);
 if(bootstrap){
  if(++bootstrap_frames<=3)fprintf(stderr,"SDHWUI=unmapped_vsync_bootstrap|sequence=%u|presented=false\n",bootstrap_frames);
  int64_t timestamp=monotonic_ns();
  gpu_clock_event(synthetic_frame_source, timestamp);
  sd_native_display_frame(timestamp);
  if(callbacks_available()){(*thread_env)->CallStaticVoidMethod(thread_env,host_class,frame_done,(jlong)timestamp);check_callback();}
 }
}
static void *run_window(void *unused) {
    (void)unused;
    if (!early_window) callbacks_available();
    if (hardware_mode()) {
        sd_window_gpu_display();
    } else {
        display = wl_display_connect(NULL);
    }
    if (!display) {
        snprintf(failure, sizeof(failure), "Wayland connection failed: %s", strerror(errno));
        goto failed;
    }
    struct wl_registry *r = wl_display_get_registry(display);
    wl_registry_add_listener(r, &registry_listener, NULL);
    if (wl_display_roundtrip(display) < 0 || !compositor || !shm || (!shell && !(surface_extension && native_shell))) {
        snprintf(failure, sizeof(failure), "Required Wayland globals unavailable");
        goto failed;
    }
    if (primary_output) (void)wl_display_roundtrip(display);
    sd_clipboard_ensure_device(display, seat, keyboard != NULL);
    surface = wl_compositor_create_surface(compositor);
    if (surface_extension) {
        extended_surface = qt_surface_extension_get_extended_surface(surface_extension, surface);
        qt_extended_surface_add_listener(extended_surface, &extended_listener, NULL);
        int init_rot = atomic_load_explicit(&display_rotation, memory_order_acquire);
        int32_t init_mask = (init_rot == 1) ? 2 : (init_rot == 3) ? 8 : 1;
        qt_extended_surface_set_content_orientation_mask(extended_surface, init_mask);
        applied_display_rotation = init_rot;
    }
    create_window_role();
    wl_surface_commit(surface);
    while (!configured) {
        if (wl_display_dispatch(display) < 0) goto failed;
    }
    if (prepare_display() < 0) goto failed;
    if (hardware_mode() && create_gpu_background() < 0) {
        snprintf(failure, sizeof(failure), "GPU host background failed");
        goto failed;
    }
    if (hardware_mode()) {
        if (sd_hwui_background_startup(getenv("SAILDROID_STARTUP_ICON"), source_w, source_h) != 0) {
            snprintf(failure, sizeof(failure), "GPU initial presentation failed");
            goto failed;
        }
        gpu_startup_mapped = 1;
        early_gpu = early_window != 0;
        fprintf(stderr, "SDHOST=startup_mapped|pid=%d|surface=%p|android_frame=false\n", getpid(), (void *)surface);
    }
    int64_t alloc_started = monotonic_ns();
    if (!hardware_mode()) {
        for (int i = 0; i < buffer_count; i++) {
            if (allocate_buffer(&buffers[i])) {
                snprintf(failure, sizeof(failure), "SHM allocation failed");
                goto failed;
            }
        }
        if (perf_on) perf_alloc_ns = monotonic_ns() - alloc_started;
        buffers[0].busy = 1;
        wl_surface_attach(surface, buffers[0].object, 0, 0);
        wl_surface_damage(surface, 0, 0, width, height);
        wl_surface_commit(surface);
    }
    wl_display_flush(display);
    pthread_mutex_lock(&lock);
    ready = 1;
    if (perf_on) perf_ready_ns = monotonic_ns();
    pthread_cond_broadcast(&ready_condition);
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "SDWINDOW=ready|size=%dx%d|source=%dx%d\n", width, height, source_w, source_h);
    while (running) {
        publish();
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) < 0) { wayland_io_broken = 1; goto done; }
        }
        wl_display_flush(display);
        struct pollfd fds[] = {{wl_display_get_fd(display), POLLIN, 0}, {wake_fd, POLLIN, 0}};
        /* Perf #1: sleep indefinitely (-1) when no timer is armed (0 idle wakeups/sec). */
        int wait_ms = -1;
        pthread_mutex_lock(&lock);
        int bg_poll = (cached_visibility == 0 || cached_visibility == 3) && cached_focus != 1 && (gpu_parent_mapped || software_first_frame);
        if (((hardware_mode() && !gpu_parent_mapped) || bg_poll) && want_frame) {
            int64_t left = bootstrap_next_ns - monotonic_ns();
            int ms = left > 0 ? (int)((left + 999999) / 1000000) : 0;
            if (wait_ms < 0 || ms < wait_ms) wait_ms = ms;
        }
        if (frame_callback && frame_callback_armed_ns > 0) {
            int64_t cb_left = (frame_callback_armed_ns + 48000000LL) - monotonic_ns();
            int cb_ms = cb_left > 0 ? (int)((cb_left + 999999) / 1000000) : 0;
            if (wait_ms < 0 || cb_ms < wait_ms) wait_ms = cb_ms;
        }
        if (graveyard_timeout_ms >= 0 && (wait_ms < 0 || graveyard_timeout_ms < wait_ms)) {
            wait_ms = graveyard_timeout_ms;
        }
        pthread_mutex_unlock(&lock);
        int n = poll(fds, 2, wait_ms);
        if (n < 0 && errno == EINTR) {
            wl_display_cancel_read(display);
            continue;
        }
        if (n < 0) {
            wl_display_cancel_read(display);
            wayland_io_broken = 1;
            break;
        }
        if (fds[0].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) { wayland_io_broken = 1; break; }
        } else {
            wl_display_cancel_read(display);
        }
        if (fds[1].revents & POLLIN) {
            uint64_t value;
            while (read(wake_fd, &value, sizeof(value)) > 0) {}
        }
        if (wl_display_dispatch_pending(display) < 0) { wayland_io_broken = 1; break; }
    }
done:
    perf_dump();
    sd_activation_stop();
    if (hardware_mode() || sd_gpu_graveyard_has_pending(&gpu_graveyard)) {
        gpu_safe_teardown();
    }
    /* Mark teardown under &lock before destroying Wayland globals so RenderThread
     * callers of sd_window_gpu_window_acquire cannot race against disconnect (P0-10). */
    pthread_mutex_lock(&lock);
    teardown_done = 1;
    running = 0;
    struct wl_surface *old_surface = surface;
    struct wl_display *old_display = display;
    surface = NULL;
    display = NULL;
    if (seat_touch) { wl_touch_destroy(seat_touch); seat_touch = NULL; }
    if (seat_pointer) { wl_pointer_destroy(seat_pointer); seat_pointer = NULL; }
    if (keyboard) { wl_keyboard_destroy(keyboard); keyboard = NULL; keyboard_focus_known = 0; }
    pthread_mutex_unlock(&lock);

    if (frame_callback) {
        wl_callback_destroy(frame_callback);
        frame_callback = NULL;
        frame_callback_armed_ns = 0;
    }
    pthread_mutex_lock(&lock);
    back_ind_destroy_locked();
    pthread_mutex_unlock(&lock);
    if (extended_surface) {
        qt_extended_surface_destroy(extended_surface);
        extended_surface = NULL;
    }
    if (native_shell_surface) {
        wl_shell_surface_destroy(native_shell_surface);
        native_shell_surface = NULL;
    }
    if (toplevel) { xdg_toplevel_destroy(toplevel); toplevel = NULL; }
    if (xdg_surface) { xdg_surface_destroy(xdg_surface); xdg_surface = NULL; }
    if (old_surface) { wl_surface_destroy(old_surface); }
    if (primary_output) { wl_output_destroy(primary_output); primary_output = NULL; output_refresh_mhz = 0; }
    if (parent_backdrop) { wl_buffer_destroy(parent_backdrop); parent_backdrop = NULL; }
    sd_clipboard_shutdown();
    if (old_display) {
        wl_display_flush(old_display);
        wl_display_disconnect(old_display);
    }
    int requested = 0;
    pthread_mutex_lock(&lock);
    ++cover_cancel_sequence;
    uint64_t teardown_gen=cover_cancel_sequence+1;
    drop_pending_cover_locked();
    cover_attached=0;
    cover_restore_requested=0;
    cover_resume_frame=0;
    atomic_store_explicit(&gpu_steady_fastpath,0,memory_order_release);
    cover_lifecycle_complete=0;
    cover_ready_reported=0;
    requested = teardown_requested;
    teardown_done = 1;
    running = 0;
    pthread_cond_broadcast(&ready_condition);
    pthread_mutex_unlock(&lock);
    egl_cover_cancel(teardown_gen);
    if (requested) {
        if (thread_env) (*vm)->DetachCurrentThread(vm);
        return NULL;
    }
    if (callbacks_available()) {
        (*thread_env)->CallStaticVoidMethod(thread_env, host_class, closed_event);
        check_callback();
        (*vm)->DetachCurrentThread(vm);
    } else {
        _exit(0);
    }
    return NULL;
failed:
    perf_dump();
    sd_clipboard_shutdown();
    pthread_mutex_lock(&lock);
    ready = -1;
    running = 0;
    pthread_cond_broadcast(&ready_condition);
    pthread_mutex_unlock(&lock);
    if (display) wl_display_disconnect(display);
    if (thread_env) (*vm)->DetachCurrentThread(vm);
    return NULL;
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeSelectHardware(JNIEnv*e,jclass c,jboolean enabled){
 (void)c;
 const char *prev_hwui=getenv("SAILDROID_HWUI");
 if(!enabled&&prev_hwui&&!strcmp(prev_hwui,"1"))atomic_store(&headless_had_hwui,1);
 atomic_store(&selected_hardware,enabled?1:0);setenv("SAILDROID_HWUI",enabled?"1":"0",1);wake_host();
 pthread_mutex_lock(&lock);struct timespec deadline;clock_gettime(CLOCK_REALTIME,&deadline);deadline.tv_sec+=8;
 while(early_gpu&&!enabled){if(pthread_cond_timedwait(&ready_condition,&lock,&deadline)==ETIMEDOUT){pthread_mutex_unlock(&lock);(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/IllegalStateException"),"Software backend handoff timed out");return;}}
 pthread_mutex_unlock(&lock);
}
static int start_window(const char *ts, const char *as, int w, int h) {
    pthread_mutex_lock(&lock);
    if (running) {
        pthread_mutex_unlock(&lock);
        return 1;
    }
    perf_start_ns = monotonic_ns();
    perf_on = getenv("SAILDROID_PERF") != NULL;
    direct_shm = getenv("SAILDROID_DIRECT_SHM") != NULL;
    direct_copy = getenv("SAILDROID_NO_DIRECT_COPY") == NULL;
    buffer_count = getenv("SAILDROID_NO_TRIPLE_BUFFER") != NULL ? 2 : 3;
    if (perf_on && !perf_samples) {
        perf_samples = calloc(PERF_MAX_SAMPLES, sizeof(struct perf_sample));
        if (!perf_samples) perf_on = 0;
    }
    if (perf_on) perf_open_stream();
    source_w = w;
    source_h = h;
    width = height = 0;
    configured = 0;
    snprintf(title, sizeof(title), "%s", ts);
    snprintf(app_id, sizeof(app_id), "%s", as);
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) {
        pthread_mutex_unlock(&lock);
        return JNI_FALSE;
    }
    teardown_requested = 0;
    teardown_done = 0;
    wayland_io_broken = 0;
    running = 1;
    pthread_create(&thread, NULL, run_window, NULL);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 8;
    while (!ready) {
        if (pthread_cond_timedwait(&ready_condition, &lock, &deadline) == ETIMEDOUT) {
            running = 0;
            break;
        }
    }
    int success = ready == 1;
    pthread_mutex_unlock(&lock);
    if (success) {
        if (early_window) host_window_event("mapped", 1);
        else {
            void (*watch_wl)(int) = dlsym(RTLD_DEFAULT, "sd_host_watch_wayland_fd");
            int wfd = sd_window_display_fd();
            if (watch_wl && wfd >= 0) watch_wl(wfd);
        }
        const char *control = getenv("SAILDROID_CONTROL_SOCKET");
        sd_activation_set_trim(request_trim);
        sd_activation_set_event(request_host_event);
        sd_activation_set_gpu_timing(sd_window_set_gpu_timing);
        if (control && sd_activation_start(control, request_activation, request_close, request_open, request_dump) < 0) {
            fprintf(stderr, "SDWINDOW=activation_unavailable|errno=%d\n", errno);
        }
    } else {
        fprintf(stderr, "SDWINDOW=start_failed|%s\n", failure);
    }
    return success;
}
int sd_window_bootstrap(const char *name,const char *identity,int w,int h){early_window=1;return start_window(name,identity,w,h);}
JNIEXPORT jboolean JNICALL Java_SdWindowHost_nativeStart(JNIEnv*e,jclass c,jstring t,jstring a,jint w,jint h){
 (void)c;atomic_store_explicit(&callbacks_ready,1,memory_order_release);
 const char *ts=(*e)->GetStringUTFChars(e,t,NULL),*as=(*e)->GetStringUTFChars(e,a,NULL);
 int success=start_window(ts,as,w,h);(*e)->ReleaseStringUTFChars(e,t,ts);(*e)->ReleaseStringUTFChars(e,a,as);wake_host();
 if(success&&native_host_ready)native_host_ready();
 fprintf(stderr,"SDHOST=java_window_bound|pid=%d|surface=%p|reused=%d\n",getpid(),(void*)surface,early_window!=0);
 return success?JNI_TRUE:JNI_FALSE;
}
JNIEXPORT jlong JNICALL Java_SdWindowHost_nativeCoverFrame(JNIEnv*e,jclass c,jintArray data,jint w,jint h){
 (void)c;
 if(!data||!hardware_mode()||w<1||h<1||w>2160||h>4096||(*e)->GetArrayLength(e,data)!=w*h){(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/IllegalArgumentException"),"Invalid cover frame");return -1;}
 struct buffer *direct=NULL;
 int dst_w=0,dst_h=0,emit_clear=0;
 pthread_mutex_lock(&lock);
 uint64_t sequence=cover_cancel_sequence;
 if(width>0&&height>0){
  cover_buffer_dimensions(&dst_w,&dst_h);
  for(unsigned i=0;i<2;i++){
   if(cover_buffers[i].object&&cover_buffers[i].buf_w==dst_w&&cover_buffers[i].buf_h==dst_h&&!cover_buffers[i].busy&&!cover_buffers[i].reserved){
    direct=&cover_buffers[i];direct->reserved=1;direct->ready=0;break;
   }
  }
 }
 pthread_mutex_unlock(&lock);
 if(direct){
  void *java_pixels=(*e)->GetPrimitiveArrayCritical(e,data,NULL);
  if(java_pixels){
   copy_cover_fit(direct->pixels,(const uint32_t *)java_pixels,w,h,dst_w,dst_h);
   (*e)->ReleasePrimitiveArrayCritical(e,data,java_pixels,JNI_ABORT);
   pthread_mutex_lock(&lock);
   direct->reserved=0;
   if(sequence!=cover_cancel_sequence){pthread_mutex_unlock(&lock);return -1;}
   free(cover_pixels);cover_pixels=NULL;
   for(unsigned i=0;i<2;i++)if(&cover_buffers[i]!=direct)cover_buffers[i].ready=0;
   direct->src_w=w;direct->src_h=h;direct->ready=1;
   cover_width=w;cover_height=h;cover_pending=1;cover_lifecycle_complete=0;
   if(cover_ready_reported){cover_ready_reported=0;emit_clear=1;}
   pthread_mutex_unlock(&lock);
   if(emit_clear)host_window_event("cover-ready",0);
   wake_host();
   return (jlong)sequence;
  }
  pthread_mutex_lock(&lock);direct->reserved=0;pthread_mutex_unlock(&lock);
 }
 uint32_t *pixels=malloc((size_t)w*h*4);if(!pixels)return -1;
 (*e)->GetIntArrayRegion(e,data,0,w*h,(jint*)pixels);
 if((*e)->ExceptionCheck(e)){free(pixels);return -1;}
 pthread_mutex_lock(&lock);
 if(sequence!=cover_cancel_sequence){pthread_mutex_unlock(&lock);free(pixels);return -1;}
 for(unsigned i=0;i<2;i++)cover_buffers[i].ready=0;
 free(cover_pixels);cover_pixels=pixels;cover_width=w;cover_height=h;cover_pending=1;cover_lifecycle_complete=0;
 if(cover_ready_reported){cover_ready_reported=0;emit_clear=1;}
 pthread_mutex_unlock(&lock);
 if(emit_clear)host_window_event("cover-ready",0);
 wake_host();
 return (jlong)sequence;
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeCoverLifecycleComplete(JNIEnv*e,jclass c,jlong generation){
 (void)e;(void)c;
 pthread_mutex_lock(&lock);
 int current=(uint64_t)generation==cover_cancel_sequence;
 if(current)cover_lifecycle_complete=1;
 pthread_mutex_unlock(&lock);
 if(current)wake_host();
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeCoverCancel(JNIEnv*e,jclass c){
 (void)e;(void)c;
 cancel_cover();
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeMarkAppWindow(JNIEnv*e,jclass c,jint id){
 (void)e;(void)c;
 if(id<=0)return;
 pthread_mutex_lock(&lock);
 struct gpu_layer *p=gpu_layer(id);
 if(p)p->is_app_window=1;
 pthread_mutex_unlock(&lock);
}
JNIEXPORT jintArray JNICALL Java_SdWindowHost_nativeCoverSubsurfaces(JNIEnv*e,jclass c){
 (void)c;
 if(!hardware_mode())return NULL;
 enum { STRIDE = 9, MAX_ITEMS = 32 };
 jint items[MAX_ITEMS * STRIDE];
 int egl_ids[16];
 int count = 0, egl_count = 0;
 uint64_t gen = 0;
 pthread_mutex_lock(&lock);
 gen = cover_cancel_sequence + 1;
 for (struct gpu_layer *p = gpu_layers; p && count < MAX_ITEMS; p = p->next) {
  if (p->is_app_window || p->retired || !p->visible || p->width < 1 || p->height < 1) continue;
  int kind = 0;
  if (p->color_layer) kind = 1;
  else if (p->cpu_layer && p->cpu_ready && p->cpu_ready_w > 0 && p->cpu_ready_h > 0) kind = 2;
  else if (!p->cpu_layer && p->current != NULL) kind = 3;
  if (kind == 0) continue;
  jint *dst = items + count * STRIDE;
  dst[0] = p->id;
  dst[1] = p->x;
  dst[2] = p->y;
  dst[3] = p->width;
  dst[4] = p->height;
  dst[5] = p->z;
  dst[6] = kind;
  dst[7] = (jint)p->color;
  dst[8] = p->opaque ? 1 : 0;
  count++;
  if (kind == 3 && egl_count < 16) egl_ids[egl_count++] = p->id;
 }
 pthread_mutex_unlock(&lock);
 if (egl_count > 0) egl_cover_arm(gen, egl_ids, egl_count);
 if (count == 0) return NULL;
 jintArray arr = (*e)->NewIntArray(e, count * STRIDE);
 if (!arr) return NULL;
 (*e)->SetIntArrayRegion(e, arr, 0, count * STRIDE, items);
 return arr;
}
JNIEXPORT jintArray JNICALL Java_SdWindowHost_nativeCoverCaptureLayer(JNIEnv*e,jclass c,jint id,jint maxW,jint maxH,jintArray outDims){
 (void)c;
 if(!hardware_mode()||id<=0||maxW<1||maxH<1||!outDims||(*e)->GetArrayLength(e,outDims)<2)return NULL;
 if(maxW>2160)maxW=2160;
 if(maxH>2160)maxH=2160;
 int is_cpu=0,is_egl=0,opaque=0,src_w=0,src_h=0,fmt=0;
 uint64_t gen=0;
 uint32_t *cpu_argb=NULL;
 int dst_w=0,dst_h=0;
 pthread_mutex_lock(&lock);
 gen=cover_cancel_sequence+1;
 struct gpu_layer *p=find_gpu_layer(id);
 if(p&&!p->retired){
  opaque=p->opaque;
  if(p->cpu_layer&&p->cpu_ready&&p->cpu_ready_w>0&&p->cpu_ready_h>0){
   is_cpu=1;
   src_w=p->cpu_ready_w;src_h=p->cpu_ready_h;fmt=p->cpu_ready_fmt;
   dst_w=src_w;dst_h=src_h;
   if(dst_w>maxW){dst_h=(int)(((int64_t)dst_h*maxW+dst_w/2)/dst_w);dst_w=maxW;}
   if(dst_h>maxH){dst_w=(int)(((int64_t)dst_w*maxH+dst_h/2)/dst_h);dst_h=maxH;}
   if(dst_w<1)dst_w=1;
   if(dst_h<1)dst_h=1;
   cpu_argb=malloc((size_t)dst_w*(size_t)dst_h*4u);
   if(cpu_argb){
    cpu_copy_frame(cpu_argb,dst_w,dst_h,p->cpu_ready,src_w,src_h,fmt);
    if(opaque){
     size_t total=(size_t)dst_w*(size_t)dst_h;
     for(size_t i=0;i<total;i++)cpu_argb[i]|=0xff000000u;
    }
   }
  }else if(!p->color_layer&&!p->cpu_layer&&p->current!=NULL){
   is_egl=1;
  }
 }
 pthread_mutex_unlock(&lock);
 if(is_cpu){
  if(!cpu_argb)return NULL;
  jintArray arr=(*e)->NewIntArray(e,dst_w*dst_h);
  if(arr){
   (*e)->SetIntArrayRegion(e,arr,0,dst_w*dst_h,(const jint*)cpu_argb);
   jint dims[2]={dst_w,dst_h};
   (*e)->SetIntArrayRegion(e,outDims,0,2,dims);
   fprintf(stderr,"SDCOVER=cpu_surfaceview|id=%d|src=%dx%d|dst=%dx%d|fmt=%d|opaque=%d\n",id,src_w,src_h,dst_w,dst_h,fmt,opaque);
  }
  free(cpu_argb);
  return arr;
 }
 if(is_egl){
  int w=0,h=0;
  uint32_t *px=NULL;
  if(egl_cover_wait(gen,id,70,&w,&h,&px)==0&&px&&w>0&&h>0){
   jintArray arr=(*e)->NewIntArray(e,w*h);
   if(arr){
    (*e)->SetIntArrayRegion(e,arr,0,w*h,(const jint*)px);
    jint dims[2]={w,h};
    (*e)->SetIntArrayRegion(e,outDims,0,2,dims);
   }
   free(px);
   return arr;
  }
  free(px);
 }
 return NULL;
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeCoverCaptureEnd(JNIEnv*e,jclass c){
 (void)e;(void)c;
 if(!hardware_mode())return;
 pthread_mutex_lock(&lock);
 uint64_t gen=cover_cancel_sequence+1;
 pthread_mutex_unlock(&lock);
 egl_cover_finish(gen);
}
int sd_window_display_available(void){return atomic_load(&running);}
void sd_window_request_display_frame(void) {
    pthread_mutex_lock(&lock);
    if (perf_on) perf_request_frame_calls++;
    int new_request = !want_frame;
    want_frame = 1;
    pthread_mutex_unlock(&lock);
    if (new_request && sd_window_gpu_timing_enabled()) gpu_clock_event("request", monotonic_ns());
    wake_host();
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeRequestFrame(JNIEnv*e,jclass c){(void)e;(void)c;sd_window_request_display_frame();}
JNIEXPORT jboolean JNICALL Java_SdWindowHost_nativeActivityTimingEnabled(JNIEnv *e,jclass c){
    (void)e;(void)c;
    return sd_window_gpu_timing_enabled()?JNI_TRUE:JNI_FALSE;
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativePresent(JNIEnv*e,jclass c,jintArray data,jint w,jint h){
    (void)c;
    if(perf_on)perf_present_ns=monotonic_ns();
    int rot=atomic_load_explicit(&display_rotation,memory_order_relaxed);
    int dim_ok=(w==source_w&&h==source_h)||((rot==1||rot==3)&&w==source_h&&h==source_w);
    if(!dim_ok||(*e)->GetArrayLength(e,data)!=w*h){(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/IllegalArgumentException"),"Frame dimensions differ from display");return;}
    if(!direct_shm){
        pthread_mutex_lock(&lock);
        if(perf_on){perf_mutex_wait_ns=monotonic_ns()-perf_present_ns;perf_presents++;}
        (*e)->GetIntArrayRegion(e,data,0,w*h,(jint*)latest);
        latest_w=w;latest_h=h;
        if(perf_on)perf_present_done_ns=monotonic_ns();
        dirty=1;pthread_mutex_unlock(&lock);wake_host();return;
    }
    struct buffer*target=NULL;
    pthread_mutex_lock(&lock);
    if(perf_on){perf_mutex_wait_ns=monotonic_ns()-perf_present_ns;perf_presents++;}
    for(int i=0;i<buffer_count;i++)if(!buffers[i].busy&&!buffers[i].ready&&!buffers[i].reserved){target=&buffers[i];break;}
    if(target){target->reserved=1;target->src_w=w;target->src_h=h;}
    pthread_mutex_unlock(&lock);
    if(!target){perf_dropped++;perf_dropped_pending++;return;}
    int64_t copy_started=perf_on?monotonic_ns():0;
    void*java_pixels=(*e)->GetPrimitiveArrayCritical(e,data,NULL);
    if(java_pixels)copy_scaled(target->pixels,(const uint32_t*)java_pixels,w,h,width,height);
    (*e)->ReleasePrimitiveArrayCritical(e,data,java_pixels,JNI_ABORT);
    if(perf_on)perf_memcpy_ns=monotonic_ns()-copy_started;
    pthread_mutex_lock(&lock);
    target->reserved=0;
    if(java_pixels)target->ready=1;else perf_dropped++;
    if(perf_on)perf_present_done_ns=monotonic_ns();
    pthread_mutex_unlock(&lock);
    wake_host();
}
JNIEXPORT jobject JNICALL Java_SdWindowHost_nativeDirectAcquire(JNIEnv*e,jclass c){
    (void)c;
    if(!abgr_buffers()||atomic_load_explicit(&display_rotation,memory_order_relaxed)!=0)return NULL;
    struct buffer*target=NULL;int index=-1;
    int64_t acquire_started=perf_on?monotonic_ns():0;
    pthread_mutex_lock(&lock);
    if(perf_on)perf_mutex_wait_ns=monotonic_ns()-acquire_started;
    for(int i=0;i<buffer_count;i++)if(!buffers[i].busy&&!buffers[i].ready&&!buffers[i].reserved){target=&buffers[i];index=i;break;}
    if(target){target->reserved=1;target->src_w=source_w;target->src_h=source_h;direct_target=index;}
    pthread_mutex_unlock(&lock);
    if(!target)return NULL;
    if(!target->direct_view){
        jobject local=(*e)->NewDirectByteBuffer(e,target->pixels,(jlong)target->size);
        if(!local)return NULL;
        target->direct_view=(*e)->NewGlobalRef(e,local);
        (*e)->DeleteLocalRef(e,local);
    }
    return target->direct_view;
}
JNIEXPORT jboolean JNICALL Java_SdWindowHost_nativeDirectCommit(JNIEnv*e,jclass c){
    (void)e;(void)c;
    if(perf_on){
        perf_memcpy_ns=0;
        perf_present_ns=monotonic_ns();perf_presents++;perf_present_done_ns=perf_present_ns;
    }
    int index=direct_target;direct_target=-1;
    if(index<0)return JNI_FALSE;
    pthread_mutex_lock(&lock);
    buffers[index].reserved=0;buffers[index].ready=1;
    pthread_mutex_unlock(&lock);
    wake_host();
    return JNI_TRUE;
}
static void stop_window_sync(int wait_ms) {
    pthread_mutex_lock(&lock);
    if (!running && teardown_done) {
        pthread_mutex_unlock(&lock);
        return;
    }
    teardown_requested = 1;
    running = 0;
    pthread_mutex_unlock(&lock);
    wake_host();
    if (wait_ms <= 0) return;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
    deadline.tv_sec += wait_ms / 1000 + deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&lock);
    while (!teardown_done) {
        if (pthread_cond_timedwait(&ready_condition, &lock, &deadline) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeStop(JNIEnv*e,jclass c){
    (void)e;(void)c;
    stop_window_sync(500);
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeSetOrientation(JNIEnv *e, jclass c, jint rotation) {
    (void)e; (void)c;
    int norm = (rotation == 1 || rotation == 3) ? rotation : 0;
    pthread_mutex_lock(&lock);
    int prev = atomic_load_explicit(&display_rotation, memory_order_relaxed);
    if (norm != prev) {
        atomic_store_explicit(&display_rotation, norm, memory_order_release);
        orientation_dirty = 1;
        if (back_ind_side != 0) {
            back_ind_side = 0;
            back_ind_dirty = 1;
        }
    }
    pthread_mutex_unlock(&lock);
    if (norm != prev) wake_host();
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeUpdateBackIndicator(
        JNIEnv *e, jclass c, jint side, jint y, jfloat progress, jboolean armed) {
    (void)e; (void)c;
    pthread_mutex_lock(&lock);
    if (running) {
        int next_side = (side == 1 || side == 2) ? side : 0;
        int next_armed = armed ? 1 : 0;
        if (next_side != back_ind_side || next_side != 0) {
            back_ind_side = next_side;
            back_ind_y = y;
            back_ind_progress = progress;
            back_ind_armed = next_armed;
            back_ind_dirty = 1;
        }
    }
    pthread_mutex_unlock(&lock);
    wake_host();
}
static unsigned test_destroy_shm_buf(void *dpy, void *buf) {
    (void)dpy;
    if (buf) wl_buffer_destroy((struct wl_buffer *)buf);
    return 1;
}
static struct wl_buffer *test_alloc_shm_buf(int w, int h, uint32_t color) {
    size_t sz = (size_t)w * (size_t)h * 4;
    int fd = memfd_create("sd-graveyard-test", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)sz) < 0) { close(fd); return NULL; }
    uint32_t *px = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return NULL; }
    for (size_t i = 0; i < sz / 4; i++) px[i] = color;
    munmap(px, sz);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int)sz);
    close(fd);
    if (!pool) return NULL;
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return b;
}
int sd_window_test_run_graveyard_shm_cycle(void) {
    if (!start_window("GraveyardProbe", "org.saildroid.graveyard", 160, 240)) return -1;
    pthread_mutex_lock(&lock);
    ensure_gpu_graveyard_locked();
    if (!subcompositor || !shm || !surface) {
        pthread_mutex_unlock(&lock);
        stop_window_sync(500);
        return -2;
    }
    struct wl_buffer *startup = test_alloc_shm_buf(width, height, 0xffd02b19u);
    if (!startup) {
        pthread_mutex_unlock(&lock);
        stop_window_sync(500);
        return -4;
    }
    wl_surface_attach(surface, startup, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    fprintf(stderr, "SDTEST=startup-parent|buffer=%u\n", wl_proxy_get_id((struct wl_proxy *)startup));
    gpu_startup_mapped = 1;
    atomic_store(&selected_hardware, 1);
    struct gpu_layer *p = gpu_layer(1);
    p->width = 160; p->height = 240; p->visible = 1;
    struct sd_gpu_gen *g1 = calloc(1, sizeof(*g1));
    g1->id = 1; g1->gen = ++gpu_next_gen; g1->bound_egl = 1; g1->state = SD_GPU_GEN_LIVE;
    g1->surface = wl_compositor_create_surface(compositor);
    g1->subsurface = wl_subcompositor_get_subsurface(subcompositor, (struct wl_surface *)g1->surface, surface);
    g1->stack_order = ++gpu_stack_order;
    wl_subsurface_set_desync((struct wl_subsurface *)g1->subsurface);
    wl_subsurface_set_position((struct wl_subsurface *)g1->subsurface, 0, 0);
    struct wl_buffer *b1 = test_alloc_shm_buf(160, 240, 0xff224466u);
    wl_surface_attach((struct wl_surface *)g1->surface, b1, 0, 0);
    wl_surface_damage((struct wl_surface *)g1->surface, 0, 0, 160, 240);
    wl_surface_commit((struct wl_surface *)g1->surface);
    wl_surface_commit(surface);
    g1->frames_presented = 1;
    g1->layer_next = p->gens; p->gens = g1; p->current = g1;

    struct sd_gpu_gen *g2 = calloc(1, sizeof(*g2));
    g2->id = 1; g2->gen = ++gpu_next_gen; g2->bound_egl = 1; g2->state = SD_GPU_GEN_LIVE;
    g2->surface = wl_compositor_create_surface(compositor);
    g2->subsurface = wl_subcompositor_get_subsurface(subcompositor, (struct wl_surface *)g2->surface, surface);
    g2->stack_order = ++gpu_stack_order;
    wl_subsurface_set_desync((struct wl_subsurface *)g2->subsurface);
    wl_subsurface_set_position((struct wl_subsurface *)g2->subsurface, 0, 0);
    struct wl_buffer *b2 = test_alloc_shm_buf(160, 240, 0xff336699u);
    g2->layer_next = p->gens; p->gens = g2; p->current = g2;
    wl_display_flush(display);
    pthread_mutex_unlock(&lock);

    sd_window_gpu_presented_gen(1, g1->gen);
    usleep(40000);

    pthread_mutex_lock(&lock);
    struct wl_buffer *cover = test_alloc_shm_buf(width, height, 0xff224488u);
    if (!cover || !parent_backdrop) {
        pthread_mutex_unlock(&lock);
        stop_window_sync(500);
        return -5;
    }
    wl_surface_attach(surface, cover, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    cover_attached = 1;
    fprintf(stderr, "SDTEST=resume-cover|buffer=%u\n", wl_proxy_get_id((struct wl_proxy *)cover));
    pthread_mutex_unlock(&lock);
    cancel_cover();
    sd_window_gpu_release(1, g1->gen, (void *)0x1, b1, test_destroy_shm_buf);
    usleep(40000);

    pthread_mutex_lock(&lock);
    if (!cover_attached || !cover_restore_requested) {
        pthread_mutex_unlock(&lock);
        stop_window_sync(500);
        return -6;
    }
    fprintf(stderr, "SDTEST=cover-held-before-visible-frame\n");
    wl_surface_attach((struct wl_surface *)g2->surface, b2, 0, 0);
    wl_surface_damage((struct wl_surface *)g2->surface, 0, 0, 160, 240);
    wl_surface_commit((struct wl_surface *)g2->surface);
    wl_surface_commit(surface);
    wl_display_flush(display);
    pthread_mutex_unlock(&lock);
    sd_window_gpu_presented_gen(1, g2->gen);

    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&lock);
        uint64_t reaped = gpu_graveyard.reaped_count;
        pthread_mutex_unlock(&lock);
        if (reaped >= 1) break;
        usleep(20000);
    }

    pthread_mutex_lock(&lock);
    wl_buffer_destroy(startup);
    wl_buffer_destroy(cover);
    pthread_mutex_unlock(&lock);
    sd_window_gpu_release(1, g2->gen, (void *)0x1, b2, test_destroy_shm_buf);
    stop_window_sync(500);
    return gpu_graveyard.reaped_count >= 2 ? 0 : -3;
}
JNIEXPORT jboolean JNICALL Java_SdWindowHost_nativeMoveTaskToBack(JNIEnv*e,jclass c){
 (void)e;(void)c;
 pthread_mutex_lock(&lock);
 int available=running&&extended_surface;
 if(available){want_lower=1;want_raise=0;}
 pthread_mutex_unlock(&lock);
 if(available){host_window_event("task-background",1);wake_host();}
 return available?JNI_TRUE:JNI_FALSE;
}
static jlong display_init(JNIEnv *e, jclass c, jobject weak, jobject queue, jint source) {
    (void)c;
    if (perf_on) perf_display_init_calls++;
    if (source != 0 && source != 1) {
        (*e)->ThrowNew(e, (*e)->FindClass(e, "java/lang/IllegalArgumentException"), "Unknown display event source");
        return 0;
    }
    return (*e)->CallStaticLongMethod(e, frame_class, display_init_method, weak, queue);
}
static void display_dispose(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    (*e)->CallStaticVoidMethod(e, frame_class, display_dispose_method, id);
}
static void display_schedule(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    if (perf_on) perf_display_schedule_calls++;
    (*e)->CallStaticVoidMethod(e, frame_class, display_schedule_method, id);
}
static jlong surface_lock(JNIEnv *e, jclass c, jlong id, jobject canvas, jobject rect) {
    (void)c;
    if (perf_on && !perf_draw_start) perf_draw_start = monotonic_ns();
    jlong result = (*e)->CallStaticLongMethod(e, surface_class, surface_lock_method, id, canvas, rect);
    if (perf_on) perf_lock_ret_ns = monotonic_ns();
    return result;
}
static void surface_unlock(JNIEnv *e, jclass c, jlong id, jobject canvas) {
    (void)c;
    if (perf_on) {
        int64_t begun = monotonic_ns();
        if (perf_draw_start) {
            perf_draw_ns += begun - perf_draw_start;
            perf_draws++;
        }
        perf_unlock_ns = begun;
    }
    (*e)->CallStaticVoidMethod(e, surface_class, surface_unlock_method, id, canvas);
}
static void surface_release(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    (*e)->CallStaticVoidMethod(e, surface_class, surface_release_method, id);
}
static jboolean surface_valid(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    return (*e)->CallStaticBooleanMethod(e, surface_class, surface_valid_method, id);
}
static jboolean surface_behind(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    return (*e)->CallStaticBooleanMethod(e, surface_class, surface_behind_method, id);
}
static jint surface_width(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    return (*e)->CallStaticIntMethod(e, surface_class, surface_width_method, id);
}
static jint surface_height(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    return (*e)->CallStaticIntMethod(e, surface_class, surface_height_method, id);
}
static void surface_allocate(JNIEnv *e, jclass c, jlong id) {
    (void)c;
    (*e)->CallStaticVoidMethod(e, surface_class, surface_allocate_method, id);
}
static jlong unsupported_texture(JNIEnv*e,jclass c,jobject texture){(void)c;(void)texture;(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/UnsupportedOperationException"),"SurfaceTexture requires a native graphics producer");return 0;}
static jlong unsupported_control(JNIEnv*e,jclass c,jlong value){(void)c;(void)value;(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/UnsupportedOperationException"),"SurfaceControl is not a local window");return 0;}
static jlong unsupported_read(JNIEnv*e,jclass c,jlong value,jobject p){(void)c;(void)value;(void)p;(*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/UnsupportedOperationException"),"Cross-process Surface parcels unavailable");return 0;}
static void unsupported_write(JNIEnv*e,jclass c,jlong value,jobject p){(void)unsupported_read(e,c,value,p);}
static jobject unsupported_egl_window(JNIEnv *e,jclass type,jobject display,jobject config,jobject window,jintArray attributes,jint offset){
    (void)type;(void)display;(void)config;(void)window;(void)attributes;(void)offset;
    (*e)->ThrowNew(e,(*e)->FindClass(e,"java/lang/UnsupportedOperationException"),"This raster Surface has no EGL native-window producer");return NULL;
}
JNIEXPORT void JNICALL Java_SdWindowHost_nativeInstall(JNIEnv *e, jclass c) {
    host_class = (*e)->NewGlobalRef(e, c);
    diagnostics_class = (*e)->NewGlobalRef(e, (*e)->FindClass(e, "SdRuntimeDiagnostics"));
    if (!diagnostics_class || (*e)->ExceptionCheck(e)) return;
    dump_method = (*e)->GetStaticMethodID(e,diagnostics_class,"dumpThreads","()V");
    if ((*e)->ExceptionCheck(e)) return;
    trim_method = (*e)->GetStaticMethodID(e,diagnostics_class,"trimMemory","(I)V");
    if ((*e)->ExceptionCheck(e)) return;
    host_event_method = (*e)->GetStaticMethodID(e,diagnostics_class,"onHostEvent","(Ljava/lang/String;)V");
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
    frame_class = (*e)->NewGlobalRef(e, (*e)->FindClass(e, "SdDisplayFrames"));
    if (!frame_class || (*e)->ExceptionCheck(e)) return;
    display_init_method = (*e)->GetStaticMethodID(e, frame_class, "initialize", "(Ljava/lang/ref/WeakReference;Landroid/os/MessageQueue;)J");
    display_dispose_method = (*e)->GetStaticMethodID(e, frame_class, "dispose", "(J)V");
    display_schedule_method = (*e)->GetStaticMethodID(e, frame_class, "schedule", "(J)V");
    if ((*e)->ExceptionCheck(e)) return;
    surface_class = (*e)->NewGlobalRef(e, (*e)->FindClass(e, "SdSurfaceStore"));
    if (!surface_class || (*e)->ExceptionCheck(e)) return;
    surface_lock_method = (*e)->GetStaticMethodID(e, surface_class, "lock", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)J");
    surface_unlock_method = (*e)->GetStaticMethodID(e, surface_class, "unlock", "(JLandroid/graphics/Canvas;)V");
    surface_release_method = (*e)->GetStaticMethodID(e, surface_class, "release", "(J)V");
    surface_valid_method = (*e)->GetStaticMethodID(e, surface_class, "valid", "(J)Z");
    surface_behind_method = (*e)->GetStaticMethodID(e, surface_class, "consumerBehind", "(J)Z");
    surface_width_method = (*e)->GetStaticMethodID(e, surface_class, "width", "(J)I");
    surface_height_method = (*e)->GetStaticMethodID(e, surface_class, "height", "(J)I");
    surface_allocate_method = (*e)->GetStaticMethodID(e, surface_class, "allocate", "(J)V");
    if ((*e)->ExceptionCheck(e)) return;
    perf_compose_field = (*e)->GetStaticFieldID(e, surface_class, "composes", "J");
    perf_erase_field = (*e)->GetStaticFieldID(e, surface_class, "composeEraseNs", "J");
    perf_draw_field = (*e)->GetStaticFieldID(e, surface_class, "composeDrawNs", "J");
    perf_pixels_field = (*e)->GetStaticFieldID(e, surface_class, "composePixelsNs", "J");
    perf_present_java_field = (*e)->GetStaticFieldID(e, surface_class, "composePresentNs", "J");
    perf_creq_field = (*e)->GetStaticFieldID(e, surface_class, "composeRequests", "J");
    perf_cfall_field = (*e)->GetStaticFieldID(e, surface_class, "composeFallbacks", "J");
    perf_fast_field = (*e)->GetStaticFieldID(e, surface_class, "fastPathFrames", "J");
    perf_layers_field = (*e)->GetStaticFieldID(e, surface_class, "lastLayerCount", "J");
    perf_layer_alpha_field = (*e)->GetStaticFieldID(e, surface_class, "lastLayerAlphaMilli", "J");
    perf_layer_full_field = (*e)->GetStaticFieldID(e, surface_class, "lastLayerFull", "J");
    perf_layer_ident_field = (*e)->GetStaticFieldID(e, surface_class, "lastLayerIdentity", "J");
    perf_locks_field = (*e)->GetStaticFieldID(e, surface_class, "locks", "J");
    perf_unlocks_field = (*e)->GetStaticFieldID(e, surface_class, "unlocks", "J");
    perf_transactions_field = (*e)->GetStaticFieldID(e, surface_class, "draws", "J");
    perf_direct_copies_field = (*e)->GetStaticFieldID(e, surface_class, "directCopies", "J");
    perf_direct_misses_field = (*e)->GetStaticFieldID(e, surface_class, "directMisses", "J");
    perf_direct_drops_field = (*e)->GetStaticFieldID(e, surface_class, "directDrops", "J");
    perf_recoveries_field = (*e)->GetStaticFieldID(e, surface_class, "recoveries", "J");
    sd_perf_fields_guard(e);
    frame_done = (*e)->GetStaticMethodID(e, c, "onNativeFrame", "(J)V");
    input_event = (*e)->GetStaticMethodID(e, c, "onNativeInput", "(IIFFJ)V");
    focus_event = (*e)->GetStaticMethodID(e, c, "onNativeFocus", "(Z)V");
    closed_event = (*e)->GetStaticMethodID(e, c, "onNativeClosed", "()V");
    visibility_event = (*e)->GetStaticMethodID(e, c, "onNativeVisibility", "(I)V");
    open_event = (*e)->GetStaticMethodID(e, c, "onNativeOpenUri", "(Ljava/lang/String;)Z");
    JNINativeMethod dm[] = {
        {"nativeInit", "(Ljava/lang/ref/WeakReference;Landroid/os/MessageQueue;I)J", display_init},
        {"nativeDispose", "(J)V", display_dispose},
        {"nativeScheduleVsync", "(J)V", display_schedule},
    };
    jclass der_cls = (*e)->FindClass(e, "android/view/DisplayEventReceiver");
    if (!der_cls || (*e)->RegisterNatives(e, der_cls, dm, 3) < 0) return;
    JNINativeMethod sm[] = {
        {"nativeLockCanvas", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)J", surface_lock},
        {"nativeUnlockCanvasAndPost", "(JLandroid/graphics/Canvas;)V", surface_unlock},
        {"nativeRelease", "(J)V", surface_release},
        {"nativeIsValid", "(J)Z", surface_valid},
        {"nativeIsConsumerRunningBehind", "(J)Z", surface_behind},
        {"nativeAllocateBuffers", "(J)V", surface_allocate},
        {"nativeGetWidth", "(J)I", surface_width},
        {"nativeGetHeight", "(J)I", surface_height},
        {"nativeCreateFromSurfaceTexture", "(Landroid/graphics/SurfaceTexture;)J", unsupported_texture},
        {"nativeCreateFromSurfaceControl", "(J)J", unsupported_control},
        {"nativeReadFromParcel", "(JLandroid/os/Parcel;)J", unsupported_read},
        {"nativeWriteToParcel", "(JLandroid/os/Parcel;)V", unsupported_write},
    };
    jclass surf_cls = (*e)->FindClass(e, "android/view/Surface");
    if (!surf_cls || (*e)->RegisterNatives(e, surf_cls, sm, sizeof(sm) / sizeof(sm[0])) < 0) return;
    JNINativeMethod ew[] = {
        {"_eglCreateWindowSurface", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)Landroid/opengl/EGLSurface;", unsupported_egl_window},
        {"_eglCreateWindowSurfaceTexture", "(Landroid/opengl/EGLDisplay;Landroid/opengl/EGLConfig;Ljava/lang/Object;[II)Landroid/opengl/EGLSurface;", unsupported_egl_window},
    };
    jclass egl_cls = (*e)->FindClass(e, "android/opengl/EGL14");
    if (!egl_cls || (*e)->RegisterNatives(e, egl_cls, ew, 2) < 0) return;
    sd_control_install(e);
    sd_clipboard_install(e);
    /* Headless service/GPU child processes (e.g. XWeb/Chromium GPU process)
     * run SdWindowHost.installHeadless(), which disables the Wayland window
     * backend without calling SdTexture.install(). When the host session has
     * HWUI enabled (and the app did not opt out via appOptedOutOfHardware()),
     * install SdTexture here so cross-process BufferQueue Surface parceling
     * and offscreen EGL window surfaces work inside service processes too. */
    if (atomic_load(&selected_hardware) == 0 && atomic_load(&headless_had_hwui) != 0) {
        jmethodID hw_method = (*e)->GetStaticMethodID(e, c, "hardware", "()Z");
        jboolean hw_java = JNI_FALSE;
        if (hw_method && !(*e)->ExceptionCheck(e)) {
            hw_java = (*e)->CallStaticBooleanMethod(e, c, hw_method);
        }
        if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
        if (hw_java) {
            jclass tex_cls = (*e)->FindClass(e, "SdTexture");
            if (tex_cls && !(*e)->ExceptionCheck(e)) {
                jmethodID tex_install = (*e)->GetStaticMethodID(e, tex_cls, "install", "()V");
                if (tex_install && !(*e)->ExceptionCheck(e)) {
                    setenv("SAILDROID_HWUI", "1", 1);
                    (*e)->CallStaticVoidMethod(e, tex_cls, tex_install);
                    if ((*e)->ExceptionCheck(e)) {
                        (*e)->ExceptionDescribe(e);
                        (*e)->ExceptionClear(e);
                    }
                    setenv("SAILDROID_HWUI", "0", 1);
                }
                (*e)->DeleteLocalRef(e, tex_cls);
            }
            if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
        }
    }
}
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*v,void*r){(void)r;vm=v;return JNI_VERSION_1_6;}
void sd_window_bind_vm(JavaVM *value){vm=value;}
JNIEXPORT jint JNICALL Java_SdWindowHost_nativeClientHeight(JNIEnv *env,jclass cls){
    (void)env;(void)cls;
    int rot=atomic_load_explicit(&display_rotation,memory_order_relaxed);
    int pw=width>0?width:source_w;
    int ph=height>0?height:source_h;
    return (rot==1||rot==3)?pw:ph;
}
