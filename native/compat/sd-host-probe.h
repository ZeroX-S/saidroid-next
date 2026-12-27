#ifndef SAILDROID_HOST_PROBE_H
#define SAILDROID_HOST_PROBE_H

/* The session writer and the standalone command must select the same host
 * reader, confirmed product group and hw-release fallback. */
#include "sd-shared-props.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(SD_HOST_IDENTITY_FILE)
#if defined(SD_HOST_HARDWARE_FILE)
#define SD_HOST_IDENTITY_FILE ""
#else
#define SD_HOST_IDENTITY_FILE "/opt/saildroid/device-props/identity.prop"
#endif
#endif

#ifndef SD_HOST_HARDWARE_FILE
#define SD_HOST_HARDWARE_FILE "/etc/hw-release"
#endif

typedef int (*sd_property_reader)(const char *, char *, const char *);
static const char *const sd_product_fields[] = {"manufacturer", "brand", "model", "name", "device"};

static inline int sd_valid_property_value(const char *value, const char *punctuation) {
    size_t length = strnlen(value, 92);
    if (!length || length >= 92 || value[0] == ' ' || value[length - 1] == ' ')
        return 0;
    for (size_t index = 0; index < length; ++index) {
        unsigned char byte = (unsigned char)value[index];
        if (byte < 32 || byte > 126)
            return 0;
        if (punctuation && !((byte >= 'A' && byte <= 'Z') ||
                             (byte >= 'a' && byte <= 'z') ||
                             (byte >= '0' && byte <= '9') ||
                             strchr(punctuation, byte)))
            return 0;
    }
    return 1;
}

static inline int valid_product_value(const char *value, int product_token) {
    return sd_valid_property_value(value, product_token ? "._-" : NULL);
}

#ifndef SD_HOST_PROPERTY_LIBRARY
static inline int host_property_reader_responds(sd_property_reader get_host) {
    static const char *const kProbes[] = {
        "ro.build.version.sdk",
        "ro.product.vendor.device",
        "ro.product.odm.device",
        "ro.product.device",
        "hwservicemanager.ready",
        NULL
    };
    char buf[92] = {0};
    for (size_t p = 0; kProbes[p]; ++p) {
        buf[0] = '\0';
        int n = get_host(kProbes[p], buf, "");
        if (n > 0 && n < (int)sizeof(buf) && buf[0] != '\0')
            return 1;
    }
    return 0;
}
#endif

static inline void *open_host_property_library(sd_property_reader *get_host_out) {
    *get_host_out = NULL;
#ifdef SD_HOST_PROPERTY_LIBRARY
    const char *const single[] = {SD_HOST_PROPERTY_LIBRARY, NULL};
    const char *const *candidates = single;
#else
    const char *const *candidates = sd_hybris_library_candidates();
    void *fallback_library = NULL;
    sd_property_reader fallback_get = NULL;
#endif
    for (size_t i = 0; candidates[i]; ++i) {
        struct stat info;
        if (stat(candidates[i], &info) || !S_ISREG(info.st_mode) ||
            info.st_uid != 0 || (info.st_mode & 022))
            continue;
        void *library = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (!library)
            continue;
        sd_property_reader get_host = (sd_property_reader)dlsym(library, "property_get");
        if (!get_host)
            get_host = (sd_property_reader)dlsym(library, "my_property_get");
        if (get_host) {
#ifdef SD_HOST_PROPERTY_LIBRARY
            *get_host_out = get_host;
            return library;
#else
            if (host_property_reader_responds(get_host)) {
                if (fallback_library)
                    dlclose(fallback_library);
                *get_host_out = get_host;
                return library;
            }
            if (!fallback_library) {
                fallback_library = library;
                fallback_get = get_host;
                continue;
            }
#endif
        }
        dlclose(library);
    }
#ifndef SD_HOST_PROPERTY_LIBRARY
    if (fallback_library && fallback_get) {
        *get_host_out = fallback_get;
        return fallback_library;
    }
#endif
    return NULL;
}

struct sd_hardware_release {
    char device[92];
    char name[92];
    char pretty[92];
};

