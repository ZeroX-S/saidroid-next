#define _GNU_SOURCE
#include "sdtiming.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SD_TIMING_RING_CAPACITY 4096u
#define SD_TIMING_RING_MASK     (SD_TIMING_RING_CAPACITY - 1u)
#define SD_TIMING_FLUSH_MS      1000
#define SD_TIMING_BATCH_MAX     256u

typedef struct __attribute__((aligned(64))) sd_timing_slot {
    _Atomic uint64_t seq;
    int64_t timestamp_ns;
    uint64_t frame_id;
    int64_t aux0;
    int64_t aux1;
    uint32_t stage;
    uint32_t tid;
    uint32_t flags;
    uint32_t reserved;
} sd_timing_slot_t;

_Static_assert(sizeof(sd_timing_slot_t) == 64, "sd_timing_slot_t must be 64 bytes");
_Static_assert((SD_TIMING_RING_CAPACITY & SD_TIMING_RING_MASK) == 0,
               "SD_TIMING_RING_CAPACITY must be a power of 2");

typedef struct sd_timing_ring {
    _Alignas(64) _Atomic uint64_t head;
    _Alignas(64) uint64_t tail;
    _Alignas(64) _Atomic uint64_t recorded;
    _Alignas(64) _Atomic uint64_t dropped;
    _Alignas(64) _Atomic uint64_t written;
    _Alignas(64) sd_timing_slot_t slots[SD_TIMING_RING_CAPACITY];
} sd_timing_ring_t;

typedef struct sd_timing_sample {
    int64_t timestamp_ns;
    uint64_t frame_id;
    int64_t aux0;
    int64_t aux1;
    uint32_t stage;
    uint32_t tid;
    uint32_t flags;
} sd_timing_sample_t;

/* -1 = uninitialized (check env lazily), 0 = disabled, 1 = enabled */
static _Atomic int g_enabled = -1;
static _Atomic(sd_timing_ring_t *) g_ring = NULL;
static _Atomic uint64_t g_frame_id = 0;
static _Atomic uint64_t g_flush_done_gen = 0;

static pthread_mutex_t g_ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_flush_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_flusher_thread;
static int g_flusher_started = 0;
static _Atomic int g_flusher_stop = 0;
static _Atomic int g_flush_requested = 0;
static int g_wake_efd = -1;
static int g_out_fd = -1;
static char g_pkg[128] = "app";
static char g_out_path[PATH_MAX] = "";

static _Thread_local uint32_t tls_tid = 0;

static inline uint32_t fast_tid(void) {
    uint32_t t = tls_tid;
    if (__builtin_expect(t == 0, 0)) {
        t = (uint32_t)syscall(SYS_gettid);
        tls_tid = t;
    }
    return t;
}

static inline int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

const char *sd_timing_stage_name(sd_timing_stage_t stage) {
    switch (stage) {
        case SD_TIMING_T0_INPUT_RECV:  return "T0_INPUT_RECV";
        case SD_TIMING_T1_VSYNC_GRANT: return "T1_VSYNC_GRANT";
        case SD_TIMING_T2_UI_DISPATCH: return "T2_UI_DISPATCH";
        case SD_TIMING_T3_DRAW_END:    return "T3_DRAW_END";
        case SD_TIMING_T4_SWAP_BEGIN:  return "T4_SWAP_BEGIN";
        case SD_TIMING_T5_SWAP_END:    return "T5_SWAP_END";
        case SD_TIMING_T6_WL_COMMIT:   return "T6_WL_COMMIT";
        default:                       return "UNKNOWN";
    }
}

static void sanitize_pkg(const char *src, char *dst, size_t cap) {
    if (!cap) return;
    if (!src || !src[0]) {
        snprintf(dst, cap, "app");
        return;
    }
    size_t w = 0;
    for (size_t i = 0; src[i] && w + 1 < cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            dst[w++] = (char)c;
        } else {
            dst[w++] = '_';
        }
    }
    dst[w] = '\0';
    if (w == 0) snprintf(dst, cap, "app");
}

