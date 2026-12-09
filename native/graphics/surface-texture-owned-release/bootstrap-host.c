#define _GNU_SOURCE
#include <jni.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>

extern void sd_texture_set_allocator(void*);
extern int sd_texture_allocate(unsigned,unsigned,int,unsigned,uint64_t,const void**,unsigned*);
extern int sd_texture_owns_handle(const void*);
extern int sd_texture_dmabuf_info(const void*,int*,unsigned*,unsigned*,unsigned*,unsigned*);
static void* (*android_open)(const char*,int);
static void* (*android_symbol)(void*,const char*);
static const void* (*buffer_handle)(void*);
static void* (*client_buffer)(void*);
static void (*hardware_release)(JNIEnv*,jclass,jlong);
static int (*hardware_id)(void*);
static void (*real_release)(JNIEnv*,jclass,jlong);
static jclass raster_store, surface_type;
static jfieldID surface_pointer;
static jmethodID raster_lock, raster_unlock, raster_release, raster_valid;
static jmethodID raster_width, raster_height, raster_behind, raster_allocate, raster_frame;
static jlong (*real_lock)(JNIEnv*,jclass,jlong,jobject,jobject);
static void (*real_unlock)(JNIEnv*,jclass,jlong,jobject);
static jboolean (*real_valid)(JNIEnv*,jclass,jlong), (*real_behind)(JNIEnv*,jclass,jlong);
static jint (*real_width)(JNIEnv*,jclass,jlong), (*real_height)(JNIEnv*,jclass,jlong);
static void (*real_allocate)(JNIEnv*,jclass,jlong);
static jlong (*real_frame)(JNIEnv*,jclass,jlong);
static jlong (*real_read_parcel)(JNIEnv*,jclass,jlong,jobject);
static void (*real_write_parcel)(JNIEnv*,jclass,jlong,jobject);
static jobject (*real_egl_window)(JNIEnv*,jclass,jobject,jobject,jobject,jintArray,jint);
static JNINativeMethod surface_methods[128],egl_methods[128],applied_surface[16];
static int surface_count,egl_count,applied_surface_count;
static JNINativeMethod* capture_target;
static int* capture_count;
static jint capture_natives(JNIEnv*env,jclass type,const JNINativeMethod*methods,jint count) {
    (void)env;(void)type;
    if(count<0||count>128)return JNI_ERR;
    memcpy(capture_target,methods,sizeof(*methods)*count);*capture_count=count;return JNI_OK;
}
static int capture(JNIEnv*env,int(*reg)(JNIEnv*),JNINativeMethod*target,int*count) {
    /* Keep the real JNIEnvExt/thread. Only its per-env dispatch pointer changes
     * temporarily while this same thread calls the upstream registrar. */
    const struct JNINativeInterface_* original=*env;
    struct JNINativeInterface_ table=*original;
    table.RegisterNatives=capture_natives;
    capture_target=target;capture_count=count;
    *(const struct JNINativeInterface_**)env=&table;
    int result=reg(env);
    *(const struct JNINativeInterface_**)env=original;
    capture_target=NULL;capture_count=NULL;
    return result;
}
static void mixed_release(JNIEnv*env,jclass type,jlong pointer) {
    if (pointer < 0 && raster_store && raster_release) {
        (*env)->CallStaticVoidMethod(env, raster_store, raster_release, -pointer);
        return;
    }
    /* The helper can distinguish its local HostProducer window from a real
     * BufferQueue Surface. Each is released by its original reference owner. */
    if(pointer&&hardware_id((void*)(intptr_t)pointer)>0)hardware_release(env,type,pointer);
    else real_release(env,type,pointer);
}
JNIEXPORT void JNICALL Java_SdTexture_releaseNativeSurface(JNIEnv *env, jclass type, jlong pointer) {
    mixed_release(env, type, pointer);
}
static jlong mixed_lock(JNIEnv *env, jclass type, jlong pointer, jobject canvas, jobject rect) {
    if (pointer >= 0) return real_lock(env, type, pointer, canvas, rect);
    return -(*env)->CallStaticLongMethod(env, raster_store, raster_lock, -pointer, canvas, rect);
}
static void mixed_unlock(JNIEnv *env, jclass type, jlong pointer, jobject canvas) {
    if (pointer < 0) (*env)->CallStaticVoidMethod(env, raster_store, raster_unlock, -pointer, canvas);
    else real_unlock(env, type, pointer, canvas);
}
static jboolean mixed_valid(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) return (*env)->CallStaticBooleanMethod(env, raster_store, raster_valid, -pointer);
    return real_valid(env, type, pointer);
}
static jboolean mixed_behind(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) return (*env)->CallStaticBooleanMethod(env, raster_store, raster_behind, -pointer);
    return real_behind(env, type, pointer);
}
static jint mixed_width(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) return (*env)->CallStaticIntMethod(env, raster_store, raster_width, -pointer);
    return real_width(env, type, pointer);
}
static jint mixed_height(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) return (*env)->CallStaticIntMethod(env, raster_store, raster_height, -pointer);
    return real_height(env, type, pointer);
}
static void mixed_allocate(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) (*env)->CallStaticVoidMethod(env, raster_store, raster_allocate, -pointer);
    else real_allocate(env, type, pointer);
}
static jlong mixed_frame(JNIEnv *env, jclass type, jlong pointer) {
    if (pointer < 0) return (*env)->CallStaticLongMethod(env, raster_store, raster_frame, pointer);
    return real_frame(env, type, pointer);
}
static jlong mixed_read_parcel(JNIEnv *env, jclass type, jlong pointer, jobject parcel) {
    /* Only pass an existing real upstream android::Surface* to nativeReadFromParcel.
     * Local HostProducer Wayland surfaces and negative raster IDs are not BufferQueue
     * Surfaces; pass 0 so upstream constructs the incoming Surface and Java releases
     * the previous owner via mixed_release(). */
    if (pointer < 0 || (pointer > 0 && hardware_id((void*)(intptr_t)pointer) > 0)) {
        pointer = 0;
    }
    return real_read_parcel(env, type, pointer, parcel);
}
static void mixed_write_parcel(JNIEnv *env, jclass type, jlong pointer, jobject parcel) {
    if (pointer < 0 || (pointer > 0 && hardware_id((void*)(intptr_t)pointer) > 0)) {
        (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/UnsupportedOperationException"),
                         "Cross-process Surface parcels unavailable");
        return;
    }
    real_write_parcel(env, type, pointer, parcel);
}
static jobject mixed_egl_window(JNIEnv *env, jclass type, jobject display, jobject config,
                                jobject surface, jintArray attributes, jint offset) {
    if (surface && (*env)->IsInstanceOf(env, surface, surface_type) &&
            (*env)->GetLongField(env, surface, surface_pointer) < 0) {
        (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/UnsupportedOperationException"),
                         "This raster Surface has no EGL native-window producer");
        return NULL;
    }
    return real_egl_window(env, type, display, config, surface, attributes, offset);
}
static int bind_raster(JNIEnv *env, jclass surface_class) {
    jclass store = (*env)->FindClass(env, "SdSurfaceStore");
    if (!store) return 0;
    raster_store = (*env)->NewGlobalRef(env, store);
    surface_type = (*env)->NewGlobalRef(env, surface_class);
    surface_pointer = (*env)->GetFieldID(env, surface_class, "mNativeObject", "J");
#define STORE(target, name, sig) do { \
    target = (*env)->GetStaticMethodID(env, store, name, sig); \
    if (!target) return 0; \
} while (0)
    STORE(raster_lock, "lock", "(JLandroid/graphics/Canvas;Landroid/graphics/Rect;)J");
    STORE(raster_unlock, "unlock", "(JLandroid/graphics/Canvas;)V");
    STORE(raster_release, "release", "(J)V");
    STORE(raster_valid, "valid", "(J)Z");
    STORE(raster_width, "width", "(J)I");
    STORE(raster_height, "height", "(J)I");
    STORE(raster_behind, "consumerBehind", "(J)Z");
    STORE(raster_allocate, "allocate", "(J)V");
    STORE(raster_frame, "nextFrame", "(J)J");
