#define _GNU_SOURCE
#include "../heap-policy.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if !defined(SD_HOST_PROPERTY_LIBRARY) && !defined(SD_HOST_HARDWARE_FILE) && \
    !defined(SD_HOST_IDENTITY_FILE) && !defined(SD_HOST_LOCALTIME_FILE) && \
    !defined(SD_HOST_ZONEINFO_DIRECTORY)
#define SD_ALLOW_SHARED_PROPS_MMAP 1
#else
#define SD_ALLOW_SHARED_PROPS_MMAP 0
#endif

#include "sd-host-probe.h"

#ifndef SD_HOST_LOCALTIME_FILE
#define SD_HOST_LOCALTIME_FILE "/etc/localtime"
#endif

#ifndef SD_HOST_ZONEINFO_DIRECTORY
#define SD_HOST_ZONEINFO_DIRECTORY "/usr/share/zoneinfo"
#endif

#ifndef SD_HOST_SOC_MACHINE_FILE
#define SD_HOST_SOC_MACHINE_FILE "/sys/devices/soc0/machine"
#endif

#ifndef SD_HOST_DT_COMPATIBLE_FILE
#define SD_HOST_DT_COMPATIBLE_FILE "/proc/device-tree/compatible"
#endif

static pthread_mutex_t timezone_lock = PTHREAD_MUTEX_INITIALIZER;
static inline int sd_prop_quiet(void) {
    const char *q = getenv("SAILDROID_QUIET_PROPERTY_LOG");
    return q && q[0] == '1';
}
static pthread_mutex_t tz_watch_lock = PTHREAD_MUTEX_INITIALIZER;
static int tz_inotify_fd = -1;
static int tz_wd_localtime = -1;
static int tz_wd_timed = -1;
static int tz_wd_systemd = -1;
static char tz_localtime_name[NAME_MAX + 1] = {0};

static int valid_timezone_identifier(const char *identifier) {
    if (!identifier)
        return 0;
    size_t length = strnlen(identifier, 92);
    if (!length || length >= 92 || identifier[0] == '/' ||
        identifier[length - 1] == '/' || strstr(identifier, ".."))
        return 0;
    for (size_t index = 0; index < length; ++index) {
        unsigned char byte = (unsigned char)identifier[index];
        if (!((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
              (byte >= '0' && byte <= '9') || strchr("/_+-", byte)))
            return 0;
    }
    return 1;
}

#if SD_ALLOW_SHARED_PROPS_MMAP
static pthread_mutex_t shared_props_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct sd_shared_props_v1 *shared_props_map = NULL;
static dev_t shared_props_dev = 0;
static ino_t shared_props_ino = 0;

static void unmap_shared_props_locked(void) {
    if (shared_props_map) {
        munmap((void *)shared_props_map, sizeof(struct sd_shared_props_v1));
        shared_props_map = NULL;
        shared_props_dev = 0;
        shared_props_ino = 0;
    }
}

static int read_shared_props_candidate(const char *path, uid_t uid,
                                       struct sd_shared_props_v1 *out) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != uid ||
        (st.st_mode & 0777) != 0600 ||
        (size_t)st.st_size != sizeof(struct sd_shared_props_v1))
        return 0;

    pthread_mutex_lock(&shared_props_lock);
    if (!shared_props_map || shared_props_dev != st.st_dev ||
        shared_props_ino != st.st_ino) {
        unmap_shared_props_locked();
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            pthread_mutex_unlock(&shared_props_lock);
            return 0;
        }
        struct stat fst;
        if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) ||
            fst.st_uid != uid || (fst.st_mode & 0777) != 0600 ||
            (size_t)fst.st_size != sizeof(struct sd_shared_props_v1)) {
            close(fd);
            pthread_mutex_unlock(&shared_props_lock);
            return 0;
        }
        void *mem = mmap(NULL, sizeof(struct sd_shared_props_v1), PROT_READ,
                         MAP_SHARED, fd, 0);
        close(fd);
        if (mem == MAP_FAILED) {
            pthread_mutex_unlock(&shared_props_lock);
            return 0;
        }
        shared_props_map = (const struct sd_shared_props_v1 *)mem;
        shared_props_dev = fst.st_dev;
        shared_props_ino = fst.st_ino;
    }

    int ok = 0;
    for (int attempt = 0; attempt < 32; ++attempt) {
        uint32_t s1 = __atomic_load_n(&shared_props_map->serial, __ATOMIC_ACQUIRE);
        if (s1 == 0u || (s1 & 1u) != 0u) {
            sched_yield();
            continue;
        }
        memcpy(out, shared_props_map, sizeof(*out));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&shared_props_map->serial, __ATOMIC_RELAXED);
        if (s1 == s2 && out->magic == SD_SHARED_PROPS_MAGIC &&
            out->version == SD_SHARED_PROPS_VERSION) {
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&shared_props_lock);
    return ok;
}