static inline void sd_read_display_name(char out[92], char *value) {
    /* Strip only a final space-separated parenthetical port annotation. */
    char *suffix = strrchr(value, '(');
    if (suffix && suffix > value && suffix[-1] == ' ' &&
        strchr(suffix, ')') == value + strlen(value) - 1) {
        while (suffix > value && suffix[-1] == ' ') --suffix;
        *suffix = '\0';
    }
    if (valid_product_value(value, 0)) strcpy(out, value);
}

static inline int sd_read_hardware_release(struct sd_hardware_release *hw) {
    struct stat info;
    if (stat(SD_HOST_HARDWARE_FILE, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022) || info.st_size > 16384)
        return 0;
    FILE *file = fopen(SD_HOST_HARDWARE_FILE, "r");
    if (!file) return 0;
    char line[512], identifier[92] = {0};
    int valid = 1;
    memset(hw, 0, sizeof(*hw));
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
        if (!strcmp(line, "MER_HA_DEVICE") || !strcmp(line, "ID")) {
            if (!valid_product_value(value, 1)) { valid = 0; break; }
            strcpy(!strcmp(line, "MER_HA_DEVICE") ? hw->device : identifier, value);
        } else if (!strcmp(line, "NAME")) {
            sd_read_display_name(hw->name, value);
        } else if (!strcmp(line, "PRETTY_NAME")) {
            sd_read_display_name(hw->pretty, value);
        }
    }
    valid = valid && !ferror(file);
    fclose(file);
    if (!hw->device[0]) strcpy(hw->device, identifier);
    return valid && hw->device[0];
}

static inline int sd_read_identity_override(char values[5][92]) {
    if (!SD_HOST_IDENTITY_FILE[0]) return 0;
    struct stat info;
    if (lstat(SD_HOST_IDENTITY_FILE, &info) || !S_ISREG(info.st_mode) ||
        info.st_uid != 0 || (info.st_mode & 022) || info.st_size <= 0 || info.st_size > 4096)
        return 0;
    int fd = open(SD_HOST_IDENTITY_FILE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat finfo;
    if (fstat(fd, &finfo) || !S_ISREG(finfo.st_mode) ||
        finfo.st_uid != 0 || (finfo.st_mode & 022) || finfo.st_size <= 0 || finfo.st_size > 4096) {
        close(fd);
        return 0;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) {
        close(fd);
        return 0;
    }
    char line[256];
    unsigned seen = 0;
    int valid = 1;
    for (size_t i = 0; i < 5; ++i) memset(values[i], 0, sizeof(values[i]));
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) { valid = 0; break; }
        size_t eol = strcspn(line, "\r\n");
        if (line[eol] == '\r' && line[eol + 1] != '\n' && line[eol + 1] != '\0') {
            valid = 0;
            break;
        }
        line[eol] = '\0';
        if (!line[0] || line[0] == '#') continue;
        char *sep = strchr(line, '=');
        if (!sep) { valid = 0; break; }
        *sep = '\0';
        const char *key = line;
        const char *val = sep + 1;
        if (!strncmp(key, "ro.product.", 11)) key += 11;
        size_t field = 0;
        for (; field < 5; ++field) {
            if (!strcmp(key, sd_product_fields[field])) break;
        }
        if (field == 5) continue;
        if (!valid_product_value(val, field >= 3)) { valid = 0; break; }
        strcpy(values[field], val);
        seen |= (1u << field);
    }
    valid = valid && !ferror(file) && seen == 0x1fu;
    fclose(file);
    return valid;
}

static inline int sd_host_generation_exceeds_api28(sd_property_reader get_host) {
    static const char *const keys[] = {
        "ro.product.first_api_level",
        "ro.board.first_api_level",
        "ro.vendor.build.version.sdk",
    };
    if (!get_host) return 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
        char buf[92] = {0};
        int n = get_host(keys[i], buf, "");
        if (n <= 0 || n > 4 || strnlen(buf, sizeof(buf)) != (size_t)n) continue;
        unsigned level = 0;
        int digits = 1;
        for (int j = 0; j < n; ++j) {
            if (buf[j] < '0' || buf[j] > '9') { digits = 0; break; }
            level = level * 10u + (unsigned)(buf[j] - '0');
        }
        if (digits && level > 28u && level <= 1000u) return 1;
    }
    return 0;
}

