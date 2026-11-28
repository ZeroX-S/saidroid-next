#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#if defined(__NR_getrlimit)
#define SD_NR_GETRLIMIT __NR_getrlimit
#elif defined(__aarch64__)
#define SD_NR_GETRLIMIT 163
#endif

#if defined(__NR_setrlimit)
#define SD_NR_SETRLIMIT __NR_setrlimit
#elif defined(__aarch64__)
#define SD_NR_SETRLIMIT 164
#endif

#if defined(__LP64__)
_Static_assert(sizeof(struct rlimit) == sizeof(struct rlimit64),
               "LP64 rlimit layout");
#endif

/* Bionic's getrlimit/setrlimit invoke __NR_getrlimit/__NR_setrlimit (163/164 on
 * ARM64), whereas glibc routes both through __NR_prlimit64 (261) which
 * Chromium's BaselinePolicyAndroid traps via SIGSYS. Issue 163/164 directly and
 * fall back to prlimit64 only if the kernel returns ENOSYS. */
static int sd_getrlimit_raw(int resource, struct rlimit *rlp) {
    if (!rlp) {
        errno = EFAULT;
        return -1;
    }
#ifdef SD_NR_GETRLIMIT
    long rc = syscall(SD_NR_GETRLIMIT, resource, rlp);
    if (rc == 0 || errno != ENOSYS) {
        return (int)rc;
    }
#endif
#ifdef SYS_prlimit64
    return (int)syscall(SYS_prlimit64, 0, resource, NULL, rlp);
#else
    errno = ENOSYS;
    return -1;
#endif
}

static int sd_setrlimit_raw(int resource, const struct rlimit *rlp) {
    if (!rlp) {
        errno = EFAULT;
        return -1;
    }
#ifdef SD_NR_SETRLIMIT
    long rc = syscall(SD_NR_SETRLIMIT, resource, rlp);
    if (rc == 0 || errno != ENOSYS) {
        return (int)rc;
    }
#endif
#ifdef SYS_prlimit64
    return (int)syscall(SYS_prlimit64, 0, resource, rlp, NULL);
#else
    errno = ENOSYS;
    return -1;
#endif
}

int getrlimit(__rlimit_resource_t resource, struct rlimit *rlp) {
    return sd_getrlimit_raw((int)resource, rlp);
}

int getrlimit64(__rlimit_resource_t resource, struct rlimit64 *rlp) {
    return sd_getrlimit_raw((int)resource, (struct rlimit *)rlp);
}

int setrlimit(__rlimit_resource_t resource, const struct rlimit *rlp) {
    return sd_setrlimit_raw((int)resource, rlp);
}

int setrlimit64(__rlimit_resource_t resource, const struct rlimit64 *rlp) {
    return sd_setrlimit_raw((int)resource, (const struct rlimit *)rlp);
}

int bionic_getrlimit(int resource, struct rlimit *rlp) {
    return sd_getrlimit_raw(resource, rlp);
}

int bionic_getrlimit64(int resource, struct rlimit64 *rlp) {
    return sd_getrlimit_raw(resource, (struct rlimit *)rlp);
}

int bionic_setrlimit(int resource, const struct rlimit *rlp) {
    return sd_setrlimit_raw(resource, rlp);
}

int bionic_setrlimit64(int resource, const struct rlimit64 *rlp) {
    return sd_setrlimit_raw(resource, (const struct rlimit *)rlp);
}

typedef int (*sd_pthread_getattr_np_fn)(pthread_t, pthread_attr_t *);
static _Atomic(sd_pthread_getattr_np_fn) g_real_pthread_getattr_np;

static int sd_parse_hex(const char *s, const char **endp, uintptr_t *out) {
    uintptr_t val = 0;
    const char *p = s;
    while (*p) {
        unsigned digit;
        if (*p >= '0' && *p <= '9') {
            digit = (unsigned)(*p - '0');
        } else if (*p >= 'a' && *p <= 'f') {
            digit = (unsigned)(*p - 'a' + 10);
        } else if (*p >= 'A' && *p <= 'F') {
            digit = (unsigned)(*p - 'A' + 10);
        } else {
            break;
        }
        val = (val << 4) | digit;
        p++;
    }
    if (p == s) return -1;
    *endp = p;
    *out = val;
    return 0;
}

