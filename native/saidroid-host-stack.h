#ifndef SAILDROID_HOST_STACK_H
#define SAILDROID_HOST_STACK_H

/* Shared, device-agnostic host graphics/media stack capability probes.
 * Header-only C99/C++17 compatible so sdwindow, codec-host, player-host,
 * and host-entry share one detection contract with no hardcoded board names. */

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int sd_host_path_is_standard_lib(const char *dir) {
    return strncmp(dir, "/usr/lib", 8) == 0 ||
           strncmp(dir, "/lib", 4) == 0 ||
           strncmp(dir, "/opt/saildroid", 14) == 0 ||
           strncmp(dir, "/home/art", 9) == 0;
}

static inline int sd_host_dir_has_egl(const char *dir) {
    char p[PATH_MAX];
    if (!dir || dir[0] != '/') return 0;
    int n = snprintf(p, sizeof(p), "%s/libEGL.so.1", dir);
    return n > 0 && (size_t)n < sizeof(p) && access(p, F_OK) == 0;
}

static inline int sd_host_dir_is_root_owned(const char *dir) {
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && (st.st_mode & 022) == 0;
}

static inline void sd_host_copy_str(char *out, size_t out_sz, const char *src) {
    if (!out || out_sz == 0) return;
    snprintf(out, out_sz, "%s", src ? src : "");
}

/* Locate a non-standard host directory carrying libEGL.so.1 (e.g. a device
 * port's standalone Mesa stack registered via environment.d or ld.so.conf.d). */
static inline int sd_host_find_custom_egl_dir(char *out, size_t out_sz) {
    const char *explicit_dir = getenv("SAILDROID_HOST_EGL_DIR");
    if (explicit_dir && explicit_dir[0] == '/' &&
        sd_host_dir_is_root_owned(explicit_dir) && sd_host_dir_has_egl(explicit_dir)) {
        sd_host_copy_str(out, out_sz, explicit_dir);
        return 1;
    }
    const char *dri = getenv("LIBGL_DRIVERS_PATH");
    if (dri && dri[0] == '/') {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s", dri);
        char *colon = strchr(tmp, ':');
        if (colon) *colon = '\0';
        size_t n = strlen(tmp);
        while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
        if (n > 4 && strcmp(tmp + n - 4, "/dri") == 0) {
            tmp[n - 4] = '\0';
        }
        if (!sd_host_path_is_standard_lib(tmp) && sd_host_dir_has_egl(tmp)) {
            sd_host_copy_str(out, out_sz, tmp);
            return 1;
        }
    }
    DIR *d = opendir("/etc/ld.so.conf.d");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    while (!found && (ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 6 || strcmp(ent->d_name + len - 5, ".conf") != 0) continue;
        char cf[PATH_MAX];
        if (snprintf(cf, sizeof(cf), "/etc/ld.so.conf.d/%s", ent->d_name) >= (int)sizeof(cf)) continue;
        struct stat st;
        if (stat(cf, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 022) != 0) continue;
        FILE *fp = fopen(cf, "r");
        if (!fp) continue;
        char line[PATH_MAX];
        while (fgets(line, sizeof(line), fp) != NULL) {
            char *s = line;
            while (*s && isspace((unsigned char)*s)) ++s;
            size_t sl = strlen(s);
            while (sl > 0 && isspace((unsigned char)s[sl - 1])) s[--sl] = '\0';
            if (sl == 0 || s[0] != '/') continue;
            if (!sd_host_path_is_standard_lib(s) && sd_host_dir_is_root_owned(s) && sd_host_dir_has_egl(s)) {
                sd_host_copy_str(out, out_sz, s);
                found = 1;
                break;
            }
        }
        fclose(fp);
    }
    closedir(d);
    return found;
}

/* Detect an isolated droidmedia codec broker socket (e.g. /run/droidmedia/codec
 * or /run/<port>-droidmedia/codec, or SAILDROID_CODEC_BROKER_SOCKET). */