static void resolve_output_path_locked(void) {
    if (g_out_path[0]) return;
    const char *env_path = getenv("SAILDROID_TIMING_PATH");
    if (env_path && env_path[0] == '/' && strlen(env_path) < sizeof(g_out_path)) {
        snprintf(g_out_path, sizeof(g_out_path), "%s", env_path);
        return;
    }
    if (strcmp(g_pkg, "app") == 0) {
        const char *env_pkg = getenv("SAILDROID_PACKAGE");
        if (env_pkg && env_pkg[0]) sanitize_pkg(env_pkg, g_pkg, sizeof(g_pkg));
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] == '/') {
        char dir[PATH_MAX - 256];
        int dn = snprintf(dir, sizeof(dir), "%s/saildroid", xdg);
        if (dn > 0 && (size_t)dn < sizeof(dir)) {
            (void)mkdir(dir, 0700);
            int pn = snprintf(g_out_path, sizeof(g_out_path), "%s/timing-%s.jsonl", dir, g_pkg);
            if (pn > 0 && (size_t)pn < sizeof(g_out_path)) return;
        }
    }
    snprintf(g_out_path, sizeof(g_out_path), "/tmp/saildroid-timing-%u-%s.jsonl",
             (unsigned)getuid(), g_pkg);
}

static int ensure_output_fd_locked(void) {
    if (g_out_fd >= 0) return g_out_fd;
    resolve_output_path_locked();
    if (!g_out_path[0]) return -1;
    int flags = O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW;
    int fd = open(g_out_path, flags, 0600);
    if (fd >= 0) g_out_fd = fd;
    return g_out_fd;
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void drain_ring_to_fd(sd_timing_ring_t *ring, int fd, int emit_summary) {
    if (!ring) return;
    sd_timing_sample_t batch[SD_TIMING_BATCH_MAX];
    char outbuf[32768];

    for (;;) {
        size_t count = 0;
        while (count < SD_TIMING_BATCH_MAX) {
            uint64_t pos = ring->tail;
            sd_timing_slot_t *slot = &ring->slots[pos & SD_TIMING_RING_MASK];
            uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
            if (seq != pos + 1u) break;
            batch[count].timestamp_ns = slot->timestamp_ns;
            batch[count].frame_id = slot->frame_id;
            batch[count].aux0 = slot->aux0;
            batch[count].aux1 = slot->aux1;
            batch[count].stage = slot->stage;
            batch[count].tid = slot->tid;
            batch[count].flags = slot->flags;
            atomic_store_explicit(&slot->seq, pos + SD_TIMING_RING_CAPACITY,
                                  memory_order_release);
            ring->tail = pos + 1u;
            count++;
        }
        if (count == 0) break;
        if (fd >= 0) {
            size_t used = 0;
            for (size_t i = 0; i < count; ++i) {
                const sd_timing_sample_t *s = &batch[i];
                int n = snprintf(
                    outbuf + used, sizeof(outbuf) - used,
                    "{\"t\":%lld,\"s\":\"%s\",\"sid\":%u,\"f\":%llu,\"tid\":%u,\"fl\":%u,\"a0\":%lld,\"a1\":%lld}\n",
                    (long long)s->timestamp_ns,
                    sd_timing_stage_name((sd_timing_stage_t)s->stage),
                    (unsigned)s->stage,
                    (unsigned long long)s->frame_id,
                    (unsigned)s->tid,
                    (unsigned)s->flags,
                    (long long)s->aux0,
                    (long long)s->aux1);
                if (n <= 0) continue;
                if ((size_t)n >= sizeof(outbuf) - used) {
                    write_all(fd, outbuf, used);
                    used = 0;
                    n = snprintf(
                        outbuf, sizeof(outbuf),
                        "{\"t\":%lld,\"s\":\"%s\",\"sid\":%u,\"f\":%llu,\"tid\":%u,\"fl\":%u,\"a0\":%lld,\"a1\":%lld}\n",
                        (long long)s->timestamp_ns,
                        sd_timing_stage_name((sd_timing_stage_t)s->stage),
                        (unsigned)s->stage,
                        (unsigned long long)s->frame_id,
                        (unsigned)s->tid,
                        (unsigned)s->flags,
                        (long long)s->aux0,
                        (long long)s->aux1);
                    if (n > 0 && (size_t)n < sizeof(outbuf)) used = (size_t)n;
                } else {
                    used += (size_t)n;
                }
            }
            if (used > 0) write_all(fd, outbuf, used);
        }
        atomic_fetch_add_explicit(&ring->written, (uint64_t)count, memory_order_relaxed);
    }

    if (emit_summary && fd >= 0) {
        int n = snprintf(
            outbuf, sizeof(outbuf),
            "{\"meta\":\"summary\",\"pid\":%d,\"pkg\":\"%s\",\"recorded\":%llu,\"written\":%llu,\"dropped\":%llu,\"flush_ns\":%lld}\n",
            (int)getpid(), g_pkg,
            (unsigned long long)atomic_load_explicit(&ring->recorded, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&ring->written, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&ring->dropped, memory_order_relaxed),
            (long long)mono_ns());
        if (n > 0 && (size_t)n < sizeof(outbuf)) write_all(fd, outbuf, (size_t)n);
    }
}

static void wake_flusher(void) {
    if (g_wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t r;
        do {
            r = write(g_wake_efd, &one, sizeof(one));
        } while (r < 0 && errno == EINTR);
    }
}

static void *flusher_main(void *unused) {
    (void)unused;
    /* Keep background flusher lower priority so it never contends with UI/GPU. */
    (void)setpriority(PRIO_PROCESS, 0, 10);

    while (!atomic_load_explicit(&g_flusher_stop, memory_order_acquire)) {
        struct pollfd pfd = { .fd = g_wake_efd, .events = POLLIN, .revents = 0 };
        int rc = (g_wake_efd >= 0) ? poll(&pfd, 1, SD_TIMING_FLUSH_MS) : 0;
        if (rc > 0 && (pfd.revents & POLLIN)) {
            uint64_t v = 0;
            while (read(g_wake_efd, &v, sizeof(v)) > 0) {}
        }
        int explicit_dump = atomic_exchange_explicit(&g_flush_requested, 0, memory_order_acq_rel);
        sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_acquire);
        if (ring) {
            pthread_mutex_lock(&g_ctrl_lock);
            int fd = ensure_output_fd_locked();
            drain_ring_to_fd(ring, fd, explicit_dump);
            if (explicit_dump) {
                atomic_fetch_add_explicit(&g_flush_done_gen, 1, memory_order_release);
                pthread_cond_broadcast(&g_flush_cond);
            }
            pthread_mutex_unlock(&g_ctrl_lock);
        } else if (explicit_dump) {
            pthread_mutex_lock(&g_ctrl_lock);
            atomic_fetch_add_explicit(&g_flush_done_gen, 1, memory_order_release);
            pthread_cond_broadcast(&g_flush_cond);
            pthread_mutex_unlock(&g_ctrl_lock);
        }
    }

    /* Final drain before exiting. */
    sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_acquire);
    if (ring) {
        pthread_mutex_lock(&g_ctrl_lock);
        int fd = ensure_output_fd_locked();
        drain_ring_to_fd(ring, fd, 1);
        atomic_fetch_add_explicit(&g_flush_done_gen, 1, memory_order_release);
        pthread_cond_broadcast(&g_flush_cond);
        pthread_mutex_unlock(&g_ctrl_lock);
    }
    return NULL;
}

