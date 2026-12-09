#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <malloc.h>
#include <math.h>
#include <errno.h>
#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#include <netdb.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <jni.h>
#include <pthread.h>

/* NDK bitmap ABI entry points used by QQ's APNG decoder. Keep a temporary
 * native pixel buffer per locked Java Bitmap and copy it through the public
 * Bitmap Buffer API on unlock. This preserves the NDK contract without
 * dereferencing Android's private native Bitmap pointer. */
struct AndroidBitmapInfo { uint32_t width,height,stride,format,flags; };
struct bitmap_lock { jobject bitmap; void *pixels; size_t size; struct bitmap_lock *next; };
static pthread_mutex_t bitmap_lock_mutex=PTHREAD_MUTEX_INITIALIZER;
static struct bitmap_lock *bitmap_locks;
static jmethodID bm_width,bm_height,bm_stride,bm_config,bm_copy_to,bm_copy_from;
static jmethodID cfg_text;
static jclass bm_class;
static int bitmap_methods(JNIEnv *env,jobject bitmap){
    if(__atomic_load_n(&bm_copy_from, __ATOMIC_ACQUIRE))return 1;
    pthread_mutex_lock(&bitmap_lock_mutex);
    if(__atomic_load_n(&bm_copy_from, __ATOMIC_RELAXED)){pthread_mutex_unlock(&bitmap_lock_mutex);return 1;}
    jclass local=(*env)->GetObjectClass(env,bitmap);
    if(!local){pthread_mutex_unlock(&bitmap_lock_mutex);return 0;}
    bm_class=(*env)->NewGlobalRef(env,local);(*env)->DeleteLocalRef(env,local);
    bm_width=(*env)->GetMethodID(env,bm_class,"getWidth","()I");
    bm_height=(*env)->GetMethodID(env,bm_class,"getHeight","()I");
    bm_stride=(*env)->GetMethodID(env,bm_class,"getRowBytes","()I");
    bm_config=(*env)->GetMethodID(env,bm_class,"getConfig","()Landroid/graphics/Bitmap$Config;");
    bm_copy_to=(*env)->GetMethodID(env,bm_class,"copyPixelsToBuffer","(Ljava/nio/Buffer;)V");
    jmethodID cf=(*env)->GetMethodID(env,bm_class,"copyPixelsFromBuffer","(Ljava/nio/Buffer;)V");
    __atomic_store_n(&bm_copy_from, cf, __ATOMIC_RELEASE);
    int ok=bm_width&&bm_height&&bm_stride&&bm_config&&bm_copy_to&&cf;
    pthread_mutex_unlock(&bitmap_lock_mutex);
    return ok;
}
int AndroidBitmap_getInfo(JNIEnv *env,jobject bitmap,struct AndroidBitmapInfo *info){
    if(!env||!bitmap||!info||!bitmap_methods(env,bitmap))return -2;
    int width=(*env)->CallIntMethod(env,bitmap,bm_width),height=(*env)->CallIntMethod(env,bitmap,bm_height),stride=(*env)->CallIntMethod(env,bitmap,bm_stride);
    jobject config=(*env)->CallObjectMethod(env,bitmap,bm_config);uint32_t format=1;
    if(config){
        jclass c=(*env)->GetObjectClass(env,config);
        jmethodID to_str=__atomic_load_n(&cfg_text, __ATOMIC_ACQUIRE);
        if(!to_str){
            pthread_mutex_lock(&bitmap_lock_mutex);
            to_str=cfg_text;
            if(!to_str){
                to_str=(*env)->GetMethodID(env,c,"toString","()Ljava/lang/String;");
                __atomic_store_n(&cfg_text, to_str, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&bitmap_lock_mutex);
        }
        jstring text=to_str?(jstring)(*env)->CallObjectMethod(env,config,to_str):NULL;
        const char *name=text?(*env)->GetStringUTFChars(env,text,NULL):NULL;
        if(name){
            if(strstr(name,"RGB_565"))format=4;
            else if(strstr(name,"ALPHA_8"))format=8;
            else if(strstr(name,"RGBA_4444")||strstr(name,"ARGB_4444"))format=7;
            else if(strstr(name,"RGBA_F16"))format=9;
        }
        if(name&&text)(*env)->ReleaseStringUTFChars(env,text,name);
        if(text)(*env)->DeleteLocalRef(env,text);
        (*env)->DeleteLocalRef(env,c);
        (*env)->DeleteLocalRef(env,config);
    }
    if((*env)->ExceptionCheck(env)){(*env)->ExceptionClear(env);return -2;}
    info->width=width;info->height=height;info->stride=stride;info->format=format;info->flags=0;return 0;
}
int AndroidBitmap_lockPixels(JNIEnv *env,jobject bitmap,void **address){
    struct AndroidBitmapInfo info;if(!address||AndroidBitmap_getInfo(env,bitmap,&info)!=0)return -2;
    pthread_mutex_lock(&bitmap_lock_mutex);for(struct bitmap_lock *at=bitmap_locks;at;at=at->next)if((*env)->IsSameObject(env,at->bitmap,bitmap)){*address=at->pixels;pthread_mutex_unlock(&bitmap_lock_mutex);return 0;}
    size_t size=(size_t)info.stride*info.height;void *pixels=malloc(size);if(!pixels){pthread_mutex_unlock(&bitmap_lock_mutex);return -1;}
    jobject buffer=(*env)->NewDirectByteBuffer(env,pixels,size);if(!buffer){free(pixels);pthread_mutex_unlock(&bitmap_lock_mutex);return -2;}
    (*env)->CallVoidMethod(env,bitmap,bm_copy_to,buffer);(*env)->DeleteLocalRef(env,buffer);if((*env)->ExceptionCheck(env)){(*env)->ExceptionClear(env);free(pixels);pthread_mutex_unlock(&bitmap_lock_mutex);return -2;}
    struct bitmap_lock *saved=calloc(1,sizeof(*saved));if(!saved){free(pixels);pthread_mutex_unlock(&bitmap_lock_mutex);return -1;}saved->bitmap=(*env)->NewGlobalRef(env,bitmap);saved->pixels=pixels;saved->size=size;saved->next=bitmap_locks;bitmap_locks=saved;*address=pixels;pthread_mutex_unlock(&bitmap_lock_mutex);return 0;
}
int AndroidBitmap_unlockPixels(JNIEnv *env,jobject bitmap){
    pthread_mutex_lock(&bitmap_lock_mutex);struct bitmap_lock **slot=&bitmap_locks;while(*slot&&!(*env)->IsSameObject(env,(*slot)->bitmap,bitmap))slot=&(*slot)->next;if(!*slot){pthread_mutex_unlock(&bitmap_lock_mutex);return -2;}struct bitmap_lock *saved=*slot;*slot=saved->next;pthread_mutex_unlock(&bitmap_lock_mutex);
    jobject buffer=(*env)->NewDirectByteBuffer(env,saved->pixels,saved->size);if(buffer){(*env)->CallVoidMethod(env,bitmap,bm_copy_from,buffer);(*env)->DeleteLocalRef(env,buffer);}int result=(*env)->ExceptionCheck(env)?-2:0;if(result)(*env)->ExceptionClear(env);(*env)->DeleteGlobalRef(env,saved->bitmap);free(saved->pixels);free(saved);return result;
}

/* Android 10 libc ABI extensions for a glibc-owned process. This library does
 * not replace either allocator or claim Android heap-inspection support. */
extern char *program_invocation_name;

/* Bionic LP64 mallinfo has ten size_t fields. glibc's legacy mallinfo uses
 * ten int fields, while mallinfo2 has the matching wide return ABI. Include
 * mmap-backed allocations in Android's total and allocated heap getters. */
struct mallinfo2 bionic_mallinfo(void) {
    _Static_assert(sizeof(size_t)==8, "Bionic LP64 mallinfo required");
    _Static_assert(sizeof(struct mallinfo2)==10*sizeof(size_t), "mallinfo2 ABI differs");
    _Static_assert(offsetof(struct mallinfo2,usmblks)==5*sizeof(size_t), "mallinfo total offset differs");
    _Static_assert(offsetof(struct mallinfo2,uordblks)==7*sizeof(size_t), "mallinfo allocated offset differs");
    _Static_assert(offsetof(struct mallinfo2,fordblks)==8*sizeof(size_t), "mallinfo free offset differs");
    struct mallinfo2 info=mallinfo2();
    info.usmblks=info.arena+info.hblkhd;
    info.uordblks+=info.hblkhd;
    return info;
}

const char *bionic_getprogname(void) {
    // ART changes argv[0] to Android's process name. glibc's cached short-name
    // pointer can then point beyond the new string, especially for private ART
    // paths; derive the basename from the current argv storage instead.
    const char *name=program_invocation_name;
    if(!name)return "";
    const char *slash=strrchr(name,'/');
    return slash?slash+1:name;
}

/* android_dlwarning drains Bionic's deferred linker-deprecation warning queue.
 * This compatibility linker has no such queue: it reports load errors through
 * dlerror and emits its own diagnostics immediately. An empty warning stream
 * must not consume dlerror, hide a failed load, or invent an Activity warning. */
void bionic_android_dlwarning(void *cookie,void (*callback)(void *,const char *)) {
    (void)cookie;(void)callback;
}

/* Host network snapshot published by SdConnectivity. Index 0 holds the active
 * default netId (or 0 when no default network is active); all positive entries
 * are live Android netIds in [100, 65535] that resolve through the single host
 * routing domain. Explicit fwmarks and unknown netIds fail with ENONET. */
struct sd_network_snapshot {
    int default_id;
    unsigned count;
    int ids[256];
};
static struct sd_network_snapshot g_network_slots[4];
static _Atomic unsigned g_network_active = 0;
static pthread_mutex_t g_network_write_mutex = PTHREAD_MUTEX_INITIALIZER;

void sd_network_publish_ids(const int *ids, size_t count) {
    pthread_mutex_lock(&g_network_write_mutex);
    unsigned cur = atomic_load_explicit(&g_network_active, memory_order_relaxed);
    unsigned next = (cur + 1u) & 3u;
    struct sd_network_snapshot *slot = &g_network_slots[next];
    slot->default_id = (ids && count > 0 && ids[0] > 0) ? ids[0] : 0;
    unsigned n = 0;
    if (ids) {
        for (size_t i = 0; i < count && n < 256; ++i) {
            if (ids[i] > 0) slot->ids[n++] = ids[i];
        }
    }
    slot->count = n;
    atomic_store_explicit(&g_network_active, next, memory_order_release);
    pthread_mutex_unlock(&g_network_write_mutex);
}

int sd_network_id_known(unsigned netid) {
    if (netid == 0) return 1;
    if (netid > 65535u) return 0;
    const struct sd_network_snapshot *slot =
        &g_network_slots[atomic_load_explicit(&g_network_active, memory_order_acquire)];
    unsigned n = slot->count;
    for (unsigned i = 0; i < n && i < 256; ++i) {
        if ((unsigned)slot->ids[i] == netid) return 1;
    }
    return 0;
}

int sd_network_default_id(void) {
    const struct sd_network_snapshot *slot =
        &g_network_slots[atomic_load_explicit(&g_network_active, memory_order_acquire)];
    return slot->default_id;
}

int bionic_setNetworkForSocket(unsigned netid, int socket_fd) {
    int sock_type = 0;
    socklen_t opt_len = sizeof(sock_type);
    if (getsockopt(socket_fd, SOL_SOCKET, SO_TYPE, &sock_type, &opt_len) < 0) {
        return -errno;
    }
    if (netid == 0) return 0;
    int def = sd_network_default_id();
    if (def > 0 && netid == (unsigned)def) return 0;
    return -ENONET;
}

int bionic_android_setsocknetwork(uint64_t network_handle, int fd) {
    unsigned netid = 0;
    if (network_handle != 0) {
        if ((network_handle & 0xffffffffULL) != 0xcafed00dULL) {
            errno = EINVAL;
            return -1;
        }
        uint64_t upper = network_handle >> 32;
        if (upper == 0 || upper > 65535ULL) {
            errno = EINVAL;
            return -1;
        }
        netid = (unsigned)upper;
    }
    int rc = bionic_setNetworkForSocket(netid, fd);
    if (rc < 0) {
        errno = -rc;
        return -1;
    }
    return 0;
}

struct bionic_addrinfo;
int bionic_android_getaddrinfofornet(const char *host,const char *service,
        const struct bionic_addrinfo *hints,unsigned netid,unsigned mark,
        struct bionic_addrinfo **result) {
    if(!result){errno=EINVAL;return EAI_SYSTEM;}
    *result=NULL;
    if(mark||!sd_network_id_known(netid)){errno=ENONET;return EAI_SYSTEM;}
    typedef int (*resolve_fn)(const char *,const char *,const struct bionic_addrinfo *,
            struct bionic_addrinfo **);
    static resolve_fn cached_resolve;
    resolve_fn resolve=__atomic_load_n(&cached_resolve,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!resolve,0)){
        resolve=(resolve_fn)dlsym(RTLD_DEFAULT,"bionic_getaddrinfo");
        if(resolve)__atomic_store_n(&cached_resolve,resolve,__ATOMIC_RELEASE);
    }
    if(!resolve){errno=ENOSYS;return EAI_SYSTEM;}
    return resolve(host,service,hints,result);
}

