#define _GNU_SOURCE
#include "sdclipboard.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern void sd_window_wake(void);
extern int sd_window_display_available(void);

#define MAX_CLIP_BYTES (1024u * 1024u)
#define MAX_CLIP_MEDIA_BYTES_DEFAULT (16u * 1024u * 1024u)
#define MAX_CLIP_MEDIA_FILES 4u
#define SEND_TIMEOUT_NS (10000000000LL)
#define RECV_TIMEOUT_NS (5000000000LL)
#define MARKER_PREFIX "application/x-saildroid-clip;"

static size_t max_clip_media_bytes(void) {
    const char *env = getenv("SAILDROID_MAX_CLIP_MEDIA_BYTES");
    if (env && *env) {
        char *end = NULL;
        unsigned long long v = strtoull(env, &end, 10);
        if (end && *end == '\0' && v >= 65536ULL && v <= 64ULL * 1024ULL * 1024ULL) {
            return (size_t)v;
        }
    }
    return MAX_CLIP_MEDIA_BYTES_DEFAULT;
}

static int normalize_image_mime(const char *mime, char *out, size_t cap) {
    if (!mime || !out || cap < 16) return 0;
    size_t n = strcspn(mime, ";");
    while (n > 0 && (mime[n - 1] == ' ' || mime[n - 1] == '\t')) n--;
    if (n == 9 && !strncasecmp(mime, "image/png", 9)) {
        snprintf(out, cap, "image/png");
        return 3;
    }
    if ((n == 10 && !strncasecmp(mime, "image/jpeg", 10)) ||
        (n == 9 && !strncasecmp(mime, "image/jpg", 9))) {
        snprintf(out, cap, "image/jpeg");
        return 2;
    }
    if (n == 10 && !strncasecmp(mime, "image/webp", 10)) {
        snprintf(out, cap, "image/webp");
        return 1;
    }
    return 0;
}

static const char *ext_for_image_mime(const char *mime) {
    if (!mime) return NULL;
    if (!strcasecmp(mime, "image/png")) return ".png";
    if (!strcasecmp(mime, "image/jpeg") || !strcasecmp(mime, "image/jpg")) return ".jpg";
    if (!strcasecmp(mime, "image/webp")) return ".webp";
    return NULL;
}

struct clip_file_entry {
    char name[256];
    time_t mtime;
    long mtime_ns;
};

static int cmp_clip_file_desc(const void *a, const void *b) {
    const struct clip_file_entry *fa = a, *fb = b;
    if (fa->mtime != fb->mtime) return fa->mtime > fb->mtime ? -1 : 1;
    if (fa->mtime_ns != fb->mtime_ns) return fa->mtime_ns > fb->mtime_ns ? -1 : 1;
    return strcmp(fb->name, fa->name);
}

static void prune_clip_media_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct clip_file_entry entries[64];
    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < 64) {
        if (ent->d_name[0] == '.') continue;
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(entries[count].name, sizeof(entries[count].name), "%s", ent->d_name);
        entries[count].mtime = st.st_mtim.tv_sec;
        entries[count].mtime_ns = st.st_mtim.tv_nsec;
        count++;
    }
    closedir(d);
    if (count <= MAX_CLIP_MEDIA_FILES) return;
    qsort(entries, count, sizeof(entries[0]), cmp_clip_file_desc);
    for (size_t i = MAX_CLIP_MEDIA_FILES; i < count; ++i) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, entries[i].name) < (int)sizeof(full)) {
            unlink(full);
        }
    }
}

static int persist_host_clip_media(const char *data, size_t len, const char *mime,
                                   char *path_out, size_t path_cap) {
    const char *ext = ext_for_image_mime(mime);
    if (!data || len == 0 || !ext || !path_out || path_cap == 0) return -1;
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    char dir[PATH_MAX - 128];
    if (xdg && xdg[0] == '/') {
        char parent[PATH_MAX - 160];
        int pn = snprintf(parent, sizeof(parent), "%s/saildroid", xdg);
        if (pn <= 0 || (size_t)pn >= sizeof(parent)) return -1;
        (void)mkdir(parent, 0700);
        int dn = snprintf(dir, sizeof(dir), "%s/clip", parent);
        if (dn <= 0 || (size_t)dn >= sizeof(dir)) return -1;
    } else {
        int dn = snprintf(dir, sizeof(dir), "/tmp/saildroid-clip-%u", (unsigned)getuid());
        if (dn <= 0 || (size_t)dn >= sizeof(dir)) return -1;
    }
    (void)mkdir(dir, 0700);
    (void)chmod(dir, 0700);

    unsigned char rnd[16];
    int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    ssize_t got = (rfd >= 0) ? read(rfd, rnd, sizeof(rnd)) : -1;
    if (rfd >= 0) close(rfd);
    if (got != (ssize_t)sizeof(rnd)) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t a = (uint64_t)ts.tv_sec ^ ((uint64_t)getpid() << 32);
        uint64_t b = (uint64_t)ts.tv_nsec ^ ((uint64_t)(uintptr_t)data);
        memcpy(rnd, &a, 8);
        memcpy(rnd + 8, &b, 8);
    }
    static const char hex[] = "0123456789abcdef";
    char token[33];
    for (int i = 0; i < 16; ++i) {
        token[i * 2] = hex[(rnd[i] >> 4) & 0xF];
        token[i * 2 + 1] = hex[rnd[i] & 0xF];
    }
    token[32] = '\0';

    int fn = snprintf(path_out, path_cap, "%s/%s%s", dir, token, ext);
    if (fn <= 0 || (size_t)fn >= path_cap) return -1;
    int fd = open(path_out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else {
            close(fd);
            unlink(path_out);
            path_out[0] = '\0';
            return -1;
        }
    }
    close(fd);
    prune_clip_media_dir(dir);
    return 0;
}

struct clip_blob {
    _Atomic int refs;
    size_t len;
    char data[];
};

static struct clip_blob *blob_create(const char *bytes, size_t len) {
    struct clip_blob *b = malloc(sizeof(*b) + len + 1);
    if (!b) return NULL;
    atomic_init(&b->refs, 1);
    b->len = len;
    if (len && bytes) memcpy(b->data, bytes, len);
    b->data[len] = '\0';
    return b;
}

static struct clip_blob *blob_retain(struct clip_blob *b) {
    if (b) atomic_fetch_add_explicit(&b->refs, 1, memory_order_relaxed);
    return b;
}

static void blob_release(struct clip_blob *b) {
    if (b && atomic_fetch_sub_explicit(&b->refs, 1, memory_order_acq_rel) == 1) {
        free(b);
    }
}

struct source_payload {
    _Atomic int refs;
    struct clip_blob *plain;
    struct clip_blob *html;
    struct clip_blob *media;
    char media_mime[64];
    char marker[128];
};

static void payload_release(struct source_payload *p) {
    if (p && atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) == 1) {
        blob_release(p->plain);
        blob_release(p->html);
        blob_release(p->media);
        free(p);
    }
}

struct clip_offer {
    struct wl_data_offer *offer;
    int has_utf8_plain;
    int has_utf8_string;
    int has_plain;
    int has_html;
    int has_uri_list;
    int has_image_png;
    int has_image_jpeg;
    int has_image_webp;
    int image_prio;
    char image_mime[64];
    int has_self_marker;
    int64_t marker_seq;
    int32_t marker_pid;
    char html_mime[128];
    struct clip_offer *next;
};

