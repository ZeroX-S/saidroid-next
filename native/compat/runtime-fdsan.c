#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* Lock-free, heap-allocation-free, fork-safe flat table implementation of
 * Android 10's fdsan ownership contract (S4.1).
 *
 * - Untagged close() / bionic_close() executes a single relaxed atomic load
 *   with zero locks, zero heap allocations, and zero fstat() syscalls.
 * - Track (st_dev, st_ino) fingerprint lazily on tagged descriptors so FDs
 *   closed inside glibc (fclose/closedir) and recycled by the kernel never
 *   trigger false mismatches.
 * - Pure atomic array state survives fork() cleanly via COW without needing
 *   pthread_atfork locks or risking priority inversion across slow SYS_close. */

#define SD_FDSAN_INLINE_COUNT 256
#define SD_FDSAN_CHUNK_SHIFT  10
#define SD_FDSAN_CHUNK_SIZE   (1 << SD_FDSAN_CHUNK_SHIFT) /* 1024 */
#define SD_FDSAN_CHUNK_MASK   (SD_FDSAN_CHUNK_SIZE - 1)
#define SD_FDSAN_MAX_CHUNKS   64                          /* Up to FD 65791 */

struct sd_fd_slot {
    _Atomic uint64_t tag;
    _Atomic uint64_t dev_ino;
};

static struct sd_fd_slot g_fds_inline[SD_FDSAN_INLINE_COUNT];
static _Atomic(struct sd_fd_slot *) g_fds_chunks[SD_FDSAN_MAX_CHUNKS];
static _Atomic int error_level = 1;

static inline uint64_t sd_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

static uint64_t sd_fd_stat_fingerprint(int fd, int *out_ok) {
    struct stat st;
    int saved = errno;
    if (fstat(fd, &st) != 0) {
        errno = saved;
        if (out_ok) *out_ok = 0;
        return 0;
    }
    errno = saved;
    if (out_ok) *out_ok = 1;
    uint64_t h = sd_mix64((uint64_t)st.st_dev) ^ sd_mix64((uint64_t)st.st_ino + UINT64_C(0x9e3779b97f4a7c15));
    return h | UINT64_C(1); /* Non-zero sentinel marks valid stat fingerprint */
}

static inline struct sd_fd_slot *sd_fd_get_existing(int fd) {
    if (fd < 0) return NULL;
    if (__builtin_expect(fd < SD_FDSAN_INLINE_COUNT, 1)) {
        return &g_fds_inline[fd];
    }
    int rem = fd - SD_FDSAN_INLINE_COUNT;
    int chunk_id = rem >> SD_FDSAN_CHUNK_SHIFT;
    if (__builtin_expect(chunk_id >= SD_FDSAN_MAX_CHUNKS, 0)) return NULL;
    struct sd_fd_slot *chunk = atomic_load_explicit(&g_fds_chunks[chunk_id], memory_order_acquire);
    return chunk ? &chunk[rem & SD_FDSAN_CHUNK_MASK] : NULL;
}

static struct sd_fd_slot *sd_fd_get_or_alloc(int fd) {
    if (fd < 0) return NULL;
    if (__builtin_expect(fd < SD_FDSAN_INLINE_COUNT, 1)) {
        return &g_fds_inline[fd];
    }
    int rem = fd - SD_FDSAN_INLINE_COUNT;
    int chunk_id = rem >> SD_FDSAN_CHUNK_SHIFT;
    if (__builtin_expect(chunk_id >= SD_FDSAN_MAX_CHUNKS, 0)) return NULL;
    struct sd_fd_slot *chunk = atomic_load_explicit(&g_fds_chunks[chunk_id], memory_order_acquire);
    if (!chunk) {
        size_t bytes = SD_FDSAN_CHUNK_SIZE * sizeof(struct sd_fd_slot);
        void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                         MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (mem == MAP_FAILED) return NULL;
        struct sd_fd_slot *expected = NULL;
        if (atomic_compare_exchange_strong_explicit(
                &g_fds_chunks[chunk_id], &expected, (struct sd_fd_slot *)mem,
                memory_order_release, memory_order_acquire)) {
            chunk = (struct sd_fd_slot *)mem;
        } else {
            munmap(mem, bytes);
            chunk = expected;
        }
    }
    return &chunk[rem & SD_FDSAN_CHUNK_MASK];
}