/* libhybris's linker exports DATA named bionic___system_properties_init.
 * Its own relocation must never bind that variable to this function. Our
 * translator resolves Android's function through this private override name. */
int saildroid_bionic___system_properties_init(void) {
    typedef unsigned (*serial_fn)(void);
    static serial_fn cached_serial;
    serial_fn serial=__atomic_load_n(&cached_serial,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!serial,0)){
        serial=(serial_fn)dlsym(RTLD_DEFAULT,"bionic___system_property_area_serial");
        if(serial)__atomic_store_n(&cached_serial,serial,__ATOMIC_RELEASE);
    }
    if (!serial) { errno=ENOSYS;return -1; }
    (void)serial(); /* Initializes the actual process-private property table. */
    return 0;
}
void bionic___system_property_read_callback(const void *property,
        void (*callback)(void *,const char *,const char *,uint32_t),void *cookie) {
    typedef int (*read_fn)(const void *,char *,char *);
    typedef unsigned (*serial_fn)(const void *);
    static read_fn cached_read;
    static serial_fn cached_serial;
    read_fn read_property=__atomic_load_n(&cached_read,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!read_property,0)){
        read_property=(read_fn)dlsym(RTLD_DEFAULT,"bionic___system_property_read");
        if(read_property)__atomic_store_n(&cached_read,read_property,__ATOMIC_RELEASE);
    }
    serial_fn serial=__atomic_load_n(&cached_serial,__ATOMIC_ACQUIRE);
    if(__builtin_expect(!serial,0)){
        serial=(serial_fn)dlsym(RTLD_DEFAULT,"bionic___system_property_serial");
        if(serial)__atomic_store_n(&cached_serial,serial,__ATOMIC_RELEASE);
    }
    if (!property||!callback||!read_property||!serial) { errno=EINVAL;return; }
    char name[256]={0},value[92]={0};
    read_property(property,name,value);callback(cookie,name,value,serial(property));
}