static int sd_parse_maps_line(const char *line, uintptr_t *out_start,
                              uintptr_t *out_end, int *out_is_guard,
                              const char **out_path) {
    const char *p = line;
    uintptr_t start = 0, end = 0;
    if (sd_parse_hex(p, &p, &start) != 0 || *p != '-') return -1;
    p++;
    if (sd_parse_hex(p, &p, &end) != 0) return -1;
    while (*p == ' ' || *p == '\t') p++;
    if (!p[0] || !p[1] || !p[2] || !p[3]) return -1;
    int is_guard = (p[0] == '-' && p[1] == '-' && p[2] == '-');
    p += 4;
    for (int col = 0; col < 3; col++) {
        while (*p == ' ' || *p == '\t') p++;
        while (*p && *p != ' ' && *p != '\t') p++;
    }
    while (*p == ' ' || *p == '\t') p++;
    *out_start = start;
    *out_end = end;
    *out_is_guard = is_guard;
    *out_path = (*p != '\0') ? p : NULL;
    return 0;
}

/* Under Chromium's BaselinePolicyAndroid, sched_getaffinity returns EPERM.
 * glibc's pthread_getattr_np calls pthread_getaffinity_np and aborts with
 * EPERM on the entire call, whereas Bionic reads stack bounds without affinity.
 * Fall back to /proc/self/maps (openat is allowed by BaselinePolicyAndroid). */
static int sd_stack_from_proc_maps(uintptr_t sp_addr, void **out_base,
                                   size_t *out_size, size_t *out_guard) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps",
                          O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return errno ? errno : EPERM;
    }

    char buf[4096];
    size_t used = 0;
    uintptr_t prev_start = 0, prev_end = 0;
    int prev_is_guard = 0;

    for (;;) {
        if (used >= sizeof(buf) - 1) {
            /* Line longer than 4KiB: drop oversized line cleanly. */
            char *nl = memchr(buf, '\n', used);
            if (nl) {
                size_t drop = (size_t)(nl - buf + 1);
                used -= drop;
                memmove(buf, nl + 1, used);
            } else {
                used = 0;
            }
        }
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno ? errno : EIO;
            close(fd);
            return err;
        }
        used += (size_t)n;
        buf[used] = '\0';

        char *cursor = buf;
        for (;;) {
            char *nl = memchr(cursor, '\n', (size_t)(buf + used - cursor));
            if (!nl && n > 0) break;
            if (!nl && cursor == buf + used) break;
            if (nl) *nl = '\0';

            uintptr_t start = 0, end = 0;
            int is_guard = 0;
            const char *path = NULL;
            if (sd_parse_maps_line(cursor, &start, &end, &is_guard, &path) == 0) {
                if (start <= sp_addr && sp_addr < end) {
                    close(fd);
                    int is_main = (syscall(SYS_gettid) == getpid()) ||
                                  (path && strcmp(path, "[stack]") == 0);
                    if (is_main) {
                        struct rlimit rl;
                        int rl_ok = (sd_getrlimit_raw(RLIMIT_STACK, &rl) == 0);
                        const size_t default_cap = (size_t)(8u * 1024u * 1024u);
                        size_t limit = (rl_ok && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0)
                                           ? (size_t)rl.rlim_cur
                                           : default_cap;
                        if (rl_ok && rl.rlim_cur == RLIM_INFINITY && limit > default_cap) {
                            limit = default_cap;
                        }
                        uintptr_t want_base = (end > limit) ? (end - limit) : start;
                        if (prev_end > 0 && want_base < prev_end) {
                            want_base = prev_end;
                        }
                        if (want_base > start) {
                            want_base = start;
                        }
                        long ps_raw = sysconf(_SC_PAGESIZE);
                        size_t pagesize = (ps_raw > 0) ? (size_t)ps_raw : 4096u;
                        uintptr_t aligned = (want_base + pagesize - 1u) & ~(pagesize - 1u);
                        if (aligned <= start) {
                            want_base = aligned;
                        }
                        *out_base = (void *)want_base;
                        *out_size = (size_t)(end - want_base);
                        *out_guard = 0;
                    } else {
                        *out_base = (void *)start;
                        *out_size = (size_t)(end - start);
                        *out_guard = (prev_is_guard && prev_end == start)
                                         ? (size_t)(prev_end - prev_start)
                                         : 0u;
                    }
                    return 0;
                }
                prev_start = start;
                prev_end = end;
                prev_is_guard = is_guard;
            }
            if (!nl) {
                used = 0;
                break;
            }
            cursor = nl + 1;
        }
        size_t rem = (size_t)(buf + used - cursor);
        if (rem > 0 && cursor != buf) {
            memmove(buf, cursor, rem);
        }
        used = rem;
        if (n == 0) break;
    }

    close(fd);
    return ENOENT;
}