static inline int sd_host_has_codec_broker(void) {
    const char *env_sock = getenv("SAILDROID_CODEC_BROKER_SOCKET");
    if (env_sock && env_sock[0] == '/') {
        return access(env_sock, F_OK) == 0 ? 1 : 0;
    }
    if (access("/run/droidmedia/codec", F_OK) == 0) return 1;
    DIR *d = opendir("/run");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    const char suffix[] = "-droidmedia";
    size_t slen = sizeof(suffix) - 1;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len <= slen || strcmp(ent->d_name + len - slen, suffix) != 0) continue;
        char p[PATH_MAX];
        int n = snprintf(p, sizeof(p), "/run/%s/codec", ent->d_name);
        if (n > 0 && (size_t)n < sizeof(p) && access(p, F_OK) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

/* Authoritative detection of whether the host uses libhybris EGL (without
 * prematurely dlopen()ing libEGL.so.1 in headless processes). */
static inline int sd_host_has_hybris_egl(void) {
    if (dlsym(RTLD_DEFAULT, "hybris_egl_interface") != NULL) return 1;
    void *egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (egl) {
        int found = (dlsym(egl, "hybris_egl_interface") != NULL) ? 1 : 0;
        dlclose(egl);
        return found;
    }
    /* When libEGL is not loaded yet, a standalone non-standard EGL stack or an
     * isolated droidmedia codec broker indicates a non-hybris (e.g. Mesa) host
     * even if /usr/lib64/libhybris-common.so.1 coexists on disk. */
    if (sd_host_find_custom_egl_dir(NULL, 0) || sd_host_has_codec_broker()) {
        return 0;
    }
    return (access("/usr/lib64/libhybris-eglplatformcommon.so.1", F_OK) == 0 ||
            access("/usr/lib/libhybris-eglplatformcommon.so.1", F_OK) == 0 ||
            access("/usr/lib64/libhybris-common.so.1", F_OK) == 0 ||
            access("/usr/lib/libhybris-common.so.1", F_OK) == 0) ? 1 : 0;
}

static inline int sd_host_v4l2_is_raw_ubwc_fourcc(uint32_t pixfmt) {
    /* Qualcomm MSM VIDC / Iris V4L2 drivers set V4L2_FMT_FLAG_COMPRESSED on
     * raw tiled UBWC YUV capture formats (Q08C = NV12_UBWC, Q10C = TP10_UBWC),
     * even though they are decoded raw surfaces rather than bitstream codecs. */
    return pixfmt == v4l2_fourcc('Q', '0', '8', 'C') ||
           pixfmt == v4l2_fourcc('Q', '1', '0', 'C');
}

static inline int sd_host_v4l2_has_compressed_fmt(int fd, uint32_t buf_type) {
    struct v4l2_fmtdesc fmt;
    for (uint32_t idx = 0; idx < 64; ++idx) {
        memset(&fmt, 0, sizeof(fmt));
        fmt.index = idx;
        fmt.type = buf_type;
        if (ioctl(fd, VIDIOC_ENUM_FMT, &fmt) < 0) break;
        if ((fmt.flags & V4L2_FMT_FLAG_COMPRESSED) != 0 &&
            !sd_host_v4l2_is_raw_ubwc_fourcc(fmt.pixelformat)) {
            return 1;
        }
    }
    return 0;
}

static inline int sd_host_strcasestr_ascii(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

/* Probe /dev/video* for a V4L2 memory-to-memory compressed decoder or encoder.
 * Works for both mainline V4L2_CAP_VIDEO_M2M[_MPLANE] and legacy drivers that
 * advertise VIDEO_CAPTURE_MPLANE | VIDEO_OUTPUT_MPLANE directly. */
static inline int sd_host_has_v4l2_m2m_codec(int is_encoder, int require_rw) {
    DIR *d = opendir("/dev");
    if (!d) return 0;
    struct dirent *ent;
    int found = 0;
    while (!found && (ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "video", 5) != 0 || !isdigit((unsigned char)ent->d_name[5])) continue;
        char path[64];
        if (snprintf(path, sizeof(path), "/dev/%s", ent->d_name) >= (int)sizeof(path)) continue;
        if (access(path, require_rw ? (R_OK | W_OK) : F_OK) != 0) continue;

        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct v4l2_capability cap;
            memset(&cap, 0, sizeof(cap));
            if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
                uint32_t dc = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                  ? cap.device_caps : cap.capabilities;
                int has_mp = (dc & V4L2_CAP_VIDEO_M2M_MPLANE) != 0 ||
                             ((dc & V4L2_CAP_VIDEO_CAPTURE_MPLANE) != 0 &&
                              (dc & V4L2_CAP_VIDEO_OUTPUT_MPLANE) != 0);
                int has_sp = (dc & V4L2_CAP_VIDEO_M2M) != 0 ||
                             ((dc & V4L2_CAP_VIDEO_CAPTURE) != 0 &&
                              (dc & V4L2_CAP_VIDEO_OUTPUT) != 0);
                if (has_mp || has_sp) {
                    uint32_t cap_t = has_mp ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;
                    uint32_t out_t = has_mp ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT;
                    int out_comp = sd_host_v4l2_has_compressed_fmt(fd, out_t);
                    int cap_comp = sd_host_v4l2_has_compressed_fmt(fd, cap_t);
                    if (!is_encoder && out_comp && !cap_comp) found = 1;
                    if (is_encoder && cap_comp && !out_comp) found = 1;
                }
            }
            close(fd);
        } else if (!require_rw && (errno == EACCES || errno == EPERM)) {
            /* Node exists for a privileged media daemon (e.g. minimediaservice);
             * inspect sysfs name without opening the device. */
            char spath[128];
            if (snprintf(spath, sizeof(spath), "/sys/class/video4linux/%s/name", ent->d_name) < (int)sizeof(spath)) {
                FILE *fp = fopen(spath, "r");
                if (fp) {
                    char name[128] = {0};
                    if (fgets(name, sizeof(name), fp) != NULL) {
                        if (!is_encoder && (sd_host_strcasestr_ascii(name, "dec") ||
                                            sd_host_strcasestr_ascii(name, "vpu") ||
                                            sd_host_strcasestr_ascii(name, "codec"))) {
                            if (!sd_host_strcasestr_ascii(name, "enc")) found = 1;
                        } else if (is_encoder && sd_host_strcasestr_ascii(name, "enc")) {
                            found = 1;
                        }
                    }
                    fclose(fp);
                }
            }
        }
    }
    closedir(d);
    if (!found && !require_rw) {
        /* Fallback for udev-created /dev/video/ symlinks when sysfs name is empty
         * and the calling user lacks direct RW permission on the video node. */
        DIR *vd = opendir("/dev/video");
        if (vd) {
            while ((ent = readdir(vd)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                if ((!is_encoder && sd_host_strcasestr_ascii(ent->d_name, "dec")) ||
                    (is_encoder && sd_host_strcasestr_ascii(ent->d_name, "enc"))) {
                    found = 1;
                    break;
                }
            }
            closedir(vd);
        }
    }
    return found;
}

#ifdef __cplusplus
}
#endif

#endif /* SAILDROID_HOST_STACK_H */