/* glibc exposes no supported allocation-address walk or allocator freeze API.
 * malloc_iterate's documented failure path is used instead of inventing a list
 * of live allocations. The Java Debug facade must expose this as unavailable. */
static void unavailable_heap_walk(void) {
    static atomic_flag reported=ATOMIC_FLAG_INIT;
    if(!atomic_flag_test_and_set(&reported))
        fputs("SDCAPABILITY=unavailable|name=allocator-address-walk|host=glibc\n",stderr);
    errno=ENOTSUP;
}
int bionic_malloc_iterate(uintptr_t base,size_t size,
        void (*callback)(uintptr_t,size_t,void *),void *argument) {
    (void)base;(void)size;(void)callback;(void)argument;
    unavailable_heap_walk();return -1;
}
void bionic_malloc_disable(void) { unavailable_heap_walk(); }
void bionic_malloc_enable(void) { unavailable_heap_walk(); }
size_t bionic_malloc_backtrace(void *pointer,uintptr_t *frames,size_t count) {
    (void)pointer;(void)frames;(void)count;
    // Bionic also returns zero when allocation backtrace recording is disabled.
    return 0;
}

int bionic_android_mallopt(int operation,void *argument,size_t length) {
    // Android's extended allocator controls are optional and return false when
    // the requested control is not supported by the active allocator.
    (void)operation;(void)argument;(void)length;errno=ENOTSUP;return 0;
}
ssize_t bionic___pwrite64_chk(int fd,const void *buffer,size_t count,
        off64_t offset,size_t buffer_size) {
    if(count>(size_t)SSIZE_MAX||count>buffer_size){fputs("pwrite64: invalid count or buffer size exceeded\n",stderr);abort();}
    return pwrite64(fd,buffer,count,offset);
}