int pthread_getattr_np(pthread_t thread, pthread_attr_t *attr) {
    int saved_errno = errno;
    int self_call = pthread_equal(thread, pthread_self());
    int is_main_tid = self_call && ((long)syscall(SYS_gettid) == (long)getpid());
    /* On the main thread, glibc's pthread_getattr_np invokes internal
     * __getrlimit (__NR_prlimit64 = 261 on ARM64) without going through PLT,
     * which triggers SIGSYS under Chromium's BaselinePolicyAndroid. Resolve
     * main-thread self stack directly via openat(/proc/self/maps) + 163. */
    if (!is_main_tid) {
        sd_pthread_getattr_np_fn real_fn =
            atomic_load_explicit(&g_real_pthread_getattr_np, memory_order_acquire);
        if (!real_fn) {
            real_fn = (sd_pthread_getattr_np_fn)dlsym(RTLD_NEXT, "pthread_getattr_np");
            if (real_fn == pthread_getattr_np) {
                real_fn = NULL;
            }
            if (real_fn) {
                atomic_store_explicit(&g_real_pthread_getattr_np, real_fn, memory_order_release);
            }
        }
        if (real_fn) {
            int rc = real_fn(thread, attr);
            if (rc == 0 || rc != EPERM) {
                errno = saved_errno;
                return rc;
            }
        }
    }
    uintptr_t attr_addr = (uintptr_t)attr;
    __asm__ volatile("" : "+r"(attr_addr));
    if (!attr_addr || !self_call) {
        errno = saved_errno;
        return EPERM;
    }

    volatile uintptr_t sp_marker = 0;
    void *base = NULL;
    size_t size = 0;
    size_t guard = 0;
    int map_rc = sd_stack_from_proc_maps((uintptr_t)&sp_marker, &base, &size, &guard);
    if (map_rc != 0) {
        errno = saved_errno;
        return map_rc;
    }

    int init_rc = pthread_attr_init(attr);
    if (init_rc != 0) {
        errno = saved_errno;
        return init_rc;
    }
    int set_rc = pthread_attr_setstack(attr, base, size);
    if (set_rc != 0) {
        pthread_attr_destroy(attr);
        errno = saved_errno;
        return set_rc;
    }
    (void)pthread_attr_setguardsize(attr, guard);
    errno = saved_errno;
    return 0;
}

/* Android asks for another pthread's kernel TID, notably when registering
 * RenderThread. Delegate first to libpthread_bio.so.0's android_thread handle
 * table when loaded, falling back to glibc's pthread CPU clock ID in standalone
 * unit tests. */
typedef int (*sd_bionic_gettid_fn)(uintptr_t);
static _Atomic(sd_bionic_gettid_fn) g_next_gettid_np;
static _Atomic int g_next_gettid_probed;