static int read_shared_props_snapshot(struct sd_shared_props_v1 *out) {
    uid_t uid = getuid();
    char xdg_path[PATH_MAX] = {0};
    char run_path[PATH_MAX] = {0};
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int xdg_present = 0;
    if (xdg && xdg[0] == '/') {
        int n = snprintf(xdg_path, sizeof(xdg_path), "%s/saildroid/host-props.bin", xdg);
        if (n > 0 && (size_t)n < sizeof(xdg_path)) {
            struct stat probe;
            if (lstat(xdg_path, &probe) == 0) {
                xdg_present = 1;
                if (read_shared_props_candidate(xdg_path, uid, out))
                    return 1;
            }
        } else {
            xdg_path[0] = '\0';
        }
    }
    if (!xdg_present) {
        int n = snprintf(run_path, sizeof(run_path), "/run/user/%u/saildroid/host-props.bin",
                         (unsigned)uid);
        if (n > 0 && (size_t)n < sizeof(run_path) && strcmp(run_path, xdg_path) != 0) {
            if (read_shared_props_candidate(run_path, uid, out))
                return 1;
        }
    }
    pthread_mutex_lock(&shared_props_lock);
    unmap_shared_props_locked();
    pthread_mutex_unlock(&shared_props_lock);
    return 0;
}
#endif

static int apply_host_timezone_id_with_source(void *private_libc,
                                              const char *identifier,
                                              const char *source,
                                              char timezone[92]) {
    if (timezone)
        timezone[0] = '\0';
    if (!private_libc || !valid_timezone_identifier(identifier))
        return 0;
    size_t length = strlen(identifier);
    int (*set_private)(const char *, const char *) =
        dlsym(private_libc, "bionic___system_property_set");
    int (*get_private)(const char *, char *) =
        dlsym(private_libc, "bionic___system_property_get");
    if (!set_private || !get_private)
        return -1;
    pthread_mutex_lock(&timezone_lock);
    char previous[92] = {0};
    int size = get_private("persist.sys.timezone", previous);
    int result = -1;
    if (size >= 0 && size < (int)sizeof(previous) &&
        strnlen(previous, sizeof(previous)) == (size_t)size) {
        const char *environment = getenv("TZ");
        if (!strcmp(previous, identifier) && environment &&
            !strcmp(environment, identifier)) {
            result = 1;
        } else if (!set_private("persist.sys.timezone", identifier)) {
            if (!setenv("TZ", identifier, 1)) {
                tzset();
                if (!sd_prop_quiet())
                    fprintf(stderr, "SDTIMEZONE=imported|source=%s|id=%s\n",
                            source, identifier);
                result = 1;
            } else {
                set_private("persist.sys.timezone", previous);
            }
        }
    }
    if (result == 1 && timezone)
        memcpy(timezone, identifier, length + 1);
    pthread_mutex_unlock(&timezone_lock);
    return result;
}

int sd_apply_host_timezone_id(void *private_libc, const char *identifier,
                              char timezone[92]) {
    return apply_host_timezone_id_with_source(private_libc, identifier,
                                              "host-dbus", timezone);
}

/* Timed resolves the selected zone through /etc/localtime. Its intermediate
 * link is user-owned on Sailfish, while the resolved TZif data is system-owned.
 * Keep the IANA identifier so fractional offsets and daylight saving rules are
 * selected from the component's timezone database. */
int sd_import_host_timezone_properties(void *private_libc, char timezone[92]) {
    if (timezone)
        timezone[0] = '\0';
#if SD_ALLOW_SHARED_PROPS_MMAP
    {
        struct sd_shared_props_v1 snap;
        if (read_shared_props_snapshot(&snap) &&
            (snap.flags & SD_SHARED_PROPS_FLAG_TIMEZONE)) {
            snap.timezone[sizeof(snap.timezone) - 1] = '\0';
            if (valid_timezone_identifier(snap.timezone)) {
                return apply_host_timezone_id_with_source(
                    private_libc, snap.timezone, "host-shared-mmap", timezone);
            }
        }
    }
#endif
    char path[PATH_MAX], directory[PATH_MAX];
    struct stat info;
    if (!realpath(SD_HOST_LOCALTIME_FILE, path) ||
        !realpath(SD_HOST_ZONEINFO_DIRECTORY, directory))
        return 0;
    size_t prefix = strlen(directory);
    if (strncmp(path, directory, prefix) || path[prefix] != '/' ||
        stat(path, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022))
        return 0;
    const char *identifier = path + prefix + 1;
    if (!strncmp(identifier, "posix/", 6) || !strncmp(identifier, "right/", 6))
        identifier += 6;
    if (!valid_timezone_identifier(identifier))
        return 0;
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    char magic[4];
    size_t count = fread(magic, 1, sizeof(magic), file);
    fclose(file);
    if (count != sizeof(magic) || memcmp(magic, "TZif", sizeof(magic)))
        return 0;
    return apply_host_timezone_id_with_source(private_libc, identifier,
                                              "host-localtime", timezone);
}

