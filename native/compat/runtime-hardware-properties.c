#define _GNU_SOURCE
#include "sd-shared-props.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if !defined(SD_HOST_PROPERTY_LIBRARY) && !defined(SD_HOST_HARDWARE_FILE) && \
    !defined(SD_HOST_LOCALTIME_FILE) && !defined(SD_HOST_ZONEINFO_DIRECTORY)
#define SD_ALLOW_SHARED_PROPS_MMAP 1
#else
#define SD_ALLOW_SHARED_PROPS_MMAP 0
#endif

#ifdef SD_HOST_PROPERTY_LIBRARY
#define SD_HAS_EXPLICIT_PROPERTY_LIBRARY 1
#else
#define SD_HAS_EXPLICIT_PROPERTY_LIBRARY 0
#endif

#ifndef SD_HOST_HARDWARE_FILE
#define SD_HOST_HARDWARE_FILE "/etc/hw-release"
#endif

#ifndef SD_HOST_LOCALTIME_FILE
#define SD_HOST_LOCALTIME_FILE "/etc/localtime"
#endif

#ifndef SD_HOST_ZONEINFO_DIRECTORY
#define SD_HOST_ZONEINFO_DIRECTORY "/usr/share/zoneinfo"
#endif

static pthread_mutex_t timezone_lock = PTHREAD_MUTEX_INITIALIZER;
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

static int valid_product_value(const char *value, int product_token) {
    size_t length = strnlen(value, 92);
    if (!length || length >= 92 || value[0] == ' ' || value[length - 1] == ' ')
        return 0;
    for (size_t index = 0; index < length; ++index) {
        unsigned char byte = (unsigned char)value[index];
        if (byte < 32 || byte == 127)
            return 0;
        if (product_token && !((byte >= 'A' && byte <= 'Z') ||
                               (byte >= 'a' && byte <= 'z') ||
                               (byte >= '0' && byte <= '9') ||
                               strchr("._,-", byte)))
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

static void *open_host_property_library(
    int (**get_host_out)(const char *, char *, const char *),
    int *trusted_reader_found) {
    *get_host_out = NULL;
    *trusted_reader_found = 0;
#if SD_HAS_EXPLICIT_PROPERTY_LIBRARY
    const char *const single[] = {SD_HOST_PROPERTY_LIBRARY, NULL};
    const char *const *candidates = single;
#else
    const char *const *candidates = sd_hybris_library_candidates();
#endif
    for (size_t i = 0; candidates[i]; ++i) {
        struct stat info;
        if (stat(candidates[i], &info) || !S_ISREG(info.st_mode) ||
            info.st_uid != 0 || (info.st_mode & 022))
            continue;
        *trusted_reader_found = 1;
        void *library = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (!library)
            continue;
        int (*get_host)(const char *, char *, const char *) =
            dlsym(library, "my_property_get");
        if (get_host) {
            *get_host_out = get_host;
            return library;
        }
        dlclose(library);
    }
    return NULL;
}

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

/* The component's Android properties describe its private userland. Hardware
 * service readiness belongs to the running phone, rather than build.prop.
 * Import only this non-secret, read-only host fact through host-props.bin mmap
 * or libhybris's native property reader. The setter handle is the private
 * translator's property table; no host property setter or external command is
 * used. */
int sd_import_host_hardware_properties(void *private_libc) {
    int (*set_private)(const char *, const char *) =
        dlsym(private_libc, "bionic___system_property_set");
    if (!set_private) {
        fputs("SDHARDWARE_PROPERTIES=unavailable|reason=trusted-reader-missing\n", stderr);
        return 0;
    }
#if SD_ALLOW_SHARED_PROPS_MMAP
    {
        struct sd_shared_props_v1 snap;
        if (read_shared_props_snapshot(&snap)) {
            const char *key = "hwservicemanager.ready";
            if (!(snap.flags & SD_SHARED_PROPS_FLAG_HW_READY)) {
                fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-absent\n", stderr);
                return 0;
            }
            snap.hw_ready[sizeof(snap.hw_ready) - 1] = '\0';
            if (strcmp(snap.hw_ready, "true") && strcmp(snap.hw_ready, "false")) {
                fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-invalid\n", stderr);
                return 0;
            }
            int result = set_private(key, snap.hw_ready);
            fprintf(stderr, "SDHARDWARE_PROPERTIES=%s|property=%s|source=host-shared-mmap|value=%s\n",
                    result ? "error" : "imported", key, snap.hw_ready);
            return result ? -1 : 1;
        }
    }
#endif
    int (*get_host)(const char *, char *, const char *) = NULL;
    int trusted_reader_found = 0;
    void *library = open_host_property_library(&get_host, &trusted_reader_found);
    if (!library || !get_host) {
        fprintf(stderr, "SDHARDWARE_PROPERTIES=unavailable|reason=%s\n",
                trusted_reader_found ? "host-reader-missing" : "trusted-reader-missing");
        if (library) dlclose(library);
        return 0;
    }
    const char *key = "hwservicemanager.ready";
    char value[92] = {0};
    int count = get_host(key, value, "");
    if (count <= 0 || count >= (int)sizeof(value) ||
        strnlen(value, sizeof(value)) != (size_t)count) {
        fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-absent\n", stderr);
        dlclose(library);
        return 0;
    }
    if (strcmp(value, "true") && strcmp(value, "false")) {
        fputs("SDHARDWARE_PROPERTIES=unavailable|reason=host-value-invalid\n", stderr);
        dlclose(library);
        return 0;
    }
    int result = set_private(key, value);
    fprintf(stderr, "SDHARDWARE_PROPERTIES=%s|property=%s|source=host-libhybris|value=%s\n",
            result ? "error" : "imported", key, value);
    dlclose(library);
    return result ? -1 : 1;
}

static int read_hardware_device(char device[92]) {
    struct stat info;
    if (stat(SD_HOST_HARDWARE_FILE, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022) || info.st_size > 16384)
        return 0;
    FILE *file = fopen(SD_HOST_HARDWARE_FILE, "r");
    if (!file)
        return 0;
    char line[512], identifier[92] = {0};
    int valid = 1;
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) {
            valid = 0;
            break;
        }
        char *separator = strchr(line, '=');
        if (!separator)
            continue;
        *separator = '\0';
        if (strcmp(line, "ID") && strcmp(line, "MER_HA_DEVICE"))
            continue;
        char *value = separator + 1;
        value[strcspn(value, "\r\n")] = '\0';
        size_t length = strlen(value);
        if (length >= 2 && ((value[0] == '"' && value[length - 1] == '"') ||
                            (value[0] == '\'' && value[length - 1] == '\''))) {
            value[length - 1] = '\0';
            ++value;
        }
        if (!valid_product_value(value, 1)) {
            valid = 0;
            break;
        }
        strcpy(!strcmp(line, "MER_HA_DEVICE") ? device : identifier, value);
    }
    valid = valid && !ferror(file);
    fclose(file);
    if (!device[0])
        strcpy(device, identifier);
    return valid && device[0];
}