static inline void sd_synthesize_api28_guest_product(const char *device, char values[5][92]) {
    strcpy(values[0], "Google");
    strcpy(values[1], "google");
    strcpy(values[2], device);
    if (values[2][0] >= 'a' && values[2][0] <= 'z')
        values[2][0] = (char)(values[2][0] - 'a' + 'A');
    strcpy(values[3], device);
    strcpy(values[4], device);
}

static inline const char *sd_select_product(sd_property_reader get_host,
                                            const struct sd_hardware_release *hw,
                                            char values[5][92]) {
    if (sd_read_identity_override(values)) return "device-props";
    static const char *const groups[] = {"ro.product.vendor.", "ro.product.odm.", "ro.product."};
    for (size_t group = 0; get_host && group < sizeof(groups) / sizeof(*groups); ++group) {
        size_t field = 0;
        for (; field < sizeof(sd_product_fields) / sizeof(*sd_product_fields); ++field) {
            char key[64];
            snprintf(key, sizeof(key), "%s%s", groups[group], sd_product_fields[field]);
            memset(values[field], 0, sizeof(values[field]));
            int count = get_host(key, values[field], "");
            if (count <= 0 || count >= (int)sizeof(values[field]) ||
                strnlen(values[field], sizeof(values[field])) != (size_t)count ||
                !valid_product_value(values[field], field >= 3))
                break;
        }
        if (field == 5 && !strcmp(values[4], hw->device)) {
            if (sd_host_generation_exceeds_api28(get_host)) {
                sd_synthesize_api28_guest_product(hw->device, values);
                return "api28-guest";
            }
            return groups[group];
        }
    }
    if (!hw->name[0]) return NULL;
    size_t length = strlen(hw->name), pretty = strlen(hw->pretty);
    size_t prefix = strcspn(hw->name, " ");
    if (pretty && length > pretty + 1 && hw->name[length - pretty - 1] == ' ' &&
        !strcmp(hw->name + length - pretty, hw->pretty))
        prefix = length - pretty - 1;
    memcpy(values[0], hw->name, prefix);
    values[0][prefix] = '\0';
    if (!valid_product_value(values[0], 0)) return NULL;
    strcpy(values[1], values[0]);
    strcpy(values[2], pretty ? hw->pretty : hw->name);
    strcpy(values[3], hw->device);
    strcpy(values[4], hw->device);
    return "hw-release";
}

static inline void sd_probe_host_properties(struct sd_shared_props_v1 *snap, unsigned requested) {
    memset(snap, 0, sizeof(*snap));
    snap->magic = SD_SHARED_PROPS_MAGIC;
    snap->version = SD_SHARED_PROPS_VERSION;
    snap->serial = 2u;
    struct sd_hardware_release hw;
    int product = (requested & SD_SHARED_PROPS_FLAG_PRODUCT) && sd_read_hardware_release(&hw);
    if (!product && !(requested & SD_SHARED_PROPS_FLAG_HW_READY)) return;

    sd_property_reader get_host = NULL;
    void *library = open_host_property_library(&get_host);
    if (get_host && (requested & SD_SHARED_PROPS_FLAG_HW_READY)) {
        char value[92] = {0};
        int count = get_host("hwservicemanager.ready", value, "");
        if (count > 0 && count < (int)sizeof(value) &&
            strnlen(value, sizeof(value)) == (size_t)count &&
            (!strcmp(value, "true") || !strcmp(value, "false"))) {
            strcpy(snap->hw_ready, value);
            snap->flags |= SD_SHARED_PROPS_FLAG_HW_READY;
        }
    }
    if (product) {
        char values[5][92];
        const char *source = sd_select_product(get_host, &hw, values);
        if (source) {
            strcpy(snap->product_source, source);
            strcpy(snap->manufacturer, values[0]);
            strcpy(snap->brand, values[1]);
            strcpy(snap->model, values[2]);
            strcpy(snap->name, values[3]);
            strcpy(snap->device, values[4]);
            snap->flags |= SD_SHARED_PROPS_FLAG_PRODUCT;
        }
    }
    if (library) dlclose(library);
}

#endif /* SAILDROID_HOST_PROBE_H */