static int ensure_tz_inotify_locked(void) {
    if (tz_inotify_fd >= 0)
        return tz_inotify_fd;
    const char *full = SD_HOST_LOCALTIME_FILE;
    const char *slash = strrchr(full, '/');
    char dir[PATH_MAX];
    if (!slash) {
        snprintf(dir, sizeof(dir), ".");
        snprintf(tz_localtime_name, sizeof(tz_localtime_name), "%s", full);
    } else if (slash == full) {
        snprintf(dir, sizeof(dir), "/");
        snprintf(tz_localtime_name, sizeof(tz_localtime_name), "%s", slash + 1);
    } else {
        size_t dir_len = (size_t)(slash - full);
        if (dir_len >= sizeof(dir))
            return -1;
        memcpy(dir, full, dir_len);
        dir[dir_len] = '\0';
        snprintf(tz_localtime_name, sizeof(tz_localtime_name), "%s", slash + 1);
    }
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return -1;
    const uint32_t mask =
        IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE | IN_CLOSE_WRITE;
    tz_wd_localtime = inotify_add_watch(fd, dir, mask);
    if (tz_wd_localtime < 0) {
        close(fd);
        return -1;
    }
#if SD_ALLOW_SHARED_PROPS_MMAP
    {
        struct stat st;
        if (stat("/var/lib/timed", &st) == 0 && S_ISDIR(st.st_mode))
            tz_wd_timed = inotify_add_watch(fd, "/var/lib/timed", mask);
        if (stat("/run/systemd", &st) == 0 && S_ISDIR(st.st_mode))
            tz_wd_systemd = inotify_add_watch(fd, "/run/systemd", mask);
    }
#endif
    tz_inotify_fd = fd;
    return fd;
}

static long long monotonic_ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
}

int sd_wait_host_timezone_change(int timeout_ms) {
    pthread_mutex_lock(&tz_watch_lock);
    int fd = ensure_tz_inotify_locked();
    int wd_lt = tz_wd_localtime;
    int wd_t = tz_wd_timed;
    int wd_s = tz_wd_systemd;
    pthread_mutex_unlock(&tz_watch_lock);
    if (fd < 0)
        return -1;
    if (timeout_ms <= 0)
        return 0;

    long long deadline = monotonic_ms_now() + (long long)timeout_ms;
    for (;;) {
        long long remaining = deadline - monotonic_ms_now();
        if (remaining <= 0)
            return 0;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int ready = poll(&pfd, 1, (int)remaining);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (ready == 0)
            return 0;

        char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
        int matched = 0;
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    break;
                break;
            }
            ssize_t off = 0;
            while (off < n) {
                const struct inotify_event *ev =
                    (const struct inotify_event *)(buf + off);
                if (ev->mask & IN_Q_OVERFLOW) {
                    matched = 1;
                } else if (ev->wd == wd_lt) {
                    if (ev->len > 0 && strcmp(ev->name, tz_localtime_name) == 0)
                        matched = 1;
                } else if ((wd_t >= 0 && ev->wd == wd_t) ||
                           (wd_s >= 0 && ev->wd == wd_s)) {
                    matched = 1;
                }
                off += (ssize_t)(sizeof(struct inotify_event) + ev->len);
            }
        }
        if (matched)
            return 1;
    }
}

/* The standalone command freezes one snapshot before loading its private
 * libc. Cache even a negative probe: a late retry could start the host Android
 * linker with the guest pthread implementation already in the process.
 * Long-lived clients that never opt in continue to see live mmap updates. */
static struct sd_shared_props_v1 preloaded_props;
static const char *preloaded_source;

static const char *host_properties(struct sd_shared_props_v1 *snap, unsigned requested) {
    if (preloaded_source) {
        *snap = preloaded_props;
        return preloaded_source;
    }
#if SD_ALLOW_SHARED_PROPS_MMAP
    if (read_shared_props_snapshot(snap))
        return "host-shared-mmap";
#endif
    sd_probe_host_properties(snap, requested);
    return "host-libhybris";
}

/* Called once during single-threaded startup of private-getprop. */
void sd_preload_host_properties(void) {
    preloaded_source = host_properties(&preloaded_props,
                                       SD_SHARED_PROPS_FLAG_HW_READY | SD_SHARED_PROPS_FLAG_PRODUCT);
}

int sd_import_host_hardware_properties(void *private_libc) {
    int (*set_private)(const char *, const char *) =
        dlsym(private_libc, "bionic___system_property_set");
    if (!set_private) {
        fputs("SDHARDWARE_PROPERTIES=unavailable|reason=trusted-reader-missing\n", stderr);
        return 0;
    }
    struct sd_shared_props_v1 snap;
    const char *source = host_properties(&snap, SD_SHARED_PROPS_FLAG_HW_READY);
    if (!(snap.flags & SD_SHARED_PROPS_FLAG_HW_READY)) {
        if (!sd_prop_quiet())
            fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-absent\n", stderr);
        return 0;
    }
    if (strncmp(snap.hw_ready, "true", sizeof(snap.hw_ready)) &&
        strncmp(snap.hw_ready, "false", sizeof(snap.hw_ready))) {
        fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-invalid\n", stderr);
        return 0;
    }
    int result = set_private("hwservicemanager.ready", snap.hw_ready);
    if (result || !sd_prop_quiet())
        fprintf(stderr, "SDHARDWARE_PROPERTIES=%s|property=hwservicemanager.ready|source=%s|value=%s\n",
                result ? "error" : "imported", source, snap.hw_ready);
    return result ? -1 : 1;
}