struct write_job {
    int fd;
    struct clip_blob *blob;
    size_t offset;
    int64_t deadline_ns;
    struct write_job *next;
};

struct read_stream {
    int fd;
    char *buf;
    size_t len;
    size_t cap;
};

struct read_job {
    uint64_t gen;
    struct read_stream plain;
    struct read_stream html;
    struct read_stream media;
    int has_plain;
    int has_html;
    int has_media;
    char media_mime[64];
    size_t media_limit;
    int is_uri_list;
    int too_large;
    int failed;
    int64_t deadline_ns;
    struct read_job *next;
};

enum pending_op {
    CLIP_OP_NONE = 0,
    CLIP_OP_SET = 1,
    CLIP_OP_CLEAR = 2,
};

struct host_clip_delivery {
    int pending;
    int is_clear;
    uint64_t gen;
    char *plain;
    size_t plain_len;
    int has_plain;
    char *html;
    size_t html_len;
    int has_html;
    int has_media;
    char *media_mime;
    char *media_path;
    int is_uri_list;
};

static jclass clipboard_class;
static jmethodID clip_host_method;
static jmethodID clip_host_rich_method;

static pthread_mutex_t clip_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t input_serial;

static struct wl_display *clip_display;
static struct wl_data_device_manager *data_device_manager;
static struct wl_data_device *data_device;
static struct wl_data_source *own_source;
static struct source_payload *own_source_payload;

static struct clip_offer *unassigned_offers;
static struct clip_offer *selection_offer;
static struct clip_offer *dnd_offer;

static int seat_has_keyboard;
static int kb_focused;
static int window_focused;
static int has_valid_serial;

static enum pending_op queued_op;
static int64_t queued_seq;
static struct clip_blob *queued_plain;
static struct clip_blob *queued_html;
static struct clip_blob *queued_media;
static char queued_media_mime[64];

static int64_t current_local_seq;
static struct clip_blob *active_plain;
static struct clip_blob *active_html;
static struct clip_blob *active_media;
static char active_media_mime[64];
static int pending_reassert;

static uint64_t selection_gen;
static int64_t host_delivery_seq;
static struct host_clip_delivery host_delivery;

static pthread_t io_thread;
static int io_thread_started;
static int io_running;
static int io_wake_fd = -1;
static struct write_job *queued_writes;
static struct read_job *queued_reads;

static int64_t clip_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void wake_io_thread(void) {
    uint64_t one = 1;
    if (io_wake_fd >= 0) {
        ssize_t r;
        do {
            r = write(io_wake_fd, &one, sizeof(one));
        } while (r < 0 && errno == EINTR);
    }
}

static void free_host_delivery_locked(void) {
    free(host_delivery.plain);
    free(host_delivery.html);
    free(host_delivery.media_mime);
    free(host_delivery.media_path);
    memset(&host_delivery, 0, sizeof(host_delivery));
}

static size_t normalize_uri_list(char *buf, size_t len) {
    char *out = malloc(len + 1);
    if (!out) return len;
    size_t w = 0;
    size_t i = 0;
    while (i < len) {
        size_t line_start = i;
        while (i < len && buf[i] != '\n' && buf[i] != '\r') i++;
        size_t line_end = i;
        while (i < len && (buf[i] == '\r' || buf[i] == '\n')) i++;
        if (line_end > line_start && buf[line_start] != '#') {
            if (w > 0) out[w++] = '\n';
            memcpy(out + w, buf + line_start, line_end - line_start);
            w += line_end - line_start;
        }
    }
    memcpy(buf, out, w);
    buf[w] = '\0';
    free(out);
    return w;
}

static int stream_read_available(struct read_stream *st, size_t *total_bytes, size_t limit, int *too_large, int *failed) {
    if (st->fd < 0) return 0;
    char tmp[16384];
    for (;;) {
        ssize_t n = read(st->fd, tmp, sizeof(tmp));
        if (n > 0) {
            *total_bytes += (size_t)n;
            if (*total_bytes > limit) {
                *too_large = 1;
                close(st->fd);
                st->fd = -1;
                return 1;
            }
            if (st->len + (size_t)n + 1 > st->cap) {
                size_t next_cap = st->cap ? st->cap * 2 : 4096;
                while (next_cap < st->len + (size_t)n + 1) next_cap *= 2;
                if (next_cap > limit + 16) next_cap = limit + 16;
                char *nb = realloc(st->buf, next_cap);
                if (!nb) {
                    *failed = 1;
                    close(st->fd);
                    st->fd = -1;
                    return 1;
                }
                st->buf = nb;
                st->cap = next_cap;
            }
            memcpy(st->buf + st->len, tmp, (size_t)n);
            st->len += (size_t)n;
            st->buf[st->len] = '\0';
        } else if (n == 0) {
            close(st->fd);
            st->fd = -1;
            return 1;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        } else {
            *failed = 1;
            close(st->fd);
            st->fd = -1;
            return 1;
        }
    }
}

static void free_read_job(struct read_job *rj) {
    if (!rj) return;
    if (rj->plain.fd >= 0) close(rj->plain.fd);
    if (rj->html.fd >= 0) close(rj->html.fd);
    if (rj->media.fd >= 0) close(rj->media.fd);
    free(rj->plain.buf);
    free(rj->html.buf);
    free(rj->media.buf);
    free(rj);
}

static void free_write_job(struct write_job *wj) {
    if (!wj) return;
    if (wj->fd >= 0) close(wj->fd);
    blob_release(wj->blob);
    free(wj);
}