int bionic_pthread_gettid_np(uintptr_t thread) {
    if (!atomic_load_explicit(&g_next_gettid_probed, memory_order_acquire)) {
        sd_bionic_gettid_fn fn =
            (sd_bionic_gettid_fn)dlsym(RTLD_NEXT, "bionic_pthread_gettid_np");
        if (fn == bionic_pthread_gettid_np) fn = NULL;
        atomic_store_explicit(&g_next_gettid_np, fn, memory_order_release);
        atomic_store_explicit(&g_next_gettid_probed, 1, memory_order_release);
    }
    sd_bionic_gettid_fn next_fn =
        atomic_load_explicit(&g_next_gettid_np, memory_order_acquire);
    if (next_fn) return next_fn(thread);

    pthread_t host = (pthread_t)thread;
    if (pthread_equal(host, pthread_self())) return (int)syscall(SYS_gettid);
    clockid_t clock;
    int error = pthread_getcpuclockid(host, &clock);
    if (error) { errno = error; return -1; }
    int tid = ~((int)clock >> 3);
    if (tid <= 0) { errno = ESRCH; return -1; }
    return tid;
}

typedef int (*sd_cond_clockwait_fn)(void *, void *, clockid_t, const struct timespec *);
static _Atomic(sd_cond_clockwait_fn) g_bionic_cond_clockwait;

/* Fix libpthread_bio.so.0's bionic_pthread_cond_timedwait_monotonic(_np), which
 * mistakenly treated abstime as a relative delta and waited on CLOCK_REALTIME. */
int bionic_pthread_cond_timedwait_monotonic_np(void *cond, void *mutex,
                                               const struct timespec *abstime) {
    if (!cond || !mutex || !abstime) return EINVAL;
    sd_cond_clockwait_fn fn =
        atomic_load_explicit(&g_bionic_cond_clockwait, memory_order_acquire);
    if (!fn) {
        fn = (sd_cond_clockwait_fn)dlsym(RTLD_NEXT, "bionic_pthread_cond_clockwait");
        if (!fn) fn = (sd_cond_clockwait_fn)dlsym(RTLD_DEFAULT, "bionic_pthread_cond_clockwait");
        if (fn) atomic_store_explicit(&g_bionic_cond_clockwait, fn, memory_order_release);
    }
    if (fn) return fn(cond, mutex, CLOCK_MONOTONIC, abstime);
    return pthread_cond_clockwait(*(pthread_cond_t **)cond, *(pthread_mutex_t **)mutex,
                                  CLOCK_MONOTONIC, abstime);
}

int bionic_pthread_cond_timedwait_monotonic(void *cond, void *mutex,
                                            const struct timespec *abstime) {
    return bionic_pthread_cond_timedwait_monotonic_np(cond, mutex, abstime);
}

typedef int (*sd_mutex_trylock_fn)(void *);
static _Atomic(sd_mutex_trylock_fn) g_bionic_mutex_trylock;

int bionic_pthread_mutex_timedlock(void *mutex, const struct timespec *abstime) {
    if (!mutex || !abstime) return EINVAL;
    sd_mutex_trylock_fn trylock_fn =
        atomic_load_explicit(&g_bionic_mutex_trylock, memory_order_acquire);
    if (!trylock_fn) {
        trylock_fn = (sd_mutex_trylock_fn)dlsym(RTLD_NEXT, "bionic_pthread_mutex_trylock");
        if (!trylock_fn) trylock_fn = (sd_mutex_trylock_fn)dlsym(RTLD_DEFAULT, "bionic_pthread_mutex_trylock");
        if (trylock_fn) atomic_store_explicit(&g_bionic_mutex_trylock, trylock_fn, memory_order_release);
    }
    if (trylock_fn) {
        int rc = trylock_fn(mutex);
        if (rc == 0 || rc != EBUSY) return rc;
    }
    return pthread_mutex_timedlock(*(pthread_mutex_t **)mutex, abstime);
}

static int sd_ptr_is_mapped(void *ptr, size_t sz) {
    if (!ptr) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps > 0) ? (size_t)ps : 4096u;
    uintptr_t aligned = (uintptr_t)ptr & ~(page - 1u);
    size_t span = ((uintptr_t)ptr - aligned) + sz;
    size_t pages = (span + page - 1u) / page;
    unsigned char vec[16];
    if (pages > sizeof(vec)) return 1;
    return mincore((void *)aligned, span, vec) == 0;
}