#if !SD_HAS_EXPLICIT_PROPERTY_LIBRARY
static int read_hardware_release_fallback(char values[5][92]) {
    struct stat info;
    if (stat(SD_HOST_HARDWARE_FILE, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022) || info.st_size > 16384)
        return 0;
    FILE *file = fopen(SD_HOST_HARDWARE_FILE, "r");
    if (!file)
        return 0;
    char line[512];
    char id_val[92] = {0}, ha_val[92] = {0}, hw_name[92] = {0}, pretty[92] = {0};
    int valid = 1;
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) { valid = 0; break; }
        char *separator = strchr(line, '=');
        if (!separator) continue;
        *separator = '\0';
        char *value = separator + 1;
        value[strcspn(value, "\r\n")] = '\0';
        size_t length = strlen(value);
        if (length >= 2 && ((value[0] == '"' && value[length - 1] == '"') ||
                            (value[0] == '\'' && value[length - 1] == '\''))) {
            value[length - 1] = '\0';
            ++value;
        }
        if (!strcmp(line, "MER_HA_DEVICE")) {
            if (!valid_product_value(value, 1)) { valid = 0; break; }
            strcpy(ha_val, value);
        } else if (!strcmp(line, "ID")) {
            if (!valid_product_value(value, 1)) { valid = 0; break; }
            strcpy(id_val, value);
        } else if (!strcmp(line, "NAME")) {
            if (valid_product_value(value, 0)) strcpy(hw_name, value);
        } else if (!strcmp(line, "PRETTY_NAME")) {
            if (valid_product_value(value, 0)) strcpy(pretty, value);
        }
    }
    valid = valid && !ferror(file);
    fclose(file);
    const char *dev = ha_val[0] ? ha_val : id_val;
    if (!valid || !dev[0] || !hw_name[0])
        return 0;

    char mfg[92] = {0}, mdl[92] = {0};
    size_t name_len = strlen(hw_name);
    size_t pretty_len = strlen(pretty);
    if (pretty_len > 0 && name_len > pretty_len + 1 &&
        hw_name[name_len - pretty_len - 1] == ' ' &&
        !strcmp(hw_name + name_len - pretty_len, pretty)) {
        size_t prefix_len = name_len - pretty_len - 1;
        if (prefix_len < sizeof(mfg)) {
            memcpy(mfg, hw_name, prefix_len);
            mfg[prefix_len] = '\0';
            strcpy(mdl, pretty);
        }
    }
    if (!mfg[0]) {
        const char *space = strchr(hw_name, ' ');
        if (space && space > hw_name) {
            size_t prefix_len = (size_t)(space - hw_name);
            if (prefix_len < sizeof(mfg)) {
                memcpy(mfg, hw_name, prefix_len);
                mfg[prefix_len] = '\0';
            }
            strcpy(mdl, pretty[0] ? pretty : hw_name);
        } else {
            strcpy(mfg, hw_name);
            strcpy(mdl, pretty[0] ? pretty : hw_name);
        }
    }
    if (!valid_product_value(mfg, 0) || !valid_product_value(mdl, 0))
        return 0;
    strcpy(values[0], mfg);
    strcpy(values[1], mfg);
    strcpy(values[2], mdl);
    strcpy(values[3], dev);
    strcpy(values[4], dev);
    return 1;
}
#endif