static void *run_clip_io(void *unused) {
    (void)unused;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);

    struct write_job *active_writes = NULL;
    struct read_job *active_reads = NULL;

    for (;;) {
        pthread_mutex_lock(&clip_lock);
        int keep_running = io_running;
        struct write_job *new_writes = queued_writes;
        queued_writes = NULL;
        struct read_job *new_reads = queued_reads;
        queued_reads = NULL;
        pthread_mutex_unlock(&clip_lock);

        while (new_writes) {
            struct write_job *next = new_writes->next;
            int flags = fcntl(new_writes->fd, F_GETFL, 0);
            if (flags >= 0) fcntl(new_writes->fd, F_SETFL, flags | O_NONBLOCK);
            if (!new_writes->blob || new_writes->blob->len == 0) {
                free_write_job(new_writes);
            } else {
                new_writes->next = active_writes;
                active_writes = new_writes;
            }
            new_writes = next;
        }

        while (new_reads) {
            struct read_job *next = new_reads->next;
            new_reads->next = active_reads;
            active_reads = new_reads;
            new_reads = next;
        }

        if (!keep_running) break;

        size_t nfds_cap = 1;
        for (struct write_job *w = active_writes; w; w = w->next) nfds_cap++;
        for (struct read_job *r = active_reads; r; r = r->next) nfds_cap += 3;

        struct pollfd *pfds = calloc(nfds_cap, sizeof(*pfds));
        if (!pfds) {
            usleep(10000);
            continue;
        }
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = io_wake_fd, .events = POLLIN, .revents = 0 };

        int64_t now = clip_mono_ns();
        int wait_ms = -1;

        for (struct write_job *w = active_writes; w; w = w->next) {
            int64_t rem_ns = w->deadline_ns - now;
            int ms = rem_ns <= 0 ? 0 : (int)((rem_ns + 999999LL) / 1000000LL);
            if (wait_ms < 0 || ms < wait_ms) wait_ms = ms;
            pfds[nfds++] = (struct pollfd){ .fd = w->fd, .events = POLLOUT, .revents = 0 };
        }
        for (struct read_job *r = active_reads; r; r = r->next) {
            int64_t rem_ns = r->deadline_ns - now;
            int ms = rem_ns <= 0 ? 0 : (int)((rem_ns + 999999LL) / 1000000LL);
            if (wait_ms < 0 || ms < wait_ms) wait_ms = ms;
            if (r->plain.fd >= 0) {
                pfds[nfds++] = (struct pollfd){ .fd = r->plain.fd, .events = POLLIN, .revents = 0 };
            }
            if (r->html.fd >= 0) {
                pfds[nfds++] = (struct pollfd){ .fd = r->html.fd, .events = POLLIN, .revents = 0 };
            }
            if (r->media.fd >= 0) {
                pfds[nfds++] = (struct pollfd){ .fd = r->media.fd, .events = POLLIN, .revents = 0 };
            }
        }

        int rc = poll(pfds, nfds, wait_ms);
        if (rc < 0 && errno == EINTR) {
            free(pfds);
            continue;
        }
        if (pfds[0].revents & POLLIN) {
            uint64_t v;
            while (read(io_wake_fd, &v, sizeof(v)) > 0) {}
        }

        now = clip_mono_ns();
        size_t idx = 1;

        struct write_job **wp = &active_writes;
        while (*wp) {
            struct write_job *w = *wp;
            short rev = pfds[idx++].revents;
            int remove = 0;
            if (rev & (POLLOUT | POLLERR | POLLHUP)) {
                while (w->offset < w->blob->len) {
                    ssize_t n = write(w->fd, w->blob->data + w->offset, w->blob->len - w->offset);
                    if (n > 0) {
                        w->offset += (size_t)n;
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        if (errno == EPIPE) {
                            fprintf(stderr, "SDCLIPBOARD=send_epipe|written=%zu|total=%zu\n", w->offset, w->blob->len);
                        } else {
                            fprintf(stderr, "SDCLIPBOARD=send_error|errno=%d\n", errno);
                        }
                        remove = 1;
                        break;
                    }
                }
                if (w->offset >= w->blob->len) remove = 1;
            }
            if (!remove && now >= w->deadline_ns) {
                fprintf(stderr, "SDCLIPBOARD=send_timeout|written=%zu|total=%zu\n", w->offset, w->blob->len);
                remove = 1;
            }
            if (remove) {
                *wp = w->next;
                free_write_job(w);
            } else {
                wp = &w->next;
            }
        }

        struct read_job **rp = &active_reads;
        while (*rp) {
            struct read_job *r = *rp;
            short plain_rev = r->plain.fd >= 0 ? pfds[idx++].revents : 0;
            short html_rev = r->html.fd >= 0 ? pfds[idx++].revents : 0;
            short media_rev = r->media.fd >= 0 ? pfds[idx++].revents : 0;
            size_t text_total = r->plain.len + r->html.len;
            size_t media_total = r->media.len;

            if (r->plain.fd >= 0 && (plain_rev & (POLLIN | POLLHUP | POLLERR))) {
                stream_read_available(&r->plain, &text_total, MAX_CLIP_BYTES, &r->too_large, &r->failed);
            }
            if (!r->too_large && !r->failed && r->html.fd >= 0 && (html_rev & (POLLIN | POLLHUP | POLLERR))) {
                stream_read_available(&r->html, &text_total, MAX_CLIP_BYTES, &r->too_large, &r->failed);
            }
            if (!r->too_large && !r->failed && r->media.fd >= 0 && (media_rev & (POLLIN | POLLHUP | POLLERR))) {
                stream_read_available(&r->media, &media_total, r->media_limit, &r->too_large, &r->failed);
            }
            if (r->too_large || r->failed) {
                if (r->plain.fd >= 0) { close(r->plain.fd); r->plain.fd = -1; }
                if (r->html.fd >= 0) { close(r->html.fd); r->html.fd = -1; }
                if (r->media.fd >= 0) { close(r->media.fd); r->media.fd = -1; }
            }
            int timed_out = 0;
            if (r->plain.fd >= 0 || r->html.fd >= 0 || r->media.fd >= 0) {
                if (now >= r->deadline_ns) {
                    timed_out = 1;
                    if (r->plain.fd >= 0) { close(r->plain.fd); r->plain.fd = -1; }
                    if (r->html.fd >= 0) { close(r->html.fd); r->html.fd = -1; }
                    if (r->media.fd >= 0) { close(r->media.fd); r->media.fd = -1; }
                }
            }
            if (r->plain.fd < 0 && r->html.fd < 0 && r->media.fd < 0) {
                *rp = r->next;
                if (r->too_large) {
                    fprintf(stderr, "SDCLIPBOARD=too_large|bytes=%zu\n", text_total + media_total);
                    fflush(stderr);
                    free_read_job(r);
                } else if (r->failed || timed_out) {
                    fprintf(stderr, "SDCLIPBOARD=read_failed|timeout=%d\n", timed_out);
                    fflush(stderr);
                    free_read_job(r);
                } else {
                    if (r->plain.len > 0 && r->plain.buf[r->plain.len - 1] == '\0') {
                        r->plain.len--;
                    }
                    if (r->html.len > 0 && r->html.buf[r->html.len - 1] == '\0') {
                        r->html.len--;
                    }
                    if (r->has_plain && r->is_uri_list && r->plain.buf) {
                        r->plain.len = normalize_uri_list(r->plain.buf, r->plain.len);
                    }
                    char saved_media_path[PATH_MAX] = "";
                    int have_saved_media = 0;
                    if (r->has_media && r->media.buf && r->media.len > 0 && r->media_mime[0]) {
                        if (persist_host_clip_media(r->media.buf, r->media.len, r->media_mime,
                                                    saved_media_path, sizeof(saved_media_path)) == 0) {
                            have_saved_media = 1;
                        }
                    }
                    int should_wake = 0;
                    pthread_mutex_lock(&clip_lock);
                    if (r->gen == selection_gen && (r->has_plain || r->has_html || have_saved_media)) {
                        free_host_delivery_locked();
                        host_delivery.pending = 1;
                        host_delivery.is_clear = 0;
                        host_delivery.gen = r->gen;
                        host_delivery.has_plain = r->has_plain;
                        host_delivery.plain = r->plain.buf;
                        host_delivery.plain_len = r->plain.len;
                        host_delivery.has_html = r->has_html;
                        host_delivery.html = r->html.buf;
                        host_delivery.html_len = r->html.len;
                        host_delivery.is_uri_list = r->is_uri_list;
                        if (have_saved_media) {
                            host_delivery.has_media = 1;
                            host_delivery.media_mime = strdup(r->media_mime);
                            host_delivery.media_path = strdup(saved_media_path);
                        }
                        r->plain.buf = NULL;
                        r->html.buf = NULL;
                        should_wake = 1;
                    }
                    pthread_mutex_unlock(&clip_lock);
                    free_read_job(r);
                    if (should_wake) sd_window_wake();
                }
            } else {
                rp = &r->next;
            }
        }
        free(pfds);
    }

    while (active_writes) {
        struct write_job *next = active_writes->next;
        free_write_job(active_writes);
        active_writes = next;
    }
    while (active_reads) {
        struct read_job *next = active_reads->next;
        free_read_job(active_reads);
        active_reads = next;
    }
    return NULL;
}

