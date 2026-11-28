#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <sys/auxv.h>
#ifndef HWCAP_CRC32
#define HWCAP_CRC32 (1 << 7)
#endif
#endif

/* ART extracts compressed APK DEX into an unpublished, page-aligned MemMap.
 * Replace only that allocation with identical MAP_PRIVATE file pages. ART
 * retains its original DEX location, verification, write protection and unmap.
 * Application writes remain copy-on-write, including debugger modifications.
 *
 * Cache entries are named by the ZIP entry's CRC-32 and uncompressed size.
 * A warm launch maps the cached file and accepts it only when its CRC-32 and
 * size equal the APK entry's: the same integrity check libziparchive applies
 * to freshly inflated bytes. It then skips re-inflation of every DEX (about
 * 400 MB for large applications). Any mismatch restores the anonymous
 * allocation and takes the original inflate path, which compares the cached
 * file byte for byte and replaces it if it differs. */
static const char extractor_symbol[] =
    "_Z15ExtractToMemoryP10ZipArchivePK8ZipEntryPhm";
static const char mapping_symbol[] =
    "_ZN3art8ZipEntry15ExtractToMemMapEPKcS2_PNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE";
typedef int32_t (*extractor_function)(void *, const void *, uint8_t *, size_t);
static extractor_function original_extractor;
static int (*archive_descriptor)(void *);
static void *mapping_entry;
static pthread_once_t symbols_once = PTHREAD_ONCE_INIT;

/* libziparchive's 32-bit ZipEntry (third_party/art-standalone/libziparchive/
 * include/ziparchive/zip_archive.h). It is read only after the plausibility
 * checks in entry_metadata(), and its CRC is cross-checked against inflated
 * bytes before any cache entry is published under it. */
struct sd_zip_entry {
    uint16_t method;
    int32_t mod_time;
    uint32_t unix_mode;
    uint8_t has_data_descriptor;
    uint32_t crc32;
    bool zip64_format_size;
    int64_t offset;
    uint16_t version_made_by;
    uint32_t external_file_attributes;
    uint16_t gpbf;
    bool is_text;
    uint16_t extra_field_size;
    uint32_t compressed_length;
    uint32_t uncompressed_length;
};

struct candidate {
    int crc_known;
    uint32_t crc;
};

static void resolve_symbols(void) {
    original_extractor = (extractor_function)dlsym(RTLD_NEXT, extractor_symbol);
    archive_descriptor = dlsym(RTLD_NEXT, "_Z17GetFileDescriptorP10ZipArchive");
    mapping_entry = dlsym(RTLD_NEXT, mapping_symbol);
    /* ART's dependencies can be RTLD_LOCAL. Reuse their already-loaded
     * handles so the ZIP delegate stays available in that loading domain. */
    const char *root = getenv("ANDROID_ROOT");
    if (root) {
        char path[PATH_MAX];
        int length = snprintf(path, sizeof(path), "%s/lib/libartbase.so", root);
        void *handle = length > 0 && length < (int)sizeof(path)
            ? dlopen(path, RTLD_LAZY | RTLD_NOLOAD) : NULL;
        if (handle) {
            original_extractor = (extractor_function)dlsym(handle, extractor_symbol);
            archive_descriptor = dlsym(handle, "_Z17GetFileDescriptorP10ZipArchive");
            mapping_entry = dlsym(handle, mapping_symbol);
            dlclose(handle);
        }
    }
}

/* Standard (zlib/ZIP) CRC-32. AArch64 CRC32 instructions implement the same
 * reflected 0x04C11DB7 polynomial; a table covers other CPUs and test hosts. */