#undef STORE
    return raster_store && surface_type && surface_pointer;
}
static int installed;
JNIEXPORT void JNICALL Java_SdTexture_nativeInstall(JNIEnv*env,jclass type) {
    (void)type;
    if (installed) {
        /* If a headless service is later promoted to a UI host,
         * SdWindowHost.nativeHardwareInitialize() overwrites Surface natives
         * right before calling SdTexture.install() again. Re-apply our mixed
         * Surface table so BufferQueue + HostProducer + IPC parceling all stay live. */
        jclass surface_class = (*env)->FindClass(env, "android/view/Surface");
        if (surface_class && applied_surface_count > 0) {
            (*env)->RegisterNatives(env, surface_class, applied_surface, applied_surface_count);
        }
        return;
    }
    const char *backend = getenv("SAILDROID_HWUI");
    int raster = backend && !strcmp(backend, "0");
    const char*root=getenv("ANDROID_ROOT");char path[1024];
    void*linker=dlopen("libdl_bio.so.0",RTLD_NOW|RTLD_GLOBAL);
    android_open=linker?dlsym(linker,"bionic_dlopen"):NULL;
    android_symbol=linker?dlsym(linker,"bionic_dlsym"):NULL;
    if(!root||!android_open||!android_symbol)goto failed;
    snprintf(path,sizeof(path),"%s/android-libs/libsdtexture-android.so",root);
    void*helper=android_open(path,RTLD_NOW);if(!helper)goto failed;
    void(*set_host)(void*)=android_symbol(helper,"sd_texture_set_host_allocator");
    void*allocate=android_symbol(helper,"sd_texture_android_allocate");
    buffer_handle=android_symbol(helper,"sd_texture_buffer_handle");
    client_buffer=android_symbol(helper,"sd_texture_client_buffer");
    if(!set_host||!allocate||!buffer_handle||!client_buffer)goto failed;
    set_host(sd_texture_allocate);sd_texture_set_allocator(allocate);
    snprintf(path,sizeof(path),"%s/android-libs/libandroid_runtime.so",root);
    void*runtime=android_open(path,RTLD_NOW);if(!runtime)goto failed;
    int(*texture)(JNIEnv*)=android_symbol(runtime,"_ZN7android40register_android_graphics_SurfaceTextureEP7_JNIEnv");
    int(*layer)(JNIEnv*)=android_symbol(runtime,"_ZN7android34register_android_view_TextureLayerEP7_JNIEnv");
    int(*view)(JNIEnv*)=android_symbol(runtime,"_ZN7android33register_android_view_TextureViewEP7_JNIEnv");
    int(*surface)(JNIEnv*)=android_symbol(runtime,"_ZN7android29register_android_view_SurfaceEP7_JNIEnv");
    int(*egl)(JNIEnv*)=android_symbol(runtime,"_Z33register_android_opengl_jni_EGL14P7_JNIEnv");
    if(!texture||!view||!layer||!surface||!egl)goto failed;
    if(layer(env)<0||(*env)->ExceptionCheck(env)||texture(env)<0||(*env)->ExceptionCheck(env)||view(env)<0||(*env)->ExceptionCheck(env))goto failed;
    if(capture(env,surface,surface_methods,&surface_count)<0||(*env)->ExceptionCheck(env))goto failed;
    if(capture(env,egl,egl_methods,&egl_count)<0||(*env)->ExceptionCheck(env))goto failed;
    hardware_id=android_symbol(helper,"sd_texture_surface_window_id");
    snprintf(path,sizeof(path),"%s/lib/libsdwindow.so",root);
    void*window=dlopen(path,RTLD_NOW|RTLD_LOCAL);hardware_release=window?dlsym(window,"Java_SdWindowHost_nativeHardwareRelease"):NULL;
    if(!hardware_id||!hardware_release)goto failed;
    const char*names[]={"nativeCreateFromSurfaceTexture","nativeLockCanvas","nativeUnlockCanvasAndPost","nativeIsValid","nativeRelease","nativeGetWidth","nativeGetHeight","nativeIsConsumerRunningBehind","nativeAllocateBuffers","nativeGetNextFrameNumber","nativeReadFromParcel","nativeWriteToParcel",NULL};
    jclass surface_class=(*env)->FindClass(env,"android/view/Surface");int restored=0;
    if (!surface_class || (raster && !bind_raster(env, surface_class))) goto failed;
    applied_surface_count = 0;
    for(int i=0;i<surface_count;i++)for(int j=0;names[j];j++)if(!strcmp(surface_methods[i].name,names[j])) {
        JNINativeMethod method=surface_methods[i];
        if (!raster && !strcmp(method.name, "nativeGetNextFrameNumber")) break;
        if(!strcmp(method.name,"nativeRelease")){real_release=method.fnPtr;method.fnPtr=mixed_release;}
        if(!strcmp(method.name,"nativeReadFromParcel")){real_read_parcel=method.fnPtr;method.fnPtr=mixed_read_parcel;}
        if(!strcmp(method.name,"nativeWriteToParcel")){real_write_parcel=method.fnPtr;method.fnPtr=mixed_write_parcel;}
        if (raster) {
#define ROUTE(expected, callback, original) \
    if (!strcmp(method.name, expected)) { original = method.fnPtr; method.fnPtr = callback; }
            ROUTE("nativeLockCanvas", mixed_lock, real_lock)
            ROUTE("nativeUnlockCanvasAndPost", mixed_unlock, real_unlock)
            ROUTE("nativeIsValid", mixed_valid, real_valid)
            ROUTE("nativeGetWidth", mixed_width, real_width)
            ROUTE("nativeGetHeight", mixed_height, real_height)
            ROUTE("nativeIsConsumerRunningBehind", mixed_behind, real_behind)
            ROUTE("nativeAllocateBuffers", mixed_allocate, real_allocate)
            ROUTE("nativeGetNextFrameNumber", mixed_frame, real_frame)
#undef ROUTE
        }
        if((*env)->RegisterNatives(env,surface_class,&method,1)<0)goto failed;
        if (applied_surface_count < (int)(sizeof(applied_surface)/sizeof(applied_surface[0]))) {
            applied_surface[applied_surface_count++] = method;
        }
        restored++;
    }
    if(!real_release||!real_read_parcel||!real_write_parcel||restored!=(raster?12:11))goto failed;
    jclass egl_class=(*env)->FindClass(env,"android/opengl/EGL14");int windows=0;
    for(int i=0;i<egl_count;i++)if(!strcmp(egl_methods[i].name,"_eglCreateWindowSurface")||!strcmp(egl_methods[i].name,"_eglCreateWindowSurfaceTexture")) {
        JNINativeMethod method = egl_methods[i];
        if (raster && !strcmp(method.name, "_eglCreateWindowSurface")) {
            real_egl_window = method.fnPtr;
            method.fnPtr = mixed_egl_window;
        }
        if((*env)->RegisterNatives(env,egl_class,&method,1)<0)goto failed;
        windows++;
    }
    if(windows!=2)goto failed;
    installed=1;fprintf(stderr,"SDTEXTURE=installed|SurfaceTexture=upstream-api28|TextureView=upstream-api28|TextureLayer=upstream-api28|Surface=mixed-owner|EGL=real-bufferqueue|raster=%s|parcel=bufferqueue-ipc\n", raster?"true":"false");return;
failed:
    if(!(*env)->ExceptionCheck(env))(*env)->ThrowNew(env,(*env)->FindClass(env,"java/lang/IllegalStateException"),"SurfaceTexture native backend installation failed");
}