/* Read one complete, adaptation-confirmed group before modifying the private
 * table. The application's Build and native SystemProperties then share the
 * current device's public identity, including sibling-image adaptations. */
int sd_import_host_product_properties(void *private_libc) {
    int (*set_private)(const char *, const char *) =
        dlsym(private_libc, "bionic___system_property_set");
    if (!set_private) {
        fputs("SDPRODUCT_PROPERTIES=unavailable|reason=trusted-host-input-missing\n", stderr);
        return 0;
    }
#if SD_ALLOW_SHARED_PROPS_MMAP
    {
        struct sd_shared_props_v1 snap;
        if (read_shared_props_snapshot(&snap)) {
            if (!(snap.flags & SD_SHARED_PROPS_FLAG_PRODUCT)) {
                fputs("SDPRODUCT_PROPERTIES=unavailable|reason=unconfirmed-product-group\n", stderr);
                return 0;
            }
            snap.product_source[sizeof(snap.product_source) - 1] = '\0';
            snap.manufacturer[sizeof(snap.manufacturer) - 1] = '\0';
            snap.brand[sizeof(snap.brand) - 1] = '\0';
            snap.model[sizeof(snap.model) - 1] = '\0';
            snap.name[sizeof(snap.name) - 1] = '\0';
            snap.device[sizeof(snap.device) - 1] = '\0';
            const char *fields[] = {"manufacturer", "brand", "model", "name", "device"};
            const char *values[] = {snap.manufacturer, snap.brand, snap.model,
                                    snap.name, snap.device};
            for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
                if (!valid_product_value(values[field], field >= 3)) {
                    fputs("SDPRODUCT_PROPERTIES=unavailable|reason=unconfirmed-product-group\n", stderr);
                    return 0;
                }
            }
            for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
                char key[64];
                snprintf(key, sizeof(key), "ro.product.%s", fields[field]);
                if (set_private(key, values[field])) {
                    fprintf(stderr, "SDPRODUCT_PROPERTIES=error|property=%s\n", key);
                    return -1;
                }
            }
            fprintf(stderr, "SDPRODUCT_PROPERTIES=imported|source=%s|manufacturer=%s|model=%s|device=%s\n",
                    snap.product_source[0] ? snap.product_source : "host-shared-mmap",
                    values[0], values[2], values[4]);
            return 1;
        }
    }
#endif
    char device[92] = {0};
    if (!read_hardware_device(device)) {
        fputs("SDPRODUCT_PROPERTIES=unavailable|reason=trusted-host-input-missing\n", stderr);
        return 0;
    }
    int (*get_host)(const char *, char *, const char *) = NULL;
    int trusted_reader_found = 0;
    void *library = open_host_property_library(&get_host, &trusted_reader_found);
    if (!library || !get_host) {
#if !SD_HAS_EXPLICIT_PROPERTY_LIBRARY
        const char *fields[] = {"manufacturer", "brand", "model", "name", "device"};
        char fallback_values[5][92] = {{0}};
        if (read_hardware_release_fallback(fallback_values)) {
            for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
                char key[64];
                snprintf(key, sizeof(key), "ro.product.%s", fields[field]);
                if (set_private(key, fallback_values[field])) {
                    fprintf(stderr, "SDPRODUCT_PROPERTIES=error|property=%s\n", key);
                    if (library) dlclose(library);
                    return -1;
                }
            }
            fprintf(stderr, "SDPRODUCT_PROPERTIES=imported|source=hw-release|manufacturer=%s|model=%s|device=%s\n",
                    fallback_values[0], fallback_values[2], fallback_values[4]);
            if (library) dlclose(library);
            return 1;
        }