static int ensure_started_locked(void) {
    sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_relaxed);
    if (!ring) {
        if (posix_memalign((void **)&ring, 64, sizeof(*ring)) != 0 || !ring) {
            return -1;
        }
        memset(ring, 0, sizeof(*ring));
        atomic_init(&ring->head, 0);
        ring->tail = 0;
        atomic_init(&ring->recorded, 0);
        atomic_init(&ring->dropped, 0);
        atomic_init(&ring->written, 0);
        for (uint64_t i = 0; i < SD_TIMING_RING_CAPACITY; ++i) {
            atomic_init(&ring->slots[i].seq, i);
        }
        atomic_store_explicit(&g_ring, ring, memory_order_release);
    }
    if (!g_flusher_started) {
        if (g_wake_efd < 0) {
            g_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        }
        atomic_store_explicit(&g_flusher_stop, 0, memory_order_release);
        if (pthread_create(&g_flusher_thread, NULL, flusher_main, NULL) != 0) {
            return -1;
        }
        g_flusher_started = 1;
    }
    return 0;
}

static int init_from_env_if_needed(void) {
    int cur = atomic_load_explicit(&g_enabled, memory_order_relaxed);
    if (__builtin_expect(cur >= 0, 1)) return cur;
    const char *v1 = getenv("SAILDROID_FRAME_TIMING");
    const char *v2 = getenv("SAILDROID_GPU_TIMING");
    int want = (v1 && strcmp(v1, "1") == 0) || (v2 && strcmp(v2, "1") == 0);
    if (!want) {
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(&g_enabled, &expected, 0,
                memory_order_relaxed, memory_order_relaxed)) {
            return 0;
        }
        return expected;
    }
    /* Env requested enabled: initialize ring and flusher under control lock. */
    if (sd_timing_set_enabled(1) == 0) return 1;
    return 0;
}