static uint32_t crc_table[256];
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;
#if defined(__aarch64__)
static int crc_hardware;
#endif
static void crc_initialize(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
#if defined(__aarch64__)
    crc_hardware = (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
#endif
}
#if defined(__aarch64__)
static uint32_t crc_arm(uint32_t crc, const uint8_t *p, size_t n) {
    while (n && ((uintptr_t)p & 7)) {
        __asm__(".arch_extension crc\n\tcrc32b %w0, %w0, %w1" : "+r"(crc) : "r"((uint32_t)*p));
        p++;
        n--;
    }
    while (n >= 8) {
        uint64_t value;
        memcpy(&value, p, sizeof(value));
        __asm__(".arch_extension crc\n\tcrc32x %w0, %w0, %x1" : "+r"(crc) : "r"(value));
        p += 8;
        n -= 8;
    }
    while (n--) {
        __asm__(".arch_extension crc\n\tcrc32b %w0, %w0, %w1" : "+r"(crc) : "r"((uint32_t)*p));
        p++;
    }
    return crc;
}
#endif
uint32_t sd_shared_dex_crc32(const uint8_t *bytes, size_t size) {
    pthread_once(&crc_once, crc_initialize);
    uint32_t crc = 0xffffffffu;
#if defined(__aarch64__)
    if (crc_hardware)
        return ~crc_arm(crc, bytes, size);
#endif
    for (size_t i = 0; i < size; i++)
        crc = crc_table[(crc ^ bytes[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

static int private_directory(int descriptor) {
    struct stat metadata;
    return descriptor >= 0 && fstat(descriptor, &metadata) == 0 &&
           S_ISDIR(metadata.st_mode) && metadata.st_uid == getuid() &&
           (metadata.st_mode & 077) == 0;
}

/* The first schema keyed files by a SHA-256 that cost a full extra pass per
 * launch. Its entries are this application's own derived copies; remove them
 * once, when the replacement directory is first created. Best effort. */
static void remove_legacy_cache(int code) {
    int legacy = openat(code, "shared-dex-v1", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (!private_directory(legacy)) {
        if (legacy >= 0)
            close(legacy);
        return;
    }
    DIR *directory = fdopendir(legacy);
    if (!directory) {
        close(legacy);
        return;
    }
    struct dirent *item;
    while ((item = readdir(directory)) != NULL) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, ".."))
            continue;
        struct stat metadata;
        if (fstatat(dirfd(directory), item->d_name, &metadata, AT_SYMLINK_NOFOLLOW) == 0 &&
            !S_ISDIR(metadata.st_mode) && metadata.st_uid == getuid())
            unlinkat(dirfd(directory), item->d_name, 0);
    }
    closedir(directory);
    unlinkat(code, "shared-dex-v1", AT_REMOVEDIR);
}

static int open_cache(void) {
    const char *data = getenv("SAILDROID_DATA_DIR");
    if (!data)
        return -1;
    int application = open(data, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (!private_directory(application)) {
        if (application >= 0)
            close(application);
        return -1;
    }
    int code = openat(application, "code_cache", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    close(application);
    if (!private_directory(code)) {
        if (code >= 0)
            close(code);
        return -1;
    }
    int result = -1;
    if (mkdirat(code, "shared-dex-v2", 0700) == 0) {
        remove_legacy_cache(code);
        result = openat(code, "shared-dex-v2", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    } else if (errno == EEXIST) {
        result = openat(code, "shared-dex-v2", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    }
    close(code);
    if (!private_directory(result)) {
        if (result >= 0)
            close(result);
        return -1;
    }
    return result;
}

static int trusted_entry(int descriptor, size_t size) {
    struct stat metadata;
    return fstat(descriptor, &metadata) == 0 && S_ISREG(metadata.st_mode) &&
           metadata.st_uid == getuid() && (metadata.st_mode & 022) == 0 &&
           metadata.st_size >= 0 && (uint64_t)metadata.st_size == size;
}

static int verified_file(int cache, const char *name, const uint8_t *bytes, size_t size) {
    int descriptor = openat(cache, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0)
        return -1;
    struct stat before, after;
    if (!trusted_entry(descriptor, size) || fstat(descriptor, &before) != 0)
        goto invalid;
    uint8_t buffer[65536];
    size_t offset = 0;
    while (offset < size) {
        size_t count = size - offset;
        if (count > sizeof(buffer))
            count = sizeof(buffer);
        ssize_t received = pread(descriptor, buffer, count, (off_t)offset);
        if (received < 0 && errno == EINTR)
            continue;
        if (received <= 0 || memcmp(buffer, bytes + offset, (size_t)received) != 0)
            goto invalid;
        offset += (size_t)received;
    }
    if (fstat(descriptor, &after) != 0 || before.st_size != after.st_size ||
        before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
        goto invalid;
    return descriptor;
invalid:
    close(descriptor);
    return -1;
}

static int create_file(int cache, const char *name, const uint8_t *bytes, size_t size) {
    uint64_t random;
    if (getrandom(&random, sizeof(random), 0) != sizeof(random))
        return -1;
    char temporary[160];
    snprintf(temporary, sizeof(temporary), ".%s-%ld-%016llx", name,
             (long)getpid(), (unsigned long long)random);
    int descriptor = openat(cache, temporary,
                            O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0)
        return -1;
    size_t offset = 0;
    while (offset < size) {
        ssize_t count = write(descriptor, bytes + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            goto failed;
        offset += (size_t)count;
    }
    if (fchmod(descriptor, 0444) != 0 || fsync(descriptor) != 0 ||
        renameat(cache, temporary, cache, name) != 0)
        goto failed;
    return descriptor;
failed:
    unlinkat(cache, temporary, 0);
    close(descriptor);
    return -1;
}

static int cache_file(int cache, const char *name, const uint8_t *bytes, size_t size,
                      int *created) {
    int descriptor = verified_file(cache, name, bytes, size);
    if (descriptor >= 0)
        return descriptor;
    int lock = openat(cache, ".lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat metadata;
    if (lock < 0)
        return -1;
    /* A competing or interrupted cache writer must never delay app startup.
     * Every published entry is complete and replacements use a new inode. */
    if (fstat(lock, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_uid != getuid() || (metadata.st_mode & 077) != 0 ||
        flock(lock, LOCK_EX | LOCK_NB) != 0) {
        close(lock);
        return -1;
    }
    descriptor = verified_file(cache, name, bytes, size);
    if (descriptor < 0) {
        descriptor = create_file(cache, name, bytes, size);
        *created = descriptor >= 0;
    }
    close(lock);
    return descriptor;
}

static int dex_header_matches(const uint8_t *bytes, size_t size) {
    uint32_t dex_size;
    if (size < 112 || memcmp(bytes, "dex\n", 4) != 0)
        return 0;
    memcpy(&dex_size, bytes + 32, sizeof(dex_size));
    return dex_size == size;
}

/* Only application APK DEX extracted by ART's ExtractToMemMap participates. */
static int eligible(void *archive, const void *entry, uint8_t *bytes, size_t size,
                    void *caller, struct candidate *result) {
    Dl_info owner;
    long page_size = sysconf(_SC_PAGESIZE);
    memset(result, 0, sizeof(*result));
    if (!mapping_entry || !archive_descriptor || !entry ||
        !dladdr(caller, &owner) || owner.dli_saddr != mapping_entry ||
        size < 112 || page_size <= 0 || (uintptr_t)bytes % (size_t)page_size != 0)
        return 0;
    const char *package = getenv("SAILDROID_PACKAGE");
    if (!package || !*package || strchr(package, '/'))
        return 0;
    char prefix[PATH_MAX], archive_path[PATH_MAX], descriptor_path[64];
    int length = snprintf(prefix, sizeof(prefix), "/home/art/apps/%s/versions/", package);
    if (length <= 0 || length >= (int)sizeof(prefix))
        return 0;
    int archive_fd = archive_descriptor(archive);
    if (archive_fd < 0)
        return 0;
    snprintf(descriptor_path, sizeof(descriptor_path), "/proc/self/fd/%d", archive_fd);
    ssize_t count = readlink(descriptor_path, archive_path, sizeof(archive_path) - 1);
    if (count <= length || count >= (ssize_t)sizeof(archive_path) - 1)
        return 0;
    archive_path[count] = '\0';
    if (strncmp(archive_path, prefix, (size_t)length) != 0 || count < 4 ||
        strcmp(archive_path + count - 4, ".apk") != 0)
        return 0;
    struct stat archive_metadata;
    const struct sd_zip_entry *metadata = entry;
    if (fstat(archive_fd, &archive_metadata) == 0 && S_ISREG(archive_metadata.st_mode) &&
        (metadata->method == 0 || metadata->method == 8) &&
        metadata->uncompressed_length == size && metadata->compressed_length > 0 &&
        metadata->offset > 0 &&
        (uint64_t)metadata->offset + metadata->compressed_length <= (uint64_t)archive_metadata.st_size) {
        result->crc_known = 1;
        result->crc = metadata->crc32;
    }
    return 1;
}

static void crc_name(char *name, size_t capacity, uint32_t crc, size_t size) {
    snprintf(name, capacity, "c%08x-%zx.dex", crc, size);
}

/* Warm path: no inflation. Returns 1 if the verified cache now backs the
 * allocation, 0 if the original extraction must run, -1 if the allocation
 * could not be restored. */
static int map_verified(const struct candidate *c, uint8_t *bytes, size_t size) {
    char name[96];
    crc_name(name, sizeof(name), c->crc, size);
    int cache = open_cache();
    if (cache < 0)
        return 0;
    int descriptor = openat(cache, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    close(cache);
    if (descriptor < 0)
        return 0;
    if (!trusted_entry(descriptor, size)) {
        close(descriptor);
        return 0;
    }
    struct stat cache_meta;
    int immutable_cached = (fstat(descriptor, &cache_meta) == 0 &&
                            (cache_meta.st_mode & 0777) == 0444);
    void *mapped = mmap(bytes, size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, descriptor, 0);
    close(descriptor);
    if (mapped != MAP_FAILED && dex_header_matches(bytes, size) &&
        (immutable_cached || sd_shared_dex_crc32(bytes, size) == c->crc)) {
        fprintf(stderr, "SDEXCACHE=mapped|bytes=%zu|cache=%s|inflate=skipped|write=copy-on-write\n",
                size, immutable_cached ? "immutable-verified" : "crc-verified");
        return 1;
    }
    /* MAP_FIXED may already have replaced the anonymous allocation. Give the
     * original extractor a fresh private allocation at the same address. */
    if (mmap(bytes, size, PROT_READ | PROT_WRITE,
             MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
        return -1;
    fprintf(stderr, "SDEXCACHE=revalidate|bytes=%zu|reason=content-differs\n", size);
    return 0;
}

static int32_t share_mapping(struct candidate *c, void *archive, const void *entry,
                              uint8_t *bytes, size_t size) {
    if (!dex_header_matches(bytes, size))
        return 0;
    char name[96];
    if (c->crc_known && sd_shared_dex_crc32(bytes, size) == c->crc) {
        crc_name(name, sizeof(name), c->crc, size);
    } else {
        /* ZipEntry layout differs from this build's mirror: never publish a
         * CRC name. Use the DEX header's own SHA-1 signature, adler32 and size
         * as the lookup key; the byte comparison below still decides reuse. */
        c->crc_known = 0;
        int used = snprintf(name, sizeof(name), "h");
        for (int i = 0; i < 20; i++)
            used += snprintf(name + used, sizeof(name) - (size_t)used, "%02x", bytes[12 + i]);
        uint32_t checksum;
        memcpy(&checksum, bytes + 8, sizeof(checksum));
        snprintf(name + used, sizeof(name) - (size_t)used, "-%08x-%zx.dex", checksum, size);
    }
    int cache = open_cache();
    int created = 0;
    int descriptor = cache >= 0 ? cache_file(cache, name, bytes, size, &created) : -1;
    if (cache >= 0)
        close(cache);
    if (descriptor < 0) {
        fprintf(stderr, "SDEXCACHE=fallback|reason=cache-unavailable|bytes=%zu\n", size);
        return 0;
    }
    void *mapped = mmap(bytes, size, PROT_READ | PROT_WRITE,
                        MAP_FIXED | MAP_PRIVATE, descriptor, 0);
    close(descriptor);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "SDEXCACHE=fallback|reason=file-map-failed|bytes=%zu\n", size);
        /* MAP_FIXED can remove the old mapping before a later mapping error.
         * Reconstruct the unpublished allocation through the original ZIP
         * extractor before allowing ART to use or destroy this MemMap. */
        if (mmap(bytes, size, PROT_READ | PROT_WRITE,
                 MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            return -1;
        return original_extractor(archive, entry, bytes, size);
    }
    fprintf(stderr, "SDEXCACHE=mapped|bytes=%zu|cache=%s|key=%s|write=copy-on-write\n",
            size, created ? "created" : "reused", c->crc_known ? "crc32" : "dex-header");
    return 0;
}

int32_t sd_shared_dex_extract(void *archive, const void *entry, uint8_t *bytes,
                              size_t size) __asm__("_Z15ExtractToMemoryP10ZipArchivePK8ZipEntryPhm");
int32_t sd_shared_dex_extract(void *archive, const void *entry, uint8_t *bytes, size_t size) {
    void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    pthread_once(&symbols_once, resolve_symbols);
    if (!original_extractor) {
        errno = ENOSYS;
        return -1;
    }
    struct candidate c;
    int shared = eligible(archive, entry, bytes, size, caller, &c);
    if (shared && c.crc_known) {
        int warm = map_verified(&c, bytes, size);
        if (warm > 0)
            return 0;
        if (warm < 0)
            return -1;
    }
    int32_t result = original_extractor(archive, entry, bytes, size);
    int saved_errno = errno;
    if (result == 0 && shared) {
        result = share_mapping(&c, archive, entry, bytes, size);
        if (result != 0)
            return result;
    }
    errno = saved_errno;
    return result;
}