static int ensure_io_thread_locked(void) {
    if (io_thread_started) return 0;
    io_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (io_wake_fd < 0) return -1;
    io_running = 1;
    if (pthread_create(&io_thread, NULL, run_clip_io, NULL) != 0) {
        close(io_wake_fd);
        io_wake_fd = -1;
        io_running = 0;
        return -1;
    }
    io_thread_started = 1;
    return 0;
}

static void enqueue_write_fd(int fd, struct clip_blob *blob) {
    if (fd < 0) return;
    if (!blob || blob->len == 0) {
        close(fd);
        return;
    }
    struct write_job *wj = calloc(1, sizeof(*wj));
    if (!wj) {
        close(fd);
        return;
    }
    wj->fd = fd;
    wj->blob = blob_retain(blob);
    wj->offset = 0;
    wj->deadline_ns = clip_mono_ns() + SEND_TIMEOUT_NS;

    pthread_mutex_lock(&clip_lock);
    if (ensure_io_thread_locked() != 0) {
        pthread_mutex_unlock(&clip_lock);
        free_write_job(wj);
        return;
    }
    wj->next = queued_writes;
    queued_writes = wj;
    pthread_mutex_unlock(&clip_lock);
    wake_io_thread();
}

static void data_source_target(void *data, struct wl_data_source *src, const char *mime) {
    (void)data;
    (void)src;
    (void)mime;
}

static void data_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd) {
    (void)src;
    struct source_payload *p = data;
    if (!p || !mime) {
        if (fd >= 0) close(fd);
        return;
    }
    struct clip_blob *chosen = NULL;
    if (!strcmp(mime, "text/plain;charset=utf-8") || !strcmp(mime, "text/plain") || !strcmp(mime, "UTF8_STRING")) {
        chosen = p->plain;
    } else if (!strcmp(mime, "text/html") || !strncasecmp(mime, "text/html;", 10)) {
        chosen = p->html;
    } else if (p->media && p->media_mime[0] && !strcasecmp(mime, p->media_mime)) {
        chosen = p->media;
    } else if (!strcmp(mime, p->marker)) {
        close(fd);
        return;
    } else {
        close(fd);
        return;
    }
    fprintf(stderr, "SDCLIPBOARD=send|mime=%s|bytes=%zu\n", mime, chosen ? chosen->len : 0u);
    enqueue_write_fd(fd, chosen);
}

static void data_source_cancelled(void *data, struct wl_data_source *src) {
    struct source_payload *p = data;
    if (src == own_source) {
        own_source = NULL;
        own_source_payload = NULL;
    }
    wl_data_source_destroy(src);
    payload_release(p);
    fprintf(stderr, "SDCLIPBOARD=source_cancelled\n");
}

static void data_source_dnd_drop_performed(void *data, struct wl_data_source *src) {
    (void)data;
    (void)src;
}

static void data_source_dnd_finished(void *data, struct wl_data_source *src) {
    (void)data;
    (void)src;
}

static void data_source_action(void *data, struct wl_data_source *src, uint32_t dnd_action) {
    (void)data;
    (void)src;
    (void)dnd_action;
}

static const struct wl_data_source_listener data_source_listener = {
    .target = data_source_target,
    .send = data_source_send,
    .cancelled = data_source_cancelled,
    .dnd_drop_performed = data_source_dnd_drop_performed,
    .dnd_finished = data_source_dnd_finished,
    .action = data_source_action,
};

static void destroy_clip_offer(struct clip_offer *co) {
    if (!co) return;
    if (co->offer) wl_data_offer_destroy(co->offer);
    free(co);
}

static struct clip_offer *take_unassigned_offer(struct wl_data_offer *id) {
    if (!id) return NULL;
    struct clip_offer **pp = &unassigned_offers;
    while (*pp) {
        if ((*pp)->offer == id) {
            struct clip_offer *found = *pp;
            *pp = found->next;
            found->next = NULL;
            return found;
        }
        pp = &(*pp)->next;
    }
    return NULL;
}

static int parse_self_marker(const char *mime, int64_t *seq_out, int32_t *pid_out) {
    size_t prefix_len = strlen(MARKER_PREFIX);
    if (strncmp(mime, MARKER_PREFIX, prefix_len) != 0) return 0;
    const char *p = mime + prefix_len;
    const char *seq_tag = strstr(p, "seq=");
    const char *pid_tag = strstr(p, "pid=");
    if (!seq_tag || !pid_tag) return 0;
    char *end1 = NULL, *end2 = NULL;
    long long sv = strtoll(seq_tag + 4, &end1, 10);
    long pv = strtol(pid_tag + 4, &end2, 10);
    if (end1 == seq_tag + 4 || end2 == pid_tag + 4) return 0;
    *seq_out = (int64_t)sv;
    *pid_out = (int32_t)pv;
    return 1;
}

static void data_offer_offer(void *data, struct wl_data_offer *offer, const char *mime) {
    (void)offer;
    struct clip_offer *co = data;
    if (!co || !mime) return;
    int64_t mseq = 0;
    int32_t mpid = 0;
    if (parse_self_marker(mime, &mseq, &mpid)) {
        co->has_self_marker = 1;
        co->marker_seq = mseq;
        co->marker_pid = mpid;
    } else if (!strcasecmp(mime, "text/plain;charset=utf-8")) {
        co->has_utf8_plain = 1;
    } else if (!strcmp(mime, "UTF8_STRING")) {
        co->has_utf8_string = 1;
    } else if (!strcasecmp(mime, "text/plain")) {
        co->has_plain = 1;
    } else if (!strcasecmp(mime, "text/html") || !strncasecmp(mime, "text/html;", 10)) {
        if (!co->has_html) {
            co->has_html = 1;
            snprintf(co->html_mime, sizeof(co->html_mime), "%s", mime);
        }
    } else if (!strcasecmp(mime, "text/uri-list")) {
        co->has_uri_list = 1;
    } else {
        char norm[64];
        int prio = normalize_image_mime(mime, norm, sizeof(norm));
        if (prio > 0) {
            if (prio == 3) co->has_image_png = 1;
            else if (prio == 2) co->has_image_jpeg = 1;
            else if (prio == 1) co->has_image_webp = 1;
            if (prio > co->image_prio) {
                co->image_prio = prio;
                snprintf(co->image_mime, sizeof(co->image_mime), "%s", norm);
            }
        }
    }
}

static void data_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions) {
    (void)data;
    (void)offer;
    (void)actions;
}

static void data_offer_action(void *data, struct wl_data_offer *offer, uint32_t dnd_action) {
    (void)data;
    (void)offer;
    (void)dnd_action;
}

static const struct wl_data_offer_listener data_offer_listener = {
    .offer = data_offer_offer,
    .source_actions = data_offer_source_actions,
    .action = data_offer_action,
};

static void data_device_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)data;
    (void)dev;
    if (!id) return;
    struct clip_offer *co = calloc(1, sizeof(*co));
    if (!co) {
        wl_data_offer_destroy(id);
        return;
    }
    co->offer = id;
    co->next = unassigned_offers;
    unassigned_offers = co;
    wl_data_offer_add_listener(id, &data_offer_listener, co);
}

