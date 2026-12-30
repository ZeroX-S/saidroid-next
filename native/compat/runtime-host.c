#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <limits.h>
#include <stdarg.h>
#include <spawn.h>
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
#include "runtime-proc-view.h"
#include "runtime-child-policy.h"
#include "runtime-loader-env.h"
#include "runtime-virtual-files.h"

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

/* Android Bionic's gethostbyname/gethostbyname2/gethostbyaddr use per-thread
 * TLS storage (res_static), whereas glibc uses a single process-wide static
 * buffer that races and corrupts h_addr_list pointers when apps like WeChat
 * spawn concurrent DNSThread workers. Back them with per-thread buffers and
 * glibc's reentrant gethostby*_r entry points. */
struct sd_tls_hostent {
    struct hostent ent;
    size_t cap;
    char *buf;
};
static pthread_key_t g_hostent_tls_key;
static pthread_once_t g_hostent_tls_once = PTHREAD_ONCE_INIT;
static void sd_free_tls_hostent(void *ptr) {
    struct sd_tls_hostent * st = (struct sd_tls_hostent *)ptr;
    if (st) {
        free(st->buf);
        free(st);
    }
}
static void sd_init_tls_hostent_key(void) {
    (void)pthread_key_create(&g_hostent_tls_key, sd_free_tls_hostent);
}
static struct sd_tls_hostent *sd_get_tls_hostent(size_t min_cap) {
    pthread_once(&g_hostent_tls_once, sd_init_tls_hostent_key);
    struct sd_tls_hostent *st = (struct sd_tls_hostent *)pthread_getspecific(g_hostent_tls_key);
    if (!st) {
        st = (struct sd_tls_hostent *)calloc(1, sizeof(*st));
        if (!st) return NULL;
        if (pthread_setspecific(g_hostent_tls_key, st) != 0) {
            free(st);
            return NULL;
        }
    }
    if (st->cap < min_cap) {
        char *nbuf = (char *)realloc(st->buf, min_cap);
        if (!nbuf) return NULL;
        st->buf = nbuf;
        st->cap = min_cap;
    }
    return st;
}
struct hostent *bionic_gethostbyname2(const char *name, int af) {
    if (!name) {
        *__h_errno_location() = HOST_NOT_FOUND;
        return NULL;
    }
    size_t cap = 4096;
    while (cap <= 65536) {
        struct sd_tls_hostent *st = sd_get_tls_hostent(cap);
        if (!st) {
            *__h_errno_location() = NO_RECOVERY;
            return NULL;
        }
        struct hostent *res = NULL;
        int herr = 0;
        int rc = gethostbyname2_r(name, af, &st->ent, st->buf, st->cap, &res, &herr);
        if (rc == 0 && res) return res;
        if (rc != ERANGE) {
            *__h_errno_location() = herr ? herr : HOST_NOT_FOUND;
            return NULL;
        }
        cap *= 2;
    }
    *__h_errno_location() = NO_RECOVERY;
    errno = ERANGE;
    return NULL;
}
struct hostent *bionic_gethostbyname(const char *name) {
    if (!name) {
        *__h_errno_location() = HOST_NOT_FOUND;
        return NULL;
    }
    size_t cap = 4096;
    while (cap <= 65536) {
        struct sd_tls_hostent *st = sd_get_tls_hostent(cap);
        if (!st) {
            *__h_errno_location() = NO_RECOVERY;
            return NULL;
        }
        struct hostent *res = NULL;
        int herr = 0;
        int rc = gethostbyname_r(name, &st->ent, st->buf, st->cap, &res, &herr);
        if (rc == 0 && res) return res;
        if (rc != ERANGE) {
            *__h_errno_location() = herr ? herr : HOST_NOT_FOUND;
            return NULL;
        }
        cap *= 2;
    }
    *__h_errno_location() = NO_RECOVERY;
    errno = ERANGE;
    return NULL;
}
struct hostent *bionic_gethostbyaddr(const void *addr, socklen_t len, int type) {
    if (!addr) {
        *__h_errno_location() = HOST_NOT_FOUND;
        return NULL;
    }
    size_t cap = 4096;
    while (cap <= 65536) {
        struct sd_tls_hostent *st = sd_get_tls_hostent(cap);
        if (!st) {
            *__h_errno_location() = NO_RECOVERY;
            return NULL;
        }
        struct hostent *res = NULL;
        int herr = 0;
        int rc = gethostbyaddr_r(addr, len, type, &st->ent, st->buf, st->cap, &res, &herr);
        if (rc == 0 && res) return res;
        if (rc != ERANGE) {
            *__h_errno_location() = herr ? herr : HOST_NOT_FOUND;
            return NULL;
        }
        cap *= 2;
    }
    *__h_errno_location() = NO_RECOVERY;
    errno = ERANGE;
    return NULL;
}
/* Bionic exports XSI int strerror_r; glibc's unprefixed strerror_r is the GNU
 * char* variant, whose non-zero pointer return causes libc++ error_code::message()
 * to abort(). Forward to glibc's __xpg_strerror_r while keeping __gnu_strerror_r. */
