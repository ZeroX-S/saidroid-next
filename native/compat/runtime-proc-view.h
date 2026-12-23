#ifndef SD_RUNTIME_PROC_VIEW_H
#define SD_RUNTIME_PROC_VIEW_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

/* Shared with the standalone mount bootstrap. Never infer kernel capabilities
 * from an assumed range of kernel versions or from the build host in the banner. */
static inline int sd_has_port_marker(const char *text) {
    static const char *const markers[] = {
        "hadk", "halium", "sailfish", "postmarket", "pmos",
        "ubuntu", "debian", "fedora", "alpine",
    };
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); ++i)
        if (strcasestr(text, markers[i])) return 1;
    return 0;
}

/* API 28 compatibility identity for newer kernels. Keep uname, the sysctls
 * and the suffix of /proc/version identical. Never use it for feature tests. */
#define SD_API28_KERNEL_VERSION "#1 SMP PREEMPT Thu Aug 1 00:00:00 UTC 2019"
#define SD_API28_KERNEL_TOOLCHAIN "(android-build@abfarm-0001) (Android (4691093 based on r316199) clang version 6.0.2)"

static inline int sd_uses_api28_kernel(const struct utsname *u) {
    return strtoul(u->release, NULL, 10) >= 5;
}

static inline int sd_api28_kernel_view(void) {
    struct utsname u;
    return !uname(&u) && sd_uses_api28_kernel(&u);
}

static inline int sd_clean_kernel_identity(struct utsname *u) {
    if (!u) return 0;
    if (sd_uses_api28_kernel(u)) {
        /* Only change the API 28 presentation, never host capability probes. */
        memset(u->release, 0, sizeof(u->release));
        memcpy(u->release, "4.14.180", sizeof("4.14.180"));
        memset(u->version, 0, sizeof(u->version));
        memcpy(u->version, SD_API28_KERNEL_VERSION, sizeof(SD_API28_KERNEL_VERSION));
    } else {
        if (!sd_has_port_marker(u->release) && !sd_has_port_marker(u->version))
            return 0;
        size_t len = strspn(u->release, "0123456789.");
        while (len && u->release[len - 1] == '.') --len;
        if (!len) return 0;
        memset(u->release + len, 0, sizeof(u->release) - len);
    }

    /* Keep the build number and unmarked flags/timestamp. Clear the entire
     * unused tail too, since uname copies fixed-size arrays. */
    char version[sizeof(u->version)];
    memcpy(version, u->version, sizeof(version));
    memset(u->version, 0, sizeof(u->version));
    char *save = NULL;
    size_t used = 0;
    for (char *word = strtok_r(version, " \t\r\n", &save); word;
         word = strtok_r(NULL, " \t\r\n", &save)) {
        if (sd_has_port_marker(word)) {
            if (*word != '#' || !strspn(word + 1, "0123456789")) continue;
            word[1 + strspn(word + 1, "0123456789")] = '\0';
        }
        if (used) u->version[used++] = ' ';
        size_t n = strlen(word);
        memcpy(u->version + used, word, n);
        used += n;
    }
    memset(u->nodename, 0, sizeof(u->nodename));
    memcpy(u->nodename, "localhost", sizeof("localhost"));
    return 1;
}

static const char *const sd_kernel_files[] = {
    "/proc/version", "/proc/sys/kernel/osrelease",
    "/proc/sys/kernel/version", "/proc/sys/kernel/hostname",
};

static inline int sd_render_kernel_file(const struct utsname *u, const char *path,
                                        char *out, size_t cap) {
    int n;
    if (!strcmp(path, sd_kernel_files[0])) {
        const char *tools = !strcmp(u->release, "4.14.180") &&
                !strcmp(u->version, SD_API28_KERNEL_VERSION) ? SD_API28_KERNEL_TOOLCHAIN " " : "";
        n = snprintf(out, cap, "%s version %s %s%s\n", u->sysname, u->release, tools, u->version);
    }
    else if (!strcmp(path, sd_kernel_files[1]))
        n = snprintf(out, cap, "%s\n", u->release);
    else if (!strcmp(path, sd_kernel_files[2]))
        n = snprintf(out, cap, "%s\n", u->version);
    else if (!strcmp(path, sd_kernel_files[3]))
        n = snprintf(out, cap, "%s\n", u->nodename);
    else
        return 0;
    return n > 0 && (size_t)n < cap ? n : 0;
}