#endif
        fprintf(stderr, "SDPRODUCT_PROPERTIES=unavailable|reason=%s\n",
                trusted_reader_found ? "host-reader-missing" : "trusted-host-input-missing");
        if (library) dlclose(library);
        return 0;
    }
    const char *fields[] = {"manufacturer", "brand", "model", "name", "device"};
    const char *groups[] = {"ro.product.vendor.", "ro.product."};
    char values[5][92] = {{0}};
    const char *selected = NULL;
    for (size_t group = 0; group < sizeof(groups) / sizeof(groups[0]); ++group) {
        int complete = 1;
        for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
            char key[64];
            snprintf(key, sizeof(key), "%s%s", groups[group], fields[field]);
            memset(values[field], 0, sizeof(values[field]));
            int count = get_host(key, values[field], "");
            if (count <= 0 || count >= (int)sizeof(values[field]) ||
                strnlen(values[field], sizeof(values[field])) != (size_t)count ||
                !valid_product_value(values[field], field >= 3)) {
                complete = 0;
                break;
            }
        }
        if (complete && !strcmp(values[4], device)) {
            selected = groups[group];
            break;
        }
    }
    if (!selected) {
        fputs("SDPRODUCT_PROPERTIES=unavailable|reason=unconfirmed-product-group\n", stderr);
        dlclose(library);
        return 0;
    }
    for (size_t field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
        char key[64];
        snprintf(key, sizeof(key), "ro.product.%s", fields[field]);
        if (set_private(key, values[field])) {
            fprintf(stderr, "SDPRODUCT_PROPERTIES=error|property=%s\n", key);
            dlclose(library);
            return -1;
        }
    }
    fprintf(stderr, "SDPRODUCT_PROPERTIES=imported|source=%s|manufacturer=%s|model=%s|device=%s\n",
            selected, values[0], values[2], values[4]);
    dlclose(library);
    return 1;
}

static long sd_read_meminfo_mb_field(const char *wanted) {
    FILE *fp = fopen("/proc/meminfo", "r");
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

    long max_mb = 0, growth_mb = 0, start_mb = 0;
    int low_ram = 0;
    const char *env_max = getenv("SAILDROID_EFFECTIVE_HEAP_MAX_MB");
    const char *env_growth = getenv("SAILDROID_EFFECTIVE_HEAP_GROWTH_MB");
    const char *env_start = getenv("SAILDROID_EFFECTIVE_HEAP_START_MB");
    const char *env_low = getenv("SAILDROID_EFFECTIVE_LOW_RAM");
    if (env_max && *env_max) max_mb = strtol(env_max, NULL, 10);
    if (env_growth && *env_growth) growth_mb = strtol(env_growth, NULL, 10);
    if (env_start && *env_start) start_mb = strtol(env_start, NULL, 10);
    if (env_low && !strcmp(env_low, "true")) low_ram = 1;

    if (max_mb < 128 || max_mb > 2048) {
        long ram_mb = sd_read_meminfo_mb_field("MemTotal:");
        long swap_mb = sd_read_meminfo_mb_field("SwapTotal:");
        if (ram_mb < 0) ram_mb = 4096;
        if (swap_mb < 0) swap_mb = 0;
        long credit = (swap_mb / 2 < ram_mb / 2) ? (swap_mb / 2) : (ram_mb / 2);
        long eff = ram_mb + credit;
        if (eff < 2500) { max_mb = 256; start_mb = 32; }
        else if (eff < 3600) { max_mb = 384; start_mb = 48; }
        else if (eff < 5200) { max_mb = 512; start_mb = 64; }
        else if (eff < 7200) { max_mb = 640; start_mb = 96; }
        else if (eff < 9600) { max_mb = 768; start_mb = 96; }
        else if (eff < 14000) { max_mb = 1024; start_mb = 128; }
        else { max_mb = 1536; start_mb = 128; }
        low_ram = (eff <= 2200) ? 1 : 0;
    }
    if (growth_mb < 128 || growth_mb > max_mb) {
        growth_mb = (max_mb <= 512) ? max_mb : ((max_mb * 3) / 4);
        if (growth_mb < 512 && max_mb > 512) growth_mb = 512;
    }
    if (start_mb < 8 || start_mb > 256) start_mb = 64;

    char val[32];
    snprintf(val, sizeof(val), "%ldm", max_mb);
    set_private("dalvik.vm.heapsize", val);
    snprintf(val, sizeof(val), "%ldm", growth_mb);
    set_private("dalvik.vm.heapgrowthlimit", val);
    snprintf(val, sizeof(val), "%ldm", start_mb);
    set_private("dalvik.vm.heapstartsize", val);
    set_private("ro.config.low_ram", low_ram ? "true" : "false");
    fprintf(stderr, "SDMEMORY_PROPERTIES=imported|heapsize=%ldm|growth=%ldm|start=%ldm|low_ram=%s\n",
            max_mb, growth_mb, start_mb, low_ram ? "true" : "false");
    return 1;
}