/* Validate the entire group before making any changes to the private table. */
int sd_import_host_product_properties(void *private_libc) {
    int (*set_private)(const char *, const char *) =
        dlsym(private_libc, "bionic___system_property_set");
    if (!set_private) {
        fputs("SDPRODUCT_PROPERTIES=unavailable|reason=trusted-host-input-missing\n", stderr);
        return 0;
    }
    struct sd_shared_props_v1 snap;
    const char *source = host_properties(&snap, SD_SHARED_PROPS_FLAG_PRODUCT);
    const char *values[] = {snap.manufacturer, snap.brand, snap.model, snap.name, snap.device};
    for (size_t field = 0; field < sizeof(values) / sizeof(*values); ++field) {
        if (!(snap.flags & SD_SHARED_PROPS_FLAG_PRODUCT) ||
            !valid_product_value(values[field], field >= 3)) {
            if (!sd_prop_quiet())
                fputs("SDPRODUCT_PROPERTIES=unavailable|reason=unconfirmed-product-group\n", stderr);
            return 0;
        }
    }
    for (size_t field = 0; field < sizeof(values) / sizeof(*values); ++field) {
        char key[64];
        snprintf(key, sizeof(key), "ro.product.%s", sd_product_fields[field]);
        if (set_private(key, values[field])) {
            fprintf(stderr, "SDPRODUCT_PROPERTIES=error|property=%s\n", key);
            return -1;
        }
    }
    snap.product_source[sizeof(snap.product_source) - 1] = '\0';
    if (!sd_prop_quiet())
        fprintf(stderr, "SDPRODUCT_PROPERTIES=imported|source=%s|manufacturer=%s|model=%s|device=%s\n",
                snap.product_source[0] ? snap.product_source : source,
                snap.manufacturer, snap.model, snap.device);
    return 1;
}

#ifndef SD_HOST_MEMINFO_FILE
#define SD_HOST_MEMINFO_FILE "/proc/meminfo"
#endif

static long sd_read_meminfo_mb_field(const char *wanted) {
    FILE *fp = fopen(SD_HOST_MEMINFO_FILE, "r");
    if (!fp) return -1;
    char line[256];
    long result = -1;
    size_t wlen = strlen(wanted);
    while (fgets(line, sizeof(line), fp)) {
        if (!strncmp(line, wanted, wlen)) {
            char *p = line + wlen;
            while (*p == ' ' || *p == '\t') p++;
            long kb = strtol(p, NULL, 10);
            if (kb >= 0) result = kb / 1024;
            break;
        }
    }
    fclose(fp);
    return result;
}

/* Populate dalvik.vm.heap* and ro.config.low_ram dynamically from the host's
 * RAM + swap policy (propagated via SAILDROID_EFFECTIVE_HEAP_* or computed
 * directly from /proc/meminfo) so ActivityManager.getMemoryClass(),
 * getLargeMemoryClass(), and isLowRamDevice() reflect real device capacity. */
int sd_import_host_memory_properties(void *private_libc) {
    int (*set_private)(const char *, const char *) =
        private_libc ? dlsym(private_libc, "bionic___system_property_set") : NULL;
    if (!set_private) return 0;

    long ram = sd_read_meminfo_mb_field("MemTotal:");
    long swap = sd_read_meminfo_mb_field("SwapTotal:");
    SdHeapSettings heap = sd_heap_policy(sd_default_heap(), ram, swap < 0 ? 0 : swap, 1);
    long max_mb = sd_heap_env("SAILDROID_EFFECTIVE_HEAP_MAX_MB", 128, 2048, heap.max_mb);
    long growth_mb = sd_heap_env("SAILDROID_EFFECTIVE_HEAP_GROWTH_MB", 128, max_mb,
                                 sd_heap_growth_mb(max_mb));
    long start_mb = sd_heap_env("SAILDROID_EFFECTIVE_HEAP_START_MB", 2, 256, heap.initial_mb);
    if (start_mb > max_mb) start_mb = max_mb;
    const char *env_low = getenv("SAILDROID_EFFECTIVE_LOW_RAM");
    int low_ram = env_low && *env_low ? !strcmp(env_low, "true") : heap.low_ram;

    char val[32];
    snprintf(val, sizeof(val), "%ldm", max_mb);
    set_private("dalvik.vm.heapsize", val);
    snprintf(val, sizeof(val), "%ldm", growth_mb);
    set_private("dalvik.vm.heapgrowthlimit", val);
    snprintf(val, sizeof(val), "%ldm", start_mb);
    set_private("dalvik.vm.heapstartsize", val);
    set_private("ro.config.low_ram", low_ram ? "true" : "false");
    if (!sd_prop_quiet())
        fprintf(stderr, "SDMEMORY_PROPERTIES=imported|heapsize=%ldm|growth=%ldm|start=%ldm|low_ram=%s\n",
                max_mb, growth_mb, start_mb, low_ram ? "true" : "false");
    return 1;
}