/* AArch64 uses 64-bit off_t for both API 28 fortified entry points. */
ssize_t bionic___pwrite_chk(int fd,const void *buffer,size_t count,
        off_t offset,size_t buffer_size) {
    _Static_assert(sizeof(off_t)==sizeof(off64_t), "AArch64 off_t required");
    return bionic___pwrite64_chk(fd,buffer,count,(off64_t)offset,buffer_size);
}

/* Correct ABI width/return types where libc_bio.so.0 diverges from Bionic:
 * - bionic___isfinite in libc_bio.so.0 took float instead of double;
 * - bionic___get_h_errno returned int instead of int*. */
int bionic___isfinite(double x) { return isfinite(x); }
int bionic___isfinitef(float x) { return isfinite(x); }
int bionic___isfinitel(long double x) { return isfinite(x); }
int bionic___isnan(double x) { return isnan(x); }
int bionic___isnanf(float x) { return isnan(x); }
int bionic___isnanl(long double x) { return isnan(x); }
int bionic___isinf(double x) { return isinf(x); }
int bionic___isinff(float x) { return isinf(x); }
int bionic___isinfl(long double x) { return isinf(x); }
int *bionic___get_h_errno(void) { return __h_errno_location(); }
char *bionic___gnu_strerror_r(int errnum, char *buf, size_t buflen) {
    return strerror_r(errnum, buf, buflen);
}