static uint64_t sd_fd_verified_tag(struct sd_fd_slot *slot, int fd, uint64_t *cached_fp, int *fp_probed) {
    if (!slot) return 0;
    uint64_t cur = atomic_load_explicit(&slot->tag, memory_order_acquire);
    if (cur == 0) return 0;

    int ok = 0;
    uint64_t fp = sd_fd_stat_fingerprint(fd, &ok);
    if (fp_probed) *fp_probed = 1;
    if (cached_fp) *cached_fp = fp;

    if (!ok) {
        (void)atomic_compare_exchange_strong_explicit(
            &slot->tag, &cur, 0, memory_order_acq_rel, memory_order_relaxed);
        return 0;
    }
    uint64_t stored_fp = atomic_load_explicit(&slot->dev_ino, memory_order_acquire);
    if (stored_fp != 0 && stored_fp != fp) {
        /* Recycled FD number after an unintercepted host glibc close. */
        (void)atomic_compare_exchange_strong_explicit(
            &slot->tag, &cur, 0, memory_order_acq_rel, memory_order_relaxed);
        return 0;
    }
    return cur;
}

static int mismatch_action(uint64_t expected, uint64_t actual) {
    if (expected == actual) return 0;
    int level = atomic_load_explicit(&error_level, memory_order_relaxed);
    if (level == 1 && !atomic_compare_exchange_strong(&error_level, &level, 0))
        return level;
    return level;
}

static void report_mismatch(int level, int fd, uint64_t expected, uint64_t actual) {
    if (!level) return;
    fprintf(stderr, "fdsan: descriptor %d owner mismatch: expected %016llx, actual %016llx\n",
            fd, (unsigned long long)expected, (unsigned long long)actual);
    if (level == 3) abort();
}

uint64_t bionic_android_fdsan_create_owner_tag(int type, uint64_t value) {
    return value ? ((uint64_t)(uint8_t)type << 56) | (value & UINT64_C(0x00ffffffffffffff)) : 0;
}

uint64_t bionic_android_fdsan_get_tag_value(uint64_t tag) {
    return tag & UINT64_C(0x00ffffffffffffff);
}

const char *bionic_android_fdsan_get_tag_type(uint64_t tag) {
    switch (tag >> 56) {
        case 0: case 255: return "generic";
        case 1: return "FILE*";
        case 2: return "DIR*";
        case 3: return "unique_fd";
        case 4: return "sqlite";
        case 5: return "FileInputStream";
        case 6: return "FileOutputStream";
        case 7: return "RandomAccessFile";
        case 8: return "ParcelFileDescriptor";
        case 9: return "ART FdFile";
        case 10: return "DatagramSocketImpl";
        case 11: return "SocketImpl";
        case 12: return "ZipArchive";
        default: return "unknown";
    }
}

uint64_t bionic_android_fdsan_get_owner_tag(int fd) {
    struct sd_fd_slot *slot = sd_fd_get_existing(fd);
    return sd_fd_verified_tag(slot, fd, NULL, NULL);
}

void bionic_android_fdsan_exchange_owner_tag(int fd, uint64_t expected, uint64_t tag) {
    if (fd < 0) return;
    struct sd_fd_slot *slot = tag ? sd_fd_get_or_alloc(fd) : sd_fd_get_existing(fd);
    if (tag && !slot) {
        fputs("fdsan: ownership allocation failed\n", stderr);
        abort();
    }
    uint64_t fp = 0;
    int probed = 0;
    uint64_t actual = sd_fd_verified_tag(slot, fd, &fp, &probed);
    int action = mismatch_action(expected, actual);
    if (action == 3) {
        report_mismatch(action, fd, expected, actual);
        return;
    }
    if (slot) {
        if (tag) {
            if (!probed) {
                int ok = 0;
                fp = sd_fd_stat_fingerprint(fd, &ok);
            }
            atomic_store_explicit(&slot->dev_ino, fp, memory_order_release);
            atomic_store_explicit(&slot->tag, tag, memory_order_release);
        } else {
            atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
            atomic_store_explicit(&slot->tag, 0, memory_order_release);
        }
    }
    report_mismatch(action, fd, expected, actual);
}