extern int __xpg_strerror_r(int errnum, char *buf, size_t buflen);
int bionic_strerror_r(int errnum, char *buf, size_t buflen) {
    if (!buf || buflen == 0) return ERANGE;
    int saved = errno;
    int rc = __xpg_strerror_r(errnum, buf, buflen);
    if (rc == -1) {
        rc = errno;
        errno = saved;
    }
    return rc;
}
char *bionic___gnu_strerror_r(int errnum, char *buf, size_t buflen) {
    return strerror_r(errnum, buf, buflen);
}

/* Use real ashmem when accessible. If the node is missing or restricted,
 * memfd_create("sd_ashmem") backs the fd. The libcutils S_ISCHR/st_rdev
 * validation and ASHMEM_* ioctls are satisfied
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
#ifndef F_GET_SEALS
#define F_GET_SEALS 1034
#endif
#ifndef F_SEAL_SEAL
#define F_SEAL_SEAL 0x0001
#endif
#ifndef F_SEAL_WRITE
#define F_SEAL_WRITE 0x0008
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

/* 0 = unknown, 1 = /dev/ashmem usable (no memfd fallback needed), 2 = memfd fallback active */
static _Atomic int g_ashmem_memfd_mode = 0;
static _Atomic uint64_t g_ashmem_dev_st_dev = 0;
static _Atomic uint64_t g_ashmem_dev_st_rdev = 0;
static _Atomic uint64_t g_ashmem_memfd_st_dev = 0;

/* Lock-free 4-way set-associative cache of memfd inodes created by or confirmed
 * as sd_ashmem. Avoids readlink("/proc/self/fd/%d") on the hot path and keeps
 * fstat()/ioctl() working inside Chromium's BaselinePolicyAndroid seccomp
 * sandbox where SYS_readlinkat returns EPERM. */
#define SD_ASHMEM_INO_SETS 1024U
#define SD_ASHMEM_INO_WAYS 4U
static _Atomic uint64_t g_ashmem_inos[SD_ASHMEM_INO_SETS][SD_ASHMEM_INO_WAYS];
static _Atomic uint32_t g_ashmem_ino_rr[SD_ASHMEM_INO_SETS];

static inline size_t sd_ashmem_ino_set(uint64_t ino) {
    return (size_t)((ino ^ (ino >> 10) ^ (ino >> 20)) & (SD_ASHMEM_INO_SETS - 1U));
}