int bionic_pthread_mutexattr_setpshared(void *attr, int pshared) {
    if (!attr || !sd_ptr_is_mapped(*(void **)attr, sizeof(pthread_mutexattr_t))) return EINVAL;
    return pthread_mutexattr_setpshared(*(pthread_mutexattr_t **)attr, pshared);
}

int bionic_pthread_mutexattr_getpshared(const void *attr, int *pshared) {
    if (!attr || !pshared || !sd_ptr_is_mapped(*(void *const *)attr, sizeof(pthread_mutexattr_t))) return EINVAL;
    return pthread_mutexattr_getpshared(*(pthread_mutexattr_t *const *)attr, pshared);
}

int bionic_pthread_attr_setguardsize(void *attr, size_t guardsize) {
    if (!attr || !sd_ptr_is_mapped(*(void **)attr, sizeof(pthread_attr_t))) return EINVAL;
    return pthread_attr_setguardsize(*(pthread_attr_t **)attr, guardsize);
}

int bionic_pthread_attr_getguardsize(const void *attr, size_t *guardsize) {
    if (!attr || !guardsize || !sd_ptr_is_mapped(*(void *const *)attr, sizeof(pthread_attr_t))) return EINVAL;
    return pthread_attr_getguardsize(*(pthread_attr_t *const *)attr, guardsize);
}

int bionic_pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    return pthread_once(once_control, init_routine);
}

int bionic_pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
    if (!key) return EINVAL;
    return pthread_key_create(key, destructor);
}

int bionic_pthread_key_delete(pthread_key_t key) {
    return pthread_key_delete(key);
}

void *bionic_pthread_getspecific(pthread_key_t key) {
    return pthread_getspecific(key);
}

int bionic_pthread_setspecific(pthread_key_t key, const void *value) {
    return pthread_setspecific(key, value);
}

static pthread_mutex_t g_rwlock_lazy_guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t *sd_ensure_rwlock(void *rwlock) {
    if (!rwlock) return NULL;
    pthread_mutex_lock(&g_rwlock_lazy_guard);
    pthread_rwlock_t *host = *(pthread_rwlock_t **)rwlock;
    if (!sd_ptr_is_mapped(host, sizeof(void *))) {
        host = mmap(NULL, sizeof(*host), PROT_READ | PROT_WRITE,
                    MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (host == MAP_FAILED) {
            pthread_mutex_unlock(&g_rwlock_lazy_guard);
            return NULL;
        }
        memset(host, 0, sizeof(*host));
        *(pthread_rwlock_t **)rwlock = host;
    }
    pthread_mutex_unlock(&g_rwlock_lazy_guard);
    return host;
}

int bionic_pthread_rwlock_tryrdlock(void *rwlock) {
    pthread_rwlock_t *host = sd_ensure_rwlock(rwlock);
    return host ? pthread_rwlock_tryrdlock(host) : EINVAL;
}

int bionic_pthread_rwlock_trywrlock(void *rwlock) {
    pthread_rwlock_t *host = sd_ensure_rwlock(rwlock);
    return host ? pthread_rwlock_trywrlock(host) : EINVAL;
}

int bionic_pthread_rwlock_timedrdlock(void *rwlock, const struct timespec *abstime) {
    if (!abstime) return EINVAL;
    pthread_rwlock_t *host = sd_ensure_rwlock(rwlock);
    return host ? pthread_rwlock_timedrdlock(host, abstime) : EINVAL;
}

int bionic_pthread_rwlock_timedwrlock(void *rwlock, const struct timespec *abstime) {
    if (!abstime) return EINVAL;
    pthread_rwlock_t *host = sd_ensure_rwlock(rwlock);
    return host ? pthread_rwlock_timedwrlock(host, abstime) : EINVAL;
}

int bionic_sem_getvalue(void *sem, int *sval) {
    if (!sem || !sval) { errno = EINVAL; return -1; }
    sem_t *host = *(sem_t **)sem;
    if (!sd_ptr_is_mapped(host, sizeof(void *))) {
        *sval = 0;
        return 0;
    }
    return sem_getvalue(host, sval);
}