/* Called from the process-private EGL shim for real BufferQueue surfaces.
 * Bypass Wayland's wl_egl_window converter, use the same vendor EGL display
 * and actual native ANativeWindow. No compositor window/mapping is created. */
static _Thread_local int native_error;
int sd_texture_egl_take_error(void){int error=native_error;native_error=0;return error;}
void* sd_texture_egl_create_window(void*display,void*config,void*window,const int*attributes) {
    /* Use the exact Android EGL handle already selected by libhybris, including
     * its device-specific LIBEGL selection, rather than opening a second EGL. */
    void*library=dlopen("libEGL.so.1",RTLD_NOW|RTLD_LOCAL);
    struct Interface {void*(*symbol)(const char*);};
    struct Interface*interface=library?dlsym(library,"hybris_egl_interface"):NULL;
    if(!interface) {
        /* Non-libhybris host (e.g. Mesa Wayland EGL): leave native_error=0 so
         * runtime-egl-host.c falls back to its Mesa Pbuffer->DMA-BUF bridge. */
        native_error=0;
        return NULL;
    }
    void*(*create)(void*,void*,void*,const int*)=interface->symbol?interface->symbol("eglCreateWindowSurface"):NULL;
    int(*error)(void)=interface->symbol?interface->symbol("eglGetError"):NULL;
    if(!create||!window){native_error=0x300b;return NULL;}
    void*result=create(display,config,window,attributes);
    if(!result)native_error=error?error():0x300b;
    fprintf(stderr,"SDTEXTURE=producer_egl_surface|result=%p|window=%p|queue=android-bufferqueue|error=0x%x|lookup=hybris-current-egl\n",result,window,native_error);
    return result;
}
int sd_texture_native_image(void*buffer) {return buffer_handle&&sd_texture_owns_handle(buffer_handle(buffer));}

int sd_texture_buffer_dmabuf(void*buffer,int*fd_out,unsigned*w_out,unsigned*h_out,unsigned*stride_bytes_out,unsigned*fourcc_out) {
    if(!buffer||!buffer_handle)return 0;
    const void*h=buffer_handle(buffer);
    return h?sd_texture_dmabuf_info(h,fd_out,w_out,h_out,stride_bytes_out,fourcc_out):0;
}

void* sd_texture_native_client_buffer(void*hardware_buffer){
    void*native=client_buffer?client_buffer(hardware_buffer):NULL;
    if(!native||!sd_texture_owns_handle(buffer_handle(native)))return NULL;
    fprintf(stderr,"SDTEXTURE=native_client_buffer|ownership=component-gralloc\n");
    return native;
}