int sd_timing_is_enabled(void) {
    int cur = atomic_load_explicit(&g_enabled, memory_order_relaxed);
    if (__builtin_expect(cur >= 0, 1)) return cur;
    return init_from_env_if_needed();
}

void sd_timing_configure(const char *package_name, const char *output_path) {
    pthread_mutex_lock(&g_ctrl_lock);
    if (package_name && package_name[0]) {
        sanitize_pkg(package_name, g_pkg, sizeof(g_pkg));
    }
    if (output_path && output_path[0]) {
        if (g_out_fd >= 0) {
            close(g_out_fd);
            g_out_fd = -1;
        }
        snprintf(g_out_path, sizeof(g_out_path), "%s", output_path);
    } else if (!g_out_path[0]) {
        resolve_output_path_locked();
    }
    pthread_mutex_unlock(&g_ctrl_lock);
}

int sd_timing_set_enabled(int enabled) {
    int want = enabled ? 1 : 0;
    pthread_mutex_lock(&g_ctrl_lock);
    if (want) {
        resolve_output_path_locked();
        if (ensure_started_locked() != 0) {
            atomic_store_explicit(&g_enabled, 0, memory_order_release);
            pthread_mutex_unlock(&g_ctrl_lock);
            return -1;
        }
        atomic_store_explicit(&g_enabled, 1, memory_order_release);
        pthread_mutex_unlock(&g_ctrl_lock);
        return 0;
    }
    atomic_store_explicit(&g_enabled, 0, memory_order_release);
    int was_started = g_flusher_started;
    pthread_mutex_unlock(&g_ctrl_lock);
    if (was_started) {
        (void)sd_timing_dump();
    }
    return 0;
}