/* Transparent ashmem -> memfd_create fallback for modern Linux/Sailfish hosts
 * where /dev/ashmem is mode 0600 root:root (e.g. Redmi Note 12 Turbo Linux 5.10
 * GKI) or absent entirely (Linux 5.15+/6.x). When /dev/ashmem is accessible
 * (e.g. libhybris Sailfish), real kernel ashmem is used untouched with zero
 * overhead. When /dev/ashmem open fails, memfd_create("sd_ashmem") backs the
 * fd; libcutils's S_ISCHR/st_rdev validation and ASHMEM_* ioctls are satisfied
 * transparently across dup(), fork(), and cross-process Binder SCM_RIGHTS. */
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_FUTURE_WRITE
#define F_SEAL_FUTURE_WRITE 0x0010
#endif
#define SD_ASHMEM_SET_NAME        0x41007701U
#define SD_ASHMEM_GET_NAME        0x81007702U
#define SD_ASHMEM_SET_SIZE        0x40087703U
#define SD_ASHMEM_GET_SIZE        0x00007704U
#define SD_ASHMEM_SET_PROT_MASK   0x40087705U
#define SD_ASHMEM_GET_PROT_MASK   0x00007706U
#define SD_ASHMEM_PIN             0x40087707U
#define SD_ASHMEM_UNPIN           0x40087708U
#define SD_ASHMEM_GET_PIN_STATUS  0x00007709U
#define SD_ASHMEM_PURGE_ALL       0x0000770aU

static int sd_is_ashmem_memfd(int fd) {
    if (fd < 0) return 0;
    char proc_path[64];
    char link_target[64];
    snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(proc_path, link_target, sizeof(link_target) - 1);
    if (n < 16) return 0;
    return memcmp(link_target, "/memfd:sd_ashmem", 16) == 0;
}