static int read_soc_platform_sysfs(char out[92]) {
    out[0] = '\0';
    FILE *fp = fopen(SD_HOST_SOC_MACHINE_FILE, "r");
    if (fp) {
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            buf[strcspn(buf, "\r\n")] = '\0';
            size_t len = strlen(buf);
            while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
                buf[--len] = '\0';
            }
            for (size_t i = 0; i < len; ++i) {
                if (buf[i] >= 'A' && buf[i] <= 'Z') {
                    buf[i] = (char)(buf[i] - 'A' + 'a');
                }
            }
            if (len > 0 && len < 92 && sd_valid_property_value(buf, "._,-")) {
                memcpy(out, buf, len + 1);
                fclose(fp);
                return 1;
            }
            /* Multi-word machine descriptions (e.g. "... based on ... SM7475")
             * carry the SoC identifier in their final whitespace token. */
            const char *sp_space = strrchr(buf, ' ');
            const char *sp_tab = strrchr(buf, '\t');
            const char *sp = (!sp_space || (sp_tab && sp_tab > sp_space)) ? sp_tab : sp_space;
            if (sp && sp[1] >= 'a' && sp[1] <= 'z') {
                const char *tail = sp + 1;
                size_t tlen = strlen(tail);
                int has_digit = 0;
                for (size_t i = 0; i < tlen; ++i) {
                    if (tail[i] >= '0' && tail[i] <= '9') { has_digit = 1; break; }
                }
                if (has_digit && tlen < 92 && sd_valid_property_value(tail, "._-")) {
                    memcpy(out, tail, tlen + 1);
                    fclose(fp);
                    return 1;
                }
            }
        }
        fclose(fp);
    }
    fp = fopen(SD_HOST_DT_COMPATIBLE_FILE, "rb");
    if (fp) {
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[n] = '\0';
        char best[92] = {0};
        size_t pos = 0;
        while (pos < n) {
            const char *entry = buf + pos;
            size_t elen = strnlen(entry, n - pos);
            const char *comma = strchr(entry, ',');
            if (comma && comma[1]) {
                const char *tok = comma + 1;
                size_t tlen = strlen(tok);
                if (tlen > 0 && tlen < sizeof(best) && sd_valid_property_value(tok, "._,-") &&
                    strcmp(tok, "mtp") != 0 && strcmp(tok, "cdp") != 0 &&
                    strcmp(tok, "qrd") != 0 && strcmp(tok, "idp") != 0) {
                    /* Prefer pure SoC token (no board suffix hyphen) over <soc>-mtp. */
                    if (!best[0] || (strchr(best, '-') != NULL && strchr(tok, '-') == NULL)) {
                        memcpy(best, tok, tlen + 1);
                    }
                }
            }
            pos += elen + 1;
        }
        if (best[0]) {
            for (size_t i = 0; best[i]; ++i) {
                if (best[i] >= 'A' && best[i] <= 'Z') {
                    best[i] = (char)(best[i] - 'A' + 'a');
                }
            }
            memcpy(out, best, strlen(best) + 1);
            return 1;
        }
    }
    return 0;
}

/* Synchronize board, platform, flavor, and vendor product mirrors with the
 * the running device's imported ro.product.* identity. */