static void data_device_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                              struct wl_surface *surf, wl_fixed_t x, wl_fixed_t y,
                              struct wl_data_offer *id) {
    (void)data;
    (void)dev;
    (void)serial;
    (void)surf;
    (void)x;
    (void)y;
    destroy_clip_offer(dnd_offer);
    dnd_offer = take_unassigned_offer(id);
}

static void data_device_leave(void *data, struct wl_data_device *dev) {
    (void)data;
    (void)dev;
    destroy_clip_offer(dnd_offer);
    dnd_offer = NULL;
}

static void data_device_motion(void *data, struct wl_data_device *dev, uint32_t time,
                               wl_fixed_t x, wl_fixed_t y) {
    (void)data;
    (void)dev;
    (void)time;
    (void)x;
    (void)y;
}

static void data_device_drop(void *data, struct wl_data_device *dev) {
    (void)data;
    (void)dev;
    destroy_clip_offer(dnd_offer);
    dnd_offer = NULL;
}

static int open_offer_pipe(struct wl_data_offer *offer, const char *mime) {
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
    wl_data_offer_receive(offer, mime, pfd[1]);
    close(pfd[1]);
    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);
    return pfd[0];
}

static void data_device_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *id) {
    (void)data;
    (void)dev;
    destroy_clip_offer(selection_offer);
    selection_offer = NULL;

    if (!id) {
        int should_wake = 0;
        pthread_mutex_lock(&clip_lock);
        uint64_t gen = ++selection_gen;
        if (!own_source && !pending_reassert) {
            free_host_delivery_locked();
            host_delivery.pending = 1;
            host_delivery.is_clear = 1;
            host_delivery.gen = gen;
            should_wake = 1;
        }
        pthread_mutex_unlock(&clip_lock);
        fprintf(stderr, "SDCLIPBOARD=selection_null|own=%d\n", own_source != NULL || pending_reassert);
        if (should_wake) sd_window_wake();
        return;
    }

    struct clip_offer *co = take_unassigned_offer(id);
    if (!co) {
        wl_data_offer_destroy(id);
        return;
    }
    selection_offer = co;

    pthread_mutex_lock(&clip_lock);
    int64_t local_seq = current_local_seq;
    pthread_mutex_unlock(&clip_lock);

    if (co->has_self_marker && co->marker_pid == (int32_t)getpid() && co->marker_seq == local_seq && local_seq > 0) {
        fprintf(stderr, "SDCLIPBOARD=self_offer|seq=%lld|pid=%d\n",
                (long long)co->marker_seq, (int)co->marker_pid);
        fflush(stderr);
        return;
    }

    const char *plain_mime = NULL;
    int is_uri_list = 0;
    if (co->has_utf8_plain) {
        plain_mime = "text/plain;charset=utf-8";
    } else if (co->has_utf8_string) {
        plain_mime = "UTF8_STRING";
    } else if (co->has_plain) {
        plain_mime = "text/plain";
    } else if (co->has_uri_list) {
        plain_mime = "text/uri-list";
        is_uri_list = 1;
    }

    const char *html_mime = co->has_html ? co->html_mime : NULL;
    const char *media_mime = co->image_prio > 0 ? co->image_mime : NULL;
    if (!plain_mime && !html_mime && !media_mime) {
        fprintf(stderr, "SDCLIPBOARD=host_offer_ignored|reason=unsupported-mime\n");
        return;
    }

    int plain_rfd = plain_mime ? open_offer_pipe(co->offer, plain_mime) : -1;
    int html_rfd = html_mime ? open_offer_pipe(co->offer, html_mime) : -1;
    int media_rfd = media_mime ? open_offer_pipe(co->offer, media_mime) : -1;
    if (clip_display) wl_display_flush(clip_display);

    if (plain_rfd < 0 && html_rfd < 0 && media_rfd < 0) {
        fprintf(stderr, "SDCLIPBOARD=read_pipe_failed\n");
        return;
    }

    struct read_job *rj = calloc(1, sizeof(*rj));
    if (!rj) {
        if (plain_rfd >= 0) close(plain_rfd);
        if (html_rfd >= 0) close(html_rfd);
        if (media_rfd >= 0) close(media_rfd);
        return;
    }
    rj->plain.fd = plain_rfd;
    rj->html.fd = html_rfd;
    rj->media.fd = media_rfd;
    rj->has_plain = plain_rfd >= 0;
    rj->has_html = html_rfd >= 0;
    rj->has_media = media_rfd >= 0;
    if (media_rfd >= 0 && media_mime) {
        snprintf(rj->media_mime, sizeof(rj->media_mime), "%s", media_mime);
    }
    rj->media_limit = max_clip_media_bytes();
    rj->is_uri_list = is_uri_list;
    rj->deadline_ns = clip_mono_ns() + RECV_TIMEOUT_NS;

    pthread_mutex_lock(&clip_lock);
    pending_reassert = 0;
    rj->gen = ++selection_gen;
    free_host_delivery_locked();
    if (ensure_io_thread_locked() != 0) {
        pthread_mutex_unlock(&clip_lock);
        free_read_job(rj);
        return;
    }
    rj->next = queued_reads;
    queued_reads = rj;
    pthread_mutex_unlock(&clip_lock);
    wake_io_thread();
}

static const struct wl_data_device_listener data_device_listener = {
    .data_offer = data_device_data_offer,
    .enter = data_device_enter,
    .leave = data_device_leave,
    .motion = data_device_motion,
    .drop = data_device_drop,
    .selection = data_device_selection,
};

static int can_assert_selection_locked(void) {
    if (!data_device || !data_device_manager) return 0;
    if (seat_has_keyboard) {
        return (kb_focused || window_focused) && has_valid_serial;
    }
    return window_focused;
}

static void assert_wayland_selection(int64_t seq, struct clip_blob *plain,
                                     struct clip_blob *html, struct clip_blob *media,
                                     const char *media_mime) {
    if (!data_device_manager || !data_device || (!plain && !media)) return;
    if (own_source) {
        struct wl_data_source *old = own_source;
        struct source_payload *old_p = own_source_payload;
        own_source = NULL;
        own_source_payload = NULL;
        wl_data_source_destroy(old);
        payload_release(old_p);
    }

    struct source_payload *payload = calloc(1, sizeof(*payload));
    if (!payload) return;
    atomic_init(&payload->refs, 1);
    payload->plain = blob_retain(plain);
    payload->html = blob_retain(html);
    payload->media = blob_retain(media);
    if (media_mime && media_mime[0]) {
        snprintf(payload->media_mime, sizeof(payload->media_mime), "%s", media_mime);
    }
    snprintf(payload->marker, sizeof(payload->marker),
             MARKER_PREFIX "seq=%lld;pid=%d", (long long)seq, (int)getpid());

    struct wl_data_source *src = wl_data_device_manager_create_data_source(data_device_manager);
    if (!src) {
        payload_release(payload);
        return;
    }
    wl_data_source_add_listener(src, &data_source_listener, payload);
    if (plain && (plain->len > 0 || !media)) {
        wl_data_source_offer(src, "text/plain;charset=utf-8");
        wl_data_source_offer(src, "text/plain");
        wl_data_source_offer(src, "UTF8_STRING");
    }
    if (html && html->len > 0) {
        wl_data_source_offer(src, "text/html");
    }
    if (media && media->len > 0 && payload->media_mime[0]) {
        wl_data_source_offer(src, payload->media_mime);
    }
    wl_data_source_offer(src, payload->marker);

    uint32_t serial = atomic_load_explicit(&input_serial, memory_order_acquire);
    own_source = src;
    own_source_payload = payload;
    wl_data_device_set_selection(data_device, src, serial);
    if (clip_display) wl_display_flush(clip_display);
    fprintf(stderr, "SDCLIPBOARD=wayland_set|seq=%lld|serial=%u|plain_bytes=%zu|html_bytes=%zu|media_bytes=%zu|media_mime=%s\n",
            (long long)seq, serial, plain ? plain->len : 0u, html ? html->len : 0u,
            media ? media->len : 0u, payload->media_mime[0] ? payload->media_mime : "none");
    fflush(stderr);
}