enum { SD_MISC_PRIVATE = 1, SD_MISC_ASHMEM, SD_PROC_MISC_CAP = 16384 };

static inline int sd_misc_device_kind(const char *line, size_t line_len) {
    if (!line || line_len == 0) return 0;
    size_t k = 0;
    while (k < line_len && (line[k] == ' ' || line[k] == '\t')) k++;
    while (k < line_len && line[k] >= '0' && line[k] <= '9') k++;
    while (k < line_len && (line[k] == ' ' || line[k] == '\t')) k++;
    size_t nstart = k;
    while (k < line_len && line[k] != ' ' && line[k] != '\t' &&
           line[k] != '\r' && line[k] != '\n') k++;
    size_t nlen = k - nstart;
    if (nlen == 0) return 0;
    if (nlen == 6 && !memcmp(line + nstart, "ashmem", 6)) return SD_MISC_ASHMEM;
    if (nlen >= 6 && !strncasecmp(line + nstart, "anbox-", 6)) return SD_MISC_PRIVATE;
    static const char *const kHideMisc[] = {
        "vfio", "udmabuf", "vga_arbiter", "btrfs-control", "autofs",
        "vboxguest", "vboxuser", "kvm", "qemu", "goldfish", "virtio",
    };
    for (size_t i = 0; i < sizeof(kHideMisc) / sizeof(kHideMisc[0]); ++i) {
        size_t mlen = strlen(kHideMisc[i]);
        if (nlen == mlen && strncasecmp(line + nstart, kHideMisc[i], mlen) == 0) return SD_MISC_PRIVATE;
    }
    return 0;
}

/* Filter only complete tables. Keep bootstrap mounts and virtual reads identical. */
static inline size_t sd_read_proc_table(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    size_t len = 0;
    while (len < cap) {
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return 0; }
        if (!n) break;
        len += (size_t)n;
    }
    close(fd);
    return len < cap ? len : 0;
}

static inline int sd_append_proc_entry(char *buf, size_t cap, size_t *used, const char *entry) {
    size_t n = strlen(entry);
    int newline = *used && buf[*used - 1] != '\n';
    if (n + newline > cap - *used) return 0;
    if (newline) buf[(*used)++] = '\n';
    memcpy(buf + *used, entry, n);
    *used += n;
    return 1;
}

/* Preserve the minor of a registered driver. Modern hosts can use memfd. */
static inline int sd_read_filtered_misc(char buf[SD_PROC_MISC_CAP], size_t *length) {
    size_t len = sd_read_proc_table("/proc/misc", buf, SD_PROC_MISC_CAP);
    if (!len) return 0;
    int present = access("/dev/ashmem", F_OK) == 0 || sd_api28_kernel_view();
    int registered = 0;
    size_t out = 0;
    for (size_t pos = 0; pos < len;) {
        const char *line = buf + pos;
        const char *nl = (const char *)memchr(line, '\n', len - pos);
        size_t size = nl ? (size_t)(nl - line + 1) : len - pos;
        int kind = sd_misc_device_kind(line, size);
        if (kind == SD_MISC_ASHMEM) registered = 1;
        if (kind != SD_MISC_PRIVATE && (kind != SD_MISC_ASHMEM || present)) {
            if (pos != out) memmove(buf + out, line, size);
            out += size;
        }
        pos += size;
    }
    if (out == len && (!present || registered)) return 0;
    if (present && !registered && !sd_append_proc_entry(buf, SD_PROC_MISC_CAP, &out, " 59 ashmem\n"))
        return 0;
    *length = out;
    return 1;
}