int sd_ashmem_open_fallback(int flags) {
    static _Atomic int logged = 0;
    unsigned int mfd_flags = MFD_ALLOW_SEALING | ((flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    int fd = (int)syscall(SYS_memfd_create, "sd_ashmem", mfd_flags);
    if (fd < 0 && errno == EINVAL) {
        fd = (int)syscall(SYS_memfd_create, "sd_ashmem", (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    }
    if (fd >= 0 && __atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
        fprintf(stderr, "SDASHMEM=memfd_fallback|reason=dev_ashmem_unavailable|memfd=true\n");
    }
    return fd;
}

static void sd_ashmem_fixup_stat(int fd, struct stat *buf) {
    if (buf && S_ISREG(buf->st_mode) && buf->st_nlink == 0 && sd_is_ashmem_memfd(fd)) {
        buf->st_mode = (buf->st_mode & ~(mode_t)S_IFMT) | S_IFCHR;
        buf->st_rdev = makedev(10, 250);
        buf->st_size = 0;
    }
}

int bionic_fstat(int fd, struct stat *buf) {
    int rc = fstat(fd, buf);
    if (rc == 0) sd_ashmem_fixup_stat(fd, buf);
    return rc;
}

int bionic_fstat64(int fd, struct stat *buf) {
    int rc = fstat(fd, buf);
    if (rc == 0) sd_ashmem_fixup_stat(fd, buf);
    return rc;
}

/* Bionic declares ioctl(int, int, ...); zero-extend 32-bit request codes so
 * negative signed ints (e.g. 0xc0306201) are not sign-extended to 64 bits. */
int bionic_ioctl(int fd, int request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    unsigned int req = (unsigned int)request;
    if (((req >> 8) & 0xffU) == 0x77U && sd_is_ashmem_memfd(fd)) {
        switch (req) {
        case SD_ASHMEM_SET_NAME:
            return 0;
        case SD_ASHMEM_GET_NAME:
            if (!arg) { errno = EFAULT; return -1; }
            snprintf((char *)arg, 256, "sd_ashmem");
            return 0;
        case SD_ASHMEM_SET_SIZE: {
            size_t sz = (size_t)(uintptr_t)arg;
            if (sz > (size_t)INT_MAX) { errno = EINVAL; return -1; }
            return ftruncate(fd, (off_t)sz);
        }
        case SD_ASHMEM_GET_SIZE: {
            struct stat st;
            if (fstat(fd, &st) != 0) return -1;
            return (int)st.st_size;
        }
        case SD_ASHMEM_SET_PROT_MASK: {
            unsigned long prot = (unsigned long)(uintptr_t)arg;
            if ((prot & ~(unsigned long)(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0) {
                errno = EINVAL;
                return -1;
            }
            if (!(prot & PROT_WRITE)) {
                int saved = errno;
                (void)fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE);
                errno = saved;
            }
            return 0;
        }
        case SD_ASHMEM_GET_PROT_MASK:
            return PROT_READ | PROT_WRITE | PROT_EXEC;
        case SD_ASHMEM_PIN:
            return 0; /* ASHMEM_NOT_PURGED */
        case SD_ASHMEM_UNPIN:
            return 0; /* ASHMEM_IS_UNPINNED */
        case SD_ASHMEM_GET_PIN_STATUS:
            return 1; /* ASHMEM_IS_PINNED */
        case SD_ASHMEM_PURGE_ALL:
            return 0;
        default:
            break;
        }
    }
    return ioctl(fd, (unsigned long)req, arg);
}

static const char *sd_resolve_exec_path(const char *pathname, char *buf, size_t cap) {
    if (!pathname) return NULL;
    const char *base = NULL;
    if (strncmp(pathname, "/system/bin/", 12) == 0) base = pathname + 12;
    else if (strncmp(pathname, "/system/xbin/", 13) == 0) base = pathname + 13;
    if (base && *base && strchr(base, '/') == NULL) {
        const char *root = getenv("ANDROID_ROOT");
        if (root && *root == '/') {
            int n = snprintf(buf, cap, "%s/bin/%s", root, base);
            if (n > 0 && (size_t)n < cap && access(buf, X_OK) == 0) return buf;
        }
        if (strcmp(base, "sh") == 0 && access("/bin/sh", X_OK) == 0) return "/bin/sh";
    }
    return pathname;
}

static int sd_str_ends_with(const char *str, const char *suffix) {
    if (!str || !suffix) return 0;
    size_t slen = strlen(str), xlen = strlen(suffix);
    return slen >= xlen && memcmp(str + slen - xlen, suffix, xlen) == 0;
}

static int sd_seg_ends_with(const char *seg, size_t len, const char *suffix) {
    size_t xlen = strlen(suffix);
    return len >= xlen && memcmp(seg + len - xlen, suffix, xlen) == 0;
}

static int sd_is_internal_art_binary(const char *target) {
    if (!target) return 0;
    return sd_str_ends_with(target, "/libexec/saildroid-host") ||
           sd_str_ends_with(target, "/libexec/saildroid-binder-broker") ||
           sd_str_ends_with(target, "/libexec/saildroid-app") ||
           sd_str_ends_with(target, "/libexec/dalvikvm") ||
           sd_str_ends_with(target, "/libexec/dalvikvm64") ||
           sd_str_ends_with(target, "/libexec/dalvikvm-real");
}

static int sd_should_strip_ld_segment(const char *seg, size_t len,
                                      const char *android_root, size_t root_len) {
    if (len == 0) return 0;
    if (len == 13 && memcmp(seg, "/home/art/lib", 13) == 0) return 1;
    if (len == 21 && memcmp(seg, "/home/art/current/lib", 21) == 0) return 1;
    if (len == 30 && memcmp(seg, "/home/art/current/android-libs", 30) == 0) return 1;
    if (root_len > 1 && len > root_len &&
        memcmp(seg, android_root, root_len) == 0 && seg[root_len] == '/') {
        const char *sub = seg + root_len;
        size_t sub_len = len - root_len;
        if ((sub_len == 4 && memcmp(sub, "/lib", 4) == 0) ||
            (sub_len == 13 && memcmp(sub, "/android-libs", 13) == 0)) {
            return 1;
        }
    }
    if (len > 15 && memcmp(seg, "/opt/saildroid/", 15) == 0) {
        if ((sd_seg_ends_with(seg, len, "/lib") ||
             sd_seg_ends_with(seg, len, "/android-libs")) &&
            !sd_seg_ends_with(seg, len, "/rs/lib") &&
            !sd_seg_ends_with(seg, len, "/compiler/lib")) {
            return 1;
        }
    }
    return 0;
}

static const char *sd_find_env_value(char *const *envp, const char *key, size_t key_len) {
    if (!envp) return NULL;
    for (size_t i = 0; envp[i]; i++) {
        if (strncmp(envp[i], key, key_len) == 0 && envp[i][key_len] == '=') {
            return envp[i] + key_len + 1;
        }
    }
    return NULL;
}

/* Async-signal-safe and vfork-safe execve helper: uses stack buffers and direct
 * SYS_execve syscall so multi-threaded ART/OpenJDK forkAndExec never touches
 * heap locks while preventing LD_PRELOAD / SailDroid LD_LIBRARY_PATH from
 * poisoning host binaries such as /usr/sbin/ip or /bin/sh. */
static int sd_execve_sanitized(const char *pathname, char *const argv[], char *const envp[]) {
    if (!pathname) { errno = EFAULT; return -1; }
    char rewritten[PATH_MAX];
    char *const *source_env = envp ? envp : environ;
    const char *android_root = sd_find_env_value(source_env, "ANDROID_ROOT", 12);
    if (!android_root) android_root = getenv("ANDROID_ROOT");
    size_t root_len = (android_root && android_root[0] == '/') ? strlen(android_root) : 0;
    while (root_len > 1 && android_root[root_len - 1] == '/') root_len--;

    const char *target = sd_resolve_exec_path(pathname, rewritten, sizeof(rewritten));
    if (sd_is_internal_art_binary(target)) {
        return (int)syscall(SYS_execve, target, argv, source_env);
    }

    char *clean_env[512];
    char ld_buf[4096];
    size_t out = 0;
    if (source_env) {
        for (size_t i = 0; source_env[i] && out + 1 < 512; i++) {
            char *entry = source_env[i];
            if (strncmp(entry, "LD_PRELOAD=", 11) == 0) continue;
            if (strncmp(entry, "LD_LIBRARY_PATH=", 16) == 0) {
                const char *val = entry + 16;
                memcpy(ld_buf, "LD_LIBRARY_PATH=", 16);
                size_t pos = 16;
                int kept = 0;
                const char *p = val;
                while (*p) {
                    const char *colon = strchr(p, ':');
                    size_t seg_len = colon ? (size_t)(colon - p) : strlen(p);
                    if (seg_len > 0 &&
                        !sd_should_strip_ld_segment(p, seg_len, android_root, root_len) &&
                        pos + (kept ? 1 : 0) + seg_len + 1 < sizeof(ld_buf)) {
                        if (kept) ld_buf[pos++] = ':';
                        memcpy(ld_buf + pos, p, seg_len);
                        pos += seg_len;
                        kept = 1;
                    }
                    if (!colon) break;
                    p = colon + 1;
                }
                if (kept) {
                    ld_buf[pos] = '\0';
                    clean_env[out++] = ld_buf;
                }
                continue;
            }
            clean_env[out++] = entry;
        }
    }
    clean_env[out] = NULL;
    return (int)syscall(SYS_execve, target, argv, clean_env);
}

static int sd_execvp_sanitized(const char *file, char *const argv[]) {
    if (!file) { errno = EFAULT; return -1; }
    if (strchr(file, '/') != NULL) return sd_execve_sanitized(file, argv, environ);
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) path_env = "/usr/bin:/bin";
    const char *p = path_env;
    int got_eacces = 0;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
        char candidate[PATH_MAX];
        int n = (dir_len == 0)
                    ? snprintf(candidate, sizeof(candidate), "./%s", file)
                    : snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)dir_len, p, file);
        if (n > 0 && (size_t)n < sizeof(candidate)) {
            sd_execve_sanitized(candidate, argv, environ);
            if (errno == EACCES) got_eacces = 1;
            else if (errno != ENOENT && errno != ENOTDIR) return -1;
        }
        if (!colon) break;
        p = colon + 1;
    }
    errno = got_eacces ? EACCES : ENOENT;
    return -1;
}

int execve(const char *pathname, char *const argv[], char *const envp[]) {
    return sd_execve_sanitized(pathname, argv, envp);
}

int execv(const char *pathname, char *const argv[]) {
    return sd_execve_sanitized(pathname, argv, environ);
}

int execvp(const char *file, char *const argv[]) {
    return sd_execvp_sanitized(file, argv);
}

int bionic_execve(const char *pathname, char *const argv[], char *const envp[]) {
    return sd_execve_sanitized(pathname, argv, envp);
}

int bionic_execv(const char *pathname, char *const argv[]) {
    return sd_execve_sanitized(pathname, argv, environ);
}

int bionic_execvp(const char *file, char *const argv[]) {
    return sd_execvp_sanitized(file, argv);
}

/* Android NDK libc++_shared.so (WeChat :appbrand, XWeb, Skia, V8) implements
 * C++11 thread_local destructors via __cxa_thread_atexit_impl(dtor, obj, dso).
 * glibc's __cxa_thread_atexit_impl probes its own link_map for dso_handle,
 * which fails or corrupts state for Bionic-loaded DSOs. Provide a self-contained
 * pthread_key LIFO destructor chain that works cleanly for all Bionic libraries. */
struct sd_tls_dtor_node {
    void (*dtor)(void *);
    void *obj;
    void *dso_handle;
    int cancelled;
    struct sd_tls_dtor_node *next;
    struct sd_tls_dtor_node *g_prev;
    struct sd_tls_dtor_node *g_next;
};

static pthread_key_t g_sd_tls_dtor_key;
static pthread_once_t g_sd_tls_dtor_once = PTHREAD_ONCE_INIT;
static volatile int g_sd_tls_dtor_key_ready = 0;
static pthread_mutex_t g_sd_tls_dtor_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sd_tls_dtor_node *g_sd_tls_dtor_all = NULL;

static void sd_tls_dtor_unlink_global_locked(struct sd_tls_dtor_node *node) {
    if (node->g_prev) node->g_prev->g_next = node->g_next;
    else if (g_sd_tls_dtor_all == node) g_sd_tls_dtor_all = node->g_next;
    if (node->g_next) node->g_next->g_prev = node->g_prev;
    node->g_prev = node->g_next = NULL;
}

void sd_tls_dtor_unregister_range(void *base, size_t size) {
    if (!base || !size) return;
    uintptr_t lo = (uintptr_t)base;
    uintptr_t hi = lo + size;
    pthread_mutex_lock(&g_sd_tls_dtor_lock);
    for (struct sd_tls_dtor_node *n = g_sd_tls_dtor_all; n; n = n->g_next) {
        uintptr_t fn_addr = (uintptr_t)n->dtor;
        uintptr_t dso_addr = (uintptr_t)n->dso_handle;
        if ((fn_addr >= lo && fn_addr < hi) || (dso_addr >= lo && dso_addr < hi)) {
            n->cancelled = 1;
            n->dtor = NULL;
        }
    }
    pthread_mutex_unlock(&g_sd_tls_dtor_lock);
}

static void sd_tls_dtor_run(void *head_ptr) {
    struct sd_tls_dtor_node *node = (struct sd_tls_dtor_node *)head_ptr;
    while (node) {
        struct sd_tls_dtor_node *next = node->next;
        void (*fn)(void *) = NULL;
        void *obj = NULL;
        pthread_mutex_lock(&g_sd_tls_dtor_lock);
        sd_tls_dtor_unlink_global_locked(node);
        if (!node->cancelled) {
            fn = node->dtor;
            obj = node->obj;
        }
        pthread_mutex_unlock(&g_sd_tls_dtor_lock);
        free(node);
        if (fn) fn(obj);
        /* A destructor may register another thread_local destructor. */
        struct sd_tls_dtor_node *added =
            (struct sd_tls_dtor_node *)pthread_getspecific(g_sd_tls_dtor_key);
        if (added) {
            pthread_setspecific(g_sd_tls_dtor_key, NULL);
            struct sd_tls_dtor_node *tail = added;
            while (tail->next) tail = tail->next;
            tail->next = next;
            next = added;
        }
        node = next;
    }
}

static void sd_tls_dtor_init(void) {
    if (pthread_key_create(&g_sd_tls_dtor_key, sd_tls_dtor_run) == 0) {
        g_sd_tls_dtor_key_ready = 1;
    }
}

__attribute__((noreturn)) void bionic_pthread_exit(void *retval) {
    if (g_sd_tls_dtor_key_ready) {
        void *head = pthread_getspecific(g_sd_tls_dtor_key);
        if (head) {
            pthread_setspecific(g_sd_tls_dtor_key, NULL);
            sd_tls_dtor_run(head);
        }
    }
    pthread_exit(retval);
}

int bionic___cxa_thread_atexit_impl(void (*dtor)(void *), void *obj, void *dso_handle) {
    if (!dtor) return 0;
    pthread_once(&g_sd_tls_dtor_once, sd_tls_dtor_init);
    struct sd_tls_dtor_node *node = (struct sd_tls_dtor_node *)calloc(1, sizeof(*node));
    if (!node) return -1;
    node->dtor = dtor;
    node->obj = obj;
    node->dso_handle = dso_handle;
    node->next = (struct sd_tls_dtor_node *)pthread_getspecific(g_sd_tls_dtor_key);
    pthread_mutex_lock(&g_sd_tls_dtor_lock);
    node->g_next = g_sd_tls_dtor_all;
    if (g_sd_tls_dtor_all) g_sd_tls_dtor_all->g_prev = node;
    g_sd_tls_dtor_all = node;
    pthread_mutex_unlock(&g_sd_tls_dtor_lock);
    if (pthread_setspecific(g_sd_tls_dtor_key, node) != 0) {
        pthread_mutex_lock(&g_sd_tls_dtor_lock);
        sd_tls_dtor_unlink_global_locked(node);
        pthread_mutex_unlock(&g_sd_tls_dtor_lock);
        free(node);
        return -1;
    }
    return 0;
}

/* Native anti-tamper libraries (e.g. Alibaba SecurityGuard in Alipay/Taobao)
 * locate the library owning fopen()/open() via /proc/self/maps and manually
 * resolve libc symbols such as getauxval(AT_BASE) from that library's ELF
 * dynamic symbol table. Since libsdcompat.so owns bionic_fopen/bionic_open,
 * exporting getauxval here avoids an STN_UNDEF (st_value == 0) lookup jumping
 * to the ELF header (SIGILL).
 *
 * For AT_BASE, AT_PHDR, and AT_PHNUM: glibc's ld-linux-aarch64.so.1 relocates
 * PT_DYNAMIC d_ptr entries in-place (d_ptr = base + vaddr) on both ld.so and
 * every DSO in _r_debug.r_map, unlike Android's bionic linker64 where d_ptr
 * stays a relative offset. Android ELF parsers inspecting AT_BASE (e.g.
 * Alibaba SecurityGuard) or AT_PHDR -> DT_DEBUG -> _r_debug.r_map (e.g.
 * Alipay libmyjsi) compute (base + d_ptr) = (2*base + vaddr) and SIGSEGV
 * immediately. Returning 0 (with errno = ENOENT, standard for absent auxv
 * entries) lets those parsers skip the glibc linker walk and fall back to
 * standard dlopen()/dlsym() through bionic_translation cleanly. */
extern unsigned long __getauxval(unsigned long type);
unsigned long getauxval(unsigned long type) {
    if (type == AT_BASE || type == AT_PHDR || type == AT_PHNUM) {
        errno = ENOENT;
        return 0;
    }
    return __getauxval(type);
}