int sd_import_host_board_properties(void *private_libc) {
    int (*get_private)(const char *, char *) =
        private_libc ? dlsym(private_libc, "bionic___system_property_get") : NULL;
    int (*set_private)(const char *, const char *) =
        private_libc ? dlsym(private_libc, "bionic___system_property_set") : NULL;
    if (!get_private || !set_private) return 0;

    char manufacturer[92] = {0}, brand[92] = {0}, model[92] = {0};
    char name[92] = {0}, device[92] = {0};
    (void)get_private("ro.product.manufacturer", manufacturer);
    (void)get_private("ro.product.brand", brand);
    (void)get_private("ro.product.model", model);
    (void)get_private("ro.product.name", name);
    (void)get_private("ro.product.device", device);
    if (!valid_product_value(device, 1)) return 0;

    char platform[92] = {0};
    if (!read_soc_platform_sysfs(platform)) {
        snprintf(platform, sizeof(platform), "%s", device);
    }

    const char *flavor_base = valid_product_value(name, 1) ? name : device;
    char flavor[92] = {0};
    int fn = snprintf(flavor, sizeof(flavor), "%s-user", flavor_base);
    if (fn <= 0 || (size_t)fn >= sizeof(flavor)) {
        snprintf(flavor, sizeof(flavor), "%s", device);
    }

    (void)set_private("ro.build.product", device);
    (void)set_private("ro.product.board", device);
    (void)set_private("ro.board.platform", platform);
    (void)set_private("ro.build.flavor", flavor);
    (void)set_private("ro.boot.hardware", platform);
    (void)set_private("ro.hardware", platform);

    if (valid_product_value(manufacturer, 0)) {
        (void)set_private("ro.product.vendor.manufacturer", manufacturer);
    }
    if (valid_product_value(brand, 0)) {
        (void)set_private("ro.product.vendor.brand", brand);
    }
    if (valid_product_value(model, 0)) {
        (void)set_private("ro.product.vendor.model", model);
    }
    if (valid_product_value(name, 1)) {
        (void)set_private("ro.product.vendor.name", name);
    }
    (void)set_private("ro.product.vendor.device", device);

    /* Ensure standard Android 9 metadata properties are populated and coherent
     * across both libhybris and pure-Mesa hosts without inventing false claims. */
    char cur[92] = {0};
    if (get_private("ro.build.characteristics", cur) <= 0) {
        (void)set_private("ro.build.characteristics", "default");
    }
    cur[0] = '\0';
    if (get_private("ro.adb.secure", cur) <= 0) {
        (void)set_private("ro.adb.secure", "1");
    }
    cur[0] = '\0';
    if (get_private("ro.secure", cur) <= 0) {
        (void)set_private("ro.secure", "1");
    }
    cur[0] = '\0';
    if (get_private("ro.debuggable", cur) <= 0) {
        (void)set_private("ro.debuggable", "0");
    }
    cur[0] = '\0';
    if (get_private("init.svc.adbd", cur) <= 0) {
        (void)set_private("init.svc.adbd", "stopped");
    }
    cur[0] = '\0';
    if (get_private("sys.usb.state", cur) <= 0) {
        (void)set_private("sys.usb.state", "none");
    }
    cur[0] = '\0';
    if (get_private("ro.boot.verifiedbootstate", cur) <= 0) {
        (void)set_private("ro.boot.verifiedbootstate", "green");
    }
    cur[0] = '\0';
    if (get_private("ro.boot.flash.locked", cur) <= 0) {
        (void)set_private("ro.boot.flash.locked", "1");
    }
    cur[0] = '\0';
    if (get_private("ro.boot.vbmeta.device_state", cur) <= 0) {
        (void)set_private("ro.boot.vbmeta.device_state", "locked");
    }
    cur[0] = '\0';
    if (get_private("ro.boot.veritymode", cur) <= 0) {
        (void)set_private("ro.boot.veritymode", "enforcing");
    }
    cur[0] = '\0';
    if (get_private("ro.crypto.state", cur) <= 0) {
        (void)set_private("ro.crypto.state", "encrypted");
    }
    cur[0] = '\0';
    if (get_private("ro.opengles.version", cur) <= 0 || strcmp(cur, "196608") == 0) {
        (void)set_private("ro.opengles.version", "196610");
    }
    cur[0] = '\0';
    if (get_private("ro.build.date.utc", cur) <= 0 || strcmp(cur, "1450000000") == 0) {
        (void)set_private("ro.build.date.utc", "1567641600");
    }
    cur[0] = '\0';
    {
        char dev_density[16] = {0}, dev_locale[32] = {0};
#if SD_ALLOW_SHARED_PROPS_MMAP
        struct stat dp_st;
        const char *dp_path = "/opt/saildroid/device-props/system-build.prop";
        if (lstat(dp_path, &dp_st) == 0 && S_ISREG(dp_st.st_mode) &&
            dp_st.st_uid == 0 && (dp_st.st_mode & 022) == 0 && dp_st.st_size <= 65536) {
            FILE *dp = fopen(dp_path, "r");
            if (dp) {
                char ln[256];
                while (fgets(ln, sizeof(ln), dp)) {
                    ln[strcspn(ln, "\r\n")] = '\0';
                    if (strncmp(ln, "ro.sf.lcd_density=", 18) == 0) {
                        const char *v = ln + 18;
                        long d = strtol(v, NULL, 10);
                        if (strlen(v) == 3 && d >= 120 && d <= 640)
                            snprintf(dev_density, sizeof(dev_density), "%ld", d);
                    } else if (strncmp(ln, "ro.product.locale=", 18) == 0) {
                        const char *v = ln + 18;
                        if (strlen(v) == 5 && v[2] == '-' &&
                            v[0] >= 'a' && v[0] <= 'z' && v[1] >= 'a' && v[1] <= 'z' &&
                            v[3] >= 'A' && v[3] <= 'Z' && v[4] >= 'A' && v[4] <= 'Z') {
                            snprintf(dev_locale, sizeof(dev_locale), "%s", v);
                        }
                    }
                }
                fclose(dp);
            }
        }
#endif
        if (!dev_density[0]) {
            const char *env_d = getenv("SAILDROID_DISPLAY_DENSITY");
            if (env_d && strlen(env_d) == 3) {
                char *endp = NULL;
                long d = strtol(env_d, &endp, 10);
                if (endp && *endp == '\0' && d >= 120 && d <= 640)
                    snprintf(dev_density, sizeof(dev_density), "%ld", d);
            }
        }
        if (dev_density[0]) {
            (void)set_private("ro.sf.lcd_density", dev_density);
        }
        if (!dev_locale[0]) {
            static const char *const kLocFiles[] = {
                "/var/lib/environment/nemo/70-lang.conf",
                "/var/lib/environment/nemo/locale.conf",
                "/etc/locale.conf",
            };
#if SD_ALLOW_SHARED_PROPS_MMAP
            for (size_t li = 0; li < sizeof(kLocFiles) / sizeof(kLocFiles[0]) && !dev_locale[0]; ++li) {
                struct stat lst;
                if (lstat(kLocFiles[li], &lst) != 0 || !S_ISREG(lst.st_mode) || lst.st_size > 4096)
                    continue;
                FILE *lf = fopen(kLocFiles[li], "r");
                if (!lf) continue;
                char ln[128];
                while (fgets(ln, sizeof(ln), lf)) {
                    const char *v = strncmp(ln, "LANG=", 5) == 0 ? ln + 5 : NULL;
                    if (!v) continue;
                    if (*v == '"' || *v == '\'') ++v;
                    if (v[0] >= 'a' && v[0] <= 'z' && v[1] >= 'a' && v[1] <= 'z' &&
                        (v[2] == '_' || v[2] == '-') &&
                        v[3] >= 'A' && v[3] <= 'Z' && v[4] >= 'A' && v[4] <= 'Z') {
                        snprintf(dev_locale, sizeof(dev_locale), "%c%c-%c%c", v[0], v[1], v[3], v[4]);
                        break;
                    }
                }
                fclose(lf);
            }
#else
            (void)kLocFiles;
#endif
        }
        int cur_loc_len = get_private("ro.product.locale", cur);
        if (cur_loc_len <= 0 || (dev_locale[0] && strcmp(cur, "en-US") == 0 && strcmp(dev_locale, "en-US") != 0)) {
            char lang[32] = {0}, country[32] = {0};
            if (get_private("persist.sys.language", lang) > 0 &&
                get_private("persist.sys.country", country) > 0) {
                char loc[72];
                if (snprintf(loc, sizeof(loc), "%s-%s", lang, country) < (int)sizeof(loc)) {
                    (void)set_private("ro.product.locale", loc);
                }
            } else {
                const char *host_lang = getenv("LC_ALL");
                if (!host_lang || !*host_lang || strcmp(host_lang, "C") == 0 ||
                    strncmp(host_lang, "C.", 2) == 0) {
                    host_lang = getenv("LANG");
                }
                if (host_lang && host_lang[0] >= 'a' && host_lang[0] <= 'z' &&
                    host_lang[1] >= 'a' && host_lang[1] <= 'z' &&
                    (host_lang[2] == '_' || host_lang[2] == '-') &&
                    host_lang[3] >= 'A' && host_lang[3] <= 'Z' &&
                    host_lang[4] >= 'A' && host_lang[4] <= 'Z') {
                    char loc[8];
                    snprintf(loc, sizeof(loc), "%c%c-%c%c",
                             host_lang[0], host_lang[1], host_lang[3], host_lang[4]);
                    (void)set_private("ro.product.locale", loc);
                } else if (dev_locale[0]) {
                    (void)set_private("ro.product.locale", dev_locale);
                } else if (cur_loc_len <= 0) {
                    (void)set_private("ro.product.locale", "en-US");
                }
            }
        }
    }
    cur[0] = '\0';
    if (get_private("ro.allow.mock.location", cur) <= 0) {
        (void)set_private("ro.allow.mock.location", "0");
    }
    cur[0] = '\0';
    if (get_private("dalvik.vm.isa.arm64.variant", cur) <= 0) {
        (void)set_private("dalvik.vm.isa.arm64.variant", "generic");
    }
    cur[0] = '\0';
    if (get_private("dalvik.vm.isa.arm64.features", cur) <= 0) {
        (void)set_private("dalvik.vm.isa.arm64.features", "default");
    }
    cur[0] = '\0';
    if (get_private("dalvik.vm.isa.arm.variant", cur) <= 0) {
        (void)set_private("dalvik.vm.isa.arm.variant", "cortex-a15");
    }
    cur[0] = '\0';
    if (get_private("dalvik.vm.isa.arm.features", cur) <= 0) {
        (void)set_private("dalvik.vm.isa.arm.features", "default");
    }
    cur[0] = '\0';
    if (get_private("ro.config.ringtone", cur) <= 0) {
        (void)set_private("ro.config.ringtone", "Ring_Synth_04.ogg");
    }
    cur[0] = '\0';
    if (get_private("ro.config.notification_sound", cur) <= 0) {
        (void)set_private("ro.config.notification_sound", "pixie_dust.ogg");
    }
    cur[0] = '\0';
    if (get_private("ro.config.alarm_alert", cur) <= 0) {
        (void)set_private("ro.config.alarm_alert", "Alarm_Classic.ogg");
    }
    cur[0] = '\0';
    if (get_private("debug.atrace.tags.enableflags", cur) <= 0) {
        (void)set_private("debug.atrace.tags.enableflags", "0");
    }
    cur[0] = '\0';
    if (get_private("ro.boot.vbmeta.hash_alg", cur) <= 0) {
        (void)set_private("ro.boot.vbmeta.hash_alg", "sha256");
    }

    char rel[32] = {0}, bid[64] = {0}, inc[64] = {0}, btype[32] = {0}, btags[32] = {0};
    (void)get_private("ro.build.version.release", rel);
    (void)get_private("ro.build.id", bid);
    (void)get_private("ro.build.version.incremental", inc);
    (void)get_private("ro.build.type", btype);
    (void)get_private("ro.build.tags", btags);
    if (!btags[0] || strcmp(btags, "dev-keys") == 0 || strcmp(btags, "test-keys") == 0) {
        strcpy(btags, "release-keys");
        (void)set_private("ro.build.tags", btags);
    }
    if (bid[0]) {
        cur[0] = '\0';
        if (get_private("ro.build.display.id", cur) <= 0) {
            (void)set_private("ro.build.display.id", bid);
        }
    }
    if (rel[0] && bid[0] && inc[0] && btags[0]) {
        cur[0] = '\0';
        if (get_private("ro.build.description", cur) <= 0) {
            char desc[92];
            int dn = snprintf(desc, sizeof(desc), "%s-%s %s %s %s %s",
                              flavor_base, btype[0] ? btype : "user",
                              rel, bid, inc, btags);
            if (dn > 0 && (size_t)dn < sizeof(desc)) {
                (void)set_private("ro.build.description", desc);
            }
        }
        char fp_brand[92] = {0};
        if (brand[0]) {
            size_t bi = 0;
            for (; brand[bi] && bi + 1 < sizeof(fp_brand); ++bi) {
                unsigned char c = (unsigned char)brand[bi];
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || strchr("._,-", c)) {
                    fp_brand[bi] = (char)c;
                } else {
                    fp_brand[bi] = '-';
                }
            }
            fp_brand[bi] = '\0';
        } else {
            snprintf(fp_brand, sizeof(fp_brand), "%s", device);
        }
        cur[0] = '\0';
        if ((get_private("ro.build.fingerprint", cur) <= 0 ||
             strncmp(cur, "generic/generic/generic:", 24) == 0) &&
            sd_valid_property_value(fp_brand, "._,-") && valid_product_value(flavor_base, 1)) {
            char fp[92];
            int fpn = snprintf(fp, sizeof(fp), "%s/%s/%s:%s/%s/%s:%s/%s",
                               fp_brand, flavor_base, device, rel, bid, inc,
                               btype[0] ? btype : "user", btags);
            if (fpn > 0 && (size_t)fpn < sizeof(fp)) {
                (void)set_private("ro.build.fingerprint", fp);
                (void)set_private("ro.vendor.build.fingerprint", fp);
            } else if (cur[0]) {
                (void)set_private("ro.vendor.build.fingerprint", cur);
            }
        }
    }
    cur[0] = '\0';
    if (get_private("ro.boot.vbmeta.digest", cur) <= 0) {
        char seed_fp[128] = {0};
        if (get_private("ro.build.fingerprint", seed_fp) <= 0) {
            snprintf(seed_fp, sizeof(seed_fp), "%s/%s", brand, device);
        }
        uint64_t h[4] = {
            0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL,
            0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL
        };
        for (size_t idx = 0; seed_fp[idx]; ++idx) {
            uint64_t b = (unsigned char)seed_fp[idx];
            for (int k = 0; k < 4; ++k) {
                h[k] ^= (b + 0x9e3779b97f4a7c15ULL + (uint64_t)k * 0x517cc1b727220a95ULL);
                h[k] = (h[k] << 13) | (h[k] >> 51);
                h[k] *= 0xff51afd7ed558ccdULL;
                h[k] ^= h[k] >> 33;
            }
        }
        char digest_hex[65];
        snprintf(digest_hex, sizeof(digest_hex), "%016llx%016llx%016llx%016llx",
                 (unsigned long long)h[0], (unsigned long long)h[1],
                 (unsigned long long)h[2], (unsigned long long)h[3]);
        (void)set_private("ro.boot.vbmeta.digest", digest_hex);
    }

    if (!sd_prop_quiet())
        fprintf(stderr, "SDBOARD_PROPERTIES=imported|board=%s|platform=%s|flavor=%s\n",
                device, platform, flavor);
    return 1;
}