static struct clip_blob *utf8_blob_from_jstring(JNIEnv *e, jstring str, int *failed) {
    if (!str) return NULL;
    jsize u16_len = (*e)->GetStringLength(e, str);
    if (u16_len <= 0) return blob_create("", 0);
    if ((size_t)u16_len > MAX_CLIP_BYTES) {
        *failed = 2;
        return NULL;
    }
    jchar *u16 = malloc((size_t)u16_len * sizeof(jchar));
    if (!u16) {
        *failed = 1;
        return NULL;
    }
    (*e)->GetStringRegion(e, str, 0, u16_len, u16);
    if ((*e)->ExceptionCheck(e)) {
        free(u16);
        *failed = 1;
        return NULL;
    }
    size_t cap = (size_t)u16_len * 3 + 4;
    char *utf8 = malloc(cap);
    if (!utf8) {
        free(u16);
        *failed = 1;
        return NULL;
    }
    size_t w = 0;
    for (jsize i = 0; i < u16_len; ++i) {
        uint32_t cp = u16[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (i + 1 < u16_len && u16[i + 1] >= 0xDC00u && u16[i + 1] <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (uint32_t)(u16[i + 1] - 0xDC00u));
                ++i;
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        if (w + 4 >= cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(utf8, ncap);
            if (!nb) {
                free(utf8);
                free(u16);
                *failed = 1;
                return NULL;
            }
            utf8 = nb;
            cap = ncap;
        }
        if (cp < 0x80u) {
            utf8[w++] = (char)cp;
        } else if (cp < 0x800u) {
            utf8[w++] = (char)(0xC0u | (cp >> 6));
            utf8[w++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            utf8[w++] = (char)(0xE0u | (cp >> 12));
            utf8[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            utf8[w++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            utf8[w++] = (char)(0xF0u | (cp >> 18));
            utf8[w++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            utf8[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            utf8[w++] = (char)(0x80u | (cp & 0x3Fu));
        }
        if (w > MAX_CLIP_BYTES) {
            free(utf8);
            free(u16);
            *failed = 2;
            return NULL;
        }
    }
    free(u16);
    struct clip_blob *blob = blob_create(utf8, w);
    free(utf8);
    if (!blob) *failed = 1;
    return blob;
}

static jstring jstring_from_utf8_bytes(JNIEnv *e, const char *bytes, size_t len) {
    if (!bytes || len == 0) {
        jchar empty = 0;
        return (*e)->NewString(e, &empty, 0);
    }
    jchar *u16 = malloc(len * sizeof(jchar));
    if (!u16) return NULL;
    jsize out_len = 0;
    size_t i = 0;
    while (i < len) {
        unsigned char b0 = (unsigned char)bytes[i];
        uint32_t cp = 0xFFFDu;
        size_t step = 1;
        if (b0 < 0x80u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < len) {
            unsigned char b1 = (unsigned char)bytes[i + 1];
            if ((b1 & 0xC0u) == 0x80u) {
                uint32_t v = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
                if (v >= 0x80u) {
                    cp = v;
                    step = 2;
                }
            }
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < len) {
            unsigned char b1 = (unsigned char)bytes[i + 1];
            unsigned char b2 = (unsigned char)bytes[i + 2];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                uint32_t v = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
                if (v >= 0x800u && (v < 0xD800u || v > 0xDFFFu)) {
                    cp = v;
                    step = 3;
                }
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < len) {
            unsigned char b1 = (unsigned char)bytes[i + 1];
            unsigned char b2 = (unsigned char)bytes[i + 2];
            unsigned char b3 = (unsigned char)bytes[i + 3];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                uint32_t v = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12) |
                             ((uint32_t)(b2 & 0x3Fu) << 6) | (uint32_t)(b3 & 0x3Fu);
                if (v >= 0x10000u && v <= 0x10FFFFu) {
                    cp = v;
                    step = 4;
                }
            }
        }
        i += step;
        if (cp <= 0xFFFFu) {
            u16[out_len++] = (jchar)cp;
        } else {
            uint32_t adj = cp - 0x10000u;
            u16[out_len++] = (jchar)(0xD800u | (adj >> 10));
            u16[out_len++] = (jchar)(0xDC00u | (adj & 0x3FFu));
        }
    }
    jstring result = (*e)->NewString(e, u16, out_len);
    free(u16);
    return result;
}

void sd_clipboard_install(JNIEnv *e) {
    if ((*e)->ExceptionCheck(e)) return;
    clipboard_class=(*e)->NewGlobalRef(e,(*e)->FindClass(e,"SdClipboard"));
    if (!clipboard_class || (*e)->ExceptionCheck(e)) return;
    clip_host_method=(*e)->GetStaticMethodID(e,clipboard_class,"onHostClip","(JLjava/lang/String;Ljava/lang/String;)V");
    if ((*e)->ExceptionCheck(e)) return;
    clip_host_rich_method=(*e)->GetStaticMethodID(
        e, clipboard_class, "onHostClipRich",
        "(JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V");
    if ((*e)->ExceptionCheck(e)) {
        (*e)->ExceptionClear(e);
        clip_host_rich_method = NULL;
    }
}

void sd_clipboard_bind_global(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    if (!strcmp(iface, "wl_data_device_manager")) {
        uint32_t bound_ver = version < 3 ? version : 3;
        data_device_manager = wl_registry_bind(r, name, &wl_data_device_manager_interface, bound_ver);
        fprintf(stderr, "SDCLIPBOARD=manager_bound|version=%u\n", bound_ver);
    }
}

void sd_clipboard_ensure_device(struct wl_display *dpy, struct wl_seat *seat, int has_keyboard) {
    pthread_mutex_lock(&clip_lock);
    clip_display = dpy;
    seat_has_keyboard = has_keyboard;
    pthread_mutex_unlock(&clip_lock);
    if (data_device_manager && seat && !data_device) {
        data_device = wl_data_device_manager_get_data_device(data_device_manager, seat);
        if (data_device) {
            wl_data_device_add_listener(data_device, &data_device_listener, NULL);
            fprintf(stderr, "SDCLIPBOARD=device_ready|has_keyboard=%d\n", has_keyboard);
        }
    }
}

void sd_clipboard_note_serial(uint32_t serial, int can_assert) {
    if (serial != 0) {
        atomic_store_explicit(&input_serial, serial, memory_order_release);
    }
    int wake = 0;
    pthread_mutex_lock(&clip_lock);
    if (serial != 0) has_valid_serial = 1;
    if (can_assert) window_focused = 1;
    if (can_assert && pending_reassert && can_assert_selection_locked()) {
        wake = 1;
    }
    pthread_mutex_unlock(&clip_lock);
    if (wake) sd_window_wake();
}

void sd_clipboard_note_focus(uint32_t serial, int focused) {
    if (serial != 0) {
        atomic_store_explicit(&input_serial, serial, memory_order_release);
    }
    int wake = 0;
    pthread_mutex_lock(&clip_lock);
    kb_focused = focused;
    if (focused) window_focused = 1;
    if (serial != 0) has_valid_serial = 1;
    if (focused && pending_reassert && can_assert_selection_locked()) {
        wake = 1;
    }
    pthread_mutex_unlock(&clip_lock);
    if (wake) sd_window_wake();
}

void sd_clipboard_note_window_focus(int focused) {
    int wake = 0;
    pthread_mutex_lock(&clip_lock);
    window_focused = focused;
    if (focused && pending_reassert && can_assert_selection_locked()) {
        wake = 1;
    }
    pthread_mutex_unlock(&clip_lock);
    if (wake) sd_window_wake();
}

void sd_clipboard_pump(JNIEnv *env) {
    enum pending_op op = CLIP_OP_NONE;
    int64_t seq = 0;
    struct clip_blob *plain = NULL;
    struct clip_blob *html = NULL;
    struct clip_blob *media = NULL;
    char media_mime[64] = "";
    int do_reassert = 0;
    int64_t reassert_seq = 0;
    struct clip_blob *reassert_plain = NULL;
    struct clip_blob *reassert_html = NULL;
    struct clip_blob *reassert_media = NULL;
    char reassert_media_mime[64] = "";

    struct host_clip_delivery deliver;
    memset(&deliver, 0, sizeof(deliver));

    pthread_mutex_lock(&clip_lock);
    op = queued_op;
    if (op != CLIP_OP_NONE) {
        seq = queued_seq;
        plain = queued_plain;
        html = queued_html;
        media = queued_media;
        snprintf(media_mime, sizeof(media_mime), "%s", queued_media_mime);
        queued_op = CLIP_OP_NONE;
        queued_plain = NULL;
        queued_html = NULL;
        queued_media = NULL;
        queued_media_mime[0] = '\0';

        blob_release(active_plain);
        blob_release(active_html);
        blob_release(active_media);
        active_plain = blob_retain(plain);
        active_html = blob_retain(html);
        active_media = blob_retain(media);
        snprintf(active_media_mime, sizeof(active_media_mime), "%s", media_mime);

        if (op == CLIP_OP_SET) {
            if (can_assert_selection_locked()) {
                pending_reassert = 0;
            } else {
                pending_reassert = 1;
            }
        } else if (op == CLIP_OP_CLEAR) {
            pending_reassert = 0;
        }
    } else if (pending_reassert && (active_plain || active_media) && can_assert_selection_locked()) {
        do_reassert = 1;
        pending_reassert = 0;
        reassert_seq = current_local_seq;
        reassert_plain = blob_retain(active_plain);
        reassert_html = blob_retain(active_html);
        reassert_media = blob_retain(active_media);
        snprintf(reassert_media_mime, sizeof(reassert_media_mime), "%s", active_media_mime);
    }

    if (env && clipboard_class && (clip_host_rich_method || clip_host_method) && host_delivery.pending) {
        deliver = host_delivery;
        memset(&host_delivery, 0, sizeof(host_delivery));
    }
    pthread_mutex_unlock(&clip_lock);

    if (op == CLIP_OP_CLEAR) {
        if (own_source) {
            struct wl_data_source *old = own_source;
            struct source_payload *old_p = own_source_payload;
            own_source = NULL;
            own_source_payload = NULL;
            wl_data_source_destroy(old);
            payload_release(old_p);
        }
        if (data_device) {
            uint32_t serial = atomic_load_explicit(&input_serial, memory_order_acquire);
            wl_data_device_set_selection(data_device, NULL, serial);
            if (clip_display) wl_display_flush(clip_display);
        }
        fprintf(stderr, "SDCLIPBOARD=wayland_cleared\n");
    } else if (op == CLIP_OP_SET) {
        int assert_now = 0;
        pthread_mutex_lock(&clip_lock);
        assert_now = !pending_reassert && data_device && data_device_manager;
        pthread_mutex_unlock(&clip_lock);
        if (assert_now) {
            assert_wayland_selection(seq, plain, html, media, media_mime);
        } else {
            fprintf(stderr, "SDCLIPBOARD=wayland_pending|seq=%lld|device=%d\n",
                    (long long)seq, data_device != NULL);
            fflush(stderr);
        }
    } else if (do_reassert) {
        assert_wayland_selection(reassert_seq, reassert_plain, reassert_html,
                                 reassert_media, reassert_media_mime);
    }

    blob_release(plain);
    blob_release(html);
    blob_release(media);
    blob_release(reassert_plain);
    blob_release(reassert_html);
    blob_release(reassert_media);

    if (deliver.pending && env && clipboard_class && (clip_host_rich_method || clip_host_method)) {
        if (deliver.is_clear) {
            if (clip_host_rich_method) {
                (*env)->CallStaticVoidMethod(env, clipboard_class, clip_host_rich_method,
                                             (jlong)0, NULL, NULL, NULL, NULL, JNI_FALSE);
            } else {
                (*env)->CallStaticVoidMethod(env, clipboard_class, clip_host_method, (jlong)0, NULL, NULL);
            }
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionDescribe(env);
                (*env)->ExceptionClear(env);
            }
        } else {
            jstring jplain = deliver.has_plain
                    ? jstring_from_utf8_bytes(env, deliver.plain ? deliver.plain : "", deliver.plain_len)
                    : NULL;
            jstring jhtml = (deliver.has_html && deliver.html && deliver.html_len > 0)
                    ? jstring_from_utf8_bytes(env, deliver.html, deliver.html_len)
                    : NULL;
            jstring jmmime = (deliver.has_media && deliver.media_mime && deliver.media_mime[0])
                    ? jstring_from_utf8_bytes(env, deliver.media_mime, strlen(deliver.media_mime))
                    : NULL;
            jstring jmpath = (deliver.has_media && deliver.media_path && deliver.media_path[0])
                    ? jstring_from_utf8_bytes(env, deliver.media_path, strlen(deliver.media_path))
                    : NULL;
            int64_t hseq = ++host_delivery_seq;
            if (clip_host_rich_method) {
                (*env)->CallStaticVoidMethod(env, clipboard_class, clip_host_rich_method,
                                             (jlong)hseq, jplain, jhtml, jmmime, jmpath,
                                             deliver.is_uri_list ? JNI_TRUE : JNI_FALSE);
            } else if (jplain || jhtml) {
                (*env)->CallStaticVoidMethod(env, clipboard_class, clip_host_method,
                                             (jlong)hseq, jplain, jhtml);
            }
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionDescribe(env);
                (*env)->ExceptionClear(env);
            }
            if (jplain) (*env)->DeleteLocalRef(env, jplain);
            if (jhtml) (*env)->DeleteLocalRef(env, jhtml);
            if (jmmime) (*env)->DeleteLocalRef(env, jmmime);
            if (jmpath) (*env)->DeleteLocalRef(env, jmpath);
        }
    }
    free(deliver.plain);
    free(deliver.html);
    free(deliver.media_mime);
    free(deliver.media_path);
}

void sd_clipboard_shutdown(void) {
    pthread_t join_target = 0;
    int need_join = 0;

    pthread_mutex_lock(&clip_lock);
    if (io_thread_started) {
        io_running = 0;
        join_target = io_thread;
        need_join = 1;
    }
    pthread_mutex_unlock(&clip_lock);

    if (need_join) {
        wake_io_thread();
        pthread_join(join_target, NULL);
    }

    pthread_mutex_lock(&clip_lock);
    if (io_wake_fd >= 0) {
        close(io_wake_fd);
        io_wake_fd = -1;
    }
    io_thread_started = 0;
    while (queued_writes) {
        struct write_job *next = queued_writes->next;
        free_write_job(queued_writes);
        queued_writes = next;
    }
    while (queued_reads) {
        struct read_job *next = queued_reads->next;
        free_read_job(queued_reads);
        queued_reads = next;
    }
    free_host_delivery_locked();
    blob_release(queued_plain);
    blob_release(queued_html);
    blob_release(queued_media);
    queued_plain = NULL;
    queued_html = NULL;
    queued_media = NULL;
    queued_media_mime[0] = '\0';
    queued_op = CLIP_OP_NONE;
    blob_release(active_plain);
    blob_release(active_html);
    blob_release(active_media);
    active_plain = NULL;
    active_html = NULL;
    active_media = NULL;
    active_media_mime[0] = '\0';
    pending_reassert = 0;
    seat_has_keyboard = 0;
    kb_focused = 0;
    window_focused = 0;
    has_valid_serial = 0;
    atomic_store_explicit(&input_serial, 0, memory_order_release);
    clip_display = NULL;
    pthread_mutex_unlock(&clip_lock);

    destroy_clip_offer(selection_offer);
    selection_offer = NULL;
    destroy_clip_offer(dnd_offer);
    dnd_offer = NULL;
    while (unassigned_offers) {
        struct clip_offer *next = unassigned_offers->next;
        destroy_clip_offer(unassigned_offers);
        unassigned_offers = next;
    }
    if (own_source) {
        wl_data_source_destroy(own_source);
        own_source = NULL;
    }
    if (own_source_payload) {
        payload_release(own_source_payload);
        own_source_payload = NULL;
    }
    if (data_device) {
        wl_data_device_destroy(data_device);
        data_device = NULL;
    }
    if (data_device_manager) {
        wl_data_device_manager_destroy(data_device_manager);
        data_device_manager = NULL;
    }
}

static jboolean queue_clip_set_internal(JNIEnv *e, jlong seq, jstring text, jstring html,
                                        jstring mediaMime, jbyteArray mediaBytes) {
    if (!sd_window_display_available()) return JNI_FALSE;
    int err = 0;
    struct clip_blob *plain_blob = text ? utf8_blob_from_jstring(e, text, &err) : blob_create("", 0);
    if (err == 2) {
        (*e)->ThrowNew(e, (*e)->FindClass(e, "java/lang/IllegalArgumentException"), "Clipboard payload exceeds 1 MiB");
        return JNI_FALSE;
    }
    if (err || !plain_blob) return JNI_FALSE;

    struct clip_blob *html_blob = NULL;
    if (html) {
        html_blob = utf8_blob_from_jstring(e, html, &err);
        if (err == 2 || (html_blob && plain_blob->len + html_blob->len > MAX_CLIP_BYTES)) {
            blob_release(plain_blob);
            blob_release(html_blob);
            (*e)->ThrowNew(e, (*e)->FindClass(e, "java/lang/IllegalArgumentException"), "Clipboard payload exceeds 1 MiB");
            return JNI_FALSE;
        }
        if (err) {
            blob_release(plain_blob);
            return JNI_FALSE;
        }
        if (html_blob && html_blob->len == 0) {
            blob_release(html_blob);
            html_blob = NULL;
        }
    }

    struct clip_blob *media_blob = NULL;
    char norm_mime[64] = "";
    if (mediaMime && mediaBytes) {
        const char *raw_mime = (*e)->GetStringUTFChars(e, mediaMime, NULL);
        int prio = raw_mime ? normalize_image_mime(raw_mime, norm_mime, sizeof(norm_mime)) : 0;
        if (raw_mime) (*e)->ReleaseStringUTFChars(e, mediaMime, raw_mime);
        jsize mlen = (*e)->GetArrayLength(e, mediaBytes);
        size_t mlimit = max_clip_media_bytes();
        if (prio <= 0) {
            blob_release(plain_blob);
            blob_release(html_blob);
            (*e)->ThrowNew(e, (*e)->FindClass(e, "java/lang/IllegalArgumentException"), "Unsupported clipboard image MIME");
            return JNI_FALSE;
        }
        if (mlen < 0 || (size_t)mlen > mlimit) {
            blob_release(plain_blob);
            blob_release(html_blob);
            (*e)->ThrowNew(e, (*e)->FindClass(e, "java/lang/IllegalArgumentException"), "Clipboard media payload exceeds limit");
            return JNI_FALSE;
        }
        if (mlen > 0) {
            media_blob = blob_create(NULL, (size_t)mlen);
            if (!media_blob) {
                blob_release(plain_blob);
                blob_release(html_blob);
                return JNI_FALSE;
            }
            (*e)->GetByteArrayRegion(e, mediaBytes, 0, mlen, (jbyte *)media_blob->data);
            if ((*e)->ExceptionCheck(e)) {
                blob_release(plain_blob);
                blob_release(html_blob);
                blob_release(media_blob);
                return JNI_FALSE;
            }
        }
    }

    pthread_mutex_lock(&clip_lock);
    current_local_seq = (int64_t)seq;
    queued_op = CLIP_OP_SET;
    queued_seq = (int64_t)seq;
    blob_release(queued_plain);
    blob_release(queued_html);
    blob_release(queued_media);
    queued_plain = plain_blob;
    queued_html = html_blob;
    queued_media = media_blob;
    snprintf(queued_media_mime, sizeof(queued_media_mime), "%s", norm_mime);
    ++selection_gen;
    free_host_delivery_locked();
    pthread_mutex_unlock(&clip_lock);

    sd_window_wake();
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_SdClipboard_nativeClipSet(JNIEnv *e, jclass c, jlong seq, jstring text, jstring html) {
    (void)c;
    return queue_clip_set_internal(e, seq, text, html, NULL, NULL);
}

JNIEXPORT jboolean JNICALL Java_SdClipboard_nativeClipSetMedia(
        JNIEnv *e, jclass c, jlong seq, jstring text, jstring html,
        jstring mediaMime, jbyteArray mediaBytes) {
    (void)c;
    return queue_clip_set_internal(e, seq, text, html, mediaMime, mediaBytes);
}

JNIEXPORT jboolean JNICALL Java_SdClipboard_nativeClipClear(JNIEnv *e, jclass c) {
    (void)e;
    (void)c;
    if (!sd_window_display_available()) return JNI_FALSE;
    pthread_mutex_lock(&clip_lock);
    current_local_seq = 0;
    queued_op = CLIP_OP_CLEAR;
    queued_seq = 0;
    blob_release(queued_plain);
    blob_release(queued_html);
    blob_release(queued_media);
    queued_plain = NULL;
    queued_html = NULL;
    queued_media = NULL;
    queued_media_mime[0] = '\0';
    ++selection_gen;
    free_host_delivery_locked();
    pthread_mutex_unlock(&clip_lock);

    sd_window_wake();
    return JNI_TRUE;
}