int sd_timing_dump(void) {
    pthread_mutex_lock(&g_ctrl_lock);
    if (!g_flusher_started) {
        sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_acquire);
        if (ring) {
            int fd = ensure_output_fd_locked();
            drain_ring_to_fd(ring, fd, 1);
        }
        pthread_mutex_unlock(&g_ctrl_lock);
        return 0;
    }
    uint64_t target_gen = atomic_load_explicit(&g_flush_done_gen, memory_order_acquire) + 1u;
    atomic_store_explicit(&g_flush_requested, 1, memory_order_release);
    wake_flusher();
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 500000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    while (atomic_load_explicit(&g_flush_done_gen, memory_order_acquire) < target_gen) {
        if (pthread_cond_timedwait(&g_flush_cond, &g_ctrl_lock, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&g_ctrl_lock);
    return 0;
}

void sd_timing_shutdown(void) {
    atomic_store_explicit(&g_enabled, 0, memory_order_release);
    pthread_mutex_lock(&g_ctrl_lock);
    int started = g_flusher_started;
    if (started) {
        atomic_store_explicit(&g_flusher_stop, 1, memory_order_release);
        wake_flusher();
    }
    pthread_mutex_unlock(&g_ctrl_lock);
    if (started) {
        pthread_join(g_flusher_thread, NULL);
    }
    pthread_mutex_lock(&g_ctrl_lock);
    g_flusher_started = 0;
    if (g_wake_efd >= 0) {
        close(g_wake_efd);
        g_wake_efd = -1;
    }
    if (g_out_fd >= 0) {
        close(g_out_fd);
        g_out_fd = -1;
    }
    sd_timing_ring_t *ring = atomic_exchange_explicit(&g_ring, NULL, memory_order_acq_rel);
    free(ring);
    g_out_path[0] = '\0';
    atomic_store_explicit(&g_enabled, -1, memory_order_release);
    pthread_mutex_unlock(&g_ctrl_lock);
}

uint64_t sd_timing_next_frame_id(void) {
    return atomic_fetch_add_explicit(&g_frame_id, 1, memory_order_relaxed) + 1u;
}

uint64_t sd_timing_current_frame_id(void) {
    return atomic_load_explicit(&g_frame_id, memory_order_relaxed);
}

int sd_timing_record(sd_timing_stage_t stage, int64_t timestamp_ns,
                     uint64_t frame_id, uint32_t flags,
                     int64_t aux0, int64_t aux1) {
    if (__builtin_expect(!sd_timing_is_enabled(), 1)) return 0;
    sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_acquire);
    if (__builtin_expect(!ring, 0)) return 0;

    int64_t ts = timestamp_ns > 0 ? timestamp_ns : mono_ns();
    uint64_t pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
    for (;;) {
        sd_timing_slot_t *slot = &ring->slots[pos & SD_TIMING_RING_MASK];
        uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
        intptr_t diff = (intptr_t)(seq - pos);
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &ring->head, &pos, pos + 1u,
                    memory_order_relaxed, memory_order_relaxed)) {
                slot->timestamp_ns = ts;
                slot->frame_id = frame_id;
                slot->aux0 = aux0;
                slot->aux1 = aux1;
                slot->stage = (uint32_t)stage;
                slot->tid = fast_tid();
                slot->flags = flags;
                slot->reserved = 0;
                atomic_store_explicit(&slot->seq, pos + 1u, memory_order_release);
                atomic_fetch_add_explicit(&ring->recorded, 1, memory_order_relaxed);
                return 1;
            }
        } else if (diff < 0) {
            atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
            return 0;
        } else {
            pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
        }
    }
}

void sd_timing_get_stats(sd_timing_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = atomic_load_explicit(&g_enabled, memory_order_relaxed) == 1 ? 1 : 0;
    sd_timing_ring_t *ring = atomic_load_explicit(&g_ring, memory_order_acquire);
    if (ring) {
        out->ring_allocated = 1;
        out->recorded = atomic_load_explicit(&ring->recorded, memory_order_relaxed);
        out->written = atomic_load_explicit(&ring->written, memory_order_relaxed);
        out->dropped = atomic_load_explicit(&ring->dropped, memory_order_relaxed);
    }
}

const char *sd_timing_output_path(void) {
    return g_out_path;
}