static void sd_ashmem_track_ino(uint64_t ino) {
    if (ino == 0) return;
    size_t set = sd_ashmem_ino_set(ino);
    for (size_t w = 0; w < SD_ASHMEM_INO_WAYS; ++w) {
        uint64_t cur = __atomic_load_n(&g_ashmem_inos[set][w], __ATOMIC_ACQUIRE);
        if (cur == ino) return;
        if (cur == 0) {
            if (__atomic_compare_exchange_n(&g_ashmem_inos[set][w], &cur, ino,
                                             0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
                return;
            }
            if (cur == ino) return;
        }
    }
    size_t victim = (size_t)(__atomic_fetch_add(&g_ashmem_ino_rr[set], 1U, __ATOMIC_RELAXED) &
                             (SD_ASHMEM_INO_WAYS - 1U));
    __atomic_store_n(&g_ashmem_inos[set][victim], ino, __ATOMIC_RELEASE);
}

static int sd_ashmem_has_ino(uint64_t ino) {
    if (ino == 0) return 0;
    size_t set = sd_ashmem_ino_set(ino);
    for (size_t w = 0; w < SD_ASHMEM_INO_WAYS; ++w) {
        if (__atomic_load_n(&g_ashmem_inos[set][w], __ATOMIC_ACQUIRE) == ino) {
            return 1;
        }
    }
    return 0;
}

static void sd_ashmem_probe_dev_ids(void) {
    if (__atomic_load_n(&g_ashmem_dev_st_rdev, __ATOMIC_ACQUIRE) != 0) return;
    int saved = errno;
    struct stat dev_st;
    uint64_t st_dev = 0;
    uint64_t st_rdev = (uint64_t)makedev(10, 59);
    if (stat("/dev/ashmem", &dev_st) == 0 && S_ISCHR(dev_st.st_mode)) {
        st_dev = (uint64_t)dev_st.st_dev;
        if (dev_st.st_rdev != 0) {
            st_rdev = (uint64_t)dev_st.st_rdev;
        }
    }
    __atomic_store_n(&g_ashmem_dev_st_dev, st_dev, __ATOMIC_RELEASE);
    uint64_t zero = 0;
    (void)__atomic_compare_exchange_n(&g_ashmem_dev_st_rdev, &zero, st_rdev,
                                      0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    errno = saved;
}

static uint64_t sd_ashmem_get_memfd_dev(void) {
    uint64_t dev = __atomic_load_n(&g_ashmem_memfd_st_dev, __ATOMIC_ACQUIRE);
    if (dev != 0) return dev;
    int saved = errno;
    int pfd = (int)syscall(SYS_memfd_create, "sd_ashmem_probe",
                           MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (pfd < 0 && errno == EINVAL) {
        pfd = (int)syscall(SYS_memfd_create, "sd_ashmem_probe", MFD_CLOEXEC);
    }
    if (pfd >= 0) {
        struct stat st;
        if (fstat(pfd, &st) == 0 && st.st_dev != 0) {
            dev = (uint64_t)st.st_dev;
            __atomic_store_n(&g_ashmem_memfd_st_dev, dev, __ATOMIC_RELEASE);
        }
        close(pfd);
    }
    errno = saved;
    return dev;
}

static int sd_ashmem_needs_memfd_check(void) {
    int mode = __atomic_load_n(&g_ashmem_memfd_mode, __ATOMIC_ACQUIRE);
    if (__builtin_expect(mode == 0, 0)) {
        int saved = errno;
        /* Check R_OK|W_OK (not F_OK): Linux 5.10 GKI hosts may have /dev/ashmem 0600 root:root.
         * Child/service processes may receive an sd_ashmem memfd over Binder/Mojo without
         * calling sd_ashmem_open_fallback() themselves, so probe once per process. */
        mode = (access("/dev/ashmem", R_OK | W_OK) == 0) ? 1 : 2;
        if (mode == 2) {
            sd_ashmem_probe_dev_ids();
        }
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_ashmem_memfd_mode, &expected, mode,
                                         0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            mode = expected;
        }
        errno = saved;
    }
    return mode == 2;
}

__attribute__((constructor)) static void sd_ashmem_init_early(void) {
    /* Probe /dev/ashmem availability and dev_st.st_dev/st_rdev before any
     * child-process seccomp filter (e.g. Chromium BaselinePolicyAndroid) activates. */
    (void)sd_ashmem_needs_memfd_check();
}

static int sd_is_ashmem_memfd_stat(int fd, const struct stat *known_st) {
    if (fd < 0 || !sd_ashmem_needs_memfd_check()) return 0;
    struct stat local_st;
    const struct stat *st = known_st;
    int saved = errno;
    if (!st) {
        if (fstat(fd, &local_st) != 0) {
            errno = saved;
            return 0;
        }
        st = &local_st;
    }
    if (!S_ISREG(st->st_mode) || st->st_nlink != 0) {
        errno = saved;
        return 0;
    }
    uint64_t memfd_dev = __atomic_load_n(&g_ashmem_memfd_st_dev, __ATOMIC_ACQUIRE);
    if (memfd_dev != 0 && (uint64_t)st->st_dev == memfd_dev &&
        sd_ashmem_has_ino((uint64_t)st->st_ino)) {
        errno = saved;
        return 1;
    }
    char proc_path[64];
    char link_target[64];
    sd_proc_fd_path(proc_path, fd);
    ssize_t n = readlink(proc_path, link_target, sizeof(link_target) - 1);
    if (n >= 0) {
        static const char name[] = "/memfd:sd_ashmem (deleted)";
        int match = n == sizeof(name) - 1 && !memcmp(link_target, name, sizeof(name) - 1);
        if (match) {
            if (st->st_dev != 0) {
                __atomic_store_n(&g_ashmem_memfd_st_dev, (uint64_t)st->st_dev, __ATOMIC_RELEASE);
            }
            sd_ashmem_track_ino((uint64_t)st->st_ino);
        }
        errno = saved;
        return match;
    }
    /* Under Chromium's BaselinePolicyAndroid seccomp sandbox, SYS_readlinkat
     * returns EPERM. For cross-process sd_ashmem fds received via Mojo/Binder
     * SCM_RIGHTS, identify sealable memfds (F_GET_SEALS >= 0 without F_SEAL_SEAL,
     * which excludes regular files, sd_maps, mesa-shared, and sealed perfetto memfds). */
    int rl_err = errno;
    if (rl_err == EPERM || rl_err == EACCES || rl_err == ENOENT) {
        uint64_t expected_dev = memfd_dev ? memfd_dev : sd_ashmem_get_memfd_dev();
        if (expected_dev != 0 && (uint64_t)st->st_dev == expected_dev) {
            int seals = fcntl(fd, F_GET_SEALS);
            if (seals >= 0 && (seals & F_SEAL_SEAL) == 0) {
                sd_ashmem_track_ino((uint64_t)st->st_ino);
                errno = saved;
                return 1;
            }
        }
    }
    errno = saved;
    return 0;
}

int sd_ashmem_open_fallback(int flags) {
    if (flags & O_DIRECTORY) { errno = ENOTDIR; return -1; }
    static _Atomic int logged = 0;
    unsigned int mfd_flags = MFD_ALLOW_SEALING | ((flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    int fd = (int)syscall(SYS_memfd_create, "sd_ashmem", mfd_flags);
    if (fd < 0 && errno == EINVAL) {
        fd = (int)syscall(SYS_memfd_create, "sd_ashmem", (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    }
    if (fd >= 0) {
        int saved = errno;
        struct stat st;
        if (fstat(fd, &st) == 0) {
            if (st.st_dev != 0) {
                __atomic_store_n(&g_ashmem_memfd_st_dev, (uint64_t)st.st_dev, __ATOMIC_RELEASE);
            }
            sd_ashmem_track_ino((uint64_t)st.st_ino);
        }
        if ((flags & O_ACCMODE) == O_RDONLY) {
            char path[64];
            sd_proc_fd_path(path, fd);
            int ro = open(path, O_RDONLY | (flags & O_CLOEXEC));
            int err = errno;
            close(fd);
            if (ro < 0) { errno = err; return -1; }
            fd = ro;
        }
        sd_ashmem_probe_dev_ids();
        __atomic_store_n(&g_ashmem_memfd_mode, 2, __ATOMIC_RELEASE);
        errno = saved;
        if (__atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
            fprintf(stderr, "SDASHMEM=memfd_fallback|reason=dev_ashmem_unavailable|memfd=true\n");
        }
    }
    return fd;
}

void sd_ashmem_fixup_stat(int fd, struct stat *buf) {
    if (buf && S_ISREG(buf->st_mode) && buf->st_nlink == 0 && sd_is_ashmem_memfd_stat(fd, buf)) {
        uint64_t dev = __atomic_load_n(&g_ashmem_dev_st_dev, __ATOMIC_ACQUIRE);
        uint64_t rdev = __atomic_load_n(&g_ashmem_dev_st_rdev, __ATOMIC_ACQUIRE);
        buf->st_mode = S_IFCHR | 0666;
        buf->st_nlink = 1;
        if (dev != 0) buf->st_dev = (dev_t)dev;
        buf->st_rdev = (dev_t)(rdev ? rdev : (uint64_t)makedev(10, 59));
        buf->st_size = 0;
    }
}

/* Standalone command/ashmem builds do not include the virtual path layer. */
extern void sd_fixup_prop_stat(struct stat *) __attribute__((weak));

int bionic_fstat(int fd, struct stat *buf) {
    int rc = fstat(fd, buf);
    if (rc == 0) {
        sd_ashmem_fixup_stat(fd, buf);
        if (sd_fixup_prop_stat) sd_fixup_prop_stat(buf);
    }
    return rc;
}

int bionic_fstat64(int fd, struct stat *buf) {
    return bionic_fstat(fd, buf);
}

/* Bionic declares ioctl(int, int, ...); zero-extend 32-bit request codes so
 * negative signed ints (e.g. 0xc0306201) are not sign-extended to 64 bits. */
int bionic_ioctl(int fd, int request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    unsigned int req = (unsigned int)request;
    if (((req >> 8) & 0xffU) == 0x77U && sd_is_ashmem_memfd_stat(fd, NULL)) {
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
                if (fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) != 0 && errno == EINVAL) {
                    (void)fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE);
                }
                errno = saved;
            }
            return 0;
        }
        case SD_ASHMEM_GET_PROT_MASK: {
            int saved = errno;
            int seals = fcntl(fd, F_GET_SEALS);
            errno = saved;
            if (seals >= 0 && (seals & (F_SEAL_FUTURE_WRITE | F_SEAL_WRITE)) != 0) {
                return PROT_READ;
            }
            return PROT_READ | PROT_WRITE | PROT_EXEC;
        }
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
        if (!strcmp(base, "sh")) {
            if (access("/bin/sh", X_OK) == 0) return "/bin/sh";
            if (access("/usr/bin/sh", X_OK) == 0) return "/usr/bin/sh";
        }
        const char *root = getenv("ANDROID_ROOT");
        if (root && *root == '/') {
            int n = snprintf(buf, cap, "%s/bin/%s", root, base);
            if (n > 0 && (size_t)n < cap && access(buf, X_OK) == 0) return buf;
            if (!strcmp(base, "cmd") ||
                ((!strcmp(base, "wm") || !strcmp(base, "am")) && access(pathname, X_OK) != 0)) {
                n = snprintf(buf, cap, "%s/bin/pm", root);
                if (n > 0 && (size_t)n < cap && access(buf, X_OK) == 0) return buf;
            }
        }
    }
    return pathname;
}

static int sd_str_ends_with(const char *str, const char *suffix) {
    if (!str || !suffix) return 0;
    size_t slen = strlen(str), xlen = strlen(suffix);
    return slen >= xlen && memcmp(str + slen - xlen, suffix, xlen) == 0;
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

/* The private Java command can enter dalvikvm directly, without host-entry.
 * The dynamic linker has already consumed its startup environment here. */
__attribute__((constructor)) static void sd_clean_art_environment(void) {
    const char *root = getenv("ANDROID_ROOT");
    if (root && *root && getenv("BIONIC_TRANSLATION_CONFIG_DIR") && getenv("LD_PRELOAD"))
        sd_clear_loader_environment(root);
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

extern int sd_path_sandbox_exec_allowed(const char *path) __attribute__((weak));

struct sd_spawn_request {
    pid_t *pid;
    const posix_spawn_file_actions_t *actions;
    const posix_spawnattr_t *attr;
};

/* glibc spawn uses a private exec syscall. Apply the same command, sandbox
 * and environment decisions before either launch. Keep the execve path on
 * the stack: ART can call it from a vfork child. */
static int sd_launch(const char *pathname, char *const argv[], char *const envp[],
                     const struct sd_spawn_request *spawn) {
    if (!pathname) { errno = EFAULT; return -1; }
    char rewritten[PATH_MAX];
    char *const *source_env = envp ? envp : environ;
    const char *android_root = sd_find_env_value(source_env, "ANDROID_ROOT", 12);
    if (!android_root) android_root = getenv("ANDROID_ROOT");
    size_t root_len = (android_root && android_root[0] == '/') ? strlen(android_root) : 0;
    while (root_len > 1 && android_root[root_len - 1] == '/') root_len--;

    const char *target = sd_resolve_exec_path(pathname, rewritten, sizeof(rewritten));
    if (sd_path_sandbox_exec_allowed) {
        int rc = sd_path_sandbox_exec_allowed(pathname);
        if (rc == 0 && target != pathname) {
            rc = sd_path_sandbox_exec_allowed(target);
        }
        if (rc < 0) {
            errno = -rc;
            return -1;
        }
    }
    char *clean_env[512];
    char ld_buf[4096];
    int shell_child = 0;
    if (target && argv && argv[0] && (!strcmp(target, "sh") || !strcmp(target, "bash") ||
            sd_str_ends_with(target, "/sh") || sd_str_ends_with(target, "/bash"))) {
        for (size_t i = 1; argv[i]; ++i)
            if (!strcmp(argv[i], "-c")) { shell_child = 1; break; }
    }
    if (source_env && !sd_is_internal_art_binary(target)) {
        /* Android system binaries must use their own linker namespaces.
         * Even aliases of the runtime library tree can mix incompatible
         * DSOs. Private commands and POSIX tools keep unrelated host paths. */
        int android_tool = sd_is_android_host_binary(target);
        size_t out = 0;
        int have_ld_path = 0;
        for (size_t i = 0; source_env[i]; i++) {
            char *entry = source_env[i];
            if (shell_child && sd_shell_startup_entry(entry)) continue;
            if (!strncmp(entry, "LD_PRELOAD=", 11) ||
                !strncmp(entry, "BIONIC_LD_LIBRARY_PATH=", 23)) continue;
            if (out + 1 >= sizeof(clean_env) / sizeof(clean_env[0])) {
                errno = E2BIG;
                return -1;
            }
            if (strncmp(entry, "LD_LIBRARY_PATH=", 16) == 0) {
                if (android_tool || have_ld_path) continue;
                have_ld_path = 1;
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
        clean_env[out] = NULL;
        source_env = clean_env;
    }
    if (!spawn) return (int)syscall(SYS_execve, target, argv, source_env);
    int rc = posix_spawn(spawn->pid, target, spawn->actions, spawn->attr, argv, source_env);
    if (rc) { errno = rc; return -1; }
    return 0;
}

int sd_execve_sanitized(const char *pathname, char *const argv[], char *const envp[]) {
    return sd_launch(pathname, argv, envp, NULL);
}

static int sd_launch_search(const char *file, char *const argv[], char *const envp[],
                            const struct sd_spawn_request *spawn) {
    if (!file) { errno = EFAULT; return -1; }
    if (!*file) { errno = ENOENT; return -1; }
    if (strchr(file, '/') != NULL) return sd_launch(file, argv, envp, spawn);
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
            if (sd_launch(candidate, argv, envp, spawn) == 0) return 0;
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
    return sd_launch_search(file, argv, environ, NULL);
}

int bionic_execve(const char *pathname, char *const argv[], char *const envp[]) {
    return sd_execve_sanitized(pathname, argv, envp);
}

int bionic_execv(const char *pathname, char *const argv[]) {
    return sd_execve_sanitized(pathname, argv, environ);
}

int bionic_execvp(const char *file, char *const argv[]) {
    return sd_launch_search(file, argv, environ, NULL);
}

/* Only interpose the translated guest calls. Host helpers (including the
 * seccomp supervisor) use glibc directly with their own environments. */
int bionic_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    const struct sd_spawn_request req = {pid, actions, attr};
    return sd_launch(path, argv, envp, &req) == 0 ? 0 : errno;
}

int bionic_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *actions,
                        const posix_spawnattr_t *attr, char *const argv[], char *const envp[]) {
    const struct sd_spawn_request req = {pid, actions, attr};
    return sd_launch_search(file, argv, envp, &req) == 0 ? 0 : errno;
}

void sd_sanitize_utsname(struct utsname *u) {
    (void)sd_clean_kernel_identity(u);
}

int bionic_uname(struct utsname *buf) {
    int rc = uname(buf);
    if (rc == 0 && buf) {
        sd_sanitize_utsname(buf);
    }
    return rc;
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