static inline int sd_read_filtered_filesystems(char buf[SD_PROC_MISC_CAP], size_t *length) {
    static const char *const omit[] = {
        "overlay", "btrfs", "nfs", "nfs4", "rpc_pipefs", "hugetlbfs", "mqueue",
        "autofs", "binder", "cifs", "smb3", "9p", "virtiofs", "ceph", "xfs", "jfs", "reiserfs",
    };
    if (!sd_api28_kernel_view()) return 0;
    size_t len = sd_read_proc_table("/proc/filesystems", buf, SD_PROC_MISC_CAP);
    if (!len) return 0;
    size_t out = 0;
    int sdcard = 0;
    for (size_t pos = 0; pos < len;) {
        const char *line = buf + pos;
        const char *nl = memchr(line, '\n', len - pos);
        size_t size = nl ? (size_t)(nl - line + 1) : len - pos;
        size_t end = size;
        while (end && strchr(" \t\r\n", line[end - 1])) --end;
        size_t start = end;
        while (start && line[start - 1] != '\t' && line[start - 1] != ' ') --start;
        size_t n = end - start;
        if (n == 8 && !memcmp(line + start, "sdcardfs", n)) sdcard = 1;
        size_t i = 0;
        while (i < sizeof(omit)/sizeof(*omit) &&
               (strlen(omit[i]) != n || memcmp(line + start, omit[i], n))) ++i;
        if (i == sizeof(omit)/sizeof(*omit)) {
            if (out != pos) memmove(buf + out, line, size);
            out += size;
        }
        pos += size;
    }
    if (sdcard && out == len) return 0;
    if (!sdcard && !sd_append_proc_entry(buf, SD_PROC_MISC_CAP, &out, "nodev\tsdcardfs\n")) return 0;
    *length = out;
    return 1;
}

/* Return an owned buffer only when a complete, unaugmented cpuinfo and a
 * usable machine description are both available. Never truncate CPU records. */
static inline char *sd_augmented_cpuinfo(size_t *length) {
    FILE *fp = fopen("/proc/cpuinfo", "re");
    if (!fp) return NULL;
    char *cpu = NULL;
    size_t cap = 0;
    ssize_t n = getdelim(&cpu, &cap, '\0', fp);
    int complete = feof(fp) && !ferror(fp);
    fclose(fp);
    if (n <= 0 || !complete) goto skip;
    for (const char *p = cpu; p && *p; ) {
        p += strspn(p, " \t");
        if (!strncmp(p, "Hardware", 8) && p[8 + strspn(p + 8, " \t")] == ':')
            goto skip;
        const char *nl = strchr(p, '\n');
        p = nl ? nl + 1 : NULL;
    }

    fp = fopen("/sys/devices/soc0/machine", "re");
    if (!fp) goto skip;
    char machine[256];
    int ok = fgets(machine, sizeof(machine), fp) != NULL &&
             (strchr(machine, '\n') || feof(fp));
    fclose(fp);
    if (!ok) goto skip;
    machine[strcspn(machine, "\r\n")] = '\0';
    char *value = strcasestr(machine, " based on ");
    value = value ? value + strlen(" based on ") : machine;
    value += strspn(value, " \t");
    size_t end = strlen(value);
    while (end && (value[end-1] == ' ' || value[end-1] == '\t')) value[--end] = '\0';
    if (!end) goto skip;
    for (char *p = value; *p; ++p) {
        if (*p == '\t') *p = ' ';
        if ((unsigned char)*p < 32 || *p == 127) goto skip;
    }

    size_t extra = sizeof(machine) + sizeof("\nHardware\t: \n");
    char *result = realloc(cpu, (size_t)n + extra);
    if (!result) goto skip;
    int added = snprintf(result + n, extra, "%sHardware\t: %s\n",
                         result[n-1] == '\n' ? "" : "\n", value);
    *length = (size_t)n + (size_t)added;
    return result;
skip:
    free(cpu);
    return NULL;
}
#endif