int bionic_android_fdsan_close_with_tag(int fd, uint64_t tag) {
    if (fd < 0) return (int)syscall(SYS_close, fd);
    struct sd_fd_slot *slot = sd_fd_get_existing(fd);
    uint64_t cur = slot ? atomic_load_explicit(&slot->tag, memory_order_acquire) : 0;

    /* Fast path: untagged close or exact matching owner tag — 0 locks, 0 fstat. */
    if (__builtin_expect(cur == tag, 1)) {
        if (cur != 0) {
            atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
            atomic_store_explicit(&slot->tag, 0, memory_order_release);
        }
        return (int)syscall(SYS_close, fd);
    }

    uint64_t actual = sd_fd_verified_tag(slot, fd, NULL, NULL);
    int action = mismatch_action(tag, actual);
    if (action == 3) {
        report_mismatch(action, fd, tag, actual);
        return -1;
    }
    if (slot) {
        atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->tag, 0, memory_order_release);
    }
    int result = (int)syscall(SYS_close, fd);
    int saved_errno = errno;
    report_mismatch(action, fd, tag, actual);
    errno = saved_errno;
    return result;
}

int bionic_android_fdsan_get_error_level(void) {
    return atomic_load_explicit(&error_level, memory_order_relaxed);
}

int bionic_android_fdsan_set_error_level(int level) {
    if (level < 0 || level > 3) {
        errno = EINVAL;
        return atomic_load_explicit(&error_level, memory_order_relaxed);
    }
    return atomic_exchange(&error_level, level);
}

int bionic_close(int fd) {
    return bionic_android_fdsan_close_with_tag(fd, 0);
}

int bionic_dup2(int oldfd, int newfd) {
    if (newfd >= 0 && oldfd != newfd) {
        struct sd_fd_slot *slot = sd_fd_get_existing(newfd);
        if (slot && atomic_load_explicit(&slot->tag, memory_order_relaxed) != 0) {
            atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
            atomic_store_explicit(&slot->tag, 0, memory_order_release);
        }
    }
    return dup2(oldfd, newfd);
}

int bionic_dup3(int oldfd, int newfd, int flags) {
    if (newfd >= 0 && oldfd != newfd) {
        struct sd_fd_slot *slot = sd_fd_get_existing(newfd);
        if (slot && atomic_load_explicit(&slot->tag, memory_order_relaxed) != 0) {
            atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
            atomic_store_explicit(&slot->tag, 0, memory_order_release);
        }
    }
    return dup3(oldfd, newfd, flags);
}

int close(int fd) {
    if (fd < 0) return (int)syscall(SYS_close, fd);
    struct sd_fd_slot *slot = sd_fd_get_existing(fd);
    if (slot && __builtin_expect(atomic_load_explicit(&slot->tag, memory_order_relaxed) != 0, 0)) {
        atomic_store_explicit(&slot->dev_ino, 0, memory_order_relaxed);
        atomic_store_explicit(&slot->tag, 0, memory_order_release);
    }
    return (int)syscall(SYS_close, fd);
}

#define ALIAS(name) __typeof__(bionic_##name) name __attribute__((alias("bionic_" #name)));
ALIAS(android_fdsan_create_owner_tag)
ALIAS(android_fdsan_get_tag_value)
ALIAS(android_fdsan_get_tag_type)
ALIAS(android_fdsan_get_owner_tag)
ALIAS(android_fdsan_exchange_owner_tag)
ALIAS(android_fdsan_close_with_tag)
ALIAS(android_fdsan_get_error_level)
ALIAS(android_fdsan_set_error_level)
